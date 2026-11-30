/*
 * spectral: the shared fixed-point FFT kernel of coop's spectral effects (abyss, prism). README.md beside this file
 * has the formats, the precision and cycle tables and an example of a job spread over audio blocks.
 *
 * Real FFT and inverse real FFT, N = 256 .. 4096 (a power of two), in place on int16 data with block floating point:
 * each pass scales by 0, 1 or 2 bits, decided by the headroom of the data it reads (quiet frames keep their
 * precision), and the shifts are summed into an exponent.
 *
 *   forward   spec_rfft:   x[N] int16 (natural order)  -> spectrum, X_true[k] = X_out[k] * 2^exp
 *   inverse   spec_irfft:  spectrum with exponent e_in -> x[N] int16, x_true[n] = x_out[n] * 2^exp_out
 *
 * Spectrum layout (N int16 = N/2 complex "slots", each slot two int16: re at the even index, im at the odd one):
 *   slot 0: re = X[0] (DC), im = X[N/2] (Nyquist), both real;
 *   slot p, 1 <= p < N/2: X[k] with k = spec_bin_of_slot(p, log2n), the bit reversal of p over log2n - 1 bits
 *   (slot 1 holds X[N/4]). Bins N/2+1 .. N-1 are the conjugates of N/2-1 .. 1 and are not stored.
 * X[k] is the plain DFT sum_n x[n] e^(-2 pi i k n / N). The inverse computes x[n] = (1/N) sum_k X[k] e^(+2 pi i k n / N),
 * so spec_irfft(spec_rfft(x)) gives x back with exp_out == 0 up to rounding (see spec_to_int16 for other exponents).
 * The bit-reversed bin order is what the transform produces without a reordering pass; per-bin work does not care
 * about the order (use spec_bin_of_slot to build per-bin tables in slot order), spec_reorder() gives natural order
 * when a caller needs neighbours (and the inverse then needs spec_reorder() again before it: it is its own inverse).
 *
 * Buffers: data 4-byte aligned, N int16 (2N bytes); the transform reads only inside it. No other scratch.
 * Everything is integer: no float, no libc, no static constructors, no writable globals. The constant tables
 * (spectral_tables.c) come from gen_spectral_tables.py.
 *
 * On the Blackfin (bfin-elf-gcc, __bfin__) the passes run spectral_bfin.S, bit-identical to the C here; elsewhere
 * (host tests, Opus) the C runs. Define SPEC_C_REFERENCE to build both on the Blackfin (the job's SPEC_FLAG_C then
 * selects the C: the simulator test does this); SPEC_NO_ASM builds the C only.
 *
 * Copyright (C) 2026 coldsoldr. GPL-3.0-or-later with the OP-1 firmware permission.
 */
#ifndef COOP_SPECTRAL_H
#define COOP_SPECTRAL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SPEC_LOG2N_MIN 8                 /* N = 256 */
#define SPEC_LOG2N_MAX 12                /* N = 4096 */

/* ---- The resumable job ------------------------------------------------------------------------------------------
 * A transform is (2 log2n + 3) * N/8 "units" of work, each about 5 cycles of the assembly so that an even slicing
 * gives an even cost: forward = the headroom scan (N/8 units: four words a unit), the log2n - 1 butterfly stages
 * (N/4 units each: a butterfly a unit; done two at a time in fused passes of N/2 units, the odd one alone), the
 * real-FFT post-processing (N/2 units: a bin pair is two); inverse = the scan, the pre-processing, the stages.
 * spec_job_run(job, units) does the next `units` of them and stops wherever it is, mid-pass included (a fused cell is
 * four units and a bin pair two: units given beyond the last whole one are banked in pos and done by the next call);
 * the result is the same bits whatever the slicing. All state is in the SpecJob (put it in the plugin's scratch beside
 * the data). */
typedef struct SpecJob {
    int16_t *data;                       /* the buffer, transformed in place */
    int32_t exponent;                    /* forward: the spectrum's exponent; inverse: the output's (valid when done) */
    uint32_t pos;                        /* units done in the current pass */
    uint32_t left;                       /* units left in the whole job */
    uint8_t log2n;                       /* 8 .. 12 */
    uint8_t inverse;                     /* 0 forward, 1 inverse */
    uint8_t pass;                        /* the current pass (0 = scan) */
    uint8_t h;                           /* headroom (min sign bits) of the current pass's input */
    uint8_t h_next;                      /* headroom of what the current pass has written so far */
    int8_t scale;                        /* the current pass's scale code: +n normalise left, -1 / -2 right */
    uint8_t flags;                       /* SPEC_FLAG_* */
    uint8_t reserved;
} SpecJob;

