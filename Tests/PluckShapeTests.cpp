#include "DSP/PluckShape.h"
#include "ProtocodusDSP/Math/Builtins.h"
#include "ProtocodusDSP/Math/FastMath.h"
#include "ProtocodusDSP/Pickups/PickBendingProfile.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <utility>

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
}

int main()
{
    constexpr int samples = 8192;
    double worstOdd = 0.0, worstForce = 0.0;
    for (double length : { 0.044, 0.211, 0.631, 1.264 })
        for (double point : { 0.01, 0.2, 0.49, 0.97 })
            for (double width : { 0.0, 0.002, 0.008 })
            {
                const acukoto::detail::PluckShape ordinary(length, point * length, width);
                const acukoto::detail::PluckShape harmonic(length, point * length, width, true);
                check(ordinary(0.0) == 0.0 && ordinary(length) == 0.0,
                      "a held pluck moves a fixed end", length);
                check(harmonic(0.0) == 0.0 && harmonic(length) == 0.0,
                      "a harmonic moves a fixed end", length);
                const double h = length * 1.0e-6;
                // Static transverse force balance: the endpoint reactions
                // T y'(0) - T y'(L) must sum to the applied unit F/T.
                const double force = (ordinary(h) + ordinary(length - h)) / h;
                worstForce = std::max(worstForce, std::abs(force - 1.0));
                check(std::abs(force - 1.0) < 0.001, "contact loses its applied force outside the string", force);
                std::array<double, 8> original {}, projected {};
                double originalEnergy = 0.0, harmonicEnergy = 0.0;
                double previous = 0.0, previousHarmonic = 0.0;
                for (int k = 1; k <= samples; ++k)
                {
                    const double x = length * k / samples;
                    const double a = ordinary(x), b = harmonic(x);
                    check(a >= -1.0e-12 && std::isfinite(a) && std::isfinite(b), "invalid held shape", a);
                    originalEnergy += (a - previous) * (a - previous);
                    harmonicEnergy += (b - previousHarmonic) * (b - previousHarmonic);
                    previous = a;
                    previousHarmonic = b;
                    for (int n = 1; n <= 8; ++n)
                    {
                        const double mode = std::sin(n * pi * x / length) * 2.0 / samples;
                        original[static_cast<std::size_t>(n - 1)] += a * mode;
                        projected[static_cast<std::size_t>(n - 1)] += b * mode;
                    }
                }
                check(harmonicEnergy <= originalEnergy * (1.0 + 1.0e-12),
                      "midpoint touch adds string deformation energy", harmonicEnergy / originalEnergy);
                for (int n = 1; n <= 8; ++n)
                {
                    const auto i = static_cast<std::size_t>(n - 1);
                    if ((n & 1) != 0)
                    {
                        worstOdd = std::max(worstOdd, std::abs(projected[i]) / length);
                        check(std::abs(projected[i]) < length * 1.0e-12,
                              "midpoint touch keeps an odd displacement mode", projected[i]);
                    }
                    else
                        check(std::abs(projected[i] - original[i]) < length * 1.0e-12,
                              "midpoint touch changes an even displacement mode", projected[i] - original[i]);
                    if (width == 0.0)
                    {
                        const double expected = 2.0 * length * std::sin(n * pi * point) / (n * n * pi * pi);
                        check(std::abs(original[i] - expected) < length * 1.0e-7,
                              "point pluck differs from the fixed-string Green function", original[i] - expected);
                    }
                }
            }
    // Far from the contact the shape takes G's asymptote instead of erfc and
    // exp (PluckShape::primitive). The full FastMath expression, written out
    // here, must give the same number to the bit at every cell boundary a
    // pluck asks for, and stay within 1e-13 * length of std::erfc/std::exp.
    const auto full = [] (double length, double point, double width, double x)
    {
        namespace math = protocodus::dsp::math;
        const auto cdf = [] (double u) { return 0.5 * math::Erfc(-u / math::kSqrt2); };
        const auto primitive = [&] (double at)
        {
            const double u = (at - point) / width;
            return width * (u * cdf(u) + math::Exp(-0.5 * u * u) / math::Sqrt(2.0 * pi));
        };
        const double atLeft = primitive(0.0), atRight = primitive(length);
        const double share = cdf((length - point) / width) - cdf(-point / width);
        return x <= 0.0 || x >= length ? 0.0 : (atLeft + x * (atRight - atLeft) / length - primitive(x)) / share;
    };
    const auto fullStd = [] (double length, double point, double width, double x)
    {
        const auto cdf = [] (double u) { return 0.5 * std::erfc(-u / std::sqrt(2.0)); };
        const auto primitive = [&] (double at)
        {
            const double u = (at - point) / width;
            return width * (u * cdf(u) + std::exp(-0.5 * u * u) / std::sqrt(2.0 * pi));
        };
        const double atLeft = primitive(0.0), atRight = primitive(length);
        const double share = cdf((length - point) / width) - cdf(-point / width);
        return x <= 0.0 || x >= length ? 0.0 : (atLeft + x * (atRight - atLeft) / length - primitive(x)) / share;
    };
    int farCells = 0;
    for (double length : { 0.12, 0.3, 0.55, 0.9, 1.4 })
        for (double point : { 0.012, 0.03, 0.045, 0.08, 0.2 })
            for (double width : { 0.0005, 0.0015, 0.003, 0.006, 0.012 })
            {
                if (point >= length)
                    continue;
                const acukoto::detail::PluckShape shape(length, point, width);
                for (double period : { 23.37, 48.001, 101.999, 326.53, 1306.12 })
                {
                    const double cell = 2.0 * length / period;
                    for (int k = 0; k <= static_cast<int>(period); ++k)
                        for (double x : { cell * k, 2.0 * length - cell * k })
                        {
                            const double got = shape(x);
                            check(got == full(length, point, width, x),
                                  "the far-field shape differs from the full expression", x);
                            check(std::abs(got - fullStd(length, point, width, x)) <= length * 1.0e-13,
                                  "FastMath pluck shape drifted from libm reference", x);
                            farCells += std::abs(x - point) >= 8.5 * width ? 1 : 0;
                        }
                }
            }
    check(farCells > 100000, "the far field was not reached", farCells);

    // PickBendingProfile: zero width returns zero, symmetry, periodicity,
    // asymptotic erfc regimes (x >= 26 and left < -6), and exact Fourier
    // coefficients w^2 / (1 + (2 pi m w)^2) * exp(-2 pi^2 m^2 sigma^2).
    {
        const protocodus::dsp::pickups::PickBendingProfile zeroWidth(0.01, 0.0);
        check(zeroWidth.Corner(0.13) == 0.0 && zeroWidth.Corner(0.0) == 0.0,
              "zero bending width returns nonzero", zeroWidth.Corner(0.13));

        for (const auto [sigma, width] : std::array<std::pair<double, double>, 4> { {
            { 0.002, 0.005 },
            { 1.0e-4, 0.03 },   // small ratio -> right >= 26 at modest distance
            { 0.04, 0.001 },    // large ratio -> left >= 26 near 0 and left < -6 far out
            { 0.015, 0.02 }
        } })
        {
            const protocodus::dsp::pickups::PickBendingProfile profile(sigma, width);
            for (double phase : { 0.0, 0.003, 0.07, 0.25, 0.49 })
            {
                const double c0 = profile.Corner(phase);
                const double cNeg = profile.Corner(-phase);
                const double cPer = profile.Corner(phase + 1.0);
                check(std::isfinite(c0) && c0 >= 0.0, "invalid PickBendingProfile corner", c0);
                check(std::abs(c0 - cNeg) <= 1.0e-14, "PickBendingProfile is not even", c0 - cNeg);
                check(std::abs(c0 - cPer) <= 1.0e-14, "PickBendingProfile is not periodic", c0 - cPer);
            }

            constexpr int grid = 16384;
            for (int m = 0; m <= 8; ++m)
            {
                double sum = 0.0;
                for (int k = 0; k < grid; ++k)
                {
                    const double phi = static_cast<double>(k) / grid;
                    sum += profile.Corner(phi) * std::cos(2.0 * pi * m * phi) / grid;
                }
                const double twoPiM = 2.0 * pi * m;
                const double expected = (width * width / (1.0 + twoPiM * twoPiM * width * width))
                                      * std::exp(-0.5 * twoPiM * twoPiM * sigma * sigma);
                check(std::abs(sum - expected) < 1.0e-9,
                      "PickBendingProfile Fourier mode differs from screened Green function", sum - expected);
            }
        }
    }

    // Stiff-string PluckShape: fixed endpoints, Woodhouse 1 / (1 + B n^2)
    // modal compliance across n = 1..12, and harmonic projection with B > 0.
    double worstRatioError = 0.0;
    for (double length : { 0.044, 0.211, 0.631, 1.264 })
        for (double point : { 0.05, 0.2, 0.49, 0.85 })
            for (double width : { 0.0, 0.002, 0.008 })
                for (double inharmonicity : { 1.0e-4, 2.0e-3, 1.5e-2 })
                {
                    const acukoto::detail::PluckShape flexible(length, point * length, width, false, 0.0);
                    const acukoto::detail::PluckShape stiff(length, point * length, width, false, inharmonicity);
                    const acukoto::detail::PluckShape stiffHarmonic(length, point * length, width, true, inharmonicity);
                    check(stiff(0.0) == 0.0 && stiff(length) == 0.0,
                          "a stiff pluck moves a fixed end", length);
                    check(stiffHarmonic(0.0) == 0.0 && stiffHarmonic(length) == 0.0,
                          "a stiff harmonic moves a fixed end", length);

                    std::array<double, 12> flexModes {}, stiffModes {}, harmModes {};
                    for (int k = 1; k < samples; ++k)
                    {
                        const double x = length * k / samples;
                        const double f = flexible(x), s = stiff(x), h = stiffHarmonic(x);
                        check(std::isfinite(s) && std::isfinite(h) && s >= -1.0e-12,
                              "invalid stiff pluck shape", s);
                        for (int n = 1; n <= 12; ++n)
                        {
                            const double basis = std::sin(n * pi * x / length) * 2.0 / samples;
                            const auto idx = static_cast<std::size_t>(n - 1);
                            flexModes[idx] += f * basis;
                            stiffModes[idx] += s * basis;
                            harmModes[idx] += h * basis;
                        }
                    }
                    const bool interior = point * length >= 8.5 * width && (1.0 - point) * length >= 8.5 * width;
                    for (int n = 1; n <= 12; ++n)
                    {
                        const auto idx = static_cast<std::size_t>(n - 1);
                        // For width == 0, use the exact closed-form triangle coefficient so
                        // the kink's O(1/samples^2) quadrature error does not dominate.
                        const double flexExact = width == 0.0
                            ? 2.0 * length * std::sin(n * pi * point) / (n * n * pi * pi)
                            : flexModes[idx];
                        if (interior && std::abs(flexExact) > length * 1.0e-6)
                        {
                            const double gotRatio = stiffModes[idx] / flexExact;
                            const double expectedRatio = 1.0 / (1.0 + inharmonicity * n * n);
                            const double err = std::abs(gotRatio - expectedRatio);
                            worstRatioError = std::max(worstRatioError, err);
                            // Uniform 1e-10 limit: wide contacts agree to 1e-11, and finite-grid
                            // integration of the zero-width stiff corner (B = 1e-4, sigma = 1e-9,
                            // 8192 samples) leaves ~3.6e-11 quadrature error.
                            check(err < 1.0e-10, "stiff PluckShape deviates from 1/(1+B n^2)", err);
                        }
                        if ((n & 1) != 0)
                            check(std::abs(harmModes[idx]) < length * 1.0e-12,
                                  "stiff harmonic keeps an odd mode", harmModes[idx]);
                        else
                            check(std::abs(harmModes[idx] - stiffModes[idx]) < length * 1.0e-12,
                                  "stiff harmonic alters an even mode", harmModes[idx] - stiffModes[idx]);
                    }
                }

    std::printf("pluck shape: 48 geometries, endpoint force error <= %.4g, odd harmonic mode/L <= %.4g, "
                "stiff 1/(1+Bn^2) error <= %.4g\n",
                worstForce, worstOdd, worstRatioError);
    return failures == 0 ? 0 : 1;
}
