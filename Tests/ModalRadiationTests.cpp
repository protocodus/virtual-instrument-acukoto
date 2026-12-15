// ProtocodusDSP::ModalBank<400, 8, 26, 4> and BridgeMatrix<26> verification
// for Acukoto's 4-output quadrature radiation, preload/pull consistency,
// outStrikeVelocity across Sounding and Resting groups, and AVX2/FMA parity.
#include "EngineTestImplementation.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>

int main()
{
    using Bank = acukoto::ModeBank;
    auto portable = std::make_unique<Bank>();
    auto precise = std::make_unique<Bank>();
    std::array<float, Bank::kCapacity> strikeShape {};

    std::uint32_t state = 0x19831117U;
    const auto draw = [&state]()
    {
        state = state * 1664525U + 1013904223U;
        const double signedUnit = static_cast<double>(state >> 8) / 8388608.0 - 1.0;
        return std::ldexp(signedUnit, static_cast<int>((state >> 24) % 9) - 4);
    };

    const auto near = [](const double* reference, const double* actual, std::size_t n, double scale, double tolerance)
    {
        for (std::size_t i = 0; i < n; ++i)
            scale = std::max(scale, std::abs(reference[i]));
        for (std::size_t i = 0; i < n; ++i)
            if (!(std::abs(actual[i] - reference[i]) <= tolerance * scale))
                return false;
        return true;
    };

    int steps = 0;
    for (int count : { 8, 16, 24, 56, 128, 352, 360, 400 })
    {
        for (int struck = 0; struck < 2; ++struck)
        {
            portable->ClearAll();
            portable->SetActiveDimensions(static_cast<std::size_t>(count), acukoto::barCoordinates);
            portable->SetUseAvx2Fma(false);
            strikeShape.fill(0.0f);

            for (int k = 0; k < count; ++k)
            {
                const auto i = static_cast<std::size_t>(k);
                const double b0 = std::abs(draw()) + 1.0e-4;
                const double r = 0.99;
                const double omega = 0.05 + 0.005 * k;
                const double a1 = -2.0 * r * std::cos(omega);
                const double a2 = r * r;
                std::array<double, acukoto::barCoordinates> part {};
                for (double& p : part)
                    p = draw();
                // Make the last group Resting (zero radiation) while keeping non-zero strike shape.
                const bool zeroRadGroup = (count >= 16) && (k >= count - 8);
                const double wL = zeroRadGroup ? 0.0 : draw();
                const double wR = zeroRadGroup ? 0.0 : draw();
                const double wLQ = zeroRadGroup ? 0.0 : draw();
                const double wRQ = zeroRadGroup ? 0.0 : draw();
                portable->SetMode(i, b0, a1, a2, part.data(), acukoto::barCoordinates, wL, wR, r, omega, true);
                portable->SetModeQuadrature(i, wLQ, wRQ, true);
                strikeShape[i] = static_cast<float>(std::sqrt(b0) * draw());
            }

            std::array<bool, Bank::kGroups> keepResting {};
            keepResting.fill(true);
            portable->FinalizeGroups(keepResting.data());

            std::array<double, acukoto::barCoordinates> preload {};
            for (double& p : preload)
                p = draw();
            portable->Preload(preload.data(), acukoto::barCoordinates);

            *precise = *portable;

            acukoto::BarVector pullFromS1 {}, pullFromFloat {};
            portable->ComputePull(pullFromS1.data(), acukoto::barCoordinates);
            portable->ComputePullFloat(pullFromFloat.data(), acukoto::barCoordinates);
            if (!near(pullFromS1.data(), pullFromFloat.data(), pullFromS1.size(), 1.0, 1.0e-5))
            {
                std::fprintf(stderr, "FAIL ComputePull vs ComputePullFloat: count %d\n", count);
                return 1;
            }

            for (int step = 0; step < 3; ++step, ++steps)
            {
                acukoto::BarVector force {};
                double forceScale = 1.0;
                for (double& f : force)
                {
                    f = draw();
                    forceScale += std::abs(f);
                }
                const float* sShape = struck ? strikeShape.data() : nullptr;
                const double sForce = struck ? draw() : 0.0;
                double fastOut[4] {}, preciseOut[4] {};
                acukoto::BarVector pullFast {}, pullPrecise {};
                double velFast = 0.0, velPrecise = 0.0;

                portable->Process4(force.data(), fastOut[0], fastOut[1], fastOut[2], fastOut[3],
                                   pullFast.data(), sShape, sForce, sShape ? &velFast : nullptr);
                precise->RunModesPrecise4(force.data(), preciseOut[0], preciseOut[1], preciseOut[2], preciseOut[3],
                                          pullPrecise.data(), sShape, sForce, sShape ? &velPrecise : nullptr);

                double stateScale = forceScale + std::abs(sForce);
                for (int k = 0; k < count; ++k)
                {
                    const auto uk = static_cast<std::size_t>(k);
                    const auto& grp = precise->GetGroup(uk / Bank::kLanes);
                    stateScale += std::abs(grp.s1[uk % Bank::kLanes]);
                }
                if (!near(preciseOut, fastOut, 4, stateScale, 1.0e-4)
                    || !near(pullPrecise.data(), pullFast.data(), pullPrecise.size(), stateScale, 1.0e-4)
                    || std::abs(velPrecise - velFast) > 1.0e-4 * stateScale)
                {
                    std::fprintf(stderr, "FAIL ModalBank Process4 vs RunModesPrecise4: count %d struck %d step %d\n",
                                 count, struck, step);
                    return 1;
                }
                if (struck && velFast == 0.0)
                {
                    std::fprintf(stderr, "FAIL outStrikeVelocity unexpectedly zero: count %d step %d\n", count, step);
                    return 1;
                }
            }
        }
    }
    std::printf("ModalBank<400, 8, 26, 4>: %d Process4 vs RunModesPrecise4 steps pass\n", steps);

    // Also verify outStrikeVelocity is non-zero when ALL active groups are Resting.
    {
        auto resting = std::make_unique<Bank>();
        resting->SetActiveDimensions(8, acukoto::barCoordinates);
        std::array<double, acukoto::barCoordinates> part {};
        part[0] = 1.0;
        for (std::size_t k = 0; k < 8; ++k)
        {
            resting->SetMode(k, 1.0, -1.9, 0.95, part.data(), acukoto::barCoordinates, 0.0, 0.0, 0.0, 0.0, true);
            resting->SetModeQuadrature(k, 0.0, 0.0, true);
            strikeShape[k] = 1.0f;
        }
        std::array<bool, Bank::kGroups> keepResting {};
        keepResting.fill(true);
        resting->FinalizeGroups(keepResting.data());
        acukoto::BarVector force {};
        double oL = 0.0, oR = 0.0, oLQ = 0.0, oRQ = 0.0, strikeVel = 0.0;
        resting->Process4(force.data(), oL, oR, oLQ, oRQ, nullptr, strikeShape.data(), 1.0, &strikeVel);
        if (!(std::abs(strikeVel - 8.0) < 1.0e-6))
        {
            std::fprintf(stderr, "FAIL Resting group outStrikeVelocity: %.12g\n", strikeVel);
            return 1;
        }
    }

    // Also verify BridgeMatrix ApplyColumns vs ApplyColumnsDispatch.
    int products = 0;
    const auto simd = protocodus::dsp::modal::DetectBridgeSimd();
    for (int trial = 0; trial < 64; ++trial, ++products)
    {
        acukoto::BarMatrix matrix;
        acukoto::BarVector v {};
        for (auto& row : matrix.m)
            for (double& x : row)
                x = draw();
        for (double& x : v)
            x = trial == 0 ? 0.0 : draw();
        const acukoto::BarVector reference = matrix.ApplyColumns<acukoto::barProducts>(v);
        const acukoto::BarVector actual = matrix.ApplyColumnsDispatch(v, simd);
        if (!near(reference.data(), actual.data(), reference.size(), 1.0, 1.0e-12))
        {
            std::fprintf(stderr, "FAIL BridgeMatrix dispatch: trial %d\n", trial);
            return 1;
        }
    }
    std::printf("junction product: %d products match within rounding\n", products);
    return 0;
}
