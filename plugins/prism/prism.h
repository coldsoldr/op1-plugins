/* prism: the state in the slot's position buffer (sdk/coop_plugin.h e8), shared by the render (prism.cc) and the screen
 * (prism_screen.cc, e9: it reads only `disp`, at offset 0, through coop_fx_view_t.state while the view is live), and
 * the band times both compute (BaseLog2, BandHops: the render from params, the screen from the knobs when the view is not live).
 *
 * Copyright (C) 2026 coldsoldr. GPL-3.0-or-later with the OP-1 firmware permission. */
#ifndef COOP_PRISM_H_
#define COOP_PRISM_H_
#include <stdint.h>

#include "../shared/spectral/spectral.h"
#include "halfband.h"
#include "prism_tables.h"

namespace prism {

const int32_t kBlock = 64;                  /* samples a render at 44.1 kHz */
const int32_t kHalfN = 32;                  /* the same block at 22.05 kHz */
const int32_t kLog2N = 9;
const int32_t kN = 512;                     /* the STFT frame, 23.2 ms */
const int32_t kHop = 256;                   /* 11.6 ms */
const int32_t kBins = 256;                  /* bins 1 .. 256 are kept (DC is dropped) */
const int32_t kBands = 24;
const int32_t kBlocksPerHop = kHop / kHalfN;   /* 8 */
const int32_t kFrames = 190;                /* the store: 190 hops, 2.206 s */
const int32_t kDMin = 1, kDMax = 189;       /* a band's time in hops (11.6 ms .. 2.194 s; 10 ms .. 2.2 s rounded) */
const int32_t kLatencyHops = 3;             /* the STFT's own delay: N + one hop of slicing = 768 samples, 34.8 ms */
const int32_t kXfadeHops = 4;               /* a band's time change crossfades over 4 hops (46 ms) */
const int8_t kZero = -128;                  /* a band exponent meaning "this band is silent in this frame" */
const int32_t kFloor = 24;                  /* a band whose largest |re|, |im| is under this (DFT units) is stored as silent */
const int32_t kExpMax = 22;                 /* band exponents 0 .. 22: values up to 127 x 2^22 */
const uint32_t kMagic = 0x4D535250u;        /* "PRSM": the render has published */

/* What the render publishes for the screen (sdk/coop_plugin.h "Display data"): whole 32-bit words at the start of the
 * state, written once a block (the clearing blocks too), after the DSP; the DSP never reads them. */
struct Display {
    uint32_t magic;                         /* kMagic */
    uint32_t d[kBands / 2];                 /* each band's time in hops (band 2i low half, 2i + 1 high half) */
    uint32_t fb[kBands / 2];                /* each band's feedback, Q15 (32768 = frozen), pairs as d */
    int32_t base_q8;                        /* the base time (the blue ring) in hops, Q8 */
    int32_t time;                           /* the blue turn, Q15 (decoded from the range units) */
    int32_t shape;                          /* green, Q15 (16384 = no spread) */
    int32_t feedback;                       /* white, Q15 of the 0 .. 95 % range */
    int32_t mix;                            /* orange, Q15 */
    int32_t sync;                           /* word 5: 0 off, 1 on */
    int32_t pattern;                        /* word 6: 0 ramp, 1 arch, 2 zigzag, 3 random */
    int32_t damp;                           /* word 7, Q15 */
    int32_t flags;                          /* kDispFreeze, kDispClearing, kDispIdle */
    uint32_t onsets;                        /* input onsets counted (the screen reacts to a change) */
};
const int32_t kDispFreeze = 1, kDispClearing = 2, kDispIdle = 4;

struct Band {
    int16_t d;                              /* the time in force, hops */
    int16_t d_old;                          /* the time being crossfaded from */
    int16_t xf;                             /* 0: steady; 1 .. kXfadeHops - 1: the crossfade's hop */
    int16_t target;                         /* the time the controls ask for */
};

/* What init's slices clear (dry, wet muted, until done): 7,632 bytes, two blocks. The mantissas (bins) are never
 * cleared: a band whose exponent is kZero is not read. */
struct Clr {
    int16_t in[kN] __attribute__((aligned(4)));          /* the mono input at 22.05 kHz, the last 512 samples */
    int16_t head[2][kHop] __attribute__((aligned(4)));   /* this hop's wet, L / R */
    int16_t tail[2][kHop] __attribute__((aligned(4)));   /* the last frame's second half, windowed */
    int8_t exps[kFrames][kBands];                        /* each stored frame's band exponents */
};

struct State {
    Display disp;                           /* offset 0: the screen's */
    /* controls */
    int16_t raw[4];                         /* params[0..3] as last seen */
    int32_t q[4];                           /* the turns, Q15 */
    int32_t knobs_valid;
    int32_t key_time, key_shape, key_pattern, key_sync;   /* what the targets were made from */
    uint32_t key_bpm;
    int32_t base_q8;
    int32_t fb_band[kBands];                /* Q15, 32768 = frozen (an exact copy) */
    Band band[kBands];
    int32_t started;                        /* 0 until the first hop: the times start without a crossfade */
    int32_t clear_at;                       /* bytes of Clr cleared; sizeof(Clr) = done */
    /* the hop */
    int32_t blk;                            /* this block in the hop, 0 .. 7 */
    int32_t w;                              /* the frame the hop writes, 0 .. kFrames - 1 */
    int32_t in_pos;                         /* the input ring's next write, 0 .. kN - 1 */
    int32_t frozen;                         /* freeze for this hop */
    SpecJob job[3];                         /* forward, inverse L, inverse R */
    int32_t stage, cursor;                  /* the hop's work: Work() in prism.cc */
    int32_t credit;                         /* cycles of work the hop may still do in this block (Work) */
    int32_t target;                         /* cycles of work a block, from the hop before */
    int32_t work_sum;                       /* this hop's work so far, cycles */
    int32_t full_work;                      /* a full hop's work (both inverses), a decaying peak, cycles */
    int32_t xs;                             /* the forward spectrum's shift into DFT units: (x << 16) >> xs */
    int32_t emax[2];                        /* the largest band exponent read for each side, or -1: the side is silent */
    int32_t frame_nz;                       /* a band was stored non-silent this hop */
    /* idle */
    int32_t quiet_hops, silent_blocks, idle;
    /* onsets */
    int32_t env_slow, refractory;
    /* the half-rate path */
    op1clouds::HalfbandDecimator dec;
    op1clouds::HalfbandInterpolator interp[2];
    int32_t mix_q16;
    int16_t half_in[kHalfN] __attribute__((aligned(4)));
    int16_t wet_half[2][kHalfN] __attribute__((aligned(4)));
    int16_t wet_full[2][kBlock] __attribute__((aligned(4)));
    int16_t l16[kBlock] __attribute__((aligned(4)));
    int16_t r16[kBlock] __attribute__((aligned(4)));
    int16_t mono[kBlock] __attribute__((aligned(4)));
    /* the transforms' buffers and the band temporary */
    int16_t fwd[kN] __attribute__((aligned(4)));
    int16_t out[2][kN] __attribute__((aligned(4)));
    int32_t tmp[2 * kMaxWidth];
    Clr clr;
    int8_t bins[kFrames][2 * kBins];        /* the store: bin k's re, im at [2 (k - 1)], [2 (k - 1) + 1] */
};

/* log2 of the base time in hops, Q16: the blue turn (Q15), or with sync on its division of the tempo (BPM Q16). */
inline int32_t BaseLog2(int32_t time_q15, int32_t sync, uint32_t bpm_q16)
{
    if (sync) {
        const int32_t i = (time_q15 * 7 + 16384) >> 15;                  /* 0 .. 7: 1/32 .. 1 bar */
        return kDivLog2[i] - (spec_log2_q16(bpm_q16) - (16 << 16));
    }
    return kLog2Base + static_cast<int32_t>((static_cast<int64_t>(time_q15) * kLog2Range) >> 15);
}

/* Band b's time in hops: base x 2^(shape x pattern(b) x 2 octaves), clamped to 10 ms .. 2.2 s and rounded to whole
 * hops, kDMin .. kDMax. shape_q15 16384 is no spread; 0 and 32767 spread +-2 octaves in opposite directions. */
inline int32_t BandHops(int32_t base_log2, int32_t shape_q15, int32_t pattern, int32_t b)
{
    const int32_t s = shape_q15 * 2 - 32767;                             /* -32767 .. 32767 */
    int32_t l = base_log2 + ((s * kPattern[pattern][b]) >> 13);          /* Q30 x 2 octaves -> Q16 */
    l = l < kLog2Min ? kLog2Min : (l > kLog2Max ? kLog2Max : l);
    int32_t d = static_cast<int32_t>((spec_exp2_q16(l) + 32768) >> 16);
    return d < kDMin ? kDMin : (d > kDMax ? kDMax : d);
}

/* The base time in hops, Q8 (the screen's blue ring), clamped as the bands are. */
inline int32_t BaseQ8(int32_t base_log2)
{
    const int32_t l = base_log2 < kLog2Min ? kLog2Min : (base_log2 > kLog2Max ? kLog2Max : base_log2);
    return static_cast<int32_t>(spec_exp2_q16(l) >> 8);
}

/* A band's feedback, Q15: feedback x (1 - damp x h(b)). */
inline int32_t BandFeedback(int32_t fb_q15, int32_t damp_q15, int32_t b)
{
    return (fb_q15 * (32767 - ((damp_q15 * kDampH[b]) >> 15))) >> 15;
}

/* The white turn (Q15) as feedback, Q15: 0 .. 95 %. */
inline int32_t FeedbackQ15(int32_t white_q15) { return (white_q15 * 31130) >> 15; }

}  // namespace prism

#endif
