#!/usr/bin/env python3
"""prism's constant tables (prism_tables.h): the bands, the bit-reversed slots, the sqrt-Hann window, the four
patterns, the damping curve, the tempo divisions and the screen's angles.

    python3 gen_prism_tables.py > prism_tables.h

tests/host/prism checks prism_tables.h is what this writes. Stdlib only, Python 3.8.
"""
import math

N = 512                      # the STFT frame at 22.05 kHz
HOP = 256
FS = 22050
BANDS = 24
RANGE_OCT = 2                # shape x pattern spans +-2 octaves of time (prism.h BandHops)
DAMP_TOP = 0.55              # damp x h(b), h rising 0 .. 0.55 from the lowest band to the highest (the approved design)
DIVS = [('1/32', 1 / 32), ('1/16', 1 / 16), ('1/8t', 1 / 12), ('1/8', 1 / 8), ('1/4t', 1 / 6), ('1/4', 1 / 4),
        ('1/2', 1 / 2), ('1 bar', 1.0)]
CIRCLE = 40                  # segments of a screen ring


def edges():
    """24 log-spaced bands over bins 1 .. 256 (bin 256 = Nyquist): band b is bins e[b] .. e[b + 1] - 1, each at least
    one bin wide (the lowest ten are single bins)."""
    e = [1]
    for j in range(1, BANDS + 1):
        t = round(257 ** (j / BANDS)) if j < BANDS else 257
        e.append(max(e[-1] + 1, t))
    return e


def rev8(k):
    r = 0
    for _ in range(8):
        r = (r << 1) | (k & 1)
        k >>= 1
    return r


def xorshift(s):
    s ^= (s << 13) & 0xffffffff
    s ^= s >> 17
    s ^= (s << 5) & 0xffffffff
    return s


def patterns():
    """pattern(b) in [-1, 1], Q15: ramp, arch, zigzag, random (a fixed shuffle of 24 evenly spaced values)."""
    out = []
    for p in range(4):
        row = []
        for b in range(BANDS):
            x = b / (BANDS - 1)
            q = [x, 1 - abs(2 * x - 1), (b % 4) / 3, None][p]
            if q is not None:
                row.append(round((2 * q - 1) * 32767))
        out.append(row)
    vals = [round((2 * i / (BANDS - 1) - 1) * 32767) for i in range(BANDS)]
    s = 0x9E3779B9
    for i in range(BANDS - 1, 0, -1):          # Fisher-Yates with xorshift32
        s = xorshift(s)
        j = s % (i + 1)
        vals[i], vals[j] = vals[j], vals[i]
    out[3] = vals
    return out


def q16(v):
    return int(round(v * 65536))


def c_array(ctype, name, vals, per=16):
    lines = ['static const %s %s[%d] = {' % (ctype, name, len(vals))]
    for i in range(0, len(vals), per):
        lines.append('    ' + ', '.join(str(v) for v in vals[i:i + per]) + ',')
    lines.append('};')
    return '\n'.join(lines)


def main():
    e = edges()
    hop_s = HOP / FS
    out = ['/* prism_tables.h: written by gen_prism_tables.py, do not edit (tests/host/prism checks it). */',
           '#ifndef COOP_PRISM_TABLES_H_', '#define COOP_PRISM_TABLES_H_', '#include <stdint.h>', '',
           'namespace prism {', '',
           '/* band b: bins kEdge[b] .. kEdge[b + 1] - 1 (natural order; bin 256 = Nyquist is the last band\'s last) */',
           c_array('uint16_t', 'kEdge', e, 25),
           'static const int32_t kMaxWidth = %d;' % max(e[i + 1] - e[i] for i in range(BANDS)), '',
           '/* the spectrum slot holding bin k (1 .. 255): k bit-reversed over 8 bits (spec_bin_of_slot is its own inverse) */',
           c_array('uint8_t', 'kSlot', [0] + [rev8(k) for k in range(1, 256)]), '',
           '/* the sqrt-Hann (sine) window, both ways: round(32767 sin(pi (n + 0.5) / 512)), n 0..511 */',
           c_array('int16_t', 'kWin', [round(32767 * math.sin(math.pi * (n + 0.5) / N)) for n in range(N)]), '',
           '/* pattern(b), Q15 in [-1, 1]: ramp, arch, zigzag, random (a fixed shuffle) */',
           'static const int16_t kPattern[4][%d] = {' % BANDS]
    for row in patterns():
        out.append('    { ' + ', '.join(str(v) for v in row) + ' },')
    out += ['};', '',
            '/* h(b): how much more a band loses on a repeat at full damp, Q15 (0 .. %.2f, rising to the top band) */' % DAMP_TOP,
            c_array('int16_t', 'kDampH', [round(DAMP_TOP * b / (BANDS - 1) * 32767) for b in range(BANDS)], 12), '',
            '/* log2 of the base time in hops, Q16: unsynced 10 ms x 200^v; synced the division of a 4/4 bar */',
            'static const int32_t kLog2Base = %d;      /* log2(0.01 s in hops) */' % q16(math.log2(0.01 / hop_s)),
            'static const int32_t kLog2Range = %d;     /* log2(200) */' % q16(math.log2(200)),
            'static const int32_t kLog2Min = %d;       /* log2(10 ms in hops) */' % q16(math.log2(0.01 / hop_s)),
            'static const int32_t kLog2Max = %d;       /* log2(2.2 s in hops) */' % q16(math.log2(2.2 / hop_s)),
            '/* log2(division x 240 s x 22050 / 256), Q16: minus log2(BPM) gives the division in hops */',
            c_array('int32_t', 'kDivLog2', [q16(math.log2(d * 240 * FS / HOP)) for _, d in DIVS], 8), '',
            '/* the screen: lt(t) = log2(t / 10 ms) / log2(220) with t in hops: (log2(hops) + kLtOff) x kLtMul >> 16 */',
            'static const int32_t kLtOff = %d;' % q16(math.log2(hop_s / 0.01)),
            'static const int32_t kLtMul = %d;' % q16(1 / math.log2(220)),
            'static const int32_t kMsPerHopQ8 = %d;     /* 11.61 ms a hop, Q8 */' % round(hop_s * 1000 * 256),
            '/* spoke b at -90 + (b + 0.5) x 15 degrees: cos, sin Q15 */',
            c_array('int16_t', 'kSpokeCos', [round(32767 * math.cos(math.radians(-90 + (b + 0.5) * 360 / BANDS))) for b in range(BANDS)], 12),
            c_array('int16_t', 'kSpokeSin', [round(32767 * math.sin(math.radians(-90 + (b + 0.5) * 360 / BANDS))) for b in range(BANDS)], 12),
            '/* a ring of %d segments: cos, sin Q15 */' % CIRCLE,
            c_array('int16_t', 'kCircCos', [round(32767 * math.cos(2 * math.pi * i / CIRCLE)) for i in range(CIRCLE)], 10),
            c_array('int16_t', 'kCircSin', [round(32767 * math.sin(2 * math.pi * i / CIRCLE)) for i in range(CIRCLE)], 10),
            'static const int32_t kCircle = %d;' % CIRCLE, '',
            '}  // namespace prism', '', '#endif', '']
    print('\n'.join(out), end='')


if __name__ == '__main__':
    main()
