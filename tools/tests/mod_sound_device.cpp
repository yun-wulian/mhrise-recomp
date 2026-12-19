// Standalone Android test in a scratch data folder. Play silence through the actual audio stream.
#include "loader/mod_sound.h"
#include <lua.hpp>
#include <filesystem>
#include <cstdio>
#include <cstdlib>

int main() {
    namespace fs = std::filesystem;
    const auto data = fs::current_path();
    setenv("NIER_DATA", data.c_str(), 1);
    fs::create_directories("reframework/data");
    fs::create_directories("mods/voice/reframework/data");
    auto run = [&](const char* script) {
        auto *L = luaL_newstate();
        luaL_openlibs(L);
        mod_lua::add_sound_player(L, data / "reframework");
        if (luaL_dostring(L, script) != LUA_OK) {
            fprintf(stderr, "%s\n", lua_tostring(L, -1));
            exit(1);
        }
        lua_close(L);
    };
    run(R"lua(
        local a = require("action_sound_player")
        assert(a.android and not a.is_playing())
        assert(not a.play("../missing.wav"))
        assert(not a.remove_path("."))
        local function pack(name)
            local data = "123456789"
            local fields = string.pack("<I2I2I2I2I2I4I4I4I2I2",20,0,0,0,0,0xcbf43926,9,9,#name,0)
            local entry = "PK\3\4" .. fields .. name .. data
            local directory = "PK\1\2" .. string.pack("<I2",20) .. fields .. string.rep("\0",14) .. name
            local f = assert(io.open("reframework/data/test.zip", "wb"))
            f:write(entry,directory,string.pack("<c4I2I2I2I2I4I4I2","PK\5\6",0,0,1,1,#directory,#entry,0))
            f:close()
        end
        pack("pack/rules.json")
        assert(a.extract_zip("test.zip", "voices"))
        local rules = assert(io.open("reframework/data/voices/rules.json", "rb"))
        assert(rules:read("*a")=="123456789")
        rules:close()
        pack("../invalid")
        assert(not a.extract_zip("test.zip", "voices"))
        local f = assert(io.open("mods/voice/reframework/data/quiet.wav", "wb"))
        local pcm = string.rep("\0", 96000)
        f:write(string.pack("<c4I4c4c4I4I2I2I4I4I2I2c4I4","RIFF",36+#pcm,"WAVE","fmt ",16,1,1,
                            48000,96000,2,16,"data",#pcm),pcm)
        f:close()
        a.set_volume(0.25)
        assert(a.play("data/quiet.wav", 0.0, false), a.get_status().error)
        local status = a.get_status()
        assert(status.playing and status.file=="quiet.wav" and status.volume==0.25)
        assert(a.play("quiet.wav", 0.0, true))
        a.stop()
        assert(not a.is_playing())
        assert(not a.remove_path("quiet.wav"))
        assert(a.play("quiet.wav", 0.0, false))
    )lua");
    fs::rename("mods/voice", "mods/#voice");
    run(R"lua(
        local a = require("action_sound_player")
        assert(not a.is_playing())
        assert(not a.play("quiet.wav") and a.get_status().error:find("not found"))
    )lua");
    puts("Sound lookup, silent playback, overlap, stop, volume and reload passed");
    fflush(stdout);
    std::_Exit(0);
}
