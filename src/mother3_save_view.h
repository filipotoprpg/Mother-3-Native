#pragma once

// MOTHER 3 PT-BR save / file screen (docs/SAVE_SLOTS.md, design SAVE_DESIGN.md
// section 2): the game's own save list (menu 0x10, mode 7 = frog "Salvar",
// mode 8 = title "Abrir") recomposed on the PRESENTED picture
// (RunOptions::present_filter): black bars, a header block, a brown band with
// the row above peeking out under the top bar, two full rows and a third cut
// off, the selected row shifted right, the slot number bottom-left of each
// row, the battle list's bobbing arrows (up hidden on the first entry, down on
// the last), the game's prompts pasted live, its fades, and a frog hopping
// about in the bottom bar.
//
// Presentation only. Every box is the game's own rendering, captured from the
// native picture (its two boxes at native (0, 16 + 72k), 240x64) and cached
// per content; nothing here writes guest memory or changes the canonical
// frame, frame hashes or a plain TCP screenshot.
//
// Integration (the slot store, WP2/WP3): the view needs, every presented
// frame, a SaveListModel. The default source is the native 2-slot list read
// from guest RAM (save_list_native_model). The slot store installs its own
// source with set_save_list_source(), typically starting from
// save_list_native_model() (which fills active/mode/header/native keys) and
// then setting rows = 99, last_is_auto, cursor (virtual) and key/empty for
// every row from its directory with save_view_entry_key(). Which native box
// shows which row is derived from the keys: a native box whose RAM header
// entry has the same key as a row IS that row's live picture. Scrolling is
// derived from cursor changes: +-1 scrolls, a wrap (UP on the first entry,
// DOWN on the last) slides the window to the other end, anything else jumps.
// The window is linear (nothing above the first entry or below the last).

#include <cstdint>

#include "runtime.h"

namespace mother3 {

enum class SaveHeader : std::uint8_t {
    Save,    // "Salvar"  (frog list, mode 7)
    Load,    // "Abrir"   (title file list, mode 8)
    Erase,   // "Apagar"  (title erase confirmation)
    Copy,    // "Copiar para NN" (title copy confirmation; copy_target)
};

struct SaveListModel {
    static constexpr int kMaxRows = 99;
    bool active = false;          // the list owns the screen (menu 0x10, mode 7/8)
    int mode = 7;                 // 7 frog, 8 title
    int rows = 2;                 // list entries; 99 = 01..98 + AUTO
    int cursor = 0;               // selected entry, 0..rows-1
    bool last_is_auto = false;    // entry rows-1 is labelled "AUTO"
    SaveHeader header = SaveHeader::Save;
    int copy_target = -1;         // entry for "Copiar para NN" (-1: none)
    int native_cursor = 0;        // native box under the game's cursor (0/1)
    std::uint32_t native_key[2] = {0, 0};  // key of RAM header entry 0/1
    // Per entry: content key (save_view_entry_key of its directory entry)
    // and whether it is an empty slot (the "Vazio" box).
    std::uint32_t key[kMaxRows] = {};
    bool empty[kMaxRows] = {};
    // An empty row whose file exists but could not be read (kept, never
    // overwritten): drawn "Bloqueado" instead of "Vazio".
    bool locked[kMaxRows] = {};
    // False while the native boxes may still be incomplete for reasons the
    // pixels cannot show (the title list's BG1 names after a re-page): live
    // boxes are shown but not cached.
    bool capture_ok = true;
    // Frames since the native boxes were last re-paged or the title's BG1
    // names were last redrawn (both boxes' names vanish for 3-4 frames after
    // a redraw). Title boxes are trusted as live pictures from 5 on.
    int settle = 1000;
};

// Fills `model` for the frame on screen; returns model->active.
using SaveListSource = bool (*)(SaveListModel* model);

// Key of a 0x64-byte directory entry (the RAM header entry layout). Two rows
// with equal keys show the same box picture (the number is drawn by the host).
std::uint32_t save_view_entry_key(const std::uint8_t* entry);

// The native 2-slot list from guest RAM: active predicate, mode, header word
// (prompt kind / action), native cursor and keys, rows = 2.
bool save_list_native_model(SaveListModel* model);

// Installs the list model source (null: the native one).
void set_save_list_source(SaveListSource source);

// The list is on screen (cheap; guest RAM only). The view glue keeps the
// frame a plain native picture while this holds.
bool save_view_active();

// A slot's content changed (save, erase, copy, autosave): forget its cached
// pictures. key 0 forgets everything.
void save_view_invalidate(std::uint32_t key);

// The list band's rows for a view `height` pixels tall, as the view lays
// them out: (whole rows under the peek row << 8) | pixels of the cut row
// below them (216: 2 + 34; 160: 2 + 10; 240: 2 + 58; 320: 4 + 10). A pure
// function of the size, so the slot store's worker prefetch can order its
// pages from the guest thread's view size without reading anything back
// from the presentation (its schedule must not depend on which frames were
// presented).
int save_view_band_rows(int height);

// Feedback for the slot store's worker prefetch (thread-safe; the window may
// present from another thread):
// - whether the view has cached a dimmed picture of the entry with this key
//   in list `mode` (7 frog, 8 title), i.e. a worker page of it was really
//   captured (not only on screen long enough to be);
// - list frames the view has presented (new guest frames with the list on).
// With every frame presented at a fixed view size these answer the same on
// every run, so the worker's schedule is a function of the guest's input
// there; when frames are skipped (a slow PC, a minimised window) the
// worker waits for or re-pages what the view missed instead.
bool save_view_has_dimmed(int mode, std::uint32_t key);
std::uint64_t save_view_presented_frames();

// The list's palette is faded (opening / closing fade, from guest PAL RAM and
// the menu's target palette, as the view measures it): the view caches
// nothing while it is. Guest memory only, so the worker prefetch can wait
// for it deterministically.
bool save_view_list_faded();

// RunOptions::present_filter for the game in any of its languages, null otherwise or
// when MOTHER3_SAVE_VIEW=0. MOTHER3_SAVE_VIEW_FAKE=1 installs a test source:
// 99 rows over the native 2 (05/12/37/AUTO repeat 01/02, the rest empty).
gbarecomp::PresentFilterFn save_view_filter(const char* builtin_sha1);

}  // namespace mother3
