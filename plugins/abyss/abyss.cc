/* abyss: a spectral reverb for coop (README.md). The tail is a magnitude held per frequency bin, decayed by an RT60
 * that falls above the tone corner, fed by the input's short-time spectrum, shifted up by the shimmer interval and
 * smeared by drift, and played back with a fresh random phase per bin and per hop. Inspired by Geraint Luff's Atlantis
 * reverb (algorithm description only: none of its code was read).
 *
 * 0.3, the light build (the owner, 2026-11-30, after 0.2 was too heavy on the OP-1): the tail at 11.025 kHz (band to
 * about 5 kHz), one FFT size (N = 1024), 50 % overlap, one inverse a hop for both sides.
 *
 * Signal path, every 64-sample block at 44.1 kHz:
 *   the mean of L and R -> halfband 2:1 -> halfband 2:1 -> the input ring at 11.025 kHz (16 samples a block)
 *   every hop (half the grain), its work spread evenly over the hop's blocks:
 *     sqrt-Hann window -> rfft (shared/spectral, sliced with spec_job_run) -> the input pass (|X| from its slot, times
 *     the band's gain) -> the drift pass (while drift moves) -> the shimmer pass -> the tail pass (natural bin
 *     order: decay, input, shimmer) -> the synthesis pass (slot order: a random-phase spectrum) -> irfft ->
 *     sqrt-Hann x gain -> overlap-add into the output ring
 *   (the frame, input, shimmer, tail, synthesis and overlap-add passes, the mono sum and the mix run abyss_bfin.S on
 *   the Blackfin; the C beside each is the definition)
 *   the output rings (left: the inverse output's first W samples; right: the same output half a period on, the width)
 *   -> halfband 1:2 twice each -> an equal-power mix with the untouched dry signal at 44.1 kHz.
 * About one hop of extra latency: the hop's frame is taken at its first block, its result added by its last.
 *
 * Fixed point only, no float, no libc, no static constructors. All state is in the slot's position buffer (e8,
 * plugin.json "scratch"); .bss holds the five pointers.
 *
 * Copyright (C) 2026 coldsoldr. GPL-3.0-or-later with the OP-1 firmware permission. */
#include <stdint.h>

#include "coop_plugin.h"
#include "abyss.h"
#include "abyss_ops.h"
#include "halfband.h"
#include "../shared/spectral/spectral.h"

extern "C" const coop_fx_screen_t SCREEN_abyss;   /* abyss_screen.cc (e9) */
extern "C" const uint32_t abyss_ph1024[1024];      /* abyss_tables.c */
extern "C" const uint16_t abyss_h17[17];
extern "C" void abyss_synth_asm(const int16_t *en, const uint16_t *rev, uint32_t *y, const uint32_t *ph0,
                                int32_t step, const uint32_t *ph, int32_t n);   /* abyss_bfin.S */
extern "C" void abyss_ola_asm(int16_t *ol, int16_t *orr, const int16_t *xl, const int16_t *xr, const int16_t *wv,
                              int32_t wstep, int32_t shl, int32_t n);
extern "C" void abyss_frame_asm(int16_t *out, const int16_t *x, const int16_t *wv, int32_t wstep, int32_t n);
extern "C" void abyss_shim_asm(const int16_t *src, int16_t *out, int32_t groups, int32_t interval);
extern "C" void abyss_mono_asm(const int32_t *l, const int32_t *r, int16_t *out, int32_t n);
extern "C" void abyss_in_run_asm(void *args);
extern "C" void abyss_tail_run_asm(void *args);
extern "C" void abyss_mix_asm(int32_t *l, int32_t *r, const int16_t *wl, const int16_t *wr, int32_t gains, int32_t n);

namespace {

using namespace abyss_ops;

/* ---- sizes -------------------------------------------------------------------------------------------------- */
const int32_t kBlock = 64;
const int32_t kHalfN = 32;                         /* 22.05 kHz samples a block */
const int32_t kQ = 16;                             /* 11.025 kHz samples a block (the tail's rate) */
const int32_t kBands = ABYSS_BANDS;
const int32_t kLog2N = 10;
const int32_t kN = 1 << kLog2N;                    /* one FFT size at every grain */
const int32_t kNb = kN / 2;
/* The bins the tail keeps: under 5.0 kHz (the second halfband's passband; what is over it is its transition and
 * alias, near nothing): the per-bin passes stop here, the bins over it stay 0 */
const int32_t kNt = 464;
const int32_t kShimPad = 6;                        /* the shimmer pass writes whole groups of 6, up to kNt + 5 */
const int32_t kHopMax = 448;
const int32_t kWMax = 2 * kHopMax;
const int32_t kRingLen = 2048;                     /* the input ring (>= W + hop at every grain) */
const int32_t kOlaMax = 3 * kHopMax;               /* the output ring: W + hop */
const int32_t kFadeBlocks = 4;                     /* a grain change fades the old tail over 64 samples (5.8 ms) */
const int32_t kEMax = 16383;                       /* the tail is held in 14 bits (a hold multiplies exactly) */

/* The grains: 40 / 50 / 64 / 80 ms; hop = W / 2, a whole number of blocks (16 samples at 11.025 kHz). */
const int32_t kHops[4] = { 224, 272, 352, 448 };   /* W 448 544 704 896: 40.6 49.3 63.9 81.3 ms */

/* The second side: the same inverse output half a period on. A random-phase frame is periodic noise over N samples:
 * the window over [N/2, N/2 + W) is another stretch of it, uncorrelated with [0, W) (their correlation is
 * sum |Y_k|^2 (-1)^k, near 0 for any smooth tail spectrum). No second inverse, no allpass. */
const int32_t kROffset = kN / 2;

/* The filter type's knob ranges, as the core hands params[0..3] (sdk/coop_plugin.h); cs_hall's mapping. */
const int32_t kLo[4] = { 64, 0, 0, 8192 };
const int32_t kHi[4] = { 14528, 24576, 22528, 32767 };
enum { P_DECAY, P_TONE, P_SHIMMER, P_MIX };

/* Simulator cycles of each piece of hop work (tests/host/abyss sim, measured): the scheduler spreads a hop's total
 * evenly over its blocks, estimated from this hop's own stages (README "Cost"). */
const uint32_t kCycCoefFixed = 400;                /* the coefficients' start (exp2, divides) */
const uint32_t kCycCoefBand = 330;                 /* one band's gains (when a control moved) */
const uint32_t kCycDriftBand = 70;                 /* one band's drift walk */
const uint32_t kCycFrameSample = 4;                /* window one input sample */
const uint32_t kCycFftUnit = 5;                    /* spectral.h: a unit is about 5 cycles of the assembly */
const uint32_t kCycInBin = 18;                     /* one bin of the input pass */
const uint32_t kCycDriftBin = 23;                  /* one bin of the drift pass */
const uint32_t kCycShimBin = 4;                    /* one bin of the shimmer pass */
const uint32_t kCycTailBin = 12;                   /* one bin of the tail pass */
const uint32_t kCycSynthBin = 7;                   /* one bin of the synthesis pass */
const uint32_t kCycPub = 1500;                     /* the display levels */
const uint32_t kCycOlaSample = 8;                  /* window and add one output sample, both sides */
const uint32_t kNoLimit = 0xffffffffu;
/* A transform runs in three calls (each call costs about 600 cycles of setup in the kernel: 15 calls made a 1024-point
 * forward 26.6 k, 4 calls 19.1 k, 2 calls 17.1 k). A third starts only at a block's start: it may spend past the
 * block's share, and the next blocks give that back (State.credit, kept within -2 and +0.5 shares). */
const uint32_t kFftChunk = (((2 * kLog2N + 3) << (kLog2N - 3)) + 2) / 3;   /* spec_job_units / 3, as a constant (a
                                                                            call here would be a static constructor) */

enum Mode { M_BUILD, M_RUN, M_FADE, M_IDLE };
enum Stage { S_COEF, S_FRAME, S_FWD, S_IN, S_DRIFT, S_SHIM, S_TAIL, S_PUB, S_SYNTH, S_INV, S_OLA, S_DONE };

struct BandCoef {
    int16_t g1;                                    /* the tail's own gain a hop, Q15 (32767 + rounding = hold) */
    int16_t g2;                                    /* the shimmer source's gain, Q15 */
    int16_t c;                                     /* the input's gain, Q15 */
    int16_t pad;
    int32_t dq24;                                  /* drift: read position / bin - 1 at the band's first bin, Q24 */
    int32_t ddq24;                                 /* its change a bin, Q24 */
};

/* The arguments of the band-walking kernels (abyss_bfin.S abyss_in_run_asm / abyss_tail_run_asm: fixed offsets). */
struct RunArgs {
    const void *a;                                 /* 0: input: rev; tail: the old tail */
    const void *x;                                 /* 4: input: the spectrum; tail: the shimmer source */
    int16_t *en;                                   /* 8: the new tail */
    int32_t k, kend;                               /* 12, 16 */
    const uint16_t *edge;                          /* 20 */
    const BandCoef *bc;                            /* 24 */
    uint16_t *bmax_out;                            /* 28 */
    int32_t b, bmax, mb;                           /* 32, 36, 40 */
    int32_t rnd, shift;                            /* 44, 48 */
};
#if defined(__bfin__)
static_assert(sizeof(RunArgs) == 52, "RunArgs: the kernels' offsets");
static_assert(sizeof(BandCoef) == 16, "BandCoef: the kernels' stride");
#endif

inline int32_t Clamp15(int32_t v) { return v < 0 ? 0 : (v > 32767 ? 32767 : v); }
inline int32_t Bits(uint32_t x) { return x ? BitLen(static_cast<int32_t>(x)) : 0; }   /* 0 for 0; x < 2^31 */
inline int32_t ClampShift(int32_t s) { return s < 0 ? 0 : (s > 31 ? 31 : s); }
inline int16_t Sat16(int32_t v) { return static_cast<int16_t>(v > 32767 ? 32767 : (v < -32768 ? -32768 : v)); }

struct State {
    AbyssDisplay disp;                             /* offset 0: the screen reads it (abyss.h) */

