/*
 * spectral: the C reference of the shared FFT kernel (spectral.h). This file is the definition: spectral_bfin.S does
 * the same arithmetic, bit for bit (tests/host/spectral checks it in the GNU simulator).
 *
 * The transform. A real x[N] is read as M = N/2 complex points z[n] = x[2n] + i x[2n+1] (a slot: re in the low
 * halfword, im in the high one). A complex FFT of size M = 2^L in place, natural order in and bit-reversed order out,
 * in L radix-2 stages: stage s (0 .. L-1) has 2^s groups of len = M >> (s+1) butterflies; group g's butterflies
 * (a, b) = (slot g*2len + j, the slot len further on) do a' = a + z b, b' = a - z b with z = e^(-2 pi i rev_s(g) / 2^(s+1))
 * = e^(-2 pi i rev11(g) / 4096): every stage reads the same table, spec_twiddle[g], in order. Slot p then holds
 * Z[rev_L(p)]. The real-FFT post-processing pairs bins k and M - k, which sit in slots p and 3h - 1 - p (h the highest
 * power of two <= p: the pairs mirror inside each octave [h, 2h)), and its twiddle e^(-2 pi i k / N) is again
 * spec_twiddle[p]. The inverse runs the same steps backwards: the pre-processing (same pairs), then the stages from
 * s = L-1 down to 0 as Gentleman-Sande butterflies a' = a + b, b' = conj(z) (a - b), bit-reversed in, natural out.
 * No pass reorders anything.
 *
 * The table holds w = -z, so that z = 1 (every stage's group 0) is exact (-32768). Products are Q15 with the
 * Blackfin MAC's default (unbiased) rounding: (sum of a*b + 2^14) >> 15, a tie (remainder exactly 2^14) to the even
 * neighbour, saturated. The asm clears ASTAT.RND_MOD on entry, as cs_hall's kernels do (2026-11-30: biased rounding,
 * RND_MOD set, came out round-to-even in bfin-elf-run anyway, so it is not used: ties are common here, e.g.
 * -16384 * 32767).
 *
 * Block floating point. Each pass takes h = the fewest redundant sign bits of its input (EXPADJ on the Blackfin; the
 * scan pass measures the input, every other pass measures what it writes) and its scale code sc = h - 2:
 *   sc > 0  (h > 2): normalise, the inputs shifted left by sc (exact), then as sc = 0: quiet frames keep their bits;
 *   sc = 0  (|inputs| <= 8192): no scaling;
 *   sc = -1 (|inputs| <= 16384): stages: the sums halved ((ASR) on the Blackfin); post / pre: E and D (already halved
 *           by the formula) halved once more;
 *   sc = -2 (full scale): forward stage: inputs halved first, then (ASR); inverse stage: (ASR) then halved again;
 *           post / pre: E and D halved twice more.
 * The exponent takes -sc. Bounds: forward stage outputs <= 19777 (|z b| <= 1.42 |b|), inverse stage <= 23170, post /
 * pre <= 19777 (E, D <= 8192): nothing saturates. Right shifts are arithmetic (floor), as (ASR) and >>>.
 *
 * Fused passes (the default; SPEC_FLAG_RADIX2 turns them off). Stages s and s + 1 run as one pass of cells: the four
 * slots g*2len + j + {0, 1, 2, 3} * len/2, through stage s's two butterflies with z_g and stage s + 1's with z_2g and
 * z_2g+1, in registers; only the cell's outputs are measured. The first stage of the pair takes the data's scale
 * code, the second is always halved (its inputs are <= 19777 / 23170 by the bounds above, whatever the data): the
 * exponent takes 1 - sc. The forward pairs run (0, 1), (2, 3), ... and an odd last stage alone; the inverse mirrors
 * that. One EXPADJ per output per two stages instead of per stage makes a butterfly 4 packets instead of 5; the price
 * is the second stage's fixed halving (about 1.5 dB, README.md). (In the inverse cell's second stage a product can
 * round up to 32768 when both its inputs sit at +-23170: it saturates to 32767, in the C and the asm alike.)
 *
 * Copyright (C) 2026 coldsoldr. GPL-3.0-or-later with the OP-1 firmware permission.
 */
#include "spectral.h"

#if !defined(__bfin__) || defined(SPEC_NO_ASM) || defined(SPEC_C_REFERENCE)
#define SPEC_HAVE_C 1
#endif

