#pragma once
// Quest Loader's quests (RiseQuestLoader, by Fexty): reframework/quests/*.json and their custom spawns, read by the port
// itself since the plugin is Windows code.

#include <filesystem>
#include <string>

struct lua_State;

namespace mod_lua {
bool has_quest_packs(const std::filesystem::path &framework);
// Adds quests and installs the hooks needed to display them. Returns false with a message on failure.
bool load_quests(lua_State *L, const std::filesystem::path &framework, std::string &error);
// A full Lua reload would remove the loaded quests and spawn hooks until the next VM starts.
bool defer_quest_reset(lua_State *L);
}  // namespace mod_lua
