"""pack.py -- payload.xz for the installer (see installer.cpp for the format).

usage: pack.py GAME_EXE GAME_FOLDER PATCH.ups OUT.xz

Only the files listed here go in, by name: a save, a log, a ROM, a BIOS or a
path of this computer cannot slip in with a folder copy. GAME_FOLDER is a
working folder of the game (its images and game.toml are taken from there).
"""
import hashlib, os, re, struct, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
MINGW = r"C:\msys64\mingw64\bin"
GAME, SETTINGS, PATCH = 0, 1, 2


def files(exe, folder, ups):
    j = lambda *p: os.path.join(folder, *p)
    out = [(GAME, "MOTHER 3.exe", exe)]
    for d in ("SDL2.dll", "libgcc_s_seh-1.dll", "libstdc++-6.dll", "libwinpthread-1.dll"):
        out.append((GAME, d, j(d)))
    out.append((GAME, "assets/fonts/LatoLatin-Regular.ttf", j("assets", "fonts", "LatoLatin-Regular.ttf")))
    boot = ["manifest.ini", "01_health_warning.png", "02_translation_credits.png", "03_gameboy_player.png",
            "04_nintendo.png", "05_shigesato_itoi.png", "06_brownie_brown.png", "07_hal_laboratory.png", "08_title.png"]
    for f in boot:
        out.append((GAME, "assets/hd/boot/" + f, j("assets", "hd", "boot", f)))
    out.append((GAME, "variants/mother3ptbr/game.toml", j("variants", "mother3ptbr", "game.toml")))
    c = "mother3ptbr_ptbr.toml"
    out.append((GAME, "variants/mother3ptbr/config/" + c, j("variants", "mother3ptbr", "config", c)))
    out.append((SETTINGS, "config.ini", os.path.join(HERE, "config.ini")))
    out.append((SETTINGS, "keybinds.ini", os.path.join(HERE, "keybinds.ini")))
    out.append((PATCH, "mother3.ups", ups))
    return out


def main():
    exe, folder, ups, dest = sys.argv[1:5]
    items = [(k, n, open(p, "rb").read()) for k, n, p in files(exe, folder, ups)]
    if b"--load-state" in items[0][2]:
        sys.exit("this executable has the test tools: build it with -DGBARECOMP_TEST_TOOLS=OFF")
    for k, n, d in items:
        if re.search(rb"(?i)[a-z]:[\\/]users[\\/]", d):
            sys.exit("a personal path is inside " + n)
    head = b"M3P1" + struct.pack("<I", len(items))
    for k, n, d in items:
        p = n.encode("utf-8")
        head += struct.pack("<BH", k, len(p)) + p + struct.pack("<Q", len(d)) + hashlib.sha1(d).digest()
    raw = head + b"".join(d for _, _, d in items)
    # (--x86: the filter for machine code; 64 MiB dictionary: what unpacking needs in memory)
    r = subprocess.run([os.path.join(MINGW, "xz.exe"), "-c", "--check=sha256", "--x86", "--lzma2=preset=9e,dict=64MiB"],
                       input=raw, stdout=subprocess.PIPE)
    if r.returncode:
        sys.exit("xz failed")
    open(dest, "wb").write(r.stdout)
    print("%d files, %.1f MB -> %.1f MB" % (len(items), len(raw) / 1e6, len(r.stdout) / 1e6))


if __name__ == "__main__":
    main()
