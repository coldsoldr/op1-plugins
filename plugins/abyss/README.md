# abyss: a spectral reverb for coop

A reverb whose tail is not a network of delay lines but a spectrum: the energy the input leaves at each frequency is
held per FFT bin, decays at a rate set per band, climbs by a musical interval (shimmer), wanders in pitch (drift),
and is played back every hop with fresh random phases. Long tails stay smooth and diffuse with no metallic ring,
freeze holds a chord's colour indefinitely, and shimmer turns a tail into rising octaves or fifths. coop's own plugin
(no port), GPL-3.0-or-later with the OP-1 firmware permission; the list shows it as "abyss".

Inspired by Geraint Luff's Atlantis reverb (algorithm description only).

Versions: 0.1 (2026-11-30, op1emu gate clean: five positions, every control word, worst block 38.1 k); 0.2
(2026-11-30) the screen hides its palette group itself (a stray pixel at the top left in 0.1, "Screen" below);
**0.3 (2026-11-30) the light build**, after 0.2 was too heavy on the real OP-1 (the owner: crackles and dropouts, a
sluggish screen, failures to load). The tail runs at 11.025 kHz (to about 5 kHz) instead of 22.05 kHz, one 1024-point
FFT size for every grain instead of 2048 / 4096, 50 % overlap instead of 75 %, one inverse transform a hop instead of
two, and a screen of at most 150 raster lines (about 500 in 0.2). The whole render went from a mean of 18-28 k cycles
a block (worst block 40 k) to 5-9 k (worst block 12 k), the scratch from 54.8 KB to 19.5 KB. "What changed for the
ear" below.

No line of Atlantis' code was read (its licence is unchecked): abyss is written from the description in the owner's
brief. It uses the shared FFT kernel `../shared/spectral` (coldsoldr) and the half-rate path's halfband filters
`../shared/halfband_bfin.S` (Clouds, Emilie Gillet, MIT), as cs_hall does.

## Signal path

```
L, R (44.1 kHz) --mean--> halfband 2:1 --> halfband 2:1 --> input ring (11.025 kHz, 16 samples a block)
                                                               |
            every hop = grain / 2, spread evenly over the hop's blocks:
            sqrt-Hann window -> rfft (N = 1024) -> input pass -> [drift pass] -> [shimmer pass] -> tail pass -> levels
                -> synthesis pass (one random-phase spectrum) -> irfft -> sqrt-Hann x gain -> overlap-add
                                                               |
              output rings (11.025 kHz): left = the inverse output from sample 0, right = the same output from N / 2
                                                               |
                       halfband 1:2 twice, each side --> equal-power mix with the dry L, R (untouched, 44.1 kHz)
```

- **Rate.** The mean of L and R, decimated twice to 11.025 kHz: the wet band ends near 5 kHz (the tail keeps bins
  1..463, up to 4.99 kHz). The dry path is the input itself, scaled only by the mix.
- **Grains.** 40 / 50 / 64 / 80 ms (fn + blue; a step index, default 64 ms). One FFT size, N = 1024 (93 ms at
  11.025 kHz), the window W zero-padded into it; W and the hop W / 2 are whole quarter-rate blocks:

  | grain | W (samples, ms) | hop (samples, blocks of 64 at 44.1 kHz) | FFT N |
  |---|---|---|---|
  | 40 ms | 448, 40.6 ms | 224, 14 | 1024 |
  | 50 ms | 544, 49.3 ms | 272, 17 | 1024 |
  | 64 ms (default) | 704, 63.9 ms | 352, 22 | 1024 |
  | 80 ms | 896, 81.3 ms | 448, 28 | 1024 |

  sqrt-Hann (sin(pi n / W)) analysis and synthesis windows at a hop of W / 2: their product, Hann, sums to exactly 1.
