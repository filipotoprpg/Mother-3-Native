// mother3_discord.cpp -- Discord Rich Presence (see mother3_discord.h).
//
// Game state (PT-BR ROM, measured round 14, (dev notes)):
// - gEngineMode (0x02004848): 0..7 field, 8 battle (also the death screen),
//   9 pause menus, 10..14 logo / title / file select / naming.
// - Chapter: the game's progression flags (see chapter() below).
// - Place: the debug menu's map name table (translated): u16 offsets for
//   rooms 0..998 at ROM 0x08D1EEC0, strings at 0x08D1F690; u16 characters,
//   c < 0x5F is ASCII c + 0x20 (0x40 a space), 0xFF01 separates the area
//   from the spot, 0xFFFF ends; accented letters 0x63 Á, 0x81 á, 0x83 ã,
//   0x87 ç, 0x89 é, 0x8A ê, 0x8D í, 0x93 ó, 0x94 ô, 0x99 ú.
//   Current room: gGame+0x67AC (0x0200C3AC).
// - Enemy: gEncounter (0x020047E0): byte 0 == 1 -> battle group u16 at +0xA
//   (gBattleGroupTable ROM 0x080EC930, 16-byte records: count at +1, ids at
//   +2); else the enemy ids as u16 from +0xC (low byte = id). Names: ROM
//   0x08D23498, 20 u16 per enemy, 330 entries.
#include "mother3_discord.h"

#include "gba_bus.h"
#include "ini_section.h"
#include "runtime_bus_bridge.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <thread>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace mother3::discord {
namespace {

std::atomic<bool> g_enabled{true};
std::atomic<bool> g_started{false};
std::string g_client_id;

constexpr std::uint32_t kEngineMode = 0x4848, kSave = 0x4860, kRoom = 0xC3AC, kEncounter = 0x47E0;
constexpr std::uint32_t kRoomNames = 0x00D1EEC0, kRoomStrings = 0x00D1F690;   // ROM offsets
constexpr std::uint32_t kGroups = 0x000EC930, kEnemyNames = 0x00D23498;
constexpr int kRooms = 999, kEnemies = 330;

struct Mem {
    const std::uint8_t* ewram = nullptr;
    const std::uint8_t* rom = nullptr;
    std::size_t rom_size = 0;
    unsigned u8(std::uint32_t off) const { return ewram[off]; }
    unsigned u16(std::uint32_t off) const { return ewram[off] | (ewram[off + 1] << 8); }
    unsigned r16(std::uint32_t off) const { return off + 1 < rom_size ? rom[off] | (rom[off + 1] << 8) : 0xFFFF; }
};

void put_utf8(std::string& s, unsigned cp) {
    if (cp < 0x80) s += char(cp);
    else { s += char(0xC0 | (cp >> 6)); s += char(0x80 | (cp & 0x3F)); }
}

// One game string (u16 characters) as UTF-8; 0xFF01 becomes " - ".
std::string decode(const Mem& m, std::uint32_t off, int max_chars) {
    std::string s;
    for (int k = 0; k < max_chars; ++k) {
        const unsigned c = m.r16(off + 2u * unsigned(k));
        if (c == 0xFFFF) break;
        if (c == 0xFF01) { s += " - "; continue; }
        if (c == 0x40 || c == 0x00) { s += ' '; continue; }
        if (c < 0x5F) { s += char(c + 0x20); continue; }
        switch (c) {
        case 0x63: put_utf8(s, 0xC1); break;
        case 0x99: put_utf8(s, 0xFA); break;
        default:
            if (c >= 0x80 && c <= 0x9F) put_utf8(s, c + 0x60);   // Latin-1 lower letters
            break;
        }
    }
    return s;
}

std::string room_name(const Mem& m, unsigned room) {
    if (room >= unsigned(kRooms) || kRoomStrings >= m.rom_size) return {};
    const unsigned off = m.r16(kRoomNames + 2u * room);
    if (off >= 0x4000) return {};
    return decode(m, kRoomStrings + off, 60);
}

std::string enemy_name(const Mem& m, unsigned id) {
    if (id == 0 || id >= unsigned(kEnemies) || kEnemyNames >= m.rom_size) return {};
    return decode(m, kEnemyNames + 40u * id, 20);
}

// The game's own chapter (System::getGameProgression, 0x0805D64C): progression
// flag n is the byte gSave+0x380+n (get_progression_flag, 0x080029BC); a
// chapter has begun once the previous one's flag reads 0xFF (flags 1, 2, 3, 4,
// 21, 22, 23 for chapters 2..8; 24 after chapter 8). The file select shows the
// same bytes. The earlier event-flag marks came late: the user, at the start
// of chapter 5, saw "Capitulo 4" (round 27b). Checked on the 63 round-13 story
// states of chapters 1-8: 0 mismatches.
int chapter(const Mem& m) {
    struct Mark { int flag, n; };
    static constexpr Mark kMarks[] = {{24, 8}, {23, 8}, {22, 7}, {21, 6}, {4, 5}, {3, 4}, {2, 3}, {1, 2}};
    for (const auto& k : kMarks)
        if (m.u8(kSave + 0x380 + std::uint32_t(k.flag)) == 0xFF) return k.n;
    return 1;
}

std::string first_enemy(const Mem& m) {
    if (m.u8(kEncounter) == 1) {
        const unsigned grp = m.u16(kEncounter + 0xA);
        if (grp < 65) {
            const std::uint32_t r = kGroups + 16u * grp;
            if (r + 3 < m.rom_size && m.rom[r + 1] >= 1) return enemy_name(m, m.rom[r + 2]);
        }
        return {};
    }
    const unsigned n = m.u8(kEncounter + 5);
    for (unsigned i = 0; i < n && i < 5; ++i) {
        const std::string s = enemy_name(m, m.u16(kEncounter + 0xC + 2 * i) & 0xFF);
        if (!s.empty()) return s;
    }
    return {};
}

std::string json_escape(const std::string& s) {
    std::string o;
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += char(c); }
        else if (c < 0x20) o += ' ';
        else o += char(c);
    }
    return o;
}

