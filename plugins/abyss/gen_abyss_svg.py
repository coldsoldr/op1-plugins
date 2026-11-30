#!/usr/bin/env python3
"""abyss's screen (e9), design A "Waterfall" (the owner's spectral-screens design, 2026-11-30):

    python3 gen_abyss_svg.py abyss.svg

Almost everything on this screen moves, so it is drawn by the code with raster lines (abyss_screen.cc): the
waterfall's frames with hidden-line removal, the green damping envelope, the white shimmer arcs, the orange mix gauge
and the freeze star. The SVG holds what the raster cannot draw, and the colours:
- a palette (one line per colour the code draws with, read through coop_scr_line_rgba), in a group the code hides
  before every draw: the stock ignores display="none" in the file (abyss 0.2);
- four white dots (r 2.5), one riding each shimmer arc, moved by the code;
- the pending mark: three dark-blue dots with a blue one stepping across them while a grain change rebuilds.

Rules (guide/plugin-guidelines.md 5.3, tools/plugin/pack.py): ids letters and digits, at most 2 decimals, lines,
circles and groups only here, no self-closing tags. Stdlib only, Python 3.8.

Copyright (C) 2026 coldsoldr. GPL-3.0-or-later with the OP-1 firmware permission.
"""
import re
import sys

PALETTE = [('palpen', '#DFD9FF'), ('palblue', '#698EFF'), ('paldkblue', '#283866'), ('palgreen', '#00ED95'),
           ('palwhite', '#FFFFFF'), ('palorange', '#FF3A5D'), ('paldkorange', '#64182A')]
DOT_HOME = (160, 80)                        # the arc dots sit here; the code translates them
PEND = [(236, 24), (246, 24), (256, 24)]


def line(id_, colour):
    return ('<line id="%s" fill="none" stroke="%s" stroke-width="1.5" stroke-linecap="square" x1="0" y1="0" x2="1" '
            'y2="0"></line>' % (id_, colour))


def circle(x, y, fill):
    return '<circle fill="%s" stroke="none" cx="%d" cy="%d" r="2.5"></circle>' % (fill, x, y)


def build():
    e = ['<?xml version="1.0"?>',
         '<svg xmlns="http://www.w3.org/2000/svg" version="1.1" x="0px" y="0px" width="320px" height="160px" '
         'viewBox="0 0 320 160">']
    e.append('<g id="palette" display="none">' + ''.join(line(i, c) for i, c in PALETTE) + '</g>')
    for i in range(4):
        e.append('<g id="dot%d" display="none">%s</g>' % (i, circle(DOT_HOME[0], DOT_HOME[1], '#FFFFFF')))
    e.append('<g id="pending" display="none">' + ''.join(circle(x, y, '#283866') for x, y in PEND) +
             '<g id="pendlit">' + circle(PEND[0][0], PEND[0][1], '#698EFF') + '</g></g>')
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
