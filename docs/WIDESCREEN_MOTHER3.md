# MOTHER 3 field widescreen (host-side margins)

Sources: `src/mother3_extended_view.{h,cpp}` (FieldView, ROM gate),
`src/mother3_object_view.{h,cpp}` (ObjectView), `src/mother3_battle_view.{h,cpp}`
(battle screen, battle entry and the death screen), `src/mother3_intro_view.{h,cpp}`
(naming screen, text cards, picture rooms), `src/mother3_view_glue.cpp`
(RunOptions hooks), wiring in `src/main.cpp`, offline renderer
`tools/mother3_ws_render.cpp` (`cmake --build build --target mother3_ws_render`).

## Principle

The guest is never changed. No hooks, no writes to guest RAM/VRAM/OAM, and the
guest cull test `sub_08035600` is left alone (its culled bit feeds collision and
AI). All extra pixels come from reading guest RAM, VRAM, palette RAM, OAM, IO
and ROM at the frame-start hook. They are published through the engine's
`g_ws_tilemap_provider` and `g_ws_obj_margin_provider`. The native 240x160
rectangle is never written by these providers (the object layer's few pixels
inside it, a continuity copy on BG0-covered rows, only feed the world under
the HUD pixels that the HUD layout erases; see "Margin actor continuity"). Hardware OBJ is clipped to it
(`g_ws_obj_native_clip=1`), and the object layer redraws whatever belongs in
the margins.

One deliberate exception, a gameplay option rather than presentation: with a
view taller than 160 the battle lists show their descriptions by default
(`src/mother3_battle_hooks.cpp`, six reviewed `[[mod_function_hook]]` seams;
`MOTHER3_WS_BATTLE_DESC=0` turns them off; see "Battle descriptions"). At
240x160 they never answer and the guest runs unchanged.

The feature is hash-gated to JP `4f0f493e…` and PT-BR `330c62de…`, whose
overworld code and RAM layout are byte-identical. Other ROMs keep 240x160.

## When margins are shown (fail closed)

Every frame starts from pillarbox. The margins open only if all of the
following hold:

- `gEngineMode` (0x02004848) is 0..7. `main_loop` (decomp `src/main.cpp:137-188`)
  runs the overworld engine `sub_080003D8` for 2..7 and also inside cases 0
  (new game) and 1 (Continue). The byte only changes when the overworld returns,
  so the field runs with 2 after a session start, **6 after the full menu**
  (`sub_08000600`), and 0/1/7 after the title screen. 8 is battle and 9..14 are
  menus, title and so on. The pre-field setup of modes 0/1 is rejected by the
  checks below. An earlier version accepted only 2, which turned widescreen off
  for good after the first full menu.
- `gGame.mode` (0x02005C00) is 0 (walking), 1 (script/dialogue) or 0xE (dropdown menu).
- No room load is pending (`gSomeBlend+0x121B8` bit 1).
- DISPCNT is in mode 0 and not in forced blank.
- The camera layer (`gGame+0xE` bits 6-7, BG3 in every room measured) is a
  256x256, 4bpp layer backed by a room map, with layer state `+0x35` bit 0
  set, and passes the camera lock. An active BG mosaic (MOSAIC != 0 with the
  BGCNT enable bit) is NOT a failure any more: the gbarecomp PPU draws no
  mosaic, so the native picture is the plain layer and the room map continues
  it exactly (`mosaic_drawn`, `mother3_extended_view.cpp`; it must become the
  old check if the PPU ever draws mosaic). Every chapter-1 field BGCNT has the
  enable bit, and the game pulses MOSAIC 0x11/0x22/0x33 for 16 frames every
  ~130 frames of walking in the rainy forest (slot4, room 88, any direction):
  each pulse failed `bgcnt` and the margins went black for ~20 frames
  (pulse + re-open hysteresis; user report round 5).
