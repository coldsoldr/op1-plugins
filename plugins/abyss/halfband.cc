// The half-rate kernels' C references (halfband.h): the host build only; the Blackfin runs ../shared/halfband_bfin.S,
// bit for bit the same (tests/host/halfband). From plugins/cs_hall/halfband.cc.
//
// Copyright (C) 2026 coldsoldr. GPL-3.0-or-later with the OP-1 firmware permission (the Clouds DSP behind the
// filter: Emilie Gillet, MIT).

#include "halfband.h"

#if !defined(__bfin__)
namespace abyss_hb {
namespace {
const int16_t kTaps[5] = { 10019, -2397, 710, -151, 11 };   // h[+-1], h[+-3] .. h[+-9], Q15
inline int32_t Sat16(int32_t x) { return x > 32767 ? 32767 : (x < -32768 ? -32768 : x); }
}  // namespace

void HalfbandDecimateC(const int16_t* x, int16_t* out, int32_t n) {
  for (int32_t k = 0; k < n; ++k) {
    const int16_t* c = &x[2 * k + 10];
    int32_t y = c[0] * 16384 + 16384;
    for (int32_t t = 0; t < 5; ++t) y += c[2 * t + 1] * kTaps[t] + c[-2 * t - 1] * kTaps[t];
    out[k] = static_cast<int16_t>(Sat16(y >> 15));
  }
}

void HalfbandInterpolateC(const int16_t* x, int16_t* out, int32_t n) {
  for (int32_t m = 0; m < n; ++m) {
    const int16_t* c = &x[m];
    int32_t y = 8192;
    for (int32_t t = 0; t < 5; ++t) y += c[5 + t] * kTaps[t] + c[4 - t] * kTaps[t];
    out[2 * m] = static_cast<int16_t>(Sat16(y >> 14));
    out[2 * m + 1] = c[5];
  }
}
}  // namespace abyss_hb
#endif  // !__bfin__