// ---- Discord IPC (frames: u32 opcode, u32 length, JSON) ---------------------
#if defined(_WIN32)
class Ipc {
public:
    ~Ipc() { close(); }
    bool open(const std::string& client_id) {
        for (int i = 0; i < 10 && h_ == INVALID_HANDLE_VALUE; ++i) {
            char name[64];
            std::snprintf(name, sizeof name, "\\\\.\\pipe\\discord-ipc-%d", i);
            h_ = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        }
        if (h_ == INVALID_HANDLE_VALUE) return false;
        if (!send(0, "{\"v\":1,\"client_id\":\"" + json_escape(client_id) + "\"}")) { close(); return false; }
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        if (!drain()) { close(); return false; }
        std::fprintf(stderr, "[mother3:discord] connected\n");
        return true;
    }
    bool connected() const { return h_ != INVALID_HANDLE_VALUE; }
    bool send(std::uint32_t op, const std::string& json) {
        if (h_ == INVALID_HANDLE_VALUE) return false;
        std::string frame(8, '\0');
        const std::uint32_t len = std::uint32_t(json.size());
        std::memcpy(&frame[0], &op, 4);
        std::memcpy(&frame[4], &len, 4);
        frame += json;
        DWORD written = 0;
        if (!WriteFile(h_, frame.data(), DWORD(frame.size()), &written, nullptr) || written != frame.size()) {
            close();
            return false;
        }
        return true;
    }
    // Reads whatever Discord answered (never blocks); false: the pipe is gone.
    bool drain() {
        if (h_ == INVALID_HANDLE_VALUE) return false;
        for (;;) {
            DWORD avail = 0;
            if (!PeekNamedPipe(h_, nullptr, 0, nullptr, &avail, nullptr)) { close(); return false; }
            if (!avail) return true;
            char buf[4096];
            DWORD got = 0;
            if (!ReadFile(h_, buf, avail < sizeof buf ? avail : DWORD(sizeof buf), &got, nullptr)) { close(); return false; }
        }
    }
    void close() {
        if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
        h_ = INVALID_HANDLE_VALUE;
    }
private:
    HANDLE h_ = INVALID_HANDLE_VALUE;
};
#endif

struct Presence {
    std::string details, state;
    bool operator==(const Presence& o) const { return details == o.details && state == o.state; }
};

