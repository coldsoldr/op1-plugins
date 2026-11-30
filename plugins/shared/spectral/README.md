# spectral: the shared FFT kernel

Fixed-point real FFT / inverse real FFT for coop's spectral effects (abyss, prism) on the OP-1's BF524: N = 256 .. 4096,
in place on int16 with block floating point, resumable a slice at a time so one transform can be spread over many audio
blocks. Blackfin assembly for the passes, bit-identical to a portable C reference.

Copyright (C) 2026 coldsoldr. GPL-3.0-or-later with the OP-1 firmware permission. All code here is original; nothing
is copied from CMSIS-DSP or any other library (none was consulted for code).

| File | What |
|---|---|
| `spectral.h` | the API, formats, the job struct, the helpers |
| `spectral.c` | the C reference (the definition of every bit), the job, the helpers; the host / Opus build uses it as is |
| `spectral_bfin.S` | the passes in Blackfin assembly (used on `__bfin__` unless `SPEC_NO_ASM`); passes `tools/asm_lint.py` |
| `spectral_tables.c` | the constant tables, generated: do not edit |
| `gen_spectral_tables.py` | writes `spectral_tables.c` (stdlib, Python 3.8): `python3 gen_spectral_tables.py > spectral_tables.c` |

A plugin lists `../shared/spectral/spectral.c`, `../shared/spectral/spectral_tables.c` and
`../shared/spectral/spectral_bfin.S` in plugin.json `"sources"` and includes `"../shared/spectral/spectral.h"` (plain C
with `extern "C"`, so a C++ plugin includes it directly). Tests: `tests/host/spectral` (below).

## API

```c
/* the resumable job: all state in the caller's SpecJob (24 bytes) */
void     spec_job_start(SpecJob *job, int16_t *data, int log2n, int inverse, int32_t exp_in);
int      spec_job_run(SpecJob *job, uint32_t units);        /* 1 when the job is complete */
int      spec_job_done(const SpecJob *job);
uint32_t spec_job_units(int log2n);                          /* (2 log2n + 3) * N / 8, either direction */
uint32_t spec_job_pass_units(const SpecJob *job);            /* units left in the current pass */
/* job->flags (set after spec_job_start, before the first run): SPEC_FLAG_RADIX2 = no fused passes */
/* job->exponent: the result's exponent once done */

/* one-shot wrappers */
int32_t spec_rfft(int16_t *data, int log2n, int flags);                  /* returns the spectrum's exponent */
int32_t spec_irfft(int16_t *data, int log2n, int32_t exp_in, int flags); /* returns the output's exponent */

/* formats */
uint32_t spec_bin_of_slot(uint32_t p, int log2n);            /* the bin in slot p (bit reversal, its own inverse) */
void     spec_reorder(int16_t *data, int log2n);              /* bit-reversed <-> natural slot order (C, slow) */
void     spec_to_int16(int16_t *x, int32_t n, int32_t shift); /* x * 2^shift, rounded, saturated, in place */

/* helpers, all integer */
int16_t  spec_sin_q15(uint16_t phase);                       /* Q15 sin, 65536 = a turn, interpolated, <= 1 LSB */
uint32_t spec_cos_sin(uint16_t phase);                       /* cos in the low half, sin in the high half */
uint32_t spec_isqrt32(uint32_t x);                           /* floor(sqrt(x)), exact */
uint32_t spec_mag(int16_t re, int16_t im);                   /* floor(|re + i im|) */
int32_t  spec_log2_q16(uint32_t x);                          /* log2(x), Q16.16, error < 2.5e-5 */
uint32_t spec_exp2_q16(int32_t x);                           /* 2^(x / 65536), Q16.16, error < 2e-5 relative */
uint32_t spec_rand(uint32_t *state);                         /* xorshift32 */
int      spec_clz32(uint32_t x);
```

## Formats

**Input of the forward / output of the inverse:** `int16_t data[N]`, natural order, **4-byte aligned**. The transform
only reads and writes inside it; there is no other scratch.

**Spectrum** (output of the forward / input of the inverse), in the same buffer: N/2 *slots* of two int16, re at the
even index, im at the odd one (one 32-bit word: re low, im high).

- slot 0: re = X[0] (DC), im = X[N/2] (Nyquist), both real;
- slot p, 1 <= p < N/2: X[k], **k = spec_bin_of_slot(p, log2n)** = p bit-reversed over log2n - 1 bits (slot 1 holds
  X[N/4]). Bins N/2+1 .. N-1 are the conjugates of N/2-1 .. 1 and are not stored.

