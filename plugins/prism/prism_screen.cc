/* prism's screen (e9): design C, "Sonar", of the owner's approved spectral-screens mock (its dlyC). Bands are spokes,
 * time is the distance from the centre (160, 88): R(t) = 8 + lt(t) x 48, lt(t) = log(t / 10 ms) / log(220), 0..1.
 *
 *   spokes            the 24 bands, body tone (prism.svg, still)
 *   blue ring         the base time (blue turn; a tempo division when synced)
 *   green outline     each band's first echo joined, closed (green turn: shape; fn + green: pattern)
 *   white ticks       each band's repeats k >= 2 across its spoke, half-length 1.5 + amp x 2.5 with amp = fb_b^(k - 1)
 *                     (white turn: feedback; fn + white: damp), while amp >= 0.06 and k t <= 2.2 s, k <= 14
 *   pencil ring       expands from the last input onset (the render counts them); the echoes it is passing (within
 *                     180 ms) get a pencil dot (one a band, the svg's e0..e23, radius 2.5)
 *   orange            the centre ring, radius 2.5 + mix x 3.5 (orange turn); a filled dot while frozen (orange click)
 *
 * Inputs: while the view is live, the render's display words (prism.h Display: the band times and feedback, the base
 * time, mix, freeze, the onset counter; the time since the last onset is the screen's, from the counter's changes and
 * dt); otherwise (the effect not yet started at the position, or clearing) the same picture from view->knobs,
 * view->words and view->latches through prism.h's BaseLog2 / BandHops, with no onset ring. While fn is held the parts the plain
 * turns own (the blue and orange rings, the onset ring) dim to the body tone; the fn layer's parts (the outline, the
 * ticks) stay lit.
 *
 * GUI thread only, fixed point (Q10 screen units, Q15 trigonometry), no float, no libc.
 * Copyright (C) 2026 coldsoldr. GPL-3.0-or-later with the OP-1 firmware permission. */
#include <stdint.h>

#include "coop_plugin.h"
#include "coop_fx_screen.h"
#include "prism.h"

