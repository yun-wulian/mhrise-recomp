#pragma once
// The HUD layout on the game's own GUI panels (hud_layout.cpp)

struct lua_State;

namespace mod_lua {
// Push the compiled HUD script and its four arguments for the resident script loader.
int load_hud_layout(lua_State *L, double aspect);
}  // namespace mod_lua
