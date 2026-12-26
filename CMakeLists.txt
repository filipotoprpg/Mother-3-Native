cmake_minimum_required(VERSION 3.20)
project(Mother3Recomp C CXX)

# Windows resource compiler — required to embed the per-variant .ico below.
if(WIN32)
    enable_language(RC)
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# ─────────────────────────────────────────────────────────────────────
# Mother3Recomp — static recompilation of MOTHER 3 (GBA) on gbarecomp.
#
# Forked from EmeraldRecomp's per-variant scaffold. Per-variant data lives
# under variants/<name>/ (game.toml + config/ + symbols/ + generated/ + roms/).
# The emerald_* sources below are inherited from that fork; they are
# hash-gated to Emerald and inert for MOTHER 3.
#
#   Target            Game                     ROM       Debug port
#   Mother3Recomp     MOTHER 3 (JPN)           4f0f493e  19893
#   Mother3RecompEN   MOTHER 3 (EN fan patch)  306fb887  19894
# ─────────────────────────────────────────────────────────────────────

set(GBARECOMP_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/gbarecomp"
    CACHE PATH "Path to the gbarecomp platform-core checkout")
set(RECOMP_UI_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/recomp-ui"
    CACHE PATH "Path to the shared recomp-ui checkout")
set(GBARECOMP_RUNTIME_UI_ROOT "${RECOMP_UI_ROOT}"
    CACHE PATH "recomp-ui root used by the live GBA runtime adapter")
set(GBARECOMP_ENABLE_MODS OFF CACHE BOOL
    "Mod catalog and trusted-plugin runtime — off during bring-up" FORCE)

if(NOT EXISTS "${GBARECOMP_ROOT}/CMakeLists.txt")
    message(FATAL_ERROR
        "GBARECOMP_ROOT does not point to a gbarecomp checkout:\n"
        "  ${GBARECOMP_ROOT}\n"
        "Point it at the engine checkout (default ../gbarecomp) or pass\n"
        "-DGBARECOMP_ROOT=<path> at configure time.")
endif()

add_subdirectory("${GBARECOMP_ROOT}" gbarecomp_build EXCLUDE_FROM_ALL)

# The port's version (1.2.3): the executable's properties, Ajuda > Sobre, what
# "Verificar atualizações" compares with the latest release (tag v1.2.3), and
# the installer (tools/installer/build.ps1).
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION")
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" MOTHER3_VERSION LIMIT_COUNT 1)
string(REPLACE "." "," MOTHER3_VERSION_COMMAS "${MOTHER3_VERSION}")

# A configure without CMAKE_BUILD_TYPE (the tools/build.ps1 default) compiles
# the engine at -O0. The expanded-view compositor then costs ~10.5 ms per
# 569x160 frame vs ~2.9 ms at -O1 (mother3_ws_render bench), i.e. widescreen
# 32:9 eats most of the 16.7 ms budget. Give the engine libraries and the
# MOTHER 3 view code the same -O1 the release script ships
# (tools/make_release.ps1: Release, -O1). Generated guest shards already pin
# -O1 per source below, so they are not rebuilt by this. An explicit build
# type (Debug, Release, ...) is left untouched.
#
# Round 24 (the user): -O2 for the engine libraries
# and EVERY game source (the explicit list had missed the files of rounds
# 7-24, which built at -O0: save slots, shop, quick map, scroller, ...).
# Measured on a field dash at 384x216 ((dev notes)): the frame's
# CPU work was ~9.5 ms at -O1, two thirds of it the wide compositor and the
# margin tile lookups. -fno-strict-aliasing keeps the type-punning code as
# -O1 compiled it (the pixel-exact regression films are the proof).
# GBARECOMP_ENGINE_OPT overrides the level (e.g. -O1 to compare).
set(GBARECOMP_ENGINE_OPT "-O2" CACHE STRING "Optimization level of the engine and the game sources (no build type)")
# Round 43 (weakest PCs): profile-guided optimization of the same sources. pgo/
# holds the branch counts of a training run (GCC .gcda, one per source; see
# pgo/README.md). They only steer the code layout and inlining: the results
# stay those of -O2 (RAM, pictures and sound compared with the plain build).
# A function that changed since the training is built without its counts, with
# a warning. GBARECOMP_PGO=off: plain -O2. GBARECOMP_PGO=generate: the
# instrumented build that writes new counts to GBARECOMP_PGO_DIR on exit.
set(GBARECOMP_PGO "use" CACHE STRING "Profile-guided optimization: use, generate or off (GCC, no build type)")
set(GBARECOMP_PGO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/pgo" CACHE PATH "Folder of the profile counts (.gcda)")
set(MOTHER3_PGO_FLAGS "")
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND NOT GBARECOMP_PGO STREQUAL "off")
    # The counts' file names are the object paths below the build folder.
    file(TO_NATIVE_PATH "${CMAKE_BINARY_DIR}" pgo_prefix)
    if(GBARECOMP_PGO STREQUAL "generate")
        set(MOTHER3_PGO_FLAGS "-fprofile-generate=${GBARECOMP_PGO_DIR}"
            "-fprofile-prefix-path=${pgo_prefix}" -fprofile-update=prefer-atomic)
    elseif(IS_DIRECTORY "${GBARECOMP_PGO_DIR}")
        set(MOTHER3_PGO_FLAGS "-fprofile-use=${GBARECOMP_PGO_DIR}"
            "-fprofile-prefix-path=${pgo_prefix}" -fprofile-correction
            -Wno-missing-profile -Wno-error=coverage-mismatch)
    endif()