- **Latency.** The frame is taken at a hop's first block and its result added by the hop's last: the wet starts one
  hop plus the window after the input (a reverb's pre-delay of 61-122 ms).
- **The tail** (per natural bin k, 14-bit magnitudes E16 with a block exponent: E = E16 x 2^e):
  `E_new[k] = (E[k] x g1 + E[k / ratio] x g2 + rounding) >> shift + |X[k]| x c` (the shimmer term read between
  bins, the drift reading E at k's moved position). |X| is estimated as max + 3/8 min of |re|, |im| (0 to +6.8 %,
  +4 % on average, in the level's calibration). Per band (20 log bands, 4 an octave, the top one ending at 5 kHz):
  - g = 2^(-log2(1000) hop / RT60) with RT60 from the decay turn, falling above the tone corner as
    RT60 / (1 + 3 octaves above it);
  - c = (1 - g) h(1 - g): h corrects for averaging Rayleigh-distributed magnitudes, so steady noise gives
    E[E^2] = E[|X|^2] at every decay (the wet level does not grow with the decay); times the low cut (12 dB an
    octave under 100 Hz);
  - shimmer moves a fraction s a hop (a rate 0.5 (8^v - 1) a second, at most half a hop) from each bin to its
    interval above, arriving at 0.9 s; g is raised by 1 / (1 - 0.1 s) so a flat tail still decays at g (the RT60
    holds with shimmer on);
  - freeze: g1 = 1 (exactly: 32767 with rounding on 14-bit values), no input, no shimmer.
  - Rounding: the input term always; the tail term while the input plays (or in a hold). A tail with no input
    truncates, so it always reaches zero: no stuck tail.
  - The exponent follows the tail and the input's bound each hop (the frames' block exponents are brought to the
    tail's scale before they are added).
- **Drift** (0-1200 cents/s): each band's offset walks (a random walk of its velocity, at most the drift speed),
  bounded to +-50 cents; on every other hop the tail is read at its bins moved by two hops' change in offset (linear
  between band edges), so energy smears up and down in pitch, the older the further. 0.3 moves it every other hop
  (half the drift pass's cost, the same speed).
- **Resynthesis.** Each bin at the tail's magnitude and a random phase from a 1024-phase codebook
  (`abyss_tables.c`) walked from a random start with a random odd step, per hop: one load a slot. One irfft, then
  the synthesis window times the gain G = sqrt(2 N / W) x 1.19, and the overlap-add (saturating) into both output
  rings: the left from the inverse output's sample 0, the right from sample N / 2 (the output of a random-phase
  spectrum is one period of a noise: its two halves are nearly uncorrelated, sum over k of |Y[k]|^2 (-1)^k ~ 0). A
  mono position (the mean of the two sides) plays 3.0 dB under one side, as two independent sides would.
- **Idle.** When the tail's loudest bin is under N / 64 (below 0.1 LSB as a sine) and the input frame is silent, the
  hop is skipped; after four such hops with the input ring quiet for a window and a hop, the render stops and passes
  the silent input as it came (624 cycles a block). The first block with input wakes it and starts a hop.
- **Grain change.** The old tail fades out over 4 blocks (5.8 ms), the grain is rebuilt over about 12 blocks
  (windows 64 entries a block, the bit-reversal map, the rings), the input ring is kept, the tail starts fresh; the
  screen shows pending until the new grain's first output (25-43 blocks, 36-62 ms).

## What changed for the ear (0.2 -> 0.3)

- **The wet band ends near 5 kHz** (11 kHz in 0.2). The tail is darker: air and sizzle above 5 kHz are gone from the
  wet (the dry is untouched). In-band program (the bulk of a synth's energy) comes back at +1.7 dB against the dry;
  white noise at -5.1 dB (it loses its top octaves).
- **Tone's range is 1-5 kHz** (1.5-16 kHz in 0.2), log over the turn; at the top the band has no damping.
- **Grains 40 / 50 / 64 / 80 ms** (50 / 64 / 80 / 100), the default 64 ms (80). The word is still a step index:
  a saved step 2 now plays 64 ms, 3 plays 80 ms (100 ms is gone).
- **50 % overlap** (75 %): each frame lasts twice its hop. The tail is a little grainier on short grains and
  percussive input; the pre-delay is one hop plus the window, 61-122 ms (60-125 ms).
- **The width comes from one inverse output read half a period apart** (two independent random-phase spectra in
  0.2). Still full width (mono -3.0 dB, as before); a careful ear might hear the two sides share their spectrum hop
  by hop.
- **Drift moves on every other hop** with twice the step: the same speed, a slightly coarser smear.
- Bands 4 an octave (5 in 0.2), 20 of them; one sample more delay in the wet's interpolator. Decay, freeze, shimmer
  and interval behave as before (RT60 within 1 % of the knob).

## The contract

| | Blue | Green | White | Orange |
|---|---|---|---|---|
| Turn | decay | tone | shimmer | mix |
| Click | — | — | interval (steps) | freeze (latch) |
| Shift + turn | decay fine | tone fine | shimmer fine | mix fine |
| Shift + click | — | — | — | — |
| fn + turn | grain (steps) | — | drift | — |
| fn + click | — | — | — | — |
| Shift + fn + turn | — | — | drift fine | — |
| Shift + fn + click | — | — | — | — |

Shift + turn is the stock fine adjustment of the turn (no `shift_turn` declared).

| id | name | action | word / bit | kind | default | what |
|---|---|---|---|---|---|---|
| (turn) | decay | turn blue | `params[0]` | range 64..14528 → Q15 | 18022 (0.55: 2.5 s) | RT60 0.2-20 s, log |
| (turn) | tone | turn green | `params[1]` | 0..24576 → Q15 | 19661 (0.6) | high damping corner 1-5 kHz, log |
| (turn) | shimmer | turn white | `params[2]` | 0..22528 → Q15 | 9830 (0.3) | how fast energy climbs by the interval, 0-100 % |
| (turn) | mix | turn orange | `params[3]` | 8192..32767 → Q15 | 14746 (0.45) | dry → wet, equal power |
| grain | grain | fn + blue | word 5 | steps `40 ms`, `50 ms`, `64 ms`, `80 ms` | 2 (64 ms) | the FFT grain; a change rebuilds (pending on screen) |
| interval | interval | white click | word 6 | steps `oct`, `5th`, `oct+5`, wrap | 0 (oct) | shimmer ratio 2, 1.5, 3 |
| drift | drift | fn + white, fine on shift + fn + white | word 7 | continuous, `"fine": true` | 0 | 0-1200 cents/s |
| freeze | freeze | orange click | bit 0 of `params[8]` | latch | off | the tail holds: no decay, no input, no shimmer |

The turns are mapped from the filter type's range units to Q15 as cs_hall does (one divide, only for a word that
moved). Words are clamped as read (grain 0..3, interval 0..2, drift 0..32767).

**Fixed (no control):** low cut 100 Hz (12 dB an octave) on the wet input; width full (the inverse output read half
a period apart for the right side); release 0.3 s: **not built as a stage** (open for the owner: abyss has no
envelope or squash for a release to act on; a freeze lets go at once into the decay the turn sets, and a grain
change fades the old tail over 4 blocks); no squash (no limiter or compressor in the wet; the overlap-add and the mix
only saturate); level: G above (unity power through the resynthesis and the overlap-add, +1.5 dB), in-band program
+1.7 dB against the dry ("Level" below).

## Screen (e9): design A, "Waterfall"

The owner's design A of 2026-11-30 (`spectral-screens.html`, `revA`): `abyss_screen.cc`, `abyss.svg` (from
`gen_abyss_svg.py`).