namespace {

using namespace coop_scr;
using namespace prism;

const int32_t kCx = 160 << 10, kCy = 88 << 10;
const int32_t kLineW = 1536;                       // 1.5 units
const int32_t kLitMs = 180;
const int32_t kMaxEcho = 14;

const uint8_t kBlue[4] = { 0x69, 0x8E, 0xFF, 0xFF }, kGreen[4] = { 0x00, 0xED, 0x95, 0xFF };
const uint8_t kWhite[4] = { 0xFF, 0xFF, 0xFF, 0xFF }, kOrange[4] = { 0xFF, 0x3A, 0x5D, 0xFF };
const uint8_t kPencil[4] = { 0xDF, 0xD9, 0xFF, 0xFF }, kBody[4] = { 0x45, 0x40, 0x4F, 0xFF };

const char* const kDotIds[kBands] = { "e0", "e1", "e2", "e3", "e4", "e5", "e6", "e7", "e8", "e9", "e10", "e11",
                                      "e12", "e13", "e14", "e15", "e16", "e17", "e18", "e19", "e20", "e21", "e22", "e23" };

bool ready;
void* dots[kBands];
void* frz;
uint32_t last_onsets[COOP_FX_SLOTS];
int32_t since_ms[COOP_FX_SLOTS];                   // since the last onset; large = none
int32_t was_live[COOP_FX_SLOTS];

struct Pic {
  int32_t d[kBands];                               // hops
  int32_t fb[kBands];                              // Q15
  int32_t base_q8;
  int32_t mix;
  bool frozen;
};

// R(t) in Q10 units from log2 of t in hops (Q16).
int32_t RadiusQ10(int32_t log2_hops_q16) {
  int32_t lt = static_cast<int32_t>((static_cast<int64_t>(log2_hops_q16 + kLtOff) * kLtMul) >> 16);   // Q16
  lt = lt < 0 ? 0 : (lt > 65536 ? 65536 : lt);
  return (8 << 10) + ((lt * 48) >> 6);
}

inline void At(int32_t b, int32_t r_q10, int32_t* p) {
  p[0] = kCx + ((r_q10 * kSpokeCos[b]) >> 15);
  p[1] = kCy + ((r_q10 * kSpokeSin[b]) >> 15);
}

void Ring(void* r, int32_t rad_q10, int32_t step, const uint8_t* col) {
  int32_t a[2] = { kCx + ((rad_q10 * kCircCos[0]) >> 15), kCy + ((rad_q10 * kCircSin[0]) >> 15) };
  for (int32_t i = step; i <= kCircle; i += step) {
    const int32_t k = i == kCircle ? 0 : i;
    int32_t b[2] = { kCx + ((rad_q10 * kCircCos[k]) >> 15), kCy + ((rad_q10 * kCircSin[k]) >> 15) };
    coop_scr_line(r, a, b, kLineW, col);
    a[0] = b[0];
    a[1] = b[1];
  }
}

void FromKnobs(const coop_fx_view_t* v, Pic* p) {
  const int32_t time = Clamp15(v->knobs[0]), shape = Clamp15(v->knobs[1]);
  const int32_t fb = FeedbackQ15(Clamp15(v->knobs[2]));
  const int32_t sync = v->words[0] > 0 ? 1 : 0;
  const int32_t pat = v->words[1] < 0 ? 0 : (v->words[1] > 3 ? 3 : v->words[1]);
  const int32_t damp = Clamp15(v->words[2]);
  p->frozen = (v->latches & 1) != 0;
  const int32_t base = BaseLog2(time, sync, sync ? coop_tempo_bpm_q16() : 0);
  p->base_q8 = BaseQ8(base);
  for (int32_t b = 0; b < kBands; ++b) {
    p->d[b] = BandHops(base, shape, pat, b);
    p->fb[b] = p->frozen ? 32768 : BandFeedback(fb, damp, b);
  }
  p->mix = Clamp15(v->knobs[3]);
}

void ScreenInit(void* scr) {
  ready = false;
  if (!FindAll(scr, kDotIds, dots, kBands)) return;
  frz = Find(scr, "frz");
  if (!frz) return;
  for (int32_t s = 0; s < COOP_FX_SLOTS; ++s) {
    last_onsets[s] = 0;
    since_ms[s] = 1 << 20;
    was_live[s] = 0;
  }
  ready = true;
}

void ScreenUpdate(void* scr, int dt, const coop_fx_view_t* v) {
  if (!ready) {
    coop_scr_draw(scr, dt);
    return;
  }
  const int32_t slot = (v->slot >= 0 && v->slot < COOP_FX_SLOTS) ? v->slot : 0;
  Pic p;
  const volatile Display* st = Published<Display>(v, 0);
  bool live = st && st->magic == kMagic && !(st->flags & kDispClearing);
  if (live) {
    for (int32_t i = 0; i < kBands / 2; ++i) {
      const uint32_t dw = st->d[i], fw = st->fb[i];
      p.d[2 * i] = static_cast<int32_t>(dw & 0xffff);
      p.d[2 * i + 1] = static_cast<int32_t>(dw >> 16);
      p.fb[2 * i] = static_cast<int32_t>(fw & 0xffff);
      p.fb[2 * i + 1] = static_cast<int32_t>(fw >> 16);
    }
    for (int32_t b = 0; b < kBands; ++b) {         // clamp what was read (a word may be from the block before)
      p.d[b] = p.d[b] < kDMin ? kDMin : (p.d[b] > kDMax ? kDMax : p.d[b]);
      p.fb[b] = p.fb[b] > 32768 ? 32768 : p.fb[b];
    }
    p.base_q8 = st->base_q8;
    p.base_q8 = p.base_q8 < 64 ? 64 : (p.base_q8 > (kDMax << 8) ? (kDMax << 8) : p.base_q8);
    p.mix = Clamp15(st->mix);
    p.frozen = (st->flags & kDispFreeze) != 0;
    const uint32_t on = st->onsets;
    if (!was_live[slot]) last_onsets[slot] = on;   // the count as found: no ring for onsets before the screen
    if (on != last_onsets[slot]) since_ms[slot] = 0;
    else if (since_ms[slot] < (1 << 20)) since_ms[slot] += dt > 0 ? dt : 0;
    last_onsets[slot] = on;
  } else {
    FromKnobs(v, &p);
    since_ms[slot] = 1 << 20;
  }
  was_live[slot] = live ? 1 : 0;
  const bool fn = (v->mods & 2) != 0;
  const int32_t el = since_ms[slot];

  // the dots on echoes the onset ring is passing (SVG nodes: before the draw)
  for (int32_t b = 0; b < kBands; ++b) {
    int32_t lit = 0;
    if (live && el < 2200 + kLitMs) {
      for (int32_t k = 1, amp = 32767; k <= kMaxEcho && k * p.d[b] <= kDMax; ++k) {
        const int32_t tm = (k * p.d[b] * kMsPerHopQ8) >> 8;
        if (el >= tm && el < tm + kLitMs) lit = k;
        amp = (amp * p.fb[b]) >> 15;
        if (amp < 1966) break;
      }
    }
    if (lit) {
      int32_t q[2];
      At(b, RadiusQ10(spec_log2_q16(static_cast<uint32_t>(lit * p.d[b]))), q);
      SetTranslate(dots[b], q[0], q[1]);
    }
    SetVisible(dots[b], lit != 0);
  }
  SetVisible(frz, p.frozen);
  coop_scr_draw(scr, dt);

  void* r = coop_scr_raster();
  if (!r) return;
  // the base time: the blue ring
  Ring(r, RadiusQ10(spec_log2_q16(static_cast<uint32_t>(p.base_q8)) - (8 << 16)), 1, fn ? kBody : kBlue);
  // the repeats: white ticks across each spoke
  for (int32_t b = 0; b < kBands; ++b) {
    const int32_t c = kSpokeCos[b], s = kSpokeSin[b];
    int32_t amp = (32767 * p.fb[b]) >> 15;          // echo 2's
    for (int32_t k = 2; k <= kMaxEcho && k * p.d[b] <= kDMax && amp >= 1966; ++k) {
      int32_t q[2];
      At(b, RadiusQ10(spec_log2_q16(static_cast<uint32_t>(k * p.d[b]))), q);
      const int32_t h = 1536 + ((amp * 2560) >> 15);
      const int32_t dx = (s * h) >> 15, dy = (c * h) >> 15;
      const int32_t a0[2] = { q[0] - dx, q[1] + dy }, a1[2] = { q[0] + dx, q[1] - dy };
      coop_scr_line(r, a0, a1, kLineW, kWhite);
      amp = (amp * p.fb[b]) >> 15;
    }
  }
  // the first echoes, joined and closed: green
  int32_t first[2], prev[2], cur[2];
  At(0, RadiusQ10(spec_log2_q16(static_cast<uint32_t>(p.d[0]))), first);
  prev[0] = first[0];
  prev[1] = first[1];
  for (int32_t b = 1; b <= kBands; ++b) {
    if (b < kBands) At(b, RadiusQ10(spec_log2_q16(static_cast<uint32_t>(p.d[b]))), cur);
    else { cur[0] = first[0]; cur[1] = first[1]; }
    coop_scr_line(r, prev, cur, kLineW, kGreen);
    prev[0] = cur[0];
    prev[1] = cur[1];
  }
  // the onset ring: pencil, 10 ms .. 2.2 s after the last onset
  if (live && el > 10 && el < 2200) {
    const uint32_t hops_q8 = static_cast<uint32_t>((el << 16) / kMsPerHopQ8);
    Ring(r, RadiusQ10(spec_log2_q16(hops_q8) - (8 << 16)), 1, fn ? kBody : kPencil);
  }
  // mix: the orange centre ring
  Ring(r, 2560 + ((p.mix * 3584) >> 15), 4, fn ? kBody : kOrange);
}

}  // namespace

extern "C" const coop_fx_screen_t SCREEN_prism = { ScreenInit, ScreenUpdate };
