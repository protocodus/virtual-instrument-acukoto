// The Performer's contracts: a render is deterministic and does not depend on
// how the host splits it into blocks, every sample is finite at the host
// rates, a pluck dies away, the palm across the strings stops it sooner, a
// legato step to a pressed note is pressed, not plucked, with Legato on and
// unless it joins a chord, and plucked with Legato off, the left hand's
// press raises the last plucked string and leaves it for the next, a
// pressed note keeps its pitch after its key-up, a chord's pressed
// note leaves a held string alone when another will do, a key struck twice
// is let go at its last key-up, Sympathy at 0 rests the whole of every
// string nobody plays, and the twelve keys under the lowest string are each a
// hand striking the body: it sounds, harder with velocity, dies away, plucks
// no string and does not depend on the block sizes, while the keys further down
// play techniques, each as measured or derived. The thumb rests on the string below its stroke and
// damps it unless its key is held, and a stroke across two neighbouring
// strings reaches the nearer one after it crosses to it. At 2x and 4x the
// output decimator passes 20 kHz flat at a 44.1 kHz host, folds nothing
// above -90 dB into 0-20 kHz and keeps its 31 samples of delay.

#include "DSP/AcukotoPerformer.h"
#include "DSP/AcukotoStrikes.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <vector>

namespace
{
int failures = 0;

void check(bool condition, const char* what, double value)
{
    if (!condition)
    {
        std::fprintf(stderr, "FAIL %s (%.6g)\n", what, value);
        ++failures;
    }
}

struct Note
{
    double seconds;
    int note;
    float velocity;  // 0: the key comes up
};

// A run up the strings, an awase and a pressed note: every string, the
// body and a press.
const std::vector<Note> phrase { { 0.00, 50, 0.7f }, { 0.15, 55, 0.6f }, { 0.30, 57, 0.6f }, { 0.45, 58, 0.6f },
                                 { 0.60, 62, 0.6f }, { 0.75, 63, 0.6f }, { 0.90, 67, 0.7f }, { 1.05, 69, 0.6f },
                                 { 1.20, 70, 0.6f }, { 1.35, 74, 0.6f }, { 1.50, 75, 0.6f }, { 1.65, 79, 0.6f },
                                 { 1.80, 81, 0.6f }, { 2.20, 62, 0.9f }, { 2.20, 74, 0.8f }, { 2.80, 72, 0.7f } };

struct Change
{
    double seconds;
    acukoto::PlayingControls controls;
};

// Renders `phrase` (or one note) for `seconds` in blocks that cycle through
// `blocks`, notes and control changes at their sample, the left and right
// channels interleaved.
std::vector<float> render(acukoto::Performer& performer, const std::vector<Note>& notes, double seconds,
                          const std::vector<int>& blocks, const std::vector<Change>& changes = {})
{
    performer.reset();
    const double rate = performer.engine().sampleRate() / performer.oversampling();
    const auto total = static_cast<std::size_t>(seconds * rate);
    std::vector<float> left(total), right(total);
    std::size_t done = 0, next = 0, cycle = 0, change = 0;
    while (done < total)
    {
        while (change < changes.size() && static_cast<std::size_t>(changes[change].seconds * rate) <= done)
            performer.setControls(changes[change++].controls);
        while (next < notes.size() && static_cast<std::size_t>(notes[next].seconds * rate) <= done)
        {
            if (notes[next].velocity > 0.0f)
                performer.noteOn(notes[next].note, notes[next].velocity);
            else
                performer.noteOff(notes[next].note);
            ++next;
        }
        std::size_t until = total;
        if (next < notes.size())
            until = std::min(until, static_cast<std::size_t>(notes[next].seconds * rate));
        if (change < changes.size())
            until = std::min(until, static_cast<std::size_t>(changes[change].seconds * rate));
        const auto frames = std::min<std::size_t>(static_cast<std::size_t>(blocks[cycle++ % blocks.size()]),
                                                   std::max<std::size_t>(until - done, 1));
        performer.process(left.data() + done, right.data() + done, static_cast<int>(frames));
        done += frames;
    }
    std::vector<float> out(2 * total);
    for (std::size_t i = 0; i < total; ++i)
    {
        out[2 * i] = left[i];
        out[2 * i + 1] = right[i];
    }
    return out;
}

double rmsDb(const std::vector<float>& x, double rate, double from, double to)
{
    const auto a = 2 * static_cast<std::size_t>(from * rate), b = 2 * static_cast<std::size_t>(to * rate);
    double sum = 0.0;
    for (std::size_t i = a; i < b; ++i)
        sum += static_cast<double>(x[i]) * x[i];
    return 10.0 * std::log10(sum / static_cast<double>(b - a) + 1e-30);
}

// The strongest component within `spread` (a share) of `frequency`, dB, in
// the left channel from `from` to `to` seconds, Hann-windowed.
double peakDb(const std::vector<float>& x, double rate, double from, double to, double frequency, double spread)
{
    const auto a = static_cast<std::size_t>(from * rate), b = static_cast<std::size_t>(to * rate);
    const double pi = 3.14159265358979323846;
    double best = 0.0;
    for (double f = frequency * (1.0 - spread); f <= frequency * (1.0 + spread); f += 0.25)
    {
        double re = 0.0, im = 0.0;
        for (std::size_t i = a; i < b; ++i)
        {
            const double w = 0.5 - 0.5 * std::cos(2.0 * pi * static_cast<double>(i - a) / static_cast<double>(b - a));
            const double phase = 2.0 * pi * f * static_cast<double>(i) / rate;
            re += w * x[2 * i] * std::cos(phase);
            im -= w * x[2 * i] * std::sin(phase);
        }
        best = std::max(best, re * re + im * im);
    }
    return 10.0 * std::log10(best + 1e-30);
}

bool finite(const std::vector<float>& x)
{
    return std::all_of(x.begin(), x.end(), [] (float v) { return std::isfinite(v); });
}

// A pre-held hand gesture and an equal master tuning give the same speaking
// string the same propagation ratio. Isolate one string and lengthen its
// non-speaking tail so none of that tail's differently damped reflections
// returns during the first 10 ms. This is an excitation contract, not a fit
// to a recording. Before the fix the hand's first trip stayed at open pitch:
// +1/+2 semitones differed by 3.2/4.7 dB relative error from master tuning.
void checkHeldGestureAttack()
{
    auto engine = std::make_unique<acukoto::AcukotoEngine>();
    engine->prepare(48000.0);
    auto isolated = acukoto::kotoHirajoshi;
    isolated.stringCount = 1;
    isolated.body.stringSpan = 4.0;
    engine->setInstrument(isolated);
    engine->setTensionModulation(false);
    const auto attack = [&] (double hand, double tune, int note = 50)
    {
        auto controls = acukoto::Performer::defaultControls(0);
        controls.handPress = hand;
        controls.pitchBend = tune;
        controls.room = 0.0;
        controls.sympathy = 0.0;
        engine->setControls(controls);
        engine->reset();
        engine->noteOn(note, 0.7f);
        std::vector<float> left(480), right(480);
        engine->process(left.data(), right.data(), 480);
        left.insert(left.end(), right.begin(), right.end());
        return left;
    };
    for (const bool modulation : { false, true })
    {
        engine->setTensionModulation(modulation);
        for (const double interval : { -1.0, 1.0, 2.0 })
        {
            const auto hand = attack(interval, 0.0), tune = attack(0.0, interval);
            check(hand == tune, "a pre-held hand gesture's first trip differs from its propagation pitch", interval);
        }
    }
    // Mid-control-period too, while the engine is already active (5 samples in,
    // controlCountdown 11): a newly pressed pluck must set its delay lines and
    // running-energy period at once rather than waiting for the next control
    // tick.
    const auto activeAttack = [&] (double hand, double tune, int note)
    {
        auto controls = acukoto::Performer::defaultControls(0);
        controls.handPress = hand;
        controls.pitchBend = tune;
        controls.room = 0.0;
        controls.sympathy = 0.0;
        engine->setControls(controls);
        engine->reset();
        // Wake the engine on a moved-ji pitch so noteOn(note) below calls
        // applyPitch() back to the open string mid-control-period.
        engine->noteOn(48, 0.2f);
        std::vector<float> warmLeft(5), warmRight(5);
        engine->process(warmLeft.data(), warmRight.data(), 5);
        engine->noteOn(note, 0.7f);
        std::vector<float> left(480), right(480);
        engine->process(left.data(), right.data(), 480);
        left.insert(left.end(), right.begin(), right.end());
        return left;
    };
    engine->setTensionModulation(false);
    for (const double interval : { -1.0, 1.0, 2.0 })
    {
        const auto hand = activeAttack(interval, 0.0, 50), tune = activeAttack(0.0, interval, 50);
        check(hand == tune, "a non-idle pre-held hand gesture waits for the next control tick", interval);
    }
    // A key's automatic oshide has the same initial-period contract, and it
    // lands on the key's pitch whatever the string's tuning: tuned 11.3
    // cents flat, as E-flat 4 is, the string is pressed 11.3 cents past the
    // interval. Unlike the wheel it also has hand-force variation, so allow
    // 10% RMS error (the fixed engine gives 1-3%, the open-period regression
    // over 100%). This is deliberately not bitwise.
    isolated.strings[0].cents = -11.3;
    // The pressed keys' touches level them in the full scale (0.23.0), which
    // would scale the pressed pluck against the bent one: this compares the
    // first trip's period alone, so both are plucked at the string's touch.
    isolated.keyTouch.fill(1.0f);
    engine->setInstrument(isolated);
    for (const int step : { 1, 2 })
    {
        const auto pressed = attack(0.0, 0.0, 50 + step), tune = attack(0.0, step + 0.113);
        double error = 0.0, energy = 0.0;
        for (std::size_t i = 0; i < tune.size(); ++i)
        {
            const double difference = pressed[i] - tune[i];
            error += difference * difference;
            energy += static_cast<double>(tune[i]) * tune[i];
        }
        check(energy > 0.0 && error < 0.01 * energy,
              "an automatic oshide's first trip differs from its propagation pitch", std::sqrt(error / energy));
    }
}

// The twelve keys under the lowest string are a hand on the body
// (AcukotoEngine::strike); those further down play techniques, and alone,
// with no string played, only the two glissandi sound.
// Release is the playing hand on a let-go string: it takes the whole
// stretch it plucked at the control's rate, an amplitude time constant of
// 0.03 x 200^Release s. Half a second after key-up, at Release 0.5 and 0.7,
// every string of both tunings stands under the same string held by what
// that rate asks, 10.2 and 3.6 dB, within 1 dB; at Release 0 it has fallen by
// more than the 20 dB a stopping hand is held to (staccato, the thumb's
// rest) 0.15 s after key-up, where the rate alone asks 43 dB and a body mode
// under the string gives some back. From 0.25.4 to 0.25.21 Release was a
// point contact where the tsume had plucked, beside the low partials' nodes:
// D3 fell 8.7 dB at Release 0 and stood 1.8 dB under the held string at 0.5.
void checkRelease()
{
    constexpr int block = 64;
    constexpr double rate = 48000.0;
    auto performer = std::make_unique<acukoto::Performer>();
    performer->prepare(rate);
    std::vector<float> left(block), right(block);
    const auto fall = [&] (int preset, int string, double release, bool keyUp, double seconds)
    {
        performer->setInstrument(preset);
        acukoto::PlayingControls controls = acukoto::Performer::defaultControls(preset);
        controls.release = release;
        controls.sympathy = 0.0;
        performer->setControls(controls);
        performer->reset();
        const int key = performer->engine().instrument().strings[static_cast<std::size_t>(string)].midiNote;
        performer->noteOn(key, 0.7f);
        const int up = static_cast<int>(0.3 * rate) / block, end = up + static_cast<int>(seconds * rate) / block;
        double atKeyUp = 0.0;
        for (int b = 0; b < end; ++b)
        {
            if (b == up)
            {
                atKeyUp = performer->engine().stringEnergy(string);
                if (keyUp)
                    performer->noteOff(key);
            }
            performer->process(left.data(), right.data(), block);
        }
        return 10.0 * std::log10(performer->engine().stringEnergy(string) / atKeyUp);
    };
    const auto asked = [] (double release, double seconds)
    {
        return -20.0 / std::log(10.0) * seconds / (0.03 * std::pow(200.0, release));
    };
    for (int preset = 0; preset < acukoto::Performer::instrumentCount; ++preset)
    {
        double leastStop = 0.0, worstRate = 0.0;
        for (int string = 0; string < 13; ++string)
        {
            const double stop = fall(preset, string, 0.0, true, 0.15);
            leastStop = std::min(-stop, string == 0 ? -stop : leastStop);
            check(stop < -20.0, "Release 0 leaves a string ringing", stop);
            const double held = fall(preset, string, 1.0, false, 0.5);
            for (const double release : { 0.5, 0.7 })
            {
                const double off = fall(preset, string, release, true, 0.5) - held - asked(release, 0.5);
                worstRate = std::abs(off) > std::abs(worstRate) ? off : worstRate;
                check(std::abs(off) < 1.0, "a let-go string does not fall at Release's rate", off);
            }
        }
        std::printf("release, tuning %d: Release 0 takes at least %.1f dB in 0.15 s, and a string strays at most %.2f dB from its rate\n",
                    preset, leastStop, worstRate);
    }
    // The hands keep a latched technique when the tuning changes: staccato,
    // latched on the first tuning, still stops a note of the second by 20 dB
    // in 0.2 s (until 0.25.22 the second tuning began with nothing latched).
    const auto shortNote = [&] (bool latch)
    {
        performer->setInstrument(0);
        performer->setControls(acukoto::Performer::defaultControls(0));
        performer->reset();
        if (latch)
        {
            performer->noteOn(29, 0.7f);
            performer->noteOff(29);
        }
        performer->setInstrument(1);
        performer->noteOn(67, 0.7f);
        for (int b = 0; b < static_cast<int>(0.3 * rate) / block; ++b)
        {
            if (b == static_cast<int>(0.1 * rate) / block)
                performer->noteOff(67);
            performer->process(left.data(), right.data(), block);
        }
        return performer->engine().stringEnergy(6);
    };
    const double ringing = shortNote(false);
    const double stopped = 10.0 * std::log10(shortNote(true) / ringing);
    check(stopped < -20.0, "a latched staccato is lost when the tuning changes", stopped);
}

void checkStrikes(acukoto::Performer& performer)
{
    constexpr double rate = 48000.0;
    constexpr int keyCount = static_cast<int>(acukoto::strikeKeys.size());
    const int lowestString = acukoto::presets[0]->strings[0].midiNote;
    const int firstStruck = lowestString - keyCount;
    for (int key = 21; key < firstStruck; ++key)
    {
        const auto free = render(performer, { { 0.0, key, 0.9f } }, 0.5, { 256 });
        const bool silent = std::all_of(free.begin(), free.end(), [] (float x) { return x == 0.0f; });
        check(silent != (key == 34 || key == 35), "a technique key sounds out of turn", key);
    }
    for (int key = firstStruck; key < lowestString; ++key)
    {
        // Every key sounds, plucks nothing, and splits into blocks alike; a
        // few, across the three hands and surfaces, are followed to silence
        // and compared at two velocities.
        const int offset = key - firstStruck;
        const bool followed = offset == 0 || offset == 3 || offset == 6 || offset == 9 || offset == keyCount - 1;
        const auto loud = render(performer, { { 0.0, key, 0.9f } }, followed ? 3.0 : 0.5, { 256 });
        check(finite(loud), "a strike is not finite", key);
        const double early = rmsDb(loud, rate, 0.0, 0.3);
        check(early > -80.0, "a key under the lowest string is silent", key);
        for (int string = 0; string < performer.engine().instrument().stringCount; ++string)
            check(!performer.engine().stringActivity(string).plucked, "a strike plucks a string", key);
        const auto split = render(performer, { { 0.0, key, 0.9f } }, followed ? 3.0 : 0.5,
                                  { 1, 7, 64, 333, 2, 256, 129 });
        check(loud == split, "a strike depends on the block sizes", key);
        if (!followed)
            continue;
        check(early - rmsDb(loud, rate, 2.0, 3.0) >= 30.0, "a strike does not die away", key);
        const auto soft = render(performer, { { 0.0, key, 0.3f } }, 0.5, { 256 });
        check(early - rmsDb(soft, rate, 0.0, 0.3) >= 10.0, "a harder strike is not louder", key);
    }
    // The body answers differently at different places and to different hands:
    // the same top place under the palm and the knuckle is a different hit.
    const auto palmTop = render(performer, { { 0.0, firstStruck, 0.7f } }, 0.5, { 256 });
    const auto palmSide = render(performer, { { 0.0, firstStruck + 2, 0.7f } }, 0.5, { 256 });
    const auto rapTop = render(performer, { { 0.0, firstStruck + 8, 0.7f } }, 0.5, { 256 });
    check(palmTop != palmSide, "two places on the body sound alike", 0.0);
    check(palmTop != rapTop, "two hands on the body sound alike", 0.0);
}

// The decimator as prepare() builds it, at a 44.1 kHz host, where its
// transition is narrowest. A sine goes in on the left and its cosine on the
// right, so the sum of the two outputs' squares is the gain squared on every
// sample. Measured: 20 kHz passes within 0.001 dB at 2x and 4x, and the fold
// from 24.1 kHz up peaks at -90.9 dB at 2x and -90.8 dB at 4x.
void checkDecimator()
{
    constexpr double host = 44100.0;
    const auto gainDb = [&](int factor, double hz) {
        acukoto::Performer::Decimator decimator;
        acukoto::Performer::DecimatorProfile::Prepare(decimator, factor);
        const double step = protocodus::dsp::math::kTwoPi * hz / (host * factor);
        double power = 0.0;
        constexpr int settle = 64, measured = 1024;
        long n = 0;
        for (int i = 0; i < settle + measured; ++i)
        {
            for (int k = 0; k < factor; ++k, ++n)
                decimator.Push(protocodus::dsp::math::Double2::Of(std::sin(step * n), std::cos(step * n)));
            const auto out = decimator.Output();
            if (i >= settle)
                power += out[0] * out[0] + out[1] * out[1];
        }
        return 10.0 * std::log10(power / measured);
    };
    for (const int factor : { 2, 4 })
    {
        for (const double hz : { 1000.0, 10000.0, 16000.0, 19000.0, 20000.0 })
            check(std::abs(gainDb(factor, hz)) < 0.01, "the decimator is not flat to 20 kHz at 44.1 kHz", gainDb(factor, hz));
        double fold = -400.0;
        for (double hz = host - 20000.0; hz < 0.5 * host * factor; hz += 100.0)
            fold = std::max(fold, gainDb(factor, hz));
        check(fold < -90.0, "the decimator folds into 0-20 kHz at 44.1 kHz", fold);
    }
    // The kernel keeps its 31 host samples of delay at 2x and 4x.
    auto performer = std::make_unique<acukoto::Performer>();
    performer->prepare(host, 1);
    const int direct = performer->latency();
    for (const int factor : { 2, 4 })
    {
        performer->prepare(host, factor);
        check(performer->oversampling() == factor && performer->latency() == direct + 31,
              "oversampling changes the decimator's delay", performer->latency() - direct);
    }
}

} // namespace

