// The instrument as a front end plays it. Every preset is designed
// once in prepare() (not real time), so choosing an instrument is a
// real-time switch: the old one fades out over 20 ms while the new one
// starts. The Rack adapter plays through it, and so would a plug-in.
//
// Oversampling runs the instruments at 2 or 4 times the host rate and
// filters the result back down; it changes how finely the strings, bridge
// and body are sampled, not what they are designed to be.
//
// The output stage is the portfolio's (OutputStage.h) with its plucked
// guard, kVuGuard: a soft-knee compressor that keeps the loudest playing out
// of the red, leaves typical playing alone and still lets harder chords read
// louder, then a look-ahead peak limiter that holds every sample under
// -1.5 dBFS.

#pragma once

#include "AcukotoEngine.h"
#include "AcukotoPresets.h"
#include "OutputStage.h"
#include "ProtocodusDSP/Math/Builtins.h"
#include "ProtocodusDSP/Math/Simd.h"
#include "ProtocodusDSP/Oversampling/LinearPhaseHalfband.h"

#include <array>
#include <memory>

namespace acukoto
{

class Performer
{
public:
    static constexpr int instrumentCount = static_cast<int>(presets.size());
    static constexpr int maxOversampling = 4;
    // Universal performance keyswitches just below the lowest technique key
    // (MIDI 21), named as Reason names keys (C3 = 60), the portfolio's
    // keyswitch convention: G-1 (19) toggles Sustain, G#-1 (20) damps every
    // string while held. This repository's own names (A0 = 21, D3 = 50) call
    // them G0 and G#0.
    static constexpr int keyswitchSustain = 19;
    static constexpr int keyswitchDamp = 20;
    [[nodiscard]] static constexpr bool isKeyswitch(int midiNote) noexcept
    {
        return midiNote == keyswitchSustain || midiNote == keyswitchDamp;
    }
    // The engine designs up to 192 kHz, so a high host rate lowers the
    // factor: 4x runs as 2x at 88.2 and 96 kHz and as 1x above.
    static constexpr double maxEngineRate = 192000.0;

    Performer();
    ~Performer();

    // Setup: designs every instrument at `oversampling` (1, 2 or 4) times
    // sampleRate. Not real-time.
    void prepare(double sampleRate, int oversampling = 1);
    // The rate prepare() runs at: a rate the engine cannot design for runs
    // at 48 kHz, as the engine itself would, so the output stage and the
    // engines agree.
    [[nodiscard]] static double usableRate(double sampleRate) noexcept
    {
        return protocodus::dsp::math::IsFinite(sampleRate)
            && sampleRate >= 22050.0 && sampleRate <= maxEngineRate ? sampleRate : 48000.0;
    }
    void reset() noexcept;

    void setInstrument(int index) noexcept;
    // Offline physical-mechanism ablation toggles (A..F listening set).
    // Configure before prepare(), or while stopped (re-prepares engines).
    void setPhysicalRealism(const PhysicalRealism& realism);
    [[nodiscard]] const PhysicalRealism& physicalRealism() const noexcept { return realism_; }
    // Applies to every instrument, so a switch keeps the player's settings.
    void setControls(const PlayingControls& controls) noexcept;
    void noteOn(int midiNote, float velocity) noexcept;
    void noteOff(int midiNote) noexcept;
    void setSustain(bool down) noexcept;
    void setKeyswitchSustain(bool down) noexcept;
    void setDamp(bool down) noexcept;
    void setKeyswitchDamp(bool down) noexcept;
    [[nodiscard]] bool isSustainActive() const noexcept { return panelSustain_ || keyswitchSustain_; }
    [[nodiscard]] bool isDampActive() const noexcept { return panelDamp_ || keyswitchDamp_; }
    [[nodiscard]] bool isKeyswitchSustainEnabled() const noexcept { return keyswitchSustain_; }
    [[nodiscard]] bool isKeyswitchDampEnabled() const noexcept { return keyswitchDamp_; }

    void process(float* left, float* right, int numSamples) noexcept;

    [[nodiscard]] int instrument() const noexcept { return active_; }
    // The factor in use, after the engine's rate limit.
    [[nodiscard]] int oversampling() const noexcept { return factor_; }
    // Output delay in host samples: the limiter's look-ahead, plus the
    // decimating filter's when oversampling.
    [[nodiscard]] int latency() const noexcept { return stage_.DelaySamples() + (factor_ > 1 ? decimatorDelay : 0); }
    [[nodiscard]] const AcukotoEngine& engine() const noexcept { return *engines_[static_cast<std::size_t>(active_)]; }
    // An instrument's own way of playing (its preset's PlayingControls).
    [[nodiscard]] static PlayingControls defaultControls(int index) noexcept;
    [[nodiscard]] static PlayingControls defaultControls(int index, const PhysicalRealism& realism) noexcept;

    // Keep the public design constants tied to the same profile used by prepare().
    using DecimatorProfile = protocodus::dsp::oversampling::Kaiser31;
    using Decimator = DecimatorProfile::Decimator<maxOversampling, protocodus::dsp::math::Double2>;
    static constexpr int decimatorDelay = DecimatorProfile::kHostDelay;
    static constexpr double decimatorCutoff = DecimatorProfile::kCutoff;
    static constexpr double decimatorTransition = DecimatorProfile::kTransition;
    static constexpr double decimatorAttenuation = DecimatorProfile::kAttenuation;
    static constexpr double decimatorBeta = DecimatorProfile::kBeta;

private:
    // Runs the output stage. Once its delay holds only silence the stage is
    // reset and skipped while the silence lasts, as a sleeping engine is, so
    // what follows depends on nothing before it, whatever the block sizes.
    void finish(float* left, float* right, int numSamples) noexcept;
    [[nodiscard]] bool stageResting() const noexcept { return stageSilence_ > stage_.DelaySamples(); }

    void render(float* left, float* right, int numSamples) noexcept;

    // A release belongs to the oldest outstanding press of its pitch, even
    // if the tuning changed in between. The Rack can send 256 repeats plus
    // a CV gate on one pitch. Keep the queue bounded for other callers too.
    static constexpr unsigned maxPresses = 512;
    struct KeyQueue
    {
        unsigned first = 0;
        unsigned size = 0;
        unsigned retired = 0;
        std::array<unsigned, instrumentCount> stalePrefix {};
    };
    std::array<KeyQueue, 128> keys_ {};
    std::array<std::array<unsigned char, maxPresses>, 128> keyTunings_ {};
    void releaseOldest(int note) noexcept;
    void resetFaded(int index) noexcept;

    std::array<std::unique_ptr<AcukotoEngine>, instrumentCount> engines_;
    PlayingControls controls_ {};
    int active_ { 0 };
    int fading_ { -1 };
    int fadeRemaining_ { 0 };
    int fadeLength_ { 960 };
    int activeLevel_ { 960 };
    int factor_ { 1 };
    // Fast samples of silence pushed while the engines slept; once they
    // fill the decimator, it holds only zeros and is skipped.
    int silentPushes_ { 0 };
    int stageSilence_ { 0 };
    bool sustain_ { false };
    bool panelSustain_ { false };
    bool keyswitchSustain_ { false };
    bool panelDamp_ { false };
    bool keyswitchDamp_ { false };
    bool prepared_ { false };
    double hostRate_ { 48000.0 };
    int requestedOversampling_ { 1 };
    PhysicalRealism realism_ {};
    Decimator decimator_ {};
    std::array<std::array<float, 64 * maxOversampling>, 2> fast_ {};
    protocodus::OutputStage<2> stage_ {};
};

} // namespace acukoto
