# Profile counts (round 43)

One GCC `.gcda` per engine / game source, named after its object below the build folder. CMake passes them with
`-fprofile-use` (see `GBARECOMP_PGO` in `CMakeLists.txt`); they steer inlining and code layout only. Measured on the
weak-PC settings (384x216, hidden window, idle PC, both run orders): about 10 % less game time per frame than plain
`-O2` (battle 2.47 -> 2.26 ms, field 2.10 -> 1.86, heavy room 2.65 -> 2.40), with the same RAM, sound and pictures (every
room, scene, battle and spell compared). Link-time optimization was measured too and brought nothing more.

- A function changed since the training is compiled without its counts (`coverage-mismatch` warning). That is safe; run
  the training again when the hot files (`gba_ppu.cpp`, `mother3_object_view.cpp`, `mother3_extended_view.cpp`,
  `runtime.cpp`, `bios_recompiled.cpp`) have changed a lot.
- The counts belong to the compiler version that wrote them (GCC 16.2.0, MSYS2 mingw64). With another major version
  GCC ignores them with a warning: retrain or use `-DGBARECOMP_PGO=off`.

## Training again

1. Configure a second build folder with `-DGBARECOMP_PGO=generate -DGBARECOMP_PGO_DIR=<empty folder>` and build.
2. Play many kinds of scenes with that exe and close it normally (the counts are written on exit and add up):
   87 saved states (field, dialogue, shops, battles, credits; 420 frames each with random buttons) and a power-on
   boot through the headless TCP server, then three 1500-frame runs of the real window (battle, field, a heavy room).
3. Copy the `.gcda` files here. Their names must be flat (`gbarecomp_build#CMakeFiles#...#gba_ppu.cpp.gcda`).
4. The build does not know that these files changed: delete the engine's and the game's objects first
   (`build/gbarecomp_build/CMakeFiles/**/*.obj`, `build/CMakeFiles/Mother3RecompPTBR.dir/src/**/*.obj`), then build.

Trained again in round 44 (same scenes), after its changes to the picture, window and file code.
