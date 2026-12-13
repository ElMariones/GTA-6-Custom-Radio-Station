// wheel_inject.cpp  --  put a "Custom" station on the radio wheel (PC / Xbox build 1.0.2.1).
//
// Port of GTA6-FM's PS5 game_add_custom() + game_ui_entry() (src/player/game.c), with offsets
// confirmed by the wheel probe on the user's PC build:
//
//                         PS5 (PPSA38500)   PC 1.0.2.1   probe evidence
//   radio object ptr      eboot+0xDCEC6C0   +0x0AB5CDF8  object found, list/counts valid
//   UI table / count      +0x008 / +0x010   same         24 entries, fd094486 + 914c61b6 present
//   station list          +0x040            same         22 wheel stations in order
//   total count           +0x840            same         141
//   wheel count           +0x964            same         22
//   list-changed flag     +0x978            +0x978?      (byte written, see below)
//   current station       +0xF68            +0xF60       current-station pointer
//   station asset ptr     +0x368            +0x360       hashes resolve at +0x360
//   station self-ptrs     0/18/198/270      0/18/190/268
//
// The clone lives in memory this plugin allocates (PS5 had to borrow an unused BSS page).
// Instead of the PS5's field-by-field reset (its offsets before +0x190 are not known on PC yet),
// the template station is copied whole, its self-pointers are rebased, and the cloned asset
// gets the Custom hash with its track lists cleared, so the game has nothing to play on it.
//
// Several Custom stations: slot 0 is the original Custom (kCustomHash); slots 1.. are more clones of
// the same template, each in its own 0x1000-byte block with its own hash (joaat("VIP_RADIO_CUSTOM_<k+1>"))
// and its own UI-table record. Only slot 0 ever carries a world genre.

#include "wheel_inject.hpp"
#include "wheel_probe.hpp"
#include "world_mix.hpp"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