    /* controls, read once a block */
    int16_t raw[4];
    int32_t knob_valid;
    int32_t q[4];                                  /* the turns, Q15 */
    int32_t w_grain, w_interval, w_drift, freeze;  /* words 5..7, the latch */
    int32_t mix_s;                                 /* the smoothed mix, Q15 */
    int32_t mix_ph, mix_g;                         /* the gains' phase and the gains (fo | fi << 16) it gave */

    /* the grain */
    int32_t mode;
    int32_t grain;                                 /* built (or being built) */
    int32_t hop, w, hb, lola;                      /* hb: blocks a hop */
    int32_t build_step, build_pos, clear_ring;
    int32_t fade_left;
    int32_t pending;
    uint32_t gq13;                                 /* synthesis gain, Q13 */
    int32_t lk_q16;                                /* log2(log2(1000) x hop / 11025), Q16 */
    int32_t dt_q16;                                /* the hop in seconds, Q16 */
    int32_t ref_q16;                               /* the display's 0 dB, log2 Q16 */

    /* the hop */
    int32_t j;                                     /* block in the hop */
    int32_t stage;
    uint32_t quota;                                /* cycles of work a block */
    int32_t credit;                                /* cycles the blocks before spent under (+) or over (-) their share */
    int32_t pos;                                   /* progress in the stage */
    int32_t in_on, idle_hops, go_idle;
    int32_t p_decay, p_tone, p_shim, p_interval, p_drift, p_freeze;   /* latched at the hop's start */
    SpecJob job;

    /* the band coefficients (Coef, a band at a time) */
    int32_t coef_key[5], coef_valid, coef_same;
    uint32_t cf_u0, cf_sq, cf_comp, cf_s9, cf_cmax;
    int32_t cf_lfc, cf_dq8, cf_dstep, cf_any;
    int32_t drift_tick, drift_moving, drift_now;   /* drift moves the tail every other hop (twice the step) */

    /* the tail: two buffers, cur the one the last hop wrote; E_true = E16 x 2^e, E16 <= kEMax */
    int32_t cur;
    int32_t eA, eB, e_fwd;
    uint32_t mA, mB;
    int32_t dead;
    int32_t sh_t, sh_i, kdrift, kshim;
    int32_t kshim_est, kdrift_est;                 /* the passes the hop's estimate counts (from the controls) */
    int32_t rnd_t, rnd_i;                          /* rounding of the tail term (input playing, or a hold) and input */
    int32_t cbits;                                 /* bits of the largest input gain this hop */
    int32_t bin_b;
    int32_t band_max;
    uint32_t seed, seed_drift;
    int32_t ph_off, ph_step;                       /* this hop's walk through the phase codebook (SynthBegin) */

    /* input and output */
    int32_t wp;                                    /* input ring write position */
    int32_t frame_base;
    int32_t quiet;                                 /* zero 11 kHz input samples in a row */
    int32_t rp;                                    /* output ring read position */
    int32_t hop_rp;                                /* rp at the hop's start */
    int32_t ola_start;
    int32_t shl;                                   /* the inverse output's shift into the ring (16 - right shift) */
    int32_t pub_ready;

    uint16_t edge[kBands + 1];                     /* band b: bins edge[b] .. edge[b + 1] - 1 */
    uint16_t inv_w[kBands];                        /* 65536 / band width (0: empty) */
    uint16_t bmax[kBands];
    uint8_t lv[kBands + 4];
    BandCoef bc[kBands];
    int32_t drift_off[kBands], drift_vel[kBands];  /* cents Q8, cents/s Q8 */
    int32_t dq[kBands + 1];                        /* this hop's drift: read position / bin - 1, Q16 */

    abyss_hb::Decimator dec1, dec2;                /* 44.1 -> 22.05 -> 11.025 kHz */
    abyss_hb::Interpolator up2[2], up1[2];         /* 11.025 -> 22.05, 22.05 -> 44.1 kHz, each side */
    alignas(4) int16_t q11[kQ];                    /* the block's input at 11.025 kHz */
    alignas(4) int16_t wet[2][kBlock];

