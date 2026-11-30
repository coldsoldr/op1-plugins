/* abyss: the Blackfin's fractional and saturating operations the hot loops use, as GCC builtins on the Blackfin
 * (one instruction each) and as C with the same bits elsewhere (the host test; tests/host/abyss sim checks the two
 * builds give the same output). None depends on ASTAT.RND_MOD: the multiplies truncate (T).
 *
 * Copyright (C) 2026 coldsoldr. GPL-3.0-or-later with the OP-1 firmware permission. */
#ifndef COOP_ABYSS_OPS_H
#define COOP_ABYSS_OPS_H
#include <stdint.h>

namespace abyss_ops {

#if defined(__bfin__)
typedef short V2 __attribute__((vector_size(4), __may_alias__));
typedef uint32_t __attribute__((__may_alias__)) U32A;

/* two halves of a word times two halves, each (a * b) >> 15 floored, -1 * -1 saturated: R = A * B (T) */
inline uint32_t MulFr2(uint32_t a, uint32_t b)
{
    V2 r = __builtin_bfin_mult_fr2x16(reinterpret_cast<V2 &>(a), reinterpret_cast<V2 &>(b));
    return reinterpret_cast<U32A &>(r);
}
/* (a * b) >> 15 floored, saturated (R.L = A.L * B.L (T)) */
inline int16_t MulFr(int16_t a, int16_t b) { return __builtin_bfin_mult_fr1x16(a, b); }
/* x << s saturated for s >= 0, x >> -s for s < 0 (ASHIFT (S)) */
inline int32_t ShlSat(int32_t x, int16_t s) { return __builtin_bfin_shl_fr1x32(x, s); }
/* a + b saturated to 16 bits */
inline int16_t AddSat16(int16_t a, int16_t b) { return __builtin_bfin_add_fr1x16(a, b); }
/* the two halves' absolute values, saturated (ABS (V)) */
inline uint32_t Abs2(uint32_t a)
{
    V2 r = __builtin_bfin_abs_fr2x16(reinterpret_cast<V2 &>(a));
    return reinterpret_cast<U32A &>(r);
}
/* the bit length of 0 < x < 2^31: 31 - its redundant sign bits (SIGNBITS; the C library's clz is a call) */
inline int32_t BitLen(int32_t x) { return 31 - __builtin_bfin_norm_fr1x32(x); }
#else
inline int32_t Fr(int32_t a, int32_t b) { return (a == -32768 && b == -32768) ? 32767 : (a * b) >> 15; }
inline uint32_t MulFr2(uint32_t a, uint32_t b)
{
    const int32_t lo = Fr(static_cast<int16_t>(a), static_cast<int16_t>(b));
    const int32_t hi = Fr(static_cast<int16_t>(a >> 16), static_cast<int16_t>(b >> 16));
    return (static_cast<uint32_t>(lo) & 0xffffu) | (static_cast<uint32_t>(hi) << 16);
}
inline int16_t MulFr(int16_t a, int16_t b) { return static_cast<int16_t>(Fr(a, b)); }
inline int32_t ShlSat(int32_t x, int16_t s)
{
    if (s < 0) return s <= -32 ? (x < 0 ? -1 : 0) : (x >> -s);
    int64_t v = static_cast<int64_t>(x) << (s > 32 ? 32 : s);
    if (v > INT32_MAX) return INT32_MAX;
    if (v < INT32_MIN) return INT32_MIN;
    return static_cast<int32_t>(v);
}
inline int16_t AddSat16(int16_t a, int16_t b)
{
    const int32_t v = a + b;
    return static_cast<int16_t>(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
}
inline int32_t BitLen(int32_t x)
{
    int32_t n = 0;
    while (x) {
        ++n;
        x >>= 1;
    }
    return n;
}
inline uint32_t Abs2(uint32_t a)
{
    int32_t lo = static_cast<int16_t>(a), hi = static_cast<int16_t>(a >> 16);
    lo = lo < 0 ? (lo == -32768 ? 32767 : -lo) : lo;
    hi = hi < 0 ? (hi == -32768 ? 32767 : -hi) : hi;
    return static_cast<uint32_t>(lo) | (static_cast<uint32_t>(hi) << 16);
}
#endif

}  // namespace abyss_ops

#endif
