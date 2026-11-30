/* abyss: a spectral reverb for coop (README.md). The tail is a magnitude held per frequency bin, decayed by an RT60
 * that falls above the tone corner, fed by the input's short-time spectrum, shifted up by the shimmer interval and
 * smeared by drift, and played back with a fresh random phase per bin, per hop and per side. Inspired by Geraint
 * Luff's Atlantis reverb (algorithm description only: none of its code was read).
 *
 * Signal path, every 64-sample block at 44.1 kHz:
 *   the mean of L and R -> halfband 2:1 -> the input ring at 22.05 kHz
 *   every hop (a quarter of the grain), its work spread evenly over the hop's blocks:
 *     Hann window -> rfft (shared/spectral, sliced with spec_job_run) -> the input pass (|X| from its slot, times
 *     the band's gain) -> the drift pass (while drift moves) -> the shimmer pass -> the tail pass (natural bin
 *     order: decay, input, shimmer) -> the synthesis pass (slot order: two random-phase spectra) -> two irffts ->
 *     Hann x gain -> overlap-add into the output ring
 *   (the input, tail and synthesis passes run abyss_bfin.S on the Blackfin; the C beside each is the definition)
 *   the output ring -> halfband 1:2 -> an equal-power mix with the untouched dry signal at 44.1 kHz.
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
extern "C" void abyss_synth_asm(const int16_t *en, const uint16_t *rev, uint32_t *yl, uint32_t *yr,
                                const uint32_t *phl, const uint32_t *phr, int32_t stepl, int32_t stepr,
                                const uint32_t *ph, int32_t n);   /* abyss_bfin.S */
extern "C" void abyss_in_asm(const uint16_t *rev, const uint32_t *x, int16_t *en, int32_t n, int32_t c, int32_t rni,
                             int32_t shi);
extern "C" int32_t abyss_tail_asm(const int16_t *eo, const int16_t *sh, int16_t *en, int32_t n, int32_t g12,
                                  int32_t rnt, int32_t sht, int32_t bmax);
extern "C" const uint16_t abyss_h17[17];

namespace {

using namespace abyss_ops;

/* ---- sizes -------------------------------------------------------------------------------------------------- */
const int32_t kBlock = 64;
const int32_t kHalfN = 32;                         /* half-rate samples a block */
const int32_t kBands = ABYSS_BANDS;
const int32_t kNMax = 4096;
const int32_t kBinsMax = kNMax / 2;
const int32_t kWMax = 2176;
const int32_t kHopMax = 544;
const int32_t kRingLen = 4096;                     /* the input ring (>= W + hop at every grain) */
const int32_t kOlaMax = 5 * kHopMax;               /* the output ring: W + hop */
const int32_t kFadeBlocks = 4;                     /* a grain change fades the old tail over 128 half-rate samples */
const int32_t kEMax = 16383;                       /* the tail is held in 14 bits (a hold multiplies exactly) */

/* The grains: 50 / 64 / 80 / 100 ms; hop = W / 4, a whole number of half-rate blocks. */
struct GrainDef {
    int32_t log2n;
    int32_t hop;
};
const GrainDef kGrains[4] = { { 11, 288 }, { 11, 352 }, { 11, 448 }, { 12, 544 } };   /* W 1152 1408 1792 2176 */

/* The filter type's knob ranges, as the core hands params[0..3] (sdk/coop_plugin.h); cs_hall's mapping. */
const int32_t kLo[4] = { 64, 0, 0, 8192 };
const int32_t kHi[4] = { 14528, 24576, 22528, 32767 };
enum { P_DECAY, P_TONE, P_SHIMMER, P_MIX };


/* Simulator cycles of each piece of hop work (tests/host/abyss sim, measured): the scheduler spreads a hop's total
 * evenly over its blocks (README "Cost"). */
const uint32_t kCycCoef = 3000;                    /* the 45 bands' coefficients (0.1 k when no control moved, 11 k when one did) */
const uint32_t kCycFrameSample = 9;                /* window one input sample */
const uint32_t kCycFftUnit = 5;                    /* spectral.h: a unit is about 5 cycles of the assembly */
const uint32_t kCycInBin = 22;                     /* one bin of the input pass */
const uint32_t kCycDriftBin = 23;                  /* one bin of the drift pass */
const uint32_t kCycShimBin = 8;                    /* one bin of the shimmer pass */
const uint32_t kCycTailBin = 12;                   /* one bin of the tail pass */
const uint32_t kCycSynthBin = 9;                   /* one bin of the synthesis pass */
const uint32_t kCycPub = 4500;                     /* the 45 display levels */
const uint32_t kCycOlaSample = 13;                 /* window and add one output sample, both sides */
const uint32_t kNoLimit = 0xffffffffu;

enum Mode { M_BUILD, M_RUN, M_FADE, M_IDLE };
enum Stage { S_COEF, S_FRAME, S_FWD, S_IN, S_DRIFT, S_SHIM, S_TAIL, S_PUB, S_SYNTH, S_INVL, S_INVR, S_OLA, S_DONE };

struct BandCoef {
    int16_t g1;                                    /* the tail's own gain a hop, Q15 (32767 + rounding = hold) */
    int16_t g2;                                    /* the shimmer source's gain, Q15 */
    int16_t c;                                     /* the input's gain, Q15 */
    int16_t pad;
    int32_t dq24;                                  /* drift: read position / bin - 1 at the band's first bin, Q24 */
    int32_t ddq24;                                 /* its change a bin, Q24 */
};

inline int32_t Clamp15(int32_t v) { return v < 0 ? 0 : (v > 32767 ? 32767 : v); }
inline int32_t Bits(uint32_t x) { return 32 - spec_clz32(x); }   /* 0 for 0 */
inline int32_t ClampShift(int32_t s) { return s < 0 ? 0 : (s > 31 ? 31 : s); }

struct State {
    AbyssDisplay disp;                             /* offset 0: the screen reads it (abyss.h) */

