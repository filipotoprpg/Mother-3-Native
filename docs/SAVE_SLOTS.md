# MOTHER 3 (PT-BR): 98 save slots + AUTO, the save / file screen, autosave

Design: (dev notes) (with its CRITIQUE notes and the WP0 results in
section 6). Code: `src/mother3_save_format.*` (pure format helpers), `src/mother3_save_store.*`
(host files), `src/mother3_save_slots.*` (guest seams, list logic, autosave),
`src/mother3_save_view.*` (the screen, presentation only). Seams: the `[[mod_function_hook]]`
entries at the end of `variants/mother3ptbr/game.toml` (19 of them; 25 of the 32 hook slots are
used by the PT-BR build). Engine seams in gbarecomp: `save_seams.h`, `ini_section.h`,
`present_filter.h`.

What the player sees: the frog's "Salvar" list and the title's "Abrir" list show 98 numbered
slots plus AUTO, three rows at a time (the third cut off), the selected row shifted right, the
number bottom-left of each box, a header block with the word, black bars top and bottom and a
frog hopping about in the bottom bar. Every box is the game's own picture. AUTO is written by
the game's own save routine whenever the party enters a new area (a door, a loading zone) and
can be turned off in Melhorias > Opções do jogo > "Salvamento automático".

## Where the saves live

| Slot | Storage |
|---|---|
| 01, 02 | the battery save `<rom>.sav` (or `[save].path` / `--save`): the native 64 KB flash image, unchanged format, readable by older builds and mGBA |
| 03..98 | `<stem>.slots\slotNN.mods` next to the battery save, one file each (absent = empty) |
| AUTO (99) | `<stem>.slots\auto.mods` |
| index | `<stem>.slots\index.mods`: newest slot written (+ time), last manual slot used |
| window colours | `<stem>.slots\window_colours.ini`: the colour picked on the title per save (round 9), text |

The user's two native files are 01 and 02, untouched, in place: nothing is migrated.

Slot files are written with `gbarecomp::debug::write_mod_state_slot`: CRC32 envelope with the
identity `mother3-saveslots-v1`, `.tmp` + flush to disk + previous file kept as `.bak` + rename;
reads fall back to `.bak`. A file whose primary and `.bak` both fail is moved aside as
`slotNN.<unixtime>.corrupt` (never overwritten) and the slot shows as empty. A slot file the
store cannot use is never moved and never overwritten (verify round 2): the slot is
**unavailable**, every write into it (save, copy destination, erase, AUTO) is refused with a
notice, the list shows it as "Bloqueado", a title copy never picks it as the first empty slot, and
a notice at start-up names it. Unavailable = a file that cannot be opened (held by another
program: it is read again about once a second, and a write into it is refused even when the
retry just succeeded, since the player never saw that save in the list), a corrupt file that
cannot be moved aside, or a file of another format of the store (identity other than
`mother3-saveslots-v1`, or a payload version above 1: another build can still read it, so a
build that goes back and forth between versions never loses a slot). Payload v1 =
`M3SLOT` header, slot number, time, ROM SHA-1 (information only), the 0x64-byte directory entry
and both copies of the 3 game sectors exactly as the game programmed them (0x60A8 bytes).

Before the first start with the store, `<save>.pre-slots.bak` is made (never overwritten). Before
the game wipes the chip (title "corrupted data" path, boot chip erase) the live chip is written to
`<save>.erased-<unixtime>.bak`.

### Writing safely (round 44)

Every file (battery save, slot file) is written whole to a temporary file next to it, flushed to the disk and
renamed over the old one (`gbarecomp/src/debug/atomic_file.*`, tests in `gbarecomp/tests/atomic_file`): a power cut leaves
the old or the new one, never half. Before a manual write, 01/02 included, the host checks that the folder takes new files
(`battery_writable`, `write_preflight`); if not, the game shows its own "could not save" and a notice says why.
A battery flush that fails later is said once and tried again. Two copies of the game on one save cannot run together.

## How the game reaches 99 slots (storage, `mother3_save_slots.cpp`)

The game keeps its own 2-slot save code; the host routes its two flash sector primitives and binds
each of the game's two native save indices to a virtual slot.

- **Routed primitives** `sub_08052208` (read) / `sub_080522A8` (program): every flash sector the
  game reads or writes is served by the host (instant; no flash-library code runs). The status
  "flash error" early-out stays native. So a power-on boot is not frame-identical to a build
  without the slots: the boot's sector reads no longer wait on the flash timer, the health-and-
  safety fade starts about 3 frames earlier, and the read core is never copied to the IWRAM stack
  (0x03006C7D-0x03006D21 stays zero). With `MOTHER3_SAVESLOTS=0` the boot matches base frame for
  frame (final verify); runs started from a save state stay identical (the lockstep jobs).
