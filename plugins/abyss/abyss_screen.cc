/* abyss's screen (e9): design A, "Waterfall" (the owner's spectral-screens design, 2026-11-30; README "Screen").
 *
 * The tail's spectrum stacked back in time, newest at the front: 45 log bands from left to right, each frame raised by
 * its band levels, the history frames stepped back up and to the right (4.2, -4.6 units a frame). Decay sets how many
 * frames stand behind the front one (3 + decay x 10): the back one blue, the ones between dark blue, the front one
 * pencil at width 2. Lines only: a frame hides what lies below it (a floating horizon, front to back), no fills.
 * Over it: the green damping envelope (tone, and the fixed 100 Hz low cut), the white shimmer hops (an arc from a
 * band up by the interval, a dot riding it), the orange mix gauge (x 300, y 136 .. 40), the orange freeze star at
 * (286, 24) while the latch is on, and the blue pending mark while a grain change rebuilds.
 *
 * Inputs: view->knobs (decay, tone, shimmer, mix), view->words (grain, interval, drift), view->latches (freeze), and
 * the render's display words (abyss.h AbyssDisplay: the band levels, pending, the grain) while view->live. The screen
 * keeps its own history of the levels, a frame every 100 ms, for the slot it shows. When the view is not live it draws
 * the same picture at rest (every frame flat), with the knobs' parts.
 *
 * GUI thread only, no float, no libc, no static constructors. Copyright (C) 2026 coldsoldr. GPL-3.0-or-later with the
 * OP-1 firmware permission. */
#include <stdint.h>
#include "coop_plugin.h"
#include "coop_fx_screen.h"
#include "abyss.h"

