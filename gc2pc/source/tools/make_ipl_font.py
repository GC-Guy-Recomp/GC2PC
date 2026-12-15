"""Builds a replacement for the GameCube boot ROM's Windows-1252 ("ANSI") font: the data the SDK's OSLoadFont /
OSInitFont read with __OSReadROM from ROM offset 0x1FCF00 (Yay0-compressed, at most 0x3000 bytes).  The real font is
part of the console's boot ROM and is not available, so games that draw text with OSGetFontTexture / OSGetFontTexel
got zero-width glyphs (Naruto: Clash of Ninja 2 spaced letters oddly, then hung in a text loop that never advanced).

Glyphs are rendered from DejaVu Sans (Bitstream Vera / DejaVu licence: free to embed and redistribute, see
runtime/hle/ipl_font.c).  usage: make_ipl_font.py <font.ttf> <out.c>"""
import sys, struct
from PIL import Image, ImageDraw, ImageFont

CELL = 24; COLS = 21; ROWS = 11; FIRST = 0x20; LAST = 0xFF; N = LAST - FIRST + 1   # 224 glyphs
SHEET_W = SHEET_H = 512                       # one I4 sheet: 512*512/2 = 131072 bytes once expanded (OS_FONT_SIZE_ANSI)
HDR = 0x30; WIDTHS = HDR; IMAGE = 0x120        # header | width table (224) | 2-bit sheet (65536 bytes)
ASCENT, DESCENT = 18, 6
# T99z77 gc2pc_fontwidth: the header's font width is the cell width (24), as JUTRomFont-style code expects: it sizes each
# letter as (width / cell width) x the letter's own width and measures strings with the letters' own widths, so with 12
# every letter came out half as wide as measured (Zelda: Collector's Edition NES games: the memory card messages were narrow
# and ended at the middle of the screen instead of being centred).  The font with 12 is kept too: GC2PC_NO_FONTWIDTH=1
# (runtime/hle/os.c) hands that one out.
WIDTH = CELL; OLD_WIDTH = 12


def render(ttf):
    f = ImageFont.truetype(ttf, 19)
    sheet = Image.new('L', (SHEET_W, SHEET_H), 0); widths = []
    for i in range(N):
        ch = bytes([FIRST + i]).decode('cp1252', errors='replace')
        if ch == '�': ch = ' '
        r, c = divmod(i, COLS)
        cell = Image.new('L', (CELL, CELL), 0); d = ImageDraw.Draw(cell)
        d.text((1, ASCENT), ch, font=f, fill=255, anchor='ls')
        adv = int(round(f.getlength(ch))) + 1
        widths.append(max(1, min(CELL, adv)))
        sheet.paste(cell, (c * CELL, r * CELL))
    return sheet, widths


