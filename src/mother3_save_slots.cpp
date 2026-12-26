// mother3_save_slots.cpp -- see mother3_save_slots.h.
//
// Guest facts (decomp asm, BL scan of the PT-BR ROM; all JP-identical code):
//   header (RAM) 0x020050C0, 0x120 bytes; 0xF4 reach flash. +4 = "last used"
//     native index, entry k at +8 + 0x64k, +0xD0 global block, +0xF0 checksum,
//     +0x11C status (b0 flash present, b1 flash error, b5 done, b6 global
//     pending). +0x11D..+0x11F are never addressed by game code (static scan,
//     (dev notes)): +0x11D = current file,
//     +0x11E/+0x11F = tag of native 0/1 (the virtual slot paged there).
//   Every caller of the primitives sits under one of the hooked operations:
//     sub_080512CC boot/rescan, sub_08051448 load, sub_080515DC save,
//     sub_0805173C erase, sub_08051678 copy (load src + save dst),
//     sub_080517AC ending mark, sub_08051840 global block.
//   All primitive calls pass count 1 and a stack (IWRAM) buffer.
//   sub_080515DC / sub_08051678 return values: 0 -> sound 0xE5 + message
//     0x1A / 0x1B ("save/copy failed"); sub_0805173C has no failure path.
#include "mother3_save_slots.h"

#include "mother3_save_names.h"
#include "mother3_save_store.h"
#include "mother3_save_view.h"
#include "mod_function_hooks.h"
#include "runtime.h"
#include "runtime_arm.h"
#include "runtime_bus_bridge.h"
#include "save_seams.h"
#include "test_tools.h"
#include "gba_bus.h"
#include "ui_text.h"

#include <algorithm>
#include <cctype>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace mother3::saveslots {
namespace {

using namespace mother3::save;

// AUTO suspended by the debug menu (set_autosave_suspended).
std::atomic<bool> g_autosave_suspended{false};

constexpr const char* kHookId = "mother3.save-slots";

// ---- guest addresses ---------------------------------------------------------
constexpr std::uint32_t kHdr = 0x020050C0u;
constexpr std::uint32_t kPlus4 = kHdr + 4;
constexpr std::uint32_t kStatus = kHdr + 0x11C;
constexpr std::uint32_t kCurFile = kHdr + 0x11D;
constexpr std::uint32_t kTag = kHdr + 0x11E;           // + k
constexpr std::uint32_t kColourBits = 0x0200F926u;     // gUnknown_0200F920 + 6
constexpr std::uint32_t kFlashFlags = 0x02015D98u;     // gUnknown_0200F920 + 0x6478
constexpr std::uint32_t kTimerHandler = 0x02005204u;   // gIntrHandlers slot (flash timer)
constexpr std::uint32_t kFlashTimerNum = 0x02015F20u;
constexpr std::uint32_t kFlashTimerReg = 0x02015F24u;
constexpr std::uint32_t kFlashTimerIntr = 0x08091085u; // sub_08091084 | thumb
constexpr std::uint32_t kEngineMode = 0x02004848u;
constexpr std::uint32_t kGameMode = 0x02005C00u;
constexpr std::uint32_t kScriptState = 0x0200F080u;
constexpr std::uint32_t kCurRoom = 0x0200C3ACu;
constexpr std::uint32_t kTransition = 0x0200C3C4u;

inline std::uint32_t entry_addr(int k) { return kHdr + 8u + 0x64u * std::uint32_t(k); }

// ---- hooked functions ----------------------------------------------------------
constexpr std::uint32_t kFnRead = 0x08052208u, kFnWrite = 0x080522A8u;
constexpr std::uint32_t kFnRescan = 0x080512CCu, kFnLoad = 0x08051448u, kFnSave = 0x080515DCu;
constexpr std::uint32_t kFnCopy = 0x08051678u, kFnErase = 0x0805173Cu, kFnWipe = 0x0805179Cu;
constexpr std::uint32_t kFnMark = 0x080517ACu, kFnGlobal = 0x08051840u;
constexpr std::uint32_t kFnProbe = 0x080521A4u, kFnChipErase = 0x080523B8u;
constexpr std::uint32_t kFnNullsub3 = 0x08005350u;
constexpr std::uint32_t kFnPalSnap = 0x0803C4DCu;      // sub_0803C4DC(0)
// The menu's party buffer (gSomeBlend+0x2CB0): CharStats* [5] at +0, party
// count u16 at +0x14A (gSomeBlend+0x2DFA, "partyCount"), playable count at
// +0x14C. sub_0803F0A4(buffer) fills it from gSave.party (the menu engine's
// init sub_0803ECC0 calls it through sub_0803F068). The save's header
// composer sub_08051CF4 copies the party (ids, levels) from it, so the
// autosave, which runs outside the menu, fills it first and puts the
// previous bytes back after the save: in engine mode 7 the same bytes hold
// other data (party count read 0x256E in every mode-7 state, verify round 1).
constexpr std::uint32_t kFnPartyBuffer = 0x0803F0A4u;
constexpr std::uint32_t kPartyBuf = 0x02018CD8u;
constexpr std::uint32_t kPartyBufBytes = 0x150u;
constexpr std::uint32_t kFnSetMenuSaveSelect = 0x0804C3E0u;
// List logic (WP3).
constexpr std::uint32_t kFnNavigate = 0x080534C8u;      // navigate1DMenuChecked
constexpr std::uint32_t kFnMenuSaveSelect = 0x0804D9FCu; // the list's per-frame handler
constexpr std::uint32_t kMenuSaveSelectEnd = 0x0804DB54u;
constexpr std::uint32_t kFnFrogA = 0x0804F334u;         // frog list: A on the cursor's box
constexpr std::uint32_t kFnTitleInit = 0x08056E68u;     // title: "files exist" bit
constexpr std::uint32_t kFnProgression = 0x080707C4u;   // Sound Player: progression of native k
constexpr std::uint32_t kFnPlaySound = 0x0800399Cu;     // play_sound(id)
constexpr std::uint16_t kSoundBuzz = 0xD6;              // the title list's "not possible"
constexpr std::uint32_t kListMode = 0x02004100u;
constexpr std::uint32_t kCurrentMenu = 0x0201A288u;     // gSomeBlend.currentMenu
constexpr std::uint32_t kMenuFocus = 0x02016028u + 0x44F2u;   // gSomeBlend+0x44F2 flags: b0 got input, b3 BG1 text drawn
constexpr std::uint32_t kPending = 0x0200F92Cu;         // gUnknown_0200F920 + 0xC / + 0xD
constexpr std::uint32_t kFieldStepReturn = 0x080050E7u; // LR of the BL nullsub_3 in sub_08004FB4 (gm path)
constexpr std::uint32_t kAutosaveMinSp = 0x03006C00u + 0x1100u;

enum class Op { Rescan, Load, Save, Erase, Copy, Mark, Global, Autosave };
const char* op_name(Op o) {
    switch (o) {
        case Op::Rescan: return "rescan";
        case Op::Load: return "load";
        case Op::Save: return "save";
        case Op::Erase: return "erase";
        case Op::Copy: return "copy";
        case Op::Mark: return "mark";
        case Op::Global: return "global";
        case Op::Autosave: return "autosave";
    }
    return "?";
}

struct Ctx {
    Op op = Op::Rescan;
    std::uint32_t lo = 0, hi = 0;      // function body: nested calls have LR inside
    std::uint32_t sp = 0;
    int k = 0;                         // native index operated on (save/load/erase/mark)
    int dst = -1;                      // copy destination
    int bind[2] = {1, 2};
    bool resolved[2] = {true, true};
    bool autosave = false;
    std::uint16_t plus4 = 0;           // RAM +4 at entry
    std::array<Sector, 6> staged{};
    unsigned staged_mask = 0;
    bool header_done = false;
    bool committed = false;
    bool failed = false;
};

// ---- state -------------------------------------------------------------------------
struct State {
    bool enabled = false;
    std::string rom_sha1;
    SlotStore store;
    bool store_tried = false;
    std::vector<Ctx> ctx;
    // chip directory (01/02) as last parsed from the chip header sectors
    Sector chip_hdr[2]{};
    bool chip_hdr_known = false;
    Entry chip_entry[2]{};
    std::uint16_t chip_plus4 = 0;
    std::uint8_t chip_global[kGlobalBytes]{};
    bool chip_valid = false;
    std::uint64_t seen_gen = 0;
    std::uint64_t last_wipe_backup = 0;
    // autosave
    bool autosave_on = true;
    bool autosave_disabled_session = false;
    enum class Chain { Idle, AwaitParty, AwaitPal, AwaitSave } chain = Chain::Idle;
    std::uint32_t chain_lr = 0, chain_sp = 0;
    std::uint64_t chain_tick = 0;
    std::uint8_t snap_hdr[0x120]{};
    std::uint8_t snap_f920[0x10]{};
    std::uint8_t snap_party[kPartyBufBytes]{};
    bool need_arm = true;
    int retry_ticks = 0;
    int armed_room = -1;
    int consec_room = -1;
    int consec = 0;
    std::uint64_t ticks = 0;
    std::uint64_t autosaves = 0;
    std::uint32_t min_sp = 0xFFFFFFFFu;
    std::vector<int> deny;
    bool trace = false;
    // list (WP3)
    std::uint64_t list_gen = ~0ull;    // restore generation the list was last paged for
    std::uint32_t list_ticks = 0;      // menuSaveSelect calls since the last move
    int prefetch = 0;                  // worker schedule position in `order` (-1: pass done)
    std::vector<int> order;            // this pass's order (prefetch_order), empty: not built yet
    int win_top = -1;                  // the view's window, mirrored (0-based first full row; -1: opening)
    bool worker_off_screen = false;    // the worker holds the old cursor of a wrap
    std::set<std::uint64_t> shown;     // contents the view captured from a worker (shown_key), this session
    int view_height = 160;             // the view's height (extended_view_frame, guest thread)
    int hold_margin = 1;               // worker hold past the view's capture (MOTHER3_SAVESLOTS_HOLD_MARGIN, tests)
    int clear_ticks = 0;               // list ticks since the list's palette last faded
    int confirm_ticks = 0;             // ticks the worker waited for the view's capture after its hold
    std::uint64_t paged_at = 0;        // the view's presented-frame count at the worker's last page
    bool missed = false;               // a page moved on uncaptured (its frames not presented)
    std::uint64_t missed_at = 0;       // the view's presented-frame count then
    int retries = 0;                   // misses with frames presented since the view's last capture
    std::uint64_t cut_key = 0;         // a worker content the last move paged away uncaptured (shown_key)
    int near = 0;                      // entries of the pass's order on screen now or one key press away
    bool no_prefetch = false;          // MOTHER3_SAVESLOTS_PREFETCH=0 (debug)
    // Title pending text speed / window colour per virtual slot (0x0200F92C/D
    // bits of a native index, normalised to native 0's layout; bit 7 = present).
    std::uint8_t pend_c[kSlotCount + 1]{};
    std::uint8_t pend_d[kSlotCount + 1]{};
    // Window colour picks per slot (see "window colour picks" below).
    struct Pick {
        std::uint8_t colour = 0;
        std::uint32_t base = 0;   // pick_base() of the slot's own entry when picked
    };
    std::map<int, Pick> picks;
    bool picks_loaded = false;
    bool picks_unreadable = false;      // the file exists but could not be read: never written over
    std::set<int> picks_touched;        // slots picked / unpicked / dropped while the file was unreadable
    bool op_since_tick = false;         // a save operation ran since the last frame tick (it rewrites the RAM header)
    int seeded_k = -1;                  // the native box whose pending colour the host set for a Continuar
    std::uint8_t seeded_prev = 0, seeded_val = 0, seeded_col = 0;
    unsigned seeded_action = 0;
    int seeded_ticks = 0;
    bool open_palettes = false;         // ask for the portraits' palettes once the list's fade-in is over
    int seen_slot[2] = {0, 0};          // last tick's slot / colour byte per native index (title list)
    int seen_colour[2] = {-1, -1};
    int picker_ticks = 1000;            // ticks since the colour picker was last the prompt
};
// The title list's BG1 names need a redraw (mode 8 paging; see chain_redraw).
bool g_names_dirty = false;
// Frames since the native boxes last changed for good (paging, title names
// redrawn); the view caches captures only from 12 on (SaveListModel::capture_ok):
// the title's BG1 names appear 3-4 frames after a redraw (measured), so 4 was too early.
std::atomic<int> g_names_settle{0};
constexpr int kTitleCaptureSettle = 12, kFrogCaptureSettle = 6;

State& S() {
    static State s;
    return s;
}

// ---- guest memory --------------------------------------------------------------------
void guest_read(std::uint32_t addr, std::uint8_t* out, std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) out[i] = bus_read_u8(addr + std::uint32_t(i));
}
void guest_write(std::uint32_t addr, const std::uint8_t* in, std::size_t n) {
    std::size_t i = 0;
    if ((addr & 3u) == 0)
        for (; i + 4 <= n; i += 4)
            bus_write_u32(addr + std::uint32_t(i), std::uint32_t(in[i]) | std::uint32_t(in[i + 1]) << 8 |
                                                       std::uint32_t(in[i + 2]) << 16 |
                                                       std::uint32_t(in[i + 3]) << 24);
    for (; i < n; ++i) bus_write_u8(addr + std::uint32_t(i), in[i]);
}

gba::GbaSave* chip() {
    gba::GbaBus* b = gbarecomp::active_bus();
    return b ? &b->save() : nullptr;
}

bool chip_sector(unsigned s, std::uint8_t* out) {
    gba::GbaSave* c = chip();
    return c && c->read_flash_range(std::size_t(s) * kSector, out, kSector);
}

int own_return(ArmCpuState* cpu, std::uint32_t r0) {
    cpu->R[0] = r0;
    const std::uint32_t lr = cpu->R[14];
    cpu->R[15] = lr & ~1u;
    if (lr & 1u) cpu->cpsr |= CPSR_T_BIT;
    else cpu->cpsr &= ~CPSR_T_BIT;
    return 1;
}

// ---- chip directory ----------------------------------------------------------------------
void parse_chip() {
    State& s = S();
    Sector h0{}, h1{};
    if (!chip_sector(0, h0.data()) || !chip_sector(1, h1.data())) return;
    if (s.chip_hdr_known && h0 == s.chip_hdr[0] && h1 == s.chip_hdr[1]) return;
    const bool first = !s.chip_hdr_known;
    s.chip_hdr[0] = h0;
    s.chip_hdr[1] = h1;
    s.chip_hdr_known = true;
    const Sector* v = header_valid(h0.data()) ? &h0 : header_valid(h1.data()) ? &h1 : nullptr;
    s.chip_valid = v != nullptr;
    for (int k = 0; k < 2; ++k) {
        if (v) std::memcpy(s.chip_entry[k].data(), v->data() + kEntryOffset + kEntryBytes * k, kEntryBytes);
        else s.chip_entry[k].fill(0);
    }
    s.chip_plus4 = v ? std::uint16_t((*v)[4] | (*v)[5] << 8) : 0;
    if (v) std::memcpy(s.chip_global, v->data() + kGlobalOffset, kGlobalBytes);
    else std::memset(s.chip_global, 0, kGlobalBytes);
    if (!first && s.trace)
        std::fprintf(stderr, "[m3-saves] chip header changed: 01 %s, 02 %s\n",
                     entry_valid(s.chip_entry[0].data()) ? "valid" : "empty",
                     entry_valid(s.chip_entry[1].data()) ? "valid" : "empty");
}

void load_picks();

void ensure_store() {
    State& s = S();
    if (s.store_tried) return;
    const std::string path = gbarecomp::runtime_save_path();
    if (path.empty()) return;
    s.store_tried = true;
    parse_chip();
    s.store.open(path, s.rom_sha1, s.chip_plus4);
    load_picks();
}

// The slot's entry as stored (chip header for 01/02, the slot file otherwise).
Entry raw_entry(int v) {
    State& s = S();
    if (v == 1 || v == 2) {
        parse_chip();
        return s.chip_entry[v - 1];
    }
    ensure_store();
    return s.store.entry(v);
}

