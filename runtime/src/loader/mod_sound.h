#pragma once
// require("action_sound_player"): the PC's ActionSoundFx.dll module for REFramework scripts, done on Android (mod_sound.cpp)
#include <filesystem>
struct lua_State;
namespace mod_lua {
void add_sound_player(lua_State *L, const std::filesystem::path &private_root);
}