int main()
{
    constexpr double rate = 48000.0;
    auto performer = std::make_unique<acukoto::Performer>();
    performer->prepare(rate);
    performer->setControls(acukoto::Performer::defaultControls(0));

    const auto reference = render(*performer, phrase, 4.0, { 256 });
    check(finite(reference), "a non-finite sample at 48 kHz", 0.0);
    check(rmsDb(reference, rate, 0.0, 4.0) > -60.0, "the phrase is silent", rmsDb(reference, rate, 0.0, 4.0));

    const auto again = render(*performer, phrase, 4.0, { 256 });
    check(std::memcmp(reference.data(), again.data(), reference.size() * sizeof(float)) == 0,
          "a second render differs", 0.0);

    // A host may call with any block size, and change it every call.
    const auto split = render(*performer, phrase, 4.0, { 1, 7, 64, 333, 2, 256, 129 });
    double worst = 0.0;
    for (std::size_t i = 0; i < reference.size(); ++i)
        worst = std::max(worst, static_cast<double>(std::abs(reference[i] - split[i])));
    check(worst == 0.0, "the render depends on the block sizes", worst);

    // A pluck dies away: 4-5 s after it, at least 30 dB under its first half
    // second.
    const auto single = render(*performer, { { 0.0, 67, 0.7f } }, 5.0, { 256 });
    const double early = rmsDb(single, rate, 0.0, 0.5), late = rmsDb(single, rate, 4.0, 5.0);
    check(early - late >= 30.0, "a pluck does not die away", early - late);

    // The palm across the strings stops a note sooner.
    acukoto::PlayingControls muted = acukoto::Performer::defaultControls(0);
    muted.mute = 1.0;
    performer->setControls(muted);
    const auto damped = render(*performer, { { 0.0, 67, 0.7f } }, 5.0, { 256 });
    check(rmsDb(damped, rate, 1.0, 2.0) < rmsDb(single, rate, 1.0, 2.0) - 10.0, "the mute does not damp",
          rmsDb(single, rate, 1.0, 2.0) - rmsDb(damped, rate, 1.0, 2.0));

    // A legato step a held string reaches by its press is ato-oshi: the
    // string is pressed, not plucked again. A re-pluck stands far over the
    // ringing string (20.9 dB a second after the first pluck in the
    // listening set, Docs/decisions.md 2026-10-30); the press moves it by
    // well under 3. Legato off, the step is plucked, on E-flat 4 pressed a
    // semitone (15.8 dB over D4 alone when 0.12.0 was made), and D4 rings
    // on unpressed.
    performer->setControls(acukoto::Performer::defaultControls(0));
    const auto ringing = render(*performer, { { 0.0, 62, 0.7f } }, 0.7, { 256 });
    const auto plucked = render(*performer, { { 0.0, 62, 0.7f }, { 0.5, 64, 0.7f } }, 0.7, { 256 });
    check(rmsDb(plucked, rate, 0.5, 0.7) > rmsDb(ringing, rate, 0.5, 0.7) + 3.0, "Legato off, a step is not plucked",
          rmsDb(plucked, rate, 0.5, 0.7) - rmsDb(ringing, rate, 0.5, 0.7));
    check(!performer->engine().stringActivity(4).raised && performer->engine().stringActivity(5).raised,
          "Legato off, a step bends the held string", 0.0);
    acukoto::PlayingControls slurring = acukoto::Performer::defaultControls(0);
    slurring.legato = true;
    performer->setControls(slurring);
    const auto legato = render(*performer, { { 0.0, 62, 0.7f }, { 0.5, 64, 0.7f } }, 0.7, { 256 });
    check(rmsDb(legato, rate, 0.5, 0.7) < rmsDb(ringing, rate, 0.5, 0.7) + 3.0, "a legato step plucks again",
          rmsDb(legato, rate, 0.5, 0.7) - rmsDb(ringing, rate, 0.5, 0.7));
    check(performer->engine().stringActivity(4).raised, "a legato step does not press", 0.0);

    // In a chord, a key a held string's press would reach is plucked as a
    // note of its own: D4 and A4 held, E4 sounds on E-flat 4 pressed a
    // semitone, and D4 stays open.
    render(*performer, { { 0.0, 62, 0.7f }, { 0.0, 69, 0.7f }, { 0.5, 64, 0.7f } }, 0.7, { 256 });
    check(!performer->engine().stringActivity(4).raised, "a chord's note bends a held string", 0.0);
    check(performer->engine().stringActivity(5).raised && performer->engine().stringActivity(5).plucked,
          "a chord's pressed note is not plucked", 0.0);
    performer->setControls(acukoto::Performer::defaultControls(0));

    // The left hand's press (a front end's pitch wheel) raises the last
    // plucked string and lets it go again: G4 pressed a semitone sounds
    // A-flat 4, which no string is tuned to, and back. Held through the next
    // pluck, it leaves G4 for that string, pressed before it is plucked:
    // B-flat 4 sounds B4. Sympathy 0 keeps the other strings still. When
    // 0.12.0 was made the new pitch stood 32 dB over the old, the old 43 dB
    // over the new once let go, and B4 63 dB over B-flat 4. How far the new
    // pitch stands over what is left of the old depends on where the body's
    // modes fall: 0.13.0's arched top moved the wall mode A-flat 4 sat on
    // (416.7 Hz, now 425.9) and put one at 393.1 Hz under the old pitch's
    // remains, and the margin fell to 16.5 dB, the old pitch itself as low as
    // before. Unpressed, the old pitch stands 64 dB over the new, so
    // 10 dB still tells a press from none.
    acukoto::PlayingControls open = acukoto::Performer::defaultControls(0);
    open.sympathy = 0.0;
    acukoto::PlayingControls hand = open;
    hand.handPress = 1.0;
    const auto bent = render(*performer, { { 0.0, 67, 0.7f } }, 1.5, { 256 },
                             { { 0.0, open }, { 0.3, hand }, { 0.9, open } });
    const double up = peakDb(bent, rate, 0.5, 0.9, 415.3, 0.01) - peakDb(bent, rate, 0.5, 0.9, 392.0, 0.01);
    check(up > 10.0, "the hand's press does not raise the last string", up);
    const double down = peakDb(bent, rate, 1.1, 1.5, 392.0, 0.01) - peakDb(bent, rate, 1.1, 1.5, 415.3, 0.01);
    check(down > 20.0, "the hand's press does not let go", down);
    const auto moved = render(*performer, { { 0.0, 67, 0.7f }, { 0.3, 70, 0.7f } }, 0.8, { 256 },
                              { { 0.0, hand } });
    check(performer->engine().stringActivity(8).raised && !performer->engine().stringActivity(6).raised,
          "the hand's press does not move to the next string", 0.0);
    const double next = peakDb(moved, rate, 0.4, 0.8, 493.9, 0.01) - peakDb(moved, rate, 0.4, 0.8, 466.2, 0.01);
    check(next > 20.0, "the next string is not pressed before its pluck", next);

    // Hiki-iro lowers a ringing middle string, then releases it to its open
    // pitch. It acts only on the last plucked string, over another held note.
    // The return and transfer use the same smoothing/contact state as a
    // press; neither should leave a silent control or a stuck hand behind.
    acukoto::PlayingControls pull = open;
    pull.handPress = -1.0;
    const auto lowered = render(*performer, { { 0.0, 62, 0.7f }, { 0.1, 67, 0.7f } }, 1.5, { 256 },
                                { { 0.0, open }, { 0.3, pull }, { 0.9, open } });
    const double falling = peakDb(lowered, rate, 0.5, 0.9, 370.0, 0.01)
                         - peakDb(lowered, rate, 0.5, 0.9, 392.0, 0.01);
    check(falling > 10.0, "hiki-iro does not lower the last string", falling);
    const double returnPitch = peakDb(lowered, rate, 1.1, 1.5, 392.0, 0.01)
                             - peakDb(lowered, rate, 1.1, 1.5, 370.0, 0.01);
    check(returnPitch > 10.0, "hiki-iro does not return to the open pitch", returnPitch);
    const double heldPitch = peakDb(lowered, rate, 0.5, 0.9, 294.1, 0.01)
                           - peakDb(lowered, rate, 0.5, 0.9, 277.6, 0.01);
    check(heldPitch > 10.0, "hiki-iro bends an unselected held string", heldPitch);
    const auto pulledNext = render(*performer, { { 0.0, 67, 0.7f }, { 0.3, 70, 0.7f } }, 0.8, { 256 },
                                   { { 0.0, pull } });
    check(performer->engine().stringActivity(8).raised && !performer->engine().stringActivity(6).raised,
          "a downward hand gesture does not transfer to the next string", 0.0);
    const double nextPull = peakDb(pulledNext, rate, 0.4, 0.8, 440.0, 0.01)
                         - peakDb(pulledNext, rate, 0.4, 0.8, 466.2, 0.01);
    check(nextPull > 10.0, "the next string is not lowered before its pluck", nextPull);
    const auto pulledAgain = render(*performer, { { 0.0, 67, 0.7f }, { 0.3, 70, 0.7f } }, 0.8,
                                    { 1, 7, 64, 333, 2, 256, 129 }, { { 0.0, pull } });
    check(pulledNext == pulledAgain, "a held downward gesture changes after reset or with block sizes", 0.0);
    for (const double invalid : { std::numeric_limits<double>::quiet_NaN(),
                                  std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity() })
    {
        auto unsafe = pull;
        unsafe.handPress = invalid;
        performer->setControls(unsafe);
        check(performer->engine().controls().handPress == 0.0,
              "a nonfinite hand gesture does not return to neutral", invalid);
    }
    checkHeldGestureAttack();
    performer->setControls(acukoto::Performer::defaultControls(0));

    // A pressed note keeps its pitch after its key-up while it rings (E4,
    // E-flat 4 pressed a semitone, up after 0.2 s), and the hand leaves the
    // string once the palm has stopped it.
    // Three seconds on, the string is still clearly heard (0.11.0 let the
    // press go 1.25 s after the key-up, about 32 dB down, and Recon heard
    // the drop).
    render(*performer, { { 0.0, 64, 0.7f }, { 0.2, 64, 0.0f } }, 3.2, { 256 });
    check(performer->engine().stringActivity(5).raised, "a key-up lets a ringing press go", 0.0);
    acukoto::PlayingControls palm = acukoto::Performer::defaultControls(0);
    palm.mute = 1.0;
    performer->setControls(palm);
    render(*performer, { { 0.0, 64, 0.7f }, { 0.2, 64, 0.0f } }, 2.0, { 256 });
    check(!performer->engine().stringActivity(5).raised, "a press outlasts its stopped string", 0.0);
    performer->setControls(acukoto::Performer::defaultControls(0));

    // A chord's pressed note leaves a string another key holds when the
    // next one down will do: with G4 and E-flat 4 held, E4 sounds on D4
    // pressed a whole tone, and E-flat 4 rings on unpressed.
    render(*performer, { { 0.0, 67, 0.7f }, { 0.0, 63, 0.7f }, { 0.5, 64, 0.7f } }, 0.7, { 256 });
    check(performer->engine().stringActivity(4).raised && performer->engine().stringActivity(4).plucked,
          "a chord's E4 is not D4 pressed", 0.0);
    check(!performer->engine().stringActivity(5).raised && performer->engine().stringActivity(5).held,
          "a chord's E4 takes a held E-flat 4", 0.0);

    // A pressed note struck again while its key is down, or the pedal holds
    // it, is plucked again on the string that sounds it: E4 twice stays on
    // E-flat 4 pressed a semitone, and D4 stays open (until 0.25.1 the second
    // E4 took D4 pressed a whole tone and both strings sounded it).
    render(*performer, { { 0.0, 64, 0.7f }, { 0.5, 64, 0.7f } }, 0.7, { 256 });
    check(performer->engine().stringActivity(5).raised && performer->engine().stringActivity(5).plucked,
          "a repeated pressed note leaves its string", 0.0);
    check(!performer->engine().stringActivity(4).raised && !performer->engine().stringActivity(4).plucked,
          "a repeated pressed note takes a second string", 0.0);
    performer->setSustain(true);
    render(*performer, { { 0.0, 64, 0.7f }, { 0.2, 64, 0.0f }, { 0.5, 64, 0.7f } }, 0.7, { 256 });
    check(!performer->engine().stringActivity(4).plucked, "a repeated pedalled pressed note takes a second string", 0.0);
    performer->setSustain(false);

    // A key struck again before its key-up (two overlapping notes of one
    // pitch) is let go at its last key-up: with the hand stopping a let-go
    // string (Release 0), the first key-up leaves it ringing.
    acukoto::PlayingControls stopping = acukoto::Performer::defaultControls(0);
    stopping.release = 0.0;
    performer->setControls(stopping);
    render(*performer, { { 0.0, 67, 0.7f }, { 0.3, 67, 0.7f }, { 0.35, 67, 0.0f } }, 0.6, { 256 });
    check(performer->engine().stringActivity(6).held, "a key's first key-up lets its second press go", 0.0);
    render(*performer, { { 0.0, 67, 0.7f }, { 0.3, 67, 0.7f }, { 0.35, 67, 0.0f }, { 0.5, 67, 0.0f } }, 0.6, { 256 });
    check(!performer->engine().stringActivity(6).held, "a key's last key-up does not let it go", 0.0);

    // Sympathy 0 rests every string nobody plays along its whole length.
    // A D4 pressed up a whole tone by ato-oshi once had the stretch beyond
    // G5's ji, its second partial at D4's pitch, ringing on at D4 10 dB over
    // the pressed note 0.4-0.8 s after the press; resting, it falls under
    // the pressed note by more than 20 dB (22 when 0.11.2 was made).
    acukoto::PlayingControls resting = slurring;
    resting.sympathy = 0.0;
    performer->setControls(resting);
    const auto pressed = render(*performer, { { 0.0, 62, 0.7f }, { 0.4, 64, 0.7f } }, 1.2, { 256 });
    const double old = peakDb(pressed, rate, 0.8, 1.2, 294.1, 0.006), now = peakDb(pressed, rate, 0.8, 1.2, 330.0, 0.01);
    check(old < now - 20.0, "a resting string beyond its ji rings at a pressed note's old pitch", old - now);
    performer->setControls(acukoto::Performer::defaultControls(0));

    // The thumb, its stroke over, rests on the next string down and damps it
    // (Kikuchi): G3 let go and ringing, A3 plucked 0.3 s later takes G3's
    // string down by more than 20 dB in the next 0.3 s against G3 alone; with
    // G3's key still down, the thumb leaves it ringing (within 3 dB).
    {
        const auto& engine = performer->engine();
        render(*performer, { { 0.0, 55, 0.7f }, { 0.1, 55, 0.0f } }, 0.6, { 256 });
        const double alone = engine.stringEnergy(1);
        render(*performer, { { 0.0, 55, 0.7f }, { 0.1, 55, 0.0f }, { 0.3, 57, 0.7f }, { 0.4, 57, 0.0f } }, 0.6, { 256 });
        const double rested = engine.stringEnergy(1);
        render(*performer, { { 0.0, 55, 0.7f }, { 0.3, 57, 0.7f }, { 0.4, 57, 0.0f } }, 0.6, { 256 });
        const double held = engine.stringEnergy(1);
        const double restDb = 10.0 * std::log10(rested / alone), heldDb = 10.0 * std::log10(held / alone);
        std::printf("thumb rest: %.1f dB, held %.1f dB\n", restDb, heldDb);
        check(restDb < -20.0, "the thumb's rest stroke does not damp the string below", restDb);
        check(std::abs(heldDb) < 3.0, "the thumb's rest stroke damps a held string", heldDb);
        // A chord's lower note is the fingers': the thumb's rest under it
        // would stop the string below, here held by no key.
        render(*performer, { { 0.0, 55, 0.7f }, { 0.1, 55, 0.0f }, { 0.3, 58, 0.7f }, { 0.3, 62, 0.7f } }, 0.6, { 256 });
        check(10.0 * std::log10(engine.stringEnergy(1) / alone) > -3.0, "a chord's lower note rests on the string below",
              10.0 * std::log10(engine.stringEnergy(1) / alone));

        // Two neighbouring strings at one moment are one stroke (kakite): the
        // nearer one sounds once the finger has crossed to it, 8.7 ms on at
        // velocity 0.7, in whichever block that falls.
        render(*performer, { { 0.0, 62, 0.7f }, { 0.0, 63, 0.7f } }, 0.004, { 64 });
        check(engine.stringActivity(4).plucked && !engine.stringActivity(5).plucked,
              "a stroke across two strings reaches both at once", 0.0);
        render(*performer, { { 0.0, 62, 0.7f }, { 0.0, 63, 0.7f } }, 0.02, { 64 });
        check(engine.stringActivity(5).plucked, "a stroke across two strings does not reach the second", 0.0);
        const auto stroke = render(*performer, { { 0.0, 62, 0.7f }, { 0.0, 63, 0.7f }, { 0.002, 63, 0.0f } }, 0.5,
                                   { 256 });
        const auto strokeSplit = render(*performer, { { 0.0, 62, 0.7f }, { 0.0, 63, 0.7f }, { 0.002, 63, 0.0f } }, 0.5,
                                        { 5, 3, 77 });
        check(stroke == strokeSplit, "a stroke across two strings depends on the block sizes", 0.0);
        check(!engine.stringActivity(5).held, "a key let go before its stroke reaches it stays held", 0.0);
    }

    // A repeated note keeps the hand's deviations close (repeatMemory): G4
    // eight times 0.3 s apart varies its force far less than G4 plucked
    // between A4s, where the hand moves every time.
    {
        const auto& engine = performer->engine();
        const auto spread = [&] (bool alternate)
        {
            std::vector<double> forces;
            for (int count = 1; count <= 8; ++count)
            {
                std::vector<Note> notes;
                for (int k = 0; k < count; ++k)
                {
                    if (alternate)
                        notes.push_back({ 0.3 * k + 0.15, 69, 0.7f });
                    notes.push_back({ 0.3 * k, 67, 0.7f });
                }
                std::sort(notes.begin(), notes.end(), [] (const Note& a, const Note& b) { return a.seconds < b.seconds; });
                if (alternate)
                    notes.pop_back();  // end on G4
                render(*performer, notes, 0.3 * (count - 1) + 0.01, { 256 });
                forces.push_back(std::log(engine.lastPluck().force));
            }
            double mean = 0.0, square = 0.0;
            for (double f : forces)
                mean += f / 8.0;
            for (double f : forces)
                square += (f - mean) * (f - mean) / 7.0;
            return std::sqrt(square);
        };
        const double repeated = spread(false), alternated = spread(true);
        std::printf("repeated notes: force spread %.3f repeated, %.3f between other notes\n", repeated, alternated);
        check(repeated < 0.06, "a repeated note's force scatters as freely as a moving hand's", repeated);
        check(alternated > 0.07, "plucks between other notes keep one force", alternated);
    }

    // A touch is force (StringSpec::touch, keyTouch), and a harder pluck
    // slips off the tsume faster, as the displacement^1.2: on every key at
    // one velocity the release time times the force^1.2 is the same but for
    // the release's own 18.5% scatter, here over ten plucks each made after
    // another string's. Until 0.25.11 the release followed the velocity
    // alone and the product went as the touch^1.2: 1.4 in its logarithm
    // between C-sharp 5 (touch 0.58) and F-sharp 7 (1.85).
    {
        const auto& engine = performer->engine();
        const auto slip = [&] (int key)
        {
            constexpr int plucks = 10;
            double mean = 0.0;
            for (int count = 1; count <= plucks; ++count)
            {
                std::vector<Note> notes;
                for (int k = 0; k < count; ++k)
                {
                    notes.push_back({ 0.1 * k, 50, 0.4f });
                    notes.push_back({ 0.1 * k + 0.05, key, 0.4f });
                }
                render(*performer, notes, 0.1 * count, { 256 });
                const auto pluck = engine.lastPluck();
                mean += (std::log(pluck.release) + 1.2 * std::log(pluck.force)) / plucks;
            }
            return mean;
        };
        const double light = slip(73), own = slip(74), heavy = slip(102);
        std::printf("release x force^1.2, log: C#5 %.3f, D5 %.3f, F#7 %.3f\n", light, own, heavy);
        check(std::abs(heavy - light) < 0.3, "a key plucked harder for its touch slips off no faster", heavy - light);
        check(std::abs(own - light) < 0.3, "a string's own note and a pressed one slip off by different laws", own - light);
    }

    // The techniques on the free keys A0 to C-sharp 2 (AcukotoEngine.cpp,
    // TechniqueKey), each against what it is measured or derived to do.
    {
        const auto& engine = performer->engine();
        // The key latched, then the notes 10 ms on.
        const auto latched = [] (int key, std::vector<Note> notes)
        {
            for (Note& n : notes)
                n.seconds += 0.01;
            notes.insert(notes.begin(), { 0.0, key, 0.5f });
            return notes;
        };
        const std::vector<Note> g4 { { 0.0, 67, 0.7f } };
        const auto plain = render(*performer, g4, 0.6, { 256 });
        // A key latched twice is let go again.
        check(render(*performer, { { 0.0, 21, 0.5f }, { 0.0, 21, 0.5f }, { 0.0, 67, 0.7f } }, 0.6, { 256 }) == plain,
              "a technique latched twice stays latched", 0.0);
        // Harmonics: the octave alone, the fundamental's antinode touched
        // (28 to 40 dB down when measured).
        const auto harmonic = render(*performer, latched(27, g4), 0.6, { 256 });
        const double h1 = peakDb(harmonic, rate, 0.1, 0.5, 392.0, 0.01), h2 = peakDb(harmonic, rate, 0.1, 0.5, 784.0, 0.01);
        std::printf("harmonic: fundamental %.1f dB under the octave\n", h2 - h1);
        check(h1 < h2 - 20.0, "a harmonic keeps its fundamental", h1 - h2);
        // A finger on the ji takes the highs and leaves the fundamental: the
        // muted notes of Example 3.18 are 15-20 dB darker 0.1-0.3 s on.
        const auto muted = render(*performer, latched(28, g4), 0.6, { 256 });
        const double plainTilt = peakDb(plain, rate, 0.1, 0.3, 1960.0, 0.01) - peakDb(plain, rate, 0.1, 0.3, 392.0, 0.01);
        const double mutedTilt = peakDb(muted, rate, 0.1, 0.3, 1960.0, 0.01) - peakDb(muted, rate, 0.1, 0.3, 392.0, 0.01);
        const double fundamental = peakDb(muted, rate, 0.1, 0.3, 392.0, 0.003) - peakDb(plain, rate, 0.1, 0.3, 392.0, 0.003);
        std::printf("mute: fifth partial %.1f dB against unmuted, fundamental %.1f dB\n",
                    mutedTilt - plainTilt, fundamental);
        check(mutedTilt < plainTilt - 10.0, "a finger on the ji leaves the highs", mutedTilt - plainTilt);
        check(fundamental > -6.0, "a finger on the ji takes the fundamental", fundamental);
        // Oshi-awase: B-flat 3's note on its own string and on A3 pressed up
        // to it, both plucked.
        render(*performer, latched(30, { { 0.0, 58, 0.7f } }), 0.1, { 256 });
        check(engine.stringActivity(2).plucked && engine.stringActivity(2).raised && engine.stringActivity(3).plucked,
              "oshi-awase plays one string", 0.0);
        // Oshi-hanashi: B4, B-flat 4 pressed a semitone, let go to B-flat 4.
        const auto hanashi = render(*performer, { { 0.0, 71, 0.8f }, { 0.2, 33, 0.6f } }, 1.6, { 256 });
        const double open = peakDb(hanashi, rate, 1.25, 1.6, 465.0, 0.005), pushed = peakDb(hanashi, rate, 1.25, 1.6, 493.9, 0.005);
        check(open > pushed + 20.0 && !engine.stringActivity(8).raised, "oshi-hanashi keeps the press", open - pushed);
        // Yuri sways the press while its key is held, then lets it back.
        render(*performer, { { 0.0, 67, 0.7f }, { 0.1, 32, 0.6f } }, 0.4, { 256 });
        check(engine.stringActivity(6).raised, "yuri does not press", 0.0);
        // Repeated tsuki-iro gestures mid-rise sway around the note's own press
        // rather than ratcheting off the temporary peak, and let an open string
        // back to unpressed once the gesture settles.
        const auto repeatedTsuki = render(*performer,
                                          { { 0.0, 67, 0.8f }, { 0.08, 31, 0.7f }, { 0.10, 31, 0.7f }, { 0.12, 31, 0.7f } },
                                          0.65, { 256 });
        const double settledG4 = peakDb(repeatedTsuki, rate, 0.35, 0.65, 392.0, 0.008);
        const double ratchetedBb4 = peakDb(repeatedTsuki, rate, 0.35, 0.65, 466.2, 0.008);
        check(!engine.stringActivity(6).raised && settledG4 > ratchetedBb4 + 25.0,
              "repeated tsuki-iro ratchets or leaves an open string pressed", settledG4 - ratchetedBb4);
        // Playing a new note on a swaying string cancels the old sway instead of
        // letting a later sway tick bend the new note back to the old base.
        const auto newNoteCancelsSway = render(*performer,
                                               { { 0.0, 70, 0.7f }, { 0.05, 32, 0.6f }, { 0.10, 70, 0.0f }, { 0.12, 71, 0.8f } },
                                               0.9, { 256 });
        const auto plainB4 = render(*performer,
                                    { { 0.0, 70, 0.7f }, { 0.10, 70, 0.0f }, { 0.12, 71, 0.8f } },
                                    0.9, { 256 });
        const double swayCancelledDiff = std::abs(peakDb(newNoteCancelsSway, rate, 0.5, 0.9, 493.9, 0.004)
                                                  - peakDb(plainB4, rate, 0.5, 0.9, 493.9, 0.004));
        check(engine.stringActivity(8).raised && swayCancelledDiff < 2.0,
              "an active sway overwrites a new pressed note on the same string", swayCancelledDiff);
        // A 1-string chirashi after a 2-string suri retires the second scrape slot.
        render(*performer, { { 0.0, 67, 0.7f }, { 0.05, 37, 0.6f }, { 0.10, 36, 0.6f } }, 0.30, { 256 });
        check(!engine.stringActivity(5).plucked, "a 1-string chirashi left suri's second string active", 0.0);
        // A glissando plucks every string and holds none.
        render(*performer, { { 0.0, 34, 0.6f } }, 0.8, { 256 });
        bool every = true;
        for (int string = 0; string < engine.stringCount(); ++string)
            every = every && engine.stringActivity(string).plucked && !engine.stringActivity(string).held;
        check(every, "a glissando misses a string or holds one", 0.0);
        // Staccato: the left hand stops the note at key-up, 20 dB in 0.2 s.
        const std::vector<Note> shortNote { { 0.0, 67, 0.7f }, { 0.1, 67, 0.0f } };
        render(*performer, shortNote, 0.3, { 256 });
        const double ringing = engine.stringEnergy(6);
        render(*performer, latched(29, shortNote), 0.3, { 256 });
        check(10.0 * std::log10(engine.stringEnergy(6) / ringing) < -20.0, "staccato rings on",
              10.0 * std::log10(engine.stringEnergy(6) / ringing));
        // Every technique, in whichever blocks: tremolo held then let go, the
        // tsume's back, pizzicato, the three places, a muted harmonic, tsuki-
        // iro, both glissandi and both scrapes.
        const std::vector<Note> all { { 0.0, 22, 0.5f }, { 0.01, 67, 0.7f }, { 0.3, 67, 0.0f }, { 0.31, 21, 0.5f },
                                      { 0.32, 69, 0.7f }, { 0.4, 23, 0.5f }, { 0.41, 70, 0.7f }, { 0.5, 24, 0.5f },
                                      { 0.51, 74, 0.7f }, { 0.6, 25, 0.5f }, { 0.61, 75, 0.7f }, { 0.7, 26, 0.5f },
                                      { 0.71, 79, 0.7f }, { 0.8, 26, 0.5f }, { 0.8, 27, 0.5f }, { 0.8, 28, 0.5f },
                                      { 0.81, 62, 0.7f }, { 0.9, 31, 0.6f }, { 1.0, 34, 0.6f }, { 1.4, 35, 0.6f },
                                      { 1.9, 36, 0.7f }, { 2.0, 37, 0.7f } };
        const auto whole = render(*performer, all, 3.0, { 256 });
        check(finite(whole) && rmsDb(whole, rate, 2.0, 3.0) > -60.0, "the techniques do not sound", 0.0);
        check(render(*performer, all, 3.0, { 7, 64, 129, 1 }) == whole, "the techniques depend on the block sizes", 0.0);
    }

    // Every host rate, with the oversampling a front end offers.
    for (const double hostRate : { 44100.0, 96000.0 })
        for (const int factor : { 1, 2 })
        {
            auto other = std::make_unique<acukoto::Performer>();
            other->prepare(hostRate, factor);
            other->setControls(acukoto::Performer::defaultControls(1));
            other->setInstrument(1);
            const auto out = render(*other, phrase, 3.5, { 256 });
            check(finite(out), "a non-finite sample", hostRate);
            check(rmsDb(out, hostRate, 0.0, 3.5) > -60.0, "silent at this rate", hostRate);
            if (hostRate == 96000.0 && factor == 2)
            {
                // 192 kHz internally: the lowest note lowered by the allowed
                // octave master tune plus a half-tone hand gesture. Until
                // 0.17.0 that was A0's moved ji, about 14,800 delay cells;
                // the old 8192-cell scratch wave wrote past its allocation
                // (ASan), and even master -2 plus hand -1 overran it. The
                // lowest string, D3, now needs about 2,600, with the
                // buffers' size unchanged. Re-pluck while the first trip is
                // pending too.
                auto lowest = acukoto::Performer::defaultControls(1);
                lowest.pitchBend = -12.0;
                lowest.handPress = -1.0;
                auto neutral = lowest;
                neutral.pitchBend = neutral.handPress = 0.0;
                const auto extreme = render(*other, { { 0.0, 50, 0.1f }, { 0.04, 50, 0.1f } }, 0.25,
                                             { 1, 7, 64, 333, 2, 256, 129 },
                                             { { 0.0, lowest }, { 0.14, neutral } });
                check(finite(extreme), "the lowest downward gesture is not finite at 192 kHz", 0.0);
                check(rmsDb(extreme, hostRate, 0.0, 0.25) > -100.0,
                      "the lowest downward gesture is silent at 192 kHz", rmsDb(extreme, hostRate, 0.0, 0.25));
            }
        }

    // An audio reset leaves nothing of what was played: after a phrase that
    // bends, presses a string (oshide), moves a ji and leaves notes ringing,
    // a reset plays the next phrase sample for sample as a freshly prepared
    // Performer does, in both tunings, at 1x and 2x, with the room heard.
    for (int instrument = 0; instrument < acukoto::Performer::instrumentCount; ++instrument)
        for (const int oversampling : { 1, 2 })
        {
            const auto phrase = [instrument] (acukoto::Performer& performer, double bend)
            {
                acukoto::PlayingControls controls = acukoto::Performer::defaultControls(instrument);
                controls.room = 1.0;
                controls.pitchBend = bend;
                controls.handPress = bend != 0.0 ? -1.0 : 0.0;
                performer.setControls(controls);
                performer.setInstrument(instrument);
                std::vector<float> out;
                std::vector<float> l(64), r(64);
                for (int block = 0; block < 200; ++block)
                {
                    if (block == 0)
                        for (const int note : { 55, 62, 67, 61 })
                            performer.noteOn(note, 1.0f);
                    if (block == 80)
                    {
                        performer.noteOff(62);
                        performer.noteOn(64, 0.8f);
                    }
                    performer.process(l.data(), r.data(), 64);
                    out.insert(out.end(), l.begin(), l.end());
                    out.insert(out.end(), r.begin(), r.end());
                }
                return out;
            };
            auto fresh = std::make_unique<acukoto::Performer>();
            fresh->prepare(48000.0, oversampling);
            auto played = std::make_unique<acukoto::Performer>();
            played->prepare(48000.0, oversampling);
            phrase(*played, 1.5);
            played->reset();
            const auto a = phrase(*fresh, 0.0), b = phrase(*played, 0.0);
            double worst = 0.0;
            for (std::size_t i = 0; i < a.size(); ++i)
                worst = std::max(worst, static_cast<double>(std::abs(a[i] - b[i])));
            check(a == b, "a reset plays as a fresh instance, sample for sample (largest difference)", worst);
        }

    performer->setControls(acukoto::Performer::defaultControls(0));
    // Sustain held across an instrument switch (and switch back after the fade
    // resets the faded engine) stays held on both engines.
    {
        auto sustainer = std::make_unique<acukoto::Performer>();
        sustainer->prepare(48000.0, 1);
        sustainer->setControls(acukoto::Performer::defaultControls(0));
        sustainer->setSustain(true);
        sustainer->setInstrument(1);
        std::vector<float> l(64), r(64);
        for (int b = 0; b < 30; ++b)
            sustainer->process(l.data(), r.data(), 64);
        sustainer->setInstrument(0);
        for (int b = 0; b < 30; ++b)
            sustainer->process(l.data(), r.data(), 64);
        sustainer->noteOn(62, 0.8f);
        sustainer->process(l.data(), r.data(), 64);
        sustainer->noteOff(62);
        sustainer->process(l.data(), r.data(), 64);
        check(sustainer->engine().stringActivity(4).held,
              "sustain was lost when a faded engine reset across instrument switches", 0.0);
    }
    // A note released after a tuning change must reach the tuning which
    // played it. Revisiting that tuning during its fade used to restore a
    // held string, even though its key had already been released.
    {
        performer->reset();
        performer->setInstrument(0);
        std::array<float, 64> left {}, right {};
        const auto advance = [&] { performer->process(left.data(), right.data(), 64); };
        const auto held = [&] {
            const auto& engine = performer->engine();
            return engine.stringActivity(engine.stringForNote(62)).held;
        };
        performer->noteOn(62, .8f);
        advance();
        performer->setInstrument(1);
        performer->noteOn(62, .8f);
        advance();
        performer->noteOff(62);
        check(held(), "releasing the old tuning must leave the new tuning's press held", 0);
        performer->setInstrument(0);
        check(!held(), "a released string must stay released on return during its fade", 0);
        performer->noteOff(62);
        performer->setInstrument(1);
        check(!held(), "the second key-up must reach the remaining tuning", 0);

        performer->noteOn(62, .8f);
        performer->setInstrument(0);
        for (int batch = 0; batch < 32; ++batch)
            advance();
        performer->setInstrument(1);
        performer->noteOn(62, .8f);
        performer->noteOff(62);
        check(held(), "a faded press must not let go of a fresh press on the same tuning", 0);
        performer->noteOff(62);
        check(!held(), "the fresh press releases on its own key-up", 0);

        performer->reset();
        performer->noteOn(106, .5f);
        performer->noteOn(108, .5f);  // moves the same string to a different pitch
        performer->noteOn(106, .5f);
        performer->noteOff(108);
        performer->noteOff(106);
        const int upper = performer->engine().stringCount() - 1;
        check(performer->engine().stringActivity(upper).held,
              "an old release must not damp the reacquired upper string", 0);
        performer->noteOff(106);
        check(!performer->engine().stringActivity(upper).held,
              "the reacquired upper string releases on its own key-up", 0);

        // At the first sample of a reversal, the string's gain is the same
        // as if its fade had continued. Compare after the limiter delay.
        auto controls = acukoto::Performer::defaultControls(0);
        controls.volume = .05;
        performer->setControls(controls);
        const auto atReversal = [&](bool reverse) {
            performer->setInstrument(0);
            performer->reset();
            performer->noteOn(62, .8f);
            for (int batch = 0; batch < 48; ++batch)
                advance();
            performer->setInstrument(1);
            for (int batch = 0; batch < 11; ++batch)
                advance();
            if (reverse)
                performer->setInstrument(0);
            std::array<float, 256> l {}, r {};
            performer->process(l.data(), r.data(), 256);
            return l[static_cast<std::size_t>(performer->latency())];
        };
        const float continuing = atReversal(false), reversed = atReversal(true);
        check(continuing != 0 && continuing == reversed,
              "reversing a fade must not jump at the switch sample", reversed - continuing);
        performer->setControls(acukoto::Performer::defaultControls(0));
    }
    checkStrikes(*performer);
    checkRelease();
    checkDecimator();

    // Universal G-1 (19) sustain toggle and G#-1 (20) momentary damp choke.
    {
        auto p = std::make_unique<acukoto::Performer>();
        p->prepare(48000.0);
        const auto blockRms = [&](int blocks)
        {
            std::array<float, 64> l {}, r {};
            double sum = 0.0;
            for (int b = 0; b < blocks; ++b)
            {
                p->process(l.data(), r.data(), 64);
                for (int i = 0; i < 64; ++i)
                    sum += static_cast<double>(l[static_cast<std::size_t>(i)]) * l[static_cast<std::size_t>(i)]
                         + static_cast<double>(r[static_cast<std::size_t>(i)]) * r[static_cast<std::size_t>(i)];
            }
            return std::sqrt(sum / (2.0 * blocks * 64.0));
        };
        p->noteOn(acukoto::Performer::keyswitchSustain, 0.8f);
        p->noteOff(acukoto::Performer::keyswitchSustain);
        p->noteOn(acukoto::Performer::keyswitchDamp, 0.8f);
        p->noteOff(acukoto::Performer::keyswitchDamp);
        check(blockRms(16) == 0.0, "G-1/G#-1 produce silence on a resting koto", 0.0);
        check(p->isSustainActive() && !p->isDampActive(), "G-1 held sustain after key-up", 0.0);

        p->noteOn(50, 0.8f);
        p->noteOn(57, 0.8f);
        p->noteOff(50);
        p->noteOff(57);
        const double ringing = blockRms(120);
        check(ringing > 1.0e-3, "sustained koto chord rings", ringing);

        p->noteOn(acukoto::Performer::keyswitchDamp, 0.8f);
        blockRms(120);
        const double damped = blockRms(40);
        check(p->isDampActive() && damped < ringing * 0.05, "G#-1 damped sustained koto strings", damped);

        p->noteOff(acukoto::Performer::keyswitchDamp);
        p->noteOn(50, 0.8f);
        const double openAfter = blockRms(120);
        check(!p->isDampActive() && openAfter > ringing * 0.25, "releasing G#-1 lifted the hand", openAfter);
    }

    if (failures == 0)
        std::printf("Acukoto.Engine: deterministic, block-size invariant, finite at every rate, decays, mutes, slurs with Legato, presses and lowers by hand, aligns pressed attacks, holds presses, shares chords, counts keys, rests sympathy, strikes the body below the strings, lets go at Release's rate, keeps its latches across tunings and decimates flat to 20 kHz\n");
    return failures == 0 ? 0 : 1;
}
