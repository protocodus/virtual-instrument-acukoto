// Adversarial and physical verification contracts for Acukoto's four physical
// realism upgrades (Mechanisms C, D, E, F) and PhysicalRealism isolate toggles.
#include "DSP/AcukotoEngine.h"
#include "DSP/AcukotoPerformer.h"
#include "DSP/AcukotoPresets.h"
#include "DSP/PhysicalRealism.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstdio>
#include <limits>
#include <memory>
#include <vector>

static_assert(alignof(acukoto::PhysicalRealism) <= 8, "Rack heap alignment requires alignof <= 8");
static_assert(alignof(acukoto::AcukotoEngine) <= 8, "Rack heap alignment requires alignof <= 8");
static_assert(alignof(acukoto::Performer) <= 8, "Rack heap alignment requires alignof <= 8");

namespace
{

int failures = 0;

void check(bool condition, const char* message, double value = 0.0)
{
    if (!condition)
    {
        ++failures;
        std::fprintf(stderr, "FAIL %s (%.6g)\n", message, value);
    }
}

bool allFinite(const std::vector<float>& samples)
{
    return std::all_of(samples.begin(), samples.end(), [](float x) { return std::isfinite(x); });
}

double rmsOf(const std::vector<float>& a)
{
    if (a.empty())
        return 0.0;
    double sum = 0.0;
    for (float x : a)
        sum += static_cast<double>(x) * x;
    return std::sqrt(sum / static_cast<double>(a.size()));
}

double diffRms(const std::vector<float>& a, const std::vector<float>& b)
{
    if (a.size() != b.size() || a.empty())
        return 0.0;
    double sum = 0.0;
    for (std::size_t i = 0; i < a.size(); ++i)
    {
        const double d = static_cast<double>(a[i]) - static_cast<double>(b[i]);
        sum += d * d;
    }
    return std::sqrt(sum / static_cast<double>(a.size()));
}

double toneDbStereo(const std::vector<float>& interleaved, double rate, int startFrame, int endFrame, double hz)
{
    constexpr double pi = 3.14159265358979323846;
    const int n = std::max(1, endFrame - startFrame);
    std::complex<double> accL = 0.0, accR = 0.0;
    for (int i = 0; i < n; ++i)
    {
        const double w = 0.5 - 0.5 * std::cos(2.0 * pi * i / n);
        const auto ph = std::polar(w, -2.0 * pi * hz * i / rate);
        accL += static_cast<double>(interleaved[static_cast<std::size_t>(2 * (startFrame + i))]) * ph;
        accR += static_cast<double>(interleaved[static_cast<std::size_t>(2 * (startFrame + i) + 1)]) * ph;
    }
    const double power = (std::norm(accL) + std::norm(accR)) / (static_cast<double>(n) * n);
    return 10.0 * std::log10(power + 1.0e-30);
}

double bandDbStereo(const std::vector<float>& interleaved, double rate, int startFrame, int endFrame,
                    int hzLow, int hzHigh, int hzStep)
{
    double sumLinear = 0.0;
    int count = 0;
    for (int hz = hzLow; hz <= hzHigh; hz += hzStep)
    {
        sumLinear += std::pow(10.0, 0.1 * toneDbStereo(interleaved, rate, startFrame, endFrame, hz));
        ++count;
    }
    return 10.0 * std::log10(sumLinear / std::max(1, count) + 1.0e-30);
}

struct Event
{
    int frame;
    int note;
    float velocity;
};

std::vector<float> renderPhrase(acukoto::Performer& performer, const std::vector<Event>& events,
                                int totalFrames, const std::vector<int>& blockSizes)
{
    performer.reset();
    std::vector<float> out(static_cast<std::size_t>(2 * totalFrames), 0.0f);
    std::vector<float> left(2048), right(2048);
    std::size_t evIdx = 0;
    std::size_t blkIdx = 0;
    int frame = 0;
    while (frame < totalFrames)
    {
        while (evIdx < events.size() && events[evIdx].frame <= frame)
        {
            if (events[evIdx].velocity > 0.0f)
                performer.noteOn(events[evIdx].note, events[evIdx].velocity);
            else
                performer.noteOff(events[evIdx].note);
            ++evIdx;
        }
        int step = blockSizes[blkIdx++ % blockSizes.size()];
        step = std::min(step, totalFrames - frame);
        if (evIdx < events.size())
            step = std::min(step, std::max(1, events[evIdx].frame - frame));
        performer.process(left.data(), right.data(), step);
        for (int i = 0; i < step; ++i)
        {
            out[static_cast<std::size_t>(2 * (frame + i))] = left[static_cast<std::size_t>(i)];
            out[static_cast<std::size_t>(2 * (frame + i) + 1)] = right[static_cast<std::size_t>(i)];
        }
        frame += step;
    }
    return out;
}

} // namespace

