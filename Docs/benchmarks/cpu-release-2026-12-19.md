# Acukoto CPU: the release round — 2026-12-19

Acukoto 1.0.1 (`688ab84`) against itself after two exact-output changes,
`0e1a6a0` and `9d6db52`. No version change: both give the same bits.

The short of it: the instrument takes 18-19% less time. The demos' worst
blocks went from 16% of a core to 13%, the stress phrase's from 22% to 19%.
None is under the 10% the release asked for, and nothing in Acukoto's own
code can get it there without changing the sound. What remains is mostly
the shared library's modal bank, and on the stress phrase's chords the
tsume's pulse (mechanism D) at the pluck.

| Commit | Change | Grade |
| --- | --- | --- |
| `0e1a6a0` | Mechanism D skips the tsume pulse's cells beyond the bending profile's reach | the same bits |
| `9d6db52` | The modes' pull on the bar is summed in register blocks, in the engine | the same bits |

## The builds and the protocol

- **Build**: Apple clang, `-O3 -DNDEBUG -std=c++20 -arch arm64` (the CMake
  Release flags), every binary rebuilt from scratch per variant.
- **Machine**: Apple M1 Max, 10 cores, shared with other work, so every
  figure is the least of several interleaved rounds (A/B/A/B...).
- **Measure**: the calling thread's CPU time (`CLOCK_THREAD_CPUTIME_ID`) per
  256-frame block at 48 kHz and 1× oversampling, after the engine's warm-up,
  played through the Performer: each preset's demo MIDI and the stress
  phrase (`Tools/PresetDemoRenderer.h`). A block's worst figure is the least
  over the rounds of its time against its 5.33 ms; the realtime ratio is the
  least total. The perf tier's own `--cpu` (wall clock, median of 3 repeats)
  was run three times on each build as a second witness.
- **Exactness**: 25 raw float32 renders per variant, compared with `cmp`
  against the same renders of `688ab84`: both demos and both stress phrases
  at 44.1, 48 and 96 kHz in blocks of 64 and 256 frames (24), and
  `AcukotoCpuProbe --preset all --oversampling all --scenario all` (dense and
  gesture scenarios at 1×, 2× and 4×). All 25 identical after each commit.
  The 24 MIDI renders were also built for x86_64 (Rosetta 2), with
  `-DACUKOTO_DISABLE_AVX2 -msse3` as the Reason stand-in and without it, and
  compared between `688ab84` and `9d6db52`: 24 of 24 identical in both.

## Before and after

Thread CPU, least of 5 interleaved rounds:

| Phrase | Worst block before | after | Realtime before | after |
| --- | --- | --- | --- | --- |
| 01 Hirajoshi demo | 16.0% (8.90 s) | 13.0% (8.90 s) | 0.126× | 0.101× |
| 01 stress | 22.4% (0.00 s) | 19.3% (2.50 s) | 0.131× | 0.109× |
| 02 Hankumoijoshi demo | 16.3% (8.50 s) | 13.3% (8.50 s) | 0.124× | 0.103× |
| 02 stress | 22.3% (0.00 s) | 18.9% (2.50 s) | 0.130× | 0.108× |

The perf tier's `--cpu`, least of 3 runs of its median of 3:

| Phrase | Worst block before | after | Realtime before | after |
| --- | --- | --- | --- | --- |
| 01 Hirajoshi demo | 15.5% | 12.9% | 0.124× | 0.102× |
| 01 stress | 22.6% | 19.1% | 0.131× | 0.110× |
| 02 Hankumoijoshi demo | 16.0% | 13.3% | 0.126× | 0.104× |
| 02 stress | 22.1% | 18.9% | 0.130× | 0.109× |

Each commit on its own (thread CPU, least of 5 rounds, against its parent):

- `0e1a6a0`, D's cells: stress worst blocks 22.5 → 21.8% and 22.2 → 20.7%,
  demo worst blocks 15.7 → 15.2% and 16.4 → 16.0%; the realtime ratio did
  not move (the steady state is untouched).
