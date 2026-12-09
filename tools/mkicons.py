#!/usr/bin/env python3
"""Draw PartMgr's icons (simple generic symbols, no logos) with PIL at 8x and downsample, into icons.h: 4-bit alpha
masks at 18 px (1x) and 36 px (2x), tinted when drawn.  python3 tools/mkicons.py > icons.h"""
from PIL import Image, ImageDraw
import math

SS = 8          # supersampling


def canvas(n):
    im = Image.new('L', (n * SS, n * SS), 0)
    return im, ImageDraw.Draw(im)


def S(v, n):    # 0..24 design units -> supersampled px
    return v * n * SS / 24


def line(d, n, pts, w):
    d.line([(S(x, n), S(y, n)) for x, y in pts], fill=255, width=int(S(w, n)), joint='curve')
    for x, y in (pts[0], pts[-1]):
        r = S(w, n) / 2; d.ellipse([S(x, n) - r, S(y, n) - r, S(x, n) + r, S(y, n) + r], fill=255)


def rect(d, n, x0, y0, x1, y1, r=0, outline=None, w=2):
    box = [S(x0, n), S(y0, n), S(x1, n), S(y1, n)]
    if outline:
        d.rounded_rectangle(box, radius=S(r, n), outline=255, width=int(S(w, n)))
    else:
        d.rounded_rectangle(box, radius=S(r, n), fill=255)


def circle(d, n, cx, cy, r, fill=True, w=2):
    box = [S(cx - r, n), S(cy - r, n), S(cx + r, n), S(cy + r, n)]
    if fill: d.ellipse(box, fill=255)
    else: d.ellipse(box, outline=255, width=int(S(w, n)))


def arc(d, n, cx, cy, r, a0, a1, w=2):
    box = [S(cx - r, n), S(cy - r, n), S(cx + r, n), S(cy + r, n)]
    d.arc(box, a0, a1, fill=255, width=int(S(w, n)))


def poly(d, n, pts):
    d.polygon([(S(x, n), S(y, n)) for x, y in pts], fill=255)


def erase(im, n, fn):
    """draw `fn` in black (cut-outs)"""
    m = Image.new('L', im.size, 0); fn(ImageDraw.Draw(m)); im.paste(0, mask=m)


ICONS = {}
def icon(name):
    def reg(f): ICONS[name] = f; return f
    return reg

@icon('new')
def _(d, n, im): line(d, n, [(12, 4), (12, 20)], 2.6); line(d, n, [(4, 12), (20, 12)], 2.6)
@icon('delete')
def _(d, n, im):
    line(d, n, [(4, 6), (20, 6)], 2); rect(d, n, 9, 2.5, 15, 6, 1, outline=True, w=1.8)
    line(d, n, [(6.5, 8), (7.5, 21), (16.5, 21), (17.5, 8)], 2); line(d, n, [(10, 10), (10.4, 18)], 1.6); line(d, n, [(14, 10), (13.6, 18)], 1.6)
@icon('resize')
def _(d, n, im):
    line(d, n, [(3, 12), (21, 12)], 2.2)
    poly(d, n, [(2, 12), (8, 7), (8, 17)]); poly(d, n, [(22, 12), (16, 7), (16, 17)])
    line(d, n, [(12, 4), (12, 20)], 1.6)
@icon('move')
def _(d, n, im):
    rect(d, n, 8, 6, 16, 18, 1.5, outline=True, w=2)
    poly(d, n, [(1.5, 12), (6, 8), (6, 16)]); poly(d, n, [(22.5, 12), (18, 8), (18, 16)])
@icon('format')
def _(d, n, im):
    rect(d, n, 4, 4, 20, 20, 3, outline=True, w=2)
    for y in (9, 13, 17): line(d, n, [(8, y), (16, y)], 1.6)
@icon('type')
def _(d, n, im):
    poly(d, n, [(3, 4), (12, 4), (21, 13), (13, 21), (3, 11)])
    erase(im, n, lambda e: e.ellipse([S(6, n), S(6.5, n), S(9.5, n), S(10, n)], fill=255))
@icon('name')
def _(d, n, im):
    poly(d, n, [(15, 4), (20, 9), (9, 20), (4, 20), (4, 15)])
    erase(im, n, lambda e: e.line([(S(13, n), S(6, n)), (S(18, n), S(11, n))], fill=255, width=int(S(1.6, n))))
@icon('info')
def _(d, n, im):
    circle(d, n, 12, 12, 9.5, fill=False, w=2); circle(d, n, 12, 7.5, 1.5); line(d, n, [(12, 11), (12, 17)], 2.4)
@icon('gpt')
def _(d, n, im):
    rect(d, n, 3, 5, 21, 19, 2, outline=True, w=2); line(d, n, [(3, 10), (21, 10)], 1.8); line(d, n, [(10, 10), (10, 19)], 1.8)
@icon('undo')
def _(d, n, im):
    arc(d, n, 13, 13, 7, 200, 450, 2.2); poly(d, n, [(2, 9), (9, 5), (9.5, 13)])
@icon('apply')
def _(d, n, im): line(d, n, [(4, 13), (10, 19), (20, 6)], 3)
@icon('help')
def _(d, n, im):
    circle(d, n, 12, 12, 9.5, fill=False, w=2); arc(d, n, 12, 9.5, 3.5, 180, 405, 2.2); line(d, n, [(12, 13), (12, 14.5)], 2.2); circle(d, n, 12, 17.6, 1.4)
@icon('quit')
def _(d, n, im):
    arc(d, n, 12, 13, 8, 300, 600, 2.4); line(d, n, [(12, 3), (12, 12)], 2.4)
