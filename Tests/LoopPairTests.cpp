// Compare the paired SIMD loop directly with its retained scalar reference.
// Physical coefficients are shared by the two polarisations, as designPlanes,
// updateDamping and pluck require; their delay, wave and filter history differ.
// Exact bits are required: this optimization preserves each lane's operation
// order, including pending-pluck consumption and damping ramp endpoints.
// Include the implementation only in this test to reach the private Loop;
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

bool sameLoss(const acukoto::UnitDcSection& a, const acukoto::UnitDcSection& b)
{
    return same(a.previousInput, b.previousInput)
        && same(a.previousDifference, b.previousDifference)
        && same(a.u1, b.u1) && same(a.u2, b.u2);
}

bool sameHistory(const acukoto::Loop& a, const acukoto::Loop& b)
{
    return a.write == b.write && a.whole == b.whole
        && a.firstOrder == b.firstOrder
        && a.pendingAhead == b.pendingAhead
        && same(a.fraction, b.fraction)
        && same(a.thiranA1, b.thiranA1) && same(a.thiranA2, b.thiranA2)
        && same(a.tx1, b.tx1) && same(a.tx2, b.tx2)
        && same(a.ty1, b.ty1) && same(a.ty2, b.ty2)
        && same(a.last, b.last)
        && same(a.dispersionState, b.dispersionState)
        && same(a.pairState, b.pairState)
        && sameLoss(a.constantLoss, b.constantLoss)
        && sameLoss(a.bendingLoss, b.bendingLoss)
        && same(a.muteState, b.muteState)
        && same(a.damping, b.damping)
        && same(a.dampingTarget, b.dampingTarget)
        && same(a.dampingStep, b.dampingStep);
}

void seed(acukoto::Loop& loop, int lane, int configuration)
{
    loop.write = acukoto::delayCapacity - 19;
    loop.loopDelay = 88.0;
    loop.restLineDelay = lane == 0 ? 73.25 : 81.875;
    for (std::size_t i = 0; i < loop.line.size(); ++i)
        loop.line[i] = static_cast<float>(static_cast<int>((i * 7 + lane * 13) % 31) - 15) / 512.0f;
    loop.setLineDelay(loop.restLineDelay);
    loop.tx1 += (lane + 1) / 128.0;
    loop.tx2 -= (lane + 1) / 256.0;
    loop.ty1 = (lane + 1) / 1024.0;
    loop.ty2 = -(lane + 1) / 2048.0;
    loop.dispersionStages = configuration == 0 ? 0 : (configuration == 1 ? 1 : acukoto::maxDispersionStages);
    loop.dispersion = -0.375;
    loop.dispersionPairs = configuration < 2 ? 0 : acukoto::dispersionPairs;
    for (std::size_t i = 0; i < loop.dispersionState.size(); ++i)
        loop.dispersionState[i] = (lane + 1) * (i + 1) / 65536.0;
    for (std::size_t i = 0; i < loop.pair.size(); ++i)
    {
        loop.pair[i] = { -0.25, 0.125 };
        loop.pairState[i] = { (lane + 1) * (i + 1) / 32768.0,
                            -(lane + 1) * static_cast<double>(i + 1) / 65536.0 };
    }
    for (acukoto::UnitDcSection* loss : { &loop.constantLoss, &loop.bendingLoss })
    {
        loss->active = configuration != 0;
        loss->c0 = 0.0625;
        loss->c1 = -0.015625;
        loss->a1 = -0.25;
        loss->a2 = 0.03125;
        loss->previousInput = (lane + 1) / 128.0;
        loss->previousDifference = -(lane + 1) / 256.0;
        loss->u1 = (lane + 1) / 512.0;
        loss->u2 = -(lane + 1) / 1024.0;
    }
    // Also cover one active section while the other bypasses.
    if (configuration == 1)
        loop.bendingLoss.active = false;
    loop.gain = 0.99609375;
    loop.muteCoefficient = configuration == 3 ? 0.625 : 0.0;
    loop.muteState = (lane + 1) / 256.0;
    loop.pendingAhead = lane == 0 ? 47 : 0;
    for (int k = 0; k < loop.pendingAhead; ++k)
        loop.pending[static_cast<std::size_t>((loop.write + k) & (acukoto::delayCapacity - 1))]
            = static_cast<float>((k % 9) - 4) / 256.0f;
}

