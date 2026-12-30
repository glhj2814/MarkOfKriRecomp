#!/usr/bin/env python3
"""Draws the pictures of the repository page into docs/images/: banner, divider, badges, release header, social preview.

  python tools/repo_images/make_repo_images.py [--chrome <chrome or edge .exe>] [--profile <empty folder>]

Everything is drawn here from numbers: mist, ridges, bamboo, slabs. Nothing is taken, traced or recoloured from the game, and the
title is deliberately not set like the game's logo. The letters are outlines of the free font Shojumaru (Astigmatic, SIL OFL 1.1,
launcher/assets), because GitHub loads no fonts in an SVG. Needs only Python; the PNG for the social preview (set by hand in the
repository's settings) needs Pillow and --chrome, which renders social-preview.svg without a window."""
import argparse
import math
import random
import struct
import subprocess
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve()
ROOT = HERE.parents[2]
OUT = ROOT / 'docs' / 'images'
FONT = next((p / 'launcher/assets/Shojumaru-Regular.ttf' for p in HERE.parents if (p / 'launcher/assets/Shojumaru-Regular.ttf').is_file()), None)
VERSION = '0.1.1-alpha'
TITLE = 'THE MARK OF KRI'  # one even line of capitals


class Font:
    """The little of TrueType that is needed: outlines and widths."""

    def __init__(self, path):
        d = self.d = path.read_bytes()
        self.t = {d[12 + 16 * i:16 + 16 * i].decode(): struct.unpack_from('>I', d, 20 + 16 * i)[0] for i in range(self.u16(4))}
        self.em, self.long = self.u16(self.t['head'] + 18), self.u16(self.t['head'] + 50)
        self.metrics = self.u16(self.t['hhea'] + 34)
        cmap, self.chars = self.t['cmap'], {}
        for i in range(self.u16(cmap + 2)):
            s = cmap + struct.unpack_from('>I', d, cmap + 8 + 8 * i)[0]
            if self.u16(s) != 4:
                continue
            n = self.u16(s + 6)
            for e in range(0, n, 2):
                end, start = self.u16(s + 14 + e), self.u16(s + 16 + n + e)
                delta, at = self.u16(s + 16 + 2 * n + e), s + 16 + 3 * n + e
                for c in range(start, min(end, 0xfffe) + 1):
                    g = self.u16(at + self.u16(at) + 2 * (c - start)) if self.u16(at) else c
                    self.chars[c] = (g + delta) & 0xffff if g else 0

    def u16(self, at):
        return struct.unpack_from('>H', self.d, at)[0]

    def i16(self, at):
        return struct.unpack_from('>h', self.d, at)[0]

    def width(self, g):
        return self.u16(self.t['hmtx'] + 4 * min(g, self.metrics - 1))

    def outline(self, g):
        """[[(x, y, on curve)]]"""
        d, loca = self.d, self.t['loca']
        a, b = struct.unpack_from('>II', d, loca + 4 * g) if self.long else (2 * v for v in struct.unpack_from('>HH', d, loca + 2 * g))
        if a == b:
            return []
        p = self.t['glyf'] + a
        count, p = self.i16(p), p + 10
        if count < 0:  # made of other glyphs
            out = []
            while True:
                flags, part = self.u16(p), self.u16(p + 2)
                dx, dy = struct.unpack_from('>hh' if flags & 1 else '>bb', d, p + 4)
                p += 8 if flags & 1 else 6
                size = 2 if flags & 8 else 4 if flags & 0x40 else 8 if flags & 0x80 else 0
                m = [v / 16384 for v in struct.unpack_from(f'>{size // 2}h', d, p)]
                p += size
                xx, xy, yx, yy = m if len(m) == 4 else (m[0], 0, 0, m[-1]) if m else (1, 0, 0, 1)
                out += [[(x * xx + y * yx + dx, x * xy + y * yy + dy, on) for x, y, on in c] for c in self.outline(part)]
                if not flags & 0x20:
                    return out
        ends = [self.u16(p + 2 * i) for i in range(count)]
        p += 2 * count
        p += 2 + self.u16(p)
        flags = []
        while len(flags) <= ends[-1]:
            f, p = d[p], p + 1
            flags.append(f)
            if f & 8:
                flags += [f] * d[p]
                p += 1
        axes = []
        for short, same in ((2, 16), (4, 32)):
            v, axis = 0, []
            for f in flags:
                if f & short:
                    v += d[p] if f & same else -d[p]
                    p += 1
                elif not f & same:
                    v += self.i16(p)
                    p += 2
                axis.append(v)
            axes.append(axis)
        points = [(x, y, bool(f & 1)) for x, y, f in zip(*axes, flags)]
        return [points[s:e + 1] for s, e in zip([0, *(e + 1 for e in ends)], ends)]

    def text(self, words, size, x, y, anchor='middle', track=0.0):
        """(path data, left, right) of a line of text; track is extra room between letters in parts of the size."""
        k = size / self.em
        glyphs = [self.chars[ord(c)] for c in words]
        total = sum(self.width(g) * k + track * size for g in glyphs) - track * size
        left = x - {'start': 0, 'middle': total / 2, 'end': total}[anchor]
        at, out = left, []
        for g in glyphs:
            for c in self.outline(g):
                pt = [(at + px * k, y - py * k, on) for px, py, on in c]
                if not pt[0][2]:  # begin on the curve
                    pt = [pt[-1], *pt[:-1]] if pt[-1][2] else [((pt[0][0] + pt[-1][0]) / 2, (pt[0][1] + pt[-1][1]) / 2, True), *pt]
                out.append(f'M{num(pt[0][0])} {num(pt[0][1])}')
                i, ring = 1, [*pt, pt[0]]
                while i < len(ring):
                    if ring[i][2]:
                        out.append(f'L{num(ring[i][0])} {num(ring[i][1])}')
                        i += 1
                        continue
                    q, n = ring[i], ring[i + 1]
                    end = n if n[2] else ((q[0] + n[0]) / 2, (q[1] + n[1]) / 2)
                    out.append(f'Q{num(q[0])} {num(q[1])} {num(end[0])} {num(end[1])}')
                    i += 2 if n[2] else 1
                out.append('Z')
            at += self.width(g) * k + track * size
        return ''.join(out), left, left + total