// ---- window colour picks ---------------------------------------------------------------------
// The title's "Cor da Janela" picker changes the window colour of ONE file: the
// game writes it into that file's RAM header entry (+0x21, the byte the list
// takes the selected box's colour from) and into the title's pending bits
// (0x0200F92D, applied to gSave+0x81E by Continuar, sub_0804F3EC). Natively
// the RAM entry keeps it until the next header write puts it on the chip; the
// slot store re-pages entries from the files, so the pick was lost as soon as
// the box was paged again (round 9: moving away and back showed Pura again).
// The store keeps each pick: the slot's directory entry is its stored entry
// with +0x21 replaced, as long as the stored entry is the one the pick was
// made on (anything else in it changed = the file was saved over, copied onto
// or erased: that entry's own colour counts again). Host file only
// (<save>.slots/window_colours.ini); no save data is rewritten for a pick.
// The game's next save of that file writes the colour into it anyway (the
// header composer sub_08051CF4 copies gSave+0x81E into +0x21, and Continuar
// applies the file's colour, below).
constexpr std::size_t kColourByte = kEntryColourOffset;
constexpr std::uint32_t kPromptKind = 0x02016028u + 0x41C8u;   // gSomeBlend+0x41C8: 2 = colour picker

// (round 50) The name does not count: it is written in the letters of the
// language that runs. A pick made before that counted it.
std::uint32_t pick_base(const Entry& e, bool with_name = false) {
    std::uint32_t h = 0x811C9DC5u;
    for (std::size_t i = 0; i < kEntryBytes; ++i) {
        h ^= i == kColourByte || (!with_name && i >= 0x36 && i < 0x46) ? 0u : e[i];
        h *= 0x01000193u;
    }
    return h;
}

bool pick_applies(const State::Pick& p, const Entry& raw) {
    return entry_valid(raw.data()) && (p.base == pick_base(raw) || p.base == pick_base(raw, true)) && raw[kColourByte] != p.colour;
}

std::filesystem::path picks_path() {
    const State& s = S();
    if (!s.store.is_open()) return {};
    return s.store.directory() / "window_colours.ini";
}

enum class PicksFile { Missing, Read, Unreadable };
PicksFile read_picks(std::map<int, State::Pick>* out) {
    const std::filesystem::path p = picks_path();
    std::error_code ec;
    if (p.empty() || !std::filesystem::exists(p, ec)) return ec ? PicksFile::Unreadable : PicksFile::Missing;
    std::ifstream in(p, std::ios::binary);
    if (!in) return PicksFile::Unreadable;
    std::string line;
    while (std::getline(in, line)) {
        int v = 0;
        unsigned c = 0, base = 0;
        if (std::sscanf(line.c_str(), " %d = %u %x", &v, &c, &base) == 3 && v >= 1 && v <= kSlotCount && c < 7)
            (*out)[v] = State::Pick{std::uint8_t(c), std::uint32_t(base)};
    }
    return in.bad() ? PicksFile::Unreadable : PicksFile::Read;
}

void load_picks() {
    State& s = S();
    if (s.picks_loaded || !s.store.is_open()) return;
    s.picks_loaded = true;
    if (read_picks(&s.picks) == PicksFile::Unreadable) {
        // Held by another program (a sync tool, an antivirus): never written
        // over until it has been read (save_picks), or the other saves' picks
        // would be lost (review of round 9).
        s.picks_unreadable = true;
        std::fprintf(stderr, "[m3-saves] window_colours.ini could not be read: picks kept in memory\n");
    } else if (!s.picks.empty()) {
        std::fprintf(stderr, "[m3-saves] window colour picks: %zu\n", s.picks.size());
    }
}

// Written to a .tmp and renamed over the old file in one step; a failure keeps
// the previous file. Picks that no longer apply to a readable slot are dropped.
void save_picks() {
    State& s = S();
    const std::filesystem::path p = picks_path();
    if (p.empty()) return;
    if (s.picks_unreadable) {
        std::map<int, State::Pick> disk;
        if (read_picks(&disk) == PicksFile::Unreadable) {
            std::fprintf(stderr, "[m3-saves] window_colours.ini still unreadable: not written\n");
            return;
        }
        // This session's picks win, its removals too (a slot picked back to
        // its own colour or given a new entry here is not brought back).
        for (const auto& [v, pk] : disk)
            if (!s.picks_touched.count(v)) s.picks.emplace(v, pk);
        s.picks_touched.clear();
        s.picks_unreadable = false;
    }
    std::error_code dec;
    std::filesystem::create_directories(p.parent_path(), dec);
    for (auto it = s.picks.begin(); it != s.picks.end();) {
        const int v = it->first;
        const bool readable = v < 3 || s.store.unavailable(v) == SlotStore::Unavail::None;
        if (readable && !pick_applies(it->second, raw_entry(v))) it = s.picks.erase(it);
        else ++it;
    }
    std::filesystem::path tmp = p;
    tmp += ".tmp";
    bool ok = false;
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (out) {
            out << "; MOTHER 3: window colour picked per save on the title (slot = colour 0-6, entry hash)\n";
            for (const auto& [v, pk] : s.picks) {
                char row[32];
                std::snprintf(row, sizeof row, "%02d=%u %08X\n", v, unsigned(pk.colour), unsigned(pk.base));
                out << row;
            }
            out.flush();
            ok = bool(out);
        }
    }
    std::error_code ec;
    if (ok) {
        std::filesystem::rename(tmp, p, ec);
        ok = !ec;
    }
    if (!ok) std::filesystem::remove(tmp, ec);
    if (!ok) std::fprintf(stderr, "[m3-saves] window colour picks NOT written (%s)\n", p.string().c_str());
}

// The slot's directory entry: its stored entry, with the window colour picked
// for it (if that pick still applies).
Entry dir_entry(int v) {
    Entry e = raw_entry(v);
    State& s = S();
    if (!s.picks.empty()) {
        const auto it = s.picks.find(v);
        if (it != s.picks.end() && pick_applies(it->second, e)) e[kColourByte] = it->second.colour;
    }
    return e;
}

// A new entry was written for v (saved, copied onto, erased, ending mark):
// its pick goes for good, even if a later write brings back the same bytes
// (review of round 9: an erased slot's pick came back with an identical copy).
// The host's copy of the slot's title pending colour (pend_d, see
// pending_take) goes too: it belonged to the old entry (third review).
void drop_pick(int v) {
    State& s = S();
    if (v >= 1 && v <= kSlotCount) s.pend_d[v] = 0;
    if (s.picks_unreadable) s.picks_touched.insert(v);   // a pick on disk not read yet goes too
    const bool had = s.picks.erase(v) > 0;
    if (had || s.picks_unreadable) save_picks();
    if (had) std::fprintf(stderr, "[m3-saves] window colour pick of slot %02d dropped (new entry)\n", v);
}

// Header sector `h` as the chip has it, with the picks of 01/02 (identity reads
// inside an operation). Only a valid header is touched (its checksum is fixed).
void picks_into_header(Sector* h) {
    if (S().picks.empty() || !header_valid(h->data())) return;
    bool changed = false;
    for (int k = 0; k < 2; ++k) {
        std::uint8_t* e = h->data() + kEntryOffset + kEntryBytes * std::size_t(k);
        Entry cur{};
        std::memcpy(cur.data(), e, kEntryBytes);
        const auto it = S().picks.find(k + 1);
        if (it == S().picks.end() || !pick_applies(it->second, cur)) continue;
        e[kColourByte] = it->second.colour;
        changed = true;
    }
    if (changed) fix_header_checksum(h->data());
}

void note_generation() {
    State& s = S();
    const std::uint64_t g = gbarecomp::runtime_restore_generation();
    if (g == s.seen_gen) return;
    s.seen_gen = g;
    s.ctx.clear();
    if (s.chain != State::Chain::Idle) {
        std::fprintf(stderr, "[m3-saves] machine restored during an autosave: chain dropped\n");
        s.chain = State::Chain::Idle;
    }
    s.need_arm = true;
    s.consec = 0;
    std::memset(s.pend_c, 0, sizeof s.pend_c);
    std::memset(s.pend_d, 0, sizeof s.pend_d);
    s.seen_colour[0] = s.seen_colour[1] = -1;   // a restored machine's colour bytes are no pick
    s.picker_ticks = 1000;
    // A machine restored inside a Continuar's seed window (an image the
    // test tools took during the transition) still holds the seeded bits: the seed
    // stays tracked so it is taken back as usual. Any other restored machine's
    // pending bits are its own (third review of round 9).
    if (s.seeded_k >= 0 && bus_read_u8(kPending + 1) != s.seeded_val) s.seeded_k = -1;
    s.seeded_ticks = 0;
}

// ---- the list model for the save view (mother3_save_view.h) -----------------------------------
// Row keys/empties per virtual slot, rebuilt on the game thread (frame start
// and after every header/slot write); the present filter reads the snapshot
// (the window may present from another thread) plus the tag bytes.
struct ListSnapshot {
    std::mutex m;
    std::uint32_t key[kSlotCount]{};
    bool empty[kSlotCount]{};
    bool locked[kSlotCount]{};
    bool ok = false;
};
ListSnapshot& snap() {
    static ListSnapshot s;
    return s;
}
void refresh_snapshot() {
    std::uint32_t key[kSlotCount];
    bool empty[kSlotCount];
    bool locked[kSlotCount];
    for (int v = 1; v <= kSlotCount; ++v) {
        const Entry e = dir_entry(v);
        key[v - 1] = mother3::save_view_entry_key(e.data());
        empty[v - 1] = !entry_valid(e.data());
        locked[v - 1] = S().store.unavailable(v) != SlotStore::Unavail::None;
    }
    ListSnapshot& sn = snap();
    std::lock_guard<std::mutex> lk(sn.m);
    std::memcpy(sn.key, key, sizeof key);
    std::memcpy(sn.empty, empty, sizeof empty);
    std::memcpy(sn.locked, locked, sizeof locked);
    sn.ok = true;
}

bool list_source(mother3::SaveListModel* out) {
    if (!mother3::save_list_native_model(out)) return false;
    if (!S().enabled) return true;
    {
        ListSnapshot& sn = snap();
        std::lock_guard<std::mutex> lk(sn.m);
        if (!sn.ok) return true;   // native 2-row list until the first frame tick
        std::memcpy(out->key, sn.key, sizeof sn.key);
        std::memcpy(out->empty, sn.empty, sizeof sn.empty);
        std::memcpy(out->locked, sn.locked, sizeof sn.locked);
    }
    auto bound = [](int k) {
        const int t = bus_read_u8(kTag + std::uint32_t(k));
        return (t >= 1 && t <= kSlotCount) ? t : k + 1;
    };
    out->rows = kSlotCount;
    out->last_is_auto = true;
    out->settle = g_names_settle.load();
    // The title's BG1 names need 12 frames after a re-page or redraw; the
    // frog list draws a re-paged entry within 2 frames (LV/TIME next frame,
    // strings within 2: measured), which the view's own key-age (4) and
    // stability (2 equal frames) checks already cover.
    out->capture_ok = out->settle >= (out->mode == 8 ? kTitleCaptureSettle : kFrogCaptureSettle);
    out->cursor = bound(out->native_cursor) - 1;
    if (out->header == mother3::SaveHeader::Copy) out->copy_target = bound(1 - out->native_cursor) - 1;
    return true;
}

// ---- binding --------------------------------------------------------------------------------
Binding resolve_native(int k) {
    Entry ram{};
    guest_read(entry_addr(k), ram.data(), kEntryBytes);
    const std::uint8_t tag = bus_read_u8(kTag + std::uint32_t(k));
    Entry d{};
    if (tag >= 1 && tag <= kSlotCount) d = dir_entry(tag);
    Binding b = resolve_binding(k, tag, ram.data(), (tag >= 1 && tag <= kSlotCount) ? d.data() : nullptr);
    if (!b.resolved) {
        std::string diff;
        for (std::size_t i = 0; i < kEntryBytes && diff.size() < 120; ++i)
            if (ram[i] != d[i]) {
                char t[24];
                std::snprintf(t, sizeof t, " +%02zX:%02X/%02X", i, ram[i], d[i]);
                diff += t;
            }
        std::fprintf(stderr, "[m3-saves] native %d tag %d: RAM entry differs from slot %02d (%s)\n",
                     k, tag, int(tag), diff.c_str());
    }
    return b;
}

void set_colour_bits(int k, std::uint8_t colour) {
    std::uint8_t b = bus_read_u8(kColourBits);
    if (k == 0) b = std::uint8_t((b & ~0x1Cu) | ((colour & 7u) << 2));
    else b = std::uint8_t((b & 0x1Fu) | ((colour & 7u) << 5));
    bus_write_u8(kColourBits, b);
}

void page(int k, int v) {
    g_names_settle = 0;
    const Entry e = dir_entry(v);
    guest_write(entry_addr(k), e.data(), kEntryBytes);
    bus_write_u8(kTag + std::uint32_t(k), std::uint8_t(v == k + 1 ? 0 : v));
    set_colour_bits(k, e[kEntryColourOffset]);
}

// The slot native index k shows, from its tag alone (no content check): the
// list's view of the binding.
int bound_slot(int k) {
    const int t = bus_read_u8(kTag + std::uint32_t(k));
    return (t >= 1 && t <= kSlotCount) ? t : k + 1;
}

// Title pending overrides (R1 8.8/8.9, sub_0804F3EC applies them on Continuar):
// 0x0200F92C native 0 = flag 0x40 + bits 2-3, native 1 = flag 0x80 + bits 4-5
// (text speed); 0x0200F92D native 0 = flag 0x40 + bits 0-2, native 1 = flag
// 0x80 + bits 3-5 (window colour). They belong to the file shown in that box:
// when a native index is re-paged, they move with the virtual slot.
void pending_take(int k, int v) {
    State& s = S();
    std::uint8_t c = bus_read_u8(kPending), d = bus_read_u8(kPending + 1);
    const std::uint8_t fl = k == 0 ? 0x40 : 0x80;
    s.pend_c[v] = (c & fl) ? std::uint8_t(0x80 | (k == 0 ? (c >> 2) & 3 : (c >> 4) & 3)) : 0;
    s.pend_d[v] = (d & fl) ? std::uint8_t(0x80 | (k == 0 ? d & 7 : (d >> 3) & 7)) : 0;
    c = std::uint8_t(c & ~(k == 0 ? 0x4Cu : 0xB0u));
    d = std::uint8_t(d & ~(k == 0 ? 0x47u : 0xB8u));
    bus_write_u8(kPending, c);
    bus_write_u8(kPending + 1, d);
}
void pending_give(int k, int v) {
    State& s = S();
    std::uint8_t c = bus_read_u8(kPending), d = bus_read_u8(kPending + 1);
    if (s.pend_c[v] & 0x80)
        c = std::uint8_t(c | (k == 0 ? 0x40 | ((s.pend_c[v] & 3) << 2) : 0x80 | ((s.pend_c[v] & 3) << 4)));
    if (s.pend_d[v] & 0x80)
        d = std::uint8_t(d | (k == 0 ? 0x40 | (s.pend_d[v] & 7) : 0x80 | ((s.pend_d[v] & 7) << 3)));
    s.pend_c[v] = s.pend_d[v] = 0;
    bus_write_u8(kPending, c);
    bus_write_u8(kPending + 1, d);
}

// Paging from the list: like page(), and in the title list the pending
// settings of the box follow its file.
void page_list(int k, int v) {
    const int old = bound_slot(k);
    const bool title = bus_read_u8(kListMode) == 8;
    if (old == v) {
        page(k, v);   // refresh the entry (directory may have changed)
        return;
    }
    if (title) pending_take(k, old);
    page(k, v);
    if (title) pending_give(k, v);
}

// The save list (menu 0x10) is the running menu in mode 7 (frog) or 8 (title).
bool list_on_screen() {
    const int mode = bus_read_u8(kListMode);
    return bus_read_u8(kEngineMode) == 9 && bus_read_u8(kCurrentMenu) == 0x10 && (mode == 7 || mode == 8);
}

