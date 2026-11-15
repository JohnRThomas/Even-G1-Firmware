#!/usr/bin/env python3
"""Writes src/ui/hub/hub_g2_metrics.c: the advances and the kerning of the two text fonts of the Even G2
firmware, for the hub's text layout (CONFIG_HUB_G2_METRICS).

Only numbers are taken from the image (advance widths, kerning classes and values): no glyph bitmaps.

Usage: python3 -I gen_g2_metrics.py MAIN_IMAGE [OUT.c] [--stats]   (OUT.c is run through clang-format)
MAIN_IMAGE is the main application of G2 firmware 2.3.0.24 without its 32-byte OTA header (load address
0x438000, SHA-256 fffbf74b...655c5). The fonts are LVGL "fmt_txt" fonts (lv_font_fmt_txt_dsc_t, 16-byte
glyph descriptors, class kerning); each of the two text styles is a chain of them, the first font that has
a code point gives its glyph:
    BG27 (EvenHub, navigation, teleprompter, ...): 0x7b699c Latin, 0x7b69b0 symbols / Greek / Cyrillic
    FG29 (Even AI, menu, notifications):           0x7b69ec Latin, 0x7b6a00 symbols / Greek / Cyrillic
LVGL's advance of a glyph before another of the same font: (adv_w + kern + 8) >> 4 in 1/16 px; all advances
and kerning values of these fonts are whole pixels.
"""
import shutil
import struct
import subprocess
import sys

BASE = 0x438000
CHAINS = (('BG27', (0x7b699c, 0x7b69b0)), ('FG29', (0x7b69ec, 0x7b6a00)))
# the code points covered: printable ASCII and Latin-1
CODES = list(range(0x20, 0x7f)) + list(range(0xa0, 0x100))


class Font:
    def __init__(self, img, dsc):
        self.img = img
        self.glyph_dsc = self.u32(dsc + 4)
        cmaps = self.u32(dsc + 8)
        kern = self.u32(dsc + 12)
        self.kern_scale = self.u16(dsc + 16)
        bits = self.u16(dsc + 18)
        assert (bits >> 13) & 1, 'class kerning expected'
        self.values, self.left, self.right = (self.u32(kern + 4 * i) for i in range(3))
        self.right_cnt = img[kern + 13 - BASE]
        self.gid = {}
        for i in range(bits & 0x1ff):
            start, length, gid, ulist, glist, llen, typ = struct.unpack_from('<IHHIIHB', img,
                                                                             cmaps + i * 20 - BASE)
            if typ in (1, 3):  # sparse: a list of code point offsets
                rel = struct.unpack_from('<%dH' % llen, img, ulist - BASE)
            else:
                rel = range(length)
            if typ == 0:       # format 0 full: glyph id offsets, bytes
                ofs = img[glist - BASE:glist - BASE + len(rel)]
            elif typ == 1:     # sparse full: glyph id offsets, words
                ofs = struct.unpack_from('<%dH' % len(rel), img, glist - BASE)
            else:              # tiny: consecutive
                ofs = range(len(rel))
            for r, o in zip(rel, ofs):
                if typ == 0 and o == 0 and r != 0:
                    continue
                self.gid.setdefault(start + r, gid + o)

    def u32(self, a):
        return struct.unpack_from('<I', self.img, a - BASE)[0]

    def u16(self, a):
        return struct.unpack_from('<H', self.img, a - BASE)[0]

    def adv(self, code):
        a = self.u32(self.glyph_dsc + self.gid[code] * 16 + 4)
        assert a % 16 == 0
        return a // 16

    def kern(self, a, b):
        if a not in self.gid or b not in self.gid:
            return 0
        left = self.img[self.left + self.gid[a] - BASE]
        right = self.img[self.right + self.gid[b] - BASE]
        if left == 0 or right == 0:
            return 0
        v = struct.unpack_from('b', self.img, self.values + (left - 1) * self.right_cnt + right - 1 - BASE)[0]
        v = (v * self.kern_scale) >> 4
        assert v % 16 == 0
        return v // 16


class Chain:
    """a text style: the first font that has the code point gives advance and kerning"""

    def __init__(self, img, dscs):
        self.fonts = [Font(img, d) for d in dscs]

    def font(self, code):
        for f in self.fonts:
            if code in f.gid:
                return f
        return None

    def adv(self, code):
        f = self.font(code)
        return f.adv(code) if f else 0

    def kern(self, a, b):
        f = self.font(a)
        return f.kern(a, b) if f else 0


def merge(vectors):
    """class numbers of the items of {item: vector}: equal vectors share a class; the all-zero one is 0"""
    ids, cls = {}, {}
    zero = tuple([0] * len(next(iter(vectors.values()))))
    ids[zero] = 0
    for item in sorted(vectors):
        cls[item] = ids.setdefault(vectors[item], len(ids))
    order = sorted(ids, key=ids.get)
    return cls, order