| Part | Encoder | What moves it |
|---|---|---|
| the waterfall: the tail's 20 band levels (0 at -60 dB re a full-scale noise band), newest at the front, history frames (one every 100 ms) stepped 4.2 / -4.6 units back | blue (decay) | the frames behind the front one, 1 + decay x 4 (at most 5); the back frame blue, the ones between dark blue 283866, the front one pencil DFD9FF at width 2 |
| the damping envelope over the front frame | green (tone) | drops above the tone corner (and below the 100 Hz low cut); drawn as its 1-4 straight pieces |
| shimmer hops: an arc (2 segments) from a band up by the interval, a white dot (r 2.5) riding it over 0.7 s | white (shimmer, interval click) | up to 4 at once, from a band picked by its level; 4 / 2 / 6 bands for oct / 5th / oct+5 |
| the mix gauge, x 300, y 136 → 40 | orange (mix) | dark orange track, orange bar and tick |
| the freeze star at (286, 24) | orange click | shown while the latch is on; the history stops stepping |
| the pending mark (three dark-blue dots, a blue one stepping across) | fn + blue (grain) | while a grain change rebuilds (the render's flag), and at least 0.4 s after a change is seen |

- **Lines only, hidden lines removed**: the frames are drawn front to back with a floating horizon (per screen
  column, Q4): a frame is drawn only where it is above everything in front of it, cut where it crosses. No fills.
- **At most 150 raster lines a frame** (0.3; about 500 in 0.2 with 13 frames of 45 bands): the line calls are
  counted (`kMaxLines`), the overlays (envelope, arcs, gauge, star) keep their share and the frames take what is
  left, front to back, so the back frames are what a crowded picture loses. Measured (`abyss_screen_check.cc`, 858
  updates over sound, silence, freeze, a grain change, live and not live): mean 83, most 133 a frame; with random
  levels every hop and every part up, most 133. The raster is drawn again every frame (the screen API keeps nothing
  between frames, so a picture that did not change costs its lines all the same).
- **Every group the SVG marks `display="none"` is hidden by the code** (`coop_scr_visible`), the palette before every
  draw: the stock draws such a group anyway. 0.1 left it to the attribute, and the seven palette lines ((0, 0) to
  (1, 0)) blended into one pixel at the screen's top left, RGB565 (16, 11, 7) (op1emu gate, 2026-11-30;
  `I:\op1emu-tmp\gate\abyss_select-20261130-122341`). cs_hall's single palette line does the same in its orange
  (181, 40, 57) in the gate screenshots of its screen (`det_fx_switch_*_fx_switch_end.png`). The hop dots and the
  pending mark were always set by the code every frame.
