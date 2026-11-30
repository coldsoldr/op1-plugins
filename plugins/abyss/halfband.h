// abyss's 2:1 half-rate path: the 19-tap halfband decimator and interpolator that cs_hall uses (plugins/cs_hall/
// halfband.h, from te-op1-cfw ports/clouds/src/core/halfband.h), without its soft-limit mix (abyss mixes linearly: no
// squash). The kernels are ../shared/halfband_bfin.S; their C references (halfband.cc) build on the host only.
//
// Blackman-windowed sinc halfband, DC gain 1, int16 samples, Q15 taps.
//
// Copyright (C) 2026 coldsoldr. GPL-3.0-or-later with the OP-1 firmware permission (the Clouds DSP behind the
// filter: Emilie Gillet, MIT).

#ifndef COOP_ABYSS_HALFBAND_H_
#define COOP_ABYSS_HALFBAND_H_

#include <stdint.h>

namespace abyss_hb {

const int32_t kMaxIn = 64;   // input samples per call

extern "C" void HalfbandDecimateAsm(const int16_t* x, int16_t* out, int32_t n);
extern "C" void HalfbandInterpolateAsm(const int16_t* x, int16_t* out, int32_t n);

#if !defined(__bfin__)
void HalfbandDecimateC(const int16_t* x, int16_t* out, int32_t n);       // 18 history, then 2n new; n out
void HalfbandInterpolateC(const int16_t* x, int16_t* out, int32_t n);    // 9 history, then n new; 2n out
#endif

inline void Decimate(const int16_t* x, int16_t* out, int32_t n) {
#if defined(__bfin__)
  HalfbandDecimateAsm(x, out, n);
#else
  HalfbandDecimateC(x, out, n);
#endif
}

inline void Interpolate(const int16_t* x, int16_t* out, int32_t n) {
#if defined(__bfin__)
  HalfbandInterpolateAsm(x, out, n);
#else
  HalfbandInterpolateC(x, out, n);
#endif
}

struct Decimator {
  static const int32_t kHistory = 18;
  alignas(4) int16_t x[kHistory + kMaxIn];   // the kernel reads words
  void Init() { for (int32_t i = 0; i < kHistory; ++i) x[i] = 0; }
  // 2n samples (already copied to x + kHistory by the caller) -> n out
  void Run(int16_t* out, int32_t n) {
    Decimate(x, out, n);
    for (int32_t i = 0; i < kHistory; ++i) x[i] = x[2 * n + i];
  }
  int16_t* in() { return x + kHistory; }
};

// 0.3: ten samples of history, not nine, so that in() is 4-byte aligned and the stage before (an interpolator's or
// the kernel's word stores) can write straight into it. The kernel reads x[0 .. n + 9] for n outputs pairs: the
// newest sample waits for the next call (one sample more of delay, the same filter).
struct Interpolator {
  static const int32_t kHistory = 10;
  alignas(4) int16_t x[kHistory + kMaxIn / 2 + 2];
  void Init() { for (int32_t i = 0; i < kHistory; ++i) x[i] = 0; }
  // n samples (written to in() by the caller) -> 2n out
  void Run(int16_t* out, int32_t n) {
    Interpolate(x, out, n);
    for (int32_t i = 0; i < kHistory; ++i) x[i] = x[n + i];
  }
  int16_t* in() { return x + kHistory; }
};

}  // namespace abyss_hb

#endif  // COOP_ABYSS_HALFBAND_H_
