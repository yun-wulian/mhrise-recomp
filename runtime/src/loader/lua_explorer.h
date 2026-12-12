#pragma once
struct lua_State;
namespace rise {
struct Tdb;
}
namespace mod_lua {
// Log each unknown API name once. The lookup returns nil, so calling it raises a Lua error.
void watch_missing_calls(lua_State *);
// Debug → Object Explorer (object_explorer in mhr.ini): REFramework's explorer, in the MOD UI
void load_object_explorer(lua_State *, rise::Tdb &);
} // namespace mod_lua
