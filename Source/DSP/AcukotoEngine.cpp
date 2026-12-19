#include "AcukotoEngine.h"
#include "ProtocodusDSP/Control/Drift.h"
#include "ProtocodusDSP/Control/Smoother.h"
#include "ProtocodusDSP/Filters/AxialStretch.h"
#include "ProtocodusDSP/Filters/AxialWave.h"
#include "ProtocodusDSP/Filters/Biquad.h"
#include "ProtocodusDSP/Filters/SecondOrderAllpass.h"
#include "ProtocodusDSP/Filters/StringDispersion.h"
#include "ProtocodusDSP/Filters/StringFilterResponse.h"
#include "ProtocodusDSP/Filters/StringLoss.h"
#include "ProtocodusDSP/Filters/Thiran.h"
#include "ProtocodusDSP/Filters/WaveguideLine.h"
#include "ProtocodusDSP/Math/Builtins.h"
#include "ProtocodusDSP/Math/Complex.h"
#include "ProtocodusDSP/Math/CpuFeatures.h"
#include "ProtocodusDSP/Math/FastMath.h"
#include "ProtocodusDSP/Math/LinearAlgebra.h"
#include "ProtocodusDSP/Math/Random.h"
#include "ProtocodusDSP/Math/Simd.h"
#include "ProtocodusDSP/Microphones/Microphone.h"
#include "ProtocodusDSP/Microphones/ProximityMotion.h"
#include "ProtocodusDSP/Modal/BridgeMatrix.h"
#include "ProtocodusDSP/Modal/ModalBank.h"
#include "ProtocodusDSP/Oscillators/StringRub.h"
#include "ProtocodusDSP/Pickups/ContinuousPluckRelease.h"
#include "ProtocodusDSP/Pickups/PickBendingProfile.h"
#include "ProtocodusDSP/Pickups/PickRelease.h"
#include "ProtocodusDSP/Reverbs/LongCaptureRoom.h"
#include "ProtocodusDSP/Spatial/NearField.h"
#include "AcukotoStrikes.h"
#include "PluckShape.h"
#if defined(ACUKOTO_RADIATION_DIAGNOSTICS)
#include "AcukotoRadiationDiagnostics.h"
#endif

#include <algorithm>
#include <limits>
#include <type_traits>
#include <utility>

namespace acukoto
{
namespace dspMath = protocodus::dsp::math;
namespace
{

constexpr double pi = dspMath::kPi;
using Complex = dspMath::Complex;

// Air at 20 C.
constexpr double airDensity = 1.204;      // kg/m^3
constexpr double airViscosity = 1.81e-5;  // Pa s
constexpr double soundSpeed = 343.0;      // m/s
// The microphones: an ORTF pair, two cardioids 17 cm apart with 110 degrees
// between them, the French broadcasters' near-coincident standard. It stands
// 1.2 m from the middle of the top, in front of the koto and 40 degrees above
// it, aimed there, the head on the left as a listener facing the player hears
// it. Authored, like the room. Set beside the owner's Sakura reference by the
// same notes (2026-10-29), its left-right correlation by octave band over
// each note's first 25 ms, 0.92, 0.59 and 0.26 at 250, 500 and 1000 Hz,
// falls as the recording's does (0.84, 0.63, 0.30). The two omnidirectional
// microphones it replaced, 70 cm apart and 0.5 m over the top, gave 0.02,
// -0.20 and -0.41, and heard the walls' local modes so closely that the
// fundamentals sat 3.5 dB further under the second partials than in five
// professional recordings; from here they sat 0.5 dB under, with 0.2.0's
// body (Tools/measure_koto_notes.py --compare).
constexpr double pairDistance = 1.2;
constexpr double pairElevation = 40.0 * pi / 180.0;
constexpr double pairSpacing = 0.17;
constexpr double pairAngle = 55.0 * pi / 180.0;
// Mechanism F studio close-ORTF pair placement & playing-zone acoustic centroid:
//   studioPairDistance = 0.36 m [estimate]: solo concert koto close-ORTF overhead
//     stand distance centered over the ji playing zone (0.35-0.45 m close-mic
//     studio practice, inside Schoeps MK 4's proximity warmth zone) relative to
//     the 1.2 m far-field calibration reference (pairDistance [spec]).
//   jiCentroidShare = 0.36 [estimate]: geometric centre of the 13 ji bridges
//     along the 1.83 m body (strings span x = 0.29 m at A5 to 1.37 m at D3,
//     median G4 at 0.55 m, mean 0.66 m = 0.36 * length).
constexpr double studioPairDistance = 0.36;
constexpr double jiCentroidShare = 0.36;

// Mechanism C internal wakari (transverse paulownia arch ribs inside the carved
// ko ceiling) & porous tatami floor-gap soundhole acoustic loading:
//   wakariPositions = { 0.44, 0.80, 1.17, 1.54 } m [reported]: Coaldrake
//     (ICA 2019, Fig. 2 CT scan of concert koto; 1981 Yamada koto 4 struts).
//   wakariWidth = 0.010 m [estimate]: 10 mm paulownia cross-strut width along
//     the body axis x from CT cross-section proportions.
//   wakariCrownHeight = 0.009 m [estimate]: 9 mm arched cross-brace crown depth
//     beneath the 4.5 cm ko ceiling, feathered parabolically to zero at +-halfSpan
//     so >88% of the cavity cross-section stays open for the 85 Hz air mode
//     and corner breathing hinges are unpinned.
//   tatamiFloorInertanceShare = 0.54 [estimate]: near-field reactive air-mass
//     confinement factor of 55 mm woven igusa/rice-straw tatami flooring
//     (AcukotoPresets.h:188) and finite body-end relief beneath the 8 cm -> 1 cm
//     floor clearance wedge.
constexpr std::array<double, 4> wakariPositions { 0.44, 0.80, 1.17, 1.54 };
constexpr double wakariWidth = 0.010;
constexpr double wakariCrownHeight = 0.009;
constexpr double tatamiFloorInertanceShare = 0.54;

// Mechanism D physical tsume & bare-finger release constants:
//   tsumeEdgeRadius = 5.8e-5 m (0.058 mm) [estimate]: effective bevel slip
//     radius of a polished ivory Yamada/Ikuta tsume (Ando 1989 [reported]),
//     giving ~0.032 ms slip tau at mid-register mf (v = 0.5) via PickRelease::SlipPole.
//   tsumeCornerEdgeRadius = 3.0e-5 m (0.030 mm) [estimate]: sharper corner bevel
//     used on cornerStroke / tremolo strokes (half the main edge radius, matching
//     cornerContact / contact = 1 mm / 2 mm).
//   tsumeForceSlipExponent = -0.20 [reported]: residual contact-arc exponent on
//     top of F/(2Z) ~ F^1.0 in PickRelease::SlipPole so tau_slip ~ F^-1.20
//     (Chadefaux et al., JASA 131 (2012) 844, Sec. III.B.1: v_rel ~ D^1.2).
//   tsumeKineticShare = 0.14 [estimate]: kinetic-to-potential energy share of
//     the moving tsume edge pulse at full velocity (v = 1.0), scaling as v^1.6.
//   fingerHardestSlipMm = 0.2, fingerSoftestSlipMm = 0.8 [reported]/[sibling]:
//     ten harpists' musical finger-pad slip range 0.2-0.8 mm (Chadefaux, Le
//     Carrou and Fabre, JASA 133 (2013) 2444, Table V; AculyreEngine.cpp).
//   fingerBaseSlipTime = 0.053e-3 s [reported]/[sibling]: 0.04 mm lab slip at
//     1.5 m/s accelerating evenly, converted from linear-ramp 3 dB bandwidth
//     0.443/T to exponential tau via 1/(2 pi * 0.443) (AculyreEngine.cpp).
constexpr double tsumeEdgeRadius = 5.8e-5;
constexpr double tsumeCornerEdgeRadius = 3.0e-5;
constexpr double tsumeForceSlipExponent = -0.20;
constexpr double tsumeKineticShare = 0.14;
constexpr double fingerHardestSlipMm = 0.2;
constexpr double fingerSoftestSlipMm = 0.8;
constexpr double fingerBaseSlipTime = 0.053e-3;
constexpr double linearToExpBandwidth = 2.0 * pi * 0.443;

// Mechanism E longitudinal twisted-silk scrape & ji axial phantom constants:
//   silkTwistPitch = 0.00040 m (0.40 mm) [estimate]: surface komayori sub-ply
//     ridge spacing of traditional 4-ply twisted silk koto-ito (1.225 mm gauge
//     at 20 deg helix angle, Ando 1989 [reported]), exciting ~1.12 kHz ridge
//     drive at 0.45 m/s suri-zume speed via StringRub.
//   ivorySilkFriction = 0.32 [estimate]: kinetic sliding friction coefficient
//     of ivory tsume along twisted silk under normal downward finger pressure.
//   suriRubRidgeShare = 0.75, suriRubTextureShare = 0.85 [estimate]: relative
//     sub-ply ridge and micro-texture weights in StringRub axial scrape drive.
//   jiNotchAxialTransmit = 0.42 [estimate]: fraction of axial tension wave
//     transmitted across the smooth ivory ji V-notch between speaking and rest
//     stretches (exciting both stretches' longitudinal ~1.1/2.2/4.4 kHz series).
//   ryukakuSaddleElevation = 0.012 m [estimate]: ryukaku saddle height above the
//     top arch, leaving dz = bridgeHeight - 0.012 = 0.048 m speaking drop.
//   jiPitchMomentCoupling = 1.25 [estimate]: equivalent vertical modal force
//     coupling k_plate * h_ji (6.0 cm tall free-standing ji pitching fore-aft
//     into 15.4 mm paulownia flexural waves k_plate ~ 21-23 m^-1 at 1.5-2.5 kHz).
//   jiObliqueLateralSkew = 0.62 [estimate]: lateral rocking moment coupling of
//     axial tension differential across the oblique Hirajoshi ji bridge line.
//   suriNormalLoadShare = 4.60, chirashiNormalLoadShare = 1.60 [estimate]:
//     firm two-finger downward normal contact & stick-slip drive on the 216 N
//     strings during longitudinal suri-zume and brisk diagonal chirashi-zume scrapes.
//   axialDispCapacity = 4096 [spec]: power-of-two transverse displacement history
//     capacity per string for AxialStretch::SlopeIntegral (covers lowest pitch
//     D3 bent -13 semitones up to 192 kHz: 192000 / 69.3 = 2770 < 4092).
//   axialPhantomDecayRate = 9.0 s^-1 [estimate]: attack-shimmer round-trip
//     envelope rate (~0.77 s T60 on displacement, ~0.38 s on quadratic stretch)
//     of the feedforward transverse displacement shadow driving AxialStretch
//     phantom partials during the first ~400 ms after a hard tsume pluck.
//   axialSilkSaddleLoss = 0.0085 [estimate]: longitudinal reflection/transmission
//     loss angle across the ivory ji V-notch and ryukaku/unkaku end-pillows for
//     Z_axial = 3.38 kg/s twisted silk (Q ~ 90, T60 ~ 0.22 s at 1.1-2.5 kHz).
constexpr double silkTwistPitch = 0.00040;
constexpr double ivorySilkFriction = 0.32;
constexpr double suriRubRidgeShare = 0.75;
constexpr double suriRubTextureShare = 0.85;
constexpr double jiNotchAxialTransmit = 0.42;
constexpr double ryukakuSaddleElevation = 0.012;
constexpr double jiPitchMomentCoupling = 1.25;
constexpr double jiObliqueLateralSkew = 0.62;
constexpr double suriNormalLoadShare = 4.60;
constexpr double chirashiNormalLoadShare = 1.60;
constexpr int axialDispCapacity = 4096;
constexpr double axialPhantomDecayRate = 9.0;
constexpr double axialSilkSaddleLoss = 0.0085;

// Loss at a stretch's fixed end (the ryukaku, or the unkaku for the rest
// stretch), per round trip. Authored: no measurement separates it, and it
// only matters where the air and the material leave a string almost
// lossless.
constexpr double fixedEndRoundTripGain = 0.9995;

// No hand holds a force still. Young adults' steady finger contractions at
// moderate force fluctuate by a coefficient of variation of about 1-2%
// (Galganski, Fuglevand and Enoka, J. Neurophysiol. 69 (1993) 2108), most of
// it slow, with the physiological tremor at 6-12 Hz above (Kutch et al., J.
// Neurophysiol. 100 (2008) 2455). Taken here as 1.5%, low-passed at an
// estimated 5 Hz. Pressing the string down by d behind the ji takes a force
// near T d (1/a + 1/b) and adds tension as d^2, so the added tension
// fluctuates by twice the force's share: a whole-tone press wavers by about
// 7 cents RMS, a semitone's by 3.
constexpr double pressForceSpread = 0.015;
constexpr double pressWaverHz = 5.0;
// The left hand's movement onto a press after the pluck (ato-oshi) and off
// it, in 0.35 s. A hand moving between two points follows the path of least
// jerk, the rate of change of its acceleration: x0 + (x1 - x0)(10 t^3 - 15
// t^4 + 6 t^5) over the movement's time, setting out and arriving at rest
// (Flash and Hogan, J. Neurosci. 5 (1985) 1688; it holds for the fingers,
// Kelso et al. and later work). The pitch follows the press in cents. Until
// 0.19.0 the press glided exponentially with a time constant of 80 ms, so it
// set off at its fastest and crept the last few cents; this movement's 10%
// to 90% take the same 176 ms that glide's did (0.506 of 0.35 s). The time
// is authored, no ato-oshi having been measured.
constexpr double pressGlide = 0.35;

// How long a hand's deviations last from one pluck to the next of a repeated
// note, in seconds (see pluck()). Fitted to one player's repeated notes
// (Docs/validation/repeated-notes-2026-11-07.md): at about 100 ms apart their
// attacks spread by a median 1.4 dB and 7% in centroid, the model's 1.5-1.6
// dB and 6%; at 300-440 ms, 0.6 dB and 1.8%, the model's 0.6-0.9 dB and
// 2.2-2.8%. Independent draws gave 2.4-3.1 dB and 7-10% at every spacing.
constexpr double repeatMemory = 10.0;

// How fast the right hand's tsume crosses the strings: harpists' fingers leave
// the string at 0.2 to 5 m/s, about 2 on average (Chadefaux et al., JASA 131
// (2012) 844, Sec. III.B.1), here geometrically over the key's velocity, so
// 1.9 m/s at velocity 0.7. Taken for the tsume crossing from one string to
// the next, 16.5 mm away (BodySpec::stringSpacing): 8.7 ms at velocity 0.7,
// 31 ms at 0.3, 3.3 ms at 1.
double strokeSpeed(double velocity) noexcept
{
    return 0.2 * dspMath::Pow(25.0, std::clamp(velocity, 0.0, 1.0));
}
// The thumb's tsume rests on the string it lands on until it moves to its
// next stroke, at most this long (estimated).
constexpr double thumbRestLongest = 0.2;
constexpr int maxScheduled = 64;

// The techniques the free keys A0 to C-sharp 2 play (AcukotoEngine::noteOn).
// The koto guides that name them: Pro Musica Nipponia, "Koto"
// (https://www.promusica.or.jp/english/koto.html), Naoko Kikuchi, "Koto"
// (Atlas Ensemble's instrument guide), and the demonstrations Pro Musica
// Nipponia recorded for Minoru Miki's "Composing for Japanese Instruments"
// (University of Rochester, 2008, Examples 3.14-3.31), measured here as the
// constants below say. Those recordings are fetched for measurement, never
// committed.
enum TechniqueKey
{
    sukuiKey,         // A0: sukui-zume, the thumb's back stroke
    tremoloKey,       // A#0: tremolo with the tsume's corner
    pizzicatoKey,     // B0: a bare finger's pad
    nearKey,          // C1: by the ryukaku
    offKey,           // C#1: away from the ryukaku
    leftKey,          // D1: the rest of the string, left of the ji
    harmonicKey,      // D#1: the octave harmonic
    muteKey,          // E1: a finger on the ji
    staccatoKey,      // F1: the left hand stops the note at key-up
    oshiAwaseKey,     // F#1: the string below pressed to the note, both played
    tsukiIroKey,      // G1: a quick push and back on the last string played
    yuriKey,          // G#1: the press swaying while the key is held
    oshiHanashiKey,   // A1: the press let go
    glissandoUpKey,   // A#1: the tsume's front across every string, far to near
    glissandoDownKey, // B1: the tsume's backs across them, near to far
    chirashiKey,      // C2: chirashi-zume, a scrape with the tsume's edge
    suriKey,          // C#2: suri-zume, both ways along two strings
    techniqueKeyCount
};

// How a stroke meets the string, as bits: the latched techniques of a note,
// or a gesture's own.
enum StrokeStyle
{
    backStroke = 1,     // the tsume's back, moving the other way
    cornerStroke = 2,   // the tsume's corner
    fingerStroke = 4,   // a bare finger
    nearStroke = 8,
    offStroke = 16,
    leftStroke = 32,
    harmonicStroke = 64,
    mutedStroke = 128,
    tremoloStroke = 256,
    staccatoStroke = 512,
    oshiAwaseStroke = 1024,
    strokeGroup = backStroke | tremoloStroke | fingerStroke,
    positionGroup = nearStroke | offStroke | leftStroke
};

// Where the tsume plucks off its ordinary place (Pro Musica Nipponia lists
// "near the ryukaku", hard, and "off the ryukaku", soft): estimated, either
// side of the 3-5 cm a koto guide gives (AcukotoEngine::pluck).
constexpr double nearDistance = 0.015;
constexpr double offDistance = 0.15;
// Left of the ji the string's rest is plucked an estimated 8 cm from it.
constexpr double leftDistance = 0.08;
// The tsume's corner is sharper than its playing edge: an estimated width,
// beside the edge's 2 mm (pluck).
constexpr double cornerContact = 0.001;
// The strokes of a repeated note in Example 3.23 come 50 to 66 ms apart, a
// median of 58 (nine strokes on one pitch from 49.1 s); the strings of the
// glissandi in Example 3.30 a median 55 and 62 ms apart (26.8 s and 37.2 s,
// strokes under 25 ms apart taken as one). Both at 58 ms.
constexpr double tremoloInterval = 0.058;
constexpr double glissandoInterval = 0.058;
// No hand keeps such a rhythm exactly: those nine strokes spread over 16 ms,
// about 5.4 ms standard deviation for nine draws from a normal spread. Each
// interval is split as Wing and Kristofferson's (Percept. Psychophys. 14
// (1973) 5) model of repeated movements has it: an internal timekeeper's
// interval plus the motor delay of the stroke that ends it, less the delay of
// the one that began it, so a late stroke is followed by a short interval.
// The two shares are taken as equal (estimated; at such fast rates the two
// are of the same order in Wing's measurements), each 5.4 / sqrt(3) ms.
constexpr double strokeTimerSpread = 0.0054 / 1.7320508075688772;
constexpr double strokeMotorSpread = 0.0054 / 1.7320508075688772;
// Tsuki-iro in Example 3.16, measured on the third partial of G4: the pitch
// rises 120 and 145 cents above the note in about 35 ms and is back about
// 50 ms later, 0.32 and 0.74 s after the pluck.
constexpr double tsukiIroRise = 1.32;
constexpr double tsukiIroUp = 0.035;
constexpr double tsukiIroDown = 0.05;
// Yuri in Example 3.14, the same G4: the press sways up to 70-78 cents above
// the note and back to 15-20, peaks 0.55 s apart, never below the note.
constexpr double yuriPeak = 0.75;
constexpr double yuriTrough = 0.15;
constexpr double yuriHalf = 0.275;
// Oshi-hanashi in Example 3.13: B4 pressed from A4 falls to it in 0.9 to
// 1.0 s, beginning 0.2 and 0.4 s after the pluck.
constexpr double oshiHanashiTime = 0.95;
// A finger resting on the ji (Example 3.18, "Muting"): a dashpot of the
// fingertip's damping, of the order of 2 N s/m (Hajian and Howe, J. Biomech.
// Eng. 119 (1997) 109), an estimated 5 mm from the ji, where its loss on
// partial n, R sin^2(n pi e / L) / (mu L) per second, takes the highs and
// leaves the fundamental.
constexpr double fingerDamping = 2.0;
constexpr double muteOffset = 0.005;
// The scrapes, measured in Examples 3.26 and 3.27. Chirashi-zume is a burst
// of about 30 ms whose noise stands from 2.4 to 4.8 kHz, peaking near 3.8,
// after which the string rings at its note: the edge leaves it as a pluck
// does. Suri-zume is about 0.7 s of noise from 0.9 to 2.5 kHz, both ways,
// with no pluck. How far the edge travels is estimated: 6 cm from the
// ryukaku, 10 cm each way.
constexpr double chirashiTime = 0.03;
constexpr double chirashiTravel = 0.06;
constexpr double chirashiCentre = 3500.0;
constexpr double chirashiQ = 1.4;
constexpr double suriTime = 0.35;  // each way
constexpr double suriTravel = 0.10;
constexpr double suriCentre = 1500.0;
constexpr double suriQ = 0.94;
// The friction noise's rms force at the stroke's height, a share of a pluck's
// held force at the same velocity, fitted to the examples' levels: chirashi-
// zume's burst stands 2 dB over the note ringing after it (its 2.4-4.8 kHz
// band against the note's), and suri-zume's noise, on the tsume's smooth
// back, about 6 dB under that note's, taking the two examples as recorded at
// one gain. Those levels were fitted in 0.19.0 with no PhysicalRealism
// mechanisms (none(), which keeps these forces with the 1.0.0 touches). As
// shipped (all()), chirashi-zume's burst on G5 stood 1.1 dB under its note,
// mostly from mechanism C's body (1.0 dB alone), and suri-zume on D5 8.6 dB
// over it, mostly from mechanism E's longitudinal drag (7.8 dB alone). The
// 0.19.0 fit's windows were not kept, so the shipping factors below (1.0.1)
// give each stroke, against its own note at velocity 0.8, the level none()
// gives it, within 0.02 dB (Acukoto.PhysicalRealism checks 0.5 dB). They
// scale the whole friction, its normal load with it.
constexpr double chirashiForce = 0.16;
constexpr double suriForce = 0.029;
constexpr double chirashiShippingScale = 1.16;
constexpr double suriShippingScale = 0.285;
// A key a semitone or a whole tone above a string presses it to the key's
// own pitch in equal temperament, from wherever the player tuned the string
// (StringVoice::cents): the owner's choice (Docs/decisions.md, 2026-11-01).
// E-flat 4, tuned 11.3 cents flat, is pressed 111.3 cents for E4. Until
// 0.15.1 a press was 3% past its interval from the string's own tuning, and
// pressed notes kept that tuning, from 11 cents flat to 12 sharp. The five
// professional recordings' pressed notes sit 11-18 cents sharp (README,
// Known gaps).
constexpr double keyPress(int step, double cents) noexcept
{
    return step > 0 ? step - cents / 100.0 : 0.0;
}

// A0 (27.5 Hz) at 192 kHz, including the full -12 semitone master tune and
// -1 semitone hand gesture, needs about 14,800 samples. 8192 held the open
// note but overran the excitation buffer on a lowered one. Fixed storage
// keeps every supported bend allocation-free rather than flattening its pitch.
constexpr int delayCapacity = 16384;
using History = protocodus::dsp::filters::WaveguideHistory<delayCapacity>;
using LineTuning = protocodus::dsp::filters::WaveguideLineTuning;
// The keys of a piano, A0 to C8: from the lowest string up every one sounds at
// its own pitch (AcukotoEngine::noteOn, State::extension); the twelve under it
// are a hand striking the body (AcukotoStrikes.h), those further down play techniques.
constexpr int lowestKey = 21;
constexpr int highestKey = 108;
constexpr int strikeKeyCount = static_cast<int>(strikeKeys.size());
constexpr int controlPeriod = 16;
constexpr int maxDispersionStages = 8;
constexpr int dispersionPairs = 4;

// ---------------------------------------------------------------------------
// String loss laws, copied from Acustra 1.9.0 (Source/DSP/AcustraEngine.cpp),
// where their derivations and references are given in full: the bending loss
// of Valette's and Woodhouse's string damping models, 1/Q_n = eta B n^2 /
// (1 + B n^2), as a unit-DC two-pole section, and a loss angle constant over
// the band (Paté, Le Carrou and Fabre, JASA 135 (2014) 3045) as a unit-DC
// two-pole two-zero section of two relaxations. Acukoto's change: that
// section also carries the measured air damping's rise over the
// fundamental's (airRoot, see setInstrument).

using LossSectionDesign = protocodus::dsp::filters::LossSectionDesign;


inline double bendingLossRate(double partial, double inharmonicity, double factor,
                              double fundamental) noexcept
{
    return protocodus::dsp::filters::BendingLossRate(partial, inharmonicity, factor, fundamental);
}

inline LossSectionDesign bendingLossSection(double factor, double inharmonicity,
                                            double fundamental, double sampleRate) noexcept
{
    return protocodus::dsp::filters::DesignBendingLoss(factor, inharmonicity, fundamental, sampleRate);
}

// End of the code copied from Acustra.
// ---------------------------------------------------------------------------

// Dispersion as `stages` identical first-order allpass sections (Rauhala and
// Valimaki's tunable design, here searched rather than read off their
// formula): the stage count and coefficient whose worst partial up to the
// 12th, and below 5 kHz, lands nearest in cents to the stiff-string law, with
// the rest of the loop a pure delay tuned to f0. Acustra fits the same 12
// partials. One section fitted to a single high partial left a steel G3's 2nd
// to 5th partials 30 to 120 cents sharp. No cascade of identical sections
// fits a bass string's 25 partials below 5 kHz either: the steel G3's 13th to
// 21st fell 10 to 95 cents flat. Where partials past the 12th fall below
// 5 kHz (strings under about 417 Hz), two to four second-order sections are
// fitted with the first-order coefficient to every one of them
// (designDispersion).
using DispersionDesign = protocodus::dsp::filters::StringDispersionDesign;
static_assert(dispersionPairs == DispersionDesign::maxPairs);

// Two sections start near 1.25 and 2.5 kHz, 800 Hz wide, and fit a koto
// string's partials below 5 kHz within 2 cents when two sections suffice.
// Where a partial still lands more than 2 cents from the stiff-string law,
// a section is added at 3 kHz, 800 Hz wide, and the Levenberg-Marquardt fit
// resumes from where the last one settled, up to four sections (resuming
// keeps the upper sections from collapsing toward 0 Hz). The refined design
// is kept only where it beats the first-order one.
DispersionDesign designDispersion(double fundamental, double inharmonicity, double sampleRate,
                                  bool refine = true) noexcept
{
    // Reserve eight samples for the Thiran section and loss filters.
    // Project positive proposals to zero to keep the upper partials from flattening.
    const protocodus::dsp::filters::StringDispersionOptions options {
        maxDispersionStages, 8.0, std::min(5000.0, 0.2 * sampleRate),
        800.0, { 1250.0, 2500.0, 3000.0, 3000.0 },
        protocodus::dsp::filters::DispersionBoundary::ClampToZero, 2.0
    };
    return protocodus::dsp::filters::DesignStringDispersion(
        fundamental, inharmonicity, sampleRate, options, refine);
}

#if defined(__clang__) || defined(__GNUC__)
#define ACUKOTO_FORCE_INLINE __attribute__((always_inline)) inline
#define ACUKOTO_NOINLINE __attribute__((noinline))
#elif defined(_MSC_VER)
#define ACUKOTO_FORCE_INLINE __forceinline
#define ACUKOTO_NOINLINE __declspec(noinline)
#else
#define ACUKOTO_FORCE_INLINE inline
#define ACUKOTO_NOINLINE
#endif

using Double2 = dspMath::Double2;
using Float4 = dspMath::Float4;
static_assert(alignof(Float4) == 4 && alignof(Double2) == 8, "unaligned 128-bit SIMD vectors");
#if defined(__clang__) || defined(__GNUC__)
ACUKOTO_FORCE_INLINE double fastAbs(double x) noexcept { return protocodus::dsp::math::Abs(x); }
ACUKOTO_FORCE_INLINE double fastSqrt(double x) noexcept { return protocodus::dsp::math::Sqrt(x); }
ACUKOTO_FORCE_INLINE bool fastFinite(double x) noexcept { return protocodus::dsp::math::IsFinite(x); }
#else
inline double fastAbs(double x) noexcept { return protocodus::dsp::math::Abs(x); }
inline double fastSqrt(double x) noexcept { return protocodus::dsp::math::Sqrt(x); }
inline bool fastFinite(double x) noexcept { return protocodus::dsp::math::IsFinite(x); }
#endif

// The floor, ceiling and nearest integer (halves away from zero, as std::lround)
// of a value that fits an int. Reason's toolchain makes std::floor, std::ceil,
// __builtin_floor and std::lround library calls on x86-64 (no SSE4.1), on
// paths that run whenever a loop's delay moves and every control period
// (Aculele d6c184b, Aculyre 61889b1). A value less its whole part is exact,
// so these are the library's integers for every such value
// (Acukoto.LoopPair); adding a half first would round 0.5 - 2^-54 up.
ACUKOTO_FORCE_INLINE int ceilInt(double x) noexcept
{
    return dspMath::CeilToInt(x);
}
ACUKOTO_FORCE_INLINE int nearestInt(double x) noexcept
{
    return dspMath::RoundToInt(x);
}

// The frequency ratios at which setup measures each loop's phase lag for the
// pitch bend and the tension glide: every quarter semitone over the bend's
// +-12 semitones. The bridge's reflection phase turns across a body mode
// within about half a semitone (a Q of 35); semitone steps over +-2 left
// bends up to 3 cents off between them, and extrapolation past +2 left an
// octave up on G3 59 cents flat.
constexpr int bendStepsPerSemitone = 4;
constexpr int bendPoints = 28 * bendStepsPerSemitone + 1;
// One explicit line sample plus a strictly positive first-order fraction.
// This is a numerical causality guard, not the tuning solution.
constexpr double minimumLineDelay = 1.0 + 1.0e-6;
// The furthest the controls lower a string, in semitones: the pitch bend's
// octave and the hand's half-tone fall (hiki-iro). setControls() holds them
// to these, and they set how long a line the instrument is built for
// (LoopDesign::longestLine).
constexpr double lowestPitchBend = -12.0;
constexpr double lowestHandPress = -1.0;
// Quarter-semitone grid covers -12 master tuning through +12 master +3
// hand pressure, with another semitone for the physical tension glide.
// 2^((k - 48) / 48), as std::pow gives them. A literal, because the Rack
// SDK refuses any global that needs code to initialise it.
constexpr std::array<double, bendPoints> bendRatios {
    0.5, 0.5072726674687619, 0.514651118321746,
    0.5221368912137069, 0.5297315471796477, 0.5374366699603482,
    0.5452538663326288, 0.5531847664444167, 0.5612310241546865,
    0.5693943173783458, 0.5776763484361365, 0.5860788444096257,
    0.5946035575013605, 0.6032522654002609, 0.6120267716523276,
    0.620928906036742, 0.6299605249474366, 0.6391235117802152,
    0.6484197773255048, 0.6578512601668188, 0.6674199270850172,
    0.6771277734684463, 0.6869768237290446, 0.6969691317244996,
    0.7071067811865476, 0.7173918861555001, 0.7278265914210937,
    0.7384130729697497, 0.7491535384383408, 0.7600502275745574,
    0.7711054127039704, 0.7823213992038871, 0.7937005259840998,
    0.8052451659746271, 0.8169577266205499, 0.8288406503840438,
    0.8408964152537145, 0.8531275352613428, 0.8655365610061431,
    0.8781260801866497, 0.8908987181403393, 0.903857138391101,
    0.9170040432046712, 0.9303421741521466, 0.9438743126816935,
    0.9576032806985737, 0.9715319411536059, 0.9856631986401876,
    1.0, 1.0145453349375237, 1.029302236643492,
    1.0442737824274138, 1.0594630943592953, 1.0748733399206964,
    1.0905077326652577, 1.1063695328888334, 1.122462048309373,
    1.1387886347566916, 1.155352696872273, 1.1721576888192515,
    1.189207115002721, 1.2065045308005218, 1.2240535433046553,
    1.241857812073484, 1.2599210498948732, 1.2782470235604306,
    1.2968395546510096, 1.3157025203336377, 1.3348398541700344,
    1.3542555469368927, 1.3739536474580891, 1.3939382634489994,
    1.4142135623730951, 1.4347837723110002, 1.4556531828421873,
    1.4768261459394993, 1.4983070768766815, 1.5201004551491148,
    1.5422108254079407, 1.5646427984077742, 1.5874010519681994,
    1.6104903319492543, 1.6339154532411, 1.6576813007680873,
    1.681792830507429, 1.7062550705226855, 1.731073122012286,
    1.7562521603732995, 1.7817974362806785, 1.8077142767822019,
    1.8340080864093424, 1.8606843483042932, 1.8877486253633868,
    1.9152065613971474, 1.9430638823072117, 1.9713263972803752,
    2.0,
    2.029090669875047, 2.058604473286984, 2.0885475648548275,
    2.1189261887185906, 2.149746679841393, 2.1810154653305154,
    2.2127390657776664, 2.244924096618746, 2.277577269513383,
    2.310705393744546, 2.344315377638503, 2.378414230005442,
    2.4130090616010436, 2.4481070866093106, 2.483715624146968,
    2.5198420997897464
};
constexpr bool bendRatiosOnGrid() noexcept
{
    for (std::size_t k = 0; k + 1 < bendRatios.size(); ++k)
    {
        const double step = bendRatios[k + 1] / bendRatios[k] - 1.0145453349375237;
        if (step > 1.0e-15 || step < -1.0e-15)
            return false;
    }
    return bendRatios[0] == 0.5 && bendRatios[48] == 1.0 && bendRatios[96] == 2.0;
}
static_assert(bendRatiosOnGrid(), "bendRatios steps by a quarter semitone from -12 to +16");

// ProtocodusDSP::filters::Thiran2Coefficients clamps fractional delays below
// 1.0001 up to 1.0001. Placing the short-line first/second-order cut at
// 2.0001 keeps every second-order fraction strictly inside (1.0001, 2.0001]
// below eight samples so tap switches join without a phase discontinuity.
constexpr double firstOrderDelayCutoff = 2.0001;

// The line's whole samples for a delay of `samples`, leaving the Thiran
// section a fraction in [1.3, 2.3): about 2, where the section is a pure
// delay at every frequency (LoopPair::setLineDelay). Below eight samples use
// (1.0001, 2.0001], joining adjacent taps through exact integer delays. The
// ordinary 1.3/2.3 tap switch has a substantial phase gap near Nyquist.
int wholeFor(double samples) noexcept
{
    return protocodus::dsp::filters::WaveguideLineTap(samples, firstOrderDelayCutoff);
}

// What sets one polarisation's pitch: its frequency, its filters and the
// line that tunes them. Moving a ji selects another speaking length.
struct LoopDesign
{
    double frequency { 0.0 };
    double gain { 1.0 };
    int dispersionStages { 0 };
    double dispersion { 0.0 };
    int dispersionPairs { 0 };
    std::array<std::array<double, 2>, acukoto::dispersionPairs> pair {};
    double dispersionCents { 0.0 };  // the design's worst partial error
    LossSectionDesign constantDesign {};
    LossSectionDesign bendingDesign {};
    // The line delay at rest (whole + fraction) and the whole loop's delay
    // at the fundamental, both in samples.
    double restLineDelay { 68.0 };
    double loopDelay { 70.0 };
    // The phase lag, in cycles, of everything but the line's delay (the
    // filters' dispersion and the bridge's reflection) at bendRatios.
    std::array<double, bendPoints> lagCycles {};

    // The longest line the design asks for from `lowest` times its own
    // frequency up, `lowest` under bendRatios' first: LoopCold::lineDelayAt
    // before any mute, which only shortens it. Between two of bendRatios
    // that is one straight line in the ratio over another, so it peaks at
    // one of the two, and below the first it runs on the same way, down to
    // `lowest`. Past the last it only shortens (Acukoto.BoundedClears checks
    // every loop of every preset). In whole samples, rounded up with one to
    // spare, so that the last bits of a block's own arithmetic cannot reach
    // it, and within the ring.
    int longestLine(double lowest) const noexcept
    {
        const double t = (lowest - bendRatios[0]) / (bendRatios[1] - bendRatios[0]);
        const double lag = lagCycles[0] + t * (lagCycles[1] - lagCycles[0]);
        double longest = std::max(restLineDelay, (1.0 - lag) * loopDelay / lowest);
        for (std::size_t k = 0; k < bendRatios.size(); ++k)
            longest = std::max(longest, (1.0 - lagCycles[k]) * loopDelay / bendRatios[k]);
        return static_cast<int>(std::min(dspMath::Ceil(longest) + 1.0, delayCapacity - 6.0));
    }

    // Phase lag of everything in the loop but the line's whole samples and
    // the Thiran section, at omega (rad/sample).
    double filterLag(double omega) const noexcept
    {
        using namespace protocodus::dsp::filters;
        return StringFilterResponse(omega).Lag<StringAllpassPhase::Denominator>(
            dispersionStages, dispersion, dispersionPairs, pair, constantDesign, bendingDesign);
    }
};

// Large per-pair ring buffers kept outside the hot filter state so all 13
// voices' paired filters fit contiguously in L1 data cache. The delay line
// interleaves the two polarisations at each sample slot so a shared tap reads
// and writes both planes in one 8-byte cache-line access.
struct LoopRings
{
    std::array<std::array<float, 2>, delayCapacity> line {};
    std::array<std::array<float, delayCapacity>, 2> pending {};
};
static_assert(sizeof(std::array<float, 2>) == 8 && alignof(LoopRings) <= 8, "packed interleaved delay line");

// Cold per-pair setup/control metadata (only touched on delay updates, plucks,
// or pitch changes).
struct LoopCold
{
    std::array<double, 2> fraction { 0.0, 0.0 };
    double dispersionCents { 0.0 };
    LossSectionDesign constantDesign {};
    LossSectionDesign bendingDesign {};
    std::array<double, 2> restLineDelay { 68.0, 68.0 };
    std::array<double, 2> loopDelay { 70.0, 70.0 };
    std::array<std::array<double, bendPoints>, 2> lagCycles {};

    double lineDelayAt(int lane, double ratio, std::size_t k, double t, double muteDelay) const noexcept
    {
        const auto uLane = static_cast<std::size_t>(lane);
        const auto& lagRow = lagCycles[uLane];
        const double lag = lagRow[k] + t * (lagRow[k + 1] - lagRow[k]);
        return (1.0 - lag) * loopDelay[uLane] / ratio - muteDelay;
    }
};

ACUKOTO_FORCE_INLINE void setLane(Double2& d, int lane, double value) noexcept
{
    d = lane == 0 ? Double2::Of(value, d[1]) : Double2::Of(d[0], value);
}

ACUKOTO_FORCE_INLINE Double2 widenFloat2(const float* p) noexcept
{
#if defined(PROTOCODUSDSP_VECTOR_LANES) && (defined(__clang__) || (defined(__GNUC__) && __GNUC__ >= 9))
    const dspMath::Float2Fast pair = dspMath::Float2Fast::Load(p);
    return { __builtin_convertvector(pair.v, Double2::Lanes) };
#else
    return Double2::Of(static_cast<double>(p[0]), static_cast<double>(p[1]));
#endif
}

// Co-located paired polarisations of one stretch of a string: all hot
// per-sample filter state sits side by side in Double2, removing scalar
// pack/unpack across separate loops.
struct LoopPair
{
    int write { 0 };
    std::array<int, 2> whole { 64, 64 };
    std::array<int, 2> pendingAhead { 0, 0 };
    int dispersionStages { 0 };
    int dispersionPairs { 0 };
    std::array<int, 2> longest { delayCapacity - 6, delayCapacity - 6 };
    std::uint8_t firstOrderMask { 0 };

    Double2 thiranA1 { Double2::Splat(0.0) };
    Double2 thiranA2 { Double2::Splat(0.0) };
    protocodus::dsp::filters::Thiran2<Double2> thiran {};

    Double2 dispersion { Double2::Splat(0.0) };
    std::array<Double2, maxDispersionStages> dispersionState {};

    std::array<std::array<double, 2>, acukoto::dispersionPairs> pair {};
    std::array<protocodus::dsp::filters::SecondOrderAllpass<Double2>, acukoto::dispersionPairs> pairFilters {};

    protocodus::dsp::filters::UnitDcSection<Double2> constantLoss {};
    protocodus::dsp::filters::UnitDcSection<Double2> bendingLoss {};

    Double2 muteState { Double2::Splat(0.0) };
    Double2 last { Double2::Splat(0.0) };
    double muteCoefficient { 0.0 };
    double gain { 1.0 };
    protocodus::dsp::control::LinearRamp damping { 1.0, 1.0, 0.0, 0 };
    double muteDelay { 0.0 };

    int reach(int lane) const noexcept { return longest[static_cast<std::size_t>(lane)] + 3; }

    static void clearLineSpan(std::array<std::array<float, 2>, delayCapacity>& line, int start, int count) noexcept
    {
        start &= delayCapacity - 1;
        count = std::clamp(count, 0, delayCapacity);
        const int first = std::min(count, delayCapacity - start);
        constexpr std::array<float, 2> zero { 0.0f, 0.0f };
        std::fill_n(line.data() + start, first, zero);
        std::fill_n(line.data(), count - first, zero);
    }

    static void clearLineLaneSpan(std::array<std::array<float, 2>, delayCapacity>& line,
                                  int lane, int start, int count) noexcept
    {
        const auto uLane = static_cast<std::size_t>(lane);
        start &= delayCapacity - 1;
        count = std::clamp(count, 0, delayCapacity);
        for (int i = 0; i < count; ++i)
            line[static_cast<std::size_t>((start + i) & (delayCapacity - 1))][uLane] = 0.0f;
    }

    static double processUnitDcLane(protocodus::dsp::filters::UnitDcSection<Double2>& s, int lane, double x) noexcept
    {
        if (!s.active)
            return x;
        const double diff = x - s.previousInput[lane];
        const double w = s.c0[lane] * diff + s.c1[lane] * s.previousDifference[lane];
        const double u = w - s.a1[lane] * s.u1[lane] - s.a2[lane] * s.u2[lane];
        setLane(s.previousInput, lane, x);
        setLane(s.previousDifference, lane, diff);
        setLane(s.u2, lane, s.u1[lane]);
        setLane(s.u1, lane, dspMath::FlushDenormal(u));
        return x - u;
    }

    void silence(LoopRings& rings, bool rewind = false) noexcept
    {
        History::ClearSpan(rings.pending[0].data(), write, pendingAhead[0]);
        History::ClearSpan(rings.pending[1].data(), write, pendingAhead[1]);
        pendingAhead[0] = pendingAhead[1] = 0;
        if (rewind)
            write = 0;
        const int reach0 = std::clamp(reach(0), 0, delayCapacity);
        const int reach1 = std::clamp(reach(1), 0, delayCapacity);
        if (reach0 == reach1)
        {
            clearLineSpan(rings.line, write - reach0, reach0);
        }
        else
        {
            clearLineLaneSpan(rings.line, 0, write - reach0, reach0);
            clearLineLaneSpan(rings.line, 1, write - reach1, reach1);
        }
        thiran.Reset();
        last = Double2::Splat(0.0);
        for (auto& st : dispersionState)
            st = Double2::Splat(0.0);
        for (auto& pf : pairFilters)
            pf.Reset();
        constantLoss.Reset();
        bendingLoss.Reset();
        muteState = Double2::Splat(0.0);
    }

    void reset(LoopRings& rings, LoopCold& cold) noexcept
    {
        silence(rings, true);
        muteCoefficient = muteDelay = 0.0;
        damping.Snap(1.0);
        setLineDelay(0, cold.restLineDelay[0], rings, cold);
        setLineDelay(1, cold.restLineDelay[1], rings, cold);
    }

    void setLineDelay(int lane, double samples, const LoopRings& rings, LoopCold& cold) noexcept
    {
        const auto uLane = static_cast<std::size_t>(lane);
        samples = std::clamp(samples, minimumLineDelay, static_cast<double>(longest[uLane]));
        const bool useFirstOrder = samples <= firstOrderDelayCutoff;
        const bool wasFirstOrder = (firstOrderMask & static_cast<std::uint8_t>(1u << lane)) != 0;
        const double current = samples - whole[uLane];
        if (samples >= 8.0 && !wasFirstOrder && current >= 1.1 && current < 2.3)
        {
            if (current == cold.fraction[uLane])
                return;
            cold.fraction[uLane] = current;
        }
        else
        {
            const int nextWhole = std::clamp(wholeFor(samples), 1, delayCapacity - 8);
            if (nextWhole == whole[uLane] && current == cold.fraction[uLane] && useFirstOrder == wasFirstOrder)
                return;
            if (nextWhole != whole[uLane])
            {
                whole[uLane] = nextWhole;
                setLane(thiran.x1, lane, rings.line[static_cast<std::size_t>((write - 1 - nextWhole) & (delayCapacity - 1))][uLane]);
                setLane(thiran.x2, lane, rings.line[static_cast<std::size_t>((write - 2 - nextWhole) & (delayCapacity - 1))][uLane]);
            }
            cold.fraction[uLane] = samples - whole[uLane];
        }
        if (useFirstOrder)
            firstOrderMask |= static_cast<std::uint8_t>(1u << lane);
        else
            firstOrderMask &= static_cast<std::uint8_t>(~(1u << lane));
        double a1 = 0.0, a2 = 0.0;
        if (useFirstOrder)
            a1 = protocodus::dsp::filters::Thiran1Coefficient(cold.fraction[uLane]);
        else
            protocodus::dsp::filters::Thiran2Coefficients(cold.fraction[uLane], a1, a2);
        setLane(thiranA1, lane, a1);
        setLane(thiranA2, lane, a2);
    }

    double readLane(int lane, LoopRings& rings, double dampingValue) noexcept
    {
        const auto uLane = static_cast<std::size_t>(lane);
        const double x = rings.line[static_cast<std::size_t>((write - whole[uLane]) & (delayCapacity - 1))][uLane];
        const bool isFirst = (firstOrderMask & static_cast<std::uint8_t>(1u << lane)) != 0;
        double y = isFirst
            ? thiran.x1[lane] + thiranA1[lane] * (x - thiran.y1[lane])
            : (thiran.x2[lane] + thiranA1[lane] * (thiran.x1[lane] - thiran.y1[lane])) + thiranA2[lane] * (x - thiran.y2[lane]);
        setLane(thiran.x2, lane, thiran.x1[lane]);
        setLane(thiran.x1, lane, x);
        setLane(thiran.y2, lane, thiran.y1[lane]);
        setLane(thiran.y1, lane, dspMath::FlushDenormal(y));
        const double disp = dispersion[0];
        for (int stage = 0; stage < dispersionStages; ++stage)
        {
            const auto s = static_cast<std::size_t>(stage);
            const double out = disp * y + dispersionState[s][lane];
            setLane(dispersionState[s], lane, y - disp * out);
            y = out;
        }
        for (int k = 0; k < dispersionPairs; ++k)
        {
            const auto idx = static_cast<std::size_t>(k);
            auto& pf = pairFilters[idx];
            const double c1 = pair[idx][0], c2 = pair[idx][1];
            const double out = pf.x2[lane] + c1 * (pf.x1[lane] - pf.y1[lane]) + c2 * (y - pf.y2[lane]);
            setLane(pf.x2, lane, pf.x1[lane]);
            setLane(pf.x1, lane, y);
            setLane(pf.y2, lane, pf.y1[lane]);
            setLane(pf.y1, lane, dspMath::FlushDenormal(out));
            y = out;
        }
        y = processUnitDcLane(constantLoss, lane, y);
        y = processUnitDcLane(bendingLoss, lane, y);
        if (muteCoefficient != 0.0)
        {
            y = y + muteCoefficient * (muteState[lane] - y);
            setLane(muteState, lane, y);
        }
        const float arriving = History::Consume(rings.pending[uLane].data(), write, pendingAhead[uLane]);
        y = y * gain * dampingValue + arriving;
        setLane(last, lane, y);
        return y;
    }

    ACUKOTO_NOINLINE void readSlow(LoopRings& rings, double& outA, double& outB) noexcept
    {
        const double d = damping.Next();
        outA = readLane(0, rings, d);
        outB = readLane(1, rings, d);
    }

    ACUKOTO_FORCE_INLINE void read(LoopRings& rings, double& outA, double& outB) noexcept
    {
        if (firstOrderMask != 0)
        {
            readSlow(rings, outA, outB);
            return;
        }
        const int w = write;
        Double2 x;
        if (whole[0] == whole[1])
        {
            const auto tap = static_cast<std::size_t>((w - whole[0]) & (delayCapacity - 1));
            x = widenFloat2(rings.line[tap].data());
        }
        else
        {
            x = Double2::Of(
                static_cast<double>(rings.line[static_cast<std::size_t>((w - whole[0]) & (delayCapacity - 1))][0]),
                static_cast<double>(rings.line[static_cast<std::size_t>((w - whole[1]) & (delayCapacity - 1))][1]));
        }
        Double2 y = thiran.Process(x, thiranA1, thiranA2);

        const int stages = dispersionStages;
        const Double2 disp = dispersion;
        for (int stage = 0; stage < stages; ++stage)
        {
            const auto s = static_cast<std::size_t>(stage);
            const Double2 st = dispersionState[s];
            const Double2 out = dspMath::MulAdd(st, disp, y);
            dispersionState[s] = dspMath::MulSub(y, disp, out);
            y = out;
        }
        const int pairs = dispersionPairs;
        for (int k = 0; k < pairs; ++k)
        {
            const auto idx = static_cast<std::size_t>(k);
            y = pairFilters[idx].Process(y, Double2::Splat(pair[idx][0]), Double2::Splat(pair[idx][1]));
        }
        y = constantLoss.Process(y);
        y = bendingLoss.Process(y);
        if (muteCoefficient != 0.0)
        {
            const Double2 mc = Double2::Splat(muteCoefficient);
            y = dspMath::MulAdd(y, mc, muteState - y);
            muteState = y;
        }
        const double dVal = damping.Next();
        Double2 arriving = Double2::Splat(0.0);
        if (pendingAhead[0] > 0 || pendingAhead[1] > 0)
        {
            arriving = Double2::Of(
                History::Consume(rings.pending[0].data(), w, pendingAhead[0]),
                History::Consume(rings.pending[1].data(), w, pendingAhead[1]));
        }
        const Double2 g = Double2::Splat(gain);
        const Double2 d = Double2::Splat(dVal);
        y = dspMath::MulAdd(arriving, y * g, d);
        last = y;
        outA = y[0];
        outB = y[1];
    }

    void writeSamples(LoopRings& rings, double val0, double val1) noexcept
    {
        const auto slot = static_cast<std::size_t>(write);
        rings.line[slot][0] = static_cast<float>(val0);
        rings.line[slot][1] = static_cast<float>(val1);
        write = (write + 1) & (delayCapacity - 1);
    }

    void setDamping(double target, const LoopCold& cold) noexcept
    {
        if (target == damping.value)
        {
            damping.Snap(target);
            return;
        }
        const int steps = std::max(1, nearestInt(cold.loopDelay[0]));
        damping.AimNext(target, steps);
    }

    void apply(const LoopDesign& d0, const LoopDesign& d1, const LoopRings& rings, LoopCold& cold) noexcept
    {
        for (int stage = dispersionStages; stage < d0.dispersionStages; ++stage)
            dispersionState[static_cast<std::size_t>(stage)] = Double2::Splat(0.0);
        for (int k = dispersionPairs; k < d0.dispersionPairs; ++k)
            pairFilters[static_cast<std::size_t>(k)].Reset();
        gain = d0.gain;
        dispersionStages = d0.dispersionStages;
        dispersion = Double2::Splat(d0.dispersion);
        dispersionPairs = d0.dispersionPairs;
        pair = d0.pair;
        cold.dispersionCents = d0.dispersionCents;
        cold.constantDesign = d0.constantDesign;
        cold.bendingDesign = d0.bendingDesign;
        constantLoss.DesignPair(d0.constantDesign, d1.constantDesign);
        bendingLoss.DesignPair(d0.bendingDesign, d1.bendingDesign);
        cold.restLineDelay = { d0.restLineDelay, d1.restLineDelay };
        cold.loopDelay = { d0.loopDelay, d1.loopDelay };
        cold.lagCycles = { d0.lagCycles, d1.lagCycles };
        setLineDelay(0, d0.restLineDelay, rings, cold);
        setLineDelay(1, d1.restLineDelay, rings, cold);
    }
};
static_assert(alignof(LoopPair) == 8, "Rack heap alignment requires alignof <= 8");

// The ji's generalized coordinates: every string's ji heaves with the top
// beneath it (coordinate `ji`, the string's motion normal to the top) and
// tips across the top about its foot (maxStrings + ji, the motion parallel
// to it).
constexpr std::size_t barCoordinates = 2 * maxStrings;
using BarVector = std::array<double, barCoordinates>;

// One soundbox mode with unit modal mass: velocity per generalized force
// s / (s^2 + (w/Q) s + w^2), bilinear at its own frequency (passive at every
// rate): b0 (1 - z^-2) / (1 + a1 z^-1 + a2 z^-2).
struct Mode
{
    double frequency { 0.0 };
    double q { 1.0 };
    double b0 { 0.0 }, a1 { 0.0 }, a2 { 0.0 };
    BarVector participation {};  // each ji's heave, then each ji's tip
    // The body's outward displacement under a hand at each strike place (the
    // mean over the hand's patch) per unit of this mode.
    std::array<float, strikeKeys.size()> strike {};
    // Each microphone's pressure per unit of the mode's volume acceleration,
    // W = in phase + j quadrature at the mode's frequency, which the mode
    // keeps at every frequency (PhaseNetwork).
    double radiationLeft { 0.0 }, radiationLeftQuadrature { 0.0 };
    double radiationRight { 0.0 }, radiationRightQuadrature { 0.0 };
    double monopole { 0.0 };
    // Each part's share of the mode's kinetic energy (ModeReport).
    double airShare { 0.0 };
    double bodyShare { 0.0 };
    double wallShare { 0.0 };
    double bridgeShare { 0.0 };
};

// The modes as process() runs them, in transposed direct form II:
// ProtocodusDSP's ModalBank<maxModes, 8, barCoordinates, 4> with float
// participation/shape tables, double DF-II states, 4-output quadrature
// radiation, and runtime-dispatched AVX2/FMA3 on x86-64.
using ModeBank = protocodus::dsp::modal::ModalBank<maxModes, 8, barCoordinates, 4>;
static_assert(alignof(ModeBank) <= 8, "Rack heap alignment requires alignof <= 8");
static_assert(ModeBank::kLanes == 8, "the modes' pull below reads a group as two Float4");
using PullShape = std::array<std::array<float, ModeBank::kCapacity>, barCoordinates>;

// The modes' pull on the bar, sum over the heard groups of shape[c][m]
// s1Float[m], for `Block` coordinates from `first` at once. ModalBank's
// portable step (Process4) sums the same products in the same order, each
// lane over the groups in turn and then its four lanes pairwise, but keeps
// all 26 coordinates' sums in memory, a load and a store for every
// multiply-add; here a block's sums stay in registers (9 coordinates, 18
// vectors, on arm64's 32; 6 on the 16 of x86-64 and the Rack's phdsp64).
// The output is the same to the bit.
template <std::size_t Block>
ACUKOTO_FORCE_INLINE void pullBlock(const ModeBank::Group* bankGroups, const PullShape& shape, const std::uint16_t* groups,
                                    std::size_t groupCount, std::size_t first, double* pull) noexcept
{
    Float4 lo[Block];
    Float4 hi[Block];
#if defined(__clang__)
#pragma unroll
#endif
    for (std::size_t b = 0; b < Block; ++b)
    {
        lo[b] = Float4::Splat(0.0f);
        hi[b] = Float4::Splat(0.0f);
    }
    for (std::size_t i = 0; i < groupCount; ++i)
    {
        const std::size_t g = groups[i];
        const ModeBank::Group& group = bankGroups[g];
        const Float4 s0 = Float4::Load(group.s1Float.data());
        const Float4 s1 = Float4::Load(group.s1Float.data() + 4);
        const std::size_t base = g * ModeBank::kLanes;
#if defined(__clang__)
#pragma unroll
#endif
        for (std::size_t b = 0; b < Block; ++b)
        {
            const float* row = shape[first + b].data() + base;
            lo[b] = dspMath::MulAdd(lo[b], Float4::Load(row), s0);
            hi[b] = dspMath::MulAdd(hi[b], Float4::Load(row + 4), s1);
        }
    }
#if defined(__clang__)
#pragma unroll
#endif
    for (std::size_t b = 0; b < Block; ++b)
    {
        double sum = 0.0;
        sum += (static_cast<double>(lo[b][0]) + static_cast<double>(lo[b][1]))
             + (static_cast<double>(lo[b][2]) + static_cast<double>(lo[b][3]));
        sum += (static_cast<double>(hi[b][0]) + static_cast<double>(hi[b][1]))
             + (static_cast<double>(hi[b][2]) + static_cast<double>(hi[b][3]));
        pull[first + b] = sum;
    }
}

// `bankGroups` is the bank's first group: GetGroup() hands out its groups'
// own storage, contiguous, once a step has run (no reset pending).
template <std::size_t First = 0>
ACUKOTO_FORCE_INLINE void pullBlocks(const ModeBank::Group* bankGroups, const PullShape& shape, const std::uint16_t* groups,
                                     std::size_t groupCount, double* pull) noexcept
{
#if defined(__aarch64__) || defined(_M_ARM64)
    constexpr std::size_t widest = 9;
#else
    constexpr std::size_t widest = 6;
#endif
    if constexpr (First < barCoordinates)
    {
        constexpr std::size_t block = std::min(widest, barCoordinates - First);
        pullBlock<block>(bankGroups, shape, groups, groupCount, First, pull);
        pullBlocks<First + block>(bankGroups, shape, groups, groupCount, pull);
    }
}

// Each mode radiates j w W times its velocity, with W found at its own
// frequency and kept at every other, its quadrature part as its in-phase
// part. Multiplying by j is a 90-degree shift, which no filter makes
// exactly: these two chains of first-order all-passes, (p - s) / (p + s)
// bilinear, hold their outputs 90 degrees apart within 0.65 degrees from
// 15 Hz to 20 kHz at 48 kHz and every higher rate (to 18.7 kHz at 44.1 kHz).
// The poles are an equiripple fit, in rad/s, prewarped at 48 kHz. The phase
// both chains share delays the low end against the highs, about 3 ms at
// 100 Hz.
//
// The quadrature once took -w_m Im W times the velocity, which is j w W
// only at the mode's own frequency w_m: below it each mode's quadrature was
// w_m / w times too large, and below the modes they summed to a sound of
// their own. Against the full radiation sum (Kirchhoff's grid, W found at
// each frequency instead of w_m), in third octaves over every ji and both
// microphones, that put 6 to 9 dB too much into 50 to 63 Hz, and at D3's ji
// 4 to 5 dB around its fundamental, where it stood 12 dB over what the
// body's modes radiate. Keeping W is within 1.6 dB of the full sum from 50 Hz
// to 5 kHz, as the old form was only from 200 Hz; above 5 kHz both run 2 to
// 4 dB over it.
struct PhaseNetwork
{
    static constexpr int sections = 6;
    static constexpr std::array<double, sections> inPhasePoles { 40.5732, 370.095, 1872.57, 9077.54, 43889.4, 228218.0 };
    static constexpr std::array<double, sections> quadraturePoles { 151.443, 839.834, 4151.93, 19980.1, 95894.8, 844886.0 };
    // Each section's c in (c + z^-1) / (1 + c z^-1).
    std::array<double, sections> inPhase {}, quadrature {};

    void design(double fs) noexcept
    {
        for (int i = 0; i < sections; ++i)
        {
            inPhase[static_cast<std::size_t>(i)] = (inPhasePoles[static_cast<std::size_t>(i)] - 2.0 * fs)
                                                 / (inPhasePoles[static_cast<std::size_t>(i)] + 2.0 * fs);
            quadrature[static_cast<std::size_t>(i)] = (quadraturePoles[static_cast<std::size_t>(i)] - 2.0 * fs)
                                                    / (quadraturePoles[static_cast<std::size_t>(i)] + 2.0 * fs);
        }
    }

#if defined(__clang__) || defined(__GNUC__)
    ACUKOTO_FORCE_INLINE static Double2 runStereo(const std::array<double, sections>& c,
                                                  std::array<std::array<double, 2>, sections>& state,
                                                  Double2 x) noexcept
    {
#if defined(__clang__)
#pragma unroll
#endif
        for (std::size_t i = 0; i < sections; ++i)
        {
            const Double2 ci = Double2::Splat(c[i]);
            const Double2 s = Double2::Load(state[i].data());
            const Double2 y = ci * x + s;
            (x - ci * y).Store(state[i].data());
            x = y;
        }
        return x;
    }
#else
    static double run(const std::array<double, sections>& c,
                      std::array<std::array<double, 2>, sections>& state,
                      std::size_t channel, double x) noexcept
    {
        for (std::size_t i = 0; i < sections; ++i)
        {
            const double y = c[i] * x + state[i][channel];
            state[i][channel] = x - c[i] * y;
            x = y;
        }
        return x;
    }
#endif
};

// The striking hands (AcukotoStrikes.h). A hand keeps 40% of its speed on
// leaving (Hunt and Crossley's restitution; an estimate, like the rest). The
// key's velocity sets the arrival speed, 0.02 to 0.5 m/s, geometrically, times
// the key's touch. A real slap is faster: at 1 m/s a palm on the body stands
// 15 to 25 dB over a plucked string's level, so the range is scaled to put
// velocity 0.7 about as loud as a note.
constexpr double handRestitution = 0.4;
constexpr double handSlowest = 0.02;
constexpr double handFastest = 0.5;
// A contact never lasts this long; it ends a hand that sticks.
constexpr double handLongest = 0.05;

using BarMatrix = protocodus::dsp::modal::BridgeMatrix<barCoordinates>;
using protocodus::dsp::modal::BridgeSimd;
[[maybe_unused]] constexpr auto barProducts = protocodus::dsp::modal::BridgeProducts::Separate;

// Standard normal (Box-Muller), cut at three deviations. Preserved over
// Ziggurat because AcukotoPresets/KeyTouches/Strikes touch tables are
// calibrated to Box-Muller's mapping; libm-free FastMath Log/Cos shifts draws
// only by ULPs (Acukoto.Levels stays within 0.01 dB).
using Random = dspMath::BoxMullerNoise;

// The walls' mode damping: paulownia's own Q across the grain, 60, the lower
// of the two Coaldrake measured (JASA 148 (2020) 3153, Table I; 140 along
// it), at every frequency: the wood's loss alone, as no koto measurement
// separates what its joints and its radiation add. Until 0.3.0 the walls
// took Acustra's measured guitar bridge's lower quartile below 1 kHz, 23, as
// Aculyre's lyre does (chosen by ear for the lyre, Aculyre's
// Docs/decisions.md, 2026-10-28); D4, on the shell's breathing at 293 Hz,
// then died 2.3 times as fast as recorded, and dies 1.7 times as fast with
// 60 (Docs/decisions.md, 2026-10-29). Until 0.22.0 they took that bridge's
// median above 2 kHz, 10, where its Qs span 5-36. The body then answered a
// pluck at 1.5-6 kHz at once, where in four professional recordings it
// builds over 2-5 ms: at 1.5-3 kHz their first 1.5 ms stand 3.6-4.6 dB
// under the next 4-12 ms, and the model's stood 0.9 dB over. With 60 they
// stand 3.5 dB under, and the 3-6 kHz band moves the same way; partials 1-8
// decay within the spread of their fit to the recordings
// (Docs/validation/attack-build-up-2026-11-07.md).
constexpr double woodQ = 60.0;
// The air resonance: g21's air-mode group measures Q 16-21.
constexpr double airQ = 20.0;

// Eigen-decomposition of the symmetric n x n matrix a (row-major, setup
// only): Householder reduction to tridiagonal form and the QL method with
// implicit shifts (EISPACK's tred2 and tql2 as JAMA gives them). On return
// row j of a holds the unit eigenvector of values[j], ascending; e is n of
// scratch.
void symmetricEigen(double* a, int n, double* values, double* e) noexcept
{
    double* d = values;
    const auto at = [&] (int i, int j) -> double& { return a[static_cast<std::size_t>(i) * static_cast<std::size_t>(n) + static_cast<std::size_t>(j)]; };
    for (int j = 0; j < n; ++j)
        d[j] = at(n - 1, j);
    for (int i = n - 1; i > 0; --i)
    {
        double scale = 0.0, h = 0.0;
        for (int k = 0; k < i; ++k)
            scale += dspMath::Abs(d[k]);
        if (scale == 0.0)
        {
            e[i] = d[i - 1];
            for (int j = 0; j < i; ++j)
            {
                d[j] = at(i - 1, j);
                at(i, j) = 0.0;
                at(j, i) = 0.0;
            }
        }
        else
        {
            for (int k = 0; k < i; ++k)
            {
                d[k] /= scale;
                h += d[k] * d[k];
            }
            double f = d[i - 1];
            double g = f > 0.0 ? -dspMath::Sqrt(h) : dspMath::Sqrt(h);
            e[i] = scale * g;
            h -= f * g;
            d[i - 1] = f - g;
            for (int j = 0; j < i; ++j)
                e[j] = 0.0;
            for (int j = 0; j < i; ++j)
            {
                f = d[j];
                at(j, i) = f;
                g = e[j] + at(j, j) * f;
                for (int k = j + 1; k <= i - 1; ++k)
                {
                    g += at(k, j) * d[k];
                    e[k] += at(k, j) * f;
                }
                e[j] = g;
            }
            f = 0.0;
            for (int j = 0; j < i; ++j)
            {
                e[j] /= h;
                f += e[j] * d[j];
            }
            const double hh = f / (h + h);
            for (int j = 0; j < i; ++j)
                e[j] -= hh * d[j];
            for (int j = 0; j < i; ++j)
            {
                f = d[j];
                g = e[j];
                for (int k = j; k <= i - 1; ++k)
                    at(k, j) -= f * e[k] + g * d[k];
                d[j] = at(i - 1, j);
                at(i, j) = 0.0;
            }
        }
        d[i] = h;
    }
    for (int i = 0; i < n - 1; ++i)
    {
        at(n - 1, i) = at(i, i);
        at(i, i) = 1.0;
        const double h = d[i + 1];
        if (h != 0.0)
        {
            for (int k = 0; k <= i; ++k)
                d[k] = at(k, i + 1) / h;
            for (int j = 0; j <= i; ++j)
            {
                double g = 0.0;
                for (int k = 0; k <= i; ++k)
                    g += at(k, i + 1) * at(k, j);
                for (int k = 0; k <= i; ++k)
                    at(k, j) -= g * d[k];
            }
        }
        for (int k = 0; k <= i; ++k)
            at(k, i + 1) = 0.0;
    }
    for (int j = 0; j < n; ++j)
    {
        d[j] = at(n - 1, j);
        at(n - 1, j) = 0.0;
    }
    at(n - 1, n - 1) = 1.0;
    e[0] = 0.0;

    // The vectors are a's columns; QL works on them as rows, contiguous.
    for (int i = 0; i < n; ++i)
        for (int j = i + 1; j < n; ++j)
            std::swap(at(i, j), at(j, i));
    for (int i = 1; i < n; ++i)
        e[i - 1] = e[i];
    e[n - 1] = 0.0;
    double f = 0.0, largest = 0.0;
    constexpr double epsilon = 2.220446049250313e-16;
    for (int l = 0; l < n; ++l)
    {
        largest = std::max(largest, dspMath::Abs(d[l]) + dspMath::Abs(e[l]));
        int m = l;
        while (m < n - 1 && dspMath::Abs(e[m]) > epsilon * largest)
            ++m;
        if (m > l)
        {
            for (int iteration = 0; iteration < 64 && dspMath::Abs(e[l]) > epsilon * largest; ++iteration)
            {
                double g = d[l];
                double p = (d[l + 1] - g) / (2.0 * e[l]);
                double r = dspMath::Hypot(p, 1.0);
                if (p < 0.0)
                    r = -r;
                d[l] = e[l] / (p + r);
                d[l + 1] = e[l] * (p + r);
                const double dl1 = d[l + 1];
                double h = g - d[l];
                for (int i = l + 2; i < n; ++i)
                    d[i] -= h;
                f += h;
                p = d[m];
                double c = 1.0, c2 = 1.0, c3 = 1.0, s = 0.0, s2 = 0.0;
                const double el1 = e[l + 1];
                for (int i = m - 1; i >= l; --i)
                {
                    c3 = c2;
                    c2 = c;
                    s2 = s;
                    g = c * e[i];
                    h = c * p;
                    r = dspMath::Hypot(p, e[i]);
                    e[i + 1] = s * r;
                    s = e[i] / r;
                    c = p / r;
                    p = c * d[i] - s * g;
                    d[i + 1] = h + s * (c * g + s * d[i]);
                    double* lower = &at(i, 0);
                    double* upper = &at(i + 1, 0);
                    for (int k = 0; k < n; ++k)
                    {
                        const double above = upper[k];
                        upper[k] = s * lower[k] + c * above;
                        lower[k] = c * lower[k] - s * above;
                    }
                }
                p = -s * s2 * c3 * el1 * e[l] / dl1;
                e[l] = s * p;
                d[l] = c * p;
            }
        }
        d[l] += f;
        e[l] = 0.0;
    }
    for (int i = 0; i < n - 1; ++i)
    {
        int k = i;
        for (int j = i + 1; j < n; ++j)
            if (d[j] < d[k])
                k = j;
        if (k != i)
        {
            std::swap(d[k], d[i]);
            for (int j = 0; j < n; ++j)
                std::swap(at(i, j), at(k, j));
        }
    }
}

// ---------------------------------------------------------------------------
// The body as the koto is built (BodySpec): the whole box as a beam, the top
// and the back between its walls, the air in its cavity and the ji on their
// feet, coupled in one eigenproblem (designBody).

constexpr int beamElements = 60;
constexpr int beamNodes = beamElements + 1;
constexpr int maxBeamModes = 16;
constexpr int maxWallModes = 160;  // with wallAllHz, below
constexpr int airSegments = 36;
constexpr int holeCount = 2;
constexpr int maxBodyDofs = 3 * maxBeamModes + maxWallModes + (airSegments - 1) + holeCount
                          + static_cast<int>(barCoordinates);
// The radiating surface, sampled for the microphones: along the body, and
// across the top and the back, up each side.
constexpr int gridAlong = 120;
constexpr int gridAcross = 10;
constexpr int gridUp = 5;
constexpr int gridPoints = 2 * gridAlong * gridAcross + 2 * gridAlong * gridUp + holeCount;

// The box at one station along it, from a 1 mm grid over its cross-section:
// the top's outside an arch of the crown's rise over the two side walls, its
// inside the top's thickness below, and the back board across the bottom.
struct Section
{
    double width { 0.0 }, depth { 0.0 }, sideHeight { 0.0 };
    double area { 0.0 };      // the wood's, m^2
    double centroid { 0.0 };  // its height above the back, m
    double bendingVertical { 0.0 }, bendingLateral { 0.0 };  // EI, N m^2
    double inertiaVertical { 0.0 }, inertiaLateral { 0.0 };  // the area's second moments, m^4
    double shearVertical { 0.0 }, shearLateral { 0.0 };      // kappa G A, N
    double torsion { 0.0 };   // GJ, N m^2
    double cavity { 0.0 };    // the hollow's area, m^2
};

double topSurface(const Section& s, double crown, double y) noexcept
{
    const double u = 2.0 * y / s.width;
    return s.sideHeight + crown * (1.0 - u * u);
}

Section sectionAt(const BodySpec& body, double x, bool hollow) noexcept
{
    const WoodSpec& wood = body.wood;
    Section s;
    s.width = body.headWidth + (body.tailWidth - body.headWidth) * x / body.length;
    s.depth = body.endDepth + (body.middleDepth - body.endDepth) * dspMath::Sin(pi * x / body.length);
    const double crown = std::min(body.crown, 0.5 * s.depth);
    s.sideHeight = s.depth - crown;
    constexpr double step = 1.0e-3;
    const int across = static_cast<int>(s.width / step);
    const int up = static_cast<int>(s.depth / step) + 1;
    const double wall = 0.5 * s.width - body.sideThickness;
    double count = 0.0, z1 = 0.0, z2 = 0.0, y2 = 0.0, e0 = 0.0, ez1 = 0.0, ez2 = 0.0, ey2 = 0.0, hollowCells = 0.0;
    for (int i = 0; i < across; ++i)
    {
        const double y = -0.5 * s.width + (i + 0.5) * step;
        const double outside = topSurface(s, crown, y);
        const double inside = outside - body.topThickness;
        for (int k = 0; k < up; ++k)
        {
            const double z = (k + 0.5) * step;
            if (z >= outside)
                break;
            double modulus = wood.eL;
            if (hollow)
            {
                const bool inner = dspMath::Abs(y) < wall && z > body.backThickness && z < inside;
                if (inner)
                {
                    hollowCells += 1.0;
                    continue;
                }
                // The back board's grain runs across: along the body it is T.
                if (dspMath::Abs(y) < wall && z <= body.backThickness)
                    modulus = wood.eT;
            }
            count += 1.0;
            z1 += z;
            z2 += z * z;
            y2 += y * y;
            e0 += modulus;
            ez1 += modulus * z;
            ez2 += modulus * z * z;
            ey2 += modulus * y * y;
        }
    }
    const double cell = step * step;
    s.area = count * cell;
    s.centroid = count > 0.0 ? z1 / count : 0.5 * s.depth;
    const double c = s.centroid;
    s.bendingVertical = (ez2 - 2.0 * c * ez1 + c * c * e0) * cell;
    s.bendingLateral = ey2 * cell;
    s.inertiaVertical = (z2 - 2.0 * c * z1 + c * c * count) * cell;
    s.inertiaLateral = y2 * cell;
    s.cavity = hollowCells * cell;
    if (hollow)
    {
        // A thin-walled box: the side walls carry the vertical shear, the
        // top and the back the lateral; the twist is Bredt's, GJ = 4 A^2 /
        // (sum of s / G t) round the walls' mid-line. The side walls' plane
        // holds L and the log's radius, the top's and the back's L and its
        // tangent.
        const double side = s.sideHeight - 0.5 * body.backThickness;
        const double span = s.width - body.sideThickness;
        s.shearVertical = wood.gLR * 2.0 * body.sideThickness * (s.sideHeight - body.backThickness);
        s.shearLateral = wood.gLT * span * (body.topThickness + body.backThickness);
        const double enclosed = span * (side + 2.0 / 3.0 * crown);
        const double rise = 2.0 * crown / span;
        const double arc = span * (1.0 + 8.0 / 3.0 * rise * rise);
        const double path = arc / (wood.gLT * body.topThickness) + span / (wood.gLT * body.backThickness)
                          + 2.0 * side / (wood.gLR * body.sideThickness);
        s.torsion = 4.0 * enclosed * enclosed / path;
    }
    else
    {
        // The solid ends: a rectangle's shear (5/6) and twist (Saint-Venant's
        // 0.3 b h^3 for a section three or more times as wide as deep).
        s.shearVertical = 5.0 / 6.0 * wood.gLR * s.area;
        s.shearLateral = 5.0 / 6.0 * wood.gLT * s.area;
        s.torsion = wood.gLT * 0.3 * s.width * s.depth * s.depth * s.depth;
    }
    return s;
}

// ---- The walls' own modes: the box's cross-section as one shell. The top
// and the side walls are carved from one log and the back board is glued
// under them (Coaldrake, ICA 2019), so the section is a closed shell: the
// arched top, two side walls and the back, joined rigidly at their corners,
// each wall flexing against its neighbours rather than clamped by them.
// Finite strips (Cheung, Finite Strip Method in Structural Analysis, 1976):
// the section's mid-line in flat facets, each a strip along the cavity with
// membrane (linear across it) and bending (Hermite across it) displacement,
// orthotropic as its wood runs; along the cavity sin(m pi xi / Lc) for the
// motion in the section's plane and cos for the axial, the solid ends holding
// the section's shape. The section is uniform, the cavity's mean. The beam
// above carries the section moving as a whole, so each order's three rigid
// motions in the section's plane are pushed out of it by a mass-weighted
// penalty: the walls' modes carry none of the box's momentum, and the two
// meet only through the ji and the air. (Checked against the shell solved
// whole, which couples them: the level radiated per band moves by under
// 3 dB.) The strip is checked against the simply supported orthotropic
// plate (exact) and, with the penalty off, against the box's Euler bending.
constexpr int stripBack = 12;
constexpr int stripSide = 6;
constexpr int stripTop = 16;
constexpr int stripNodes = stripBack + 2 * stripSide + stripTop;
constexpr int stripDofs = 4 * stripNodes;  // per node: axial, across, up, rotation
constexpr int firstSideNode = stripBack;
constexpr int firstTopNode = stripBack + stripSide;
constexpr int secondSideNode = stripBack + stripSide + stripTop;
constexpr int maxWallOrder = 90;
constexpr int maxWallCandidates = 1400;
// Below it every wall mode is kept. Above it the modes are too dense to run
// one by one: of those that mostly move the top (the ones the strings drive),
// one in each run of consecutive modes is kept, scaled to carry the run's
// share of the top's motion, and radiating as the run does; the runs
// lengthen with frequency (wallModes).
// 2.2 kHz since 0.25.16, where it was 3 kHz with a cap of 280 wall modes:
// the owner's choice by ear of the two bodies (Docs/decisions.md,
// 2026-11-10), not a measured equivalence. It leaves out the modes from 2.2
// to 3 kHz that mostly move the back and the sides and gathers the top's
// there into runs, as above 3 kHz: 291 body modes at 48 kHz for 356, the
// third octaves from 2 to 3.2 kHz 1.4 to 3.8 dB lower in one phrase. The cap
// is 160 since 0.25.21, where it was 210: 62 runs above 2.2 kHz for 107, 244
// body modes for 291, again the owner's choice by ear for the CPU it saves
// (2026-11-17), with the third octaves from 5 to 8 kHz up to 11 dB lower.
constexpr double wallAllHz = 2200.0;
// Where the radiating grid samples each wall mode across the body: the top's
// and the back's gridAcross, each side's gridUp.
constexpr int wallSamples = 2 * gridAcross + 2 * gridUp;

// The section's mid-line: the back from the left corner, up the right side,
// back along the top's arch and down the left side. Facet e runs from node e
// to node e + 1 (the last closes on node 0); each wall's local normal points
// out of the box.
struct StripSection
{
    std::array<double, stripNodes> y {}, z {};
    double halfSpan { 0.0 };  // the side walls' mid-lines, +-
};

int facetWall(int e) noexcept  // 0 back, 1 side, 2 top
{
    if (e < firstSideNode)
        return 0;
    if (e < firstTopNode || e >= secondSideNode)
        return 1;
    return 2;
}

StripSection stripSection(const BodySpec& body) noexcept
{
    // The cavity's mean width and depth.
    double width = 0.0, depth = 0.0;
    constexpr int samples = 64;
    for (int i = 0; i < samples; ++i)
    {
        const double x = body.cavityStart + (i + 0.5) / samples * (body.cavityEnd - body.cavityStart);
        width += (body.headWidth + (body.tailWidth - body.headWidth) * x / body.length) / samples;
        depth += (body.endDepth + (body.middleDepth - body.endDepth) * dspMath::Sin(pi * x / body.length)) / samples;
    }
    const double crown = std::min(body.crown, 0.5 * depth);
    StripSection s;
    s.halfSpan = 0.5 * (width - body.sideThickness);
    const double bottom = 0.5 * body.backThickness;
    const auto top = [&] (double y)
    {
        const double u = 2.0 * y / width;
        return depth - crown + crown * (1.0 - u * u) - 0.5 * body.topThickness;
    };
    const double ys = s.halfSpan;
    for (int i = 0; i < stripBack; ++i)
    {
        s.y[static_cast<std::size_t>(i)] = -ys + 2.0 * ys * i / stripBack;
        s.z[static_cast<std::size_t>(i)] = bottom;
    }
    for (int i = 0; i < stripSide; ++i)
    {
        const double t = static_cast<double>(i) / stripSide;
        s.y[static_cast<std::size_t>(firstSideNode + i)] = ys;
        s.z[static_cast<std::size_t>(firstSideNode + i)] = bottom + (top(ys) - bottom) * t;
        s.y[static_cast<std::size_t>(secondSideNode + i)] = -ys;
        s.z[static_cast<std::size_t>(secondSideNode + i)] = top(-ys) - (top(-ys) - bottom) * t;
    }
    for (int i = 0; i < stripTop; ++i)
    {
        const double y = ys - 2.0 * ys * i / stripTop;
        s.y[static_cast<std::size_t>(firstTopNode + i)] = y;
        s.z[static_cast<std::size_t>(firstTopNode + i)] = top(y);
    }
    return s;
}

// A wall's membrane (A, N/m) and bending (D, N m) stiffness, x along the
// body and s across the wall.
struct WallStiffness
{
    double thickness;
    double a11, a22, a12, a66;
    double d11, d22, d12, d66;
};

WallStiffness wallStiffness(const BodySpec& body, int wall) noexcept
{
    const WoodSpec& wood = body.wood;
    // The top's grain runs along the body with the log's tangent across it;
    // the side walls' along the body with its radius up them (the log's axis
    // lies far below the top); the back board's across the body.
    double t = body.backThickness, ex = wood.eT, es = wood.eL, g = wood.gLT;
    if (wall == 2)
    {
        t = body.topThickness;
        ex = wood.eL;
        es = wood.eT;
    }
    else if (wall == 1)
    {
        t = body.sideThickness;
        ex = wood.eL;
        es = wood.eR;
        g = wood.gLR;
    }
    // nuLT is the larger ratio, strain across per strain along the grain.
    const double nuXs = ex >= es ? wood.nuLT : wood.nuLT * ex / es;
    const double nuSx = nuXs * es / ex;
    const double den = 1.0 - nuXs * nuSx;
    WallStiffness w { t, ex * t / den, es * t / den, nuSx * ex * t / den, g * t, 0.0, 0.0, 0.0, 0.0 };
    const double f = t * t / 12.0;
    w.d11 = w.a11 * f;
    w.d22 = w.a22 * f;
    w.d12 = w.a12 * f;
    w.d66 = w.a66 * f;
    return w;
}

// The strip's stiffness and mass per unit length along the body (the
// along-body integrals, Lc / 2 for both, are left out) for order m, in the
// section's nodal coordinates.
void stripMatrices(const BodySpec& body, const StripSection& s, double k, double* stiffness, double* mass) noexcept
{
    std::fill(stiffness, stiffness + stripDofs * stripDofs, 0.0);
    std::fill(mass, mass + stripDofs * stripDofs, 0.0);
    const double density = body.wood.density;
    for (int e = 0; e < stripNodes; ++e)
    {
        const int i = e, j = (e + 1) % stripNodes;
        const double dy = s.y[static_cast<std::size_t>(j)] - s.y[static_cast<std::size_t>(i)];
        const double dz = s.z[static_cast<std::size_t>(j)] - s.z[static_cast<std::size_t>(i)];
        const double b = dspMath::Sqrt(dy * dy + dz * dz), c = dy / b, sn = dz / b;
        const WallStiffness w = wallStiffness(body, facetWall(e));
        const double rho = density * w.thickness;
        // Across the strip: linear (axial u and tangential v), Hermite
        // (normal w and its slope).
        const double ml[2][2] { { b / 3.0, b / 6.0 }, { b / 6.0, b / 3.0 } };
        const double kl[2][2] { { 1.0 / b, -1.0 / b }, { -1.0 / b, 1.0 / b } };
        const double cl[2][2] { { -0.5, 0.5 }, { -0.5, 0.5 } };  // int N_i N_j'
        const double b2 = b * b;
        const double mh[4][4] { { 156.0, 22.0 * b, 54.0, -13.0 * b }, { 22.0 * b, 4.0 * b2, 13.0 * b, -3.0 * b2 },
                                { 54.0, 13.0 * b, 156.0, -22.0 * b }, { -13.0 * b, -3.0 * b2, -22.0 * b, 4.0 * b2 } };
        const double kh[4][4] { { 12.0, 6.0 * b, -12.0, 6.0 * b }, { 6.0 * b, 4.0 * b2, -6.0 * b, 2.0 * b2 },
                                { -12.0, -6.0 * b, 12.0, -6.0 * b }, { 6.0 * b, 2.0 * b2, -6.0 * b, 4.0 * b2 } };
        const double kg[4][4] { { 36.0, 3.0 * b, -36.0, 3.0 * b }, { 3.0 * b, 4.0 * b2, -3.0 * b, -b2 },
                                { -36.0, -3.0 * b, 36.0, -3.0 * b }, { 3.0 * b, -b2, -3.0 * b, 4.0 * b2 } };
        // Local dofs u1 v1 w1 w1' u2 v2 w2 w2'.
        double ke[8][8] {}, me[8][8] {};
        constexpr int u[2] { 0, 4 }, v[2] { 1, 5 }, wd[4] { 2, 3, 6, 7 };
        for (int p = 0; p < 2; ++p)
            for (int q = 0; q < 2; ++q)
            {
                ke[u[p]][u[q]] += w.a11 * k * k * ml[p][q] + w.a66 * kl[p][q];
                ke[v[p]][v[q]] += w.a22 * kl[p][q] + w.a66 * k * k * ml[p][q];
                const double uv = k * (-w.a12 * cl[p][q] + w.a66 * cl[q][p]);
                ke[u[p]][v[q]] += uv;
                ke[v[q]][u[p]] += uv;
                me[u[p]][u[q]] += rho * ml[p][q];
                me[v[p]][v[q]] += rho * ml[p][q];
            }
        // The D12 term's boundary part: int W W'' = -int W'W' + [W W'].
        double boundary[4][4] {};
        boundary[2][3] = 1.0;
        boundary[0][1] = -1.0;
        for (int p = 0; p < 4; ++p)
            for (int q = 0; q < 4; ++q)
            {
                ke[wd[p]][wd[q]] += w.d11 * k * k * k * k * b / 420.0 * mh[p][q] + w.d22 / (b * b2) * kh[p][q]
                                  + (4.0 * w.d66 + 2.0 * w.d12) * k * k / (30.0 * b) * kg[p][q]
                                  - w.d12 * k * k * (boundary[p][q] + boundary[q][p]);
                me[wd[p]][wd[q]] += rho * b / 420.0 * mh[p][q];
            }
        // To the nodes' axial, across (y), up (z) and rotation: u = U,
        // v = c Y + s Z, w = s Y - c Z (out of the box), w' = -rotation.
        double t[8][8] {};
        for (int o : { 0, 4 })
        {
            t[o][o] = 1.0;
            t[o + 1][o + 1] = c;
            t[o + 1][o + 2] = sn;
            t[o + 2][o + 1] = sn;
            t[o + 2][o + 2] = -c;
            t[o + 3][o + 3] = -1.0;
        }
        int index[8];
        for (int d = 0; d < 4; ++d)
        {
            index[d] = 4 * i + d;
            index[4 + d] = 4 * j + d;
        }
        for (int p = 0; p < 8; ++p)
            for (int q = 0; q < 8; ++q)
            {
                double ks = 0.0, ms = 0.0;
                for (int a = 0; a < 8; ++a)
                    for (int b8 = 0; b8 < 8; ++b8)
                    {
                        ks += t[a][p] * ke[a][b8] * t[b8][q];
                        ms += t[a][p] * me[a][b8] * t[b8][q];
                    }
                stiffness[index[p] * stripDofs + index[q]] += ks;
                mass[index[p] * stripDofs + index[q]] += ms;
            }
    }
}

// The walls' kept modes: each one's order along the cavity, frequency, and
// its shape at the section's nodes (across, up, rotation) per unit modal
// mass.
struct WallModes
{
    int count { 0 };
    std::array<int, maxWallModes> order {};
    std::array<double, maxWallModes> frequency {};
    std::array<double, maxWallModes> volume {};  // out of the box per unit length, m^2
    std::array<std::array<double, 3 * stripNodes>, maxWallModes> shape {};
    std::array<double, maxWallModes> radiationScale {};  // designBody's radiation, wallModes
};

struct WallCandidates
{
    int count { 0 };
    std::array<int, maxWallCandidates> order {};
    std::array<double, maxWallCandidates> frequency {}, topShare {};
    std::array<std::array<double, 3 * stripNodes>, maxWallCandidates> shape {};
};

// A wall mode's displacement on facet e at t (0-1 along it): across (y), up
// (z) and out of the box.
void wallDisplacement(const StripSection& s, const std::array<double, 3 * stripNodes>& shape, int e, double t,
                      double& across, double& up, double& out) noexcept
{
    const int i = e, j = (e + 1) % stripNodes;
    const double dy = s.y[static_cast<std::size_t>(j)] - s.y[static_cast<std::size_t>(i)];
    const double dz = s.z[static_cast<std::size_t>(j)] - s.z[static_cast<std::size_t>(i)];
    const double b = dspMath::Sqrt(dy * dy + dz * dz), c = dy / b, sn = dz / b;
    const auto node = [&] (int n, int d) { return shape[static_cast<std::size_t>(3 * n + d)]; };
    const double v1 = c * node(i, 0) + sn * node(i, 1), v2 = c * node(j, 0) + sn * node(j, 1);
    const double w1 = sn * node(i, 0) - c * node(i, 1), w2 = sn * node(j, 0) - c * node(j, 1);
    const double r1 = -node(i, 2), r2 = -node(j, 2);
    const double t2 = t * t, t3 = t2 * t;
    const double v = (1.0 - t) * v1 + t * v2;
    out = (1.0 - 3.0 * t2 + 2.0 * t3) * w1 + b * (t - 2.0 * t2 + t3) * r1 + (3.0 * t2 - 2.0 * t3) * w2
        + b * (t3 - t2) * r2;
    across = c * v + sn * out;
    up = sn * v - c * out;
}

// The top at y across the body (clamped to its span): facet and place on it.
void topFacet(const StripSection& s, double y, int& e, double& t) noexcept
{
    const double u = std::clamp((s.halfSpan - y) / (2.0 * s.halfSpan), 0.0, 1.0) * stripTop;
    const int k = std::min(static_cast<int>(u), stripTop - 1);
    e = firstTopNode + k;
    t = u - k;
}

// Solves K y = w^2 M y (M full, positive definite) for the n x n matrices in
// stiffness and mass: mass becomes its Cholesky factor L, stiffness L^-1 K
// L^-T and then its eigenvectors as rows (ascending, values in `values`),
// each of which the caller maps back by L^-T (backSubstitute).
void generalizedEigen(double* stiffness, double* mass, int n, double* values, double* scratch) noexcept
{
    const auto m = [&] (int i, int j) -> double& { return mass[i * n + j]; };
    const auto k = [&] (int i, int j) -> double& { return stiffness[i * n + j]; };
    for (int j = 0; j < n; ++j)
    {
        double d = m(j, j);
        for (int p = 0; p < j; ++p)
            d -= m(j, p) * m(j, p);
        m(j, j) = dspMath::Sqrt(std::max(d, 1.0e-300));
        for (int i = j + 1; i < n; ++i)
        {
            double sum = m(i, j);
            for (int p = 0; p < j; ++p)
                sum -= m(i, p) * m(j, p);
            m(i, j) = sum / m(j, j);
        }
    }
    // X = L^-1 K, then L^-1 X^T: K symmetric, so the result is. Forward
    // substitution in place, a row of every column at a time and a block of
    // columns in registers: each column still subtracts its terms in order
    // of p, and the block runs as vectors.
    constexpr int block = 8;
    for (int pass = 0; pass < 2; ++pass)
    {
        for (int i = 0; i < n; ++i)
        {
            double* row = &k(i, 0);
            const double* factors = &m(i, 0);
            int first = 0;
            for (; first + block <= n; first += block)
            {
                double sum[block];
                for (int col = 0; col < block; ++col)
                    sum[col] = row[first + col];
                for (int p = 0; p < i; ++p)
                {
                    const double* solved = &k(p, first);
                    for (int col = 0; col < block; ++col)
                        sum[col] -= factors[p] * solved[col];
                }
                for (int col = 0; col < block; ++col)
                    row[first + col] = sum[col] / factors[i];
            }
            for (int col = first; col < n; ++col)
            {
                double sum = row[col];
                for (int p = 0; p < i; ++p)
                    sum -= factors[p] * k(p, col);
                row[col] = sum / factors[i];
            }
        }
        for (int i = 0; i < n; ++i)
            for (int j = i + 1; j < n; ++j)
                std::swap(k(i, j), k(j, i));
    }
    symmetricEigen(stiffness, n, values, scratch);
}

void backSubstitute(const double* factor, int n, double* vector) noexcept
{
    for (int i = n - 1; i >= 0; --i)
    {
        double sum = vector[i];
        for (int p = i + 1; p < n; ++p)
            sum -= factor[p * n + i] * vector[p];
        vector[i] = sum / factor[i * n + i];
    }
}

// One family of the box's modes as a beam, each shape at the nodes per unit
// modal mass.
struct BeamModes
{
    int count { 0 };
    std::array<double, maxBeamModes> frequency {};
    std::array<bool, maxBeamModes> rigid {};
    std::array<std::array<double, beamNodes>, maxBeamModes> shape {};
};

// Scratch for designBody: about 3.5 MB, held with the engine's state.
constexpr int archStations = 160;
constexpr int archSamples = 24;

struct BodyWork
{
    std::array<double, static_cast<std::size_t>(maxBodyDofs) * maxBodyDofs> matrix {};
    std::array<double, maxBodyDofs> mass {}, values {}, scratch {};
    std::array<std::array<double, maxBodyDofs>, airSegments> compression {};
    std::array<std::array<double, maxBodyDofs>, barCoordinates> base {};
    std::array<Section, beamElements> sections {};
    BeamModes vertical {}, lateral {}, twist {};
    // The walls: their section, kept modes and the candidates they are
    // chosen from, and one order's strip matrices.
    StripSection strip {};
    WallModes walls {};
    // The body and limit `strip` and `walls` were designed for, so that a
    // second instrument on the same body (the two factory tunings, each in
    // its own engine, see setInstrument's `bodyFrom`) keeps them: the
    // walls' ninety strip eigenproblems are two fifths of a setup and
    // depend on nothing a tuning changes.
    BodySpec wallsBody {};
    double wallsLimit { 0.0 };
    bool wallsDesigned { false };
    WallCandidates candidates {};
    std::array<double, stripDofs * stripDofs> stripStiffness {}, stripMass {};
    // Each beam mode at the grid's stations along the body; each wall order
    // along the cavity and each wall mode across the body at the grid.
    std::array<std::array<std::array<double, gridAlong>, maxBeamModes>, 3> beamAtGrid {};
    std::array<std::array<double, gridAlong>, maxWallOrder + 1> wallAlong {};
    std::array<std::array<double, wallSamples>, maxWallModes> wallAcross {};
    std::array<std::array<double, wallSamples>, maxWallOrder + 1> orderSum {};
    // The arch (designBody): each wall order's along integral against each
    // other's, and each wall mode's outward motion across the top.
    std::array<std::array<double, maxWallOrder + 1>, maxWallOrder + 1> archAlong {};
    std::array<std::array<double, archSamples>, maxWallModes> archOut {};
    // Mechanism C wakari transverse ribs (3 Gauss-Legendre points per top facet).
    std::array<std::array<double, maxWallOrder + 1>, maxWallOrder + 1> wakariBendAlong {};
    std::array<std::array<double, maxWallOrder + 1>, maxWallOrder + 1> wakariTorsionAlong {};
    std::array<std::array<double, 3 * stripTop>, maxWallModes> wakariSlope {};
    std::array<std::array<double, 3 * stripTop>, maxWallModes> wakariCurvature {};
    std::array<double, gridPoints> area {}, displacement {};
    // At each microphone, then at each from the patch's image in the floor.
    std::array<std::array<double, gridPoints>, 4> distance {}, directivity {};
};

// The rigid box on its rests: 20-40 Hz, which Coaldrake found in every
// physical test of a koto (ICA 2019, Sec. 2.1; JASA 148 (2020) 3153).
constexpr double restHz = 30.0;
// Past about 1.5 kHz the box's cross-section no longer moves as one (its
// walls' own modes take over), so the beam keeps its modes below.
constexpr double beamLimitHz = 1500.0;

// Solves K y = w^2 M y for M diagonal (work.mass) and K in work.matrix (n x
// n), keeping the modes below beamLimitHz; every stride-th coordinate is a
// node's displacement. Rigid modes rest on restHz.
void keepBeamModes(BodyWork& work, int n, int stride, BeamModes& out) noexcept
{
    double* a = work.matrix.data();
    for (int i = 0; i < n; ++i)
        for (int j = 0; j < n; ++j)
            a[i * n + j] /= dspMath::Sqrt(work.mass[static_cast<std::size_t>(i)] * work.mass[static_cast<std::size_t>(j)]);
    symmetricEigen(a, n, work.values.data(), work.scratch.data());
    out = {};
    int rigid = 0;
    for (int j = 0; j < n && out.count < maxBeamModes; ++j)
    {
        double frequency = dspMath::Sqrt(std::max(0.0, work.values[static_cast<std::size_t>(j)])) / (2.0 * pi);
        const bool isRigid = frequency < 5.0;
        if (isRigid)
            frequency = restHz * (1.0 + 0.25 * rigid++);
        if (frequency >= beamLimitHz)
            break;
        const auto k = static_cast<std::size_t>(out.count++);
        out.frequency[k] = frequency;
        out.rigid[k] = isRigid;
        for (int node = 0; node < beamNodes; ++node)
            out.shape[k][static_cast<std::size_t>(node)]
                = a[j * n + stride * node] / dspMath::Sqrt(work.mass[static_cast<std::size_t>(stride * node)]);
    }
}

// Bending, vertical or lateral: Timoshenko elements (displacement and
// rotation at each node; Friedman and Kosmatka's stiffness, Comput. Struct.
// 47 (1993) 473) with lumped translational and rotary mass, the solid ends'
// masses at the end nodes, free at both ends.
void bendingModes(const BodySpec& body, bool vertical, BodyWork& work, BeamModes& out) noexcept
{
    constexpr int n = 2 * beamNodes;
    const double l = body.length / beamElements;
    std::fill(work.matrix.begin(), work.matrix.begin() + n * n, 0.0);
    std::fill(work.mass.begin(), work.mass.begin() + n, 0.0);
    for (int e = 0; e < beamElements; ++e)
    {
        const Section& s = work.sections[static_cast<std::size_t>(e)];
        const double ei = vertical ? s.bendingVertical : s.bendingLateral;
        const double shear = vertical ? s.shearVertical : s.shearLateral;
        const double phi = 12.0 * ei / (shear * l * l);
        const double scale = ei / ((1.0 + phi) * l * l * l);
        const double ke[4][4] {
            { 12.0, 6.0 * l, -12.0, 6.0 * l },
            { 6.0 * l, (4.0 + phi) * l * l, -6.0 * l, (2.0 - phi) * l * l },
            { -12.0, -6.0 * l, 12.0, -6.0 * l },
            { 6.0 * l, (2.0 - phi) * l * l, -6.0 * l, (4.0 + phi) * l * l } };
        for (int i = 0; i < 4; ++i)
            for (int j = 0; j < 4; ++j)
                work.matrix[static_cast<std::size_t>((2 * e + i) * n + 2 * e + j)] += scale * ke[i][j];
        const double translational = body.wood.density * s.area * l / 2.0;
        const double rotary = body.wood.density * (vertical ? s.inertiaVertical : s.inertiaLateral) * l / 2.0;
        for (int node = e; node <= e + 1; ++node)
        {
            work.mass[static_cast<std::size_t>(2 * node)] += translational;
            work.mass[static_cast<std::size_t>(2 * node + 1)] += rotary;
        }
    }
    work.mass[0] += body.headMass;
    work.mass[static_cast<std::size_t>(2 * beamElements)] += body.tailMass;
    keepBeamModes(work, n, 2, out);
}

// Twist about the box's axis: linear elements, GJ and the wall's polar
// inertia, each solid end as a block of its section.
void torsionModes(const BodySpec& body, BodyWork& work, BeamModes& out) noexcept
{
    constexpr int n = beamNodes;
    const double l = body.length / beamElements;
    std::fill(work.matrix.begin(), work.matrix.begin() + n * n, 0.0);
    std::fill(work.mass.begin(), work.mass.begin() + n, 0.0);
    for (int e = 0; e < beamElements; ++e)
    {
        const Section& s = work.sections[static_cast<std::size_t>(e)];
        const double k = s.torsion / l;
        work.matrix[static_cast<std::size_t>(e * n + e)] += k;
        work.matrix[static_cast<std::size_t>((e + 1) * n + e + 1)] += k;
        work.matrix[static_cast<std::size_t>(e * n + e + 1)] -= k;
        work.matrix[static_cast<std::size_t>((e + 1) * n + e)] -= k;
        const double polar = body.wood.density * (s.inertiaVertical + s.inertiaLateral) * l / 2.0;
        work.mass[static_cast<std::size_t>(e)] += polar;
        work.mass[static_cast<std::size_t>(e + 1)] += polar;
    }
    const Section& head = work.sections.front();
    const Section& tail = work.sections.back();
    work.mass[0] += body.headMass * (head.width * head.width + head.depth * head.depth) / 12.0;
    work.mass[static_cast<std::size_t>(beamElements)] += body.tailMass * (tail.width * tail.width + tail.depth * tail.depth) / 12.0;
    keepBeamModes(work, n, 1, out);
}

double beamAt(const BeamModes& modes, int k, double x, double length) noexcept
{
    const double u = std::clamp(x / length * beamElements, 0.0, static_cast<double>(beamElements));
    const int i = std::min(static_cast<int>(u), beamElements - 1);
    const double t = u - i;
    const auto& shape = modes.shape[static_cast<std::size_t>(k)];
    return (1.0 - t) * shape[static_cast<std::size_t>(i)] + t * shape[static_cast<std::size_t>(i + 1)];
}

// Designs the walls' modes below `limit` into work.walls (wallAllHz above).
void wallModes(const BodySpec& body, double limit, BodyWork& work) noexcept
{
    // Every field is a double, so the bytes compare the specs exactly.
    static_assert(sizeof(BodySpec) == 34 * sizeof(double) && std::is_trivially_copyable<BodySpec>::value,
                  "BodySpec is compared as bytes");
    if (work.wallsDesigned && work.wallsLimit == limit && dspMath::MemCmp(&work.wallsBody, &body, sizeof(BodySpec)) == 0)
        return;
    work.wallsDesigned = false;
    StripSection& s = work.strip;
    s = stripSection(body);
    const double length = body.cavityEnd - body.cavityStart;
    double* stiffness = work.stripStiffness.data();
    double* mass = work.stripMass.data();
    double* values = work.values.data();
    double* scratch = work.scratch.data();
    auto& candidates = work.candidates;
    candidates.count = 0;
    constexpr int n = stripDofs;
    // Far above the audio band: where the penalty puts the section's rigid
    // motions.
    constexpr double penalty = (2.0 * pi * 1.0e6) * (2.0 * pi * 1.0e6);
    for (int order = 1; order <= maxWallOrder; ++order)
    {
        const double k = order * pi / length;
        stripMatrices(body, s, k, stiffness, mass);
        // The section's rigid motions: across, up, and turning about its
        // centre of mass.
        double weight = 0.0, centre = 0.0;
        for (int node = 0; node < stripNodes; ++node)
        {
            weight += mass[(4 * node + 2) * n + 4 * node + 2];
            centre += mass[(4 * node + 2) * n + 4 * node + 2] * s.z[static_cast<std::size_t>(node)];
        }
        centre /= weight;
        std::array<std::array<double, stripDofs>, 3> rigid {}, massRigid {};
        for (int node = 0; node < stripNodes; ++node)
        {
            const auto i = static_cast<std::size_t>(4 * node);
            rigid[0][i + 1] = 1.0;
            rigid[1][i + 2] = 1.0;
            rigid[2][i + 1] = -(s.z[static_cast<std::size_t>(node)] - centre);
            rigid[2][i + 2] = s.y[static_cast<std::size_t>(node)];
            rigid[2][i + 3] = 1.0;
        }
        for (int r = 0; r < 3; ++r)
            for (int i = 0; i < n; ++i)
            {
                double sum = 0.0;
                for (int j = 0; j < n; ++j)
                    sum += mass[i * n + j] * rigid[static_cast<std::size_t>(r)][static_cast<std::size_t>(j)];
                massRigid[static_cast<std::size_t>(r)][static_cast<std::size_t>(i)] = sum;
            }
        double g[3][3] {};
        for (int r = 0; r < 3; ++r)
            for (int q = 0; q < 3; ++q)
                for (int i = 0; i < n; ++i)
                    g[r][q] += rigid[static_cast<std::size_t>(r)][static_cast<std::size_t>(i)]
                             * massRigid[static_cast<std::size_t>(q)][static_cast<std::size_t>(i)];
        const double det = g[0][0] * (g[1][1] * g[2][2] - g[1][2] * g[2][1]) - g[0][1] * (g[1][0] * g[2][2] - g[1][2] * g[2][0])
                         + g[0][2] * (g[1][0] * g[2][1] - g[1][1] * g[2][0]);
        double inverse[3][3];
        for (int r = 0; r < 3; ++r)
            for (int q = 0; q < 3; ++q)
            {
                const int r1 = (q + 1) % 3, r2 = (q + 2) % 3, q1 = (r + 1) % 3, q2 = (r + 2) % 3;
                inverse[r][q] = (g[r1][q1] * g[r2][q2] - g[r1][q2] * g[r2][q1]) / det;
            }
        for (int i = 0; i < n; ++i)
            for (int j = 0; j < n; ++j)
            {
                double sum = 0.0;
                for (int r = 0; r < 3; ++r)
                    for (int q = 0; q < 3; ++q)
                        sum += massRigid[static_cast<std::size_t>(r)][static_cast<std::size_t>(i)] * inverse[r][q]
                             * massRigid[static_cast<std::size_t>(q)][static_cast<std::size_t>(j)];
                stiffness[i * n + j] += penalty * sum;
            }

        generalizedEigen(stiffness, mass, n, values, scratch);
        bool any = false;
        for (int q = 0; q < n; ++q)
        {
            const double frequency = dspMath::Sqrt(std::max(0.0, values[q])) / (2.0 * pi);
            if (frequency >= limit)
                break;
            if (frequency < 20.0)
                continue;
            any = true;
            // Back to the nodes, per unit modal mass over the cavity (its
            // along-body integral is Lc / 2), and each node's share of the
            // kinetic energy (M phi = L y).
            std::array<double, stripDofs> phi {}, energy {};
            for (int i = 0; i < n; ++i)
                phi[static_cast<std::size_t>(i)] = stiffness[q * n + i];
            for (int i = 0; i < n; ++i)
            {
                double sum = 0.0;
                for (int p = 0; p <= i; ++p)
                    sum += mass[i * n + p] * phi[static_cast<std::size_t>(p)];
                energy[static_cast<std::size_t>(i)] = sum;
            }
            backSubstitute(mass, n, phi.data());
            double total = 0.0, top = 0.0;
            for (int node = 0; node < stripNodes; ++node)
                for (int d = 1; d <= 2; ++d)
                {
                    const auto i = static_cast<std::size_t>(4 * node + d);
                    const double e = phi[i] * energy[i];
                    total += e;
                    if (node >= firstTopNode && node <= secondSideNode)
                        top += e;
                }
            const double share = total > 0.0 ? top / total : 0.0;
            if (frequency >= wallAllHz && share < 0.5)
                continue;
            int slot = candidates.count;
            if (candidates.count >= maxWallCandidates)
            {
                slot = 0;
                for (int c = 1; c < candidates.count; ++c)
                    if (candidates.frequency[static_cast<std::size_t>(c)] > candidates.frequency[static_cast<std::size_t>(slot)])
                        slot = c;
                if (candidates.frequency[static_cast<std::size_t>(slot)] <= frequency)
                    continue;
            }
            else
                ++candidates.count;
            const auto c = static_cast<std::size_t>(slot);
            candidates.order[c] = order;
            candidates.frequency[c] = frequency;
            candidates.topShare[c] = share;
            const double scale = dspMath::Sqrt(2.0 / length);
            for (int node = 0; node < stripNodes; ++node)
                for (int d = 0; d < 3; ++d)
                    candidates.shape[c][static_cast<std::size_t>(3 * node + d)] = scale * phi[static_cast<std::size_t>(4 * node + 1 + d)];
        }
        if (!any)
            break;
    }

    // Lowest first; every one below wallAllHz, then one of each run above.
    std::array<int, maxWallCandidates> sorted {};
    for (int c = 0; c < candidates.count; ++c)
        sorted[static_cast<std::size_t>(c)] = c;
    std::sort(sorted.begin(), sorted.begin() + candidates.count, [&] (int a, int b)
              { return candidates.frequency[static_cast<std::size_t>(a)] < candidates.frequency[static_cast<std::size_t>(b)]; });
    int low = 0;
    while (low < candidates.count && candidates.frequency[static_cast<std::size_t>(sorted[static_cast<std::size_t>(low)])] < wallAllHz)
        ++low;
    low = std::min(low, maxWallModes);
    const int high = candidates.count - low;
    const int room = maxWallModes - low;
    // As many runs as runs of equal length fitting the room make.
    const int run = high > 0 && room > 0 ? (high + room - 1) / room : 1;
    const int runs = room > 0 ? (high + run - 1) / run : 0;
    WallModes& out = work.walls;
    out = {};
    // A kept mode scaled by s to stand for a run of N carries the run's
    // motion at the ji, s^2 = N for alike modes, so the strings lose to it
    // what they lose to the run. Its radiation must not be scaled again: the
    // run's modes radiate with unrelated signs and add in power, N times one
    // mode's, where a mode s times as large both driven and radiating
    // radiates s^4 = N^2 times. So it radiates with its own unscaled shape.
    // Until 0.8.0 it did not, and the walls above 3 kHz radiated up to 10 dB
    // too much: against the same body with every wall mode to 12.5 kHz kept
    // (1467 modes), the demos' sixth octaves from 3.2 to 5.6 kHz sat 5-11 dB
    // high, and with this 1-4 dB.
    const auto keep = [&] (int c, double scale)
    {
        const auto k = static_cast<std::size_t>(out.count++);
        const auto from = static_cast<std::size_t>(c);
        out.radiationScale[k] = 1.0 / scale;
        out.order[k] = candidates.order[from];
        out.frequency[k] = candidates.frequency[from];
        double volume = 0.0;
        for (int i = 0; i < 3 * stripNodes; ++i)
            out.shape[k][static_cast<std::size_t>(i)] = scale * candidates.shape[from][static_cast<std::size_t>(i)];
        for (int e = 0; e < stripNodes; ++e)
        {
            const int i = e, j = (e + 1) % stripNodes;
            const double dy = s.y[static_cast<std::size_t>(j)] - s.y[static_cast<std::size_t>(i)];
            const double dz = s.z[static_cast<std::size_t>(j)] - s.z[static_cast<std::size_t>(i)];
            const double b = dspMath::Sqrt(dy * dy + dz * dz), cs = dy / b, sn = dz / b;
            const auto& shape = out.shape[k];
            const double w1 = sn * shape[static_cast<std::size_t>(3 * i)] - cs * shape[static_cast<std::size_t>(3 * i + 1)];
            const double w2 = sn * shape[static_cast<std::size_t>(3 * j)] - cs * shape[static_cast<std::size_t>(3 * j + 1)];
            volume += 0.5 * b * (w1 + w2)
                    + b * b / 12.0 * (shape[static_cast<std::size_t>(3 * j + 2)] - shape[static_cast<std::size_t>(3 * i + 2)]);
        }
        out.volume[k] = volume;
    };
    for (int i = 0; i < low; ++i)
        keep(sorted[static_cast<std::size_t>(i)], 1.0);
    // The runs lengthen in proportion to frequency: each candidate weighs
    // 1/f, and each run takes an equal share of the weight still left (at
    // least one candidate, the last run the rest). So the walls are finest
    // from 3 to 6 kHz, where the upper strings' partials are strong, and
    // coarsest toward 16 kHz. Until 0.9.0 the runs were of equal length.
    // Against the same body with every wall mode to 12.5 kHz kept (1467
    // modes), the demos' sixth octaves from 4.5 to 5.6 kHz then stood a
    // mean 5.1 dB over a line through their 2-11 kHz spectrum, where that
    // body's stand 2.6, and they stand 2.4 with these runs; from 5.6 to 11
    // kHz the demos' sixth octaves sit a mean 1.3 dB from that body's, where
    // they sat 2.4.
    double weightLeft = 0.0;
    for (int i = low; i < candidates.count; ++i)
        weightLeft += 1.0 / candidates.frequency[static_cast<std::size_t>(sorted[static_cast<std::size_t>(i)])];
    for (int r = 0, first = low; r < runs; ++r)
    {
        const int runsLeft = runs - r;
        int last = first;
        double weight = 0.0;
        if (runsLeft == 1)
            last = candidates.count;
        else
            while (last < candidates.count - (runsLeft - 1))
            {
                weight += 1.0 / candidates.frequency[static_cast<std::size_t>(sorted[static_cast<std::size_t>(last++)])];
                if (weight >= weightLeft / runsLeft)
                    break;
            }
        weightLeft -= weight;
        int best = sorted[static_cast<std::size_t>(first)];
        double shares = 0.0;
        for (int i = first; i < last; ++i)
        {
            const int c = sorted[static_cast<std::size_t>(i)];
            shares += candidates.topShare[static_cast<std::size_t>(c)];
            if (candidates.topShare[static_cast<std::size_t>(c)] > candidates.topShare[static_cast<std::size_t>(best)])
                best = c;
        }
        if (out.count < maxWallModes)
            keep(best, dspMath::Sqrt(shares / candidates.topShare[static_cast<std::size_t>(best)]));
        first = last;
    }
    work.wallsBody = body;
    work.wallsLimit = limit;
    work.wallsDesigned = true;
}

// How the parts lose energy, as each coupled mode's kinetic energy is shared
// among them (designBody). The box on its rests: estimated, a heavy damped
// support. The box bending and twisting along its length: paulownia's own
// Q along the grain, 140 (Coaldrake, JASA 148 (2020) 3153, Table I; 60
// across it), with nothing added for joints, as the walls take the wood's
// own across the grain (woodQ). Until 0.25.6 it was an estimate of 60 for
// the glued box with its back board, joints and rests; G3's fundamental,
// on the 195 Hz twist, then fell 40 dB/s from 0.14 to 0.74 s, 2.9 times as
// fast as 35 recorded G3s, and falls 24 dB/s, 2.0 times, with 140. The
// physics and the recordings left the two even, so 140 was chosen by ear
// (Docs/decisions.md, 2026-11-09). The ji on its feet: estimated, on the
// soft top.
constexpr double restQ = 8.0;
constexpr double boxQ = 140.0;
constexpr double bridgeQ = 30.0;

// Designs the body's coupled modes into `modes`, lowest first, and returns
// how many there are. A mode's participations are its displacement at each
// string's ji, the top of the ji: heave at the string's index, rock across
// the top at maxStrings + index.
int designBody(const InstrumentSpec& instrument, int stringCount, double fs, BodyWork& work,
               std::array<Mode, maxModes>& modes, const PhysicalRealism& realism) noexcept
{
    const auto& activeStrikes = realism.allEnabled() ? strikeKeys : baselineStrikeKeys;
    const BodySpec& body = instrument.body;
    const double length = body.length;
    const double frequencyLimit = std::min(20000.0, 0.45 * fs);

    for (int e = 0; e < beamElements; ++e)
    {
        const double x = (e + 0.5) * length / beamElements;
        work.sections[static_cast<std::size_t>(e)] = sectionAt(body, x, x > body.cavityStart && x < body.cavityEnd);
    }
    bendingModes(body, true, work, work.vertical);
    bendingModes(body, false, work, work.lateral);
    torsionModes(body, work, work.twist);
    wallModes(body, std::min(16000.0, frequencyLimit), work);
    const WallModes& walls = work.walls;
    const StripSection& strip = work.strip;
    const double cavity = body.cavityEnd - body.cavityStart;
    const auto wallAlongAt = [&] (int order, double x)
    {
        const double u = (x - body.cavityStart) / cavity;
        return u > 0.0 && u < 1.0 ? dspMath::Sin(order * pi * u) : 0.0;
    };

    // The coordinates: the beam's modes and the walls' (unit modal mass),
    // the volumes of air passing between the cavity's segments and out of
    // each hole, and each ji's heave and rock.
    const BeamModes* const families[3] { &work.vertical, &work.lateral, &work.twist };
    const int lateralBase = work.vertical.count;
    const int twistBase = lateralBase + work.lateral.count;
    const int familyBase[3] { 0, lateralBase, twistBase };
    const int wallBase = twistBase + work.twist.count;
    const int columnBase = wallBase + walls.count;
    const int holeBase = columnBase + airSegments - 1;
    const int heaveBase = holeBase + holeCount;
    const int rockBase = heaveBase + stringCount;
    const int n = rockBase + stringCount;
    const auto at = [&] (int i, int j) -> double& { return work.matrix[static_cast<std::size_t>(i * n + j)]; };
    std::fill(work.matrix.begin(), work.matrix.begin() + n * n, 0.0);
    auto& mass = work.mass;
    for (int f = 0; f < 3; ++f)
        for (int j = 0; j < families[f]->count; ++j)
        {
            const double omega = 2.0 * pi * families[f]->frequency[static_cast<std::size_t>(j)];
            at(familyBase[f] + j, familyBase[f] + j) = omega * omega;
            mass[static_cast<std::size_t>(familyBase[f] + j)] = 1.0;
        }
    for (int j = 0; j < walls.count; ++j)
    {
        const double omega = 2.0 * pi * walls.frequency[static_cast<std::size_t>(j)];
        at(wallBase + j, wallBase + j) = omega * omega;
        mass[static_cast<std::size_t>(wallBase + j)] = 1.0;
    }

    // The top is arched along the body, its depth rising as sin(pi x / L)
    // (sectionAt), so it curves along it by 1/R = (middleDepth - endDepth)
    // (pi / L)^2 sin(pi x / L), 1 / 5.6 m in the middle. Moving out by w
    // stretches a shell curved so by w / R along it, and the box's bending
    // stretches the top by -lever w'' (lever: the top's mid-thickness over
    // the section's centroid). Its longitudinal strain energy, 1/2 E_L t
    // (-lever w'' + w / R)^2 over the top, couples the vertical bending to
    // the walls' modes and stiffens them by E_L t (w / R)^2: the box changes
    // its volume as it bends, which a straight box cannot, so its first
    // bending radiates as Coaldrake's acoustic camera found it does (ICA
    // 2019). The top's own give along the body is left out (it moves as the
    // box's section), so this is the coupling's upper bound. The strip
    // section's span stands for the top's width at every station, as it
    // does for the walls' own modes.
    {
        const double ea = body.wood.eL * body.topThickness;
        const double dy = 2.0 * strip.halfSpan / archSamples, dx = cavity / archStations;
        const double h = length / beamElements;
        // The top's lever is quadratic across it (topSurface), so each wall
        // mode needs only its outward motion's zeroth and second moments.
        std::array<double, maxWallModes> moment0 {}, moment2 {};
        for (int iy = 0; iy < archSamples; ++iy)
        {
            const double y = strip.halfSpan * (2.0 * (iy + 0.5) / archSamples - 1.0);
            int e;
            double t;
            topFacet(strip, y, e, t);
            for (int k = 0; k < walls.count; ++k)
            {
                double across, up, out;
                wallDisplacement(strip, walls.shape[static_cast<std::size_t>(k)], e, t, across, up, out);
                work.archOut[static_cast<std::size_t>(k)][static_cast<std::size_t>(iy)] = out;
                moment0[static_cast<std::size_t>(k)] += out * dy;
                moment2[static_cast<std::size_t>(k)] += y * y * out * dy;
            }
        }
        std::array<bool, maxWallOrder + 1> used {};
        for (int k = 0; k < walls.count; ++k)
            used[static_cast<std::size_t>(walls.order[static_cast<std::size_t>(k)])] = true;
        for (auto& row : work.archAlong)
            row.fill(0.0);
        for (int ix = 0; ix < archStations; ++ix)
        {
            const double x = body.cavityStart + (ix + 0.5) * dx;
            const double curvature = (body.middleDepth - body.endDepth) * (pi / length) * (pi / length)
                                   * dspMath::Sin(pi * x / length);
            const Section section = sectionAt(body, x, true);
            const double crown = std::min(body.crown, 0.5 * section.depth);
            // lever(y) = rise - crown (2y / width)^2, rise its value on the axis.
            const double rise = section.sideHeight + crown - 0.5 * body.topThickness - section.centroid;
            const double fall = 4.0 * crown / (section.width * section.width);
            for (int j = 0; j < work.vertical.count; ++j)
            {
                const double bend = (beamAt(work.vertical, j, x + h, length) - 2.0 * beamAt(work.vertical, j, x, length)
                                     + beamAt(work.vertical, j, x - h, length)) / (h * h);
                for (int k = 0; k < walls.count; ++k)
                {
                    const auto kk = static_cast<std::size_t>(k);
                    const double along = wallAlongAt(walls.order[kk], x);
                    const double coupling = -ea * bend * curvature * along
                                          * (rise * moment0[kk] - fall * moment2[kk]) * dx;
                    at(j, wallBase + k) += coupling;
                    at(wallBase + k, j) += coupling;
                }
            }
            for (int a = 1; a <= maxWallOrder; ++a)
            {
                if (!used[static_cast<std::size_t>(a)])
                    continue;
                for (int b = a; b <= maxWallOrder; ++b)
                    if (used[static_cast<std::size_t>(b)])
                        work.archAlong[static_cast<std::size_t>(a)][static_cast<std::size_t>(b)]
                            += curvature * curvature * wallAlongAt(a, x) * wallAlongAt(b, x) * dx;
            }
        }
        for (int k = 0; k < walls.count; ++k)
            for (int l = k; l < walls.count; ++l)
            {
                const int a = std::min(walls.order[static_cast<std::size_t>(k)], walls.order[static_cast<std::size_t>(l)]);
                const int b = std::max(walls.order[static_cast<std::size_t>(k)], walls.order[static_cast<std::size_t>(l)]);
                const double along = work.archAlong[static_cast<std::size_t>(a)][static_cast<std::size_t>(b)];
                if (along == 0.0)
                    continue;
                double across = 0.0;
                for (int iy = 0; iy < archSamples; ++iy)
                    across += work.archOut[static_cast<std::size_t>(k)][static_cast<std::size_t>(iy)]
                            * work.archOut[static_cast<std::size_t>(l)][static_cast<std::size_t>(iy)];
                const double stiffness = ea * along * across * dy;
                at(wallBase + k, wallBase + l) += stiffness;
                if (l != k)
                    at(wallBase + l, wallBase + k) += stiffness;
            }
    }

    // Mechanism C (part 1): 4 discrete internal paulownia wakari transverse
    // ribs at Coaldrake's CT-scanned stations (0.44, 0.80, 1.17, 1.54 m).
    // Grain runs across the top (E_L = 5.6 GPa, G_LT = 0.37 GPa [reported]),
    // feathered parabolically h(y) = h0 (1 - (y / halfSpan)^2) to zero at the
    // side walls so >75% of the cavity stays open and corner hinges are free.
    // Non-uniform transverse flexure (w'' - mean(w'')) plus Saint-Venant
    // longitudinal torsion stiffens antisymmetric S-rocking and multi-lobe local
    // top compliance under the ji feet (G4-A5) without clamping D4's 299 Hz
    // symmetric breathing mode. Zero extra modes.
    if (realism.wakariAndFloorLoading)
    {
        constexpr std::array<double, 3> gaussT {
            0.5 - 0.3872983346207417, 0.5, 0.5 + 0.3872983346207417
        };
        constexpr std::array<double, 3> gaussW {
            5.0 / 18.0, 8.0 / 18.0, 5.0 / 18.0
        };
        constexpr int ribSamples = 3 * stripTop;
        std::array<double, ribSamples> eiWeight {}, gjWeight {}, normYSq {};
        double wSum0 = 0.0, wSum2 = 0.0, wSum4 = 0.0;
        for (int f = 0; f < stripTop; ++f)
        {
            const int e = firstTopNode + f;
            const int i = e, j = (e + 1) % stripNodes;
            const double yi = strip.y[static_cast<std::size_t>(i)];
            const double dy = strip.y[static_cast<std::size_t>(j)] - yi;
            const double dz = strip.z[static_cast<std::size_t>(j)] - strip.z[static_cast<std::size_t>(i)];
            const double b = dspMath::Sqrt(dy * dy + dz * dz);
            for (int q = 0; q < 3; ++q)
            {
                const auto idx = static_cast<std::size_t>(3 * f + q);
                const double y = yi + gaussT[static_cast<std::size_t>(q)] * dy;
                const double normY = std::clamp(y / strip.halfSpan, -1.0, 1.0);
                const double u2 = normY * normY;
                normYSq[idx] = u2;
                const double hRib = wakariCrownHeight * std::max(0.0, 1.0 - u2);
                const double ds = b * gaussW[static_cast<std::size_t>(q)];
                // Centroidal transverse bending EI_rib(y) * ds.
                const double eiw = (body.wood.eL * wakariWidth * hRib * hRib * hRib / 12.0) * ds;
                eiWeight[idx] = eiw;
                wSum0 += eiw;
                wSum2 += eiw * u2;
                wSum4 += eiw * u2 * u2;
                // Saint-Venant rectangular torsion GJ_rib(y) * wakariWidth * ds.
                const double aMax = std::max(wakariWidth, hRib);
                const double aMin = std::min(wakariWidth, hRib);
                const double jTorsion = aMax > 0.0
                    ? (1.0 / 3.0) * aMax * aMin * aMin * aMin * std::max(0.1, 1.0 - 0.63 * (aMin / aMax))
                    : 0.0;
                gjWeight[idx] = body.wood.gLT * jTorsion * wakariWidth * ds;
            }
        }
        // Project symmetric 1-lobe arch breathing curvature {1, (y/halfSpan)^2}
        // out of wakari flexure: an un-tied internal arch rib translates with
        // the m = 1 symmetric shell breathing mode (keeping D4's 299 Hz mode
        // intact) while resisting 100% of antisymmetric ji-foot S-rocking
        // (odd in y, orthogonal to 1 and y^2) and >=3-lobe local top flexure.
        const double invW0 = wSum0 > 0.0 ? 1.0 / wSum0 : 0.0;
        const double u2Mean = wSum2 * invW0;
        const double u2Var = std::max(1.0e-18, wSum4 - wSum2 * u2Mean);
        for (int k = 0; k < walls.count; ++k)
        {
            const auto kk = static_cast<std::size_t>(k);
            const auto& shape = walls.shape[kk];
            // Unscale lumped run modes (wallModes' keep() scaled shape by sqrt(N)
            // for bridge drive while keeping unit modal mass on at(wallBase+k)).
            const double unscale = walls.radiationScale[kk];
            double proj0 = 0.0, proj2 = 0.0;
            for (int f = 0; f < stripTop; ++f)
            {
                const int e = firstTopNode + f;
                const int i = e, j = (e + 1) % stripNodes;
                const double dy = strip.y[static_cast<std::size_t>(j)] - strip.y[static_cast<std::size_t>(i)];
                const double dz = strip.z[static_cast<std::size_t>(j)] - strip.z[static_cast<std::size_t>(i)];
                const double b = dspMath::Sqrt(dy * dy + dz * dz), c = dy / b, sn = dz / b;
                const double w1 = unscale * (sn * shape[static_cast<std::size_t>(3 * i)] - c * shape[static_cast<std::size_t>(3 * i + 1)]);
                const double w2 = unscale * (sn * shape[static_cast<std::size_t>(3 * j)] - c * shape[static_cast<std::size_t>(3 * j + 1)]);
                const double r1 = -unscale * shape[static_cast<std::size_t>(3 * i + 2)];
                const double r2 = -unscale * shape[static_cast<std::size_t>(3 * j + 2)];
                for (int q = 0; q < 3; ++q)
                {
                    const auto idx = static_cast<std::size_t>(3 * f + q);
                    const double t = gaussT[static_cast<std::size_t>(q)];
                    const double dwDs = (6.0 * t * (t - 1.0) * (w1 - w2)
                                         + b * (1.0 - 4.0 * t + 3.0 * t * t) * r1
                                         + b * (3.0 * t * t - 2.0 * t) * r2) / b;
                    const double d2wDs2 = ((12.0 * t - 6.0) * (w1 - w2)
                                           + b * (6.0 * t - 4.0) * r1
                                           + b * (6.0 * t - 2.0) * r2) / (b * b);
                    work.wakariSlope[kk][idx] = dwDs;
                    work.wakariCurvature[kk][idx] = d2wDs2;
                    proj0 += eiWeight[idx] * d2wDs2;
                    proj2 += eiWeight[idx] * (normYSq[idx] - u2Mean) * d2wDs2;
                }
            }
            const double c0 = proj0 * invW0;
            const double c2 = proj2 / u2Var;
            for (std::size_t idx = 0; idx < static_cast<std::size_t>(ribSamples); ++idx)
                work.wakariCurvature[kk][idx] -= c0 + c2 * (normYSq[idx] - u2Mean);
        }
        std::array<bool, maxWallOrder + 1> used {};
        for (int k = 0; k < walls.count; ++k)
            used[static_cast<std::size_t>(walls.order[static_cast<std::size_t>(k)])] = true;
        for (auto& row : work.wakariBendAlong)
            row.fill(0.0);
        for (auto& row : work.wakariTorsionAlong)
            row.fill(0.0);
        for (double xr : wakariPositions)
        {
            const double u = (xr - body.cavityStart) / cavity;
            if (!(u > 0.0 && u < 1.0))
                continue;
            for (int a = 1; a <= maxWallOrder; ++a)
            {
                if (!used[static_cast<std::size_t>(a)])
                    continue;
                double sinA = 0.0, cosA = 0.0;
                dspMath::SinCos(a * pi * u, sinA, cosA);
                const double ka = (a * pi / cavity) * cosA;
                for (int b = a; b <= maxWallOrder; ++b)
                {
                    if (!used[static_cast<std::size_t>(b)])
                        continue;
                    double sinB = 0.0, cosB = 0.0;
                    dspMath::SinCos(b * pi * u, sinB, cosB);
                    const double kb = (b * pi / cavity) * cosB;
                    work.wakariBendAlong[static_cast<std::size_t>(a)][static_cast<std::size_t>(b)] += sinA * sinB;
                    if (a >= 2 && b >= 2)
                        work.wakariTorsionAlong[static_cast<std::size_t>(a)][static_cast<std::size_t>(b)] += ka * kb;
                }
            }
        }
        // Timoshenko transverse shear reduction 1 / (1 + Phi_k) per wall mode
        // (matching bendingModes' 5/6 G A shear law): orthotropic paulownia has
        // E_L / G_LT = 15.1 [reported], so 500-1500 Hz ji-rocking modes bend
        // stiffly while ~19-20 kHz short-wavelength ripples shear instead of
        // crossing the 20 kHz ceiling (preserving all 244 coupled body modes).
        std::array<double, maxWallModes> shearFactor {};
        const double shearLengthSq = (6.0 / 5.0) * (body.wood.eL / std::max(1.0e6, body.wood.gLT))
                                   * (0.67 * wakariCrownHeight) * (0.67 * wakariCrownHeight);
        for (int k = 0; k < walls.count; ++k)
        {
            const auto kk = static_cast<std::size_t>(k);
            double curvEnergy = 0.0, slopeEnergy = 0.0;
            for (std::size_t idx = 0; idx < static_cast<std::size_t>(ribSamples); ++idx)
            {
                curvEnergy += eiWeight[idx] * work.wakariCurvature[kk][idx] * work.wakariCurvature[kk][idx];
                slopeEnergy += eiWeight[idx] * work.wakariSlope[kk][idx] * work.wakariSlope[kk][idx];
            }
            const double kySq = slopeEnergy > 1.0e-18 ? (curvEnergy / slopeEnergy) : 0.0;
            shearFactor[kk] = 1.0 / dspMath::Sqrt(1.0 + shearLengthSq * kySq);
        }
        for (int k = 0; k < walls.count; ++k)
            for (int l = k; l < walls.count; ++l)
            {
                const auto kk = static_cast<std::size_t>(k);
                const auto ll = static_cast<std::size_t>(l);
                const int a = std::min(walls.order[kk], walls.order[ll]);
                const int b = std::max(walls.order[kk], walls.order[ll]);
                const double bendAlong = work.wakariBendAlong[static_cast<std::size_t>(a)][static_cast<std::size_t>(b)];
                const double torsAlong = work.wakariTorsionAlong[static_cast<std::size_t>(a)][static_cast<std::size_t>(b)];
                if (bendAlong == 0.0 && torsAlong == 0.0)
                    continue;
                double bendAcross = 0.0, torsAcross = 0.0;
                for (std::size_t idx = 0; idx < static_cast<std::size_t>(ribSamples); ++idx)
                {
                    bendAcross += eiWeight[idx] * work.wakariCurvature[kk][idx] * work.wakariCurvature[ll][idx];
                    torsAcross += gjWeight[idx] * work.wakariSlope[kk][idx] * work.wakariSlope[ll][idx];
                }
                const double timoshenko = shearFactor[kk] * shearFactor[ll];
                const double deltaK = timoshenko * (bendAlong * bendAcross + torsAlong * torsAcross);
                at(wallBase + k, wallBase + l) += deltaK;
                if (l != k)
                    at(wallBase + l, wallBase + k) += deltaK;
            }
    }

    // The air: a chain of segments along the cavity, each a compliance
    // rho c^2 / V, the air between neighbours a mass rho dx / S, closed at
    // both ends; each hole a plug of air rho l / S, l the back's thickness
    // with the end corrections of a hole flanged on both sides (1.7 r). A
    // segment is compressed by the air it gains and by its walls moving in: Christensen and Vistisen's Helmholtz resonator on a
    // flexible wall (JASA 68(3) 1980) along a long cavity.
    const double segment = (body.cavityEnd - body.cavityStart) / airSegments;
    std::array<double, airSegments> compliance {};
    for (int i = 0; i < airSegments; ++i)
    {
        const double x = body.cavityStart + (i + 0.5) * segment;
        compliance[static_cast<std::size_t>(i)] = airDensity * soundSpeed * soundSpeed
                                                / (sectionAt(body, x, true).cavity * segment);
    }
    for (int i = 0; i + 1 < airSegments; ++i)
    {
        const double face = sectionAt(body, body.cavityStart + (i + 1) * segment, true).cavity;
        mass[static_cast<std::size_t>(columnBase + i)] = airDensity * segment / face;
    }
    std::array<double, holeCount> holeFloorShare {};
    std::array<double, holeCount> holeBaffleArea {};
    if (realism.wakariAndFloorLoading)
    {
        // Mechanism C (part 2): Floor-clearance radial air-mass loading and
        // back-board squeeze-film cavity coupling across the 8 cm -> 1 cm
        // tatami floor wedge [reported]. Exterior radial slot inertance between
        // the flat back-board strip (half-width b_h, conformal radius 4 b_h / pi)
        // and the floor g_h below is evaluated by the 3D Neumann image series.
        // In addition, vertical box motion squeezing the annular back-board
        // baffle pi (b_h^2 - a_h^2) against the floor gap divides by inertance
        // ratio deltaM_h / (M_free,h + deltaM_h) into cavity air compression,
        // reinforcing low D3-A3 fundamentals while hybridizing 94 Hz air damping.
        for (int h = 0; h < holeCount; ++h)
        {
            const SoundHole& hole = body.holes[static_cast<std::size_t>(h)];
            const double a = hole.radius;
            const double mFree = airDensity * (body.backThickness + 1.7 * a) / (pi * a * a);
            const double xh = std::clamp(hole.position, 0.0, length);
            const double gap = std::max(0.004, body.headClearance
                + (body.tailClearance - body.headClearance) * (xh / length));
            const double halfWidth = std::max(a * 1.05, 0.5 * sectionAt(body, xh, true).width);
            const double conformalRadius = (4.0 / pi) * halfWidth;
            double imageSum = 0.0;
            for (int img = 1; img <= 12; ++img)
            {
                const double zImg = 2.0 * static_cast<double>(img) * gap;
                imageSum += 1.0 / dspMath::Hypot(zImg, a) - 1.0 / dspMath::Hypot(zImg, conformalRadius);
            }
            const double deltaExterior = tatamiFloorInertanceShare * (airDensity / pi) * std::max(0.0, imageSum);
            const double mTotal = mFree + deltaExterior;
            mass[static_cast<std::size_t>(holeBase + h)] = mTotal;
            holeFloorShare[static_cast<std::size_t>(h)] = mTotal > 0.0 ? (deltaExterior / mTotal) : 0.0;
            holeBaffleArea[static_cast<std::size_t>(h)] = pi * std::max(0.0, halfWidth * halfWidth - a * a);
        }
    }
    else
    {
        for (int h = 0; h < holeCount; ++h)
        {
            const SoundHole& hole = body.holes[static_cast<std::size_t>(h)];
            mass[static_cast<std::size_t>(holeBase + h)] = airDensity * (body.backThickness + 1.7 * hole.radius)
                                                         / (pi * hole.radius * hole.radius);
        }
    }
    for (auto& row : work.compression)
        std::fill(row.begin(), row.begin() + n, 0.0);
    for (int i = 0; i + 1 < airSegments; ++i)
    {
        work.compression[static_cast<std::size_t>(i)][static_cast<std::size_t>(columnBase + i)] -= 1.0;
        work.compression[static_cast<std::size_t>(i + 1)][static_cast<std::size_t>(columnBase + i)] += 1.0;
    }
    for (int h = 0; h < holeCount; ++h)
    {
        const double xh = body.holes[static_cast<std::size_t>(h)].position;
        const int i = std::clamp(static_cast<int>((xh - body.cavityStart) / segment), 0, airSegments - 1);
        work.compression[static_cast<std::size_t>(i)][static_cast<std::size_t>(holeBase + h)] -= 1.0;
        if (realism.wakariAndFloorLoading)
        {
            const double floorPump = holeFloorShare[static_cast<std::size_t>(h)]
                                   * holeBaffleArea[static_cast<std::size_t>(h)];
            for (int j = 0; j < work.vertical.count; ++j)
                work.compression[static_cast<std::size_t>(i)][static_cast<std::size_t>(j)]
                    -= floorPump * beamAt(work.vertical, j, std::clamp(xh, 0.0, length), length);
        }
    }
    // A wall mode's volume over each segment, moving out of the box taking
    // air from it.
    const auto wallVolume = [&] (int j, double from, double to)
    {
        const int m = walls.order[static_cast<std::size_t>(j)];
        return walls.volume[static_cast<std::size_t>(j)] * cavity / (m * pi)
             * (dspMath::Cos(m * pi * from / cavity) - dspMath::Cos(m * pi * to / cavity));
    };
    for (int j = 0; j < walls.count; ++j)
        for (int i = 0; i < airSegments; ++i)
            work.compression[static_cast<std::size_t>(i)][static_cast<std::size_t>(wallBase + j)]
                -= wallVolume(j, i * segment, (i + 1) * segment);
    const int firstCompressed = realism.wakariAndFloorLoading ? 0 : wallBase;
    for (int p = firstCompressed; p < heaveBase; ++p)
        for (int q = p; q < heaveBase; ++q)
        {
            double sum = 0.0;
            for (int i = 0; i < airSegments; ++i)
                sum += compliance[static_cast<std::size_t>(i)] * work.compression[static_cast<std::size_t>(i)][static_cast<std::size_t>(p)]
                     * work.compression[static_cast<std::size_t>(i)][static_cast<std::size_t>(q)];
            at(p, q) += sum;
            if (q != p)
                at(q, p) += sum;
        }

    // Each ji: its top heaves on its feet's stiffness over the top's mean
    // heave under its two feet (the box's bending and twist, the walls' own
    // modes), and rocks across the top over the base's motion at the
    // string's height: the box's sway, its twist about its axis, the top
    // moving across under it and the ji tilting with the top's slope between
    // its feet.
    const double heaveMass = body.bridgeMass, rockMass = body.bridgeMass / 3.0;
    const double heaveStiffness = heaveMass * dspMath::Pow(2.0 * pi * body.bridgeHeaveHz, 2.0);
    const double rockStiffness = rockMass * dspMath::Pow(2.0 * pi * body.bridgeRockHz, 2.0);
    for (int index = 0; index < stringCount; ++index)
    {
        const auto i = static_cast<std::size_t>(index);
        const double x = body.ryukaku + instrument.strings[i].length;
        const double y = (index - 0.5 * (stringCount - 1)) * body.stringSpacing;
        const Section section = sectionAt(body, x, x > body.cavityStart && x < body.cavityEnd);
        const double crown = std::min(body.crown, 0.5 * section.depth);
        const double lever = topSurface(section, crown, y) - section.centroid + body.bridgeHeight;
        auto& heave = work.base[i];
        auto& rock = work.base[maxStrings + i];
        std::fill(heave.begin(), heave.begin() + n, 0.0);
        std::fill(rock.begin(), rock.begin() + n, 0.0);
        for (int j = 0; j < work.vertical.count; ++j)
            heave[static_cast<std::size_t>(j)] = beamAt(work.vertical, j, x, length);
        for (int j = 0; j < work.lateral.count; ++j)
            rock[static_cast<std::size_t>(lateralBase + j)] = beamAt(work.lateral, j, x, length);
        for (int j = 0; j < work.twist.count; ++j)
        {
            const double twist = beamAt(work.twist, j, x, length);
            heave[static_cast<std::size_t>(twistBase + j)] = twist * y;
            rock[static_cast<std::size_t>(twistBase + j)] = -twist * lever;
        }
        const double feet = 0.5 * body.bridgeFeet;
        double footTiltCompliance = 1.0;
        if (realism.wakariAndFloorLoading)
        {
            // Orthotropic ribbed-shell differential ji-foot tilt restraint from
            // the 4 internal wakari cross-struts (E_L = 5.6 GPa along y across
            // the top's E_T = 0.26 GPa [reported]). Antisymmetric foot torque
            // decays along the longitudinal grain over Lambda_x = (E_L / E_T)^(1/4)
            // * (2 * halfSpan / pi), stiffening differential foot punch-in
            // (up[1] - up[2]) / bridgeFeet without clamping symmetric heave.
            const double aniso = dspMath::Sqrt(dspMath::Sqrt(
                std::max(1.0, body.wood.eL / std::max(1.0e6, body.wood.eT))));
            const double lambdaX = std::max(0.05, aniso * (2.0 * strip.halfSpan / pi));
            const double dTopY = std::max(1.0, body.wood.eT * body.topThickness
                * body.topThickness * body.topThickness / 12.0);
            const double hMean = (2.0 / 3.0) * wakariCrownHeight;
            const double steinerLever = 0.45 * 0.5 * (body.topThickness + hMean);
            const double eiRibComposite = body.wood.eL * wakariWidth * hMean
                * (hMean * hMean / 12.0 + steinerLever * steinerLever);
            const double perRibStiff = eiRibComposite / (2.0 * lambdaX * dTopY);
            double ribSupport = 0.0;
            for (double xr : wakariPositions)
                ribSupport += perRibStiff * dspMath::Exp(-dspMath::Abs(x - xr) / lambdaX);
            footTiltCompliance = 1.0 / (1.0 + ribSupport);
        }
        for (int j = 0; j < walls.count; ++j)
        {
            const auto uj = static_cast<std::size_t>(j);
            const double along = wallAlongAt(walls.order[uj], x);
            if (along == 0.0)
                continue;
            const auto& shape = walls.shape[uj];
            double across[3], up[3], out;
            const double place[3] { y, y + feet, y - feet };
            for (int f = 0; f < 3; ++f)
            {
                int e;
                double t;
                topFacet(strip, place[f], e, t);
                wallDisplacement(strip, shape, e, t, across[f], up[f], out);
            }
            const double tiltScale = (walls.frequency[uj] < wallAllHz) ? footTiltCompliance : 1.0;
            heave[static_cast<std::size_t>(wallBase + j)] = along * 0.5 * (up[1] + up[2]);
            rock[static_cast<std::size_t>(wallBase + j)] = along
                * (across[0] - tiltScale * body.bridgeHeight * (up[1] - up[2]) / body.bridgeFeet);
        }
        mass[static_cast<std::size_t>(heaveBase + index)] = heaveMass;
        mass[static_cast<std::size_t>(rockBase + index)] = rockMass;
        // 1/2 k (q_ji - row . q)^2 for each.
        for (int pass = 0; pass < 2; ++pass)
        {
            const auto& row = pass == 0 ? heave : rock;
            const double k = pass == 0 ? heaveStiffness : rockStiffness;
            const int own = (pass == 0 ? heaveBase : rockBase) + index;
            at(own, own) += k;
            for (int p = 0; p < columnBase; ++p)
            {
                const double rp = row[static_cast<std::size_t>(p)];
                if (rp == 0.0)
                    continue;
                at(own, p) -= k * rp;
                at(p, own) -= k * rp;
                for (int q = 0; q < columnBase; ++q)
                    at(p, q) += k * rp * row[static_cast<std::size_t>(q)];
            }
        }
    }

    for (int i = 0; i < n; ++i)
        for (int j = 0; j < n; ++j)
            at(i, j) /= dspMath::Sqrt(mass[static_cast<std::size_t>(i)] * mass[static_cast<std::size_t>(j)]);
    symmetricEigen(work.matrix.data(), n, work.values.data(), work.scratch.data());

    // ---- Radiation: each mode's normal velocity over the box's surface,
    // summed at each microphone as free-field monopoles, rho / (4 pi r)
    // times each patch's volume acceleration, with its delay at the mode's
    // own frequency (Kirchhoff's approximation with no baffle and no shadow),
    // and weighed by the cardioid's (1 + cos a) / 2 toward the patch. The top
    // and the back move with the box's bending and twist and with their own
    // modes, the sides with its sway and twist, and each hole breathes at a
    // point. The delays are taken from the pair's distance, so a mode keeps
    // both its phase between the microphones and its phase across the body.
    // The koto lies on the floor, which reflects as a rigid plane: every
    // patch is heard again from its image under the floor (an image source
    // of the same volume acceleration). The back and the holes face the
    // floor a few centimetres above it, so below a few hundred hertz their
    // images arrive in phase and double them, while the top's comb with its
    // image starts near 1 kHz. The floor's air load on the holes, which
    // would lower the air modes, is left out: they stay fitted to
    // Coaldrake's 85 and 157 Hz.
    const auto clearance = [&] (double x)
    {
        return body.headClearance + (body.tailClearance - body.headClearance) * std::clamp(x / length, 0.0, 1.0);
    };
    const double station = length / gridAlong;
    const double gridWidth = body.headWidth + (body.tailWidth - body.headWidth) * 0.5;
    // x runs from the head, y across the top toward the player, z up from
    // the back; the pair faces the player across the koto.
    const double middleX = 0.5 * length, middleZ = body.middleDepth;
    std::array<std::array<double, 3>, 2> microphone {}, aim {};
    for (int mic = 0; mic < 2; ++mic)
    {
        const double side = mic == 0 ? -1.0 : 1.0;  // the left one toward the head
        microphone[static_cast<std::size_t>(mic)] = { middleX + 0.5 * side * pairSpacing,
                                                      -pairDistance * dspMath::Cos(pairElevation),
                                                      middleZ + pairDistance * dspMath::Sin(pairElevation) };
        // Toward the middle of the top, turned pairAngle toward its own side.
        const double turn = -side * pairAngle;
        aim[static_cast<std::size_t>(mic)] = { -dspMath::Cos(pairElevation) * dspMath::Sin(turn),
                                               dspMath::Cos(pairElevation) * dspMath::Cos(turn),
                                               -dspMath::Sin(pairElevation) };
    }
#if defined(ACUKOTO_RADIATION_DIAGNOSTICS)
    std::array<diagnostics::RadiationPatch, gridPoints> diagnosticPatches {};
#endif
    const auto hear = [&] (int p, double x, double y, double z)
    {
#if defined(ACUKOTO_RADIATION_DIAGNOSTICS)
        diagnosticPatches[static_cast<std::size_t>(p)] = { x, y, z, -2.0 * clearance(x) - z, 0.0, 0.0 };
#endif
        for (int path = 0; path < 4; ++path)
        {
            const int mic = path % 2;
            const double source = path < 2 ? z : -2.0 * clearance(x) - z;
            const auto& at = microphone[static_cast<std::size_t>(mic)];
            const auto& toward = aim[static_cast<std::size_t>(mic)];
            const double dx = x - at[0], dy = y - at[1], dz = source - at[2];
            const double r = dspMath::Sqrt(dx * dx + dy * dy + dz * dz);
            work.distance[static_cast<std::size_t>(path)][static_cast<std::size_t>(p)] = r;
            work.directivity[static_cast<std::size_t>(path)][static_cast<std::size_t>(p)]
                = 0.5 * (1.0 + (dx * toward[0] + dy * toward[1] + dz * toward[2]) / r);
        }
    };
    std::array<double, gridAlong> centroid {}, sideHeight {};
    for (int ix = 0; ix < gridAlong; ++ix)
    {
        const double x = (ix + 0.5) * station;
        const Section section = sectionAt(body, x, x > body.cavityStart && x < body.cavityEnd);
        const double crown = std::min(body.crown, 0.5 * section.depth);
        centroid[static_cast<std::size_t>(ix)] = section.centroid;
        sideHeight[static_cast<std::size_t>(ix)] = section.sideHeight;
        for (int f = 0; f < 3; ++f)
            for (int j = 0; j < families[f]->count; ++j)
                work.beamAtGrid[static_cast<std::size_t>(f)][static_cast<std::size_t>(j)][static_cast<std::size_t>(ix)]
                    = beamAt(*families[f], j, x, length);
        for (int m = 1; m <= maxWallOrder; ++m)
            work.wallAlong[static_cast<std::size_t>(m)][static_cast<std::size_t>(ix)] = wallAlongAt(m, x);
        const auto place = [&] (int p, double y, double z, double area)
        {
            work.area[static_cast<std::size_t>(p)] = area;
            hear(p, x, y, z);
        };
        for (int iy = 0; iy < gridAcross; ++iy)
        {
            const double y = gridWidth * ((iy + 0.5) / gridAcross - 0.5);
            const double area = station * gridWidth / gridAcross;
            place(ix * gridAcross + iy, y, topSurface(section, crown, y), area);
            place(gridAlong * gridAcross + ix * gridAcross + iy, y, 0.0, area);
        }
        for (int iz = 0; iz < gridUp; ++iz)
        {
            const double z = (iz + 0.5) / gridUp * section.sideHeight;
            const double area = station * section.sideHeight / gridUp;
            place(2 * gridAlong * gridAcross + ix * gridUp + iz, 0.5 * section.width, z, area);
            place(2 * gridAlong * gridAcross + gridAlong * gridUp + ix * gridUp + iz, -0.5 * section.width, z, area);
        }
    }
    // Each wall mode out of the box at the grid's places across it: the top
    // and the back by their share of the span, each side by its share of
    // the height.
    for (int j = 0; j < walls.count; ++j)
    {
        const auto& shape = walls.shape[static_cast<std::size_t>(j)];
        auto& across = work.wallAcross[static_cast<std::size_t>(j)];
        double y, z, out;
        for (int iy = 0; iy < gridAcross; ++iy)
        {
            const double share = (iy + 0.5) / gridAcross;
            int e;
            double t;
            topFacet(strip, strip.halfSpan * (2.0 * share - 1.0), e, t);
            wallDisplacement(strip, shape, e, t, y, z, out);
            across[static_cast<std::size_t>(iy)] = out;
            const double u = share * stripBack;
            const int b = std::min(static_cast<int>(u), stripBack - 1);
            wallDisplacement(strip, shape, b, u - b, y, z, out);
            across[static_cast<std::size_t>(gridAcross + iy)] = out;
        }
        for (int iz = 0; iz < gridUp; ++iz)
        {
            const double u = (iz + 0.5) / gridUp * stripSide;
            const int k = std::min(static_cast<int>(u), stripSide - 1);
            wallDisplacement(strip, shape, firstSideNode + k, u - k, y, z, out);
            across[static_cast<std::size_t>(2 * gridAcross + iz)] = out;
            const double d = stripSide - u;  // the left side runs down
            const int kd = std::min(static_cast<int>(d), stripSide - 1);
            wallDisplacement(strip, shape, secondSideNode + kd, d - kd, y, z, out);
            across[static_cast<std::size_t>(2 * gridAcross + gridUp + iz)] = out;
        }
    }
    constexpr int holePoint = gridPoints - holeCount;
    for (int h = 0; h < holeCount; ++h)
    {
        const double x = body.holes[static_cast<std::size_t>(h)].position;
        work.area[static_cast<std::size_t>(holePoint + h)] = 1.0;
        hear(holePoint + h, x, 0.0, 0.0);
    }

    int count = 0;
    for (int j = 0; j < n && count < maxModes; ++j)
    {
        const double frequency = dspMath::Sqrt(std::max(0.0, work.values[static_cast<std::size_t>(j)])) / (2.0 * pi);
        // The air flowing in at one hole and out at the other has no
        // stiffness: a mode at 0 Hz that nothing drives.
        if (!(frequency > 20.0) || frequency >= frequencyLimit)
            continue;
        const double* y = &work.matrix[static_cast<std::size_t>(j * n)];
        const auto psi = [&] (int i) { return y[i] / dspMath::Sqrt(mass[static_cast<std::size_t>(i)]); };
        double rest = 0.0, box = 0.0, wall = 0.0, air = 0.0, bridge = 0.0;
        for (int f = 0; f < 3; ++f)
            for (int k = 0; k < families[f]->count; ++k)
                (families[f]->rigid[static_cast<std::size_t>(k)] ? rest : box) += y[familyBase[f] + k] * y[familyBase[f] + k];
        for (int i = wallBase; i < columnBase; ++i)
            wall += y[i] * y[i];
        for (int i = columnBase; i < heaveBase; ++i)
            air += y[i] * y[i];
        for (int i = heaveBase; i < n; ++i)
            bridge += y[i] * y[i];
        Mode& mode = modes[static_cast<std::size_t>(count++)];
        mode = {};
        mode.frequency = frequency;
        mode.q = 1.0 / (rest / restQ + box / boxQ + wall / woodQ + air / airQ + bridge / bridgeQ);
        mode.airShare = air;
        mode.bodyShare = rest + box;
        mode.wallShare = wall;
        mode.bridgeShare = bridge;
        // Single precision; the junction and ModalBank round sqrt(b0) * participation to float.
        const auto single = [] (double value) { return static_cast<double>(static_cast<float>(value)); };
        for (int index = 0; index < stringCount; ++index)
        {
            mode.participation[static_cast<std::size_t>(index)] = single(psi(heaveBase + index));
            mode.participation[maxStrings + static_cast<std::size_t>(index)] = single(psi(rockBase + index));
        }

        // The surface's outward displacement per unit of this mode.
        std::array<std::array<double, gridAlong>, 3> beam {};
        for (int f = 0; f < 3; ++f)
            for (int k = 0; k < families[f]->count; ++k)
            {
                const double weight = psi(familyBase[f] + k);
                const auto& shape = work.beamAtGrid[static_cast<std::size_t>(f)][static_cast<std::size_t>(k)];
                for (int ix = 0; ix < gridAlong; ++ix)
                    beam[static_cast<std::size_t>(f)][static_cast<std::size_t>(ix)] += weight * shape[static_cast<std::size_t>(ix)];
            }
        const auto& heaving = beam[0];
        const auto& swaying = beam[1];
        const auto& twisting = beam[2];
        auto& u = work.displacement;
        double monopole = 0.0;
        for (int ix = 0; ix < gridAlong; ++ix)
        {
            for (int iy = 0; iy < gridAcross; ++iy)
            {
                const double yy = gridWidth * ((iy + 0.5) / gridAcross - 0.5);
                const double up = heaving[static_cast<std::size_t>(ix)] + twisting[static_cast<std::size_t>(ix)] * yy;
                u[static_cast<std::size_t>(ix * gridAcross + iy)] = up;
                u[static_cast<std::size_t>(gridAlong * gridAcross + ix * gridAcross + iy)] = -up;  // the back's outward is down
            }
            for (int iz = 0; iz < gridUp; ++iz)
            {
                const double z = (iz + 0.5) / gridUp * sideHeight[static_cast<std::size_t>(ix)] - centroid[static_cast<std::size_t>(ix)];
                const double outward = swaying[static_cast<std::size_t>(ix)] - twisting[static_cast<std::size_t>(ix)] * z;
                u[static_cast<std::size_t>(2 * gridAlong * gridAcross + ix * gridUp + iz)] = outward;
                u[static_cast<std::size_t>(2 * gridAlong * gridAcross + gridAlong * gridUp + ix * gridUp + iz)] = -outward;
            }
        }
        // The walls' modes, summed by order along the cavity.
        std::array<bool, maxWallOrder + 1> used {};
        for (int j = 0; j < walls.count; ++j)
        {
            const auto order = static_cast<std::size_t>(walls.order[static_cast<std::size_t>(j)]);
            if (!used[order])
            {
                used[order] = true;
                work.orderSum[order].fill(0.0);
            }
            // A run's kept mode radiates unscaled (wallModes).
            const double weight = psi(wallBase + j) * walls.radiationScale[static_cast<std::size_t>(j)];
            if (order % 2 == 1)
                monopole += weight * walls.volume[static_cast<std::size_t>(j)] * 2.0 * cavity / (static_cast<double>(order) * pi);
            const auto& across = work.wallAcross[static_cast<std::size_t>(j)];
            for (int a = 0; a < wallSamples; ++a)
                work.orderSum[order][static_cast<std::size_t>(a)] += weight * across[static_cast<std::size_t>(a)];
        }
        for (int order = 1; order <= maxWallOrder; ++order)
        {
            if (!used[static_cast<std::size_t>(order)])
                continue;
            const auto& along = work.wallAlong[static_cast<std::size_t>(order)];
            const auto& sum = work.orderSum[static_cast<std::size_t>(order)];
            for (int ix = 0; ix < gridAlong; ++ix)
            {
                const double a = along[static_cast<std::size_t>(ix)];
                if (a == 0.0)
                    continue;
                for (int iy = 0; iy < gridAcross; ++iy)
                {
                    u[static_cast<std::size_t>(ix * gridAcross + iy)] += a * sum[static_cast<std::size_t>(iy)];
                    u[static_cast<std::size_t>(gridAlong * gridAcross + ix * gridAcross + iy)] += a * sum[static_cast<std::size_t>(gridAcross + iy)];
                }
                for (int iz = 0; iz < gridUp; ++iz)
                {
                    u[static_cast<std::size_t>(2 * gridAlong * gridAcross + ix * gridUp + iz)] += a * sum[static_cast<std::size_t>(2 * gridAcross + iz)];
                    u[static_cast<std::size_t>(2 * gridAlong * gridAcross + gridAlong * gridUp + ix * gridUp + iz)]
                        += a * sum[static_cast<std::size_t>(2 * gridAcross + gridUp + iz)];
                }
            }
        }
        for (int h = 0; h < holeCount; ++h)
        {
            u[static_cast<std::size_t>(holePoint + h)] = psi(holeBase + h);
            monopole += psi(holeBase + h);
        }
        // The hand at each strike key's place: the mean of the surface's
        // displacement under each hand's own grid patch at 120 stations along
        // (~1.5 cm per station, ~2.5 cm per top/back cell, ~1.5 cm per side
        // cell) — 5 stations x 3/5/4 cells for the palm (~7.6 x 7.5-10 cm),
        // 3 stations x 2/3/2 cells for the knuckle (~4.5 x 4.5-5 cm), and one
        // cell (~1.5 x 1.5-2.5 cm) for a hard rap.
        for (std::size_t key = 0; key < activeStrikes.size(); ++key)
        {
            const int hand = activeStrikes[key].hand;
            const int patchReach = hand == 0 ? 2 : hand == 1 ? 1 : 0;
            const StrikeSurface surface = activeStrikes[key].surface;
            const int centre = std::clamp(static_cast<int>(activeStrikes[key].along * gridAlong), patchReach,
                                          gridAlong - 1 - patchReach);
            double sum = 0.0;
            int cells = 0;
            for (int ix = centre - patchReach; ix <= centre + patchReach; ++ix)
            {
                if (surface == StrikeSurface::NearSide)
                {
                    const int zFirst = hand == 0 ? 0 : hand == 1 ? 1 : 2;
                    const int zLast  = hand == 0 ? gridUp - 1 : hand == 1 ? 3 : 2;
                    for (int iz = zFirst; iz <= zLast; ++iz, ++cells)
                        sum += u[static_cast<std::size_t>(2 * gridAlong * gridAcross + ix * gridUp + iz)];
                    continue;
                }
                const bool top = surface == StrikeSurface::Top;
                const int first = top ? (hand == 2 ? 1 : 0)
                                      : (hand == 0 ? 3 : 4);
                const int last  = top ? (hand == 0 ? 2 : 1)
                                      : (hand == 0 ? 6 : hand == 1 ? 5 : 4);
                const int base = top ? 0 : gridAlong * gridAcross;
                for (int iy = first; iy <= last; ++iy, ++cells)
                    sum += u[static_cast<std::size_t>(base + ix * gridAcross + iy)];
            }
            mode.strike[key] = static_cast<float>(sum / cells);
        }
        const double wavenumber = 2.0 * pi * frequency / soundSpeed;
#if defined(ACUKOTO_RADIATION_DIAGNOSTICS)
        // Observe the same surface and image geometry used below, without
        // microphone directivity or gain. No changes to mode Q or radiation.
        for (std::size_t p = 0; p < diagnosticPatches.size(); ++p)
        {
            diagnosticPatches[p].area = work.area[p];
            diagnosticPatches[p].displacement = u[p];
        }
        diagnostics::observeRadiationMode(
            { instrument.name, count - 1, fs, frequency, mode.q,
              { rest / restQ, box / boxQ, wall / woodQ, air / airQ, bridge / bridgeQ } },
            diagnosticPatches.data(), diagnosticPatches.size());
#endif
        double radiation[2][2] {};
        for (int mic = 0; mic < 2; ++mic)
        {
            double re = 0.0, im = 0.0;
            for (int path = mic; path < 4; path += 2)
                for (int p = 0; p < gridPoints; ++p)
                {
                    const double r = work.distance[static_cast<std::size_t>(path)][static_cast<std::size_t>(p)];
                    const double weight = u[static_cast<std::size_t>(p)] * work.area[static_cast<std::size_t>(p)]
                                        * work.directivity[static_cast<std::size_t>(path)][static_cast<std::size_t>(p)]
                                        * pairDistance / r;
                    const double phase = wavenumber * (r - pairDistance);
                    double s = 0.0, c = 0.0;
                    dspMath::SinCos(phase, s, c);
                    re += weight * c;
                    im -= weight * s;
                }
            radiation[mic][0] = re;
            radiation[mic][1] = im;
        }
        mode.monopole = monopole;
        mode.radiationLeft = radiation[0][0];
        mode.radiationLeftQuadrature = radiation[0][1];
        mode.radiationRight = radiation[1][0];
        mode.radiationRightQuadrature = radiation[1][1];
    }
    return count;
}

} // namespace

struct AcukotoEngine::State
{
    // A string's open pitch, or a keyboard extension made by moving its ji
    // to another speaking length at the same tension.
    struct PitchDesign
    {
        std::array<LoopDesign, 2> planes {};  // normal, parallel
        double length { 0.0 };
        double inharmonicity { 0.0 };
        double intrinsicT60 { 0.0 };
        double glidePerEnergy { 0.0 };
        int roundTrip { 1 };  // samples, the nearest whole number
    };

    struct StringVoice
    {
        double leftLength { 0.0 };
        // The sounding pitch: open, or the selected moved-ji extension.
        double frequency { 0.0 };
        double length { 0.0 };
        double inharmonicity { 0.0 };
        double leftInharmonicity { 0.0 };
        double intrinsicT60 { 0.0 };
        // Delta f / f per unit of the loop's mean squared wave velocity.
        double glidePerEnergy { 0.0 };
        // The last round trip's squared wave velocities, both planes, and
        // their sum: `energy` is their mean. A mean over exactly one period
        // holds no ripple at the partials' frequencies; a one-pole of that
        // time constant left a ripple at twice the pitch that, through the
        // glide, modulated the line at 2 f0 and pumped the fundamental (a
        // hard-plucked steel G3 kept its energy for seconds). A pluck enters
        // its wave's squares at once: the string is stretched from the
        // moment it is released, not a round trip later.
        int squaresIndex { 0 };
        int roundTrip { 1 };
        double squaresSum { 0.0 };
        double tension { 0.0 };
        double impedance { 0.0 };
        double linearMass { 0.0 };
        int ji { 0 };          // its ji's coordinates: ji (heave), maxStrings + ji (tip)
        // The longest round trip the voice is given: setInstrument() makes
        // it the round trip of its lowest pitch at the controls' lowest
        // ratio, and pluck() and process() hold roundTrip to it. `squares`
        // is read and written no further than roundTrip behind
        // squaresIndex, so that is all of it a clear zeroes (clearSquares).
        // In the gap beside ji, so that the voice is as large as it was
        // (see LoopPair::longest).
        int longestRoundTrip { delayCapacity - 1 };
        // The left hand's press behind the ji (oshide), as a pitch ratio: the
        // target and where the glide has reached.
        double pressTarget { 1.0 };
        double pressRatio { 1.0 };
        // The movement under way: from where, its control periods so far and
        // in all (pressGlide).
        double pressFrom { 1.0 };
        int pressElapsed { 0 };
        int pressPeriods { 0 };
        // Its tuning against equal temperament, the players' mean
        // (setInstrument), which a key's press makes up (keyPress).
        double cents { 0.0 };
        // The pressing hand's force fluctuation, in standard deviations.
        protocodus::dsp::control::OuProcess pressWaver {};
        // PlayingControls::handPress as a pitch ratio, where the hand has
        // reached on this string: 1 on every string but the hand's.
        double handRatio { 1.0 };
        double loopRatio { 1.0 };
        double energy { 0.0 };
        bool keyDown { false };
        bool sustained { false };
        bool plucked { false };   // played, and still sounding from that pluck
        // The last stroke was left of the ji. Kept until its waves die:
        // `energy` observes the speaking stretch, which can fall silent
        // while the directly plucked rest stretch still rings.
        bool pluckedLeft { false };
        int leftQuietSamples { 0 };
        bool raised { false };    // the left hand presses it
        int extensionKey { -1 };  // the key its moved ji sounds (extension), or -1
        // Samples the thumb's tsume still rests on it after a stroke on the
        // next string up (noteOn): it damps the string as a resting hand does.
        int thumbRest { 0 };
        // Its last pluck's latched techniques: a finger resting on the ji,
        // and the left hand stopping it at key-up.
        bool muted { false };
        bool staccato { false };
        bool dampingDirty { true };
        int midiNote { -1 };      // its own open note
        int ownerNote { -1 };     // the note that last plucked it
        int keys { 0 };           // ownerNote's presses still down
        LoopPair speaking {};
        // The rest of the string, from the ji on to the unkaku: it rings
        // with the ji's motion or is plucked by leftStroke, and the left
        // hand pressing there for oshide stops it.
        LoopPair rest {};
        // Mechanism D: single-pass causal bridge unloading transient per plane
        // on bare-finger pizzicato releases (ContinuousPluckRelease.h).
        std::array<double, 2> unloading {};
        std::array<double, 2> unloadingDecay {};
        std::array<int, 2> unloadingLeft {};
        // Mechanism E: strictly passive feedforward axial excitation & phantom state.
        double axialLastStretch { 0.0 };
        double axialSinSpeak { 0.0 };
        double axialSinRest { 0.0 };
        float axialBaseDecay { 0.99f };
        float axialHandDamping { 1.0f };
        float axialSampleDamping { 1.0f };
        float axialRestSampleDamping { 1.0f };
        float axialDispPeak { 0.0f };
        // The shadow's fractional read: the last output of its first-order
        // allpass, so the recirculating copy keeps every partial's amplitude.
        float axialReadState { 0.0f };
        int axialDispWrite { 0 };
        int axialValidAge { 0 };
        int axialQuietSamples { 0 };
        bool axialSpeakingWaves { false };
        bool axialRestWaves { false };
        bool axialActive { false };
        bool axialStretchActive { false };
        bool axialRereference { true };
        float axialScrapeSpeak { 0.0f };
        float axialScrapeRest { 0.0f };

        void clearSquares(std::array<float, delayCapacity>& squares) noexcept
        {
            History::ClearSpan(squares.data(), squaresIndex - longestRoundTrip, longestRoundTrip);
            squaresSum = 0.0;
        }

        // What a contact leaves of the running energy: of the ring, the same
        // slots a clear zeroes, and the caller sums them again.
        void scaleSquares(std::array<float, delayCapacity>& squares, float kept) noexcept
        {
            for (int k = 1; k <= longestRoundTrip; ++k)
                squares[static_cast<std::size_t>((squaresIndex - k) & (delayCapacity - 1))] *= kept;
        }

        // How the ji's coordinates move the string's end normal to the top.
        BarVector normalPort() const noexcept
        {
            BarVector port {};
            port[static_cast<std::size_t>(ji)] = 1.0;
            return port;
        }
        std::size_t tipCoordinate() const noexcept { return maxStrings + static_cast<std::size_t>(ji); }
    };

    // Large ring buffers and cold design tables kept out of StringVoice so all
    // 13 voices' paired hot filter states (~23 KB total) stay contiguous in L1D.
    struct StringRings
    {
        LoopRings speaking {};
        LoopRings rest {};
        std::array<float, delayCapacity> squares {};
        LoopCold speakingCold {};
        LoopCold restCold {};
        PitchDesign pitch {};
        std::array<LoopDesign, 2> left {};
        // Mechanism E cold longitudinal rings & transverse slope-integral history.
        std::array<float, axialDispCapacity> axialDisp {};
        protocodus::dsp::filters::AxialWave axialSpeaking {};
        protocodus::dsp::filters::AxialWave axialRest {};
        protocodus::dsp::filters::AxialStretch axialStretch {};
        protocodus::dsp::filters::AxialCellTable<128> axialCells {};
    };

    static void setLoopsRatio(StringVoice& voice, StringRings& rings, double ratio, bool force = false) noexcept
    {
        if (ratio == voice.loopRatio && !force)
            return;
        if (ratio == 1.0)
        {
            voice.speaking.setLineDelay(0, rings.speakingCold.restLineDelay[0] - voice.speaking.muteDelay, rings.speaking, rings.speakingCold);
            voice.speaking.setLineDelay(1, rings.speakingCold.restLineDelay[1] - voice.speaking.muteDelay, rings.speaking, rings.speakingCold);
            voice.rest.setLineDelay(0, rings.restCold.restLineDelay[0] - voice.rest.muteDelay, rings.rest, rings.restCold);
            voice.rest.setLineDelay(1, rings.restCold.restLineDelay[1] - voice.rest.muteDelay, rings.rest, rings.restCold);
        }
        else
        {
            const auto k = static_cast<std::size_t>(
                std::upper_bound(bendRatios.begin() + 1, bendRatios.end() - 1, ratio) - bendRatios.begin() - 1);
            const double t = (ratio - bendRatios[k]) / (bendRatios[k + 1] - bendRatios[k]);
            voice.speaking.setLineDelay(0, rings.speakingCold.lineDelayAt(0, ratio, k, t, voice.speaking.muteDelay), rings.speaking, rings.speakingCold);
            voice.speaking.setLineDelay(1, rings.speakingCold.lineDelayAt(1, ratio, k, t, voice.speaking.muteDelay), rings.speaking, rings.speakingCold);
            voice.rest.setLineDelay(0, rings.restCold.lineDelayAt(0, ratio, k, t, voice.rest.muteDelay), rings.rest, rings.restCold);
            voice.rest.setLineDelay(1, rings.restCold.lineDelayAt(1, ratio, k, t, voice.rest.muteDelay), rings.rest, rings.restCold);
        }
        voice.loopRatio = ratio;
    }

    // A hand striking the body: a mass pressing into the surface through a
    // Hertzian spring with Hunt and Crossley's damping, the force going into
    // the body's modes at the place struck and the surface's velocity there
    // coming back (strike, process). Compression and speeds are inward.
    struct Strike
    {
        bool active { false };
        int key { 0 };
        int samples { 0 };
        double depth { 0.0 };
        double handVelocity { 0.0 };
        double surfaceVelocity { 0.0 };  // outward
        double damping { 0.0 };          // s/m
    };

    // What the right hand does a little later: the second string of one
    // stroke across two (kakite), or the thumb landing on the next string
    // down. Counted in samples at the engine's rate, run at the top of a
    // sample, so every block size plays alike.
    // Also a tremolo's next stroke, and a glissando's next string.
    enum class Later { Note, ThumbLands, Tremolo, Sweep };
    struct Scheduled
    {
        Later kind { Later::Note };
        int samples { 0 };
        int string { 0 };
        int midiNote { 0 };
        float velocity { 0.0f };
        int pressed { 0 };
        int extensionKey { -1 };
        bool keyUp { false };
        int style { 0 };
    };

    // The hand's deviations at each string's last pluck (place, force, angle,
    // release, in standard deviations) and when it was (clock).
    struct PluckMemory
    {
        std::array<double, 4> deviation {};
        std::int64_t at { std::numeric_limits<std::int64_t>::min() / 2 };
    };

    struct Sway
    {
        bool active { false };
        int string { -1 };
        double base { 0.0 };  // semitones, the note's own press
        bool up { false };
        int periods { 0 };    // until the next movement
    };

    // The tsume's edge scraping along a string (chirashi-zume, suri-zume):
    // friction noise, its force band-passed to the band the recordings show,
    // at a point moving along the string.
    struct Scrape
    {
        bool active { false };
        int string { 0 };
        int samples { 0 };
        int length { 1 };
        double from { 0.0 };  // m from the ryukaku
        double to { 0.0 };
        bool twoWay { false };
        double force { 0.0 };  // N rms at the envelope's peak
        protocodus::dsp::filters::Biquad filter {};
        protocodus::dsp::oscillators::StringRub rub {};
        float pluckAtEnd { 0.0f };  // a velocity, or 0
    };

    // Hot per-sample and per-control-tick fields first so every scalar, small
    // state vector and 26x26 junction matrix sits within immediate-offset
    // addressing range of State* (no base-pointer spills onto the stack).
    bool idle { true };
    bool sustain { false };
    bool damp { false };
    bool modalPastStale { false };
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && !defined(ACUKOTO_DISABLE_AVX2)
    bool fusedProcess { false };
    BridgeSimd bridgeSimd { BridgeSimd::Portable };
#endif
    int quietSamples { 0 };
    int controlCountdown { 0 };
    int scheduledCount { 0 };
    // PlayingControls::handPress as a pitch ratio, on handString: the last
    // string plucked, or -1.
    int handString { -1 };
    int lastPlucked { -1 };
    // The techniques the free keys latch (StrokeStyle bits), and the left
    // hand's gestures on the last string played: a tsuki-iro's push under
    // way, yuri while its key is held. Counted in control periods.
    int latched { 0 };
    int lowestStringNote { 0 };
    int modeCount { 0 };
    // Notes played at one moment (no sample between them) are one gesture of
    // the hand: a chord, or one stroke across neighbouring strings.
    std::int64_t clock { 0 };
    std::int64_t momentClock { -1 };

    double radiationScale { 0.0 };
    double previousLeft { 0.0 };
    double previousRight { 0.0 };
    double pressureLeft { 0.0 };
    double pressureRight { 0.0 };
    double outputGain { 1.0 };
    double outputSmoothing { 0.0 };
    double bendSmoothing { 0.0 };
    // Mechanism F: studio ORTF Schoeps MK 4 capsules, relative proximity
    // shelves, and near-field parallax/diffraction filters.
    std::array<double, 2> micInvAxis { 1.0, 1.0 };
    std::array<protocodus::dsp::microphones::Microphone, 2> mic {};
    std::array<protocodus::dsp::microphones::ProximityMotion, 2> proximity {};
    protocodus::dsp::spatial::NearField nearField {};
    std::array<protocodus::dsp::spatial::NearFieldCue, 2> nearFieldCue {};
    std::array<protocodus::dsp::spatial::NearField::Filter, 2> nearFieldFilter {};
    // PlayingControls as the signal path uses them. The hands' damping as
    // decay rates (1/s, they add); the output gains glide to their targets
    // over about 10 ms (per sample), the bend at the control rate.
    double releaseRate { 0.0 };
    double sympathyRate { 0.0 };
    double muteRate { 0.0 };
    double bendTarget { 1.0 };
    double bend { 1.0 };
    double handTarget { 1.0 };
    // Room send, direct and crossed gain, volume.
    std::array<double, 4> outputTarget {};
    std::array<double, 4> output {};

    PhaseNetwork phase {};
    // Chain 0: in-phase [section][L/R]; chain 1: quadrature [section][L/R].
    std::array<std::array<std::array<double, 2>, PhaseNetwork::sections>, 2> phaseState {};
    Random random {};

    Strike strike {};
    Sway tsukiIro {};
    Sway yuri {};
    std::array<Scrape, 2> scrapes {};

    // The modes' state at the bridge, sum(pull s1): process() sums it as it
    // updates them, noteOn's preload makes it stale.
    BarVector modalPast {};
    // The ji junction (process() derives it): the immediate generalized
    // mobility Y0 of the modes, which hold each ji's own mass and feet, the
    // strings' generalized impedance Zg (both stretches of every string; it
    // is diagonal, kept as its diagonal) and solve = (I + Y0 Zg)^-1. The
    // two matrices are kept transposed for BarMatrix::ApplyColumns.
    BarVector stringImpedance {};
    BarMatrix immediateMobilityTransposed {};
    BarMatrix solveTransposed {};
    // Direct motion of each ji under one newton at a strike patch. Its
    // present-sample force participates in the same implicit junction as
    // the strings; adding it only to the modes leaves two bridge velocities.
    std::array<BarVector, strikeKeys.size()> strikeMobility {};

    ModeBank bank {};
    std::array<std::array<float, ModeBank::kCapacity>, strikeKeys.size()> strikeShape {};
    // The bank's shape table as ModalBank::SetMode rounds it, float(sqrt(b0)
    // participation), and its heard groups in order, for pullBlocks().
    PullShape pullShape {};
    std::array<std::uint16_t, ModeBank::kGroups> pullGroups {};
    std::size_t pullGroupCount { 0 };
    protocodus::dsp::reverbs::LongCaptureRoom room {};
    std::array<StringVoice, maxStrings> strings {};
    std::array<StringRings, maxStrings> stringRings {};

    // The left hand's own draws, so a press leaves the plucks' unchanged.
    Random hand {};
    // The right hand's motor delay on its last timed stroke, in samples.
    double strokeDelay { 0.0 };
    std::array<double, maxStrings> notePress {};  // settled oshide press, semitones
    std::array<int, maxStrings> momentDelay {};  // -1: not played this moment
    std::array<Scheduled, maxScheduled> scheduled {};
    std::array<PluckMemory, maxStrings> pluckMemory {};
    std::array<int, 128> extensionString {};
    PluckReport lastPluck {};
    InstrumentSpec instrument {};
    // Keys above the lowest string that no string sounds by its own note or
    // by oshide, up to highestKey: the nearest string below the key with its
    // ji moved to sound the key, its speaking length scaled at its own
    // tension, as a player retunes a string by moving its ji. The rest of the
    // string, from the ji on, keeps its own length. Above about C6 the ji
    // would stand nearer the ryukaku than the tsume plays: no koto has those
    // strings, an artificial range so that every key of a piano sounds
    // (owner requirement, 2026-10-30). extensionString is the string, or -1
    // where a string's own note is the key or the key lies below every
    // string (the twelve under it strike the body, the rest play techniques).
    std::array<PitchDesign, 128> extension {};
    std::array<Mode, maxModes> modes {};
    BodyWork work {};
    std::array<double, delayCapacity> pluckWave {};
    std::array<double, delayCapacity> pluckScratch {};
#if defined(ACUKOTO_ENERGY_DIAGNOSTICS)
    JunctionEnergyReport junctionEnergy {};
#endif
};

AcukotoEngine::AcukotoEngine() : state_(std::make_unique<State>())
{
    static_assert(alignof(State) <= 8, "Rack heap alignment requires alignof <= 8");
}
AcukotoEngine::~AcukotoEngine() = default;

void AcukotoEngine::prepare(double sampleRate)
{
    prepare(sampleRate, nullptr);
}

void AcukotoEngine::setPhysicalRealism(const PhysicalRealism& realism)
{
    if (realism == realism_)
        return;
    realism_ = realism;
    if (stringCount_ > 0)
    {
        const PlayingControls saved = controls_;
        setInstrument(state_->instrument);
        setControls(saved);
    }
}

void AcukotoEngine::prepare(double sampleRate, const AcukotoEngine* prepared)
{
    sampleRate_ = fastFinite(sampleRate) && sampleRate >= 22050.0 && sampleRate <= 192000.0
        ? sampleRate : 48000.0;
    state_->room.Prepare(sampleRate_, prepared ? &prepared->state_->room : nullptr);
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && !defined(ACUKOTO_DISABLE_AVX2)
    state_->bridgeSimd = protocodus::dsp::modal::DetectBridgeSimd();
    state_->fusedProcess=dspMath::HasAvx2Fma();
#endif
    state_->outputSmoothing = 1.0 - dspMath::Exp(-1.0 / (0.01 * sampleRate_));
    state_->bendSmoothing = 1.0 - dspMath::Exp(-controlPeriod / (0.01 * sampleRate_));
    if (stringCount_ > 0)
        setInstrument(state_->instrument);
}

void AcukotoEngine::setInstrument(const InstrumentSpec& instrument, const AcukotoEngine* bodyFrom)
{
    State& s = *state_;
    s.instrument = instrument;
    const double fs = sampleRate_;
    stringCount_ = std::clamp(instrument.stringCount, 1, maxStrings);
    s.random.Seed(0x5eed1ac0ffeeull);
    s.hand.Seed(0x1ef7a11dull);

    // ---- The body ---------------------------------------------------------
    const BodySpec& body = instrument.body;
    if (bodyFrom != nullptr && bodyFrom != this && bodyFrom->state_->work.wallsDesigned)
    {
        // wallModes keeps them when the body and limit match.
        const BodyWork& from = bodyFrom->state_->work;
        s.work.strip = from.strip;
        s.work.walls = from.walls;
        s.work.wallsBody = from.wallsBody;
        s.work.wallsLimit = from.wallsLimit;
        s.work.wallsDesigned = true;
    }
    s.modeCount = designBody(instrument, stringCount_, fs, s.work, s.modes, realism_);
    for (int index = 0; index < s.modeCount; ++index)
    {
        Mode& mode = s.modes[static_cast<std::size_t>(index)];
        const double omega = 2.0 * pi * mode.frequency;
        const double k = omega / dspMath::Tan(omega / (2.0 * fs));
        const double damping = omega / mode.q;
        const double d0 = k * k + damping * k + omega * omega;
        mode.b0 = k / d0;
        mode.a1 = 2.0 * (omega * omega - k * k) / d0;
        mode.a2 = (k * k - damping * k + omega * omega) / d0;
    }
    s.radiationScale = airDensity / (4.0 * pi * pairDistance) * 2.0 * fs;
    s.phase.design(fs);

    // ---- Mechanism F: Studio ORTF Schoeps MK 4 pair + proximity + near-field
    s.nearField.Prepare(fs);
    {
        const double middleX = 0.5 * body.length;
        const double middleZ = body.middleDepth;
        const double srcX = jiCentroidShare * body.length;
        const double srcY = 0.0;
        const double srcZ = middleZ;
        for (int ch = 0; ch < 2; ++ch)
        {
            const auto uch = static_cast<std::size_t>(ch);
            const double side = ch == 0 ? -1.0 : 1.0;
            const double turn = -side * pairAngle;
            const std::array<double, 3> aim {
                -dspMath::Cos(pairElevation) * dspMath::Sin(turn),
                 dspMath::Cos(pairElevation) * dspMath::Cos(turn),
                -dspMath::Sin(pairElevation)
            };
            const auto poseGeometry = [&] (double centerX, double standDist, double& outR, double& outCos) noexcept
            {
                const double mx = centerX + 0.5 * side * pairSpacing;
                const double my = -standDist * dspMath::Cos(pairElevation);
                const double mz = middleZ + standDist * dspMath::Sin(pairElevation);
                const double dx = srcX - mx, dy = srcY - my, dz = srcZ - mz;
                outR = std::max(0.05, dspMath::Sqrt(dx * dx + dy * dy + dz * dz));
                outCos = std::clamp((dx * aim[0] + dy * aim[1] + dz * aim[2]) / outR, -0.95, 1.0);
            };
            double refR = pairDistance, refCos = 1.0;
            double curR = studioPairDistance, curCos = 1.0;
            const double studioCenterX = srcX + 0.05 * body.length;
            poseGeometry(middleX, pairDistance, refR, refCos);
            poseGeometry(studioCenterX, studioPairDistance, curR, curCos);

            s.mic[uch].Prepare(protocodus::dsp::microphones::kSchoepsMk4, fs);
            // Relative proximity from 1.2 m -> 0.36 m is handled by ProximityMotion
            // so capsule near-field integration is not double-counted.
            s.mic[uch].SetNearField(0.0, soundSpeed);
            s.mic[uch].SetAngle(curCos);
            const double axis = std::max(0.1, protocodus::dsp::microphones::Microphone::Pattern(
                protocodus::dsp::microphones::kSchoepsMk4.gradient, curCos));
            s.micInvAxis[uch] = 1.0 / axis;
            s.mic[uch].SetInputScale(s.micInvAxis[uch]);

            s.proximity[uch].Prepare(fs, soundSpeed);
            s.proximity[uch].Configure(curR, curCos, refR, refCos,
                                       protocodus::dsp::microphones::kSchoepsMk4.gradient);

            // Lateral ear/pair incidence relative to the ORTF stereo axis (+x = right).
            const double mx = studioCenterX + 0.5 * side * pairSpacing;
            const double lateralCos = std::clamp(((srcX - mx) / curR) * side, -1.0, 1.0);
            const double incidence = dspMath::Acos(lateralCos);
            s.nearFieldCue[uch] = s.nearField.Design(curR, incidence, 1.0);
            s.nearFieldFilter[uch].Reset();
        }
    }

    // ---- The strings ----------------------------------------------------
    const StringMaterial& material = instrument.material;
    // The keys above the lowest string that no string's own note plays, each
    // given to the nearest string below it (State::extension).
    s.extensionString.fill(-1);
    s.lowestStringNote = instrument.strings[0].midiNote;
    for (int index = 1; index < stringCount_; ++index)
        s.lowestStringNote = std::min(s.lowestStringNote, instrument.strings[static_cast<std::size_t>(index)].midiNote);
    for (int key = std::max(lowestKey, s.lowestStringNote); key <= highestKey; ++key)
    {
        int nearest = -1;
        bool own = false;
        for (int index = 0; index < stringCount_; ++index)
        {
            const int note = instrument.strings[static_cast<std::size_t>(index)].midiNote;
            own = own || note == key;
            if (note < key && (nearest < 0 || note > instrument.strings[static_cast<std::size_t>(nearest)].midiNote))
                nearest = index;
        }
        if (!own)
            s.extensionString[static_cast<std::size_t>(key)] = nearest;
    }
    for (int index = 0; index < stringCount_; ++index)
    {
        State::StringVoice& voice = s.strings[static_cast<std::size_t>(index)];
        State::StringRings& rings = s.stringRings[static_cast<std::size_t>(index)];
        voice = {};
        voice.pressWaver.Prepare(controlPeriod / fs, pressWaverHz);
        rings = {};
        const StringSpec& spec = instrument.strings[static_cast<std::size_t>(index)];
        voice.midiNote = spec.midiNote;
        // The player's tuning (StringSpec::cents), Ando's six-player mean.
        // Their spread (StringSpec::centsSpread) is between players, which
        // player tuned the koto, not how well: one well-tuned koto takes the
        // mean (2026-11-07; a scatter was drawn about it before 0.24.0).
        voice.cents = spec.cents;
        const double area = 0.25 * pi * spec.diameter * spec.diameter;
        voice.linearMass = material.density * area;
        const double waveSpeed = 2.0 * spec.length * 440.0
            * dspMath::Pow(2.0, (spec.midiNote - 69) / 12.0 + spec.cents / 1200.0);
        voice.tension = voice.linearMass * waveSpeed * waveSpeed;
        voice.impedance = dspMath::Sqrt(voice.tension * voice.linearMass);
        const double secondMoment = pi * dspMath::Pow(spec.diameter, 4.0) / 64.0;
        const double modulus = material.youngModulus;
        const double constantLoss = material.constantLoss;
        const double bendingLoss = material.lossModulus / modulus;
        // Woodhouse and Lynch-Aird's air damping (Acta Acustica 105 (2019)
        // 516, Equation (13) with their (d + 0.2) correction, d in mm): a
        // loss factor (d + 0.2) 8 sqrt(2) rho_a / (rho d) sqrt(nu / (2 pi f)),
        // so a decay rate pi f eta = airRoot sqrt(f) that rises with the
        // partial.
        const double airRoot = pi * (spec.diameter * 1.0e3 + 0.2) * 8.0 * dspMath::Sqrt(2.0) * airDensity
            / (material.density * spec.diameter) * dspMath::Sqrt(airViscosity / airDensity / (2.0 * pi));
        voice.ji = index;

        // Both planes of one stretch of the string, at its tension.
        struct StretchDesign
        {
            double fundamentalDecay;
            double inharmonicity;
        };
        const auto designPlanes = [&] (double stretch, std::array<LoopDesign, 2>& planes, bool refine) -> StretchDesign
        {
            const double frequency = waveSpeed / (2.0 * stretch);
            const double inharmonicity = pi * pi * modulus * secondMoment / (voice.tension * stretch * stretch);
            // Both planes share the stretch's length, so only the ji's pull
            // on each (the junction, below) separates their pitches. Until
            // 0.2.0 the parallel plane was one string diameter longer, a
            // guitar's end correction after Woodhouse (Acta Acustica 90
            // (2004) 945, Sec. 4.3). On a koto's short top strings that put
            // it 7-10 cents low, so a note beat at 4-5 Hz and settled up to
            // 13 cents flat. No koto measurement supports it, and Acustra
            // dropped the same correction by ear (Docs/decisions.md,
            // 2026-10-29).
            const double airDecay = airRoot * dspMath::Sqrt(frequency);
            // The viscous loss at the fundamental goes with the air's in the
            // loop's gain; the section takes its rise above it.
            const double viscousDecay = material.viscousLoss * 4.0 * pi * pi * frequency * frequency;
            const LossSectionDesign constantDesign
                = protocodus::dsp::filters::DesignConstantLoss(
                    constantLoss, airRoot, inharmonicity, frequency, fs, material.viscousLoss);
            const LossSectionDesign bendingDesign = bendingLossSection(bendingLoss, inharmonicity, frequency, fs);
            // The sections are fitted from the second partial up and only
            // reach the fundamental by extrapolation: on the strings from
            // E-flat 5 up they took three to four times the constant loss
            // pi f delta there, and on a moved ji's key above G7, whose loop
            // is under fifteen samples at 44.1 and 48 kHz, ten times, so
            // those keys decayed twice as fast as at 96 kHz. The loop's gain
            // makes up the difference, so the fundamental loses exactly the
            // air, viscous, constant and bending rates the model gives it,
            // at every rate (Docs/validation/key-sweep-2026-11-07.md).
            const double fundamentalDecay = airDecay + viscousDecay + pi * frequency * constantLoss
                                          + bendingLossRate(1.0, inharmonicity, bendingLoss, frequency);
            const double omega0 = 2.0 * pi * frequency / fs;
            const double sectionsAtFundamental = protocodus::dsp::filters::StringFilterResponse(omega0)
                .Gain(constantDesign, bendingDesign);
            // The sections pass DC whole and lose more at every partial than
            // at the fundamental, so the loop's gain alone is its gain at
            // DC: kept under 1 so the loop stays passive, a bound that
            // stands 3 parts in 10000 above the largest gain any supported
            // key takes (C8 at 44.1 kHz, 0.99969).
            const double gain = std::min(dspMath::Exp(-fundamentalDecay / frequency) * fixedEndRoundTripGain / sectionsAtFundamental,
                                         0.9999);
            // Dispersion (designDispersion), the line then solved so the
            // fundamental is exact once the junction exists and the ji's
            // reflection phase is known (tuning below).
            const DispersionDesign design = designDispersion(frequency, inharmonicity, fs, refine);
            for (int plane = 0; plane < 2; ++plane)
            {
                LoopDesign& loop = planes[static_cast<std::size_t>(plane)];
                loop.frequency = frequency;
                loop.gain = gain;
                loop.constantDesign = constantDesign;
                loop.bendingDesign = bendingDesign;
                loop.dispersionStages = design.stages;
                loop.dispersion = design.coefficient;
                loop.dispersionPairs = design.pairs;
                loop.pair = design.pair;
                loop.dispersionCents = design.worstCents;
                loop.loopDelay = fs / frequency;
            }
            return { fundamentalDecay, inharmonicity };
        };
        const auto designPitch = [&] (State::PitchDesign& pitch, double length, bool refine)
        {
            pitch.length = length;
            const double stretchModulus = material.axialModulus > 0.0 ? material.axialModulus : modulus;
            pitch.glidePerEnergy = stretchModulus * area / (2.0 * voice.tension * waveSpeed * waveSpeed);
            const double frequency = waveSpeed / (2.0 * length);
            const auto [fundamentalDecay, inharmonicity] = designPlanes(length, pitch.planes, refine);
            pitch.inharmonicity = inharmonicity;
            const double intrinsicDecay = fundamentalDecay - dspMath::Log(fixedEndRoundTripGain) * frequency;
            pitch.intrinsicT60 = 3.0 * dspMath::Log(10.0) / intrinsicDecay;
            pitch.roundTrip = std::clamp(static_cast<int>(dspMath::Lround(fs / frequency)), 1, delayCapacity - 1);
        };
        designPitch(rings.pitch, spec.length, true);
        voice.leftLength = std::max(0.05, body.stringSpan - spec.length);
        voice.leftInharmonicity = designPlanes(voice.leftLength, rings.left, true).inharmonicity;
        {
            const double stretchModulus = material.axialModulus > 0.0 ? material.axialModulus : modulus;
            const double axialRigidity = stretchModulus * area;
            const double axialSpeed = voice.linearMass > 0.0 ? dspMath::Sqrt(axialRigidity / voice.linearMass) : 0.0;
            const double restLongFundamental = axialSpeed / (2.0 * voice.leftLength);
            voice.axialRestWaves = (2.0 * restLongFundamental < 0.90 * fs);
            const double restAxialLoss = constantLoss + bendingLoss
                + 4.0 * pi * material.viscousLoss * restLongFundamental + axialSilkSaddleLoss;
            const protocodus::dsp::filters::AxialString restAxial {
                static_cast<float>(voice.leftLength),
                static_cast<float>(voice.tension),
                voice.linearMass,
                axialRigidity,
                1.0f,
                static_cast<float>(restAxialLoss)
            };
            rings.axialRest.Design(fs, restAxial, voice.axialRestWaves);
            const double dzRest = std::max(0.005, body.bridgeHeight);
            voice.axialSinRest = dzRest / dspMath::Hypot(voice.leftLength, dzRest);
        }
        // Its moved ji's keys take the first-order dispersion fit alone: the
        // sections' refinement over a bass key's hundred partials would take
        // most of the setup's time. Each sits at its key's equal-tempered
        // pitch, not at the string's offset from its own note: a player who
        // moves a ji to make a new note tunes it to that note by ear, as a
        // press lands on its key's pitch (keyPress).
        for (int key = lowestKey; key <= highestKey; ++key)
            if (s.extensionString[static_cast<std::size_t>(key)] == index)
                designPitch(s.extension[static_cast<std::size_t>(key)],
                            waveSpeed / (2.0 * 440.0 * dspMath::Pow(2.0, (key - 69) / 12.0)), false);
    }

    // ---- The junction ---------------------------------------------------
    // Match ModalBank's single-precision sqrt(b0) * shape products so Y0 and
    // strikeMobility agree with the bank's float drive/pull tables.
    // designBody() never returns more than maxModes; the local bound says so
    // to the optimiser too, which otherwise follows ModalBank's own clamp in
    // SetActiveDimensions() to a 401st mode (GCC 13 -Warray-bounds at -O3).
    const int modeCount = std::min(s.modeCount, maxModes);
    BarMatrix y0m {};
    s.strikeMobility = {};
    for (int index = 0; index < modeCount; ++index)
    {
        const Mode& mode = s.modes[static_cast<std::size_t>(index)];
        const double root = mode.b0 > 0.0 ? fastSqrt(mode.b0) : 0.0;
        std::array<double, barCoordinates> shape {};
        for (std::size_t c = 0; c < barCoordinates; ++c)
            shape[c] = static_cast<double>(static_cast<float>(root * mode.participation[c]));
        for (std::size_t i = 0; i < barCoordinates; ++i)
            for (std::size_t j = 0; j < barCoordinates; ++j)
                y0m.m[i][j] += shape[i] * shape[j];
        for (std::size_t key = 0; key < strikeKeys.size(); ++key)
        {
            const double strike = static_cast<double>(static_cast<float>(root * mode.strike[key]));
            for (std::size_t c = 0; c < barCoordinates; ++c)
                s.strikeMobility[key][c] += shape[c] * strike;
        }
    }
    s.immediateMobilityTransposed = y0m.Transposed();
    ModeBank& bank = s.bank;
    bank.ClearAll();
    bank.SetActiveDimensions(static_cast<std::size_t>(modeCount), barCoordinates);
    s.strikeShape = {};
    s.pullShape = {};
    for (int index = 0; index < modeCount; ++index)
    {
        const Mode& mode = s.modes[static_cast<std::size_t>(index)];
        const auto k = static_cast<std::size_t>(index);
        const double root = mode.b0 > 0.0 ? fastSqrt(mode.b0) : 0.0;
        for (std::size_t c = 0; c < barCoordinates; ++c)
            s.pullShape[c][k] = static_cast<float>(root * mode.participation[c]);
        for (std::size_t key = 0; key < strikeKeys.size(); ++key)
            s.strikeShape[key][k] = static_cast<float>(root * mode.strike[key]);
        // Its share of the volume acceleration (process()) carries the
        // k / 2fs of its bilinear design, k = w / tan(w / 2fs), so the shared
        // differentiator, j tan(w / 2fs), gives it j w / 2fs; the part in
        // quadrature takes its j from PhaseNetwork.
        const double omega = 2.0 * pi * mode.frequency;
        const double warp = omega / dspMath::Tan(omega / (2.0 * fs)) / (2.0 * fs);
        bank.SetMode(k, mode.b0, mode.a1, mode.a2,
                     mode.participation.data(), barCoordinates,
                     mode.radiationLeft * warp, mode.radiationRight * warp,
                     0.0, 0.0, true);
        bank.SetModeQuadrature(k,
                               mode.radiationLeftQuadrature * warp,
                               mode.radiationRightQuadrature * warp,
                               true);
    }
    std::array<bool, ModeBank::kGroups> keepResting {};
    keepResting.fill(true);
    bank.FinalizeGroups(keepResting.data());
#if defined(ACUKOTO_DISABLE_AVX2)
    bank.SetUseAvx2Fma(false);
#endif
    s.pullGroupCount = 0;
    for (std::size_t g = 0; g < bank.ActiveGroups(); ++g)
        if (bank.GetGroupKind(g) != protocodus::dsp::modal::GroupKind::Unheard)
            s.pullGroups[s.pullGroupCount++] = static_cast<std::uint16_t>(g);
    // Both stretches of a string meet at its ji, each a wave impedance.
    BarMatrix zg {};
    for (int index = 0; index < stringCount_; ++index)
    {
        const State::StringVoice& voice = s.strings[static_cast<std::size_t>(index)];
        zg.m[static_cast<std::size_t>(voice.ji)][static_cast<std::size_t>(voice.ji)] += 2.0 * voice.impedance;
        zg.m[voice.tipCoordinate()][voice.tipCoordinate()] += 2.0 * voice.impedance;
    }
    for (std::size_t i = 0; i < barCoordinates; ++i)
        s.stringImpedance[i] = zg.m[i][i];
    s.solveTransposed = y0m.LoadedInverse(zg).Transposed();

    // ---- Tuning: each port's reflection phase from the continuous model --
    // Each stretch's loop, both planes, sees the ji loaded by every other
    // stretch's wave impedance. A string has one length, so both planes take
    // one line: the one that cancels the mean of their two reflection leads
    // at the fundamental. That puts the pitch the pair beats about on the
    // tuning and leaves the ji's pull on each plane to separate their
    // fundamentals. Until 0.25.19 each plane's line cancelled its own lead,
    // which gave the planes two lengths wherever a body mode pulls one of
    // them at the fundamental: G3's lines stood 3.96 cents apart, E-flat 4's
    // 3.12 and A4's 2.36, so every partial above the fundamental sounded
    // twice, that far apart, and beat.
    for (int index = 0; index < stringCount_; ++index)
    {
        State::StringVoice& voice = s.strings[static_cast<std::size_t>(index)];
        State::StringRings& rings = s.stringRings[static_cast<std::size_t>(index)];
        // `bends`: the reflection phase is found again at every bend ratio;
        // otherwise its phase at rest stands for the bend's (a moved ji's
        // keys, which would take several times the whole setup's time; a
        // bend there can sit a few cents off where it crosses a body mode).
        const auto tune = [&] (std::array<LoopDesign, 2>& planes, bool bends)
        {
            const double f0 = planes[0].frequency;
            const std::array<std::size_t, 2> ports { static_cast<std::size_t>(voice.ji), voice.tipCoordinate() };
            // Each port's admittance with every other port loading the ji;
            // both planes share the stretch's frequency and the body's
            // mobility there.
            const auto reflectionLead = [&] (double frequency)
            {
                const double omega = 2.0 * pi * frequency;
                // Summed as real and imaginary parts apart, which a complex
                // times a real keeps apart anyway, so that the sums vectorize.
                BarMatrix real {}, imaginary {};
                for (int m = 0; m < s.modeCount; ++m)
                {
                    const Mode& mode = s.modes[static_cast<std::size_t>(m)];
                    const double wm = 2.0 * pi * mode.frequency;
                    const Complex response = Complex(0.0, omega)
                        / Complex(wm * wm - omega * omega, omega * wm / mode.q);
                    for (std::size_t i = 0; i < barCoordinates; ++i)
                    {
                        const Complex scaled = response * mode.participation[i];
                        const double scaledReal = scaled.Real(), scaledImaginary = scaled.Imag();
                        for (std::size_t j = i; j < barCoordinates; ++j)
                        {
                            real.m[i][j] += scaledReal * mode.participation[j];
                            imaginary.m[i][j] += scaledImaginary * mode.participation[j];
                        }
                    }
                }
                std::array<std::array<Complex, barCoordinates>, barCoordinates> mobility;
                for (std::size_t i = 0; i < barCoordinates; ++i)
                    for (std::size_t j = i; j < barCoordinates; ++j)
                        mobility[i][j] = mobility[j][i] = Complex(real.m[i][j], imaginary.m[i][j]);
                std::array<double, 2> leads {};
                for (int plane = 0; plane < 2; ++plane)
                {
                    const std::size_t port = ports[static_cast<std::size_t>(plane)];
                    // Y_port = e^T (I + Y W)^-1 Y e, W the other stretches.
                    std::array<std::array<Complex, barCoordinates>, barCoordinates> system {};
                    for (std::size_t i = 0; i < barCoordinates; ++i)
                        for (std::size_t j = 0; j < barCoordinates; ++j)
                        {
                            const double others = zg.m[j][j] - (j == port ? voice.impedance : 0.0);
                            system[i][j] = (i == j ? 1.0 : 0.0) + mobility[i][j] * others;
                        }
                    const auto inverted = dspMath::Inverse(system);
                    Complex admittance = 0.0;
                    for (std::size_t k = 0; k < barCoordinates; ++k)
                        admittance += inverted[port][k] * mobility[k][port];
                    const Complex zy = voice.impedance * admittance;
                    // R = (ZY - 1)/(1 + ZY); the loop carries -R.
                    leads[static_cast<std::size_t>(plane)] = dspMath::Arg((1.0 - zy) / (1.0 + zy));
                }
                return 0.5 * (leads[0] + leads[1]);
            };
            const double omega0 = 2.0 * pi * f0 / fs;
            const double lead0 = reflectionLead(f0);
            const auto allpassLag = [](int order, double c1, double c2, double omega) noexcept
            {
                return order == 1
                    ? protocodus::dsp::filters::FirstOrderAllpassLag(c1, omega)
                    : protocodus::dsp::filters::Thiran2PhaseLag(c1, c2, omega);
            };
            // Both planes have the same loss and dispersion filters and use
            // the mean reflection lead. Solve one line for the pair.
            LoopDesign& loop = planes[0];
            const LineTuning rest { omega0, loop.filterLag(omega0), lead0, firstOrderDelayCutoff };
            const double lower = rest.Lag(6.0, allpassLag) < 2.0 * pi ? 6.0 : minimumLineDelay;
            loop.restLineDelay = rest.Solve(lower, delayCapacity - 16.0, allpassLag);
            for (std::size_t k = 0; k < bendRatios.size(); ++k)
            {
                const double omega = omega0 * bendRatios[k];
                const double lead = bends ? reflectionLead(omega * fs / (2.0 * pi)) : lead0;
                const double filter = bendRatios[k] == 1.0 ? rest.filterLag : loop.filterLag(omega);
                const LineTuning tuning { omega, filter, lead, firstOrderDelayCutoff };
                loop.lagCycles[k] = (tuning.Lag(loop.restLineDelay, allpassLag)
                                     - omega * loop.restLineDelay) / (2.0 * pi);
                const double estimated = (1.0 - loop.lagCycles[k]) * loop.loopDelay / bendRatios[k];
                if (estimated < 8.0
                    && tuning.Lag(8.0, allpassLag) >= 2.0 * pi)
                {
                    // Near Nyquist the interpolator's phase depends strongly
                    // on its own fractional delay. Solve that actual section,
                    // rather than scaling the phase measured at the rest tap.
                    const double line = tuning.Solve(minimumLineDelay, 8.0, allpassLag);
                    loop.lagCycles[k] = 1.0 - line * bendRatios[k] / loop.loopDelay;
                }
            }
            planes[1].restLineDelay = loop.restLineDelay;
            planes[1].lagCycles = loop.lagCycles;
        };
        tune(rings.pitch.planes, true);
        tune(rings.left, true);
        // What a clear of this string has to zero (LoopPair::reach,
        // StringVoice::clearSquares): its longest lines and round trip, over
        // every pitch its ji can give it, at the lowest ratio the controls
        // reach. The tension glide only raises the ratio, and so does a
        // left-hand press: its waver would have to stand 33 standard
        // deviations (1 / (2 pressForceSpread)) under its mean to undo it.
        const double lowestRatio = dspMath::Pow(2.0, lowestPitchBend / 12.0) * dspMath::Pow(2.0, lowestHandPress / 12.0);
        // Rounded up with a sample to spare, as the lines are.
        const auto longestRoundTrip = [&] (const State::PitchDesign& pitch)
        {
            return std::clamp(static_cast<int>(dspMath::Ceil(fs / (pitch.planes[0].frequency * lowestRatio))) + 1,
                              pitch.roundTrip, delayCapacity - 1);
        };
        voice.speaking.longest[0] = rings.pitch.planes[0].longestLine(lowestRatio);
        voice.speaking.longest[1] = rings.pitch.planes[1].longestLine(lowestRatio);
        voice.rest.longest[0] = rings.left[0].longestLine(lowestRatio);
        voice.rest.longest[1] = rings.left[1].longestLine(lowestRatio);
        voice.longestRoundTrip = longestRoundTrip(rings.pitch);
        for (int key = lowestKey; key <= highestKey; ++key)
            if (s.extensionString[static_cast<std::size_t>(key)] == index)
            {
                State::PitchDesign& extension = s.extension[static_cast<std::size_t>(key)];
                tune(extension.planes, false);
                voice.speaking.longest[0] = std::max(voice.speaking.longest[0], extension.planes[0].longestLine(lowestRatio));
                voice.speaking.longest[1] = std::max(voice.speaking.longest[1], extension.planes[1].longestLine(lowestRatio));
                voice.longestRoundTrip = std::max(voice.longestRoundTrip, longestRoundTrip(extension));
            }
        voice.speaking.whole[0] = wholeFor(rings.pitch.planes[0].restLineDelay);
        voice.speaking.whole[1] = wholeFor(rings.pitch.planes[1].restLineDelay);
        voice.rest.whole[0] = wholeFor(rings.left[0].restLineDelay);
        voice.rest.whole[1] = wholeFor(rings.left[1].restLineDelay);
        applyPitch(index);
    }

    s.outputGain = instrument.outputGain;
    PlayingControls controls {};
    controls.technique = instrument.technique;
    controls.pluckDistance = instrument.pluckDistance;
    controls.normalShare = instrument.normalShare;
    controls.room = instrument.room;
    setControls(controls);
    reset();
}

void AcukotoEngine::reset() noexcept
{
    State& s = *state_;
    for (int index = 0; index < stringCount_; ++index)
    {
        auto& voice = s.strings[static_cast<std::size_t>(index)];
        auto& rings = s.stringRings[static_cast<std::size_t>(index)];
        // Every ji back in its place, as a fresh instance has them, and
        // always: a ringing string's round trip follows its tension glide.
        applyPitch(index);
        voice.pressTarget = voice.pressRatio = voice.pressFrom = 1.0;
        voice.pressPeriods = voice.pressElapsed = 0;
        voice.pressWaver.Reset();
        voice.handRatio = 1.0;
        voice.loopRatio = 1.0;
        s.notePress[static_cast<std::size_t>(index)] = 0.0;
        voice.raised = false;
        voice.speaking.reset(rings.speaking, rings.speakingCold);
        voice.rest.reset(rings.rest, rings.restCold);
        voice.squaresIndex = 0;
        voice.clearSquares(rings.squares);
        voice.energy = 0.0;
        voice.keyDown = voice.sustained = voice.plucked = voice.pluckedLeft = false;
        voice.leftQuietSamples = 0;
        voice.ownerNote = -1;
        voice.keys = 0;
        voice.thumbRest = 0;
        voice.muted = voice.staccato = false;
        voice.dampingDirty = true;
        voice.unloading = {};
        voice.unloadingDecay = {};
        voice.unloadingLeft = {};
        voice.axialLastStretch = 0.0;
        voice.axialDispPeak = 0.0f;
        voice.axialReadState = 0.0f;
        voice.axialHandDamping = 1.0f;
        voice.axialSampleDamping = 1.0f;
        voice.axialRestSampleDamping = 1.0f;
        voice.axialDispWrite = 0;
        voice.axialValidAge = 0;
        voice.axialQuietSamples = 0;
        voice.axialActive = false;
        voice.axialStretchActive = false;
        voice.axialRereference = true;
        voice.axialScrapeSpeak = 0.0f;
        voice.axialScrapeRest = 0.0f;
        rings.axialDisp.fill(0.0f);
        rings.axialSpeaking.writeIndex = 0;
        rings.axialSpeaking.thiranY1 = rings.axialSpeaking.lossY1 = rings.axialSpeaking.force = 0.0f;
        rings.axialSpeaking.bandState = {};
        rings.axialSpeaking.ring.fill(0.0f);
        rings.axialRest.writeIndex = 0;
        rings.axialRest.thiranY1 = rings.axialRest.lossY1 = rings.axialRest.force = 0.0f;
        rings.axialRest.bandState = {};
        rings.axialRest.ring.fill(0.0f);
    }
    for (int ch = 0; ch < 2; ++ch)
    {
        const auto uch = static_cast<std::size_t>(ch);
        s.mic[uch].Clear();
        s.proximity[uch].Reset();
        s.nearFieldFilter[uch].Reset();
    }
    s.scheduledCount = 0;
    s.latched = 0;
    s.tsukiIro = {};
    s.yuri = {};
    s.scrapes = {};
    s.clock = 0;
    s.pluckMemory = {};
    s.lastPlucked = -1;
    s.strokeDelay = 0.0;
    s.momentClock = -1;
    s.bank.Reset();
    s.modalPast = {};
    s.modalPastStale = false;
    s.strike.active = false;
    s.previousLeft = s.previousRight = 0.0;
    s.pressureLeft = s.pressureRight = 0.0;
    s.phaseState = {};
    s.room.Reset();
    s.sustain = false;
    s.damp = false;
    s.idle = true;
    s.quietSamples = 0;
    s.controlCountdown = 0;
    s.random.Seed(0x5eed1ac0ffeeull);
    s.hand.Seed(0x1ef7a11dull);
    s.bend = s.bendTarget;
    s.handString = -1;
    s.output = s.outputTarget;
#if defined(ACUKOTO_ENERGY_DIAGNOSTICS)
    s.junctionEnergy = {};
#endif
}

const InstrumentSpec& AcukotoEngine::instrument() const noexcept { return state_->instrument; }

int AcukotoEngine::stringForNote(int midiNote) const noexcept
{
    for (int index = 0; index < stringCount_; ++index)
        if (state_->strings[static_cast<std::size_t>(index)].midiNote == midiNote)
            return index;
    return -1;
}

namespace
{
// A hand control as a decay rate (1/s): 0, a hand resting on the string, an
// amplitude time constant of 30 ms (Acustra's); 1, no hand at all. Between,
// the time constant grows geometrically, to 6 s just short of 1.
double handRate(double setting) noexcept
{
    return setting >= 1.0 ? 0.0 : 1.0 / (0.03 * dspMath::Pow(200.0, setting));
}

double unitClamp(double x) noexcept { return x > 1.0 ? 1.0 : (x >= 0.0 ? x : 0.0); }

// Below this mean squared wave velocity a released string has stopped
// sounding from its pluck.
constexpr double silentEnergy = 1.0e-6;
// The engine sleeps once its output, before the volume and with the room's
// whole tail, has stayed below -170 dBFS for half a second and every
// string's energy is below one where a ringing string radiates about that.
constexpr double idleLevel = 3.0e-9;
constexpr double idleEnergy = 1.0e-12;

// A squared velocity for the running-energy ring (StringVoice::squares), which
// holds floats. In the first samples after the engine wakes a string that
// was not plucked moves by under 1e-19, and its square is under the smallest
// normal float: stored as it is, it is a subnormal that the sum then reads a
// round trip later, where a host has not set flush-to-zero. It counts as none.
inline float ringSquare(double square) noexcept
{
    return dspMath::NarrowAbove(square, std::numeric_limits<float>::min());
}
} // namespace

void AcukotoEngine::applyPitch(int string, int extensionKey) noexcept
{
    State::StringVoice& voice = state_->strings[static_cast<std::size_t>(string)];
    State::StringRings& rings = state_->stringRings[static_cast<std::size_t>(string)];
    const State::PitchDesign& pitch = extensionKey >= 0 ? state_->extension[static_cast<std::size_t>(extensionKey)]
                                                        : rings.pitch;
    state_->notePress[static_cast<std::size_t>(string)] = 0.0;
    voice.raised = false;
    voice.loopRatio = 1.0;
    voice.extensionKey = extensionKey;
    voice.frequency = pitch.planes[0].frequency;
    voice.length = pitch.length;
    voice.inharmonicity = pitch.inharmonicity;
    voice.intrinsicT60 = pitch.intrinsicT60;
    voice.glidePerEnergy = pitch.glidePerEnergy;
    // The new round trip's window over the squares already held.
    voice.roundTrip = pitch.roundTrip;
    voice.squaresSum = History::EnergySum(rings.squares.data(), voice.squaresIndex, voice.roundTrip);
    voice.energy = voice.squaresSum / voice.roundTrip;
    voice.speaking.apply(pitch.planes[0], pitch.planes[1], rings.speaking, rings.speakingCold);
    voice.rest.apply(rings.left[0], rings.left[1], rings.rest, rings.restCold);
    voice.dampingDirty = true;
    {
        const StringMaterial& mat = state_->instrument.material;
        const StringSpec& spec = state_->instrument.strings[static_cast<std::size_t>(string)];
        const double area = 0.25 * pi * spec.diameter * spec.diameter;
        const double stretchModulus = mat.axialModulus > 0.0 ? mat.axialModulus : mat.youngModulus;
        const double axialRigidity = stretchModulus * area;
        // Synthetic moved-ji MIDI extension keys above A5 keep the top string's
        // physical bridge-to-ryukaku geometry (rings.pitch.length >= 0.21 m, matching
        // pluck()'s measuredOn) so 1/L^2 axial stretch and bridge ramp angle never
        // blow up on artificial 4-5 cm extension pitches.
        const double speakLen = std::max(0.02, std::max(rings.pitch.length, voice.length));
        const double axialSpeed = voice.linearMass > 0.0 ? dspMath::Sqrt(axialRigidity / voice.linearMass) : 0.0;
        const double speakLongFundamental = axialSpeed / (2.0 * speakLen);
        voice.axialSpeakingWaves = (voice.extensionKey < 0) && (2.0 * speakLongFundamental < 0.90 * sampleRate_);
        const double speakBendingLoss = mat.youngModulus > 0.0 ? (mat.lossModulus / mat.youngModulus) : 0.0;
        const double speakAxialLoss = mat.constantLoss + speakBendingLoss
            + 4.0 * pi * mat.viscousLoss * speakLongFundamental + axialSilkSaddleLoss;
        const protocodus::dsp::filters::AxialString speakAxial {
            static_cast<float>(speakLen),
            static_cast<float>(voice.tension),
            voice.linearMass,
            axialRigidity,
            1.0f,
            static_cast<float>(speakAxialLoss)
        };
        rings.axialSpeaking.Design(sampleRate_, speakAxial, voice.axialSpeakingWaves);
        const double dzSpeak = std::max(0.005, state_->instrument.body.bridgeHeight - ryukakuSaddleElevation);
        voice.axialSinSpeak = dzSpeak / dspMath::Hypot(speakLen, dzSpeak);
        voice.axialBaseDecay = static_cast<float>(dspMath::Exp(-axialPhantomDecayRate / std::max(20.0, voice.frequency)));
        voice.axialRereference = true;
    }
}

// Every hand on the string, as one loss per round trip reached over a round
// trip: the palm on all strings, and on a string nobody holds, the playing
// hand (plucked) or the resting hand (idle).
ACUKOTO_NOINLINE void AcukotoEngine::updateDamping(int string) noexcept
{
    const State& s = *state_;
    State::StringVoice& voice = state_->strings[static_cast<std::size_t>(string)];
    const State::StringRings& rings = state_->stringRings[static_cast<std::size_t>(string)];
    voice.dampingDirty = false;
    const double dampLoss = s.damp ? handRate(0.0) : 0.0;
    double rate = s.muteRate + dampLoss;
    double left = s.muteRate + dampLoss;
    if (!voice.keyDown && !voice.sustained)
    {
        // The hand lies on the stretch it plucked and takes every partial at
        // Release's rate, at once for a staccato. From 0.25.4 to 0.25.21
        // Release was a point contact where the tsume had plucked, 4.5 cm
        // from the ryukaku, beside every low partial's node: at Release 0,
        // D3's fundamental stood 17 dB down a second after its key-up and
        // A3's 26, where 30 ms asks 290 (Docs/validation/artifact-audit-2026-11-18.md).
        const double stop = voice.staccato ? handRate(0.0) : s.releaseRate;
        if (voice.pluckedLeft)
            left += stop;
        else
            rate += voice.plucked ? stop : s.sympathyRate;
    }
    // The thumb's tsume resting on the string stops it as a hand does.
    if (voice.thumbRest > 0)
        rate += handRate(0.0);
    const double damping = rate > 0.0 ? dspMath::Exp(-rate / voice.frequency) : 1.0;
    voice.speaking.setDamping(damping, rings.speakingCold);
    voice.axialHandDamping = static_cast<float>(damping);
    const double speakAxialStep = voice.axialSpeakingWaves
        ? std::max(1.0, static_cast<double>(rings.axialSpeaking.roundTrip)) : 1.0;
    voice.axialSampleDamping = rate > 0.0
        ? static_cast<float>(dspMath::Exp(-rate * speakAxialStep / sampleRate_)) : 1.0f;
    // A left-of-ji stroke releases onto that stretch. It must not instead
    // damp the speaking length and leave its directly excited stretch free
    // (which made Release and Staccato ineffective).
    // The palm, an oshide press and a resting hand still reach the rest
    // stretch too: a string at rest rings in sympathy along its whole
    // length or not at all.
    // Until 0.11.2 the stretch beyond G5's ji, whose second partial stands
    // at D4's pitch, rang on at D4 10 dB over a D4 pressed up a whole tone,
    // at Sympathy 0 as at 1.
    if (voice.pressTarget > 1.0 || (string == s.handString && s.handTarget != 1.0))
        left += handRate(0.0);
    else if (!voice.plucked && !voice.pluckedLeft && !voice.keyDown && !voice.sustained)
        left += s.sympathyRate;
    voice.rest.setDamping(left > 0.0 ? dspMath::Exp(-left * rings.restCold.loopDelay[0] / sampleRate_) : 1.0,
                          rings.restCold);
    const double restAxialStep = voice.axialRestWaves
        ? std::max(1.0, static_cast<double>(rings.axialRest.roundTrip)) : 1.0;
    const double axialLeftRate = s.muteRate + dampLoss
        + ((!voice.keyDown && !voice.sustained && voice.pluckedLeft)
            ? (voice.staccato ? handRate(0.0) : s.releaseRate) : 0.0);
    voice.axialRestSampleDamping = axialLeftRate > 0.0
        ? static_cast<float>(dspMath::Exp(-axialLeftRate * restAxialStep / sampleRate_)) : 1.0f;
}

void AcukotoEngine::setControls(const PlayingControls& controls) noexcept
{
    State& s = *state_;
    const PlayingControls previous = controls_;
    PlayingControls& c = controls_;
    c = controls;
    c.pluckDistance = fastFinite(c.pluckDistance) ? std::clamp(c.pluckDistance, 0.005, 0.5) : 0.05;
    c.normalShare = std::clamp(unitClamp(c.normalShare), 0.01, 0.9);
    c.release = unitClamp(c.release);
    c.mute = unitClamp(c.mute);
    c.sympathy = unitClamp(c.sympathy);
    c.room = unitClamp(c.room);
    c.width = 2.0 * unitClamp(0.5 * c.width);
    c.volume = c.volume >= 0.0 && c.volume <= 4.0 ? c.volume : (c.volume > 4.0 ? 4.0 : 0.0);
    c.pitchBend = c.pitchBend >= lowestPitchBend && c.pitchBend <= 12.0 ? c.pitchBend
                                                                          : (c.pitchBend > 12.0 ? 12.0 : 0.0);
    // Hiki-iro draws a ringing string toward the ji, reducing its speaking
    // tension: Pro Musica Nipponia, "Koto", technique 6, describes half- or
    // whole-tone falls on the middle strings, harder on the lowest/highest
    // (https://www.promusica.or.jp/english/koto.html). Allow the conservative
    // half-tone downward gesture, beside the existing upward press. This is
    // a pitch/tension gesture; the finger's frictional slip is not modelled.
    c.handPress = fastFinite(c.handPress) ? std::clamp(c.handPress, lowestHandPress, 3.0) : 0.0;

    s.releaseRate = handRate(c.release);
    s.sympathyRate = handRate(c.sympathy);
    // A full palm: an amplitude time constant of about 33 ms. Authored.
    s.muteRate = 30.0 * c.mute * c.mute;
    if (c.release != previous.release || c.sympathy != previous.sympathy || c.mute != previous.mute)
        for (int index = 0; index < stringCount_; ++index)
            s.strings[static_cast<std::size_t>(index)].dampingDirty = true;
    if (c.pitchBend != previous.pitchBend)
        s.bendTarget = dspMath::Pow(2.0, c.pitchBend / 12.0);
    if (c.handPress != previous.handPress)
    {
        s.handTarget = dspMath::Pow(2.0, c.handPress / 12.0);
        // The hand resting on the stretch beyond the ji comes and goes with
        // the press.
        if (s.handString >= 0 && (c.handPress != 0.0) != (previous.handPress != 0.0))
            s.strings[static_cast<std::size_t>(s.handString)].dampingDirty = true;
    }
    // Mid/side: width 1 is the two microphones as they are.
    s.outputTarget = { 0.5 * c.room, 0.5 * (1.0 + c.width), 0.5 * (1.0 - c.width), c.volume };
    // A silent engine has nothing to glide: take the controls at once, as
    // process() does while idle, so the first pluck after prepare() sounds
    // as one after reset() does rather than fading in from zero.
    if (s.idle)
    {
        s.output = s.outputTarget;
        s.bend = s.bendTarget;
        if (s.handString >= 0)
            s.strings[static_cast<std::size_t>(s.handString)].handRatio = s.handTarget;
    }
}

void AcukotoEngine::noteOn(int midiNote, float velocity) noexcept
{
    if (!(velocity > 0.0f))
        return;
    if (midiNote >= lowestKey && midiNote < lowestKey + techniqueKeyCount
        && midiNote < state_->lowestStringNote - strikeKeyCount)
    {
        techniqueKey(midiNote - lowestKey, velocity);
        return;
    }
    int index = stringForNote(midiNote);
    // Legato: a note played while the key of a sounding string is still
    // down, which that string reaches by its press alone, is the left hand
    // moving the press with the string ringing on, not a new pluck: ato-oshi
    // a semitone or a whole tone up from its own note, or letting the press
    // go back down to it. A note an open string of its own sounds is
    // plucked there, as a player would. Only a single line slurs: with any
    // other key down, the new note belongs to a chord and is plucked (the
    // owner's call from playing the Rack device, Docs/decisions.md
    // 2026-10-31). PlayingControls::legato turns it on.
    int keysDown = 0;
    for (int string = 0; string < stringCount_; ++string)
        keysDown += state_->strings[static_cast<std::size_t>(string)].keyDown ? 1 : 0;
    if (controls_.oshide && controls_.legato && keysDown == 1)
        for (int string = 0; string < stringCount_; ++string)
        {
            State::StringVoice& voice = state_->strings[static_cast<std::size_t>(string)];
            const int step = midiNote - voice.midiNote;
            if (!voice.keyDown || voice.ownerNote == midiNote || !(voice.energy > silentEnergy)
                || voice.extensionKey >= 0 || step < 0 || step > 2 || (index >= 0 && index != string))
                continue;
            press(string, keyPress(step, voice.cents), pressGlide);
            voice.ownerNote = midiNote;
            voice.keys = 1;
            return;
        }
    int pressed = 0;
    // Oshide: the nearest string below, a semitone or a whole tone, and not
    // one another key or the pedal holds if the next one down will do: in a
    // chord with E-flat 4, a player takes E4 on D4 pressed a whole tone and
    // leaves E-flat 4 sounding. Until 0.11.2 E4 always took E-flat 4's
    // string and cut it.
    if (index < 0 && controls_.oshide)
    {
        // The key struck again while a string still sounds its note by its
        // press (the key held, or the pedal) is plucked again there, as a
        // player repeats a pressed note. Until 0.25.1 the held string counted
        // as taken, so repeated E4s alternated E-flat 4 and D4 and left two
        // strings sounding one note a few cents apart.
        for (int step = 1; step <= 2 && index < 0; ++step)
        {
            const int string = stringForNote(midiNote - step);
            if (string >= 0 && state_->strings[static_cast<std::size_t>(string)].ownerNote == midiNote
                && (state_->strings[static_cast<std::size_t>(string)].keyDown
                    || state_->strings[static_cast<std::size_t>(string)].sustained))
            {
                index = string;
                pressed = step;
            }
        }
        for (int step = 1; step <= 2 && index < 0; ++step)
        {
            const int string = stringForNote(midiNote - step);
            if (string >= 0 && !state_->strings[static_cast<std::size_t>(string)].keyDown
                && !state_->strings[static_cast<std::size_t>(string)].sustained)
            {
                index = string;
                pressed = step;
            }
        }
        for (int step = 1; step <= 2 && index < 0; ++step)
            if ((index = stringForNote(midiNote - step)) >= 0)
                pressed = step;
    }
    // A key below every string: no koto plays it. The twelve under the lowest
    // string are a hand striking the body, as players do (Pornprasit 2010,
    // section 2.9); those further down play techniques (techniqueKey).
    if (index < 0 && midiNote < state_->lowestStringNote)
    {
        const int key = midiNote - (state_->lowestStringNote - strikeKeyCount);
        if (key >= 0 && midiNote >= lowestKey)
            strike(key, velocity);
        return;
    }
    // A key no string or press reaches: the nearest string below, its ji
    // moved to the key (State::extension).
    int extensionKey = -1;
    if (index < 0 && midiNote >= lowestKey && midiNote <= highestKey)
    {
        index = state_->extensionString[static_cast<std::size_t>(midiNote)];
        extensionKey = index >= 0 ? midiNote : -1;
    }
    if (index < 0)
        return;
    const int style = state_->latched;
    // Oshi-awase: the string below is pressed up to this one's note and both
    // sound it, one stroke across the two (Pro Musica Nipponia, technique
    // 21). A press reaches a whole tone, a tone and a half on a slack string
    // (Kikuchi), so a string below up to two semitones away takes it.
    if ((style & oshiAwaseStroke) != 0 && pressed == 0 && extensionKey < 0 && index > 0)
    {
        const int step = midiNote - state_->strings[static_cast<std::size_t>(index - 1)].midiNote;
        if (step >= 1 && step <= 2)
            startNote(index - 1, midiNote, velocity, step, -1, style);
    }
    startNote(index, midiNote, velocity, pressed, extensionKey, style);
}

// A free key below the body's: it latches a technique for the notes that
// follow (pressed again, it lets go; one of each group at a time), or plays a
// gesture on the last string played or across the strings.
void AcukotoEngine::techniqueKey(int key, float velocity) noexcept
{
    State& s = *state_;
    const auto latch = [&s] (int bit, int group)
    {
        s.latched = (s.latched & bit) != 0 ? s.latched & ~bit : (s.latched & ~group) | bit;
    };
    const auto periods = [this] (double seconds)
    {
        return std::max(1, nearestInt(seconds * sampleRate_ / controlPeriod));
    };
    const int string = s.handString;
    const double base = string >= 0 ? s.notePress[static_cast<std::size_t>(string)] : 0.0;
    const auto schedule = [&s] (const State::Scheduled& event)
    {
        if (s.scheduledCount < maxScheduled)
            s.scheduled[static_cast<std::size_t>(s.scheduledCount++)] = event;
    };
    switch (key)
    {
        case sukuiKey: latch(backStroke, strokeGroup); break;
        case tremoloKey: latch(tremoloStroke, strokeGroup); break;
        case pizzicatoKey: latch(fingerStroke, strokeGroup); break;
        case nearKey: latch(nearStroke, positionGroup); break;
        case offKey: latch(offStroke, positionGroup); break;
        case leftKey: latch(leftStroke, positionGroup); break;
        case harmonicKey: latch(harmonicStroke, 0); break;
        case muteKey: latch(mutedStroke, 0); break;
        case staccatoKey: latch(staccatoStroke, 0); break;
        case oshiAwaseKey: latch(oshiAwaseStroke, 0); break;
        case tsukiIroKey:
            if (string >= 0)
            {
                if (s.yuri.string == string)
                    s.yuri.active = false;
                s.tsukiIro = { true, string, base, true, periods(tsukiIroUp) };
                setPressGlide(string, base + tsukiIroRise, tsukiIroUp);
            }
            break;
        case yuriKey:
            if (string >= 0)
            {
                if (s.tsukiIro.string == string)
                    s.tsukiIro.active = false;
                s.yuri = { true, string, base, true, periods(yuriHalf) };
                setPressGlide(string, base + yuriPeak, yuriHalf);
            }
            break;
        case oshiHanashiKey:
            if (string >= 0)
            {
                s.tsukiIro.active = s.yuri.active = false;
                press(string, 0.0, oshiHanashiTime);
            }
            break;
        case glissandoUpKey:
        case glissandoDownKey:
        {
            // Far to near with the tsume's front, near to far with its backs
            // (Kikuchi: "sweeping down across the strings with the backs of
            // the picks"), one string every glissandoInterval.
            const bool down = key == glissandoDownKey;
            const int style = (down ? backStroke : 0) | (s.latched & (positionGroup | mutedStroke));
            s.strokeDelay = 0.0;
            int at = 0;
            for (int k = 0; k < stringCount_; ++k)
            {
                const int target = down ? stringCount_ - 1 - k : k;
                if (k == 0)
                    strokeString(target, velocity, style);
                else
                    schedule({ State::Later::Sweep, at += strokeInterval(glissandoInterval), target, 0, velocity, 0, -1,
                               false, style });
            }
            break;
        }
        case chirashiKey:
        case suriKey:
            startScrape(key == suriKey, velocity);
            break;
        default: break;
    }
}

// Chirashi-zume and suri-zume on the strings held, at most two, or on the
// last string played (suri-zume: and the one below it).
void AcukotoEngine::startScrape(bool suri, float velocity) noexcept
{
    State& s = *state_;
    std::array<int, 2> chosen { -1, -1 };
    int found = 0;
    for (int string = stringCount_ - 1; string >= 0 && found < 2; --string)
        if (s.strings[static_cast<std::size_t>(string)].keyDown)
            chosen[static_cast<std::size_t>(found++)] = string;
    if (found == 0 && s.handString >= 0)
    {
        chosen[0] = s.handString;
        found = 1;
        if (suri && s.handString > 0)
            chosen[static_cast<std::size_t>(found++)] = s.handString - 1;
    }
    if (found == 0)
        return;
    if (s.idle)
    {
        s.idle = false;
        s.controlCountdown = 0;
    }
    s.quietSamples = 0;
    s.scrapes = {};
    const double v = std::clamp(static_cast<double>(velocity), 0.0, 1.0);
    for (int k = 0; k < found; ++k)
    {
        const int string = chosen[static_cast<std::size_t>(k)];
        const State::StringVoice& voice = s.strings[static_cast<std::size_t>(string)];
        State::Scrape& scrape = s.scrapes[static_cast<std::size_t>(k)];
        scrape = {};
        scrape.active = true;
        scrape.string = string;
        scrape.twoWay = suri;
        scrape.length = std::max(1, nearestInt((suri ? 2.0 * suriTime : chirashiTime) * sampleRate_));
        scrape.from = 0.01;
        scrape.to = std::min(scrape.from + (suri ? suriTravel : chirashiTravel), 0.8 * voice.length);
        const double touch = s.instrument.strings[static_cast<std::size_t>(string)].touch;
        // A band-pass of unit peak gain (RBJ), its output scaled to unit
        // variance for white noise of unit variance: the noise bandwidth of
        // a second-order band-pass is (pi / 2) f0 / Q.
        const double centre = std::min(suri ? suriCentre : chirashiCentre, 0.4 * sampleRate_);
        const double q = suri ? suriQ : chirashiQ;
        const double norm = fastSqrt(sampleRate_ * q / (pi * centre));
        scrape.filter = protocodus::dsp::filters::Design(
            protocodus::dsp::filters::Shape::BandPass, centre, q, 0.0, sampleRate_);
        scrape.filter.b0 *= norm;
        scrape.filter.b2 = -scrape.filter.b0;
        scrape.force = (suri ? suriForce : chirashiForce) * s.instrument.pluckForce * touch * dspMath::Pow(v, 1.4);
        if (realism_.allEnabled())
            scrape.force *= suri ? suriShippingScale : chirashiShippingScale;
        scrape.rub.Prepare(sampleRate_);
        scrape.rub.Reset(0x2545F491u ^ static_cast<std::uint32_t>(string * 2654435761u + (suri ? 97u : 31u)));
        scrape.pluckAtEnd = suri ? 0.0f : velocity;
    }
}

// The scrapes' friction force this sample, each a velocity F / (2 Z) leaving
// its point both ways: straight to the ji, (L - x) / c away, and turned over
// by the ryukaku, (L + x) / c away (x from the ryukaku).
ACUKOTO_NOINLINE void AcukotoEngine::runScrapes() noexcept
{
    State& s = *state_;
    const double share = std::clamp(controls_.normalShare, 0.0, 1.0);
    const double planeGain[2] { fastSqrt(share), fastSqrt(1.0 - share) };
    for (State::Scrape& scrape : s.scrapes)
    {
        if (!scrape.active)
            continue;
        State::StringVoice& voice = s.strings[static_cast<std::size_t>(scrape.string)];
        State::StringRings& rings = s.stringRings[static_cast<std::size_t>(scrape.string)];
        const double t = static_cast<double>(scrape.samples) / scrape.length;
        const double doubled = 2.0 * t;
        const double travel = scrape.twoWay ? 1.0 - fastAbs(1.0 - doubled) : t;
        const double stroke = scrape.twoWay ? (doubled >= 1.0 ? doubled - 1.0 : doubled) : t;
        const double length = voice.length;
        const double x = std::clamp(scrape.from + (scrape.to - scrape.from) * travel, 0.0, 0.8 * length);
        const double env = dspMath::Sin(pi * stroke);
        const double y = scrape.filter.Process(s.random.ClippedGaussian());
        const double force = scrape.force * env * y;
        if (realism_.axialScrapeAndPhantom)
        {
            // Mechanism E: Tangential friction drag of the ivory tsume crossing
            // the 4-ply twisted silk strands under downward normal contact load
            // excites longitudinal waves in both the speaking stretch and (across
            // the ji V-notch) the back stretch, producing the ~1.1, 2.2, 4.4 kHz
            // suri-zume series (Example 3.27).
            const double strokeDuration = std::max(1.0 / sampleRate_,
                (scrape.twoWay ? 0.5 : 1.0) * scrape.length / sampleRate_);
            const double instantSpeed = (0.5 * pi * dspMath::Abs(scrape.to - scrape.from) / strokeDuration) * env;
            const float rubSignal = scrape.rub.Process(
                static_cast<float>(instantSpeed), silkTwistPitch, suriRubRidgeShare, suriRubTextureShare);
            const double normalToTransverse = scrape.twoWay
                ? (suriNormalLoadShare / suriForce)
                : (chirashiNormalLoadShare / chirashiForce);
            const double normalLoad = scrape.force * normalToTransverse;
            const double axialDrag = ivorySilkFriction
                * (0.30 * force + 0.70 * normalLoad * env * static_cast<double>(rubSignal));
            voice.axialScrapeSpeak += static_cast<float>(0.5 * axialDrag);
            voice.axialScrapeRest += static_cast<float>(0.5 * jiNotchAxialTransmit * axialDrag);
            voice.axialActive = true;
            voice.axialQuietSamples = 0;
        }
        const double baseWave = force / (2.0 * voice.impedance);
        for (int plane = 0; plane < 2; ++plane)
        {
            const auto uPlane = static_cast<std::size_t>(plane);
            const double wave = baseWave * planeGain[plane];
            const double period = rings.speakingCold.loopDelay[uPlane] / voice.loopRatio;
            for (const double sign : { 1.0, -1.0 })
            {
                const double delay = std::clamp(0.5 * period * (length + (sign > 0.0 ? -x : x)) / length,
                                                0.0, static_cast<double>(delayCapacity - 2));
                const int whole = static_cast<int>(delay);
                const double fraction = delay - whole;
                rings.speaking.pending[uPlane][static_cast<std::size_t>((voice.speaking.write + whole) & (delayCapacity - 1))]
                    += static_cast<float>(sign * wave * (1.0 - fraction));
                rings.speaking.pending[uPlane][static_cast<std::size_t>((voice.speaking.write + whole + 1) & (delayCapacity - 1))]
                    += static_cast<float>(sign * wave * fraction);
                voice.speaking.pendingAhead[uPlane] = std::max(voice.speaking.pendingAhead[uPlane], whole + 2);
            }
        }
        s.quietSamples = 0;
        if (++scrape.samples >= scrape.length)
        {
            scrape.active = false;
            if (scrape.pluckAtEnd > 0.0f)
                strokeString(scrape.string, scrape.pluckAtEnd, cornerStroke);
        }
    }
}

// A stroke that is no key's note (a glissando's): the string rings on as the
// hand moves past, and a key holding it keeps it.
void AcukotoEngine::strokeString(int string, float velocity, int style) noexcept
{
    State::StringVoice& voice = state_->strings[static_cast<std::size_t>(string)];
    const bool held = voice.keyDown;
    const int owner = voice.ownerNote, keys = voice.keys;
    if (voice.extensionKey >= 0 && !held)
        applyPitch(string);
    pluck(string, voice.ownerNote >= 0 && held ? voice.ownerNote : voice.midiNote, velocity, style);
    if (held)
    {
        voice.ownerNote = owner;
        voice.keys = keys;
    }
    else
    {
        voice.keyDown = false;
        voice.keys = 0;
        voice.sustained = state_->sustain;
        updateDamping(string);
    }
}

void AcukotoEngine::playNote(int index, int midiNote, float velocity, int pressed, int extensionKey, int style) noexcept
{
    State::StringVoice& voice = state_->strings[static_cast<std::size_t>(index)];
    // The ji is moved, or back in its place, before the pluck.
    if (voice.extensionKey != extensionKey)
        applyPitch(index, extensionKey);
    // The left hand presses before the right plucks: the press has settled.
    press(index, keyPress(pressed, voice.cents), 0.0);
    pluck(index, midiNote, velocity, style);
}

// How the right hand plays a note with the tsume (Pro Musica Nipponia, "Koto",
// https://www.promusica.or.jp/english/koto.html, technique 1): the thumb
// plucks from the near side toward the far one, the index and middle fingers
// from the far side toward the near. So in a chord the thumb takes the
// highest note and the fingers those below, closing on it. Two neighbouring
// strings played at one moment are one stroke of a finger across both
// (kakite, warite), and the finger reaches the nearer string once it has
// crossed to it (strokeSpeed). The thumb, its stroke over, comes to rest on
// the next string down: "When a string is played with the thumb, the string
// directly below that string is struck with the thumb pick and is dampened"
// (Naoko Kikuchi, "Koto", Atlas Ensemble's instrument guide), and it lifts as
// it moves to its next stroke. A string whose key is held, or that the pedal
// holds, the player leaves ringing, so the thumb rests elsewhere.
void AcukotoEngine::startNote(int index, int midiNote, float velocity, int pressed, int extensionKey, int style) noexcept
{
    State& s = *state_;
    // A new stroke takes over this string's tremolo, including a repeated
    // MIDI key. Keeping the old timer as well would start another right
    // hand on every retrigger, at the old velocity: three retriggers made
    // 61 strokes/s instead of the measured 17.2. Retire its one pending
    // stroke before scheduling the new hand, even if this note is not a
    // tremolo. An older deferred note at a different pitch is displaced
    // too: otherwise it can reclaim this string after the new note is
    // already released. Same-pitch overlaps keep their counted strokes;
    // other strings keep their hands and delayed notes.
    for (int k = 0; k < s.scheduledCount;)
    {
        const State::Scheduled& event = s.scheduled[static_cast<std::size_t>(k)];
        if (event.string == index && (event.kind == State::Later::Tremolo
            || (event.kind == State::Later::Note && event.midiNote != midiNote)))
            s.scheduled[static_cast<std::size_t>(k)] = s.scheduled[static_cast<std::size_t>(--s.scheduledCount)];
        else
            ++k;
    }
    if (s.momentClock != s.clock)
    {
        s.momentClock = s.clock;
        s.momentDelay.fill(-1);
        // A new stroke: the thumb leaves the string it rested on, and does
        // not land where an earlier stroke was heading.
        for (int string = 0; string < stringCount_; ++string)
        {
            State::StringVoice& voice = s.strings[static_cast<std::size_t>(string)];
            if (voice.thumbRest > 0)
            {
                voice.thumbRest = 0;
                voice.dampingDirty = true;
            }
        }
        for (int k = 0; k < s.scheduledCount;)
        {
            if (s.scheduled[static_cast<std::size_t>(k)].kind == State::Later::ThumbLands)
                s.scheduled[static_cast<std::size_t>(k)] = s.scheduled[static_cast<std::size_t>(--s.scheduledCount)];
            else
                ++k;
        }
    }
    const auto schedule = [&s] (const State::Scheduled& event)
    {
        if (s.scheduledCount < maxScheduled)
            s.scheduled[static_cast<std::size_t>(s.scheduledCount++)] = event;
    };
    // Pizzicato's finger and the thumb's back stroke, which lifts the string
    // (Pro Musica Nipponia, technique 3), leave the thumb's rest out, and so
    // does a stroke on the rest of the string.
    const bool tsume = controls_.technique == Technique::Plectrum
                    && (style & (fingerStroke | backStroke | leftStroke)) == 0;
    if ((style & tremoloStroke) != 0)
        style |= cornerStroke;
    const auto crossing = [&] (float v)
    {
        return std::max(1, nearestInt(s.instrument.body.stringSpacing / strokeSpeed(v) * sampleRate_));
    };
    int delay = 0;
    bool thumb = tsume && s.momentDelay[static_cast<std::size_t>(index)] < 0;
    if (tsume)
    {
        for (int string = index + 1; string < stringCount_; ++string)
            thumb = thumb && s.momentDelay[static_cast<std::size_t>(string)] < 0;
        const auto cancelThumb = [&] (int below)
        {
            for (int k = 0; k < s.scheduledCount;)
            {
                const State::Scheduled& event = s.scheduled[static_cast<std::size_t>(k)];
                if (event.kind == State::Later::ThumbLands && event.string <= below)
                    s.scheduled[static_cast<std::size_t>(k)] = s.scheduled[static_cast<std::size_t>(--s.scheduledCount)];
                else
                    ++k;
            }
        };
        // This note is the chord's highest so far: the thumb's, not theirs.
        cancelThumb(index - 1);
        if (index > 0 && s.momentDelay[static_cast<std::size_t>(index - 1)] >= 0)
        {
            delay = s.momentDelay[static_cast<std::size_t>(index - 1)] + crossing(velocity);
            thumb = false;
        }
    }
    s.momentDelay[static_cast<std::size_t>(index)] = delay;
    if (delay == 0)
        playNote(index, midiNote, velocity, pressed, extensionKey, style);
    else
        schedule({ State::Later::Note, delay, index, midiNote, velocity, pressed, extensionKey, false, style });
    if (thumb)
        schedule({ State::Later::ThumbLands, delay + crossing(velocity), index, midiNote, velocity, 0, -1, false,
                   0 });
    // A tremolo: the tsume's corner strokes the string back and forth while
    // the key is held, every tremoloInterval.
    if ((style & tremoloStroke) != 0)
    {
        s.strokeDelay = 0.0;
        schedule({ State::Later::Tremolo, delay + strokeInterval(tremoloInterval), index,
                   midiNote, velocity, 0, -1, false, (style & ~tremoloStroke) | cornerStroke | backStroke });
    }
}

// The samples from one timed stroke of the right hand to the next, around
// nominal seconds (see strokeTimerSpread).
int AcukotoEngine::strokeInterval(double nominal) noexcept
{
    State& s = *state_;
    const double motor = strokeMotorSpread * sampleRate_ * s.random.ClippedGaussian();
    const double samples = (nominal + strokeTimerSpread * s.random.ClippedGaussian()) * sampleRate_ + motor - s.strokeDelay;
    s.strokeDelay = motor;
    return std::max(1, nearestInt(samples));
}

// The left hand's gestures, a control period at a time: tsuki-iro's push
// returns once it has arrived, and yuri sways between its peak and trough
// until its key is let go.
ACUKOTO_NOINLINE void AcukotoEngine::runSways() noexcept
{
    State& s = *state_;
    if (!s.tsukiIro.active && !s.yuri.active)
        return;
    const auto periods = [this] (double seconds)
    {
        return std::max(1, nearestInt(seconds * sampleRate_ / controlPeriod));
    };
    State::Sway& tsuki = s.tsukiIro;
    if (tsuki.active && --tsuki.periods <= 0)
    {
        if (tsuki.up)
        {
            tsuki.up = false;
            tsuki.periods = periods(tsukiIroDown);
            setPressGlide(tsuki.string, tsuki.base, tsukiIroDown);
        }
        else
        {
            tsuki.active = false;
        }
    }
    State::Sway& yuri = s.yuri;
    if (yuri.active && --yuri.periods <= 0)
    {
        yuri.up = !yuri.up;
        yuri.periods = periods(yuriHalf);
        setPressGlide(yuri.string, yuri.base + (yuri.up ? yuriPeak : yuriTrough), yuriHalf);
    }
}

ACUKOTO_NOINLINE void AcukotoEngine::runScheduled() noexcept
{
    State& s = *state_;
    for (int k = 0; k < s.scheduledCount;)
    {
        State::Scheduled& due = s.scheduled[static_cast<std::size_t>(k)];
        if (--due.samples > 0)
        {
            ++k;
            continue;
        }
        const State::Scheduled event = due;
        due = s.scheduled[static_cast<std::size_t>(--s.scheduledCount)];
        if (event.kind == State::Later::Note)
        {
            playNote(event.string, event.midiNote, event.velocity, event.pressed, event.extensionKey, event.style);
            if (event.keyUp)
                // The host's key-up already reached every other owner of
                // this MIDI note. Only this deferred string still owes it:
                // broadcasting it again releases oshi-awase's companion
                // twice when overlapping strokes share the same key.
                releaseStringKey(event.string);
            continue;
        }
        if (event.kind == State::Later::Sweep)
        {
            strokeString(event.string, event.velocity, event.style);
            continue;
        }
        State::StringVoice& voice = s.strings[static_cast<std::size_t>(event.string)];
        if (event.kind == State::Later::Tremolo)
        {
            if (!voice.keyDown || voice.ownerNote != event.midiNote)
                continue;
            const int keys = voice.keys;
            pluck(event.string, event.midiNote, event.velocity, event.style);
            voice.keys = keys;
            State::Scheduled next = event;
            // One more: this pass counts it down once already.
            next.samples = strokeInterval(tremoloInterval) + 1;
            next.style ^= backStroke;
            if (s.scheduledCount < maxScheduled)
                s.scheduled[static_cast<std::size_t>(s.scheduledCount++)] = next;
            continue;
        }
        if (event.string > 0)
        {
            State::StringVoice& below = s.strings[static_cast<std::size_t>(event.string - 1)];
            if (!below.keyDown && !below.sustained && !s.sustain)
            {
                below.thumbRest = static_cast<int>(thumbRestLongest * sampleRate_);
                below.dampingDirty = true;
            }
        }
    }
}

// A hand arrives at the body at the speed the key's velocity sets and meets it
// at once (process runs the contact). A strike while another is still in
// contact replaces it: the contacts last milliseconds.
void AcukotoEngine::strike(int key, float velocity) noexcept
{
    State& s = *state_;
    if (s.idle)
    {
        s.idle = false;
        s.controlCountdown = 0;
    }
    s.quietSamples = 0;
    const double v = std::clamp(static_cast<double>(velocity), 0.0, 1.0);
    State::Strike& hit = s.strike;
    hit.key = std::clamp(key, 0, strikeKeyCount - 1);
    const auto& activeStrikes = realism_.allEnabled() ? strikeKeys : baselineStrikeKeys;
    const double speed = activeStrikes[static_cast<std::size_t>(hit.key)].touch * handSlowest
                         * dspMath::Pow(handFastest / handSlowest, v);
    hit.active = true;
    hit.samples = 0;
    hit.depth = 0.0;
    hit.handVelocity = speed;
    hit.surfaceVelocity = 0.0;
    hit.damping = 1.5 * (1.0 - handRestitution) / speed;
}

void AcukotoEngine::pluckString(int string, float velocity) noexcept
{
    if (string < 0 || string >= stringCount_ || !(velocity > 0.0f))
        return;
    if (state_->strings[static_cast<std::size_t>(string)].extensionKey >= 0)
        applyPitch(string);
    pluck(string, state_->strings[static_cast<std::size_t>(string)].midiNote, velocity, 0);
}

void AcukotoEngine::setPressGlide(int string, double semitones, double seconds) noexcept
{
    if (string < 0 || string >= stringCount_)
        return;
    State& s = *state_;
    State::StringVoice& voice = s.strings[static_cast<std::size_t>(string)];
    const double amount = fastFinite(semitones) ? std::clamp(semitones, 0.0, 3.0) : 0.0;
    voice.pressTarget = dspMath::Pow(2.0, amount / 12.0);
    voice.raised = amount > 0.0 || s.notePress[static_cast<std::size_t>(string)] > 0.0;
    voice.dampingDirty = true;
    const double time = fastFinite(seconds) ? std::clamp(seconds, 0.0, 60.0) : 0.0;
    voice.pressFrom = voice.pressRatio;
    voice.pressElapsed = 0;
    voice.pressPeriods = nearestInt(time * sampleRate_ / controlPeriod);
    if (voice.pressPeriods <= 0)
        voice.pressRatio = voice.pressTarget;
}

void AcukotoEngine::press(int string, double semitones, double seconds) noexcept
{
    if (string < 0 || string >= stringCount_)
        return;
    State& s = *state_;
    const double amount = fastFinite(semitones) ? std::clamp(semitones, 0.0, 3.0) : 0.0;
    s.notePress[static_cast<std::size_t>(string)] = amount;
    if (s.tsukiIro.string == string)
        s.tsukiIro.active = false;
    if (s.yuri.string == string)
        s.yuri.active = false;
    setPressGlide(string, amount, seconds);
}

void AcukotoEngine::pluck(int index, int midiNote, float velocity, int style) noexcept
{
    State& s = *state_;
    if (s.idle)
    {
        s.idle = false;
        s.controlCountdown = 0;
    }
    s.quietSamples = 0;
    State::StringVoice& voice = s.strings[static_cast<std::size_t>(index)];
    State::StringRings& rings = s.stringRings[static_cast<std::size_t>(index)];
    // The left hand follows the right to the string it plucks and presses it
    // by handPress before the pluck; the string it leaves lets go at once.
    if (s.handString != index)
    {
        const int previous = s.handString;
        s.handString = index;
        if (previous >= 0)
            updateDamping(previous);
        voice.dampingDirty = true;
    }
    voice.handRatio = s.handTarget;
    const InstrumentSpec& instrument = s.instrument;
    const PlayingControls& controls = controls_;
    const double v = std::clamp(static_cast<double>(velocity), 0.0, 1.0);

    // A finger meeting a sounding string stops it before it lets go: a
    // harpist's finger holds the string 56 to 431 ms (Chadefaux et al., JASA
    // 131 (2012) 844, Table II), several times the 10 ms in which a finger's
    // contact silences a plucked string (Laurson et al., CMJ 25(3) 2001). The
    // finger's 10 ms are slow against the body's periods, so the body takes
    // the force the stopped wave leaves as the held force below: preloaded,
    // without the click of a step. The tsume's contact is below.
    BarVector preload {};
    const BarVector port = voice.normalPort();
    const bool sounding = voice.keyDown || voice.sustained || voice.energy > silentEnergy;
    // Pizzicato plucks with a bare finger whatever the instrument's technique.
    const Technique technique = (style & fingerStroke) != 0 ? Technique::Finger : controls.technique;
    const bool tsume = technique == Technique::Plectrum;
    const bool speaking = (style & leftStroke) == 0;
    if (sounding && !tsume && speaking)
    {
        const double normalForce = 2.0 * voice.impedance * voice.speaking.last[0];
        for (std::size_t c = 0; c < barCoordinates; ++c)
            preload[c] -= normalForce * port[c];
        preload[voice.tipCoordinate()] -= 2.0 * voice.impedance * voice.speaking.last[1];
        voice.speaking.silence(rings.speaking);
        voice.clearSquares(rings.squares);
        if (realism_.axialScrapeAndPhantom)
        {
            rings.axialDisp.fill(0.0f);
            voice.axialValidAge = 0;
            voice.axialDispPeak = 0.0f;
            voice.axialReadState = 0.0f;
            voice.axialStretchActive = false;
        }
    }

    // The tsume plucks just beside the ryukaku, the far end from the ji, the
    // hand at one place whatever the string (pluckDistance): a short string
    // is plucked at a larger share of its length, so its attack falls off
    // faster with partial number. The place is taken here from the ji. A
    // koto guide has the strings plucked 3-5 cm from the right end ("How to
    // play the KOTO", www.asahi-net.or.jp/~NP5Y-HRUC/kt-play1.html), so each
    // pluck lands within the same centimetre or two of the ryukaku on every
    // string: an estimated 8 mm standard deviation, those 2 cm a little over
    // two. The eight professional recordings bear it out: the partial nearest
    // the first notch a 5 cm pluck leaves on the strings from B-flat 4 up sits
    // a median -0.6 to +0.1 dB from its two neighbours in their 185 notes
    // there, register by register, and in the model as 0.7.0 plucked, 5 cm
    // away, -6 to 0 with this spread and -10 to -14 with a harpist's
    // (Chadefaux et al., JASA 131 (2012) 844, Fig. 7: a share of the string,
    // 2.5 mm on A5 but 28 mm on D3, where the whole pluck is 5 cm from the
    // ryukaku).
    // A hand plucking the string it has just plucked has not moved: a koto
    // player's repeated notes keep their place, force and slip far more
    // closely than the notes of a phrase do. Each deviation below is drawn
    // afresh when the hand has plucked another string since, and otherwise
    // carries on from the last pluck, correlated by exp(-dt / repeatMemory),
    // keeping its spread over a phrase. A hand's successive movements drift rather
    // than scatter independently (Gilden, Thornton and Mallon, Science 267
    // (1995) 1837), and listeners hear such correlated deviations as more
    // natural than independent ones (Hennig et al., PLoS ONE 6 (2011)
    // e26457).
    State::PluckMemory& memory = s.pluckMemory[static_cast<std::size_t>(index)];
    const double held = s.lastPlucked == index
        ? dspMath::Exp(-static_cast<double>(s.clock - memory.at) / (repeatMemory * sampleRate_)) : 0.0;
    s.lastPlucked = index;
    const double fresh = fastSqrt(1.0 - held * held);
    memory.at = s.clock;
    const auto deviation = [&] (int k)
    {
        double& d = memory.deviation[static_cast<std::size_t>(k)];
        d = held * d + fresh * s.random.ClippedGaussian();
        return d;
    };
    constexpr double distanceSpread = 0.008;
    const double place = (style & nearStroke) != 0 ? nearDistance
                       : (style & offStroke) != 0 ? offDistance : controls.pluckDistance;
    // A moved ji's key, which no koto has, is plucked at the share of its
    // string's own length: at 4.5 cm from the ryukaku, the strings above C6
    // would be plucked at their middle and lose every even partial, the
    // tone breaking above A5.
    const double measuredOn = voice.extensionKey >= 0 ? rings.pitch.length : voice.length;
    const double distance = std::clamp((place + distanceSpread * deviation(0)) / measuredOn, 0.01, 0.5);
    const double position = 1.0 - distance;
    // The tsume meets a ringing string where it plucks and holds the stretch
    // between there and the ryukaku still before it slips off; the rest of
    // the string rings on (the owner's choice over a stop of 70% of the whole
    // wave, Docs/decisions.md, 2026-11-01). In each loop that stretch is what
    // arrives at the ji from P (1 - d) / 2 to P (1 + d) / 2 samples from now,
    // P the round trip and d the pluck's share of the string: in the pending
    // first trip, or in the line once the loop's filters' lag is allowed for.
    if (sounding && tsume && speaking)
    {
        double before = 0.0, after = 0.0;
        for (int plane = 0; plane < 2; ++plane)
        {
            const auto uPlane = static_cast<std::size_t>(plane);
            const double period = voice.speaking.whole[uPlane] + rings.speakingCold.fraction[uPlane]
                                + voice.speaking.muteDelay
                                + (rings.speakingCold.loopDelay[uPlane] - rings.speakingCold.restLineDelay[uPlane]);
            const double lag = period - voice.speaking.whole[uPlane];
            const double from = 0.5 * period * (1.0 - distance), to = 0.5 * period * (1.0 + distance);
            for (int k = 0; k < ceilInt(period); ++k)
            {
                const double cover = std::clamp(std::min(to, k + 1.0) - std::max(from, static_cast<double>(k)), 0.0, 1.0);
                float& arriving = rings.speaking.pending[uPlane][static_cast<std::size_t>((voice.speaking.write + k) & (delayCapacity - 1))];
                const int j = nearestInt(k - lag);
                float* inLine = j >= 0 && j < voice.speaking.whole[uPlane]
                    ? &rings.speaking.line[static_cast<std::size_t>((voice.speaking.write - voice.speaking.whole[uPlane] + j) & (delayCapacity - 1))][uPlane]
                    : nullptr;
                for (float* sample : { &arriving, inLine })
                {
                    if (sample == nullptr)
                        continue;
                    before += static_cast<double>(*sample) * *sample;
                    *sample = static_cast<float>(*sample * (1.0 - cover));
                    after += static_cast<double>(*sample) * *sample;
                }
            }
        }
        // The running energy keeps what the contact left.
        const float keptEnergy = before > 0.0 ? static_cast<float>(after / before) : 1.0f;
        voice.scaleSquares(rings.squares, keptEnergy);
        if (realism_.axialScrapeAndPhantom && voice.axialStretchActive)
        {
            const float keptAmp = fastSqrt(static_cast<double>(keptEnergy));
            const int span = std::min(voice.axialValidAge, axialDispCapacity);
            for (int k = 1; k <= span; ++k)
                rings.axialDisp[static_cast<std::size_t>((voice.axialDispWrite - k) & (axialDispCapacity - 1))] *= keptAmp;
            voice.axialDispPeak *= keptAmp;
            voice.axialReadState *= keptAmp;
        }
    }
    // The player evens the scale by what is heard (StringSpec::touch), and
    // the keys between and above the strings' own notes too
    // (InstrumentSpec::keyTouch).
    const StringSpec& string = instrument.strings[static_cast<std::size_t>(index)];
    const double touch = string.touch * instrument.keyTouch[static_cast<std::size_t>(std::clamp(midiNote, 0, 127))];
    // Each pluck differs as a harpist's do too (Chadefaux et al. 2012). How
    // hard: one player's string displacement at release spreads by about 14%
    // (Fig. 8, 95% intervals of about 15% over five to seven plucks). Which
    // way: the angle the string leaves at, measured from the strings' plane
    // (here the top's), by about 4 degrees (Table VI, median 95% interval 5
    // degrees over five plucks), around the angle the normal share sets: the
    // share is the angle's sine squared.
    const double forceDeviation = deviation(1);
    const double force = instrument.pluckForce * touch * dspMath::Pow(v, 1.4) * dspMath::Exp(0.14 * forceDeviation);
    const double angle = dspMath::Asin(fastSqrt(std::clamp(controls.normalShare, 0.0, 1.0)))
                       + 4.0 * pi / 180.0 * deviation(2);
    const double sinAngle = dspMath::Sin(angle);
    const double normalShare = std::clamp(sinAngle * sinAngle, 0.01, 0.9);

    // Contact width and release time of the technique: a fingertip or the
    // tsume's edge. A harpist's finger touches at most 2 cm of string, which
    // Chadefaux et al. find too little to filter the string and so take the
    // pluck as a point (JASA 131 (2012) 844, Sec. IV.A.5, Table V). A
    // harpist's string slips 0.04 mm along the harder fingertip edge before
    // it leaves at about 1.5 m/s (Chadefaux, Le Carrou and Fabre, JASA 133
    // (2013) 2444), 0.053 ms accelerating evenly, the release the lyre this
    // engine comes from took by ear (Aculyre's Docs/decisions.md,
    // 2026-10-28).
    double contact = 0.0, release = 0.0;
    switch (technique)
    {
        // A bare finger on a koto string is the pad, not a harpist's
        // fingertip edge: the string slips 0.2 mm over it (0.27 ms, the pad's
        // figure in Chadefaux, Le Carrou and Fabre 2013) across an estimated
        // 8 mm of flesh.
        case Technique::Finger: contact = 0.008; release = 0.27e-3; break;
        // The tsume's rounded ivory edge: an estimated 2 mm. Its release is
        // fitted with the pluck's distance from the ryukaku (AcukotoPresets.h)
        // to the first 60 ms of 724 isolated notes in eight professional koto
        // recordings (Docs/validation/attack-comparison-2026-10-30.md): 0.03
        // ms, as off a hard edge.
        // It was 0.10 until 0.8.0, when the walls' highs, radiated too
        // strongly, had stood in for a quicker release.
        case Technique::Plectrum: contact = 0.002; release = 0.03e-3; break;
    }
    // A harder stroke slips off faster, so it leaves brighter. Harpists'
    // release velocity rises with the string's displacement, about as D^1.2
    // from 0.5 mm at 0.2 m/s to 7 mm at 5 m/s around an average of 4 mm at
    // 2 m/s (Chadefaux et al., JASA 131 (2012) 844, Sec. III.B.1), and the
    // displacement follows the force, v^1.4 here: the release time goes as
    // v^-1.68 about v = 0.5, within the 0.2-5 m/s the harpists reached.
    // Chosen by ear over a gentler authored law (Docs/decisions.md,
    // 2026-10-28). The slip's speed also scatters more than the displacement
    // does: one harpist's release velocity by about 25%, the displacement by
    // 14% (Fig. 8). By the same D^1.2, a pluck that strays harder slips off
    // faster, so 1.2 times the force's 14% of that 25% follows the force's
    // own draw and the release time takes the rest on its own,
    // sqrt(25^2 - 16.8^2) = 18.5%. Until 0.25.6 it drew the 20% left over
    // from the displacement's 14% alone and nothing from the force, so a
    // pluck that strayed harder was no brighter for it and the releases
    // scattered by 20% where the harpist's do by 25%.
    // The touch is force too: a key the player plucks harder to even it
    // (StringSpec::touch, keyTouch) leaves at a larger displacement, and by
    // the same D^1.2 slips off faster. Until 0.25.11 the release followed
    // the velocity alone, so a key with a touch of 2 was plucked twice as
    // hard and let go as slowly as its neighbour. At velocity 0.3, where the
    // release's corner is near 2.2 kHz, the moved-ji keys above F6, which
    // take the largest touches, lost their fundamentals to it: the keys from
    // D3 to C8 stood 7.6 and 8.4 dB apart in the two tunings against 2.7
    // and 2.8 at 0.7, and with the release held at its 0.7 value they stood
    // 2.7 apart at 0.3 as well. Now 3.4 and 3.4
    // (Docs/validation/consolidation-audit-2026-11-09.md).
    // A back stroke (sukui-zume) meets the string with the tsume's edge as a
    // stroke does, only moving the other way. Until 0.20.0 it took a rounder
    // back, an estimated 4 mm slipping off over twice the time: a tremolo's
    // back strokes' attacks then sat 25% under its front strokes' in
    // centroid, where the nine recorded tremolos measured
    // (Docs/validation/repeated-notes-2026-11-07.md) alternate by a median
    // 3%, in either direction, no more than chance gives. The corner
    // (estimated) is sharper.
    if (tsume && (style & cornerStroke) != 0 && (style & backStroke) == 0)
        contact = cornerContact;
    const double slipDraw = deviation(3);
    if (realism_.physicalPluckRelease)
    {
        if (tsume)
        {
            // Mechanism D (tsume): Physical tension/impedance-governed bevel slip
            // time constant via PickRelease::SlipPole. Outgoing kink speed F/(2Z)
            // scales with string tension & impedance, while effective bevel arc
            // follows Chadefaux's D^1.2 law (tsumeForceSlipExponent = -0.20).
            const bool isRest = (style & leftStroke) != 0;
            const double seg = isRest ? voice.leftLength : measuredOn;
            const double pt = isRest ? std::min(leftDistance, 0.5 * seg) : position * seg;
            const double cOpen = 2.0 * voice.length * voice.frequency;
            const double totalDisp = force * pt * (seg - pt) / (voice.tension * seg);
            const double baseRadius = ((style & cornerStroke) != 0 && (style & backStroke) == 0)
                ? tsumeCornerEdgeRadius : tsumeEdgeRadius;
            const double forceRatio = std::clamp(force / std::max(0.1, instrument.pluckForce), 0.02, 20.0);
            const double scatter = dspMath::Exp(-0.20 * 0.14 * forceDeviation + 0.185 * slipDraw);
            const double effRadius = baseRadius * dspMath::Pow(forceRatio, tsumeForceSlipExponent) * scatter;
            const double slipPole = protocodus::dsp::pickups::PickRelease::SlipPole(
                sampleRate_, static_cast<float>(cOpen), static_cast<float>(totalDisp),
                static_cast<float>(seg - pt), static_cast<float>(seg), static_cast<float>(effRadius));
            const double rawRelease = (slipPole > 0.0 && slipPole < 0.999999)
                ? (-1.0 / (sampleRate_ * dspMath::Log(slipPole))) : (0.4 * release);
            release = std::clamp(rawRelease, 0.4 * release, 10.0 * release);
        }
        else
        {
            // Mechanism D (bare-finger pizzicato): Point-contact musical finger-pad
            // slip (0.8 mm softest -> 0.2 mm hardest, Chadefaux et al. 2013 Table V
            // [reported]; Aculyre sibling law).
            contact = 0.0;
            const double baseFingerTau = fingerBaseSlipTime * (fingerHardestSlipMm / 0.04) / linearToExpBandwidth;
            const double softRamp = v < 0.5 ? std::min(1.0, (0.5 - v) / 0.19) : 0.0;
            const double softTouch = softRamp > 0.0
                ? dspMath::Pow(std::min(dspMath::Pow(std::max(touch, 0.05), -1.2), 3.2), softRamp) : 1.0;
            release = baseFingerTau
                    * std::clamp(dspMath::Pow(v / 0.5, -1.4 * 1.2), 0.4, 10.0)
                    * dspMath::Pow(fingerSoftestSlipMm / fingerHardestSlipMm, 1.0 - v)
                    * softTouch
                    * dspMath::Exp(-1.2 * 0.14 * forceDeviation + 0.185 * slipDraw);
        }
    }
    else
    {
        release *= std::clamp(dspMath::Pow(v / 0.5, -1.4 * 1.2) * dspMath::Pow(touch, -1.2), 0.4, 10.0)
                 * dspMath::Exp(-1.2 * 0.14 * forceDeviation + 0.185 * slipDraw);
    }
    {
        const double pRef = std::clamp(1.0 - controls.pluckDistance / measuredOn, 0.5, 0.98);
        const double refCompliance = std::max(1.0e-4, pRef * (1.0 - pRef));
        const double pluckCompliance = std::max(1.0e-4, position * (1.0 - position));
        release *= std::clamp(dspMath::Pow(pluckCompliance / refCompliance, 0.22), 0.72, 1.35);
    }
    voice.pluckedLeft = !speaking;
    voice.leftQuietSamples = 0;
    s.lastPluck = { position, force, normalShare, release };

    // A finger resting on the ji while the note sounds (mutedStroke) is a
    // dashpot R a small distance e from the end: on partial n, at
    // omega = n pi c / L, it takes R (omega e / c)^2 / (mu L) per second,
    // K omega_d^2 per round trip with omega_d in radians per sample and
    // K = 2 R e^2 fs^2 / (c^3 mu). A one-pole low-pass of coefficient a loses
    // a / (2 (1 - a)^2) omega_d^2 at low frequencies, so a is that root; the
    // line gives up the one-pole's delay at the fundamental, so the pitch
    // stays.
    voice.muted = (style & mutedStroke) != 0;
    voice.staccato = (style & staccatoStroke) != 0;
    {
        const double c = 2.0 * voice.length * voice.frequency;
        const double k = 2.0 * fingerDamping * muteOffset * muteOffset * sampleRate_ * sampleRate_
                       / (c * c * c * voice.linearMass);
        const double a = voice.muted ? ((4.0 * k + 1.0) - fastSqrt(8.0 * k + 1.0)) / (4.0 * k) : 0.0;
        const double w = 2.0 * pi * voice.frequency / sampleRate_;
        double sinW = 0.0, cosW = 0.0;
        if (voice.muted)
            dspMath::SinCos(w, sinW, cosW);
        const double delay = voice.muted ? dspMath::Atan2(a * sinW, 1.0 - a * cosW) / w : 0.0;
        if (!voice.muted)
            voice.speaking.muteState = Double2::Splat(0.0);
        voice.speaking.muteCoefficient = a;
        voice.speaking.muteDelay = delay;
    }

    // A key struck again while it is still down (two overlapping notes of
    // one pitch, as a sequencer can send) counts twice, so its first key-up
    // does not let the string go under the second.
    voice.keys = voice.keyDown && voice.ownerNote == midiNote ? voice.keys + 1 : 1;
    voice.keyDown = !state_->damp;
    if (state_->damp)
        voice.keys = 0;
    voice.sustained = false;
    voice.plucked = true;
    voice.ownerNote = midiNote;
    updateDamping(index);

    // The loop's period as the string is released: the tension glide its
    // stretch sets at once (what a re-pluck kept, plus the released
    // triangle's mean squared wave velocity, (c/2)^2 A^2 (1/x + 1/(L - x)) / L
    // in each plane; the flexible-triangle energy is retained as a negligible
    // approximation at koto stiffnesses B <= 5e-4) and the bend. The wave is
    // laid over that period, so its first round trip meets its own return.
    double releasedEnergy = History::EnergySum(rings.squares.data(), voice.squaresIndex, voice.roundTrip);
    releasedEnergy /= voice.roundTrip;
    const double length = voice.length;
    const double frequency = voice.frequency;
    for (int plane = 0; plane < 2 && (style & leftStroke) == 0; ++plane)
    {
        const double pluckPoint = position * length;
        const double amplitude = force * pluckPoint * (length - pluckPoint) / (voice.tension * length)
                               * fastSqrt(plane == 0 ? normalShare : 1.0 - normalShare);
        releasedEnergy += length * length * frequency * frequency * amplitude * amplitude
                        * (1.0 / pluckPoint + 1.0 / (length - pluckPoint)) / length;
    }
    // A press already in place changes the first journey as well as every
    // return. Omitting it here injected an open-pitch period into a pressed
    // loop: at a whole tone the first wave overran its return by 12.2%.
    // Set the string's delay lines and running-energy period to that ratio at
    // once too, so a pluck while the engine is already active does not run at
    // its old delay until the next control tick or lay its wave's squares
    // over the unpressed period.
    const double releasedRatio = (tensionModulation_ ? 1.0 + voice.glidePerEnergy * releasedEnergy : 1.0)
                               * s.bend * voice.pressRatio * voice.handRatio;
    State::setLoopsRatio(voice, rings, releasedRatio, true);
    const int releasedRoundTrip = std::clamp(
        nearestInt(sampleRate_ / (voice.frequency * releasedRatio)), 1, voice.longestRoundTrip);
    while (voice.roundTrip < releasedRoundTrip)
    {
        ++voice.roundTrip;
        rings.squares[static_cast<std::size_t>((voice.squaresIndex - voice.roundTrip) & (delayCapacity - 1))] = 0.0f;
    }
    voice.roundTrip = releasedRoundTrip;

    // Left of the ji the stroke plucks the rest of the string, from the ji
    // to the unkaku, and the speaking length rings on.
    const bool rest = (style & leftStroke) != 0;
    const LoopCold& targetCold = rest ? rings.restCold : rings.speakingCold;
    const bool allowAxialPhantom = !rest && realism_.axialScrapeAndPhantom
        && voice.axialSpeakingWaves && (targetCold.loopDelay[0] / releasedRatio >= 8.0);
    int axialSeedCount = 0;
    if (allowAxialPhantom)
    {
        if (!voice.axialStretchActive)
        {
            rings.axialDisp.fill(0.0f);
            voice.axialDispWrite = 0;
            voice.axialValidAge = 0;
            voice.axialDispPeak = 0.0f;
            voice.axialReadState = 0.0f;
        }
        voice.axialRereference = true;
        voice.axialActive = true;
        voice.axialStretchActive = true;
        voice.axialQuietSamples = 0;
    }
    const auto seedAxialPlane = [&] (int planeIndex, const double* planeWave, int planeCount, double planeMean) noexcept
    {
        if (!allowAxialPhantom || planeCount <= 0)
            return;
        const int capped = std::min(planeCount, axialDispCapacity - 8);
        // Project speaking outgoing half-wave velocity (0.5 * c * dy/dx) at
        // nominal 30/70 normalShare and integrate (with d'Alembert factor 2.0)
        // over sample time into full SI transverse string displacement (m).
        const double planeWeight = 2.0 * (planeIndex == 0 ? 0.5477225575051661 : 0.8366600265340756) / sampleRate_;
        double running = 0.0;
        double runningMean = 0.0;
        for (int k = 0; k < capped; ++k)
        {
            running += (planeWave[static_cast<std::size_t>(k)] - planeMean) * planeWeight;
            s.pluckScratch[static_cast<std::size_t>(k)] = running;
            runningMean += running;
        }
        runningMean /= static_cast<double>(capped);
        for (int k = 0; k < capped; ++k)
        {
            const auto slot = static_cast<std::size_t>((voice.axialDispWrite - capped + k) & (axialDispCapacity - 1));
            const float d = static_cast<float>(s.pluckScratch[static_cast<std::size_t>(k)] - runningMean);
            rings.axialDisp[slot] += d;
            voice.axialDispPeak = std::max(voice.axialDispPeak, dspMath::Abs(rings.axialDisp[slot]));
        }
        axialSeedCount = std::max(axialSeedCount, capped);
    };
    LoopPair& targetPair = rest ? voice.rest : voice.speaking;
    LoopRings& targetRings = rest ? rings.rest : rings.speaking;
    for (int plane = 0; plane < 2; ++plane)
    {
        const auto uPlane = static_cast<std::size_t>(plane);
        const double waveSpeed = 2.0 * length * frequency;
        const double segment = rest ? voice.leftLength : length;
        const double pluckPoint = rest ? std::min(leftDistance, 0.5 * segment) : position * length;
        const double strokeSign = ((style & backStroke) != 0 ? -1.0 : 1.0);
        // The displacement the held force sets, A = F x (L - x) / (T L), the
        // other way for the tsume's back.
        const double amplitude = force * pluckPoint * (segment - pluckPoint) / (voice.tension * segment)
                               * fastSqrt(plane == 0 ? normalShare : 1.0 - normalShare)
                               * strokeSign;
        const bool isHarmonic = (style & harmonicStroke) != 0 && !rest;
        const double stretchB = rest ? voice.leftInharmonicity : voice.inharmonicity;
        const double period = std::min(targetCold.loopDelay[uPlane] / releasedRatio, static_cast<double>(delayCapacity - 8));
        std::array<double, delayCapacity>& wave = s.pluckWave;

        if (realism_.physicalPluckRelease && !tsume)
        {
            // Mechanism D (bare-finger pizzicato): Exact continuous-time one-pole
            // slip wave, analytical O(N) stiff-string point-pluck bending
            // compliance, fingertip pulp compression, and single-pass causal
            // bridge unloading (ContinuousPluckRelease.h).
            const double pulpCompression = 1.06 - 0.20 * v * v;
            const double planeRelease = release * (plane == 0 ? pulpCompression : 1.16);
            const double tau = planeRelease * sampleRate_;
            const double posShare = std::clamp(pluckPoint / segment, 0.01, 0.99);
            const double high = 0.5 * waveSpeed * amplitude / pluckPoint;
            const double low = -0.5 * waveSpeed * amplitude / (segment - pluckPoint);

            int count = protocodus::dsp::pickups::ReleasedPluck(wave, period, posShare, high, low, tau);
            double stiffOffset = protocodus::dsp::pickups::ApplyPointPluckBending(
                wave, period, posShare, high, low, tau, stretchB);
            double heldBridgeVelocity = high;

            if (isHarmonic)
            {
                std::array<double, delayCapacity>& mirror = s.pluckScratch;
                const int mirrorCount = protocodus::dsp::pickups::ReleasedPluck(
                    mirror, period, 1.0 - posShare, low, high, tau);
                const double mirrorOffset = protocodus::dsp::pickups::ApplyPointPluckBending(
                    mirror, period, 1.0 - posShare, low, high, tau, stretchB);
                count = std::min(count, mirrorCount);
                for (int k = 0; k < count; ++k)
                    wave[static_cast<std::size_t>(k)] = 0.5 * (wave[static_cast<std::size_t>(k)]
                                                             + mirror[static_cast<std::size_t>(k)]);
                stiffOffset = 0.5 * (stiffOffset + mirrorOffset);
                heldBridgeVelocity = 0.5 * (high + low);
            }

            double mean = 0.0;
            for (int k = 0; k < count; ++k)
                mean += wave[static_cast<std::size_t>(k)];
            mean = count > 0 ? mean / count : 0.0;
            History::AddFirstTrip(
                wave.data(), count, mean, targetRings.pending[uPlane].data(), targetPair.write,
                targetPair.pendingAhead[uPlane], rings.squares.data(), voice.squaresIndex,
                rest ? 0 : voice.roundTrip, [](double value) { return ringSquare(value * value); });
            seedAxialPlane(plane, wave.data(), count, mean);

            if (!rest)
            {
                protocodus::dsp::pickups::ReleaseUnloading unload {};
                if (isHarmonic)
                {
                    const auto u1 = protocodus::dsp::pickups::ComputeReleaseUnloading(
                        period, posShare, high, low, tau, 0.0);
                    const auto u2 = protocodus::dsp::pickups::ComputeReleaseUnloading(
                        period, 1.0 - posShare, low, high, tau, 0.0);
                    const double startAvg = 0.5 * (protocodus::dsp::pickups::ReleasedStart(period, posShare, high, low, tau)
                                                 + protocodus::dsp::pickups::ReleasedStart(period, 1.0 - posShare, low, high, tau))
                                          + stiffOffset;
                    unload.first = tau > 0.0
                        ? (heldBridgeVelocity - startAvg) * tau * (-dspMath::Expm1(-1.0 / tau))
                        : 0.0;
                    unload.decay = u1.decay != 0.0 ? u1.decay : u2.decay;
                }
                else
                {
                    unload = protocodus::dsp::pickups::ComputeReleaseUnloading(
                        period, posShare, high, low, tau, stiffOffset);
                }
                if (unload.first != 0.0)
                {
                    voice.unloading[uPlane] += unload.first;
                    voice.unloadingDecay[uPlane] = unload.decay;
                    voice.unloadingLeft[uPlane] = std::max(voice.unloadingLeft[uPlane],
                        static_cast<int>(dspMath::Ceil(16.118 * tau)) + 1);
                }
            }

            const double heldForce = 2.0 * voice.impedance * heldBridgeVelocity;
            if (plane == 0)
            {
                for (std::size_t c = 0; c < barCoordinates; ++c)
                    preload[c] += heldForce * port[c];
            }
            else
            {
                preload[voice.tipCoordinate()] += heldForce;
            }
            continue;
        }

        const double kink = amplitude * (1.0 / pluckPoint + 1.0 / (segment - pluckPoint));
        // The held string stays fixed at both ends, including where a broad
        // fingertip reaches one. Project a midpoint harmonic in physical
        // space before integrating sample cells, so a fractional period
        // introduces no interpolation error in that projection (PluckShape.h).
        // Speaking strokes pass the unpressed inharmonicity; any over-correction
        // under oshide's higher tension is negligible at these B values.
        const detail::PluckShape displacement(segment, pluckPoint, contact, isHarmonic, stretchB);
        const auto shape = [&] (double x) { return kink * displacement(x); };
        const int count = static_cast<int>(dspMath::Ceil(period));
        const double cellLength = 2.0 * segment / period;
        double mean = 0.0;
        for (int k = 0; k < count; ++k)
        {
            const double start = cellLength * k;
            const double end = std::min(2.0 * segment, cellLength * (k + 1));
            double integral = 0.0;
            if (end <= segment)
                integral = shape(end) - shape(start);
            else if (start >= segment)
                integral = shape(2.0 * segment - start) - shape(2.0 * segment - end);
            else
                integral = (shape(segment) - shape(start)) + (shape(segment) - shape(2.0 * segment - end));
            wave[static_cast<std::size_t>(k)] = 0.5 * waveSpeed * integral / cellLength;
        }

        if (realism_.physicalPluckRelease && tsume)
        {
            // Mechanism D (tsume): Superpose the physical localized transverse
            // velocity pulse imparted by the moving ivory tsume bevel on the
            // contact segment (PickRelease.h), screened by 1/(1 + B n^2) via
            // PickBendingProfile when B > 0 so stiff-string modal compliance
            // holds across every harmonic.
            const double posShare = std::clamp(pluckPoint / segment, 0.01, 0.95);
            const double sigma = std::max(contact / (2.0 * segment), 1.0e-9);
            const double bendWidth = stretchB > 0.0 ? dspMath::Sqrt(stretchB) / (2.0 * pi) : 0.0;
            const double cornerA = 0.5 * posShare;
            const double cornerB = 1.0 - cornerA;
            const double mirrorA = 0.5 * (1.0 - posShare);
            const double mirrorB = 1.0 - mirrorA;
            const double stepWidth = sigma * dspMath::kSqrt2;
            const auto flexPrimitive = [&] (double ph, double center) noexcept
            {
                double sum = 0.0;
                for (int img = -2; img <= 2; ++img)
                    sum += protocodus::dsp::pickups::PickRelease::Step(-(ph - center + img) / stepWidth);
                return sum;
            };
            const auto flexPulseIntegral = [&] (double ph0, double ph1, double cA, double cB) noexcept
            {
                return (flexPrimitive(ph1, cA) - flexPrimitive(ph0, cA))
                     - (flexPrimitive(ph1, cB) - flexPrimitive(ph0, cB));
            };
            // Exact rate-invariant continuum mean square of the flexible Gaussian
            // bevel dipole (independent of B so 1/(1 + B n^2) stiff-string compliance
            // holds, and immune to cell-averaging cancellation at sub-4-sample loops).
            const double dipoleGap = cornerB - cornerA;
            const double dipoleOverlap = dspMath::Exp(-(dipoleGap * dipoleGap) / (4.0 * sigma * sigma));
            const double unitPulseMeanSq = std::max(1.0e-6,
                (isHarmonic ? 0.5 : 1.0) * (1.0 - dipoleOverlap) / (dspMath::Sqrt(pi) * sigma));
            const double flexWaveMeanSq = 0.25 * waveSpeed * waveSpeed * amplitude * amplitude
                                        * (1.0 / pluckPoint + 1.0 / (segment - pluckPoint)) / segment;
            const double addedMeanSq = tsumeKineticShare * dspMath::Pow(v, 1.6) * flexWaveMeanSq;
            const double pulseScale = strokeSign * protocodus::dsp::pickups::PickRelease::VelocityRatio(
                addedMeanSq, 0.0, unitPulseMeanSq,
                protocodus::dsp::pickups::PickRelease::VelocityLaw::Kinetic);

            if (pulseScale != 0.0)
            {
                if (!(bendWidth > 0.0))
                {
                    for (int k = 0; k < count; ++k)
                    {
                        const double ph0 = static_cast<double>(k) / period;
                        const double ph1 = std::min(1.0, static_cast<double>(k + 1) / period);
                        if (!(ph1 > ph0))
                            continue;
                        double flexCell = flexPulseIntegral(ph0, ph1, cornerA, cornerB) * period;
                        if (isHarmonic)
                            flexCell = 0.5 * (flexCell - flexPulseIntegral(ph0, ph1, mirrorA, mirrorB) * period);
                        wave[static_cast<std::size_t>(k)] += pulseScale * flexCell;
                    }
                }
                else
                {
                    const protocodus::dsp::pickups::PickBendingProfile pulseProfile(sigma, bendWidth);
                    const double invW2 = 1.0 / (bendWidth * bendWidth);
                    // PickBendingProfile::Corner is exactly 0 at a wrapped
                    // distance of at least its reach, 40 width + 12 sigma, when
                    // that reach is under half a round trip (no image term
                    // then): a cell whose every point lies that far from both
                    // corners integrates to +0, which the sum below would
                    // also give. About 70% of a koto string's cells do, and
                    // each still cost 24 Corner calls' wrapping and image
                    // loop at the pluck; the margin keeps the test clear of
                    // rounding at its edge.
                    const double pulseReach = 40.0 * bendWidth + 12.0 * sigma + 1.0e-9;
                    const bool canSkipCells = sigma <= 1.0 && bendWidth <= 1.0 && pulseReach < 0.25;
                    const auto beyondReach = [&] (double ph0, double ph1, double corner) noexcept
                    {
                        // The cell [ph0, ph1] and the corner lie within
                        // [0, 1]; away from the corner the cell's least
                        // circular distance from it is at one of its ends.
                        if (corner >= ph0 && corner <= ph1)
                            return false;
                        const auto circular = [] (double d) noexcept
                        {
                            const double a = dspMath::Abs(d);
                            return std::min(a, 1.0 - a);
                        };
                        return std::min(circular(ph0 - corner), circular(ph1 - corner)) >= pulseReach;
                    };
                    const auto stiffPulseIntegral = [&] (double ph0, double ph1, double cA, double cB) noexcept
                    {
                        if (canSkipCells && beyondReach(ph0, ph1, cA) && beyondReach(ph0, ph1, cB))
                            return 0.0;
                        constexpr std::array<double, 3> gt {
                            0.5 - 0.3872983346207417, 0.5, 0.5 + 0.3872983346207417
                        };
                        constexpr std::array<double, 3> gw { 5.0 / 18.0, 8.0 / 18.0, 5.0 / 18.0 };
                        double sum = 0.0;
                        const double panelSpan = 0.25 * (ph1 - ph0);
                        for (int panel = 0; panel < 4; ++panel)
                        {
                            const double pStart = ph0 + panel * panelSpan;
                            for (std::size_t q = 0; q < 3; ++q)
                            {
                                const double ph = pStart + gt[q] * panelSpan;
                                const double density = (pulseProfile.Corner(ph - cA)
                                                      - pulseProfile.Corner(ph - cB)) * invW2;
                                sum += gw[q] * density;
                            }
                        }
                        return sum * panelSpan;
                    };
                    for (int k = 0; k < count; ++k)
                    {
                        const double ph0 = static_cast<double>(k) / period;
                        const double ph1 = std::min(1.0, static_cast<double>(k + 1) / period);
                        if (!(ph1 > ph0))
                            continue;
                        double pulseCell = stiffPulseIntegral(ph0, ph1, cornerA, cornerB) * period;
                        if (isHarmonic)
                            pulseCell = 0.5 * (pulseCell - stiffPulseIntegral(ph0, ph1, mirrorA, mirrorB) * period);
                        wave[static_cast<std::size_t>(k)] += pulseScale * pulseCell;
                    }
                }
            }
        }

        // The release: the held force unloads exponentially as the string
        // slides off, as Acustra's slip does (a Gaussian release of the same
        // time left a lyre harp phrase 10 dB short of its recording from
        // 1.25 to 5 kHz, the exponential 7.6 dB). Each kink reaching the
        // bridge arrives smoothed by that one-pole; over the loop's period it
        // runs circularly, starting from its steady state at the period's end.
        const double pole = dspMath::Exp(-1.0 / (release * sampleRate_));
        double weighted = 0.0, weight = 1.0;
        for (int k = count - 1; k >= 0; --k)
        {
            weighted += weight * wave[static_cast<std::size_t>(k)];
            weight *= pole;
        }
        double smoothed = (1.0 - pole) * weighted / (1.0 - weight);
        for (int k = 0; k < count; ++k)
        {
            smoothed = pole * smoothed + (1.0 - pole) * wave[static_cast<std::size_t>(k)];
            wave[static_cast<std::size_t>(k)] = smoothed;
            mean += smoothed;
        }
        mean /= count;
        const double firstSample = History::AddFirstTrip(
            wave.data(), count, mean, targetRings.pending[uPlane].data(), targetPair.write, targetPair.pendingAhead[uPlane],
            rings.squares.data(), voice.squaresIndex, rest ? 0 : voice.roundTrip,
            [](double value) { return ringSquare(value * value); });
        seedAxialPlane(plane, wave.data(), count, mean);
        // The held force stood on the bridge before the release: the body
        // starts deflected under it, so only what the release changes
        // reaches it, and the top springs back as the wave's mean force
        // falls to zero.
        const double heldForce = 2.0 * voice.impedance * firstSample;
        if (plane == 0)
        {
            for (std::size_t c = 0; c < barCoordinates; ++c)
                preload[c] += heldForce * port[c];
        }
        else
        {
            preload[voice.tipCoordinate()] += heldForce;
        }
    }
    if (axialSeedCount > 0)
    {
        // Copy cyclic guard samples across the full 1.5 * period retarded span
        // (shear <= 0.5 in AxialStretch::SlopeIntegral) so outgoingEnd_ reads a
        // continuous periodic wave without any uninitialized step discontinuity.
        const int guard = std::min(axialSeedCount / 2 + 8, axialDispCapacity - axialSeedCount - 2);
        for (int g = 1; g <= guard; ++g)
        {
            const auto dst = static_cast<std::size_t>((voice.axialDispWrite - axialSeedCount - g) & (axialDispCapacity - 1));
            const auto src = static_cast<std::size_t>((voice.axialDispWrite - ((g - 1) % axialSeedCount) - 1) & (axialDispCapacity - 1));
            rings.axialDisp[dst] = rings.axialDisp[src];
        }
        // Start validAge at 4 on a fresh release so the arriving 4.5 cm pluck
        // kink sweeps causally into SlopeIntegral over the first round trip,
        // exciting the true longitudinal release transient (matching Aculyre).
        voice.axialValidAge = std::max(voice.axialValidAge, 4);
    }
    voice.squaresSum = History::EnergySum(rings.squares.data(), voice.squaresIndex, voice.roundTrip);
    voice.energy = voice.squaresSum / voice.roundTrip;
    s.bank.Preload(preload.data(), barCoordinates);
    s.modalPastStale = true;
}

bool AcukotoEngine::holdsKey(int midiNote) const noexcept
{
    const State& s = *state_;
    if (midiNote == lowestKey + yuriKey && midiNote < s.lowestStringNote - strikeKeyCount)
        return s.yuri.active;
    for (int i = 0; i < stringCount_; ++i)
    {
        const auto& voice = s.strings[static_cast<std::size_t>(i)];
        if (voice.keyDown && voice.ownerNote == midiNote)
            return true;
    }
    for (int i = 0; i < s.scheduledCount; ++i)
    {
        const auto& event = s.scheduled[static_cast<std::size_t>(i)];
        if (event.kind == State::Later::Note && event.midiNote == midiNote && !event.keyUp)
            return true;
    }
    return false;
}

void AcukotoEngine::noteOff(int midiNote) noexcept
{
    State& s = *state_;
    if (midiNote == lowestKey + yuriKey && midiNote < s.lowestStringNote - strikeKeyCount)
    {
        if (s.yuri.active)
        {
            s.yuri.active = false;
            setPressGlide(s.yuri.string, s.yuri.base, yuriHalf);
        }
        return;
    }
    for (int index = 0; index < stringCount_; ++index)
    {
        State::StringVoice& voice = s.strings[static_cast<std::size_t>(index)];
        if (!voice.keyDown || voice.ownerNote != midiNote)
        {
            // Kakite's next string has not sounded yet. One key-up belongs
            // to one queued key-down, not every overlapping note of this
            // pitch. A sounding owner is older and consumes it below;
            // otherwise take the earliest still-held deferred stroke on
            // this string. Oshi-awase has an owner on each of two strings,
            // so each string consumes its own share of the same key-up.
            int next = -1;
            for (int k = 0; k < s.scheduledCount; ++k)
            {
                const State::Scheduled& event = s.scheduled[static_cast<std::size_t>(k)];
                if (event.kind == State::Later::Note && event.string == index
                    && event.midiNote == midiNote && !event.keyUp
                    && (next < 0 || event.samples < s.scheduled[static_cast<std::size_t>(next)].samples))
                    next = k;
            }
            if (next >= 0)
                s.scheduled[static_cast<std::size_t>(next)].keyUp = true;
            continue;
        }
        releaseStringKey(index);
    }
}

void AcukotoEngine::releaseStringKey(int index) noexcept
{
    State::StringVoice& voice = state_->strings[static_cast<std::size_t>(index)];
    // The left hand keeps an oshide pressed while its string sounds, as
    // a player holds a pressed note to its end: letting go would bend a
    // ringing note down a semitone or a whole tone at every key-up
    // (Docs/decisions.md 2026-10-31). The hand leaves once the string
    // has died away (process()) or is plucked again.
    if (!voice.keyDown || --voice.keys > 0)
        return;
    voice.keyDown = false;
    voice.sustained = state_->sustain;
    updateDamping(index);
}

void AcukotoEngine::setSustain(bool down) noexcept
{
    State& s = *state_;
    s.sustain = down;
    if (down)
        return;
    for (int index = 0; index < stringCount_; ++index)
    {
        State::StringVoice& voice = s.strings[static_cast<std::size_t>(index)];
        if (voice.sustained)
        {
            voice.sustained = false;
            updateDamping(index);
        }
    }
}

void AcukotoEngine::setDamp(bool down) noexcept
{
    State& s = *state_;
    if (s.damp == down)
        return;
    s.damp = down;
    if (down)
    {
        s.scheduledCount = 0;
        s.tsukiIro = {};
        s.yuri = {};
        s.scrapes = {};
    }
    for (int index = 0; index < stringCount_; ++index)
    {
        State::StringVoice& voice = s.strings[static_cast<std::size_t>(index)];
        if (down)
        {
            voice.keyDown = false;
            voice.sustained = false;
            voice.keys = 0;
            voice.thumbRest = 0;
        }
        if (!s.idle)
            updateDamping(index);
        else
            voice.dampingDirty = true;
    }
}

ACUKOTO_NOINLINE void AcukotoEngine::sleep() noexcept
{
    State& s = *state_;
    for (int index = 0; index < stringCount_; ++index)
    {
        auto& voice = s.strings[static_cast<std::size_t>(index)];
        auto& rings = s.stringRings[static_cast<std::size_t>(index)];
        voice.speaking.silence(rings.speaking);
        voice.rest.silence(rings.rest);
        voice.clearSquares(rings.squares);
        voice.energy = 0.0;
        if (voice.plucked || voice.pluckedLeft)
        {
            voice.plucked = voice.pluckedLeft = false;
            voice.leftQuietSamples = 0;
            voice.dampingDirty = true;
        }
        voice.unloading = {};
        voice.unloadingDecay = {};
        voice.unloadingLeft = {};
        voice.axialLastStretch = 0.0;
        voice.axialDispPeak = 0.0f;
        voice.axialReadState = 0.0f;
        voice.axialHandDamping = 1.0f;
        voice.axialSampleDamping = 1.0f;
        voice.axialRestSampleDamping = 1.0f;
        voice.axialDispWrite = 0;
        voice.axialValidAge = 0;
        voice.axialQuietSamples = 0;
        voice.axialActive = false;
        voice.axialStretchActive = false;
        voice.axialRereference = true;
        voice.axialScrapeSpeak = 0.0f;
        voice.axialScrapeRest = 0.0f;
        rings.axialDisp.fill(0.0f);
        rings.axialSpeaking.writeIndex = 0;
        rings.axialSpeaking.thiranY1 = rings.axialSpeaking.lossY1 = rings.axialSpeaking.force = 0.0f;
        rings.axialSpeaking.bandState = {};
        rings.axialSpeaking.ring.fill(0.0f);
        rings.axialRest.writeIndex = 0;
        rings.axialRest.thiranY1 = rings.axialRest.lossY1 = rings.axialRest.force = 0.0f;
        rings.axialRest.bandState = {};
        rings.axialRest.ring.fill(0.0f);
    }
    for (int ch = 0; ch < 2; ++ch)
    {
        const auto uch = static_cast<std::size_t>(ch);
        s.mic[uch].Clear();
        s.proximity[uch].Reset();
        s.nearFieldFilter[uch].Reset();
    }
    s.bank.Reset();
    s.modalPast = {};
    s.modalPastStale = false;
    s.strike.active = false;
    s.previousLeft = s.previousRight = 0.0;
    s.pressureLeft = s.pressureRight = 0.0;
    s.phaseState = {};
    s.room.Reset();
    s.idle = true;
}

bool AcukotoEngine::idle() const noexcept { return state_->idle; }

void AcukotoEngine::process(float* left, float* right, int numSamples) noexcept
{
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && !defined(ACUKOTO_DISABLE_AVX2)
    if (state_->fusedProcess)
    {
        processFused(left, right, numSamples);
        return;
    }
#endif
    processSamples(left, right, numSamples);
}

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && !defined(ACUKOTO_DISABLE_AVX2)
// The same samples compiled for AVX2 and FMA3: the strings' filters, the
// junction and the room run as fused multiply-adds in three-operand
// instructions. The compiler fuses them where it may, so the output meets the
// portable build's to rounding, not to the bit, as the fused modal kernels do
// (Docs/benchmarks/cpu-fma-2026-11-09.md).
__attribute__((target("avx2,fma"))) void AcukotoEngine::processFused(float* left, float* right, int numSamples) noexcept
{
    processSamples(left, right, numSamples);
}
#endif

ACUKOTO_NOINLINE void AcukotoEngine::runControlTick() noexcept
{
    State& s = *state_;
    const int count = stringCount_;
    const int silencePeriod = static_cast<int>(0.5 * sampleRate_);
    s.controlCountdown = controlPeriod - 1;
    s.bend = protocodus::dsp::control::SettlingGlide(s.bend, s.bendTarget, s.bendSmoothing);
    runSways();
    for (int index = 0; index < count; ++index)
    {
        State::StringVoice& voice = s.strings[static_cast<std::size_t>(index)];
        State::StringRings& rings = s.stringRings[static_cast<std::size_t>(index)];
        // The rest stretch has its own silence witness. The
        // speaking energy can vanish much sooner after a left
        // pluck, but a hand must also leave that rest stretch once
        // it really is quiet while other strings keep sounding.
        if (voice.pluckedLeft && !voice.keyDown && !voice.sustained
            && voice.leftQuietSamples >= silencePeriod)
        {
            voice.plucked = voice.pluckedLeft = false;
            voice.dampingDirty = true;
        }
        voice.energy = voice.squaresSum / voice.roundTrip;
        // A released string that has died away is idle again: the
        // playing hand has left it.
        if (voice.plucked && !voice.keyDown && !voice.sustained && voice.energy < silentEnergy)
        {
            voice.plucked = false;
            voice.dampingDirty = true;
        }
        // The left hand leaves a pressed string only once it is
        // inaudible. silentEnergy is too high for that: a pressed E4
        // released there, about 32 dB under its first half second,
        // was heard to drop to E-flat 4 in Recon (0.11.0). idleEnergy
        // is where a string radiates about -170 dBFS.
        if (voice.raised && !voice.keyDown && !voice.sustained && voice.energy < idleEnergy)
        {
            s.notePress[static_cast<std::size_t>(index)] = 0.0;
            voice.pressTarget = voice.pressRatio = 1.0;
            voice.pressPeriods = 0;
            voice.raised = false;
            voice.dampingDirty = true;
        }
        if (voice.thumbRest > 0 && (voice.thumbRest -= controlPeriod) <= 0)
        {
            voice.thumbRest = 0;
            voice.dampingDirty = true;
        }
        if (voice.dampingDirty)
            updateDamping(index);
        // A held key or pedal does not keep a string sounding: a
        // string that has died away under it lets the engine sleep.
        if (voice.energy > idleEnergy)
            s.quietSamples = 0;
        // Tension modulation (Kirchhoff-Carrier): the string's mean
        // squared slope stretches it, Delta f / f = EA <y'^2> / (4T);
        // the pitch bend scales every string alike.
        // The left hand's press glides to its target.
        if (voice.pressElapsed < voice.pressPeriods)
        {
            const double share = protocodus::dsp::control::QuinticStep(
                static_cast<double>(++voice.pressElapsed) / voice.pressPeriods);
            voice.pressRatio = voice.pressFrom * dspMath::Pow(voice.pressTarget / voice.pressFrom, share);
        }
        else
        {
            voice.pressRatio = voice.pressTarget;
        }
        double press = voice.pressRatio;
        if (voice.pressTarget > 1.0 || voice.pressRatio > 1.0 + 1.0e-9)
        {
            // A unit-variance Ornstein-Uhlenbeck process of the hand's 3-sigma clipped draws.
            voice.pressWaver.value = voice.pressWaver.value * voice.pressWaver.decay
                                   + voice.pressWaver.diffusion * s.hand.ClippedGaussian();
            const double waver = voice.pressWaver.value;
            press = fastSqrt(1.0 + (press * press - 1.0)
                                 * std::max(0.0, 1.0 + 2.0 * pressForceSpread * waver));
        }
        else
        {
            voice.pressWaver.Reset();
        }
        // The hand's press follows it as the bend does.
        voice.handRatio = protocodus::dsp::control::SettlingGlide(
            voice.handRatio, index == s.handString ? s.handTarget : 1.0, s.bendSmoothing);
        const double ratio = (tensionModulation_
            ? 1.0 + voice.glidePerEnergy * voice.energy : 1.0) * s.bend * press * voice.handRatio;
        State::setLoopsRatio(voice, rings, ratio);
        // The mean follows the period the bend and the glide set.
        const int roundTrip = std::clamp(nearestInt(sampleRate_ / (voice.frequency * ratio)),
                                         1, voice.longestRoundTrip);
        History::ResizeEnergyWindow(rings.squares.data(), voice.squaresIndex, roundTrip,
                                    voice.roundTrip, voice.squaresSum);
    }
    if (realism_.studioMicrophones)
    {
        s.mic[0].FlushTiny(1.0e-30);
        s.mic[1].FlushTiny(1.0e-30);
    }
}

ACUKOTO_FORCE_INLINE void AcukotoEngine::processSamples(float* left, float* right, int numSamples) noexcept
{
    State& s = *state_;
    if (s.idle)
    {
        std::fill(left, left + numSamples, 0.0f);
        std::fill(right, right + numSamples, 0.0f);
        s.output = s.outputTarget;
        s.bend = s.bendTarget;
        s.clock += numSamples;
        return;
    }
    const int count = stringCount_;
    const int silencePeriod = static_cast<int>(0.5 * sampleRate_);
    std::array<double, maxStrings> normalIn;
    std::array<double, maxStrings> parallelIn;
    std::array<double, maxStrings> leftNormalIn;
    std::array<double, maxStrings> leftParallelIn;
    const BarMatrix& y0 = s.immediateMobilityTransposed;
    const BarVector& zg = s.stringImpedance;
    const BarMatrix& solve = s.solveTransposed;

    for (int sample = 0; sample < numSamples; ++sample)
    {
        ++s.clock;
        if (s.scheduledCount > 0)
            runScheduled();
        if (s.scrapes[0].active || s.scrapes[1].active)
            runScrapes();
        if (s.controlCountdown-- <= 0)
            runControlTick();

        BarVector drive {};
#if defined(ACUKOTO_ENERGY_DIAGNOSTICS)
        BarVector externalPortForce {};
#endif
        const bool doAxial = realism_.axialScrapeAndPhantom;
        for (int index = 0; index < count; ++index)
        {
            const auto idx = static_cast<std::size_t>(index);
            State::StringVoice& voice = s.strings[idx];
            State::StringRings& rings = s.stringRings[idx];
            double vn, vp, ln, lp;
            voice.speaking.read(rings.speaking, vn, vp);
            voice.rest.read(rings.rest, ln, lp);
            if (voice.pluckedLeft)
            {
                if (ln * ln + lp * lp > idleEnergy)
                    voice.leftQuietSamples = 0;
                else if (voice.leftQuietSamples < silencePeriod)
                    ++voice.leftQuietSamples;
            }
            normalIn[idx] = vn;
            parallelIn[idx] = vp;
            leftNormalIn[idx] = ln;
            leftParallelIn[idx] = lp;
            const double twiceZ = 2.0 * voice.impedance;
            const auto jiCoord = static_cast<std::size_t>(voice.ji);
            const auto tipCoord = voice.tipCoordinate();
            drive[jiCoord] += twiceZ * (vn + ln);
            drive[tipCoord] += twiceZ * (vp + lp);
            // Mechanism D: bare-finger causal bridge unloading transient.
            if (voice.unloadingLeft[0] > 0)
            {
                const double fUnload = twiceZ * voice.unloading[0];
                drive[jiCoord] += fUnload;
#if defined(ACUKOTO_ENERGY_DIAGNOSTICS)
                externalPortForce[jiCoord] += fUnload;
#endif
                voice.unloading[0] *= voice.unloadingDecay[0];
                if (--voice.unloadingLeft[0] <= 0 || dspMath::Abs(voice.unloading[0]) < 1.0e-12)
                {
                    voice.unloading[0] = 0.0;
                    voice.unloadingLeft[0] = 0;
                }
            }
            if (voice.unloadingLeft[1] > 0)
            {
                const double fUnload = twiceZ * voice.unloading[1];
                drive[tipCoord] += fUnload;
#if defined(ACUKOTO_ENERGY_DIAGNOSTICS)
                externalPortForce[tipCoord] += fUnload;
#endif
                voice.unloading[1] *= voice.unloadingDecay[1];
                if (--voice.unloadingLeft[1] <= 0 || dspMath::Abs(voice.unloading[1]) < 1.0e-12)
                {
                    voice.unloading[1] = 0.0;
                    voice.unloadingLeft[1] = 0;
                }
            }
            // The loop's mean squared velocity over a round trip; both
            // directions' slopes count, hence the factor in glidePerEnergy.
            const float square = ringSquare(vn * vn + vp * vp);
            History::PushEnergy(rings.squares.data(), voice.squaresIndex, voice.roundTrip,
                                voice.squaresSum, square);

            // Mechanism E: Longitudinal waves from suri/chirashi scrapes and
            // strictly passive feedforward transverse slope-integral phantom
            // partials across the tall ji (zero closed-loop parametric gain).
            if (doAxial)
            {
                float speakIn = voice.axialScrapeSpeak;
                float restIn = voice.axialScrapeRest;
                voice.axialScrapeSpeak = 0.0f;
                voice.axialScrapeRest = 0.0f;

                if (voice.axialStretchActive)
                {
                    const float period = static_cast<float>(std::clamp(
                        rings.speakingCold.loopDelay[0] / voice.loopRatio,
                        2.0, static_cast<double>(axialDispCapacity - 8)));
                    constexpr unsigned dispMask = static_cast<unsigned>(axialDispCapacity - 1);
                    // One period back through a first-order allpass (Thiran),
                    // its fraction kept in [0.5, 1.5): a linear interpolation
                    // here lost cos(w/2) of each partial every period, so the
                    // shadow's upper partials, and the phantom partials they
                    // drive, died faster the lower the rate (G4's 4.7 kHz
                    // phantom 9 dB lower at 48 kHz than at 96 kHz 0.1 s after
                    // a pluck). The allpass loses nothing, and axialBaseDecay
                    // alone sets the decay, as designed.
                    const int wholeP = static_cast<int>(period - 0.5f);
                    const float fracP = period - static_cast<float>(wholeP);
                    const float eta = (1.0f - fracP) / (1.0f + fracP);
                    const unsigned wIdx = static_cast<unsigned>(voice.axialDispWrite);
                    const float dA = rings.axialDisp[(wIdx - static_cast<unsigned>(wholeP)) & dispMask];
                    const float dB = rings.axialDisp[(wIdx - static_cast<unsigned>(wholeP) - 1u) & dispMask];
                    const float read = eta * (dA - voice.axialReadState) + dB;
                    voice.axialReadState = dspMath::Abs(read) >= 1.0e-11f ? read : 0.0f;
                    const float muteGain = voice.muted ? static_cast<float>(1.0 - voice.speaking.muteCoefficient) : 1.0f;
                    const float roundTripGain = voice.axialBaseDecay * voice.axialHandDamping * muteGain;
                    const float nextDisp = roundTripGain * voice.axialReadState;
                    const float storedDisp = dspMath::Abs(nextDisp) >= 1.0e-11f ? nextDisp : 0.0f;
                    rings.axialDisp[wIdx & dispMask] = storedDisp;
                    voice.axialDispWrite = static_cast<int>((wIdx + 1u) & dispMask);
                    if (voice.axialValidAge < axialDispCapacity)
                        ++voice.axialValidAge;
                    voice.axialDispPeak = std::max(dspMath::Abs(storedDisp), 0.995f * voice.axialDispPeak);

                    if (!voice.axialSpeakingWaves || period < 8.0f
                        || voice.axialDispPeak < 1.0e-7f || voice.squaresSum <= 1.0e-9 * voice.roundTrip)
                    {
                        voice.axialStretchActive = false;
                        voice.axialDispPeak = 0.0f;
                        voice.axialRereference = true;
                    }
                    else
                    {
                        const float sum = rings.axialStretch.SlopeIntegral<protocodus::dsp::filters::AxialReduction::Alternating>(
                            rings.axialDisp, voice.axialDispWrite, period,
                            voice.axialSpeakingWaves ? rings.axialSpeaking.roundTrip : 0.0f,
                            rings.axialSpeaking.stride, voice.axialValidAge, rings.axialCells);
                        const double stretch = static_cast<double>(period) * static_cast<double>(sum)
                                             * static_cast<double>(rings.axialSpeaking.stretchScale);
                        if (dspMath::IsFinite(stretch))
                        {
                            if (voice.axialRereference)
                            {
                                voice.axialLastStretch = stretch;
                                voice.axialRereference = false;
                            }
                            const float dStretch = dspMath::NarrowAbove(stretch - voice.axialLastStretch, 1.0e-14);
                            voice.axialLastStretch = stretch;
                            speakIn += dStretch;
                            restIn += static_cast<float>(jiNotchAxialTransmit) * dStretch;
                            voice.axialActive = true;
                        }
                    }
                }

                if (voice.axialActive)
                {
                    const float tSpeak = rings.axialSpeaking.Process<false>(speakIn, voice.axialSpeakingWaves);
                    const float tRest = rings.axialRest.Process<false>(restIn, voice.axialRestWaves);
                    const float speakHand = voice.axialSampleDamping
                        * (voice.muted ? static_cast<float>(1.0 - voice.speaking.muteCoefficient) : 1.0f);
                    if (speakHand < 1.0f)
                    {
                        if (voice.axialSpeakingWaves)
                        {
                            constexpr int awMask = protocodus::dsp::filters::AxialWave::ringSize - 1;
                            rings.axialSpeaking.ring[static_cast<std::size_t>((rings.axialSpeaking.writeIndex - 1) & awMask)] *= speakHand;
                        }
                        else
                        {
                            rings.axialSpeaking.force *= speakHand;
                        }
                    }
                    if (voice.axialRestSampleDamping < 1.0f)
                    {
                        if (voice.axialRestWaves)
                        {
                            constexpr int awMask = protocodus::dsp::filters::AxialWave::ringSize - 1;
                            rings.axialRest.ring[static_cast<std::size_t>((rings.axialRest.writeIndex - 1) & awMask)] *= voice.axialRestSampleDamping;
                        }
                        else
                        {
                            rings.axialRest.force *= voice.axialRestSampleDamping;
                        }
                    }
                    // Flush float states well above FLT_MIN (1.175e-38) so x86-64
                    // MXCSR underflow/denormal flags never trip with FTZ/DAZ off.
                    const auto flushAxial = [] (protocodus::dsp::filters::AxialWave& aw) noexcept
                    {
                        if (dspMath::Abs(aw.thiranY1) < 1.0e-14f) aw.thiranY1 = 0.0f;
                        if (dspMath::Abs(aw.lossY1) < 1.0e-14f) aw.lossY1 = 0.0f;
                        if (dspMath::Abs(aw.force) < 1.0e-14f) aw.force = 0.0f;
                        for (auto& z : aw.bandState)
                            if (dspMath::Abs(z[0]) < 1.0e-14f && dspMath::Abs(z[1]) < 1.0e-14f)
                                z = {};
                    };
                    flushAxial(rings.axialSpeaking);
                    flushAxial(rings.axialRest);

                    const double axialDiff = static_cast<double>(tSpeak) - static_cast<double>(tRest);
                    const double fHeave = -(static_cast<double>(tSpeak) * voice.axialSinSpeak
                                          + static_cast<double>(tRest) * voice.axialSinRest)
                                        + jiPitchMomentCoupling * axialDiff;
                    const double fRock = jiObliqueLateralSkew * axialDiff;
                    drive[jiCoord] += fHeave;
                    drive[tipCoord] += fRock;
#if defined(ACUKOTO_ENERGY_DIAGNOSTICS)
                    externalPortForce[jiCoord] += fHeave;
                    externalPortForce[tipCoord] += fRock;
#endif
                    const bool quiet = !voice.axialStretchActive
                        && dspMath::Abs(speakIn) < 1.0e-12f && dspMath::Abs(restIn) < 1.0e-12f
                        && dspMath::Abs(rings.axialSpeaking.force) < 1.0e-9f
                        && dspMath::Abs(rings.axialRest.force) < 1.0e-9f;
                    if (!quiet)
                    {
                        voice.axialQuietSamples = 0;
                    }
                    else
                    {
                        const int retireAfter = std::max(rings.axialSpeaking.ringDelay,
                                                         rings.axialRest.ringDelay) + 8;
                        if (++voice.axialQuietSamples > retireAfter)
                        {
                            voice.axialActive = false;
                            voice.axialQuietSamples = 0;
                            voice.axialLastStretch = 0.0;
                            voice.axialValidAge = 0;
                            rings.axialSpeaking.thiranY1 = rings.axialSpeaking.lossY1 = rings.axialSpeaking.force = 0.0f;
                            rings.axialSpeaking.bandState = {};
                            rings.axialSpeaking.ring.fill(0.0f);
                            rings.axialRest.thiranY1 = rings.axialRest.lossY1 = rings.axialRest.force = 0.0f;
                            rings.axialRest.bandState = {};
                            rings.axialRest.ring.fill(0.0f);
                        }
                    }
                }
            }
        }

        ModeBank& bank = s.bank;
        if (s.modalPastStale)
        {
            bank.ComputePull(s.modalPast.data(), barCoordinates);
            s.modalPastStale = false;
        }
        // A hand in contact with the body: it closes on the surface at its own
        // speed less the surface's, the Hertzian spring pushes back, and what
        // it pushes with goes into the modes at its place.
        const float* strikeShape = nullptr;
        double strikeForce = 0.0;
        double strikeVelocity = 0.0;
        State::Strike& hit = s.strike;
        if (hit.active)
        {
            const double closing = hit.handVelocity + hit.surfaceVelocity;
            hit.depth += closing / sampleRate_;
            if (hit.depth <= 0.0 || ++hit.samples > handLongest * sampleRate_)
            {
                hit.active = false;
            }
            else
            {
                const auto& activeStrikes = realism_.allEnabled() ? strikeKeys : baselineStrikeKeys;
                const StrikeKey& struck = activeStrikes[static_cast<std::size_t>(hit.key)];
                const StrikeHand& fist = strikeHands[static_cast<std::size_t>(struck.hand)];
                const double elastic = fist.stiffness * hit.depth * fastSqrt(hit.depth);
                const double push = std::max(0.0, elastic * (1.0 + hit.damping * closing));
                hit.handVelocity -= push / (fist.mass * sampleRate_);
                strikeShape = s.strikeShape[static_cast<std::size_t>(hit.key)].data();
                strikeForce = -push;
            }
        }
        // v = Y0 (drive - Zg v) + past + Y0_hand F_hand. The modes and
        // every string end must share this same present-sample velocity.
        // Until 0.25.2 the hand was added only after this solve, so the
        // modes moved by Y0_hand F_hand more than the reflected waves did.
        const BarVector& past = s.modalPast;
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && !defined(ACUKOTO_DISABLE_AVX2)
        BarVector rhs = y0.ApplyColumnsDispatch(drive, s.bridgeSimd);
#else
        BarVector rhs = y0.ApplyColumns<barProducts>(drive);
#endif
        for (std::size_t i = 0; i < barCoordinates; ++i)
            rhs[i] += past[i];
        if (strikeShape)
            for (std::size_t i = 0; i < barCoordinates; ++i)
                rhs[i] += s.strikeMobility[static_cast<std::size_t>(hit.key)][i] * strikeForce;
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && !defined(ACUKOTO_DISABLE_AVX2)
        const BarVector velocity = solve.ApplyColumnsDispatch(rhs, s.bridgeSimd);
#else
        const BarVector velocity = solve.ApplyColumns<barProducts>(rhs);
#endif
        BarVector plateForce;
        for (std::size_t i = 0; i < barCoordinates; ++i)
            plateForce[i] = drive[i] - zg[i] * velocity[i];

#if defined(ACUKOTO_ENERGY_DIAGNOSTICS)
        std::array<double, maxModes> s1Before {};
        for (int m = 0; m < s.modeCount; ++m)
        {
            const auto um = static_cast<std::size_t>(m);
            s1Before[um] = bank.GetGroup(um / ModeBank::kLanes).s1[um % ModeBank::kLanes];
        }
#endif
        double radiatedLeft = 0.0, radiatedRight = 0.0, quadratureLeft = 0.0, quadratureRight = 0.0;
        // The bank's AVX2/FMA3 step may fuse its pull's multiply-adds; on
        // every other path the pull is pullBlocks()'s, the same to the bit.
        const bool blockedPull = !bank.UsingAvx2Fma();
        bank.Process4(plateForce.data(), radiatedLeft, radiatedRight,
                      quadratureLeft, quadratureRight, blockedPull ? nullptr : s.modalPast.data(),
                      strikeShape, strikeForce, strikeShape ? &strikeVelocity : nullptr);
        if (blockedPull)
        {
            if (bank.IsSilent())
                s.modalPast.fill(0.0);
            else
                pullBlocks(&bank.GetGroup(0), s.pullShape, s.pullGroups.data(),
                           s.pullGroupCount, s.modalPast.data());
        }
        if (strikeShape)
            hit.surfaceVelocity = strikeVelocity;

#if defined(ACUKOTO_ENERGY_DIAGNOSTICS)
        BarVector modalCurrentVelocity {};
        double modalInputPower = 0.0;
        if (!bank.IsSilent())
        {
            for (int m = 0; m < s.modeCount; ++m)
            {
                const auto um = static_cast<std::size_t>(m);
                const auto& grp = bank.GetGroup(um / ModeBank::kLanes);
                const std::size_t lane = um % ModeBank::kLanes;
                const double yScaled = (s1Before[um] - grp.s2[lane]) / (1.0 + grp.a2[lane]);
                const double sumScaled = yScaled - s1Before[um];
                modalInputPower += sumScaled * yScaled;
                const Mode& mode = s.modes[um];
                const double root = mode.b0 > 0.0 ? fastSqrt(mode.b0) : 0.0;
                for (std::size_t c = 0; c < barCoordinates; ++c)
                    modalCurrentVelocity[c] += static_cast<double>(static_cast<float>(root * mode.participation[c])) * yScaled;
            }
        }
        auto& report = s.junctionEnergy;
        ++report.samples;
        report.contactSamples += strikeShape != nullptr ? 1u : 0u;
        double stringPower = 0.0, bodyStringPower = 0.0;
        for (int index = 0; index < count; ++index)
        {
            const State::StringVoice& voice = s.strings[static_cast<std::size_t>(index)];
            const auto i = static_cast<std::size_t>(index);
            const double heave = velocity[static_cast<std::size_t>(voice.ji)];
            const double rock = velocity[voice.tipCoordinate()];
            // Velocity waves carry Z v^2 watts. Compare their arriving minus
            // departing power with the work at the actual modal endpoints.
            const auto flux = [&] (double incoming, double boundary)
            {
                const double outgoing = incoming - boundary;
                return voice.impedance * (incoming * incoming - outgoing * outgoing);
            };
            stringPower += flux(normalIn[i], heave) + flux(leftNormalIn[i], heave)
                         + flux(parallelIn[i], rock) + flux(leftParallelIn[i], rock);
        }
        for (std::size_t c = 0; c < barCoordinates; ++c)
            stringPower += externalPortForce[c] * velocity[c];
        for (std::size_t c = 0; c < barCoordinates; ++c)
        {
            bodyStringPower += plateForce[c] * modalCurrentVelocity[c];
            report.maximumVelocityError = std::max(report.maximumVelocityError,
                                                   dspMath::Abs(velocity[c] - modalCurrentVelocity[c]));
            report.maximumVelocity = std::max(report.maximumVelocity, dspMath::Abs(modalCurrentVelocity[c]));
        }
        const double handPower = strikeShape ? strikeForce * strikeVelocity : 0.0;
        const double dt = 1.0 / sampleRate_;
        report.stringWork += dt * stringPower;
        report.bodyStringWork += dt * bodyStringPower;
        report.handWork += dt * handPower;
        report.modalInputWork += dt * modalInputPower;
        report.absoluteStringWork += dt * dspMath::Abs(stringPower);
        report.absoluteSourceWork += dt * (dspMath::Abs(bodyStringPower) + dspMath::Abs(handPower));
        report.absoluteJunctionResidual += dt * dspMath::Abs(stringPower - bodyStringPower);
        report.absoluteModalResidual += dt * dspMath::Abs(modalInputPower - bodyStringPower - handPower);
#endif

        for (int index = 0; index < count; ++index)
        {
            const auto idx = static_cast<std::size_t>(index);
            State::StringVoice& voice = s.strings[idx];
            State::StringRings& rings = s.stringRings[idx];
            const double heave = velocity[static_cast<std::size_t>(voice.ji)];
            const double rock = velocity[voice.tipCoordinate()];
            const int write = voice.speaking.write;
            const auto slot = static_cast<std::size_t>(write);
            const int nextWrite = (write + 1) & (delayCapacity - 1);
            rings.speaking.line[slot][0] = static_cast<float>(normalIn[idx] - heave);
            rings.speaking.line[slot][1] = static_cast<float>(parallelIn[idx] - rock);
            rings.rest.line[slot][0] = static_cast<float>(leftNormalIn[idx] - heave);
            rings.rest.line[slot][1] = static_cast<float>(leftParallelIn[idx] - rock);
            voice.speaking.write = voice.rest.write = nextWrite;
        }

        // Far-field pressure: rho / (4 pi r) times the volume acceleration,
        // each mode's as its bilinear design takes s times its velocity,
        // k (1 - z^-1) / (1 + z^-1). The weights carry each k / 2fs and one
        // recursion applies the rest to their sum, every term of which holds
        // the velocity's zero at Nyquist. A first difference of the velocity
        // missed the acceleration of the modes' tails, which the bilinear
        // transform compresses toward Nyquist: at 48 kHz each instrument's
        // 10 to 16 kHz fell 3.4 to 3.6 dB below its 4x sound, and the
        // acceleration brought it to 1.7 to 2.0. The parts in quadrature
        // join before it, 90 degrees on (PhaseNetwork).
#if defined(__clang__) || defined(__GNUC__)
        const Double2 vol = PhaseNetwork::runStereo(s.phase.inPhase, s.phaseState[0],
                                                    Double2::Of(radiatedLeft, radiatedRight))
                          + PhaseNetwork::runStereo(s.phase.quadrature, s.phaseState[1],
                                                    Double2::Of(quadratureLeft, quadratureRight));
        const double volumeLeft = vol[0];
        const double volumeRight = vol[1];
#else
        const double volumeLeft = PhaseNetwork::run(s.phase.inPhase, s.phaseState[0], 0, radiatedLeft)
                                + PhaseNetwork::run(s.phase.quadrature, s.phaseState[1], 0, quadratureLeft);
        const double volumeRight = PhaseNetwork::run(s.phase.inPhase, s.phaseState[0], 1, radiatedRight)
                                 + PhaseNetwork::run(s.phase.quadrature, s.phaseState[1], 1, quadratureRight);
#endif
        const double pressureLeft = (volumeLeft - s.previousLeft) * s.radiationScale - s.pressureLeft;
        const double pressureRight = (volumeRight - s.previousRight) * s.radiationScale - s.pressureRight;
        s.previousLeft = volumeLeft;
        s.previousRight = volumeRight;
        s.pressureLeft = pressureLeft;
        s.pressureRight = pressureRight;
        // A one-pole only approaches its target and, toward zero, ends in the
        // subnormals, where each operation costs a hundred cycles with
        // flush-to-zero off (the Rack sets none). Land on it once the rest
        // is far below hearing (1e-12 is -240 dB re a gain of 1).
        for (std::size_t i = 0; i < s.output.size(); ++i)
            s.output[i] = protocodus::dsp::control::SettlingGlide(s.output[i], s.outputTarget[i], s.outputSmoothing);
        // The room runs even unsent, so turning it up meets a live tail.
        double wetLeft = 0.0, wetRight = 0.0;
        s.room.Process(0.5 * (pressureLeft + pressureRight), wetLeft, wetRight);
        double outLeft = 0.0, outRight = 0.0;
        if (realism_.studioMicrophones)
        {
            // Mechanism F: Relative cardioid proximity shelf (1.2 m -> 0.36 m, studioPairDistance),
            // near-field spherical parallax/diffraction cues, and Schoeps CMC 6
            // MK 4 cardioid capsule response & FET head-amp curvature.
            const double proxLeft = s.proximity[0].Process(pressureLeft);
            const double proxRight = s.proximity[1].Process(pressureRight);
            const float nfInL = dspMath::NarrowAbove(proxLeft, 1.0e-15);
            const float nfInR = dspMath::NarrowAbove(proxRight, 1.0e-15);
            const double nfLeft = static_cast<double>(s.nearFieldFilter[0].Process(nfInL, s.nearFieldCue[0]));
            const double nfRight = static_cast<double>(s.nearFieldFilter[1].Process(nfInR, s.nearFieldCue[1]));
            for (std::size_t ch = 0; ch < 2; ++ch)
                for (std::size_t sec = 0; sec < protocodus::dsp::spatial::kNearFieldSections; ++sec)
                {
                    if (dspMath::Abs(s.nearFieldFilter[ch].ic1[sec]) < 1.0e-15f)
                        s.nearFieldFilter[ch].ic1[sec] = 0.0f;
                    if (dspMath::Abs(s.nearFieldFilter[ch].ic2[sec]) < 1.0e-15f)
                        s.nearFieldFilter[ch].ic2[sec] = 0.0f;
                }
            outLeft = s.mic[0].Process(nfLeft * s.micInvAxis[0], s.output[0] * wetLeft, 0.0);
            outRight = s.mic[1].Process(nfRight * s.micInvAxis[1], s.output[0] * wetRight, 0.0);
        }
        else
        {
            outLeft = pressureLeft + s.output[0] * wetLeft;
            outRight = pressureRight + s.output[0] * wetRight;
        }
        const double dryAndOut = std::max(std::max(fastAbs(outLeft), fastAbs(outRight)),
                                          std::max(fastAbs(pressureLeft), fastAbs(pressureRight)));
        const double level = s.outputGain * std::max(dryAndOut, std::max(fastAbs(wetLeft), fastAbs(wetRight)));
        s.quietSamples = level > idleLevel ? 0 : s.quietSamples + 1;
        const double micLeft = s.outputGain * (s.output[1] * outLeft + s.output[2] * outRight);
        const double micRight = s.outputGain * (s.output[1] * outRight + s.output[2] * outLeft);
        const double volume = s.output[3];
        // Unlimited: the Performer's output stage keeps it under full scale.
        left[sample] = static_cast<float>(volume * micLeft);
        right[sample] = static_cast<float>(volume * micRight);
        if (s.quietSamples >= silencePeriod && s.scheduledCount == 0
            && !s.scrapes[0].active && !s.scrapes[1].active)
        {
            sleep();
            s.clock += numSamples - sample - 1;
            std::fill(left + sample + 1, left + numSamples, 0.0f);
            std::fill(right + sample + 1, right + numSamples, 0.0f);
            return;
        }
    }
    for (int index = 0; index < count; ++index)
    {
        State::StringVoice& voice = s.strings[static_cast<std::size_t>(index)];
        voice.energy = voice.squaresSum / voice.roundTrip;
    }
}

AcukotoEngine::StringReport AcukotoEngine::stringReport(int string) const noexcept
{
    StringReport report {};
    if (string < 0 || string >= stringCount_)
        return report;
    const auto& voice = state_->strings[static_cast<std::size_t>(string)];
    const auto& rings = state_->stringRings[static_cast<std::size_t>(string)];
    const auto& spec = state_->instrument.strings[static_cast<std::size_t>(string)];
    report.midiNote = voice.midiNote;
    report.frequency = voice.frequency;
    report.tension = voice.tension;
    report.impedance = voice.impedance;
    report.inharmonicity = voice.inharmonicity;
    report.stress = voice.tension / (0.25 * pi * spec.diameter * spec.diameter);
    report.intrinsicT60 = voice.intrinsicT60;
    report.dispersion = voice.speaking.dispersion[0];
    report.dispersionStages = voice.speaking.dispersionStages;
    report.dispersionPairs = voice.speaking.dispersionPairs;
    report.dispersionCents = rings.speakingCold.dispersionCents;
    return report;
}

double AcukotoEngine::movedJiFrequency(int midiNote) const noexcept
{
    if (midiNote < 0 || midiNote > 127)
        return 0.0;
    if (state_->extensionString[static_cast<std::size_t>(midiNote)] < 0)
        return 0.0;
    // The normal plane's, as stringReport's open pitch is.
    return state_->extension[static_cast<std::size_t>(midiNote)].planes[0].frequency;
}

AcukotoEngine::PluckReport AcukotoEngine::lastPluck() const noexcept { return state_->lastPluck; }

int AcukotoEngine::latchedTechniques() const noexcept
{
    return state_->latched;
}

void AcukotoEngine::setLatchedTechniques(int latched) noexcept
{
    state_->latched = latched;
}

double AcukotoEngine::stringEnergy(int string) const noexcept
{
    if (string < 0 || string >= stringCount_)
        return 0.0;
    return state_->strings[static_cast<std::size_t>(string)].energy;
}

AcukotoEngine::StringActivity AcukotoEngine::stringActivity(int string) const noexcept
{
    if (string < 0 || string >= stringCount_)
        return {};
    const auto& voice = state_->strings[static_cast<std::size_t>(string)];
    const bool pressedByHand = string == state_->handString && state_->handTarget != 1.0;
    return { voice.energy, voice.keyDown || voice.sustained, voice.plucked, voice.raised || pressedByHand };
}

int AcukotoEngine::modeCount() const noexcept { return state_->modeCount; }

AcukotoEngine::ModeReport AcukotoEngine::modeReport(int mode) const noexcept
{
    ModeReport report {};
    if (mode < 0 || mode >= state_->modeCount)
        return report;
    const Mode& m = state_->modes[static_cast<std::size_t>(mode)];
    report.frequency = m.frequency;
    report.q = m.q;
    report.heave = m.participation[static_cast<std::size_t>(stringCount_ / 2)];
    report.monopole = m.monopole;
    report.airShare = m.airShare;
    report.bodyShare = m.bodyShare;
    report.wallShare = m.wallShare;
    report.bridgeShare = m.bridgeShare;
    return report;
}

double AcukotoEngine::bridgeMobilityMagnitude(double frequency, int string) const noexcept
{
    const State& s = *state_;
    if (string < 0 || string >= stringCount_)
        return 0.0;
    const double omega = 2.0 * pi * frequency;
    Complex mobility = 0.0;
    for (int m = 0; m < s.modeCount; ++m)
    {
        const Mode& mode = s.modes[static_cast<std::size_t>(m)];
        const double wm = 2.0 * pi * mode.frequency;
        const double p = mode.participation[static_cast<std::size_t>(string)];
        mobility += Complex(0.0, omega) / Complex(wm * wm - omega * omega, omega * wm / mode.q) * p * p;
    }
    return dspMath::Abs(mobility);
}

#if defined(ACUKOTO_ENERGY_DIAGNOSTICS)
AcukotoEngine::JunctionEnergyReport AcukotoEngine::junctionEnergyReport() const noexcept
{
    return state_->junctionEnergy;
}
#endif

} // namespace acukoto

#undef ACUKOTO_FORCE_INLINE
