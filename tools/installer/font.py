"""font.py -- font.bin, the letters of the installer's window: the port's menu letters.

usage: font.py ROM.gba OUT.bin

The same glyphs src/mother3_ui_font.cpp gives the menu: the cartridge's own
(cut from the ROM of the working folder, so they are never in the repository)
and the symbols and code table of that file, read from its source.
One record of 40 bytes per character, in order (installer.cpp, struct Glyph).
"""
import hashlib, os, re, struct, sys

SRC = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "src", "mother3_ui_font.cpp")
SHA1 = "330c62deaf9d285ce316e13a65feb784cec9030f"
FONT, WIDTHS, BASE = 0xCE39F0, 0xD1CE78, 12   # BASE: first row below the baseline


def main():
    rom, out = open(sys.argv[1], "rb").read(), sys.argv[2]
    if hashlib.sha1(rom).hexdigest() != SHA1:
        sys.exit("font.py: not the PT-BR ROM")
    src = open(SRC, encoding="utf-8").read()
    codes = {int(a, 16): int(b, 16) for a, b in re.findall(r"\{(0x[0-9A-F]{2}), (0x[0-9A-F]{2})\}", src)}
    own = re.findall(r"\{'(\\?.)', (\d+), (\d+), (\d+), (\d+), \{([^}]*)\}\}", src)
    if len(codes) != 48 or len(own) != 16:
        sys.exit("font.py: the tables of mother3_ui_font.cpp changed (%d, %d)" % (len(codes), len(own)))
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
    with open(out, "wb") as f:
        for cp in sorted(G):
            left, w, h, top, adv, rows = G[cp]
            f.write(struct.pack("<HbBBbBB16H", cp, left, w, h, top, adv, 0, *(rows + [0] * (16 - len(rows)))))
    print("%d letters" % len(G))


if __name__ == "__main__":
    main()
