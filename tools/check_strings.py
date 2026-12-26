r"""check_strings.py: the port's texts and their translations (src/mother3_strings.inc).
Lists: texts sent to tr() that the table does not have, entries no source uses, placeholders that differ
between the languages, and characters the Japanese cartridge cannot draw (with --rom JAPANESE_ROM)."""
import glob, os, re, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOKEN = re.compile(r'//[^\n]*|/\*.*?\*/|\'(?:\\.|[^\'\\\n])\'|"(?:\\.|[^"\\\n])*"|#include[^\n]*', re.S)


def value(s):
    out, i, b = bytearray(), 0, s.encode("utf-8")
    while i < len(b):
        if b[i] != 92: out.append(b[i]); i += 1; continue
        c = chr(b[i + 1])
        if c == "x":
            m = re.match(rb"[0-9A-Fa-f]{1,2}", b[i + 2:]); out.append(int(m[0], 16)); i += 2 + len(m[0])
        else: out.append({"n": 10, "t": 9, "r": 13, "0": 0}.get(c, ord(c))); i += 2
    return bytes(out).decode("utf-8", "replace")


def literals(text):
    """Adjacent string literals as one: [(start, end, value)]."""
    groups = []
    for m in TOKEN.finditer(text):
        if m[0][0] != '"': continue
        v = value(m[0][1:-1])
        if groups and not text[groups[-1][1]:m.start()].strip(): groups[-1] = (groups[-1][0], m.end(), groups[-1][2] + v)
        else: groups.append((m.start(), m.end(), v))
    return groups


def read(path): return open(path, encoding="utf-8").read().replace("\r\n", "\n")


def main():
    table = [v for _, _, v in literals(read(os.path.join(ROOT, "src", "mother3_strings.inc")))]
    assert len(table) % 3 == 0, "an entry of mother3_strings.inc is not {pt, en, ja}"
    rows = [table[i:i + 3] for i in range(0, len(table), 3)]
    keys, bad = {r[0] for r in rows}, 0
    def tell(what, text):
        nonlocal bad
        bad += 1; print(f"{what}: {text!r}")
    if len(keys) != len(rows):
        for k in sorted(k for k in keys if sum(r[0] == k for r in rows) > 1): tell("twice in the table", k)
    used, everything = set(), set()
    files = glob.glob(os.path.join(ROOT, "src", "*.cpp")) + glob.glob(os.path.join(ROOT, "gbarecomp", "src", "runtime", "*.cpp"))
    for path in files:
        text = read(path)
        for a, _, v in literals(text):
            everything.add(v)
            call = re.search(r"\btr(_fill)?\(\s*$", text[max(0, a - 40):a])
            if call: used.add(v)
    for v in sorted(used - keys): tell("no translation", v)
    # (some are put together from a verb: "Não foi possível " + verb + ...)
    for v in sorted(keys - everything):
        if not re.match(r"Depuração$|Não foi possível (gravar|apagar|copiar para) o save", v): tell("not used", v)
    mark = lambda s: sorted(re.findall(r"\{\d\}|%[-+0-9.]*[a-z%]|#{2,3}\w+", s))
    for r in rows:
        if any(mark(t) != mark(r[0]) for t in r[1:]): tell("placeholders differ", r)
    if "--rom" in sys.argv:
        rom = open(sys.argv[sys.argv.index("--rom") + 1], "rb").read()
        font = {rom[0xCE39F8 + 22 * i:0xCE39F8 + 22 * i + 2].decode("cp932", "replace") for i in range(6680)}
        for c in sorted({c for r in rows for c in r[2] if ord(c) > 0xFF} - font - set("\u2014\u2022")): tell("not in the Japanese font", c)
    print(f"{len(rows)} texts, {bad} to look at")
    return bad != 0


if __name__ == "__main__": sys.exit(main())
