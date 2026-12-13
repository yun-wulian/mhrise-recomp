-- The authored canvas is 1920x1080. Let RE apply its own resolution
-- adjustment to each subtree; animated positions and input stay in GUI space.
local aspect = ...
local stretch, contain, cover = 1, 2, 3
local center, leftTop, leftBottom, rightBottom = 4, 0, 2, 8
local canvasWidth, canvasHeight = 1920, 1080
local canvasAspect = canvasWidth / canvasHeight
local scaleX = math.max(1, aspect / canvasAspect)
local scaleY = math.max(1, canvasAspect / aspect)
local transform = sdk.find_type_definition("via.gui.TransformObject")
local setAdjust = transform:get_method("set_ResolutionAdjust(System.Boolean)")
local setScale = transform:get_method("set_ResAdjustScale(via.gui.ResolutionAdjustScale)")
local setAnchor = transform:get_method("set_ResAdjustAnchor(via.gui.ResolutionAdjustAnchor)")

local function adjust(node, scale, anchor)
    setScale:call(node, scale)
    setAnchor:call(node, anchor)
    setAdjust:call(node, true)
end

local function loading(root)
    local rules = {
        pnl_ScrollAnim = {cover, center}, pnl_ScrollAnim_MR = {cover, center},
        pnl_Curtain = {stretch, center}, pnl_Sentence = {contain, leftBottom},
        pnl_LoadingText = {contain, rightBottom}, pnl_LoadingMark = {contain, rightBottom},
        pnl_LoadingMark_MR = {contain, rightBottom}
    }
    local node = root:call("get_Child")
    while node do
        local rule = rules[node:call("get_Name")]
        if rule then adjust(node, rule[1], rule[2]) end
        node = node:call("get_Next")
    end
end

local function yesNo(buttonPanel)
    -- The full-screen rect_back is a sibling of the interactive dialog.
    adjust(buttonPanel:call("get_Parent"), stretch, center)
    adjust(buttonPanel, contain, center)
end

local function lobbyMap(artwork)
    -- The warp cursor is part of the artwork. The destination list is separate.
    adjust(artwork, stretch, center)
end

local backgroundWidth = canvasWidth * scaleX
local backgroundSize = ValueType.new(sdk.find_type_definition("via.Size"))
backgroundSize:set_field("w", backgroundWidth)
backgroundSize:set_field("h", canvasHeight * scaleY)

-- Both map paper and the results screen's save backdrop start at the top left
-- of a canvas that the view centers horizontally.
local function fillBackdrop(rect, resetX)
    rect:call("set_Size", backgroundSize)
    if scaleX > 1 or resetX then
        local pos = rect:call("get_Position")
        rect:call("set_Position", Vector3f.new((canvasWidth - backgroundWidth) / 2, pos.y, pos.z))
    end
end

local function questMap(title)
    local node = title:call("get_Parent"):call("get_Child")
    while node do
        local name = node:call("get_Name")
        if name == "tex_Bg0" or name == "tex_Bg" then
            fillBackdrop(node)
        elseif name == "pnl_Map" then
            -- Fill the edge mask while keeping the terrain and its markers on the same canvas.
            local mask = node:call("get_Child")
            while mask and mask:call("get_Name") ~= "pnl_mask" do
                mask = mask:call("get_Next")
            end
            if mask then adjust(mask, stretch, center) end
        end
        node = node:call("get_Next")
    end
end

-- The weapon and sharpness Views already use LeftTop / FitSmallRatioAxis.
-- Keep the clock, name, gauges and buddies together in that same space.
local function playerHud(panel)
    adjust(panel, contain, leftTop)
end