#if defined(__bfin__) && !defined(SPEC_NO_ASM)
#if defined(SPEC_C_REFERENCE)
#define SPEC_K(name, job) (((job)->flags & SPEC_FLAG_C) ? spec_k_##name##_c : spec_k_##name##_asm)
#else
#define SPEC_K(name, job) spec_k_##name##_asm
#endif
#else
#define SPEC_K(name, job) spec_k_##name##_c
#endif

static inline int32_t sp_sat16(int32_t x) { return x > 32767 ? 32767 : (x < -32768 ? -32768 : x); }

/* The sign-bit count of every value folded in acc (an OR of v ^ (v >> 15)), min'd with h: EXPADJ's result. */
static inline int sp_headroom(uint32_t acc, int h) {
    int b = acc ? spec_clz32(acc) - 17 : 15;
    return b < h ? b : h;
}

/* The pass's scale code from its input's headroom: > 0 normalise left, -1 / -2 shift right (see the top). */
static inline int sp_rule(int h) { return h - 2; }

#ifdef SPEC_HAVE_C

/* The MAC's 16-bit extraction of a Q15 product sum: round to nearest, ties to even (RND_MOD = 0), saturate. */
static inline int32_t sp_mulr(int32_t sum) {
    int32_t r = (sum + 0x4000) >> 15;
    if ((sum & 0x7fff) == 0x4000) r &= ~1;
    return sp_sat16(r);
}
static inline uint32_t sp_mag(int32_t v) { return (uint32_t)(v ^ (v >> 31)); }
/* v << s for s > 0 (exact: the headroom allows it), v >> -s (floor) for s < 0 */
static inline int32_t sp_ashift(int32_t v, int s) { return s >= 0 ? (int32_t)((uint32_t)v << s) : v >> -s; }

int spec_k_scan_c(const int16_t *d, int32_t words, int h) {
    uint32_t acc = 0;
    for (int32_t i = 0; i < 2 * words; ++i) acc |= sp_mag(d[i]);
    return sp_headroom(acc, h);
}

/* One forward (Cooley-Tukey) butterfly on a = x[0..1], b = y[0..1] with the table's w (= -z): t = w b; a <- a - t,
 * b <- a + t (= a + z b, a - z b), scaled by the scale code sc (see the top). */
static inline void sp_bf_fwd(int32_t *x, int32_t *y, const int16_t *w, int sc) {
    const int pre = sc > 0 ? sc : (sc == -2 ? -1 : 0);
    int32_t ar = x[0], ai = x[1], br = y[0], bi = y[1];
    const int32_t wr = w[0], wi = w[1];
    int32_t tr, ti;
    if (pre) { ar = sp_ashift(ar, pre); ai = sp_ashift(ai, pre); br = sp_ashift(br, pre); bi = sp_ashift(bi, pre); }
    tr = sp_mulr(wr * br - wi * bi);
    ti = sp_mulr(wr * bi + wi * br);
    if (sc < 0) {
        x[0] = (ar - tr) >> 1; x[1] = (ai - ti) >> 1; y[0] = (ar + tr) >> 1; y[1] = (ai + ti) >> 1;
    } else {
        x[0] = sp_sat16(ar - tr); x[1] = sp_sat16(ai - ti); y[0] = sp_sat16(ar + tr); y[1] = sp_sat16(ai + ti);
    }
}

/* One inverse (Gentleman-Sande) butterfly: s = b + a, u = b - a (scaled by sc); a <- s, b <- conj(w) u
 * (= a + b, conj(z) (a - b)). */
static inline void sp_bf_inv(int32_t *x, int32_t *y, const int16_t *w, int sc) {
    const int pre = sc > 0 ? sc : 0;
    const int32_t ar = sp_ashift(x[0], pre), ai = sp_ashift(x[1], pre), br = sp_ashift(y[0], pre), bi = sp_ashift(y[1], pre);
    const int32_t wr = w[0], wi = w[1];
    int32_t ur, ui;
    if (sc < 0) {
        x[0] = (br + ar) >> 1; x[1] = (bi + ai) >> 1; ur = (br - ar) >> 1; ui = (bi - ai) >> 1;
        if (sc == -2) { x[0] >>= 1; x[1] >>= 1; ur >>= 1; ui >>= 1; }
    } else {
        x[0] = sp_sat16(br + ar); x[1] = sp_sat16(bi + ai); ur = sp_sat16(br - ar); ui = sp_sat16(bi - ai);
    }
    y[0] = sp_mulr(wr * ur + wi * ui);
    y[1] = sp_mulr(wr * ui - wi * ur);
}

