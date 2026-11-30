/* prism: a band-split spectral delay, a coop effect (coldsoldr, 2026-11-30).
 *
 * The input's mono sum (L + R) / 2 goes through Clouds' half-band decimator to 22.05 kHz, into an STFT (N 512, hop 256,
 * sqrt-Hann analysis and synthesis windows: they sum to unity at 50 % overlap) on the shared spectral kernel
 * (plugins/shared/spectral, SPEC_FLAG_RADIX2). The 256 bins 1 .. 256 are split into 24 log-spaced bands, each with its
 * own delay, a whole number of hops, and its own feedback; the store keeps 190 frames (2.2 s) as int8 re / im with an
 * exponent per frame per band (~100 KB). Even bands go to the left, odd bands to the right (full width), through two
 * inverse transforms, the synthesis window and overlap-add, back up through the half-band interpolator to 44.1 kHz and
 * an equal-power mix with the dry signal, which stays at 44.1 kHz untouched.
 *
 * Per band b and hop t, with d_b its time in hops and r_b = max(0, d_b - 3):
 *   S(t) = X(t) + fb_b S(t - d_b)       stored, requantised to int8 with a fresh band exponent
 *   Y(t) = S(t - r_b)                   to the band's side
 * The STFT delays everything by 3 hops (the 512-sample frame plus the hop its transforms are spread over), so the
 * output tap is 3 hops shorter than the loop: echo k of a band lands at k d_b hops (for d_b >= 3; below that the first
 * echo is at 3 hops, 34.8 ms, and the repeats every d_b). fb_b = feedback x (1 - damp x h(b)), h rising to 0.55 at the
 * top band. Freeze: no input, fb_b = 1 as an exact copy of the stored bytes (no requantisation: it holds forever).
 *
 * Stability: the requantisation rounds to nearest on a per-band exponent, so a band's largest value keeps 7 bits and
 * its loop gain stays under fb_b x (1 + 1/128) < 1; a value too small to decay by rounding sits under 10 x its band's
 * step and is dragged down with the band; a band whose largest value falls under kFloor is stored as silent (no limit
 * cycle at silence: the store reaches exact zeros, and then the idle path stops the transforms).
 *
 * A change of d_b crossfades both taps from the old frame to the new over 4 hops. Sync: the blue turn picks a division
 * of a 4/4 bar at coop_tempo_bpm_q16(), read once a hop; a tempo change moves the targets, which crossfade.
 *
 * The work of a hop (the forward transform, the bands, two inverses) is spread over its 8 blocks by a cycle credit
 * (Work, measured with CYCLES on the Blackfin); the window is made in block 0 and the overlap-add in block 7, after that
 * block's wet is read. Idle: once the store and the wet have been silent for a whole store (190 hops) and the input for a
 * frame, a silent block costs the counters only (bit-identical to never idling: tests/host/prism).
 *
 * Controls (plugin.json "controls"; README "The contract"):
 *   turns      blue time, green shape, white feedback, orange mix (params[0..3] in the filter type's range units,
 *              mapped to Q15 as cs_hall does, redone only for a word that moved)
 *   word 5     sync (blue click: off / on)
 *   word 6     pattern (fn + green: ramp, arch, zigzag, random)
 *   word 7     damp (fn + white, continuous, shift + fn + white fine)
 *   latch 0    freeze (orange click)
 *
 * Copyright (C) 2026 coldsoldr. GPL-3.0-or-later with the OP-1 firmware permission. */
#include <stdint.h>

#include "coop_plugin.h"
#include "prism.h"

extern "C" const coop_fx_screen_t SCREEN_prism;   /* prism_screen.cc (e9) */

using namespace prism;