- **Display words** (`abyss.h` AbyssDisplay, 64 bytes at offset 0 of the position buffer): magic, a sequence number
  (once a hop), flags (pending, frozen, idle), the grain, 20 band levels as bytes. The screen reads them only while
  `view->live` and the magic is set, keeps its own history (one slot at a time: reset when the slot changes) and,
  when not live, draws the same picture at rest (every frame flat, the envelope, the gauge).
- Text: none at rest; the core's popup names each control and value.

## Memory, cost

- **Scratch** (plugin.json `"scratch"`): 19,488 bytes (the State is 19,476 on the Blackfin, 19,488 in the 64-bit
  host build; 0.2: 54,816): the FFT buffer 2 KB, the shimmer source 0.9 KB, the tail 2 x 1 KB, the input ring 4 KB,
  the output rings 2 x 2.6 KB, the windows 2 x 0.9 KB, the bit-reversal map 1 KB, the bands' state and the display
  words. init is ~40 stores; the rings, tail and windows are cleared and built over the following renders (dry
  passes, the wet silent) before any of them is read.
- **File** 41,180 bytes: `.text` 20,492, `.rodata` 14,444 (the FFT kernel's tables, the phase codebook 4 KB), `.data`
  0, `.bss` 1,701 (the five slot pointers and the screen's state: its history and the horizon); 326 load-time
  relocations; no static constructors (checked: no `.ctors` section in any object).
- **FFT mode: the fused passes (the kernel's default), not `SPEC_FLAG_RADIX2`.** The tail is noise with random
  phases: the fused passes' 55-60 dB (README of `shared/spectral`) is far under it and moves with it.
- **Cycles**, the whole render in `bfin-elf-run` (`make -C tests/host/abyss sim`): "Cost" below. Device figures:
  pending (the device runs 10-35 % above the simulator; the buffers are in SDRAM).

## Cost

The whole render, cycles a block in `bfin-elf-run` (`make -C tests/host/abyss sim`, 2026-11-30; full wet, mono noise
in unless said; 12 hops a scenario; the transitions at every block of a hop, at every grain, through four hops).
0.3's targets: a mean of at most 8 k and no block over 14 k.

| scenario | grain | mean | max |
|---|---|---|---|
| defaults (shimmer 0.3, no drift) | 40 ms | 8,118 | 10,811 |
| shimmer 1.0 and drift 1200 c/s | 40 ms | 8,721 | 11,286 |
| decay, tone, shimmer turning every block | 40 ms | 9,149 | 11,941 |
| frozen, drift 1200 c/s | 40 ms | 6,627 | 10,875 |
| the tail alone (silence in) | 40 ms | 6,530 | 11,396 |
| defaults | 50 ms | 7,387 | 10,971 |
| shimmer 1.0 and drift 1200 c/s | 50 ms | 7,893 | 10,971 |
| decay, tone, shimmer turning every block | 50 ms | 8,278 | 11,592 |
| frozen, drift 1200 c/s | 50 ms | 6,197 | 10,875 |
| the tail alone | 50 ms | 6,146 | 11,396 |
| defaults | 64 ms | 6,563 | 10,971 |
| shimmer 1.0 and drift 1200 c/s | 64 ms | 6,959 | 10,971 |
| decay, tone, shimmer turning every block | 64 ms | 7,439 | 11,941 |
| frozen, drift 1200 c/s | 64 ms | 5,641 | 10,875 |
| the tail alone | 64 ms | 5,587 | 11,396 |
| defaults | 80 ms | 5,984 | 10,968 |
| shimmer 1.0 and drift 1200 c/s | 80 ms | 6,294 | 11,320 |
| decay, tone, shimmer turning every block | 80 ms | 6,832 | 11,589 |
| frozen, drift 1200 c/s | 80 ms | 5,252 | 10,875 |
| the tail alone | 80 ms | 5,232 | 10,983 |
| grain changes (fade, rebuild, the new grain) | all | 7,121 | 11,320 |
| silence -> noise (the tail still sounding) | all | 6,506 | 11,384 |
| idle -> noise | all | 6,635 | 11,320 |
| quiet tail (-60 dB in) -> loud input | all | 6,652 | 11,320 |
| freeze on, noise playing | all | 5,396 | 11,384 |
| freeze off, noise playing | all | 6,299 | 11,320 |
| idle (silence in, the tail gone) | 64 ms | 624 | 624 |

Every block under 12 k. The means meet 8 k at 64 and 80 ms in every case and at 50 ms except with the three turns
moving every block (8.3 k); **the 40 ms grain does not**: 8.1 k at the defaults, 8.7 k with shimmer and drift full,
9.1 k with three turns moving every block. 40 ms has the most hops a second (its hop is 14 blocks) and every hop
costs about the same (two transforms of 19.5 k each): the transforms alone are 2.8 k a block there. With the
device's 10-35 % the default grain's mean is about 7.2-8.9 k, the worst block about 16 k [I: device pending].

The hop's work by stage (`make -C tests/host/abyss prof`, cycles a hop, full wet, noise in):

| grain | scenario | coef | frame | rfft | input | drift | shimmer | tail | levels | synth | irfft | overlap-add | hop |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 40 ms | defaults | 155 | 2,012 | 19,476 | 8,336 | — | 2,257 | 5,530 | 1,011 | 3,738 | 18,996 | 4,949 | 66,460 |
| 40 ms | shimmer 1, drift 1200 | 1,226 | 2,012 | 19,479 | 8,290 | 7,388 | 2,248 | 5,380 | 1,011 | 3,542 | 19,188 | 5,188 | 74,952 |
| 64 ms | defaults | 155 | 3,043 | 19,028 | 8,892 | — | 2,257 | 5,810 | 1,011 | 3,754 | 18,997 | 8,137 | 71,084 |
| 80 ms | defaults | 155 | 3,535 | 18,518 | 9,448 | — | 2,257 | 6,381 | 1,011 | 3,754 | 19,057 | 10,570 | 74,686 |
| 80 ms | shimmer 1, drift 1200 | 1,226 | 3,440 | 18,518 | 9,140 | 7,806 | 2,842 | 5,814 | 1,011 | 3,644 | 19,124 | 10,704 | 83,269 |

A block's fixed part besides: controls 234, input (mono sum, two decimators, ring) 925, wet (ring reads, two
interpolators a side) 1,236, mix and display 760-785. The coefficients cost about 6.6 k in the hop after a control
moves (0.2 k when none did). The drift column is the hop it runs on (every other hop).

How it is spread: the hop's work is a list of stages (coefficients, frame, rfft, input, drift, shimmer, tail, levels,
synthesis, irfft, overlap-add), each resumable at any point. At the hop's first block the hop's total is estimated
from the measured cost of each item (`kCyc*` in `abyss.cc`) and the stages this hop will run (no frame or rfft while
the input is silent or frozen; drift and shimmer only when on), and each block runs that total / (blocks - 1) cycles
of it; the hop's last block finishes whatever is left. The estimate is the hop's own, never a previous hop's, so a
hop that starts after silence carries its full work spread over its own blocks (no spike when sound starts). A
transform runs in three calls (each call costs ~600 cycles of setup in the kernel; 15 calls made 26.6 k) started only
at a block's start; a block that spends past its share is paid back by the next ones (a credit kept within -2 and
+0.5 shares).