def pack2(sheet):
    """2 bits per texel in the SDK's tile order (8x8 tiles, 16 bytes each: 2 bytes per row, 4 texels per byte)"""
    px = sheet.load(); out = bytearray(SHEET_W * SHEET_H // 4)
    for y in range(SHEET_H):
        for x in range(SHEET_W):
            v = min(3, (px[x, y] + 42) // 85)
            o = (SHEET_W // 8 * 32 // 2) * (y // 8) + (x // 8) * 16 + (y % 8) * 2 + (x % 8) // 4
            out[o] |= v << (6 - (x % 4) * 2)
    return bytes(out)


def yay0(src):
    """greedy Yay0 compressor (window 4 KB, matches 3..273 bytes) for the SDK's Decode()"""
    masks = []; links = bytearray(); chunks = bytearray(); bits = []; i = 0; n = len(src)
    head = {}
    def find(i):
        best_l = 0; best_d = 0
        if i + 3 > n: return 0, 0
        for j in reversed(head.get(src[i:i + 3], [])[-64:]):
            d = i - j
            if d > 0x1000: break
            l = 3
            while l < 0x111 and i + l < n and src[j + l] == src[i + l]: l += 1
            if l > best_l: best_l, best_d = l, d
            if l == 0x111: break
        return best_l, best_d
    def add(k):
        if k + 3 <= n: head.setdefault(src[k:k + 3], []).append(k)
    while i < n:
        l, d = find(i)
        if l >= 3:
            bits.append(0)
            if l >= 0x12: links += struct.pack('>H', (d - 1)); chunks.append(l - 0x12)
            else: links += struct.pack('>H', ((l - 2) << 12) | (d - 1))
            for k in range(i, i + l): add(k)
            i += l
        else:
            bits.append(1); chunks.append(src[i]); add(i); i += 1
    while len(bits) % 32: bits.append(0)
    mw = bytearray()
    for k in range(0, len(bits), 32):
        w = 0
        for b in bits[k:k + 32]: w = (w << 1) | b
        mw += struct.pack('>I', w)
    lo = 16 + len(mw); co = lo + len(links)
    return b'Yay0' + struct.pack('>III', n, lo, co) + bytes(mw) + bytes(links) + bytes(chunks)


def unyay0(s):   # the SDK's Decode, to check the output
    os_, r7, r25 = struct.unpack('>III', s[4:16]); d = bytearray(); p = 16; flag = 0; code = 0
    while len(d) < os_:
        if flag == 0: code = struct.unpack('>I', s[p:p + 4])[0]; p += 4; flag = 32
        if code & 0x80000000: d.append(s[r25]); r25 += 1
        else:
            j = s[r7] << 8 | s[r7 + 1]; r7 += 2; k = len(d) - (j & 0xfff); cnt = j >> 12
            if cnt == 0: cnt = s[r25] + 0x12; r25 += 1
            else: cnt += 2
            for _ in range(cnt): d.append(d[k - 1]); k += 1
        code = (code << 1) & 0xffffffff; flag -= 1
    return bytes(d)


def build(sheet, widths, img2, width):
    hdr = struct.pack('>10H I 6H I I 4B', 0, FIRST, LAST, FIRST, ASCENT, DESCENT, width, 2, CELL, CELL,
                      SHEET_W * SHEET_H // 2, 0, COLS, ROWS, SHEET_W, SHEET_H, WIDTHS, IMAGE, SHEET_W * SHEET_H // 2,
                      0x00, 0x55, 0xAA, 0xFF)
    data = hdr.ljust(WIDTHS, b'\0') + bytes(widths)
    data = data.ljust(IMAGE, b'\0') + img2
    z = yay0(data)
    assert unyay0(z) == data, 'Yay0 round trip failed'
    assert len(z) <= 0x3000, f'compressed font is {len(z)} bytes, the ROM area holds 0x3000'
    return data, z


def array(name, z):
    rows = ',\n'.join(', '.join(f'0x{b:02x}' for b in z[k:k + 24]) for k in range(0, len(z), 24))
    return f'const unsigned int {name}_size = {len(z)};\nconst unsigned char {name}[{len(z)}] = {{\n{rows}\n}};\n'


def main(ttf, out):
    sheet, widths = render(ttf)
    img2 = pack2(sheet)
    data, z = build(sheet, widths, img2, WIDTH)
    _, zo = build(sheet, widths, img2, OLD_WIDTH)
    open(out, 'w').write(LICENSE + array('g_ipl_font_ansi', z) +
                         f'/* gc2pc_fontwidth: the same font with the old header width ({OLD_WIDTH}), for GC2PC_NO_FONTWIDTH=1 */\n' +
                         array('g_ipl_font_ansi_w12', zo))
    print(f'{out}: {len(data)} bytes of font data, {len(z)} compressed (+ {len(zo)} with the old width)')


LICENSE = '''/* Generated by tools/make_ipl_font.py - a stand-in for the GameCube boot ROM's ANSI font (Yay0, 0x1FCF00).
 * Glyphs rendered from DejaVu Sans.  DejaVu fonts are (c) Bitstream (Bitstream Vera, public licence that allows
 * embedding and redistribution, including in modified form, provided the fonts are not sold on their own and are not
 * named "Bitstream" or "Vera"); DejaVu changes are in the public domain.  https://dejavu-fonts.github.io/License.html */
'''

if __name__ == '__main__': main(*sys.argv[1:3])
