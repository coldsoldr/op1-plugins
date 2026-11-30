# abyss: a spectral reverb for coop

A reverb whose tail is not a network of delay lines but a spectrum: the energy the input leaves at each frequency is
held per FFT bin, decays at a rate set per band, climbs by a musical interval (shimmer), wanders in pitch (drift),
and is played back every hop with fresh random phases, a different set for each side. Long tails stay smooth and
diffuse with no metallic ring, freeze holds a chord's colour indefinitely, and shimmer turns a tail into rising
octaves or fifths. coop's own plugin (no port), GPL-3.0-or-later with the OP-1 firmware permission; the list shows
it as "abyss".

Inspired by Geraint Luff's Atlantis reverb (algorithm description only).

Versions: 0.1 (2026-11-30, op1emu gate clean: five positions, every control word, worst block 38.1 k); 0.2
(2026-11-30) the screen hides its palette group itself (a stray pixel at the top left in 0.1, "Screen" below); the
audio is unchanged (the same digest, host and simulator).

No line of Atlantis' code was read (its licence is unchecked): abyss is written from the description in the owner's
brief. It uses the shared FFT kernel `../shared/spectral` (coldsoldr) and the half-rate path's halfband filters
`../shared/halfband_bfin.S` (Clouds, Emilie Gillet, MIT), as cs_hall does.

## Signal path

```
L, R (44.1 kHz) --mean--> halfband 2:1 --> input ring (22.05 kHz)
                                              |
            every hop = grain / 4, spread evenly over the hop's blocks:
            Hann window -> rfft -> input pass -> [drift pass] -> [shimmer pass] -> tail pass -> levels
                -> synthesis pass (two random-phase spectra) -> irfft L, irfft R -> Hann x gain -> overlap-add
                                              |
                              output ring (22.05 kHz, L and R)
                                              |
                       halfband 1:2 --> equal-power mix with the dry L, R (untouched, 44.1 kHz)
```

- **Rate.** The mean of L and R, decimated to 22.05 kHz (the wet band ends at 11 kHz). The dry path is the input
  itself, scaled only by the mix.
- **Grains.** 50 / 64 / 80 / 100 ms (fn + blue). The window W and hop W / 4 are whole half-rate blocks:

  | grain | W (samples, ms) | hop (samples, blocks of 64 at 44.1 kHz) | FFT N |
  |---|---|---|---|
  | 50 ms | 1152, 52.2 ms | 288, 9 | 2048 |
  | 64 ms | 1408, 63.9 ms | 352, 11 | 2048 |
  | 80 ms (default) | 1792, 81.3 ms | 448, 14 | 2048 |
  | 100 ms | 2176, 98.7 ms | 544, 17 | 4096 |

  Periodic Hann analysis and synthesis windows at a hop of W / 4 (their squares sum to a constant 1.5).
