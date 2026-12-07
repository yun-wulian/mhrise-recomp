local name = "Example.Calculator"
local ran = false

re.on_frame(function()
    if ran then return end
    ran = true

    local def = assert(sdk.find_type_definition(name), "Calculator missing from TDB")
    assert(def:get_parent_type():get_full_name() == "System.Object")
    local runtime_type = assert(def:get_runtime_type()):get_address()
    local lookup = assert(sdk.find_type_definition("System.Type"):get_method("GetType(System.String)"))
    assert(lookup:call(nil, name):get_address() == runtime_type, "Managed name lookup failed")
    assert(lookup:call(nil, "System.Object"):get_address() == sdk.typeof("System.Object"):get_address())

    local instance = assert(sdk.create_instance(name), "Activator could not create Calculator")
    assert(instance:get_type_definition():get_full_name() == name)
    assert(instance:call("GetType()"):get_address() == runtime_type, "Instance type mismatch")
    local add = assert(def:get_method("Add(System.Int32, System.Int32)"))
    local params = add:get_param_names()
    assert(params[1] == "left" and params[2] == "right")
    local positive = add:call(instance, 19, 23)
    local negative = add:call(instance, -20, 7)
    assert(positive == 42 and negative == -13, "Calculator.Add returned incorrect values")
    log.info("[ClassInjector] Calculator passed (42, -13)")
end)