static inline void sp_load(int32_t *v, const int16_t *p) { v[0] = p[0]; v[1] = p[1]; }
static inline uint32_t sp_store(int16_t *p, const int32_t *v) {
    p[0] = (int16_t)v[0]; p[1] = (int16_t)v[1];
    return sp_mag(v[0]) | sp_mag(v[1]);
}

/* A rectangle of radix-2 butterflies of one stage: (a, a + boff) with the twiddle at tw. */
static int sp_r2_c(const SpecRect *r, int sc, int h, int inverse) {
    uint32_t acc = 0;
    for (int32_t o = 0; o < r->no; ++o) {
        uint8_t *row = (uint8_t *)r->a + o * r->ao;
        const uint8_t *trow = (const uint8_t *)r->tw + o * r->to;
        for (int32_t k = 0; k < r->ni; ++k) {
            int16_t *pa = (int16_t *)(row + k * r->ai), *pb = (int16_t *)((uint8_t *)pa + r->boff);
            const int16_t *w = (const int16_t *)(trow + k * r->ti);
            int32_t x[2], y[2];
            sp_load(x, pa); sp_load(y, pb);
            if (inverse) sp_bf_inv(x, y, w, sc); else sp_bf_fwd(x, y, w, sc);
            acc |= sp_store(pa, x) | sp_store(pb, y);
        }
    }
    return sp_headroom(acc, h);
}

int spec_k_fwd_c(const SpecRect *r, int sc, int h) { return sp_r2_c(r, sc, h, 0); }
int spec_k_inv_c(const SpecRect *r, int sc, int h) { return sp_r2_c(r, sc, h, 1); }

/* A rectangle of fused cells: stages s and s + 1 on the four slots x0 = a, x1 = a + q, x2 = a + 2q, x3 = a + 3q
 * (q = boff bytes = len / 2 slots); z_g at tw (steps ti / to), z_2g and z_2g+1 at tw2 (steps 2 ti / 2 to).
 * Forward: stage s (x0, x2) and (x1, x3) with z_g at the data's scale code, then stage s + 1 (x0, x1) with z_2g and
 * (x2, x3) with z_2g+1, halved. Inverse: the reverse, stage s + 1 at the scale code, then stage s halved. Only the
 * cell's outputs are measured. */
static int sp_r4_c(const SpecRect *r, int sc, int h, int inverse) {
    uint32_t acc = 0;
    for (int32_t o = 0; o < r->no; ++o) {
        uint8_t *row = (uint8_t *)r->a + o * r->ao;
        const uint8_t *trow = (const uint8_t *)r->tw + o * r->to;
        const uint8_t *t2row = (const uint8_t *)r->tw2 + 2 * o * r->to;
        for (int32_t k = 0; k < r->ni; ++k) {
            int16_t *p0 = (int16_t *)(row + k * r->ai), *p1 = (int16_t *)((uint8_t *)p0 + r->boff);
            int16_t *p2 = (int16_t *)((uint8_t *)p1 + r->boff), *p3 = (int16_t *)((uint8_t *)p2 + r->boff);
            const int16_t *zg = (const int16_t *)(trow + k * r->ti), *z2 = (const int16_t *)(t2row + 2 * k * r->ti);
            int32_t x0[2], x1[2], x2[2], x3[2];
            sp_load(x0, p0); sp_load(x1, p1); sp_load(x2, p2); sp_load(x3, p3);
            if (!inverse) {
                sp_bf_fwd(x0, x2, zg, sc); sp_bf_fwd(x1, x3, zg, sc);
                sp_bf_fwd(x0, x1, z2, -1); sp_bf_fwd(x2, x3, z2 + 2, -1);
            } else {
                sp_bf_inv(x0, x1, z2, sc); sp_bf_inv(x2, x3, z2 + 2, sc);
                sp_bf_inv(x0, x2, zg, -1); sp_bf_inv(x1, x3, zg, -1);
            }
            acc |= sp_store(p0, x0) | sp_store(p1, x1) | sp_store(p2, x2) | sp_store(p3, x3);
        }
    }
    return sp_headroom(acc, h);
}