The bit-reversed order is what the transform produces without a reordering pass (there is none, in either
direction). Per-bin work does not care: build per-bin tables (decay factors, delay times) in slot order once, with
`spec_bin_of_slot`. Work across neighbouring bins needs natural order: `spec_reorder()` before the work and again
before the inverse (C, tens of cycles a slot: fine at control rate, not per hop at N = 4096).

**Scaling.** X[k] is the plain DFT, sum x[n] e^(-2 pi i k n / N), of the integer input:
`X_true = X_out * 2^exp` with exp = spec_rfft's result (or `job->exponent`). The inverse computes
x[n] = (1/N) sum X[k] e^(+2 pi i k n / N) of `X_in * 2^exp_in`: `x_true = x_out * 2^exp_out`. So
`irfft(rfft(x), exp)` gives x back at exp_out = 0 (give or take one or two: the block floating point decides).
Apply exp_out with `spec_to_int16(buf, N, exp_out)` (rounding, saturating); the forward's exponent can be negative
(quiet input: the kernel normalised it up), positive (loud input, up to about log2 N + 2), anything.

**Block floating point.** Every pass measures the headroom of what it reads (EXPADJ) and scales by a power of two: left
(normalising) when the data is quiet, 0, 1 or 2 bits right when it is loud, so no value ever saturates and quiet frames
keep their precision. The shifts add up in the exponent. Details at the top of `spectral.c`.

**When a plugin keeps spectra across hops** (abyss's magnitude accumulator), the frames have different exponents:
bring them to one scale first, e.g. `mag << (exp - E0)` into a 32-bit accumulator with a fixed E0, and give the inverse
the exponent of whatever int16 spectrum it is fed.

## Two pass modes

| Mode | Stages | Precision | Speed |
|---|---|---|---|
| fused (default, flags 0) | two stages a pass, in registers (16 packets for 4 butterflies) | the pair's second stage always halves (the bound requires it): about 1.5 dB less on noise-like input | about 20 % faster |
| `SPEC_FLAG_RADIX2` | one stage a pass, each scaled by its own data | the best this format gives | 5 packets a butterfly |

The unit count is the same in both, so a plugin can switch without changing its slicing.

## Spreading a transform over audio blocks

A job is `spec_job_units(log2n)` units, about 5 cycles of the assembly each everywhere (the scan is four words a unit,
a butterfly one, a fused cell four, a bin pair two), so an even slicing gives an even cost. `spec_job_run(job, u)` does
the next u units and returns; the result is the same bits for any slicing (tested at every slice size from 1 to the
whole job, every N, both directions, both modes). A unit count that ends inside a cell (4 units) or a bin pair (2) is
banked in `job->pos` and the work happens on a later call. The job's state is the 24-byte `SpecJob`: keep it in the
plugin's scratch, beside the buffers.

Example: abyss-style, a 2048-point forward and two inverses per hop, spread over the 16 blocks of a hop:

```c
/* in the position's scratch (never .bss) */
typedef struct {
    int16_t fwd[2048] __attribute__((aligned(4)));   /* windowed mono frame -> spectrum */
    int16_t outl[2048] __attribute__((aligned(4)));  /* left spectrum -> left frame */
    int16_t outr[2048] __attribute__((aligned(4)));
    SpecJob job[3];
    int cur;                                          /* 0 forward, 1 / 2 the inverses, 3 idle */
    uint32_t slice;                                   /* units a block */
} Fft;

void hop_start(Fft *f) {                              /* the frame is in f->fwd */
    spec_job_start(&f->job[0], f->fwd, 11, 0, 0);
    f->cur = 0;
    f->slice = (3 * spec_job_units(11) + 15) / 16;    /* 19200 units over 16 blocks: 1200 a block */
}

void every_block(Fft *f) {
    uint32_t left = f->slice;
    while (left && f->cur < 3) {
        SpecJob *j = &f->job[f->cur];
        const uint32_t before = j->left;
        spec_job_run(j, left);
        left -= before - j->left;
        if (!spec_job_done(j)) break;
        if (f->cur == 0) {
            /* per-bin work on the spectrum (slot order), then the two inverses' inputs:
             * magnitudes with random phases, spec_cos_sin(spec_rand(&seed) >> 16) */
            build_spectra(f->fwd, f->job[0].exponent, f->outl, f->outr);
            spec_job_start(&f->job[1], f->outl, 11, 1, f->job[0].exponent);
            spec_job_start(&f->job[2], f->outr, 11, 1, f->job[0].exponent);
        }
        ++f->cur;
    }
    /* when cur == 3: spec_to_int16(outl, 2048, job[1].exponent) etc., then window and overlap-add */
}
```

The per-bin work between the jobs (`build_spectra`) is the plugin's own cost: give it its own slice (or run it as its
own job a block at a time) if it is large; isqrt + a sine lookup per bin at N = 2048 is roughly 1024 x 60 cycles [I:
estimated from the C, not measured].