bool sameLossPair(const acukoto::UnitDcSection& a, const acukoto::UnitDcSection& b,
                  const acukoto::UnitDcPair& pair, std::uint8_t activeMask)
{
    const std::uint8_t expectedMask = static_cast<std::uint8_t>((a.active ? 1u : 0u) | (b.active ? 2u : 0u));
    return activeMask == expectedMask
        && same(a.previousInput, pair.previousInput[0]) && same(b.previousInput, pair.previousInput[1])
        && same(a.previousDifference, pair.previousDifference[0]) && same(b.previousDifference, pair.previousDifference[1])
        && same(a.u1, pair.u1[0]) && same(b.u1, pair.u1[1])
        && same(a.u2, pair.u2[0]) && same(b.u2, pair.u2[1]);
}

bool samePairHistory(const acukoto::Loop& a, const acukoto::Loop& b,
                     const acukoto::LoopPair& pair, const acukoto::LoopCold& cold)
{
    bool ok = a.write == pair.write && b.write == pair.write
        && a.whole == pair.whole[0] && b.whole == pair.whole[1]
        && a.firstOrder == ((pair.firstOrderMask & 1u) != 0)
        && b.firstOrder == ((pair.firstOrderMask & 2u) != 0)
        && a.pendingAhead == pair.pendingAhead[0] && b.pendingAhead == pair.pendingAhead[1]
        && same(a.fraction, cold.fraction[0]) && same(b.fraction, cold.fraction[1])
        && same(a.thiranA1, pair.thiranA1[0]) && same(b.thiranA1, pair.thiranA1[1])
        && same(a.thiranA2, pair.thiranA2[0]) && same(b.thiranA2, pair.thiranA2[1])
        && same(a.tx1, pair.tx1[0]) && same(b.tx1, pair.tx1[1])
        && same(a.tx2, pair.tx2[0]) && same(b.tx2, pair.tx2[1])
        && same(a.ty1, pair.ty1[0]) && same(b.ty1, pair.ty1[1])
        && same(a.ty2, pair.ty2[0]) && same(b.ty2, pair.ty2[1])
        && same(a.last, pair.last[0]) && same(b.last, pair.last[1])
        && sameLossPair(a.constantLoss, b.constantLoss, pair.constantLoss, pair.constantLossMask)
        && sameLossPair(a.bendingLoss, b.bendingLoss, pair.bendingLoss, pair.bendingLossMask)
        && same(a.muteState, pair.muteState[0]) && same(b.muteState, pair.muteState[1])
        && same(a.damping, pair.damping) && same(b.damping, pair.damping)
        && same(a.dampingTarget, pair.dampingTarget) && same(b.dampingTarget, pair.dampingTarget)
        && same(a.dampingStep, pair.dampingStep) && same(b.dampingStep, pair.dampingStep);
    for (std::size_t s = 0; s < acukoto::maxDispersionStages && ok; ++s)
        ok = same(a.dispersionState[s], pair.dispersionState[s][0])
          && same(b.dispersionState[s], pair.dispersionState[s][1]);
    for (std::size_t k = 0; k < acukoto::dispersionPairs && ok; ++k)
        ok = same(a.pairState[k][0], pair.pairState[k][0][0])
          && same(b.pairState[k][0], pair.pairState[k][0][1])
          && same(a.pairState[k][1], pair.pairState[k][1][0])
          && same(b.pairState[k][1], pair.pairState[k][1][1]);
    return ok;
}