- **Operation contexts** (decline-only, unless refusing): `sub_080512CC` boot/rescan (identity),
  `sub_08051448` load, `sub_080515DC` save, `sub_0805173C` erase, `sub_08051678` copy (load src +
  save dst, nested), `sub_080517AC` ending mark (pages the current file first), `sub_08051840`
  global block. Each freezes the **binding** of both native indices at entry; nested calls (LR
  inside the parent's body) inherit it.
- **Binding**: RAM header padding `+0x11E/+0x11F` (`0x020051DE/DF`) holds the slot paged into
  native 0/1 (0 = identity), `+0x11D` the current file (last loaded/saved). Game code never
  addresses these bytes (static scan, WP0-b). Tag 0 = identity (01/02, also every state from an
  older build); a tag whose RAM entry no longer matches the slot's directory entry is unresolved:
  a save/copy/erase is refused at entry and the game shows its own "Não foi possível salvar".
- **Header**: inside an operation with a paged binding the header read is a composed guest view
  (entries of the bound slots). Header writes are composed for the chip from the directory:
  entries 01/02, `+4` changed only by operations on 01/02, the global block only from
  `sub_08051840`. A save into 03..99 commits one atomic file write on the first header write.
- **Probe** `sub_080521A4`: after the boot probe found the chip it is answered with its lasting
  side effects (flash timer slot, timer number/register, SRAM wait state, time-out bit).
- **Paging** (`page()`): RAM entry k := directory entry of v, tag, and the entry's window colour
  into the `0x0200F920+6` bits of k as `sub_0803ECC0` does (C6).
- **Identity in the field**: the first overworld frame puts 01/02 back in the RAM entries (tags 0),
  so every other reader of the header sees the native state.

## The list (WP3, `mother3_save_slots.cpp`)

| Seam | What the host does |
|---|---|
| `setMenuSaveSelect` 0x0804C3E0 | pages the opening slot into native `header+4` and the row the window shows next to it into the other index: the one below (98 above AUTO; 01 and 02 keep their own native index, so 02 opens with 03 in native 0). Final verify: the opening on 02 used to keep the native pair 01+02 and the one on AUTO took 01, so the most visible neighbour (03, resp. 98) was an empty box until the prefetch reached it (up to 2.4 s). Title (mode 8): the newest valid slot written (AUTO included; index.mods, else the newest slot file, else the chip's "last used" `+4` among 01/02, as the native title does). The game draws the title names itself after this (no extra redraw at the opening). Frog (mode 7): the last manual slot saved or loaded (a copy does not count). Modes 9/10 (wipe / corrupted-data messages) stay native. |
| `navigate1DMenuChecked` 0x080534C8 (LR inside `menuSaveSelect` only) | with 2 entries and wrap, every UP/DOWN the game accepts moves its cursor to the other index: the hook pages the virtual neighbour `c±1` (01..98, AUTO, circular) into that index first. Frog list: declines, the game moves, plays its sound and takes the window colour natively. Title list: owns the call to also redraw the BG1 names (below): cursor, `play_sound(0xD0)`, `sub_08046D90()`, return CURSOR_MOVED. |
| `menuSaveSelect` 0x0804D9FC | per list frame: after a state load / rewind / Reiniciar while the list is open, re-pages both indices from their tags (the boxes show the slots as they are now, C8). Title A on a used file: binds the other index to the **copy destination** before the submenu opens. Idle frames: a **prefetch** pass of the worker box (the one not under the cursor) through the list's distinct contents (`prefetch_order()`), in the order the rows can appear on screen: breadth-first over the view's window states (mirrored from the guest's moves, `win_step()`, with the band the view lays out for the frame's view height, `save_view_band_rows()`), so first the rows the window shows now, then those one key press shows (DOWN before UP; a wrap is one press), two, and so on; within a state the whole rows nearest the cursor, then the cut row, the state's cursor row last (a move pages it into a box anyway); the peek row counts only once a move brings it down (it shows only its bottom border). Last back to c+1 (AUTO: 98), paged even when already captured. Contents the view has already captured (its own answer, `save_view_has_dimmed()`) are skipped (empty slots share one) and so are pages that would not change the entry, so the view captures every row once per session. Examples at 384x216: on AUTO 98, 02, 03, 01, 97, 04, 96 ...; on 01 02 (only if not captured), 03, 98, AUTO, 04 ...; at 569x320 on AUTO 98, 97, 96, then 02..05, 01. |
| `sub_0804F334` 0x0804F334 (frog A) | on AUTO: owns the call as a tail call of `play_sound(0xD6)` (the title's "not possible" sound) back into the list; nothing is saved. The write hook refuses any non-autosave write to AUTO as well. |
| `sub_08056E68` 0x08056E68 (title init, C4) | when RAM entries 01 and 02 are both invalid but a host slot is valid, pages the newest one into native 0 so the title offers ABRIR (a player whose only file is AUTO). |
| `sub_080707C4` 0x080707C4 (Sound Player) | owned: the progression of `System::sub_0805D6F8` computed over the RAM entry and all 99 directory entries, so unlocks follow the best file wherever it lives. |

Copy destination (title "Copiar"): the first empty manual slot after the source (wrapping, AUTO
excluded); with none empty, the next manual slot (the game's own overwrite question protects
it). Copying from AUTO is allowed; erasing AUTO is allowed. The header block reads "Copiar para
NN" while the copy question is open. The copy's own nested load of the source changes neither
the current file (`+0x11D`), the chip's `+4`, nor index.mods' last manual slot (verify round 2:
it made the next frog list open on the copy source); the copy's save records only the newest
slot written.

Title pending settings: the game keeps a pending text speed / window colour per native index in
`0x0200F92C/D` (applied by Continuar, `sub_0804F3EC`); when a title box is re-paged the bits move
with their virtual slot.

Title names: the title list draws the file names on BG1 only when `sub_08046D90` runs (list
events), so after paging the host runs it as a chained guest call through the `nullsub_3`
trampoline (the same mechanism as the autosave: owned hook, R15 = guest function, LR =
`nullsub_3`; each return into `nullsub_3` is the next step) and raises the BG1 upload flag
(`gSomeBlend.gfx + 0x2C42`), which `sub_080012BC(…, 1, 0)` leaves alone (a cleared map with no
valid name to draw would otherwise never reach VRAM). Strict static: 0 misses.

Paging costs the game one text redraw (a lag frame, as a native cursor move does): a 1-frame tap
exactly on such a frame is not seen, 3-frame taps always are (measured); this is why the prefetch
pages each distinct content once per session and is not continuous. A prefetch page counts as
captured only once the view says it has cached that content's dimmed picture
(`save_view_has_dimmed()`, fed from the view's capture cache); then the worker moves on at the
next tick. The view caches a box on the first presented frame with settle at capture_ok's
threshold (title 12 since the last page or names redraw: the BG1 names; frog 6: the frog list
draws a re-paged entry within 2 frames, and the entry is then 4 frames old and its pixels stable
for 2), not faded, so with every frame presented the worker moves on 1 frame after that (title
13, frog 7, as `worker_hold()` computes from guest state). Until the hold has passed and the
opening fade-in has settled (`worker_could_be_cached()`, `save_view_list_faded()`: the view's own
measure on guest PAL RAM) the worker does not ask. After it:
- frames were presented since the page (every frame, or every Nth while fast-forwarding, which
  presents 1 frame in 4): the worker waits for the view's next presented frame, up to 30 ticks,
  then moves on and marks a miss;
- no list frame was presented since the page (a minimised or stalled window, an opening not
  presented, a headless run that never asks for a presented picture): pages capture nothing then,
  so the pass stops with its forced last (c+1, 98 on AUTO), the row next to the cursor, live in the
  worker (paging it there if needed) and marks a miss.
A miss starts a new pass once the view presents again (`save_view_presented_frames()` changed),
which skips what the view did capture, so no row stays an empty box after normal presentation
resumes. Misses with frames presented (a picture the view will not take) allow 3 new passes
without a capture in between; misses without presented frames never use them up. A move or an
open starts a fresh pass anyway. A worker whose content was already captured moves on after 2
frames; a move that cuts a hold short after the view cached the worker counts it too (the view's
cache says so). A worker content that a move paged away before the view had it (`cut_key`) is,
when it is neither on screen nor one key press away, skipped for the rest of the new pass and paged
in one more pass at its end: in a scroll faster than a hold every pass paged it again right after
the move and the next move cut it short again, a redraw (a lag frame) that captured nothing and
held the next press back (title scroll every 12 frames: presses 1-2 frames later than 17f1920).
Determinism: with every frame presented at a fixed view size the view answers the same on every
run, so the pages, their lag frames and everything the game keeps after the list (play time in
the save) are a function of the input: twin runs are byte-identical on every frame, at 384x216,
569x320 and 240x160. When frames are skipped (fast-forward, a minimised window) the worker waits
for or re-pages what the view missed, so the guest's timing inside the list may differ by a few
frames from a fully presented run (a few frames of saved play time); that is accepted (lead's
decision after 17f1920), the rows the player sees are what matters. The band comes from the
frame's view height (`save_view_band_rows()`), not from the last presented frame. Outside the save
list nothing changes (lockstep vs the reference build: 0 differing frames).
Recheck of 17f1920 (fixed in 5da5f2c): it counted a row as captured from guest state
alone, 1 frame after the frame the view would cache on; when that frame was not presented the row
was counted anyway and never paged again. Presenting 1 frame in 2 / 3 / 4 (fast-forward presents
every 4th) left rows empty: 18 films, empty row-frames 1219 / 1052 / 1668 (6b3e060: 232 / 210 /
293), some for good after normal speed resumed (after fast-forward, the DOWN wrap AUTO -> 01
showed 01 and 02 empty for 8 frames); after an opening not presented later scrolls showed empty
rows for 0.5-1.5 s, row 98 took 89 frames to fill, at 569x320 row 97 never filled. The view
confirmation of 6b3e060 is back, with 17f1920's other gains kept (provisional title pictures, the
forced last c+1 / 98 on AUTO, the band from the view height, the hold timings, the opening
fade-in wait). Further changes keep it ahead of both: with no frame presented the pass stops on
its forced last instead of waiting 60 ticks per row (6b3e060) or going on (17f1920); the view
caches a box one frame earlier after a fade it was shown through (see the screen, below), so the
opening's first page is as early as 17f1920's (waiting for the confirmation alone put it a frame
later: 03 empty one more frame after opening on 01); and `cut_key` above, without which the
confirmation's extra pages made presses later than 17f1920 (press latency over the 214 films 1863
frames against 1854). (Delaying the first page after a move, or keeping pages clear of a press
cadence, was tried: presses earlier, but rows of a frog scroll every 12 frames stayed empty.)
Measured (this build against 2bf5c98 / 0e3a51b / 6b3e060 / 17f1920, same scripts): every frame
presented, 214 films, check2 rows matching no settled picture / empty-box row-frames 6565 / 8675,
4970 / 8986, 2376 / 5771, 2100 / 4096, this build 2065 / 3989 (against 6b3e060 91 films better, 8
worse by 1 row-frame; against 17f1920 38 films better, 21 worse by 1-2 row-frames, S240_160_TA by 4: the 240x160 arrow over
AUTO's cut row, which starts 2 frames sooner because the press shows 2 frames sooner); title held /
fast scroll on 28 different saves 207 / 202 empty row-frames (17f1920 207 / 203); press latency
over the 214 films 1841 frames (1802 / 1825 / 1889 / 1854). Presenting 1 frame in 2 / 3 / 4 (18
films): 219 / 188 / 276 empty row-frames (6b3e060 232 / 210 / 293, 17f1920 1219 / 1052 / 1668);
fast-forward x4 then normal (4 films): 53 (59, 499), after the wrap AUTO -> 01 no row is empty;
openings not presented (17 films): 137 (168, 1591): row 98 and AUTO fill once frames are presented
(17f1920: 89-90 frames), at 569x320 row 97 in 9 frames (never), after 200 frames not presented row
04 in 9 (never; 6b3e060 21). No film of these is worse than 6b3e060.
Recheck of 6b3e060 (fixed in 17f1920): it read the view back (waited up to 60 frames
for the view's capture, re-paged rows the view missed once it presented again, took the band
from the last presented frame). Without presented frames that changed the pages, so guest state
differed from frame 201 to the end of a frog save run, the saved play time by 2 frames; now
presented and not presented runs are byte-identical on every frame, at 384x216 and 569x320. Its
order also forced a far row (51) last on AUTO, which paged 98 away from the worker 2 frames after
every move to AUTO; the next UP then re-paged 98, a redraw that showed 2 frames late (UP from
AUTO at 569x320: 3 frames instead of 1). And in the title list a held or fast scroll redraws the
names every 6 frames, so a box was never trusted (settle 7) and the row the cursor left had no
picture to restyle: rows, the selected one included, were empty boxes about twice as often as in
2bf5c98. The view keeps such boxes (shown live at settle 5-6) as a last-resort `provisional`
picture. Dropping the confirmation cost 6b3e060's head start (it moved on as soon as the view had
the picture, 3 frames before its own hold ended): the hold now ends 1 frame after the capture
frame, computed from guest state, waits out the opening fade-in, and a move after the capture
counts the worker. Films (214 scripts, check2 rows matching no settled picture / empty-box
row-frames): 2bf5c98 6699 / 8675, 0e3a51b 5010 / 8986, 6b3e060 2731 / 5771, 17f1920 2557 / 4096;
title held scroll on 28 different saves 215 / 738 / 715 / 207 empty row-frames, fast 266 / 731 /
668 / 203. UP from AUTO at 569x320 (frog): 1 frame again. Not presented openings: 98 fills when
the pass ends (0e3a51b: never; 6b3e060: within ~10 frames by re-paging).
Recheck of 0e3a51b (fixed in 6b3e060): c+1 was always paged last, so after AUTO -> 01
within a second of opening, row 02 stayed an empty box for ~2 s (the pass went through 03, 04,
98, AUTO and the far rows first); on AUTO the DOWN wrap's 03 came after 97 (only a peek strip at
384x216), so it was empty for ~5 frames of the wrap's slide; and the hold alone counted row 98 as
captured after an opening with ~1 s of frames not presented, so 98 never filled in (now: 98 fills
when the pass ends, see above). Films (same
scripts, 0e3a51b vs this build, check2 rows that match no settled picture): 2570 -> 1680 over 79
films; AUTO -> 01 within 1 s 136 -> 7 (01 and 03 blank for ~6 frames of the slide, the pass has
had no time to bring them); fast title scroll 25 -> 9.
Verify round 2 measured (blank.py / check2.py films, same scripts, old exe c9dc14e vs this one):
filled rows shown as empty boxes went from the whole first scroll of every list open to the
first visit of each content per session (title fast scroll: 113 -> 50 wrong row-frames; frog
taps: 41 -> 18; frog slow: 23 -> 7, only the opening's cut row on the first open).

Writes that do not happen (C2): before a save, copy or erase into 03..98 the store checks the
slot directory (healthy) and the slot's own files (`slot_writable`: `slotNN.mods` / `.bak` not
held open without delete sharing by another program, not read-only). Refused: the game shows
its own "Não foi possível salvar." (save, copy) and a host notice says why. A commit that still
fails later (I/O error) logs, posts a notice, leaves index.mods and the current file alone and
puts the slot's entry back into the RAM box, so the list shows what is on disk.

## The screen (WP4, `mother3_save_view.cpp`)

Presentation only, on `RunOptions::present_filter` (a copy of the presented frame; the canonical
frame, frame hashes and a plain TCP screenshot are unchanged; TCP `screenshot` with
`"present": true` returns the presented picture). The slot store installs the 99-row model with
`set_save_list_source()`: rows keyed by a hash of each slot's directory entry, the virtual cursor
= the slot bound to the native index under the game's cursor. A native box whose RAM entry has a
row's key is that row's live picture; other rows come from the capture cache (per key and style),
the other style remapped through the palettes, or the empty frame (+ "Vazio").

Layout at 384x216 (sketch / 5): bars y 0-23 and 192-215, brown band (74,41,33), header block
x 6-73 y 3-18 in the selected window colour, rows at y 30 / 94 / 158 (240x64, the third cut by the
bottom bar), selected row +10 px, numbers at +8/+6, +49. Below 200 px (plain 240x160) the compact
layout: 16 px top bar, no bottom bar, frog in the top bar. Scrolling 8 frames ease-out, selection
shift 6 frames. The window is linear (nothing above 01 or below AUTO; a wrap slides the window to
the other end): the cursor sits on the first or second full row, and the window stops at R minus
the full rows the band holds, so a view with room for 4 full rows (569x320) ends with AUTO on the
fourth row instead of leaving half the band empty (final verify). Prompts are rendered from VRAM /
OAM / PAL RAM (round 8, below; submenu, text speed and
window colour anchored to the selected row; the others centred), "Salvando..." held 24 frames,
the game's fades applied. The frog is field sprite 0x81 from ROM, on a host xorshift (never the
guest RNG), one tick per new guest frame.

