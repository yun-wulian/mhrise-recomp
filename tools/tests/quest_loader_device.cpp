// Run on Android with NIER_DATA set to an empty scratch directory.
// Use the actual Lua loader and JSON bindings, replacing the game's managed objects with a small dictionary.
#include "loader/lua_data.h"
#include "loader/quest_loader.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <lua.hpp>

namespace fs = std::filesystem;
void *nnsdk_symbol(const char *) { return nullptr; }

static void run(lua_State *L, const char *script) {
    if (luaL_dostring(L, script) != LUA_OK) {
        fprintf(stderr, "%s\n", lua_tostring(L, -1));
        std::exit(1);
    }
}

int main() {
    const char *root = std::getenv("NIER_DATA");
    if (!root || !*root) return 2;
    const fs::path data = root;
    for (const auto &entry : fs::directory_iterator(data))
        if (entry.is_directory()) return 2;
    auto write = [&](const char *relative, const char *text) {
        auto file = data / relative;
        fs::create_directories(file.parent_path());
        std::ofstream out(file);
        out << text;
        assert(out.good());
    };
    write("quests/Pack/replacement.json", R"({"QuestID":1,"QuestText":{"DebugName":"local"}})");
    write("quests/Pack/add.JSON", "\xEF\xBB\xBF" R"({"QuestID":2,"QuestData":{"QuestType":1,"Map":3,"QuestLevel":4,"EnemyLevel":0,"Monsters":[{"Id":35}]},"QuestText":{"QuestInfo":[{"Language":"ENG","Name":"Added"}]}})");
    write("quests/Pack/off.json.OFF", R"({"QuestID":3,"QuestData":{}})");
    write("quests/Pack/spawn/stage/boss.json", R"({"Map":3,"Setters":[{"SetName":"Boss","Spawns":[{"Area":7,"Chance":100}]}]})");
    write("quests/#Disabled/no.json", R"({"QuestID":4,"QuestData":{}})");
    write("quests/#Disabled/spawn/stage/no.json", R"({"Map":2,"Setters":[]})");
    write("mods/Mod/reframework/data/quests/yes.json", R"({"QuestID":5,"QuestData":{}})");
    write("mods/#Off/reframework/quests/no.json", R"({"QuestID":6,"QuestData":{}})");
    write("reframework/quests/invalid.json", R"({"QuestID":1.5})");
    write("reframework/data/quest_icon_mappings.json", R"([{"EnemyType":356,"Frame":357,"ReferenceFrame":33}])");
    const auto framework = data / "reframework";
    assert(mod_lua::has_quest_packs(framework));
    lua_State *L = luaL_newstate();
    luaL_openlibs(L);
    mod_lua::open_data(L, framework, mod_lua::framework_roots(framework));
    run(L, R"lua(
        local serial, storage = 0, {}
        function make(name, simple)
            if name == "snow.quest.QuestData" and not simple then return nil end
            serial = serial + 1
            return {addr=serial, get_address=function(self) return self.addr end,
                set_field=function(self,k,v) self[k]=v end,
                call=function(self,k,v)
                    if k=="getQuestNo" then return self.set_RawNormal._QuestNo end
                    self[k]=v
                end}
        end
        original = make("original")
        entries = {[1]=original}
        local dict = {call=function(self, op, id, value)
            if op=="ContainsKey" then return entries[id] ~= nil end
            if op=="get_Item" then return entries[id] end
            if op=="set_Item" or op=="Remove" then entries[id]=value; return end
            error(op)
        end}
        manager = {get_field=function(self,k) assert(k=="_QuestDataDictionary"); return dict end,
            call=function(self,k)
                if k=="isActiveQuest" then return hunting end
                if k=="getQuestNo" then return 2 end
                error(k)
            end}
        local function identity(v) return v end
        hooks = {}
        sdk = {get_managed_singleton=function(k) if k=="snow.QuestManager" then return manager end end,
            find_type_definition=function()
                return {get_method=function(_,k) return k end, get_methods=function()
                    return {{get_name=function() return "getEnemyIconFrameForQuestOrder" end,
                        get_return_type=function() return {get_full_name=function() return "System.Single" end} end}}
                end}
            end,
            create_managed_array=function() return {} end, create_instance=make,
            hook=function(k,pre,post) hooks[type(k)=="table" and k:get_name() or k]={pre=pre,post=post} end,
            to_ptr=identity, float_to_ptr=identity, PreHookResult={SKIP_ORIGINAL=1},
            to_managed_object=identity, to_int64=identity, create_managed_string=identity}
        thread = {get_hook_storage=function() return storage end}
        log = {info=print, error=print}
        re = {on_draw_ui=function(f) draw=f end, on_script_reset=function(f) reset=f end}
        imgui = {tree_node=function(k) return k=="Quest Loader" or k=="Custom Quests" end,
            tree_pop=function() end, button=function() return reload end, text=function(t) status=t end,
            checkbox=function(label,on) if label:match("##q" .. tostring(toggle) .. "$") then return true,not on end end}
    )lua");
    std::string message;
    bool ok = mod_lua::load_quests(L, framework, message);
    printf("%s\n", message.c_str());
    assert(ok && message == "Quest Loader: 4 quests (3 on), 1 spawn files, 1 icon mappings; 1 not loaded");
    run(L, R"lua(
        assert(entries[1] ~= original and entries[1].set_RawNormal._DbgName=="local")
        assert(entries[2].set_RawNormal._BossEmType[0]==35)
        assert(not entries[3] and not entries[4] and entries[5] and not entries[6])
        local boss = hooks["getBossEnemyIconFrame(snow.enemy.EnemyDef.EmTypes, System.Boolean)"]
        assert(boss.pre({nil,356})==1 and boss.post(0)==357)
        local args = {nil,357}
        hooks.getEnemyIconFrameForQuestOrder.pre(args)
        assert(args[2]==33 and hooks.getEnemyIconFrameForQuestOrder.post(0)==357)
        hooks.getQuestTextCore.pre({nil,entries[2],0})
        assert(hooks.getQuestTextCore.post("fallback")=="Added")
        hooks.findBossInitSetInfo.pre({nil,nil,nil,3,"Boss"})
        assert(hooks.findBossInitSetInfo.post(0).Info[0].Block==7)
        before=entries[2]
        hunting=true; reload=true; draw()
        assert(status:match("active quest") and entries[2]==before)
    )lua");
    assert(mod_lua::defer_quest_reset(L) && lua_gettop(L) == 0);
    run(L, "hunting=false; draw(); assert(entries[2]~=before); reload=false; toggle=3; draw(); assert(entries[3])");
    assert(fs::exists(data / "quests/Pack/off.json"));
    assert(!mod_lua::defer_quest_reset(L) && lua_gettop(L) == 0);
    run(L, "reset(); assert(entries[1]==original and not entries[2] and not entries[3] and not entries[5])");
    fs::rename(data / "quests/Pack", data / "quests/#Pack");
    assert(!mod_lua::has_quest_packs(framework));
    lua_close(L);
    puts("Quest discovery, text, spawn, toggles, active hunt guard and dictionary restore passed");
}
