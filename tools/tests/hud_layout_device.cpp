// Run in a scratch directory with the port's Lua 5.4 and hud_layout.cpp.
#include "loader/hud_layout.h"
#include <lua.hpp>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <unistd.h>

static void check(bool ok, const char* what) {
    if (!ok) {
        fprintf(stderr, "HUD test failed: %s\n", what);
        exit(1);
    }
}

int main() {
    char tmp[] = "./hud-XXXXXX";
    check(mkdtemp(tmp) && chdir(tmp) == 0, "scratch folder");
    setenv("NIER_DATA", ".", 1);
    lua_State* L = luaL_newstate();
    luaL_openlibs(L);
    auto run = [&](const char* code) {
        if (luaL_dostring(L, code) != LUA_OK) check(false, lua_tostring(L, -1));
    };
    run(R"lua(
        re = {
            on_pre_application_entry = function(name, fn) assert(name == "BeginRendering"); tick = fn end,
            on_script_reset = function(fn) reset = fn end
        }
        Vector3f = {new = function(x,y,z) return {x=x,y=y,z=z} end}
        local function call(self, name, arg)
            if name:sub(1,4) == "set_" then self[name:sub(5)] = arg end
            return self[name:sub(5)]
        end
        panel = {call=call, address=42, Name="pnl_Gauge", Position=Vector3f.new(10,20,1),
                 Scale=Vector3f.new(1,2,1), Size={w=80,h=20}, Visible=true}
        function panel:get_type_definition() return {get_full_name=function() return "via.gui.Image" end} end
        local gui = {call=call, Enabled=true, GameObject={call=call,Name="hud"},
                     View={call=call,Visible=true,Child={call=call,Name="pnl_Hud",Child=panel}}}
        local scene = {call=function(_,name)
            assert(name=="findComponents(System.Type)")
            return {get_size=function() return 1 end, get_element=function(_,i) assert(i==0); return gui end}
        end}
        sdk = {typeof=function(s) return s end, find_type_definition=function()
            return {get_method=function() return {call=function() return scene end} end}
        end}
        function advance(n)
            for i=1,n do
                panel.GlobalPosition, panel.GlobalScale = panel.Position, panel.Scale
                tick()
            end
        end
    )lua");
    auto load = [&]() {
        if (mod_lua::load_hud_layout(L, 1.6) != LUA_OK || lua_pcall(L, 4, 0, 0) != LUA_OK)
            check(false, lua_tostring(L, -1));
    };
    std::ofstream("mhr.ini") << "hud_layout=1\nhud_parts_editing=1\nhud_part.hp=5,-7,150,50\n";
    load();
    run("advance(65); assert(panel.Position.x==15 and panel.Position.y==13 and panel.Scale.x==1.5 and panel.Scale.y==1)");
    std::ifstream parts("hud_parts.txt");
    std::string canvas, hp;
    std::getline(parts, canvas);
    std::getline(parts, hp);
    check(canvas == "canvas 1920 1200", "adaptive canvas");
    // At the game's original Y scale of 2 the 20-unit image extends from 20 to 60.
    check(hp == "part hp 10.0 20.0 90.0 60.0 10.0 20.0", "original panel bounds");
    run("reset(); assert(panel.Position.x==10 and panel.Scale.y==2)");
    load();
    run("advance(2); assert(panel.Position.x==15 and panel.Scale.x==1.5)");
    check(unlink("mhr.ini") == 0, "clear settings");
    run("advance(30); assert(panel.Position.x==10 and panel.Position.y==20 and panel.Scale.x==1 and panel.Scale.y==2)");
    lua_close(L);
    puts("HUD layout, bounds, script reload and reset passed");
}