// A window colour picked on the title list (see "window colour picks"): the
// colour byte of a native box changed from one tick to the next, the box still
// bound to the same slot, while the picker was (just) the prompt, and the rest
// of its RAM entry is the slot's stored entry. Picking the file's own colour
// back drops the pick.
void adopt_colour_picks() {
    State& s = S();
    const bool title = bus_read_u8(kEngineMode) == 9 && bus_read_u8(kListMode) == 8;
    if (title && bus_read_u16(kPromptKind) == 2) s.picker_ticks = 0;
    else if (s.picker_ticks < 1000) ++s.picker_ticks;
    if (!title || s.chain != State::Chain::Idle) {
        s.seen_colour[0] = s.seen_colour[1] = -1;
        s.op_since_tick = false;
        return;
    }
    // A load / save / copy / erase rewrites the RAM header from the (composed)
    // chip header: what changed then is no pick, it is the new baseline.
    const bool after_op = s.op_since_tick;
    s.op_since_tick = false;
    for (int k = 0; k < 2; ++k) {
        const int v = bound_slot(k);
        Entry ram{};
        guest_read(entry_addr(k), ram.data(), kEntryBytes);
        const int col = ram[kColourByte];
        const bool changed = s.seen_slot[k] == v && s.seen_colour[k] >= 0 && col != s.seen_colour[k];
        s.seen_slot[k] = v;
        s.seen_colour[k] = col;
        if (!changed || after_op || s.picker_ticks > 30 || col >= 7) continue;
        const Entry raw = raw_entry(v);
        if (!entry_valid(raw.data())) continue;
        Entry probe = ram;
        probe[kColourByte] = raw[kColourByte];
        if (probe != raw || dir_entry(v)[kColourByte] == col) continue;
        if (s.picks_unreadable) s.picks_touched.insert(v);
        if (col == raw[kColourByte]) s.picks.erase(v);
        else s.picks[v] = State::Pick{std::uint8_t(col), pick_base(raw)};
        // The box's colour bits (0x0200F926), as page() keeps them: leaving
        // the title list (sub_080506CC(5)) writes them back into the RAM
        // entries, so with the old colour there a quick B after a pick read
        // as "own colour picked back" (second review of round 9).
        set_colour_bits(k, std::uint8_t(col));
        save_picks();
        refresh_snapshot();
        std::fprintf(stderr, "[m3-saves] window colour %d picked for slot %02d (native %d)\n", col, v, k);
    }
}

// Continuar (sub_0804F3EC: load, then the title's pending window colour of
// that box into gSave+0x81E, in the same call). With none pending, the file's
// own colour (its directory entry, a pick included) is made the pending one
// for that call only, so the game plays with the colour the list shows for
// that save (and its next save keeps it). Without a pick this is the colour
// the load brings anyway (the header composer writes gSave+0x81E into +0x21).
// Only Continuar's load (LR inside sub_0804F3EC): the A press that opens a
// file's submenu is a load too, and a pending colour left there would follow
// the slot number to whatever save later sits in it (review of round 9). The
// bits stay until the game leaves the title (taking them back on the next
// tick left the game in the file's old colour, measured: the colour reaches
// gSave+0x81E later in the transition); if the load failed, they go.
constexpr std::uint32_t kFnContinue = 0x0804F3ECu, kContinueEnd = 0x0804F51Cu;
constexpr std::uint32_t kPromptActionAddr = 0x02016028u + 0x41CCu;   // gSomeBlend+0x41CC
constexpr std::uint32_t kSaveWindowColour = 0x02004860u + 0x81Eu;    // gSave+0x81E
void seed_pending_colour(int k, int v) {
    State& s = S();
    const std::uint8_t fl = k == 0 ? 0x40 : 0x80;
    const std::uint8_t prev = bus_read_u8(kPending + 1);
    if (prev & fl) return;
    const unsigned col = dir_entry(v)[kColourByte] & 7u;
    const std::uint8_t d = std::uint8_t((prev & ~(k == 0 ? 0x47u : 0xB8u)) | fl | (k == 0 ? col : col << 3));
    bus_write_u8(kPending + 1, d);
    s.seeded_k = k;
    s.seeded_prev = prev;
    s.seeded_val = d;
    s.seeded_col = std::uint8_t(col);
    s.seeded_action = bus_read_u16(kPromptActionAddr);
    s.seeded_ticks = 0;
}
// Frame tick. The seed goes back once it did its work: the game left the
// title and gSave+0x81E holds the colour (the bits left in place followed the
// slot into a later title list, e.g. after a Game Over "No", second review of
// round 9). It goes back too when the load failed: sub_0804F3EC's failure path
// sets the prompt action (gSomeBlend+0x41CC) to 0x19, its "could not load"
// message, and stays on the title (a 0x19 left from an earlier failure is not
// taken for a new one; the title held 3 s after a seed is a failure too).
void unseed_pending_colour() {
    State& s = S();
    if (s.seeded_k < 0) return;
    ++s.seeded_ticks;
    bool done = false;
    if (bus_read_u8(kEngineMode) != 9) {
        done = bus_read_u8(kSaveWindowColour) == s.seeded_col || s.seeded_ticks > 300;
    } else {
        const unsigned action = bus_read_u16(kPromptActionAddr);
        done = (action == 0x19 && s.seeded_action != 0x19) || s.seeded_ticks > 180;
    }
    if (!done) return;
    if (bus_read_u8(kPending + 1) == s.seeded_val) bus_write_u8(kPending + 1, s.seeded_prev);
    s.seeded_k = -1;
}

void request_box_palettes(int cursor);

int wrap_slot(int v) { return ((v - 1) % kSlotCount + kSlotCount) % kSlotCount + 1; }

// Copy destination of `src` (design section 0): the first empty manual slot
// after it (wrapping, AUTO excluded); none empty: the next manual slot (the
// game's overwrite question protects it). 0 = none.
int copy_destination(int src) {
    const int start = (src >= 1 && src <= kLastManualSlot) ? src : 0;
    for (int i = 1; i <= kLastManualSlot; ++i) {
        const int v = (start + i - 1) % kLastManualSlot + 1;
        if (v != src && !entry_valid(dir_entry(v).data()) &&
            (v < 3 || S().store.unavailable(v) == SlotStore::Unavail::None))
            return v;
    }
    const int v = start % kLastManualSlot + 1;
    return v != src ? v : 0;
}

// The newest valid slot: index.mods' last write when it is still valid, else
// the valid slot with the newest file time (01/02 have none: they come after
// any valid host slot only when nothing newer is known). 0 = none valid.
int newest_valid_slot() {
    State& s = S();
    ensure_store();
    const int lw = s.store.is_open() ? s.store.index().last_written : 0;
    if (lw >= 1 && lw <= kSlotCount && entry_valid(dir_entry(lw).data())) return lw;
    int best = 0;
    std::uint64_t best_t = 0;
    for (int v = 3; v <= kSlotCount; ++v) {
        const SlotRecord* r = s.store.record(v);
        if (r && entry_valid(r->entry.data()) && (best == 0 || r->time > best_t)) {
            best = v;
            best_t = r->time;
        }
    }
    if (best) return best;
    // 01/02 only: the chip's "last used" index (+4) first, as the native
    // title list does (verify round 1: a .sav with +4 = 1 opened on 01).
    parse_chip();
    const int last_used = (s.chip_valid && s.chip_plus4 <= 1) ? s.chip_plus4 + 1 : 1;
    if (entry_valid(dir_entry(last_used).data())) return last_used;
    for (int v = 1; v <= 2; ++v)
        if (entry_valid(dir_entry(v).data())) return v;
    return 0;
}

// Title list (mode 8) opens on the newest slot written, AUTO included.
int title_opening_slot() {
    const int v = newest_valid_slot();
    return v ? v : last_manual_slot();
}

// ---- operations -------------------------------------------------------------------------------
Ctx* top() {
    State& s = S();
    return s.ctx.empty() ? nullptr : &s.ctx.back();
}

void index_note(int v, bool written, bool manual_use) {
    State& s = S();
    ensure_store();
    if (!s.store.is_open()) return;
    IndexRecord& ix = s.store.index();
    if (written) {
        ix.last_written = v;
        ix.last_written_time = unix_now();
    }
    if (manual_use && v >= 1 && v <= kLastManualSlot) ix.last_manual = v;
    s.store.save_index();
}

std::string slot_label(int v) {
    if (v == kAutoSlot) return "AUTO";
    char b[8];
    std::snprintf(b, sizeof b, "%02d", v);
    return b;
}

// A manual write that did not happen (design C2): loud log + host notice.
void notice_not_written(const char* verb, int v, const std::string& user_why) {
    const std::string text = std::string("Não foi possível ") + verb + " o save {0}: {1}. O save anterior foi mantido.";
    gbarecomp::runtime_post_notice(gbarecomp::tr_fill(text.c_str(), {slot_label(v), user_why}), 6.0f);
}

// An autosave that was not written (verify round 2: it was silent). Once per
// run of failures: the next AUTO written re-arms it.
bool g_auto_fail_noticed = false;
void notice_auto_not_written(const std::string& user_why) {
    if (g_auto_fail_noticed) return;
    g_auto_fail_noticed = true;
    gbarecomp::runtime_post_notice(gbarecomp::tr_fill("Não foi possível fazer o salvamento automático: {0}. "
                                                      "O save AUTO anterior foi mantido.", {user_why}), 6.0f);
}
std::string auto_error_reason(const std::string& err) {
    if (err.find("backup") != std::string::npos || err.find("replacement") != std::string::npos)
        return gbarecomp::tr("o arquivo está em uso por outro programa");
    if (err.find("could not be read") != std::string::npos) return gbarecomp::tr("o arquivo não pôde ser lido");
    return gbarecomp::tr("erro ao gravar o arquivo");
}

// Slots whose files were read again (SlotStore::retry_unavailable): the list
// model, and a native box showing one of them gets its real entry (so the
// game's overwrite question sees a save that is there).
void after_slots_reread(const std::vector<int>& changed) {
    refresh_snapshot();
    if (!list_on_screen()) return;
    for (int v : changed)
        for (int k = 0; k < 2; ++k)
            if (bound_slot(k) == v) {
                page(k, v);
                if (bus_read_u8(kListMode) == 8) g_names_dirty = true;
                // The portraits' palettes of the entry now there: asked for
                // on the next list tick that is not fading (request_box_palettes).
                S().open_palettes = true;
                std::fprintf(stderr, "[m3-saves] native %d re-paged: slot %02d was read again\n", k, v);
            }
}

// Applies finished AUTO writes; a failed one is noticed.
void poll_store() {
    std::string err;
    if (S().store.poll(&err)) {
        refresh_snapshot();
        notice_auto_not_written(auto_error_reason(err));
    }
}

// Startup / first-use notice for slots that could not be read.
void notice_unavailable_once() {
    State& s = S();
    static bool done = false;
    if (done || !s.store.is_open() || !s.store.any_unavailable()) return;
    done = true;
    std::vector<std::string> slots;
    for (int v = 3; v <= kSlotCount; ++v)
        if (s.store.unavailable(v) != SlotStore::Unavail::None) slots.push_back(slot_label(v));
    std::string list;
    for (std::size_t i = 0; i < slots.size(); ++i)
        list += (i == 0 ? "" : i + 1 == slots.size() ? gbarecomp::tr(" e ") : ", ") + slots[i];
    gbarecomp::runtime_post_notice(gbarecomp::tr_fill(slots.size() == 1
                                       ? "O save {0} não pôde ser lido e não será substituído."
                                       : "Os saves {0} não puderam ser lidos e não serão substituídos.", {list}), 8.0f);
}

// Preflight of a manual write (C2), before the game writes anything: refused,
// the game shows its own "could not save" message (save, copy) and a notice
// says why. 01 and 02 live in the battery save file (round 44: a protected
// folder lost them without a word, the runtime's later write just failed).
bool write_preflight(const char* op, const char* verb, int v) {
    State& s = S();
    std::string why, user;
    if (v < 3) {
        if (s.store.battery_writable(&why, &user)) return true;
        std::fprintf(stderr, "[m3-saves] %s INTO %02d REFUSED: %s\n", op, v, why.c_str());
        notice_not_written(verb, v, user.empty() ? gbarecomp::tr("o arquivo está protegido ou em uso") : user);
        return false;
    }
    if (s.store.unavailable(v) != SlotStore::Unavail::None) {
        // A file that could not be read when the store opened: read it again
        // now. Whatever it holds, the player has not seen it (the list showed
        // the slot as empty, so the game asked no overwrite question): refuse
        // this write either way; the list shows the slot as it really is.
        const std::vector<int> changed = s.store.retry_unavailable(true);
        if (!changed.empty()) after_slots_reread(changed);
        if (s.store.unavailable(v) == SlotStore::Unavail::None) {
            std::fprintf(stderr, "[m3-saves] %s INTO %02d REFUSED: its file became readable just now\n", op, v);
            notice_not_written(verb, v, gbarecomp::tr("o arquivo acabou de ficar disponível; confira o save e tente novamente"));
            return false;
        }
    }
    if (!s.store.healthy(&why)) user = gbarecomp::tr("a pasta de saves não está disponível ou o disco está cheio");
    else if (!s.store.slot_writable(v, &why, &user)) {
        if (user.empty()) user = gbarecomp::tr("o arquivo está protegido ou em uso");
    } else {
        return true;
    }
    std::fprintf(stderr, "[m3-saves] %s INTO %02d REFUSED: %s\n", op, v, why.c_str());
    notice_not_written(verb, v, user);
    return false;
}