Which picture a row shows (verify round 1): the RAM is ahead of the native picture. A re-paged
box is drawn over the next frames (LV/TIME on the next one, the strings within 2, the title's
BG1 names 3-4 frames after a redraw) and a cursor move's palette swap (the game rewrites the
boxes' map palette numbers; BG palette 2 = selected, 3 = dimmed, both static) can reach the
screen up to 3 frames late. So a native box is a row's live picture only when its entry has
been the same for 3 frames, its pixels were stable for one, (title) the names were redrawn at
least 7 frames ago (the redraw's cleared BG1 map reaches the screen at 4-5, the names at 6: from 5
on, a box was taken without its name for 1-2 frames, final verify), and its **pixel** style (the box fill is a palette-2 or a palette-3 colour)
is the one wanted. Until a move has reached the native picture the list keeps the previous
selection (as the game's own picture does). Fallbacks, in order: the capture cache (stricter:
entry 4 frames, stable 2, names 12; stable 1 on the first steady frame after a fade the box was shown through, whose content only changed brightness), the last trustworthy live picture of that entry, the other
style remapped (colour pairs learned from an entry seen in both styles, else the OBJ portrait /
icon palette pairs; LV and portrait columns from the native box already showing that entry in that
style), the live box itself if its pixels are steady (names redrawn 5+ frames ago; an entry never
seen yet), the previous picture of that entry for up to 20 frames after its content changed
(saved over / copied onto / erased: round 8, the slot saved over showed an empty box for 3 frames
after "Salvando..."), the empty frame with the number.
Rows are drawn down to the bar, so a 320-line view shows four rows and part of a fifth.

