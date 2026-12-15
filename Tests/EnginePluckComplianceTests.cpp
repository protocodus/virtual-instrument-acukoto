// Engine-level verification that AcukotoEngine::pluck() passes the designed
// stretch inharmonicity B = pi^2 E I / (T L^2) into PluckShape::PickBendingProfile
// for open speaking strokes, moved-ji extension strokes, and left-of-ji (rest)
// strokes, rather than zero or the wrong stretch's B.
//
// Uses EngineTestImplementation.h + AcukotoEngineTestAccess (as BoundedClearTests
// does) to inspect the initial velocity wave written to Loop::pending by
// noteOn() before body modes or dispersion filters shift partial frequencies.
#include "EngineTestImplementation.h"
#include "DSP/AcukotoPresets.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdio>
#include <memory>
#include <vector>

namespace acukoto
{
struct AcukotoEngineTestAccess
{
    static auto& state(AcukotoEngine& engine) { return *engine.state_; }
};
}

namespace
{
constexpr double pi = 3.14159265358979323846;
int failures = 0;

void check(bool okay, const char* message, double value)
{
    if (!okay)
    {
        std::fprintf(stderr, "FAIL %s: %.12g\n", message, value);
        ++failures;
    }
}

template <typename PendingRing>
double partialMagnitude(const PendingRing& pending, int write, double period, int count, int harmonic)
{
    std::complex<double> sum(0.0, 0.0);
    const double omega = 2.0 * pi * harmonic / period;
    for (int k = 0; k < count; ++k)
    {
        const double sample = static_cast<double>(
            pending[(static_cast<std::size_t>(write + k)) & (pending.size() - 1)]);
        const double t0 = static_cast<double>(k);
        const double t1 = std::min(period, static_cast<double>(k + 1));
        const double dt = t1 - t0;
        const double mid = 0.5 * (t0 + t1);
        const double sinc = omega * dt > 0.0 ? std::sin(0.5 * omega * dt) / (0.5 * omega * dt) : 1.0;
        const double angle = omega * mid;
        sum += sample * dt * sinc * std::complex<double>(std::cos(angle), -std::sin(angle));
    }
    return std::abs(sum);
}

void verifyStretch(acukoto::AcukotoEngine& stiff, acukoto::AcukotoEngine& flex,
                   int midiNote, bool leftOfJi, int stringIndex,
                   double expectedB, double otherB, int maxHarmonic, const char* label)
{
    stiff.reset();
    flex.reset();
    if (leftOfJi)
    {
        stiff.noteOn(26, 1.0f);  // D1: leftKey (rest of the string, left of the ji)
        flex.noteOn(26, 1.0f);
    }
    stiff.noteOn(midiNote, 0.8f);
    flex.noteOn(midiNote, 0.8f);

    const auto& stiffState = acukoto::AcukotoEngineTestAccess::state(stiff);
    const auto& flexState = acukoto::AcukotoEngineTestAccess::state(flex);
    const auto& stiffVoice = stiffState.strings[static_cast<std::size_t>(stringIndex)];
    const auto& flexVoice = flexState.strings[static_cast<std::size_t>(stringIndex)];
    const auto& stiffRings = stiffState.stringRings[static_cast<std::size_t>(stringIndex)];
    const auto& flexRings = flexState.stringRings[static_cast<std::size_t>(stringIndex)];
    const auto& stiffLoop = leftOfJi ? stiffVoice.rest : stiffVoice.speaking;
    const auto& flexLoop = leftOfJi ? flexVoice.rest : flexVoice.speaking;
    const auto& stiffPending = (leftOfJi ? stiffRings.rest : stiffRings.speaking).pending[0];
    const auto& flexPending = (leftOfJi ? flexRings.rest : flexRings.speaking).pending[0];
    const auto& stiffCold = leftOfJi ? stiffRings.restCold : stiffRings.speakingCold;

    const int count = stiffLoop.pendingAhead[0];
    const double period = stiffCold.loopDelay[0];
    check(count > 0 && count == flexLoop.pendingAhead[0], label, count);

    const double magFlex1 = partialMagnitude(flexPending, flexLoop.write, period, count, 1);
    double worstError = 0.0;
    double maxOtherDiff = 0.0;
    int checked = 0;
    for (int n = 1; n <= maxHarmonic; ++n)
    {
        const double magStiff = partialMagnitude(stiffPending, stiffLoop.write, period, count, n);
        const double magFlex = partialMagnitude(flexPending, flexLoop.write, period, count, n);
        // Skip harmonics sitting near a pluck-point node where numerical leakage
        // from circular release filtering exceeds the compliance signal.
        if (magFlex <= 0.06 * magFlex1)
            continue;
        ++checked;
        const double ratio = magStiff / magFlex;
        const double expected = 1.0 / (1.0 + expectedB * n * n);
        const double wrong = 1.0 / (1.0 + otherB * n * n);
        const double err = std::abs(ratio - expected);
        worstError = std::max(worstError, err);
        maxOtherDiff = std::max(maxOtherDiff, std::abs(expected - wrong));
        // Pending stores float32 samples and circular release has slight
        // wrap-around leakage over non-integer period; holds within 5e-3.
        check(err < 5.0e-3, label, err);
    }
    check(checked >= 4 && maxOtherDiff > 1.0e-2, label, maxOtherDiff);
    std::printf("  %s: B=%.4g (other=%.4g), worst ratio error %.4g, separation %.4g\n",
                label, expectedB, otherB, worstError, maxOtherDiff);
}
} // namespace