def num(v):
    return f'{v:.1f}'.rstrip('0').rstrip('.') if abs(v) >= 0.05 else '0'


def poly(points):
    return 'M' + 'L'.join(f'{num(x)} {num(y)}' for x, y in points) + 'Z'


def slab(r, x, y, w, h, step, depth):
    """A slab of slate with chipped edges."""
    def side(length):
        at, out = r.uniform(0.3, 1) * step, []
        while at < length - 0.4 * step:
            if r.random() < 0.3:  # a chip knocked out
                cut = r.uniform(0.7, 1.6) * depth
                out += [(at, 0.1 * depth), (at + 0.8 * cut, cut), (at + 2.4 * cut, 0.6 * cut), (at + 3.1 * cut, 0)]
                at += 3.1 * cut
            else:
                out.append((at, r.uniform(0, 0.45) * depth))
            at += r.uniform(0.5, 1.5) * step
        return [p for p in out if p[0] < length - depth]
    c = 1.3 * depth
    pts = [(x + c, y), *((x + a, y + b) for a, b in side(w)[1:]), (x + w - c, y), (x + w, y + c)]
    pts += [*((x + w - b, y + a) for a, b in side(h)[1:]), (x + w, y + h - 0.7 * c), (x + w - 1.4 * c, y + h)]
    pts += [*((x + w - a, y + h - b) for a, b in side(w)[1:]), (x + c, y + h), (x, y + h - c)]
    pts += [*((x + b, y + h - a) for a, b in side(h)[1:]), (x, y + 0.8 * c)]
    return poly(pts)