- `9d6db52`, the pull: realtime 0.126 → 0.102× and 0.126 → 0.104× on the
  demos, 0.132 → 0.111× and 0.132 → 0.110× on the stress phrase; worst
  blocks 15.3 → 12.9%, 15.4 → 13.3%, 21.0 → 19.3%, 21.4 → 19.1%.

## What each change does

**D's cells.** At a tsume pluck mechanism D integrates the stiff string's
pulse over every cell of the loop's period, for each plane: four panels of
three Gauss points, two `PickBendingProfile::Corner` calls a point, so 24
calls a cell for up to about 1300 cells. `Corner` is exactly 0 at a wrapped
distance of at least its reach, 40 bending widths plus 12 sigma, while that
reach is under half a round trip (no image term then). A cell whose ends lie
that far from both corners integrates to +0, as the sum does, so it is
skipped; on a koto string that is about 70% of the cells. The gain is small
because those calls were already cheap early exits: the cost is in the
cells near the corners, where every call runs its `exp` and `erfc`.

**The pull.** Every sample the 244-mode body bank (ProtocodusDSP's
`ModalBank`, portable `StepPortable` kernel) sums each mode's pull on the 26
bar coordinates. The library keeps the 26 sums in a stack array indexed at
run time, so each multiply-add pays a load and a store, and that pull was
the largest single piece of the profile. The engine now passes no pull
buffer to `Process4` and sums the same products itself, nine coordinates at
a time in registers on arm64 (six on x86-64, whose 16 vector registers the
Rack's phdsp64 shares), each lane over the heard groups in the bank's order
and its four lanes pairwise as the bank does, from its own copy of the
bank's `float(sqrt(b0) participation)` table and the groups' `s1Float`. A
silent bank gives zeros, as the library's early return does. On the bank's
AVX2/FMA3 path, whose pull may fuse, the bank keeps its own pull.

## What was looked at and left

- **The modal bank's drive and radiation** (`StepPortable`): after the pull
  it is still about half the profile. The same register blocking inside the
  library, with no per-sample clearing of its unused double accumulators
  (`pullAccD`, `forceD2`), measured 2-3 points further on the worst blocks
  in a scratch copy of the library (0.092-0.098× realtime, bit-exact on all
  25 renders). It belongs to ProtocodusDSP, which this round could not edit:
  a proposal for the library, not done here.
- **D near the corners**: removing D's stiff integration altogether (not
  exact, measured only) took the stress phrase's onset block from 23.2% to
  16.6%. What costs is `Corner`'s `exp` and `erfc` at the points near the
  corners. The two planes' loops differ in length, so their cells share no
  points, and the pluck's place is drawn afresh at every pluck, so nothing
  can be tabulated or cached by exact inputs. A tabulated or polynomial
  `Corner`, or fewer Gauss points, would be close but not the same bits: a
  listening matter.
- **Mechanism E** (`AxialStretch::SlopeIntegral`, `AxialWave::Process`):
  both are library code; the engine already calls them only for strings
  with a live axial wave. Not changed.
- **The string loops' delay updates** (`LoopPair::setLineDelay`, 1.6% of
  the profile): they already return early when nothing changed.
- **Idle**: the bank's own silence test skips its step when all modes are
  silent, and the engine sleeps when every string is quiet. The worst
  blocks are all busy ones, so idle detection cannot lower them.

## What would reach 10%

On this machine the demos' average block is already near 10% (0.10×
realtime), so 10% in every block needs the average itself lower:

1. The library's modal bank blocked as above, worth about 2-3 points on the
   worst blocks, exact.
2. A cheaper `Corner` for D, worth up to 6 points on chord onsets, not exact.
3. Fewer body modes or a lower rate inside the body, the largest lever but a
   change in the sound and the owner's choice by ear, as 0.25.16 and 0.25.21
   were.