void copyToPair(const std::array<acukoto::Loop, 2>& src,
                acukoto::LoopPair& dst, acukoto::LoopRings& rings, acukoto::LoopCold& cold)
{
    dst = {};
    rings = {};
    cold = {};
    dst.write = src[0].write;
    dst.whole = { src[0].whole, src[1].whole };
    dst.pendingAhead = { src[0].pendingAhead, src[1].pendingAhead };
    dst.dispersionStages = src[0].dispersionStages;
    dst.dispersionPairs = src[0].dispersionPairs;
    dst.longest = { src[0].longest, src[1].longest };
    dst.firstOrderMask = static_cast<std::uint8_t>((src[0].firstOrder ? 1u : 0u) | (src[1].firstOrder ? 2u : 0u));
    dst.constantLossMask = static_cast<std::uint8_t>((src[0].constantLoss.active ? 1u : 0u) | (src[1].constantLoss.active ? 2u : 0u));
    dst.bendingLossMask = static_cast<std::uint8_t>((src[0].bendingLoss.active ? 1u : 0u) | (src[1].bendingLoss.active ? 2u : 0u));
    dst.thiranA1 = acukoto::Double2::Of(src[0].thiranA1, src[1].thiranA1);
    dst.thiranA2 = acukoto::Double2::Of(src[0].thiranA2, src[1].thiranA2);
    dst.tx1 = acukoto::Double2::Of(src[0].tx1, src[1].tx1);
    dst.tx2 = acukoto::Double2::Of(src[0].tx2, src[1].tx2);
    dst.ty1 = acukoto::Double2::Of(src[0].ty1, src[1].ty1);
    dst.ty2 = acukoto::Double2::Of(src[0].ty2, src[1].ty2);
    dst.dispersion = acukoto::Double2::Splat(src[0].dispersion);
    for (std::size_t s = 0; s < acukoto::maxDispersionStages; ++s)
        dst.dispersionState[s] = acukoto::Double2::Of(src[0].dispersionState[s], src[1].dispersionState[s]);
    dst.pair = src[0].pair;
    for (std::size_t k = 0; k < acukoto::dispersionPairs; ++k)
    {
        dst.pairState[k][0] = acukoto::Double2::Of(src[0].pairState[k][0], src[1].pairState[k][0]);
        dst.pairState[k][1] = acukoto::Double2::Of(src[0].pairState[k][1], src[1].pairState[k][1]);
    }
    const auto copyLoss = [](const acukoto::UnitDcSection& l0, const acukoto::UnitDcSection& l1, acukoto::UnitDcPair& out)
    {
        out.c0 = acukoto::Double2::Of(l0.c0, l1.c0);
        out.c1 = acukoto::Double2::Of(l0.c1, l1.c1);
        out.a1 = acukoto::Double2::Of(l0.a1, l1.a1);
        out.a2 = acukoto::Double2::Of(l0.a2, l1.a2);
        out.previousInput = acukoto::Double2::Of(l0.previousInput, l1.previousInput);
        out.previousDifference = acukoto::Double2::Of(l0.previousDifference, l1.previousDifference);
        out.u1 = acukoto::Double2::Of(l0.u1, l1.u1);
        out.u2 = acukoto::Double2::Of(l0.u2, l1.u2);
    };
    copyLoss(src[0].constantLoss, src[1].constantLoss, dst.constantLoss);
    copyLoss(src[0].bendingLoss, src[1].bendingLoss, dst.bendingLoss);
    dst.muteState = acukoto::Double2::Of(src[0].muteState, src[1].muteState);
    dst.last = acukoto::Double2::Of(src[0].last, src[1].last);
    dst.muteCoefficient = src[0].muteCoefficient;
    dst.gain = src[0].gain;
    dst.damping = src[0].damping;
    dst.dampingTarget = src[0].dampingTarget;
    dst.dampingStep = src[0].dampingStep;
    dst.muteDelay = src[0].muteDelay;
    cold.fraction = { src[0].fraction, src[1].fraction };
    cold.restLineDelay = { src[0].restLineDelay, src[1].restLineDelay };
    cold.loopDelay = { src[0].loopDelay, src[1].loopDelay };
    for (std::size_t i = 0; i < acukoto::delayCapacity; ++i)
    {
        rings.line[i][0] = src[0].line[i];
        rings.line[i][1] = src[1].line[i];
        rings.pending[0][i] = src[0].pending[i];
        rings.pending[1][i] = src[1].pending[i];
    }
}