## Crash hunt (0.3)

Checked for the "won't load / crash" report; none of these is proven to be the device's fault, the device test will
tell:

- **A static constructor, found and fixed in 0.3's own work**: a namespace-scope `const` set by a call
  (`spec_job_units(10)`) compiles to a `.ctors` entry, which nothing runs in a plugin: the constant stayed 0 and the
  FFT never advanced (blocks of 49-65 k in the simulator). Now a literal formula; no object has `.ctors`.
  `tools/plugin/pack.py` does not refuse a `.ctors` section (a test plugin with one packed without a word): worth a
  check in pack.py (not changed here: outside abyss).
- **An unaligned store, found and fixed**: the halfband interpolator's assembly stores words, and its input buffer
  began at an odd halfword (exception 0x24 in the simulator). The history is now 10 samples so the input is 4-byte
  aligned (one sample more delay). 0.2's buffers happened to be aligned.
- **Stack**: render 32 bytes, Work 92, the passes 0 (no large locals); the screen's update 316 bytes, its horizon
  and history in `.bss` (1.7 KB), not on the GUI thread's stack.
- **Reads before the sliced clears finish**: the render passes the dry and reads nothing of the rings, tail or
  windows until the build is done (mode M_BUILD); the screen reads the display words only while `view->live` and the
  magic is set (init writes it before the first render), and a not-live view reads nothing of the state.