In the simulator this exact pattern (the forward, then two inverses, slices of `3 * units / blocks`) costs:

| N | blocks | units a block | mean cycles a block | full slices, min .. max |
|---|---|---|---|---|
| 512 | 4 | 1008 | 7,862 | 6,541 .. 9,405 |
| 2048 | 8 | 2400 | 12,996 | 12,124 .. 15,050 |
| 4096 | 16 | 2592 | 12,628 | 11,823 .. 14,710 |

(fused passes; `SPEC_FLAG_RADIX2`: 2048 over 8: mean 15,227, 14,105 .. 16,039; 4096 over 16: mean 14,894.)

## Precision

`tests/host/spectral` (host, the C reference: the asm gives the same bits). SNR in dB: *rfft* = the kernel's spectrum
x 2^exp against a double-precision DFT over all bins; *round trip* = `spec_irfft(spec_rfft(x))` back to int16 with
`spec_to_int16`, against x. Noise is uniform, levels are the peak; *16 sines* is the worst of 16 frequencies from 0.37
to N/2 - 1 cycles a frame; *chirp* sweeps 0 .. Nyquist over the frame. 200 = exact.

Fused passes (default), rfft / round trip:

| signal | level | N 256 | N 512 | N 1024 | N 2048 | N 4096 |
|---|---|---|---|---|---|---|
| noise | 0 dBFS | 63.2 / 61.6 | 61.4 / 58.3 | 61.1 / 57.3 | 59.0 / 55.5 | 59.8 / 56.0 |
| noise | -40 dBFS | 64.0 / 61.8 | 62.4 / 61.1 | 63.3 / 61.3 | 61.6 / 59.7 | 59.8 / 58.3 |
| noise | -60 dBFS | 65.5 / 200 | 62.5 / 200 | 62.2 / 200 | 59.7 / 55.7 | 60.7 / 58.6 |
| 16 sines | 0 dBFS | 54.4 / 51.8 | 51.0 / 48.6 | 48.5 / 46.8 | 45.7 / 42.9 | 42.1 / 39.6 |
| 16 sines | -40 dBFS | 51.1 / 47.2 | 48.7 / 43.9 | 45.0 / 41.8 | 41.5 / 38.7 | 38.6 / 35.1 |
| chirp | 0 dBFS | 63.4 / 59.7 | 63.8 / 60.6 | 62.4 / 57.0 | 62.7 / 58.4 | 58.4 / 53.7 |
| chirp | -40 dBFS | 66.2 / 66.4 | 62.3 / 60.3 | 61.6 / 58.4 | 60.6 / 56.3 | 59.9 / 55.6 |
| impulse | 0 dBFS | 73.4 / 73.4 | 73.4 / 73.4 | 73.4 / 73.4 | 73.4 / 73.4 | 73.4 / 73.4 |
| impulse at n = 1 | 0 dBFS | 73.4 / 68.5 | 73.7 / 64.8 | 73.6 / 61.6 | 73.5 / 59.2 | 73.4 / 56.6 |
| DC | 0 dBFS | 90.3 / 73.4 | 90.3 / 73.4 | 90.3 / 73.4 | 90.3 / 73.4 | 90.3 / 73.4 |
| impulse, DC | -40 dBFS | exact | exact | exact | exact | exact |

`SPEC_FLAG_RADIX2`, rfft / round trip:

| signal | level | N 256 | N 512 | N 1024 | N 2048 | N 4096 |
|---|---|---|---|---|---|---|
| noise | 0 dBFS | 63.5 / 61.7 | 61.6 / 60.7 | 62.8 / 60.2 | 60.5 / 58.7 | 61.3 / 58.5 |
| noise | -40 dBFS | 65.8 / 66.1 | 62.9 / 61.7 | 65.1 / 64.3 | 62.7 / 61.7 | 60.3 / 59.6 |
| noise | -60 dBFS | 64.3 / 200 | 62.5 / 200 | 63.2 / 200 | 61.1 / 200 | 62.4 / 200 |
| 16 sines | 0 dBFS | 54.4 / 52.3 | 51.0 / 49.0 | 48.5 / 47.2 | 45.7 / 43.3 | 42.1 / 39.9 |
| 16 sines | -40 dBFS | 51.1 / 47.1 | 48.7 / 44.2 | 45.0 / 42.0 | 41.5 / 39.3 | 38.6 / 35.4 |
| chirp | 0 dBFS | 64.7 / 61.2 | 66.5 / 63.0 | 63.5 / 59.0 | 63.9 / 60.2 | 61.4 / 56.2 |
| chirp | -40 dBFS | 68.3 / 68.2 | 66.5 / 63.8 | 65.3 / 61.9 | 62.6 / 59.5 | 61.8 / 58.3 |
| impulse | 0 dBFS | 80.8 / 80.8 | 80.8 / 80.8 | 80.8 / 80.8 | 80.8 / 80.8 | 80.8 / 80.8 |
| impulse at n = 1 | 0 dBFS | 80.0 / 71.7 | 80.2 / 64.1 | 80.4 / 62.6 | 80.3 / 60.2 | 80.1 / 56.4 |
| DC | 0 dBFS | 90.3 / 73.4 | 90.3 / 73.4 | 90.3 / 73.4 | 90.3 / 73.4 | 90.3 / 73.4 |

Full-scale extremes (all +32767, all -32768, alternating, random +-full scale): nothing saturates; worst round trip
59.7 dB (fused, N 4096) .. 65.5 dB. The helpers: sin / cos within 1 LSB at all 65536 phases; isqrt exact on 2 M values;
log2 / exp2 within 2.4e-5.

**Against the targets (round trip >= 70 dB at full scale, >= 60 dB at -40 dBFS): not met.** With 16-bit storage between
the stages this is the format's limit, not a bug:

- Every stage rounds every value to 16 bits, and the data has to keep about 1.3 bits of headroom (a radix-2 butterfly
  can grow a component by 2.41x; the scaling must be decided before the stage). A noise-like signal then sits around
  2,000 .. 5,000 rms inside, each stage adds about 0.3 LSB rms of rounding, and the 2 x (log2 N - 1) stages of a round
  trip add up: about 60 dB, falling by about 1 dB per doubling of N. Quiet input loses nothing extra (the kernel
  normalises it: -60 dBFS gives the same SNR as full scale).
- A pure tone is worse at large N: its energy ends up in one or two slots, while every stage's rounding noise goes into
  all N/2 slots (and the int16 spectrum itself, with the peak bin at most about 20,000, has a floor of about 20 log10
  (20000) - 10 log10(N/2) dB). That is the "16 sines" row.
- 70 dB at N = 4096 needs 32-bit storage between stages (a 32 x 16 twiddle product is 4 instructions instead of 1, the
  adds go 32-bit, the buffer doubles): roughly twice the cycles (a 2048-point forward near 60 k) and twice the memory.
  Not done; a possible `SPEC_FLAG_WIDE` mode if a plugin needs it.
- Smaller wins left on the table: thresholds on the exact maximum rather than EXPADJ's powers of two (2 to 3 dB,
  costs an op per output word), unbiased rounding of the (ASR) halvings (the vector ops floor; about 1 dB at an extra
  add a butterfly).

For a reverb (abyss: random phases, noise-like spectra) 55 .. 60 dB below the signal, moving with it, is masked. For a
spectral delay on pure tones (prism, N = 512) the floor is about 49 dB below a sine: use `SPEC_FLAG_RADIX2` there (it is
cheap at N = 512) and listen.

## Cycles

`bfin-elf-run`, the simulator's CYCLES register around the calls (`make -C tests/host/spectral sim`): full-scale noise
(the costlier scale codes), mean of 4. **Simulator figures, not device figures:** the simulator has no cache or SDRAM
model (it does charge some stalls: the C job code is about 190 instructions and 350 cycles a pass). On the device expect
10-35 % more for code with this much memory traffic (docs/plugin-performance.md), more if the buffers are in SDRAM and
not in the data cache.

| N | rfft C -O2 | rfft asm | irfft C -O2 | irfft asm | rfft asm, RADIX2 | irfft asm, RADIX2 |
|---|---|---|---|---|---|---|
| 512 | 132,949 | **9,891** | 129,862 | **9,988** | 13,203 | 13,073 |
| 2048 | 630,909 | **32,436** | 613,277 | **32,979** | 40,200 | 39,214 |
| 4096 | 1,417,887 | **62,702** | 1,346,143 | **63,743** | 76,504 | 75,542 |

