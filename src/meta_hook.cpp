// meta_hook.cpp  --  let the game find the Custom station by its name hash.
//
// AUDIO::_CHANGE_ENTITY_RADIO_STATION (impl 0x4C0E3F0) and, most likely, save-game restore resolve a
// station hash through the audio metadata store:
//     settings = 0x4E7E0F0(store, hash, 0x36 /* RadioStationSettings */)
// and then find the audRadioStation whose asset is that settings object. Custom's settings object
// is the plugin's own copy (not in the metadata files), so that lookup returned null and the game
// could never tune to Custom by name. This hooks 0x4E7E0F0 and answers ONLY for
// (a Custom station's hash, type 0x36), one per wheel slot; every other lookup goes to the game unchanged.

#include "meta_hook.hpp"
#include "wheel_inject.hpp"
#include "wheel_probe.hpp"

#include <windows.h>

#include <atomic>
#include <cstring>

namespace fm {
namespace {

constexpr uintptr_t kMetaLookupRva = 0x4E7E0F0;
// push rsi; push rdi; push rbx; sub rsp,20h; xor r9d,r9d; mov edi,r8d; mov rbx,rcx  (16 bytes, no RIP-relative)
constexpr uint8_t kPrologue[16] = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x45,
                                   0x31, 0xC9, 0x44, 0x89, 0xC7, 0x48, 0x89, 0xCB};
constexpr uint32_t kTypeRadioStationSettings = 0x36;

using MetaLookupFn = void*(__fastcall*)(void* store, uint32_t hash, uint32_t type);
MetaLookupFn g_orig = nullptr;
// One {hash, settings} pair per Custom station slot (slot 0 = kCustomHash). Written by the plugin
// thread, read lock-free by the game thread: the hash is stored before the settings pointer.
std::atomic<uint32_t> g_hash[kMaxCustomStations];
std::atomic<void*> g_settings[kMaxCustomStations];
bool g_installed = false;

void* __fastcall detour(void* store, uint32_t hash, uint32_t type)
{
    if (type == kTypeRadioStationSettings && hash) {
        for (int k = 0; k < kMaxCustomStations; ++k) {
            if (hash != g_hash[k].load(std::memory_order_relaxed)) continue;
            if (void* s = g_settings[k].load(std::memory_order_acquire)) return s;
            break;
        }
    }
    return g_orig(store, hash, type);
}

bool rd(uintptr_t a, void* out, size_t n)
{
    __try { memcpy(out, reinterpret_cast<const void*>(a), n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

} // namespace

bool meta_hook_install(LogFn L)
{
    if (g_installed) return true;
    uint8_t* base = find_game_base();
    if (!base) return false;
    uint8_t* target = base + kMetaLookupRva;
    uint8_t cur[16] = {};
    if (!rd((uintptr_t)target, cur, 16) || memcmp(cur, kPrologue, 16) != 0) {
        L("meta: audio metadata lookup not where expected; Custom can't be restored by name");
        return false;
    }
    uint8_t* tramp = static_cast<uint8_t*>(VirtualAlloc(nullptr, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp) return false;
    const uint8_t jmp_abs[6] = {0xFF, 0x25, 0, 0, 0, 0};
    memcpy(tramp, kPrologue, 16);
    memcpy(tramp + 16, jmp_abs, 6);
    const uint64_t back = (uint64_t)(uintptr_t)(target + 16);
    memcpy(tramp + 22, &back, 8);
    g_orig = reinterpret_cast<MetaLookupFn>(tramp);

    uint8_t patch[16];
    memcpy(patch, jmp_abs, 6);
    const uint64_t to = (uint64_t)(uintptr_t)&detour;
    memcpy(patch + 6, &to, 8);
    patch[14] = 0x90;   // nop nop (keeps the 16-byte boundary clean)
    patch[15] = 0x90;
    DWORD old = 0;
    if (!VirtualProtect(target, 16, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(target, patch, 16);
    FlushInstructionCache(GetCurrentProcess(), target, 16);
    DWORD tmp;
    VirtualProtect(target, 16, old, &tmp);
    g_installed = true;
    L("meta: hooked audio metadata lookup at game+%X (answers only for the Custom stations)", (unsigned)kMetaLookupRva);
    return true;
}

void meta_hook_set_station_settings(int slot, void* settings)
{
    if (slot < 0 || slot >= kMaxCustomStations) return;
    const uint32_t h = custom_station_hash(slot);
    if (!h) return;
    g_settings[slot].store(nullptr, std::memory_order_release);   // never pair a new hash with old settings
    g_hash[slot].store(h, std::memory_order_release);
    g_settings[slot].store(settings, std::memory_order_release);
}

void meta_hook_set_custom_settings(void* settings) { meta_hook_set_station_settings(0, settings); }

} // namespace fm