- **Divisions**: by a band's width only where it is above 1 (`inv_w`, built once), by W (never 0), and the window
  step; no division on the audio path's per-bin loops.
- **Table indexes at the extremes**: grain, interval and drift clamped as read (and checked at -5 / 9, -1 / 7, -100 /
  32767); the shimmer source written in whole groups into a padded buffer (`kNt + 5`), the kernels' read-ahead of two
  slots into two pads; the phase codebook circular.
- **Load**: 0.2 needed 54.8 KB of scratch a position; 0.3 needs 19.5 KB. If the core's scratch pool is shared with
  the other 15 plugins' positions, 0.2's size is a likely cause of a failed load or allocation [I: the pool's limit
  not checked here]. File 41 KB, 326 relocations.
- **0.2's cost**: means of 18-28 k and blocks up to 40 k in the simulator, 10-35 % more on the device: enough to
  overrun the audio interrupt with other FX running (the crackles), and its screen drew ~500 lines a frame (the
  sluggish UI).

## Tests

`make -C tests/host/abyss` (host, ~5 s: abyss_test and abyss_screen_check), `make -C tests/host/abyss sim` (+ the
Blackfin build in `bfin-elf-run`: the same script's digest equal to the host's, so the assembly gives the C's bits;
asm_lint; the cycle tables, ~10 min), `make -C tests/host/abyss prof` (the stage table).

Results (2026-11-30, 0.3), all checks passing:

