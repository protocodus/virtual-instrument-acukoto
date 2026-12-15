// Compare the paired SIMD loop directly with its scalar lane-by-lane path.
// Physical coefficients are shared by the two polarisations, as designPlanes,
// updateDamping and pluck require; their delay, wave and filter history differ.
// Exact bits are required: this optimization preserves each lane's operation
// order, including pending-pluck consumption and damping ramp endpoints.
// Include the implementation only in this test to reach the private LoopPair;
// no test hooks or diagnostic work enter the shipping engine.
#include "EngineTestImplementation.h"
#include "DSP/AcukotoPresets.h"

#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>

// AcukotoEngine keeps its state private, and its type with it; this is the
// friend it names for its tests.
namespace acukoto
{
struct AcukotoEngineTestAccess
{
    static auto& state(AcukotoEngine& engine) { return *engine.state_; }
};
}

namespace
{
int failures = 0;

template <typename T>
bool same(const T& a, const T& b)
{
    return std::memcmp(&a, &b, sizeof(T)) == 0;
}

template <typename Loss>
bool sameLoss(const Loss& a, const Loss& b)
{
    return a.active == b.active
        && same(a.previousInput, b.previousInput)
        && same(a.previousDifference, b.previousDifference)
        && same(a.u1, b.u1) && same(a.u2, b.u2);
}

bool samePairHistory(const acukoto::LoopPair& a, const acukoto::LoopCold& coldA,
                     const acukoto::LoopPair& b, const acukoto::LoopCold& coldB)
{
    bool ok = a.write == b.write
        && a.whole == b.whole
        && a.firstOrderMask == b.firstOrderMask
        && a.pendingAhead == b.pendingAhead
        && same(coldA.fraction, coldB.fraction)
        && same(a.thiranA1, b.thiranA1) && same(a.thiranA2, b.thiranA2)
        && same(a.thiran.x1, b.thiran.x1) && same(a.thiran.x2, b.thiran.x2)
        && same(a.thiran.y1, b.thiran.y1) && same(a.thiran.y2, b.thiran.y2)
        && same(a.last, b.last)
        && same(a.dispersionState, b.dispersionState)
        && sameLoss(a.constantLoss, b.constantLoss)
        && sameLoss(a.bendingLoss, b.bendingLoss)
        && same(a.muteState, b.muteState)
        && same(a.damping.value, b.damping.value)
        && same(a.damping.target, b.damping.target)
        && same(a.damping.step, b.damping.step)
        && a.damping.remaining == b.damping.remaining;
    for (std::size_t k = 0; k < acukoto::dispersionPairs && ok; ++k)
    {
        const auto& fa = a.pairFilters[k];
        const auto& fb = b.pairFilters[k];
        ok = same(fa.x1, fb.x1) && same(fa.x2, fb.x2)
          && same(fa.y1, fb.y1) && same(fa.y2, fb.y2);
    }
    return ok;
}

void seedPair(acukoto::LoopPair& pair, acukoto::LoopRings& rings, acukoto::LoopCold& cold, int configuration)
{
    pair = {};
    rings = {};
    cold = {};
    pair.write = acukoto::delayCapacity - 19;
    cold.loopDelay = { 88.0, 88.0 };
    cold.restLineDelay = { 73.25, 81.875 };
    for (std::size_t i = 0; i < rings.line.size(); ++i)
        for (int lane = 0; lane < 2; ++lane)
            rings.line[i][static_cast<std::size_t>(lane)]
                = static_cast<float>(static_cast<int>((i * 7 + static_cast<std::size_t>(lane) * 13) % 31) - 15) / 512.0f;
    pair.setLineDelay(0, cold.restLineDelay[0], rings, cold);
    pair.setLineDelay(1, cold.restLineDelay[1], rings, cold);
    pair.thiran.x1 = acukoto::Double2::Of(pair.thiran.x1[0] + 1.0 / 128.0, pair.thiran.x1[1] + 2.0 / 128.0);
    pair.thiran.x2 = acukoto::Double2::Of(pair.thiran.x2[0] - 1.0 / 256.0, pair.thiran.x2[1] - 2.0 / 256.0);
    pair.thiran.y1 = acukoto::Double2::Of(1.0 / 1024.0, 2.0 / 1024.0);
    pair.thiran.y2 = acukoto::Double2::Of(-1.0 / 2048.0, -2.0 / 2048.0);
    pair.dispersionStages = configuration == 0 ? 0 : (configuration == 1 ? 1 : acukoto::maxDispersionStages);
    pair.dispersion = acukoto::Double2::Splat(-0.375);
    pair.dispersionPairs = configuration < 2 ? 0 : acukoto::dispersionPairs;
    for (std::size_t i = 0; i < pair.dispersionState.size(); ++i)
        pair.dispersionState[i] = acukoto::Double2::Of((i + 1) / 65536.0, 2.0 * (i + 1) / 65536.0);
    for (std::size_t i = 0; i < pair.pair.size(); ++i)
    {
        pair.pair[i] = { -0.25, 0.125 };
        auto& pf = pair.pairFilters[i];
        pf.x1 = acukoto::Double2::Of((i + 1) / 32768.0, 2.0 * (i + 1) / 32768.0);
        pf.x2 = acukoto::Double2::Of(-(i + 1) / 65536.0, -2.0 * (i + 1) / 65536.0);
        pf.y1 = acukoto::Double2::Of((i + 1) / 65536.0, 2.0 * (i + 1) / 65536.0);
        pf.y2 = acukoto::Double2::Of(-(i + 1) / 131072.0, -2.0 * (i + 1) / 131072.0);
    }
    const auto initLoss = [&](auto& loss, bool active0, bool active1)
    {
        protocodus::dsp::filters::LossSectionDesign d0 {}, d1 {};
        if (active0)
        {
            d0.gain = 1.0 - 0.0625;
            d0.a1 = -0.25;
            d0.a2 = 0.03125;
            d0.n2 = d0.a2 - 0.015625;
        }
        if (active1)
        {
            d1.gain = 1.0 - 0.0625;
            d1.a1 = -0.25;
            d1.a2 = 0.03125;
            d1.n2 = d1.a2 - 0.015625;
        }
        loss.DesignPair(d0, d1);
        loss.previousInput = acukoto::Double2::Of(1.0 / 128.0, 2.0 / 128.0);
        loss.previousDifference = acukoto::Double2::Of(-1.0 / 256.0, -2.0 / 256.0);
        loss.u1 = acukoto::Double2::Of(1.0 / 512.0, 2.0 / 512.0);
        loss.u2 = acukoto::Double2::Of(-1.0 / 1024.0, -2.0 / 1024.0);
    };
    initLoss(pair.constantLoss, configuration != 0, configuration != 0);
    initLoss(pair.bendingLoss, configuration >= 2, configuration >= 2);
    // Also cover asymmetric loss design when one lane is active and the other bypasses.
    if (configuration == 1)
        initLoss(pair.bendingLoss, true, false);
    pair.gain = 0.99609375;
    pair.muteCoefficient = configuration == 3 ? 0.625 : 0.0;
    pair.muteState = acukoto::Double2::Of(1.0 / 256.0, 2.0 / 256.0);
    pair.pendingAhead = { 47, 0 };
    for (int k = 0; k < pair.pendingAhead[0]; ++k)
        rings.pending[0][static_cast<std::size_t>((pair.write + k) & (acukoto::delayCapacity - 1))]
            = static_cast<float>((k % 9) - 4) / 256.0f;
}

void exercise(int configuration, bool shortLines)
{
    // Delay buffers are large; the production engine also keeps them off-stack.
    auto scalar = std::make_unique<acukoto::LoopPair>();
    auto scalarRings = std::make_unique<acukoto::LoopRings>();
    auto scalarCold = std::make_unique<acukoto::LoopCold>();
    auto simd = std::make_unique<acukoto::LoopPair>();
    auto simdRings = std::make_unique<acukoto::LoopRings>();
    auto simdCold = std::make_unique<acukoto::LoopCold>();
    seedPair(*scalar, *scalarRings, *scalarCold, configuration);
    if (shortLines)
    {
        scalar->setLineDelay(0, 1.4, *scalarRings, *scalarCold);
        scalar->setLineDelay(1, 2.1, *scalarRings, *scalarCold);
    }
    *simd = *scalar;
    *simdRings = *scalarRings;
    *simdCold = *scalarCold;
    bool okay = true;
    int sample = 0;
    for (; sample < 1024 && okay; ++sample)
    {
        if (sample == 0 || sample == 199 || sample == 411)
        {
            const double damp = sample == 0 ? 0.375 : 0.9375;
            scalar->setDamping(damp, *scalarCold);
            simd->setDamping(damp, *simdCold);
        }
        if (sample == 93 || sample == 251 || sample == 500)
        {
            for (int lane = 0; lane < 2; ++lane)
            {
                const double d = (lane == 0 ? 73.25 : 81.875) + (sample == 93 ? 0.03125 : (sample == 251 ? 2.5 : -1.25));
                scalar->setLineDelay(lane, d, *scalarRings, *scalarCold);
                simd->setLineDelay(lane, d, *simdRings, *simdCold);
            }
        }
        if (shortLines && sample % 31 == 0)
        {
            for (int lane = 0; lane < 2; ++lane)
            {
                const double d = 1.01 + ((sample / 31 + lane * 3) % 17) * 0.45;
                scalar->setLineDelay(lane, d, *scalarRings, *scalarCold);
                simd->setLineDelay(lane, d, *simdRings, *simdCold);
            }
        }
        if (sample == 137)
        {
            // The other plane receives a new excitation while its partner
            // has already consumed its entire pending wave.
            scalar->pendingAhead[1] = 61;
            simd->pendingAhead[1] = 61;
            for (int k = 0; k < 61; ++k)
            {
                const float val = static_cast<float>((k % 7) - 3) / 512.0f;
                scalarRings->pending[1][static_cast<std::size_t>((scalar->write + k) & (acukoto::delayCapacity - 1))] = val;
                simdRings->pending[1][static_cast<std::size_t>((simd->write + k) & (acukoto::delayCapacity - 1))] = val;
            }
        }
        if (sample == 711)
        {
            scalar->reset(*scalarRings, *scalarCold);
            simd->reset(*simdRings, *simdCold);
        }

        double reference[2] {};
        double actual[2] {};
        scalar->readSlow(*scalarRings, reference[0], reference[1]);
        simd->read(*simdRings, actual[0], actual[1]);
        okay = okay && samePairHistory(*scalar, *scalarCold, *simd, *simdCold);
        double nextScalar[2] {};
        double nextSimd[2] {};
        for (int lane = 0; lane < 2; ++lane)
        {
            okay = okay && std::isfinite(reference[lane]) && same(reference[lane], actual[lane]);
            const double excitation = ((sample * (lane + 3)) % 23 - 11) / 1024.0;
            nextScalar[lane] = 0.5 * reference[lane] + excitation;
            nextSimd[lane] = 0.5 * actual[lane] + excitation;
        }
        scalar->writeSamples(*scalarRings, nextScalar[0], nextScalar[1]);
        simd->writeSamples(*simdRings, nextSimd[0], nextSimd[1]);
    }
    okay = okay && same(scalarRings->line, simdRings->line) && same(scalarRings->pending, simdRings->pending);
    if (!okay)
    {
        std::fprintf(stderr, "FAIL loop pair configuration %d (shortLines=%d) after sample %d\n",
                     configuration, shortLines ? 1 : 0, sample);
        ++failures;
    }
}

void stableShortDelays()
{
    auto pair = std::make_unique<acukoto::LoopPair>();
    auto rings = std::make_unique<acukoto::LoopRings>();
    auto cold = std::make_unique<acukoto::LoopCold>();
    for (double delay : {acukoto::minimumLineDelay, 1.01, 1.2, 1.999999, 2.0, std::nextafter(2.0, 3.0), 2.000001, 2.9, 3.0, std::nextafter(3.0, 4.0), 3.000001,
                         4.0, 5.0, 6.0, 7.999999, 8.0, 8.000001})
    {
        pair->setLineDelay(0, delay, *rings, *cold);
        const bool firstOrder = (pair->firstOrderMask & 1u) != 0;
        const std::complex<double> discriminant = std::sqrt(std::complex<double>(
            pair->thiranA1[0] * pair->thiranA1[0] - 4.0 * pair->thiranA2[0], 0.0));
        const double pole = firstOrder ? std::abs(pair->thiranA1[0])
            : std::max(std::abs((-pair->thiranA1[0] + discriminant) * 0.5),
                       std::abs((-pair->thiranA1[0] - discriminant) * 0.5));
        if (!(pole < 1.0))
        {
            std::fprintf(stderr, "FAIL delay %.9g pole %.17g\n", delay, pole);
            ++failures;
        }
    }
    const auto response = [&] (double delay, double omega)
    {
        pair->setLineDelay(0, delay, *rings, *cold);
        const bool firstOrder = (pair->firstOrderMask & 1u) != 0;
        const auto z = std::polar(1.0, -omega);
        const auto section = firstOrder
            ? (pair->thiranA1[0] + z) / (1.0 + pair->thiranA1[0] * z)
            : (pair->thiranA2[0] + pair->thiranA1[0] * z + z * z)
                / (1.0 + pair->thiranA1[0] * z + pair->thiranA2[0] * z * z);
        return std::pow(z, pair->whole[0]) * section;
    };
    for (double boundary : {2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0})
        for (double omega : {0.2, 1.5, 2.8, 3.0})
        {
            const auto below = response(boundary - 1.0e-7, omega);
            const auto above = response(boundary + 1.0e-7, omega);
            if (std::abs(below - above) > 1.0e-4
                || std::abs(std::abs(below) - 1.0) > 1.0e-10)
            {
                std::fprintf(stderr, "FAIL short-delay phase boundary %.1f omega %.1f\n", boundary, omega);
                ++failures;
            }
        }
}
}