int spec_k_fwd4_c(const SpecRect *r, int sc, int h) { return sp_r4_c(r, sc, h, 0); }
int spec_k_inv4_c(const SpecRect *r, int sc, int h) { return sp_r4_c(r, sc, h, 1); }

/* The forward post-processing of bin pairs (k at pa, M - k at pb; w = -e^(-2 pi i k / N)):
 * E = (A + conj B) / 2, D = (A - conj B) / 2, both >> shift; P = w D; X[k] = E + i P, X[M-k] = conj(E - i P). */
void spec_k_fpost_c(const SpecPairs *r, int sc) {
    const int pre = sc > 0 ? sc : 0, shift = sc < 0 ? -sc : 0;
    int16_t *pa = r->pa, *pb = r->pb;
    const int16_t *w = r->tw;
    for (int32_t k = 0; k < r->n; ++k, pa += 2, pb -= 2, w += 2) {
        const int32_t ar = sp_ashift(pa[0], pre), ai = sp_ashift(pa[1], pre), br = sp_ashift(pb[0], pre);
        const int32_t bi = sp_ashift(pb[1], pre), wr = w[0], wi = w[1];
        const int32_t er = ((ar + br) >> 1) >> shift, ei = ((ai - bi) >> 1) >> shift;
        const int32_t dr = ((ar - br) >> 1) >> shift, di = ((ai + bi) >> 1) >> shift;
        const int32_t pr = sp_mulr(wr * dr - wi * di), pi = sp_mulr(wr * di + wi * dr);
        pa[0] = (int16_t)sp_sat16(er - pi);
        pa[1] = (int16_t)sp_sat16(ei + pr);
        pb[0] = (int16_t)sp_sat16(er + pi);
        pb[1] = (int16_t)sp_sat16(-sp_sat16(ei - pr));
    }
}

/* The inverse pre-processing (X[k] at pa, X[M-k] at pb): E = (X + conj Y) / 2, O = (X - conj Y) / 2, both >> shift;
 * P = (wi + i wr) O; Z[k] = E - P, Z[M-k] = conj(E + P). */
int spec_k_ipre_c(const SpecPairs *r, int sc, int h) {
    const int pre = sc > 0 ? sc : 0, shift = sc < 0 ? -sc : 0;
    uint32_t acc = 0;
    int16_t *pa = r->pa, *pb = r->pb;
    const int16_t *w = r->tw;
    for (int32_t k = 0; k < r->n; ++k, pa += 2, pb -= 2, w += 2) {
        const int32_t xr = sp_ashift(pa[0], pre), xi = sp_ashift(pa[1], pre), yr = sp_ashift(pb[0], pre);
        const int32_t yi = sp_ashift(pb[1], pre), wr = w[0], wi = w[1];
        const int32_t er = ((xr + yr) >> 1) >> shift, ei = ((xi - yi) >> 1) >> shift;
        const int32_t or_ = ((xr - yr) >> 1) >> shift, oi = ((xi + yi) >> 1) >> shift;
        const int32_t pr = sp_mulr(wi * or_ - wr * oi), pi = sp_mulr(wi * oi + wr * or_);
        const int32_t z1r = sp_sat16(er - pr), z1i = sp_sat16(ei - pi);
        const int32_t z2r = sp_sat16(er + pr), z2i = sp_sat16(-sp_sat16(ei + pi));
        pa[0] = (int16_t)z1r; pa[1] = (int16_t)z1i; pb[0] = (int16_t)z2r; pb[1] = (int16_t)z2i;
        acc |= sp_mag(z1r) | sp_mag(z1i) | sp_mag(z2r) | sp_mag(z2i);
    }
    return sp_headroom(acc, h);
}

#endif /* SPEC_HAVE_C */

/* ---- The job ------------------------------------------------------------------------------------------------- */

void spec_job_start(SpecJob *job, int16_t *data, int log2n, int inverse, int32_t exp_in) {
    job->data = data;
    job->log2n = (uint8_t)log2n;
    job->inverse = (uint8_t)(inverse ? 1 : 0);
    job->pass = 0;
    job->pos = 0;
    job->h = 15;
    job->h_next = 15;
    job->scale = 0;
    job->flags = 0;
    job->reserved = 0;
    job->left = spec_job_units(log2n);
    /* the inverse's 1/M (M = N/2 complex points) goes into the exponent */
    job->exponent = inverse ? exp_in - (log2n - 1) : 0;
}