// Commit of a save into v >= 3 (design 1.5 step 1): one atomic file write.
void commit_slot(Ctx& c, int v, const std::uint8_t* entry) {
    State& s = S();
    if (c.staged_mask != 0x3Fu) {
        std::fprintf(stderr, "[m3-saves] SAVE INTO %02d INCOMPLETE (sectors 0x%02X): not written\n", v,
                     c.staged_mask);
        c.failed = true;
        if (!c.autosave) notice_not_written("gravar", v, gbarecomp::tr("os dados do jogo chegaram incompletos"));
        return;
    }
    int bad = 0;
    for (const auto& sec : c.staged) bad += sector_valid(sec.data()) ? 0 : 1;
    if (bad) {
        std::fprintf(stderr, "[m3-saves] SAVE INTO %02d: %d sector(s) fail the checksum: not written\n",
                     v, bad);
        c.failed = true;
        if (!c.autosave) notice_not_written("gravar", v, gbarecomp::tr("os dados do jogo chegaram corrompidos"));
        return;
    }
    SlotRecord r;
    r.slot = v;
    r.time = unix_now();
    r.rom_sha1 = s.rom_sha1;
    std::memcpy(r.entry.data(), entry, kEntryBytes);
    r.sectors = c.staged;
    if (v == kAutoSlot && c.autosave) {
        IndexRecord& ix = s.store.index();
        const IndexRecord before = ix;
        ix.last_written = kAutoSlot;
        ix.last_written_time = r.time;
        if (!s.store.write_auto(r)) {   // AUTO + index.mods on the writer thread
            ix = before;
            c.failed = true;
            return;
        }
        ++s.autosaves;
        c.committed = true;
        return;
    }
    std::string err;
    const auto t0 = std::chrono::steady_clock::now();
    if (!s.store.write(r, &err)) {
        std::fprintf(stderr, "[m3-saves] SAVE INTO %02d NOT WRITTEN: %s (previous file kept)\n", v,
                     err.c_str());
        c.failed = true;
        notice_not_written("gravar", v, gbarecomp::tr("erro ao escrever o arquivo"));
        return;
    }
    c.committed = true;
    std::fprintf(stderr, "[m3-saves] saved slot %02d (room %u, %.1f ms)\n", v,
                 unsigned(entry[0x0A] | entry[0x0B] << 8),
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
}

// Erase / ending mark of v >= 3: the new entry with the existing data.
void commit_entry_only(Ctx& c, int v, const std::uint8_t* entry) {
    State& s = S();
    const SlotRecord* old = s.store.record(v);
    if (!old) {
        std::fprintf(stderr, "[m3-saves] %s of empty slot %02d: nothing to write\n", op_name(c.op), v);
        return;
    }
    SlotRecord r = *old;
    std::memcpy(r.entry.data(), entry, kEntryBytes);
    r.time = unix_now();
    std::string err;
    if (!s.store.write(r, &err)) {
        std::fprintf(stderr, "[m3-saves] %s OF %02d NOT WRITTEN: %s\n", op_name(c.op), v, err.c_str());
        c.failed = true;
        notice_not_written(c.op == Op::Erase ? "apagar" : "gravar", v, gbarecomp::tr("erro ao escrever o arquivo"));
        return;
    }
    c.committed = true;
    std::fprintf(stderr, "[m3-saves] %s slot %02d (valid=%d)\n", op_name(c.op), v,
                 entry_valid(entry) ? 1 : 0);
}

// A header sector write H by the guest (design 1.5). Returns false when the
// write must report failure.
bool header_write(Ctx* c, unsigned sec, const std::uint8_t* H) {
    State& s = S();
    parse_chip();
    Sector base{};
    chip_sector(sec, base.data());
    if (!c || c->op == Op::Rescan) {
        // Identity (boot, mode-14 rescan, verify invalidation): the native
        // game writes its RAM header, which it just read from the chip.
        gba::GbaSave* g = chip();
        if (!g || !g->write_flash_range(std::size_t(sec) * kSector, H, kSector)) return false;
        parse_chip();
        return true;
    }
    const int k = c->k;
    const int v = (k == 0 || k == 1) ? c->bind[k] : 0;
    const std::uint8_t* hentry = H + kEntryOffset + kEntryBytes * std::size_t(k);
    Entry e[2] = {s.chip_entry[0], s.chip_entry[1]};
    std::uint16_t plus4 = s.chip_valid ? s.chip_plus4 : 0;
    const std::uint8_t* global = s.chip_valid ? s.chip_global : H + kGlobalOffset;
    switch (c->op) {
        case Op::Save:
            if (v == 1 || v == 2) {
                std::memcpy(e[v - 1].data(), hentry, kEntryBytes);
                plus4 = std::uint16_t(v - 1);
            } else if (!c->header_done) {
                commit_slot(*c, v, hentry);
            }
            if (!c->header_done) {
                // A copy's save (nested under the copy context) writes the
                // destination, but the file in play and the frog list's
                // opening slot stay the source's. A save that was not
                // written changes neither (C2).
                bool in_copy = false;
                for (const Ctx& o : S().ctx) in_copy = in_copy || o.op == Op::Copy;
                if (!c->autosave && !c->failed) {
                    if (!in_copy) bus_write_u8(kCurFile, std::uint8_t(v));
                    index_note(v, true, !in_copy);
                }
            }
            break;
        case Op::Load: {
            // The copy's own load of its source (nested under the copy
            // context) only brings the data into RAM to write it elsewhere:
            // the file in play, the chip's last-used index and the frog
            // list's opening slot stay as they were (verify round 2).
            bool in_copy = false;
            for (const Ctx& o : S().ctx) in_copy = in_copy || o.op == Op::Copy;
            if (in_copy) break;
            if (v == 1 || v == 2) plus4 = std::uint16_t(v - 1);
            if (!c->header_done) {
                bus_write_u8(kCurFile, std::uint8_t(v));
                index_note(v, false, true);
                S().need_arm = true;
            }
            break;
        }
        case Op::Erase:
        case Op::Mark:
            if (v == 1 || v == 2) {
                std::memcpy(e[v - 1].data(), hentry, kEntryBytes);
                plus4 = std::uint16_t(v - 1);
            } else if (!c->header_done) {
                commit_entry_only(*c, v, hentry);
            }
            break;
        case Op::Global:
            global = H + kGlobalOffset;
            break;
        default:
            break;
    }
    // A new entry for v reached its storage: a colour picked for the old one
    // no longer applies (the new entry carries the game's own colour). 03..98:
    // the slot file is written synchronously (committed); 01/02: once the chip
    // write below succeeded. AUTO (written by the writer thread, which may
    // still fail and keep the old record): left to pick_applies, its new entry
    // always differs (room, time).
    const bool new_entry = !c->header_done && !c->failed && v >= 1 && v < kAutoSlot && !c->autosave &&
                           (c->op == Op::Save || c->op == Op::Erase || c->op == Op::Mark);
    if (new_entry && v >= 3 && c->committed) drop_pick(v);
    c->header_done = true;
    if (c->failed && v >= 3 && (k == 0 || k == 1) &&
        (c->op == Op::Save || c->op == Op::Erase || c->op == Op::Mark)) {
        // Not written: the box the game just composed (RAM entry k) goes
        // back to the slot's file, so the list shows what is on disk.
        const Entry d = dir_entry(v);
        guest_write(entry_addr(k), d.data(), kEntryBytes);
        refresh_snapshot();
    }
    const Sector out = compose_header(base.data(), e[0].data(), e[1].data(), plus4, global);
    if (c->autosave) {
        if (std::memcmp(out.data(), base.data(), kSector) != 0)
            std::fprintf(stderr, "[m3-saves] AUTOSAVE would change chip header %u: NOT written\n", sec);
        return true;
    }
    gba::GbaSave* g = chip();
    bool changed = false;
    if (!g || !g->write_flash_range(std::size_t(sec) * kSector, out.data(), kSector, &changed)) return false;
    parse_chip();
    if (new_entry && v <= 2) drop_pick(v);
    if (s.trace)
        std::fprintf(stderr, "[m3-saves] %s header %u composed (%s)\n", op_name(c->op), sec,
                     changed ? "chip changed" : "chip unchanged");
    return true;
}

bool identity_binding(const Ctx* c) {
    return !c || (c->bind[0] == 1 && c->bind[1] == 2);
}

// The header the guest reads inside an operation with a paged binding.
Sector guest_header_view(const Ctx& c, unsigned sec) {
    State& s = S();
    parse_chip();
    Sector base{};
    chip_sector(sec, base.data());
    if (!header_valid(base.data())) {
        Sector other{};
        chip_sector(sec ^ 1u, other.data());
        if (header_valid(other.data())) base = other;
    }
    const Entry e0 = dir_entry(c.bind[0]);
    const Entry e1 = dir_entry(c.bind[1]);
    const std::uint8_t* global = s.chip_valid ? s.chip_global : nullptr;
    std::uint8_t zero[kGlobalBytes]{};
    return compose_header(base.data(), e0.data(), e1.data(), c.plus4, global ? global : zero);
}

// ---- hooks: primitives -------------------------------------------------------------------------
// No host context while the tags say a native index is paged: the machine
// was restored inside an operation (a capture made before the capture guard
// existed, or a file from another build). The tags are guest state, so the
// binding they name is the operation's.
bool tags_paged() { return bus_read_u8(kTag) != 0 || bus_read_u8(kTag + 1) != 0; }
Ctx tag_context() {
    Ctx t;
    t.op = Op::Load;
    t.plus4 = bus_read_u16(kPlus4);
    for (int k = 0; k < 2; ++k) t.bind[k] = bound_slot(k);
    return t;
}

int on_read(ArmCpuState* cpu) {
    State& s = S();
    if (bus_read_u8(kStatus) & 2u) return 0;   // native early-out (flash error)
    note_generation();
    const unsigned sector = cpu->R[0] & 0xFFFFu;
    const std::uint32_t dst = cpu->R[1];
    const unsigned count = cpu->R[2] & 0xFFFFu;
    if (sector + count > 16) return 0;
    Ctx* c = top();
    Ctx from_tags;
    if (!c && tags_paged()) {
        from_tags = tag_context();
        c = &from_tags;
        std::fprintf(stderr, "[m3-saves] read %u with no operation: binding %02d/%02d from the tags\n", sector,
                     c->bind[0], c->bind[1]);
    }
    if (!c && s.trace) std::fprintf(stderr, "[m3-saves] read %u outside any operation\n", sector);
    if (cpu->R[13] < s.min_sp) s.min_sp = cpu->R[13];
    for (unsigned i = 0; i < count; ++i) {
        const unsigned sec = sector + i;
        Sector buf{};
        int k = 0, cp = 0, b = 0;
        if (sec < 2) {
            if (c && c->op != Op::Rescan && !identity_binding(c)) {
                buf = guest_header_view(*c, sec);
            } else {
                chip_sector(sec, buf.data());
                // Identity (01/02 in their own natives): the chip's header,
                // with the colours picked for 01/02, as the paged view has
                // them (review of round 9: a title load with the native pair
                // put the chip's own colour back into the RAM entry, so a
                // quick B + A after a pick read as "own colour picked back").
                if (c && c->op != Op::Rescan) picks_into_header(&buf);
            }
        } else if (slot_sector(sec, &k, &cp, &b)) {
            const int v = c ? c->bind[k] : k + 1;
            if (v == 1 || v == 2) {
                chip_sector(native_sector(v - 1, cp, b), buf.data());
            } else {
                ensure_store();
                const SlotRecord* r = s.store.record(v);
                if (r) buf = r->sectors[std::size_t(cp * 3 + b)];
                else buf.fill(0xFF);
            }
        } else {
            chip_sector(sec, buf.data());
        }
        guest_write(dst + 0x1000u * i, buf.data(), kSector);
    }
    return own_return(cpu, 1);
}

int on_write(ArmCpuState* cpu) {
    State& s = S();
    if (bus_read_u8(kStatus) & 2u) return 0;
    const unsigned sector = cpu->R[0] & 0xFFFFu;
    const std::uint32_t src = cpu->R[1];
    const unsigned count = cpu->R[2] & 0xFFFFu;
    if (sector + count > 16) return 0;
    note_generation();
    Ctx* c = top();
    if (cpu->R[13] < s.min_sp) s.min_sp = cpu->R[13];
    // The library's program path leaves its timer stopped (StopFlashTimer:
    // TM2CNT = 0; IE restored); mirror that lasting effect.
    bus_write_u32(0x04000108u, 0);
    if (!c && tags_paged()) {
        // Restored inside a save: its staged sectors are gone, and the RAM
        // header holds paged entries that must never reach the chip as 01/02.
        std::fprintf(stderr, "[m3-saves] WRITE OF SECTOR %u WITH NO OPERATION (machine restored inside a "
                             "save?): refused, nothing written\n", sector);
        static std::uint64_t noticed_gen = ~0ull;
        if (noticed_gen != gbarecomp::runtime_restore_generation()) {
            noticed_gen = gbarecomp::runtime_restore_generation();
            gbarecomp::runtime_post_notice(gbarecomp::tr("Save interrompido: nada foi gravado."));
        }
        return own_return(cpu, 0);
    }
    bool ok = true;
    for (unsigned i = 0; i < count && ok; ++i) {
        const unsigned sec = sector + i;
        Sector buf{};
        guest_read(src + 0x1000u * i, buf.data(), kSector);
        int k = 0, cp = 0, b = 0;
        if (sec < 2) {
            ok = header_write(c, sec, buf.data());
        } else if (slot_sector(sec, &k, &cp, &b)) {
            const int v = c ? c->bind[k] : k + 1;
            const bool autosave = c && c->autosave;
            if (autosave && v != kAutoSlot) {
                std::fprintf(stderr, "[m3-saves] autosave write to slot %02d refused\n", v);
                ok = false;
            } else if (v == kAutoSlot && !autosave) {
                std::fprintf(stderr, "[m3-saves] manual write to AUTO refused\n");
                ok = false;
            } else if (v == 1 || v == 2) {
                gba::GbaSave* g = chip();
                ok = g && g->write_flash_range(std::size_t(native_sector(v - 1, cp, b)) * kSector,
                                               buf.data(), kSector);
            } else if (c) {
                c->staged[std::size_t(cp * 3 + b)] = buf;
                c->staged_mask |= 1u << (cp * 3 + b);
            } else {
                ok = false;
            }
            if (!ok && c) c->failed = true;
        } else {
            gba::GbaSave* g = chip();
            ok = g && g->write_flash_range(std::size_t(sec) * kSector, buf.data(), kSector);
        }
    }
    refresh_snapshot();
    return own_return(cpu, ok ? 1u : 0u);
}

// ---- hooks: operations ---------------------------------------------------------------------------
struct OpInfo {
    std::uint32_t addr, end;
    Op op;
};
constexpr OpInfo kOps[] = {
    {kFnRescan, 0x08051448u, Op::Rescan}, {kFnLoad, 0x0805153Cu, Op::Load},
    {kFnSave, 0x08051678u, Op::Save},     {kFnCopy, 0x0805173Cu, Op::Copy},
    {kFnErase, 0x0805179Cu, Op::Erase},   {kFnMark, 0x08051840u, Op::Mark},
    {kFnGlobal, 0x08051908u, Op::Global},
};

int on_op(const OpInfo& info, ArmCpuState* cpu) {
    State& s = S();
    note_generation();
    s.op_since_tick = true;
    ensure_store();
    poll_store();
    parse_chip();
    const std::uint32_t lr = cpu->R[14] & ~1u;
    while (!s.ctx.empty() && !(lr >= s.ctx.back().lo && lr < s.ctx.back().hi)) s.ctx.pop_back();
    Ctx c;
    c.op = info.op;
    c.lo = info.addr;
    c.hi = info.end;
    c.sp = cpu->R[13];
    c.plus4 = bus_read_u16(kPlus4);
    const Ctx* parent = s.ctx.empty() ? nullptr : &s.ctx.back();
    if (info.op == Op::Rescan) {
        // Boot / mode-14 rescan: the native 2-slot view. Stale tags go.
        bus_write_u8(kTag, 0);
        bus_write_u8(kTag + 1, 0);
    } else if (parent) {
        c.bind[0] = parent->bind[0];
        c.bind[1] = parent->bind[1];
        c.resolved[0] = parent->resolved[0];
        c.resolved[1] = parent->resolved[1];
        c.autosave = parent->autosave;
    } else {
        if (info.op == Op::Load && list_on_screen() && bus_read_u8(kListMode) == 8) {
            // Title: A on a file loads it and opens its submenu; the game's
            // Copiar then copies to "the other" native index. Bind that one to
            // the copy destination now, before the load re-reads the header,
            // so the game's own overwrite question sees the destination.
            const int k = int(cpu->R[0] & 0xFFFFu);
            if (k == 0 || k == 1) {
                const int src = bound_slot(k);
                const int dst = copy_destination(src);
                if (dst && bound_slot(1 - k) != dst) {
                    page_list(1 - k, dst);
                    request_box_palettes(k);
                    g_names_dirty = true;
                }
            }
        }
        if (info.op == Op::Mark) {
            // The ending marks the file actually played (C3): page the
            // current file into the native index the game will mark.
            const int k = c.plus4;
            const int cf = bus_read_u8(kCurFile);
            if ((k == 0 || k == 1) && cf >= 1 && cf <= kSlotCount && cf != k + 1) {
                page(k, cf);
                std::fprintf(stderr, "[m3-saves] ending: current file %02d paged into native %d\n", cf, k);
            }
        }
        for (int k = 0; k < 2; ++k) {
            const Binding b = resolve_native(k);
            c.bind[k] = b.slot;
            c.resolved[k] = b.resolved;
        }
    }
    const std::uint32_t a0 = cpu->R[0] & 0xFFFFu;
    const std::uint32_t a1 = cpu->R[1] & 0xFFFFu;
    switch (info.op) {
        case Op::Save: {
            c.k = int(a0);
            if (c.k > 1) return 0;
            const int v = c.bind[c.k];
            if (!c.resolved[c.k]) {
                std::fprintf(stderr, "[m3-saves] SAVE REFUSED: native %d bound to %02d does not match "
                                     "the slot (stale list); nothing written\n", c.k, v);
                return own_return(cpu, 0);
            }
            if (v == kAutoSlot && !c.autosave) {
                std::fprintf(stderr, "[m3-saves] save into AUTO refused (only the autosave writes it)\n");
                return own_return(cpu, 0);
            }
            if (c.autosave && v != kAutoSlot) return own_return(cpu, 0);
            if (!c.autosave && !write_preflight(parent ? "COPY" : "SAVE", "gravar", v)) return own_return(cpu, 0);
            break;
        }
        case Op::Copy: {
            c.k = int(a0);
            c.dst = int(a1);
            if (c.k > 1 || c.dst > 1) return 0;
            const int vs = c.bind[c.k], vd = c.bind[c.dst];
            if (!c.resolved[c.dst] || vd == kAutoSlot || vd == vs) {
                std::fprintf(stderr, "[m3-saves] COPY %02d -> %02d REFUSED\n", vs, vd);
                return own_return(cpu, 0);
            }
            if (!write_preflight("COPY", "copiar para", vd)) return own_return(cpu, 0);
            std::fprintf(stderr, "[m3-saves] copy %02d -> %02d\n", vs, vd);
            break;
        }
        case Op::Erase:
            c.k = int(a0);
            if (c.k > 1) return 0;
            if (!c.resolved[c.k]) {
                std::fprintf(stderr, "[m3-saves] ERASE REFUSED: native %d binding unresolved\n", c.k);
                return own_return(cpu, 0);
            }
            if (!write_preflight("ERASE", "apagar", c.bind[c.k])) return own_return(cpu, 0);
            break;
        case Op::Load:
            c.k = int(a0);
            if (c.k > 1) return 0;
            if (!parent && bus_read_u8(kEngineMode) == 9 && bus_read_u8(kListMode) == 8 && lr >= kFnContinue &&
                lr < kContinueEnd)
                seed_pending_colour(c.k, c.bind[c.k]);
            break;
        case Op::Mark:
            c.k = c.plus4 <= 1 ? c.plus4 : 0;
            break;
        default:
            break;
    }
    if (s.trace || info.op != Op::Rescan)
        std::fprintf(stderr, "[m3-saves] %s%s native %d (bind %02d/%02d%s) sp=%08X\n",
                     parent ? "  nested " : "", op_name(info.op), c.k, c.bind[0], c.bind[1],
                     (c.resolved[0] && c.resolved[1]) ? "" : ", unresolved", c.sp);
    s.ctx.push_back(c);
    return 0;   // decline: the game's own routine runs
}

// Flash probe sub_080521A4 = IdentifyFlash + SetFlashTimerIntr(2, &slot) +
// a ReadFlash of sector 0 onto the stack; 1 when the read did not time out.
// Once the boot probe found the chip (status b0; the boot path keeps it
// native), its lasting effects are re-applied here without entering the
// flash library (its read core runs from the stack, C10): SetFlashTimerIntr's
// three stores, the SRAM wait state both flash routines program, and the
// cleared time-out bit; IdentifyFlash's chip table pointers are already set
// and identical every time.
int on_probe(ArmCpuState* cpu) {
    if (!(bus_read_u8(kStatus) & 1u)) return 0;
    bus_write_u8(kFlashTimerNum, 2);
    bus_write_u32(kFlashTimerReg, 0x04000108u);
    bus_write_u32(kTimerHandler, kFlashTimerIntr);
    bus_write_u16(0x04000204u, std::uint16_t((bus_read_u16(0x04000204u) & ~3u) | 3u));   // WAITCNT SRAM 8
    bus_write_u8(kFlashFlags, std::uint8_t(bus_read_u8(kFlashFlags) & ~0x10u));
    return own_return(cpu, 1);
}

int on_wipe(ArmCpuState*) {
    State& s = S();
    ensure_store();
    gba::GbaSave* g = chip();
    const std::uint64_t now = unix_now();
    if (g && now - s.last_wipe_backup > 2) {
        s.last_wipe_backup = now;
        s.store.backup_chip_before_wipe(g->flash_bytes());
    }
    return 0;
}

// ---- title names (BG1) redraw: chained guest calls ------------------------------------------------
// The title list draws the file names on BG1 (sub_080479DC: names of VALID
// entries only) when sub_08046D90 runs (it clears BG1 first). The game runs it
// on list events (open, prompt closing: `sub_08049DC4(); sub_08046D90();`),
// not per frame, so after paging the previous file's name would stay. After
// paging in mode 8 the host therefore runs sub_08046D90 as a chained guest
// call, through the same trampoline as the autosave: an owned hook sets
// R15 = the guest function and LR = nullsub_3 (a bare `bx lr`, hooked); each
// return into nullsub_3 is the continuation (recognised by the chain state and
// SP) and the last one returns to the hooked function's caller.
//   navigate (mode 8, a move): own it; cursor = the other index (its native
//     semantics), play_sound(0xD0 / 0xD1 as navigate1DMenuChecked picks),
//     sub_08046D90(), return 1 (CURSOR_MOVED) to menuSaveSelect.
//   menuSaveSelect (idle frame, no key: the native body does nothing):
//     own it; sub_08046D90(), return to its caller.
// Bit 3 of gSomeBlend+0x44F2 ("BG1 text drawn") is cleared so it does work.
constexpr std::uint32_t kFnBg1Text = 0x08046D90u;
constexpr std::uint32_t kBg1UploadFlag = 0x02016078u + 0x2C40u + 2u;   // gSomeBlend.gfx + 0x2C40 + 2*1
struct RedrawChain {
    enum Step { Idle, AwaitSound, AwaitRedraw } step = Idle;
    std::uint32_t sp = 0, final_lr = 0, final_r0 = 0;
    int frames = 0;
} g_redraw;

void start_redraw(ArmCpuState* cpu) {
    g_names_dirty = false;
    bus_write_u8(kMenuFocus, std::uint8_t(bus_read_u8(kMenuFocus) & ~0x08u));
    g_redraw.step = RedrawChain::AwaitRedraw;
    cpu->R[14] = kFnNullsub3 | 1u;
    cpu->R[15] = kFnBg1Text;
    cpu->cpsr |= CPSR_T_BIT;
}
// Own the hooked call: (optional sound), redraw, then return final_r0 to lr.
int chain_redraw(ArmCpuState* cpu, int sound, std::uint32_t final_r0) {
    g_redraw.sp = cpu->R[13];
    g_redraw.final_lr = cpu->R[14];
    g_redraw.final_r0 = final_r0;
    g_redraw.frames = 0;
    if (sound > 0) {
        g_redraw.step = RedrawChain::AwaitSound;
        cpu->R[0] = std::uint32_t(sound);
        cpu->R[14] = kFnNullsub3 | 1u;
        cpu->R[15] = kFnPlaySound;
        cpu->cpsr |= CPSR_T_BIT;
        return 1;
    }
    start_redraw(cpu);
    return 1;
}
// nullsub_3 entered while a redraw chain runs: the next step.
int redraw_continue(ArmCpuState* cpu) {
    if (cpu->R[13] != g_redraw.sp) {
        std::fprintf(stderr, "[m3-saves] names redraw: SP %08X != %08X at the continuation\n", cpu->R[13],
                     g_redraw.sp);
        cpu->R[13] = g_redraw.sp;
    }
    if (g_redraw.step == RedrawChain::AwaitSound) {
        start_redraw(cpu);
        return 1;
    }
    g_redraw.step = RedrawChain::Idle;
    // sub_08046D90 clears the BG1 map buffer with sub_080012BC(..., 1, 0):
    // flag 0 leaves the layer's upload flag alone, so with no valid name to
    // draw (the text renderer sets it) the cleared buffer never reaches VRAM
    // and the previous name stays. Raise the flag as sub_080012BC(.., 1, 1)
    // would: gSomeBlend.gfx + 0x2C40 + 2 * layer. The cleared map reaches
    // the screen before the new names (they follow 1-2 frames later); the
    // view does not take a title box live until they are back. (Raising it
    // only when no valid name is drawn was tried: the renderer then left
    // pieces of the previous name, "Flii", on an empty box for 3 frames.)
    bus_write_u16(kBg1UploadFlag, 1);
    g_names_settle = 0;   // the names render over the next frames
    cpu->R[14] = g_redraw.final_lr;
    return own_return(cpu, g_redraw.final_r0);
}

// ---- autosave -----------------------------------------------------------------------------------
bool denylisted(int room) {
    const auto& d = S().deny;
    return std::find(d.begin(), d.end(), room) != d.end();
}

void restore_snapshots() {
    State& s = S();
    guest_write(kHdr, s.snap_hdr, sizeof s.snap_hdr);
    guest_write(0x0200F920u, s.snap_f920, sizeof s.snap_f920);
    guest_write(kPartyBuf, s.snap_party, sizeof s.snap_party);
}

int on_nullsub3(ArmCpuState* cpu) {
    State& s = S();
    const std::uint32_t sp = cpu->R[13];
    // A restore since the last hook drops host chains first: the machine
    // now running is not inside them (states are never captured inside one,
    // see capture_guard), so this call is the field step's own.
    note_generation();
    if (g_redraw.step != RedrawChain::Idle) return redraw_continue(cpu);
    if (s.chain != State::Chain::Idle) {
        // Only the chained calls can reach nullsub_3 now (its one caller, the
        // field step, is suspended under them; IRQ code never calls it), so
        // this is the continuation. Their epilogues restore SP; a mismatch is
        // logged and SP is put back to the hooked frame's.
        if (sp != s.chain_sp) {
            std::fprintf(stderr, "[m3-saves] autosave chain: SP %08X != %08X at the continuation\n", sp,
                         s.chain_sp);
            cpu->R[13] = s.chain_sp;
        }
        if (s.chain == State::Chain::AwaitParty) {
            // sub_0803F0A4 done (party buffer); now sub_0803C4DC(0).
            const unsigned n = bus_read_u16(kPartyBuf + 0x14A);
            if (n > 5) {
                std::fprintf(stderr, "[m3-saves] autosave: party buffer count %u after sub_0803F0A4: "
                                     "save not run\n", n);
                restore_snapshots();
                s.ctx.clear();
                s.chain = State::Chain::Idle;
                cpu->R[14] = s.chain_lr;
                cpu->R[15] = s.chain_lr & ~1u;
                cpu->cpsr |= CPSR_T_BIT;
                return 1;
            }
            s.chain = State::Chain::AwaitPal;
            cpu->R[0] = 0;
            cpu->R[14] = kFnNullsub3 | 1u;
            cpu->R[15] = kFnPalSnap;
            cpu->cpsr |= CPSR_T_BIT;
            return 1;
        }
        if (s.chain == State::Chain::AwaitPal) {
            // sub_0803C4DC(0) done (palette snapshot); now sub_080515DC(0).
            s.chain = State::Chain::AwaitSave;
            cpu->R[0] = 0;
            cpu->R[14] = kFnNullsub3 | 1u;
            cpu->R[15] = kFnSave;
            cpu->cpsr |= CPSR_T_BIT;
            return 1;
        }
        // AwaitSave: the save returned.
        const std::uint32_t r0 = cpu->R[0];
        // The save's own context (nested in the autosave one; contexts are
        // only dropped at the next operation) records the commit.
        bool committed = false;
        for (const Ctx& c : s.ctx)
            if (c.op == Op::Save && c.autosave) committed = c.committed && !c.failed;
        restore_snapshots();
        s.ctx.clear();
        s.chain = State::Chain::Idle;
        if (committed) g_auto_fail_noticed = false;   // a failure of this write is noticed (poll)
        else notice_auto_not_written(gbarecomp::tr("erro ao preparar os dados do jogo"));
        const int room = bus_read_u16(kCurRoom);
        std::fprintf(stderr, "[m3-saves] autosave room %d pos %u,%u: %s (save r0=%u, sp=%08X, min sp=%08X)\n",
                     room, unsigned(bus_read_u16(0x0200C3C8u)), unsigned(bus_read_u16(0x0200C3CAu)),
                     committed ? "AUTO written" : "NOT written", r0, s.chain_sp, s.min_sp);
        s.armed_room = room;
        cpu->R[14] = s.chain_lr;
        cpu->R[15] = s.chain_lr & ~1u;
        cpu->cpsr |= CPSR_T_BIT;
        return 1;
    }
    if (cpu->R[14] != kFieldStepReturn) return 0;
    note_generation();
    // The field step never runs inside a save operation: every context left
    // open by the last one (there are no exit hooks) is finished.
    s.ctx.clear();
    // Identity view in the field (the Sound Player and the battle code read
    // the RAM entries; the list pages again when it opens).
    if (bus_read_u8(kTag) || bus_read_u8(kTag + 1)) {
        restore_identity();
        const int cf = bus_read_u8(kCurFile);
        if (cf == 1 || cf == 2) bus_write_u16(kPlus4, std::uint16_t(cf - 1));
    }
    if (!s.autosave_on || s.autosave_disabled_session || g_autosave_suspended.load()) return 0;
    const int eng = bus_read_u8(kEngineMode);
    const bool ok = eng >= 2 && eng <= 7 && bus_read_u8(kGameMode) == 0 &&
                    (bus_read_u8(kScriptState) & 7u) == 0 && (bus_read_u8(kTransition) & 0xC0u) == 0;
    const int room = bus_read_u16(kCurRoom);
    if (!ok) {
        s.consec = 0;
        return 0;
    }
    if (room != s.consec_room) {
        s.consec_room = room;
        s.consec = 0;
    }
    if (++s.consec < 4) return 0;
    if (s.need_arm) {
        s.need_arm = false;
        if (s.armed_room != room)
            std::fprintf(stderr, "[m3-saves] autosave armed in room %d\n", room);
        s.armed_room = room;
        return 0;
    }
    if (room == s.armed_room) return 0;
    if (denylisted(room)) {
        std::fprintf(stderr, "[m3-saves] autosave skipped: room %d is denylisted\n", room);
        s.armed_room = room;
        return 0;
    }
    ensure_store();
    std::string why;
    std::string user;
    if (!s.store.healthy(&why)) {
        user = gbarecomp::tr("a pasta de saves não está disponível ou o disco está cheio");
    } else if (s.store.unavailable(kAutoSlot) != SlotStore::Unavail::None) {
        const std::vector<int> changed = s.store.retry_unavailable(false);
        if (!changed.empty()) refresh_snapshot();
        if (!s.store.slot_writable(kAutoSlot, &why, &user) && user.empty())
            user = gbarecomp::tr("o arquivo não pôde ser lido");
    } else if (!s.store.slot_writable(kAutoSlot, &why, &user) && user.empty()) {
        user = gbarecomp::tr("o arquivo está protegido ou em uso");
    }
    if (!user.empty()) {
        std::fprintf(stderr, "[m3-saves] autosave skipped in room %d: %s\n", room, why.c_str());
        notice_auto_not_written(user);
        s.armed_room = room;
        return 0;
    }
    if (!s.ctx.empty()) s.ctx.clear();
    // Stack (C10): the chained save needs about 0x1040 bytes below this frame
    // (sub_080515DC + sub_08051F80's 0x1004 buffer + the routed primitive; the
    // probe is answered without the flash library). The native frog save goes
    // below 0x03006C1C (the flash library's stack-resident code). Refuse a
    // frame whose save would go deeper than that.
    if (sp < kAutosaveMinSp || sp > 0x03007F00u) {
        std::fprintf(stderr, "[m3-saves] autosave skipped: unusual stack %08X\n", sp);
        s.armed_room = room;
        return 0;
    }
    // Snapshot, bind native 0 to AUTO, then chain sub_0803F0A4(party buffer),
    // sub_0803C4DC(0) and sub_080515DC(0) through this nullsub's return
    // (design 3.3; the party buffer step: see kFnPartyBuffer).
    guest_read(kHdr, s.snap_hdr, sizeof s.snap_hdr);
    guest_read(0x0200F920u, s.snap_f920, sizeof s.snap_f920);
    guest_read(kPartyBuf, s.snap_party, sizeof s.snap_party);
    page(0, kAutoSlot);
    Ctx c;
    c.op = Op::Autosave;
    c.lo = kFnNullsub3;
    c.hi = kFnNullsub3 + 2;
    c.sp = sp;
    c.autosave = true;
    c.bind[0] = kAutoSlot;
    c.bind[1] = 2;
    c.plus4 = bus_read_u16(kPlus4);
    s.ctx.push_back(c);
    s.chain = State::Chain::AwaitParty;
    s.chain_lr = cpu->R[14];
    s.chain_sp = sp;
    s.chain_tick = s.autosaves + 1;
    s.min_sp = 0xFFFFFFFFu;
    s.armed_room = room;   // never retried in this room, whatever happens
    std::fprintf(stderr, "[m3-saves] autosave: room %d, sp=%08X\n", room, sp);
    cpu->R[0] = kPartyBuf;
    cpu->R[14] = kFnNullsub3 | 1u;
    cpu->R[15] = kFnPartyBuffer;
    cpu->cpsr |= CPSR_T_BIT;
    s.ticks = 0;
    return 1;
}

// ---- the worker's pass: its order (WP3) -------------------------------------------------------
// A new pass over the list (list open, move, restore, or a retry after rows
// the view missed).
void restart_pass() {
    State& s = S();
    s.prefetch = 0;
    s.order.clear();
    s.confirm_ticks = 0;
}
// A new pass because the cursor or the list changed (not a retry): the
// misses of the old pass are covered by the new one.
void new_pass() {
    State& s = S();
    restart_pass();
    s.missed = false;
    s.retries = 0;
}
// The pass's forced last (prefetch_order): c+1, or 98 on AUTO.
int pass_last(int c) { return c != kAutoSlot ? c + 1 : kLastManualSlot; }

// The band the view lays out for the view size (extended_view_frame's view
// height, read on the guest thread): whole rows under the peek row and the
// pixels of the cut row below them (384x216: 2 + 34 px; 240x160: 2 + 10;
// 427x240 and 320x240: 2 + 58; 569x320: 4 + 10). Not the size last
// presented (recheck of 6b3e060: a run whose list frames were not presented
// ordered its pass for the default 384x216 band).
struct ViewGeom {
    int full = 2, cut = 34;
};
ViewGeom view_geom() {
    const int g = mother3::save_view_band_rows(S().view_height);
    ViewGeom v;
    v.full = std::max(2, g >> 8);
    v.cut = g & 0xFF;
    return v;
}

// The view's window (mother3_save_view.cpp View::on_cursor), mirrored from the
// guest's moves alone: entries 0-based, `top` = the first full row. Linear:
// the cursor sits on the first or second full row, the window never starts
// past R - full rows (at the end the cursor walks down the last rows), and a
// wrap (UP on 01, DOWN on AUTO) shows the other end. The list opens (and a
// state load re-opens the view) with the cursor on the first full row.
int win_max_top(const ViewGeom& g) { return kSlotCount - std::max(2, g.full); }
int win_top(int c0, const ViewGeom& g) {
    const int t = S().win_top;
    return t < 0 ? std::min(c0, win_max_top(g)) : t;
}
int win_step(int top, int from, int to, const ViewGeom& g) {
    const int max_top = win_max_top(g);
    if (to == from + 1) {
        if (to == top + 2 && top < max_top) ++top;
    } else if (to == from - 1) {
        if (to == top - 1) top = to;
    } else {
        top = std::min(to, max_top);
    }
    if (to < top || (to > top + 1 && top != max_top)) top = std::min(to, max_top);
    return top;
}

// The worker's pass over the list (slots, cursor slot c excluded): every row
// in the order it can appear on screen. Breadth-first over the window states
// the keys reach (DOWN before UP): the rows the window shows now, then those
// one key press shows, two, and so on; within a state the whole rows nearest
// the cursor first, then the cut row (when it shows more than its 7 px
// border), then the state's cursor row (see below). The peek row above the
// first full one shows only its bottom border (the same for every box), so
// it counts only once a move brings it down. A wrap is one press, so on AUTO
// the DOWN wrap's 02, 03 and 01 come before 97 (two UP presses away; at
// 569x320 97 and 96 are whole rows on screen and come first). Measured on a
// DOWN wrap within a second of the opening, with time for one page: 02
// first left 01 (cursor) and 03 empty for ~6 frames each; 01 first left 02
// empty ~7 frames and 03 ~24. Last, c+1, the usual DOWN target and the
// opening's other box, paged even when already shown (AUTO: 98). A row
// already shown is skipped (on_menu_save_select), so c+1 is paged early
// only when its picture is not held: after a DOWN wrap from AUTO, a state
// load, or a scroll faster than the pass (recheck of 0e3a51b: c+1 was always
// last, so after AUTO -> 01 within a second row 02 stayed an empty box for
// ~2 s while the pass went through 03, 04, 98, AUTO and the far rows).
std::vector<int> prefetch_order(int c, int top, const ViewGeom& g, int* near = nullptr) {
    const int R = kSlotCount;
    const int max_top = win_max_top(g);
    std::vector<int> seq;
    seq.reserve(R);
    bool seen[kSlotCount + 1] = {};
    seen[c] = true;
    auto add = [&](int e) {   // 0-based entry
        if (e >= 0 && e < R && !seen[e + 1]) {
            seen[e + 1] = true;
            seq.push_back(e + 1);
        }
    };
    std::vector<std::uint8_t> visited(std::size_t(R) * (max_top + 1), 0);
    std::vector<std::pair<int, int>> level{{c - 1, std::clamp(top, 0, max_top)}}, next;
    visited[std::size_t(c - 1) * (max_top + 1) + level[0].second] = 1;
    if (near) *near = 0;
    for (int depth = 0; !level.empty() && int(seq.size()) < R - 1; ++depth) {
        next.clear();
        for (const auto& st : level) {
            const int cur = st.first, t = st.second;
            const int rows = std::min(g.full, R - t);
            for (int d = 1; d < rows; ++d) {   // whole rows, nearest first (below before above)
                if (cur + d < t + rows) add(cur + d);
                if (cur - d >= t) add(cur - d);
            }
            if (g.cut > 7) add(t + g.full);
            // The cursor's row last: new only after a wrap, and the move pages
            // it into a native box anyway (it shows live a few frames later),
            // while the rows around it have no box until the worker brings them.
            add(cur);
            for (int step : {+1, -1}) {
                const int to = (cur + step + R) % R;
                const int nt = win_step(t, cur, to, g);
                std::uint8_t& v = visited[std::size_t(to) * (max_top + 1) + nt];
                if (!v) {
                    v = 1;
                    next.emplace_back(to, nt);
                }
            }
        }
        level.swap(next);
        if (near && depth <= 1) *near = int(seq.size());   // on screen now or one key press away
    }
    for (int v = 1; v <= R; ++v)   // unreachable rows (none expected)
        if (!seen[v]) {
            seen[v] = true;
            seq.push_back(v);
        }
    // The forced last (paged even when shown, see above): c+1, or 98 on AUTO,
    // its whole row above and the UP target. (Recheck of 6b3e060: on AUTO the
    // pass had no forced last, but on_menu_save_select forced its last entry
    // anyway, a far row (51 at 569x320): every move to AUTO paged 98, held
    // live by the worker, away to 51 two frames later, and the next UP
    // re-paged 98, a text redraw the game showed 2 frames late. With frames
    // not presented, 98 ends the pass live in the worker, as c+1 does.)
    seq.push_back(pass_last(c));
    return seq;
}

// ---- list opening (WP3 part: the opening slot) ------------------------------------------------
// setMenuSaveSelect sets cursor = header+4. Before it reads it, page the
// opening slot into that native index and its neighbour into the other one:
// title (mode 8) = the newest slot written (manual or AUTO), frog (mode 7) =
// the last manual slot saved or loaded. MOTHER3_SAVESLOTS_OPEN=NN (tests)
// forces the opening slot. Other menu modes stay native.
//
// The list's selected-box colour at the opening. The list's menu init
// (sub_0803EEA0, modes 7-10) asks for the window colour of the entry under
// the cursor (header +4): gSomeBlend+0xC5C0 = its +0x21, flags +0xC5B4 |= 4|8,
// +0xC5B5 |= 2. The request is served on the next frame, before this hook
// runs (measured: the flags clear and the menu's palette buffer gets the
// colour on the frame of this hook), so it took the colour of the entry the
// RAM held before the opening slot was paged: a save with its own colour (a
// pick, round 9) opened in the default colour until the first cursor move.
// The colour is one palette entry, BG palette 2 entry 13 (measured: picking
// Morango changes it and nothing else in PAL RAM or the buffer), which the
// menu keeps in its palette buffer (gSomeBlend.gfx palettes, +0x2750) and
// copies to the fade's target 3 frames later. So the hook puts the paged
// entry's colour there (and into the request, if it is still pending).
// (Asking again with the request was tried: served only after the fade's
// target was taken, it wrote PAL RAM directly, a 1-frame flash of the colour
// on the black opening, and the fade-in then brought the default back.)
// The 7 colours, Pura .. Melão, measured by stepping through the picker.
constexpr std::uint16_t kWindowColours[7] = {0x675C, 0x7FDC, 0x733F, 0x5BFF, 0x5F7F, 0x7B5C, 0x6FDB};
// sub_0803FF50(entry), the request's "other box" portraits, done by the host:
// for each party member i (count u16 at entry+0xC, character at +0xE+i,
// outfit at +0x13+i) the 32-byte palette (gUnknown_080C69B8[character], with
// the game's outfit exceptions for characters 2 and 4) of gMenuData blob entry
// 0x23 goes to the palette buffer's palette 0x10+i (gSomeBlend.gfx +0x2700:
// gSomeBlend+0x2750+0x200 = OBJ palette i) and, here, to the same palette of
// the opening fade's target (gSomeBlend+0xC624+0x200). The two ROM addresses
// are read from the routine's own literal pool (0x0803FF70 gMenuData,
// 0x0803FF8C the table). Nothing is written unless the entry is in use and
// both pointers are in ROM.
void other_box_portraits(std::uint32_t entry) {
    constexpr std::uint32_t kBlend = 0x02016028u;
    constexpr std::uint32_t kBuffer = kBlend + 0x2750u + 0x200u;
    constexpr std::uint32_t kTarget = kBlend + 0xC624u + 0x200u;
    if (!(bus_read_u8(entry + 0x60u) & 1u)) return;
    const std::uint32_t menu = bus_read_u32(0x0803FF70u);
    const std::uint32_t table = bus_read_u32(0x0803FF8Cu);
    auto in_rom = [](std::uint32_t a) { return a >= 0x08000000u && a < 0x0A000000u; };
    if (!in_rom(menu) || !in_rom(table)) return;
    const std::uint32_t pals = menu + bus_read_u32(menu + 4u * (0x23u + 1u));
    if (!in_rom(pals)) return;
    const unsigned count = std::min<unsigned>(bus_read_u16(entry + 0xCu), 4u);
    for (unsigned i = 0; i < count; ++i) {
        const unsigned ch = bus_read_u8(entry + 0xEu + i);
        const unsigned outfit = bus_read_u8(entry + 0x13u + i);
        unsigned idx = bus_read_u8(table + ch);
        if (ch == 2 && (outfit == 4 || outfit == 0x3C || outfit == 0x47 || outfit == 0x8D || outfit == 0xF1)) idx = 2;
        else if (ch == 4 && ((outfit - 0xCu) & 0xFFu) <= 1) idx = 1;
        for (std::uint32_t w = 0; w < 16; ++w) {
            const std::uint16_t c = bus_read_u16(pals + idx * 32u + w * 2u);
            bus_write_u16(kBuffer + i * 32u + w * 2u, c);
            bus_write_u16(kTarget + i * 32u + w * 2u, c);
        }
    }
}
void opening_list_colour() {
    constexpr std::uint32_t kBlend = 0x02016028u;
    constexpr std::uint32_t kGfxWindowFill = kBlend + 0x2750u + 2u * (2u * 16u + 13u);
    const int k = bus_read_u16(kPlus4) == 0 ? 0 : 1;
    const std::uint8_t col = bus_read_u8(entry_addr(k) + std::uint32_t(kColourByte));
    // The dimmed box's portraits (OBJ palettes 0 / 1). The init's request
    // (+0xC5B5 bit 1: sub_0803FF50 on the entry at +0xC5B8) is served on the
    // frame before this hook pages the entries, so it read the entry the RAM
    // held before: measured on the frog list (boot1c), OBJ 0/1 stayed zero in
    // the palette buffer and the fade's target from the opening to the end of
    // the fade-in (the other box's party as black squares for 16 frames) until
    // the request made after the fade (open_palettes) coloured them. Asking
    // again is served only once the list runs, after the fade's target was
    // taken, straight into PAL RAM (a 1-frame flash at full brightness on the
    // black opening), so the hook does that request's work on the paged entry
    // instead, into the buffer and the target (other_box_portraits).
    other_box_portraits(entry_addr(1 - k));
    if (col >= 7) return;
    if (bus_read_u8(kBlend + 0xC5B4u) & 0x0Cu) bus_write_u8(kBlend + 0xC5C0u, col);
    bus_write_u16(kGfxWindowFill, kWindowColours[col]);
}
// With the list on screen: the request menuSaveSelect makes after a cursor
// move (cursor k: C5C0 = entry k's colour, C5B8 = the other entry, C5B4 |= 8,
// C5B5 |= 2), served on the next frame.
// After a restore: the colour goes into the palette buffer and the fade's
// target (gSomeBlend+0xC624, BG 2/13) as at the opening, and, when the list is
// not fading (the request writes PAL RAM directly: on a fade it was a 1-frame
// flash, review of round 9), the request makes PAL RAM follow on the next frame.
void move_list_colour(int k) {
    constexpr std::uint32_t kBlend = 0x02016028u;
    constexpr std::uint32_t kFill = 2u * (2u * 16u + 13u);
    k &= 1;
    const std::uint8_t col = bus_read_u8(entry_addr(k) + std::uint32_t(kColourByte));
    if (col >= 7) return;
    bus_write_u16(kBlend + 0x2750u + kFill, kWindowColours[col]);
    bus_write_u16(kBlend + 0xC624u + kFill, kWindowColours[col]);
    if (mother3::save_view_list_faded()) return;
    bus_write_u8(kBlend + 0xC5C0u, col);
    bus_write_u32(kBlend + 0xC5B8u, entry_addr(1 - k));
    bus_write_u8(kBlend + 0xC5B4u, std::uint8_t(bus_read_u8(kBlend + 0xC5B4u) | 0x08u));
    bus_write_u8(kBlend + 0xC5B5u, std::uint8_t(bus_read_u8(kBlend + 0xC5B5u) | 0x02u));
}

// The portraits' palettes: the selected box draws its party with OBJ 7 / 6 and
// the dimmed one with OBJ 0 / 1 (first / second member), filled per box from
// each entry's party by the request menuSaveSelect makes after every cursor
// move (gSomeBlend+0xC5C0 = cursor entry's window colour, +0xC5B8 = the other
// entry, +0xC5B4 |= 8, +0xC5B5 |= 2; served on the next frame, into PAL RAM).
// A box re-paged without a move (the prefetch worker) kept the palettes of
// the entry it showed before: after a power-on the dimmed second portrait's
// palette was still all zero, so 01's second member was cached as a black
// square (round 9, the user's report), and a party member could be drawn in
// another one's colours. After such a page the same request is made.
// (List on screen, not fading: the request writes PAL RAM directly.)
void request_box_palettes(int cursor) {
    constexpr std::uint32_t kBlend = 0x02016028u;
    if (mother3::save_view_list_faded()) return;
    cursor &= 1;
    bus_write_u8(kBlend + 0xC5C0u, bus_read_u8(entry_addr(cursor) + std::uint32_t(kColourByte)));
    bus_write_u32(kBlend + 0xC5B8u, entry_addr(1 - cursor));
    bus_write_u8(kBlend + 0xC5B4u, std::uint8_t(bus_read_u8(kBlend + 0xC5B4u) | 0x08u));
    bus_write_u8(kBlend + 0xC5B5u, std::uint8_t(bus_read_u8(kBlend + 0xC5B5u) | 0x02u));
}

int on_set_menu_save_select(ArmCpuState*) {
    State& s = S();
    note_generation();
    ensure_store();
    const int mode = bus_read_u8(kListMode);
    if (mode != 7 && mode != 8) return 0;
    int open = mode == 8 ? title_opening_slot() : last_manual_slot();
    if (const char* e = GBARECOMP_TEST_ENV("MOTHER3_SAVESLOTS_OPEN")) {
        const int v = std::atoi(e);
        if (v >= 1 && v <= kSlotCount) open = v;
    }
    if (mode == 7 && open == kAutoSlot) open = last_manual_slot();
    // The menu engine's entry (sub_0803ECC0 -> sub_0803F038) has just cleared
    // the title's pending bits (0x0200F92C/D): the host's per-slot copies of
    // them belong to the list session that ended and go too (third review of
    // round 9: an old pick came back with a slot after a soft reset). A seed
    // still waiting for its transition is cleared by the same native reset.
    if (mode == 8) {
        std::memset(s.pend_c, 0, sizeof s.pend_c);
        std::memset(s.pend_d, 0, sizeof s.pend_d);
        s.seeded_k = -1;
    }
    s.ctx.clear();
    s.list_gen = gbarecomp::runtime_restore_generation();
    s.list_ticks = 0;
    new_pass();
    s.paged_at = mother3::save_view_presented_frames();
    s.cut_key = 0;
    s.clear_ticks = 0;
    s.win_top = -1;   // the view opens with the cursor on the first full row
    s.worker_off_screen = false;
    s.open_palettes = true;
    // The other native index gets the row the linear window shows next to the
    // cursor (view: the cursor on the first full row, AUTO on the second):
    // the one below it, or 98 above AUTO. It is drawn live from the first
    // frame; the prefetch pass then pages the worker through the rest.
    // (Final verify: 01/02 used to open as the native pair 01+02, so the list
    // opened on 02 showed 03, its most visible neighbour, as an empty box
    // until the pass reached it, up to 2.4 s; AUTO used to get 01, which the
    // linear window never shows next to it, and 98 stayed empty.)
    // 01 and 02 keep their own native index.
    const int nb = open == kAutoSlot ? kLastManualSlot : open + 1;
    if (open == 1 || open == 2) {
        const int k = open - 1;
        if (k == 0) {
            page_list(0, 1);
            page_list(1, nb);
        } else {
            page_list(1, 2);
            page_list(0, nb);
        }
        bus_write_u16(kPlus4, std::uint16_t(k));
    } else {
        const int k = bus_read_u16(kPlus4) <= 1 ? bus_read_u16(kPlus4) : 0;
        bus_write_u16(kPlus4, std::uint16_t(k));
        page_list(k, open);
        page_list(1 - k, nb);
    }
    opening_list_colour();
    // Title: the game draws the names after this (its list-open path), from
    // the entries paged above, unless MOTHER3_SAVESLOTS_OPEN_REDRAW=1 (test).
    const char* rd = GBARECOMP_TEST_ENV("MOTHER3_SAVESLOTS_OPEN_REDRAW");
    g_names_dirty = mode == 8 && rd && *rd == '1';
    std::fprintf(stderr, "[m3-saves] list opens (mode %d) on slot %02d: native 0 = %02d, native 1 = %02d\n",
                 mode, open, native_binding(0), native_binding(1));
    return 0;
}

// ---- list navigation and prefetch (WP3) ----------------------------------------------------------
constexpr std::uint32_t kPromptMode = 0x02016028u + 0x41C6u;   // bit 0: a prompt owns BG1 text

std::uint64_t shown_key(int mode, const Entry& e) {
    return (std::uint64_t(mode & 0xFF) << 32) | mother3::save_view_entry_key(e.data());
}

// The names can be redrawn now: list on screen, no prompt, not fading in/out.
bool names_redraw_ok() {
    const unsigned dispcnt = bus_read_u16(0x04000000u);
    return bus_read_u8(kListMode) == 8 && (bus_read_u8(kPromptMode) & 1u) == 0 && dispcnt != 0 &&
           (dispcnt & 0x0100u) == 0;
}

// The worker's hold (on_menu_save_select): the view caches a box on the first
// presented frame with settle >= capture_ok's threshold (12 title / 6 frog;
// the entry is then 4+ frames old and its pixels steady for 2), not faded and
// steady for 2 frames after a fade. A worker on screen that long, plus
// hold_margin frames, could have been cached: from then on the worker only
// waits for the view to confirm it (save_view_has_dimmed), and moves on
// without it when no frame was presented since its page. Guest state only.
int worker_hold(int mode) {
    return (mode == 8 ? kTitleCaptureSettle : kFrogCaptureSettle) + S().hold_margin;
}
bool worker_could_be_cached(int mode) {
    const State& s = S();
    return !s.worker_off_screen && g_names_settle.load() >= worker_hold(mode) && s.clear_ticks >= 2 + s.hold_margin;
}

// The guest list has 2 entries and wraps, so every UP/DOWN the game accepts
// moves its cursor to the other native index. menuSaveSelect calls
// navigate1DMenuChecked(&cursor, input, 0, 1, [sp] = DOWN 0x80 (+1),
// [sp+4] = UP 0x40 (-1), wrap); the callback reads the same arguments and
// pages the virtual neighbour (c-1 / c+1 over 01..98, AUTO, wrapping) into
// the other index. Frog list (mode 7): it declines, and the game moves the
// cursor, plays its sound and takes the selected window colour from the (now
// paged) entry, natively. Title list (mode 8): the names on BG1 must be
// redrawn too, so the hook does navigate's own work (cursor, sound, return
// CURSOR_MOVED) as a chained call with sub_08046D90 (see above).
int on_navigate(ArmCpuState* cpu) {
    State& s = S();
    const std::uint32_t lr = cpu->R[14] & ~1u;
    if (lr < kFnMenuSaveSelect || lr >= kMenuSaveSelectEnd) return 0;
    if (!list_on_screen() || s.chain != State::Chain::Idle || g_redraw.step != RedrawChain::Idle) return 0;
    const std::uint32_t cursor_addr = cpu->R[0];
    const std::uint32_t input = cpu->R[1];
    const std::uint32_t sp = cpu->R[13];
    const unsigned up_btn = bus_read_u16(sp);        // "buttonUp": +1 (DOWN key here)
    const unsigned down_btn = bus_read_u16(sp + 4);  // "buttonDown": -1 (UP key here)
    const unsigned min = cpu->R[2] & 0xFFFFu, max = cpu->R[3] & 0xFFFFu;
    const unsigned pressed = bus_read_u16(input + 2);
    const unsigned cur = bus_read_u16(cursor_addr);
    if (min != 0 || max != 1 || cur > 1) return 0;
    int step = 0;
    if (pressed & down_btn) step = -1;
    else if (pressed & up_btn) step = +1;
    if (!step) return 0;
    s.ctx.clear();
    const int k = int(cur);
    const int c = bound_slot(k);
    const int target = wrap_slot(c + step);
    // (A move that cuts the worker's hold short after the view's capture
    // needs nothing here: the pass asks the view's cache, so the worker the
    // move pages away counts as captured all the same.) A worker the view
    // never had is remembered (cut_key, see the pass).
    {
        const int mode = bus_read_u8(kListMode);
        Entry worker{};
        guest_read(entry_addr(1 - k), worker.data(), kEntryBytes);
        const std::uint64_t key = shown_key(mode, worker);
        s.cut_key = 0;
        if (!s.worker_off_screen && !s.shown.count(key) &&
            !mother3::save_view_has_dimmed(mode, mother3::save_view_entry_key(worker.data())))
            s.cut_key = key;
    }
    page_list(1 - k, target);
    s.list_ticks = 0;
    new_pass();
    s.paged_at = mother3::save_view_presented_frames();
    {
        const ViewGeom g = view_geom();
        s.win_top = win_step(win_top(c - 1, g), c - 1, target - 1, g);
    }
    // A wrap jumps the window to the other end: the old cursor (now the
    // worker) is off screen, so the pass need not wait to capture it first.
    s.worker_off_screen = target != c + step;
    if (s.trace)
        std::fprintf(stderr, "[m3-saves] list %s: %02d -> %02d (native %d)\n", step > 0 ? "down" : "up", c,
                     target, 1 - k);
    if (!names_redraw_ok()) {
        g_names_dirty = bus_read_u8(kListMode) == 8;
        return 0;   // native navigate
    }
    // navigate1DMenuChecked's own effects (2 entries, wrap): the other index,
    // SFX_MENU_CURSOR_UD (0xD0) when the key is DPAD_UP/DOWN as passed, else
    // SFX_MENU_CURSOR_LR (0xD1); returns CURSOR_MOVED.
    bus_write_u16(cursor_addr, std::uint16_t(1 - k));
    const bool ud = step < 0 ? down_btn == 0x40u : up_btn == 0x80u;
    return chain_redraw(cpu, ud ? 0xD0 : 0xD1, 1);
}

// menuSaveSelect(input, menu): one call per frame while the list runs.
// Re-pages after the machine is replaced while the list is open (C8), and,
// while the list is idle, pages the worker (the box not under the cursor)
// through the rows around the cursor so the view captures their dimmed
// pictures (design 2.5). A row counts as captured only once the view says it
// cached that row's dimmed picture (save_view_has_dimmed); what the view
// answers is the same on every run while every frame is presented at a
// fixed view size, so there a window's schedule is a function of the
// guest's input (twin runs identical). When frames are skipped (a slow PC
// presents every Nth frame, a minimised or stalled window) the worker waits
// for the view (bounded) and re-pages what it missed once frames are
// presented again, so no row stays an empty box; the guest's timing inside
// the list may then differ by a few frames, which is accepted (lead's
// decision after 17f1920, whose guest-only count left rows empty for good
// when their capture frame was not presented). When the
// title's names must be redrawn, it owns an idle call (no A, B, UP, DOWN:
// the native body does nothing then) and chains sub_08046D90 instead.
int on_menu_save_select(ArmCpuState* cpu) {
    State& s = S();
    if (!list_on_screen() || s.chain != State::Chain::Idle || g_redraw.step != RedrawChain::Idle) return 0;
    s.ctx.clear();   // no save operation is running at the menu's tick
    // Ticks since the list's palette last faded (the worker's hold, below).
    if (mother3::save_view_list_faded()) s.clear_ticks = 0;
    else if (s.clear_ticks < 1000) ++s.clear_ticks;
    const std::uint32_t input = cpu->R[0];
    const std::uint32_t menu = cpu->R[1];
    const int k = bus_read_u16(menu + 4) & 1;
    const unsigned just = bus_read_u16(input), held = bus_read_u16(input + 2);
    const bool idle = (just & 0x03u) == 0 && (held & 0xC0u) == 0 && (just & 0xC0u) == 0;
    if (s.trace && just)
        std::fprintf(stderr, "[m3-saves] list tick: just %04X held %04X focus %02X cursor %d dispcnt %04X\n", just,
                     held, bus_read_u8(kMenuFocus), k, bus_read_u16(0x04000000u));
    const std::uint64_t gen = gbarecomp::runtime_restore_generation();
    if (gen != s.list_gen) {
        s.list_gen = gen;
        for (int j = 0; j < 2; ++j) page(j, bound_slot(j));
        // The restored palette is the colour of the entry the state held:
        // ask for the cursor entry's (a pick), as a cursor move does.
        move_list_colour(k);
        if (mother3::save_view_list_faded()) s.open_palettes = true;   // the portraits' palettes once the fade is over
        std::fprintf(stderr, "[m3-saves] list re-paged after a restore: native 0 = %02d, native 1 = %02d\n",
                     bound_slot(0), bound_slot(1));
        s.list_ticks = 0;
        new_pass();
        s.paged_at = mother3::save_view_presented_frames();
        s.cut_key = 0;
        s.clear_ticks = 0;
        s.win_top = -1;   // the view starts over too (cursor on the first full row)
        s.worker_off_screen = false;
        g_names_dirty = bus_read_u8(kListMode) == 8;
    }
    // The list opened (or was restored) with the portraits' palettes of the
    // entries the boxes held before they were paged: once its fade-in is over,
    // ask for the paged entries' palettes (request_box_palettes).
    if (s.open_palettes && !mother3::save_view_list_faded()) {
        s.open_palettes = false;
        request_box_palettes(k);
    }
    if (bus_read_u8(kListMode) == 8 && just == 1u && (bus_read_u8(entry_addr(k) + 0x60u) & 1u) &&
        (bus_read_u16(0x04000000u) & 0x0100u) == 0 && (bus_read_u8(kPromptMode) & 1u) == 0) {
        // Title: A on a file opens its submenu this tick; its Copiar copies to
        // "the other" native index (sub_0804E5C4), and the game asks 0x1E or
        // the overwrite question 0x1F from that entry. Bind the other index to
        // the copy destination before the body runs.
        const int src = bound_slot(k);
        const int dst = copy_destination(src);
        if (dst && bound_slot(1 - k) != dst) {
            page_list(1 - k, dst);
            request_box_palettes(k);
            g_names_dirty = true;
            std::fprintf(stderr, "[m3-saves] title: file %02d opened, copy destination %02d bound to native %d\n",
                         src, dst, 1 - k);
        }
        return 0;
    }
    const bool can_redraw = idle && names_redraw_ok();
    if (g_names_dirty && can_redraw) return chain_redraw(cpu, 0, cpu->R[0]);
    const unsigned dispcnt = bus_read_u16(0x04000000u);
    if (!idle || dispcnt == 0 || (dispcnt & 0x0100u) || (bus_read_u8(kPromptMode) & 1u)) {
        s.list_ticks = 0;
        return 0;
    }
    // Worker schedule, once per list open / move / restore: the worker box
    // (the one not under the cursor) is paged through the list's distinct
    // contents, in the order they can appear on screen (prefetch_order), so
    // the view captures their dimmed pictures (it keeps them across list
    // opens and state loads). A content the view has already captured this
    // session is skipped (empty slots share
    // one), so a session pays one page per distinct content; a page whose
    // entry equals the worker's is skipped (nothing to redraw). Each real page
    // costs the game one text redraw, as a cursor move does natively (a lag
    // frame: a 1-frame tap there is not seen; 3-frame taps always are,
    // measured). A page waits until the view could cache the worker's current
    // picture (capture_ok, +4 to capture): paging it away earlier left rows
    // with no picture at all (verify round 1, title opening on 98 / AUTO).
    // Verify round 2: the pass covered only c+2, c-1, c+3, c-2 and c+1, so
    // rows further away were empty boxes whenever they scrolled in.
    const int mode = bus_read_u8(kListMode);
    // The view caches nothing while the list's palette fades (the opening
    // fade-in) and needs its pixels steady for 2 frames after it: a worker
    // held through the fade alone was counted as shown without a picture
    // (0e3a51b, this without 6b3e060's confirmation: at 569x320 the opening
    // pass on AUTO paged 02-05 during the fade-in, and after a DOWN wrap
    // 03-05 stayed empty boxes for ~1 s). Guest PAL RAM only (the view's own
    // measure). (clear_ticks: counted at the top.)
    if (s.no_prefetch) return 0;
    const std::uint64_t presented = mother3::save_view_presented_frames();
    // Rows the view missed (their frames were not presented: a slow PC,
    // a minimised or stalled window, an opening not presented) are paged
    // again once the view presents again: a new pass, which skips what the
    // view did capture. Bounded only for misses with frames presented (a
    // picture the view will not take); misses without presented frames
    // never use it up, so no row stays an empty box after presentation
    // resumes (recheck of 17f1920: counted from guest state alone, a row
    // whose capture frame was not presented was never paged again: 1 in 4
    // presented, 1668 empty row-frames over 18 films; 6b3e060 293).
    if (s.missed && presented != s.missed_at && s.retries < 3) {
        s.missed = false;
        restart_pass();
        if (s.trace) std::fprintf(stderr, "[m3-saves] list prefetch: the view presents again, new pass\n");
    }
    if (s.prefetch < 0) return 0;
    // Hold: until the view has cached the worker's dimmed picture
    // (save_view_has_dimmed); then the worker moves on at the next tick,
    // which with every frame presented is 1 frame after the frame the view
    // caches on (worker_hold: title 13, frog 7 frames after the page, and not
    // before the opening fade-in has settled, worker_could_be_cached). A worker
    // whose content was already captured needs no capture: it moves on after
    // 2 frames.
    const int c = bound_slot(k);
    Entry worker{};
    guest_read(entry_addr(1 - k), worker.data(), kEntryBytes);
    // Captured: the view has cached the content's dimmed picture this session
    // (from a worker page, a worker cut short by a move, an earlier list open).
    auto known = [&](const Entry& e) {
        const std::uint64_t key = shown_key(mode, e);
        if (s.shown.count(key)) return true;
        if (!mother3::save_view_has_dimmed(mode, mother3::save_view_entry_key(e.data()))) return false;
        s.shown.insert(key);
        s.retries = 0;   // progress
        return true;
    };
    const bool worker_known = known(worker);
    const int hold = worker_known || s.worker_off_screen ? 2 : worker_hold(mode);
    // (settle counts from the worker's page; list_ticks only asks for 2 idle
    // ticks since the last page or move, as for a captured worker: an old
    // hold - 4 kept a page waiting ~9 frames after the opening fade.)
    if (++s.list_ticks < 2 || g_names_settle.load() < hold) return 0;
    // Pages the worker to virtual slot v (a prefetch page: one text redraw).
    auto page_worker = [&](int v) {
        page_list(1 - k, v);
        request_box_palettes(k);
        s.paged_at = presented;
        s.worker_off_screen = false;
        if (s.trace) std::fprintf(stderr, "[m3-saves] list prefetch: native %d = %02d\n", 1 - k, v);
        if (mode == 8) {
            if (can_redraw) return chain_redraw(cpu, 0, cpu->R[0]);
            g_names_dirty = true;
        }
        return 0;
    };
    if (!worker_known && !s.worker_off_screen) {
        if (!worker_could_be_cached(mode)) return 0;
        // Held long enough and the view has not cached it.
        if (presented == s.paged_at) {
            // No list frame was presented since the page (a minimised or
            // stalled window, an opening not presented, a headless run):
            // pages capture nothing now, so the pass stops with the row next
            // to the cursor (its forced last, c+1 or 98 on AUTO) live in the
            // worker, the row the player sees first when frames are
            // presented again, and starts over then (above). (Recheck of
            // 17f1920: its pass went on, so after an opening not presented
            // the worker held a far row and 98 / 03 / 04 were empty boxes
            // for 10-20 frames, or for good.)
            s.missed = true;
            s.missed_at = presented;
            s.prefetch = -1;
            const int last = pass_last(c);
            if (s.trace)
                std::fprintf(stderr, "[m3-saves] list prefetch: no frame presented, pass stops on %02d\n", last);
            if (last != c && dir_entry(last) != worker) {
                s.list_ticks = 0;
                return page_worker(last);
            }
            return 0;   // (list_ticks kept: the worker moves on as soon as the view has it)
        }
        // Frames were presented since the page (every frame, or every Nth
        // on a slow PC): wait for the view, up to kConfirmTicks,
        // then move on and page it again later (above).
        constexpr int kConfirmTicks = 30;
        if (++s.confirm_ticks < kConfirmTicks) return 0;
        ++s.retries;   // presented and still not cached
        s.missed = true;
        s.missed_at = presented;
        if (s.trace)
            std::fprintf(stderr, "[m3-saves] list prefetch: native %d = %02d not captured by the view, moving on\n",
                         1 - k, bound_slot(1 - k));
    }
    s.list_ticks = 0;
    s.confirm_ticks = 0;
    if (s.order.empty()) {
        const ViewGeom g = view_geom();
        s.order = prefetch_order(c, win_top(c - 1, g), g, &s.near);
        if (s.trace) {
            std::string o;
            for (std::size_t i = 0; i < s.order.size() && i < 12; ++i) o += " " + std::to_string(s.order[i]);
            std::fprintf(stderr, "[m3-saves] list pass on %02d (top %02d, rows %d + %d px):%s ... last %d\n", c,
                         win_top(c - 1, g) + 1, g.full, g.cut, o.c_str(), s.order.back());
        }
    }
    const std::vector<int>& order = s.order;
    for (; s.prefetch < int(order.size()); ++s.prefetch) {
        const int v = order[std::size_t(s.prefetch)];
        if (v == c || v == bound_slot(1 - k)) continue;
        const Entry e = dir_entry(v);
        const bool last = s.prefetch == int(order.size()) - 1;
        if (e == worker || (!last && known(e))) continue;
        // The content the last move paged away before the view had it comes
        // last (one more pass, below) when it is not on screen nor one key
        // press away (skipping a row in view left it empty for over a second
        // after a quick wrap): in a scroll faster than a hold every
        // pass paged it again right after the move and the next move cut it
        // short again, a redraw that captured nothing and held the next press
        // back (title scroll every 12 frames: presses 1-2 frames later than
        // 17f1920).
        if (!last && s.cut_key && s.prefetch >= s.near && shown_key(mode, e) == s.cut_key) continue;
        ++s.prefetch;
        return page_worker(v);
    }
    if (s.cut_key) {   // the content skipped above: one more pass for it
        s.cut_key = 0;
        restart_pass();
        return 0;
    }
    s.prefetch = -1;   // pass done until the next open / move / restore
    return 0;
}
// Frog list A: the game saves into the cursor's native index. AUTO is the
// autosave's alone: answer with the title list's "not possible" sound
// (tail call of play_sound, returning to the list) and save nothing.
int on_frog_a(ArmCpuState* cpu) {
    if (bus_read_u8(kListMode) != 7) return 0;
    const std::uint32_t menu = cpu->R[0];
    const int k = bus_read_u16(menu + 4) & 1;
    if (bound_slot(k) != kAutoSlot) return 0;
    std::fprintf(stderr, "[m3-saves] frog list: A on AUTO refused (buzz)\n");
    cpu->R[0] = kSoundBuzz;
    cpu->R[15] = kFnPlaySound;
    cpu->cpsr |= CPSR_T_BIT;
    return 1;
}

// Title init (C4): the game offers ABRIR only when RAM entry 0 or 1 is valid.
// With 01 and 02 both empty but a valid file in 03..AUTO, page the newest one
// into native 0 first.
int on_title_init(ArmCpuState*) {
    State& s = S();
    note_generation();
    ensure_store();
    Entry e0{}, e1{};
    guest_read(entry_addr(0), e0.data(), kEntryBytes);
    guest_read(entry_addr(1), e1.data(), kEntryBytes);
    if (entry_valid(e0.data()) || entry_valid(e1.data())) return 0;
    const int v = newest_valid_slot();
    if (v < 3) return 0;
    s.ctx.clear();
    page(0, v);
    std::fprintf(stderr, "[m3-saves] title: 01/02 empty, slot %02d paged into native 0 (ABRIR offered)\n", v);
    return 0;
}

// Sound Player (sub_08086C94 keeps the best of sub_080707C4(0) and (1)): the
// progression of System::sub_0805D6F8 over every slot, so unlocks follow the
// best file wherever it lives. Entry bytes: +0x2A == 1 -> 10; else the
// highest i in 7..0 with +0x22+i == 0xFF -> i + 2; else +0x22 > 1 -> 1; else 0.
int progression_of(const std::uint8_t* e) {
    if (e[0x2A] == 1) return 10;
    for (int i = 7; i >= 0; --i)
        if (e[0x22 + i] == 0xFF) return i + 2;
    return e[0x22] > 1 ? 1 : 0;
}
int on_progression(ArmCpuState* cpu) {
    const int k = int(cpu->R[0]);
    if (k != 0 && k != 1) return 0;
    Entry ram{};
    guest_read(entry_addr(k), ram.data(), kEntryBytes);
    int best = progression_of(ram.data());
    for (int v = 1; v <= kSlotCount; ++v) best = std::max(best, progression_of(dir_entry(v).data()));
    return own_return(cpu, std::uint32_t(best));
}

// ---- dispatch -----------------------------------------------------------------------------------
int hook(std::uint32_t addr, int thumb, ArmCpuState* cpu) {
    State& s = S();
    if (!thumb || !cpu || !s.enabled) return 0;
    switch (addr) {
        case kFnRead: return on_read(cpu);
        case kFnWrite: return on_write(cpu);
        case kFnProbe: return on_probe(cpu);
        case kFnWipe:
        case kFnChipErase: return on_wipe(cpu);
        case kFnNullsub3: return on_nullsub3(cpu);
        case kFnSetMenuSaveSelect: return on_set_menu_save_select(cpu);
        case kFnNavigate: return on_navigate(cpu);
        case kFnMenuSaveSelect: return on_menu_save_select(cpu);
        case kFnFrogA: return on_frog_a(cpu);
        case kFnTitleInit: return on_title_init(cpu);
        case kFnProgression: return on_progression(cpu);
        default: break;
    }
    for (const OpInfo& o : kOps)
        if (o.addr == addr) return on_op(o, cpu);
    return 0;
}

struct Register {
    Register() {
        const std::uint32_t addrs[] = {kFnRead,  kFnWrite, kFnRescan, kFnLoad,      kFnSave,
                                       kFnCopy,  kFnErase, kFnWipe,   kFnMark,      kFnGlobal,
                                       kFnProbe, kFnChipErase, kFnNullsub3, kFnSetMenuSaveSelect,
                                       kFnNavigate, kFnMenuSaveSelect, kFnFrogA, kFnTitleInit,
                                       kFnProgression};
        for (std::uint32_t a : addrs) gba_mod_register_function_entry_plugin(kHookId, a, 1, hook);
    }
} register_hooks;

#if GBARECOMP_TEST_TOOLS
// Capture guard (gbarecomp::runtime_set_state_capture_guard): the host
// halves of the autosave chain, the title names redraw and a save operation
// (its binding and staged sectors) are not in a machine image, so the test
// tools must not take one while the guest is inside one (verify round 1: one
// taken on the autosave's lag frame restored into a reset game). A context
// is still running when the guest's user/system SP is below its entry SP
// (the guest is inside the operation's call tree); a finished one lingers
// harmlessly until the next operation or list tick drops it.
std::uint32_t guest_system_sp() {
    const std::uint32_t mode = g_cpu.cpsr & 0x1Fu;
    return (mode == 0x10u || mode == 0x1Fu) ? g_cpu.R[13] : g_cpu.banked_sp[ARM_BANK_USER];
}
const char* capture_guard() {
    State& s = S();
    if (!s.enabled) return nullptr;
    if (s.chain != State::Chain::Idle) return "MOTHER 3 autosave in progress";
    if (g_redraw.step != RedrawChain::Idle) return "MOTHER 3 save list redraw in progress";
    if (!s.ctx.empty()) {
        const std::uint32_t sp = guest_system_sp();
        for (const Ctx& c : s.ctx)
            if (c.op != Op::Rescan && sp < c.sp) return "MOTHER 3 save operation in progress";
    }
    return nullptr;
}
#endif

// Rooms where a save made there loads differently from how it was played.
// Room 5 (outside Flint's house, chapter 1): its music is started by the door
// transition, not by the room, so a save made there continues in silence
// until the next room change -- natively too (verify round 2: the same AUTO
// bytes in native slot 1 of base_bd0394b load silent; the native game never
// saves there, it has no frog). An AUTO is made at the next room instead.
// Room 61 (the port's own room): the party there
// is child Lucas alone, the real party kept by the mod until the way out; a
// battery save made inside would keep the child party for good.
constexpr int kBuiltinDeny[] = {5, 61};

void parse_deny_env() {
    State& s = S();
    s.deny.assign(std::begin(kBuiltinDeny), std::end(kBuiltinDeny));
    if (const char* d = std::getenv("MOTHER3_AUTOSAVE_DENY")) {
        const char* p = d;
        while (*p) {
            char* end = nullptr;
            const long v = std::strtol(p, &end, 0);
            if (end == p) break;
            if (v < 0) s.deny.erase(std::remove(s.deny.begin(), s.deny.end(), int(-v)), s.deny.end());   // -r: allow r (tests)
            else s.deny.push_back(int(v));
            p = end;
            while (*p == ',' || *p == ' ') ++p;
        }
    }
}

}  // namespace