    /* controls, read once a block */
    int16_t raw[4];
    int32_t knob_valid;
    int32_t q[4];                                  /* the turns, Q15 */
    int32_t w_grain, w_interval, w_drift, freeze;  /* words 5..7, the latch */
    int32_t mix_s;                                 /* the smoothed mix, Q15 */

    /* the grain */
    int32_t mode;
    int32_t grain;                                 /* built (or being built) */
    int32_t log2n, n, nb, hop, w, h32, lola;
    int32_t build_step, build_pos, clear_ring;
    int32_t fade_left;
    int32_t pending;
    uint32_t gq14;                                 /* synthesis gain, Q14 */
    int32_t lk_q16;                                /* log2(log2(1000) x hop / 22050), Q16 */
    int32_t dt_q16;                                /* the hop in seconds, Q16 */
    int32_t ref_q16;                               /* the display's 0 dB, log2 Q16 */

    /* the hop */
    int32_t j;                                     /* block in the hop */
    int32_t stage;
    uint32_t quota;                                /* cycles of work a block */
    int32_t pos;                                   /* progress in the stage */
    int32_t in_on, idle_hops, go_idle;
    int32_t p_decay, p_tone, p_shim, p_interval, p_drift, p_freeze;   /* latched at the hop's start */
    SpecJob job;

    /* the tail: two buffers, cur the one the last hop wrote; E_true = E16 x 2^e, E16 <= kEMax */
    int32_t cur;
    int32_t eA, eB, e_fwd;
    uint32_t mA, mB;
    int32_t dead;
    int32_t sh_t, sh_i, kdrift, kshim;
    int32_t kshim_est, kdrift_est;                 /* the passes the hop's estimate counts (from the controls) */
    int32_t rnd_t, rnd_i;                          /* rounding of the tail term (input playing, or a hold) and input */
    int32_t cbits;                                 /* bits of the largest input gain this hop */
    int32_t coef_key[5], coef_valid;               /* the controls the band gains were computed for */
    int32_t bin_k, bin_b;
    int32_t band_max;
    uint32_t seed, seed_drift;
    int32_t ph_off[4], ph_step[4];                 /* this hop's walks through the phase codebook (SynthBegin) */

    /* input and output */
    int32_t wp;                                    /* input ring write position */
    int32_t frame_base;
    int32_t quiet;                                 /* zero half-rate input samples in a row */
    int32_t rp;                                    /* output ring read position */
    int32_t hop_rp;                                /* rp at the hop's start */
    int32_t ola_start;
    int32_t shl_l, shl_r;                          /* the inverse outputs' shifts into the ring (16 - right shift) */
    int32_t pub_ready;

    uint16_t edge[kBands + 1];                     /* band b: bins edge[b] .. edge[b + 1] - 1 */
    uint16_t inv_w[kBands];                        /* 65536 / band width (0: empty) */
    uint16_t bmax[kBands];
    uint8_t lv[kBands + 3];
    BandCoef bc[kBands];
    int32_t drift_off[kBands], drift_vel[kBands];  /* cents Q8, cents/s Q8 */
    int32_t dq[kBands + 1];                        /* this hop's drift: read position / bin - 1, Q16 */

    abyss_hb::Decimator dec;
    abyss_hb::Interpolator itp[2];
    alignas(4) int16_t half[kHalfN];
    alignas(4) int16_t wet[2][kBlock];

