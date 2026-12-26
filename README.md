# Mother 3 Native

**MOTHER 3 running natively on Windows, in English, Portuguese or Japanese, and in true widescreen.**

This is not an emulator: the game's code was converted into a PC program. The original 240×160 picture stays the same, while the world, the battles and the menus were extended to the edges of your screen.

![The game on the Game Boy Advance and in Mother 3 Native, side by side](docs/media/comparison.gif)

## Languages

The **Language** menu switches the whole game and the port's menu: text, signs and opening screens. Your saves work in all three languages.

![The game and the menu in English, Portuguese and Japanese](docs/media/languages.gif)

## Zoom

The same moment at the menu's three levels. The game shows more of the scenery without stretching anything.

![The three zoom levels: Original, Recommended and Far](docs/media/zoom.png)

## Cutscenes

Every cutscene in the game was adjusted by hand so it does not break in widescreen at the Recommended zoom.

In the original, characters stop as soon as they leave the 240×160 screen. With a wider picture, they would stand still in plain sight, like the boar and the moose in this scene from the beginning of chapter 1. In the port, they run all the way to the edge.

![The same scene with only a wider picture and in Mother 3 Native](docs/media/cutscene.gif)

## Camera

The right stick looks around. Let go, and the camera returns to the character.

![The camera following the right stick](docs/media/camera.gif)

## Screens rebuilt for widescreen

| Battles and PSI | Battle Memory |
|:---:|:---:|
| ![Lucas using PK Love in a widescreen battle](docs/media/battle.gif) | ![Battle Memory in widescreen](docs/media/battle-memory.gif) |
| **Shop** | **Quick map** |
| ![The shop in widescreen](docs/media/shop.png) | ![The quick map over the game](docs/media/quick-map.png) |

## The port's menu

| Enhancements | Debug |
|:---:|:---:|
| ![The Enhancements menu](docs/media/enhancements.png) | ![The Debug menu](docs/media/debug.png) |

The Debug menu starts hidden. The code that unlocks it is in **Help > About**.

## Discord

Your profile shows the chapter, the place or battle you are in and how long you have been playing (Rich Presence). You can turn it off in **Enhancements**.

![How the game appears on a Discord profile, exploring and in battle](docs/media/discord.png)

## What changes from the original

| | Game Boy Advance | Mother 3 Native |
|---|---|---|
| **Picture** | 240×160 | 3:2, 16:9, 21:9, 32:9 or fitted to the window, with three zoom levels |
| **Language** | One per cartridge | English, Portuguese and Japanese in the menu, sharing the same saves |
| **Opening** | Original resolution | HD screens |
| **Saves** | 2 slots | 99 slots, one of them with autosave |
| **Map** | A separate screen | Also shows over the game while you hold R |
| **Music** | Starts over when you enter the next area | Carries on from the same point, with separate music and sound effect volumes |
| **Battle Memory** | Only the sides of an enemy you have already seen | Option to unlock both front and back |
| **Challenges** | Hard mode behind a secret name | Hard mode and Level 1 run right in the menu |
| **Controls** | Fixed | Configurable keyboard and controller |

## Install

1. Download the installer from [Releases](../../releases).
2. Point it to the **Japanese ROM** of MOTHER 3 and the **GBA BIOS**.
3. Click **Install**. The translations are applied automatically, and the game comes with all three languages.

To update later, use **Help > Check for updates** in the game's menu. Your saves and settings stay the same.

The ROM and the BIOS are **not included** and are not provided here: use your own copies. The installer checks both before it starts.

| File | SHA-1 |
|---|---|
| Japanese ROM | `4f0f493e12c2a8c61b2d809af03f7abf87a85776` |
| GBA BIOS | `300c20df6731a33952ded8c436f7f186d25d3492` |

Made for 64-bit Windows (tested on Windows 10).

## Build

The steps are in [docs/COMPILAR.md](docs/COMPILAR.md) (in Portuguese).

## Credits

This project only exists because of the work of these people. The full list is in [CREDITOS.md](CREDITOS.md) (in Portuguese).

- **MOTHER 3**: Shigesato Itoi, Nintendo, Brownie Brown and HAL Laboratory.
- **English translation**: [Tomato, JeffMan, Chewy and team](http://mother3.fobby.net), who also helped with the Portuguese version. The v1.3 used here is by lorenzoone.
- **Portuguese translation**: the [EarthBound Brasil](http://www.earthboundbrasil.com) team, with Alex Foffano and Jared Morgan.
- **gbarecomp and EmeraldRecomp**, the technology that makes the port possible: [Matthew Stanley (mstan)](https://github.com/mstan) and contributors.
- **Mother3Recomp**, the project this one started from: [agray0425](https://github.com/agray0425/Mother3Recomp).
- **MOTHER 3 decompilation**: [Kurausukun](https://github.com/Kurausukun/mother3) and contributors.

## License and legal notice

The code is under the [PolyForm Noncommercial 1.0.0](LICENSE) license: noncommercial use only. Third-party components keep their own licenses.

This is a free fan project, not affiliated with Nintendo, HAL Laboratory, Brownie Brown or Shigesato Itoi. MOTHER 3 and its images belong to their respective owners. This repository contains no ROM and no BIOS.
