# prism: a band-split spectral delay

coldsoldr's own coop effect (0.2, 2026-11-30), GPL-3.0-or-later with the OP-1 firmware permission; its half-rate path
(`halfband.h`, `halfband.cc`, `../shared/halfband_bfin.S`) is Clouds' half-band pair and Rings' soft limit (Emilie
Gillet, MIT: `LICENSE-MIT`). The list shows it as "prism". The approved design is the owner's spectral-screens mock
(2026-11): the control fit and screen C, "Sonar".

The signal is split into 24 bands and each band gets its own delay time and feedback. The time sets the base; shape
and pattern set how far the band times spread around it, and which way.

Signal path:
- The input's mono sum (L + R) / 2 goes through the half-band decimator to 22.05 kHz.
- An STFT on the shared kernel (`../shared/spectral`, `SPEC_FLAG_RADIX2`) analyses it: N 512 (23.2 ms), hop 256
  (11.6 ms), with sqrt-Hann (sine) windows both ways, which sum to unity at 50 % overlap.
- Bins 1 .. 256 form 24 log-spaced bands. The lowest ten are single bins (43 Hz each); the top band holds 53.
- Each band b has its own time d_b, a whole number of hops, and its own feedback fb_b:
  - `S(t) = X(t) + fb_b S(t - d_b)` is stored, requantised to int8 re / im with a fresh exponent per frame per band.
  - `Y(t) = S(t - r_b)` goes out, with r_b = max(0, d_b - 3).
  - The output tap is 3 hops shorter than the loop because the STFT itself delays by 3 hops (34.8 ms): the 512-sample
    frame, plus the hop its transforms are spread over. Echo k of a band then lands at exactly k d_b hops.
- Even bands go to the left and odd bands to the right (full width). Two inverse transforms, the synthesis window and
  overlap-add follow, then the half-band interpolator back to 44.1 kHz.
- Clouds' equal-power mix and soft limit blend in the dry signal, which is never resampled.
- Freeze writes no input and copies the stored frame d_b back, bytes and exponent, exactly: the repeats hold for ever.

**A §2.2 note.** The wet is made from L + R, as cs_hall's tank is. The dry keeps the full stereo input, so a voice's
placement survives in the dry; the wet's own width comes from the bands' alternating sides.

## Files

| File | What |
|---|---|
| `prism.cc` | the effect: controls, the hop's control and crossfades, the store, the scheduler, the mix, idle, the display words |
| `prism.h` | the state (in the position buffer), the display words, the band-time law shared with the screen |
| `prism_tables.h` | the bands, slot order, window, patterns, damping curve, divisions and screen angles; written by `gen_prism_tables.py` |
| `prism_screen.cc`, `prism.svg` | the screen (design C, Sonar); the SVG is written by `gen_prism_svg.py` |
| `halfband.h`, `halfband.cc` | cs_hall's half-rate path (decimator, interpolator, the soft-limit mix), copied unchanged but for the header |
| `../shared/spectral/*` | the FFT kernel, unchanged |

## The contract

| | Blue | Green | White | Orange |
|---|---|---|---|---|
| Turn | time | shape | feedback | mix |
| Click | sync (off / on, saved) | — | — | freeze (latch) |
| Shift + turn | time fine | shape fine | feedback fine | mix fine |
| Shift + click | — | — | — | — |
| fn + turn | — | pattern | damp | — |
| fn + click | — | — | — | — |
| Shift + fn + turn | — | — | damp fine | — |
| Shift + fn + click | — | — | — | — |

Shift + turn is the stock fine adjustment of each turn: no `shift_turn` is declared.

