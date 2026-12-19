// The HUD layout (Settings → Display → HUD layout): parts of the game's interface moved and sized by the player, done on
// the game's own GUI. Rise builds its HUD and windows from separate GUI objects (hud, hud_Sharpness, hud_mapwindow_XX,
// StartMenu...), each a tree of panels, and a part here is one of those panels by name: the HP and stamina gauge is
// hud/pnl_Hud/pnl_Gauge, apart from the player's name, the party list and the clock in the same GUI. Found with a
// dump of the trees in a hunt and in the menus (2026-12-02). Moving a panel moves what it holds and nothing else, so
// a part can't drag its neighbours along as the renderer's guess by drawn boxes did.
//
// mhr.ini keeps a moved part as hud_part.<id> = dx,dy,width,height: the canvas units it goes by, and its size in
// percent of the game's. The panel's own position and scale are set on top of the game's (before each frame is drawn,
// only when they differ from what's there), and a value the game wrote itself since is taken as its new place. While
// the editor is open (hud_parts_editing), the parts on the screen go to hud_parts.txt every few frames: each one's box
// and the point it scales about, as the game puts them (without the player's changes), in the canvas's units.

#include "loader/hud_layout.h"

#include <cstdio>
#include <cstring>
#include <string>

#include <lua.hpp>

#include "nnsdk/ini.h"

