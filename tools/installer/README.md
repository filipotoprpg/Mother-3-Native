# Installer ("Instalar MOTHER 3.exe")

One file, Win32 + GDI+, static, no administrator rights, nothing registered.
The player gives the Japanese ROM and the GBA BIOS (both checked by SHA-1); the
PT-BR patch is inside and is applied during the installation. The already
patched ROM is accepted too. No ROM, BIOS, save or log is ever inside it.

    .\tools\installer\build.ps1 -Game <working game folder> -Patch <mother3.ups> -Out <file.exe> [-Exe <players' build>]

- `pack.py` holds the list of what goes in. It refuses a test build
  (`GBARECOMP_TEST_TOOLS=ON`) and files with personal paths.
- The window has the look of the port's menu (`runtime_menu_bar.cpp`). `font.py` cuts
  its letters from the ROM of the `-Game` folder, so they are never in the repository.
- `config.ini`, `keybinds.ini`: the settings of a new installation.
- Files are prepared in `.instalando`, checked, then moved into place.
  Installing over an existing copy updates the game and keeps the saves,
  `config.ini` and `keybinds.ini`.
- The game looks for its ROM and BIOS inside its own folder first
  (`AssetSpec::beside_exe`), so the folder can be moved or copied.
- The version comes from the file `VERSION`, for the game and the installer. A release
  is the tag `v` + that number with this file attached as `Instalar-MOTHER-3.exe`.
- `--update --exe F --wait PID`: started by the game (Ajuda > Verificar atualizações,
  `src/mother3_update.cpp`). Waits for it to close, updates that folder with the ROM
  and BIOS already there, and opens it again.
- Tests: `--quiet --rom F --bios F --dir D --no-shortcut` (exit code 0 = ok),
  `--shortcut-dir D`, `--dpi N`.