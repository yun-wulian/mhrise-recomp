-- The authored canvas is 1920x1080. Let RE apply its own resolution
-- adjustment to each subtree; animated positions and input stay in GUI space.
local aspect = ...
local stretch, contain, cover = 1, 2, 3
local center, leftBottom, rightBottom = 4, 2, 8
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
local scaleX = math.max(1, aspect / (16 / 9))
local scaleY = math.max(1, (16 / 9) / aspect)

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
                    960 + (corner.x - 960) * scaleX,
                    540 + (corner.y - 540) * scaleY,
                    corner.z))
            end
        end
        return ret
    end)
end

local applyLoading = controller("snow.gui.GuiLoading", "guiScreenLoad_pnl", loading)
local applyYesNo = controller("snow.gui.GuiCommonYNInfoWindow", "_YNInfoWindowPanel", yesNo)
hookMapCorner("updateMapPos()", {mapCorner})
hookMapCorner("updateMapPosForHyakuryu()", {mapCorner, rampageCampCorner})

-- The GUI scene can already exist when the script runtime starts or reloads.
local manager = sdk.get_managed_singleton("snow.gui.GuiManager")
local dialog = manager and manager:call("get_refGuiCommonYNInfoWindow")
if dialog then applyYesNo(dialog) end
local scene = sdk.find_type_definition("via.SceneManager"):get_method("get_CurrentScene()"):call(nil)
if scene then
    local instances = scene:call("findComponents(System.Type)", sdk.typeof("snow.gui.GuiLoading"))
    if instances then
        for i = 0, instances:get_size() - 1 do applyLoading(instances:get_element(i)) end
    end
end