Round 8 (user report: the file submenu flashed when opening, its outline lost pixels, the
feather was cut in the text speed window, the window colour picker smeared the boxes around it):
round 7 told the prompt window apart from the boxes by comparing the native picture with the
cached box pictures, so a white border over a white box border went missing, the feather was cut
where it matched, a changed window colour made everything differ (strips of the boxes pasted
around the window), and the RAM rectangle, which leads the pixels, pasted box pieces for a frame
when a prompt opened. A prompt is BG0 (priority 0, enabled exactly while one is open) plus the
OBJs of priority 0 (its text and the feather; every box sprite is priority 1-2, measured on the
submenu, erase / copy question, text speed, window colour and overwrite states), so
`render_prompt_layer` draws exactly those from VRAM / OAM / PAL RAM (text BG with flips, 4/8 bpp,
mosaic; OBJs regular and affine, 1D/2D mapping) and the window is that picture, moved with the
list. The prompt kind changes up to 3 frames before the next window is drawn (submenu -> erase
question: the submenu jumped to the centred place and the header read "Apagar" over it), so the
placement and the header are decided when a window appears or changes (its BG0 extent) and kept
while it stays. Films of 12 flows at 240x160, 384x216 and 569x320: native frames identical to 5da5f2c
(1092 compared).