def table(name, typ, vals, per_line=24):
    out = ['static const %s %s[%d] = {' % (typ, name, len(vals))]
    for i in range(0, len(vals), per_line):
        out.append('\t' + ' '.join('%d,' % v for v in vals[i:i + per_line]))
    out.append('};')
    return '\n'.join(out)


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    img = open(args[0], 'rb').read()
    chains = [(name, Chain(img, dscs)) for name, dscs in CHAINS]
    # the kerning of a pair, which must not depend on the style to share one table
    pairs = {}
    for a in CODES:
        for b in CODES:
            ks = set(c.kern(a, b) for _, c in chains)
            assert len(ks) == 1, 'kerning of U+%04X U+%04X differs between the styles' % (a, b)
            pairs[a, b] = ks.pop()
    lcls, rows = merge({a: tuple(pairs[a, b] for b in CODES) for a in CODES})
    rcls, cols = merge({b: tuple(pairs[a, b] for a in CODES) for b in CODES})
    # the matrix without the zero classes: rows[1..] x cols[1..], each value + KERN_BIAS in 3 bits
    nrow, ncol = len(rows) - 1, len(cols) - 1
    rep_l = {lcls[a]: a for a in CODES}
    rep_r = {rcls[b]: b for b in CODES}
    cells = [pairs[rep_l[r], rep_r[c]] for r in range(1, nrow + 1) for c in range(1, ncol + 1)]
    lo, hi = min(cells), max(cells)
    assert hi - lo < 8
    bits = 0
    for i, v in enumerate(cells):
        bits |= (v - lo) << (3 * i)
    packed = list(bits.to_bytes((3 * len(cells) + 7) // 8 + 1, 'little'))
    if '--stats' in sys.argv:
        print('codes %d, left classes %d, right classes %d, cells %d, values %d..%d, packed %d B' %
              (len(CODES), nrow, ncol, len(cells), lo, hi, len(packed)), file=sys.stderr)
        for name, c in chains:
            print(name, 'not in the chain:', ''.join(chr(x) for x in CODES if c.font(x) is None), file=sys.stderr)
    out = []
    out.append('''/*
 * Hub: the advances and the kerning of the Even G2's two text fonts (CONFIG_HUB_G2_METRICS).
 *
 * GENERATED by tools/hub/gen_g2_metrics.py from the main image of G2 firmware 2.3.0.24: do not
 * edit. Numbers only (advance widths in pixels, kerning classes and values): the glyphs drawn
 * are the G1's own. With the switch off the hub lays text out with the G1 font's own widths
 * and this file is not built.
 *
 * Covered: printable ASCII and Latin-1 (U+0020..U+007E, U+00A0..U+00FF) of the styles BG27
 * (the fonts at 0x7b699c, 0x7b69b0 of the image) and FG29 (0x7b69ec, 0x7b6a00), and the
 * advances of the CJK font both styles fall back to. That font is not in the firmware image
 * but in the G2's font partition (Source Han Sans SC Light 20 px, as the Faceclaw project
 * ships it): its ideographs, kana, CJK punctuation and fullwidth forms advance by 20 px, its
 * Hangul syllables by 18 (18.375), without kerning. An advance of
 * 0 means that these fonts have no glyph for the code point: an ASCII one is then missing on
 * a G2 (width 0, nothing drawn); one from U+00A0 on may come from the G2's CJK font, which is
 * not in the image (not covered). The kerning is LVGL's class kerning
 * (lv_font_get_glyph_width(), 0x4ea49c; get_glyph_dsc 0x4c6938): the pixels added to the
 * advance of a glyph by the glyph that follows it; it is the same for both styles. Code
 * points with equal kerning share a class here; class 0 never kerns.
 */
#include <stdint.h>
#include "ui/hub/hub_internal.h"
''')
    out.append('#define KERN_COLS %d' % ncol)
    out.append('#define KERN_BIAS %d /* a cell holds the kerning + KERN_BIAS in 3 bits */\n' % -lo)
    for name, c in chains:
        out.append('/* advances of U+0020..U+007E, U+00A0..U+00FF, %s */' % name)
        out.append(table('adv_%s' % name.lower(), 'uint8_t', [c.adv(x) for x in CODES]) + '\n')
    out.append('/* kerning class of a code point as the first / the second glyph of a pair */')
    out.append(table('kern_left', 'uint8_t', [lcls[x] for x in CODES]))
    out.append(table('kern_right', 'uint8_t', [rcls[x] for x in CODES]) + '\n')
    out.append('/* (left class - 1) * KERN_COLS + right class - 1: 3 bits each, low bits first */')
    out.append(table('kern_cells', 'uint8_t', packed) + '\n')
    out.append('''/* index of a code point in the tables, -1: not covered */
static int slot(uint16_t code)
{
	if (code >= 0x20 && code < 0x7f) {
		return code - 0x20;
	}
	if (code >= 0xa0 && code < 0x100) {
		return code - 0xa0 + 0x5f;
	}
	return -1;
}

int hub_g2_advance(uint8_t font, uint16_t code, uint16_t next)
{
	int a = slot(code), b = slot(next);
	int w, l, r;
	unsigned int bit;

	if (a < 0) {
		if ((code >= 0x3000 && code < 0x3100) || (code >= 0x4e00 && code < 0xa000) ||
		    (code >= 0xff01 && code < 0xff5f)) {
			return 20;
		}
		return code >= 0xac00 && code < 0xd7a4 ? 18 : -1;
	}
	w = (font == HUB_FONT_FG29 ? adv_fg29 : adv_bg27)[a];
	l = kern_left[a];
	r = b < 0 ? 0 : kern_right[b];
	if (w == 0) {
		return a < 0x5f ? 0 : -1;
	}
	if (l == 0 || r == 0) {
		return w;
	}
	bit = ((l - 1) * KERN_COLS + r - 1) * 3;
	return w + (((kern_cells[bit >> 3] | kern_cells[(bit >> 3) + 1] << 8) >> (bit & 7)) & 7) -
	       KERN_BIAS;
}''')
    text = '\n'.join(out) + '\n'
    if len(args) > 1:
        open(args[1], 'w').write(text)
        # the tree is kept in clang-format's layout (.clang-format)
        if shutil.which('clang-format'):
            subprocess.run(['clang-format', '-i', args[1]], check=True)
    else:
        sys.stdout.write(text)


if __name__ == '__main__':
    main()