// The presence for the current guest state; false = nothing readable yet.
bool sample(Presence* out, std::string* last_place) {
    auto* bus = gbarecomp::active_bus();
    if (!bus || !bus->ewram_ptr() || !bus->rom_ptr()) return false;
    Mem m{bus->ewram_ptr(), bus->rom_ptr(), bus->rom_size()};
    const unsigned eng = m.u8(kEngineMode);
    const std::uint32_t playtime = m.u16(kSave + 0x210) | (std::uint32_t(m.u16(kSave + 0x212)) << 16);
    if (mother3::gameover_screen_active()) { *out = {"Fim de Jogo", ""}; return true; }
    if (eng >= 10 || playtime == 0) { *out = {"Tela Título", ""}; return true; }
    const std::string ch = "Capítulo " + std::to_string(chapter(m));
    if (eng == 8) {
        const std::string foe = first_enemy(m);
        *out = {ch, foe.empty() ? std::string("Batalhando") : "Batalhando contra " + foe};
        return true;
    }
    // Field (0..7) and pause menus (9): the last named place (cutscene-only
    // rooms have no name).
    if (eng <= 7) {
        const std::string place = room_name(m, m.u16(kRoom));
        if (!place.empty()) *last_place = place;
    }
    *out = {ch, *last_place};
    return true;
}

void run() {
    // MOTHER3_DISCORD_DRYRUN=1 (tests): log each new presence, never connect.
    if (const char* e = std::getenv("MOTHER3_DISCORD_DRYRUN"); e && *e == '1') {
        Presence shown;
        std::string place;
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            Presence p;
            if (!g_enabled.load() || !sample(&p, &place) || p == shown) continue;
            shown = p;
            std::fprintf(stderr, "[mother3:discord] dry-run %s | %s\n", p.details.c_str(), p.state.c_str());
        }
    }
#if defined(_WIN32)
    Ipc ipc;
    const long long start = static_cast<long long>(std::time(nullptr));
    Presence shown;
    bool have_shown = false;
    std::string place;
    auto next_try = std::chrono::steady_clock::now();
    auto last_send = std::chrono::steady_clock::now() - std::chrono::seconds(60);
    unsigned nonce = 0;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(2));
        const auto now = std::chrono::steady_clock::now();
        if (!g_enabled.load()) {
            if (ipc.connected()) {
                ipc.send(1, "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":" + std::to_string(GetCurrentProcessId()) +
                                "},\"nonce\":\"" + std::to_string(++nonce) + "\"}");
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
                ipc.drain();
                ipc.close();
                std::fprintf(stderr, "[mother3:discord] off\n");
            }
            have_shown = false;
            continue;
        }
        if (!ipc.connected()) {
            if (now < next_try || g_client_id.empty()) continue;
            if (!ipc.open(g_client_id)) { next_try = now + std::chrono::seconds(20); continue; }
            have_shown = false;
        }
        if (!ipc.drain()) continue;
        Presence p;
        if (!sample(&p, &place)) continue;
        if (have_shown && p == shown) continue;
        if (now - last_send < std::chrono::seconds(4)) continue;   // Discord: 5 updates / 20 s
        std::string act = "{\"details\":\"" + json_escape(p.details) + "\"";
        if (!p.state.empty()) act += ",\"state\":\"" + json_escape(p.state) + "\"";
        act += ",\"timestamps\":{\"start\":" + std::to_string(start) + "}";
        act += ",\"assets\":{\"large_image\":\"mother3\",\"large_text\":\"MOTHER 3\"}}";
        const std::string cmd = "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":" + std::to_string(GetCurrentProcessId()) +
                                ",\"activity\":" + act + "},\"nonce\":\"" + std::to_string(++nonce) + "\"}";
        if (!ipc.send(1, cmd)) continue;
        last_send = now;
        shown = p;
        have_shown = true;
        std::fprintf(stderr, "[mother3:discord] %s | %s\n", p.details.c_str(), p.state.c_str());
    }
#endif
}

}  // namespace

void start(const std::string& config_path) {
    if (g_started.exchange(true)) return;
    const auto kv = gbarecomp::ini_read_section(config_path, "Enhancements");
    if (auto it = kv.find("discord_client_id"); it != kv.end()) g_client_id = it->second;
    if (const char* e = std::getenv("MOTHER3_DISCORD_CLIENT_ID"); e && *e) g_client_id = e;
    // Without an application id nothing connects (the presence stays off).
    std::fprintf(stderr, "[mother3:discord] client id %s, %s\n", g_client_id.empty() ? "(none)" : g_client_id.c_str(),
                 g_enabled.load() ? "on" : "off");
    std::thread(run).detach();
}

bool enabled() { return g_enabled.load(); }
void set_enabled(bool on) { g_enabled.store(on); }

}  // namespace mother3::discord