Round 8b (user requests on 2a1e863):
- An anchored prompt opened for the second native box (the colour picker, the submenu) sits
  against the band's top edge; it was clamped by the layer's bounding box, which includes the
  feather, so on the first option (the feather's tip above the window) the whole window bobbed
  with the feather. The layer now moves by one translation clamped by the window (BG0) alone.
- The frog stays on the right half (its range starts at W/2 + 10), always moves the way it faces
  (straight up / down or a wall ahead: it turns first), at most 3 little hops or 2 big jumps in a
  row, then thinks 3-6 s. tools: frog trace lines with MOTHER3_SAVE_VIEW_TRACE=1.
- (Superseded by round 9: per save, kept by the slot store.) Window colour: the picker changes BG
  palette 2 entry 13 only (the boxes' and the prompts' fill, measured), the choice lands in the
  file's RAM header entry (+0x21) and is lost when the slot store re-pages the entry. The save
  screen kept the last colour confirmed with A (KEYINPUT: A
  pressed more recently than B when the picker closes) in mother3_save_screen.ini next to
  config.ini and shows it on the selected box (fill pixels; in the OBJ columns only the ones joined
  to the background) and the prompts (entry 13 drawn with it); the picker's own preview shows as
  the game draws it. The header block always uses the default colour.
- Header block 19 px tall (compact: 1 px white edge): descenders (g, p) are no longer cut.
- Review of 8b (11 agents; 6 confirmed, all fixed): a reopened picker showed the game's palette
  (Pura after the slot store re-paged the entry) with its cursor on the kept Morango, so while the
  picker is up the view shows the colour under the picker's cursor (gSomeBlend+0x41CA, read only
  while the prompt kind is still the picker: after A the field is the submenu's, "Cor da Janela"
  = 4 = Coco) from the measured table 675C 7FDC 733F 5BFF 5F7F 7B5C 6FDB; the confirm is "A was the
  last of A/B while the picker was up, or the file's colour byte changed", and a state load, a rewind
  or the list closing forgets the picker (no frame-number comparison across timelines); the file is
  replaced with std::filesystem::rename and "kept" is logged only on success; the frog's feet are
  at H - 4 (air frames reach 20 rows up; the band edge cut one) and the compact bar has little hops
  only, without the bob (its 16 px had no room for the arc).