The 2048-point forward is 32.4 k (target: well under 40 k; with the device's 10-35 % that is 36 .. 44 k). Per pass, 2048,
fused: scan 1,286; the four fused passes 4,731 .. 5,768 (the first at full scale has the extra shifts); post-processing
6,138. A pass costs about 400 cycles of C and call overhead besides its loops (the job code, the ENTER / LEAVE of the
kernel); rows (about 25 cycles each) add a little in the middle stages. A radix-2 butterfly is 5 cycles (7 with a
shifting scale code), a fused cell 16 (20), a bin pair 6 / 7 (+2), the scan 1 a word.

Sizes (`-O2 -ffunction-sections`, what pack.py builds): spectral.c 2,436 bytes of text, spectral_bfin.S 3,520 (all the
variants; only the running one is hot), the tables 9,616 bytes of rodata (twiddles 6,148, sine 2,050, sqrt / log2 / exp2
1,418). No .data, no .bss; the only libgcc call is `__clzsi2`.

## What a plugin author must know

- **Alignment:** the data buffer 4-byte aligned (word loads and stores of slots). N int16, nothing else; the
  `SpecJob` is 24 bytes. Put both in the position's scratch, never in .bss.
- **Memory traffic:** each pass reads and writes the whole buffer (2N bytes) and up to N/2 twiddles. A 4096-point
  buffer is 8 KB and the twiddles 6 KB: in SDRAM, how much of that stays in the data cache between passes depends on
  the cache configuration and what else the audio callback touches [I: not measured]; the L1 scratchpad
  (`coop_l1_scratch`, 1,312 bytes) is too small for any of it. The device's cost line is the real figure.
- **The scale of the result:** always carry the exponent; the inverse's output is not at the input's scale until
  `spec_to_int16(buf, N, exp_out)` (or fold `2^exp_out` into the window / overlap-add gain).
- **Bin order:** slot order is bit-reversed (above). DC and Nyquist share slot 0 (re, im); both are real.
- **Slicing:** any unit count per call. Use `3 * spec_job_units(log2n) / blocks` for a forward and two inverses per
  hop; `spec_job_pass_units()` to stop at a pass boundary if a plugin wants to. Do not change `job->flags` mid-job.
- **Between the forward and the inverse** the spectrum is plain int16 data: any per-bin work is allowed, any values (no
  headroom is needed: the inverse measures its input).
- **Selecting the C on the Blackfin** (A/B, debugging): build spectral.c with `-DSPEC_C_REFERENCE` and set
  `job->flags |= SPEC_FLAG_C` (the simulator test does this), or `-DSPEC_NO_ASM` for the C only.
- **Device check still to do [I]:** bit-identity was checked in `bfin-elf-run` only. Two things the hardware could do
  differently: the MAC's rounding mode (the asm clears RND_MOD for round-to-nearest-even, as cs_hall does: in the
  simulator setting RND_MOD still rounded ties to even, so biased rounding is not used anywhere) and the (ASR) option of
  the quad add / subtract (floor in the simulator). A device run of the simulator test's vectors would settle both.

## Tests

```
wsl -e bash -lc 'cd /mnt/i/GitHub/coldsoldr/co-op/firmware && make -C tests/host/spectral'       # host, ~10 s
wsl -e bash -lc 'cd /mnt/i/GitHub/coldsoldr/co-op/firmware && make -C tests/host/spectral sim'   # + simulator, ~2 min
```

- host (`spectral_test.c`): `spectral_tables.c` equals what the generator writes; the precision tables above against a
  double DFT, both modes; full-scale extremes; every slice size 1 .. the whole job plus 200 random slicings, every N,
  both directions, both modes, against the one-shot call (bit for bit, and the exponent); the helpers against libm.
  Fails on a slicing difference or a precision regression (floors 33 .. 55 dB per row); reports the task targets.
- sim (`spectral_sim.c`, `bfin-elf-run`): asm_lint; every kernel at every scale-code variant on random shapes (2,400
  direct calls); 2,160 jobs per mode (every N, silence to full-scale extremes, real spectra and raw int16 taken as
  spectra) with the asm against the C bit for bit; the asm job sliced 1 .. 777 units against the C one-shot; the cycle
  tables and the spread figures above.