- Every other enabled BG1–3 is continued one of three ways (see "Layer
  classes" under FieldView): from its room map (it passes the lock, alone or
  through a sibling with the camera layer's exact camera), through the
  hardware ring (an overlay whose whole 256x256 map is resident, e.g. the
  rain, or a translucent weather texture of a few metatiles, e.g. the rain
  of room 204), or not at all (a translucent overlay that cannot be
  continued).
  Anything else fails closed.

**Fades of a verified field:** when the two mode gates are the only failure
(`gGame.mode` 0xA, 7 or 6 with `gEngineMode` 0..7: fading out to the pause
menu after a dropdown choice, a room fade-out, a room fade-in) and the any-mode
probe (see "Camera clamp") still verifies the camera against VRAM, the margins
are authored from that probe like a field frame and open at once (no
hysteresis). The margins then fade with the native picture. Before, these
frames were pillarboxed, which next to a clamped picture meant one large black
side (329 columns at the yard's left limit at 569) for about 20 frames.

**Full-screen text over a verified field:** `gGame.mode` 3 is the letter
reader (`draw_message`, decomp `rom.cpp`, returns early for modes 3, 4 and 5:
the message window is replaced by a text scroller). Hinawa's letter (user bugs
S2/S8: room 21 by day, room 1 at night with the rain) is BG0 text scrolling
over the unchanged field, `gEngineMode` 5. With `gEngineMode` 0..7 and the
any-mode probe verifying the camera, the margins are authored from the probe
like a fade and open at once (`field_text`, `mother3_view_glue.cpp`). The
letter text is a HUD layer (`HudKind::Center`) and stays centred in the output;
the margins show the field around it. Before, the whole letter (3600+ frames)
was pillarboxed (`game-mode`). A text screen without the field behind it does
not verify and stays pillarboxed.

All three text modes are included (round 5). Only three functions ever store
3, 4 or 5 to `gGame.mode` (a scan of every decomp asm store of an immediate
to `gGame+0`, `tools\modescan.py` in the round-5 work folder):
`sub_0800494C` (3, the letter scroller), `sub_08004BB8` (4,
`MODE_TITLE_CARD`) and `sub_08004CB8` (5, a paged text: left/right turn the
pages, sound 0x246), and only the script commands `cmd_disp_text_special`
(argument 0/1/2) and `cmd_80` call them. Each runs its own frame loop and
draws BG0 text over whatever the screen shows, which `draw_message` leaves
alone in those modes. The Pigmask notebook ("Caderno do Porco", slot6, room
109) is mode 5: it was pillarboxed for its whole reading (user report round
5).
Now the margins show the (dimmed) room around the text; mode 4 takes the same
path but was not reached live.
Round 6: mode 4 is the title card ("Bem-vindo ao Mundo de MOTHER 3", place
titles) over a room faded to black; such a frame (black world) is placed at the
default split so the text is centred (see "New-game screens").

**Blank field frames (backdrop):** a frame that passes every field gate but
enables none of BG1–3 (`no-layers`) shows nothing of the world natively: its
picture is the backdrop (PAL[0]) plus BG0/OBJ. The lightning of the rain scene
(slot4, room 17) is one such frame: DISPCNT 0x0140 (BG0 only) with PAL[0] =
0x7FFF. Its margins are the backdrop too (no tables, so every BG margin pixel
is see-through and the compositor applies the colour effects as it does to
the native backdrop), and the frame neither closes the margins nor resets the
re-open hysteresis. Before, the margins went black around the white picture
and stayed black for the next 3 verified frames (user bug K7).

**Uniform pictures under the pillarbox:** with `gba::g_ws_uniform_native_fill`
(engine, opt-in), a pillarboxed frame whose native picture (the authentic
composition, before any HUD move) is one colour is presented in that colour
over the whole output. The forest's fade to white before the burning forest
(slot3, room 207 -> 15) stays white for ~70 frames; on the 10 frames of the
room load (`room-load`, then the new room's first unverified/hysteresis
frames) the white picture sat between black bars and jumped to the room's
first (predicted) placement, which read as a black-and-white flicker (K4).

**BIOS boot logo (backdrop margins):** the power-on "GAME BOY / Nintendo"
logo (`docs/HD_BOOT_SCREENS.md` screen 0) is drawn by the recompiled BIOS
before the cartridge has run anything, so EWRAM is still all zero (measured:
0 nonzero bytes on every frame from power-on to 272, 2631 at 275 once the game
has started; game states hold tens of thousands). Its picture is OBJ (the
letters) and BG3 (the logo, only inside the OBJ window: WINOUT 0x3F27 leaves
BG3 and OBJ out elsewhere) in mode 2 over a white backdrop, with BLDALPHA on
the OBJ and BLDY on everything including the backdrop (BLDCNT 0x3F5F,
0x3FBF), forced blank white before and after. Pillarboxed, the side columns of
the OBJ-only frames kept the backdrop (the engine's OBJ-only rule), the extra
rows were black from frame 8, the sides black from 116 (BG3 on) and the
forced-blank frames white (uniform fill): black borders that switched on and
off (user report after ecc4397). With DISPCNT in forced blank or mode 2 and
EWRAM all zero (`bios_intro`, `mother3_view_glue.cpp`), the frame is composed
with `g_ws_pillarbox = 0`: the margins and extra rows get the backdrop with
the colour effects the native backdrop gets on that line (no margin tables;
the OBJ window and WIN0/1 are native-only; hardware OBJ stays clipped to the
native picture), so the whole output is the backdrop's white on every frame
of the screen, fades included. The letters that fly in from below are cut at
the native picture's edge, as on the GBA screen.

Anything else is pillarboxed: menus (`gEngineMode` 9), the black and
not-yet-verified frames of room loads, and unknown modes. Battles and the
field encounter's transition have their own views (see "Battle screen and
battle entry"), and so does the death screen after a lost battle (see "Death
screen").

**Re-open hysteresis:** margins close on the first failing frame, but open
again only after 4 consecutive verified frames. Without it, the scrolling aerial
flyover of the prologue (which verified 2 of every ~16 frames) flickered between
margins and pillarbox. A state load re-opens at once (see below).

**Native rect placement:** FieldView/ObjectView are authored for the placement
the camera clamp chose for the frame. Without a clamp, this is the engine's
`ExtendedViewFrameInfo::extra_left/extra_top` (see "Camera clamp" below). Either
way they handle any split of the extra columns or rows. Checked offline with
`extra_left=100` at 569x160 and `50,20` at 427x240: the outermost columns and
rows are filled, and `center_diff_bytes` is 0.

**Save-state loads and rewinds:** the runtime bumps `g_runtime_state_epoch`, and
the PPU re-opens authored margins for the immediate re-present. That re-present
renders the restored state *before* the next frame-start hook. Both providers
check the epoch of their tables. On a mismatch they rebuild once, from the
restored memory and with the same verification (still fail closed), and drop
the host animation replica. If the rebuild fails, the margins go black. The
engine also clears the stale wide margins of its work framebuffer on a wide load
(`gba_ppu.cpp` deserialize). Without that, the rows the resumed frame does not
revisit (row 0 here) kept the previous room's margin pixels for one frame.

## Camera clamp (the world window stays inside the room)

Without it the native 240x160 picture always sat in the middle of the view, so
near a room edge the wide view showed black beyond the map (at 569x160 Lucas at
the yard's left limit had 116 black columns; zoomed out it got worse). Now the
presented world window stops at the room edge: the camera stays fixed, Lucas
walks off-centre towards the edge, and when he walks back the view recentres
by itself. Host presentation only: guest RAM/logic, the native picture and the
save format are untouched.

**Formula** (per axis, per frame; `src/mother3_extended_view.cpp`
`clamp_native_offset`):

    wide_cam = clamp(native_cam - default_split, room_lo, room_hi - view)
    native placed at (native_cam - wide_cam) inside the view

- `native_cam` is the **verified** world origin of the camera (main) layer as
  displayed this frame (the FieldView lock), not the EWRAM camera, which can
  lead the picture by a frame.
- `default_split` is the engine's centred split (`extra_left`, `extra_top`).
- Room smaller than the view on an axis: the room is centred on that axis. The
  area beyond the map is filled with the room's own edge filler when that map
  edge is uniform (see "Room edges" under FieldView); otherwise it stays
  backdrop/black. Flint's house and upstairs (maps 512 wide) at 569 and at zoom
  0.5 now show their dark grey filler (33,33,33) up to the screen edges; before,
  28/29 columns were black with a seam against the grey.
- Looping axis (layer flag or `gGame+0x11` bit 5/4): not clamped.
- The range is widened to whatever the native picture shows, so the result is
  always within `[0, view - native]` even if the guest shows beyond its bounds.

**Room extent** (`FieldView::measure_room`, main layer = `gGame+0xE` bits 6–7):

- Camera bounds at layer state `+0x10..+0x16` are `{x, y, w, h}`, not
  `{minX, minY, maxX, maxY}`. `sub_0801A5C0` copies them for the main layer.
  The follow-camera step `sub_0800F99C` only scrolls while the camera top-left
  stays in `[x, x+w] x [y, y+h]` (it compares against `x + [+4]` and
  `y + [+6]`). At 240x160 the guest therefore shows `[x, x+w+240) x [y, y+h+160)`.
  Room 21: `0,0,528,864` gives `[0,768) x [0,1024)`, which is the map size.
  Rooms 103/141 (house, upstairs): `0,0,272,352` gives `[0,512) x [0,512)`.
- This range is intersected with the main layer's map (`bg_flags` size) on a
  non-looping axis. Bounds that are inconsistent fall back to the map size.
- Layer `+0xC/+0xE` are **per-frame** offsets, not a room-centring setting:
  `draw_background` adds them to the scroll shadow and then zeroes them. They
  are already part of the verified origin.

**Engine side** (`gbarecomp/src/gba/gba_ppu.{h,cpp}`, "Per-frame native
placement"):

- `g_ws_view_origin_provider(default_left, default_top, extra_x, extra_y, &left, &top)`
  lets a game move the native picture inside the fixed surface.
- The PPU resolves it once per composed frame: at scanline 0 (right after the
  frame-start hook, where the game decides) and at the start of every full
  `render()` (re-present after a state load, pause or view change).
- Only the split changes. The surface size, buffers and textures stay the same.
- `latched_origin_*` and `rendered_origin_*` record the placement of each
  image. The snapshot crops the native picture at the latched origin. A wide
  state load re-asks before its first resumed scanline and moves the restored
  seed if needed.
- TCP `screenshot` now also returns `ox`/`oy`.
- Without a provider every frame uses the default split, so other games are
  unchanged.
- `gba::g_ws_compose_origin` = `{left, top, default_left, default_top, width,
  height}`: written by the PPU right before it composes rows (every full
  `render()` and every scanline of the scanline compositor), read by hooks that
  anchor UI to the output. Use this, not `view_origin_left()`, inside hooks: a
  full `render()` (re-present after a load, pause or resize) composes at its
  own resolved origin, which `view_origin_left()` (the scanline compositor's
  frame) does not report.
- `g_ws_obj_attr_x_provider` may return `kWsObjOutputAnchored` (2): the sprite
  is placed relative to the output and `g_ws_obj_native_clip` clips it to the
  output surface instead of the native 240 columns. `kWsObjPlaced` (1) keeps
  the old behaviour. Covered by `ppu_smoke_tests`
  (`test_view_origin_output_anchored_obj`). MOTHER 3 uses it only to leave out
  the hardware entries of actors the margin actor continuity presents
  elsewhere (placed at x -4096, drawn nowhere); every other entry is declined.
- `g_ws_obj_margin_under_hud` (opt-in, default 0): `g_ws_obj_margin_provider`
  pixels inside the native viewport are still never composed into the native
  picture, but on a HUD capture they compete, like an OBJ of their
  priority/order, for the world under each HUD pixel, i.e. what the HUD layout
  shows where it erases a HUD pixel. Covered by `ppu_hud_compose_tests`
  (`test_margin_under_hud`: the erased footprint shows the pixel, nothing else
  changes, without a HUD layout the flag is inert).
- `g_ws_native_stale_provider(bg, y, &left, &right)` (opt-in, nullptr =
  never asked): native columns at either end of a scanline whose BG pixels are
  sampled through `g_ws_tilemap_provider` like margin pixels; only
  `kWsTilemapReplace` changes a pixel. MOTHER 3: the stale edges of a screen
  shake (see FieldView).
- `g_ws_uniform_native_fill` (opt-in, default 0): a pillarboxed frame whose
  authentic native picture is one colour is presented in that colour over the
  whole output (scanline latch and full `render()`); `serialize()` and the HUD
  capture keep the authentic crop. Logged as `[gbarecomp:ws] uniform native
  picture …` (first 8 frames).

**Coordinate contract.** Native (0,0) is output (origin_left, origin_top).
These hooks are native-relative: `g_ws_tilemap_provider`, `g_ws_bg_xy_provider`
(in and out), the X returned by the OBJ x hooks, `g_ws_obj_margin_provider`,
`g_ws_affine_filter_provider` (row) and the pillarbox (the columns outside the
native picture). **Exception:** `g_ws_bg_x_provider` receives the OUTPUT column
(as it always did; the existing smoke test relies on it) and returns a
native-relative hardware X; convert with `native_x = output_x -
g_ws_compose_origin.left`. MOTHER 3 does not use that hook.

**Everything in the world moves together.** FieldView tiles, ObjectView NPCs and
shadows, the BG0 strip continuation, the pillarbox and the hardware OBJ
(clipped to the native columns) all follow the native picture. The HUD is the
one exception (see "HUD layout" below).
`FieldView` was split into `lock()` (camera verification and room, independent
of placement) and `place()` (margin tables for the chosen placement).
`prepare()` = `lock()` + `place()` still serves the offline renderer.

**Frame-to-frame policy** (`src/mother3_view_glue.cpp`, `choose_placement`).
Measured frame by frame on the door 21 → 103 → 21. The old room fades out
under `gGame.mode` 7. The screen is black for about 8 frames. The new room then
fades in under mode 6 (visible, but not a verified field frame) before the lock
verifies.

- **Verified field, previous frame verified in the same room:** follow the
  clamp exactly (tracking).
- **Any-mode probe:** a second `FieldView` locks with the mode gates skipped,
  using VRAM verification only. The placement keeps tracking a field that is
  still on screen while the game has left field mode: fade-outs under mode 7,
  and choosing a dropdown item, where mode 0xA kept the field fading for about
  20 frames. Without the probe the picture jumped 164 px there. Under
  `gGame.mode` 0xA/7/6 the margins are authored from the probe too (see "Fades
  of a verified field"); under any other mode they stay pillarboxed.
- **Unverified frames in the same room while still in field mode**
  (`gGame.mode` 0/1/0xE): placed from the EWRAM camera (`FieldView::predict`),
  so the picture keeps following the camera; the next verified frame corrects
  at most the camera's one-frame lead (<= 8 px snaps). Before, these frames
  froze the picture and the next verified frame eased the backlog in 8-px
  steps: in the rain the picture slid 72 -> 80 -> 88 -> 72 while Flint stood
  still. A field setup the margins cannot continue (`bg-without-map`,
  `bgcnt`, `no-layers`) in field mode is such a frame too; before, it
  snapped the picture to the centred split and back.
- **Unverified frames after tracking:** hold (up to 120 frames), including the
  frames where `cur_room` already names the next room but its data is still
  loading.
- **A room fading in** (new room, or the field coming back after a menu):
  placed from the unverified EWRAM camera (`FieldView::predict`), so it is laid
  out from its first black frame and the first verified frame does not move it.
  This is never done under mode 7. On the stairs 103 → 141, `cur_room` already
  named 141 for one frame while the layer state still held the old camera.
- **Verified after held or predicted frames:** ease the remainder at
  max(8 px, 1/3) per frame until it converges.
- **Verified right after a different screen** (a cut): snap.
- **Non-field screens** (menus, battle, title): the default (centred) split.
  This snaps, because those are scene cuts. Measured: the switch happens on the
  black frames between the field and the Equipar screen.
- **State load or rewind, geometry change** (menu bar aspect/zoom, window
  resize): snap. The re-present after a load already asks the provider, which
  rebuilds from the restored state.

## HUD layout (field UI and full-screen menus against the output edges)

The HUD is part of the native picture: BG0 (dropdown strip, dialogue window,
SELECT box, Sleep confirm), the UI OBJ (icons highlight, label glyphs, name tag,
arrow, cursors) and, in the pause menus, BG0–BG2 and every OBJ over the BG3
background. With a wide or tall output and the camera clamp moving the native
picture, the HUD is laid out against the **output** edges instead
(`src/mother3_hud_view.cpp`, engine hook `gba::g_ws_hud_provider`). Anchors
depend only on the output size W×H and the engine's default split D, DT (never
on where the native picture sits), so the HUD stays put whatever the clamp does
and at every zoom. Only what the native frame shows is moved; nothing is
invented. Spec: (dev notes).

**Engine (gbarecomp, generic, opt-in).** At scanline 0 the expanded compositor
asks the provider for a `WsHudFrame`: HUD BG layers (`bg_mask`), HUD OAM entries
(`obj_hud`), up to 8 regions (native rect → output offset) and 4 fills
(full-output-width colour bands). While composing native rows it records, per
native pixel, whether the visible candidate came from the HUD, its final RGB and
the best non-HUD candidate under it (the world). HUD layers are never sampled
outside the native picture. When the frame is latched, `compose_hud` (1) erases
HUD pixels of moving regions to the world under them, (2) paints the fills, (3)
draws each region at native + (dx, dy). A pixel belongs to the region that
contains it, except a pixel of an OAM entry the provider placed whole
(`WsHudFrame::obj_region`, r+1; the capture records which OAM entry won each
HUD OBJ pixel from its compositor key), which belongs to that entry's region
wherever it lies; a re-layout of a kept capture uses the capture's own
answer. `WsHudFrame::uncover_bg` (bit n = BGn, default 0; set by BattleView
only): a HUD OBJ pixel that a world pixel of such a BG hides natively (the BG
on top, the OBJ pixel right under it, not an alpha-blend first target) is
captured as well (`is_hud` 2: the OBJ's own colour, the composed pixel as its
world) and drawn only where its region displaces it, so a sprite moved out
from under a world effect is whole; its native place and a region that does
not move keep the native pixel, and fills treat it as world
(`ppu_hud_compose_tests` (l): with the flag off the moved sprite keeps the
hole, as before). Bit 4 (OBJ) does the same for a HUD OBJ or HUD BG pixel
right under a world OBJ pixel (a world effect sprite drawn over a party box,
a raised sprite or a top box's border; `ppu_hud_compose_tests` (m): both
whole when moved with the bit, holes without it or with BG bits only,
byte-identical in place). Bit 5 (`kWsUncoverHudUnderHud`, HUD under HUD):
under every HUD pixel the frontmost HUD OBJ candidate of another OAM entry
and, under a HUD OBJ pixel, the frontmost HUD BG candidate are captured too
(`HudCapture::under_*`, their own colours, neither an alpha first target)
and drawn, after the fills and before the regions (back to front; an
unmoved region redraws the rows they touched), where their own region puts
them (an OBJ by `obj_region`, else by position) when that region is not the
top pixel's: a HUD element the native picture hides under another HUD
element that the layout moves elsewhere is whole at its new place (the
battle's description box over the party HP boxes; `ppu_hud_compose_tests`
(o): a sprite under a HUD box and a box under a HUD sprite whole with the
bit, holes without it, byte-identical with every region in place). Off
(default), nothing is tracked or captured. It fails closed (no moves, counted in
`hud_skipped_frames()`, logged) when a HUD scanline used a window that hides a
HUD layer somewhere on that line (a window that keeps every HUD BG, and OBJ
when a HUD OBJ exists, on everywhere does not count; nor does any window when
the frame carries `kWsHudWindowClip`, see below), an alpha blend
involving a HUD pixel, or a non-mode-0 BG setup. `WsHudFrame::flags`
`kWsHudWindowClip` (round 5, opt-in): the HUD is taken exactly as the native
frame shows it through its windows: a HUD pixel a window hides is not a
candidate, so it is not HUD there; the regions move, and the fills sample,
only the visible part, and the hidden part stays what the window shows
(`ppu_hud_compose_tests` (n): the window of (j) that hides BG0 right of x 120
composes instead of skipping, the box moves only its visible part, the
scanline frame equals the full render). `WsHudFrame::obj_overscan` (round 6,
opt-in, rows 1..16; set by BattleView only): the `obj_hud` entries (not
affine) are also captured on the native-relative rows −n..−1 above the
picture (natively cut by the screen top, never composed; front to back, OAM X
through the game's X providers, native columns only) and drawn, after the
regions, where a region that moves puts them (their OAM entry's
`obj_region`, else the region containing them); they have no native place
to erase, and a region in place leaves them above the screen
(`ppu_hud_compose_tests` (p): a 16x16 sprite at y −6 in a region moved 20
rows down is whole with it, cut without it, nothing above the picture with
the region in place; full render and scanline compositor). The HUD hold
(round 6, opt-in): `g_ws_hud_hold_provider(can_hold)` is asked once per frame
the scanline compositor latches, after composing and before the layout is
applied (can_hold: the frame has a layout and the kept capture of the frame
on screen was laid out for the same placement and output size); a nonzero
answer with can_hold erases every HUD pixel of this frame (the world under
it) and draws the kept capture by its own layout, as a re-present does, and
the kept capture stays the frame on screen (`ppu_hud_compose_tests` (q): a
box redrawn in another colour shows the old colour while held, the native
place world, the new colour on the first frame not held; nothing kept: the
answer is ignored). Provider null or declining:
byte-identical to before (`ppu_hud_compose_tests`). The capture of the latched
frame is kept (`hud_shown_`, native-sized, independent of the output geometry).
A full `render()` (re-present after a state load or a view change) asks with
`full_render=1`; a layout that needs per-line registers (the dialogue's raster
split) cannot come from one set of registers, so the engine asks again with
`full_render=2` and the kept frame's `tag` (MOTHER 3 packs kind, split and h in
it), erases every HUD pixel of its own render and draws the kept capture with
the new geometry's layout: a view change while paused (menu bar open) shows the
dialogue laid out exactly as it was. With nothing kept (right after a state
load) a layout flagged `kWsHudLineIo` lists the frame's mid-frame register
writes (`WsHudFrame::line_io`, up to 4 `{y0, y1, IO offset, value}`); the full
render composes each native row with them applied and lays its own capture out.
MOTHER 3 lists the dialogue split handler's BG0VOFS bands (below). A wide frame
that resumed mid-way after a load (no scanline 0 before its VBlank) is latched
as a full render too (`GbaPpu::resumed_after_load`, bus bridge), so its rows
above the resume line get margins and the HUD layout; its native crop before
the HUD moves is what `serialize()` writes. Fills come
in two modes: HUD (paint a row where the sample is HUD, the slides) and world
(always paint, with the world colour of one native row); extra rows a world fill
paints are not composed at all, and are still painted when the frame fails
closed. Rows below the native picture are composed right after scanline 159
(rows above at scanline 0), so a palette fade written mid-frame no longer leaves
the bottom band one step behind the native rows. `--view-height N` /
`GBARECOMP_VIEW_HEIGHT=N` give the headless runner a zoom-out geometry (clamped
to `max_view_height`).

**Detection** (frame-start hook, from IO/VRAM signatures, first match wins,
fails closed to "none" = the previous look; `gGame.mode` is wrong on the closing
frames and is not used):

| Kind | Signature |
|---|---|
| FullMenu | gEngineMode 9, mode 0, BG2+BG3 on, BG3 rows 0-19 × cols 0-29 one solid entry (E3), BG2 strip rows 0-2 cols 0-20 one solid filler, label box from col 21 |
| Dialogue | gEngineMode ≤ 7, BG0 on, BG0CNT 0x0C08 ignoring the priority bits and the mosaic enable bit 0x40 (every chapter-1 room measured has 0x0C48: Flint's house 101, the yard 1, the village 2 at night, room 193 by day; the prologue's attic 141 too; a mosaic that is actually on only changes how the window looks, and the capture moves it as shown), windows only if BG0 and OBJ are on inside every enabled window and outside them, and either (a) IE bit 2 + DISPSTAT VCount IRQ armed at frame start with the VCount handler 0x080055E5/0x08005731, SB12 row 0 one opaque entry: split = DISPSTAT>>8; or (b) the window's own map (rows 0-1 and 14-15 one opaque entry across cols 0-29, rows 16-19 the text canvas 0xC200+32·(row−16)+col) with no foreign VCount handler armed: split = 80; or (c) the window's initialisation map (rows 0-1 and 14-19 one opaque entry, rows 2-13 transparent) with the dialogue handler installed: split = 80. h = bar rows from BG0VOFS. (b) covers the window's last frames and the page re-initialisations, where the game arms the split later in the frame (IE 0x2000/0x2001, compare 180 at line 0; the native frame splits at line 80 as usual); (c) covers a window's FIRST frame when the frame before ran long (the canvas rows are still the bar entry at frame start; measured house.state f15127, IE 0x2001, DISPSTAT 0xB408) |
| Dropdown | SB12 rows 0-2 cols 11-20 = 0xC134, cols 30-31 = 0, BG0VOFS ≤ 24 (covers the mode 0xA fade into a menu and the mode 6 fade-in after it) |
| BottomBox (SELECT) | transparent filler everywhere except rows 16-19 × cols 11-18, no VCount IRQ |
| Center (Sleep confirm, other BG0 boxes) | verified field and no native row BG0-opaque across all 240 columns |

The same BG0CNT, mosaic and window rules gate the other field kinds
(Dropdown, BottomBox, Center). Before b484e2f every chapter-1 room failed
`bg0cnt` (exact 0x0C08 compare), so the strip, the dialogue bars and the box
stayed at their native place: the user's B5/B6/B12/B14/B16 on the 6e0f3df
preview.

**Transition windows (round 5):** a frame whose coordinate windows hide BG0
or OBJ somewhere is no longer "window" (None) when every enabled WIN0/WIN1
shows BG0 inside (no OBJ window): the kind is detected as usual and laid out
with `kWsHudWindowClip` (`HudView::window_clip_`). These are the scene
transitions over a cutscene letterbox: the iris (WIN0 disc, WININ 0x3F,
WINOUT 0: the bars are visible inside the disc only; slot1, room 17) and the
screen wipe (WIN0 [x, 240), WININ/WINOUT 0x3F/0x21 out and 0x21/0x3F in: BG0
on both sides, OBJ on one; slot2). Before, the bars stayed at their native
rows during the whole transition (82 frames of slot1's iris, ~100 of slot2's
wipes): black 240-px rectangles in the middle of the wide picture with the
world above and beside them, which then jumped to the output edges when the
window switched off (user report round 5).
Now they sit at the output edges, full width, before, during and after the
transition.

**Hold:** a dialogue window that is still up (window animation not finished
closing, BG0 on as the field UI layer, map row 0 one opaque entry across) keeps
the previous frame's dialogue layout for up to 3 frames when a frame's
signature fails (reason `dialogue-hold`), instead of dropping the whole HUD to
its native place for that frame (a one-frame jump). The longest drop measured
on the builds before the start/end fixes was 1 frame (user_state4 f17326,
f17896: `full-width-strip`); none happens on af4155d in any sequence measured,
so the hold is a guard, not a fix of a measured case.

The `[mother3:hud]` line (printed when the kind or reason changes) also shows
the frame-start IE, DISPSTAT, VCount handler and BG0VOFS and `gate` (1 split
armed, 2 dialogue handler), which is how the unarmed first frames were found.
`fill_col=` is the band column's offset from its default (see "Fill sample
column" below); the line is also printed when it starts or stops moving.

**UI OBJ:** in the menus every visible entry; in the field palette ≥ 12 unless
ObjectView bound the entry to an actor piece, a hardware shadow or a gift box
(`ObjectView::world_owned`, the veto). World sprites in the yard use palettes
0–2; UI uses 12 (highlight, tag, arrow, cursors), 14 (SELECT digits) and 15
(glyphs). A diagnostic allow-list only counts `unlisted` entries.

**Whole sprites:** a UI sprite is never cut by a region boundary. HUD entries
of one palette whose boxes touch or overlap form one sprite (the Goods cursor
is two stacked 16x8 pieces; a portrait is a column of 32x8 pieces plus its
"OK" plate), and the whole sprite goes to the region that contains the centre
of their joint box (`WsHudFrame::obj_region`). Measured in the Goods menu
(chapter 1, goods5.state): the plate (y 18-25) crosses the strip line (y 24)
and the cursor bobs between y 19 and 22, so per pixel the plate's bottom rows
rode with the panels (a green line next to the cursor) and the cursor's top
rows stayed on the strip (B7). A single piece's own centre is not enough: the
cursor's upper piece has its centre on either side of the line as it bobs.

**Layouts** (output = native + offset; D = (W−240)/2, DT = (H−160)/2):

| Kind | HUD layers | Fills | Regions |
|---|---|---|---|
| Dropdown | BG0 + UI OBJ | rows 0-23 sampled at x 128, full width at output rows 0-23 | icons [0,88)×[0,24) → +0; label [168,240)×[0,24) → +(W−240); rest → +(D, DT) |
| Center | BG0 + UI OBJ | — | everything → +(D, DT) |
| Dialogue | BG0 + UI OBJ | bar rows [0,split) at x 120 → output rows 0..h−1, and mirrored → H−1..H−h | top band → +(D, 0); box group [split,160) → +(D, H−160−h) |
| BottomBox | BG0 + UI OBJ | — | [0,80) → +(D, DT); [80,160) → +(D, H−160) |
| FullMenu | BG0–2 + all OBJ; BG3 continues as E3 everywhere (`menu_tile`), pillarbox off | rows 0-23 at x 128; world: output rows [24, T+24) in native row 24's background, rows [T+160, H) in native row 159's | icons [0,168)×[0,24) → +0; label → +(W−240); panels → +(D, DT) |

- The fills paint a row only where the sampled native pixel is HUD, so every
  slide is frame-exact: the dropdown strip (2 px/frame), the dialogue bars
  (7,7,8…16 opening, 16,16,16,15…9,0 closing) and the matching **bottom bar**
  the user asked for (same height every frame, mirrored), with the box riding on
  it.
- **Fill sample column:** a band copies the colour of ONE native column across
  the whole output row (strip x 128, dialogue bars x 120). When any displayed
  OBJ covers that column on a sampled row, the column moves to the nearest one
  (128 ± 1, 2, … inside the filler span: dropdown [88,168), menus [0,168),
  dialogue [0,240)) that no OBJ covers and whose HUD BG pixels equal the
  default column's on every sampled row, so the band shows exactly what the
  default column shows without sprites; none found: the default. The choice
  travels in the capture's tag (bits 25-31) for a re-layout. Measured in the
  Equip item list (slot6, Flint): the cursor bobs into the strip rows (native
  x 124-140, y 21-23), and the band painted its white tip across output row 23
  (output x 125-130 and 168-311 at 384x216; user screenshot
  `equip_white_line.png`, E1).
- The label box keeps the native strip's 2-px right margin (decision D1: right
  edge at W−3; the sketches draw it ~12 px further in, at 384x216 about W−12).
  The icon row starts at x 0 (sketch 3 draws it ~9 px in), and in the full menus
  the orange L arrow (OAM x −3) is cut at x 0–1 exactly as on the GBA: an inset
  would move the cut arrow inwards, not complete it (pixels the native frame
  does not show are never captured). `kStripInsetLeft/Right`.
- The dialogue box sits on the bottom bar at every height (D2), the SELECT box
  at the bottom centre of the output (D3).
- **Cutscene letterbox:** a cutscene opens the same BG0 window with an empty
  text canvas (every canvas tile pixel-identical to the bar tile) and keeps it
  open between its messages; natively that is the cinematic letterbox. The box
  group is laid out only while the window holds text (a name tag, name glyph,
  ▼ or choice cursor OBJ below the split, or a canvas cell that is not blank),
  for up to 4 frames of a text gap (after a text, or after the opening while a
  message is in progress: `gSomeBlend._4b18` bit 0, 0x0201AB40, set by the
  message start `sub_08021930` and cleared by its end `sub_08023E44`), and a
  window in its closing animation keeps what it showed; otherwise only the two
  bars are laid out and the empty box rows are erased to the world. The
  window OPENING shows the bars only, an A-button talk/check's too. The
  decision travels in the capture's tag (bit 24) and is reset with the window
  session (window gone, another HUD, or a state load; a window first seen open
  takes the message bit). Frames of a fade (`gGame.mode` 6/7, or 0xA: the
  fade to a menu) do not count toward the 4 (round 14): natively the empty
  window stays a black band to the end of the fade; counting them dropped the
  box in the middle of the fade to the save menu (the frog's "Salvar", rooms
  196, 301, 887-890), and the room under it showed for one fade step (grey
  16/255) between black frames. A held frame (`dialogue-hold`, the signature
  failed with the window still up) places the box with the live bar height
  (BG0VOFS at the frame start), as the bars are the live picture's: the held
  height left one output row of room between the box and the receding bottom
  bar (room 463, a dialogue closing into an encounter, round 14).
  - Opening: the script of an A-press talk starts on the frame the window
    finishes opening (message start, then the first name tag/glyph 1-2 frames
    later, in every talk/check measured: prologue yard, village, Lighter's yard
    and house, Flint's house; text speed fast and slow). Before that frame
    nothing tells a talk whose text follows from one whose script pauses first
    (a RAM comparison of 12 talks; the talk script is a room script line,
    `gGame+0x845C`, with flag checks and calls). Until bugs5 the box was laid
    out from a talk's first opening frame (`gUnknown_02034D38` bit 2), so a talk
    that turns into a cutscene showed an empty box growing with the window and
    vanishing 4 frames after it: Fuel's "!" in room 341 (S5b, 70 frames before
    "Sr. Flint!"), Bronson's scene in the rainy forest (K6, slot4, room 17,
    241 frames of letterbox before the first text), Alec in slot1 (250). Now
    the box of every talk appears on the frame the window is open (the frame
    the native box reaches full height) instead of rising with the bars.
  - Closing means the close animation (`0x0200F084..86` direction 1, done bit
    clear). Isaac's cutscene in Flint's house (slot9, room 101) shows its window
    while the state reads closed-and-done (`0A 01 03`) for all 822 frames
    measured; taking that as closing kept the empty box through every text gap
    (S9, 584 of 2500 frames from the user's save).
- **State load:** the PT-BR split handler (ROM 0x080055E4) writes BG0VOFS at
  lines 80 (`gUnknown_03004B06`), 127 (B06 + 12 + `gUnknown_03004B08`) and 143
  (B06 + 12); rows 0-79 use the committed shadow `gSomeBlend+0x1A`. A dialogue
  frame prepared from a restored state lists these four bands as `line_io`
  (and takes h from the shadow), so the re-present after a load and the latch
  of a frame resumed mid-way are laid out like every other frame. A state
  saved after the handler's first band holds it re-armed for the next one
  (user slot2: DISPSTAT 0x7F28, compare 127, BG0VOFS 0xF4): after a load the
  frame's split is still 80 (round 6; before, the layout took 127, listed no
  bands and drew the letterbox bars across the middle of the picture on the
  two full renders after the load).
- Full menus fill the output with the live BG3 entry, so fades match. The game
  writes each fade step to PAL around line 20, which natively falls under the
  strip; the rows between the moved strip and native row 24 therefore take
  native row 24's background (world fill), otherwise they showed the previous
  fade step for one frame. The extra rows below take native row 159's (what the
  compositor would draw there; they are then not composed).

`MOTHER3_WS_HUD=0` turns the layout off (the HUD then simply moves with the
native picture). `MOTHER3_WS_ORIGIN_OVERRIDE=<left>,<top>` forces the native
placement of field frames (validation of origin independence). The interim
"UI anchoring" (BG0 x remap + output-anchored UI OBJ) was removed.

## Iris transitions (window continuation)

**What the game does.** The script's iris tasks draw a midpoint circle
(`sub_08019408`, through `sub_0801960C`) into the WIN0H table
`gUnknown_02029238` every frame: centre `{x, y}` at `gUnknown_0200B564/66`,
radius at `gUnknown_0200B568`, lerped after each draw. `sub_080152E0` opens
0→240, `sub_08015730` 0→60 then `sub_080157C4`/`sub_08015844` 60→240 (the
slot7 scene, Tessie's house: centre (120, 80)), `sub_0801591C` closes 240→0
and `sub_08016984` 120→30. During VBlank the table is copied to IWRAM
`0x030040F0` (DMA3 at 0x08001A18) and the VBlank handler (0x08005850) re-arms
DMA0 as an HBlank repeat transfer into WIN0H (CNT 0xA2600001): line y shows
table row y−1, line 0 keeps the last value of the previous frame. WIN0 is on
in DISPCNT, WIN0V = 0..160, WININ 0x3F, WINOUT 0 (backdrop, black). The task
that reaches 240 clears DISPCNT bit 13 directly (mid-frame, line 26 on slot7).

**Before (7ccb89c).** A margin column is outside every hardware [X1,X2) and an
extra row outside every [Y1,Y2), and the authored margin layers ignore windows
(`g_ws_authored_margin_layers`): the margins showed the whole room (its grey
edge filler, the doormat, NPCs) from the first black frame, while the native
picture opened as a circle.

**Engine (gbarecomp, generic, opt-in `gba::g_ws_window_continuation`).**
Right before line 0 is composed, the device tick asks `GbaIo` which WIN0H/WIN1H
value every line of the frame will be composed with: the register for line 0,
then what the armed HBlank DMAs will write
(`GbaIo::preview_hblank_dma_u16`, read-only, EWRAM/IWRAM sources only). At
line 0 the PPU classifies each enabled WIN0/WIN1 from lines 1..159 (line 0
is not used: a DMA table reaches lines 1..159):

| Class | Lines 1..159 | Pixels outside the native picture |
|---|---|---|
| empty | none inside | WINOUT |
| interior | rows 1 and 159 empty, no span touching column 0 or 240 | WINOUT |
| disc | least-squares circle through the unclipped span ends (Kåsa), every line within 1.25 px radially | WININ inside the disc, WINOUT outside |
| full | every line [0,240) | the game's hint disc (or, right after a hinted full frame, a smaller hint at most halved: closing iris), else the disc extrapolated at the growth rate measured on the last disc frames, else WININ everywhere |
| rows | any other shape, only while the game sets `g_ws_window_rows_continuation` (MOTHER 3: field fades) | a native row's margin inside where that row's span reaches the edge; extra rows continue native row 1 (above) / 159 (below) |
| other | anything else, OBJ window on, an unpredictable DMA | legacy rules, byte-identical |

A continued pixel gets exactly the control the hardware would give a pixel
there: layers (authored BG margins and the ObjectView layer included) and the
colour-effect bit. On a native row a margin pixel is inside only on a side the
row's own hardware span reaches, so the margins never open beside an edge pixel
the window left outside. Native columns of native rows are never touched. The
frame falls back to the legacy rules from the first line whose window
registers differ from the preview (`[gbarecomp:ws] window continuation
dropped at line …`; on slot7 only the line-26 DISPCNT write of the last frame).
A full `render()` (re-present after a load or a view change) shows one
register value on every line and continues that window the same way (the
black frames right after loading slot7: margins black instead of the room).
Measured on slot7: every fitted disc is (120.00, 81.50 ± 0.07, drawn radius
+ 0.07) with span ends within 0.58 px of it, and no line's WIN0H differed
from the preview during the 246 frames of the iris.

**MOTHER 3 hint** (`iris_hint`, `mother3_view_glue.cpp`): while the circle is
larger than the native picture (opening r ≈ 144..240, closing 240..144) every
line is full and the spans cannot measure it; the hint returns
`(x, y + 1.5, r)` from `gUnknown_0200B564..68` (+1 line: the HDMA delay; +0.5:
pixel centres; the RAM radius is up to one lerp step ahead of the drawn one).
The engine uses it only on full frames, only if it contains
the native picture (then at least the native corners' distance + 0.5), and
not after it disagreed with the measured disc (centre > 2 px, radius > max(4,
6%)). Round 12: the RAM radius leads the table by one lerp step, so on the
last full frame of a closing iris it is already inside the native corners
(door 34, fade (3,3): hint 136 while the table shows ~144) and the margins
showed the whole room for one frame; right after a hinted full frame a hint
with the same centre that shrank by at most half is grown to the smallest disc
covering the picture (a full frame without one before it still ignores it: the
same RAM field holds a slide wipe's x).

**Centred fit at the hand-over** (round 14, `fit_window_lines_centred`,
`gba_ppu.cpp`). When the circle leaves the native picture (opening) or enters
it (closing) it clips only one or a few native lines: too few for the free
fit (6 span ends, 3 rows), so the frame was `rows` and every full-width line
opened its margins: the whole room for one frame between two disc frames.
Room 212 (chapter 3, the scene cut at the bridge): the opening iris still
clipped 2 px of native line 159 (under the native letterbox, which the
widescreen output moves away) on the frame between `disc(r=64)` and
`full(hint r=160)`. Room 318 (chapter 4, both directions): 1-4 such frames
per iris, plus a free fit on a short arc 8-9 px off the true centre
(103.8,140.7 against 96,149.5) for one frame, so the margin arc jumped. Now
on the frame right after a disc frame, a shape the free fit rejects is tried
as a disc whose centre is known: the game's hint when it lies within 4 px of
the previous disc, else the previous disc's; the centre within 1.5 px of it
(0.25 px steps, 0.2 penalty per px of offset) whose mean radius leaves the
smallest worst radial error, kept only if every line agrees
(`window_disc_matches`). A free fit whose centre is more than 1 px off a hint
that follows the previous disc (or lies near it) is replaced the same way
when the hint-centred disc fits the spans. Trace: `source=centred`
(`GBARECOMP_WS_WINDOW_TRACE=1` logs every frame). Black margin pixels per
frame now only grow while it closes and only shrink while it opens (room 318
h1: 304, 508, 779, ... 5581; before 1839, 4002, 2902), 0 margin blinks on the
four irises of the round-13 chain films.

**Window lines written by the CPU** (round 12, `g_ws_window_line_provider`;
MOTHER 3: `hblank_window_lines`, `mother3_view_glue.cpp`). Every script fade
with a window shape except the iris close followed by an iris open (box 21,
stripes 22, the iris after `set_fade(0,3)`, curtains 18...) has an ARM routine
copied to IWRAM `0x03004B14` (`sub_08005900(0)`: `sub_0803D0E4` WIN0H,
`sub_0803D13C` + WIN1H, `sub_0803D474` + BG scroll) write
`gUnknown_030040F0[v]` (WIN1: `0x03004230`) into WINnH at the HBlank of every
VCOUNT v <= 0x9D while the flag at `0x03004AF0` (+2) is set: line v + 1 shows
table[v], line 159 table[157]. The engine previewed only armed HBlank DMAs, so
the continuation dropped at the shape's first line and the margins showed the
room at full brightness around a black picture for the whole transition (a U
of scenery; ~56 scripts use the box and stripes pairs). The provider fills the
preview from that table when the HBlank IRQ, the handler, the routine copy
and the flag agree (not when an HBlank DMA feeds the same register; the
field's VCount chain parks the handler at LYC: later lines keep the last
value). Shapes the classes above still do not know are continued row by row
during field fades (`rows`). `MOTHER3_WS_WINDOW_LINES=0` turns the provider
off. Without it (`MOTHER3_WS_IRIS_HINT=0`) the opening iris is extrapolated
(slot7: 145.0 → 237.5 over 63 frames vs the hint's 144 → 238); a closing iris
could then only start shrinking in the margins once the native corners clip.

**Over a cutscene letterbox** (round 5, slot1: room 17, the iris opens on
the rainy forest while the cutscene's letterbox is up): the letterbox bars
are laid out at the output edges during the iris too (HUD layout,
"Transition windows"); before, they stayed at their native rows inside the
disc continuation.

## Screen wipes (window edge across the output)

**What the game does.** The script's slide transition (task table
`data3a.s`: `sub_08015440` / `sub_080154C0` out, `sub_08015ED0` /
`sub_08015F50` in) calls `sub_080193CC(x, dir)` every frame: every line of
the WIN0H table `gUnknown_02029238` becomes `(x << 8) | 0xF0` (dir 3:
[x, 240)) or `0xF0 - x` ([0, 240 − x)), then `x = lerp(0, 240, step, frames)`
(`gGame+0x5968`, `+0x5962`, `+0x5960`). The VBlank side copies the table to
IWRAM `0x030040F0` and DMA0 (CNT_H 0xA260, destination WIN0H) feeds it at
every HBlank, as for the iris; line 0 keeps the previous frame's value.
Measured on slot2 (room 17 in the rain, a cutscene's cut): 50 frames out
(WININ 0x3F, WINOUT 0x21: the black spreads from the left over the world,
BG0 everywhere), the black frames of the cut, 50 frames in (WININ 0x21,
WINOUT 0x3F: the world comes back from the left), WIN0V 0..160, about
4.8 px per frame; the shown x trails the RAM x by one lerp step.

**Before.** A span touching a native edge is not a shape the window
continuation knows (`shape`, legacy rules), so the margins showed the whole
world beside the wipe, which ran inside the native 240 columns only (user
report round 5).

**Now** (`read_screen_wipe`, `mother3_extended_view.cpp`; `wipe_line`,
`mother3_view_glue.cpp`): at the frame start, when WIN0 alone is on, WIN0V
is 0..160, DMA0 feeds WIN0H, table entries 0..158 are one span
[x, 240) or [0, x) with 0 < x < 240, and the slide task's lerp agrees (1..1000
frames, the RAM x at most one step plus 2 px past the shown one), the edge
is continued as one vertical edge across the whole output at the same
fraction of its width: output column `round(edge * W / 240)`, on every row
(extra rows included) and every column (native columns too), WININ on the
window's side and WINOUT on the other. The engine's per-row override does
it (`gba::WsLineOverride` `split_set` / `split_x` / `control_left`, opt-in:
on a split row the controls also gate the authored margin layers, as a
continued window does; `ppu_ws_effects_tests` (d)). The wipe starts at the
output's left edge on the frame the native one starts, reaches the right
edge on the frame the native one ends, as a straight edge in the same
direction; its speed in px per frame is W/240 times the native one (7.7 at
384). Only while the field margins are open (not pillarboxed, no battle,
death screen or full menu); a pillarboxed frame keeps the native wipe.
The letterbox bars stay laid out at the output edges (HUD "Transition
windows"). Deliberate difference: the native picture's own columns follow
the output edge too, so the native crop of a wide frame differs from the
240x160 picture during a wipe (by up to the margin width; the 240x160
output is unchanged). `MOTHER3_WS_WIPE=0` turns it off. Logged as
`[mother3:wipe] on|off frame=… edge=… side=right|left winin=… winout=…`.

## Wave transitions (per-line scroll)

**What the game does.** The flashback transition of slot5 (room 18 fades out
under gGame.mode 7 while the picture waves, room 1 fades in under mode 6 while
the wave dies down) is a per-line horizontal scroll. `sub_08018F9C` fills one
HOFS table per BG with layer state +8 (the HOFS the game writes without the
effect) + `sin(phase + 8 i) * amp / 256`: an exact period of 32 lines,
amplitude 0 → 63 px over the fade-out and 64 → 0 over the fade-in, BG2 and
BG3 alike. The VBlank handler (`sub_08005D54`) copies the tables to IWRAM
(`0x03004370 + 0x140 (n-1)` for BGn) before line 0; `sub_08005900` copies one
of seven ARM HBlank routines to IWRAM `0x03004B14` (here `sub_0803D2A4`), which
writes `BGnHOFS <- table[VCOUNT]` at every HBlank up to line 157 while the flag
`0x03004AF4 + 2 (n-1)` is set, so native line v+1 shows entry v. The field's
VCount chain (`sub_08005730`) parks the handler on `nullsub_60` at line 0x83
and restores it at 0xB4 (`sub_08005A70`, flag `0x03004B0A`): lines 132..159
keep line 131's HOFS (the bottom of the native picture does not wave). On the
long frames of the fade-in the restoring interrupt is still pending at line 0
and is served only around line 30: those frames wave from there down. The
palette does the fade (BLDY stays 0).

**Before (ecc4397).** The camera lock read the frame-start HOFS, i.e. the
previous frame's last table line, up to the amplitude away from the camera:
the camera (and the clamp placing the native picture: room 1 is clamped at its
left edge) followed the wave, and beyond one metatile the probes at the screen
edge left the streamed window, so the lock failed on most large-amplitude
frames and the margins flickered between the room and black (pillarbox), and
dropped to black for the last 30 frames of the fade-out while the native
picture was still visible. The margin tables had 16 px of slack, so wherever
the wave pushed a margin row further the outer columns were black notches;
room 1's left margin also ran past the map edge. The extra rows above/below
were composed once with the frame-start / post-line-159 register: flat bands
over a waving picture.

**Now.**
- *Lock* (`read_line_scroll`, `FieldView::lock`): when the HBlank handler (or
  the parked one about to be restored) is one of the HOFS table routines
  (`0x03004B14` holding `sub_0803D2A4`, `sub_0803D474`, `sub_0803D1B4` without
  VOFS tables, `sub_0803D32C`; or the THUMB `sub_080054A0` without WIN1H/VOFS
  tables) and the BG's flag is set, the BG is locked at layer state +8. Every
  native row is then shifted by its own live register (`row_shift`, as for a
  mid-frame write), so the margins of native rows wave with the picture, and
  the native picture's stale edge columns take the room map (K2).
- *Tables*: the BG's largest table offset (up to 128 px) is added to the
  margin table's horizontal slack, and beyond a non-uniform horizontal map
  edge the layer's tiles are mirrored about it (`enable_line_scroll_mirror`),
  so the wave folds back at a room edge instead of showing the backdrop.
- *Extra rows* (`line_scroll_xy`, `gba::g_ws_bg_xy_provider`, layers set per
  frame): a row above the picture takes the periodic continuation of the
  table's lines 1..period (not while the handler is parked at line 0, nor
  when a VCount interrupt is due before line `period`: those frames start
  flat, and so does the band above); a row below takes the periodic
  continuation of the HOFS the native rows were actually drawn with (recorded
  by the same hook): flat below the parked bottom lines, a sine below a wave
  that runs to line 158. The row's samples move by the difference to the
  register it is composed with; the tile lookup follows the moved column.
  Native rows are never moved, nor full re-renders (`composing_full_render`:
  one register on every line, the native rows do not wave either), nor frames
  with a window on.

Measured on slot5 (600 frames idle, 241 wave frames): the lock verifies on
every frame of both fades (before: 73 wave frames with black side margins at
384x216, 72 at 569x160); the native picture keeps its place (x 72 at
384x216; 164 in room 18 and 80 in room 1, clamped, at 569x160; before it
followed the wave: 64..72 and 64..111); no black notch; the table prediction
for the band above matched every drawn line 1..32 of the non-parked frames
(MOTHER3_WS_WAVE_TRACE=2). The native crop differs from before only on 40
frames, within 47 px of the native edges: the stale edge columns (K2) of
frames that used to fail the lock. 240x160 output and guest memory are
unchanged (the hooks only run in the expanded renderer).

## Battle screen and battle entry

Sources: `src/mother3_battle_view.{h,cpp}` (BattleView, EncounterOverlay),
`src/mother3_battle_hooks.cpp` (the descriptions' guest seams, below),
wiring in `src/mother3_view_glue.cpp`, one engine hook
(`gba::g_ws_line_override_provider`). Research: (dev notes)
battle-screen` (battle background, HUD) and `...\battle-entry` (transition);
the background engine of every BBG: (dev notes)
bg_engine.md` (spec, `bbg_catalog.csv`, `scripts\bgspec.py`); every battle
background and situation reproducible headless: (dev notes)
battle2\harness` (`mkbattle.py`, `survey.py`, states in `...\battle2\states`).
The user's sketches (1920x1080 = 5x of 384x216):
(dev notes).

**What the game does (battle, `gEngineMode` 8).** The background ("BBG") is
picked once at battle start from the first enemy (`gMonsterData[m].battle_bg`,
0x080D0D28 + 0x90·m + 0xA) out of 243 BBG entries at 0x09D1EFC0 {u16 layer
slot 0 → BG2, layer slot 1 → BG3, EVA, EVB, window top, window bottom}; layer
descriptors are 0x90 bytes from 0x09D0BCA0. 225 BBGs have two layers, 11 one
(always slot 1 = BG3, blend 0/16: 53 56 62 63 100 109 201 208 218 226 238; the
user's slot 1 battle is BBG 63), 7 none (black: 0 189–191 193 194 202).
Windows: 23..140 (232 BBGs), 0..160 (10), 20..140 (1). Blends as the entry
says (8/8 ×207, 0/16 ×22, …). The layers are 4bpp 256x256 tiled patterns
(BLDCNT 0x0844, BG2 over BG3). WIN0 (WIN0H 0x00F0, WIN0V = the window rows,
WININ 0x3F, WINOUT 0x33) hides them outside the window: the black bands. The
per-line scroll is a table that HBlank DMA0 (CNT 0xA660, 2 words into
BG2HOFS) walks. The owner object (vtable 0x09F80168, DMA0 SAD − 0x44) holds
the window rows at +0x34 / +0x36 (start / end) and rows 0..160 at
+0x3C + 8k = {BG2H, BG2V, BG3H, BG3V}; line k (1..159) shows row k, line 0 the
VBlank-committed scroll of an older generation. Every layer of every BBG is
written by one generator (sub_0806F380 → sub_0806F42C / sub_0806F52C, once
per frame in AppClock): direct rows k = start, start+2, … < min(160, end+1)
get `H = Th[u8((pa + k)·fh)] − X`, `V = Tv[u8((pv + k)·fv)] − Y` (u16; Th / Tv
the layer object's u16 wave tables at +0xAC / +0x2AC, fh / fv the
descriptor's u8 +0x80 / +0x82, pa = s16(A0) >> 8, pv = s16(A2) >> 8 from the
phase accumulators +0xA0 / +0xA2, which then step by descriptor +0x84 / +0x86;
X / Y = s8(shake + scroll accumulator >> 8)); rows start+1, … < end the u16
mean of their neighbours. A missing layer slot's columns stay 0. Screen
shake moves WIN0V (±21 rows) and OBJ (the table follows one frame later); the
victory opens WIN0V by 4 rows per frame to 0..160 (the generator then writes
rows 0..159, the last a half-value row averaged with the never-written row
160). HUD: command icons (5 OBJ 32x32 at y 0), label box (BG1 map rows 0-2
from col 15, BG0 text), message / item / PSI boxes (BG1 from row 0, col 0),
party HP/PP boxes (OBJ 64x64 priority 1 at y 128, cut by the screen edge,
their HP / PP digits 32x8 at x+29, y+12 / y+22) with names and the acting
member's sprite around them. PSI and some enemy attacks draw effects on BG1
(diamonds, beams across the screen) and four-way OBJ patterns. The battle's
opening frames have no BG on (DISPCNT 0x0000, then 0x3040: black), its
closing frames (victory, flee, defeat) keep the battle display for 1–4 frames
after the owner is gone (DMA0 stopped; black by then).

**Engine hook (gbarecomp, generic, opt-in).** `g_ws_line_override_provider(y,
full_render, WsLineOverride*)` is asked once per composed row of the expanded
output (native rows and extra rows, y native-relative). It may set every
column's window control (`control_set`/`control`) and replace BGn's
HOFS/VOFS (`scroll_mask`, `hofs[n]`, `vofs[n]`) for that row. Null provider or
a declining one: byte-identical (`ppu_ws_effects_tests` (c): a windowed-out
layer revealed equals a window covering it, a scroll override equals the
register write, full renders pass `full_render` 1). Native 240x160 rendering
never calls it.

**BattleView** (frame-start hook). A battle session runs from the first
frame of `gEngineMode` 8 to the end of that stretch (a state load starts a new
one); the death screen ends it (GameOverView takes over). Every frame of it is
one of three scenes, each with the band and HUD layout below, so the layout
never drops to the pillarbox or jumps:
- **table** (the battle proper): DISPCNT mode 0 with some BG on, WIN0 only,
  WIN0H 0x00F0, WININ ⊇ 0x3F, WINOUT & 0x1F == 0x13, BG2/BG3 256x256 4bpp,
  the DMA0 signature above, the owner (vtable, rows start ≤ 158, end ≤ 160,
  end − start ≥ 8) and 0, 1 or 2 layer objects (vtable 0x09F80238, parent =
  owner, slot 0/1 used once, descriptor inside the ROM table). Any BBG.
- **static** (`battle-static`): the same display without the table (the
  battle's closing frames, or a state loaded there): every line keeps the
  scroll registers, so the band continues the window with them.
- **blank** (`battle-blank`): no BG on, or forced blank (the opening frames):
  the native picture is the backdrop (and OBJ), the whole output shows it.
Anything else in `gEngineMode` 8 fails closed (pillarbox, as before): the
death screen (DISPCNT & 0xFF87 == 0x1E00 without an owner: session ended,
`reason=ended`) and any unknown display (logged with its reason). Then
`g_ws_pillarbox = 0`.

- **Band** (output rows that show the background): with E = H − 160,
  ty = round(6E/56), by = E − round(4E/56) (384x216: 6 and 52), window edges
  map piecewise-linearly through native 0 → 0, 23 → 23+ty, 140 → 140+by,
  160 → 160+hb (hb = the party boxes' offset, below): the 23..140 window's
  rows 23..139 go to output rows 29..191 (the sketch), a 20..140 window
  starts 3 native rows higher (output 25), a 0..160 window (every victory,
  BBG 201/208/239 the whole battle) fills the output from row 0 down to the
  row where the moved boxes are cut (209 of 216; 300 of 320 at 569x320):
  natively the screen bottom cuts the boxes and ends the background at the
  same row, so the black band stays under the boxes as in every other
  battle (round 2 filled down to H: background under the cut boxes). A shake
  (window moved by the same amount at both edges relative to the BBG's own
  window, or cut by the screen edge) moves the band rigidly; a window that
  opens or closes (victory: 4 rows per frame to 0..160, WIN0V one frame after
  the owner's rows) maps each edge. A window whose own edge is the screen's
  is never "cut" there (the victory's last opening frame, WIN0V 3..160 under
  the owner's 0..160: read as a shake by 3 it put 3 rows of background under
  the boxes' cut for that frame). At H 160 the band is the window's rows.
  Above and below it the rows show the backdrop (PAL[0]), so the game's grey
  flashes (SMAAASH: PAL[0] 0x14A5) fill those bands like the native ones.
- **Horizontal:** the battle maps are 256-px tiled patterns that the table
  sweeps around the whole ring natively, so the hardware wrap is the
  continuation (`tile_provider`: BG2/BG3 `kWsTilemapKeepWrapped` inside the
  band, `Unavailable` outside).
- **Vertical (table scene):** rows of the band get WININ as their window
  control; a row the game wrote and the DMA delivers to its line (inside
  WIN0V, start ≤ k ≤ min(end, 159), an averaged row only between two written
  direct rows, never line 0) is left as the hardware shows it; every other row
  y of the band (above / below the window, line 0 and the half-value row 159
  of a full window, the stale far edge of a shaken window) gets, for each
  present layer slot, the game's own generator at row y — exact, not fitted
  (`line()`, bg_engine.md 6.1): phases pa / pv from the layer's accumulators
  minus one step (the generator steps them right after writing), offsets X / Y
  from the direct row at the window edge the row continues (start for rows
  above the window's middle, the last direct row below it; the shake that went
  into the table is not in RAM any more), checked on the 8 direct rows next to
  that edge; if that fails, the same with the accumulators not stepped (the
  generator caught running: rows new above its write position). A missing slot
  gives 0 (as its table column). Evaluated when the row is composed, so each
  band continues the generation the hardware shows next to it, also in a frame
  whose table is torn (the main loop ran the generator mid-picture). Nothing
  fits at that edge (the table caught half-written there): the last good
  generation of that slot and edge (`held`), else the row is left as the
  hardware shows it (`[mother3:battle] scroll fit failed`; never seen). A full
  render (state load, pause, view change) gives the window's rows their table
  row explicitly and evaluates the rest at that moment.
- **HUD layout** (`hud()`; OAM entries whole via `obj_region`). The top band's
  mode comes from the BG0/BG1 maps (rows 0-19, non-transparent tiles):
  **strip** (BG1 content only in cols ≥ 15 of rows 0-2) — icons
  [0,104)×[−16,64) → +(0, ty), label [104,240) → +(W−240, ty); **box** (BG1
  rows from 0 down, col 0 used, at most 10 rows) — [0,240)×[−16, max(64,
  8·rows+8)) → +(D, ty); **empty** — icons alone where the strip puts them;
  BG0 text alone in rows 0-7 (a message's first glyph, one frame before its
  frame) — the box (or label) it is about to get. A battle box is a rectangle
  of BG1 rows from row 0 (measured: message, item, PSI and target boxes fill
  cols 0-29 of their rows, the label box cols 15-29), at most 10 rows tall,
  never touching the screen's bottom row. **Effect layers:** a BG0/BG1 that is
  scrolled, 8bpp or larger than 256x256, BG1 content that is no such
  rectangle (PSI diamonds and beams, enemy attacks, the full-screen ring of
  bbg_053 f233 and the iris of grp_59 f284 — both touch row 0 and would
  otherwise read as boxes), and BG0 content beyond row 7 with no box, are
  effects: that BG is not HUD (`bg_mask` without it, `effect_bg=` in the log)
  and is composed with the world, centred. An effect layer continues into
  the margins and extra rows (`tile_provider` → an edge entry) in two shapes
  only: a **fill** — one solid colour tile (same palette and colour index)
  on at least half of the 96 native edge cells (the white-out and lavender
  frames of grp_59's X-beam, an iris's frame): every non-transparent edge
  cell continues as that colour, a transparent one (a hole reaching the
  edge) does not; a **straight band across the whole picture** — a map row
  whose two edge cells and the cells next to them are one horizontally
  uniform *line* tile (uniform along the row only, so it has a direction:
  bbg_013's and group 36's beam, PK Fire's; the beam keeps runs of 13, 9, 7,
  5, 2 cells from each side while the hexagon at its centre grows over it),
  or whose 8 cells from each edge are one *solid* tile (a solid colour has no
  direction of its own: grp_59's diagonal X arms cross the top and bottom
  edges with 2 solid cells each, its white side wedges the left and right
  edges with up to 7), continues left and right; a map column likewise
  (vertically uniform; grp_59's cross frame) continues up and down; a
  corner only where its row and its column both continue and its tile is
  solid. Everything else ends at the native edge, like the effect OBJ: an
  animated pattern whose edge tiles happen to be uniform on some frames
  (the whirlwind / waterspout / pulse spiral of bbg_159/174/179/215 and group
  50: its axis-aligned phase has arms of 14–19 uniform cells reaching one
  edge, its rotated phases single solid cells) grew stray bars and blocks
  into the margins and the black bands on those frames only (the round-1
  rule continued every uniform edge tile). Logged with
  `MOTHER3_WS_BATTLE_DEBUG=1` as `effect layers=… fill=… bands=…`. Content
  of the box's BG below the box (after a gap: `effect_rows=`) stays with the
  world region. BG1 content that is no rectangle but stays inside the rows
  of the box or label
  that was up (a box being redrawn) keeps the last mode (`mode=…(held)`).
  The rest of BG0/BG1 → +(D, DT). OBJ (geometric; palettes and tiles are
  allocated per battle; HUD sprites other than the icons use OBJ priority 0
  or 1, the enemies 2): top group = the 32x32 icons at y −8..8, x −8..72 and
  any ≤16x16 sprite of priority ≤ 1 in the strip / box rows (cursor, ▽, ▼,
  VITÓRIA glyphs; not the Jealous Bass's headstock, group 16, a 16x16
  priority-2 enemy part at y 30; not a piece of a row of larger sprites of its
  priority and palette starting on the same row within 16 px: the "2" and
  "S" of the combo counter "2 HITS" under a tall box stay with "HIT", in the
  world); bottom group → +(D, hb) with hb = E −
  round(7E/56) (49 at 384x216: boxes on rows 177..208 like the sketch):
  - each party HP/PP box (64x64 priority-1 sprite with y in [96,160) that has
    its HP / PP digits, a 32x8 sprite at x+29±4, y+10..24; if no candidate
    has them, those at y ≥ 104: a four-way 64x64 effect pattern at y 96 is
    not a box);
  - **the member's own sprites, always with their box.** The game emits each
    member's sprites in one OAM order (measured on every frame of every BBG,
    group and situation state, round 3: `tools\oamscan.py`): name (32x8 at
    y+3), HP / PP digits (32x8 at x+29, y+12 / y+22, the box's palette),
    status bubble (16x16 priority 1 at x+30, y−20 — the entry right before
    the box; on the raised sprite while the member acts: y−24..−32), the
    box, the acting member's raised sprite (32x16 in the box's palette at
    x+14, y−16..−8 — the entry right after the box). So: 32x8 sprites at
    y+3 / +12 / +22 over a box, priority-1 sprites in a box's palette over it
    (±8) starting at most 48 rows above it, and a 16x16 priority-1 sprite
    that is the OAM entry right before a box at x+24..36, y−40..−8 of it;
  - **an enemy part lying entirely inside a party box's rectangle** (priority
    2/3, hidden by the box natively: an 8x8 black tile of the striped enemy's
    base, BBG 205/210) goes with the box and stays hidden under it, instead of
    showing as a black block above the moved box;
  - **effects laid on the boxes.** Every other sprite of priority ≤ 1
    (enemies use 2: not the King Statue's feet, group 15, priority-2 32x8 /
    16x8 at y 119) belongs to an effect: sprites of one priority and palette
    within 16 px of each other (Chebyshev gap) are one effect — a damage
    digit (16x16, priority 0) only with the sprites of its own row (the
    digits of one number share their row; two numbers falling a few frames
    apart, or a number falling past the combo counter, are separate
    effects). An effect goes with the boxes when it overlaps one (±8 px) and
    either starts at most 24 rows above it (a cursor on a box, a plate thrown
    from or onto a box) or is centred at least 4 rows inside the box's rows
    (an attack drawn over a box, group 6, reaching 26 rows above it). A
    **falling number** — an effect of damage digits only whose tracked
    sprites moved 0..6 rows down since the frame before, having started with
    ≥ 2 rows or being on its way already: the damage numbers drop from the
    enemy through the boxes and off the bottom of the screen at 2..5 rows
    per frame (other sprites that drift down near a member, the musical
    notes of a "sing" attack, are not numbers) — goes from 32 rows above
    the box, or above the member's raised sprite / status bubble where it
    falls over their columns, so its glide is over before it reaches the
    member. An effect drawn on an enemy stays with the world as a whole, also
    where a part of it reaches the boxes: the four-way X / chevron pattern
    (group 20, bbg_064: its lower chevron at y 104 on the box, 8 px from the
    rest), the star (bbg_036), the pieces orbiting an enemy (group 46/64).

  **Glide:** an effect that changes sides (a number falling from an enemy
  through a box, a plate thrown at a party member) moves one fifth of the
  way between DT and hb per frame instead of jumping hb − DT rows (21 at
  384x216), as one, starting from the step its sprites had on the frame
  before (each sprite's nearest sprite of the same palette and priority on
  the frame before, ≤ 32 px away, the same OAM entry on a tie: the game packs
  its OAM, so when a sprite goes the ones after it move down one entry;
  the intermediate steps use regions placed only through `obj_region`, drawn
  before the boxes); an effect that appears on a box takes its side at once,
  and so does one drawn natively over a box's sprite (the box, name, digits,
  raised sprite, bubble) while it goes to the boxes or is on its way: a glide
  step there would cut its shape out of the moved sprite. The boxes and the
  members' own sprites never glide. Everything else (enemies, effects on
  them) is world and stays centred.

  **Boxes under effects:** `uncover_bg` (engine, below) is set to the
  BG0/BG1 effect layers that are not a fill, so a party
  box partly hidden by an effect drawn on BG1 (priority 0 over the boxes'
  1: PK Fire's bars with 2+ members, bbg_012's attack) is drawn whole where
  it moves; under a fill (a white-out hides the boxes natively and covers
  their new place too) it stays hidden. Its bit 4 (OBJ) does the same under
  a world effect sprite: the X / chevron's tip over a box's name, a bomb's
  flash over the raised sprite, a number appearing on a status bubble, the
  combo counter over a tall box's border. Compared with the
  sketches (`show\sketch_vs_impl_*` of the first round) every box matches to
  ±1 px except two deliberate differences: the label box keeps the native
  strip's right margin (right edge W−9 as natively 240−9, the field strip's
  decision D1; the sketch draws it 3 px further right) and the icons keep their
  native vertical relation to the label box (the sketch draws them 4 rows
  higher).
- The death screen ("Tentar novamente": `gEngineMode` 8 without WIN0) has its
  own view (see "Death screen").

**Battle descriptions (on by default with the widescreen layout).** The
battle's list menus show the highlighted entry's description when the player
presses SELECT (a second press hides it): GoodsMenu (vtable 0x09F827A8 at +0x1C:
items, Duster's tools; built by GoodsMenu_ct), PsiMenu (0x09F85B28) and a third
list menu built like them (0x09F85C30, battle commands 8 / 9 / 11, not reached
in a test state). Each keeps the state in bit 0 of one byte (+0x44 / +0x5C /
+0x38), read through a virtual getter (sub_0807DE1C / sub_0808BF48 /
sub_0808D544: `this[off] & 1`) by every redraw (sub_0807E61C / sub_0808C7CC /
sub_0808DBD4: the box, its text, the icon and the "SELECT" sprite are shown or
hidden from it), and flipped by a virtual toggle (sub_0807E04C / sub_0808C190 /
sub_0808D6C4: `set(!get()); return 1`) that the SELECT handler calls in the
browsing state (sub_0807E54C: state +0x40 == 1; sub_0808C694: +0x58 1 or 2;
sub_0808DB04: +0x34 == 1) before redrawing and playing sound 0xDA. The PSI
menu's state +0x58 is 1 in the category column (Ataque / Cura / Auxílio: no
PSI highlighted, natively an empty box), 2 in the PSI list, 5 closed. The box
is a 240x32 window at (0,128): BG1 map rows 16-19 (outline on native rows
130..159) with its text on BG0 in those rows, the item's icon (OBJ 32x32
priority 0 at (10,132), GoodsMenu+0x51C) and the "SELECT" sprite (32x16
priority 0 at (201,122), menu+0x604) on its top edge. Natively it covers the
party HP boxes (BG1 priority 0 over OBJ priority 1). Round 4 broke on it:
BG1 touching the screen's bottom row made BG0 and BG1 effects (world): the
list box at the world's offset, the box and its text over the moved HP boxes,
the command icons (hidden by the list box natively, garbage tiles meanwhile)
in the strip.
- **Guest side** (`src/mother3_battle_hooks.cpp`, six `[[mod_function_hook]]`
  THUMB entries in `variants/mother3ptbr/game.toml`, byte-checked against the
  PT-BR ROM = the JP code): the getters answer "shown" (and store it in the
  game's bit, so RAM and a save state taken there say what the screen shows)
  except in the PSI menu's category column ("not shown"), and the toggles
  answer "not toggled" (no redraw, no sound) unless the stored bit differs
  from that answer (a state saved with a list open by an older build: SELECT
  then sets it and the menu redraws). Every call is declined (the original
  body runs) unless `battle_descriptions_auto()` holds for the frame: view
  taller than 160, `MOTHER3_WS_BATTLE` and `MOTHER3_WS_HUD` on,
  `MOTHER3_WS_BATTLE_DESC` not 0 (set by the frame-start hook), and the
  object's vtable matches. At 240x160 (or with the switch off) the game is
  byte-identical, SELECT works natively, and a description a widescreen
  session left on stays on until SELECT (the game's own state).
- **Layout** (`classify_hud`, `hud()`): BG1 content on exactly map rows 16-19,
  one rectangle there, under a list box (a run from row 0, at most 10 rows)
  with nothing between, is the description box; its BG1 rows and BG0's are
  taken out before the box / effect rules (the list box is then a Box as
  always). Also when BG0 has text only on rows 0-7 and 16-19 while BG1 holds
  nothing below row 7 (a list opening: the game draws the texts one or two
  frames before the boxes): BG1 then still empty, the strip's label box
  (rows 0-2 from col 15: the item list opened from the strip or reopened
  after a target choice; BG1 is then laid out with the BG0 text as a Box) or
  the box that was up (a rectangle from row 0: the PSI list entered from its
  category column). The description's text is placed with its box, the
  list's text as the box to come (round 5 verifier: before, the text went
  with the world on those frames, over the moved HP boxes).
  `[mother3:battle] … desc=1/h` (h: OAM entries left out). The region of
  native rows 128..160 moves by (D, 128 + hb − 2 − 159): the outline's last
  row one row above the moved HP boxes (384x216: outline rows 146..175, boxes
  177..208, the sketch (dev notes));
  without extra rows (H 160) it stays (D, DT). Its sprites (priority 0, not
  affine, at most 32x32, starting on rows 128..159: the icon) go with it; the
  "SELECT" sprite (32x16 priority 0 at exactly (201,122)) is left out of the
  picture (`BattleView::suppressed` through `g_ws_obj_attr_x_provider`) while
  the descriptions are automatic and the build has the seams (the PT-BR
  variant from the start, any other only after a seam answered), else it goes
  with the box. Region order with the box: top box, glide steps, the bottom
  group (placed through `obj_region` only, empty rectangle), the description
  box, the world: the box is drawn over the acting member's raised sprite and
  status bubbles that move up under it (natively it is in front of them too),
  and its BG pixels find its region before the world's. `uncover_bg` bit 5
  (HUD under HUD, engine) brings the HP boxes, names, digits and anything else
  the box or its icon hides natively back whole at their moved place (4
  members: the icon also covers Lucas's box).
- **List hold (round 6).** The lists draw their texts over several frames:
  every redraw (a cursor move with a description, a page scroll, a member's
  or category's list) rewrites the BG0 glyph tiles of the same map cells over
  2-3 frames (measured, `desc_saved` + DOWN: map unchanged, tile data
  rewritten; one frame shows the right column's last entry without its second
  word and the description's new first line over the old second line); the
  opening draws the list's text and description one or two frames before
  their boxes (over the command icons and the label box), the closing erases
  the texts glyph by glyph and redraws an empty box (~5 frames). All of it is
  native (at 240x160 too, with the description shown); laid out wide it read
  as blinking (the user's round-6 report, items B1 / B3). The game writes the
  tiles while the picture is composed (its main loop runs from the top of the
  picture: a change to the list's first line shows on the frame whose start
  still had the old tiles), so BattleView decides when the frame is latched
  (`latch_hold`, `g_ws_hud_hold_provider`): when a signature of the HUD
  BG0/BG1 (maps of rows 0-19 and the 4bpp tiles they show, BGnCNT, scroll)
  differs from the last latch's, and a list is involved, the frame shows the
  HUD of the last frame whose HUD did not change (its capture, already on
  screen) over its own world; the first frame after which nothing changed is
  live and shows the new, complete picture. "A list is involved": a list
  menu's redraw asked its description getter since the last latch (the
  seams note every redraw, with any view size and also when they decline:
  host state only), or the last unchanged frame showed an open list (the
  noted menu object still has its vtable and its state is not 5, closed: the
  closing's frames). At most 10 frames in a row (the closing takes 6), then
  live until the HUD settles. The new picture appears one frame later than
  natively; the description's icon (an OBJ) still changes one frame after
  its text, as natively. `MOTHER3_WS_BATTLE_HOLD=0` turns the hold off;
  `MOTHER3_WS_BATTLE_TRACE=1` logs every frame's layout and every latch's
  decision (`trace latch … hold= changed= redraw= list= can= sig=`).
- **Cursor above the screen (round 6, B2).** On a list's first entry the
  feather cursor (OBJ 16x16, priority 0) sits at y −6..−2 (it bobs): natively
  the screen top cuts it, and the layout moved only what the native picture
  had, so it showed cut under the black band ("as if a black bar were above
  it"). `hud()` sets `obj_overscan` = ty (the strip / box offset: the rows
  that can come into the output), so the top HUD sprites' rows above the
  screen are drawn where the strip / box region puts them: the feather is
  whole on every list (items, tools, PSI category column and PSI list, Goods)
  and in every column.
- **Cursor left of the screen (pause menus, round 15).** In the full menus
  the feather on a list's first column can go past the native left edge
  (Goods x 1, key items / Thief Tools x −4 and less): natively the screen's
  left edge cuts its tip, and with the brown background continuing into the
  margin the cut showed as a straight edge beside the panel. FullMenu sets
  `obj_overscan_left` (16 columns): HUD OBJ pixels at native x −16..−1 are
  captured and drawn where their region puts them, in the left margin for the
  panels at the default place. The strip's L arrow (x −3) is in the icon
  region at output x 0 and stays cut there, as natively (`penatest.py`:
  key items before/after, round13 `out\penatest_*`).

**Battle entry (field encounter).** cmd_init_battle → sub_08026508 sets
`gGame.mode` 8 and the transition type `gGame+0x595C` = 5 (0x0200B55C);
`field_encounter()` = `gEngineMode` ≤ 7, `gGame.mode` 8 or 9, type 5. The
greyscale (mode 8: palette fade of the BG palettes, OBJ stay in colour) and
the fade to black are palette effects, and the any-mode probe still verifies
the frozen field, so these frames author their margins from the probe like a
fade (`margins = &probe`) and open at once; the margins then follow every
palette step. HudView reports `none` (reason `encounter`): BG0 is the
overlay, part of the picture. **EncounterOverlay** continues the coloured
overlay (mode 9: BG0 screenblock 12, char block 2 tiles 0x380+, BLDCNT 0x1E41,
BLDALPHA 0x070C, a ROM map animation: archive 0x09B0CA54, patterns
0x080C2A90 {tiles, palette, first map, count}, frames per map 0x080C2A9C;
pattern = u8 0x020281E8, colour from the advantage: blue neutral, green the
player's, red the enemy's). It verifies that SB12 holds one of the pattern's
archive maps, takes the index from the transition counter (0x0200B562; map i
is requested at 0x1F + Σ dur and shown one frame later; after the last map the
index keeps counting), and for a pixel outside the native picture returns the
BG0 entry `0xD000 | (0x380 + (b & 0x3F)) | ((b & 0xC0) << 4)` of map
`k − STEP·(a+b)` (STEP {2,3,2}) at the cell 4a / 4b tiles inwards (a, b =
lattice steps beyond the map's columns / rows): the three patterns grow from
the centre on a 4-tile lattice, one lattice step every STEP maps. Before a
cell's start the pixel is see-through (the grey field). The compositor samples
the tiles, palette 13 and the blend live.

**Battle entry (story / boss battles).** Scripted battles run transition
type 6 on the same runner (sub_08013EB8: per-type init 0x08D2D39C, step
0x08D2D494, end 0x08D2D58C, counter gGame+0x5962; types 5 and 6 are the only
ones with the overlay): init sub_080148D4 (pattern 0 always, the colour from
the advantage like type 5), step sub_08015CEC. gGame.mode stays 1 (field), so
round 4's `field_encounter()` (gGame.mode 8/9, type 5) never matched it: the
margins showed the grey field without the overlay, and on frames where the
overlay covered whole native rows HudView read BG0 as a letterbox fill
(full-width blue bands over the native rows only). The greyscale starts on
its first frame and map i is requested at counter Σ dur[1..i] (type 5:
0x1F + Σ, after its 0x1E greyscale frames); fade at 0x50, end after 0x5A.
`field_encounter()` now also matches type 6 while the runner's flags
gGame+0x67C4 (0x0200C3C4) bits 6-7 are set (init to end; also set by type 5),
so HudView steps aside (`reason=encounter`) and EncounterOverlay continues
the overlay (`[mother3:encounter] overlay on reason=overlay-scripted`) with
the counter base 0. The field margins stay the live field (gGame.mode 1:
FieldView verified), following the greyscale and the fade.
**Late map writes** (round 14, room 623, chapter 2's Osohe battle): the game
writes each new overlay map once every 2 frames in its VBlank work, whose end
drifts against the picture (about every 8 frames it lands at lines 23-36:
`late commit rows=0..22..35 recomposed`). `prepare()` takes the map in VRAM at
the frame start, so on those frames the native picture showed the new map
from the write (the late commit repair brings it to the rows above) and the
margins the old one: margin durations 3,2,1,2 frames against the native 2,2,2,2,
a 1-frame margin state about every 8 frames (1-px seed lines appearing and
going). At VBlank (`margin_refresh_provider`) the map in VRAM is read again
(`refresh_shown`); while the maps still play (up to the one before the last:
the extrapolated tail is unchanged) a newer map replaces the frame's and the
margins are recomposed. `MOTHER3_WS_ENCOUNTER_TRACE=1` logs the map index per
frame and each refresh. What the audit still flags in the overlay's last
frames is the ROM pattern's own 1-map returns once the maps last 1 frame
(native law, also in rooms 25/27/36) and the deliberate tail.
**Return to the field:** the
battle's own fade to black is the battle screen; the field's first fade-in
frame opens the margins through the existing fade path.

`MOTHER3_WS_BATTLE=0` turns all of it off (pillarboxed battles and entry, as
before; also the automatic descriptions). Logs: `[mother3:battle] active|off reason=battle|battle-static|
battle-blank|… mode=… box_rows=… desc=… top_objs=… hp_boxes=… bottom_objs=… win=…
band=… rows=start..end bbg=… layers=(bit s: slot s) hud_bg=… effect_bg=…
effect_rows=…` on changes, `[mother3:encounter] overlay on|off reason=…
(overlay: type 5, overlay-scripted: type 6) pattern=… map=…`.

## Battle Memory ("Diário de Batalhas", round 15)

The user's design (sketch, 1920x1080 = 5x of 384x216; "a sketch, already
close to what I want"): a black bar across the output top with the START /
LUTAR! button (and TIME) at the left edge and the label at the right edge; a
brown block (the menus' #4A2921) down the left side with a 1-px black line at
its right edge, the list box on it; the enemy box at the right edge; and behind
everything the hovered enemy's own battle background, animated as in its
battle. The sketch's thick black frame around the boxes was a sketch artefact
(user): the boxes keep their native frame.

**Native screen.** Key item "Diário de Batalhas" (item 232) → menu 7
(`gSomeBlend.currentMenu` 0x0201A288; MenuState `menus[7]` 0x02018F08, +4
cursorPos), `gEngineMode` 9, DISPCNT 0x1640 (BG1 + BG2 + OBJ, BG0/BG3 off), no
window, no blend, black backdrop. BG2: the boxes and the label box (strip row
0: one filler over cols 0-17, label from col 18); BG1: the list text; OBJ:
START / LUTAR! (x 2, 32x16 ×2), TIME digits, the label glyphs, the enemy
(64x64), its description (16x16 glyphs), the feather, the ▼ arrow (8x8 at
y 155, cut by the screen bottom). List entries at 0x02019828 (4 bytes, u16
monster id); the hovered monster's BBG = `gMonsterData[m].battle_bg`.

**Detection** (`battle_memory_screen` + HudView): menu 7, mode 0, BG1+BG2
without BG3 (the menu id switches 2 frames before the screen; those frames show
the key-item list, DISPCNT 0x1E40), no window, no alpha. Closing (B): the menu
id goes to 0 two frames before the screen changes; the layout is held while
DISPCNT/BG1CNT/BG2CNT stay those of the last detected frame (≤ 6 frames).

**Layout** (`HudKind::BattleMemory`, `battle_memory_layout(W, H)`): bar
`min(29, 24 + (H − 160)/2)` rows; START group native [0,140)×[0,24) → +3 x,
centred in the bar; label [140,240)×[0,24) → right edge − 3; list
[0,112)×[24,160) → +2 x; enemy box [112,240)×[24,160) → right edge − 4; boxes
centred in the rows below the bar; brown block to 8 px inside the list box
(103 at 384). Every region moves; `obj_overscan_left` (the feather) and
`obj_overscan_bottom` 8 (the ▼ arrow, user report) complete the sprites the
native screen edges cut.

**Backdrop (engine, generic, opt-in).** `WsHudFrame::flags kWsHudBackdrop` +
`g_ws_hud_backdrop_provider(rgb, stride, W, H, left, top)`: the HUD composer
calls it once after the capture to paint the whole output, then draws every
region's HUD pixels over it (no native world stays). `ppu_hud_compose_tests`
(p3): backdrop + bottom overscan, full render and scanline.

**Battle background renderer** (`src/mother3_bbg_render.{h,cpp}`, host,
ROM only). SAR archive 0x09D1FB28 (`'sar '`, {u32 offset, u32 size}[] at +8):
a layer's tiles (`" gcc"`) and map (`" gb"`) are LZ77 (BIOS type 0x10) from
+0xC when headed with type 2, else raw (CCGHandle / BGHandle::init). VRAM as
the battle loads it: BG2 tiles at 0x4000 + 448 tiles, map 0xE800 (+448, palette
+3); BG3 tiles at 0x8000 + 192, map 0xE000 (+192, palette +5), slot 0 first
(BBG 2: slot 1's tiles overlap slot 0's past 0x8000, as in VRAM). Per frame,
per layer (slot 0 then 1): palette cyclers (every `period` calls, colours
first..last rotate left by 1, type 2 by n − 1 = right by 1), velocity mode 2
(angle from the current t, then t += step; `sub_08069594` = (a·b) bits 8..23),
the generator (bg_engine.md) then the accumulator steps. Measured: the palette a
battle frame shows is one cycler call behind its table (BBG 1 / 63). BG2 over
BG3, alpha EVA/EVB with the PPU's rounding and green bit, backdrop black; laid
out as the battle screen (native picture centred). A new hovered enemy starts
its background from its first frame.

**Validation.** `bbgdec.py` / `bbgcmp.py`: tiles, maps (constant +448/+192 and
palette +3/+5 on all 1024 entries) and palettes equal VRAM/PAL of forced-BBG
battles. `bbgpx.py`: the pixel pipeline (RAM scroll table + live PAL) equals
the native battle frame except OBJ/HUD. `bbgsync.py` (frame-synchronised: the
background's age n solved from RAM, `MOTHER3_BM_BBG_FRAME=n` freezes the
renderer at generation n): BBG 1 8 15 33 63 76 83 112 134 175 192 218 220
pixel-identical to their battles over the compared strip (cyclers of types 1-4,
mode-2 circles, one layer); 3 and 201 differ only under the battle's enemy /
message box. Films (`bmfilm.py`, `sheet.py`): open from the key items, scroll,
close — no native frame between.

**Background in step with the screen.** The cursor's entry changes in RAM a
frame before the screen shows it (the feather, the enemy sprite and its
description reach OAM/VRAM at the next VBlank); the background follows the
screen (`last_ram_monster_`), so all of them change on the same frame.

### Smooth navigation (round 15b, user)

Measured on hardware timing (`bmnav.py`, `counters` halt steps per frame):
moving the cursor costs 3 dropped frames (the enemy sprite is decompressed and
its description laid out), and a DOWN press inside them was lost; scrolling the
list showed it half drawn for 3-4 frames (6 when pressed during a redraw).

**CPU speed-up (engine, generic, opt-in).** `g_runtime_overclock` (runtime_arm.h):
while > 1, `runtime_tick` charges executed instructions 1/k of their cycles
(remainder carried); HALT pump chunks, DMA and devices keep real time. Like
skipping the boot intro it is a presentation choice, never on by default, never
an oracle setting. `battle_memory_overclock` sets 16 while gEngineMode 9 /
menu 7 (frame-start hook, any view size; `MOTHER3_BM_OVERCLOCK=n`, 0/1 off).
Result: a cursor move shows the new enemy on the next frame, no input lost.

**List text in one frame** (`src/mother3_menu_text_hooks.cpp`, research
(dev notes)). The menu text engine (T = 0x0201AEF8) queues a
redraw's strings, latches them at VBlank, and the translation patch's scheduler
(S = 0x02013040: period +2, phase +3, budget table +0x10; hooks at 0x080487FE /
0x0803E996 / 0x08048C78) renders at most 40 glyph cells per frame into a
40-slot pool (T+0x550, 0xCC a slot) that the VBlank handler (sub_0803E908)
DMAs to VRAM (two 0x60-byte rows: dst, dst + 0x400) with the BG1 map buffer
(0x02016878 → 0x0600E800, sub_0803EC28). Eight names = 115-130 cells = 3-4
render frames; overclocking cannot help (a count, not time) and the 40 cannot
grow (the pool). Seams ([[mod_function_hook]]): the text step sub_080487D4 and
an empty function as return pad (sub_08047748, menu 9's redraw stub, named
only by the redraw table). In menu 7 with the speed-up on, the hooked call runs
as usual (layout + phase 0), then the chain flushes the pool exactly like the
VBlank, advances the phase, runs sub_08048CE4 / sub_08048EF8 for each remaining
phase, flushes the last one and uploads the map buffer with sub_0803EC28; the
phase is left on the last one, so the VBlank and the next frame end the batch
as natively. The whole list appears on the frame that shows the new cursor
position. `MOTHER3_BM_TEXT=0`: off. Opening: the engine uploads the map buffer
itself two frames late, so the chain uploads it whenever it ran phases; the
list is complete on the menu's first frame (natively 4 empty frames, then a
half-drawn one).

**Closing (B).** The frame B is pressed on, the game re-lays BG1's rows at the
key-item list's 12-px pitch under the Battle Memory still shown (the names
squeezed together: 3 frames on the build before 15b, 1 with the speed-up;
menu id already 0, so not the chain). `hud_hold_provider` holds the last
complete picture on `battle-memory-closing` frames. The next frame the
key-item list's display (DISPCNT 0x1E40) comes on while BG2 still holds the
Battle Memory's strip (label box from column 18, the list's from 21 a frame
later) under the old label sprites: a mixed native frame that failed the
full-menu checks (`menu-strip`) and showed pillarboxed. Within
`kBattleMemoryHoldFrames` after the Battle Memory, a failed full-menu check
keeps the Battle Memory layout as `battle-memory-closing`, so the hold covers
it too: Battle Memory, held, then the full menu with its brown margins.

### START (LUTAR!) transition (round 15b)

sub_08055E00 (a blocking 90-frame loop of the pause-menu engine) shows the
field encounter's squares: same archive 0x09B0CA54 and tables (own copies at
0x080C714C / 0x080C7158), pattern rand % 3 at 0x020225D8, maps into BG0
screenblock 28 (char block 0 tile 0x380, palette 13), BLDCNT 0x1E41 / BLDALPHA
0x070C, then from loop step 0x50 a palette fade to black (all 32 palettes:
c·(31 − L) / 32, ten steps; the white channel reads 30, 27, ... 6).

**Effect layer over the HUD (engine, generic, opt-in).** `WsHudFrame::overlay_bg`
(bit n = BGn): the layer is never composed with the native picture; each
native row captures its pixels and blend registers (`HudCapture::overlay`), and
after the regions compose_hud draws it over the whole output in screen space,
alpha-blended over what the output shows (every pixel a second target).
Outside the native picture `g_ws_hud_overlay_provider(x, y, &color)` answers
(1 opaque, 0 transparent, −1 unknown = the native pixel reflected at the
edges). `ppu_hud_compose_tests` (r): both compositors, with and without the
provider, pixel-exact against the frame without the layer.

**Game side.** `battle_memory_screen` accepts BG0 + BLDCNT 0x1E41 with BG0 at
priority 0; HudView sets `overlay_bg` 1 (`battle-memory-transition`).
`EncounterOverlay::prepare_menu` follows the menu's copy (map 0xE000, pattern
0x020225D8; after the last map ((dur[count] − countdown 0x020225DB) & 0xFF) − 1
frames have passed, one lattice step each), and `BattleMemoryView::overlay_pixel`
decodes its lattice tile beyond the screen: the squares grow from the centre
into the margins like in a field encounter. The fade: the level is what PAL
made of the channels that were 31 on the last frame before the transition;
the backdrop (bar, brown block, battle background) is scaled by it (5-bit
channels), on the same frame as the boxes (checked per frame).

## Death screen ("Tentar novamente?")

Sources: `GameOverView` in `src/mother3_battle_view.{h,cpp}`, wiring in
`src/mother3_view_glue.cpp`. No engine change. Research and validation:
(dev notes).

**What the game does.** Measured on the worm battle lost
(`bs15_worm_screen_shake.state` + MASH, frames counted from the load; the
user's `slot9_battle` reaches the same screen). The battle ends in `gEngineMode` 8 ("Flint se feriu
e desmaiou…", "A batalha foi perdida…"); from f185 the BG and OBJ palettes
fade to dark red and black (f215). The display and scroll signature of the
battle hold to the end, so BattleView keeps those frames and its band and HUD
layout follow the fade (palettes are sampled live): nothing to add there.
At f217 DMA0 stops (BattleView's `battle-static` scene since the battle2
round, before it `dma0`, pillarbox; the picture is black either way) and at
f221 the death screen starts, still `gEngineMode` 8:

| Layer | Setup | Content |
|---|---|---|
| BG3 | 0x1F43: prio 3, SB 31, CB 0, 4bpp | black tile 0xA0 (index 1, palette 2 = 0x0000) everywhere; map cols 11–18 (x 88–151) rows 0–10 the beam (tiles 0x81–0x84 and their h-flips: a horizontal gradient, every tile row identical), rows 11–15 the light circle |
| BG2 | 0x1E42: prio 2, SB 30 | transparent (0x80) except the beam's tint: cols 11–18 rows 0–13 (0x89/0x8A, vertically uniform) and its rounded end (rows 14–15) |
| BG1 | 0x1D49: prio 1, SB 29, CB 2 | empty (entry 0) |
| OBJ | | the fallen character (32x16 at (96, 100), prio 3), "Tentar novamente? ▸Sim  Não" (16x16 glyphs at y 134 and 146, palette 14) and the cursor |

DISPCNT 0x1E40 (no windows), scroll 0, MOSAIC 0 (the BGCNT mosaic bits are
set without effect), no HBlank DMA, BLDCNT 0x1844 (BG2 over BG3 + OBJ), PAL[0]
black. Every effect is the palette or BLDALPHA: the fade-in (f230–250, a step
every 4 frames), the beam's palette cycling while the question is shown
(rewritten mid-frame on some frames: a horizontal step in the beam at the line
the write lands on, e.g. native row 47 at f300, in the 240x160 picture too), "Sim" (the
menu takes input from about f342): BLDALPHA 0x0C00 → 0x1010 in 16 steps
(f365–421: the tint lights the beam), the character stands up (f540–560),
the fade-out (f783–900), then `gEngineMode` 4 and room 249 fades in (f909).
"Não" (RIGHT, then A): the question and the beam fade out by palette and the
title screen (`gEngineMode` 10) follows 206 frames after the load of
`m2_f0300`.

**Before (7623f9b).** BattleView's signature fails (`windows`), so the screen
was pillarboxed: at 384x216 the beam started at output row 28 under 28 black
rows (669 of its 681 frames differ there from native row 0; the other 12 are
black). The side margins were black like the screen.

**GameOverView** (frame-start hook; fails closed to the pillarbox). Active
when `gEngineMode` is 8, BattleView did not take the frame, `DISPCNT & 0xFF87
== 0x1E00` (BG1–3 + OBJ, BG0 off, no windows, mode 0, no forced blank),
BG1/2/3CNT are exactly 0x1D49/0x1E42/0x1F43, MOSAIC 0, BG1–3 scroll 0, no DMA
channel armed for HBlank, and every native edge tile of BG1–3 is uniform along
the axis it is continued: the 30 tiles of map rows 0 and 19 vertically (all 8
pixel rows identical), the 20 tiles of map cols 0 and 29 horizontally (each
pixel row one index); the corner tiles are both, i.e. solid. Then
`g_ws_pillarbox = 0` and the tilemap provider answers every BG1–3 sample
outside the native picture with the map entry of the native edge pixel nearest
to it (clamp x to 0..239, y to 0..159; entries snapshotted at frame start).
The compositor picks the pixel inside that tile from the output position, which
lands on the tile's uniform axis, and applies the live palette, BLDALPHA and
the line's registers, so every continued pixel is exactly the colour of that
native edge pixel on every frame: the beam (BG2 tint over BG3, rows 0–87
natively uniform) runs up to output row 0 at every fade and brightness step,
and the band above is composed at scanline 0 with row 0's palette (a
mid-frame palette write does not tear it differently from row 0). Everything
else is the screen's own black (BG3 tile 0xA0). Native pixels are never
replaced (no `native_stale` rows), hardware OBJ stays clipped to the native
picture (the character and the question are inside it), the HUD layout
declines (`gEngineMode` 8 without BattleView) and the native picture keeps
the default (centred) split, so the beam, the character and the question stay
centred.

At 384x216 the beam runs over output rows 0–115 at columns 160–223; at H = 160
(569x160, 284x160) there are no extra rows and the edges are black, so those
outputs are byte-identical to before (no longer pillarboxed, same pixels).

`MOTHER3_WS_GAMEOVER=0` turns it off (pillarboxed, as before); it does not
depend on `MOTHER3_WS_BATTLE`. Log: `[mother3:gameover] active|off reason=…
frame=… dispcnt=… bld=… beam=x0..x1 fail=bgN@px view=…` when it switches, and
when a check deeper than "not this screen" fails (`bgcnt`, `mosaic`, `scroll`,
`hblank-dma`, `tile-range`, `top-edge`/`bottom-edge`/`left-edge`/`right-edge`
with the BG and the native column/row of the tile). `beam=` is the native
column range where BG3's top edge differs from its corner (88..151).

## Late frame commit (top rows recomposed at VBlank)

MOTHER 3 does its per-frame VBlank work in the main loop after
`VBlankIntrWait`, not in the interrupt: the field's `sub_08005C4C` (shadow
registers to IO in `sub_08005FB4`, then OAM, the BG tilemap ring and the
palette by DMA3 in `sub_080061CC`), the title logo's `sub_08056C8C` (OAM, the
logo tiles by CpuSet, maps, palette). After a frame whose logic ran long
(the intro tour's camera pans, the logo dissolve) that work ends during the
first visible lines. Measured with the MMIO capture (`tools\mmio5.py`):
user slot3, register commit at line 10-13, tilemap DMA at 11-15, palette at
19; slot5 frame 48, the logo's new tile set copied until line 33. Those rows
are composed with the previous frame's scroll and tiles:

- **Logo (user report F2):** native row 0 showed the first bytes of the old
  tile behind the new blank tile (the map switched from tile 1 to 0x61 before
  tile 0x61 was overwritten): a dotted line above the logo for one frame, at
  240x160 too.
- **Intro tour (user report, slots 2-4):** natively the torn rows are under the
  16-row cutscene letterbox, which the HUD layout moves to the output edge, so
  the world it shows there tore; and the rows above the native picture are
  composed at scanline 0 with the old registers, so they lagged one frame
  behind the picture (the scenery above jumped back and forth by a pixel).
  `tools\motion.py` (shift of the native picture vs each margin band per
  frame): 20 lagging frames in slot3's 700, 16 in slot2's, 0 now.

Engine (generic, opt-in, expanded rendering only):
`gba::g_ws_late_commit_provider(const WsVisibleDma*, int)`. GbaIo reports
every immediate DMA (`note_visible_dma`, with VCOUNT) and every HBlank-timed
DMA (`note_hblank_dma`); the scanline compositor keeps the IO each native row
was composed with. At VBlank start, before the latch
(`GbaPpu::repair_late_commit`), the provider sees the immediate DMAs of
visible lines 0..159 and may return k: native rows 0..k-1 and the rows above
the native picture are composed again with row k's registers and the current
VRAM/OAM/palette, through the same row path (HUD capture, window
continuation, margin providers). Refused and logged
(`[gbarecomp:ws] late commit frame=… rows=0..k-1 refused: …`) when row k is
not mode 0 or in forced blank, the rows were not all composed this frame
(state load), an HBlank DMA ran (per-line registers), or the commit changed
the frame's layout (`refused: layout`, `GbaPpu::late_commit_layout_kept`):
row k's DISPCNT, a BGxCNT, the window registers, MOSAIC, BLDCNT or the scroll
of a HUD layer (`WsHudFrame::bg_mask`) differs from row 0's. The HUD layout,
the window continuation and the margins were decided with row 0's registers;
recomposing rows 0..k-1 with another layer set under that layout drew, for
one frame, the cutscene letterbox bar BG0 turned on at row k across native
rows 0-6 in the middle of the output (verifier finding after the round 6
integration: `D_r9_door` frames 301 and 421, `user_state3` frame 241; such a
frame now shows as without the repair). Only world-layer scroll and memory
are brought in. At 240x160 nothing is asked or changed.

**A commit that only turns layers on** (round 14,
`GbaPpu::late_commit_added_layers` / `recompose_without_layers`): row k's
DISPCNT sets BG enable bits row 0's does not and differs in nothing else. A
dialogue window or a cutscene letterbox opening on such a frame (room 36,
chapter 3, a talk: BG0 off at line 0, the commit at line ~10, palette at 35)
had no HUD layout (decided at line 0 with BG0 off), so the bottom bar rows
drawn after the commit went through FieldView's subtitle-strip fallback
(`FieldView::strip_row`): a full-width black band at native rows 148-159 with
the field below it in the margin, for one frame, before the next frame's
dialogue layout put the bars at the output edges. Now every native row that
shows an added layer (and the rows below the native picture) is recomposed
with its own recorded registers minus the added layers: the layer appears on
the next frame, with the layout of a frame that has it from row 0. Log:
`late commit frame=… rows=0..k-1 layers NNN left out`.

**Margins refreshed after the commit** (round 14,
`gba::g_ws_margin_refresh_provider`): asked right after rows were recomposed;
nonzero = the game's margin state for the frame changed with what the commit
wrote, and the margins of rows k..159 (each with its own registers, its native
pixels kept as drawn) and the rows below the native picture are composed
again. MOTHER 3 (`margin_refresh_provider`): the battle entry's overlay map
(`EncounterOverlay::refresh_shown`, see "Battle entry").

MOTHER 3 (`late_commit_provider`, `mother3_view_glue.cpp`): k = 1 + the line
of the last full-palette DMA (1 KB to 0x05000000, the last step of both
routines) that ran before line 64 (below the dialogue split at 79), any
engine mode except battle (8; BattleView has its own VBlank work and seams).
`MOTHER3_WS_LATE_COMMIT=0` turns it off. Measured on the logo: 7 dissolve
steps recomposed (rows 0..2 to 0..48); intro tour: rows 0..0 to 0..36.

## FieldView (BG1–BG3)

The game keeps, per layer, a 32x22-tile window whose top-left corner is metatile
(mtX, mtY). HOFS and VOFS hold the fine scroll. The camera lock works like this:

1. For mtX/mtY ±1 (and a negative reading of the scroll when it is ≥ 128), predict
   the entry of every native tile from the room map and the metatile table. That
   is 31x21 probes per layer.
2. Compare each prediction with the VRAM screenblock at the displayed scroll.
3. Accept the result only under these rules:
   - **Unique**: one best origin, which beats every other origin by at least
     max(4, compared/16) mismatches.
   - **Exact**: 0 mismatches. While animated-cell slots are live
     (`gGame+0x5D60` / `+0x6170`, slot `+0x14` bit 0), up to compared/32
     mismatches are allowed, because those cells are written only to the window.
   - **Tied or weak layer** (for example an almost empty roof layer): take the
     origin of a uniquely locked sibling layer with an identical camera state.
     Otherwise an exact 0-mismatch tie is broken by the EWRAM camera, and any
     other case fails closed.
   - **Unique but wrong** (round 5): a layer whose own unique origin does not
     verify (more mismatches than allowed) takes the sibling's origin instead
     when its own compared probes verify there. Reggie's cabin (slot7, room
     119): BG2, the lamp's light (map 512x256 under the 512x512 room, same
     camera state as BG3), near the bottom of its map compares only 465 of 651
     probes at the true origin (0 mismatched, under the 3/4 coverage rule), and
     the only "covered" candidates were one metatile up (67, 121, 121
     mismatched): the one with 67 was unique by a margin of 54, so every frame
     with the camera below y 136 failed `tile-mismatch` and the margins were
     black (user report round 5).
   - **Unstreamed probes:** a probe less than one metatile beyond the game's
     32x22-tile window (hardware px [0,256) x [0,176) from the window's
     top-left) is not compared. A screen shake pushes the fine scroll past the
     window (room 14 cutscene, user_state4 frames 17708/17712: the camera
     shakes 1 px left of the window's first metatile, so the probe column at
     screen x 0 reads hardware x 255, the never-streamed wrap-around, which
     natively shows stale VRAM in the leftmost screen column); before, BG3
     failed 17 of those 21 probes, the lock failed and the margins
     went black for 9 frames (2 failing frames + the 4-frame re-open
     hysteresis, twice). With the fine scroll inside one metatile (every
     non-shake frame) every probe is inside the window, so nothing else
     changes. `[mother3:view] unstreamed probes ...` logs the count when it
     changes.

**Screen shake (K2).** Two things made parts of the scenery flicker on every
shake step:

- *Stale native edges.* The native picture's columns (rows) that a shake
  pushes outside the streamed window show ring entries 256 px (176 px) away:
  on the GBA a line at the screen edge, in the expanded view a seam inside the
  picture (slot3, Thomas bumps into Flint's door, room 1: the left column on
  every shake step to the left; room 207: up to 3 columns on either side).
  `FieldView::native_stale` reports them per native row and layer (window
  fine scroll `hs`/`vs` of the row: left `-hs`, right `hs + 240 - 256`, a
  whole row outside `[0, 176)`), and the engine's opt-in
  `gba::g_ws_native_stale_provider` samples them through the tilemap provider
  like margin pixels: they take the room map. Only a replacement changes a
  pixel, never beyond the layer's map (no edge filler inside the picture),
  and nothing changes on a frame whose fine scroll is inside the window.
- *Mid-frame scroll writes.* On a long frame the game writes the next shake
  step (and the palette fade step) in the middle of the visible frame
  (measured: room 207, native row ~23). The margin tables belong to the
  registers at the frame-start hook while the PPU samples each pixel with the
  live HOFS/VOFS of its scanline, so every margin row below that line mixed
  the old tile grid with the new fine scroll (torn slivers of trees beside
  the picture). `FieldView::row_shift` now applies the live registers' world
  shift to the lookup: the register delta, or the delta ±16 on an axis where
  the game also moved its window by a metatile, whichever matches the row's
  own VRAM entries (ties: an earlier row's choice, else the plain delta; a
  different shift must match clearly better), once per scanline and layer.
  The tables carry 2 tiles (16 px) of slack around the view for it.

**Layer classes** (`FieldView::lock` pass 2b, logged as
`[mother3:view] layers bg1=… bg2=… bg3=… main=bgN` when they change):

- **room**: the layer locks, uniquely or through a sibling that has the camera
  layer's exact state (mtX, mtY, pos, offsets, HOFS/VOFS). A candidate with
  less than 3/4 of the native screen inside the layer's own map no longer makes
  the frame fail (`probe-coverage`); it is taken through such a sibling when
  its compared probes agree there. Flint's house at night (room 101): BG1 is a
  512x256 alpha-blended layer over the 512x512 room with the camera layer's
  state; near the door 248 of its 651 probes are beyond its map (VRAM shows
  entry 0 there), so the margins went black (B13). Margins from its map;
  beyond it, see-through.
- **wrap**: a layer that does NOT share the camera layer's state (autoscrolled
  weather, screen-fixed effects) and whose whole 256x256 map is resident in its
  32x32 screenblock (`ring_resident`: all 1024 entries equal the map, cell
  (mx, my) at ring tile (2mx & 31, 2my & 31)). The tile provider returns
  `kWsTilemapKeepWrapped`: the margins sample the hardware ring at
  `(x + HOFS) & 255`, `(y + VOFS) & 255`, the exact periodic continuation of
  what the native picture shows. The rain of rooms 1 and 2 is such a layer
  (BG1, 16x16 metatiles, layer state `+0x35` 0x41 shown / 0x40 hidden, `posY`
  autoscrolled, `HOFS` 0, alpha-blended 9/9 over BG2/BG3/OBJ): locked like a
  room map before, its repetitive pattern verified only by chance
  (`weak-unique` / `ambiguous-origin` / `tile-mismatch` on most frames), so
  the margins were black, opened for a frame now and then, and the placement
  alternated hold/track (B8–B11). A screen-fixed overlay stays screen-fixed:
  its margins move with the native picture, as the native picture does.
  **Weather textures** (`texture_ring`, user report after 1ed435b: in slot5's
  Boney scene the rain stayed in the centre). The rain of room 204 (Boney
  running along the cliff) is BG2, a 512x256 map that loops on both axes
  (`bg_flags` `c1 03`), alpha-blended over BG1/BG3/OBJ (BLDCNT 0x1A44,
  BLDALPHA 0x060C), drawn from 2 metatiles only (0x1410: the streak tile
  0x5012 in its lower-left quadrant; 0x0300: empty). It is autoscrolled
  (about +3.1 / −2.2 px per frame); its window is streamed window-relative
  horizontally (the whole ring is rewritten when the window moves: ring
  column 0 = the window's first metatile) and world-relative vertically
  (VOFS 188 at mtY 11), so neither the room lock (fine scroll outside one
  metatile) nor `ring_resident` (map wider than 256) takes it, and it was
  `drop` (absent from the margins). A layer with its own camera that is a
  translucent first target, loops on both axes, whose map uses at most 4
  distinct metatiles and whose 1024 ring entries are all among their tiles
  (nothing stale or foreign can reach the margins) is now **wrap** too: the
  margins show the layer's own texture 256 px away, moving exactly with the
  native picture (when the window moves by a metatile, the ring and HOFS
  change together). For a texture of a few metatiles the 256-px period is
  not visible. Checked before the layer's own lock (as `ring_resident`), so
  it never flips between two continuations. `MOTHER3_WS_TEXTURE_WRAP=0`
  drops such a layer as before.
- **drop**: a layer that cannot be continued but is a translucent effect layer
  (alpha-blend first target, BLDCNT effect 1): absent from the margins, which
  show the world under it instead of black.
- Anything else (an opaque layer that neither locks nor wraps) fails the frame
  closed with its reason, as before. Without an enabled camera layer every
  enabled BG must lock (as before).

Margin tiles are then decoded with the same metatile rules (quadrant order read
from ROM `0x08D2D310`). Looping layers and rooms wrap modulo the room size.

**Room edges:** the camera never shows the area beyond a non-looping map at 240,
so there is no authentic content to continue. For the margin tables only (never
for the camera lock), `Layer::enable_edge_fill` checks each map edge of each
layer: if every cell on that edge draws the same 2x2 tiles (compared decoded,
so the empty record 0 with different palette bits counts as the same), that
cell continues beyond the edge (corners need both edges to agree). Otherwise
the cell returns *no entry* and is see-through to the lower layers or the
backdrop (PAL[0]). Measured (`work\world1\fx_edges.py`): room 103's BG2 edges
are all cell 0x400 (the dark grey filler); its BG3 left/top edges mix 0x400 and
0x1800 (record 0 of set 0 with other palette bits), the right/bottom ones are
uniform. At 569 rooms 103 and 141 show 0 black columns. The yard (room 21) has
mixed edges on every layer except the top, so it is not extended there (it is
larger than every view anyway).

**Screen-fixed overlays** (margin tables only, `Layer::enable_screen_continuation`):
the scroll type of each layer and axis is in its `bg_flags` (`gGame+0x1C+4i`:
byte 0 bits 6-7 horizontal, byte 1 bits 0-1 vertical), as `sub_08017F90`
passes it to `sub_0801856C`: 0 follows the camera 1:1 (+ autoscroll), 1 does
not follow it at all, 2 parallax (move × signed byte 2/3 >> 4 + autoscroll), 3
callback (handled as looping). On a type-1 axis of a layer that is not the
camera layer the native picture always shows the same part of the map, so the
map beyond that edge is never authored content. Measured in the burning house
(rooms 341 and 340, user bug S5a): the smoke is BG1, map 512x256, `bg_flags`
`c1 01 f6 00` (horizontal callback/looping, vertical type 1), alpha-blended
9/9 over BG2/BG3/OBJ. While the camera walked y 5..31 its posY and VOFS stayed
0 (fixed to the screen vertically); horizontally it moved +10/16 px per frame
plus 14/16 of the camera's move. The rows above native row 0 (up to 28 at
384x216) had no map, so every cloud touching the top of the screen ended in a
straight cut. Such an edge, unless it is a uniform filler (edge fill above), is
now continued by mirroring the layer's own tiles about it (tile row −1 = row 0
V-flipped, −2 = row 1, …; columns likewise with H-flip): seamless at the
native edge by construction. A periodic wrap (rows 231..255 above row 0) was
tried and rejected: on this map it meets row 0 with straight cuts. The lock
never uses the continuation, and axes of type 0/2/3 are unchanged.

BG0 (text, menus) is not continued from a map. The exception is a native
scanline that BG0 covers edge to edge with opaque pixels: the cutscene letterbox
bars and subtitle strip. That scanline repeats its uniform interior tile into
both margins (tile columns 1..28 must be one entry; the edge tiles were repeated
before, which drew a dotted 1-px line every 8 px from a box edge tile). This is
only a fallback for BG0 layouts the HUD layout does not recognise: on a HUD
frame BG0 is a HUD layer and is never sampled outside the native picture.
Dialogue boxes and HUDs (any transparent pixel on the line) stay native-only. Windows active, 8bpp, active
mosaic, or a BG1–3 drawn above BG0 disable this. The check runs **per scanline
at render time from the live registers**, because the game moves the bottom bar
with a mid-frame BG0 change. Frame-start IO put the margin bar 12 rows away from
the native one. Extra rows above and below 160 do not get the bars (zoom-out
cutscenes show the field above and below them).

Extra rows above and below 160 use the same tables, which are sized for 576x864.

## ObjectView (NPCs / objects in the margins)

- **Actors** are 25 slots of 0xD0 bytes at 0x0200C3C8. They are drawn under the
  same conditions as the guest draw loops (`sub_08030810`, `sub_08030A00`),
  minus the cull. That covers party slots 0–4, NPCs `5..5+gGame[0x8370]`,
  `bc&3==3`, blink phase, and the alternate-path flags.
- **Visible actors** (not culled): their hardware OAM pieces are bound by VRAM
  slot tile range and palette. The parts that fall outside the native rectangle
  are decoded from VRAM exactly as the PPU would decode them.
- **Visible but not in the displayed OAM yet:** RAM (the culled flag included)
  leads the displayed OAM by one frame. On the frame an actor stops being
  culled, its hardware entries reach the screen one frame later, so every NPC
  that walked (or was scrolled) from the margins into the native picture
  vanished from the margins for exactly one frame (measured in slot6, room 11:
  obj12 `c8` cleared at f7, OAM entries from f8; obj5/7/11 the same on their
  transitions). Such an actor is drawn from the frame record the guest has just
  emitted (`+0x1C`, sheet `+0x20`; it must be a frame of the current animation
  for the guest counter or up to 4 steps before), only while none of its
  pieces reaches the native rect (the native picture shows nothing of it on
  that frame either). The next frame's bound copy is the same picture 1 px
  further (348/348, 663/663, 314/314 px). Without a usable record (round 14:
  `+0x1C` still 0, or not a frame of the current animation) it is drawn from
  its animation like a culled actor (`rom_frame`) under the same condition:
  room 453's Clayman rising in the machine's top chamber vanished from the
  top margin for one frame when its anchor entered the native rect while all
  of it was still above (253 px, the native picture with the chamber inside
  shows it on that frame).
- **Binding kept through a re-initialised actor** (round 14): on the frame a
  script step starts, an actor's RAM can read frame record 0 and palette 0
  while the displayed OAM still shows it as on the frame before (room 838:
  the hippo, palette 7, tiles 0x90+); it did not bind, the late path skipped
  it (its head straddled the native bottom) and its margin rows were lost for
  that frame. An actor without a frame record that was bound on the frame
  before binds with that frame's tile range and palette (`last_bind_`).
- **Sprites with their own cull box** (`sub_08035600`): 0x027 (anim 0x44),
  0x0A8, 0x0D9, 0x1D3, 0x1E0 get a box other than the default one of
  `sub_080357D0` (feet x ± w/2, feet y − h .. feet y; 0x1DC/0x1DF are never
  culled). The box only decides when the guest calls the actor on screen; the
  emitter is chosen by flags, not by sprite. Culled actors of these sprites are
  drawn like any other. Exception: 0x0A8 (culled once the feet are more than 48
  below the bottom) and 0x1D3/0x1E0 (a box 40 px shorter below the bottom) can
  be culled while the default box is still on the native camera; on such a
  frame they stay native (`special-cull`), since the margin copy would be cut
  at the native edge. 0x027's and 0x0D9's boxes cover every on-screen row of the
  default box whenever their branch is taken. Those branches use the
  non-wrapping test even in looping rooms, so there they stay native. Before,
  all of these stayed native while culled; 0x027 is a common villager (the man
  in the forest and the man by the bed: user bugs B1/S4, S6), who popped in at
  the native edge.
- **Culled actors**:
  - Position: the current RAM position, `((x+_4)>>4) - spriteCam + shake`.
  - Frame: chosen by a host replica of the guest animator (`sub_08035C64` bank,
    `sub_080318A4` sequence, `sub_08032B34` stepping). The guest steps the
    animation counter only for drawn actors, so the host steps it while the actor
    is culled, and adopts the guest's counter whenever the guest changes it or the
    animation.
  - Pixels: 4bpp from the ROM sprite sheet (`+0x24`, or bank sheet tables).
  - Palette: live OBJ palette `+0x8A`.
  - Priority: `+0xB9` / `+0xBA` split at `gUnknown_02001008`, shadow `+0xB8`,
    **as `sub_080359DC` will compute them**, not as stored. The guest stores
    them only right before it draws an actor (only for actors that pass the
    cull test): `3 - layer` (`+0xBD` bits 3-4), lowered by the attribute of the
    16x16 map cell under the feet (map layer `gUnknown_08D2E114[layer]`, cells
    at `gGame+0x5C`, records at `gGame+0x4088`, kind = bits 13-15: 1 both −1,
    2 head −1, 3 both = 1, 4 head = 1, floor 1). A never-drawn actor still
    holds the allocation default 3, so in rooms whose ground is a priority-2 BG
    (room 193, Hinawa's grave; rooms 8 and 9) its margin copy sat behind the
    ground and popped in once it had entered the native picture (user bugs
    B1/B17). Script-fixed priorities (`sub_0802F2CC` sets `+0xC7` bit0, which
    makes `sub_080359DC` return early) keep the stored values. Verified: the
    replica equals the stored values of every actor the guest has just drawn
    (1580 of 1583 samples in rooms 1, 2, 8, 9 and 193; the 3 others are the
    first frame of a room, before the guest's first draw).
- **OAM↔camera phase:** the OAM on screen was built with the camera that the
  displayed BG shows. With a verified lock the phase is always
  `spriteCam - main-layer BG origin`, so a culled actor is drawn at
  `RAM position - BG origin`, exactly on its map spot. Votes from bound visible
  actors are only a diagnostic (`agree` count) and the fallback without a
  lock: each vote carries its actor's own RAM-vs-OAM step (the frame-start hook
  runs after VBlank, when the guest has begun the next frame), and letting the
  player's votes override the lock made every margin NPC, shadow and gift box
  tremble by 1-2 px while Lucas walked (prologue, Claus and the Dragos: 50
  visible steps in 366 frames, now 0).
- **Scene staging (`kStaging`):** a script-parked actor that natively waits
  off-screen and is moved by its event script before the camera can show it
  would teleport in the margins. For an entry of the table, a culled actor that
  still holds the exact parked values (room, sprite, position, sub-offsets,
  direction, animation) is drawn at the place/pose the script gives it; shadow
  and depth follow. The entry stops matching on the frame the script writes
  those values itself, so nothing changes on screen then. Room 14 (prologue):
  event 0x091C57F0 `cmd_5B(Claus, 320, 272)` + `set_member_sprite(Claus, 4)` /
  `(baby Drago, 3)`, triggered by the x=127 barrier (the native camera never
  passes x=7 before it): Claus (sprite 0x005) 4864,4592 anim 0 → 5248,4480
  anim 4 (facing up beside the Dragos), baby Drago (0x073) anim 0 → 3. Guest
  memory is never written.
- **Margin actor continuity** (started in script mode, `gGame.mode` 1, or on
  the frame it ends; an override in progress outlives it): natively a
  cutscene actor that walks out of the picture and stops, or that the script
  moves between two off-screen spots, is never seen doing it; the margins
  showed both (user bugs S1a, S1b, S3). Generic, per actor, from the actor
  array (and, for scripted entrances, the cutscene thread's upcoming
  commands) only (no per-scene table):
  - *Natively seen* = an opaque pixel of the actor's real pieces (bound
    hardware pieces, the ROM pieces of a culled actor, or the late-OAM frame
    of a visible actor not in the displayed OAM yet; body or shadow) in
    the native rect on a row BG0 does not cover. BG0 covers a row when it is
    opaque across all 240 columns above the actor (BG0 priority < OBJ
    priority): the dialogue window and the cutscene letterbox, whose box
    (native rows 124-159) hides everything under it natively while the HUD
    layout shows the world there. Rows below the dialogue split use the PT-BR
    handler's BG0VOFS bands; a row whose scroll is not known at frame start
    counts as uncovered (conservative). The bands also apply when the frame
    start catches the split unarmed or armed at another line while BG0 holds
    the dialogue window's map: the HUD view's case (b), shared through
    `hud_dialogue_window_map`; the native frame still splits at line 80.
    After a long frame the hook sees DISPSTAT 0xB428 (compare 180) on every
    other frame of the chapter-1 forest explosion (slot3, counter 1223 on,
    about 120 frames): the letterbox box rows read as unknown, a gone boar
    standing under the box counted as natively seen and came back (user bug
    K1). Now those rows are covered like on the frames between.
  - *Exit continuation:* a straight run (>= 12 frames of one step, >= 32 px)
    during which the actor was seen, ending in a stop where it is unseen,
    inside the output, with the run leading out of the native rect (its box
    overlap shrinks to nothing within 32 frames). The copy keeps the run's
    step and walk/run animation until it has left the output, then stays
    hidden there. Released when the guest moves the actor (a step along the
    run once the copy is no more than 2 steps ahead of it: nothing to do; a
    copy further ahead keeps walking ahead and the actor follows it unseen;
    any other step: the copy walks back to meet it), when it is natively
    seen, when the script ends with the actor outside the output, on a room
    change or a state load. Also when the script puts the actor out of the
    output while the copy walks (a jump, *warped*): natively nothing shows
    either way, so the copy walks on until it has left the output, whatever
    the actor does out of the output (released only when it is seen or back
    in the output; also after the copy has left the output: the actor is
    somewhere else, and is drawn there once the camera brings it into the
    output).
  - *Screen pace and dash* (`exit_step`, user report after 1ed435b, slot1
    room 17: Boney runs left out of the picture, stops in the margin and is
    put elsewhere; his warped copy walked on at his 2 px per frame while the
    script panned the camera left at the same speed, so for ~150 frames it
    stood still on the screen in one pose, sliding through the trees). An exit
    copy now moves on the SCREEN at least at its own pace (the camera's
    motion over its last frames is added along the run), and a run
    (animation group 24, 24-31, faster than 1 px per frame) that the camera
    follows (panning along the run at half its pace or more: natively the
    copy would crawl across the screen) dashes off: its screen pace grows by
    0.5 px per frame each frame up to 6 px per frame, its animation stepped
    up to 3 times per frame with it; once started (`Track::dash`) the dash
    goes on until the copy has left. The copy's animation keeps stepping at
    the run's own speed (`+0x8E` recorded during the run) when the actor's
    animation is stopped. A walk, and a run under a still camera, keep their
    pace (round 5 verifier: dashing every run made calm walk-offs zip out of
    the margins: Flint's 1 px per frame walk in Claus's exit scene, anim 26
    like Boney's run; Claus leaving Lucas behind on the Drago plateau).
    Measured: Boney's copy runs at its own pace until the camera pans after
    the warp, then dashes and leaves the output 15 frames after the warp
    (the first dash build: 9; before: ~155); the gone actor is then drawn at
    its new spot when the camera brings it into the output (frame 569, as
    before). `MOTHER3_WS_EXIT_DASH=0` restores the old pace.
  - *Vanish* (user report after 1ed435b, slot5 room 88: Boney, running right
    at 2 px per frame, is hidden by the script, `+0xBC & 3` 3 -> 2, at
    376,1023, 27 px right of the native picture, and vanished there). A
    hidden actor (OBJ palette set) whose exit copy is walking, or whose own
    straight run (>= 12 frames, walk/run animation, script mode) was shown
    in the margins natively unseen, is listed where it is (`Actor::vanish`,
    drawn only as its copy); a run that leads out of the output without
    ever being natively seen continues as an exit copy from where it was
    drawn last (screen pace and dash as above), never released by what the
    hidden actor does, until it has left the output (gone). Measured: Boney
    runs off the right edge in 12 frames.
  - *Copy priority:* the copy takes the priority of the map cell under its
    own feet (the culled-priority replica), also when the script fixed the
    actor's priority (`sub_0802F2CC`, `+0xC7` bit0): the fixed value belongs
    to the scripted walk, which ended where the copy took over. *Leaving:* an
    actor with a fixed priority whose run is the one an exit would carry on
    (script mode, run >= 12 frames and 32 px, seen in the run, in the output,
    box across the native edge with a shrinking overlap or already out and
    never heading back into the natively seen area) gets the map priority on
    its margin pixels too (its native pixels stay the hardware's), so it does
    not change depth at the hand-over. User bug K3 (slot3, room 207): the
    script runs a Pigmask left with a fixed priority 2 (stored 2/2/2 from
    counter 996); the map gives 3 behind the tree at the left edge, so he
    crossed the foliage in front of it while the moose and the other Pigmask
    (map priority) passed behind. A converge copy hands back to the real
    actor, so it keeps a fixed priority.
  - *Warped away while walking:* an actor that walks straight in the margins
    (shown, natively unseen, run >= 12 frames, walk/run animation) and is put
    out of the output by a jump (the script parks or despawns it) continues
    as an exit copy from where it was, with the run's step and animation,
    when that way never becomes natively seen before it leaves the output
    (within 600 frames). User bug K8 (slot5, room 17): a villager walking
    left at 1 px per frame in the left margin was moved 365 px away (out of
    the output) at x=88 of the output and vanished there; now he walks off
    the left edge (95 frames).
  - *Gone:* once the exit copy has left the output, the actor stays out of
    view in any `gGame.mode` (the cutscene ends, the player gets control),
    through lag frames, frames the guest does not draw it (blink, inactive:
    kept if it comes back on the same spot) and frames it cannot be placed
    (no pieces, phase unknown), until it is natively seen (the game shows it
    again), walks toward the native picture (its step, continued, reaches the
    natively seen area within 240 frames: the copy walks back in from where
    it left to meet it), is put elsewhere by a jump (the script re-stages it:
    drawn like any actor from then on), changes sprite or the room changes.
    Walks that stay out of the native picture keep it gone. Before (user bug
    A, after the cockroach battle; slot3), every track was reset whenever the
    guest frame counter `gGame+0x9D10` was not exactly +1 since the last
    frame-start hook, and the gone actors were drawn again where they stood.
    The counter reads +0 at the hook on lag frames (dialogue page turns and
    window setups: slot1_claus_exit f429 during Alec's dialogue, counter
    3333; slot3 counter 1223, where the gone actors of the chapter-1 forest
    scene came back) and +2 right after (slot3 1226 -> 1228,
    1231 -> 1233); both now keep the history (+0: nothing is stepped, every
    override is presented where it was). `MOTHER3_WS_DEBUG` logs them.
  - *Teleport smoothing:* a step > 8 px in one frame from a spot the margins
    showed to a natively unseen spot inside the output, <= 96 px away. The
    copy walks from the old spot (8-way animation of the actor's own walk
    group, anim & ~7) to meet the real path where the guest's cull box
    (`sub_08035600`: `[x - w/2, x + w/2] x [y - h, y]`, `+0x14/+0x16`) first
    meets the camera rect, at most 3 px per frame. A standing target is
    walked to at the actor's own pace (its straight run up to the jump, e.g.
    Alec's 0.5 px per frame), else 1 px per frame, and faster (at most 3 px
    per frame) when the camera, moving as over its last 7 frames, would show
    the copy natively before it arrives. The jump is taken in script mode and
    on the frame the script ends (user bug B: the script's last command puts
    Alec back on his spot, 281,349 -> 280,303, on the frame `gGame.mode`
    turns 0); the walk then finishes in any mode (released when natively
    seen, after 600 frames, or met). From a natively seen spot the walk
    starts where the straight way to the new spot leaves the natively seen
    area (natively the actor vanishes; the margins show it walk on from the
    picture's edge). It never enters the natively seen area; otherwise, and
    for longer jumps, the actor is drawn at its real place as before.
    Jumps of 96-256 px are walked too when the whole straight way (1 px
    steps, the body box) stays natively unseen and inside the output; a slow
    pace is raised so the walk ends within 400 frames. A jump of an actor the
    guest still draws at the frame start (not culled) is decided one frame
    later, from the spot before it: on the jump frame its pieces are the
    displayed OAM, built before the jump (the native picture still shows the
    old spot), so where its body now is and whether it is seen there are not
    known yet. User bug K8 (slot5, room 17): a villager walks left out of the
    picture and the script puts him 138 px away in the left margin (528,879
    -> 408,808); on the jump frame he read "seen" at the new spot (the old
    OAM), and the jump was > 96 px: he teleported. Now he walks from the
    picture's edge at his 0.5 px per frame (121 px, 237 frames); the second
    villager's 61-px jump (520,879 -> 472,840) is walked as before, one frame
    later.
  - *Route* (user request after ecc4397, the same villager: the straight
    121-px diagonal crossed the bushes, passed in front of the big tree's
    trunk and through the girl standing there, and the copy appeared 16,10 px
    from where the picture had last shown him). A walk to a standing spot
    follows a route like the game's own walks (`cmd_53` legs along x/y): an L
    with either axis first, each also after a short diagonal step toward the
    spot (min(8, the shorter axis / 2) px per axis), or the straight way, the
    only candidate when it is nearly axis-aligned (<= 2 px off on one axis:
    Alec's walks). Every candidate is sampled per px: the copy's body box
    there must stay natively unseen and (partly) in the output; a sample
    costs 1 when the feet (x - 4 and x + 4) stand on a blocking map cell (the
    attribute word's bit 0 of the 16x16 cell, as the field movement code
    tests it with `sub_0801A9D8(map, 1, ...)` when `gGame+8` bits 0-1 are
    set; `map_blocked`) or the box (inset 2 px) overlaps another actor's (a
    presented copy where it is shown). The cheapest route wins; ties prefer
    legs to the straight way, then a last leg facing the way the actor
    stands at the spot (no turn at the hand-over), then the diagonal start,
    then the longer axis first, then the shorter route. A walk that starts on
    a natively seen spot whose body box crossed the native edge (the margins
    showed part of it) starts there when the route only takes it out of the
    native rect (its overlap with it never grows until it is out): only its
    margin part is drawn meanwhile, like an exit, so nothing jumps; otherwise
    it starts where the route first leaves the natively seen area. The first
    frame uses the walk animation toward the first move at the actor's last
    run counter (before: the animation before the jump at the replica
    counter of the new one, an odd pose for one frame). Once the actor moves,
    the route is dropped and the copy meets its path as before. On the jump
    frame itself (the body drawn from the old OAM) the shadow is bound under
    the body instead of being drawn at the new spot (it flashed there for one
    frame). Measured (slot5 `MASH:2000`, 384x216): the purple-haired villager
    leaves the picture from his spot (no jump), walks 8 px up-left, 112 px
    left along the path below the bushes, then 63 px up the gap left of them
    to his spot (186 px at his 0.5 px per frame, 373 frames, cost 0; the
    straight way cost 87); the girl walks 8 px up-left, 40 px left, 31 px up
    (cost 0). Both arrive walking up and stand facing up.
  - *Scripted entrance* (user bug K5, slot3, Tazmily square after the forest
    fire: Thomas and a villager stood in the bottom corners of the output for
    ~100 frames waiting for their cue, natively off-screen). The cutscene's
    upcoming commands are read from the logic thread (walk cues, read-only):
    the current instruction `gGame+0x84BC` (salsa bytecode in ROM: PUSH
    imm24, EXT cmd with argc from the u32 table `0x08D2D658`, CALLF), scanned
    ahead over at most 64 PUSH/EXT/CALLF words (stop at any jump, return or
    register load). `cmd_delay(N)` (`0x0801BF48`) blocks while
    `gGame+0x9480 & 7 == 5` with the frames left in `gGame+0x947A`; the next
    command runs N+1 frames later. `cmd_53(ref, x, y, speed, order)`
    (`0x0801E968`, not blocking) walks actor slot `ref` (5..24,
    `sub_0802718C`) to feet `(x+8, y+8)` at `0x08D2E0DC[speed]` 1/16 px per
    frame (`sub_08036048`), legs along x/y (`sub_08037020`: order 0 x first,
    1 y first, 2 the longer axis first, 3 the shorter first). `cmd_5B`
    (put) re-stages the actor (its later walk is ignored). A cue is exact
    when only delays, walks and puts lie between a blocking delay and the
    walk; any other command or a CALLF makes the wait a lower bound. The
    hook reads the thread one guest frame ahead of the actors (counter 0 at
    hook 478, walk command run at 479, first step at 480), so an exact wait
    is the counter + 1 + the delays after it.
    A standing actor (animation < 8, walk animation 8 + facing drawable) that
    has a cue in script mode, is natively unseen, is not shown in the
    margins (or was put there by a jump this frame), and whose walk's first
    leg runs from outside the native span on that axis into it, is kept out
    of view: its copy is parked 8 px beyond the output edge on that leg's
    line (re-parked as the camera scrolls) and walks in at the walk's speed
    to stand on the spot on the last hook before the first step (exact cue),
    or before the moving camera would bring the actor into the native rect
    (32 frames early without an exact cue). Without an exact cue it also
    walks in once a walk starting now could no longer be caught up with. On
    the first step along the leg the copy walks on the actor's spot until
    the actor's own picture walks too (its walk animation in RAM; one more
    frame for a guest-visible actor, whose displayed OAM trails RAM), then
    the actor is drawn as usual. A walk that starts before the copy arrives
    is chased on the leg at up to twice its speed (3-4 px/frame) if the copy
    meets it before it reaches the native rect, else the actor is drawn at
    its real place (snap). Natively seen, put elsewhere: released; another
    move or the end of the script with the copy behind: it walks on to meet
    the actor (converge). An early arrival that waits on the spot shows the
    actor itself. The tests here use the whole native rect, not the natively
    seen area: the HUD layout shows the world on the rows the letterbox box
    covers natively. Measured (slot3, auto): the villager (o8) waits from
    hook 210 (cue not exact until 383), Thomas (o5) from his re-staging jump
    at 383 (exact: 100 frames); they walk into the output at 451 / 448 and
    step at 480 / 485 exactly where the copies stand; the actor (o7) waiting
    below the picture under the bottom letterbox bar (never an exact cue)
    walks in under the bar and stands on its spot before it shows.
    A jump that is decided a frame later (an actor the guest still draws:
    its pieces are the old OAM on the jump frame, see the jump bullet) starts
    no entrance on the jump frame; the next frame first applies the jump's
    own rules (walk, warped exit) and, when none takes the actor, counts as
    the jump frame for the entrance test (bugs5 integration; not met in the
    measured sequences, where Thomas's re-staging jump leaves a gone exit copy
    and is decided at once).
  - *Put entrance* (user request after bugs5, slot5 room 17: the two villagers
    carrying logs). The script keeps them allocated but hidden (`+0xBC` 0x12,
    bit 0 clear: the guest does not draw them), then in one guest frame runs
    `cmd_5A(ref, 0)` (handler 0x0801EE78: sets bit 0), `cmd_5B` put to
    (640,912)/(624,912) (feet +8: 648,920 / 632,920) and `cmd_52`
    linemove(ref, dir 4 = up, speed 1 = 8/16 px per frame, dist), o17's after
    a 16-frame delay. The spot is under the letterbox box rows (native rows
    124-159, BG0-covered), so natively they appear from behind the box; the HUD
    layout shows those rows, and in the output they popped in on the spot
    (K8 residual, `bugs5\impl\show\K8_residual_popin_pair_*`). The cue scan
    (`script_walk_cues`, `PutCue`) now also reads `cmd_5A`, `cmd_5B` and
    `cmd_52` (none of them blocks; measured) with its own exactness, so
    `WalkCue` timings are unchanged. A hidden actor (`+0xBC & 3 == 2`, OBJ
    palette set) with an exact cue "shown, put, then first move along an axis"
    is listed at the put spot (`Actor::virt`, culled, drawn from ROM) but is
    only ever drawn as its presented copy. When the spot is inside the output
    and natively unseen, the way back from it to `kEnterMargin` beyond the
    output edge (along the first move's leg) stays natively unseen and the
    even pace that arrives on time fits in `kConvergeStep16`, the copy walks
    in from beyond that edge (here the bottom: it comes out from under the
    HUD layout's bottom bar) and stands on the spot on the last hook before
    the first move; the actor's own walk then takes over (scripted entrance
    hand-over). On the put frame the actor the guest now draws has no pieces
    yet (its OAM entries come a frame later, `late-native`): the copy stays
    for that frame. Measured (K8 sequence `MASH`, 384x216): both entrances
    start 35 guest frames before the put (the first frame the logic thread
    shows the cue), o16 walks 67 px in and steps at the put, o17 66 px and
    steps 17 frames later; the frames that change are 455-495, only below the
    native picture and on native rows 129-159 (inside the 124-159 box rows),
    guest state identical. Not covered: a put whose wait is not exact (after
    a `CALLF`), e.g. the third villager o21 later in the same scene, still
    appears on its spot.
  - *Appear entrance* (user report after 1ed435b, slot5 room 88: Boney
    "spawns in the middle of nowhere"). Boney (slot 10, sprite 0xA) stands
    hidden (`+0xBC` 0x12) at 56,943 in the left margin from the room load;
    after two `CALLF 0x176600` the script runs, in one guest frame,
    `cmd_5A(10, 0)` (show), `cmd_50(10, 3, 6, 1)` (run animation, facing
    right), `cmd_6C` and `linemove(10, right, speed 3, 9)`: natively he
    appears off-screen and runs in; in the output he popped in 18 px beside
    the native edge (frame 805). The cue scan now marks a first move
    (`cmd_52`, or `cmd_53` with the leg from the actor's current feet) that
    follows a `cmd_5A(ref, 0)` with no put in between (`PutCue::appear`;
    never exact here: the CALLFs make its wait a lower bound). A hidden actor
    with such a cue is listed where it stands (`Actor::appear`, drawn only as
    its copy), also on the frames the cue is out of the scan's view while it
    still stands hidden on that spot (the thread runs inside a CALLF for 16
    frames before the show; at most 30 s). When it is inside the output and
    natively unseen and the way back beyond the output edge along the first
    leg stays natively unseen, its copy walks in from beyond that edge (with
    the run animation, group 24, for a move of >= 2 px per frame, else the
    walk group) at the move's own speed, faster when the lower-bound wait in
    view is shorter than the way left (at most 4 px per frame), stands on the
    spot facing the move until the show, and the actor's own move takes over
    (hand-over as for a scripted entrance, with the copy's animation group);
    shown before the copy arrives, it is chased or snapped as a scripted
    entrance. Measured (user slot5, `MASH`, 384x216): the entrance starts
    44 guest frames before the show (lower bound in view: 28 frames); the
    copy runs in from beyond the left edge at about 2.7 px per frame (76 px
    in 28 frames), stands facing right for 16 frames and hands over on the
    show's first step (the actor's own run animation, culled: 1 frame).
    `MOTHER3_WS_APPEAR=0` turns appear entrances and vanish copies off.
  - The frame-start hook can catch the guest before or after its actor update,
    so a steady walk reads as steps of 0, v and 2v; one frame without a step
    does not end a run, and a 2v step continues it.
  - A presented actor's own hardware entries (body pieces and shadow), and an
    unbound effect sprite on it (palette < 12, overlapping its body, natively
    unseen: the boars' sweat drops) are left out of the expanded render
    (`g_ws_obj_attr_x_provider` places them off the output). They are natively
    unseen, so the native picture does not change; the HUD layout's world
    under the letterbox box rows would otherwise show them as a double.
  - The copy is drawn in the margins, and on BG0-covered native rows through
    the engine's opt-in `g_ws_obj_margin_under_hud` (margin OBJ pixels inside
    the native picture are never composed there; on a HUD capture they compete
    for the world under the HUD pixels the layout erases). An actor walking
    down behind the letterbox box therefore leaves through the box rows the
    layout shows instead of being cut at the native picture's edge.
  - `[mother3:obj] continuity ...` logs every override (exit, left the
    output, converge, met its path, released, snapped);
    `MOTHER3_WS_TRACE` adds `cont= conv= hid= supp= cover=`.
- **Effect sprites on a visible actor** (round 6, user report F1, slot8 room 8:
  the very tall man's "..." balloon after a talk was only seen once Lucas
  walked up). The balloon is an OAM entry bound to no actor (16x16, tile
  0x30C, palette 2, OBJ priority 1) at OAM y 222, 34 px above the native top;
  hardware OBJ is clipped to the native rect. An unbound entry (normal mode,
  not affine, palette < 12, not left out) is placed against the visible
  (bound) actor whose body it sits on: X/Y unwrapped around that body, so the
  actor's real position decides the OAM wrap, it must overlap the body's
  columns (+-8 px) and lie in the upper half of the body or at most 48 px above
  it. It is drawn outside the native rect like the actor's pieces, in front
  of it. One that sticks out above the output's top edge by at most 32 rows,
  and lies wholly above the native picture (natively nothing of it shows), is
  drawn against that edge so it stays whole (user request);
  as the camera brings it down it moves with the head again (no jump). Entries
  near no visible actor stay clipped: a parked sprite never shows (MOTHER 3
  disables unused entries anyway). `MOTHER3_WS_OBJ_EFFECTS=0` turns it off;
  `MOTHER3_WS_DEBUG=1` logs `effect oamK on objN at x,y (drawn at y …)`.
- **Shadows:** template at `gSomeBlend+0x121AC` (or `+0x121A8`), tiles resident
  at 0x3C0+, priority `+0xB8`. A visible actor's shadow is bound to its hardware
  entry.
- **Gift boxes:** list at `gGame+0x5990`, drawn from their shared type
  descriptor at 0x0200B680 (`type * 3 + opened`, 0x38 bytes: frame `+0x20`,
  sheet `+0x24`, palette `+0x2E`, upload state `+0x30`, VRAM tile `+0x34`).
  Boxes that are in their opening animation stay native. A type's tiles reach
  VRAM only when `sub_08030B70` first draws a box of that type (`+0x30` is −1
  until then; `sub_08032ADC` queues, per piece, ROM `sheet + tile * 32` to
  consecutive tiles from `+0x34`, at most 2 pieces), i.e. once a box is in the
  native picture. Until then every box of the type is drawn from that ROM
  source; before, the box popped in at the native edge (E2: slot4, room 12; a
  room-8 opened box). Verified: after the first native draw the VRAM tiles
  equal the ROM source byte for byte, and the margin copy drawn from ROM equals
  the next frames' copy drawn from VRAM (194/194 px).
- **Depth:** the guest sort key (`shadowY - 160 + _bb`; boxes `y - 160`). A
  larger key is in front.
- **Fades:** BLDCNT effect 2/3 with OBJ as first target is pre-applied, because
  margin OBJ pixels are never blend targets in the compositor.

## New-game screens (round 6; naming layout round 7)

Sources: `src/mother3_intro_view.{h,cpp}` (NamingView, text cards, picture
recipes), wiring in `src/mother3_view_glue.cpp`, the picture recipes and the
rotated ring in `src/mother3_extended_view.cpp` (`Layer::enable_picture`,
`ring_resident`). User report round 6 (slot 1 = the naming confirmation of a
new game, slot 6 = the night forest).

**Naming screen** (`NamingView`). Every naming opens the same menu screen:
the new game (Lucas, Claus, Flint, Hinawa, Boney, favourite food and thing,
text speed, the "Está tudo certo?" confirmation) and the script command
`cmd_open_naming` (Duster, Kumatora, the player's own name at the sanctuary),
which enters the menu engine with kind 0xC (decomp `script.cpp`); the later
namings were found in the code, not played to. Measured: DISPCNT 0x1E40, BG1/2/
3CNT 0x1D49/0x1E42/0x1F43 (the death screen's setup, there under the battle
engine), no scroll, no window, no blend, `gEngineMode` 0 at the new game. BG3
(screenblock 31) is the picture: map rows 0-6 the scenery strip (Lucas's house,
Boney's doghouse, the shed; tiles 0xA0.. copied from ROM 0x09B9FD9C, static;
columns 20-29 the sky, tree line and grass, hidden under the name boxes), rows
7-19 one solid entry 0x3086 (the brown); on the confirmation all 20 rows are
the brown. BG2 the boxes and keyboard, OBJ the characters and cursors. It was
pillarboxed: the screen in the middle of the output with black around it.
Detection (fails closed): that register set, not the battle engine, no HBlank
DMA, map row 19 one solid single-colour tile, rows [s, 20) all of it and rows
[0, s) each with another entry, s <= 8.

Round 7 layout (the user's sketch `naming_sketch.png`, 1920x1080 = 5x of
384x216): round 6 continued the strip sideways and put the page at the output
top; the user disliked it (the page did not fit, the characters' animation
stayed boxed in the native proportion). Now the native screen is shown
exactly as it is, centred, inside the brown, and the scenery strip is framed
as a separate window:
- **Placement:** the default split (centred) on every page, the confirmation
  included, so a page change (a cut) never moves the picture.
- **Margins and extra rows:** BG3 only (BG1/BG2 see-through), every pixel
  the brown entry (`fill`, the sketch's 4A2921), sampled live by the
  compositor: the palette fade after "Sim" (BLDCNT 0) takes the margins with
  the picture down to black.
- **Outline:** 1 px, drawn as margin OBJ pixels (`NamingView::outline_row`
  through `g_ws_obj_margin_provider`, priority 0): native row -1, columns
  -1..240, and columns -1 and 240 on the strip rows 0..8s-1 (0..55). Measured
  on every page (names, food/thing, text speed): the strip covers native rows
  0..55 (row 55: grass at x 0..2 and 237..239, the keyboard box's black top
  border between), the brown starts at row 56, the name boxes' black borders
  are at row 1 and column 238, the keyboard box's left border at column 1.
  The outline hugs the strip (the sky column 239 and row 0 stay between it
  and the name boxes) and ends at the strip's last row; the keyboard box's own
  border closes the strip below, so nothing inside the native picture
  changes. Its colour is the live colour of the keyboard box's top border
  (native pixel (10, 55): BG2 map column 1, row 6), so a palette fade takes it
  along; a BLDY brightness effect with BG2 as a target is applied to it
  (margin OBJ pixels are never colour-effect targets); index 0 gives black.
  None on the confirmation (s = 0).
- **Sprites** stay clipped to the native picture: the characters walk in
  through the window's edge. Drawing them in the margins was tried in round 6:
  they wait outside the picture before walking in (Claus stood 40 px left of
  it for 500 frames of the Lucas page).
- 240x160 never calls the providers (byte-identical); at 240 x H > 160 only
  the top outline row and the brown rows show, at W x 160 only the side
  columns.

**Text cards** (`text_card_world_black`). The title cards (`gGame.mode` 4:
"Bem-vindo ao Mundo de MOTHER 3", "Ilhas Lugar Nenhum", "Vila Tazmily") draw
BG0 text over the room the script left loaded, faded to black (slot 1: room
202, every BG palette 0 but the text's palette 1, no sprite). The any-mode
probe verifies that room, so the camera clamp put the native picture where the
room's camera wanted it (native_at 40 of a default 72 at 384x216), and the HUD
layout could not move the text back: BG0 is the alpha first target of the
card's fade (BLDCNT 0x1E41), and the engine never moves a blended HUD pixel.
The text stood 32 px left of the output centre. A text frame (`gGame.mode`
3/4/5, `field_text`) whose world is black (the backdrop, every BG palette the
visible BG0 text does not use, every visible sprite's palette) is now placed at
the default split like a non-field screen (`why=text-card`). Hinawa's letter
and the Pigmask notebook (visible field) keep the clamp.

**Picture rooms.** Rooms 233 (the Nowhere Islands from the sky, slot 1 after
the names) and 201 (the night forest under the mountain, slot 6) are 256x256
pictures (16x16 metatiles, one hardware ring), narrower than a wide view, so
they were centred with black beside them (`room-centred`; no edge rule fits:
their content reaches the map's sides). Wrapping, a seam-matched period and
mirroring were all tried offline (`tools\picprev.py` in the work folder) and
all repeat a feature: the moon (40 px from the left side of room 201), the
mountain, the islands; a penalty for copying tiles unique in their row did not
separate texture from features. Each picture therefore names, per layer and
side, a source window of plain texture (`kPictures` in
`mother3_intro_view.cpp`): a tile column k past the right edge takes column
`right0 + k mod n`, one k before the left edge `left1 - k mod n`, so the
windows end/start on the map's own seam. Room 233: BG3 (sky, haze band, sea)
right 14-31, left 0-30; BG2 (islands, inside the map) see-through, the sea of
BG3 shows. Room 201: BG3 (sky, tree line) right 29-31, left 0-4; BG2 (forest,
a 13-metatile period) right 6-31, left 0-12; BG1 (foreground trees, ledge)
right 22-31, left 0-15. Only margins use them (never the camera lock). Other
pictures of this kind keep the black sides until they get a recipe.
Round 13: a recipe names the layer map size it was authored on (any 16-metatile
wide map, not only 16x16) and may start its right continuation before the map's
width (`right_edge`, for empty last columns the camera never shows). Room 208
(chapter 4, the airship flying to the tower: a 256x512 picture, the camera pans
down it): BG3 (sky with a few clouds, haze band) both sides 6-13 (no cloud);
BG2 (forest, river, snow cliffs, two rail bridges, the station; columns 30-31
empty) right 12-15 from column 30, left 10-13 (no tower, no bridge: both bridges
end at a cliff; the windows with the smallest pixel seam on the forest rows).
Before, every margin row continued the sky only where the map's left edge cell
was the plain sky filler: a cloud at the edge drew a black bar across it, the
rows below were black, the pattern moved with the camera, and the white flash
showed black blocks.

**Rotated rings** (the island's clouds). Room 233's BG1 (clouds, 16x16
metatiles, bg_flags c0 00: horizontal callback scroll, looping) is streamed
world-relative horizontally but window-relative vertically: ring row 0 holds
the window's first metatile row, so the ring is the map rotated by -mtY
metatiles, and the game redraws a cloud now and then away from its map place
(up to 67 of 1024 entries off). Its own lock fitted only when an mtX candidate
happened to match its camera (posX -13 with mtX 14): it went room <-> drop
every ~15 frames and drop for good once the camera rose (611 of 900 frames),
so the clouds blinked and vanished in the margins. `ring_resident` now also
accepts, for a layer that loops on an axis, the ring rotated by the layer's
window origin (-mtX and/or -mtY metatiles), with up to 1/8 of the entries off
(also unrotated): the layer is `wrap`, the margins sample the ring, every cloud
continues exactly where the native picture shows it (900 of 900 frames). A
layer that does not loop is checked as before.

## Save / file screen and AUTO (round 7)

The frog's "Salvar" list and the title's "Abrir" list show 98 numbered slots plus AUTO; details
in `docs/SAVE_SLOTS.md`. For the widescreen view this screen is special in two ways:

- It is drawn by a **present filter** (`RunOptions::present_filter`, `src/mother3_save_view.cpp`),
  not by the expanded PPU: the presented picture is recomposed from the game's own two boxes
  (black bars, brown band, three rows with the third cut, the selected row shifted, numbers, a
  header block, the frog in the bottom bar). The canonical frame, frame hashes and plain TCP
  screenshots keep the native 2-box picture; `screenshot` with `"present": true` shows the screen.
  The same code serves every view size (compact layout below 200 px, e.g. plain 240x160).
- While the list is up, the view glue keeps the frame a plain native picture: no HUD layout and no
  battle hold (`save_view_active()` in `hud_provider` / `hud_hold_provider`). It depends only on
  guest RAM (engine 9, menu 0x10, mode 7/8) and on the filter being installed, never on whether a
  picture was presented, so headless and windowed runs lay out the same canonical frame.

The list logic pages slots into the game's two native boxes (`src/mother3_save_slots.cpp`); in the
title list it also re-runs the game's BG1 name drawing after each page. AUTO is written by the
game's own save routine 4 idle frames after the party enters a new room (one lag frame per
autosave), toggled by Melhorias > Opções do jogo > "Salvamento automático".
## Debug switches

- `MOTHER3_WS_TRACE=1`: one stderr line per verified frame, with lock, object,
  phase, animation and shadow statistics, the placement (`at=`, `why=`), the
  HUD kind (`hud=`), ` fade` on fade frames and the margin actor continuity
  (`cont=` exit copies shown, `conv=` jump copies walking, `ent=` entrance
  copies walking in, `hid=` copies held out of the output, `supp=` hardware
  entries left out, `cover=` BG0-covered native rows).
- `MOTHER3_WS_DEBUG=1`: per-actor skip reasons and shadow binding; the margin
  actor continuity's run state at every stop (`continuity objN stop: ...`);
  a scripted entrance's copy distance every frame (`continuity objN entrance
  dist a -> b (target, hide, exact)`), hand-over and chase.
- `MOTHER3_WS_HUD=0`: no HUD layout (the HUD follows the native picture).
- `MOTHER3_WS_RINGDBG=1`: log why a wrap candidate's ring check failed
  (mismatch count and first mismatching ring entry).
- `MOTHER3_WS_TEXTURE_WRAP=0`: a translucent weather texture larger than the
  ring is dropped from the margins as before (rain of room 204 in the centre
  only). `MOTHER3_WS_APPEAR=0`: no appear entrances and no vanish copies.
  `MOTHER3_WS_EXIT_DASH=0`: exit copies walk at their run's world step with
  the actor's animation speed, and a gone warped actor waits to be natively
  seen, as before. Logs: `continuity objN appear entrance: ...`,
  `continuity objN hidden at x,y while running: the copy runs on ...`.
- `MOTHER3_WS_ORIGIN_OVERRIDE=<left>,<top>`: force the native placement of
  field frames (clamped), to check that the HUD does not depend on it.
- `MOTHER3_WS_SHAKE_EDGE=0`: the native picture's stale shake edges stay as
  the hardware shows them; `MOTHER3_WS_UNIFORM_FILL=0`: no uniform-picture
  fill and no border fill (black bars around a white screen or a plain
  notice, as before).
- `MOTHER3_WS_LAYER_HOLD=0`: a room layer switched off for a frame or two
  drops its margins at once (round 10: the Claus scene blinked);
  `MOTHER3_WS_STAGED=0`: hidden actors a room line reveals in place stay
  hidden until shown (round 10: popped in at the cutscene start).
- `GBARECOMP_WS_AUDIT=1` / `MOTHER3_WS_ACTOR_AUDIT=1` (sweeps): log margin
  blinks and black margins at the latch (`[gbarecomp:audit]`) and actors that
  vanish or pop in deep in the margins (`[mother3:audit]`).
  `MOTHER3_WS_ACTOR_AUDIT=2` (round 16): the presentation audit instead: any
  actor the output shows appearing, vanishing or jumping (> 12 px) away from
  the output edges while natively unseen (`[mother3:audit2] popin|vanish|jump`).
- `MOTHER3_WS_GUARD=0`: no continuity guard (actors may pop in, vanish and
  jump in the margins as before). Logs: `guard objN pop-in|jump|vanish ...`,
  `guard objN released (why)`; with `MOTHER3_WS_DEBUG=1` every check.
  `MOTHER3_WS_STAGED=0` also turns off the staged scenes (kStagedScenes) and the
  stand reveals (kStandReveals; `MOTHER3_WS_DEBUG=1` logs `stand reveal ...`).
- `MOTHER3_WS_BOUNDY=0` (round 16b): bound OAM pieces take the row nearest the
  actor's feet again (no hardware tie-break, `bound_piece_y`).
  `MOTHER3_WS_BANDFILL=0`: culled actors with no hardware entry do not fill the
  native rows BG0 covers (the moved letterbox band).
  `MOTHER3_WS_STAY=0`: standing actors the game removes are not kept (logs
  `stay objN at ...: kept until the camera moves away`, `stay objN released (why)`).
  `MOTHER3_WS_LOCKDBG=1` also logs why a translucent layer is dropped for a frame.
- `MOTHER3_WS_LATE_COMMIT=0`: rows composed before a late VBlank commit stay
  as composed (torn top rows, rows above the picture one frame behind, as
  before); the engine logs the first 16 repairs as `[gbarecomp:ws] late
  commit …`. `MOTHER3_WS_OBJ_EFFECTS=0`: unbound effect sprites (emote
  balloons) stay clipped to the native picture, as before.
- `MOTHER3_WS_BATTLE=0`: no battle view and no encounter overlay (battles and
  their entry pillarboxed, as before); `MOTHER3_WS_BATTLE_DEBUG=1`: log the
  native line at which the game rewrote the battle scroll table, every held
  generation (`table of bgN not evaluable at the top|bottom`) and, with
  `MOTHER3_WS_BATTLE_VERIFY=1`, the row map of a table no generation explains.
  `MOTHER3_WS_BATTLE_VERIFY=1`: check the generator against the game, every
  10th table frame `[mother3:battle] verify frames=… rows_ok=… rows_bad=…
  unevaluable=… generated=… top=ok/break bottom=ok/break held=… failed=…
  running=… torn=… outer=ok/bad` (counts since the last state load): at every
  frame start every row the game wrote vs the generator evaluated from the
  window's first rows (a table in flux, i.e. rows of the new and of the
  previous generation, H / V and averaged rows separately, counts as torn and
  is not checked), for full windows also the rows 0..22 / 140..158 the game
  wrote vs the extension of rows 24..40 (`outer`), and per scanline frame the
  seams: the generated row above the window's first delivered row predicts
  it, the generated row below its last one repeats it.
- `MOTHER3_WS_BATTLE_DESC=0`: no automatic battle descriptions (the seams
  of `src/mother3_battle_hooks.cpp` decline every call: SELECT shows / hides
  the description as natively; the layout still puts a shown description
  above the HP boxes, with its "SELECT" sprite). The battle log line carries
  `desc=<box up>/<OAM entries left out>`.
- `MOTHER3_WS_BATTLE_HOLD=0`: no list hold (a list's redraw, opening and
  closing frames show as the game draws them, laid out frame by frame).
  `MOTHER3_WS_BATTLE_TRACE=1`: one `[mother3:battle] trace frame=… mode=…
  rows=… desc=… held=… hud_bg=… bg0=… bg1=…` line per battle frame (layout,
  BG0/BG1 map rows with content) and one `trace latch frame=… hold=…
  changed=… redraw=… list=… can=… sig=…` line per latched frame (the hold's
  decision).
- `MOTHER3_WS_GAMEOVER=0`: no death-screen view (the "Tentar novamente"
  screen pillarboxed, as before; independent of `MOTHER3_WS_BATTLE`). Its
  log is `[mother3:gameover] active|off reason=… beam=… fail=…`.
- `MOTHER3_WS_IRIS=0`: no window continuation (iris margins as before);
  `MOTHER3_WS_IRIS_HINT=0`: no radius hint (engine extrapolation only).
  `GBARECOMP_WS_WINDOW_TRACE=1`: one `[gbarecomp:ws] window continuation …`
  line per frame (class, disc, hint); without it only class changes are logged.
- `MOTHER3_WS_WIPE=0`: no screen-wipe continuation (the wipe runs inside the
  native picture only, the margins keep the world, as before); the
  `[mother3:wipe] on|off` line is printed when it switches.
- `MOTHER3_WS_LINE_SCROLL=0`: no wave handling (lock at the live register,
  16 px table slack, flat extra rows, as before). `MOTHER3_WS_WAVE_TRACE=1`:
  one `[mother3:wave] …` line per frame (waving BGs, nominal/live HOFS, period,
  amplitude, whether the band above is continued); without it only changes
  are logged. `=2` also checks the drawn native lines against the table and
  logs the period continued below; `=3` dumps BG2's drawn and table lines.
- `MOTHER3_WS_NAMING=0`: no naming-screen view (pillarboxed, no brown, no
  outline);
  `MOTHER3_WS_PICTURE=0`: no picture-room recipes (black beside rooms 233 and
  201, as before); `MOTHER3_WS_RING_ROTATION=0`: only unrotated rings wrap (the
  island's clouds drop out of the margins again); `MOTHER3_WS_CLOUD_ROWS=0`:
  room 233's cloud rows outside the game's 22-row window from the ring again
  (round 38). Log: `[mother3:intro]
  naming=… strip_rows=… text_card=…` when the naming screen or a centred text
  card starts or ends; the placement shows `why=naming` / `why=text-card`.
- Saves (`docs/SAVE_SLOTS.md`): `MOTHER3_SAVESLOTS=0` (native 2 slots),
  `MOTHER3_SAVESLOTS_TRACE=1`, `MOTHER3_SAVESLOTS_OPEN=NN`, `MOTHER3_SAVESLOTS_PREFETCH=0`,
  `MOTHER3_AUTOSAVE=0/1`, `MOTHER3_AUTOSAVE_DENY=room,…`; screen: `MOTHER3_SAVE_VIEW=0` (native
  2-box list), `MOTHER3_SAVE_VIEW_FAKE=1` (99 test rows without a store),
  `MOTHER3_SAVE_VIEW_TRACE=1` (row sources). Logs `[m3-saves] …`, `[mother3:saveview] …`.- Headless zoom-out: `--view-width W --view-height H` (or
  `GBARECOMP_VIEW_HEIGHT`).
- Status transitions are always logged as `[mother3:view] …` (` fade` when the
  margins come from the probe), placement changes as `[mother3:camera] …`, and
  HUD kind/reason changes as `[mother3:hud] kind=… reason=… h=… split=… ui=…
  veto=… unlisted=…`. The engine logs `[gbarecomp:ppu] HUD layout skipped (…)`
  when it fails closed.