Round 9 (user report on 2dff4b4):
- "The first slot's second party member is black": a solid black square after a power-on (save
  states hid it: their PAL RAM already held the palettes). The portraits' OBJ palettes are filled
  per box (selected OBJ 7 / 6, dimmed OBJ 0 / 1, first / second member) from the entries' parties
  only by the request menuSaveSelect makes after a cursor move (gSomeBlend+0xC5C0 = the cursor
  entry's colour, +0xC5B8 = the other entry, +0xC5B4 |= 8, +0xC5B5 |= 2; served next frame into
  PAL RAM) and by the list's menu init (before the opening paging). The slot store re-pages boxes
  without a move (the prefetch worker, the copy destination at A on a file, the opening, a
  restore, a slot file read again), so a box kept the previous entry's palettes: after a power-on
  the dimmed second-portrait palette was all zero and 01's second member was drawn and cached as a
  black square (125 frames of one boot film; 0 after), and portraits were drawn in another
  party's colours. Each such page now makes the same request (`request_box_palettes`; not while
  the list fades, the request writes PAL RAM directly: the opening, a restore and a re-read file
  ask once the fade is over). A dimmed second portrait is still darker than the first (its own
  art and the game's dimming, OBJ 6 -> 1, measured on the native 2-slot list and identical under
  GBARECOMP_FORCE_INTERP=1); the view's restyle maps OBJ 6 -> 1 too. tools:
  (dev notes) (power-on to the title list), blacksq.py, truth2.py.
- Round 10: the frog list still opened with the dimmed box's portraits black for the whole
  fade-in (16 frames, then one blank card while the post-fade request recoloured them): the
  init's request (`sub_0803E738`; C5B5 bit 1 -> `sub_0803FF50(+0xC5B8 entry)`) is served the frame
  before the opening hook pages the slots. Asking again is served only once the list runs, after
  the fade's target is taken, straight into PAL RAM (a full-bright 1-frame flash, measured).
  `other_box_portraits` does `sub_0803FF50`'s work on the paged entry in the opening hook: per
  party member i, `gMenuData` (literal 0x0803FF70) blob entry 0x23 palette
  `gUnknown_080C69B8[character]` (literal 0x0803FF8C; character 2's and 4's outfit exceptions)
  into the palette buffer (gSomeBlend+0x2750+0x200+32i) and the fade's target
  (gSomeBlend+0xC624+0x200+32i). The values equal the game's own serve (`35AD 0000 0000 00D3...`,
  (dev notes)); the portraits fade in with the card.
- The selected box's fill changes hue frame to frame during the list's fade-in: the game's own
  fade (the native picture does the same).
- The window colour is per save, not one for the whole screen (round 8b kept the last colour
  picked for every slot: wrong). The view's colour code is gone (no mother3_save_screen.ini, no
  picker tracking, no tint); the screen shows the game's palette, and the slot store keeps each
  file's pick (mother3_save_slots.cpp "window colour picks"): the title picker writes the colour
  into the file's RAM entry (+0x21) and the pending bits (0x0200F92D); the store sees a native box's
  colour byte change while the picker was the prompt (within 30 ticks), with the rest of the entry
  equal to its slot's stored entry, and records `slot = colour, hash of the entry without +0x21` in
  `<save>.slots/window_colours.ini` (tmp + rename). The slot's directory entry is its stored
  entry with that colour as long as the stored entry is the same (saved over / copied onto / erased:
  the pick no longer applies and is dropped at the next write); paging, keys, resolution and the
  header view all see it, so a pick no longer makes the RAM entry differ from the slot (erase / copy
  right after a pick were refused as "unresolved" before). No save file is rewritten for a pick.
  Continuar applies the file's colour: a title load with no colour pending for that box makes the
  entry's colour the pending one (sub_0804F3EC applies it to gSave+0x81E after the load; the header
  composer sub_08051CF4 writes gSave+0x81E into +0x21 at the next save, so the file keeps it).
  The list's opening colour: the list's menu init (sub_0803EEA0) asks for the cursor entry's
  colour one frame before setMenuSaveSelect pages the opening slot, so a picked file opened in the
  default colour; the opening hook writes the paged entry's colour into the menu's palette buffer
  (gSomeBlend+0x2750, BG 2/13; the only entry a colour changes, measured), which becomes the fade's
  target 3 frames later. After a restore with the list open the cursor entry's colour is asked for
  as a cursor move does. tools: (dev notes) (pick, move, restart, Continuar,
  01, frog list, erase after a pick, save over a picked slot), colour9b.py (01 + empty 02: quick
  reload after a pick, own colour back, Continuar, quick leave), opentest.py, paldiff.py, cont.py.
