#!/usr/bin/env python3
"""abyss's constant tables: python3 gen_abyss_tables.py > abyss_tables.c (stdlib, Python 3.8).

abyss_ph1024[i] the random-phase codebook: 1024 phases drawn uniformly (xorshift32 from a fixed seed, 16-bit
                phases), each as cos in the low halfword and sin in the high one, Q15 (x 32767, rounded): one load
                gives a slot its phase (a spectrum slot's layout, re low, im high). Each hop walks it from a random
                start with a random odd step, a different walk for each side (abyss.cc SynthBegin).
abyss_h17[i]    the tail's input normalisation h(a) = 1 / sqrt(pi/4 + (1 - pi/4) a / (2 - a)) at a = i / 16, Q14: an
                accumulator A <- g A + c |X| fed Rayleigh-distributed magnitudes |X| has E[A^2] = E[|X|^2] when
                c = a h(a), a = 1 - g (README "The tail").

Copyright (C) 2026 coldsoldr. GPL-3.0-or-later with the OP-1 firmware permission.
"""
import math


def q(v, scale):
    return int(math.floor(v * scale + 0.5))


def main():
    out = ['/* abyss constant tables: written by gen_abyss_tables.py, do not edit. */', '#include <stdint.h>', '']
    seed = 0x2F6B1D35
    words = []
    for _ in range(1024):
        seed ^= (seed << 13) & 0xffffffff
        seed ^= seed >> 17
        seed ^= (seed << 5) & 0xffffffff
        ph = 2 * math.pi * (seed >> 16) / 65536
        c = q(math.cos(ph), 32767) & 0xffff
        s = q(math.sin(ph), 32767) & 0xffff
        words.append('0x%08Xu' % (c | (s << 16)))
    out.append('const uint32_t abyss_ph1024[1024] = {')
    for i in range(0, 1024, 8):
        out.append('    ' + ', '.join(words[i:i + 8]) + ',')
    out.append('};')
    out.append('')
    h = []
    for i in range(17):
        a = i / 16
        h.append(str(q(1 / math.sqrt(math.pi / 4 + (1 - math.pi / 4) * a / (2 - a)), 16384)))
    out.append('const uint16_t abyss_h17[17] = { ' + ', '.join(h) + ' };')
    print('\n'.join(out))


if __name__ == '__main__':
    main()