- **Decay**: noise in, then silence; tone at the top (no damping in the band), no shimmer, full wet; RT60 from the
  slope of the output's level from -5 to -35 dB under its start. Within 1 % of the knob everywhere (target 15 %):

  | grain | decay knob | knob RT60 | measured |
  |---|---|---|---|
  | 64 ms | 0.30 | 0.80 s | 0.80 s (+0.9 %) |
  | 64 ms | 0.55 | 2.52 s | 2.54 s (+0.8 %) |
  | 64 ms | 0.80 | 7.96 s | 8.00 s (+0.4 %) |
  | 40 / 50 / 80 ms | 0.55 | 2.52 s | 2.52 / 2.53 / 2.53 s |

- **Level**, steady noise at full wet against the dry (target: in-band noise within 3 dB):

  | input | wet L / R | mono mean against one side |
  |---|---|---|
  | in-band noise (two one-poles at 1.5 kHz), defaults' decay | +1.71 / +1.78 dB | -3.03 dB |
  | the same, shimmer 0.3 | +2.04 / +2.11 dB | -3.03 dB |
  | decay 0.35 s | +1.74 / +1.81 dB | -3.03 dB |
  | decay 13 s | +1.69 / +1.75 dB | -3.04 dB |
  | grain 40 ms | +1.75 / +1.70 dB | -3.02 dB |
  | grain 80 ms | +1.70 / +1.79 dB | -3.01 dB |
  | white noise, the same both sides (reported) | -5.14 / -5.06 dB | -3.01 dB |
  | white noise, L and R independent (the mono sum halves it) | -8.17 / -8.11 dB | -3.01 dB |

- **Freeze**: held over 5.5 s (louder input playing for the first 2.5 s, then silence): level spread 0.10 dB;
  released, the tail falls 64 dB in 3 s (RT 2.5 s); the frozen flag published.
- **Grain changes** with noise playing (64 -> 40 -> 50 -> 80 -> 64 -> 80 -> 40 ms): pending 25-43 blocks
  (36-62 ms), the largest step between samples at most 1.05 x that of steady noise (no click), the level after the
  change within 0.4 dB.
- **Words**: each turn at both ends of its range and outside, grain 0..3 and -5 / 9, interval 0..2 and -1 / 7,
  drift 0 / 16384 / 32767 / -100, the latch with bit 1 set: read and clamped as declared, the grain built and shown.
- **Silence**: after a second of noise (RT 2.5 s), the output's last non-zero sample 3.10 s after the input stopped,
  idle from 3.13 s; a 5-block burst wakes it and a tail follows.
- **Slots**: positions 0, 1, 3, 4 at once (different signals, grains, settings, freezes), 1,500 blocks each: every
  block identical to the same position alone.
- **Scratch** (`tests/host/fx_scratch_host.cc`, dirty position buffers of the declared size, 3,000 blocks): slot 0
  beside slot 3, 0 blocks differ; a restart on a dirty buffer, 0 differ.
- **Screen**: the horizon hides a back frame behind a taller front one (1 line drawn, the crossing) and shows it
  behind a flat one (19 lines).
- **Screen calls** (`abyss_screen_check.cc`, its own recording stand-in for the core's screen calls, every node
  starting shown as the stock leaves a `display="none"` group): 858 updates over 6,000 blocks (sound and silence,
  freeze, a grain change, live and not live): the palette group hidden at every draw; 71,809 raster lines, every
  endpoint inside x 8..318, y 8..150 (drawn: x 22.0..303.0, y 19.7..136.0); lines a frame mean 83, most 133, and
  133 with random levels and every part up (ceiling 150, asserted).
- **Blackfin**: the simulator's digest of the script (every grain, shimmer, drift, freeze, silence to idle, a wake)
  equals the host's: abyss_bfin.S gives the C's bits. `tools/asm_lint.py`: 0 packets flagged.

## Gate plan (op1emu: the owner's, one run at a time)

1. NAND with abyss alone (`tools/make_nand.py --overlay` with `build/plugins/abyss.coop`), abyss selected at synth
   FX 1, a chord: a tail; the stats `plugins` line loaded 1 failed 0, `fscr_built 1`, no fault.
2. The five positions; fn + blue through the grains (pending shows, the tail restarts), white click (interval),
   fn + white (drift), orange click (freeze: the star, the tail holds).
3. The stats `cost` line (`fx1_plugin=`): emulator figures.
