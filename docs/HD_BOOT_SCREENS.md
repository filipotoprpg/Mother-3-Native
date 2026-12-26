# MOTHER 3 boot screens in HD

Sources: `src/mother3_hd_boot.{h,cpp}` (which screen, which fade), engine
overlay `gbarecomp/src/runtime/hd_screens.{h,cpp}` + `host_window.cpp`
(`gbarecomp/ENHANCEMENTS.md` section 4), wiring in `src/main.cpp`
(`RunOptions::hd_screens`). The three languages have the same screens (same map hashes);
Japanese has no translation credits.

The player supplies the pictures. The program contains no picture: it loads PNG
files from `<exe dir>\assets\hd\boot\` named by `manifest.ini` in that folder,
and draws them at the window's resolution over the recognised native screens.
The native screens keep their own timing, input and transitions; the overlay
only reads guest state (native frames, IO and engine mode are identical with
and without it over the whole boot, see "Validation").

## Folder and manifest

```
<pasta do jogo>\assets\hd\boot\manifest.ini
<pasta do jogo>\assets\hd\boot\01_health_warning.png
...
```

`manifest.ini` (INI; `;` or `#` starts a comment). One section per screen;
`file` is relative to the folder; `region = x, y, w, h` (image pixels) shows
only that rectangle of the image and is required for `title_logo`:

| Section | Default file (used without a section) | Native screen |
|---|---|---|
| `health_warning` | `01_health_warning.png` | Aviso de saÃºde e seguranÃ§a |
| `translation_credits` | `02_translation_credits.png` | CrÃ©ditos da traduÃ§Ã£o |
| `health_warning_en`, `health_warning_ja` | `01_health_warning_en.png`, `01_health_warning_ja.png` | The same screen in English and in Japanese |
| `translation_credits_en` | `02_translation_credits_en.png` | The credits of the English translation |
| `gameboy_player` | `03_gameboy_player.png` | Logo GAME BOY PLAYER |
| `nintendo` | `04_nintendo.png` | Nintendo |
| `shigesato_itoi` | `05_shigesato_itoi.png` | SHIGESATO ITOI |
| `brownie_brown` | `06_brownie_brown.png` | Brownie Brown |
| `hal_laboratory` | `07_hal_laboratory.png` | HAL Laboratory |
| `title_logo` | `08_title.png` + `region` | Logo MOTHER 3 da tela de tÃ­tulo |

Example (the region is the logo in a 1920x1080 title mockup laid out at 5x the
16:9 zoom-0.74 picture): `docs/hd_boot_manifest.example.ini`.

Full screens (all but the title) are letterboxed into the presented picture; at
other aspects than 16:9 the bars take the image's top-left colour. The title
logo region is fitted (uniform scale, centred) into the native logo rectangle
(x 9..227, y 23..78 of the 240x160 picture) over a black fill; the menu and the
copyright lines stay native pixel art. A missing or unreadable file leaves that
screen native. VÃ­deo > **Telas de abertura em HD** turns the whole overlay off
(`[Enhancements] hd_boot_screens = 0`; default 1; greyed out without images).

## Boot sequence (power-on to the title menu)

Frame numbers are emulated frames from power-on (PPU frame count) with A
pressed at 735 and 1135 (both screens wait for a button) and nothing else.
`gEngineMode` is the byte at 0x02004848.

| # | Screen | Frames | Detection | Native fades |
|---|---|---|---|---|
| 0 | BIOS logo "GAME BOY / Nintendo" (recompiled BIOS) | 0â€“~270 | before the game (`gEngineMode` 0), DISPCNT mode 2 (0x1002, then 0x9802) | BLDALPHA in from white (8â€“23); wordmark sweep; BLDCNT 0x3FBF, BLDY 0â†’16 to white (218â€“249); white to ~268 |
| 1 | Health and safety warning | 270â€“767 | `gEngineMode` 13 (sub_0805A2DC), BG0CNT 0x0008, map hash 0x7A6DAE21 | forced blank (white) to 314; palette from white 315â€“345; prompt (OBJ) appears ~434; waits for a button; palette to white 737â€“767 |
| 2 | Translation credits | 768â€“1168 | `gEngineMode` 14 (sub_0805ACF4, the original GB Player check, repurposed by the patch), BG0CNT 0x0088, map hash 0xEEB85844 | forced blank; BLDCNT 0x0081, BLDY 16â†’0 (803â€“834); waits for a button; BLDY 0â†’16 (1137â€“1168) |
| 3 | GAME BOY PLAYER logo | 1169â€“1250 | `gEngineMode` 14, BG0CNT 0x0088, map hash 0xD9CB0D8D | palette from white 1169â€“1200, ~22 frames, palette to white 1222â€“1250 (no input) |
| 4 | Nintendo | 1251â€“1405 | `gEngineMode` 10 (sub_08056740), DISPCNT BG0 on, BG0CNT 0x1C40, map 0x0600E000 hash 0x4D3451D0 | palette from white ~32 frames, ~63 frames, palette to white ~30, white ~30 |
| 5 | SHIGESATO ITOI | 1406â€“1620 | as 4, map hash 0x97C04325 | same 215-frame cycle |
| 6 | Brownie Brown | 1621â€“1835 | as 4, map hash 0x04A0BDE5 | same |
| 7 | HAL Laboratory | 1836â€“2051 | as 4, map hash 0x739055B0 | same |
| 8 | Title | 2052â€“ | `gEngineMode` 10, BG3CNT 0x1FCB, map 0x0600F800 hash 0x847B422D (DISPCNT not used: the intro enables BG3 per scanline) | white field; letterbox bars open 2082â€“2106 (top 8 / bottom 24 rows); logo palette from white 2140â€“2255; copyright (OBJ) ~2256â€“2315; menu ~2316; choice â†’ palette to black (~30 frames), file select (`gEngineMode` 9) |