def ridge(r, w, base, height, valley, rough):
    """Heights of a mountain line from left to right, low in the middle so that the words stand in mist."""
    n = 129
    v = [0.0] * n
    step, amp = 32, 1.0
    for i in range(0, n, step):
        v[i] = r.uniform(-1, 1)
    while step > 1:
        amp *= rough
        for i in range(step // 2, n, step):
            v[i] = (v[i - step // 2] + v[i + step // 2]) / 2 + r.uniform(-amp, amp)
        step //= 2
    out = []
    for i, a in enumerate(v):
        t = i / (n - 1)
        side = abs(2 * t - 1) ** 1.5
        out.append((t * w, base - height * ((1 - valley) + valley * side) * (0.72 + 0.36 * a)))
    return out


def leaf(x, y, size, turn):
    """A bamboo leaf: one stroke of the brush, thick near the stem and drawn out to a point."""
    c, q = math.cos(turn), math.sin(turn)
    p = [(x + size * (a * c - b * q), y + size * (a * q + b * c)) for a, b in ((.3, -.13), (1, .06), (.36, .11))]
    return f'M{num(x)} {num(y)}Q{num(p[0][0])} {num(p[0][1])} {num(p[1][0])} {num(p[1][1])}Q{num(p[2][0])} {num(p[2][1])} {num(x)} {num(y)}Z'


def bamboo(r, x, foot, top, thick, lean, leaves):
    """A stalk of jointed pieces that bends with its height, with a few sprays of leaves."""
    out, y, i = '', foot, 0
    at = lambda v: x + lean * ((foot - v) / (foot - top)) ** 1.8
    piece = (foot - top) / 6.5
    while y > top:
        up = max(top, y - piece * r.uniform(.85, 1.1))
        a, b, t = at(y), at(up + 2), thick / 2
        out += poly([(a - t * 1.18, y), (a - t * .92, y - 5), (b - t * .92, up + 6), (b - t * 1.15, up + 2), (b + t * 1.15, up + 2), (b + t * .92, up + 6), (a + t * .92, y - 5), (a + t * 1.18, y)])
        if i >= 1 and r.random() < leaves:
            s = r.choice((-1, 1)) if abs(lean) < 8 else math.copysign(1, lean) * r.choice((1, 1, -1))
            tx, ty = b + s * thick * r.uniform(2.2, 4.2), up - thick * r.uniform(.2, 1.6)
            out += poly([(b, up + 3), (tx, ty - .8), (tx, ty + .8), (b, up + 6)])
            for k in range(r.randint(3, 5)):
                turn = r.uniform(-.25, 1.25)
                out += leaf(tx, ty, thick * r.uniform(4.2, 7.5), turn if s > 0 else math.pi - turn)
        y, i = up, i + 1
    return out


def bird(x, y, s, tilt):
    p = [(-1, -.18), (-.62, -.34), (-.25, -.12), (-.06, -.06), (0, -.14), (.06, -.06), (.27, -.16), (.66, -.44), (1.02, -.36),
         (.7, -.27), (.42, .02), (.12, .1), (.05, .3), (-.05, .3), (-.1, .1), (-.4, .04), (-.66, -.17)]
    c, q = math.cos(tilt), math.sin(tilt)
    return poly([(x + s * (a * c - b * q), y + s * (a * q + b * c)) for a, b in p])


def stroke(x, y, w, h, gap):
    """Two blade-like strokes that meet at a cut gem: (blades, gem facets)."""
    blades = ''
    for s in (-1, 1):
        a, b = x + s * gap, x + s * w / 2
        blades += (f'M{num(a)} {num(y)}L{num(a + s * h * .9)} {num(y - h * .5)}Q{num(x + s * w * .3)} {num(y - h * .34)} {num(b)} {num(y)}'
                   f'Q{num(x + s * w * .27)} {num(y + h * .1)} {num(a + s * h * 1.5)} {num(y + h * .3)}Z')
    g, t = h * 1.05, h * 0.92
    facets = [([(x, y - t), (x + g, y), (x, y)], '#9be4f4'), ([(x, y - t), (x - g, y), (x, y)], '#e6f8ff'),
              ([(x, y + t), (x - g, y), (x, y)], '#2f86cc'), ([(x, y + t), (x + g, y), (x, y)], '#1c479c')]
    return blades, ''.join(f'<path d="{poly(p)}" fill="{c}"/>' for p, c in facets)


GRADIENTS = '''<linearGradient id="metal" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#f1fbff"/><stop offset=".34" stop-color="#b3e5f4"/><stop offset=".62" stop-color="#55b0df"/><stop offset="1" stop-color="#2a63bd"/></linearGradient>
<linearGradient id="blade"><stop offset="0" stop-color="#2f86cc" stop-opacity="0"/><stop offset=".2" stop-color="#2f7fc6"/><stop offset=".47" stop-color="#5cc0e4"/><stop offset=".53" stop-color="#5cc0e4"/><stop offset=".8" stop-color="#2f7fc6"/><stop offset="1" stop-color="#2f86cc" stop-opacity="0"/></linearGradient>'''


def carved(d, depth, line):
    """Letters cut like metal: lit from the upper left, dark on the lower right."""
    a, b = num(depth), num(depth * 1.25)
    t = '<use href="#t"'
    return (f'<defs><path id="t" d="{d}"/><clipPath id="face"><use href="#t"/></clipPath></defs>'
            f'{t} transform="translate(0 {num(depth * 3)})" fill="#05060f" stroke="#05060f" stroke-width="{num(line)}" opacity=".6" filter="url(#soft)"/>'
            f'{t} fill="#0a0d26" stroke="#0a0d26" stroke-width="{num(line)}" stroke-linejoin="round"/>'
            f'<g clip-path="url(#face)">{t} fill="#fff"/>{t} transform="translate({a} {b})" fill="#17357f"/>'
            f'<g transform="translate({a} {b})"><g clip-path="url(#face)">{t} transform="translate(-{num(2 * depth)} -{num(2.5 * depth)})" fill="url(#metal)"/></g></g></g>')


def scene(font, w, h, title_width, title_y, sub, sub_size, sub_y, small=None, small_size=0, small_y=0, seed=8, edge=True, label=''):
    r = random.Random(seed)
    out = [f'<svg xmlns="http://www.w3.org/2000/svg" width="{w}" height="{h}" viewBox="0 0 {w} {h}" role="img" aria-label="{label}">',
           f'<title>{label}</title><defs>{GRADIENTS}',
           '<linearGradient id="sky" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#181a2b"/><stop offset=".5" stop-color="#343852"/><stop offset="1" stop-color="#1a1d30"/></linearGradient>'
           '<radialGradient id="fog"><stop offset="0" stop-color="#8f97bd" stop-opacity=".62"/><stop offset=".5" stop-color="#737a9f" stop-opacity=".24"/><stop offset="1" stop-color="#737a9f" stop-opacity="0"/></radialGradient>'
           '<radialGradient id="dark"><stop offset="0" stop-color="#090a14" stop-opacity=".72"/><stop offset=".55" stop-color="#090a14" stop-opacity=".3"/><stop offset="1" stop-color="#090a14" stop-opacity="0"/></radialGradient>'
           '<radialGradient id="glow"><stop offset="0" stop-color="#3f9fd8" stop-opacity=".42"/><stop offset="1" stop-color="#2a63bd" stop-opacity="0"/></radialGradient>'
           '<linearGradient id="moon" x1=".2" y1="0" x2=".6" y2="1"><stop offset="0" stop-color="#e4f2fb"/><stop offset=".55" stop-color="#9db6d6" stop-opacity=".75"/><stop offset="1" stop-color="#7f93bb" stop-opacity=".05"/></linearGradient>'
           '<linearGradient id="rim" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#9fcfe8"/><stop offset=".4" stop-color="#4a6ea8"/><stop offset="1" stop-color="#1b2c62"/></linearGradient>'
           f'<filter id="soft" x="-10%" y="-40%" width="120%" height="200%"><feGaussianBlur stdDeviation="{num(h / 70)}"/></filter>']
    colours = ['#5d6a90', '#424d74', '#2a3254', '#13172b']
    for i, c in enumerate(colours):
        fade = ('.12', '.2', '.4', '1')[i]
        out.append(f'<linearGradient id="r{i}" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="{c}"/><stop offset="1" stop-color="{c}" stop-opacity="{fade}"/></linearGradient>')
    shape = slab(r, 5, 5, w - 10, h - 10, 74, 7.5) if edge else f'M0 0H{w}V{h}H0Z'
    out.append(f'<clipPath id="slab"><path d="{shape}"/></clipPath></defs><g clip-path="url(#slab)"><path d="M0 0H{w}V{h}H0Z" fill="url(#sky)"/>')

    def blob(kind, x, y, rx, ry, o=1.0):
        out.append(f'<ellipse cx="{num(x)}" cy="{num(y)}" rx="{num(rx)}" ry="{num(ry)}" fill="url(#{kind})"' + (f' opacity="{o:.2f}"' if o < 1 else '') + '/>')
    for i in range(9):
        blob('fog' if i % 3 else 'dark', r.uniform(-.05, 1.05) * w, r.uniform(0, .55) * h, r.uniform(.16, .34) * w, r.uniform(.1, .26) * h, r.uniform(.5, .95))
    mx, my, mr = w * .79, h * .27, h * .19
    blob('glow', mx, my, mr * 2.6, mr * 2.4, .9)
    out.append(f'<circle cx="{num(mx)}" cy="{num(my)}" r="{num(mr)}" fill="url(#moon)" opacity=".8"/>')
    blob('fog', mx - mr * .5, my + mr * .75, mr * 2.6, mr * .4, .95)
    blob('dark', mx + mr * 1.0, my + mr * .2, mr * 1.5, mr * .16, .6)
    out.append(f'<path fill="#141a30" d="{bird(mx - mr * .15, my - mr * .32, mr * .27, -.12)}{bird(mx - mr * 1.75, my - mr * .5, mr * .17, .1)}{bird(mx - mr * 1.35, my - mr * .72, mr * .11, -.2)}"/>')
    for i, (base, height, valley, rough) in enumerate(((1.0, .62, .45, .52), (1.02, .54, .62, .5), (1.03, .46, .78, .46), (1.04, .30, .82, .38))):
        line = ridge(r, w, h * base, h * height, valley, rough)
        d = 'M0 %d' % (h + 4) + ''.join(f'L{num(x)} {num(y)}' for x, y in line) + f'L{w} {h + 4}Z'
        out.append(f'<path d="{d}" fill="{colours[3]}"/>' if i == 3 else f'<path d="{d}" fill="url(#r{i})"/>')
        if i < 3:
            for _ in range(3):
                blob('fog', r.random() * w, h * (.80 + .07 * i), r.uniform(.2, .36) * w, r.uniform(.06, .12) * h, r.uniform(.45, .85))
    # Bamboo frames the picture: pale stalks deep in the mist, dark ones in front.
    for colour, places in (('#3a4468', (.045, .115, .165, .893, .93, .965)), ('#1e2542', (.018, .082, .935, .985)), ('#0d1021', (-.004, .052, .962, 1.002))):
        near = {'#3a4468': .55, '#1e2542': .8, '#0d1021': 1.15}[colour]
        stalks = ''
        for x in places:
            inward = 1 if x < .5 else -1
            stalks += bamboo(r, (x + r.uniform(-.006, .006)) * w, h * 1.02, -h * r.uniform(.04, .2), h ** .5 * near * .72, inward * r.uniform(-.004, .03) * w, .62)
        out.append(f'<path d="{stalks}" fill="{colour}"/>')
        if near < 1:
            for side in (.03, .97):
                blob('fog', side * w, h * r.uniform(.55, .85), .2 * w, .17 * h, .6)
    blob('dark', w / 2, (title_y + sub_y) / 2, w * .47, h * .36, .8)
    blob('glow', w / 2, title_y - h * .06, w * .46, h * .24)
    probe = font.text(TITLE, 100, 0, 0, 'start', .02)
    size = 100 * title_width / probe[2]
    title, _, _ = font.text(TITLE, size, w / 2, title_y, 'middle', .02)
    out.append(carved(title, size * .021, size * .1))
    line, left, right = font.text(sub, sub_size, w / 2, sub_y, 'middle', .07)
    between = title_y + (sub_y - sub_size * .74 - title_y) * .5
    blades, gem = stroke(w / 2, between, title_width * .86, h * .027, h * .04)
    out.append(f'<path d="{blades}" fill="url(#blade)"/>{gem}')

    def plain(d, s, colour):
        out.append(f'<path d="{d}" fill="{colour}" stroke="#0b0e20" stroke-width="{num(s * .16)}" stroke-linejoin="round" paint-order="stroke"/>')
    plain(line, sub_size, '#f0f6fc')
    if small:
        plain(font.text(small, small_size, w / 2, small_y, 'middle', .06)[0], small_size, '#a9d9ee')
    out.append('</g>')
    if edge:
        out.append(f'<path d="{shape}" fill="none" stroke="#0a0d1e" stroke-width="5"/><path d="{shape}" fill="none" stroke="url(#rim)" stroke-width="2.2"/>')
    out.append('</svg>')
    return '\n'.join(out) + '\n'


def divider():
    blades, gem = stroke(500, 14, 960, 11, 19)
    return ('<svg xmlns="http://www.w3.org/2000/svg" width="1000" height="28" viewBox="0 0 1000 28" role="presentation">'
            f'<defs>{GRADIENTS}</defs><path d="{blades}" fill="url(#blade)"/>{gem}</svg>\n')


def badge(font, label, value, seed):
    size, h = 15.5, 36
    r = random.Random(seed)
    a, _, end = font.text(label, size, 32, 23.6, 'start', .03) if label else ('', 0, 25)
    b, _, end = font.text(value, size, end + 7, 23.6, 'start', .03)
    w = math.ceil(end + 15)
    shape = slab(r, 1.5, 1.5, w - 3, h - 3, 30, 2.6)
    words = f'{label} {value}'.strip()
    return (f'<svg xmlns="http://www.w3.org/2000/svg" width="{w}" height="{h}" viewBox="0 0 {w} {h}" role="img" aria-label="{words}"><title>{words}</title>'
            '<defs><linearGradient id="s" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#434a6b"/><stop offset="1" stop-color="#1d2036"/></linearGradient>'
            '<linearGradient id="rim" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#8fc4e2"/><stop offset="1" stop-color="#2b4a90"/></linearGradient></defs>'
            f'<path d="{shape}" fill="url(#s)" stroke="url(#rim)" stroke-width="1.5"/>{stroke(18, 18, 0, 6, 0)[1]}'
            f'<path d="{a}" fill="#8fd3ee"/><path d="{b}" fill="#f3f8fc"/></svg>\n')


def small_png(big, out):
    """Half the size and 256 colours, or the soft mist makes the file several times larger. Needs Pillow."""
    from PIL import Image
    with Image.open(big) as im:
        im = im.convert('RGB').resize((1280, 640), Image.Resampling.BOX)
    # The blue of the title fills little of the picture: count it several times, or it gets too few colours.
    sample = Image.new('RGB', (1280, 640 + 3 * 140))
    sample.paste(im)
    for i in range(3):
        sample.paste(im.crop((0, 205, 1280, 345)), (0, 640 + 140 * i))
    sample.paste(im.crop((880, 45, 1140, 205)), (0, 640))  # and the moon, over a part that is only mist
    palette = sample.quantize(256, method=Image.Quantize.MEDIANCUT, kmeans=4)
    im.quantize(palette=palette, dither=Image.Dither.NONE).save(out, optimize=True)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--chrome', type=Path)
    p.add_argument('--profile', type=Path)
    a = p.parse_args()
    if not FONT:
        raise SystemExit('launcher/assets/Shojumaru-Regular.ttf not found')
    font = Font(FONT)
    OUT.mkdir(parents=True, exist_ok=True)
    label = 'The Mark of Kri, unofficial PC port'
    files = {
        'banner.svg': scene(font, 1280, 440, 1090, 196, 'UNOFFICIAL PC PORT', 58, 303, 'Bring your own copy of the game', 33, 361, label=label + '. Bring your own copy of the game.'),
        'release-header.svg': scene(font, 1280, 260, 900, 122, 'UNOFFICIAL PC PORT', 46, 208, seed=21, label=label),
        'divider.svg': divider(),
        'badge-version.svg': badge(font, 'Version', VERSION, 1),
        'badge-windows.svg': badge(font, '', 'Windows', 2),
        'badge-license.svg': badge(font, 'Licence', 'GPL-3.0', 3),
        'badge-own-copy.svg': badge(font, '', 'Bring your own copy', 4),
    }
    for name, text in files.items():
        (OUT / name).write_text(text, encoding='utf-8', newline='\n')
    if a.chrome:
        social = scene(font, 1280, 640, 1080, 292, 'UNOFFICIAL PC PORT', 66, 418, 'Bring your own copy of the game', 40, 492, seed=8, edge=False, label=label)
        with tempfile.TemporaryDirectory(dir=a.profile, ignore_cleanup_errors=True) as tmp:
            page = Path(tmp) / 'social.html'
            page.write_text('<!doctype html><meta charset="utf-8"><style>body{margin:0}svg{display:block}</style>' + social, encoding='utf-8')
            subprocess.run([str(a.chrome), '--headless=new', '--disable-gpu', '--no-first-run', '--hide-scrollbars', f'--user-data-dir={Path(tmp) / "profile"}',
                            '--window-size=1280,640', '--force-device-scale-factor=2', f'--screenshot={Path(tmp) / "big.png"}', page.as_uri()], check=True, stderr=subprocess.DEVNULL)
            small_png(Path(tmp) / 'big.png', OUT / 'social-preview.png')
    for f in sorted(OUT.iterdir()):
        print(f'{f.stat().st_size:7d}  {f.name}')


if __name__ == '__main__':
    main()