endif()
if(NOT MSVC AND NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    foreach(engine_lib gbarecomp_armv4t gbarecomp_gba gbarecomp_runtime gbarecomp_debug)
        if(TARGET ${engine_lib})
            target_compile_options(${engine_lib} PRIVATE ${GBARECOMP_ENGINE_OPT} -fno-strict-aliasing ${MOTHER3_PGO_FLAGS})
        endif()
    endforeach()
    if(GBARECOMP_PGO STREQUAL "generate" AND MOTHER3_PGO_FLAGS)
        add_link_options("-fprofile-generate=${GBARECOMP_PGO_DIR}")
    endif()
    file(GLOB MOTHER3_GAME_SOURCES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/mother3_*.cpp")
    set_source_files_properties(${MOTHER3_GAME_SOURCES}
        PROPERTIES COMPILE_OPTIONS "${GBARECOMP_ENGINE_OPT};-fno-strict-aliasing;${MOTHER3_PGO_FLAGS}")
endif()

# test_tools.h (GBARECOMP_TEST_TOOLS: what only the regression tests use) for
# the game's own sources; not in the generated code's flags, so switching it
# recompiles a handful of files.
file(GLOB MOTHER3_TEST_TOOL_USERS CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/game_launcher_boot.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/mother3_*.cpp")
set_property(SOURCE ${MOTHER3_TEST_TOOL_USERS} APPEND PROPERTY
    INCLUDE_DIRECTORIES "${GBARECOMP_TEST_TOOLS_DIR}")

add_executable(verify_rom_hash tools/verify_rom_hash/main.cpp)

enable_testing()

# 99 save slots: host unit tests of the format and the slot store (no ROM).
add_executable(mother3_save_tests
    tests/save_slots_test.cpp
    src/mother3_save_format.cpp
    src/mother3_save_store.cpp)
target_include_directories(mother3_save_tests PRIVATE src "${GBARECOMP_ROOT}/src/debug")
target_link_libraries(mother3_save_tests PRIVATE gbarecomp_debug)
add_test(NAME mother3_save_tests COMMAND mother3_save_tests)

# add_gba_variant(<target> <name> <port> <win_title> <game_name> <sha1>
#                  <crc32>)
function(add_gba_variant TARGET NAME PORT WIN_TITLE GAME_NAME ROM_SHA1 ROM_CRC32)
    set(VARIANT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/variants/${NAME}")
    if(EXISTS "${VARIANT_DIR}/generated/recompiled.cpp")
        message(FATAL_ERROR
            "${NAME}: stale monolithic generated/recompiled.cpp found. "
            "Regenerate with the current gba_recompile before building.")
    endif()
    file(GLOB VARIANT_GENERATED CONFIGURE_DEPENDS
        "${VARIANT_DIR}/generated/*.c"
        "${VARIANT_DIR}/generated/*.cpp")

    # MOTHER 3 field widescreen layers: always built (no mod runtime needed),
    # enabled at runtime only for the hash-gated JP / PT-BR ROMs.
    set(VARIANT_GAME_SOURCES src/main.cpp
        src/mother3_extended_view.cpp
        src/mother3_object_view.cpp
        src/mother3_hud_view.cpp
        # Battle screen + battle entry transition (widescreen / zoom-out).
        src/mother3_battle_view.cpp
        # Battle descriptions on by default ([[mod_function_hook]] seams).
        src/mother3_battle_hooks.cpp
        src/mother3_view_glue.cpp
        # New-game screens: naming screen, text cards, picture rooms (round 6).
        src/mother3_intro_view.cpp
        # PT-BR boot screens in HD (player-supplied images; hd_screens.h).
        src/mother3_hd_boot.cpp
        # 99 save slots + AUTO (round 7): format, host store, guest seams.
        src/mother3_save_format.cpp
        src/mother3_save_store.cpp
        src/mother3_save_slots.cpp
        # PT-BR save / file screen on the presented picture (present_filter.h).
        src/mother3_save_view.cpp
        # PT-BR data fix-ups of the cartridge image (round 31: Aeolia's name tag).
        src/mother3_rom_fixups.cpp
        # One extra room (ROM data + hooks).
        src/mother3_secret_room.cpp
        # Discord Rich Presence (round 14).
        src/mother3_discord.cpp
        # Battle Memory layout + host battle-background renderer (round 15).
        src/mother3_bbg_render.cpp
        src/mother3_battle_memory_view.cpp
        src/mother3_shop_view.cpp
        src/mother3_credits_view.cpp
        # Round 24 port options (Mapa rápido, diário de batalha frente e costas).
        src/mother3_options.cpp
        src/mother3_memory_sides.cpp
        src/mother3_quick_map.cpp
        src/mother3_scroll_view.cpp
        # Battle Memory list redrawn in one frame ([[mod_function_hook]] seams).
        src/mother3_menu_text_hooks.cpp
        src/mother3_test_anim_hook.cpp
        # "Depuração" menu in the in-game bar (round 18; a test aid).
        src/mother3_debug_menu.cpp
        # Ajuda > Verificar atualizações (GitHub releases).
        src/mother3_update.cpp
        # "Language": Portuguese, English or Japanese, chosen in the menu bar.
        src/mother3_language.cpp
        src/mother3_rom_font.cpp
        src/mother3_save_names.cpp
        # The installed "Mother 3" font in the menu bar, accents from the ROM (round 36).
        src/mother3_ui_font.cpp
        # Separate music / sound-effect volumes (round 18; TrkVolPitSet seam).
        src/mother3_audio_mix.cpp
        # Desafios: Hard Mode at any time, level-1 run (round 34; hooks).
        src/mother3_challenges.cpp
        # A guest sound for a margin-only walk (round 20; nullsub_3 seam).
        src/mother3_scene_sfx.cpp)
    if(GBARECOMP_ENABLE_MODS)
        list(APPEND VARIANT_GAME_SOURCES
            src/emerald_extended_view.cpp
            src/emerald_object_view.cpp
            src/mods/emerald_adaptive_view_plugin.cpp
            src/emerald_ui_view.cpp
            src/mods/emerald_absolute_rtc_plugin.cpp)
    endif()
    
    # Per-variant application icon. Drop an .ico at
    # variants/<name>/launcher/icon.ico and it gets compiled into a Windows
    # resource and linked in, so Explorer shows it on the executable.
    # Resource id 1: Windows uses the lowest-numbered icon as the app icon.
    # The .rc is compiled in its own OBJECT library so windres does not inherit
    # the game target's compile definitions (e.g. GBARECOMP_BUILTIN_NAME=
    # "MOTHER 3 (EN)") and include paths. windres hands those to its gcc
    # preprocessor through a shell command line, and values/paths with spaces
    # or parentheses make it fail with "preprocessing failed".
    # The same resource carries the application manifest (type 24, id 1; UTF-8
    # as the process code page, src/win32/app.manifest). A language id keeps it
    # over MinGW's neutral default manifest when ld merges the two.
    set(VARIANT_ICON "${VARIANT_DIR}/launcher/icon.ico")
    set(VARIANT_ICON_OBJS "")
    if(WIN32)
        set(VARIANT_RC "${CMAKE_CURRENT_BINARY_DIR}/${NAME}_icon.rc")
        set(VARIANT_RC_TEXT "LANGUAGE 0x09, 0x01\n1 24 \"${CMAKE_CURRENT_SOURCE_DIR}/src/win32/app.manifest\"\n")
        # The name Windows shows (Task Manager, volume mixer, file properties).
        string(APPEND VARIANT_RC_TEXT "1 VERSIONINFO FILEVERSION ${MOTHER3_VERSION_COMMAS},0 PRODUCTVERSION ${MOTHER3_VERSION_COMMAS},0 FILEOS 0x40004 FILETYPE 1\n"
            "BEGIN\nBLOCK \"StringFileInfo\"\nBEGIN\nBLOCK \"040904B0\"\nBEGIN\n"
            "VALUE \"FileDescription\", \"${WIN_TITLE}\\0\"\nVALUE \"ProductName\", \"${WIN_TITLE}\\0\"\n"
            "VALUE \"FileVersion\", \"${MOTHER3_VERSION}\\0\"\nVALUE \"ProductVersion\", \"${MOTHER3_VERSION}\\0\"\nEND\nEND\n"
            "BLOCK \"VarFileInfo\"\nBEGIN\nVALUE \"Translation\", 0x409, 1200\nEND\nEND\n")
        if(EXISTS "${VARIANT_ICON}")
            string(PREPEND VARIANT_RC_TEXT "1 ICON \"${VARIANT_ICON}\"\n")
            message(STATUS "${NAME}: embedding icon ${VARIANT_ICON}")
        endif()
        file(CONFIGURE OUTPUT "${VARIANT_RC}" CONTENT "${VARIANT_RC_TEXT}" @ONLY)
        set_source_files_properties("${VARIANT_RC}" PROPERTIES OBJECT_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/src/win32/app.manifest")
        add_library(${TARGET}_icon OBJECT "${VARIANT_RC}")
        set(VARIANT_ICON_OBJS $<TARGET_OBJECTS:${TARGET}_icon>)
    endif()

    add_executable(${TARGET}
        ${VARIANT_GAME_SOURCES}
        ${VARIANT_ICON_OBJS}
        ${VARIANT_GENERATED})

    # Keep generated guest translation units at a bounded optimization and
    # debug-info cost. gba_recompile emits stable recompiled_NNN.cpp shards.
    set(VARIANT_RECOMPILED_SOURCES ${VARIANT_GENERATED})
    # (also the prefixed shards of overlay-slot variants, <prefix>recompiled_NNN.cpp)
    list(FILTER VARIANT_RECOMPILED_SOURCES INCLUDE REGEX
        "recompiled_[0-9]+\\.cpp$")
    if(VARIANT_RECOMPILED_SOURCES)
        set(MOTHER3_SHARD_OPTIONS -O1 -g0 -fno-strict-aliasing)
        if(MINGW)
            # The shards only touch data of this executable: address it directly
            # instead of loading each variable's address first (.refptr).
            list(APPEND MOTHER3_SHARD_OPTIONS -mcmodel=small)
        endif()
        set_source_files_properties(${VARIANT_RECOMPILED_SOURCES} PROPERTIES
            COMPILE_OPTIONS "${MOTHER3_SHARD_OPTIONS}"
            # inline fast paths for the guest code (gbarecomp runtime_arm_fast.h)
            COMPILE_DEFINITIONS "GBARECOMP_FAST_GENERATED=1")
    endif()

    # Overlay-slot variants (variants/<v>/slots/*.toml, generated by build.ps1
    # -Regen into generated/ under their own prefix): registered with the
    # engine by src/mother3_overlay_slots.cpp, built only for a variant that
    # has them.
    if(EXISTS "${VARIANT_DIR}/slots")
        target_sources(${TARGET} PRIVATE src/mother3_overlay_slots.cpp)
        target_compile_definitions(${TARGET} PRIVATE MOTHER3_OVERLAY_SLOTS=1)
    endif()

    target_include_directories(${TARGET} PRIVATE
        "${GBARECOMP_ROOT}/src/armv4t"
        "${GBARECOMP_ROOT}/src/gba"
        "${GBARECOMP_ROOT}/src/runtime"
        "${GBARECOMP_ROOT}/src/debug"
        src)

    target_link_libraries(${TARGET} PRIVATE
        "-Wl,--start-group"
        gbarecomp_runtime
        gbarecomp_debug
        gbarecomp_gba
        gbarecomp_armv4t
        "-Wl,--end-group")
    if(WIN32)
        target_link_libraries(${TARGET} PRIVATE winhttp bcrypt)   # src/mother3_update.cpp
    endif()
    set_source_files_properties(src/mother3_update.cpp PROPERTIES
        COMPILE_DEFINITIONS "MOTHER3_VERSION=\"${MOTHER3_VERSION}\"")

    # The code of the other languages beside the Portuguese one
    # (tools/share_languages.py, run by build.ps1 -Regen).
    if(EXISTS "${VARIANT_DIR}/generated/ja_recompiled.h")
        target_compile_definitions(${TARGET} PRIVATE MOTHER3_ALL_LANGUAGES=1)
    endif()

    target_compile_definitions(${TARGET} PRIVATE
        GBARECOMP_DEFAULT_DEBUG_PORT=${PORT}
        GBARECOMP_WINDOW_TITLE="${WIN_TITLE}"
        GBARECOMP_DEFAULT_GAME_CONFIG="variants/${NAME}/game.toml"
        GBARECOMP_BUILTIN_NAME="${GAME_NAME}"
        GBARECOMP_BUILTIN_SHA1="${ROM_SHA1}"
        GBARECOMP_BUILTIN_CRC32=${ROM_CRC32}
        GBARECOMP_BUILTIN_REGION="USA")

    if(GBAGAME_RECOMP_UI)
        target_link_libraries(${TARGET} PRIVATE game_launcher_ui)
        # Per-variant box art: variants share one build dir, so each stages
        # its own file and points its exe at it (RunOptions.launcher_boxart).
        set(VARIANT_BOXART "${VARIANT_DIR}/launcher/boxart.tga")
        if(EXISTS "${VARIANT_BOXART}")
            add_custom_command(TARGET ${TARGET} POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E make_directory
                    $<TARGET_FILE_DIR:${TARGET}>/assets/img
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${VARIANT_BOXART}"
                    $<TARGET_FILE_DIR:${TARGET}>/assets/img/boxart_${NAME}.tga
                VERBATIM)
            target_compile_definitions(${TARGET} PRIVATE
                GBARECOMP_BOXART="assets/img/boxart_${NAME}.tga")
        endif()
    endif()

    # 256 MB stack reserve — see FireRedRecomp/CMakeLists.txt rationale
    # (Win64 SEH unwind table scales with ~90k recompiled functions).
    if(MSVC)
        target_link_options(${TARGET} PRIVATE /STACK:268435456)
    elseif(MINGW OR WIN32)
        target_link_options(${TARGET} PRIVATE -Wl,--stack,268435456)
    endif()

    # No symbol table in the executable the player gets.
    if(NOT MSVC AND NOT GBARECOMP_TEST_TOOLS)
        target_link_options(${TARGET} PRIVATE -s)
    endif()

    # A windowed (GUI subsystem) executable: no console window opens with the
    # game (round 19, the user).
    # The log still reaches a parent that redirects stderr (the test harness);
    # -DGBARECOMP_CONSOLE=ON builds the console executable again.
    if(WIN32 AND NOT GBARECOMP_CONSOLE)
        if(MSVC)
            target_link_options(${TARGET} PRIVATE /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup)
        else()
            target_link_options(${TARGET} PRIVATE -mwindows)
        endif()
    endif()
endfunction()
option(GBARECOMP_CONSOLE "Build the game executables for the console subsystem" OFF)

# ─────────────────────────────────────────────────────────────────────
# recomp-ui (Dear ImGui core and the settings half of its launcher seam; the
# launcher window is not used, round 45), consumed as a git submodule
# (junctioned locally to the shared checkout). Isolated in its own
# static lib so recomp-ui's sources + RECOMP_LAUNCHER define never
# touch the giant generated/*.c TU flags — only main.cpp (gated on
# GBAGAME_RECOMP_UI) and game_launcher_boot.cpp know it exists.
# ─────────────────────────────────────────────────────────────────────
option(GBAGAME_RECOMP_UI "Build the recomp-ui pre-boot launcher" ON)
if(GBAGAME_RECOMP_UI)
    include(${RECOMP_UI_ROOT}/recomp_ui.cmake)
    add_library(game_launcher_ui STATIC src/game_launcher_boot.cpp)
    target_include_directories(game_launcher_ui PRIVATE
        "${GBARECOMP_ROOT}/src/runtime"   # launcher_seam.h + runtime.h
        "${GBARECOMP_ROOT}/src/gba"
        src
    )
    if(GBARECOMP_ENABLE_MODS)
        target_compile_definitions(game_launcher_ui PRIVATE
            GBARECOMP_ENABLE_MODS=1)
    endif()
    recomp_target_launcher_ui(game_launcher_ui CONSOLE gba)
    # Only what the menu bar uses: ImGui, its SDL2 backend and the runtime half.
    # The launcher window (with its own rewind / save state options) and the
    # helpers of its other consoles are not compiled: nothing calls them, yet
    # the linker took them all in for one template function they happen to hold.
    get_target_property(GAME_UI_SOURCES game_launcher_ui SOURCES)
    list(FILTER GAME_UI_SOURCES INCLUDE REGEX
        "game_launcher_boot\\.cpp$|/recomp_runtime_ui\\.c$|/runtime_ui_imgui\\.cpp$|/third_party/imgui/imgui[a-z_]*\\.cpp$|/imgui_impl_sdl2\\.cpp$")
    set_property(TARGET game_launcher_ui PROPERTY SOURCES ${GAME_UI_SOURCES})
    find_package(SDL2 REQUIRED)
    target_link_libraries(game_launcher_ui PUBLIC SDL2::SDL2)
    if(WIN32)
        target_link_libraries(game_launcher_ui PUBLIC opengl32)
    endif()
    set_property(SOURCE src/main.cpp APPEND PROPERTY COMPILE_DEFINITIONS GBAGAME_RECOMP_UI)
endif()

# Offline renderer for the MOTHER 3 widescreen / zoom-out layers: renders a
# TCP RAM/VRAM capture at any W x H through the real compositor. Not part of
# the default build: `cmake --build build --target mother3_ws_render`.
add_executable(mother3_ws_render EXCLUDE_FROM_ALL
    tools/mother3_ws_render.cpp
    src/mother3_extended_view.cpp
    src/mother3_object_view.cpp
    src/mother3_hud_view.cpp
    src/mother3_battle_view.cpp
    src/mother3_battle_memory_view.cpp
    src/mother3_shop_view.cpp
    src/mother3_credits_view.cpp
    src/mother3_options.cpp
    src/mother3_scroll_view.cpp
    src/mother3_bbg_render.cpp
    src/mother3_intro_view.cpp)
target_include_directories(mother3_ws_render PRIVATE
    "${GBARECOMP_ROOT}/src/armv4t"
    "${GBARECOMP_ROOT}/src/gba"
    src)
target_link_libraries(mother3_ws_render PRIVATE gbarecomp_gba gbarecomp_armv4t)

# MOTHER 3 — Japan, sha1 4f0f493e…
add_gba_variant(Mother3Recomp mother3 19893 "Mother3Recomp"
    "MOTHER 3 (JPN)" "4f0f493e12c2a8c61b2d809af03f7abf87a85776" 0x42AC9CB9)

add_gba_variant(Mother3RecompEN mother3en 19894 "Mother3Recomp (EN)"
    "MOTHER 3 (EN)" "306FB8874533B0FD0796208FAA8BED2DB4AE77FB" 0x8A3BC5A8)

# MOTHER 3 — PT-BR fan translation (EarthBound Brasil v1.0), sha1 330c62de…
# (round 46) The name in the window and in the file's properties is "MOTHER 3";
# the installer (tools/installer) puts this executable in the player's folder
# as "MOTHER 3.exe".
add_gba_variant(Mother3RecompPTBR mother3ptbr 19895 "MOTHER 3"
    "MOTHER 3" "330C62DEAF9D285CE316E13A65FEB784CEC9030F" 0x00508B53)