- **Latency.** The frame is taken at a hop's first block and its result added by the hop's last: the wet starts one
  hop plus the window after the input (a reverb's pre-delay of 60-125 ms).
- **The tail** (per natural bin k, 14-bit magnitudes E16 with a block exponent: E = E16 x 2^e):
  `E_new[k] = (E[k] x g1 + E[k / ratio] x g2 + rounding) >> shift + |X[k]| x c` (the shimmer term read between
  bins, the drift reading E at k's moved position). Per band (45 log bands, 5 an octave):
  - g = 2^(-log2(1000) hop / RT60) with RT60 from the decay turn, falling above the tone corner as
    RT60 / (1 + 3 octaves above it);
  - c = (1 - g) h(1 - g): h corrects for averaging Rayleigh-distributed magnitudes, so steady noise gives
    E[E^2] = E[|X|^2] at every decay (the wet level does not grow with the decay); times the low cut (12 dB an
    octave under 100 Hz);
  - shimmer moves a fraction s a hop (a rate 0.5 (8^v - 1) a second, up to 3.5 / s) from each bin to its interval
    above, arriving at 0.9 s; g is raised by 1 / (1 - 0.1 s) so a flat tail still decays at g (the RT60 holds with
    shimmer on);
  - freeze: g1 = 1 (exactly: 32767 with rounding on 14-bit values), no input, no shimmer.
  - Rounding: the input term always; the tail term while the input plays (or in a hold). A tail with no input
    truncates, so it always reaches zero: no stuck tail.
  - The exponent follows the tail and the input's bound each hop (the frames' block exponents are brought to the
    tail's scale before they are added).
- **Drift** (0-1200 cents/s): each band's offset walks (a random walk of its velocity, at most the drift speed),
  bounded to +-50 cents; each hop the tail is read at its bins moved by the change in offset (linear between band
  edges), so energy smears up and down in pitch, the older the further.
- **Resynthesis.** Each bin at the tail's magnitude and a random phase, a different one for each side, from a
  1024-phase codebook (`abyss_tables.c`) walked from a random start with a random odd step, per hop and side: one
  load a slot, independent phases. Two irffts (fused passes), then the synthesis window times the gain
  G = 4/3 sqrt(N / W) x 1.19, and the overlap-add (saturating) into the output ring.
- **Idle.** When the tail's loudest bin is under N / 64 (below 0.1 LSB as a sine) and the input frame is silent, the
  hop is skipped; after six such hops (every frame read, the interpolator flushed) the render stops and passes the
  silent input as it came (593 cycles a block). The first block with input wakes it and starts a hop.
- **Grain change.** The old tail fades out over 4 blocks (128 half-rate samples), the grain is rebuilt in 8 blocks
  (windows, bit-reversal map, rings: no block over 15 k), the input ring is kept, the tail starts fresh; the screen
  shows pending until the new grain's first output (17-27 blocks, 25-40 ms).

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
| (turn) | tone | turn green | `params[1]` | 0..24576 → Q15 | 19661 (0.6) | high damping corner 1.5-16 kHz, log (above 11 kHz: none) |
| (turn) | shimmer | turn white | `params[2]` | 0..22528 → Q15 | 9830 (0.3) | how fast energy climbs by the interval, 0-100 % |
| (turn) | mix | turn orange | `params[3]` | 8192..32767 → Q15 | 14746 (0.45) | dry → wet, equal power |
| grain | grain | fn + blue | word 5 | steps `50 ms`, `64 ms`, `80 ms`, `100 ms` | 2 (80 ms) | the FFT grain; a change rebuilds (pending on screen) |
| interval | interval | white click | word 6 | steps `oct`, `5th`, `oct+5`, wrap | 0 (oct) | shimmer ratio 2, 1.5, 3 |
| drift | drift | fn + white, fine on shift + fn + white | word 7 | continuous, `"fine": true` | 0 | 0-1200 cents/s |
| freeze | freeze | orange click | bit 0 of `params[8]` | latch | off | the tail holds: no decay, no input, no shimmer |

The turns are mapped from the filter type's range units to Q15 as cs_hall does (one divide, only for a word that
moved). Words are clamped as read (grain 0..3, interval 0..2, drift 0..32767).

**Fixed (no control):** low cut 100 Hz (12 dB an octave) on the wet input; width full (independent random phases L
and R); release 0.3 s: **not built as a stage** (open for the owner: abyss has no envelope or squash for a release
to act on; a freeze lets go at once into the decay the turn sets, and a grain change fades the old tail over
2.9 ms); no squash (no limiter or compressor in the wet; the overlap-add and the mix only
saturate); level 0 dB (G above: unity power through the resynthesis, +1.5 dB for the band the half-rate path
drops, "Level" below).

## Screen (e9): design A, "Waterfall"

The owner's design A of 2026-11-30 (`spectral-screens.html`, `revA`): `abyss_screen.cc`, `abyss.svg` (from
`gen_abyss_svg.py`).

