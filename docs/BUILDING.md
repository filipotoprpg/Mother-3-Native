# Building Mother 3 Native

You only need this if you want to work on the code. To play, use the installer.

## 1. Tools

Install [Git](https://git-scm.com) and [MSYS2](https://www.msys2.org) in its default folder (`C:\msys64`). In the MSYS2 terminal:

```
pacman -S mingw-w64-x86_64-gcc mingw-w64-x86_64-cmake mingw-w64-x86_64-ninja mingw-w64-x86_64-SDL2 mingw-w64-x86_64-python
```

## 2. Code

In PowerShell:

```powershell
git clone https://github.com/filipotoprpg/Mother-3-Native.git
cd Mother-3-Native
git submodule update --init recomp-ui gbarecomp/external/arm-recomp-core
```

The submodules in `third_party` are for reference only and are not part of the build.

## 3. Your files

| File | Where to put it | SHA-1 |
|---|---|---|
| Japanese ROM with the Portuguese patch already applied | `variants\mother3ptbr\roms\mother3_ptbr.gba` | `330c62deaf9d285ce316e13a65feb784cec9030f` |
| Japanese ROM with the English v1.3 patch already applied | `variants\mother3en\roms\mother3_en.gba` | `306fb8874533b0fd0796208faa8bed2db4ae77fb` |
| Japanese ROM | `variants\mother3\roms\mother3_jpn.gba` | `4f0f493e12c2a8c61b2d809af03f7abf87a85776` |
| GBA BIOS | `gbarecomp\bios\gba_bios.bin` | `300c20df6731a33952ded8c436f7f186d25d3492` |

Git ignores all of them.

## 4. Build

```powershell
.\tools\build.ps1 -Target Mother3RecompPTBR -Regen
```

`-Regen` converts the code of the ROMs and the BIOS into C++. All three versions go into the same program. Use it the first time and whenever you change a `game.toml`. Otherwise, this is enough:

```powershell
.\tools\build.ps1 -Target Mother3RecompPTBR
```

The game is written to `build\Mother3RecompPTBR.exe`.

## Where things are

| Folder | Contents |
|---|---|
| `src` | The port: widescreen, screens, enhancements and menus |
| `gbarecomp` | The recompiler and the engine that runs the game |
| `variants` | Settings for each version of the game |
| `tools/installer` | The installer |
| `docs` | Technical notes |
