#!/usr/bin/env python3
"""prism's screen (e9): the still parts of design C, "Sonar" (the owner's approved spectral-screens mock, 2026-11):

    python3 gen_prism_svg.py prism.svg

The 24 bands are spokes around the centre (160, 88) from radius 9 to 56, in the body tone. Everything that moves is
drawn by prism_screen.cc: the rings (base time blue, the onset pencil, mix orange) and the echoes' ticks (white) and the
first echoes' outline (green) are raster lines over this art; the pencil dots on echoes the onset ring reaches are the
24 groups e0..e23 here (one circle each at the origin, moved by the code); the frozen dot is `frz` (orange, centre).

Rules (guide/plugin-guidelines.md §5.3, tools/plugin/pack.py): ids letters and digits, at most 2 decimals, lines and
circles only, no self-closing tags, strokes 1.5. Stdlib only, Python 3.8.
"""
import math
import re
import sys

BODY, PENCIL, ORANGE = '#45404F', '#DFD9FF', '#FF3A5D'
CX, CY, BANDS = 160, 88, 24


def num(v):
    s = ('%.2f' % v).rstrip('0').rstrip('.')
    return '0' if s in ('-0', '') else s


def line(x1, y1, x2, y2, colour):
    return ('<line fill="none" stroke="%s" stroke-width="1.5" stroke-linecap="square" x1="%s" y1="%s" x2="%s" '
            'y2="%s"></line>' % (colour, num(x1), num(y1), num(x2), num(y2)))


def build():
    e = ['<?xml version="1.0"?>',
         '<svg xmlns="http://www.w3.org/2000/svg" version="1.1" x="0px" y="0px" width="320px" height="160px" '
         'viewBox="0 0 320 160">']
    for b in range(BANDS):                       # the spokes, as the mock's dlyC: at(b, 9) .. at(b, 56)
        a = math.radians(-90 + (b + 0.5) * 360 / BANDS)
        c, s = math.cos(a), math.sin(a)
        e.append(line(CX + c * 9, CY + s * 9, CX + c * 56, CY + s * 56, BODY))
    for b in range(BANDS):                       # the lit echoes' dots, placed by the code
        e.append('<g id="e%d" display="none"><circle fill="%s" stroke="none" cx="0" cy="0" r="2.5"></circle></g>'
                 % (b, PENCIL))
    e.append('<circle id="frz" display="none" fill="%s" stroke="none" cx="%d" cy="%d" r="2.5"></circle>'
             % (ORANGE, CX, CY))
    e.append('</svg>')
    return '\n'.join(e) + '\n'


def check(svg):
    ids = re.findall(r'id="([^"]*)"', svg)
    for i in ids:
        if not re.fullmatch(r'[A-Za-z][A-Za-z0-9]*', i):
            raise ValueError('bad id %r' % i)
    if len(ids) != len(set(ids)):
        raise ValueError('duplicate id')
    if re.search(r'\d\.\d{3,}', svg):
        raise ValueError('more than 2 decimals')
    for bad in ('<text', '<polygon', '<style', 'url(', '/>'):
        if bad in svg:
            raise ValueError('forbidden: %r' % bad)
    return svg


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    svg = check(build())
    with open(sys.argv[1], 'w', encoding='utf-8', newline='\n') as f:
        f.write(svg)
    print('%s: %d bytes, %d ids' % (sys.argv[1], len(svg), len(re.findall(r'id="', svg))))


if __name__ == '__main__':
    main()
