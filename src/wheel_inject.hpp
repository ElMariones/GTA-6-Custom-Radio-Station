#pragma once

#include "radio_engine.hpp"

#include <cstdint>

namespace fm {

inline constexpr uint32_t kCustomHash = 0xF60CF1EAu;   // joaat("VIP_RADIO_CUSTOM"), same as PS5

// Several Custom stations can sit on the wheel: slot 0 is the original Custom (kCustomHash), slots
// 1..kMaxCustomStations-1 are extra stations with their own hash and name.
inline constexpr int kMaxCustomStations = 8;

// Station hash of a slot: 0 -> kCustomHash, k >= 1 -> joaat("VIP_RADIO_CUSTOM_<k+1>"), 0 if out of range.
uint32_t custom_station_hash(int slot);
// How many Custom stations go on the wheel (1..kMaxCustomStations). Set before the first wheel_inject.
void wheel_set_station_count(int n);
int wheel_station_count();
// Slot (0..n-1) of one of our station hashes, or -1. Safe from any thread.
int wheel_slot_of_hash(uint32_t h);
// Slot of one of our station objects (clone pointer), or -1. Safe from any thread (game-thread hooks).
int wheel_slot_of_station(uintptr_t station);

// Adds every Custom station to the radio wheel (no-op for those already there). Logs every step.
bool wheel_inject(LogFn log);
// True only when ALL wheel_station_count() Custom stations are on the wheel.
bool wheel_custom_on_wheel();
// True when this one slot's station is on the wheel.
bool wheel_station_on_wheel(int slot);
// Slot 0: 0 = default donor logo, N = use the logo of wheel station N (1-based), -1 = the hidden
// Thrillbilly logo (replaced by custom_logo.cpp). Applies on next inject.
void wheel_set_icon_slot(int slot);
// Same for any slot (-1 = same logo as Custom, 0 = legacy donor icon, N = logo of wheel station N).
void wheel_set_station_icon(int slot, int icon);
// Empty the clones' copied track lists so the game plays nothing on them (default on; all slots).
void wheel_set_silence(bool on);
// World mix: the game genre Custom (slot 0 only) carries ("hip_hop", "country", ...; "none" = no genre,
// so only the player ever tunes to it). Set before wheel_inject. Extra stations never have a genre.
void wheel_set_world_genre(const char* name);
// Puts Custom's genre back if the game changed it, and keeps the extra stations at no genre (cheap; the
// plugin calls it every 2 seconds).
void wheel_keep_genre(LogFn log);
// Text label for Custom's name on the wheel (slot 0).
void wheel_set_label(uint32_t label);
// Text label for any slot's name on the wheel.
void wheel_set_station_label(int slot, uint32_t label);
// Which Custom station the plugin's music engine is playing right now (default 0). Atomic.
void wheel_set_active_slot(int slot);
int wheel_active_slot();
// True if ANY of our stations is the game's current station.
bool wheel_custom_is_current();
// Slot of the game's current station if it is one of ours, else -1.
int wheel_current_slot();
uintptr_t wheel_clone(int slot = 0);
// A slot's RadioStationSettings copy (what the game resolves its hash to), or null.
void* wheel_custom_settings(int slot = 0);

} // namespace fm