// The waveguide tap uses FloorToInt and the engine uses nearestInt.
// Check both against the standard library at half and whole numbers,
// on either side of each boundary and at both signs.
void libraryIntegers()
{
    const auto same = [] (double x)
    {
        if (protocodus::dsp::math::FloorToInt(x) != static_cast<int>(std::floor(x))
            || acukoto::nearestInt(x) != static_cast<int>(std::lround(x)))
        {
            ++failures;
            std::fprintf(stderr, "FAIL integer of %.17g: floor %d, nearest %d\n", x, protocodus::dsp::math::FloorToInt(x),
                         acukoto::nearestInt(x));
        }
    };
    for (int whole = -20000; whole <= 20000; ++whole)
        for (double offset : { 0.0, 0.25, 0.5, 0.75 })
        {
            const double x = whole + offset;
            for (double sign : { 1.0, -1.0 })
            {
                same(sign * x);
                same(sign * std::nextafter(x, 1.0e9));
                same(sign * std::nextafter(x, -1.0e9));
            }
        }
    std::uint64_t random = 0x9e3779b97f4a7c15ull;
    for (int k = 0; k < 2000000; ++k)
    {
        random = random * 6364136223846793005ull + 1442695040888963407ull;
        same((static_cast<double>(random >> 11) / 9007199254740992.0 - 0.5) * 65536.0);
    }
}