namespace mod_lua {
namespace {

constexpr char kScript[] = R"lua(
local canvas_w, canvas_h, read_settings, write_parts = ...

-- Each part: its id (as mhr.ini and the editor know it), the GUI it's in (the GameObject's name; "x*" any name starting
-- with x, "*x" any ending with it), and the panel below the GUI's View ("" for the whole View)
local PARTS = {
    {"hp", {"hud"}, "pnl_Hud/pnl_Gauge"},
    {"name", {"hud"}, "pnl_Hud/pnl_PlayerName"},
    {"party", {"hud"}, "pnl_Hud/scrL_BuddyName"},
    {"clock", {"hud"}, "pnl_Hud/pnl_Timer"},
    {"sharpness", {"hud_Sharpness"}, "pnl_Sharpness"},
    {"minimap", {"hud_mapwindow_*"}, "pnl_MapWindow"},
    {"items", {"hud_itemactionslider"}, "pnl_ItemActionSlider"},
    {"shortcuts", {"hud_circleshortcut"}, "pnl_Customshortcut"},
    {"wirebugs", {"hud_hunterwirewindow"}, "pnl_HunterWire"},
    {"target", {"hud_QuestTarget"}, "pnl_QuestTarget_top"},
    {"buffs", {"hud_LevelBuff"}, "pnl_LevelBuffList"},
    {"ammo", {"hud_bulletslider"}, "pnl_bulletslider"},
    {"switch_skills", {"hud_WeaponTechniqueMyset"}, "pnl_hudWeaponTechnique"},
    {"weapon_gauge", {"*Gauge", "hud_Ham"}, ""},
    {"frost", {"hud_Frost_MR"}, "pnl_Frost_MR"},
    {"riding", {"hud_Marionette"}, ""},
    {"chat", {"ChatInfoListWindow"}, "pnl_ChatList"},
    {"menu", {"StartMenu"}, "pnl_Start_window"},
    {"pouch", {"ItemPouchWindow"}, "pnl_itempouch_top"},
    {"messages", {"SystemMessageWindow"}, "pnl_SystemMessageWindow"},
    {"quest_info", {"QuestInfoWindow"}, "pnl_Quest_info"},
}

local placements, editing = {}, false
local found = {}    -- {part id, gui, view, panel, key} for each part's panel in the scene now
local states = {}   -- by the panel's address: the game's position and scale, and what was written over them
local frame = 0
local bases = {}    -- each part's last box measured with the game's transforms up to date (see report)

local function call(obj, method, ...)
    local args = {...}
    local ok, v = pcall(function() return obj:call(method, table.unpack(args)) end)
    if ok then return v end
    return nil
end

local function matches(name, patterns)
    for _, p in ipairs(patterns) do
        if p == name then return true end
        if p:sub(-1) == "*" and name:sub(1, #p - 1) == p:sub(1, -2) then return true end
        if p:sub(1, 1) == "*" and #name >= #p - 1 and name:sub(-(#p - 1)) == p:sub(2) then return true end
    end
    return false
end

local function child(obj, name)
    local c, guard = obj and call(obj, "get_Child"), 0
    while c and guard < 256 do
        if call(c, "get_Name") == name then return c end
        c = call(c, "get_Next")
        guard = guard + 1
    end
    return nil
end

local function discover()
    found = {}
    local current = sdk.find_type_definition("via.SceneManager"):get_method("get_CurrentScene()")
    local scene = current:call(nil)
    local comps = scene and scene:call("findComponents(System.Type)", sdk.typeof("via.gui.GUI"))
    if not comps then return end
    for i = 0, comps:get_size() - 1 do
        local gui = comps:get_element(i)
        local go = call(gui, "get_GameObject")
        local name = go and call(go, "get_Name")
        if type(name) == "string" then
            for _, part in ipairs(PARTS) do
                if matches(name, part[2]) then
                    local view = call(gui, "get_View")
                    local panel = view
                    if part[3] ~= "" then
                        for step in part[3]:gmatch("[^/]+") do panel = child(panel, step) end
                    end
                    local key = panel and call(panel, "get_address")
                    if panel and key then
                        found[#found + 1] = {id = part[1], gui = gui, view = view, panel = panel, key = key}
                    end
                end
            end
        end
    end
end

local function differs(a, b) return math.abs(a - b) > 0.01 end

-- The part's place over the game's: the game's own position and scale kept apart from what's written over them
local function apply(e, p)
    local st = states[e.key]
    if not p and not st then return end
    local pos = call(e.panel, "get_Position")
    if not pos then return end
    if not p then  -- (back to the game's place)
        if st then
            if st.wx and not differs(pos.x, st.wx) and not differs(pos.y, st.wy) then
                pcall(function() e.panel:call("set_Position", Vector3f.new(st.bx, st.by, pos.z)) end)
            end
            local sc = st.wsx and call(e.panel, "get_Scale")
            if sc and not differs(sc.x, st.wsx) and not differs(sc.y, st.wsy) then
                pcall(function() e.panel:call("set_Scale", Vector3f.new(st.bsx, st.bsy, sc.z)) end)
            end
            states[e.key] = nil
        end
        return
    end
    if not st then
        st = {}
        states[e.key] = st
    end
    if not st.wx or differs(pos.x, st.wx) or differs(pos.y, st.wy) then st.bx, st.by = pos.x, pos.y end
    local tx, ty = st.bx + p[1], st.by + p[2]
    if differs(pos.x, tx) or differs(pos.y, ty) then
        pcall(function() e.panel:call("set_Position", Vector3f.new(tx, ty, pos.z)) end)
        st.changed = frame
    end
    st.wx, st.wy = tx, ty
    if p[3] ~= 100 or p[4] ~= 100 or st.wsx then
        local sc = call(e.panel, "get_Scale")
        if sc then
            if not st.wsx or differs(sc.x, st.wsx) or differs(sc.y, st.wsy) then st.bsx, st.bsy = sc.x, sc.y end
            local kx, ky = st.bsx * p[3] / 100, st.bsy * p[4] / 100
            if differs(sc.x, kx) or differs(sc.y, ky) then
                pcall(function() e.panel:call("set_Scale", Vector3f.new(kx, ky, sc.z)) end)
                st.changed = frame
            end
            st.wsx, st.wsy = kx, ky
        end
    end
end

-- What a panel shows: the boxes of its visible pictures and texts (each placed by its control point, via.gui.ControlPoint:
-- left/centre/right in the low two bits, top/centre/bottom above them), in the canvas. The panels themselves are left
-- out: they're only frames for what's in them, often far bigger (the HP gauge's ran to the screen's left edge), and so
-- is what's see-through.
local function type_name(obj)
    local ok, v = pcall(function() return obj:get_type_definition():get_full_name() end)
    return ok and v or nil
end

local function see_through(obj)
    local cs = call(obj, "get_ColorScale")
    if cs and cs.w ~= nil and cs.w <= 0.01 then return true end
    local c = call(obj, "get_Color")
    local ok, a = pcall(function() return c.a end)
    return ok and type(a) == "number" and a == 0
end

local function bounds(obj, depth, box)
    if depth > 8 or call(obj, "get_Visible") == false then return end
    local kind = type_name(obj)
    local gp = kind ~= "via.gui.Panel" and kind ~= "via.gui.View" and call(obj, "get_GlobalPosition")
    if gp and not see_through(obj) then
        local size = call(obj, "get_Size")
        local w, h = size and size.w or 0, size and size.h or 0
        local gs = call(obj, "get_GlobalScale")
        local sx, sy = gs and gs.x or 1, gs and gs.y or 1
        local cp = tonumber(call(obj, "get_ControlPoint")) or 0
        local x0 = gp.x - (cp % 4) * 0.5 * w * sx
        local y0 = gp.y - math.floor(cp / 4) * 0.5 * h * sy
        local x1, y1 = x0 + w * sx, y0 + h * sy
        if w > 0 and h > 0 then
            box[1], box[2] = math.min(box[1], x0), math.min(box[2], y0)
            box[3], box[4] = math.max(box[3], x1), math.max(box[4], y1)
            box.pictures = true
        end
    end
    local c, guard = call(obj, "get_Child"), 0
    while c and guard < 128 do
        bounds(c, depth + 1, box)
        c = call(c, "get_Next")
        guard = guard + 1
    end
end

-- For the editor: each part on the screen, as the game places it (the player's change taken back out)
local function report()
    local lines = {string.format("canvas %.0f %.0f", canvas_w, canvas_h)}
    local seen = {}
    for _, e in ipairs(found) do
        if call(e.gui, "get_Enabled") and call(e.view, "get_Visible") and call(e.panel, "get_Visible") ~= false then
            local box = {math.huge, math.huge, -math.huge, -math.huge}
            bounds(e.panel, 0, box)
            local g = call(e.panel, "get_GlobalPosition")
            if box.pictures and g then
                -- The placement the panel has now, read off the panel itself (not the setting, which the panel follows
                -- a few frames behind): its position and scale against the game's own
                local st = states[e.key]
                local pos, sc = call(e.panel, "get_Position"), call(e.panel, "get_Scale")
                local adx = st and st.bx and pos and pos.x - st.bx or 0
                local ady = st and st.by and pos and pos.y - st.by or 0
                local kx = st and st.bsx and st.bsx ~= 0 and sc and sc.x / st.bsx or 1
                local ky = st and st.bsy and st.bsy ~= 0 and sc and sc.y / st.bsy or 1
                if kx < 0.05 then kx = 1 end
                if ky < 0.05 then ky = 1 end
                local px, py = g.x - adx, g.y - ady  -- (the pivot where the game has it)
                local x0, y0 = px + (box[1] - g.x) / kx, py + (box[2] - g.y) / ky
                local x1, y1 = px + (box[3] - g.x) / kx, py + (box[4] - g.y) / ky
                -- The game updates its transforms after the frame's start: a position or scale written a frame or two
                -- ago isn't in the boxes yet, so measuring now would divide the old size by the new scale
                local fresh = not (st and st.changed and frame - st.changed <= 2)
                if fresh then
                    bases[e.key] = {x0, y0, x1, y1, px, py}
                elseif bases[e.key] then
                    local b = bases[e.key]
                    x0, y0, x1, y1, px, py = b[1], b[2], b[3], b[4], b[5], b[6]
                end
                local s = seen[e.id]
                if s then  -- (a part in more than one GUI: one frame round all of them)
                    s[1], s[2], s[3], s[4] = math.min(s[1], x0), math.min(s[2], y0), math.max(s[3], x1), math.max(s[4], y1)
                else
                    seen[e.id] = {x0, y0, x1, y1, px, py}
                    seen[#seen + 1] = e.id
                end
            end
        end
    end
    for _, id in ipairs(seen) do
        local s = seen[id]
        lines[#lines + 1] = string.format("part %s %.1f %.1f %.1f %.1f %.1f %.1f", id, s[1], s[2], s[3], s[4], s[5], s[6])
    end
    write_parts(table.concat(lines, "\n") .. "\n")
end

-- Undo our overrides before the next VM takes its first measurement.
re.on_script_reset(function()
    for _, e in ipairs(found) do
        if states[e.key] then pcall(apply, e, nil) end
    end
end)

re.on_pre_application_entry("BeginRendering", function()
    frame = frame + 1
    if frame % 30 == 1 then
        local settings = read_settings()
        if settings then
            placements, editing = settings.parts, settings.editing
            if next(placements) == nil and next(states) == nil and not editing then found = {} end
        end
    end
    if next(placements) == nil and next(states) == nil and not editing then return end
    if frame % 60 == 1 then discover() end
    -- Report first: the boxes it reads are the game's from the last frame, and apply below changes what they'll be
    if editing and frame % 10 == 0 then report() end
    for _, e in ipairs(found) do pcall(apply, e, placements[e.id]) end
end)
)lua";

// read_settings(): nil when mhr.ini hasn't changed, else {parts = {id = {dx, dy, width, height}}, editing = bool}
int read_settings(lua_State *L) {
    const long long stamp = nnsdk::ini::stamp();
    if (stamp == lua_tointeger(L, lua_upvalueindex(1))) return 0;
    lua_pushinteger(L, stamp);
    lua_replace(L, lua_upvalueindex(1));
    const nnsdk::ini::Values values = nnsdk::ini::read();
    const bool on = nnsdk::ini::on(values, "hud_layout", false);
    lua_newtable(L);
    lua_newtable(L);
    for (const auto &[name, value] : values) {
        if (!on || name.rfind("hud_part.", 0) != 0) continue;
        float v[4] = {0, 0, 100, 100};
        if (sscanf(value.c_str(), "%f,%f,%f,%f", &v[0], &v[1], &v[2], &v[3]) < 2) continue;
        if (v[2] < 10 || v[2] > 400) v[2] = 100;
        if (v[3] < 10 || v[3] > 400) v[3] = 100;
        lua_createtable(L, 4, 0);
        for (int i = 0; i < 4; i++) {
            lua_pushnumber(L, v[i]);
            lua_rawseti(L, -2, i + 1);
        }
        lua_setfield(L, -2, name.c_str() + strlen("hud_part."));
    }
    lua_setfield(L, -2, "parts");
    lua_pushboolean(L, nnsdk::ini::on(values, "hud_parts_editing", false));
    lua_setfield(L, -2, "editing");
    return 1;
}

// write_parts(text): <data>/hud_parts.txt for the editor, replaced whole
int write_parts(lua_State *L) {
    size_t size = 0;
    const char *text = luaL_checklstring(L, 1, &size);
    const std::string path = nnsdk::ini::data_dir() + "/hud_parts.txt";
    const std::string tmp = path + ".tmp";
    FILE *f = fopen(tmp.c_str(), "w");
    if (!f) return luaL_error(L, "Cannot create hud_parts.txt");
    const bool complete = fwrite(text, 1, size, f) == size;
    if (fclose(f) != 0 || !complete || rename(tmp.c_str(), path.c_str()) != 0)
        return luaL_error(L, "Cannot update hud_parts.txt");
    return 0;
}

}  // namespace

int load_hud_layout(lua_State *L, double shape) {
    // The interface's canvas: 1920x1080, wider (or taller) when the game's window was built at another shape
    const double width = shape > 16.0 / 9.0 ? 1080.0 * shape : 1920.0;
    const double height = shape > 0 && shape < 16.0 / 9.0 ? 1920.0 / shape : 1080.0;
    int status = luaL_loadbufferx(L, kScript, sizeof kScript - 1, "@runtime/hud_layout.lua", "t");
    if (status != LUA_OK) return status;
    lua_pushnumber(L, width);
    lua_pushnumber(L, height);
    lua_pushinteger(L, -1);
    lua_pushcclosure(L, read_settings, 1);
    lua_pushcfunction(L, write_parts);
    return LUA_OK;
}

}  // namespace mod_lua