    /* the buffers */
    alignas(4) int16_t buf0[kN];                   /* frame -> spectrum (-> drifted tail) -> output spectrum -> frame */
    alignas(4) int16_t buf1[kNt + kShimPad];       /* the shimmer source */
    alignas(4) int16_t e[2][kNb + 2];              /* the tail; two zero pads past nb */
    alignas(4) int16_t ring[kRingLen];
    alignas(4) int16_t ola[2][kOlaMax];            /* left, right */
    int16_t wa[kWMax / 2 + 1];                     /* periodic sqrt-Hann, half (Q15) */
    int16_t ws[kWMax / 2 + 1];                     /* the same x the synthesis gain (Q13) */
    uint16_t rev[kNb + 2];                         /* natural bin <-> spectrum slot (a bit reversal: its own inverse);
                                                      two pads (the kernels read ahead) */
};
#ifdef COOP_FX_SCRATCH_BYTES
static_assert(sizeof(State) <= COOP_FX_SCRATCH_BYTES, "plugin.json scratch: the state must fit");
#endif

typedef uint32_t __attribute__((__may_alias__)) U32;   /* the int16 buffers read and written a slot (two) at a time */

#if defined(ABYSS_PROF)
}  // namespace
extern "C" { uint32_t g_prof[16]; uint32_t g_prof_mark; }
namespace {
#define PROF_MARK(i) do { uint32_t c_; __asm__ __volatile__("%0 = CYCLES;" : "=d"(c_)); if ((i) >= 0) g_prof[(i) & 15] += c_ - g_prof_mark; g_prof_mark = c_; } while (0)
#else
#define PROF_MARK(i) ((void)0)
#endif
State *g_st[COOP_FX_SLOTS];                        /* .bss: the slots' position buffers (e8) */

/* ---- controls ---------------------------------------------------------------------------------------------- */

void ReadControls(State &s, const int16_t *p)
{
    const bool all = !s.knob_valid;
    for (int k = 0; k < 4; ++k) {
        if (all || p[k] != s.raw[k]) {             /* a divide only for a word that moved (cs_hall 0.3) */
            s.raw[k] = p[k];
            s.q[k] = Clamp15((p[k] - kLo[k]) * 32767 / (kHi[k] - kLo[k]));
        }
    }
    s.knob_valid = 1;
    int32_t g = p[5], iv = p[6];
    s.w_grain = g < 0 ? 0 : (g > 3 ? 3 : g);
    s.w_interval = iv < 0 ? 0 : (iv > 2 ? 2 : iv);
    s.w_drift = Clamp15(p[7]);
    s.freeze = (p[COOP_FX_LATCH] & 1) != 0;
}

/* ---- the grain build, spread over blocks ------------------------------------------------------------------ */

void BuildStart(State &s, int32_t grain)
{
    s.mode = M_BUILD;
    s.grain = grain;
    s.build_step = 0;
    s.build_pos = 0;
    s.pending = 1;
    s.stage = S_DONE;
}

/* One block's share (each step under 6 k cycles); the last one starts the grain (mode M_RUN). */
__attribute__((noinline)) void BuildStep(State &s)
{
    switch (s.build_step) {
    case 0: {                                      /* the grain's numbers */
        const int32_t hop = kHops[s.grain];
        s.hop = hop;
        s.w = 2 * hop;
        s.hb = hop / kQ;
        s.lola = 3 * hop;
        s.lk_q16 = spec_log2_q16(hop) + 216732 - 880050;     /* log2(9.96578) = 3.3070, log2(11025) = 13.4285 */
        s.dt_q16 = (hop * 65536 + 5512) / 11025;
        s.ref_q16 = (14 << 16) + spec_log2_q16(s.w) / 2;
        /* G = sqrt(2 N / W) x 1.19 (unity power through the random-phase resynthesis and the 50 % overlap-add, +1.5 dB:
         * README "Level"), Q13 */
        const uint32_t ratio_q16 = (static_cast<uint32_t>(kN) << 16) / static_cast<uint32_t>(s.w);
        s.gq13 = spec_isqrt32(ratio_q16 * 2893u);   /* 2 x 1.4125 x 2^10: Q26 under the root */
        s.build_step = s.clear_ring ? 1 : 2;
        s.build_pos = 0;
        break;
    }
    case 1: {                                      /* the input ring (only after init: a grain change keeps it) */
        U32 *w = reinterpret_cast<U32 *>(s.ring);
        for (int32_t i = 0; i < kRingLen / 2; ++i) w[i] = 0;
        s.clear_ring = 0;
        s.wp = 0;
        s.quiet = 0;
        s.build_step = 2;
        break;
    }
    case 2: {                                      /* the output rings, the tail */
        U32 *w = reinterpret_cast<U32 *>(&s.ola[0][0]);
        for (int32_t i = 0; i < kOlaMax; ++i) w[i] = 0;          /* both rings */
        U32 *e = reinterpret_cast<U32 *>(&s.e[0][0]);
        for (int32_t i = 0; i < kNb + 2; ++i) e[i] = 0;          /* both tails */
        s.build_step = 3;
        s.build_pos = 0;
        break;
    }
    case 3: {                                      /* the windows, 64 entries a block (128 made 15 k) */
        const int32_t half = s.w / 2;
        const uint32_t step = (32768u << 16) / static_cast<uint32_t>(s.w);   /* pi / W in 16-bit phase, Q16 */
        int32_t end = s.build_pos + 64;
        if (end > half + 1) end = half + 1;
        for (int32_t i = s.build_pos; i < end; ++i) {
            /* sqrt-Hann: sin(pi n / W); the analysis and synthesis windows' product sums to 1 at hop W / 2 */
            const int32_t wv = spec_sin_q15(static_cast<uint16_t>((static_cast<uint32_t>(i) * step) >> 16));
            s.wa[i] = static_cast<int16_t>(wv);
            s.ws[i] = static_cast<int16_t>((wv * static_cast<int32_t>(s.gq13) + 16384) >> 15);
        }
        s.build_pos = end;
        if (end > half) {
            s.build_step = 4;
            s.build_pos = 0;
        }
        break;
    }
    case 4: {                                      /* the bit-reversal map */
        const int32_t top = kLog2N - 2;
        s.rev[0] = 0;
        for (int32_t i = 1; i < kNb; ++i) s.rev[i] = static_cast<uint16_t>((s.rev[i >> 1] >> 1) | ((i & 1) << top));
        s.rev[kNb] = s.rev[kNb + 1] = 0;           /* the pads the kernels read ahead into */
        s.build_step = 5;
        break;
    }
    default: {                                     /* the bands, the tail's state; then run */
        for (int32_t b = 0; b <= kBands; ++b) {
            /* first bin of band b: ceil(N/2 x 2^((b - kBands) / 4)) (4 bands an octave, the top one ending at 5.5 kHz) */
            const uint32_t f = spec_exp2_q16(((b - kBands) * 65536) / 4);
            int32_t k = static_cast<int32_t>((f * static_cast<uint32_t>(kNb) + 65535) >> 16);
            if (b == 0 || k < 1) k = 1;
            if (b == kBands || k > kNt) k = kNt;
            s.edge[b] = static_cast<uint16_t>(k);
        }
        for (int32_t b = 0; b < kBands; ++b) {
            if (s.edge[b + 1] < s.edge[b]) s.edge[b + 1] = s.edge[b];
            const int32_t wd = s.edge[b + 1] - s.edge[b];
            s.inv_w[b] = static_cast<uint16_t>(wd > 1 ? 65536 / wd : (wd == 1 ? 65535 : 0));
            s.drift_off[b] = s.drift_vel[b] = 0;
            s.bmax[b] = 0;
            s.lv[b] = 0;
        }
        s.coef_valid = 0;
        s.kdrift = 0;
        s.drift_tick = 0;
        s.drift_moving = 0;
        s.drift_now = 0;
        s.kshim = 0;
        s.cur = 0;
        s.eA = -40;
        s.mA = 0;
        s.dead = 1;
        s.j = 0;
        s.stage = S_DONE;
        s.idle_hops = 0;
        s.go_idle = 0;
        s.rp = 0;
        s.hop_rp = 0;
        s.mode = M_RUN;
        break;
    }
    }
}

/* ---- the hop's stages ------------------------------------------------------------------------------------- */

/* The band centre, log2 Hz Q16: 5512.5 x 2^((b + 0.5 - kBands) / 4). */
inline int32_t BandLog2(int32_t b) { return 814515 + (2 * b + 1 - 2 * kBands) * 8192; }

/* The coefficients, bands [pos, pos + count) (README "The tail"): the gains only when a control they depend on moved
 * since the last hop (s.coef_same, decided at the hop's start), the drift walk every hop while drift is up. */
int32_t Coef(State &s, int32_t count)
{
    int32_t b = s.pos;
    const int32_t start = b;
    if (b == 0) {
        const int32_t key[5] = { s.p_decay, s.p_tone, s.p_shim, s.p_interval, s.p_freeze };
        for (int32_t i = 0; i < 5; ++i) s.coef_key[i] = key[i];
        s.coef_valid = 1;
        if (!s.coef_same) {
            /* log2 RT60: 0.2 .. 20 s, log */
            const int32_t lrt = -152170 + ((s.p_decay * 13607) >> 10);
            uint32_t u0 = spec_exp2_q16(s.lk_q16 - lrt);    /* the base decay exponent a hop, log2(1000) hop / RT */
            if (u0 > 81000) u0 = 81000;
            s.cf_u0 = u0;
            /* tone: the corner 1 .. 5 kHz, log */
            s.cf_lfc = 653113 + ((s.p_tone * 4755) >> 10);
            /* shimmer: a rate 0.5 (8^v - 1) a second -> a fraction a hop, Q16, at most 0.5 */
            uint32_t sq = 0;
            if (s.p_shim > 0 && !s.p_freeze) {
                const uint32_t e3 = spec_exp2_q16(s.p_shim * 6);
                sq = ((e3 - 65536) / 2) * static_cast<uint32_t>(s.hop) / 11025;
                if (sq > 32768) sq = 32768;
            }
            s.cf_sq = sq;
            s.kshim = sq > 0;
            /* the shimmer takes s from a bin and gives 0.9 s to its interval: the flat-spectrum loss 0.1 s is made up
             * in the tail's gain, so the decay a hop of a flat tail stays g (the RT60 holds with shimmer on) */
            s.cf_comp = static_cast<uint32_t>((1u << 31) / (65536u - sq / 10));    /* Q15 */
            s.cf_s9 = (sq * 58982u) >> 16;
            s.cf_cmax = 0;
        }
        /* drift: each band's offset walks at up to `drift` cents a second, bounded to +-50 cents; it moves the tail on
         * every other hop, by two hops' walk (half the drift pass's cost, the same speed) */
        s.cf_dq8 = (s.p_drift * 75) >> 3;
        s.cf_dstep = static_cast<int32_t>((static_cast<uint32_t>(s.cf_dq8) * static_cast<uint32_t>(s.dt_q16) * 8u) >> 16);
        s.cf_any = 0;
        s.drift_now = s.drift_tick && (s.cf_dq8 > 0 || s.drift_moving);
        if (!s.drift_tick) s.kdrift = 0;           /* no drift pass on the hop between */
    }
    const bool drift = s.drift_now != 0;           /* moving, or was (its offsets settle to still) */
    if (s.coef_same && !drift) {
        s.pos = kBands;
        return kBands - start;
    }
    int32_t end = b + count;
    if (end > kBands) end = kBands;
    for (; b < end; ++b) {
        BandCoef &bc = s.bc[b];
        if (!s.coef_same) {
            const int32_t lf = BandLog2(b);
            int32_t d = lf - s.cf_lfc;
            if (d < 0) d = 0;
            const uint32_t factor12 = (65536u + 3u * static_cast<uint32_t>(d)) >> 4;   /* RT falls as 1 + 3 octaves */
            uint32_t u = (s.cf_u0 * factor12) >> 12;
            if (u > (16u << 16)) u = 16u << 16;
            const uint32_t g = spec_exp2_q16(-static_cast<int32_t>(u));           /* Q16, < 65536 */
            const uint32_t a = 65536u - g;
            const uint32_t hi = a >> 12, fr = a & 4095;
            const uint32_t h = hi >= 16 ? abyss_h17[16]
                                        : abyss_h17[hi] - (((abyss_h17[hi] - abyss_h17[hi + 1]) * fr) >> 12);
            uint32_t c = (a * h) >> 15;                               /* Q15 */
            if (lf < 435412) {                     /* the low cut: 12 dB an octave below 100 Hz */
                c = (c * spec_exp2_q16(2 * (lf - 435412))) >> 16;
            }
            if (c > 32767) c = 32767;
            if (s.p_freeze) {
                bc.g1 = 32767;                     /* with rounding, an exact hold of 14-bit values */
                bc.g2 = 0;
                bc.c = 0;
            } else {
                uint32_t gp = (g * s.cf_comp) >> 15;
                if (gp > 65536) gp = 65536;
                uint32_t g1 = ((gp >> 1) * (65536u - s.cf_sq)) >> 16;
                if (g1 > 32767) g1 = 32767;
                bc.g1 = static_cast<int16_t>(g1);
                bc.g2 = static_cast<int16_t>(((gp >> 1) * s.cf_s9) >> 16);
                bc.c = static_cast<int16_t>(c);
            }
            if (static_cast<uint32_t>(bc.c) > s.cf_cmax) s.cf_cmax = static_cast<uint32_t>(bc.c);
        }
        if (drift) {
            int32_t delta = 0;
            const int32_t dq8 = s.cf_dq8;
            if (dq8 > 0) {
                int32_t v = s.drift_vel[b] +
                            ((static_cast<int32_t>(spec_rand(&s.seed_drift) >> 16) - 32768) * s.cf_dstep >> 15);
                if (v > dq8) v = dq8;
                if (v < -dq8) v = -dq8;
                const int32_t old = s.drift_off[b];
                int32_t off = old + ((v * 2 * s.dt_q16) >> 16);
                if (off > 12800) { off = 12800; v = -v; }
                if (off < -12800) { off = -12800; v = -v; }
                s.drift_vel[b] = v;
                s.drift_off[b] = off;
                delta = off - old;
            } else {
                s.drift_vel[b] = 0;
            }
            s.dq[b] = -((delta * 9690) >> 16);                     /* 2^(-delta / 1200) - 1, linear, Q16 */
            s.cf_any |= delta;
        }
    }
    s.pos = b;
    if (b >= kBands) {                             /* the last band: what the passes need */
        if (!s.coef_same) s.cbits = Bits(s.cf_cmax);
        if (drift) {
            s.dq[kBands] = s.dq[kBands - 1];
            s.drift_moving = s.cf_any != 0;
            s.kdrift = s.drift_moving;
            if (s.kdrift) {
                for (int32_t k = 0; k < kBands; ++k) {
                    s.bc[k].dq24 = s.dq[k] << 8;
                    s.bc[k].ddq24 = ((s.dq[k + 1] - s.dq[k]) * static_cast<int32_t>(s.inv_w[k])) >> 8;
                }
            }
        }
    }
    return b - start;
}

/* The input frame: the last W samples of the ring, windowed, zero-padded to N; samples [pos, pos + count). */
int32_t Frame(State &s, int32_t count)
{
    const int32_t w = s.w, half = w / 2;
    int32_t n = s.pos, end = n + count;
    if (end > w) end = w;
    const int32_t start = n;
    int16_t *const out = s.buf0;
    while (n < end) {
        int32_t ri = (s.frame_base + n) & (kRingLen - 1);
        int32_t seg = end - n;                     /* up to the ring's wrap and the window's middle */
        if (seg > kRingLen - ri) seg = kRingLen - ri;
        if (n <= half && seg > half + 1 - n) seg = half + 1 - n;
        const int16_t *x = s.ring + ri;
        int16_t *o = out + n;
#if defined(__bfin__) && !defined(ABYSS_C)
        abyss_frame_asm(o, x, s.wa + (n <= half ? n : w - n), n <= half ? 2 : -2, seg);
#else
        if (n <= half) {
            const int16_t *wv = s.wa + n;
            for (int32_t i = 0; i < seg; ++i) o[i] = MulFr(x[i], wv[i]);
        } else {
            const int16_t *wv = s.wa + (w - n);
            for (int32_t i = 0; i < seg; ++i) o[i] = MulFr(x[i], wv[-i]);
        }
#endif
        n += seg;
    }
    s.pos = n;
    if (n >= w) {                                  /* the zero pad */
        U32 *z = reinterpret_cast<U32 *>(out);
        for (int32_t i = w / 2; i < kN / 2; ++i) z[i] = 0;
    }
    return n - start;
}

/* Before the tail passes: the exponent of the new tail (eB) from the old one's and the input's bounds, the shifts. */
void TailBegin(State &s)
{
    const int32_t ba = Bits(s.mA) + s.eA;
    int32_t eb;
    if (s.in_on) {
        const int32_t bi = s.cbits + s.e_fwd + 1;  /* the input term < 1.375 x 2^15 x c / 2^15 x 2^e_fwd */
        eb = (ba > bi ? ba : bi) - 13;
    } else {
        eb = ba - 14;
    }
    if (eb < -48) eb = -48;
    s.eB = eb;
    s.sh_t = ClampShift(15 + eb - s.eA);
    s.sh_i = ClampShift(14 + eb - s.e_fwd);
    /* rounding: the input term always; the tail term while the input plays, and in a hold (exact: g1 32767, values
     * under 2^14); a decaying tail with no input truncates, so it always reaches zero (no tail stuck at a small value) */
    s.rnd_i = s.sh_i ? 1 << (s.sh_i - 1) : 0;
    s.rnd_t = ((s.in_on || s.p_freeze) && s.sh_t) ? 1 << (s.sh_t - 1) : 0;
    s.mB = 0;
    s.e[s.cur ^ 1][0] = 0;
}

/* Pass 1, the input: for natural bins [pos, pos + count), band by band, the input term (|X| from its slot of the
 * spectrum in buf0, times the band's gain) into the new tail buffer; zeros when the input is off. On the Blackfin the
 * slice is abyss_in_run_asm (abyss_bfin.S: the band loop in the kernel), the same bits. */
int32_t InRun(State &s, int32_t count)
{
    int16_t *const en = s.e[s.cur ^ 1];
    int32_t k = s.pos, end = k + count;
    if (end > kNt) end = kNt;
    const int32_t start = k;
    if (k == 0) k = 1;
    if (!s.in_on) {
        for (; k < end; ++k) en[k] = 0;
    } else {
        const U32 *const x = reinterpret_cast<const U32 *>(s.buf0);
        const uint16_t *const rev = s.rev;
        const int32_t shi = s.sh_i, rni = s.rnd_i;
        int32_t b = s.bin_b;
#if defined(__bfin__) && !defined(ABYSS_C)
        RunArgs ra = { rev, x, en, k, end, s.edge, s.bc, s.bmax, b, 0, 0, rni, shi };
        abyss_in_run_asm(&ra);
        k = end;
        b = ra.b;
#endif
        while (k < end) {
            while (k >= s.edge[b + 1]) ++b;
            int32_t bend = s.edge[b + 1];
            if (bend > end) bend = end;
            const int32_t c = s.bc[b].c, c38 = (3 * c) >> 3;
            for (; k < bend; ++k) {
                const uint32_t a2 = Abs2(x[rev[k]]);
                const int32_t ar = static_cast<int16_t>(a2) >> 1, ai = static_cast<int32_t>(a2 >> 16) >> 1;
                const int32_t mx = ar > ai ? ar : ai, mn = ar > ai ? ai : ar;
                /* |X| / 2 as mx + 3/8 mn: 0 .. +6.8 % (a constant 4 % on average, in the level's calibration) */
                en[k] = static_cast<int16_t>((mx * c + mn * c38 + rni) >> shi);
            }
        }
        s.bin_b = b;
    }
    s.pos = end;
    return end - start;
}

/* Pass 2, drift (only while it moves): the old tail read at each bin's moved position, interpolated, into buf0 (free
 * once the input pass has read the spectrum). Two zero pads after it, as the tail buffers have. */
int32_t DriftRun(State &s, int32_t count)
{
    const int16_t *const eo = s.e[s.cur];
    int16_t *const out = s.buf0;
    int32_t k = s.pos, end = k + count;
    if (end > kNt) end = kNt;
    const int32_t start = k;
    int32_t b = s.bin_b;
    while (k < end) {
        while (k >= s.edge[b + 1] && b < kBands - 1) ++b;
        int32_t bend = s.edge[b + 1];
        if (bend > end || bend <= k) bend = end;
        const BandCoef &bc = s.bc[b];
        const int32_t ddq24 = bc.ddq24;
        int32_t dq24 = bc.dq24 + (k - s.edge[b]) * ddq24;
        for (; k < bend; ++k) {
            const int32_t p = (k << 16) + static_cast<int16_t>(k) * static_cast<int16_t>(dq24 >> 8);
            dq24 += ddq24;
            int32_t i = p >> 16;
            if (i > kNb) i = kNb;
            if (i < 0) i = 0;
            const int32_t a = eo[i];
            out[k] = static_cast<int16_t>(a + ((static_cast<int16_t>(eo[i + 1] - a) * static_cast<int16_t>((p >> 1) & 0x7fff)) >> 15));
        }
    }
    s.bin_b = b;
    s.pos = end;
    if (end >= kNt) {
        out[0] = 0;
        out[kNt] = out[kNt + 1] = 0;               /* what the shimmer reads past the top: silence, as the tail has */
    }
    return end - start;
}

/* The tail the passes below read: the drifted copy while drift moves, else the old tail. */
inline const int16_t *TailSrc(State &s) { return s.kdrift ? s.buf0 : s.e[s.cur]; }

inline int16_t Lerp(int32_t x0, int32_t x1, int32_t w)
{
    return static_cast<int16_t>(x0 + ((static_cast<int16_t>(x1 - x0) * w) >> 15));
}

/* Pass 3, shimmer: the source tail read at k / ratio into buf1, for natural bins [pos, pos + count). The read position
 * is (a k) / d (oct 1 / 2, 5th 2 / 3, oct + 5th 1 / 3): whole part i, the remainder's weight 0, 1/3, 1/2 or 2/3
 * (Q15) between src[i] and src[i + 1]. `count` is rounded down to whole groups of 6 bins (the passes start at bin 0,
 * so a slice starts on a group); the last few bins before nb are done one by one. */
int32_t ShimRun(State &s, int32_t count)
{
    const int16_t *const src = TailSrc(s);
    int16_t *const out = s.buf1;
    int32_t k = s.pos;
    const int32_t start = k;
    count -= count % 6;
    if (count < 6) count = 6;
    int32_t end = k + count;
    if (end > kNt) end = (kNt + 5) / 6 * 6;        /* whole groups past kNt: buf1 has the room (kShimPad) */
    const int32_t whole = end;                     /* every slice is whole groups */
    /* streams with the last source value carried: the same values as Lerp at the group's weights (x 16384 >> 15 is
     * >> 1) */
    int16_t *o = out + k;
#if defined(__bfin__) && !defined(ABYSS_C)
    if (whole > k) {
        const int32_t iv = s.p_interval;
        abyss_shim_asm(src + (iv == 0 ? k / 2 : (iv == 1 ? 2 * (k / 3) : k / 3)), o, (whole - k) / (iv == 0 ? 2 : 3), iv);
    }
#else
    if (s.p_interval == 0) {                       /* oct: k / 2 */
        const int16_t *sp = src + k / 2;
        int32_t x0 = *sp++;
        for (int32_t g = (whole - k) / 2; g > 0; --g) {
            const int32_t x1 = *sp++;
            o[0] = static_cast<int16_t>(x0);
            o[1] = static_cast<int16_t>(x0 + ((x1 - x0) >> 1));
            o += 2;
            x0 = x1;
        }
    } else if (s.p_interval == 2) {                /* oct + 5th: k / 3 */
        const int16_t *sp = src + k / 3;
        int32_t x0 = *sp++;
        for (int32_t g = (whole - k) / 3; g > 0; --g) {
            const int32_t x1 = *sp++;
            const int16_t d = static_cast<int16_t>(x1 - x0);
            o[0] = static_cast<int16_t>(x0);
            o[1] = static_cast<int16_t>(x0 + ((d * 10923) >> 15));
            o[2] = static_cast<int16_t>(x0 + ((d * 21845) >> 15));
            o += 3;
            x0 = x1;
        }
    } else {                                       /* 5th: 2 k / 3 */
        const int16_t *sp = src + 2 * (k / 3);
        int32_t x0 = *sp++;
        for (int32_t g = (whole - k) / 3; g > 0; --g) {
            const int32_t x1 = *sp++, x2 = *sp++;
            o[0] = static_cast<int16_t>(x0);
            o[1] = static_cast<int16_t>(x0 + ((static_cast<int16_t>(x1 - x0) * 21845) >> 15));
            o[2] = static_cast<int16_t>(x1 + ((static_cast<int16_t>(x2 - x1) * 10923) >> 15));
            o += 3;
            x0 = x2;
        }
    }
#endif
    s.pos = end;
    return end - start;
}

/* Pass 4, the tail: for natural bins [pos, pos + count), band by band, the new tail = (old x g1 + shimmer source x g2
 * + rounding) >> shift + the input term (already in the new buffer), at most kEMax; each band's loudest bin noted.
 * On the Blackfin the slice is abyss_tail_run_asm (abyss_bfin.S: the band loop in the kernel), the same bits. */
int32_t TailRun(State &s, int32_t count)
{
    const int16_t *const eo = TailSrc(s);
    const int16_t *const sh = s.kshim ? s.buf1 : eo;   /* without shimmer g2 is 0: any stream will do */
    int16_t *const en = s.e[s.cur ^ 1];
    const int32_t sht = s.sh_t, rnt = s.rnd_t;
    int32_t k = s.pos, end = k + count;
    if (end > kNt) end = kNt;
    const int32_t start = k;
    if (k == 0) {
        k = 1;
        s.bin_b = 0;
        s.band_max = 0;
    }
    int32_t b = s.bin_b, bmax = s.band_max, mb = static_cast<int32_t>(s.mB);
#if defined(__bfin__) && !defined(ABYSS_C)
    RunArgs ra = { eo, sh, en, k, end, s.edge, s.bc, s.bmax, b, bmax, mb, rnt, sht };
    abyss_tail_run_asm(&ra);
    k = end;
    b = ra.b;
    bmax = ra.bmax;
    mb = ra.mb;
#endif
    while (k < end) {
        while (k >= s.edge[b + 1]) {               /* next band */
            s.bmax[b] = static_cast<uint16_t>(bmax);
            if (bmax > mb) mb = bmax;
            bmax = 0;
            ++b;
        }
        int32_t bend = s.edge[b + 1];
        if (bend > end) bend = end;
        const int16_t g1 = s.bc[b].g1, g2 = s.bc[b].g2;
        for (; k < bend; ++k) {
            const int32_t acc = eo[k] * g1 + sh[k] * g2 + rnt;
            int32_t v = (acc >> sht) + en[k];
            if (v > kEMax) v = kEMax;
            en[k] = static_cast<int16_t>(v);
            if (v > bmax) bmax = v;
        }
    }
    s.bin_b = b;
    s.band_max = bmax;
    s.mB = static_cast<uint32_t>(mb);
    s.pos = end;
    return end - start;
}

void TailEnd(State &s)
{
    if (s.band_max > static_cast<int32_t>(s.mB)) s.mB = static_cast<uint32_t>(s.band_max);
    for (int32_t b = s.bin_b; b < kBands; ++b) {   /* the last band's max; any empty bands after it */
        s.bmax[b] = static_cast<uint16_t>(b == s.bin_b ? s.band_max : 0);
    }
    s.cur ^= 1;
    s.eA = s.eB;
    s.mA = s.mB;
    /* the floor: the loudest bin under N / 64 (its sine under about 0.1 LSB) */
    s.dead = s.mB == 0 || Bits(s.mB) + s.eB <= kLog2N - 6;
}

/* The phases' start and step through the codebook for this hop: a random offset and an odd random step, so every
 * slot gets an independent phase. */
void SynthBegin(State &s)
{
    const uint32_t r = spec_rand(&s.seed);
    s.ph_off = static_cast<int32_t>(r & 1023);
    s.ph_step = static_cast<int32_t>(((r >> 10) & 1022) | 1);
}

/* Pass 5, the synthesis: slots [pos, pos + count), each slot's bin from the new tail at a random phase from the
 * codebook, into buf0. On the Blackfin abyss_synth_asm (abyss_bfin.S), the same bits. */
int32_t SynthRun(State &s, int32_t count)
{
    const int16_t *const en = s.e[s.cur];          /* the tail the tail pass wrote */
    U32 *const y = reinterpret_cast<U32 *>(s.buf0);
    int32_t p = s.pos, end = p + count;
    if (end > kNb) end = kNb;
    const int32_t start = p;
    if (p == 0) {                                  /* DC and Nyquist: silent */
        y[0] = 0;
        p = 1;
    }
    if (p < end) {
        const int32_t st = s.ph_step;
        const int32_t ph = (s.ph_off + p * st) & 1023;
#if defined(__bfin__) && !defined(ABYSS_C)
        abyss_synth_asm(en, s.rev + p, y + p, abyss_ph1024 + ph, st * 4, abyss_ph1024, end - p);
        p = end;
#else
        const uint16_t *const rev = s.rev;
        int32_t i = ph;
        for (; p < end; ++p) {
            const uint32_t v = static_cast<uint16_t>(en[rev[p]]);
            y[p] = MulFr2(v | (v << 16), abyss_ph1024[i]);
            i = (i + st) & 1023;
        }
#endif
    }
    s.pos = p;
    return p - start;
}

/* The display levels: log2 of each band's loudest bin, 0 at -60 dB re a full-scale noise band. */
__attribute__((noinline)) void Pub(State &s)
{
    for (int32_t b = 0; b < kBands; ++b) {
        int32_t v = 0;
        const uint32_t m = s.bmax[b];
        if (m) {
            /* log2 m, the mantissa taken as linear (within 0.09 of an octave: a display) */
            const int32_t bits = Bits(m);
            const int32_t lm = ((bits - 1) << 16) + static_cast<int32_t>(((m << (16 - bits)) & 0x7fff) << 1);
            int32_t l = lm + (s.eB << 16) - s.ref_q16 + 10 * 65536;
            if (l < 0) l = 0;
            if (l > 10 * 65536) l = 10 * 65536;
            v = (l * 51) >> 17;
            if (v > 255) v = 255;
        }
        s.lv[b] = static_cast<uint8_t>(v);
    }
    for (int32_t b = kBands - 2; b >= 0; --b) {    /* a band with no bin takes the next one's */
        if (s.edge[b + 1] == s.edge[b]) s.lv[b] = s.lv[b + 1];
    }
    s.pub_ready = 1;
}

/* Window the inverse output and add it into the output rings from ola_start, samples [pos, pos + count): the left
 * side from the frame's start, the right from half a period on (kROffset). The sums saturate (a very loud frame clips
 * instead of wrapping). */
int32_t Ola(State &s, int32_t count)
{
    const int32_t w = s.w, half = w / 2, lola = s.lola;
    int32_t n = s.pos, end = n + count;
    if (end > w) end = w;
    const int32_t start = n;
    const int16_t sl = static_cast<int16_t>(s.shl);
    while (n < end) {
        int32_t idx = s.ola_start + n;
        if (idx >= lola) idx -= lola;
        const int32_t nr = (n + kROffset) & (kN - 1);
        int32_t seg = end - n;                     /* up to the ring's wrap, the window's middle, the frame's wrap */
        if (seg > lola - idx) seg = lola - idx;
        if (n <= half && seg > half + 1 - n) seg = half + 1 - n;
        if (seg > kN - nr) seg = kN - nr;
        int16_t *ol = s.ola[0] + idx;
        int16_t *orr = s.ola[1] + idx;
        const int16_t *xl = s.buf0 + n;
        const int16_t *xr = s.buf0 + nr;
        const int16_t *wv = s.ws + (n <= half ? n : w - n);
        const int32_t step = n <= half ? 1 : -1;
#if defined(__bfin__) && !defined(ABYSS_C)
        abyss_ola_asm(ol, orr, xl, xr, wv, 2 * step, sl, seg);
#else
        for (int32_t i = 0; i < seg; ++i) {
            const int32_t wq = *wv;
            wv += step;
            ol[i] = AddSat16(ol[i], static_cast<int16_t>(ShlSat(xl[i] * wq, sl) >> 16));
            orr[i] = AddSat16(orr[i], static_cast<int16_t>(ShlSat(xr[i] * wq, sl) >> 16));
        }
#endif
        n += seg;
    }
    s.pos = n;
    return n - start;
}

/* The shift that takes the inverse's output (x_true = x_out x 2^e) times ws (Q13) into the ring's int16, as a left
 * shift of the product to the word's high half: 16 - (13 - e), within -31 .. 31 (ShlSat saturates the loud side). */
int32_t OlaShift(int32_t e)
{
    int32_t t = 3 + e;
    if (t < -31) t = -31;
    if (t > 31) t = 31;
    return t;
}

uint32_t HopTotal(const State &s)
{
    const uint32_t bin = kCycInBin + kCycTailBin + (s.kshim_est ? kCycShimBin : 0) + (s.kdrift_est ? kCycDriftBin : 0);
    uint32_t t = kCycCoefFixed + (s.coef_same ? 0u : kBands * kCycCoefBand) + (s.kdrift_est ? kBands * kCycDriftBand : 0u) +
                 kCycPub + static_cast<uint32_t>(kNt) * bin + static_cast<uint32_t>(kNb) * kCycSynthBin +
                 spec_job_units(kLog2N) * kCycFftUnit +
                 static_cast<uint32_t>(s.w) * kCycOlaSample;
    if (s.in_on) t += static_cast<uint32_t>(s.w) * kCycFrameSample + spec_job_units(kLog2N) * kCycFftUnit;
    return t;
}

inline uint32_t Spend(uint32_t budget, uint32_t used) { return budget > used ? budget - used : 0; }

inline int32_t Items(uint32_t budget, uint32_t per)
{
    const uint32_t n = budget / per;
    return n < 1 ? 1 : (n > 0x7fffffffu ? 0x7fffffff : static_cast<int32_t>(n));
}

/* Run the hop's work for about `budget` cycles (kNoLimit: to the end); returns the estimated cycles spent. */
uint32_t Work(State &s, uint32_t budget)
{
    const uint32_t given = budget;
    uint32_t over = 0;                             /* a transform half spent past the budget */
    while (s.stage != S_DONE) {
        if (budget == 0) break;
#if defined(ABYSS_PROF)
        const int32_t st0 = s.stage;
        uint32_t c0;
        __asm__ __volatile__("%0 = CYCLES;" : "=d"(c0));
#endif
        switch (s.stage) {
        case S_COEF: {
            const uint32_t per = s.coef_same ? kCycDriftBand : kCycCoefBand + kCycDriftBand;
            budget = Spend(budget, static_cast<uint32_t>(Coef(s, Items(budget, per))) * per);
            if (s.pos >= kBands) {
                s.stage = s.in_on ? S_FRAME : S_IN;
                s.pos = 0;
                s.bin_b = 0;
            }
            break;
        }
        case S_FRAME:
            budget = Spend(budget, static_cast<uint32_t>(Frame(s, Items(budget, kCycFrameSample))) * kCycFrameSample);
            if (s.pos >= s.w) {
                spec_job_start(&s.job, s.buf0, kLog2N, 0, 0);
                s.stage = S_FWD;
            }
            break;
        case S_FWD:
        case S_INV: {
            uint32_t units = s.job.left;
            if (budget != kNoLimit) {
                if (units > kFftChunk) units = kFftChunk;
                if (budget != given) {             /* a half waits for the next block's start */
                    budget = 0;
                    break;
                }
            }
            const uint32_t before = s.job.left;
            spec_job_run(&s.job, units);
            const uint32_t cost = (before - s.job.left) * kCycFftUnit;
            if (budget != kNoLimit && cost > budget) over += cost - budget;
            budget = Spend(budget, cost);
            if (!spec_job_done(&s.job)) {
                if (budget != kNoLimit) budget = 0;
                break;
            }
            if (s.stage == S_FWD) {
                s.e_fwd = s.job.exponent;
                s.stage = S_IN;
                s.pos = 0;
                s.bin_b = 0;
            } else {
                s.shl = OlaShift(s.job.exponent);
                s.ola_start = s.hop_rp + s.hop;
                if (s.ola_start >= s.lola) s.ola_start -= s.lola;
                s.stage = S_OLA;
                s.pos = 0;
            }
            break;
        }
        case S_IN:
            if (s.pos == 0) TailBegin(s);
            budget = Spend(budget, static_cast<uint32_t>(InRun(s, Items(budget, kCycInBin))) * kCycInBin);
            if (s.pos >= kNt) {
                s.stage = s.kdrift ? S_DRIFT : (s.kshim ? S_SHIM : S_TAIL);
                s.pos = 0;
                s.bin_b = 0;
            }
            break;
        case S_DRIFT:
            budget = Spend(budget, static_cast<uint32_t>(DriftRun(s, Items(budget, kCycDriftBin))) * kCycDriftBin);
            if (s.pos >= kNt) {
                s.stage = s.kshim ? S_SHIM : S_TAIL;
                s.pos = 0;
                s.bin_b = 0;
            }
            break;
        case S_SHIM:
            budget = Spend(budget, static_cast<uint32_t>(ShimRun(s, Items(budget, kCycShimBin))) * kCycShimBin);
            if (s.pos >= kNt) {
                s.stage = S_TAIL;
                s.pos = 0;
                s.bin_b = 0;
            }
            break;
        case S_TAIL:
            budget = Spend(budget, static_cast<uint32_t>(TailRun(s, Items(budget, kCycTailBin))) * kCycTailBin);
            if (s.pos >= kNt) {
                TailEnd(s);
                s.stage = S_PUB;
            }
            break;
        case S_PUB:
            Pub(s);
            budget = Spend(budget, kCycPub);
            SynthBegin(s);
            s.stage = S_SYNTH;
            s.pos = 0;
            break;
        case S_SYNTH:
            budget = Spend(budget, static_cast<uint32_t>(SynthRun(s, Items(budget, kCycSynthBin))) * kCycSynthBin);
            if (s.pos >= kNb) {
                spec_job_start(&s.job, s.buf0, kLog2N, 1, s.eB);
                s.stage = S_INV;
            }
            break;
        case S_OLA:
            budget = Spend(budget, static_cast<uint32_t>(Ola(s, Items(budget, kCycOlaSample))) * kCycOlaSample);
            if (s.pos >= s.w) {
                s.stage = S_DONE;
                s.pending = 0;                     /* the new grain plays from the next hop */
            }
            break;
        default:
            s.stage = S_DONE;
            break;
        }
#if defined(ABYSS_PROF)
        {
            uint32_t c1;
            __asm__ __volatile__("%0 = CYCLES;" : "=d"(c1));
            g_prof[st0] += c1 - c0;
        }
#endif
    }
    return given == kNoLimit ? 0 : given - budget + over;
}

void StartHop(State &s)
{
    if (s.stage != S_DONE) Work(s, kNoLimit);      /* never: the hop's last block finishes it */
    s.hop_rp = s.rp;
    s.p_decay = s.q[P_DECAY];
    s.p_tone = s.q[P_TONE];
    s.p_shim = s.q[P_SHIMMER];
    s.p_interval = s.w_interval;
    s.p_drift = s.w_drift;
    s.p_freeze = s.freeze;
    s.in_on = !s.freeze && s.quiet < s.w;
    if (!s.in_on && s.dead) {                      /* nothing to play: the hop is skipped */
        s.stage = S_DONE;
        s.pending = 0;                             /* the new grain runs (on silence) */
        if (s.idle_hops < 1000) ++s.idle_hops;
        /* every frame added so far has been read (2 hops) and the filters flushed (a hop more); the input ring and the
         * decimators hold zeros */
        if (s.idle_hops >= 4 && s.quiet >= s.w + s.hop) s.go_idle = 1;
        return;
    }
    s.idle_hops = 0;
    s.frame_base = (s.wp - s.w) & (kRingLen - 1);
    const int32_t key[5] = { s.p_decay, s.p_tone, s.p_shim, s.p_interval, s.p_freeze };
    s.coef_same = s.coef_valid;
    for (int32_t i = 0; i < 5; ++i)
        if (s.coef_key[i] != key[i]) s.coef_same = 0;
    s.kshim_est = s.p_shim > 0 && !s.p_freeze;
    s.drift_tick ^= 1;
    s.kdrift_est = s.drift_tick && (s.p_drift > 0 || s.drift_moving);
    s.stage = S_COEF;
    s.pos = 0;
    s.credit = 0;
    const uint32_t blocks = static_cast<uint32_t>(s.hb - 1);
    s.quota = (HopTotal(s) + blocks - 1) / blocks;
}

/* ---- idle, display ------------------------------------------------------------------------------------------ */

inline bool Silent(const int32_t *l, const int32_t *r)
{
    uint32_t any = 0;
    for (int32_t i = 0; i < kBlock; ++i) any |= static_cast<uint32_t>(l[i]) | static_cast<uint32_t>(r[i]);
    return (any >> 16) == 0;
}

void Publish(State &s)
{
    if (s.pub_ready) {
        for (int32_t i = 0; i < 12; ++i) {
            uint32_t word = 0;
            for (int32_t k = 0; k < 4; ++k) {
                const int32_t b = 4 * i + k;
                if (b < kBands) word |= static_cast<uint32_t>(s.lv[b]) << (8 * k);
            }
            s.disp.level[i] = word;
        }
        s.disp.seq = s.disp.seq + 1;
        s.pub_ready = 0;
    }
    s.disp.flags = (s.pending ? ABYSS_F_PENDING : 0u) | (s.freeze ? ABYSS_F_FROZEN : 0u) |
                   (s.mode == M_IDLE ? ABYSS_F_IDLE : 0u);
    s.disp.grain = static_cast<uint32_t>(s.grain < 0 ? s.w_grain : s.grain);
}

/* ---- the effect -------------------------------------------------------------------------------------------- */

int init(int slot)
{
    if (slot < 0 || slot >= COOP_FX_SLOTS) return -1;
    uint32_t bytes = 0;
    State *p = static_cast<State *>(coop_fx_scratch(slot, &bytes));
    g_st[slot] = (p && bytes >= sizeof(State)) ? p : nullptr;
    if (!g_st[slot]) return -1;
    State &s = *p;                                 /* the small state here: the buffers are cleared by renders */
    s.disp.magic = ABYSS_MAGIC;
    s.disp.seq = 0;
    s.disp.flags = ABYSS_F_PENDING;
    s.disp.grain = 2;
    for (int32_t i = 0; i < 12; ++i) s.disp.level[i] = 0;
    for (int32_t i = 0; i < kBands + 4; ++i) s.lv[i] = 0;
    s.knob_valid = 0;
    s.freeze = 0;
    s.mix_s = -1;                                  /* the first block takes the mix as it is */
    s.mix_ph = -1;
    s.clear_ring = 1;
    s.wp = 0;
    s.quiet = 0;
    s.pub_ready = 0;
    s.seed = 0x9E3779B9u;
    s.seed_drift = 0x7F4A7C15u;
    s.stage = S_DONE;
    s.j = 0;
    s.go_idle = 0;
    s.idle_hops = 0;
    s.rp = 0;
    s.lola = 3 * kHops[0];
    s.fade_left = 0;
    s.grain = -1;                                  /* the first render builds the grain its word names */
    s.mode = M_BUILD;
    s.build_step = -1;
    s.pending = 1;
    s.dec1.Init();
    s.dec2.Init();
    for (int32_t c = 0; c < 2; ++c) {
        s.up2[c].Init();
        s.up1[c].Init();
    }
    return 0;
}

void render(int slot, int32_t *l, int32_t *r, const int16_t *params, int n)
{
    if (slot < 0 || slot >= COOP_FX_SLOTS || !g_st[slot]) return;   /* not bound: dry */
    State &s = *g_st[slot];
    PROF_MARK(-1);
    if (n != kBlock) return;
    ReadControls(s, params);

    if (s.mode == M_IDLE) {
        if (s.w_grain != s.grain) {
            BuildStart(s, s.w_grain);              /* nothing plays: rebuild at once */
        } else if (Silent(l, r)) {
            Publish(s);
            return;                                /* the silent input passes as it came */
        } else {
            s.mode = M_RUN;                        /* awake: a hop starts with this block */
            s.j = 0;
            s.idle_hops = 0;
            s.go_idle = 0;
            s.dec1.Init();
            s.dec2.Init();
            for (int32_t c = 0; c < 2; ++c) {
                s.up2[c].Init();
                s.up1[c].Init();
            }
        }
    }
    if (s.mode == M_BUILD && s.build_step < 0) {   /* the first render after init */
        BuildStart(s, s.w_grain);
    } else if (s.mode == M_RUN && s.w_grain != s.grain) {
        s.mode = M_FADE;                           /* a grain change: fade the old tail out, then rebuild */
        s.fade_left = kFadeBlocks;
        s.pending = 1;
        s.stage = S_DONE;
    } else if (s.mode == M_BUILD && s.w_grain != s.grain && s.build_step > 0) {
        BuildStart(s, s.w_grain);                  /* changed again while building */
    }

    PROF_MARK(15);
    /* the input: mono, two halvings, into the ring */
    int16_t *const din = s.dec1.in();
#if defined(__bfin__) && !defined(ABYSS_C)
    abyss_mono_asm(l, r, din, kBlock);
#else
    for (int32_t i = 0; i < kBlock; ++i) din[i] = static_cast<int16_t>(((l[i] >> 16) + (r[i] >> 16)) >> 1);
#endif
    s.dec1.Run(s.dec2.in(), kHalfN);
    s.dec2.Run(s.q11, kQ);
    if (!s.clear_ring) {
        int32_t any = 0;
        int16_t *const ring = s.ring + s.wp;       /* a block never straddles the ring's end */
        for (int32_t i = 0; i < kQ; ++i) {
            ring[i] = s.q11[i];
            any |= s.q11[i];
        }
        s.wp = (s.wp + kQ) & (kRingLen - 1);
        if (any) s.quiet = 0;
        else if (s.quiet < (1 << 20)) s.quiet += kQ;
    }

    PROF_MARK(12);
    /* the hop's work */
    if (s.mode == M_RUN) {
        if (s.j == 0) StartHop(s);
        if (s.j == s.hb - 1) {
            Work(s, kNoLimit);                     /* the hop's last block finishes it */
        } else {
            const int32_t give = static_cast<int32_t>(s.quota) + s.credit;
            const int32_t used = give > 0 ? static_cast<int32_t>(Work(s, static_cast<uint32_t>(give))) : 0;
            s.credit = give - used;
            if (s.credit < -2 * static_cast<int32_t>(s.quota)) s.credit = -2 * static_cast<int32_t>(s.quota);
            if (s.credit > static_cast<int32_t>(s.quota) / 2) s.credit = static_cast<int32_t>(s.quota) / 2;
        }
        if (++s.j >= s.hb) s.j = 0;
    } else if (s.mode == M_BUILD) {
        BuildStep(s);
    }

    PROF_MARK(-1);
    /* the wet: from the output rings (a ramp while fading), back to 44.1 kHz */
    int16_t *const wl = s.up2[0].in();
    int16_t *const wr = s.up2[1].in();
    if (s.mode == M_RUN || s.mode == M_FADE) {
        int16_t *const ol = &s.ola[0][s.rp];
        int16_t *const orr = &s.ola[1][s.rp];
        if (s.mode == M_FADE) {
            const int32_t g0 = s.fade_left * kQ;   /* the ramp: g0 / 64 down to (g0 - 16) / 64 */
            for (int32_t i = 0; i < kQ; ++i) {
                wl[i] = static_cast<int16_t>((ol[i] * (g0 - i)) >> 6);
                wr[i] = static_cast<int16_t>((orr[i] * (g0 - i)) >> 6);
            }
        } else {
            for (int32_t i = 0; i < kQ; ++i) {
                wl[i] = ol[i];
                wr[i] = orr[i];
            }
        }
        U32 *const zl = reinterpret_cast<U32 *>(ol);
        U32 *const zr = reinterpret_cast<U32 *>(orr);
        for (int32_t i = 0; i < kQ / 2; ++i) zl[i] = zr[i] = 0;
        s.rp += kQ;
        if (s.rp >= s.lola) s.rp = 0;
    } else {
        for (int32_t i = 0; i < kQ; ++i) wl[i] = wr[i] = 0;
    }
    for (int32_t c = 0; c < 2; ++c) {
        s.up2[c].Run(s.up1[c].in(), kQ);          /* straight into the next stage (its in() is 4-byte aligned) */
        s.up1[c].Run(s.wet[c], kHalfN);
    }
    if (s.mode == M_FADE && --s.fade_left <= 0) BuildStart(s, s.w_grain);

    PROF_MARK(13);
    /* the mix: equal power (Q14 gains), the dry untouched but for its gain; x 4 saturated back to the Q31 bus */
    const int32_t target = s.q[P_MIX];
    if (s.mix_s < 0) s.mix_s = target;
    else s.mix_s += (target - s.mix_s) >> 2;
    const int32_t ph = s.mix_s >> 1;               /* 0 .. 16383: a quarter turn */
    if (ph != s.mix_ph) {                          /* the sines only when the mix moved */
        const int32_t gi = (spec_sin_q15(static_cast<uint16_t>(ph)) + 1) >> 1;
        const int32_t go = ph == 0 ? 16384 : (spec_sin_q15(static_cast<uint16_t>(16384 - ph)) + 1) >> 1;
        s.mix_g = go | (gi << 16);
        s.mix_ph = ph;
    }
    const int32_t fo = s.mix_g & 0xffff, fi = s.mix_g >> 16;
#if defined(__bfin__) && !defined(ABYSS_C)
    abyss_mix_asm(l, r, s.wet[0], s.wet[1], s.mix_g, kBlock);
#else
    const int16_t *const xl = s.wet[0];
    const int16_t *const xr = s.wet[1];
    for (int32_t i = 0; i < kBlock; ++i) {
        l[i] = ShlSat((l[i] >> 16) * fo + xl[i] * fi, 2);
        r[i] = ShlSat((r[i] >> 16) * fo + xr[i] * fi, 2);
    }
#endif
    if (s.go_idle) {                               /* the tail is gone and the input silent: stop computing */
        s.go_idle = 0;
        s.mode = M_IDLE;
    }
    Publish(s);
    PROF_MARK(14);
}

}  // namespace

