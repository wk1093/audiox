ui.option("device", {
    label = "Bluetooth device", type = "bt-device", default = ""
})

local function snapshot()
    local address = script_config.get("device")
    if address == "" then return nil, "Select a device" end
    local bluetooth_status = bluetooth.devices()
    if not bluetooth_status.ready then return nil, "Bluetooth unavailable" end
    for _, device in ipairs(bluetooth_status.devices) do
        if device.address == address and device.paired then return device end
    end
    return nil, "Device unavailable"
end

local function render(key)
    local device, problem = snapshot()
    if not device then
        control.set(key, {status = problem, color = "#514a55", enabled = false})
        return
    end
    local pending = state.pending and state.pending_device == device.address and millis() < (state.pending_until or 0)
    if pending and ((state.pending == "connect" and device.connected) or
                    (state.pending == "disconnect" and not device.connected)) then
        state.pending = nil
        pending = false
    end
    if device.connecting or pending then
        control.set(key, {status = pending and state.pending == "disconnect" and "Disconnecting" or "Connecting",
                          color = "#765218", enabled = false})
    elseif device.connected then
        control.set(key, {status = "Connected", color = "#1f704b"})
    else
        control.set(key, {status = "Disconnected", color = "#454b57"})
    end
end

hook("control_refresh", function(event)
    render(event.key)
end)

hook("control", function(event)
    if not event.pressed then return end
    local device = snapshot()
    if not device or device.connecting then
        render(event.key)
        return
    end
    if state.pending and state.pending_device == device.address and millis() < (state.pending_until or 0) then return end
    state.pending = device.connected and "disconnect" or "connect"
    state.pending_device = device.address
    state.pending_until = millis() + 5000
    render(event.key)
    if device.connected then
        bluetooth.disconnect(device.address)
    else
        bluetooth.connect(device.address)
    end
end)
