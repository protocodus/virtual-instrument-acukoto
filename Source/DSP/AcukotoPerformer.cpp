#include "AcukotoPerformer.h"

#include <algorithm>
#include <limits>

namespace acukoto
{

Performer::Performer()
{
    for (auto& engine : engines_)
        engine = std::make_unique<AcukotoEngine>();
    controls_ = defaultControls(0);
}

Performer::~Performer() = default;

PlayingControls Performer::defaultControls(int index) noexcept
{
    return defaultControls(index, PhysicalRealism::all());
}

PlayingControls Performer::defaultControls(int index, const PhysicalRealism& realism) noexcept
{
    const auto& table = realism.allEnabled() ? presets : baselinePresets;
    const InstrumentSpec& spec = *table[static_cast<std::size_t>(std::clamp(index, 0, instrumentCount - 1))];
    PlayingControls controls {};
    controls.technique = spec.technique;
    controls.pluckDistance = spec.pluckDistance;
    controls.normalShare = spec.normalShare;
    controls.room = spec.room;
    // A koto's string rings on after the pluck; the hand stops it only on
    // purpose (PlayingControls::mute).
    controls.release = 1.0;
    return controls;
}

void Performer::setPhysicalRealism(const PhysicalRealism& realism)
{
    if (realism == realism_)
        return;
    realism_ = realism;
    for (auto& engine : engines_)
        engine->setPhysicalRealism(realism_);
    if (prepared_)
        prepare(hostRate_, requestedOversampling_);
}

void Performer::prepare(double sampleRate, int oversampling)
{
    sampleRate = usableRate(sampleRate);
    hostRate_ = sampleRate;
    requestedOversampling_ = oversampling;
    prepared_ = true;
    factor_ = 1;
    while (factor_ * 2 <= std::min(oversampling, maxOversampling) && sampleRate * factor_ * 2 <= maxEngineRate)
        factor_ *= 2;
    DecimatorProfile::Prepare(decimator_, factor_);
    stage_.Prepare(sampleRate, protocodus::kVuGuard, protocodus::kTruePeakLimiter);
    stageSilence_ = stage_.DelaySamples() + 1;
    const auto& activePresets = realism_.allEnabled() ? presets : baselinePresets;
    for (int index = 0; index < instrumentCount; ++index)
    {
        AcukotoEngine& engine = *engines_[static_cast<std::size_t>(index)];
        engine.setPhysicalRealism(realism_);
        engine.prepare(sampleRate * factor_, index > 0 ? engines_[0].get() : nullptr);
        const InstrumentSpec& desired = *activePresets[static_cast<std::size_t>(index)];
        if (engine.stringCount() == 0 || &engine.instrument() != &desired)
            engine.setInstrument(desired, index > 0 ? engines_[0].get() : nullptr);
        engine.setControls(controls_);
        engine.reset();
    }
    fadeLength_ = std::max(1, static_cast<int>(0.02 * engines_[0]->sampleRate()));
    activeLevel_ = fadeLength_;
    fading_ = -1;
    silentPushes_ = 0;
    sustain_ = false;
    panelSustain_ = false;
    keyswitchSustain_ = false;
    panelDamp_ = false;
    keyswitchDamp_ = false;
    keys_ = {};
}

void Performer::reset() noexcept
{
    for (auto& engine : engines_)
        engine->reset();
    decimator_.Reset();
    stage_.Reset();
    stageSilence_ = stage_.DelaySamples() + 1;
    fading_ = -1;
    activeLevel_ = fadeLength_;
    silentPushes_ = 0;
    sustain_ = false;
    panelSustain_ = false;
    keyswitchSustain_ = false;
    panelDamp_ = false;
    keyswitchDamp_ = false;
    keys_ = {};
}

void Performer::setInstrument(int index) noexcept
{
    index = std::clamp(index, 0, instrumentCount - 1);
    if (index == active_)
        return;
    // A second switch within the fade cuts the tail that was fading.
    if (fading_ >= 0 && fading_ != index)
        resetFaded(fading_);
    // The hands keep their latched techniques when the tuning changes.
    // Until 0.25.22 the new tuning's engine began with none.
    engines_[static_cast<std::size_t>(index)]->setLatchedTechniques(
        engines_[static_cast<std::size_t>(active_)]->latchedTechniques());
    // When a switch is reversed, both engines start from their current
    // gains. A silent, newly selected tuning still plays at full level.
    const int nextLevel = index == fading_ ? fadeRemaining_ : fadeLength_;
    fadeRemaining_ = activeLevel_;
    activeLevel_ = nextLevel;
    fading_ = active_;
    active_ = index;
}

void Performer::setControls(const PlayingControls& controls) noexcept
{
    controls_ = controls;
    for (auto& engine : engines_)
        engine->setControls(controls);
}

void Performer::noteOn(int midiNote, float velocity) noexcept
{
    if (midiNote < 0 || midiNote >= static_cast<int>(keys_.size()) || !(velocity > 0.0f))
        return;
    if (midiNote == keyswitchSustain)
    {
        setKeyswitchSustain(!keyswitchSustain_);
        return;
    }
    if (midiNote == keyswitchDamp)
    {
        setKeyswitchDamp(true);
        return;
    }
    const auto note = static_cast<std::size_t>(midiNote);
    const auto tuning = static_cast<std::size_t>(active_);
    auto& key = keys_[note];
    // Another pitch can steal a held string. If that pitch is now played
    // again, a pending key-up from its earlier use cannot damp this pluck.
    if (key.size > key.stalePrefix[tuning] && !engines_[tuning]->holdsKey(midiNote))
        key.stalePrefix[tuning] = key.size;
    if (key.size == maxPresses)
    {
        releaseOldest(midiNote);
        if (key.retired < std::numeric_limits<unsigned>::max())
            ++key.retired;
    }
    keyTunings_[note][(key.first + key.size) % maxPresses] = static_cast<unsigned char>(active_);
    ++key.size;
    engines_[tuning]->noteOn(midiNote, velocity);
}

void Performer::noteOff(int midiNote) noexcept
{
    if (midiNote < 0 || midiNote >= static_cast<int>(keys_.size()))
        return;
    if (midiNote == keyswitchSustain)
        return;
    if (midiNote == keyswitchDamp)
    {
        setKeyswitchDamp(false);
        return;
    }
    auto& key = keys_[static_cast<std::size_t>(midiNote)];
    if (key.retired > 0)
        --key.retired;
    else if (key.size > 0)
        releaseOldest(midiNote);
}

void Performer::releaseOldest(int midiNote) noexcept
{
    const auto note = static_cast<std::size_t>(midiNote);
    auto& key = keys_[note];
    const auto tuning = keyTunings_[note][key.first];
    if (key.stalePrefix[tuning] == 0)
        engines_[tuning]->noteOff(midiNote);
    key.first = (key.first + 1) % maxPresses;
    --key.size;
    for (auto& remaining : key.stalePrefix)
        if (remaining > 0)
            --remaining;
}

void Performer::resetFaded(int index) noexcept
{
    const auto tuning = static_cast<std::size_t>(index);
    engines_[tuning]->reset();
    engines_[tuning]->setSustain(isSustainActive());
    engines_[tuning]->setDamp(isDampActive());
    // Queued presses of this tuning have died with its voices. Their key-ups
    // must still be consumed before a later press on the same MIDI key.
    for (auto& key : keys_)
        key.stalePrefix[tuning] = key.size;
}

void Performer::setSustain(bool down) noexcept
{
    panelSustain_ = down;
    sustain_ = isSustainActive();
    for (auto& engine : engines_)
        engine->setSustain(sustain_);
}

void Performer::setKeyswitchSustain(bool down) noexcept
{
    keyswitchSustain_ = down;
    sustain_ = isSustainActive();
    for (auto& engine : engines_)
        engine->setSustain(sustain_);
}

void Performer::setDamp(bool down) noexcept
{
    panelDamp_ = down;
    const bool active = isDampActive();
    for (auto& engine : engines_)
        engine->setDamp(active);
}

void Performer::setKeyswitchDamp(bool down) noexcept
{
    keyswitchDamp_ = down;
    const bool active = isDampActive();
    for (auto& engine : engines_)
        engine->setDamp(active);
}

void Performer::process(float* left, float* right, int numSamples) noexcept
{
    if (numSamples <= 0)
        return;
    if (factor_ == 1)
    {
        render(left, right, numSamples);
        finish(left, right, numSamples);
        return;
    }
    if (fading_ < 0 && engines_[static_cast<std::size_t>(active_)]->idle()
        && silentPushes_ >= decimator_.TotalTaps() && stageResting())
    {
        std::fill(left, left + numSamples, 0.0f);
        std::fill(right, right + numSamples, 0.0f);
        return;
    }
    const int chunk = static_cast<int>(fast_[0].size()) / factor_;
    for (int done = 0; done < numSamples;)
    {
        const int count = std::min(chunk, numSamples - done);
        const bool silent = fading_ < 0 && engines_[static_cast<std::size_t>(active_)]->idle();
        render(fast_[0].data(), fast_[1].data(), count * factor_);
        silentPushes_ = silent ? silentPushes_ + count * factor_ : 0;
        for (int i = 0; i < count; ++i)
        {
            for (int k = 0; k < factor_; ++k)
            {
                const auto idx = static_cast<std::size_t>(i * factor_ + k);
                decimator_.Push(protocodus::dsp::math::Double2::Of(fast_[0][idx], fast_[1][idx]));
            }
            const protocodus::dsp::math::Double2 out = decimator_.Output();
            left[done + i] = static_cast<float>(out[0]);
            right[done + i] = static_cast<float>(out[1]);
        }
        done += count;
    }
    finish(left, right, numSamples);
}

void Performer::finish(float* left, float* right, int numSamples) noexcept
{
    const int delay = stage_.DelaySamples();
    for (int i = 0; i < numSamples; ++i)
    {
        if (left[i] == 0.0f && right[i] == 0.0f)
        {
            if (stageResting())
                continue;
            // The delay now holds only silence, so this frame's output is
            // silence too.
            if (++stageSilence_ > delay)
            {
                stage_.Reset();
                continue;
            }
        }
        else
            stageSilence_ = 0;
        std::array<float, 2> frame { left[i], right[i] };
        stage_.Process(frame);
        left[i] = frame[0];
        right[i] = frame[1];
    }
}

void Performer::render(float* left, float* right, int numSamples) noexcept
{
    engines_[static_cast<std::size_t>(active_)]->process(left, right, numSamples);
    const int rising = std::min(numSamples, fadeLength_ - activeLevel_);
    for (int i = 0; i < rising; ++i)
    {
        const float gain = static_cast<float>(activeLevel_ + i) / static_cast<float>(fadeLength_);
        left[i] *= gain;
        right[i] *= gain;
    }
    activeLevel_ += rising;
    int done = 0;
    while (fading_ >= 0 && done < numSamples)
    {
        constexpr int chunk = 64;
        float fadeLeft[chunk], fadeRight[chunk];
        const int count = std::min({ chunk, numSamples - done, fadeRemaining_ });
        AcukotoEngine& fading = *engines_[static_cast<std::size_t>(fading_)];
        fading.process(fadeLeft, fadeRight, count);
        for (int i = 0; i < count; ++i)
        {
            const float gain = static_cast<float>(fadeRemaining_ - i) / static_cast<float>(fadeLength_);
            left[done + i] += gain * fadeLeft[i];
            right[done + i] += gain * fadeRight[i];
        }
        done += count;
        fadeRemaining_ -= count;
        if (fadeRemaining_ <= 0)
        {
            resetFaded(fading_);
            fading_ = -1;
        }
    }
}

} // namespace acukoto