-- Dispatch and return share pnl_otomoSpyUnit. Recon puts the backdrop directly
-- under its own panel. Leave the scroll, route markers and selection areas alone.
local function spyBackground(panel)
    local node = panel:call("get_Child")
    while node do
        local name = node:call("get_Name")
        if name == "tex_QuestOrder_Back" or name == "rect_shadow" then
            -- The return page starts this rect at -300 instead of the canvas origin.
            fillBackdrop(node, name == "rect_shadow")
        elseif name == "pnl_Curtain" or name == "pnl_shadow" or name == "pnl_Shadow" then
            adjust(node, stretch, center)
        elseif name == "pnl_Bg" or name == "pnl_otomoSpyUnit" or name == "pnl_OtomoSpyUnit_Recon" then
            spyBackground(node)
        end
        node = node:call("get_Next")
    end
end

local function spyMenu(node)
    while not node:get_type_definition():is_a("via.gui.View") do
        local parent = node:call("get_Parent")
        if not parent then break end
        node = parent
    end
    spyBackground(node)
end

local function controller(className, field, layout)
    local typeDef = sdk.find_type_definition(className)
    local panelField = typeDef:get_field(field)
    local function apply(instance)
        local panel = panelField:get_data(instance)
        if panel then layout(panel) end
    end
    -- Opening also handles reused controllers whose layout was recreated.
    sdk.hook(typeDef:get_method("doOpen()"), function(args)
        apply(sdk.to_managed_object(args[2]))
    end, function(ret) return ret end)
    sdk.hook(typeDef:get_method("start()"), function(args)
        thread.get_hook_storage().instance = sdk.to_managed_object(args[2])
    end, function(ret)
        apply(thread.get_hook_storage().instance)
        return ret
    end)
    return apply
end

local detailMap = sdk.find_type_definition("snow.gui.GuiQuestMapDetailWindow")
local mapCorner = detailMap:get_field("MapLeftTopPos")
local rampageCampCorner = detailMap:get_field("MapHyakuryuCampLeftTopPos")

-- The map updater scales the corner around the canvas center. Icons and
-- fast-travel cursors use the corner in the original 1920x1080 coordinates.
local function hookMapCorner(method, fields)
    sdk.hook(detailMap:get_method(method), function(args)
        local storage = thread.get_hook_storage()
        local instance = sdk.to_managed_object(args[2])
        storage.instance = instance
        for i, field in ipairs(fields) do
            storage[i] = field:get_data(instance)
        end
    end, function(ret)
        local storage = thread.get_hook_storage()
        for i, field in ipairs(fields) do
            local previous = storage[i]
            local corner = field:get_data(storage.instance)
            if corner.x ~= previous.x or corner.y ~= previous.y then
                field:set_data(storage.instance, Vector3f.new(
                    canvasWidth / 2 + (corner.x - canvasWidth / 2) * scaleX,
                    canvasHeight / 2 + (corner.y - canvasHeight / 2) * scaleY,
                    corner.z))
            end
        end
        return ret
    end)
end

local applyLoading = controller("snow.gui.GuiLoading", "guiScreenLoad_pnl", loading)
local applyYesNo = controller("snow.gui.GuiCommonYNInfoWindow", "_YNInfoWindowPanel", yesNo)
local applyLobbyMap = controller("snow.gui.GuiLobbyHudMapWindow", "_MapAnimPanel", lobbyMap)
local applyQuestMap = controller("snow.gui.GuiQuestMapDetailWindow", "MapNamePanel", questMap)
local applyResultBackdrop = controller("snow.gui.GuiResultPayOff", "Rect_Back", fillBackdrop)
local applyHud = controller("snow.gui.GuiHud", "_hudPanel", playerHud)
local applySpy = {}
for className, field in pairs({
    ["snow.gui.fsm.otomospy.GuiOtomoSpyUnitMainControll"] = "_PnlOtomoSpyUnit",
    ["snow.gui.fsm.otomospy.GuiOtomoSpyUnitReturn"] = "_PnlOtomoSpyUnitReturn",
    ["snow.gui.GuiOtomoRecon"] = "_View"
}) do
    applySpy[className] = controller(className, field, spyMenu)