int main()
{
    auto stiff = std::make_unique<acukoto::AcukotoEngine>();
    auto flex = std::make_unique<acukoto::AcukotoEngine>();
    stiff->prepare(96000.0);
    flex->prepare(96000.0);

    acukoto::InstrumentSpec flexSpec = acukoto::kotoHirajoshi;
    flexSpec.material.youngModulus = 0.0;
    stiff->setInstrument(acukoto::kotoHirajoshi);
    flex->setInstrument(flexSpec);

    const auto& stiffState = acukoto::AcukotoEngineTestAccess::state(*stiff);

    // 1. Open speaking stroke on A5 (string 12, B = 4.68e-4 vs 0).
    const double a5B = stiff->stringReport(12).inharmonicity;
    verifyStretch(*stiff, *flex, 81, false, 12, a5B, 0.0, 16, "A5 speaking vs B=0");

    // 2. Moved-ji extension stroke on C8 (key 108 on string 12): uses C8's
    //    short-stretch B (~0.0106), not the open A5 string's B (~4.68e-4).
    const double c8B = stiffState.extension[108].inharmonicity;
    verifyStretch(*stiff, *flex, 108, false, 12, c8B, a5B, 6, "C8 moved-ji vs open A5 B");

    // 3. Left-of-ji stroke on D3 (string 0, leftLength = 0.236 m): uses
    //    voice.leftInharmonicity (~3.74e-4), not speaking B (~1.31e-5).
    const double d3SpeakB = stiff->stringReport(0).inharmonicity;
    const double d3LeftB = stiffState.strings[0].leftInharmonicity;
    verifyStretch(*stiff, *flex, 50, true, 0, d3LeftB, d3SpeakB, 16, "D3 left-of-ji vs speaking B");

    // 4. Short left-of-ji stretch (leftLength = 0.19 m, B_left ~ 5.8e-4 vs B_speak ~ 1.2e-5).
    acukoto::InstrumentSpec shortLeftStiff = acukoto::kotoHirajoshi;
    shortLeftStiff.strings[0].length = shortLeftStiff.body.stringSpan - 0.19;
    acukoto::InstrumentSpec shortLeftFlex = shortLeftStiff;
    shortLeftFlex.material.youngModulus = 0.0;
    stiff->setInstrument(shortLeftStiff);
    flex->setInstrument(shortLeftFlex);
    verifyStretch(*stiff, *flex, 50, true, 0,
                  stiffState.strings[0].leftInharmonicity,
                  stiff->stringReport(0).inharmonicity,
                  12, "short left-of-ji (0.19 m) vs speaking B");

    return failures == 0 ? 0 : 1;
}
