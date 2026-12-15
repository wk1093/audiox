local path = "docs/public/scripts/bluetooth-control-button.lua"
local address = "AA:BB:CC:DD:EE:FF"
local selected, ready, paired, connected, connecting, now = "", true, true, false, false, 1000
local state, actions, appearance = {}, {}, {}

local function dispatch(kind, pressed)
    local handlers = {}
    local env = setmetatable({
        state = state,
        ui = {option = function() end},
        hook = function(name, callback) handlers[name] = callback end,
        script_config = {get = function() return selected end},
        bluetooth = {
            devices = function()
                return {ready = ready, devices = {{address = address, paired = paired,
                                                    connected = connected, connecting = connecting}}}
            end,
            connect = function(device) actions[#actions + 1] = "connect:" .. device end,
            disconnect = function(device) actions[#actions + 1] = "disconnect:" .. device end
        },
        control = {set = function(key, style) appearance[key] = style end},
        millis = function() return now end
    }, {__index = _G})
    assert(loadfile(path, "t", env))()
    handlers[kind]({type = kind, key = "main", pressed = pressed})
end

dispatch("control_refresh", false)
assert(appearance.main.status == "Select a device" and appearance.main.enabled == false)
selected = address
dispatch("control_refresh", false)
assert(appearance.main.status == "Disconnected")
dispatch("control", true)
assert(actions[1] == "connect:" .. address and appearance.main.status == "Connecting")
dispatch("control", false)
dispatch("control", true)
assert(#actions == 1)
connected = true
dispatch("control_refresh", false)
assert(appearance.main.status == "Connected")
dispatch("control", true)
assert(actions[2] == "disconnect:" .. address and appearance.main.status == "Disconnecting")
connected = false
dispatch("control_refresh", false)
assert(appearance.main.status == "Disconnected")
dispatch("control", true)
now = now + 5001
dispatch("control_refresh", false)
assert(appearance.main.status == "Disconnected" and appearance.main.enabled ~= false)
connecting = true
dispatch("control_refresh", false)
assert(appearance.main.status == "Connecting" and appearance.main.enabled == false)
connecting = false
ready = false
dispatch("control_refresh", false)
assert(appearance.main.status == "Bluetooth unavailable")
ready = true
paired = false
dispatch("control_refresh", false)
assert(appearance.main.status == "Device unavailable")