#define SPEC_FLAG_C 1                    /* run the C reference (only with SPEC_C_REFERENCE on the Blackfin) */
#define SPEC_FLAG_RADIX2 2               /* no fused passes: each stage scaled by its own data, about 1.5 dB more
                                            precise, about 25 % slower (README.md); the units are the same */

/* Units in a whole job, either direction, either mode: (2 log2n + 3) * N / 8. N = 512: 1344; 2048: 6400; 4096: 13824. */
static inline uint32_t spec_job_units(int log2n) { return (uint32_t)(2 * log2n + 3) << (log2n - 3); }

/* Prepare a forward (inverse = 0) or inverse (inverse = 1) transform of data[1 << log2n]. exp_in: the spectrum's
 * exponent for an inverse (0 for a forward). Does no work. Flags are 0 after it: set job->flags before the first
 * spec_job_run (SPEC_FLAG_RADIX2), never during a job. */
void spec_job_start(SpecJob *job, int16_t *data, int log2n, int inverse, int32_t exp_in);

/* Do up to `units` more units (0 does nothing). Returns 1 once the job is complete, 0 otherwise. */
int spec_job_run(SpecJob *job, uint32_t units);

static inline int spec_job_done(const SpecJob *job) { return job->left == 0; }

/* Units left in the current pass (0 when done): spec_job_run(job, spec_job_pass_units(job)) finishes exactly one pass. */
uint32_t spec_job_pass_units(const SpecJob *job);

/* One-shot wrappers: the whole job at once. spec_rfft returns the spectrum's exponent; spec_irfft returns the output's
 * exponent (0 for an unmodified round trip, give or take one: apply it with spec_to_int16). flags: 0 or
 * SPEC_FLAG_RADIX2 (and SPEC_FLAG_C in the simulator test). */
int32_t spec_rfft(int16_t *data, int log2n, int flags);
int32_t spec_irfft(int16_t *data, int log2n, int32_t exp_in, int flags);

/* ---- Formats --------------------------------------------------------------------------------------------------- */

/* The bin held by slot p (1 <= p < N/2): p bit-reversed over log2n - 1 bits. Slot 0: bins 0 and N/2. */
static inline uint32_t spec_bin_of_slot(uint32_t p, int log2n) {
    uint32_t r = 0;
    for (int i = 0; i < log2n - 1; ++i) { r = (r << 1) | (p & 1); p >>= 1; }
    return r;
}

/* Swap slots 1 .. N/2-1 between bit-reversed and natural order (its own inverse; slot 0 stays): after it, slot k
 * holds bin k for 1 <= k < N/2. C only, a bit reversal per slot (tens of cycles); not part of the job. */
void spec_reorder(int16_t *data, int log2n);

/* x * 2^shift with rounding (half up) and saturation, in place: turns an inverse's output into samples (shift =
 * exp_out), or rescales a spectrum. n values; shift -31 .. 15. */
void spec_to_int16(int16_t *x, int32_t n, int32_t shift);

/* ---- Helpers (integer, constant tables) ------------------------------------------------------------------------ */

/* Q15 sine and cosine of a 16-bit phase (65536 = one turn), from a 1025-point quarter-wave table, interpolated:
 * error under 2 LSB. spec_cos_sin packs cos in the low half and sin in the high half (a spectrum slot's layout:
 * multiply a magnitude by both halves for a bin of that phase). */
int16_t spec_sin_q15(uint16_t phase);
uint32_t spec_cos_sin(uint16_t phase);

/* floor(sqrt(x)) for any 32-bit x, exact (table seed, then a correction). */
uint32_t spec_isqrt32(uint32_t x);

/* |re + i im| = floor(sqrt(re^2 + im^2)) (0 .. 46341). */
static inline uint32_t spec_mag(int16_t re, int16_t im) {
    return spec_isqrt32((uint32_t)((int32_t)re * re) + (uint32_t)((int32_t)im * im));
}

/* log2(x) in Q16.16 for x >= 1 (x = 0 gives INT32_MIN). Error under 2^-15. */
int32_t spec_log2_q16(uint32_t x);

/* 2^(x / 65536) in Q16.16 (so 65536 = 1.0); saturates to 0xffffffff above 2^16, 0 below 2^-16. Error under 2^-15
 * relative. Per-bin decay: gain per hop for a 60 dB time of t seconds = 2^(-log2(1000) * hop / (fs * t)). */