/* Items [i, i + n) of stage s (radix-2 butterflies) or of the fused stages s, s + 1 (cells), as rectangles: when the
 * items per group are at least the group count, rows are groups (the twiddles fixed along a row); otherwise rows are
 * the positions inside the groups (the twiddles stepping), so the inner loop is always the long one. */
static int sp_stage(SpecJob *job, int s, int fused, uint32_t i, uint32_t n, int h) {
    const int L = job->log2n - 1;
    const int lg = L - s - 1 - fused;                           /* log2 of the items per group */
    const int32_t len = (int32_t)1 << (L - s - 1);              /* stage s's butterfly span, in slots */
    const int by_group = lg >= s;
    const int lr = by_group ? lg : s;                           /* log2 of the row length */
    const uint32_t rlen = (uint32_t)1 << lr, end = i + n;
    SpecRect r;
    r.boff = fused ? 2 * len : 4 * len;
    r.base = job->data;
    r.bytes = (int32_t)4 << L;
    if (by_group) { r.ai = 4; r.ti = 0; r.ao = 8 * len; r.to = 4; }
    else { r.ai = 8 * len; r.ti = 4; r.ao = 4; r.to = 0; }
    while (i < end) {
        const uint32_t row = i >> lr, col = i & (rlen - 1);
        uint32_t g, j;
        if (col || end - i < rlen) {
            r.no = 1;
            r.ni = (int32_t)((rlen - col) < (end - i) ? (rlen - col) : (end - i));
        } else {
            r.no = (int32_t)((end - i) >> lr);
            r.ni = (int32_t)rlen;
        }
        if (by_group) { g = row; j = col; } else { g = col; j = row; }
        r.a = job->data + 2 * ((g << (L - s)) + j);
        r.tw = spec_twiddle + 2 * g;
        r.tw2 = spec_twiddle + 4 * g;
        if (fused) h = job->inverse ? SPEC_K(inv4, job)(&r, job->scale, h) : SPEC_K(fwd4, job)(&r, job->scale, h);
        else h = job->inverse ? SPEC_K(inv, job)(&r, job->scale, h) : SPEC_K(fwd, job)(&r, job->scale, h);
        i += (uint32_t)(r.ni * r.no);
    }
    return h;
}


/* Units [u, u + n) of the post- / pre-processing: unit 0 is slots 0 and 1, unit u >= 1 is the pair at slot p = hp + u
 * (hp the highest power of two <= u) and its mirror 3 * 2hp - 1 - p. */
static int sp_pairs(SpecJob *job, uint32_t u, uint32_t n, int h) {
    int16_t *d = job->data;
    const int sc = job->scale, pre = sc > 0 ? sc : 0, sh = sc < 0 ? -sc : 0;
    const uint32_t end = u + n;
    if (u == 0) {
        const int32_t r0 = d[0] * (1 << pre), i0 = d[1] * (1 << pre), r1 = d[2] * (1 << pre), i1 = d[3] * (1 << pre);
        int32_t a, b, c, e;
        if (!job->inverse) {
            a = sh ? (r0 + i0) >> sh : sp_sat16(r0 + i0);           /* X[0] */
            b = sh ? (r0 - i0) >> sh : sp_sat16(r0 - i0);           /* X[N/2] */
        } else {
            a = ((r0 + i0) >> 1) >> sh;                             /* Z[0] = ((X0 + XM) + i (X0 - XM)) / 2 */
            b = ((r0 - i0) >> 1) >> sh;
        }
        c = r1 >> sh;                                               /* slot 1: conj(Z[M/2]) or conj(X[N/4]) */
        e = sp_sat16(-i1) >> sh;
        d[0] = (int16_t)a; d[1] = (int16_t)b; d[2] = (int16_t)c; d[3] = (int16_t)e;
        if (job->inverse) {
            const uint32_t acc = (uint32_t)(a ^ (a >> 31)) | (uint32_t)(b ^ (b >> 31)) | (uint32_t)(c ^ (c >> 31)) |
                                 (uint32_t)(e ^ (e >> 31));
            h = sp_headroom(acc, h);
        }
        u = 1;
    }
    while (u < end) {
        const uint32_t hp = (uint32_t)1 << (31 - spec_clz32(u)), p = hp + u, hsb = 2 * hp;
        const uint32_t cnt = (hp - (u - hp)) < (end - u) ? (hp - (u - hp)) : (end - u);
        SpecPairs r;
        r.pa = d + 2 * p;
        r.pb = d + 2 * (3 * hsb - 1 - p);
        r.tw = spec_twiddle + 2 * p;
        r.n = (int32_t)cnt;
        if (job->inverse) h = SPEC_K(ipre, job)(&r, sc, h);
        else SPEC_K(fpost, job)(&r, sc);
        u += cnt;
    }
    return h;
}