    /* the buffers */
    alignas(4) int16_t buf0[kNMax];                /* frame -> spectrum -> left spectrum -> left frame */
    alignas(4) int16_t buf1[kNMax];                /* right spectrum -> right frame */
    alignas(4) int16_t e[2][kBinsMax + 2];         /* the tail; two zero pads past nb */
    alignas(4) int16_t ring[kRingLen];
    alignas(4) int16_t ola[2][kOlaMax];
    int16_t wa[kWMax / 2 + 1];                     /* periodic Hann, half (Q15) */
    int16_t ws[kWMax / 2 + 1];                     /* the same x the synthesis gain (Q14) */
    uint16_t rev[kBinsMax + 2];                    /* natural bin <-> spectrum slot (a bit reversal: its own inverse);
                                                      a pad (abyss_synth_asm reads one ahead) */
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

/* One block's share (each step well under 20 k cycles); the last one starts the grain (mode M_RUN). */
__attribute__((noinline)) void BuildStep(State &s)
{
    switch (s.build_step) {
    case 0: {                                      /* the grain's numbers */
        const GrainDef &gd = kGrains[s.grain];
        s.log2n = gd.log2n;
        s.n = 1 << gd.log2n;
        s.nb = s.n / 2;
        s.hop = gd.hop;
        s.w = 4 * gd.hop;
        s.h32 = gd.hop / kHalfN;
        s.lola = 5 * gd.hop;
        s.lk_q16 = spec_log2_q16(gd.hop) + 216732 - 945102;    /* log2(9.96578) = 3.3070, log2(22050) = 14.4285 */
        s.dt_q16 = (gd.hop * 65536 + 11025) / 22050;
        s.ref_q16 = (14 << 16) + spec_log2_q16(s.w) / 2;
        /* G = sqrt(16/9 x N / W) x 1.19 (unity power through the random-phase resynthesis and the 75 % overlap-add,
         * +1.5 dB: README "Level"), Q14 */
        const uint32_t ratio_q16 = (static_cast<uint32_t>(s.n) << 16) / static_cast<uint32_t>(s.w);
        s.gq14 = spec_isqrt32(ratio_q16 * 10285u);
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
    case 2: {                                      /* the output ring and the tail */
        U32 *w = reinterpret_cast<U32 *>(&s.ola[0][0]);
        for (int32_t i = 0; i < kOlaMax; ++i) w[i] = 0;           /* both rings: 2 x kOlaMax int16 */
        U32 *e = reinterpret_cast<U32 *>(&s.e[0][0]);
        for (int32_t i = 0; i < kBinsMax + 2; ++i) e[i] = 0;      /* both tails */
        s.build_step = 3;
        s.build_pos = 0;
        break;
    }
    case 3: {                                      /* the windows, 384 entries a block */
        const int32_t half = s.w / 2;
        const uint32_t step = (32768u << 16) / static_cast<uint32_t>(s.w);   /* pi / W in 16-bit phase, Q16 */
        int32_t end = s.build_pos + 384;
        if (end > half + 1) end = half + 1;
        for (int32_t i = s.build_pos; i < end; ++i) {
            const int32_t sn = spec_sin_q15(static_cast<uint16_t>((static_cast<uint32_t>(i) * step) >> 16));
            const int32_t wv = (sn * sn + 16384) >> 15;                        /* sin^2, Q15 */
            s.wa[i] = static_cast<int16_t>(wv);
            s.ws[i] = static_cast<int16_t>((wv * static_cast<int32_t>(s.gq14) + 16384) >> 15);
        }
        s.build_pos = end;
        if (end > half) {
            s.build_step = 4;
            s.build_pos = 0;
        }
        break;
    }
    case 4: {                                      /* the bit-reversal map, 1024 a block */
        const int32_t top = s.log2n - 2;
        int32_t end = s.build_pos + 1024;
        if (end > s.nb) end = s.nb;
        int32_t i = s.build_pos;
        if (i == 0) {
            s.rev[0] = 0;
            i = 1;
        }
        for (; i < end; ++i) s.rev[i] = static_cast<uint16_t>((s.rev[i >> 1] >> 1) | ((i & 1) << top));
        s.build_pos = end;
        if (end >= s.nb) {
            s.rev[s.nb] = s.rev[s.nb + 1] = 0;     /* the pads the kernels read ahead into */
            s.build_step = 5;
        }
        break;
    }
    default: {                                     /* the bands, the tail's state; then run */
        for (int32_t b = 0; b <= kBands; ++b) {
            /* first bin of band b: ceil(N/2 x 2^((b - 45) / 5)) */
            const uint32_t f = spec_exp2_q16(((b - kBands) * 65536) / 5);
            int32_t k = static_cast<int32_t>((f * static_cast<uint32_t>(s.nb) + 65535) >> 16);
            if (b == 0 || k < 1) k = 1;
            if (b == kBands || k > s.nb) k = s.nb;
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

/* The 45 bands' coefficients from the latched controls (README "The tail"): the gains only when a control they
 * depend on moved since the last hop, the drift walk every hop while drift is up. */
__attribute__((noinline)) void Coef(State &s)
{
    const int32_t key[5] = { s.p_decay, s.p_tone, s.p_shim, s.p_interval, s.p_freeze };
    bool same = s.coef_valid != 0;
    for (int32_t i = 0; i < 5; ++i) {
        if (s.coef_key[i] != key[i]) same = false;
        s.coef_key[i] = key[i];
    }
    s.coef_valid = 1;
    if (!same) {
        /* log2 RT60: 0.2 .. 20 s, log */
        const int32_t lrt = -152170 + ((s.p_decay * 13607) >> 10);
        const int32_t lu = s.lk_q16 - lrt;         /* log2 of the base decay exponent a hop, u0 = log2(1000) hop / RT */
        uint32_t u0 = spec_exp2_q16(lu);
        if (u0 > 81000) u0 = 81000;
        /* tone: the corner 1.5 .. 16 kHz, log */
        const int32_t lfc = 691446 + ((s.p_tone * 6994) >> 10);
        /* shimmer: a rate 0.5 (8^v - 1) a second -> a fraction a hop, Q16, at most 0.5 */
        uint32_t sq = 0;
        if (s.p_shim > 0 && !s.p_freeze) {
            const uint32_t e3 = spec_exp2_q16(s.p_shim * 6);
            sq = ((e3 - 65536) / 2) * static_cast<uint32_t>(s.hop) / 22050;
            if (sq > 32768) sq = 32768;
        }
        s.kshim = sq > 0;
        /* the shimmer takes s from a bin and gives 0.9 s to its interval: the flat-spectrum loss 0.1 s is made up in
         * the tail's gain, so the decay a hop of a flat tail stays g (the RT60 holds with shimmer on) */
        const uint32_t comp = static_cast<uint32_t>((1u << 31) / (65536u - sq / 10));    /* Q15 */
        const uint32_t s9 = (sq * 58982u) >> 16;
        uint32_t cmax = 0;
        for (int32_t b = 0; b < kBands; ++b) {
            const int32_t lf = 880050 + (2 * b - 89) * 6554;      /* the band's centre, log2 Hz Q16 */
            int32_t d = lf - lfc;
            if (d < 0) d = 0;
            const uint32_t factor12 = (65536u + 3u * static_cast<uint32_t>(d)) >> 4;   /* RT falls as 1 + 3 octaves */
            uint32_t u = (u0 * factor12) >> 12;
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
            BandCoef &bc = s.bc[b];
            if (s.p_freeze) {
                bc.g1 = 32767;                     /* with rounding, an exact hold of 14-bit values */
                bc.g2 = 0;
                bc.c = 0;
            } else {
                uint32_t gp = (g * comp) >> 15;
                if (gp > 65536) gp = 65536;
                uint32_t g1 = ((gp >> 1) * (65536u - sq)) >> 16;
                if (g1 > 32767) g1 = 32767;
                bc.g1 = static_cast<int16_t>(g1);
                bc.g2 = static_cast<int16_t>(((gp >> 1) * s9) >> 16);
                bc.c = static_cast<int16_t>(c);
            }
            if (static_cast<uint32_t>(bc.c) > cmax) cmax = static_cast<uint32_t>(bc.c);
        }
        s.cbits = Bits(cmax);
    }

    /* drift: each band's offset walks at up to `drift` cents a second, bounded to +-50 cents */
    const int32_t dq8 = (s.p_drift * 75) >> 3;
    if (dq8 == 0 && !s.kdrift) return;             /* still, and was still */
    const int32_t dstep = static_cast<int32_t>((static_cast<uint32_t>(dq8) * static_cast<uint32_t>(s.dt_q16) * 4u) >> 16);
    int32_t any = 0;
    for (int32_t b = 0; b < kBands; ++b) {
        int32_t delta = 0;
        if (dq8 > 0) {
            int32_t v = s.drift_vel[b] + ((static_cast<int32_t>(spec_rand(&s.seed_drift) >> 16) - 32768) * dstep >> 15);
            if (v > dq8) v = dq8;
            if (v < -dq8) v = -dq8;
            const int32_t old = s.drift_off[b];
            int32_t off = old + ((v * s.dt_q16) >> 16);
            if (off > 12800) { off = 12800; v = -v; }
            if (off < -12800) { off = -12800; v = -v; }
            s.drift_vel[b] = v;
            s.drift_off[b] = off;
            delta = off - old;
        } else {
            s.drift_vel[b] = 0;
        }
        s.dq[b] = -((delta * 9690) >> 16);                         /* 2^(-delta / 1200) - 1, linear, Q16 */
        any |= delta;
    }
    s.dq[kBands] = s.dq[kBands - 1];
    s.kdrift = any != 0;
    if (s.kdrift) {
        for (int32_t b = 0; b < kBands; ++b) {
            s.bc[b].dq24 = s.dq[b] << 8;
            s.bc[b].ddq24 = ((s.dq[b + 1] - s.dq[b]) * static_cast<int32_t>(s.inv_w[b])) >> 8;
        }
    }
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
        if (n <= half) {
            const int16_t *wv = s.wa + n;
            for (int32_t i = 0; i < seg; ++i) o[i] = MulFr(x[i], wv[i]);
        } else {
            const int16_t *wv = s.wa + (w - n);
            for (int32_t i = 0; i < seg; ++i) o[i] = MulFr(x[i], wv[-i]);
        }
        n += seg;
    }
    s.pos = n;
    if (n >= w) {                                  /* the zero pad */
        U32 *z = reinterpret_cast<U32 *>(out);
        for (int32_t i = w / 2; i < s.n / 2; ++i) z[i] = 0;
    }
    return n - start;
}

/* Before the tail passes: the exponent of the new tail (eB) from the old one's and the input's bounds, the shifts. */
void TailBegin(State &s)
{
    const int32_t ba = Bits(s.mA) + s.eA;
    int32_t eb;
    if (s.in_on) {
        const int32_t bi = s.cbits + s.e_fwd + 1;  /* the input term < 2^14.1 x 2 x c / 2^15 x 2^e_fwd */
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
 * spectrum in buf0, times the band's gain) into the new tail buffer; zeros when the input is off. On the Blackfin a
 * band's run is abyss_in_asm (abyss_bfin.S), the same bits. */
int32_t InRun(State &s, int32_t count)
{
    int16_t *const en = s.e[s.cur ^ 1];
    int32_t k = s.pos, end = k + count;
    if (end > s.nb) end = s.nb;
    const int32_t start = k;
    if (k == 0) k = 1;
    if (!s.in_on) {
        for (; k < end; ++k) en[k] = 0;
    } else {
        const U32 *const x = reinterpret_cast<const U32 *>(s.buf0);
        const uint16_t *const rev = s.rev;
        const int32_t shi = s.sh_i, rni = s.rnd_i;
        int32_t b = s.bin_b;
        while (k < end) {
            while (k >= s.edge[b + 1]) ++b;
            int32_t bend = s.edge[b + 1];
            if (bend > end) bend = end;
            const int16_t c = s.bc[b].c;
#if defined(__bfin__) && !defined(ABYSS_C)
            abyss_in_asm(rev + k, x, en + k, bend - k, c, rni, shi);
            k = bend;
#else
            for (; k < bend; ++k) {
                const uint32_t a2 = Abs2(x[rev[k]]);
                const int32_t ar = static_cast<int16_t>(a2), ai = static_cast<int32_t>(a2 >> 16);
                const int32_t mx = ar > ai ? ar : ai, mn = ar > ai ? ai : ar;
                const int32_t m2 = mx - (mx >> 3) + (mn >> 1);
                const int32_t m = (m2 > mx ? m2 : mx) >> 1;           /* |X| / 2, within 4 % */
                en[k] = static_cast<int16_t>((static_cast<int16_t>(m) * c + rni) >> shi);
            }
#endif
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
    if (end > s.nb) end = s.nb;
    const int32_t start = k;
    const int32_t nb = s.nb;
    int32_t b = s.bin_b;
    while (k < end) {
        while (k >= s.edge[b + 1]) ++b;
        int32_t bend = s.edge[b + 1];
        if (bend > end) bend = end;
        const BandCoef &bc = s.bc[b];
        const int32_t ddq24 = bc.ddq24;
        int32_t dq24 = bc.dq24 + (k - s.edge[b]) * ddq24;
        for (; k < bend; ++k) {
            const int32_t p = (k << 16) + static_cast<int16_t>(k) * static_cast<int16_t>(dq24 >> 8);
            dq24 += ddq24;
            int32_t i = p >> 16;
            if (i > nb) i = nb;
            const int32_t a = eo[i];
            out[k] = static_cast<int16_t>(a + ((static_cast<int16_t>(eo[i + 1] - a) * static_cast<int16_t>((p >> 1) & 0x7fff)) >> 15));
        }
    }
    s.bin_b = b;
    s.pos = end;
    if (end >= nb) {
        out[0] = 0;
        out[nb] = out[nb + 1] = 0;
    }
    return end - start;
}

/* The tail the passes below read: the drifted copy while drift moves, else the old tail. */
inline const int16_t *TailSrc(State &s) { return s.kdrift ? s.buf0 : s.e[s.cur]; }

/* Pass 3, shimmer: the source tail read at k / ratio into buf1, for natural bins [pos, pos + count). The read position
 * is (a k) / d (oct 1 / 2, 5th 2 / 3, oct + 5th 1 / 3): whole part i, the remainder's weight 0, 1/3, 1/2 or 2/3
 * (Q15) between src[i] and src[i + 1]. */
inline int16_t Lerp(int32_t x0, int32_t x1, int32_t w)
{
    return static_cast<int16_t>(x0 + ((static_cast<int16_t>(x1 - x0) * w) >> 15));
}

/* `count` is rounded down to whole groups of 6 bins (the passes start at bin 0, so a slice starts on a group); the
 * last few bins before nb are done one by one. */
int32_t ShimRun(State &s, int32_t count)
{
    static const int16_t kW3[3] = { 0, 10923, 21845 };
    static const int16_t kW2[2] = { 0, 16384 };
    const int16_t *const src = TailSrc(s);
    int16_t *const out = s.buf1;
    const int32_t nb = s.nb;
    int32_t k = s.pos;
    const int32_t start = k;
    count -= count % 6;
    if (count < 6) count = 6;
    int32_t end = k + count;
    if (end > nb) end = nb;
    const int32_t whole = k + (end - k) / 6 * 6;   /* bins done group-wise */
    if (s.p_interval == 0) {                       /* oct: k / 2 */
        for (int32_t j = k / 2; 2 * j < whole; ++j) {
            const int32_t x0 = src[j], x1 = src[j + 1];
            out[2 * j] = static_cast<int16_t>(x0);
            out[2 * j + 1] = Lerp(x0, x1, 16384);
        }
    } else if (s.p_interval == 2) {                /* oct + 5th: k / 3 */
        for (int32_t j = k / 3; 3 * j < whole; ++j) {
            const int32_t x0 = src[j], x1 = src[j + 1];
            out[3 * j] = static_cast<int16_t>(x0);
            out[3 * j + 1] = Lerp(x0, x1, 10923);
            out[3 * j + 2] = Lerp(x0, x1, 21845);
        }
    } else {                                       /* 5th: 2 k / 3 */
        for (int32_t j = k / 3; 3 * j < whole; ++j) {
            const int32_t x0 = src[2 * j], x1 = src[2 * j + 1], x2 = src[2 * j + 2];
            out[3 * j] = static_cast<int16_t>(x0);
            out[3 * j + 1] = Lerp(x0, x1, 21845);
            out[3 * j + 2] = Lerp(x1, x2, 10923);
        }
    }
    const int32_t a = s.p_interval == 1 ? 2 : 1, d = s.p_interval == 0 ? 2 : 3;
    const int16_t *const wt = d == 2 ? kW2 : kW3;
    for (k = whole; k < end; ++k) {                /* the bins before nb that are not a whole group */
        const int32_t i = (a * k) / d, rem = a * k - i * d;
        out[k] = Lerp(src[i], src[i + 1], wt[rem]);
    }
    s.pos = end;
    return end - start;
}

/* Pass 4, the tail: for natural bins [pos, pos + count), band by band, the new tail = (old x g1 + shimmer source x g2
 * + rounding) >> shift + the input term (already in the new buffer), at most kEMax; each band's loudest bin noted.
 * On the Blackfin a band's run is abyss_tail_asm (abyss_bfin.S), the same bits. */
int32_t TailRun(State &s, int32_t count)
{
    const int16_t *const eo = TailSrc(s);
    const int16_t *const sh = s.kshim ? s.buf1 : eo;   /* without shimmer g2 is 0: any stream will do */
    int16_t *const en = s.e[s.cur ^ 1];
    const int32_t sht = s.sh_t, rnt = s.rnd_t;
    int32_t k = s.pos, end = k + count;
    if (end > s.nb) end = s.nb;
    const int32_t start = k;
    if (k == 0) {
        k = 1;
        s.bin_b = 0;
        s.band_max = 0;
    }
    int32_t b = s.bin_b, bmax = s.band_max, mb = static_cast<int32_t>(s.mB);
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
#if defined(__bfin__) && !defined(ABYSS_C)
        bmax = abyss_tail_asm(eo + k, sh + k, en + k, bend - k,
                              static_cast<int32_t>(static_cast<uint16_t>(g1) | (static_cast<uint32_t>(static_cast<uint16_t>(g2)) << 16)),
                              rnt, sht, bmax);
        k = bend;
#else
        for (; k < bend; ++k) {
            const int32_t acc = eo[k] * g1 + sh[k] * g2 + rnt;
            int32_t v = (acc >> sht) + en[k];
            if (v > kEMax) v = kEMax;
            en[k] = static_cast<int16_t>(v);
            if (v > bmax) bmax = v;
        }
#endif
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
    s.dead = s.mB == 0 || Bits(s.mB) + s.eB <= s.log2n - 6;
}

/* The phases' start and step through the codebook for this hop, each side and each half of the slots (N = 4096 has
 * two codebook lengths of slots): random offsets, odd random steps, so every slot gets an independent phase. */
void SynthBegin(State &s)
{
    for (int32_t i = 0; i < 4; ++i) {
        const uint32_t r = spec_rand(&s.seed);
        s.ph_off[i] = static_cast<int32_t>(r & 1023);
        s.ph_step[i] = static_cast<int32_t>(((r >> 10) & 1022) | 1);
    }
}

/* Pass 5, the synthesis: slots [pos, pos + count), each slot's bin from the new tail at a random phase from the
 * codebook, a different one each side (buf0 left, buf1 right). */
int32_t SynthRun(State &s, int32_t count)
{
    const int16_t *const en = s.e[s.cur];          /* the tail the tail pass wrote */
    U32 *const yl = reinterpret_cast<U32 *>(s.buf0);
    U32 *const yr = reinterpret_cast<U32 *>(s.buf1);
    int32_t p = s.pos, end = p + count;
    if (end > s.nb) end = s.nb;
    const int32_t start = p;
    if (p == 0) {                                  /* DC and Nyquist: silent */
        yl[0] = 0;
        yr[0] = 0;
        p = 1;
    }
    while (p < end) {
        const int32_t h = p >> 10;                 /* which codebook length of slots */
        int32_t stop = (h + 1) << 10;
        if (stop > end) stop = end;
        const int32_t sl = s.ph_step[2 * h], sr = s.ph_step[2 * h + 1];
        const int32_t pl = (s.ph_off[2 * h] + (p & 1023) * sl) & 1023, pr = (s.ph_off[2 * h + 1] + (p & 1023) * sr) & 1023;
#if defined(__bfin__) && !defined(ABYSS_C)
        abyss_synth_asm(en, s.rev + p, yl + p, yr + p, abyss_ph1024 + pl, abyss_ph1024 + pr, sl * 4, sr * 4,
                        abyss_ph1024, stop - p);
#else
        const uint16_t *const rev = s.rev;
        int32_t il = pl, ir = pr;
        for (int32_t q = p; q < stop; ++q) {
            const uint32_t v = static_cast<uint16_t>(en[rev[q]]);
            const uint32_t vv = v | (v << 16);
            yl[q] = MulFr2(vv, abyss_ph1024[il]);
            yr[q] = MulFr2(vv, abyss_ph1024[ir]);
            il = (il + sl) & 1023;
            ir = (ir + sr) & 1023;
        }
#endif
        p = stop;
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
    for (int32_t b = 0; b < kBands; ++b) {         /* bands with no bin (the lowest, at N = 2048) take the next one's */
        if (s.edge[b + 1] == s.edge[b]) {
            int32_t nx = b + 1;
            while (nx < kBands && s.edge[nx + 1] == s.edge[nx]) ++nx;
            s.lv[b] = nx < kBands ? s.lv[nx] : 0;
        }
    }
    s.pub_ready = 1;
}

/* Window the two inverse outputs and add them into the output ring from ola_start, samples [pos, pos + count). The
 * sum saturates (a very loud frame clips instead of wrapping). */
int32_t Ola(State &s, int32_t count)
{
    const int32_t w = s.w, half = w / 2, lola = s.lola;
    int32_t n = s.pos, end = n + count;
    if (end > w) end = w;
    const int32_t start = n;
    const int16_t sl = static_cast<int16_t>(s.shl_l), sr = static_cast<int16_t>(s.shl_r);
    while (n < end) {
        int32_t idx = s.ola_start + n;
        if (idx >= lola) idx -= lola;
        int32_t seg = end - n;                     /* up to the ring's wrap and the window's middle */
        if (seg > lola - idx) seg = lola - idx;
        if (n <= half && seg > half + 1 - n) seg = half + 1 - n;
        int16_t *ol = s.ola[0] + idx;
        int16_t *orr = s.ola[1] + idx;
        const int16_t *xl = s.buf0 + n;
        const int16_t *xr = s.buf1 + n;
        const int16_t *wv = s.ws + (n <= half ? n : w - n);
        const int32_t step = n <= half ? 1 : -1;
        for (int32_t i = 0; i < seg; ++i) {
            const int32_t wq = *wv;
            wv += step;
            const int16_t al = static_cast<int16_t>(ShlSat(xl[i] * wq, sl) >> 16);
            const int16_t ar = static_cast<int16_t>(ShlSat(xr[i] * wq, sr) >> 16);
            ol[i] = AddSat16(ol[i], al);
            orr[i] = AddSat16(orr[i], ar);
        }
        n += seg;
    }
    s.pos = n;
    return n - start;
}

/* The shift that takes an inverse's output (x_true = x_out x 2^e) times ws (Q14) into the ring's int16, as a left
 * shift of the product to the word's high half: 16 - (14 - e), within -31 .. 31 (ShlSat saturates the loud side). */
int32_t OlaShift(int32_t e)
{
    int32_t t = 2 + e;
    if (t < -31) t = -31;
    if (t > 31) t = 31;
    return t;
}

uint32_t HopTotal(const State &s)
{
    const uint32_t bin = kCycInBin + kCycTailBin + kCycSynthBin + (s.kshim_est ? kCycShimBin : 0) +
                         (s.kdrift_est ? kCycDriftBin : 0);
    uint32_t t = kCycCoef + kCycPub + static_cast<uint32_t>(s.nb) * bin +
                 2u * spec_job_units(s.log2n) * kCycFftUnit + static_cast<uint32_t>(s.w) * kCycOlaSample;
    if (s.in_on) t += static_cast<uint32_t>(s.w) * kCycFrameSample + spec_job_units(s.log2n) * kCycFftUnit;
    return t;
}

inline uint32_t Spend(uint32_t budget, uint32_t used) { return budget > used ? budget - used : 0; }

inline int32_t Items(uint32_t budget, uint32_t per)
{
    const uint32_t n = budget / per;
    return n < 1 ? 1 : (n > 0x7fffffffu ? 0x7fffffff : static_cast<int32_t>(n));
}

/* Run the hop's work for about `budget` cycles (kNoLimit: to the end). */
void Work(State &s, uint32_t budget)
{
    while (s.stage != S_DONE) {
        if (budget == 0) return;
#if defined(ABYSS_PROF)
        const int32_t st0 = s.stage;
        uint32_t c0;
        __asm__ __volatile__("%0 = CYCLES;" : "=d"(c0));
#endif
        switch (s.stage) {
        case S_COEF:
            Coef(s);
            budget = Spend(budget, kCycCoef);
            s.stage = s.in_on ? S_FRAME : S_IN;
            s.pos = 0;
            s.bin_b = 0;
            break;
        case S_FRAME:
            budget = Spend(budget, static_cast<uint32_t>(Frame(s, Items(budget, kCycFrameSample))) * kCycFrameSample);
            if (s.pos >= s.w) {
                spec_job_start(&s.job, s.buf0, s.log2n, 0, 0);
                s.stage = S_FWD;
            }
            break;
        case S_FWD:
        case S_INVL:
        case S_INVR: {
            uint32_t units = budget == kNoLimit ? s.job.left : budget / kCycFftUnit;
            if (units < 1) units = 1;
            const uint32_t before = s.job.left;
            spec_job_run(&s.job, units);
            budget = Spend(budget, (before - s.job.left) * kCycFftUnit);
            if (!spec_job_done(&s.job)) {
                if (budget != kNoLimit) budget = 0;
                break;
            }
            if (s.stage == S_FWD) {
                s.e_fwd = s.job.exponent;
                s.stage = S_IN;
                s.pos = 0;
                s.bin_b = 0;
            } else if (s.stage == S_INVL) {
                s.shl_l = OlaShift(s.job.exponent);
                spec_job_start(&s.job, s.buf1, s.log2n, 1, s.eB);
                s.stage = S_INVR;
            } else {
                s.shl_r = OlaShift(s.job.exponent);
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
            if (s.pos >= s.nb) {
                s.stage = s.kdrift ? S_DRIFT : (s.kshim ? S_SHIM : S_TAIL);
                s.pos = 0;
                s.bin_b = 0;
            }
            break;
        case S_DRIFT:
            budget = Spend(budget, static_cast<uint32_t>(DriftRun(s, Items(budget, kCycDriftBin))) * kCycDriftBin);
            if (s.pos >= s.nb) {
                s.stage = s.kshim ? S_SHIM : S_TAIL;
                s.pos = 0;
                s.bin_b = 0;
            }
            break;
        case S_SHIM:
            budget = Spend(budget, static_cast<uint32_t>(ShimRun(s, Items(budget, kCycShimBin))) * kCycShimBin);
            if (s.pos >= s.nb) {
                s.stage = S_TAIL;
                s.pos = 0;
                s.bin_b = 0;
            }
            break;
        case S_TAIL:
            budget = Spend(budget, static_cast<uint32_t>(TailRun(s, Items(budget, kCycTailBin))) *
                                       kCycTailBin);
            if (s.pos >= s.nb) {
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
            if (s.pos >= s.nb) {
                spec_job_start(&s.job, s.buf0, s.log2n, 1, s.eB);
                s.stage = S_INVL;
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
        /* every frame added so far has been read (4 hops) and the interpolator flushed (a hop more); the input ring
         * and the decimator hold zeros */
        if (s.idle_hops >= 6 && s.quiet >= s.w + s.hop) s.go_idle = 1;
        return;
    }
    s.idle_hops = 0;
    s.frame_base = (s.wp - s.w) & (kRingLen - 1);
    s.kshim_est = s.p_shim > 0 && !s.p_freeze;
    s.kdrift_est = s.p_drift > 0;
    s.stage = S_COEF;
    s.pos = 0;
    const uint32_t blocks = static_cast<uint32_t>(s.h32 - 1);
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
            const uint8_t *v = &s.lv[4 * i];
            s.disp.level[i] = v[0] | (static_cast<uint32_t>(v[1]) << 8) | (static_cast<uint32_t>(v[2]) << 16) |
                              (static_cast<uint32_t>(i < 11 ? v[3] : 0) << 24);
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
    for (int32_t i = 0; i < kBands + 3; ++i) s.lv[i] = 0;
    s.knob_valid = 0;
    s.freeze = 0;
    s.mix_s = -1;                                  /* the first block takes the mix as it is */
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
    s.fade_left = 0;
    s.grain = -1;                                  /* the first render builds the grain its word names */
    s.mode = M_BUILD;
    s.build_step = -1;
    s.pending = 1;
    s.dec.Init();
    s.itp[0].Init();
    s.itp[1].Init();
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
            s.dec.Init();
            s.itp[0].Init();
            s.itp[1].Init();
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
    /* the input: mono, half rate, into the ring */
    int16_t *const din = s.dec.in();
    for (int32_t i = 0; i < kBlock; ++i) din[i] = static_cast<int16_t>(((l[i] >> 16) + (r[i] >> 16)) >> 1);
    s.dec.Run(s.half, kHalfN);
    if (!s.clear_ring) {
        int32_t any = 0;
        int16_t *const ring = s.ring + s.wp;       /* a block never straddles the ring's end */
        for (int32_t i = 0; i < kHalfN; ++i) {
            ring[i] = s.half[i];
            any |= s.half[i];
        }
        s.wp = (s.wp + kHalfN) & (kRingLen - 1);
        if (any) s.quiet = 0;
        else if (s.quiet < (1 << 20)) s.quiet += kHalfN;
    }

    PROF_MARK(12);
    /* the hop's work */
    if (s.mode == M_RUN) {
        if (s.j == 0) StartHop(s);
        Work(s, s.j == s.h32 - 1 ? kNoLimit : s.quota);
        if (++s.j >= s.h32) s.j = 0;
    } else if (s.mode == M_BUILD) {
        BuildStep(s);
    }

    PROF_MARK(-1);
    /* the wet: from the output ring (a ramp while fading), back to full rate */
    int16_t *const wl = s.itp[0].in();
    int16_t *const wr = s.itp[1].in();
    if (s.mode == M_RUN || s.mode == M_FADE) {
        int16_t *const ol = &s.ola[0][s.rp];
        int16_t *const orr = &s.ola[1][s.rp];
        if (s.mode == M_FADE) {
            const int32_t g0 = s.fade_left * kHalfN;   /* the ramp: g0 / 128 down to (g0 - 32) / 128 */
            for (int32_t i = 0; i < kHalfN; ++i) {
                const int32_t g = g0 - i;
                wl[i] = static_cast<int16_t>((ol[i] * g) >> 7);
                wr[i] = static_cast<int16_t>((orr[i] * g) >> 7);
            }
        } else {
            for (int32_t i = 0; i < kHalfN; ++i) {
                wl[i] = ol[i];
                wr[i] = orr[i];
            }
        }
        U32 *const zl = reinterpret_cast<U32 *>(ol);
        U32 *const zr = reinterpret_cast<U32 *>(orr);
        for (int32_t i = 0; i < kHalfN / 2; ++i) zl[i] = zr[i] = 0;
        s.rp += kHalfN;
        if (s.rp >= s.lola) s.rp = 0;
    } else {
        for (int32_t i = 0; i < kHalfN; ++i) wl[i] = wr[i] = 0;
    }
    s.itp[0].Run(s.wet[0], kHalfN);
    s.itp[1].Run(s.wet[1], kHalfN);
    if (s.mode == M_FADE && --s.fade_left <= 0) BuildStart(s, s.w_grain);

    PROF_MARK(13);
    /* the mix: equal power (Q14 gains), the dry untouched but for its gain; x 4 saturated back to the Q31 bus */
    const int32_t target = s.q[P_MIX];
    if (s.mix_s < 0) s.mix_s = target;
    else s.mix_s += (target - s.mix_s) >> 2;
    const int32_t ph = s.mix_s >> 1;               /* 0 .. 16383: a quarter turn */
    const int32_t fi = (spec_sin_q15(static_cast<uint16_t>(ph)) + 1) >> 1;
    const int32_t fo = ph == 0 ? 16384 : (spec_sin_q15(static_cast<uint16_t>(16384 - ph)) + 1) >> 1;
    const int16_t *const xl = s.wet[0];
    const int16_t *const xr = s.wet[1];
    for (int32_t i = 0; i < kBlock; ++i) {
        l[i] = ShlSat((l[i] >> 16) * fo + xl[i] * fi, 2);
        r[i] = ShlSat((r[i] >> 16) * fo + xr[i] * fi, 2);
    }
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
#endif