namespace {

/* The filter type's knob ranges, as the core hands params[0..3] (sdk/coop_plugin.h). */
const int32_t kLo[4] = { 64, 0, 0, 8192 };
const int32_t kHi[4] = { 14528, 24576, 22528, 32767 };

inline int32_t Clamp15(int32_t v) { return v < 0 ? 0 : (v > 32767 ? 32767 : v); }
inline int32_t Sat16(int32_t v) { return v > 32767 ? 32767 : (v < -32768 ? -32768 : v); }
inline int32_t Abs(int32_t v) { return v < 0 ? -v : v; }

/* The hop's work spread over its 8 blocks. Each block adds a target's worth of cycles to a credit and the work runs while
 * there is credit (a band at a time, the transforms a unit at a time); block 7 finishes whatever is left. On the
 * Blackfin each piece is charged what it really took (the CYCLES register, as cs_hall reads it). The target is a hop's
 * work over 8, the larger of the hop before's and a full hop's: the latest hop that ran both inverse transforms (a
 * peak that decays by 1/64 a full hop), and never under kFullHop. 0.1 budgeted from the hop before alone: while the
 * wet was silent its inverses were skipped and the target fell, so the hop where the first echoes came back (a band
 * time after sound started again) left both inverses to block 7 (45 k in the simulator; 39.6 k in op1emu). Elsewhere
 * (the host tests) the charges are the estimates below. Where the work happens never changes what it computes: a frame
 * is finished in its hop whatever the slicing. */
const int32_t kUnitCycles = 10;             /* a transform unit (SPEC_FLAG_RADIX2, N 512), simulator */
const int32_t kStoreBand = 290, kStoreBin = 64, kOutBand = 120, kOutBin = 36;   /* the host's estimates, cycles */
const int32_t kWindowCycles = 3100, kOlaCycles = 9400, kSidesCycles = 1800;
const int32_t kFullHop = 100000;            /* a full hop at least (the simulator's: about 92 k at the defaults) */

#if defined(__bfin__)
inline uint32_t Clock() { uint32_t c; __asm__ __volatile__("%0 = CYCLES;" : "=d"(c)); return c; }
#else
inline uint32_t Clock() { return 0; }
#endif

/* Charge a piece of the hop's work: its cycles since c0 (Blackfin) or the estimate (host). */
inline void Charge(State &s, uint32_t c0, int32_t estimate)
{
#if defined(__bfin__)
    const int32_t d = static_cast<int32_t>(Clock() - c0);
    (void)estimate;
#else
    const int32_t d = estimate;
    (void)c0;
#endif
    s.credit -= d;
    s.work_sum += d;
}

/* tests/host/prism (simulator, -DPRISM_PROFILE): cycles by part, summed (prism_prof) */
#if defined(PRISM_PROFILE) && defined(__bfin__)
}  // namespace
extern "C" { uint32_t prism_prof[16]; }
namespace {
inline uint32_t ProfNow() { uint32_t c; __asm__ __volatile__("%0 = CYCLES;" : "=d"(c)); return c; }
#define PROF(k, ...) do { const uint32_t t0_ = ProfNow(); __VA_ARGS__; prism_prof[k] += ProfNow() - t0_; } while (0)
#else
#define PROF(k, ...) do { __VA_ARGS__; } while (0)
#endif

const uint32_t kClearBytes = 4096;          /* a block's share of the clear: 1,024 word stores */
const int32_t kExpsAt = static_cast<int32_t>(__builtin_offsetof(Clr, exps));   /* exponents from here: kZero bytes */
static_assert(__builtin_offsetof(Clr, exps) % 4 == 0 && static_cast<uint8_t>(kZero) == 0x80, "the clear's word fill");

State *g_st[COOP_FX_SLOTS];                 /* .bss: each slot's state, in its position buffer (e8, bound by init) */

#if defined(PRISM_NO_IDLE)                  /* tests/host/prism: the lockstep run against a build that never idles */
const bool kIdleOff = true;
#else
const bool kIdleOff = false;
#endif

struct Ctl {
    int32_t time, shape, fb, mix, sync, pattern, damp, freeze;
};

int32_t KnobQ15(int32_t word, int i)
{
    return Clamp15((word - kLo[i]) * 32767 / (kHi[i] - kLo[i]));
}

void ReadCtl(State &s, const int16_t *p, Ctl &c)
{
    const bool all = !s.knobs_valid;
    for (int k = 0; k < 4; ++k) {
        if (all || p[k] != s.raw[k]) {
            s.raw[k] = p[k];
            s.q[k] = KnobQ15(p[k], k);
        }
    }
    s.knobs_valid = 1;
    c.time = s.q[0];
    c.shape = s.q[1];
    c.fb = s.q[2];
    c.mix = s.q[3];
    const int32_t sync = p[5], pat = p[6];
    c.sync = sync <= 0 ? 0 : 1;
    c.pattern = pat < 0 ? 0 : (pat > 3 ? 3 : pat);
    c.damp = Clamp15(p[7]);
    c.freeze = (p[COOP_FX_LATCH] & 1) != 0;
}

/* ---- the hop's control: the band times, their crossfades, the feedback ---- */

inline int32_t Back(int32_t w, int32_t d) { const int32_t f = w - d; return f < 0 ? f + kFrames : f; }
inline int32_t OutTap(int32_t d) { return d > kLatencyHops ? d - kLatencyHops : 0; }

void HopControl(State &s, const Ctl &c)
{
    const uint32_t bpm = c.sync ? coop_tempo_bpm_q16() : 0;
    if (!s.started || c.time != s.key_time || c.shape != s.key_shape || c.pattern != s.key_pattern ||
        c.sync != s.key_sync || bpm != s.key_bpm) {
        s.key_time = c.time;
        s.key_shape = c.shape;
        s.key_pattern = c.pattern;
        s.key_sync = c.sync;
        s.key_bpm = bpm;
        const int32_t base = BaseLog2(c.time, c.sync, bpm);
        s.base_q8 = BaseQ8(base);
        for (int32_t b = 0; b < kBands; ++b) s.band[b].target = static_cast<int16_t>(BandHops(base, c.shape, c.pattern, b));
    }
    for (int32_t b = 0; b < kBands; ++b) {
        Band &bd = s.band[b];
        if (!s.started) {
            bd.d = bd.d_old = bd.target;
            bd.xf = 0;
            continue;
        }
        if (bd.xf && ++bd.xf >= kXfadeHops) bd.xf = 0;
        if (!bd.xf && bd.target != bd.d) {
            bd.d_old = bd.d;
            bd.d = bd.target;
            bd.xf = 1;
        }
    }
    s.started = 1;
    s.frozen = c.freeze;
    const int32_t fb = FeedbackQ15(c.fb);
    for (int32_t b = 0; b < kBands; ++b) s.fb_band[b] = c.freeze ? 32768 : BandFeedback(fb, c.damp, b);
    s.w = s.w + 1 >= kFrames ? 0 : s.w + 1;
}

/* The two taps of a band (one while steady): frames and Q15 weights. */
struct Taps {
    int32_t n;
    int32_t frame[2];
    int32_t wgt[2];
};

inline void LoopTaps(const State &s, const Band &bd, Taps &t)
{
    t.n = 1;
    t.frame[0] = Back(s.w, bd.d);
    t.wgt[0] = 32768;
    if (bd.xf) {
        const int32_t a = (bd.xf * 32768) / kXfadeHops;
        t.wgt[0] = a;
        t.frame[1] = Back(s.w, bd.d_old);
        t.wgt[1] = 32768 - a;
        t.n = 2;
    }
}

inline void OutTaps(const State &s, const Band &bd, Taps &t)
{
    t.n = 1;
    t.frame[0] = Back(s.w, OutTap(bd.d));
    t.wgt[0] = 32768;
    if (bd.xf) {
        const int32_t a = (bd.xf * 32768) / kXfadeHops;
        t.wgt[0] = a;
        t.frame[1] = Back(s.w, OutTap(bd.d_old));
        t.wgt[1] = 32768 - a;
        t.n = 2;
    }
}

/* ---- the window (block 0): the last 512 input samples x the analysis window into fwd ---- */

void WindowRun(int16_t *f, const int16_t *in, const int16_t *w, int32_t n)
{
    for (int32_t i = 0; i < n; ++i) f[i] = static_cast<int16_t>((in[i] * w[i] + 16384) >> 15);
}

void Window(State &s)
{
    const int32_t p = s.in_pos, first = kN - p;            /* the oldest sample at p: two runs, at the ring's wrap */
    WindowRun(s.fwd, &s.clr.in[p], kWin, first);
    WindowRun(s.fwd + first, s.clr.in, kWin + first, p);
}

/* ---- a band into the store: S(t) = X(t) + fb_b S(t - d_b), requantised ---- */

/* The store's kernels: small loops with few live values (the compiler keeps them in registers). */

/* v = X of the run's bins in DFT units: (x << 16) >> xs for re and im. */
__attribute__((noinline)) void XLoad(int32_t *v, const uint32_t *x, const uint8_t *slot, int32_t n, int32_t xs)
{
    for (int32_t i = 0; i < n; ++i) {
        const uint32_t w = x[slot[i]];
        v[2 * i] = static_cast<int32_t>(w << 16) >> xs;
        v[2 * i + 1] = static_cast<int32_t>(w & 0xffff0000u) >> xs;
    }
}

/* v += a stored frame's band x g (Q15, under 32768): m g 2^(e - 15) = (m g + rnd) >> (15 - e) for e <= 14 (the same
 * bits as (m g 2^8 + 2^(22 - e)) >> (23 - e)), m g << (e - 15) above. n2 values. */
__attribute__((noinline)) void AddTerm(int32_t *v, const int8_t *src, int32_t g, int32_t e, int32_t n2, bool first)
{
    const int16_t g16 = static_cast<int16_t>(g);
    if (e <= 14) {
        const int32_t sh = 15 - e, rnd = 1 << (sh - 1);
        if (first) for (int32_t j = 0; j < n2; ++j) v[j] = (static_cast<int16_t>(src[j]) * g16 + rnd) >> sh;
        else for (int32_t j = 0; j < n2; ++j) v[j] += (static_cast<int16_t>(src[j]) * g16 + rnd) >> sh;
    } else {
        const int32_t up = e - 15;
        if (first) for (int32_t j = 0; j < n2; ++j) v[j] = (static_cast<int16_t>(src[j]) * g16) * (1 << up);
        else for (int32_t j = 0; j < n2; ++j) v[j] += (static_cast<int16_t>(src[j]) * g16) * (1 << up);
    }
}

/* The significant bits of x (1 .. 31; x > 0): the Blackfin's SIGNBITS, not libgcc's __clzsi2. */
inline int32_t Bits(uint32_t x)
{
#if defined(__bfin__)
    return 31 - __builtin_bfin_norm_fr1x32(static_cast<int32_t>(x));
#else
    return 32 - spec_clz32(x);
#endif
}

/* The largest |v|. */
__attribute__((noinline)) uint32_t Peak(const int32_t *v, int32_t n2)
{
    int32_t peak = 0;
    for (int32_t j = 0; j < n2; ++j) {
        const int32_t a = Abs(v[j]);
        peak = peak > a ? peak : a;
    }
    return static_cast<uint32_t>(peak);
}

/* dst = round(v / 2^e), clipped to +-127. */
__attribute__((noinline)) void Quantise(int8_t *dst, const int32_t *v, int32_t e, int32_t n2)
{
    const int32_t rnd = e ? 1 << (e - 1) : 0;
    for (int32_t j = 0; j < n2; ++j) {
        int32_t q = (v[j] + rnd) >> e;
        q = q > 127 ? 127 : q;
        q = q < -127 ? -127 : q;
        dst[j] = static_cast<int8_t>(q);
    }
}

__attribute__((noinline)) void StoreBand(State &s, int32_t b)
{
    const int32_t lo = kEdge[b] - 1, hi = kEdge[b + 1] - 1, width = hi - lo;
    int8_t *const dst = &s.bins[s.w][2 * lo];
    const Band &bd = s.band[b];
    const int32_t fb = s.fb_band[b];
    Taps t;
    LoopTaps(s, bd, t);
    if (s.frozen && t.n == 1) {                            /* freeze: the frame d_b back, bytes and exponent, exactly */
        const int8_t e = s.clr.exps[t.frame[0]][b];
        s.clr.exps[s.w][b] = e;
        if (e != kZero) {
            const int8_t *src = &s.bins[t.frame[0]][2 * lo];
            for (int32_t i = 0; i < 2 * width; ++i) dst[i] = src[i];
            s.frame_nz = 1;
        }
        return;
    }
    const bool x_in = !s.frozen && s.xs < 32;
    const int32_t n = hi < kBins ? width : width - 1;      /* bin 256 (Nyquist, slot 0's im) set after the run */
    int32_t *const v = s.tmp;
    bool any = false;
    if (x_in) {
        PROF(12, XLoad(v, reinterpret_cast<const uint32_t *>(s.fwd), &kSlot[lo + 1], n, s.xs));
        if (n < width) {
            v[2 * n] = static_cast<int32_t>(static_cast<uint32_t>(static_cast<uint16_t>(s.fwd[1])) << 16) >> s.xs;
            v[2 * n + 1] = 0;
        }
        any = true;
    }
    for (int32_t k = 0; k < t.n; ++k) {                    /* the loop: + fb x the stored frame(s) */
        const int8_t e = s.clr.exps[t.frame[k]][b];
        if (e == kZero) continue;
        const int32_t g = (fb * t.wgt[k]) >> 15;          /* < 32768 here (fb_b <= 31130, or a crossfade's weight) */
        if (g == 0) continue;
        PROF(13, AddTerm(v, &s.bins[t.frame[k]][2 * lo], g, e, 2 * width, !any));
        any = true;
    }
    uint32_t peak = 0;
    PROF(14, peak = any ? Peak(v, 2 * width) : 0);
    if (peak < static_cast<uint32_t>(kFloor)) {
        s.clr.exps[s.w][b] = kZero;
        return;
    }
    int32_t e = Bits(peak) - 7;
    if (e < 0) e = 0;
    if (e > 0 && ((peak + (1u << (e - 1))) >> e) > 127u) ++e;
    if (e > kExpMax) e = kExpMax;
    PROF(15, Quantise(dst, v, e, 2 * width));
    s.clr.exps[s.w][b] = static_cast<int8_t>(e);
    s.frame_nz = 1;
}

/* ---- the sides' exponents: the largest band exponent each side reads this hop ---- */

void SideExponents(State &s)
{
    s.emax[0] = s.emax[1] = -1;
    for (int32_t b = 0; b < kBands; ++b) {
        Taps t;
        OutTaps(s, s.band[b], t);
        for (int32_t k = 0; k < t.n; ++k) {
            const int32_t e = s.clr.exps[t.frame[k]][b];
            if (e != kZero && e > s.emax[b & 1]) s.emax[b & 1] = e;
        }
    }
    s.out[0][0] = s.out[1][0] = 0;                         /* DC */
    s.out[0][1] = s.out[1][1] = 0;                         /* Nyquist, until band 23 writes it */
}

/* ---- a band out: Y(t) = S(t - r_b) into its side's spectrum (slot order), zeros into the other's ---- */

__attribute__((noinline)) void OutBand(State &s, int32_t b)
{
    const int32_t lo = kEdge[b] - 1, hi = kEdge[b + 1] - 1, width = hi - lo;
    const int32_t side = b & 1;
    uint32_t *const o = reinterpret_cast<uint32_t *>(s.out[side]);
    uint32_t *const z = reinterpret_cast<uint32_t *>(s.out[side ^ 1]);
    const uint8_t *slot = &kSlot[lo + 1];
    const int32_t n = hi < kBins ? width : width - 1;      /* bin 256 (Nyquist, slot 0's im) after the run */
    Taps t;
    OutTaps(s, s.band[b], t);
    const int32_t emax = s.emax[side];
    /* each term: (m w + rnd) >> sh with sh = 7 + emax - e: m w 2^(e - 15) in units of 2^(emax - 8) */
    const int8_t *src[2];
    int32_t g[2], sh[2], nt = 0;
    for (int32_t k = 0; k < t.n; ++k) {
        const int8_t e = s.clr.exps[t.frame[k]][b];
        if (e == kZero || 7 + emax - e > 30) continue;
        src[nt] = &s.bins[t.frame[k]][2 * lo];
        g[nt] = t.wgt[k];
        sh[nt] = 7 + emax - e;
        ++nt;
    }
    int32_t nyq = 0;
    if (nt == 0) {
        for (int32_t i = 0; i < n; ++i) { o[slot[i]] = 0; z[slot[i]] = 0; }
    } else if (nt == 1 && g[0] == 32768) {                 /* steady: m << (15 - sh), or rounded right (the same bits) */
        const int8_t *m = src[0];
        if (sh[0] <= 15) {
            const int32_t up = 15 - sh[0];
            for (int32_t i = 0; i < n; ++i) {
                const uint32_t p = slot[i];
                o[p] = (static_cast<uint32_t>(m[2 * i] * (1 << up)) & 0xffffu) | (static_cast<uint32_t>(m[2 * i + 1] * (1 << up)) << 16);
                z[p] = 0;
            }
            if (n < width) nyq = m[2 * n] * (1 << up);
        } else {
            const int32_t dn = sh[0] - 15, r = 1 << (dn - 1);
            for (int32_t i = 0; i < n; ++i) {
                const uint32_t p = slot[i];
                o[p] = (static_cast<uint32_t>((m[2 * i] + r) >> dn) & 0xffffu) |
                       (static_cast<uint32_t>((m[2 * i + 1] + r) >> dn) << 16);
                z[p] = 0;
            }
            if (n < width) nyq = (m[2 * n] + r) >> dn;
        }
    } else if (nt == 2) {                                  /* crossfading: the weighted sum of the two (weights < 32768) */
        const int8_t *a = src[0], *c = src[1];
        const int16_t ga = static_cast<int16_t>(g[0]), gc = static_cast<int16_t>(g[1]);
        const int32_t sa = sh[0], sc = sh[1], ra = 1 << (sa - 1), rc = 1 << (sc - 1);
        for (int32_t i = 0; i < n; ++i) {
            const int32_t re = ((static_cast<int16_t>(a[2 * i]) * ga + ra) >> sa) + ((static_cast<int16_t>(c[2 * i]) * gc + rc) >> sc);
            const int32_t im = ((static_cast<int16_t>(a[2 * i + 1]) * ga + ra) >> sa) +
                               ((static_cast<int16_t>(c[2 * i + 1]) * gc + rc) >> sc);
            const uint32_t p = slot[i];
            o[p] = (static_cast<uint32_t>(re) & 0xffffu) | (static_cast<uint32_t>(im) << 16);
            z[p] = 0;
        }
        if (n < width) nyq = ((a[2 * n] * g[0] + ra) >> sa) + ((c[2 * n] * g[1] + rc) >> sc);
    } else {                                               /* one term, weighted (the other frame silent) */
        const int8_t *a = src[0];
        const int16_t ga = static_cast<int16_t>(g[0]);
        const int32_t sa = sh[0], ra = 1 << (sa - 1);
        for (int32_t i = 0; i < n; ++i) {
            const int32_t re = (static_cast<int16_t>(a[2 * i]) * ga + ra) >> sa;
            const int32_t im = (static_cast<int16_t>(a[2 * i + 1]) * ga + ra) >> sa;
            const uint32_t p = slot[i];
            o[p] = (static_cast<uint32_t>(re) & 0xffffu) | (static_cast<uint32_t>(im) << 16);
            z[p] = 0;
        }
        if (n < width) nyq = (a[2 * n] * g[0] + ra) >> sa;
    }
    if (n < width) s.out[side][1] = static_cast<int16_t>(nyq);
}

/* ---- the hop's work, a budget at a time ---- */

enum { ST_FWD, ST_STORE, ST_SIDES, ST_OUT, ST_INV_L, ST_INV_R, ST_DONE };

/* Run a transform with the credit there is (all of it when finishing). */
void RunJob(State &s, SpecJob &j, bool finish)
{
    const uint32_t before = j.left;
    const uint32_t units = finish ? j.left : static_cast<uint32_t>((s.credit + kUnitCycles - 1) / kUnitCycles);
    const uint32_t c0 = Clock();
    spec_job_run(&j, units);
    Charge(s, c0, static_cast<int32_t>(before - j.left) * kUnitCycles);
}

void Work(State &s, bool finish)
{
    while (s.stage != ST_DONE && (finish || s.credit > 0)) {
        const uint32_t c0 = Clock();
        switch (s.stage) {
        case ST_FWD:
            PROF(0, RunJob(s, s.job[0], finish));
            if (spec_job_done(&s.job[0])) {
                const int32_t ex = s.job[0].exponent;
                s.xs = 16 - ex < 0 ? 0 : (16 - ex > 32 ? 32 : 16 - ex);
                s.stage = ST_STORE;
                s.cursor = 0;
                s.frame_nz = 0;
            }
            break;
        case ST_STORE: {
            const int32_t b = s.cursor;
            PROF(1, StoreBand(s, b));
            Charge(s, c0, (kStoreBand + kStoreBin * (kEdge[b + 1] - kEdge[b])) << (s.band[b].xf ? 1 : 0));
            if (++s.cursor == kBands) s.stage = ST_SIDES;
            break;
        }
        case ST_SIDES:
            PROF(2, SideExponents(s));
            Charge(s, c0, kSidesCycles);
            s.stage = ST_OUT;
            s.cursor = 0;
            break;
        case ST_OUT: {
            const int32_t b = s.cursor;
            PROF(3, OutBand(s, b));
            if (++s.cursor == kBands) {
                for (int32_t c = 0; c < 2; ++c) {
                    SpecJob &j = s.job[1 + c];
                    spec_job_start(&j, s.out[c], kLog2N, 1, s.emax[c] - 8);
                    j.flags = SPEC_FLAG_RADIX2;
                    if (s.emax[c] < 0) j.left = 0;         /* a silent side: no transform */
                }
                s.stage = ST_INV_L;
            }
            Charge(s, c0, (kOutBand + kOutBin * (kEdge[b + 1] - kEdge[b])) << (s.band[b].xf ? 1 : 0));
            break;
        }
        case ST_INV_L:
            PROF(4, RunJob(s, s.job[1], finish));
            if (spec_job_done(&s.job[1])) s.stage = ST_INV_R;
            break;
        case ST_INV_R:
            PROF(5, RunJob(s, s.job[2], finish));
            if (spec_job_done(&s.job[2])) s.stage = ST_DONE;
            break;
        default:
            s.stage = ST_DONE;
            break;
        }
    }
}

/* ---- the overlap-add (block 7, after its wet was read): the next hop's head and the frame's tail ---- */

void Ola(State &s, int32_t c)
{
    int16_t *head = s.clr.head[c], *tail = s.clr.tail[c];
    if (s.emax[c] < 0) {
        for (int32_t n = 0; n < kHop; ++n) { head[n] = tail[n]; tail[n] = 0; }
        return;
    }
    const int16_t *f = s.out[c];
    const int16_t *w2 = kWin + kHop;
    const int32_t sh = 15 - s.job[1 + c].exponent;
    if (sh >= 1 && sh <= 30) {
        const int32_t rnd = 1 << (sh - 1);
        for (int32_t n = 0; n < kHop; ++n) head[n] = static_cast<int16_t>(Sat16(((f[n] * kWin[n] + rnd) >> sh) + tail[n]));
        for (int32_t n = 0; n < kHop; ++n) tail[n] = static_cast<int16_t>(Sat16((f[kHop + n] * w2[n] + rnd) >> sh));
    } else if (sh > 30) {
        for (int32_t n = 0; n < kHop; ++n) { head[n] = tail[n]; tail[n] = 0; }
    } else {                                               /* a loud frame: shift left, saturating */
        const int32_t up = -sh;
        for (int32_t n = 0; n < kHop; ++n) {
            int64_t y = static_cast<int64_t>(f[n] * kWin[n]) << up;
            y = y > 32767 ? 32767 : (y < -32768 ? -32768 : y);
            head[n] = static_cast<int16_t>(Sat16(static_cast<int32_t>(y) + tail[n]));
        }
        for (int32_t n = 0; n < kHop; ++n) {
            int64_t y = static_cast<int64_t>(f[kHop + n] * w2[n]) << up;
            tail[n] = static_cast<int16_t>(y > 32767 ? 32767 : (y < -32768 ? -32768 : y));
        }
    }
}

/* ---- onsets: a peak against its slow average ---- */

void Detect(State &s, int32_t peak)
{
    if (s.refractory > 0) --s.refractory;
    const bool onset = s.refractory == 0 && peak > 1500 && peak > 2 * s.env_slow + 600;
    s.env_slow += (peak - s.env_slow) >> 5;
    if (onset) {
        ++s.disp.onsets;
        s.refractory = 48;                                 /* 70 ms */
    }
}

/* ---- the half-rate mix (cs_hall's HalfRate::Mix: Clouds' equal-power crossfade and soft limit) ---- */

int16_t FadeOut(int32_t mix_q16)
{
    const int32_t f = op1clouds::InterpolateQ16(op1clouds::kXfadeOutQ31, mix_q16, 4) >> 16;
    const int32_t g = (f * 46341) >> 15;
    return static_cast<int16_t>(g > 32767 ? 32767 : g);
}

int16_t FadeIn(int32_t mix_q16)
{
    const int32_t f = op1clouds::InterpolateQ16(op1clouds::kXfadeInQ31, mix_q16, 4) >> 16;
    return static_cast<int16_t>((f * 23170) >> 15);
}

inline void MixStep(State &s, int32_t mix)
{
    const int32_t target = (mix << 1) + (mix >> 14);       /* Q16 */
    s.mix_q16 += (target - s.mix_q16) >> 2;
}

/* ---- display ---- */

void Publish(State &s, const Ctl &c, int32_t flags)
{
    Display &d = s.disp;
    for (int32_t i = 0; i < kBands / 2; ++i) {
        d.d[i] = static_cast<uint32_t>(static_cast<uint16_t>(s.band[2 * i].d)) |
                 (static_cast<uint32_t>(static_cast<uint16_t>(s.band[2 * i + 1].d)) << 16);
        d.fb[i] = static_cast<uint32_t>(s.fb_band[2 * i] & 0xffff) | (static_cast<uint32_t>(s.fb_band[2 * i + 1]) << 16);
    }
    d.base_q8 = s.base_q8;
    d.time = c.time;
    d.shape = c.shape;
    d.feedback = FeedbackQ15(c.fb);
    d.mix = c.mix;
    d.sync = c.sync;
    d.pattern = c.pattern;
    d.damp = c.damp;
    d.flags = (c.freeze ? kDispFreeze : 0) | flags;
    d.magic = kMagic;
}

/* True when the block's input is exact silence on the int16 bus (cs_hall's check). */
__attribute__((noinline)) bool SilentScan(const int32_t *l, const int32_t *r)
{
    uint32_t any = 0;
    for (int32_t i = 0; i < kBlock; ++i) any |= static_cast<uint32_t>(l[i]) | static_cast<uint32_t>(r[i]);
    return (any >> 16) == 0;
}
inline bool Silent(const int32_t *l, const int32_t *r)
{
    const uint32_t some = static_cast<uint32_t>(l[0] | r[0] | l[21] | r[42] | l[kBlock - 1] | r[kBlock - 1]);
    if (__builtin_expect((some >> 16) != 0, 1)) return false;
    return SilentScan(l, r);
}

/* ---- init and render ---- */

int init(int slot)
{
    if (slot < 0 || slot >= COOP_FX_SLOTS) return -1;
    uint32_t bytes = 0;
    State *p = static_cast<State *>(coop_fx_scratch(slot, &bytes));
    g_st[slot] = (p && bytes >= sizeof(State)) ? p : nullptr;
    if (!p || !g_st[slot]) return -1;
    State &s = *p;
    s.disp.magic = 0;
    s.disp.onsets = 0;
    s.knobs_valid = 0;
    s.started = 0;
    s.clear_at = 0;
    s.blk = 0;
    s.w = 0;
    s.in_pos = 0;
    s.frozen = 0;
    s.stage = ST_DONE;
    s.cursor = 0;
    s.credit = 0;
    s.work_sum = kFullHop;
    s.full_work = kFullHop;
    s.target = kFullHop / kBlocksPerHop;
    s.xs = 32;
    s.emax[0] = s.emax[1] = -1;
    s.frame_nz = 0;
    s.quiet_hops = s.silent_blocks = s.idle = 0;
    s.env_slow = s.refractory = 0;
    s.dec.Init();
    s.interp[0].Init();
    s.interp[1].Init();
    s.mix_q16 = 0;
    for (int32_t b = 0; b < kBands; ++b) {
        s.band[b].d = s.band[b].d_old = s.band[b].target = 1;
        s.band[b].xf = 0;
        s.fb_band[b] = 0;
    }
    s.base_q8 = 256;
    return 0;
}

void render(int slot, int32_t *l, int32_t *r, const int16_t *params, int n)
{
    if (slot < 0 || slot >= COOP_FX_SLOTS || !g_st[slot] || n != kBlock) return;   /* not bound: dry */
    State &s = *g_st[slot];
    Ctl c;
    ReadCtl(s, params, c);

    if (s.clear_at < static_cast<int32_t>(sizeof(Clr))) {  /* clearing: dry, the wet muted */
        uint32_t *const base = reinterpret_cast<uint32_t *>(&s.clr);
        int32_t end = s.clear_at + static_cast<int32_t>(kClearBytes);
        if (end > static_cast<int32_t>(sizeof(Clr))) end = sizeof(Clr);
        const int32_t mid = end < kExpsAt ? end : kExpsAt;   /* the samples to 0, the band exponents to kZero */
        int32_t i = s.clear_at / 4;
        for (; i < mid / 4; ++i) base[i] = 0;
        for (; i < end / 4; ++i) base[i] = 0x80808080u;
        s.clear_at = end;
        Publish(s, c, kDispClearing);
        return;
    }

    const bool silent = Silent(l, r);
    s.silent_blocks = silent ? s.silent_blocks + 1 : 0;
    if (__builtin_expect(s.idle, 0)) {
        if (silent) {                                      /* idle: the counters and the control only */
            if (s.blk == 0) HopControl(s, c);
            s.in_pos = (s.in_pos + kHalfN) & (kN - 1);
            s.blk = (s.blk + 1) & (kBlocksPerHop - 1);
            MixStep(s, c.mix);
            Detect(s, 0);
            Publish(s, c, kDispIdle);
            return;
        }
        s.idle = 0;
        s.quiet_hops = 0;
    }

    PROF(9, int32_t peak = 0;
    for (int32_t i = 0; i < kBlock; ++i) {                 /* Q31 from the int16 bus: the high half is exact */
        const int32_t a = l[i] >> 16, b = r[i] >> 16;
        s.l16[i] = static_cast<int16_t>(a);
        s.r16[i] = static_cast<int16_t>(b);
        s.mono[i] = static_cast<int16_t>((a + b) >> 1);
    }
    s.dec.Process(s.mono, s.half_in, kHalfN);
    for (int32_t i = 0; i < kHalfN; ++i) { const int32_t a = Abs(s.half_in[i]); if (a > peak) peak = a; }
    Detect(s, peak));

    if (s.blk == 0) {                                      /* a hop starts: its control, the window, the forward job */
        const uint32_t c0 = Clock();
        PROF(8, HopControl(s, c));
        PROF(6, Window(s));
        spec_job_start(&s.job[0], s.fwd, kLog2N, 0, 0);
        s.job[0].flags = SPEC_FLAG_RADIX2;
        s.stage = ST_FWD;
        if (s.emax[0] >= 0 && s.emax[1] >= 0) {            /* the hop before was full: both inverses ran */
            const int32_t decayed = s.full_work - (s.full_work >> 6);
            s.full_work = s.work_sum > decayed ? s.work_sum : decayed;
        }
        if (s.full_work < kFullHop) s.full_work = kFullHop;
        const int32_t w = s.work_sum > s.full_work ? s.work_sum : s.full_work;
        int32_t t = w / kBlocksPerHop + 256;               /* over 8, a little over */
        s.target = t < 2000 ? 2000 : (t > 40000 ? 40000 : t);
        s.work_sum = 0;
        s.credit = 0;
        Charge(s, c0, kWindowCycles);                      /* block 0's */
    }
    for (int32_t i = 0; i < kHalfN; ++i) s.clr.in[(s.in_pos + i) & (kN - 1)] = s.half_in[i];
    s.in_pos = (s.in_pos + kHalfN) & (kN - 1);
    for (int32_t c2 = 0; c2 < 2; ++c2) {
        const int16_t *h = &s.clr.head[c2][s.blk * kHalfN];
        for (int32_t i = 0; i < kHalfN; ++i) s.wet_half[c2][i] = static_cast<int16_t>(h[i] >> 1);   /* half scale */
    }
    const bool last = s.blk == kBlocksPerHop - 1;
    s.credit += s.target;
    Work(s, last);
    if (last) {
        const uint32_t c0 = Clock();
        PROF(7, Ola(s, 0); Ola(s, 1));
        Charge(s, c0, kOlaCycles);
        const bool quiet = !s.frame_nz && s.emax[0] < 0 && s.emax[1] < 0;
        s.quiet_hops = quiet ? s.quiet_hops + 1 : 0;
        if (s.quiet_hops > kFrames + 2 && s.silent_blocks > 2 * kBlocksPerHop + 1 && !kIdleOff) s.idle = 1;
    }
    s.blk = (s.blk + 1) & (kBlocksPerHop - 1);

    PROF(10, s.interp[0].Process(s.wet_half[0], s.wet_full[0], kHalfN);
    s.interp[1].Process(s.wet_half[1], s.wet_full[1], kHalfN);
    MixStep(s, c.mix);
    const int16_t fo = FadeOut(s.mix_q16), fi = FadeIn(s.mix_q16);
    op1clouds::MixSoftLimit(s.l16, s.wet_full[0], kBlock, fo, fi, &op1clouds::kSoftLimit);
    op1clouds::MixSoftLimit(s.r16, s.wet_full[1], kBlock, fo, fi, &op1clouds::kSoftLimit);
    for (int32_t i = 0; i < kBlock; ++i) {
        l[i] = static_cast<int32_t>(s.l16[i]) * 65536;
        r[i] = static_cast<int32_t>(s.r16[i]) * 65536;
    });
    PROF(11, Publish(s, c, 0));
}

}  // namespace

#ifdef COOP_FX_SCRATCH_BYTES
static_assert(sizeof(State) <= COOP_FX_SCRATCH_BYTES, "plugin.json scratch: the state must fit");
#endif
static_assert(sizeof(Clr) % 4 == 0, "the clear runs in words");

extern "C" const coop_fx_t FX_prism = { COOP_FX_MAGIC, COOP_PLUGIN_API, COOP_FX_F_SCREEN, init, render, &SCREEN_prism };