/* The pass schedule. Forward: 0 scan, then the fused pairs (0, 1), (2, 3), ..., the last stage alone when the stage
 * count L is odd, then the post-processing. Inverse: 0 scan, 1 pre-processing, the last stage alone when L is odd,
 * then the fused pairs from the top down. Returns the kind (0 scan, 1 radix-2 stage, 2 fused stages, 3 pairs) and
 * the (first) stage. */
static int sp_pass_kind(const SpecJob *job, int pass, int *s) {
    const int L = job->log2n - 1, pairs = L >> 1, odd = L & 1;
    int p;
    if (pass == 0) return 0;
    if (job->flags & SPEC_FLAG_RADIX2) {                    /* every stage alone */
        if (!job->inverse) {
            if (pass <= L) { *s = pass - 1; return 1; }
            return 3;
        }
        if (pass == 1) return 3;
        *s = L + 1 - pass;
        return 1;
    }
    if (!job->inverse) {
        p = pass - 1;
        if (p < pairs) { *s = 2 * p; return 2; }
        if (odd && p == pairs) { *s = L - 1; return 1; }
        return 3;
    }
    if (pass == 1) return 3;
    p = pass - 2;
    if (odd) {
        if (p == 0) { *s = L - 1; return 1; }
        --p;
    }
    *s = L - 2 - odd - 2 * p;
    return 2;
}

/* A pass's units: the scan N/8 (four words a unit), a radix-2 stage N/4 (a butterfly a unit), a fused pass N/2 (a cell
 * of four butterflies is four units), the post- / pre-processing N/2 (a bin pair is two units). About 5 cycles of the
 * assembly a unit everywhere, so a job sliced evenly costs about the same in every slice. */
static uint32_t sp_pass_size(const SpecJob *job, int kind) {
    const uint32_t per = (uint32_t)1 << (job->log2n - 2);
    return kind == 0 ? per >> 1 : (kind == 1 ? per : 2 * per);
}

uint32_t spec_job_pass_units(const SpecJob *job) {
    int s;
    return job->left ? sp_pass_size(job, sp_pass_kind(job, job->pass, &s)) - job->pos : 0;
}

int spec_job_run(SpecJob *job, uint32_t units) {
    while (units && job->left) {
        int s = 0, h = job->h_next;
        const int pass = job->pass, kind = sp_pass_kind(job, pass, &s);
        const uint32_t size = sp_pass_size(job, kind);
        uint32_t n = size - job->pos;
        if (n > units) n = units;
        if (job->pos == 0 && pass > 0) job->scale = (int8_t)sp_rule(job->h);
        if (kind == 0) {
            h = SPEC_K(scan, job)(job->data + 8 * job->pos, (int32_t)(4 * n), h);
        } else if (kind == 1) {
            h = sp_stage(job, s, 0, job->pos, n, h);
        } else if (kind == 2) {
            /* a cell is four units: do the cells the units so far complete (the rest stays banked in pos) */
            const uint32_t c0 = job->pos >> 2, c1 = (job->pos + n) >> 2;
            if (c1 > c0) h = sp_stage(job, s, 1, c0, c1 - c0, h);
        } else {
            /* a pair is two units, likewise */
            const uint32_t p0 = job->pos >> 1, p1 = (job->pos + n) >> 1;
            if (p1 > p0) h = sp_pairs(job, p0, p1 - p0, h);
        }
        job->h_next = (uint8_t)h;
        job->pos += n;
        job->left -= n;
        units -= n;
        if (job->pos == size) {
            /* the exponent: -sc, and a fused pass's second stage is always halved */
            if (pass > 0) job->exponent += (kind == 2) - job->scale;
            job->h = job->h_next;
            job->h_next = 15;
            job->pos = 0;
            job->pass = (uint8_t)(pass + 1);
        }
    }
    return job->left == 0;
}

