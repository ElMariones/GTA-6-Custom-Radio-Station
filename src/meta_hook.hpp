#pragma once

#include "radio_engine.hpp"

namespace fm {

// Hooks the audio metadata lookup so the station hash of each Custom station resolves to its settings object.
bool meta_hook_install(LogFn log);
// Settings object for a slot's hash (custom_station_hash(slot)); null = let the game answer.
void meta_hook_set_station_settings(int slot, void* settings);
// Same as meta_hook_set_station_settings(0, settings).
void meta_hook_set_custom_settings(void* settings);

} // namespace fm
