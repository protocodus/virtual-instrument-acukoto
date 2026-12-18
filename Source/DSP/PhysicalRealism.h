// Offline physical-mechanism ablation switches for A-Z listening comparisons
// and isolated mechanism verification. Production/default enables all four
// mechanisms (candidate B = C + D + E + F); setting all four false reproduces
// the 1.0.0 baseline engine (A), and enabling one flag isolates C, D, E, or F.
//
// Configure before prepare()/setInstrument(), or through Performer/AcukotoEngine
// setPhysicalRealism() while stopped (which rebuilds setup state and resets).

#pragma once

namespace acukoto
{

struct PhysicalRealism
{
    // Mechanism C: 4 discrete internal wakari transverse paulownia ribs at
    // Coaldrake's CT-scanned positions (0.44, 0.80, 1.17, 1.54 m) + radial
    // floor-clearance soundhole air-mass & sub-body squeeze-film loading.
    bool wakariAndFloorLoading { true };

    // Mechanism D: Physical ivory tsume edge-slip velocity pulse & tension/
    // displacement slip pole (PickRelease.h) + bare-finger pizzicato exact
    // continuous-time slip & bridge unloading (ContinuousPluckRelease.h).
    bool physicalPluckRelease { true };

    // Mechanism E: Longitudinal twisted-silk scrape resonances (~1.1 kHz
    // series via StringRub.h + AxialWave.h) & hard-tsume axial tension pulses
    // across the tall ji break angle ("phantom partials", AxialStretch.h).
    bool axialScrapeAndPhantom { true };

    // Mechanism F: Physical studio ORTF Schoeps CMC 6 MK 4 cardioid capsule
    // pair (Microphone.h), relative cardioid proximity shelf (ProximityMotion.h),
    // and near-field parallax/diffraction cues (NearField.h).
    bool studioMicrophones { true };

    [[nodiscard]] constexpr bool allEnabled() const noexcept
    {
        return wakariAndFloorLoading && physicalPluckRelease
            && axialScrapeAndPhantom && studioMicrophones;
    }

    [[nodiscard]] constexpr bool noneEnabled() const noexcept
    {
        return !wakariAndFloorLoading && !physicalPluckRelease
            && !axialScrapeAndPhantom && !studioMicrophones;
    }

    [[nodiscard]] constexpr bool operator==(const PhysicalRealism& other) const noexcept
    {
        return wakariAndFloorLoading == other.wakariAndFloorLoading
            && physicalPluckRelease == other.physicalPluckRelease
            && axialScrapeAndPhantom == other.axialScrapeAndPhantom
            && studioMicrophones == other.studioMicrophones;
    }

    [[nodiscard]] constexpr bool operator!=(const PhysicalRealism& other) const noexcept
    {
        return !(*this == other);
    }

    [[nodiscard]] static constexpr PhysicalRealism none() noexcept
    {
        return { false, false, false, false };
    }

    [[nodiscard]] static constexpr PhysicalRealism all() noexcept
    {
        return { true, true, true, true };
    }

    [[nodiscard]] static constexpr PhysicalRealism onlyC() noexcept
    {
        return { true, false, false, false };
    }

    [[nodiscard]] static constexpr PhysicalRealism onlyD() noexcept
    {
        return { false, true, false, false };
    }

    [[nodiscard]] static constexpr PhysicalRealism onlyE() noexcept
    {
        return { false, false, true, false };
    }

    [[nodiscard]] static constexpr PhysicalRealism onlyF() noexcept
    {
        return { false, false, false, true };
    }
};

static_assert(alignof(PhysicalRealism) <= 8, "Rack heap alignment requires alignof <= 8");

} // namespace acukoto