Map hashes are FNV-1a over the 20 visible map rows (0x500 bytes) of the
screen's BG at scroll 0. A ROM with other pictures is simply not recognised.

**Fade amount** (white or black, laid over the HD image frame by frame):
forced blank = white; BLDCNT brightness up/down on the screen's BG = BLDY/16;
palette fades = least-squares `t` of `PAL = T + (c âˆ’ T)Â·t` over BG entries
1..255, with `T` the target palette the game keeps in EWRAM: 0x02018CDC
(health), 0x02018CD8 = gSomeBlend+0x2CB0 (GB Player, sub_0805AF34), 0x02018D24
(logos and title). Entry 0 is left out (the title keeps its backdrop black for
the letterbox bars). A fit residual above 2 (5-bit units) means the buffer is
not this screen's palette and the frame stays native; less than half a 5-bit
step from 0 or 1 snaps to it.

**Mockups vs native screens:** every mockup has a native screen. 03 is the
GAME BOY PLAYER logo that MOTHER 3 shows after the translation credits (the
original Game Boy Player check), not the BIOS "GAME BOY" logo. The BIOS logo
(screen 0) has no mockup and stays native; in a wide view its margins and
extra rows show the backdrop (white) with the native colour effects, on every
frame from power-on (see "BIOS logo in 16:9").

## BIOS logo in 16:9

Before, screen 0 was pillarboxed: the side columns of its OBJ-only frames
(8-115) kept the white backdrop but the extra rows were black from frame 8,
the sides turned black at 116 (DISPCNT 0x9802, BG3 on) and the whole output
white again at 269 (forced blank: uniform fill), i.e. black borders that
switched on and off. The field widescreen glue (`bios_intro` in
`src/mother3_view_glue.cpp`, docs/WIDESCREEN_MOTHER3.md "BIOS boot logo")
recognises the screen by DISPCNT (forced blank or mode 2) with EWRAM still all
zero (the cartridge has not run yet) and composes its margins and extra rows
like the native backdrop. The logo itself is unchanged; the letters that fly
in from below are cut at the native picture's edge as on the GBA screen.
Measured from power-on (headless, (dev notes),
`tools\biosgeo.py`, `tools\bootcmp.py`, `tools\winbios.py`, `show\BIOS_logo_*`):
at 384x216, 427x240, 569x160, 320x240 and 288x216 every margin pixel equals
the native backdrop's composed colour on all of the first 300 frames (before:
black extra rows from frame 8 and black sides from 116 to 268, up to 44,544
black pixels per frame), the native 240x160 picture and the guest state are
identical to ecc4397 over the whole boot (2700 frames), and the windowed
960x540 presentation (16:9 zoom 0.74 with the HD pictures, HD off, zoom 1.0)
has white borders on every captured frame.

## Title intro in 16:9

The native intro is a white field between black letterbox bars. For the title
the overlay continues each native row's edge pixels across the side margins
(`extend_edges`), so the field and the bars span the wide output instead of a
white 240x160 box between black pillars. The colours come from the presented
native frame, so the fade to black follows it.

## Validation ((dev notes): `tools\*.py`, `out\`, `show\`)

- Headless TCP 384x216 (`sched.py`, `GBARECOMP_HD_TRACE=1`, `validate.py`):
  the policy's fade reproduces each native frame from the screen's steady frame
  (`steady + (c âˆ’ steady)Â·fade`) with mean/worst error (8-bit units):
  health 5.3/7.5 (the prompt that appears at ~434, not a fade error), credits
  0.26/2.7, GB Player 0.15/0.37, Nintendo 0.21/1.3, Itoi 0.01/0.04, Brownie
  Brown 0.03/0.15, HAL 0.10/0.50, title (logo rect) 0.55/4.3.
- Native frames, IO and `gEngineMode` identical frame by frame (2700 frames,
  three A presses) between the build before this change and this build.
- Windowed 960x540 (16:9, zoom 0.74, `fullscreen = 0`, input replay, window
  captures via `GBARECOMP_CAPTURE_FRAMES`): every screen steady and at a
  mid-fade frame of each transition, toggle off (original look), one image
  missing (`04_nintendo.png`: Nintendo native, the others HD), and 3:2.

## Known limits

- The health warning's prompt is part of the player's image, so it shows from
  the start of the screen; natively it appears ~90 frames after the text.
- The BIOS logo has no HD screen (no mockup).
- At other aspects than 16:9 a full screen is letterboxed in its top-left
  colour; at 3:2 the title logo region still sits on the native logo.
- Not exercised: a soft reset (A+B+Start+Select) or Jogo > Reiniciar jogo
  through the boot sequence (same detection path), renderer device resets
  (uploaded textures are not recreated). A state load re-answers for the
  restored state before its first re-present (checked once, see Validation).