uint32_t spec_exp2_q16(int32_t x);

/* xorshift32: a fast generator for random phases (state never 0). */
static inline uint32_t spec_rand(uint32_t *state) {
    uint32_t s = *state;
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    *state = s;
    return s;
}

/* Count leading zeros (32 for 0), portable. */
static inline int spec_clz32(uint32_t x) {
#if defined(__GNUC__)
    return x ? __builtin_clz(x) : 32;
#else
    int n = 0;
    if (!x) return 32;
    while (!(x & 0x80000000u)) { x <<= 1; ++n; }
    return n;
#endif
}

/* ---- The constant tables (spectral_tables.c) ------------------------------------------------------------------ */

/* Twiddles in bit-reversed order: entry p (re, im) = -e^(-2 pi i rev11(p) / 4096) in Q15, rounded, clamped to
 * -32768 .. 32767 (so -1 is exact: the first group of every stage multiplies exactly). p < 1536 + 1 pad entry. */
#define SPEC_TW_ENTRIES 1537
extern const int16_t spec_twiddle[2 * SPEC_TW_ENTRIES];
extern const int16_t spec_sin_table[1025];      /* round(32767 sin(2 pi i / 4096)), i = 0 .. 1024 */
extern const uint16_t spec_sqrt_table[193];     /* round(4096 sqrt(i)) - 32768, i = 64 .. 256 */
extern const uint32_t spec_log2_table[129];     /* round(65536 log2(1 + i / 128)) */
extern const uint32_t spec_exp2_table[129];     /* round(65536 2^(i / 128)) */

/* ---- The passes (internal; the C reference and the assembly share these signatures) ---------------------------- */

/* A rectangle of butterflies: for o < no, for i < ni: the butterfly whose a slot is at a + o*ao + i*ai bytes, its b
 * slot boff bytes further on, its twiddle at tw + o*to + i*ti bytes. base / bytes: the buffer (the assembly's reads
 * run one butterfly ahead, wrapping inside it). For the fused kernels (fwd4 / inv4) each item is a cell of four
 * slots a, a + boff, a + 2 boff, a + 3 boff, with z_g at tw and the pair z_2g, z_2g+1 at tw2 + o*2to + i*2ti.
 * Offsets are fixed: spectral_bfin.S reads them. */
typedef struct SpecRect {
    int16_t *a;                          /* 0 */
    const int16_t *tw;                   /* 4 */
    int32_t boff;                        /* 8 */
    int32_t ni;                          /* 12 */
    int32_t ai;                          /* 16 */
    int32_t ti;                          /* 20 */
    int32_t no;                          /* 24 */
    int32_t ao;                          /* 28 */
    int32_t to;                          /* 32 */
    int16_t *base;                       /* 36 */
    int32_t bytes;                       /* 40 */
    const int16_t *tw2;                  /* 44: fused kernels only */
} SpecRect;

/* A run of bin pairs: n pairs, slot pa ascending, slot pb descending, the twiddle tw ascending (pa's). */
typedef struct SpecPairs {
    int16_t *pa;                         /* 0 */
    int16_t *pb;                         /* 4 */
    const int16_t *tw;                   /* 8 */
    int32_t n;                           /* 12 */
} SpecPairs;

/* Each returns min(h, the sign bits of every value it wrote or, for the scan, read); fpost writes no headroom. */
int spec_k_scan_c(const int16_t *d, int32_t words, int h);
int spec_k_fwd_c(const SpecRect *r, int sc, int h);
int spec_k_inv_c(const SpecRect *r, int sc, int h);
int spec_k_fwd4_c(const SpecRect *r, int sc, int h);
int spec_k_inv4_c(const SpecRect *r, int sc, int h);
void spec_k_fpost_c(const SpecPairs *r, int sc);
int spec_k_ipre_c(const SpecPairs *r, int sc, int h);

#if defined(__bfin__) && !defined(SPEC_NO_ASM)
int spec_k_scan_asm(const int16_t *d, int32_t words, int h);
int spec_k_fwd_asm(const SpecRect *r, int sc, int h);
int spec_k_inv_asm(const SpecRect *r, int sc, int h);
int spec_k_fwd4_asm(const SpecRect *r, int sc, int h);
int spec_k_inv4_asm(const SpecRect *r, int sc, int h);
void spec_k_fpost_asm(const SpecPairs *r, int sc);
int spec_k_ipre_asm(const SpecPairs *r, int sc, int h);
#endif

#ifdef __cplusplus
}
#endif

#endif /* COOP_SPECTRAL_H */