// ---- public ---------------------------------------------------------------------------------------
void enable(const char* rom_sha1) {
    State& s = S();
    const char* e = std::getenv("MOTHER3_SAVESLOTS");
    if (e && *e == '0') {
        std::fprintf(stderr, "[m3-saves] MOTHER3_SAVESLOTS=0: native 2-slot saves\n");
        return;
    }
    s.rom_sha1 = rom_sha1 ? rom_sha1 : "";
    s.store.on_read = savenames::record;   // the names in the letters of the current language
    for (auto& ch : s.rom_sha1) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    const char* t = std::getenv("MOTHER3_SAVESLOTS_TRACE");
    s.trace = t && *t && *t != '0';
    const char* pf = std::getenv("MOTHER3_SAVESLOTS_PREFETCH");
    s.no_prefetch = pf && *pf == '0';
    if (const char* hm = std::getenv("MOTHER3_SAVESLOTS_HOLD_MARGIN"); hm && *hm)
        s.hold_margin = std::clamp(std::atoi(hm), 1, 30);
    parse_deny_env();
    s.enabled = true;
    gba_mod_set_function_hook_enabled(kHookId, 1);
#if GBARECOMP_TEST_TOOLS
    gbarecomp::runtime_set_state_capture_guard(capture_guard);
#endif
    // The save view shows the 99 rows of this store (MOTHER3_SAVE_VIEW_FAKE
    // installs its own test source afterwards).
    mother3::set_save_list_source(list_source);
}