// A string has one length, so its two planes take one line, at rest and at
// every bend: only the ji's pull on each separates their pitches. Until
// 0.25.19 each plane's line cancelled its own reflection lead at the
// fundamental, so beside a body mode the planes stood up to 3.96 cents apart
// in length (G3) and every partial above the fundamental beat between them.
// Both stretches of every string and every moved ji, of every preset.
void planesShareTheirLine()
{
    auto engine = std::make_unique<acukoto::AcukotoEngine>();
    for (const acukoto::InstrumentSpec* instrument : acukoto::presets)
        for (double rate : { 44100.0, 48000.0, 96000.0 })
        {
            engine->prepare(rate);
            engine->setInstrument(*instrument);
            const auto& s = acukoto::AcukotoEngineTestAccess::state(*engine);
            const auto shared = [&] (const std::array<acukoto::LoopDesign, 2>& planes, const char* what, int which)
            {
                if (planes[0].restLineDelay != planes[1].restLineDelay || planes[0].lagCycles != planes[1].lagCycles)
                {
                    ++failures;
                    std::fprintf(stderr, "FAIL %s at %.0f Hz: %s %d's planes take lines %.6f and %.6f samples\n",
                                 instrument->name, rate, what, which, planes[0].restLineDelay, planes[1].restLineDelay);
                }
            };
            for (int index = 0; index < engine->stringCount(); ++index)
            {
                const auto& rings = s.stringRings[static_cast<std::size_t>(index)];
                shared(rings.pitch.planes, "string", index + 1);
                shared(rings.left, "the rest of string", index + 1);
            }
            for (int key = 0; key < 128; ++key)
                if (s.extensionString[static_cast<std::size_t>(key)] >= 0)
                    shared(s.extension[static_cast<std::size_t>(key)].planes, "the moved ji of key", key);
        }
}

int main()
{
    libraryIntegers();
    stableShortDelays();
    planesShareTheirLine();
    for (int configuration = 0; configuration < 4; ++configuration)
        for (bool shortLines : {false, true})
            exercise(configuration, shortLines);
    if (failures == 0)
        std::puts("Acukoto.LoopPair: exact scalar/paired histories, independent delays and pending waves, loss, dispersion, mute, damping ramps, cursor wrap and reset; the library's floors and roundings; every string's two planes on one line");
    return failures == 0 ? 0 : 1;
}