int main()
{
    constexpr double rate = 48000.0;

    // 1. Pre-prepare() control & toggle safety and default allEnabled() state.
    {
        auto performer = std::make_unique<acukoto::Performer>();
        check(performer->physicalRealism() == acukoto::PhysicalRealism::all(),
              "default PhysicalRealism is not all()");
        performer->setPhysicalRealism(acukoto::PhysicalRealism::onlyC());
        auto preControls = acukoto::Performer::defaultControls(0, acukoto::PhysicalRealism::onlyC());
        preControls.width = 1.25;
        performer->setControls(preControls);
        performer->prepare(rate, 1);
        check(performer->physicalRealism() == acukoto::PhysicalRealism::onlyC(),
              "PhysicalRealism lost across prepare()");
        check(std::abs(performer->engine().controls().width - 1.25) < 1.0e-9,
              "pre-prepare controls lost across prepare()");
    }

    // 2. Isolate distinctiveness (none vs C, D, E, F, all) on a pluck + suri-zume phrase.
    {
        const std::vector<Event> phrase {
            { 0, 50, 0.85f },
            { 2400, 75, 0.90f },
            { 12000, 55, 0.25f },
            { 14400, 37, 0.85f }, // suri-zume
            { 48000, 50, 0.0f },
            { 48000, 55, 0.0f },
            { 48000, 75, 0.0f }
        };
        const int frames = 56000;
        const auto runMode = [&](acukoto::PhysicalRealism r)
        {
            auto p = std::make_unique<acukoto::Performer>();
            p->setPhysicalRealism(r);
            p->prepare(rate, 1);
            p->setInstrument(0);
            p->setControls(acukoto::Performer::defaultControls(0, r));
            return renderPhrase(*p, phrase, frames, { 64 });
        };
        const auto baseA = runMode(acukoto::PhysicalRealism::none());
        const auto baseA2 = runMode(acukoto::PhysicalRealism::none());
        check(baseA == baseA2, "baseline none() render is not deterministic");
        check(allFinite(baseA) && rmsOf(baseA) > 1.0e-3, "baseline none() phrase silent or non-finite");

        for (const auto& [name, mode] : std::array<std::pair<const char*, acukoto::PhysicalRealism>, 5> {{
                 { "onlyC", acukoto::PhysicalRealism::onlyC() },
                 { "onlyD", acukoto::PhysicalRealism::onlyD() },
                 { "onlyE", acukoto::PhysicalRealism::onlyE() },
                 { "onlyF", acukoto::PhysicalRealism::onlyF() },
                 { "all",   acukoto::PhysicalRealism::all() } }})
        {
            const auto rendered = runMode(mode);
            check(allFinite(rendered), name);
            const double delta = diffRms(rendered, baseA);
            check(delta > 1.0e-4, name, delta);
        }
    }

    // 3. Mechanism C: exact 244 modes, 299 Hz breathing mode preserved, D3 H1/H2
    //    reinforcement, and Eb5 40-150 ms fundamental retention improvement.
    {
        auto pNone = std::make_unique<acukoto::Performer>();
        pNone->setPhysicalRealism(acukoto::PhysicalRealism::none());
        pNone->prepare(rate, 1);
        pNone->setInstrument(0);

        auto pC = std::make_unique<acukoto::Performer>();
        pC->setPhysicalRealism(acukoto::PhysicalRealism::onlyC());
        pC->prepare(rate, 1);
        pC->setInstrument(0);

        check(pC->engine().modeCount() == 244, "Mechanism C changed runtime mode count from 244",
              pC->engine().modeCount());
        bool hasBreathing299 = false;
        for (int m = 0; m < pC->engine().modeCount(); ++m)
        {
            const auto rep = pC->engine().modeReport(m);
            if (rep.frequency >= 298.0 && rep.frequency <= 300.0 && std::abs(rep.monopole) > 0.20)
                hasBreathing299 = true;
        }
        check(hasBreathing299, "Mechanism C displaced the 299 Hz shell breathing mode out of [298, 300] Hz");

        auto cNone = acukoto::Performer::defaultControls(0, acukoto::PhysicalRealism::none());
        cNone.room = 0.0;
        pNone->setControls(cNone);
        auto cC = acukoto::Performer::defaultControls(0, acukoto::PhysicalRealism::onlyC());
        cC.room = 0.0;
        pC->setControls(cC);

        const auto& spec = acukoto::baselineKotoHirajoshi;
        const double fD3 = 440.0 * std::pow(2.0, (50 - 69 + spec.strings[0].cents / 100.0) / 12.0);
        const auto d3None = renderPhrase(*pNone, { { 0, 50, 0.75f } }, 14400, { 64 });
        const auto d3C = renderPhrase(*pC, { { 0, 50, 0.75f } }, 14400, { 64 });
        const double d3RatioNone = toneDbStereo(d3None, rate, 240, 12000, fD3)
                                 - toneDbStereo(d3None, rate, 240, 12000, 2.0 * fD3);
        const double d3RatioC = toneDbStereo(d3C, rate, 240, 12000, fD3)
                              - toneDbStereo(d3C, rate, 240, 12000, 2.0 * fD3);
        check(d3RatioC > d3RatioNone + 2.5, "Mechanism C did not reinforce D3 H1/H2 ratio",
              d3RatioC - d3RatioNone);

        const double fEb5 = 440.0 * std::pow(2.0, (75 - 69 + spec.strings[10].cents / 100.0) / 12.0);
        const auto eb5None = renderPhrase(*pNone, { { 0, 75, 0.75f } }, 12000, { 64 });
        const auto eb5C = renderPhrase(*pC, { { 0, 75, 0.75f } }, 12000, { 64 });
        const double eb5RetNone = toneDbStereo(eb5None, rate, 4800, 9600, fEb5)
                                - toneDbStereo(eb5None, rate, 240, 2160, fEb5);
        const double eb5RetC = toneDbStereo(eb5C, rate, 4800, 9600, fEb5)
                             - toneDbStereo(eb5C, rate, 240, 2160, fEb5);
        check(eb5RetC > eb5RetNone + 2.0, "Mechanism C did not improve Eb5 early-mid fundamental retention",
              eb5RetC - eb5RetNone);
    }

    // 4. Mechanism D: tsume pp->ff dynamic brightness range & bare-finger pizzicato.
    {
        const auto measureSpan = [&](acukoto::PhysicalRealism r)
        {
            auto p = std::make_unique<acukoto::Performer>();
            p->setPhysicalRealism(r);
            p->prepare(rate, 1);
            p->setInstrument(0);
            auto c = acukoto::Performer::defaultControls(0, r);
            c.room = 0.0;
            p->setControls(c);
            const auto pp = renderPhrase(*p, { { 0, 67, 0.20f } }, 6000, { 64 });
            const auto ff = renderPhrase(*p, { { 0, 67, 0.95f } }, 6000, { 64 });
            const double bPp = bandDbStereo(pp, rate, 0, 4800, 1800, 7000, 100)
                             - bandDbStereo(pp, rate, 0, 4800, 350, 900, 50);
            const double bFf = bandDbStereo(ff, rate, 0, 4800, 1800, 7000, 100)
                             - bandDbStereo(ff, rate, 0, 4800, 350, 900, 50);
            return bFf - bPp;
        };
        const double spanNone = measureSpan(acukoto::PhysicalRealism::none());
        const double spanD = measureSpan(acukoto::PhysicalRealism::onlyD());
        check(spanD > spanNone + 2.0, "Mechanism D did not widen tsume pp->ff dynamic brightness span",
              spanD - spanNone);

        auto pD = std::make_unique<acukoto::Performer>();
        pD->setPhysicalRealism(acukoto::PhysicalRealism::onlyD());
        pD->prepare(rate, 1);
        pD->setInstrument(0);
        auto cD = acukoto::Performer::defaultControls(0, acukoto::PhysicalRealism::onlyD());
        cD.room = 0.0;
        pD->setControls(cD);
        const auto tsumeNote = renderPhrase(*pD, { { 0, 67, 0.70f } }, 6000, { 64 });
        const auto fingerNote = renderPhrase(*pD, { { 0, 23, 0.70f }, { 64, 67, 0.70f } }, 6064, { 64 });
        check(allFinite(fingerNote) && rmsOf(fingerNote) > 1.0e-3, "Mechanism D bare-finger pizzicato invalid");
        const double tsumeHi = bandDbStereo(tsumeNote, rate, 0, 4800, 2000, 7000, 100)
                             - bandDbStereo(tsumeNote, rate, 0, 4800, 350, 900, 50);
        const double fingerHi = bandDbStereo(fingerNote, rate, 64, 4864, 2000, 7000, 100)
                              - bandDbStereo(fingerNote, rate, 64, 4864, 350, 900, 50);
        check(fingerHi < tsumeHi - 2.0, "Mechanism D bare-finger pizzicato is not warmer than tsume",
              fingerHi - tsumeHi);
    }

    // 5. Mechanism E: ~1.1/2.2 kHz longitudinal suri-zume series & nonlinear ff phantom partials.
    {
        const auto runSuri = [&](acukoto::PhysicalRealism r)
        {
            auto p = std::make_unique<acukoto::Performer>();
            p->setPhysicalRealism(r);
            p->prepare(rate, 1);
            p->setInstrument(0);
            auto c = acukoto::Performer::defaultControls(0, r);
            c.room = 0.0;
            p->setControls(c);
            return renderPhrase(*p, { { 0, 50, 0.01f }, { 0, 55, 0.01f }, { 2400, 37, 0.85f } }, 38400, { 64 });
        };
        const auto suriNone = runSuri(acukoto::PhysicalRealism::none());
        const auto suriE = runSuri(acukoto::PhysicalRealism::onlyE());
        const double longNone = bandDbStereo(suriNone, rate, 3000, 34000, 900, 2600, 25);
        const double longE = bandDbStereo(suriE, rate, 3000, 34000, 900, 2600, 25);
        check(longE > longNone + 1.0, "Mechanism E did not boost 0.9-2.6 kHz longitudinal suri-zume series",
              longE - longNone);

        const auto runPluck = [&](acukoto::PhysicalRealism r, float vel)
        {
            auto p = std::make_unique<acukoto::Performer>();
            p->setPhysicalRealism(r);
            p->prepare(rate, 1);
            p->setInstrument(0);
            auto c = acukoto::Performer::defaultControls(0, r);
            c.room = 0.0;
            p->setControls(c);
            return renderPhrase(*p, { { 0, 50, vel } }, 12000, { 64 });
        };
        const auto ppA = runPluck(acukoto::PhysicalRealism::none(), 0.20f);
        const auto ppE = runPluck(acukoto::PhysicalRealism::onlyE(), 0.20f);
        const auto ffA = runPluck(acukoto::PhysicalRealism::none(), 0.95f);
        const auto ffE = runPluck(acukoto::PhysicalRealism::onlyE(), 0.95f);
        const double relPp = diffRms(ppE, ppA) / std::max(1.0e-12, rmsOf(ppA));
        const double relFf = diffRms(ffE, ffA) / std::max(1.0e-12, rmsOf(ffA));
        check(relFf > 3.0 * relPp && diffRms(ffE, ffA) > 1.0e-5,
              "Mechanism E axial phantom partials do not scale superlinearly from pp to ff", relFf / std::max(1e-12, relPp));
    }

    // 6. Mechanism F: close-ORTF cardioid proximity low-end lift & clean DC/headroom.
    {
        const auto runF = [&](acukoto::PhysicalRealism r)
        {
            auto p = std::make_unique<acukoto::Performer>();
            p->setPhysicalRealism(r);
            p->prepare(rate, 1);
            p->setInstrument(0);
            auto c = acukoto::Performer::defaultControls(0, r);
            c.room = 0.0;
            p->setControls(c);
            return renderPhrase(*p, { { 0, 50, 0.80f }, { 2400, 55, 0.80f }, { 4800, 67, 0.80f } }, 24000, { 64 });
        };
        const auto outNone = runF(acukoto::PhysicalRealism::none());
        const auto outF = runF(acukoto::PhysicalRealism::onlyF());
        const double lowTiltNone = bandDbStereo(outNone, rate, 0, 22000, 80, 220, 10)
                                 - bandDbStereo(outNone, rate, 0, 22000, 400, 900, 25);
        const double lowTiltF = bandDbStereo(outF, rate, 0, 22000, 80, 220, 10)
                              - bandDbStereo(outF, rate, 0, 22000, 400, 900, 25);
        check(lowTiltF > lowTiltNone + 0.4, "Mechanism F did not exhibit close-ORTF proximity low-end lift",
              lowTiltF - lowTiltNone);
        double meanL = 0.0, meanR = 0.0;
        for (std::size_t i = 0; i < outF.size(); i += 2)
        {
            meanL += outF[i];
            meanR += outF[i + 1];
        }
        meanL /= static_cast<double>(outF.size() / 2);
        meanR /= static_cast<double>(outF.size() / 2);
        check(std::abs(meanL) < 1.0e-4 && std::abs(meanR) < 1.0e-4, "Mechanism F introduced excessive DC offset",
              std::max(std::abs(meanL), std::abs(meanR)));
    }

    // 7. Block-size invariance (1, 7, 64, 256, 2048), reset equivalence, sleep re-entry,
    //    multi-rate safety, and NaN/Inf control sanitization under all().
    {
        auto performer = std::make_unique<acukoto::Performer>();
        performer->prepare(rate, 1);
        performer->setInstrument(0);
        performer->setControls(acukoto::Performer::defaultControls(0));
        const std::vector<Event> events {
            { 0, 23, 0.7f },     // bare-finger pizzicato
            { 32, 62, 0.8f },
            { 2000, 23, 0.7f },  // unlatch back to tsume
            { 2100, 75, 0.9f },
            { 5000, 37, 0.8f },  // suri-zume
            { 9000, 62, 0.0f },
            { 9000, 75, 0.0f }
        };
        const auto b64 = renderPhrase(*performer, events, 14000, { 64 });
        const auto bVar = renderPhrase(*performer, events, 14000, { 1, 7, 64, 256, 2048, 13, 127 });
        check(b64 == bVar, "all() output is not bit-identical across callback block sizes");

        // Sleep re-entry within 8 s after full palm mute/release.
        auto stopCtrl = acukoto::Performer::defaultControls(0);
        stopCtrl.mute = 1.0;
        stopCtrl.sympathy = 0.0;
        performer->setControls(stopCtrl);
        std::vector<float> l(256), r(256);
        for (int s = 0; s < static_cast<int>(8.0 * rate) && !performer->engine().idle(); s += 256)
            performer->process(l.data(), r.data(), 256);
        check(performer->engine().idle(), "all() engine did not re-enter idle sleep after release");

        // NaN / +-Inf control sanitization.
        for (double bad : { std::numeric_limits<double>::quiet_NaN(),
                            std::numeric_limits<double>::infinity(),
                            -std::numeric_limits<double>::infinity() })
        {
            auto dirty = acukoto::Performer::defaultControls(0);
            dirty.pluckDistance = bad;
            dirty.normalShare = bad;
            dirty.release = bad;
            dirty.mute = bad;
            dirty.sympathy = bad;
            dirty.room = bad;
            dirty.width = bad;
            dirty.volume = bad;
            dirty.pitchBend = bad;
            dirty.handPress = bad;
            performer->setControls(dirty);
            performer->noteOn(67, 0.8f);
            performer->process(l.data(), r.data(), 256);
            check(allFinite(l) && allFinite(r), "non-finite PlayingControls produced NaN/Inf audio");
        }
    }

    for (double sr : { 22050.0, 44100.0, 48000.0, 88200.0, 96000.0, 192000.0 })
    {
        auto p = std::make_unique<acukoto::Performer>();
        p->prepare(sr, 1);
        p->setInstrument(0);
        p->setControls(acukoto::Performer::defaultControls(0));
        const int frames = static_cast<int>(0.15 * sr);
        const auto out = renderPhrase(*p, { { 0, 50, 0.8f }, { static_cast<int>(0.02 * sr), 81, 0.85f } },
                                      frames, { 64 });
        double pk = 0.0;
        for (float x : out)
            pk = std::max(pk, static_cast<double>(std::abs(x)));
        check(allFinite(out) && rmsOf(out) > 1.0e-4 && pk <= 1.05,
              "multi-rate physical realism render failed", sr);
    }

    // 8. Mechanism E's phantom partials decay at one rate whatever the sample
    //    rate. G4 plucked hard drives a phantom near 4.7 kHz; its fall from
    //    10-30 ms to 90-110 ms after the pluck must agree at 48 and 96 kHz.
    //    The shadow read one period back by linear interpolation lost
    //    cos(w/2) of each partial every period: the phantom fell 20 dB at
    //    48 kHz where it fell 11 at 96 kHz (1.0.0).
    {
        const auto phantomFall = [](double sr)
        {
            auto p = std::make_unique<acukoto::Performer>();
            p->prepare(sr, 1);
            p->setInstrument(0);
            auto c = acukoto::Performer::defaultControls(0);
            c.room = 0.0;
            p->setControls(c);
            const auto out = renderPhrase(*p, { { static_cast<int>(0.01 * sr), 67, 0.9f } },
                                          static_cast<int>(0.13 * sr), { 64 });
            const auto at = [sr](double seconds) { return static_cast<int>(seconds * sr); };
            return bandDbStereo(out, sr, at(0.10), at(0.12), 4550, 4850, 25)
                 - bandDbStereo(out, sr, at(0.02), at(0.04), 4550, 4850, 25);
        };
        const double fall48 = phantomFall(48000.0);
        const double fall96 = phantomFall(96000.0);
        check(std::abs(fall48 - fall96) < 3.0, "Mechanism E phantom decay depends on the sample rate (dB)",
              fall48 - fall96);
    }

    // 9. The scrapes stand where they were fitted. chirashiForce and
    //    suriForce were fitted with the mechanisms off (0.19.0, Docs/
    //    validation/technique-recordings-2026-11-07.md): chirashi-zume's
    //    2.4-4.8 kHz burst against the note ringing after it, suri-zume's
    //    noise against its note. No tool kept that fit's windows, so the
    //    shipping toggles must give the stroke the level the 1.0.0 toggles
    //    (none()) give it, each against its own note: chirashi-zume on G5
    //    and suri-zume on D5 at velocity 0.8, within 0.5 dB. Before the
    //    1.0.1 refit suri-zume stood 8.6 dB over it, mostly from mechanism
    //    E, and chirashi-zume 1.1 dB under, mostly from mechanism C. The
    //    stroke is the render with the scrape less the same render without
    //    it.
    {
        struct ScrapeLevels
        {
            double chirashi; // burst's 2.4-4.8 kHz band over the note ringing after it at its pitch, dB
            double suri;     // stroke rms over the note's first 0.7 s, dB
        };
        const auto measure = [](const acukoto::PhysicalRealism& realism)
        {
            auto p = std::make_unique<acukoto::Performer>();
            p->setPhysicalRealism(realism);
            p->prepare(48000.0, 1);
            p->setInstrument(0);
            auto c = acukoto::Performer::defaultControls(0, realism);
            c.room = 0.0;
            p->setControls(c);
            constexpr int note = 2400;     // 50 ms
            constexpr int scrape = 48000;  // 1 s
            constexpr int frames = 96000;
            const auto play = [&](int midi, int key)
            {
                std::vector<Event> events { { note, midi, 0.8f }, { note + 12000, midi, 0.0f } };
                if (key >= 0)
                {
                    events.push_back({ scrape, key, 0.8f });
                    events.push_back({ scrape + 2400, key, 0.0f });
                }
                return renderPhrase(*p, events, frames, { 64 });
            };
            const auto stroke = [](const std::vector<float>& with, const std::vector<float>& without)
            {
                std::vector<float> d(with.size());
                for (std::size_t i = 0; i < d.size(); ++i)
                    d[i] = with[i] - without[i];
                return d;
            };
            const auto rmsDb = [](const std::vector<float>& x, int from, int to)
            {
                double sum = 0.0;
                for (int i = 2 * from; i < 2 * to; ++i)
                    sum += static_cast<double>(x[static_cast<std::size_t>(i)]) * x[static_cast<std::size_t>(i)];
                return 10.0 * std::log10(sum / (2.0 * (to - from)) + 1.0e-30);
            };
            ScrapeLevels levels {};
            {
                const auto alone = play(79, -1);
                const auto burst = stroke(play(79, 36), alone);
                // The burst lasts 30 ms; its pluck then rings, measured at
                // its fundamental (G5, the peak within 740-830 Hz), as 3.26's
                // note was at 422 Hz: in the burst's own band the burst's
                // ring-on outweighs the pluck.
                double ring = -300.0;
                for (double hz = 740.0; hz <= 830.0; hz += 2.0)
                    ring = std::max(ring, toneDbStereo(burst, 48000.0, scrape + 2400, scrape + 12000, hz));
                levels.chirashi = bandDbStereo(burst, 48000.0, scrape + 96, scrape + 1440, 2400, 4800, 50) - ring;
            }
            {
                const auto alone = play(74, -1);
                const auto noise = stroke(play(74, 37), alone);
                levels.suri = rmsDb(noise, scrape, scrape + 33600) - rmsDb(alone, note, note + 33600);
            }
            return levels;
        };
        const ScrapeLevels fitted = measure(acukoto::PhysicalRealism::none());
        const ScrapeLevels shipping = measure(acukoto::PhysicalRealism::all());
        std::printf("scrapes: chirashi %.2f dB (fitted %.2f), suri %.2f dB (fitted %.2f)\n",
                    shipping.chirashi, fitted.chirashi, shipping.suri, fitted.suri);
        check(std::abs(shipping.chirashi - fitted.chirashi) < 0.5,
              "chirashi-zume's burst left its fitted level against its note (dB)", shipping.chirashi - fitted.chirashi);
        check(std::abs(shipping.suri - fitted.suri) < 0.5,
              "suri-zume's stroke left its fitted level against its note (dB)", shipping.suri - fitted.suri);
    }

    if (failures == 0)
        std::printf("Acukoto.PhysicalRealism: PASS\n");
    return failures == 0 ? 0 : 1;
}