bool enabled() { return S().enabled; }

void frame_tick(int view_height) {
    State& s = S();
    if (!s.enabled) return;
    s.view_height = view_height;
    note_generation();
    poll_store();
    const int eng = bus_read_u8(kEngineMode);
    if (s.store.is_open()) {
        notice_unavailable_once();
        // Slots that could not be read at start-up: read them again about
        // once a second (a sync tool's lock is usually short), outside any
        // operation.
        if (s.store.any_unavailable() && s.ctx.empty() && s.chain == State::Chain::Idle &&
            ++s.retry_ticks >= 60) {
            s.retry_ticks = 0;
            const std::vector<int> changed = s.store.retry_unavailable(false);
            if (!changed.empty()) after_slots_reread(changed);
        }
    }
    unseed_pending_colour();
    adopt_colour_picks();
    if (eng == 9 || !snap().ok) refresh_snapshot();   // menus: the list may be open
    if (g_names_dirty || g_redraw.step != RedrawChain::Idle) g_names_settle = 0;
    else if (g_names_settle < 1000) ++g_names_settle;
    if (g_redraw.step != RedrawChain::Idle && ++g_redraw.frames > 2) {
        // The chained redraw always completes inside the frame that starts it.
        std::fprintf(stderr, "[m3-saves] NAMES REDRAW CHAIN LOST: dropped\n");
        g_redraw.step = RedrawChain::Idle;
    }
    if (eng < 2 || eng > 7) {
        s.need_arm = true;
        s.consec = 0;
    }
    if (s.chain != State::Chain::Idle && ++s.ticks > 3) {
        std::fprintf(stderr, "[m3-saves] AUTOSAVE ABORTED: the chained save did not come back; "
                             "autosave off for this session\n");
        restore_snapshots();
        s.ctx.clear();
        s.chain = State::Chain::Idle;
        s.autosave_disabled_session = true;
    }
}