@icon('warn')
def _(d, n, im):
    poly(d, n, [(12, 2.5), (22.5, 20.5), (1.5, 20.5)])
    erase(im, n, lambda e: (e.line([(S(12, n), S(8.5, n)), (S(12, n), S(14, n))], fill=255, width=int(S(2.4, n))),
                            e.ellipse([S(10.7, n), S(15.8, n), S(13.3, n), S(18.4, n)], fill=255)))
@icon('ok')
def _(d, n, im):
    circle(d, n, 12, 12, 10)
    erase(im, n, lambda e: e.line([(S(7, n), S(12.5, n)), (S(10.5, n), S(16, n)), (S(17, n), S(8.5, n))], fill=255, width=int(S(2.6, n))))
# disks
@icon('nvme')
def _(d, n, im):
    rect(d, n, 2, 8, 22, 16, 1.5, outline=True, w=1.8)
    for x in (6, 10, 14): rect(d, n, x, 10.5, x + 2.6, 13.5, 0.5)
    line(d, n, [(18.5, 10.5), (18.5, 13.5)], 1.4)
@icon('hdd')
def _(d, n, im):
    rect(d, n, 4, 3, 20, 21, 2.5, outline=True, w=2); circle(d, n, 12, 11, 4.5, fill=False, w=1.8); circle(d, n, 12, 11, 1.2)
    line(d, n, [(15, 17.5), (17, 17.5)], 1.6)
@icon('usb')
def _(d, n, im):
    rect(d, n, 7, 9, 17, 22, 2, outline=True, w=2); rect(d, n, 8.5, 2, 15.5, 9, 0.5, outline=True, w=1.6)
    rect(d, n, 10, 4.5, 11.3, 6.2, 0); rect(d, n, 12.7, 4.5, 14, 6.2, 0)
@icon('sd')
def _(d, n, im):
    poly(d, n, [(6, 2), (16, 2), (19, 5), (19, 22), (5, 22), (5, 3)])
    erase(im, n, lambda e: [e.rectangle([S(x, n), S(4, n), S(x + 1.6, n), S(8, n)], fill=255) for x in (8, 11, 14)])
@icon('disk')
def _(d, n, im):
    rect(d, n, 3, 6, 21, 18, 2.5, outline=True, w=2); circle(d, n, 17, 12, 1.4); line(d, n, [(6, 12), (12, 12)], 1.6)
# partition categories
@icon('cat-boot')
def _(d, n, im): poly(d, n, [(13, 2), (5, 13.5), (11, 13.5), (10, 22), (19, 9.5), (13, 9.5), (14.5, 2)])
@icon('cat-data')
def _(d, n, im):
    for y in (6, 12, 18): arc(d, n, 12, y, 7, 0, 180, 1.8)
    d.ellipse([S(5, n), S(3, n), S(19, n), S(9, n)], outline=255, width=int(S(1.8, n)))
    line(d, n, [(5, 6), (5, 18)], 1.8); line(d, n, [(19, 6), (19, 18)], 1.8)
@icon('cat-swap')
def _(d, n, im):
    line(d, n, [(5, 8), (19, 8)], 2); poly(d, n, [(20.5, 8), (15.5, 4), (15.5, 12)])
    line(d, n, [(19, 16), (5, 16)], 2); poly(d, n, [(3.5, 16), (8.5, 12), (8.5, 20)])
@icon('cat-lock')
def _(d, n, im):
    rect(d, n, 5, 10.5, 19, 21, 2); arc(d, n, 12, 10.5, 4.5, 180, 360, 2.2); line(d, n, [(7.5, 10.5), (7.5, 11.5)], 2.2); line(d, n, [(16.5, 10.5), (16.5, 11.5)], 2.2)
    erase(im, n, lambda e: e.ellipse([S(10.7, n), S(14, n), S(13.3, n), S(16.6, n)], fill=255))
@icon('cat-free')
def _(d, n, im):
    for k in range(6):
        a = k * math.pi / 3
        rect(d, n, 12 + 8 * math.cos(a) - 1.1, 12 + 8 * math.sin(a) - 1.1, 12 + 8 * math.cos(a) + 1.1, 12 + 8 * math.sin(a) + 1.1, 1.1)
    rect(d, n, 10, 10, 14, 14, 2)
@icon('cat-unknown')
def _(d, n, im):
    rect(d, n, 3, 3, 21, 21, 4, outline=True, w=2); arc(d, n, 12, 10, 3.5, 180, 405, 2.2); line(d, n, [(12, 13.5), (12, 14.8)], 2.2); circle(d, n, 12, 17.6, 1.4)
@icon('grip')
def _(d, n, im):
    for x in (9, 15):
        for y in (7, 12, 17): circle(d, n, x, y, 1.5)

out = ['/* generated by tools/mkicons.py - do not edit */',
       'typedef struct { unsigned char n; const unsigned char *bits; } ICONIMG;']
names = list(ICONS)
out.append('enum {' + ', '.join('IC_' + k.upper().replace('-', '_') for k in names) + ', IC_COUNT };')
for n in (18, 36):
    arrs = []
    for k in names:
        im, d = canvas(n)
        ICONS[k](d, n, im)
        im = im.resize((n, n), Image.LANCZOS)
        px = [min(15, (v + 8) >> 4) for v in im.tobytes()]
        data = bytearray(px[i] | (px[i + 1] << 4) for i in range(0, len(px), 2))
        nm = f'ic{n}_' + k.replace('-', '_')
        out.append(f'static const unsigned char {nm}[{len(data)}] = {{' + ','.join(map(str, data)) + '};')
        arrs.append(nm)
    out.append(f'static const ICONIMG Icons{n}[IC_COUNT] = {{' + ','.join(f'{{{n},{a}}}' for a in arrs) + '};')
print('\n'.join(out))