namespace {

using namespace coop_scr;

const int32_t kNB = ABYSS_BANDS;
const int32_t kHist = 13;                          /* frames behind the front one at most */
const int32_t kX0 = 22, kX1 = 262, kBase = 136, kH = 54;
const int32_t kDx = 4301, kDy = -4710;             /* 4.2, -4.6 units a frame, Q10 */
const int32_t kCols = 320;
const int32_t kFar = 32767;                        /* the horizon where nothing is drawn yet (Q4 units) */
const int32_t kArcs = 4;
const int32_t kArcMs = 700;
const int32_t kJump[3] = { 5, 3, 8 };              /* oct, 5th, oct + 5th in bands (5 an octave) */

const char *const kNodeIds[] = { "palpen", "palblue", "paldkblue", "palgreen", "palwhite", "palorange", "paldkorange",
                                 "dot0", "dot1", "dot2", "dot3", "pending", "pendlit", "palette" };
enum { N_PEN, N_BLUE, N_DKBLUE, N_GREEN, N_WHITE, N_ORANGE, N_DKORANGE, N_DOT0, N_PENDING = N_DOT0 + kArcs, N_PENDLIT,
       N_PALETTE, N_COUNT };

/* 0.2: the palette's group is hidden by the code before every draw. Its display="none" in the SVG is not enough: the
 * stock draws it anyway (op1emu gate 2026-11-30: the seven palette lines, (0, 0) to (1, 0), left a blended pixel at
 * the screen's top left; cs_hall's one palette line shows the same in its own orange). A node hidden with
 * coop_scr_visible is skipped by the group draw. */
void HidePalette(void *scr)
{
    void *p = coop_scr_find(scr, "palette");
    if (p) coop_scr_visible(p, 0);
}
static_assert(sizeof(kNodeIds) / sizeof(kNodeIds[0]) == N_COUNT, "node ids");

struct Arc {
    int32_t on, src, dst, age;
};

bool ready;
void *nodes[N_COUNT];
Colour pal[7];
int32_t xq[kNB];                                   /* the bands' x, Q10 */

/* what the screen keeps (for the slot it shows) */
int32_t shown_slot;
uint8_t front[kNB];
uint8_t hist[kHist][kNB];                          /* hist[(head + k) % kHist]: k + 1 frames back */
int32_t head, hist_ms, last_seq;
Arc arcs[kArcs];
int32_t arc_acc;
uint32_t rng;
int32_t pend_ms;
int32_t pend_hold;                                 /* ms the mark stays after a grain change was seen */
int32_t last_grain;

/* the floating horizon: the smallest y drawn so far at each column, and the frame being drawn */
int16_t hor[kCols + 1];                            /* Q4 units: 1/16 of a unit is finer than the screen */
int16_t cur[kCols + 1];

void Reset()
{
    for (int32_t i = 0; i < kNB; ++i) front[i] = 0;
    for (int32_t k = 0; k < kHist; ++k)
        for (int32_t i = 0; i < kNB; ++i) hist[k][i] = 0;
    head = 0;
    hist_ms = 0;
    last_seq = -1;
    for (int32_t a = 0; a < kArcs; ++a) arcs[a].on = 0;
    arc_acc = 0;
}

void ScreenInit(void *scr)
{
    ready = false;
    shown_slot = -1;
    rng = 0x2545F491u;
    last_grain = -1;
    pend_hold = 0;
    pend_ms = 0;
    Reset();
    HidePalette(scr);
    if (!FindAll(scr, kNodeIds, nodes, N_COUNT)) return;
    for (int32_t i = 0; i < 7; ++i) {
        const uint8_t *c = LineStyle(scr, kNodeIds[i]);
        if (!c) return;
        ReadColour(&pal[i], c);
    }
    for (int32_t i = 0; i < kNB; ++i) xq[i] = (kX0 << 10) + (i * ((kX1 - kX0) << 10)) / (kNB - 1);
    ready = true;
}

uint32_t Rand()
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

inline void Line(void *r, int32_t x0, int32_t y0, int32_t x1, int32_t y1, int32_t width, const Colour &c)
{
    const int32_t a[2] = { x0, y0 }, b[2] = { x1, y1 };
    coop_scr_line(r, a, b, width, c.rgba);
}

/* How far (x, y) is above the horizon at its column, Q10, clamped to +-1024 units (> 0: visible). */
inline int32_t Margin(int32_t x, int32_t y)
{
    const int32_t c = (x + 512) >> 10;
    int32_t m = (c < 0 || c > kCols) ? (1 << 20) : (static_cast<int32_t>(hor[c]) << 6) - y;
    if (m > (1 << 20)) m = 1 << 20;
    if (m < -(1 << 20)) m = -(1 << 20);
    return m;
}

/* One frame's polyline (points in Q10), drawn where it is above the horizon; its curve noted in cur[]. Each segment is
 * cut at the whole columns inside it; a piece that crosses the horizon is cut where it crosses. */
int32_t Frame(void *r, const int32_t *px, const int32_t *py, int32_t width, const Colour &col)
{
    int32_t lines = 0;
    for (int32_t s = 0; s + 1 < kNB; ++s) {
        const int32_t xa = px[s], ya = py[s], xb = px[s + 1], yb = py[s + 1];
        const int32_t span = (xb - xa) >> 4;
        if (span <= 0) continue;
        int32_t ux = xa, uy = ya, um = Margin(xa, ya);
        int32_t run_x = ux, run_y = uy, in_run = um > 0;
        int32_t c = (xa >> 10) + 1;
        for (;;) {
            int32_t vx = c << 10;
            if (vx >= xb) vx = xb;
            const int32_t vy = ya + ((yb - ya) * ((vx - xa) >> 4)) / span;
            const int32_t vm = Margin(vx, vy);
            const int32_t ci = (vx + 512) >> 10;
            if (ci >= 0 && ci <= kCols && (vy >> 6) < cur[ci]) cur[ci] = static_cast<int16_t>(vy >> 6);
            if ((um > 0) != (vm > 0)) {            /* the line crosses the horizon in this piece */
                const int32_t t = (um << 10) / (um - vm);                      /* Q10 */
                const int32_t cx = ux + (((vx - ux) * t) >> 10), cy = uy + (((vy - uy) * t) >> 10);
                if (um > 0) {
                    if (r) Line(r, run_x, run_y, cx, cy, width, col);
                    ++lines;
                    in_run = 0;
                } else {
                    run_x = cx;
                    run_y = cy;
                    in_run = 1;
                }
            }
            ux = vx;
            uy = vy;
            um = vm;
            if (vx >= xb) break;
            ++c;
        }
        if (in_run) {
            if (r) Line(r, run_x, run_y, xb, yb, width, col);
            ++lines;
        }
    }
    return lines;
}

/* A point of the cubic from (x0, y0) to (x1, y1) with both controls 18 units above their ends; t Q10. */
void Bezier(int32_t x0, int32_t y0, int32_t x1, int32_t y1, int32_t t, int32_t *x, int32_t *y)
{
    const int32_t m = 1024 - t;
    const int32_t b0 = (((m * m) >> 10) * m) >> 10, b1 = 3 * ((((m * m) >> 10) * t) >> 10);
    const int32_t b2 = 3 * ((((m * t) >> 10) * t) >> 10), b3 = (((t * t) >> 10) * t) >> 10;
    const int32_t c0y = y0 - (18 << 10), c1y = y1 - (18 << 10);
    *x = (b0 * (x0 >> 4) + b1 * (x0 >> 4) + b2 * (x1 >> 4) + b3 * (x1 >> 4)) >> 6;
    *y = (b0 * (y0 >> 4) + b1 * (c0y >> 4) + b2 * (c1y >> 4) + b3 * (y1 >> 4)) >> 6;
}

inline int32_t LevelY(int32_t lv) { return (kBase << 10) - ((lv * kH) << 10) / 255; }

void ScreenUpdate(void *scr, int dt, const coop_fx_view_t *v)
{
    HidePalette(scr);                              /* before every draw, not only once (cheap: a lookup and a byte) */
    if (!ready) {
        coop_scr_draw(scr, dt);
        return;
    }
    if (dt < 0) dt = 0;
    if (dt > 200) dt = 200;
    const int32_t slot = v->slot;
    const volatile AbyssDisplay *d = Published<AbyssDisplay>(v);
    const bool live = d && d->magic == ABYSS_MAGIC;
    if (slot != shown_slot || (!live && last_seq != -1)) Reset();
    shown_slot = slot;
    const int32_t decay = Clamp15(v->knobs[0]), tone = Clamp15(v->knobs[1]), shim = Clamp15(v->knobs[2]);
    const int32_t mix = Clamp15(v->knobs[3]);
    int32_t interval = v->words[1];
    if (interval < 0 || interval > 2) interval = 0;
    const bool frozen = (v->latches & 1) != 0;
    bool pending = false;

    /* ---- the state: the levels, the history, the hops, the pending mark ---- */
    if (live) {
        const uint32_t flags = d->flags;
        pending = (flags & ABYSS_F_PENDING) != 0;
        const int32_t grain = static_cast<int32_t>(d->grain);
        if (last_grain >= 0 && grain != last_grain) pend_hold = 400;   /* a change shows for at least 0.4 s */
        last_grain = grain;
        if (v->words[0] != grain) pending = true;  /* turned, not yet taken by the render */
        const int32_t seq = static_cast<int32_t>(d->seq);
        if (seq != last_seq) {
            last_seq = seq;
            for (int32_t w = 0; w < 12; ++w) {
                const uint32_t word = d->level[w];
                for (int32_t k = 0; k < 4 && 4 * w + k < kNB; ++k)
                    front[4 * w + k] = static_cast<uint8_t>(word >> (8 * k));
            }
        }
        if (!frozen) {                             /* the history steps on (a frozen tail holds its picture) */
            hist_ms += dt;
            if (hist_ms >= 100) {
                hist_ms = 0;
                head = head == 0 ? kHist - 1 : head - 1;
                for (int32_t i = 0; i < kNB; ++i) hist[head][i] = front[i];
            }
        }
    }
    if (pend_hold > 0) {
        pend_hold -= dt;
        pending = true;
    }
    const int32_t jump = kJump[interval];
    if (live && !frozen && shim > 0) {             /* new hops, up to 5 a second at full shimmer */
        arc_acc += shim * dt * 5;
        while (arc_acc >= 32767 * 1000) {
            arc_acc -= 32767 * 1000;
            int32_t sum = 0;
            for (int32_t i = 0; i + jump < kNB; ++i) sum += front[i];
            if (sum < 64) break;
            int32_t pick = static_cast<int32_t>(Rand() % static_cast<uint32_t>(sum)), i = 0;
            while (i + jump < kNB - 1 && (pick -= front[i]) >= 0) ++i;
            for (int32_t a = 0; a < kArcs; ++a) {
                if (!arcs[a].on) {
                    arcs[a].on = 1;
                    arcs[a].src = i;
                    arcs[a].dst = i + jump;
                    arcs[a].age = 0;
                    break;
                }
            }
        }
    } else {
        arc_acc = 0;
    }
    for (int32_t a = 0; a < kArcs; ++a) {
        Arc &arc = arcs[a];
        if (arc.on) {
            arc.age += dt;
            if (arc.age >= kArcMs || !live) arc.on = 0;
        }
        void *dot = nodes[N_DOT0 + a];
        SetVisible(dot, arc.on != 0);
        if (arc.on) {
            int32_t x, y;
            Bezier(xq[arc.src], LevelY(front[arc.src]), xq[arc.dst], LevelY(front[arc.dst]), (arc.age << 10) / kArcMs,
                   &x, &y);
            SetTranslate(dot, x - (160 << 10), y - (80 << 10));
        }
    }
    SetVisible(nodes[N_PENDING], pending);
    if (pending) {
        pend_ms = (pend_ms + dt) % 600;
        SetTranslate(nodes[N_PENDLIT], ((pend_ms / 200) * 10) << 10, 0);
    } else {
        pend_ms = 0;
    }

    coop_scr_draw(scr, dt);                        /* the SVG: the hops' dots and the pending mark */
    void *r = coop_scr_raster();

    /* ---- the waterfall, front to back ---- */
    int32_t nf = 3 + (decay * 10 + 16383) / 32767;
    if (nf > kHist) nf = kHist;
    for (int32_t c = 0; c <= kCols; ++c) hor[c] = kFar;
    int32_t px[kNB], py[kNB];
    for (int32_t k = 0; k <= nf; ++k) {
        const uint8_t *lv = k == 0 ? front : hist[(head + k - 1) % kHist];
        const int32_t ox = k * kDx, oy = k * kDy;
        for (int32_t i = 0; i < kNB; ++i) {
            px[i] = xq[i] + ox;
            py[i] = LevelY(lv[i]) + oy;
        }
        for (int32_t c = 0; c <= kCols; ++c) cur[c] = kFar;
        const Colour &col = k == 0 ? pal[N_PEN] : (k == nf ? pal[N_BLUE] : pal[N_DKBLUE]);
        Frame(r, px, py, k == 0 ? 2048 : 1536, col);
        for (int32_t c = 0; c <= kCols; ++c)
            if (cur[c] < hor[c]) hor[c] = cur[c];
    }
    if (!r) return;

    /* ---- the damping envelope: high damping above the tone corner, the low cut below 100 Hz ---- */
    {
        const int32_t lhi = 10804 + ((tone * 3497) >> 15);           /* log2 of the corner, Q10 */
        int32_t ex = 0, ey = 0;
        for (int32_t i = 0; i < kNB; ++i) {
            const int32_t lf = 13751 + ((2 * i - 89) * 1024) / 10;   /* the band's centre, log2 Hz Q10 */
            int32_t dmp = lf - lhi;
            if (6803 - lf > dmp) dmp = 6803 - lf;
            if (dmp < 0) dmp = 0;
            if (dmp > 2560) dmp = 2560;
            const int32_t y = ((kBase - kH - 8) << 10) + (dmp * (kH + 4) * 1024) / 2560;
            if (i) Line(r, ex, ey, xq[i], y, 1536, pal[N_GREEN]);
            ex = xq[i];
            ey = y;
        }
    }

    /* ---- the shimmer hops' arcs ---- */
    for (int32_t a = 0; a < kArcs; ++a) {
        const Arc &arc = arcs[a];
        if (!arc.on) continue;
        const int32_t x0 = xq[arc.src], y0 = LevelY(front[arc.src]), x1 = xq[arc.dst], y1 = LevelY(front[arc.dst]);
        int32_t lx = x0, ly = y0;
        for (int32_t sg = 1; sg <= 12; ++sg) {
            int32_t x, y;
            Bezier(x0, y0, x1, y1, (sg << 10) / 12, &x, &y);
            Line(r, lx, ly, x, y, 1536, pal[N_WHITE]);
            lx = x;
            ly = y;
        }
    }

    /* ---- the mix gauge ---- */
    {
        const int32_t x = 300 << 10, y0 = 136 << 10, y1 = 40 << 10;
        const int32_t yv = y0 - ((((y0 - y1) >> 5) * mix) >> 10);
        Line(r, x, y0, x, y1, 2048, pal[N_DKORANGE]);
        Line(r, x, y0, x, yv, 2048, pal[N_ORANGE]);
        Line(r, x - (3 << 10), yv, x + (3 << 10), yv, 2048, pal[N_ORANGE]);
    }

    /* ---- the freeze star ---- */
    if (frozen) {
        const int32_t cx = 286 << 10, cy = 24 << 10;
        Line(r, cx - (5 << 10), cy, cx + (5 << 10), cy, 1536, pal[N_ORANGE]);
        Line(r, cx - 2560, cy - 4434, cx + 2560, cy + 4434, 1536, pal[N_ORANGE]);
        Line(r, cx + 2560, cy - 4434, cx - 2560, cy + 4434, 1536, pal[N_ORANGE]);
    }
}

}  // namespace