| Part | Encoder | What moves it |
|---|---|---|
| the waterfall: the tail's 45 band levels (0 at -60 dB re a full-scale noise band), newest at the front, history frames (one every 100 ms) stepped 4.2 / -4.6 units back | blue (decay) | the frame count, 3 + decay x 10; the back frame blue, the ones between dark blue 283866, the front one pencil DFD9FF at width 2 |
| the damping envelope over the front frame | green (tone) | drops above the tone corner (and below the 100 Hz low cut) |
| shimmer hops: an arc from a band up by the interval, a white dot (r 2.5) riding it over 0.7 s | white (shimmer, interval click) | up to 5 hops a second at full shimmer, from a band picked by its level; 5 / 3 / 8 bands for oct / 5th / oct+5 |
| the mix gauge, x 300, y 136 → 40 | orange (mix) | dark orange track, orange bar and tick |
| the freeze star at (286, 24) | orange click | shown while the latch is on; the history stops stepping |
| the pending mark (three dark-blue dots, a blue one stepping across) | fn + blue (grain) | while a grain change rebuilds (the render's flag), and at least 0.4 s after a change is seen |

- **Lines only, hidden lines removed**: the frames are drawn front to back with a floating horizon (per screen
  column, Q4): a frame is drawn only where it is above everything in front of it, cut where it crosses. No fills:
  the design's black occluders are replaced by the horizon.
- **Raster lines** (`coop_scr_line`) for everything that moves; the SVG holds a palette (the colours the code draws
  with), the four hop dots and the pending mark. About 500 lines a frame with every frame up (13 frames).
- **Every group the SVG marks `display="none"` is hidden by the code** (`coop_scr_visible`), the palette before every
  draw: the stock draws such a group anyway. 0.1 left it to the attribute, and the seven palette lines ((0, 0) to
  (1, 0)) blended into one pixel at the screen's top left, RGB565 (16, 11, 7) (op1emu gate, 2026-11-30;
  `I:\op1emu-tmp\gate\abyss_select-20261130-122341`). cs_hall's single palette line does the same in its orange
  (181, 40, 57) in the gate screenshots of its screen (`det_fx_switch_*_fx_switch_end.png`). The hop dots and the
  pending mark were always set by the code every frame.
- **Display words** (`abyss.h` AbyssDisplay, 64 bytes at offset 0 of the position buffer): magic, a sequence number
  (once a hop), flags (pending, frozen, idle), the grain, 45 band levels as bytes. The screen reads them only while
  `view->live`, keeps its own history (one slot at a time: reset when the slot changes) and, when not live, draws
  the same picture at rest (every frame flat, the envelope, the gauge).
- Text: none at rest; the core's popup names each control and value.

## Memory, cost

