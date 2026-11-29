-- Run in the live Lua lab against Rise 16.0.1. Both methods below are
-- compiled to the same RET. Only the virtual close slot should be hooked.
local name = "snow.gui.fsm.smithy.GuiCustomBuildup"
local gui = assert(sdk.find_type_definition(name))
local close = assert(gui:get_method("doClose()"))
local update = assert(gui:get_method("updateCustomCostBar()"))
local instance = assert(sdk.create_instance(name, true))
local calls = {}
local function observe(label)
    return function(args)
        if sdk.to_managed_object(args[2]) == instance then
            calls[#calls + 1] = label
        end
    end
end
sdk.hook(close, observe("first"), nil)
sdk.hook(close, observe("second"), nil)
update:call(instance)
assert(#calls == 0, "unrelated folded method dispatched close hooks")
close:call(instance)
assert(table.concat(calls, ",") == "first,second", "close hooks did not run once in order")
calls = {}
assert(gui:get_method("close()")):call(instance)
assert(table.concat(calls, ",") == "first,second", "native close dispatched the wrong slots")
log.info("shared virtual return passed: native and reflected close each ran both hooks once; shared aliases ran none")