void exercise(int configuration, bool shortLines)
{
    // Delay buffers are large; the production engine also keeps them off-stack.
    auto scalar = std::make_unique<std::array<acukoto::Loop, 2>>();
    auto paired = std::make_unique<std::array<acukoto::Loop, 2>>();
    auto colocated = std::make_unique<acukoto::LoopPair>();
    auto colocatedRings = std::make_unique<acukoto::LoopRings>();
    auto colocatedCold = std::make_unique<acukoto::LoopCold>();
    seed((*scalar)[0], 0, configuration);
    seed((*scalar)[1], 1, configuration);
    if (shortLines)
    {
        (*scalar)[0].setLineDelay(1.4);
        (*scalar)[1].setLineDelay(2.1);
    }
    *paired = *scalar;
    copyToPair(*scalar, *colocated, *colocatedRings, *colocatedCold);
    bool okay = true;
    int sample = 0;
    for (; sample < 1024 && okay; ++sample)
    {
        for (auto* loops : { scalar.get(), paired.get() })
        {
            if (sample == 0 || sample == 199 || sample == 411)
                for (auto& loop : *loops)
                    loop.setDamping(sample == 0 ? 0.375 : (sample == 199 ? 0.9375 : 0.9375));
            if (sample == 93 || sample == 251 || sample == 500)
                for (int lane = 0; lane < 2; ++lane)
                    (*loops)[static_cast<std::size_t>(lane)].setLineDelay(
                        (lane == 0 ? 73.25 : 81.875) + (sample == 93 ? 0.03125 : (sample == 251 ? 2.5 : -1.25)));
            if (shortLines && sample % 31 == 0)
                for (int lane = 0; lane < 2; ++lane)
                    (*loops)[static_cast<std::size_t>(lane)].setLineDelay(
                        1.01 + ((sample / 31 + lane * 3) % 17) * 0.45);
            if (sample == 137)
            {
                // The other plane receives a new excitation while its partner
                // has already consumed its entire pending wave.
                auto& loop = (*loops)[1];
                loop.pendingAhead = 61;
                for (int k = 0; k < loop.pendingAhead; ++k)
                    loop.pending[static_cast<std::size_t>((loop.write + k) & (acukoto::delayCapacity - 1))]
                        = static_cast<float>((k % 7) - 3) / 512.0f;
            }
            if (sample == 711)
                for (auto& loop : *loops)
                    loop.reset();
        }
        if (sample == 0 || sample == 199 || sample == 411)
            colocated->setDamping(sample == 0 ? 0.375 : (sample == 199 ? 0.9375 : 0.9375), *colocatedCold);
        if (sample == 93 || sample == 251 || sample == 500)
            for (int lane = 0; lane < 2; ++lane)
                colocated->setLineDelay(lane,
                    (lane == 0 ? 73.25 : 81.875) + (sample == 93 ? 0.03125 : (sample == 251 ? 2.5 : -1.25)),
                    *colocatedRings, *colocatedCold);
        if (shortLines && sample % 31 == 0)
            for (int lane = 0; lane < 2; ++lane)
                colocated->setLineDelay(lane, 1.01 + ((sample / 31 + lane * 3) % 17) * 0.45,
                                        *colocatedRings, *colocatedCold);
        if (sample == 137)
        {
            colocated->pendingAhead[1] = 61;
            for (int k = 0; k < colocated->pendingAhead[1]; ++k)
                colocatedRings->pending[1][static_cast<std::size_t>((colocated->write + k) & (acukoto::delayCapacity - 1))]
                    = static_cast<float>((k % 7) - 3) / 512.0f;
        }
        if (sample == 711)
            colocated->reset(*colocatedRings, *colocatedCold);

        const double reference[2] { (*scalar)[0].read(), (*scalar)[1].read() };
        double actual[2];
        double colocatedOut[2];
#if defined(__clang__) || defined(__GNUC__)
        acukoto::Loop::readPair((*paired)[0], (*paired)[1], actual[0], actual[1]);
#else
        // The supported portable implementation is scalar on these compilers.
        actual[0] = (*paired)[0].read();
        actual[1] = (*paired)[1].read();
#endif
        colocated->read(*colocatedRings, colocatedOut[0], colocatedOut[1]);
        okay = okay && samePairHistory((*scalar)[0], (*scalar)[1], *colocated, *colocatedCold);
        double nextIn[2];
        for (int lane = 0; lane < 2; ++lane)
        {
            const auto i = static_cast<std::size_t>(lane);
            okay = okay && std::isfinite(reference[lane]) && same(reference[lane], actual[lane])
                && same(reference[lane], colocatedOut[lane])
                && sameHistory((*scalar)[i], (*paired)[i]);
            const double excitation = ((sample * (lane + 3)) % 23 - 11) / 1024.0;
            (*scalar)[i].writeSample(0.5 * reference[lane] + excitation);
            (*paired)[i].writeSample(0.5 * actual[lane] + excitation);
            nextIn[lane] = 0.5 * colocatedOut[lane] + excitation;
        }
        colocated->writeSamples(*colocatedRings, nextIn[0], nextIn[1]);
    }
    for (std::size_t lane = 0; lane < 2; ++lane)
    {
        okay = okay && same((*scalar)[lane].line, (*paired)[lane].line)
            && same((*scalar)[lane].pending, (*paired)[lane].pending)
            && same((*scalar)[lane].pending, colocatedRings->pending[lane]);
        for (std::size_t i = 0; i < acukoto::delayCapacity && okay; ++i)
            okay = same((*scalar)[lane].line[i], colocatedRings->line[i][lane]);
    }
    if (!okay)
    {
        std::fprintf(stderr, "FAIL loop pair configuration %d after sample %d\n", configuration, sample);
        ++failures;
    }
}