| id | name | action | word / bit | kind | default | what |
|---|---|---|---|---|---|---|
| (turn) | time | turn blue | `params[0]` | 64..14528 → Q15 | 19661 (0.6) | base delay 10 ms × 200^v (10 ms .. 2 s, log); with sync, one of 1/32, 1/16, 1/8T, 1/8, 1/4T, 1/4, 1/2, 1 bar of the tempo (4/4), the nearest of 8 steps across the turn |
| (turn) | shape | turn green | `params[1]` | 0..24576 → Q15 | 22938 (0.7, +0.4) | bipolar: band time = base × 2^(shape × pattern(b) × 2 octaves); the middle is no spread, the ends ±2 octaves in opposite directions |
| (turn) | feedback | turn white | `params[2]` | 0..22528 → Q15 | 18022 (0.55: 52 %) | 0 .. 95 % |
| (turn) | mix | turn orange | `params[3]` | 8192..32767 → Q15 | 14746 (0.45) | dry → wet, equal power (Clouds' crossfade) |
| sync | sync | blue click | word 5 | steps `off`, `on` (wraps) | off | the time follows the tempo (`coop_tempo_bpm_q16()`, read once a hop) |
| pattern | pattern | fn + green | word 6 | steps `ramp`, `arch`, `zigzag`, `random` (wraps) | ramp | how the times run across the bands; random is a fixed shuffle of 24 even steps (seed 0x9E3779B9) |
| damp | damp | fn + white; shift + fn + white fine | word 7 | continuous, `"fine": true` | 9830 (0.3) | high bands lose more each repeat: fb_b = feedback × (1 − damp × h(b)), h rising 0 .. 0.55 from the lowest band to the top (the approved design's curve) |
| freeze | freeze | orange click | bit 0 of `params[8]` | latch | off | repeats hold for ever, new input is not written; not saved, never randomised |

**Fixed, with no control:** 24 bands, no scatter, width full (even bands left, odd right), feedback tilt 0, level 0 dB,
±2 octaves of shape range, a 4-hop (46 ms) crossfade on a time change.

**What the times can and cannot do.**
- Band times are whole hops (11.6 ms), clamped to 10 ms .. 2.2 s and rounded: 1 .. 189 hops.
- The first echo cannot come before the STFT's own 3 hops (34.8 ms). A band set under 35 ms has its first echo at
  34.8 ms, and its repeats come every d_b after that.
- From 35 ms up, every echo is on its grid, so synced repeats land on the beat.
- A change of time, shape, pattern or tempo crossfades each band's two taps (the loop's and the output's) from the old
  frame to the new over 4 hops. While a knob turns, the crossfades follow one another.

**Randomise** (e6): sync, pattern and damp are randomisable, freeze never.

## The screen (design C, Sonar)

`prism_screen.cc` and `prism.svg` (5,815 bytes). The centre is at (160, 88). Time is the radius,
R(t) = 8 + lt(t) × 48, with lt(t) = log(t / 10 ms) / log(220).

| Part | Encoder | How it's drawn |
|---|---|---|
| 24 spokes, one per band | (body tone 45404F) | still art in the SVG |
| the ring at the base time | blue (time; sync) | raster, 40 segments |
| the closed outline joining each band's first echo | green (shape; fn + green pattern) | raster, 24 segments |
| a tangential tick on each repeat k ≥ 2, half-length 1.5 + amp × 2.5 with amp = fb_b^(k−1) | white (feedback; fn + white damp) | raster; drawn while amp ≥ 0.06 and k t ≤ 2.2 s, at most k = 14 (the mock's limits) |
| a ring expanding from the last input onset; pencil dots (radius 2.5) on the echoes it is passing (within 180 ms) | pencil DFD9FF | raster ring; 24 dots in the SVG (`e0..e23`, one per band), moved by the code |
| the centre ring, radius 2.5 + mix × 3.5 | orange (mix) | raster, 10 segments |
| the filled centre dot | orange click (freeze) | `frz` in the SVG |

- **Inputs.** The render publishes display words at the start of the state (`prism.h` Display): the band times and
  feedbacks, the base time, the decoded controls, the freeze / clearing / idle flags and an onset counter. The screen
  reads them through `view->state` while `view->live`.
- **Time since the last onset** is the screen's own, from the counter's changes and dt (per slot).
- **Onsets** come from a peak-against-slow-average detector on the 22.05 kHz mono input, with a 70 ms refractory
  time.
- **Not live** (before the effect starts at the position, or while it clears): the same picture from `view->knobs`,
  `view->words` and `view->latches` through the render's own band-time law (`prism.h` BaseLog2, BandHops), with no onset ring.
- **fn held:** the blue and orange rings and the onset ring dim to the body tone; the outline and the ticks (the fn
  layer's pattern and damp) stay lit.
- **Host check** (`tests/host/prism`, recording stand-ins for the screen calls): about 225 raster lines a frame at the
  defaults, every point on the canvas, and the outer radius 56. The worst case (24 bands × 13 ticks, at 95 % feedback
  and short times) is about 390 lines a frame. The GUI thread's cost for that is not measured [I]: check it in the
  gate.

## Memory, L1, cost

- **Scratch:** `State` is 110,240 bytes (0.2: + the full hop's work); plugin.json declares `"scratch": 110272`.
  - The store is 190 frames × (512 mantissa bytes + 24 exponents): 101,840 bytes.
  - Then the input ring (1 KB), head / tail (2 KB), three transform buffers (3 KB), the band temporary (424 bytes),
    the half-rate path and the control state.
  - `.bss` 181 bytes: the five state pointers and the screen's per-slot onset timers and node table.
- **init is cheap:** it resets the control state, binds the buffer and arms a clear of 7,632 bytes (the input ring,
  the wet, and every band exponent set to "silent"). The renders do the clear at 4 KB a block, 2 blocks (2.9 ms) dry
  with the wet muted. The mantissas are never cleared: a silent exponent means they are not read.
- **File:** 35,260 bytes; `.text` 15,544 and `.rodata` 11,144 (the kernel's tables are 9,616 of it).
  - Imports: `coop_fx_scratch`, `coop_tempo_bpm_q16` (e10) and the e9 screen calls.
  - asm: no new assembly. `tools/asm_lint.py` on the two shared kernel files: 0 packets flagged.
- **L1:** none (effects have no L1 lease yet).
- **Cycles, simulator** (`make -C tests/host/prism sim`): the whole `render()` in `bfin-elf-run`, mean / max a block
  over 512 blocks (64 hops), noise in. Steady cases are measured after a fill of noise; the transitions from the first
  block of noise, so the first echoes come back inside the window (2,048 blocks for the 1.6 s case).

| Setting | 0.2 mean | 0.2 max | 0.1 mean / max |
|---|---|---|---|
| defaults (time 0.6, shape 0.7, feedback 0.55, mix 0.45, ramp) | 18,618 | 22,542 | 18,627 / 20,575 |
| feedback 95 %, shape +1, random | 18,685 | 22,599 | 18,632 / 20,639 |
| time 1.6 s, shape −1, arch | 17,781 | 21,374 | 17,705 / 19,431 |
| frozen | 16,218 | 21,368 | 16,415 / 20,849 |
| sync, with time, shape and the tempo moving every hop (all 24 bands crossfading all the time) | 20,713 | 24,712 | 20,720 / 24,472 |
| idle (the store and the input silent) | 1,061 | 2,245 | 1,061 / 2,245 |
| **transition:** idle, then noise | 17,405 | 22,542 | 17.4 k / 45,179 (the gate's) |
| **transition:** 40 blocks of silence (not idle), then noise | 17,514 | 22,536 | 44.7 k (the gate's) |
| **transition:** quiet noise (±3 LSB), then noise | 18,337 | 22,536 | |
| **transition:** idle, then noise, feedback 95 %, time 1.6 s (2,048 blocks) | 16,923 | 22,619 | |

op1emu (the gate, 0.1): `fx1_plugin` max 39,574, `s2_master` max 39,164 — the transition spike below, fixed in 0.2.

- **What a hop costs**, simulator, at the defaults (`-DPRISM_PROFILE`):
  - the forward transform 13.9 k;
  - storing the bands 23.7 k, and reading them out 9.7 k;
  - the two inverse transforms 14.3 k and 14.7 k;
  - the window 3.1 k, the overlap-add 9.4 k, the hop's control 1.3 k;
  - and every block: the input stage 1.2 k, the half-rate mix 4.5 k (Clouds' soft-limit mix is 24 cycles a sample),
    the display words 0.2 k.
- **Even blocks: the scheduler.**
  - Each block adds a credit and the work runs while there is credit; block 7 finishes the rest.
  - Work is charged what it really took (the CYCLES register on the Blackfin), so the spread follows the device's own
    costs.
  - The credit a block is a hop's work over 8, the larger of the hop before's and a full hop's. A full hop is the
    latest that ran both inverse transforms (a peak that decays by 1/64 a full hop), and never under 100 k.
  - **0.1 budgeted from the hop before alone.** While the wet was silent its inverses were skipped and the target fell.
    The hop where the first echoes came back, a band time after sound started again, then left both inverses to block
    7: 45 k in the simulator, 39.6 k in op1emu.
  - The steady max rises by about 2 k: the work now goes earlier, as a full hop's share, and the late blocks are
    lighter.
  - The slicing never changes the result: a frame always finishes in its hop (the digest, idle and every host test are
    unchanged).
- **Expect the device 10-35 % above these figures.** Device: pending.

## Tests (`tests/host/prism`)

```
wsl -e bash -lc 'cd /mnt/i/GitHub/coldsoldr/co-op/firmware && make -C tests/host/prism'       # host, ~10 s
wsl -e bash -lc 'cd /mnt/i/GitHub/coldsoldr/co-op/firmware && make -C tests/host/prism sim'   # + simulator, ~1 min
```

- `prism_tables.h` and `prism.svg` are what the generators write. The controls in `plugin.json` are what `prism.cc`
  reads (`check_controls.py`).
- **Band times from tone bursts** at each band's centre bin, 6 settings (every pattern, both signs of shape, sync at
  133.5 BPM): every first echo within a hop of its band's time. Worst −192 samples at 44.1 kHz (4.4 ms); mean offset
  −13 .. +20 samples.
- **The law:** 58,752 published band times (every pattern, 17 shapes, 9 times, sync at 3 tempos) against the formula
  in doubles. 0 are off by more than a hop; 38 sit at a rounding edge (the fixed-point log / exp).
- **Feedback a repeat:** echo 2 / 1 and 3 / 2 per band against fb_b. At damp 0, within 0.16 dB of −6.02 dB. At damp 1,
  within 0.39 dB (band 0 −6.02, band 12 −8.96, band 23 −12.96 dB).
- **95 % feedback** under 8 s of loud noise: no growth. The tail decays 0.448 dB a repeat (0.95 × 32767 / 32768 is
  0.446 dB), reaches exact zeros 4.4 s after the input stops (time 23 ms) or 53 s after (0.2 s spread), then stays at
  zero for a minute, idle.
- **Freeze:** a minute frozen with noise still coming in. The level holds within 0.04 dB. The store is the same bytes
  as a copy given silence (no input write), and the output is exactly periodic (d hops).
- **Silence:** feedback 58 %: exact zeros 5.4 s after the input, then idle.
- **Sync:** 1/8 at 120 BPM is 22 hops (255 ms); at 90 it is 29 hops (337 ms) one hop after the change, and the echo
  lands at 337.4 ms. A 3 s glide from 120 to 150 BPM moves the times 10 times.
- **Time changes:** 104 jumps of time and shape under a tone at feedback 50 %. The largest second difference of the
  output is 89, against 120 steady: no click.
- **Control words:** every turn word across its range and beyond, sync, pattern, damp and the freeze bit, through the
  published words. 0 mismatches.
- **Mono mean against stereo** (L = R noise, full wet): −2.81 dB (no spread), −3.01 dB (shape +1), −3.00 dB (random).
- **Slots and scratch:** 5 slots interleaved: 0 blocks differ from each alone. `coop_fx_scratch_check` passes:
  0 / 0.
- **The screen** against recording stand-ins (not live, live after a hit, frozen).
- **Idle:** in lockstep with a build that never idles (`-DPRISM_NO_IDLE`), 24,000 blocks of notes, long silences and
  controls moving: bit-identical, with 4,984 blocks idle.
- **Simulator:** the Blackfin build with its assembly against the host's C, 6,000 blocks of a moving scenario:
  bit-identical. Then the cycle table above.

## Not done / open

- **Device and op1emu gates: pending** (the owner runs them).
- **The time turn's 10 ms floor is nominal.** The first echo is at 34.8 ms at the earliest (above).
- **The display readouts use the core's popup.** The core has no `format` field yet, so time shows as a percentage,
  not ms or a division; sync shows `off` / `on`.
- **The mix is Clouds' soft-limit stage** (4.5 k a block), kept for the same sound as cs_hall and cs_plate. A plain
  saturating mix would save about 2.5 k a block.