- The view's row content key leaves +0x21 out (a pick made the file a new, never-captured content:
  its box went empty behind the submenu); the recent / provisional pictures keep the box palette
  they were taken with and, like the cache and the restyle template, are recoloured to the palette
  as it is now (no pixel of a Morango box natively has the default fill colour: measured). The
  dimmed restyle maps the second portrait's OBJ 6 -> 1.
- Three reviews (15 + 12 + 5 agents). Fixed: an identity header read (01/02 in their own natives)
  put the chip's colour back into RAM, so a quick B + A after a pick read as "own colour back"
  (identity reads inside an operation now carry the picks of 01/02, `picks_into_header`; a change
  right after a save operation is never a pick); the Continuar seed is made only for Continuar's
  load (LR inside sub_0804F3EC: the A press that opens the submenu loads too), stays until the
  game left the title and gSave+0x81E holds the colour (taking it back on the next tick left the
  game in the old colour), goes on a failed load (prompt action newly 0x19, or the title still up
  3 s later), and survives a restore into its window; leaving the list (sub_080506CC(5)) writes the
  0x0200F926 colour bits back into the RAM entries, so a pick also sets them; the host's per-slot
  pending copies are cleared when a title list opens (the menu engine's entry clears the guest
  bits, sub_0803F038) and with a slot's pick when it gets a new entry; a pick is dropped after the
  slot file write (03..98) or the chip header write (01/02) succeeded, AUTO is left to the entry
  hash (its write is asynchronous); an unreadable window_colours.ini is never written over (merged
  once readable, this session's changes and removals winning); the store directory is created.

Verify round 2: the pictures (capture cache, last live pictures, learned colour pairs, empty
frames with their palette) are pictures of content, keyed by entry, style and list (frog/title),
so they now survive list closes, state loads and view-size changes (each used to start from
nothing: rows the game had drawn were empty boxes again); past 400 pictures the cache starts
over. Cached pictures and empty frames are recoloured to the box palette on screen (another
file's window colour). A box whose pixels changed only because the opening fade ended, or (frog
list) only because a cursor move swapped its palette, is still its row's live picture (a 1-frame
flash of empty boxes at the end of every fade; dimmed portraits on the first frame of a move). A
selected row remapped from its dimmed picture takes its LV and portrait columns (x 28-59, OBJ
only) from the box that now shows it selected, once that box holds the entry 2 frames: a colour
remap cannot recover the portraits' selected colours (several dimmed colours are one black).
Prompts: pasted from the RAM rectangle plus a margin (8 px left/top, 3 right/bottom) in which
only pixels that differ from a known picture below are kept (the option windows' feather and left
border), a white line along a side of the window is part of it (the colour window's top edge is
the box's), and the backdrop between the boxes reached from the edge is never pasted (it was a
black notch beside the option windows).

The old "known" garbled portrait of the prologue AUTO was the autosave's (party data from the
menu's stale buffer, see AUTO), not the game's.

## AUTO

A native game save written by the game's own `sub_080515DC` into a native index bound to AUTO,
chained from `nullsub_3` (the last call of the overworld frame step, LR `0x080050E7` only):
the hook snapshots the RAM header, `0x0200F920+0..0x10` and the menu's party buffer
(`gSomeBlend+0x2CB0`, 0x150 bytes), pages AUTO into native 0 and returns into
`sub_0803F0A4(gSomeBlend+0x2CB0)` (the party buffer, as the menu's init `sub_0803ECC0` fills it),
then `sub_0803C4DC(0)` (palette snapshot, as the START menu does) and then `sub_080515DC(0)`, each
returning into `nullsub_3`; the last re-entry restores the snapshots and resumes at the original
LR. Strict static: 0 misses. The party-buffer step is load-bearing (verify round 1): the header
composer `sub_08051CF4` loops over `gSomeBlend.partyCount` (`+0x2DFA`) members of that buffer;
outside the menu it is stale (0 after Continuar: no portrait; 0x256E in engine mode 7, the
chapter-1 opening: the loop overwrote EWRAM up to the interrupt table and the exe died).

States are never captured inside the chain (or inside a save operation, or the title names
redraw): `gbarecomp::runtime_set_state_capture_guard` (save_seams.h) makes the runtime skip that
rewind point, defer an F-key/menu save-state by a frame and refuse a TCP `savestate_save` with
the reason; their host halves are not in a state (a point on the autosave's lag frame restored
into a reset game). Defence in depth: a primitive call with no host operation while the tags
say a box is paged (a state from elsewhere restored mid-save) reads through the tags and writes
nothing (notice "Save interrompido..."). Stack: SP 0x03007DC0 at the hook, lowest 0x03006D94 inside the save
(the native frog save goes below 0x03006B64); a hook frame below 0x03007D00 is refused.

Trigger: the 4th consecutive frame with engine 2..7, `gGame.mode` 0, script idle, no transition,
in a room different from the armed one. Arming (no save, the room becomes the armed one) after
any frame whose engine mode is outside 2..7 (title, menus, battle, naming, game over, new game,
the Try Again respawn), after a load and after any state load / rewind / Reiniciar (restore
generation). Going back and forth through a door saves at each entry. The record goes to a
background writer (AUTO, then index.mods; latest wins). An AUTO that is not written (auto.mods
held by another program or read-only -- checked before the chain --, unreadable or of another
format, a failed write found by the writer, a failed chained save) posts the notice "Não foi
possível gravar o save AUTO: ..." once per run of failures (verify round 2: it was silent). The chip and the manual slots are never
written during an autosave; nothing but the autosave writes AUTO's data (an erase from the title
list is allowed).