- **Scratch** (plugin.json `"scratch"`): 54,816 bytes (the State is 54,784 on the Blackfin): the FFT buffers 2 x 8 KB
  (the left spectrum and frame reuse the input's), the tail 2 x 4 KB, the input ring 8 KB, the output ring
  2 x 5.4 KB, the windows 2 x 2.2 KB, the bit-reversal map 4 KB, the bands' state and the display words. `.bss`:
  the five pointers and the screen's own state (2.3 KB: its history and horizon). init is ~40 stores; the rings,
  tail and windows are cleared and built over the first 8 renders (dry passes, the wet silent).
- **File** 38,572 bytes (0.2; 0.1: 38,380): `.text` 18,812 (the per-block code: render 2.5 KB, the hop's work 5.7 KB with every pass,
  the kernels' 0.3 KB, the shared FFT kernel's C job 2.4 KB and the running assembly variant; the screen and the
  build are not on the audio path), `.rodata` 14,476 (the FFT kernel's tables 9.6 KB, the phase codebook 4 KB).
- **FFT mode: the fused passes (the kernel's default), not `SPEC_FLAG_RADIX2`.** The tail is noise with random
  phases: the fused passes' 55-60 dB (README of `shared/spectral`) is far under it and moves with it, and RADIX2
  would cost about 20 % more of the hop's biggest item (three transforms: 98 k of the hop at N = 2048).
- **Cycles**, the whole render in `bfin-elf-run` (`make -C tests/host/abyss sim`): see "Cost" below. Device figures:
  pending (the device runs 10-35 % above the simulator; the tail and spectra are in SDRAM).

## Cost

The whole render, cycles a block in `bfin-elf-run` (`make -C tests/host/abyss sim`, 2026-11-30; full wet, mono noise
in unless said; 12 hops a scenario; the transitions at every block of a hop, at every grain, through four hops):

| scenario | grain | mean | max |
|---|---|---|---|
| defaults (shimmer 0.3, no drift) | 50 ms | 24,310 | 30,414 |
| shimmer 1.0 and drift 1200 c/s | 50 ms | 27,546 | 35,430 |
| decay, tone, shimmer turning every block | 50 ms | 26,032 | 34,406 |
| frozen, drift 1200 c/s | 50 ms | 20,000 | 34,406 |
| the tail alone (silence in) | 50 ms | 19,977 | 29,406 |
| defaults | 64 ms | 21,043 | 26,261 |
| shimmer 1.0 and drift 1200 c/s | 64 ms | 23,691 | 31,506 |
| decay, tone, shimmer turning every block | 64 ms | 22,503 | 27,512 |
| frozen, drift 1200 c/s | 64 ms | 17,638 | 31,042 |
| the tail alone | 64 ms | 17,507 | 26,273 |
| defaults | 80 ms | 17,975 | 23,813 |
| shimmer 1.0 and drift 1200 c/s | 80 ms | 20,019 | 25,844 |
| decay, tone, shimmer turning every block | 80 ms | 19,225 | 24,434 |
| frozen, drift 1200 c/s | 80 ms | 15,221 | 24,662 |
| the tail alone | 80 ms | 15,103 | 23,825 |
| defaults | 100 ms | 24,556 | 34,217 |
| shimmer 1.0 and drift 1200 c/s | 100 ms | 27,596 | 38,076 |
| decay, tone, shimmer turning every block | 100 ms | 25,597 | 35,564 |
| frozen, drift 1200 c/s | 100 ms | 20,179 | 38,072 |
| the tail alone | 100 ms | 20,098 | 34,229 |
| grain changes (fade, rebuild, the new grain) | all | 21,044 | 40,061 |
| silence -> noise (the tail still sounding) | all | 21,674 | 34,216 |
| idle -> noise | all | 22,200 | 34,216 |
| quiet tail (-60 dB in) -> loud input | all | 22,177 | 34,216 |
| freeze on, noise playing | all | 16,062 | 34,216 |
| freeze off, noise playing | all | 20,269 | 34,940 |
| idle (silence in, the tail gone) | 80 ms | 597 | 597 |

Every block under 41 k, every mean under 28 k. With the device's 10-35 % the worst mean is about 37 k and the worst
block about 54 k [I: device pending]. The heaviest blocks are the grain change's (the old hop's last block plus the
fade) and, at 100 ms, the hop's last block with drift on.

The hop's work by stage (`make -C tests/host/abyss prof`, cycles a hop, full wet, noise in):

| grain | scenario | coef | frame | rfft | input | drift | shimmer | tail | levels | synth | irfft L | irfft R | overlap-add | hop |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 50 ms | defaults | 170 | 10,257 | 31,974 | 22,257 | — | 7,365 | 12,514 | 4,174 | 8,493 | 32,643 | 32,895 | 15,287 | 178,029 |
| 50 ms | shimmer 1, drift 1200 | 3,088 | 10,257 | 31,491 | 22,717 | 23,751 | 6,973 | 12,775 | 4,174 | 8,473 | 32,632 | 32,485 | 15,287 | 204,103 |
| 80 ms | defaults | 170 | 9,299 | 31,808 | 22,732 | — | 8,202 | 13,018 | 4,174 | 8,964 | 33,237 | 33,254 | 23,969 | 188,827 |
| 100 ms | defaults | 170 | 20,508 | 63,923 | 40,924 | — | 11,927 | 20,519 | 4,143 | 17,283 | 66,589 | 66,541 | 28,968 | 341,495 |
| 100 ms | shimmer 1, drift 1200 | 3,100 | 20,508 | 64,287 | 40,679 | 44,747 | 10,698 | 20,517 | 4,143 | 17,283 | 66,139 | 65,562 | 28,968 | 386,631 |

A block's fixed part besides: controls 233, input (mono, decimate, ring) 983, wet (ring read, two interpolators)
890, mix and display 1,670. The coefficients cost 11 k in the hop after a control moves (0.2 k when none did; 3.1 k
while drift walks). The three FFTs are half the hop: the plugin's own passes are about 9 (synthesis), 12 (tail), 22
(input), 7-8 (shimmer) and 23 (drift, C) cycles a bin.

How it is spread: the hop's work is a list of stages (coefficients, frame, rfft, input, drift, shimmer, tail, levels,
synthesis, two irffts, overlap-add), each resumable at any point. At the hop's first block the hop's total is
estimated from the measured cost of each item (`kCyc*` in `abyss.cc`) and the stages that will run (no frame or rfft
while the input is silent or frozen; drift and shimmer only when on), and each block runs that total / (blocks - 1)
cycles of it; the hop's last block finishes whatever is left. The estimate is the hop's own, never a previous hop's,
so a hop that starts after silence carries its full work spread over its own blocks.

## Tests

`make -C tests/host/abyss` (host, ~5 s: abyss_test and abyss_screen_check), `make -C tests/host/abyss sim` (+ the Blackfin build in `bfin-elf-run`: the
same script's digest equal to the host's, so the assembly gives the C's bits; asm_lint; the cycle tables, ~10 min),
`make -C tests/host/abyss prof` (the stage table).

Results (2026-11-30), all checks passing:

- **Decay**: noise in, then silence; tone at the top (no damping in the band), no shimmer, full wet; RT60 from the
  slope of the output's level from -5 to -35 dB under its start. Within 1 % of the knob everywhere (target 15 %):

  | grain | decay knob | knob RT60 | measured |
  |---|---|---|---|
  | 80 ms | 0.30 | 0.80 s | 0.80 s (+0.1 %) |
  | 80 ms | 0.55 | 2.52 s | 2.53 s (+0.6 %) |
  | 80 ms | 0.80 | 7.96 s | 7.97 s (+0.1 %) |
  | 50 / 64 / 100 ms | 0.55 | 2.52 s | 2.51 / 2.52 / 2.50 s |

- **Level**, steady noise at full wet against the dry (target: white noise within 3 dB):

  | input | wet L / R |
  |---|---|
  | white noise, the same both sides, defaults' decay | -2.37 / -2.34 dB |
  | the same, shimmer 0.3 | -2.35 / -2.33 dB |
  | decay 0.35 s / 13 s | -2.27 / -2.40 dB |
  | grain 50 ms / 100 ms | -2.66 / -2.79 dB |
  | white noise, L and R independent (not checked: the mono sum halves it) | -5.38 / -5.36 dB |
  | noise low-passed (two one-poles at 3 kHz) | +1.22 / +1.28 dB |

  The wet path is band-limited to 11 kHz, so white noise loses 3.5 dB at the decimator before the tail sees it; the
  synthesis gain carries +1.5 dB to split the difference: white noise -2.4 dB, program in the band +1.2 dB.
- **Mono positions**: the mean of the two random-phase sides against one side: -2.98 .. -3.02 dB in every case
  (independent phases: half the power, as expected).
- **Freeze**: held over 5.5 s (louder input playing for the first 2.5 s, then silence): level spread 0.13 dB;
  released, the tail falls 64 dB in 3 s (RT 2.5 s); the frozen flag published.
- **Grain changes** with noise playing (80 -> 50 -> 64 -> 100 -> 80 -> 100 -> 50 ms): pending 17-27 blocks
  (25-39 ms), the largest step between samples at most 1.2 x that of steady noise (no click), no sample past 10.9 k,
  the level after the change within 0.7 dB.
- **Words**: each turn at both ends of its range and outside, grain 0..3 and -5 / 9, interval 0..2 and -1 / 7,
  drift 0 / 16384 / 32767 / -100, the latch with bit 1 set: read and clamped as declared, the grain built and shown.
- **Silence**: after a second of noise (RT 2.5 s), the output's last non-zero sample 3.08 s after the input stopped,
  idle from 3.10 s; a 5-block burst wakes it and a tail follows.
- **Slots**: positions 0, 1, 3, 4 at once (different signals, grains, settings, freezes), 1,500 blocks each: every
  block identical to the same position alone.
- **Scratch** (`tests/host/fx_scratch_host.cc`, dirty 54,816-byte buffers, 3,000 blocks): slot 0 beside slot 3,
  0 blocks differ; a restart on a dirty buffer, 0 differ.
- **Screen**: the horizon hides a back frame behind a taller front one (1 line drawn, the crossing) and shows it all
  behind a flat one (44 lines).
- **Screen calls** (0.2, `abyss_screen_check.cc`, its own recording stand-in for the core's screen calls, every node
  starting shown as the stock leaves a `display="none"` group): 858 updates over 6,000 blocks (sound and silence,
  freeze, a grain change, live and not live): the palette group hidden at every draw; 365,017 raster lines, every
  endpoint inside x 8..318, y 8..150 (drawn: x 22.0..316.6, y 19.7..136.0). With the hide taken out the check fails
  at all 858 draws.
- **Blackfin**: the simulator's digest of the script (every grain, shimmer, drift, freeze, silence to idle, a wake)
  equals the host's: abyss_bfin.S gives the C's bits. `tools/asm_lint.py`: 0 packets flagged.

## Gate plan (op1emu: the owner's, one run at a time)

1. NAND with abyss alone (`tools/make_nand.py --overlay` with `build/plugins/abyss.coop`), abyss selected at synth
   FX 1, a chord: a tail; the stats `plugins` line loaded 1 failed 0, `fscr_built 1`, no fault.
2. The five positions; fn + blue through the grains (pending shows, the tail restarts), white click (interval),
   fn + white (drift), orange click (freeze: the star, the tail holds).
3. The stats `cost` line (`fx1_plugin=`): emulator figures.
