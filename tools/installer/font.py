"""font.py -- font.bin, the letters of the installer's window: the port's menu letters.

usage: font.py PTBR.gba JAPANESE.gba OUT.bin

The same glyphs src/mother3_ui_font.cpp gives the menu: the cartridges' own
(cut from the ROMs given, so they are never in the repository), the code table
of src/mother3_rom_font.cpp and the symbols of the first, read from their
source. Of the Japanese ones, those the texts of installer.cpp use.
One record of 40 bytes per character, in order (installer.cpp, struct Glyph).
"""
import hashlib, os, re, struct, sys

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, "..", "..", "src")
SHA1 = "330c62deaf9d285ce316e13a65feb784cec9030f"
SHA1_JP = "4f0f493e12c2a8c61b2d809af03f7abf87a85776"
JP, JP_SIZE, JP_COUNT = 0xCE39F8, 22, 6680   # (mother3_rom_font.cpp)
FONT, WIDTHS, BASE = 0xCE39F0, 0xD1CE78, 12   # BASE: first row below the baseline


def main():
    rom, jp, out = open(sys.argv[1], "rb").read(), open(sys.argv[2], "rb").read(), sys.argv[3]
    if hashlib.sha1(rom).hexdigest() != SHA1 or hashlib.sha1(jp).hexdigest() != SHA1_JP:
        sys.exit("font.py: not the PT-BR ROM and the Japanese one")
    source = lambda *p: open(os.path.join(*p), encoding="utf-8").read()
    src = source(SRC, "mother3_ui_font.cpp")
    codes = {int(a, 16): int(b, 16) for a, b in re.findall(r"\{(0x[0-9A-F]{2}), (0x[0-9A-F]{2})\}", source(SRC, "mother3_rom_font.cpp"))}
    own = re.findall(r"\{'(\\?.)', (\d+), (\d+), (\d+), (\d+), \{([^}]*)\}\}", src)
    if len(codes) != 48 or len(own) != 16:
        sys.exit("font.py: the tables of the port's fonts changed (%d, %d)" % (len(codes), len(own)))
    row = lambda code, r: struct.unpack_from(">H", rom, FONT + 32 * code + 2 * r)[0]
    ink = lambda v: [x for x in range(16) if v & 0x8000 >> x]
    G = {0x20: (0, 0, 0, 0, 2, []), 0x2014: (0, 8, 6, 8, 9, [0] * 5 + [0x7F00]), 0x2022: (0, 3, 6, 8, 4, [0] * 4 + [0x6000] * 2)}
    for ch, w, top, adv, h, rows in own:
        G[ord(ch[-1])] = (0, int(w), int(h), int(top), int(adv), [int(v, 16) for v in rows.split(",")])
    for cp in list(range(0x21, 0x7F)) + sorted(codes):
        if cp in G:
            continue
        code = codes.get(cp, cp - 0x20)
        rows = [row(code, r) for r in range(16)]
        used = [r for r in range(16) if rows[r]]
        if not used:
            continue
        first, last, adv = used[0], used[-1], rom[WIDTHS + code]
        left, right = min(min(ink(rows[r])) for r in used), max(max(ink(rows[r])) for r in used)
        if cp in codes:   # the whole cell, as the menu has it
            left = 0
        tight = chr(cp) in "0123456789:;@"
        w = right - left + 1
        G[cp] = (0 if tight else left, w, last - first + 1, BASE - first, w + 1 if tight else max(adv, right + 2),
                 [rows[r] << left & 0xFFFF for r in range(first, last + 1)])
    number = {jp[JP + JP_SIZE * i:JP + JP_SIZE * i + 2]: i for i in range(JP_COUNT)}
    for ch in sorted(set(re.findall("[\u3000-\u9fff\uff00-\uffef]", source(HERE, "installer.cpp")))):
        at = JP + JP_SIZE * number[ch.encode("cp932")]
        rows = [struct.unpack_from(">H", jp, at + 2 + 2 * r)[0] for r in range(10)]   # rows 3..12 of the letter's 16
        used = [r for r in range(10) if rows[r]]
        left, right = min(min(ink(rows[r])) for r in used), max(max(ink(rows[r])) for r in used)
        G[ord(ch)] = (left, right - left + 1, used[-1] - used[0] + 1, BASE - 3 - used[0], 11, [rows[r] << left & 0xFFFF for r in range(used[0], used[-1] + 1)])
    with open(out, "wb") as f:
        for cp in sorted(G):
            left, w, h, top, adv, rows = G[cp]
            f.write(struct.pack("<HbBBbBB16H", cp, left, w, h, top, adv, 0, *(rows + [0] * (16 - len(rows)))))
    print("%d letters" % len(G))


if __name__ == "__main__":
    main()