Guest timing: an autosave runs the game's save code (palette snapshot + save serialisers, the
sector I/O answered by the host) inside the frame that triggers it, 4 frames after entering the
room; the measured cost and the lockstep comparison are in the round-7 report
(`WIDESCREEN_MOTHER3.md`, "Round 7 saves integration").

Toggle: `config.ini [Enhancements] autosave` (default 1), `MOTHER3_AUTOSAVE=0/1` (overrides,
tests), Melhorias > Opções do jogo > "Salvamento automático" (persisted by the engine through
`RunOptions::ui_extra_persist_keys`). Denylist: `MOTHER3_AUTOSAVE_DENY=room,room` plus the built-in
list: room 5 (outside Flint's house, chapter 1). Its music starts with the door transition, not the
room, so any save made there continues in silence until the next room change; base_bd0394b does the
same with those bytes in native slot 1 (verify round 2: 14 of 14 AUTO captures there). Rooms 11 and
130 load without one one-track sound player (0x08C22EF4; main BGM right), natively too: not denied.

## Save states, rewind, reset

Since round 45 the players' build has no save states and no rewind: only the Reiniciar row applies to it. The other
rows describe the test build (`-DGBARECOMP_TEST_TOOLS=ON`: `--load-state`, TCP); older sections of this file that
mention state loads, rewinds or fast-forward are the record of what was tested then.

| Event | 01/02 (chip) | 03..AUTO | Binding |
|---|---|---|---|
| Rewind, Reiniciar | kept (engine) | untouched | from RAM; the list re-pages on a restore |
| F-key / menu / TCP / `--load-state` | kept (`RunOptions::state_load_keeps_battery_save`, MOTHER 3 only) | untouched | from the state's RAM, validated against the live directory |

A state loaded while a list is open re-pages both boxes, so what the box shows is the slot as it
is now and a confirmed overwrite goes there. Outside the list a stale tag (the slot changed since
the state) makes the operation refuse.

## Engine seams (gbarecomp, generic, with tests)

- `save_seams.h` (`save_seams_tests`): `runtime_save_path()`, `runtime_restore_generation()`,
  `RunOptions::state_load_keeps_battery_save`, `GbaSave::read_flash_range` / `write_flash_range`
  (dirty only on change), `runtime_set_state_capture_guard()` (opt-in: no capture while the
  game's host state spans a frame boundary), `runtime_post_notice()` (game notices: a toast in
  the UI, `notice: ...` on stdout).
- `ini_section.h`: `RunOptions::ui_extra_persist_keys` (game BOOL items persisted in
  `[Enhancements]`; updates the line a reader honours when a section is repeated).
- `present_filter.h` (`present_filter_tests`): `RunOptions::present_filter`, TCP `screenshot`
  `"present": true`.

## Debug switches

| Switch | Effect |
|---|---|
| `MOTHER3_SAVESLOTS=0` | native 2-slot game (no store, no list logic, no autosave) |
| `MOTHER3_SAVESLOTS_TRACE=1` | log list moves, prefetch pages, list ticks with input, composed headers |
| `MOTHER3_SAVESLOTS_OPEN=NN` | force the list's opening slot (tests) |
| `MOTHER3_SAVESLOTS_PREFETCH=0` | no worker prefetch (rows never visited show the empty frame) |
| `MOTHER3_SAVESLOTS_OPEN_REDRAW=1` | also redraw the title names right after the list opens (the pre-round-1 behaviour; names flashed out for 3-4 frames) |
| `MOTHER3_AUTOSAVE=0/1` | autosave off / on (overrides config.ini) |
| `MOTHER3_AUTOSAVE_DENY=r,r` | extra rooms where the autosave never fires; `-r` takes room r off the built-in list (tests: `-5`) |
| `MOTHER3_SAVE_VIEW=0` | no save screen (the native 2-box list) |
| `MOTHER3_SAVE_VIEW_FAKE=1` | test source: 99 rows over the native 2 (presentation tests without a store) |
| `MOTHER3_SAVE_VIEW_TRACE=1` | log every row's picture source per presented frame |

Logs: `[m3-saves] …` (store, operations, list, autosave), `[mother3:saveview] …` (screen).

## Tests

- `mother3_save_tests` (host): checksums, header composition, binding rules, payload, index,
  store files (back-up, `.bak` fallback, `.corrupt`, `.tmp` leftovers, AUTO writer, blocked dir),
  unavailable slots (locked, unreadable and not movable, identity v2, payload v2, AUTO) and the
  AUTO failure report.
- gbarecomp: `save_seams_tests`, `present_filter_tests`.
- Headless game tests: implementer A ((dev notes)), presentation B
  ((dev notes)), integration ((dev notes):
  `integ.py` flows by navigation, `suite.py`/`autosave.py`/`t*.py` A's regression on the
  integrated build, `cmp.py` + `jobs_*.txt` lockstep against `base_bd0394b.exe` and the naming
  build); results in `WIDESCREEN_MOTHER3.md` "Round 7 saves integration".