void stableShortDelays()
{
    auto loop = std::make_unique<acukoto::Loop>();
    for (double delay : {acukoto::minimumLineDelay, 1.01, 1.2, 1.999999, 2.0, std::nextafter(2.0, 3.0), 2.000001, 2.9, 3.0, std::nextafter(3.0, 4.0), 3.000001,
                         4.0, 5.0, 6.0, 7.999999, 8.0, 8.000001})
    {
        loop->setLineDelay(delay);
        const std::complex<double> discriminant = std::sqrt(std::complex<double>(
            loop->thiranA1 * loop->thiranA1 - 4.0 * loop->thiranA2, 0.0));
        const double pole = loop->firstOrder ? std::abs(loop->thiranA1)
            : std::max(std::abs((-loop->thiranA1 + discriminant) * 0.5),
                       std::abs((-loop->thiranA1 - discriminant) * 0.5));
        if (!(pole < 1.0))
        {
            std::fprintf(stderr, "FAIL delay %.9g pole %.17g\n", delay, pole);
            ++failures;
        }
    }
    const auto response = [&] (double delay, double omega)
    {
        loop->setLineDelay(delay);
        const auto z = std::polar(1.0, -omega);
        const auto section = loop->firstOrder
            ? (loop->thiranA1 + z) / (1.0 + loop->thiranA1 * z)
            : (loop->thiranA2 + loop->thiranA1 * z + z * z)
                / (1.0 + loop->thiranA1 * z + loop->thiranA2 * z * z);
        return std::pow(z, loop->whole) * section;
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