save::Entry directory_entry(int v) { return dir_entry(v); }
bool slot_valid(int v) { return entry_valid(dir_entry(v).data()); }

bool page_native(int k, int v) {
    if (k < 0 || k > 1 || v < 1 || v > kSlotCount || !S().ctx.empty()) return false;
    page(k, v);
    return true;
}

int native_binding(int k, bool* resolved) {
    const Binding b = resolve_native(k);
    if (resolved) *resolved = b.resolved;
    return b.slot;
}

void restore_identity() {
    page(0, 1);
    page(1, 2);
}

int last_written_slot() {
    ensure_store();
    return S().store.is_open() ? S().store.index().last_written : 0;
}
int last_manual_slot() {
    ensure_store();
    const int v = S().store.is_open() ? S().store.index().last_manual : 0;
    return v >= 1 ? v : 1;
}
int current_file() { return bus_read_u8(kCurFile); }

void set_autosave_enabled(bool on) {
    S().autosave_on = on;
    std::fprintf(stderr, "[m3-saves] autosave %s\n", on ? "on" : "off");
}
bool autosave_enabled() { return S().autosave_on; }
void set_autosave_suspended(bool on) {
    if (g_autosave_suspended.exchange(on) != on)
        std::fprintf(stderr, "[m3-saves] autosave %s by the debug menu\n", on ? "suspended" : "resumed");
}
std::uint64_t autosave_count() { return S().autosaves; }

}  // namespace mother3::saveslots