namespace fm {
namespace {

constexpr uintptr_t kRadioPtrRva = 0x0AB5CDF8;
constexpr uint32_t O_TAB = 0x8, O_TAB_CNT = 0x10, O_LIST = 0x40, O_COUNT = 0x840, O_WHEEL = 0x964;
constexpr uint32_t O_CHANGE = 0x978, O_CUR = 0xF60;
constexpr uint32_t ST_SIZE = 0x668;     // PS5 0x670, minus the 8-byte shift seen on PC
constexpr uint32_t ST_ASSET = 0x360;
constexpr uint32_t AS_OFF = 0x700, AS_MAX = 0x400;
constexpr uint32_t ICON_DONOR = 0x914C61B6u;
constexpr uint32_t kTemplateStationHash = 0xFD094486u;   // joaat("radio_mudclub"), Thrillbilly Mud Club Radio

constexpr int kMax = kMaxCustomStations;

uintptr_t g_obj = 0;
// One clone per slot, each 0x1000 bytes: station at +0, asset at +0x700. Slot 0 is the original Custom.
uint8_t* g_clones[kMax] = {};
bool g_built_slot[kMax] = {};
// Published clone addresses (0 = not built), read lock-free by game-thread hooks.
std::atomic<uintptr_t> g_clone_addr[kMax];
std::atomic<int> g_count{1};          // stations on the wheel (1..kMax)
std::atomic<int> g_active{0};         // the slot the plugin's music engine plays
int g_icon[kMax] = {-1, -1, -1, -1, -1, -1, -1, -1};
uint32_t g_labels[kMax] = {0xFD094486u, 0xFD094486u, 0xFD094486u, 0xFD094486u,
                           0xFD094486u, 0xFD094486u, 0xFD094486u, 0xFD094486u};   // set by the plugin
uint8_t* g_tab = nullptr;
bool g_silence = true;
uintptr_t g_tpl = 0;                  // the template station all clones are copied from

uint32_t joaat(const char* s)
{
    uint32_t h = 0;
    for (; *s; ++s) {
        char c = *s;
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        h += (uint8_t)c;
        h += h << 10;
        h ^= h >> 6;
    }
    h += h << 3;
    h ^= h >> 11;
    h += h << 15;
    return h;
}

struct HashTable {
    uint32_t h[kMax];
    HashTable()
    {
        h[0] = kCustomHash;
        for (int k = 1; k < kMax; ++k) {
            char b[32];
            snprintf(b, sizeof b, "VIP_RADIO_CUSTOM_%d", k + 1);
            h[k] = joaat(b);
        }
    }
};
const HashTable g_hashes;

bool is_ours(uintptr_t s)
{
    if (!s) return false;
    for (int k = 0; k < kMax; ++k)
        if (g_clones[k] && (uintptr_t)g_clones[k] == s) return true;
    return false;
}

// World mix: the genre Custom carries, so passing cars and world radios can pick it (see
// wheel_set_world_genre). Station +0x380 points at the station's genre object (game metadata type
// 0x15: header "15 xx aa aa aa 00 00 00", name hash joaat("RADIO_GENRE_<name>") at +8). Every
// genre-based pick in the game (a driver's taste, a shop's or bar's genre list) compares this
// pointer, so while it is empty the game never chooses Custom by itself.
constexpr uint32_t ST_GENRE = 0x380;
std::string g_genre_name;         // as written in radio.ini ("" = none)
uint64_t g_genre_want = 0;        // genre object Custom should carry (0 = none)
uint64_t g_tpl_genre = 0;         // the template station's own genre object (a known good one)
bool g_genre_resolved = false;

bool rd(uintptr_t a, void* out, size_t n)
{
    if (a < 0x10000) return false;
    __try { memcpy(out, reinterpret_cast<const void*>(a), n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool wr(uintptr_t a, const void* in, size_t n)
{
    if (a < 0x10000) return false;
    __try { memcpy(reinterpret_cast<void*>(a), in, n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
uint64_t rq(uintptr_t a) { uint64_t v = 0; rd(a, &v, 8); return v; }
uint32_t rd32(uintptr_t a) { uint32_t v = 0; rd(a, &v, 4); return v; }

uint32_t station_hash(uintptr_t s)
{
    const uint64_t a = rq(s + ST_ASSET);
    return a ? rd32(a + 8) : 0;
}

void hexdump(LogFn L, const char* tag, uintptr_t a, size_t n)
{
    for (size_t off = 0; off < n; off += 32) {
        uint8_t b[32] = {};
        rd(a + off, b, 32);
        char line[128];
        int k = snprintf(line, sizeof line, "%s +%03zX:", tag, off);
        for (int i = 0; i < 32; ++i) k += snprintf(line + k, sizeof line - k, i % 8 ? "%02x" : " %02x", b[i]);
        L("%s", line);
    }
}

bool is_genre_obj(uint64_t p)
{
    uint8_t h[8];
    return rd((uintptr_t)p, h, 8) && h[0] == 0x15 && h[2] == 0xAA && h[3] == 0xAA && h[4] == 0xAA &&
           h[5] == 0 && h[6] == 0 && h[7] == 0;
}

// A genre object the game is using, to search the others from: they all sit together in the game's
// radio data (about 1.5 KB for the 79 genres of 1.0.2.1).
uint64_t known_genre()
{
    if (is_genre_obj(g_tpl_genre)) return g_tpl_genre;
    const uint32_t wheel = g_obj ? rd32(g_obj + O_WHEEL) : 0;
    for (uint32_t i = 0; i < wheel && i < 64; ++i) {
        const uint64_t s = rq(g_obj + O_LIST + 8ull * i);
        if (s && !is_ours((uintptr_t)s) && is_genre_obj(rq((uintptr_t)s + ST_GENRE)))
            return rq((uintptr_t)s + ST_GENRE);
    }
    return 0;
}

// The genre object with this name hash, searched near a known one.
uint64_t find_genre(uint64_t from, uint32_t hash)
{
    constexpr uint64_t kSpan = 0x4000;
    static uint8_t buf[2 * kSpan + 16];
    const uint64_t lo = (from - kSpan) & ~0xFFFull;
    const size_t n = sizeof buf - 16;
    for (size_t off = 0; off < n; off += 0x1000)   // page by page: an unreadable page stays zero
        if (!rd((uintptr_t)(lo + off), buf + off, 0x1000)) memset(buf + off, 0, 0x1000);
    memset(buf + n, 0, 16);
    for (size_t i = 0; i + 12 <= n; ++i) {
        if (buf[i] != 0x15 || buf[i + 2] != 0xAA || buf[i + 3] != 0xAA || buf[i + 4] != 0xAA ||
            buf[i + 5] || buf[i + 6] || buf[i + 7])
            continue;
        uint32_t h;
        memcpy(&h, buf + i + 8, 4);
        if (h == hash) return lo + i;
    }
    return 0;
}

void resolve_genre(LogFn L)
{
    g_genre_resolved = true;
    g_genre_want = 0;
    std::string name;
    for (char ch : g_genre_name) name += (ch >= 'A' && ch <= 'Z') ? char(ch - 'A' + 'a') : ch;
    if (name.empty() || name == "none" || name == "off" || name == "0") {
        L("world mix: Custom has no genre (world_genre=none)");
        return;
    }
    if (name == "any") {
        L("world mix: Custom has no genre of its own (world_genre=any): world_share decides how often");
        return;
    }
    const uint64_t from = known_genre();
    if (!from) { L("world mix: no station genre found to start from; Custom stays out of the mix"); return; }
    g_genre_want = find_genre(from, world_genre_hash(name.c_str()));
    if (g_genre_want)
        L("world mix: Custom has the genre '%s': cars and world radios that like it may play Custom",
          name.c_str());
    else
        L("world mix: the game has no genre '%s' (see the list in radio.ini); Custom stays out of the mix",
          name.c_str());
}

bool find_object(LogFn L)
{
    uint8_t* base = find_game_base();
    static bool said = false;
    if (!base) { if (!said) L("wheel: game image not found"); said = true; return false; }
    g_obj = (uintptr_t)rq((uintptr_t)base + kRadioPtrRva);
    if (!g_obj) { if (!said) L("wheel: radio object not created yet, waiting"); said = true; return false; }
    return true;
}

// A Custom station's own name/logo record in the wheel's UI table ({station hash, text label, logo, 0}).
// The PS5 mod re-labelled the fd094486 (Thrillbilly) record instead; this appends a new one so
// every existing record stays exactly as the game made it.
void ui_entry(LogFn L, uint32_t wheel, int slot)
{
    const uintptr_t tab = (uintptr_t)rq(g_obj + O_TAB);
    uint16_t cnt = 0, cap = 0;
    rd(g_obj + O_TAB_CNT, &cnt, 2);
    rd(g_obj + O_TAB_CNT + 2, &cap, 2);
    if (!tab || !cnt || cnt > 200) { L("wheel: ui table not as expected (%u), slot %d", cnt, slot); return; }

    const uint32_t hash = g_hashes.h[slot];
    const uint32_t label = g_labels[slot];
    const int icon = g_icon[slot];

    // Logo: copied by value from another record (that record is not changed).
    // station_icon = -1: the logo of the hidden station Custom is copied from (Thrillbilly Mud Club
    // Radio, not on the wheel); custom_logo.cpp gives that texture the user's own logo.
    uint32_t want = ICON_DONOR;
    if (icon == -1)
        want = kTemplateStationHash;
    else if (icon > 0 && (uint32_t)icon < wheel)
        want = station_hash((uintptr_t)rq(g_obj + O_LIST + 8ull * (icon - 1)));
    auto find_logo = [&](uint32_t h) -> uint64_t {
        for (uint16_t i = 0; i < cnt; ++i)
            if (rd32(tab + i * 0x18u) == h) return rq(tab + i * 0x18u + 8);
        return 0;
    };
    uint64_t logo = find_logo(want);
    if (!logo && want != ICON_DONOR) {
        L("wheel: no logo for station %08X (slot %d, station_icon=%d), using the default", want, slot, icon);
        logo = find_logo(ICON_DONOR);
    }

    for (uint16_t i = 0; i < cnt; ++i)
        if (rd32(tab + i * 0x18u) == hash) {
            wr(tab + i * 0x18u + 4, &label, 4);
            if (logo) wr(tab + i * 0x18u + 8, &logo, 8);
            L("wheel: Custom station %d ui record already present (%u), refreshed", slot, i);
            return;
        }

    uint8_t rec[0x18] = {};
    memcpy(rec, &hash, 4);
    memcpy(rec + 4, &label, 4);
    memcpy(rec + 8, &logo, 8);
    L("wheel: ui table %llx count %u capacity %u (slot %d)", (unsigned long long)tab, cnt, cap, slot);
    const uint16_t c1 = cnt + 1;
    if (cap > cnt && cap < 1024) {
        // Room in the game's own array: append in place.
        if (wr(tab + cnt * 0x18u, rec, sizeof rec) && wr(g_obj + O_TAB_CNT, &c1, 2))
            L("wheel: Custom station %d ui record appended (%u, label %08X)", slot, cnt, label);
        return;
    }
    if (g_tab && tab == (uintptr_t)g_tab) {
        // Already our own copy (moved for an earlier slot): append to it.
        if (c1 * 0x18u > 0x4000) { L("wheel: ui table copy full (slot %d)", slot); return; }
        memcpy(g_tab + cnt * 0x18u, rec, sizeof rec);
        bool ok = wr(g_obj + O_TAB_CNT, &c1, 2);
        if (ok && cap >= cnt && cap < 1024) ok = wr(g_obj + O_TAB_CNT + 2, &c1, 2);
        L("wheel: Custom station %d ui record appended to our table copy (%u, label %08X) %s", slot, cnt, label,
          ok ? "ok" : "FAILED");
        return;
    }
    // Full: move the table to our own (larger) copy. The game's array is left allocated.
    if (!g_tab) g_tab = static_cast<uint8_t*>(VirtualAlloc(nullptr, 0x4000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!g_tab || c1 * 0x18u > 0x4000) { L("wheel: ui table copy failed (slot %d)", slot); return; }
    if (!rd(tab, g_tab, cnt * 0x18u)) { L("wheel: ui table unreadable (slot %d)", slot); return; }
    memcpy(g_tab + cnt * 0x18u, rec, sizeof rec);
    const uint64_t nt = (uint64_t)(uintptr_t)g_tab;
    bool ok = wr(g_obj + O_TAB, &nt, 8) && wr(g_obj + O_TAB_CNT, &c1, 2);
    if (ok && cap >= cnt && cap < 1024) ok = wr(g_obj + O_TAB_CNT + 2, &c1, 2);
    L("wheel: ui table moved to %p with a Custom station %d record (label %08X) %s", g_tab, slot, label,
      ok ? "ok" : "FAILED");
}

bool build_clone(LogFn L, uintptr_t tpl, int slot)
{
    uint8_t*& clone = g_clones[slot];
    if (!clone) {
        clone = static_cast<uint8_t*>(VirtualAlloc(nullptr, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!clone) { L("wheel: VirtualAlloc failed (slot %d)", slot); return false; }
    }
    memset(clone, 0, 0x1000);
    if (!rd(tpl, clone, ST_SIZE)) { L("wheel: template unreadable (slot %d)", slot); return false; }

    // Rebase pointers that point inside the template onto the clone.
    const uintptr_t c = (uintptr_t)clone;
    int rebased = 0;
    for (uint32_t k = 0; k + 8 <= ST_SIZE; k += 8) {
        uint64_t v;
        memcpy(&v, clone + k, 8);
        if (v >= tpl && v < tpl + ST_SIZE) { v = c + (v - tpl); memcpy(clone + k, &v, 8); ++rebased; }
    }

    // PS5 game_add_custom() resets the clone to an empty, idle station. Offsets mapped to PC using the
    // template dumps (PS5 +0x14/+0x20/+0x120 unchanged on PC; PS5 +0x338.. and +0x370.. are 8 lower).
    auto put32 = [&](uint32_t o, uint32_t v) { memcpy(clone + o, &v, 4); };
    auto put64 = [&](uint32_t o, uint64_t v) { memcpy(clone + o, &v, 8); };
    put32(0x14, 0);                                   // inline list count
    memset(clone + 0x20, 0, 0x100);                   // inline list storage (+0x18 still points here)
    put32(0x120, 10); put64(0x124, 0); put32(0x12C, 0);
    put64(0x330, 0xFFFFFFFFull); put32(0x338, 0); put64(0x340, 0x7F); put64(0x348, 0x7F);
    memset(clone + 0x350, 0, 0x10);
    memcpy(&g_tpl_genre, clone + ST_GENRE, 8);        // the template's genre, before it is cleared
    memset(clone + 0x368, 0, 0x38);                   // playback state after the asset pointer
                                                      // (the genre at +0x380 too: set again below)
    put64(0x3A0, 0xBFF0000000000000ull);              // -1.0
    memset(clone + 0x3E7, 0, 0x60A - 0x3E7);
    put32(0x61C, 0xFFFFFFFFu);                        // no physical slot
    if (g_silence) {
        // Runtime track lists copied from the template (pointer + count pairs): empty them so the
        // game has no song to stream on this station.
        put64(0x3C0, 0);
        put64(0x3D8, 0);
    }

    // Asset (RadioStationSettings): copy, give it this slot's hash, drop its track lists (PS5 logic).
    const uintptr_t asset = (uintptr_t)rq(tpl + ST_ASSET);
    uint8_t as[AS_MAX] = {};
    if (!asset || !rd(asset, as, AS_MAX)) { L("wheel: template asset unreadable (slot %d)", slot); return false; }
    uint32_t alen = AS_MAX;
    for (uint32_t k = 12; k + 5 <= AS_MAX; ++k)
        if (as[k] == 0x10 && as[k + 2] == 0xa0 && as[k + 3] == 0xaa && as[k + 4] == 0xaa) { alen = k; break; }
    static bool s_dumped = false;
    if (!s_dumped) { s_dumped = true; hexdump(L, "wheel: tpl-asset", asset, alen < 0x80 ? alen : 0x80); }
    const uint32_t hash = g_hashes.h[slot];
    memcpy(as + 8, &hash, 4);
    if (alen > 0x48) { memset(as + 0x3c, 0, 4); memset(as + 0x40, 0, alen - 0x40); }
    memset(as + 0x38, 0, 4);
    memcpy(clone + AS_OFF, as, alen);
    const uint64_t ca = c + AS_OFF;
    memcpy(clone + ST_ASSET, &ca, 8);

    L("wheel: Custom station %d (hash %08X) clone %p from template %llx (%d self-pointers rebased, asset %u bytes)",
      slot, hash, clone, (unsigned long long)tpl, rebased, alen);
    g_built_slot[slot] = true;
    if (slot == 0) {
        // Only the original Custom carries a world genre; the extra stations never do.
        resolve_genre(L);
        memcpy(clone + ST_GENRE, &g_genre_want, 8);
    } else {
        put64(ST_GENRE, 0);
    }
    g_clone_addr[slot].store(c, std::memory_order_release);
    return true;
}

bool tpl_layout(uintptr_t s)
{
    return rq(s) == s && rq(s + 0x18) == s + 0x20 && rq(s + 0x190) == s + 0x198 && rq(s + 0x268) == s + 0x270;
}

// An idle game station on the wheel to copy from (the same one for every slot while it stays usable).
uintptr_t find_template(LogFn L, const uint64_t* list, uint32_t wheel)
{
    const uintptr_t cur = (uintptr_t)rq(g_obj + O_CUR);
    if (g_tpl && g_tpl != cur && !is_ours(g_tpl) && tpl_layout(g_tpl)) return g_tpl;
    uintptr_t tpl = 0;
    for (uint32_t i = 1; i < wheel && !tpl; ++i) {
        const uintptr_t s = (uintptr_t)list[i];
        if (!s || s == cur || is_ours(s)) continue;
        if (tpl_layout(s)) tpl = s;
    }
    if (!tpl) { L("wheel: no idle wheel station matched the template layout"); return 0; }
    static bool s_dumped = false;
    if (!s_dumped) { s_dumped = true; hexdump(L, "wheel: tpl", tpl, ST_SIZE); }
    g_tpl = tpl;
    return tpl;
}

} // namespace

uint32_t custom_station_hash(int slot)
{
    return slot >= 0 && slot < kMax ? g_hashes.h[slot] : 0;
}

void wheel_set_station_count(int n) { g_count.store(n < 1 ? 1 : n > kMax ? kMax : n); }
int wheel_station_count() { return g_count.load(); }

int wheel_slot_of_hash(uint32_t h)
{
    if (!h) return -1;
    const int n = g_count.load(std::memory_order_relaxed);
    for (int k = 0; k < n; ++k)
        if (g_hashes.h[k] == h) return k;
    return -1;
}

int wheel_slot_of_station(uintptr_t station)
{
    if (!station) return -1;
    const int n = g_count.load(std::memory_order_relaxed);
    for (int k = 0; k < n; ++k)
        if (g_clone_addr[k].load(std::memory_order_acquire) == station) return k;
    return -1;
}

void wheel_set_world_genre(const char* name)
{
    g_genre_name = name ? name : "";
    g_genre_want = 0;
    g_genre_resolved = false;
}

void wheel_keep_genre(LogFn L)
{
    if (g_built_slot[0]) {
        if (!g_genre_resolved) resolve_genre(L);
        uint64_t cur = 0;
        if (rd((uintptr_t)g_clones[0] + ST_GENRE, &cur, 8) && cur != g_genre_want) {
            wr((uintptr_t)g_clones[0] + ST_GENRE, &g_genre_want, 8);
            static int s_said = 0;
            if (s_said++ < 3) L("world mix: the game changed Custom's genre (%llx); set back", (unsigned long long)cur);
        }
    }
    // Extra stations never carry a genre, so a genre-based pick never lands on them.
    for (int k = 1; k < kMax; ++k) {
        if (!g_built_slot[k]) continue;
        uint64_t cur = 0;
        if (!rd((uintptr_t)g_clones[k] + ST_GENRE, &cur, 8) || cur == 0) continue;
        const uint64_t zero = 0;
        wr((uintptr_t)g_clones[k] + ST_GENRE, &zero, 8);
        static int s_said = 0;
        if (s_said++ < 3) L("world mix: the game gave Custom station %d a genre (%llx); cleared", k, (unsigned long long)cur);
    }
}

void wheel_set_icon_slot(int slot) { g_icon[0] = slot; }
void wheel_set_station_icon(int slot, int icon)
{
    if (slot >= 0 && slot < kMax) g_icon[slot] = icon;
}
void wheel_set_silence(bool on) { g_silence = on; }
void wheel_set_label(uint32_t label) { g_labels[0] = label; }
void wheel_set_station_label(int slot, uint32_t label)
{
    if (slot >= 0 && slot < kMax) g_labels[slot] = label;
}

void wheel_set_active_slot(int slot) { g_active.store(slot < 0 ? 0 : slot >= kMax ? kMax - 1 : slot); }
int wheel_active_slot() { return g_active.load(); }

void* wheel_custom_settings(int slot)
{
    const uintptr_t c = wheel_clone(slot);
    return c ? reinterpret_cast<void*>(c + AS_OFF) : nullptr;
}

uintptr_t wheel_clone(int slot)
{
    return slot >= 0 && slot < kMax ? g_clone_addr[slot].load(std::memory_order_acquire) : 0;
}

bool wheel_station_on_wheel(int slot)
{
    const uintptr_t c = wheel_clone(slot);
    if (!g_obj || !c) return false;
    const uint32_t wheel = rd32(g_obj + O_WHEEL);
    if (wheel == 0 || wheel > 64) return false;
    for (uint32_t i = 0; i < wheel; ++i)
        if ((uintptr_t)rq(g_obj + O_LIST + 8ull * i) == c) return true;
    return false;
}

bool wheel_custom_on_wheel()
{
    if (!g_obj) return false;
    const int n = g_count.load();
    const uint32_t wheel = rd32(g_obj + O_WHEEL);
    if (wheel == 0 || wheel > 64) return false;
    uint64_t list[64] = {};
    if (!rd(g_obj + O_LIST, list, 8ull * wheel)) return false;
    for (int k = 0; k < n; ++k) {
        const uintptr_t c = wheel_clone(k);
        if (!c) return false;
        bool found = false;
        for (uint32_t i = 0; i < wheel && !found; ++i) found = (uintptr_t)list[i] == c;
        if (!found) return false;
    }
    return true;
}

int wheel_current_slot()
{
    if (!g_obj) return -1;
    return wheel_slot_of_station((uintptr_t)rq(g_obj + O_CUR));
}

bool wheel_custom_is_current() { return wheel_current_slot() >= 0; }

bool wheel_inject(LogFn L)
{
    if (!find_object(L)) return false;
    if (wheel_custom_on_wheel()) return true;

    static bool s_checked = false;
    if (!s_checked) {
        s_checked = true;
        if (custom_station_hash(0) != kCustomHash || joaat("VIP_RADIO_CUSTOM") != kCustomHash)
            L("wheel: station hash check FAILED (joaat(VIP_RADIO_CUSTOM) = %08X, expected %08X)",
              joaat("VIP_RADIO_CUSTOM"), kCustomHash);
    }

    const int n = g_count.load();
    uint32_t count = rd32(g_obj + O_COUNT), wheel = rd32(g_obj + O_WHEEL);
    L("wheel: obj %llx count %u wheel %u (%d Custom stations)", (unsigned long long)g_obj, count, wheel, n);
    if (count < 100 || count > 250 || wheel < 10 || wheel > 40) {
        L("wheel: unexpected count/wheel, not touching anything");
        return false;
    }
    uint64_t list[256] = {};
    if (!rd(g_obj + O_LIST, list, 8ull * (count + 1))) { L("wheel: list unreadable"); return false; }

    // Build every clone that does not exist yet, all from the same template.
    bool need = false;
    for (int k = 0; k < n; ++k) need = need || !g_built_slot[k];
    if (need) {
        const uintptr_t tpl = find_template(L, list, wheel);
        if (!tpl) return false;
        for (int k = 0; k < n; ++k)
            if (!g_built_slot[k] && !build_clone(L, tpl, k)) return false;
    }

    bool all = true, added = false;
    for (int k = 0; k < n; ++k) {
        const uint64_t clone = (uint64_t)(uintptr_t)g_clones[k];
        int at = -1;
        for (uint32_t i = 0; i < count && at < 0; ++i)
            if (list[i] == clone) at = (int)i;
        if (at >= 0 && (uint32_t)at < wheel) continue;   // already on the wheel
        if (at >= 0) {
            // Already in the list beyond the wheel (e.g. game rebuilt the wheel).
            L("wheel: Custom station %d is in the station list at %d but off the wheel (%u); not re-adding", k, at, wheel);
            all = false;
            continue;
        }
        if (count + 2 > 250) { L("wheel: station list full, Custom station %d not added", k); all = false; break; }

        // Insert at list[wheel] and shift the off-wheel stations up by one (their order is kept).
        const uint32_t c1 = count + 1, w1 = wheel + 1;
        bool ok = wr(g_obj + O_LIST + 8ull * (wheel + 1), &list[wheel], 8ull * (count - wheel));
        ok = ok && wr(g_obj + O_COUNT, &c1, 4);
        ok = ok && wr(g_obj + O_LIST + 8ull * wheel, &clone, 8);
        ok = ok && wr(g_obj + O_WHEEL, &w1, 4);
        const uint8_t one = 1;
        ok = ok && wr(g_obj + O_CHANGE, &one, 1);
        if (!ok) { L("wheel: list write failed (Custom station %d)", k); return false; }
        memmove(&list[wheel + 1], &list[wheel], 8ull * (count - wheel));   // keep the local copy in step
        list[wheel] = clone;
        L("wheel: Custom station %d added to the wheel at slot %u (wheel now %u, total %u)", k, wheel, w1, c1);
        count = c1;
        wheel = w1;
        added = true;
        ui_entry(L, wheel, k);
    }
    if (added) hexdump(L, "wheel: obj", g_obj + 0x960, 0x40);
    return all;
}

} // namespace fm