extern "C" const coop_fx_t FX_abyss = { COOP_FX_MAGIC, COOP_PLUGIN_API, COOP_FX_F_SCREEN, init, render, &SCREEN_abyss };

#if defined(ABYSS_TEST)
/* tests/host/abyss: a look inside one slot's state */
extern "C" int abyss_test_mode(int slot) { return g_st[slot] ? g_st[slot]->mode : -1; }
extern "C" int abyss_test_pending(int slot) { return g_st[slot] ? g_st[slot]->pending : -1; }
extern "C" int abyss_test_stage(int slot) { return g_st[slot] ? g_st[slot]->stage : -1; }
extern "C" int abyss_test_j(int slot) { return g_st[slot] ? g_st[slot]->j : -1; }
extern "C" unsigned abyss_test_state_bytes(void) { return sizeof(State); }
/* the controls as the render read them: the four turns (Q15), grain, interval, drift, freeze */
extern "C" void abyss_test_controls(int slot, int *out8)
{
    const State &s = *g_st[slot];
    for (int i = 0; i < 4; ++i) out8[i] = s.q[i];
    out8[4] = s.w_grain;
    out8[5] = s.w_interval;
    out8[6] = s.w_drift;
    out8[7] = s.freeze;
}
extern "C" int abyss_test_grain_built(int slot) { return g_st[slot]->grain; }
extern "C" int abyss_test_hop_blocks(int grain) { return kHops[grain] / kQ; }
#endif
