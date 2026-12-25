// mother3_audio_mix.cpp -- separate music and sound-effect volumes (see
// mother3_audio_mix.h).
//
// m4a MusicPlayerTrack (24+ bytes used here): +0x00 flags (bit 0 VOLSET, bit 1
// VOLCHG, bit 2 PITSET, bit 7 EXIST), +0x10 volMR, +0x11 volML, +0x12 vol,
// +0x13 volX, +0x14 pan (s8), +0x15 panX (s8), +0x16 modM (s8), +0x18 modT.
// MusicPlayerInfo: +0x08 trackCount, +0x2C tracks. The seam computes the
// volume part of TrkVolPitSet exactly as the game does (decomp m4a.c), with
// the group factor applied to x, writes volMR / volML, clears VOLSET and
// declines: the original body then does the pitch part and clears the flags.
#include "mother3_audio_mix.h"

#include "gba_bus.h"
#include "ini_section.h"
#include "mod_function_hooks.h"
#include "runtime_arm.h"
#include "runtime_bus_bridge.h"
#include "save_seams.h"

#if defined(GBARECOMP_RUNTIME_UI)
#include "imgui.h"
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace mother3::audiomix {
namespace {

constexpr const char* kPtbrSha1 = "330c62deaf9d285ce316e13a65feb784cec9030f";
constexpr const char* kHookId = "mother3.audio-mix";
constexpr std::uint32_t kTrkVolPitSet = 0x080903E8u;
constexpr std::uint32_t kMPlayTable = 0x08120E1Cu;   // 10 entries of 12 bytes: info, tracks, count
constexpr int kPlayers = 10;

std::atomic<int> g_music{100}, g_sfx{100};
std::atomic<unsigned> g_gen{0};   // bumped on every change (the tick refreshes the tracks)
bool g_enabled = false;
std::string g_config;
std::uint32_t g_info[kPlayers] = {};
bool g_table = false;
unsigned g_seen_gen = 0;

bool music_player(std::uint32_t info) {
    return info && (info == g_info[0] || info == g_info[1] || info == g_info[9]);
}

void read_table() {
    if (g_table) return;
    for (int i = 0; i < kPlayers; ++i) g_info[i] = bus_read_u32(kMPlayTable + 12u * unsigned(i));
    g_table = (g_info[0] >> 24) == 0x03;   // IWRAM pointers
}

// ---- (round 33) smooth music and no menu music
std::atomic<bool> g_smooth{true}, g_no_menu{false};
bool g_seek_mute = false;   // a song positioned over more than one pass (fallback only): its tracks set silent

// ---- smooth music: the variants (same length, loop and tempo; checked with
// (dev notes): 1752 ticks, loop from 24, tempo 120 then 104)
struct Variant { std::uint32_t a, b; std::uint32_t loop_start, length; };
constexpr Variant kVariants[] = {
    {0x08BFFEF0u, 0x08BFF34Cu, 24, 1752},   // songs 116 (Saturn Valley) / 115 (its cave)
};

// (round 34) The variant is positioned inside the very MPlayMain pass that
// plays its first tick, before SoundMain mixes anything of it (SoundMain runs
// the MPlayMain chain first, then SoundMainRAM): nothing of it is heard from
// the wrong place, so nothing is muted (round 33 muted ceil(d/96) passes:
// measured 9.0 frames of silence for d = 651, 10.1 for d = 743). MPlayMain runs
// one tick per 150 of tempoC, a u16 it reloads every tick (at most 436 ticks per
// refill); ply_note, called for every note inside the tick loop (songs 115/116:
// a note at least every 24 ticks from tick 24 on, round34\music\notegaps.py),
// refills it up to the target. Notes started and released inside the pass are
// dropped by SoundMainRAM (START + STOP: status cleared before any mixing).
constexpr std::uint32_t kMPlayMain = 0x0808F358u;   // MPlayMain(info): SoundInfo->func chain, once per player per VBlank
constexpr std::uint32_t kPlyNote = 0x0808F650u;     // ply_note(cmd, info, track): SoundInfo->plynote
constexpr std::uint32_t kIdNumber = 0x68736D53u;    // m4a ID_NUMBER (MusicPlayerInfo +0x34 while not locked)
constexpr unsigned kRefillTicks = 436;              // 150 * 436 + 149 <= 0xFFFF
// measured ~1500 guest cycles per tick (436 ticks at 1x: 3660 samples = 3.35 frames
// of guest time); 1727 ticks at 256x ~ 10k cycles, 8 scanlines of the VBlank
constexpr std::uint32_t kJumpOverclock = 256;
struct Jump {
    std::uint32_t info = 0, hdr = 0, target = 0;
    unsigned frac = 0;           // the tempoC remainder the pass leaves (the song's own phase)
    std::uint32_t saved_oc = 1;
    int passes = 0;
    bool active = false;
} g_jump;
// player 0 at the end of its last pass (estimated at its entry: one tick per
// 150 of tempoC + tempoI) and the tempo it ran at
struct LastPass { std::uint32_t hdr = 0, clock = 0, tc = 0, ti = 0; bool valid = false; } g_last;

void flag_tracks(std::uint32_t info) {
    if (info < 0x03000000u || info > 0x03007FC0u) return;
    const unsigned n = bus_read_u8(info + 0x08);
    const std::uint32_t tracks = bus_read_u32(info + 0x2C);
    if (tracks < 0x03000000u || tracks > 0x03007FC0u || n > 16) return;
    for (unsigned k = 0; k < n; ++k) {
        const std::uint32_t t = tracks + 0x50u * k;
        const unsigned flags = bus_read_u8(t);
        if (flags & 0x80u) bus_write_u8(t, std::uint8_t(flags | 0x03u));
    }
}

// tempoC so that the tick loop stops exactly at g_jump.target. At the entry
// MPlayMain adds tempoI first; inside tick `clock` (counted at its end, then
// tempoC -= 150) the loop goes on while tempoC >= 150.
void set_tempo_counter(std::uint32_t info, std::uint32_t clock, bool at_entry) {
    const std::uint32_t left = g_jump.target > clock ? g_jump.target - clock : 0u;
    const unsigned n = unsigned(std::min<std::uint32_t>(left, kRefillTicks));
    unsigned v = 150u * n + g_jump.frac;
    if (at_entry) {
        const unsigned ti = bus_read_u16(info + 0x20);
        v = v >= ti ? v - ti : 0u;
    }
    bus_write_u16(info + 0x22, std::uint16_t(std::min(v, 0xFFFFu)));
}

// The first TrkVolPitSet of the pass (every track is flagged at its entry).
void jump_pass_end(std::uint32_t info) {
    const std::uint32_t clock = bus_read_u32(info + 0x0C);
    // (a tick or two short is no hole worth a muted pass: measured, the way back
    // from the cave stopped at 741 of 742 and the fallback muted one frame; a
    // tick is ~1.4 frames of the song at its tempo, not heard)
    if (clock + 2u >= g_jump.target || bus_read_u32(info) != g_jump.hdr || g_jump.passes > 120) {
        g_jump.active = false;
        if (g_runtime_overclock == kJumpOverclock) g_runtime_overclock = g_jump.saved_oc;
        if (g_seek_mute) {   // (fallback) the tracks get their volume back in this same pass
            g_seek_mute = false;
            flag_tracks(info);
        }
        std::fprintf(stderr, "[m3-music] positioned: clock %u (target %u) in %d pass(es)\n", unsigned(clock),
                     unsigned(g_jump.target), g_jump.passes);
    } else {
        // not there yet (no note for 436 ticks): silent until it is, as round 33
        g_seek_mute = true;
    }
}

int hook(std::uint32_t addr, int thumb, ArmCpuState* cpu) {
    if (addr != kTrkVolPitSet || !thumb || !cpu || !g_enabled) return 0;
    if (g_jump.active && cpu->R[0] == g_jump.info) jump_pass_end(cpu->R[0]);
    int music = g_music.load(std::memory_order_relaxed), sfx = g_sfx.load(std::memory_order_relaxed);
    if (g_seek_mute) music = 0;
    if (music >= 100 && sfx >= 100) return 0;   // the original, untouched
    if (!g_table) read_table();
    const std::uint32_t info = cpu->R[0], t = cpu->R[1];
    if (t < 0x03000000u || t > 0x03007FC0u) return 0;
    const unsigned flags = bus_read_u8(t);
    if (!(flags & 1u)) return 0;   // no volume to set: the original
    const int f = music_player(info) ? music : sfx;
    std::int32_t x = std::int32_t((std::uint32_t(bus_read_u8(t + 0x12)) * bus_read_u8(t + 0x13)) >> 5);
    const unsigned modT = bus_read_u8(t + 0x18);
    const int modM = static_cast<std::int8_t>(bus_read_u8(t + 0x16));
    if (modT == 1) x = std::int32_t(std::uint32_t(x * (modM + 128)) >> 7);
    x = x * std::clamp(f, 0, 100) / 100;
    std::int32_t y = 2 * static_cast<std::int8_t>(bus_read_u8(t + 0x14)) + static_cast<std::int8_t>(bus_read_u8(t + 0x15));
    if (modT == 2) y += modM;
    y = std::clamp(y, -128, 127);
    bus_write_u8(t + 0x10, std::uint8_t(std::uint32_t((y + 128) * x) >> 8));
    bus_write_u8(t + 0x11, std::uint8_t(std::uint32_t((127 - y) * x) >> 8));
    bus_write_u8(t, std::uint8_t(flags & ~1u));   // the original does the pitch part and clears the rest
    return 0;
}

// The game's own music layer (decomp src/rom.cpp; addresses in source order
// from the push-lr prologues 0x080036E8..0x08003EF8, byte-identical PT-BR = JP).
constexpr const char* kMenuHookId = "mother3.menu-music";
constexpr std::uint32_t kStartSong = 0x080038A4u;          // startSong(u16 song)
constexpr std::uint32_t kFadeInIfPaused = 0x08003A00u;     // musicPlayerFadeInIfPaused_bgm(mp, speed)
constexpr std::uint32_t kFadeIn = 0x08003A60u;             // musicPlayerFadeIn_bgm(mp, speed)
constexpr std::uint32_t kFadeOutTemp = 0x08003AB8u;        // musicPlayerFadeOutTemp_bgm(mp, speed)
constexpr std::uint32_t kStopBgm = 0x08003B58u;            // musicPlayerStop_bgm(mp)
constexpr std::uint32_t kPauseBgm = 0x08003BF8u;           // musicPlayerPause_bgm(mp)
constexpr std::uint32_t kContinueBgm = 0x08003C20u;        // musicPlayerContinue_bgm(mp)
constexpr std::uint32_t kFieldFadeOut = 0x0800882Cu;       // sub_0800882C: both music players faded out
constexpr std::uint32_t kVolumeRamp = 0x08027B84u;         // sub_08027B84(mp, from, to, speed)
constexpr std::uint32_t kMenuMusic = 0x080401BCu;          // sub_080401BC: menu opened (music)
constexpr std::uint32_t kMenuMusicEnd = 0x08040298u;
constexpr unsigned kSongAsYouWish = 0x53u;                 // the status / goods menus' song

// (round 34) the sound kept running through the pause-menu engine switch
constexpr std::uint32_t kSndVsyncOn = 0x080037D8u;         // snd_vsync_on(): m4aSoundVSyncOn
constexpr std::uint32_t kSndVsyncOff = 0x080037E4u;        // snd_vsync_off(): m4aSoundVSyncOff
constexpr std::uint32_t kFieldExitVsyncLr = 0x0800440Au;   // sub_08004114 (field engine) exit: bl snd_vsync_off at 0x08004406
constexpr std::uint32_t kMenuExitVsyncLr = 0x0803DED4u;    // sub_0803DE38 (pause-menu engine) exit: bl at 0x0803DED0
constexpr std::uint32_t kNextEngine = 0x020051E4u;         // gUnknown_020051E4: 2 = the pause menu (sub_08016F1C)
// 64: measured (closing) 54k cycles of guest time for the load, from line ~168;
// the load also polls ~29k cycles of guest time, whose host cost grows with the factor
constexpr std::uint32_t kLoadOverclock = 64;
bool g_load_turbo = false;
std::uint32_t g_load_saved_oc = 1;
int g_load_frames = 0;

void end_load_turbo() {
    g_load_turbo = false;
    if (g_runtime_overclock == kLoadOverclock) g_runtime_overclock = g_load_saved_oc;
}

bool from_menu_music(std::uint32_t lr) {
    lr &= ~1u;
    return lr > kMenuMusic && lr < kMenuMusicEnd;
}

// (round 34) Every pass of player 0: a variant that has just been started is
// positioned inside this pass (see Jump above).
int mplay_main_hook(std::uint32_t addr, int thumb, ArmCpuState* cpu) {
    if (addr != kMPlayMain || !thumb || !cpu || !g_enabled) return 0;
    if (!g_table) read_table();
    const std::uint32_t info = cpu->R[0];
    if (!g_table || info != g_info[0]) return 0;
    if (g_load_turbo) end_load_turbo();   // the VBlank is serviced again
    if (bus_read_u32(info + 0x34) != kIdNumber) return 0;   // locked / sound off: the original returns at once
    const std::uint32_t hdr = bus_read_u32(info), status = bus_read_u32(info + 4), clock = bus_read_u32(info + 0x0C);
    if (status & 0x80000000u) return 0;   // paused: no pass
    static const bool sdbg = [] { const char* e = std::getenv("MOTHER3_MUSIC_DEBUG"); return e && *e == '1'; }();
    if (sdbg && hdr != g_last.hdr)
        std::fprintf(stderr, "[m3-music] p0 %08X -> %08X clock %u -> %u status %08X\n", unsigned(g_last.hdr), unsigned(hdr),
                     unsigned(g_last.clock), unsigned(clock), unsigned(status));
    if (g_jump.active) {
        if (hdr == g_jump.hdr) {   // (fallback) one more pass toward the target, silent
            ++g_jump.passes;
            flag_tracks(info);
            g_jump.saved_oc = std::min(g_jump.saved_oc, g_runtime_overclock);
            g_runtime_overclock = std::max(g_runtime_overclock, kJumpOverclock);
            set_tempo_counter(info, clock, true);
            return 0;
        }
        g_jump.active = false;    // replaced meanwhile
        if (g_seek_mute) { g_seek_mute = false; flag_tracks(info); }
    }
    // MPlayStart (decomp m4a.c) leaves status 0, clock 0 and the tracks
    // EXIST | START: this pass is the song's first one
    const std::uint32_t tracks = bus_read_u32(info + 0x2C);
    const bool exists = tracks >= 0x03000000u && tracks <= 0x03007FC0u && (bus_read_u8(tracks) & 0x80u);
    const bool playing = exists && (status & 0xFFFFu);
    if (g_smooth.load(std::memory_order_relaxed) && g_last.valid && hdr != g_last.hdr && clock <= 8 && exists) {
        for (const auto& v : kVariants) {
            if (!((g_last.hdr == v.a && hdr == v.b) || (g_last.hdr == v.b && hdr == v.a))) continue;
            // where the other one is (its clock counts on through the loop):
            // the tick it would have reached at the end of this pass
            const std::uint32_t loop = v.length - v.loop_start;
            auto wrap = [&](std::uint32_t t) { return t < v.length ? t : v.loop_start + (t - v.loop_start) % loop; };
            const std::uint32_t want = wrap(g_last.clock + (g_last.tc + g_last.ti) / 150u), now = wrap(clock);
            int d = int(want) - int(now);
            if (d < 0) d += int(loop);
            if (d > 0) {
                const unsigned ti = bus_read_u16(info + 0x20), tc = bus_read_u16(info + 0x22);
                g_jump = Jump{};
                g_jump.info = info;
                g_jump.hdr = hdr;
                g_jump.target = clock + std::uint32_t(d);
                g_jump.frac = (tc + ti) % 150u;
                g_jump.saved_oc = g_runtime_overclock;
                g_jump.passes = 1;
                g_jump.active = true;
                g_runtime_overclock = std::max(g_runtime_overclock, kJumpOverclock);
                flag_tracks(info);   // TrkVolPitSet runs for every track at the end of the pass: jump_pass_end
                set_tempo_counter(info, clock, true);
                std::fprintf(stderr, "[m3-music] song %08X follows %08X: positioned at tick %u (%d ticks) in its first pass\n",
                             unsigned(hdr), unsigned(g_last.hdr), unsigned(want), d);
            }
            break;
        }
    }
    // (the old song stays the reference through the new one's status-0 first pass)
    if (g_jump.active) {
        g_last = LastPass{hdr, g_jump.target, g_jump.frac, 150u, true};
    } else if (playing) {
        const unsigned ti = bus_read_u16(info + 0x20), tc = bus_read_u16(info + 0x22);
        g_last = LastPass{hdr, clock + (tc + ti) / 150u, (tc + ti) % 150u, ti, true};
    }
    return 0;
}

// (round 34) Inside the tick loop: refill tempoC up to the target.
int ply_note_hook(std::uint32_t addr, int thumb, ArmCpuState* cpu) {
    if (addr != kPlyNote || !thumb || !cpu || !g_jump.active || cpu->R[1] != g_jump.info) return 0;
    set_tempo_counter(g_jump.info, bus_read_u32(g_jump.info + 0x0C), false);
    return 0;
}

int skip_call(ArmCpuState* cpu) {
    cpu->R[15] = cpu->R[14] & ~1u;
    return 1;
}

int menu_hook(std::uint32_t addr, int thumb, ArmCpuState* cpu) {
    if (!thumb || !cpu || !g_enabled) return 0;
    static const bool dbg = [] { const char* e = std::getenv("MOTHER3_MUSIC_DEBUG"); return e && *e == '1'; }();
    const std::uint32_t lr = cpu->R[14];
    if (dbg)
        std::fprintf(stderr, "[m3-music] call %08X r0=%u r1=%u r2=%u r3=%u lr=%08X\n", unsigned(addr), unsigned(cpu->R[0]),
                     unsigned(cpu->R[1]), unsigned(cpu->R[2]), unsigned(cpu->R[3]), unsigned(lr));
    // The menu opening (measured, slot 4): sub_08016F1C (r0 = gUnknown_020051E4
    // = 2, the menu) calls sub_0800882C, which fades both music players out
    // (musicPlayerFadeOutTemp_bgm, or sub_08027B84 below 100%); then
    // sub_080401BC stops both and starts song 83. Closing, the game starts
    // song 139 (silence) on player 1 and continues player 0.
    static bool menu_fade = false;
    if (addr == kFieldFadeOut) {
        menu_fade = g_no_menu.load(std::memory_order_relaxed) && (lr & ~1u) == 0x08016F3Cu && cpu->R[0] == 2;
        return 0;
    }
    if (addr == kSndVsyncOn) {   // the next engine is up (m4aSoundVSyncOn itself returns at once: ident == ID)
        if (g_load_turbo) end_load_turbo();
        return 0;
    }
    if (!g_no_menu.load(std::memory_order_relaxed)) return 0;
    const std::uint32_t l = lr & ~1u;
    // (round 34) The field <-> pause-menu engine switch: the game stops the
    // sound (m4aSoundVSyncOff: timer 0 and the FIFO DMAs off, PCM buffer
    // zeroed), loads with the VBlank IRQ disabled, then waits for VCOUNT 159
    // in m4aSoundVSyncOn. Measured (slot 4, goods menu): opening 1.67 frames
    // with the timer off + 1 frame of the zeroed buffer = 2.7 frames of
    // silence; closing 3.94 + 2.0 = 6.0 frames. With the original menu music
    // that hole sits in the song change; with the field music going on it is
    // heard. The sound keeps running instead, and the load runs at
    // kLoadOverclock so that it ends long before the next VBlank (measured at
    // 64x: closing 54k cycles from line ~168, opening ~5k): no VBlank, so no
    // m4aSoundVSync / SoundMain, is missed.
    if (addr == kSndVsyncOff &&
        ((l == kFieldExitVsyncLr && bus_read_u8(kNextEngine) == 2) || l == kMenuExitVsyncLr)) {
        g_load_saved_oc = g_runtime_overclock;
        g_load_turbo = true;
        g_load_frames = 0;
        g_runtime_overclock = std::max(g_runtime_overclock, kLoadOverclock);
        return skip_call(cpu);
    }
    const bool in_field_fade = l > kFieldFadeOut && l < kFieldFadeOut + 0x80u;
    if (menu_fade && in_field_fade && (addr == kFadeOutTemp || addr == kVolumeRamp) && cpu->R[0] <= 1) return skip_call(cpu);
    // The status / goods menus: no field music stop, no "As You Wish".
    if (addr == kStartSong && (cpu->R[0] & 0xFFFFu) == kSongAsYouWish && from_menu_music(lr)) return skip_call(cpu);
    if (addr == kStopBgm && from_menu_music(lr)) return skip_call(cpu);
    return 0;
}

struct Register {
    Register() {
        gba_mod_register_function_entry_plugin(kHookId, kTrkVolPitSet, 1, hook);
        for (std::uint32_t a : {kStartSong, kFadeInIfPaused, kFadeIn, kFadeOutTemp, kStopBgm, kPauseBgm, kContinueBgm,
                                kFieldFadeOut, kVolumeRamp, kSndVsyncOff, kSndVsyncOn})
            gba_mod_register_function_entry_plugin(kMenuHookId, a, 1, menu_hook);
        gba_mod_register_function_entry_plugin(kHookId, kMPlayMain, 1, mplay_main_hook);
        gba_mod_register_function_entry_plugin(kHookId, kPlyNote, 1, ply_note_hook);
    }
} register_hook;

void smooth_frame(bool restored) {
    if (restored) {   // a state load: no song change to follow, nothing being positioned, no load going on
        g_jump = Jump{};
        g_last = LastPass{};
        g_seek_mute = false;
        g_load_turbo = false;
    }
    // (a load the game never ended with snd_vsync_on / a VBlank: give the speed back)
    if (g_load_turbo && ++g_load_frames > 30) end_load_turbo();
}

void save() {
    if (g_config.empty()) return;
    gbarecomp::ini_update_section(g_config, "Enhancements",
                                  {{"music_volume", std::to_string(g_music.load())},
                                   {"sfx_volume", std::to_string(g_sfx.load())}});
}

int parse_pct(const std::string& s, int fallback) {
    if (s.empty()) return fallback;
    char* end = nullptr;
    const long v = std::strtol(s.c_str(), &end, 10);
    return end == s.c_str() ? fallback : int(std::clamp<long>(v, 0, 100));
}

}  // namespace

void enable(const char* rom_sha1, const char* config_path) {
    if (!rom_sha1) return;
    std::string sha(rom_sha1);
    for (char& ch : sha) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    if (sha != kPtbrSha1) return;
    g_enabled = true;
    g_config = config_path ? config_path : "";
    if (!g_config.empty()) {
        const auto kv = gbarecomp::ini_read_section(g_config, "Enhancements");
        auto get = [&](const char* k) { auto it = kv.find(k); return it == kv.end() ? std::string() : it->second; };
        g_music = parse_pct(get("music_volume"), 100);
        g_sfx = parse_pct(get("sfx_volume"), 100);
    }
    if (const char* e = std::getenv("MOTHER3_MUSIC_VOLUME"); e && *e) g_music = parse_pct(e, 100);
    if (const char* e = std::getenv("MOTHER3_SFX_VOLUME"); e && *e) g_sfx = parse_pct(e, 100);
    gba_mod_set_function_hook_enabled(kHookId, 1);
    gba_mod_set_function_hook_enabled(kMenuHookId, 1);
    if (const char* e = std::getenv("MOTHER3_SMOOTH_MUSIC"); e && *e) g_smooth = *e != '0';
    if (const char* e = std::getenv("MOTHER3_NO_MENU_MUSIC"); e && *e) g_no_menu = *e != '0';
    g_seen_gen = g_gen.load();   // nothing to refresh at boot (no track plays yet)
    std::fprintf(stderr, "[m3-audio] music %d%% sound effects %d%%\n", g_music.load(), g_sfx.load());
}

int music_volume() { return g_music.load(); }
int sfx_volume() { return g_sfx.load(); }
bool smooth_music() { return g_smooth.load(); }
void set_smooth_music(bool on) {
    if (const char* e = std::getenv("MOTHER3_SMOOTH_MUSIC"); e && *e) on = *e != '0';
    g_smooth = on;
}
bool seeking() { return g_jump.active; }
std::uint32_t turbo() { return g_jump.active ? kJumpOverclock : g_load_turbo ? kLoadOverclock : 0u; }
bool no_menu_music() { return g_no_menu.load(); }
void set_no_menu_music(bool on) {
    if (const char* e = std::getenv("MOTHER3_NO_MENU_MUSIC"); e && *e) on = *e != '0';
    g_no_menu = on;
}

void frame_tick() {
    if (!g_enabled) return;
    // (also after a state load with a volume below 100%: the loaded tracks
    // keep the volumes they were saved with until the game sets them again)
    static std::uint64_t restore_gen = gbarecomp::runtime_restore_generation();
    const std::uint64_t rg = gbarecomp::runtime_restore_generation();
    const bool restored = rg != restore_gen;
    const bool reloaded = restored && (g_music.load() < 100 || g_sfx.load() < 100);
    restore_gen = rg;
    read_table();
    smooth_frame(restored);
    const unsigned gen = g_gen.load();
    if (gen == g_seen_gen && !reloaded) return;
    g_seen_gen = gen;
    read_table();
    if (!g_table) return;
    // The playing tracks recompute their volume (MPT_FLG_VOLCHG) on the next
    // sound tick, so a change is heard at once.
    for (int i = 0; i < kPlayers; ++i) {
        const std::uint32_t info = g_info[i];
        if (info < 0x03000000u || info > 0x03007FC0u) continue;
        const unsigned n = bus_read_u8(info + 0x08);
        const std::uint32_t tracks = bus_read_u32(info + 0x2C);
        if (tracks < 0x03000000u || tracks > 0x03007FC0u || n > 16) continue;
        for (unsigned k = 0; k < n; ++k) {
            const std::uint32_t t = tracks + 0x50u * k;
            const unsigned flags = bus_read_u8(t);
            if (flags & 0x80u) bus_write_u8(t, std::uint8_t(flags | 0x03u));
        }
    }
}

#if defined(GBARECOMP_RUNTIME_UI)
void draw_audio_items() {
    if (!g_enabled) return;
    const float scale = ImGui::GetFontSize() / 17.0f;
    auto slider = [&](const char* label, std::atomic<int>& v, const char* tip) {
        int x = v.load();
        ImGui::SetNextItemWidth(200.0f * scale);
        if (ImGui::SliderInt(label, &x, 0, 100, "%d%%", ImGuiSliderFlags_AlwaysClamp) && x != v.load()) {
            v = x;
            ++g_gen;
        }
        if (ImGui::IsItemDeactivatedAfterEdit()) save();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort | ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::BeginTooltip();
            ImGui::PushTextWrapPos(ImGui::GetFontSize() * 26.0f);
            ImGui::TextUnformatted(tip);
            ImGui::PopTextWrapPos();
            ImGui::EndTooltip();
        }
    };
    slider("Música", g_music, "Volume das músicas do jogo (mapa, batalhas, cenas), dentro do volume geral.");
    slider("Efeitos sonoros", g_sfx, "Volume dos efeitos sonoros (passos, menus, golpes, diálogos), dentro do volume geral.");
}
#endif

}  // namespace mother3::audiomix