extern "C" const coop_fx_screen_t SCREEN_abyss = { ScreenInit, ScreenUpdate };

#if defined(ABYSS_TEST)
/* tests/host/abyss: the waterfall's horizon on given levels, without a raster (the lines it would draw) */
extern "C" int abyss_test_frame_lines(const unsigned char *front_lv, const unsigned char *back_lv)
{
    for (int32_t c = 0; c <= kCols; ++c) hor[c] = kFar;
    for (int32_t i = 0; i < kNB; ++i) xq[i] = (kX0 << 10) + (i * ((kX1 - kX0) << 10)) / (kNB - 1);
    int32_t px[kNB], py[kNB], total = 0;
    Colour c = {};
    for (int32_t k = 0; k < 2; ++k) {
        const unsigned char *lv = k == 0 ? front_lv : back_lv;
        for (int32_t i = 0; i < kNB; ++i) {
            px[i] = xq[i] + k * kDx;
            py[i] = LevelY(lv[i]) + k * kDy;
        }
        for (int32_t cc = 0; cc <= kCols; ++cc) cur[cc] = kFar;
        const int32_t n = Frame(0, px, py, 1536, c);
        if (k == 1) total = n;
        for (int32_t cc = 0; cc <= kCols; ++cc)
            if (cur[cc] < hor[cc]) hor[cc] = cur[cc];
    }
    return total;
}
#endif