end
hookMapCorner("updateMapPos()", {mapCorner})
hookMapCorner("updateMapPosForHyakuryu()", {mapCorner, rampageCampCorner})

-- The film and paper overlays are separate GUI assets, instantiated asynchronously.
-- Fit their View so the animated grain, masks and fade share one transform.
local eventGui = sdk.find_type_definition("snow.eventcut.EventGuiManager")
local currentScene = sdk.find_type_definition("via.SceneManager"):get_method("get_CurrentScene()")
local guiType = sdk.typeof("via.gui.GUI")
local noise = "gui/10_event/common/noise_filter"
local paper = "gui/10_event/common/noise_filter_mr"
local pendingFilters = {}

local function fitEventFilters(owner)
    if pendingFilters[noise] ~= owner and pendingFilters[paper] ~= owner then return end
    local scene = currentScene:call(nil)
    if not scene then return end
    local guis = scene:call("findComponents(System.Type)", guiType)
    if not guis then return end
    for i = 0, guis:get_size() - 1 do
        local gui = guis:get_element(i)
        local asset = gui:call("get_AssetPath")
        local path = asset and asset:lower():gsub("\\", "/"):match("(gui/10_event/common/[^/]+)$")
        if path then path = path:gsub("%.gui%.%d+$", ""):gsub("%.gui$", "") end
        if path and pendingFilters[path] == owner and gui:call("get_Ready") then
            local view = gui:call("get_View")
            if view then
                adjust(view, cover, center)
                pendingFilters[path] = nil
                if not next(pendingFilters) then break end
            end
        end
    end
end

local function watchFilter(method, path)
    sdk.hook(eventGui:get_method(method), function(args)
        local owner = sdk.to_managed_object(args[2]):get_address()
        pendingFilters[path] = owner
        thread.get_hook_storage().owner = owner
    end, function(ret)
        fitEventFilters(thread.get_hook_storage().owner)
        return ret
    end)
end
watchFilter("requestNoiseFilter()", noise)
watchFilter("requestPaperFilter()", paper)
sdk.hook(eventGui:get_method("update()"), function(args)
    if next(pendingFilters) then
        thread.get_hook_storage().owner = sdk.to_managed_object(args[2]):get_address()
    end
end, function(ret)
    if next(pendingFilters) then
        local owner = thread.get_hook_storage().owner
        if owner then fitEventFilters(owner) end
    end
    return ret
end)

-- The GUI scene can already exist when the script runtime starts or reloads.
local manager = sdk.get_managed_singleton("snow.gui.GuiManager")
if manager then
    local dialog = manager:call("get_refGuiCommonYNInfoWindow")
    local lobby = manager:call("get_refguiLobbyHudMapWindow")
    local detail = manager:call("get_refGuiQuestMapDetailWindow")
    local payoff = manager:call("get_refGuiResultPayOff")
    local hud = manager:call("get_refGuiHud")
    if dialog then applyYesNo(dialog) end
    if lobby then applyLobbyMap(lobby) end
    if detail then applyQuestMap(detail) end
    if payoff then applyResultBackdrop(payoff) end
    if hud then applyHud(hud) end
end
local scene = currentScene:call(nil)
if scene then
    local events = scene:call("findComponents(System.Type)", sdk.typeof("snow.eventcut.EventGuiManager"))
    if events then
        for i = 0, events:get_size() - 1 do
            local event = events:get_element(i)
            local owner = event:get_address()
            if event:call("get_LoadFlow") then pendingFilters[noise] = owner end
            if event:call("get_LoadFlowPaper") then pendingFilters[paper] = owner end
            fitEventFilters(owner)
        end
    end
    local function applyExisting(className, apply)
        local instances = scene:call("findComponents(System.Type)", sdk.typeof(className))
        if instances then
            for i = 0, instances:get_size() - 1 do apply(instances:get_element(i)) end
        end
    end
    applyExisting("snow.gui.GuiLoading", applyLoading)
    for className, apply in pairs(applySpy) do applyExisting(className, apply) end
end
