#pragma once

#include "ProtocodusDSP/Math/Builtins.h"
#include "ProtocodusDSP/Math/FastMath.h"

namespace acukoto::pickBending
{
// Static, pinned stiff string: q_n / q_n,flex = 1/(1 + B n^2)
// at the same applied force (Woodhouse, Acta Acustica 90 (2004), §3.1).
// In unit round-trip phase this is (1 - width^2 d^2/dphase^2)^-1,
// width = sqrt(B)/(2 pi). The flexible Gaussian triangle's second
// derivative is two opposite Gaussian corners. Subtract width^2 times their
// screened Green response to obtain the stiff static deflection without
// changing the separately authored release velocity or total bridge reaction.
//
// Ported from Acustra (Source/DSP/PickBendingProfile.h).
class Profile
{
public:
    Profile(double sigma, double width) noexcept
        : sigma_(sigma), width_(width),
          ratio_(width > 0.0 ? sigma / width : 0.0),
          reach_(40.0 * width + 12.0 * sigma)
    {}

    double corner(double phase) const noexcept
    {
        if (!(width_ > 0.0))
            return 0.0;
        const double wrapped = phase - protocodus::dsp::math::Floor(phase + 0.5);
        const double distance = protocodus::dsp::math::Abs(wrapped);
        double sum = atDistance(distance);
        for (int image = 1; image - distance < reach_; ++image)
            sum += atDistance(image + wrapped) + atDistance(image - wrapped);
        return sum;
    }

private:
    static double scaledErfc(double x) noexcept
    {
        if (x < 26.0)
            return protocodus::dsp::math::Exp(x * x) * protocodus::dsp::math::Erfc(x);
        constexpr double inverseSqrtPi = 0.56418958354775628695;
        const double inverse = 1.0 / x;
        const double r = 0.5 * inverse * inverse;
        return inverseSqrtPi * inverse * (1.0 + r * (-1.0 + r * (3.0
            + r * (-15.0 + r * (105.0 + r * (-945.0 + 10395.0 * r))))));
    }

    double atDistance(double distance) const noexcept
    {
        if (distance >= reach_)
            return 0.0;
        constexpr double inverseSqrtTwo = 0.70710678118654752440;
        const double t = distance / sigma_;
        const double left = (ratio_ - t) * inverseSqrtTwo;
        const double right = (ratio_ + t) * inverseSqrtTwo;
        // Past t = 37 the Gaussian is below 1e-297: its terms are lost in
        // `lower`'s rounding (which stays above e^-112 within reach_), and
        // from t = 37.5 they would be subnormal. Taken as 0, nothing changes
        // and the far tail stays out of that range.
        const double gaussian = t < 37.0 ? protocodus::dsp::math::Exp(-0.5 * t * t) : 0.0;
        const double lower = left >= 0.0 ? gaussian * scaledErfc(left)
            : protocodus::dsp::math::Exp(ratio_ * (0.5 * ratio_ - t))
                * (left < -6.0 ? 2.0 : protocodus::dsp::math::Erfc(left));
        return 0.25 * width_ * (lower + gaussian * scaledErfc(right));
    }

    double sigma_, width_, ratio_, reach_;
};
} // namespace acukoto::pickBending