int32_t spec_rfft(int16_t *data, int log2n, int flags) {
    SpecJob job;
    spec_job_start(&job, data, log2n, 0, 0);
    job.flags = (uint8_t)flags;
    spec_job_run(&job, job.left);
    return job.exponent;
}

int32_t spec_irfft(int16_t *data, int log2n, int32_t exp_in, int flags) {
    SpecJob job;
    spec_job_start(&job, data, log2n, 1, exp_in);
    job.flags = (uint8_t)flags;
    spec_job_run(&job, job.left);
    return job.exponent;
}

/* ---- Formats ------------------------------------------------------------------------------------------------- */

void spec_reorder(int16_t *data, int log2n) {
    const uint32_t m = (uint32_t)1 << (log2n - 1);
    uint32_t *w = (uint32_t *)data;
    for (uint32_t p = 1; p < m; ++p) {
        const uint32_t q = spec_bin_of_slot(p, log2n);
        if (q > p) { const uint32_t t = w[p]; w[p] = w[q]; w[q] = t; }
    }
}

void spec_to_int16(int16_t *x, int32_t n, int32_t shift) {
    if (shift >= 0) {
        for (int32_t i = 0; i < n; ++i) {
            int32_t v = x[i];
            if (v > (32767 >> shift)) v = 32767;
            else if (v < (-32768 >> shift)) v = -32768;
            else v = (int32_t)((uint32_t)v << shift);
            x[i] = (int16_t)v;
        }
    } else {
        const int32_t s = -shift > 31 ? 31 : -shift, half = (int32_t)1 << (s - 1);
        for (int32_t i = 0; i < n; ++i) x[i] = (int16_t)((x[i] + half) >> s);
    }
}

/* ---- Helpers ------------------------------------------------------------------------------------------------- */

int16_t spec_sin_q15(uint16_t phase) {
    const uint32_t idx = phase >> 4, frac = phase & 15, i = idx & 1023;
    int32_t v0, v1;
    if (idx & 1024) { v0 = spec_sin_table[1024 - i]; v1 = spec_sin_table[1023 - i]; }
    else { v0 = spec_sin_table[i]; v1 = spec_sin_table[i + 1]; }
    v0 += ((v1 - v0) * (int32_t)frac + 8) >> 4;
    return (int16_t)((idx & 2048) ? -v0 : v0);
}

uint32_t spec_cos_sin(uint16_t phase) {
    return (uint16_t)spec_sin_q15((uint16_t)(phase + 16384)) | ((uint32_t)(uint16_t)spec_sin_q15(phase) << 16);
}

uint32_t spec_isqrt32(uint32_t x) {
    if (!x) return 0;
    {
        const int s = spec_clz32(x) & ~1;
        const uint32_t y = x << s, idx = (y >> 24) - 64, frac = (y >> 16) & 255;
        const uint32_t t0 = spec_sqrt_table[idx] + 32768u, t1 = spec_sqrt_table[idx + 1] + 32768u;
        uint32_t r = (t0 + (((t1 - t0) * frac) >> 8)) >> (s >> 1);
        if (r > 65535) r = 65535;
        while (r * r > x) --r;
        while (r < 65535 && (r + 1) * (r + 1) <= x) ++r;
        return r;
    }
}

int32_t spec_log2_q16(uint32_t x) {
    if (!x) return INT32_MIN;
    {
        const int z = spec_clz32(x);
        const uint32_t m = x << z, idx = (m >> 24) & 127, f = (m >> 8) & 0xffff;
        const uint32_t t0 = spec_log2_table[idx], t1 = spec_log2_table[idx + 1];
        return (int32_t)((uint32_t)(31 - z) << 16) + (int32_t)(t0 + (((t1 - t0) * f + 0x8000) >> 16));
    }
}

uint32_t spec_exp2_q16(int32_t x) {
    const int32_t n = x >> 16;
    const uint32_t f = (uint32_t)x & 0xffff, idx = f >> 9, fr = f & 511;
    const uint32_t t0 = spec_exp2_table[idx], t1 = spec_exp2_table[idx + 1];
    const uint32_t m = t0 + (((t1 - t0) * fr + 256) >> 9);       /* 2^(f / 65536), Q16: 65536 .. 131071 */
    if (n >= 16) return 0xffffffffu;
    if (n >= 0) return m << n;
    if (n < -17) return 0;
    return (m + ((uint32_t)1 << (-n - 1))) >> -n;
}
