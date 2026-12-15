#include "scripting/script.hpp"
#include "midi/usb.hpp"
#include "scripting/storage.hpp"

#include <cassert>
#include <cmath>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <filesystem>
#include <limits>
#include <unistd.h>

namespace {
ScriptPlan plan{};
ScriptState state{};
char error[256];
const ScriptEvent defaultEvent{0, 0, 127, true};

const ScriptStateEntry *findState(const ScriptState &value, const char *key) {
    for (unsigned i = 0; i < value.count; ++i)
        if (std::strcmp(value.entries[i].key, key) == 0) return &value.entries[i];
    return nullptr;
}

void success(const char *source) {
    std::memset(error, '!', sizeof(error));
    if (!scriptCompile(source, plan, error, sizeof(error))) {
        std::fprintf(stderr, "Unexpected failure: %s\nSource: %s\n", error, source);
        assert(false);
    }
    assert(!error[0]);
}

void evaluationSuccess(const char *source, const ScriptEvent &event = defaultEvent) {
    std::memset(error, '!', sizeof(error));
    if (!scriptEvaluate(source, event, state, plan, error, sizeof(error))) {
        std::fprintf(stderr, "Unexpected evaluation failure: %s\nSource: %s\n", error, source);
        assert(false);
    }
    assert(!error[0]);
}

void failure(const char *source, const char *expected) {
    std::memset(&plan, 0x7f, sizeof(plan));
    std::memset(error, '!', sizeof(error));
    bool result = scriptCompile(source, plan, error, sizeof(error));
    if (result || !std::strstr(error, expected)) {
        std::fprintf(stderr, "Expected failure containing '%s', got %s: %s\n",
                     expected, result ? "success" : "failure", error);
        assert(false);
    }
    assert(plan.count == 0);
    for (const ScriptAction &action : plan.actions) {
        assert(action.kind == ScriptKind::Tap && action.value == 0);
        for (char key : action.keys) assert(!key);
        for (char character : action.text) assert(!character);
        for (uint8_t byte : action.midiBytes) assert(!byte);
        assert(!action.midiSize && action.pitchRatio == 0);
    }
}

void evaluationFailure(const char *source, const char *expected) {
    ScriptState before = state;
    std::memset(&plan, 0x7f, sizeof(plan));
    std::memset(error, '!', sizeof(error));
    bool result = scriptEvaluate(source, defaultEvent, state, plan, error, sizeof(error));
    if (result || !std::strstr(error, expected)) {
        std::fprintf(stderr, "Expected eval failure containing '%s', got %s: %s\n",
                     expected, result ? "success" : "failure", error);
        assert(false);
    }
    assert(plan.count == 0);
    assert(std::memcmp(&before, &state, sizeof(state)) == 0);
}
}

int main() {
    {
        ScriptActivity activity{};
        uint32_t mask{};
        const char *source =
            "hook('device_active','mic',function(e) assert(e.device=='mic'); state.active=e.active end); "
            "hook('device_active','music',function(e) error('wrong device') end)";
        assert(scriptInspectHooks(source, mask, error, sizeof(error), &activity));
        assert(mask == 16384 && activity.count == 2);
        assert(!strcmp(activity.devices[0].id, "mic"));
        ScriptEvent event{};
        event.kind = ScriptEventKind::DeviceActive;
        strcpy(event.device, "mic");
        event.active = true;
        assert(scriptEvaluate(source, event, state, plan, error, sizeof(error),
                              nullptr, false, true, mask));
        assert(findState(state, "active")->booleanValue);
        event.active = false;
        assert(scriptEvaluate(source, event, state, plan, error, sizeof(error),
                              nullptr, false, true, mask));
        assert(!findState(state, "active")->booleanValue);
        assert(!scriptInspectHooks("hook('device_active',function(e) end)", mask, error, sizeof(error)));
        assert(!scriptInspectHooks("hook('device_active','bad id',function(e) end)", mask, error, sizeof(error)));
        assert(!scriptInspectHooks("hook('run','mic',function(e) end)", mask, error, sizeof(error)));
        assert(scriptInspectHooks("hook('device_active','mic',function(e) end); "
                                  "hook('device_active','mic',function(e) end)",
                                  mask, error, sizeof(error), &activity));
        assert(activity.count == 1);
        assert(scriptEvaluate("hook('device_active','mic',function(e) log('one') end); "
                              "hook('device_active','mic',function(e) log('two') end)",
                              event, state, plan, error, sizeof(error),
                              nullptr, false, true, mask));
        assert(plan.count == 2);
        assert(!scriptInspectHooks("for i=1,9 do hook('device_active','mic'..i,function(e) end) end",
                                  mask, error, sizeof(error)));
        state = {};
    }
    {
        const auto evaluateMedia = [&](const char *source, DesktopMedia media) {
            return scriptEvaluate(source, defaultEvent, state, plan, error, sizeof(error),
                                  nullptr, false, false, 0, 0, nullptr, media);
        };
        assert(evaluateMedia("assert(desktop.media_status() == 'playing' and desktop.is_playing())",
                             DesktopMedia::Playing));
        assert(evaluateMedia("assert(desktop.media_status() == 'none' and not desktop.is_playing())",
                             DesktopMedia::None));
        assert(evaluateMedia("assert(desktop.media_status() == 'paused' and not desktop.is_playing())",
                             DesktopMedia::Paused));
        assert(evaluateMedia("assert(desktop.media_status() == 'error')", DesktopMedia::Error));
        assert(!evaluateMedia("desktop.is_playing()", DesktopMedia::Error));
        assert(!evaluateMedia("desktop.is_playing()", DesktopMedia::Unavailable));
        assert(!evaluateMedia("desktop.media_status(1)", DesktopMedia::Playing));
        uint32_t mask{};
        assert(!scriptInspectHooks("local s=desktop.media_status(); hook('run', function() end)",
                                   mask, error, sizeof(error)));
        assert(!scriptNeedsDevicePermission("desktop.media_status()"));
        assert(scriptNeedsDevicePermission("desktop . route(1, 2)"));
        assert(!evaluateMedia("desktop.route(1, 2)", DesktopMedia::Playing));
        assert(scriptEvaluate("desktop.route(4294967295, 0)", defaultEvent, state, plan, error,
                              sizeof(error), nullptr, true));
        assert(plan.count == 1 && plan.actions[0].kind == ScriptKind::DesktopRoute &&
               plan.actions[0].value == UINT32_MAX && plan.actions[0].number == 0);
        assert(!scriptEvaluate("desktop.route(-1, 2)", defaultEvent, state, plan, error,
                               sizeof(error), nullptr, true));
        assert(!scriptEvaluate("desktop.route(1, 4294967296)", defaultEvent, state, plan, error,
                               sizeof(error), nullptr, true));
        assert(!scriptNeedsDevicePermission("desktop.default_sink()"));
        assert(scriptNeedsDevicePermission("desktop.set_default_sink('sink.name')"));
        assert(scriptEvaluate("local name,err=desktop.default_sink(); assert(name==nil and err)",
                              defaultEvent, state, plan, error, sizeof(error)));
        assert(scriptEvaluate("local info,err=desktop.default_sink_status(); assert(info==nil and err)",
                              defaultEvent, state, plan, error, sizeof(error)));
        assert(scriptEvaluate("local info,err=desktop.default_sink_status(); "
                              "assert(info==nil and err=='desktop not connected')",
                              defaultEvent, state, plan, error, sizeof(error), nullptr, false,
                              false, 0, 0, nullptr, DesktopMedia::Unavailable, nullptr, 0, false,
                              "desktop not connected"));
        assert(scriptEvaluate("local info=desktop.default_sink_status(); "
                              "assert(info.name=='sink.name' and info.session==42 and info.pending)",
                              defaultEvent, state, plan, error, sizeof(error), nullptr, false,
                              false, 0, 0, nullptr, DesktopMedia::Unavailable, "sink.name", 42, true));
        assert(scriptEvaluate("assert(desktop.default_sink()=='sink.name'); "
                              "desktop.set_default_sink('other.sink')",
                              defaultEvent, state, plan, error, sizeof(error), nullptr, true,
                              false, 0, 0, nullptr, DesktopMedia::Unavailable, "sink.name"));
        assert(plan.count == 1 && plan.actions[0].kind == ScriptKind::DesktopDefaultSet &&
               !strcmp(plan.actions[0].text, "other.sink"));
        assert(!scriptEvaluate("desktop.set_default_sink('other.sink')", defaultEvent, state, plan,
                               error, sizeof(error), nullptr, false));
        assert(!scriptEvaluate("desktop.set_default_sink('12')", defaultEvent, state, plan,
                               error, sizeof(error), nullptr, true));
    }
    {
        ScriptMeters meters{};
        meters.count = 1;
        strcpy(meters.nodes[0].id, "mic");
        meters.nodes[0].channels = 2;
        meters.nodes[0].levels[0] = .25f;
        meters.nodes[0].levels[1] = .5f;
        const auto evaluate = [&](const char *source) {
            return scriptEvaluate(source, defaultEvent, state, plan, error, sizeof(error),
                                  nullptr, false, false, 0, 0, &meters);
        };
        assert(evaluate("volume.set('music', meters.get('mic') * 100); effects.set('fx_1', 'mix', meters.get('mic', 1))"));
        assert(plan.count == 2 && plan.actions[0].number == 25 && plan.actions[1].number == .5);
        assert(!evaluate("volume.set('music', 50); meters.get('missing')") && plan.count == 0);
        assert(!evaluate("meters.get('mic', 2)"));
        assert(!evaluate("meters.get('mic', -1)"));
        assert(!evaluate("meters.get('mic', 0.5)"));
        assert(!evaluate("for i=1,33 do meters.get('mic') end"));
        meters.nodes[0].levels[0] = std::numeric_limits<float>::infinity();
        assert(!evaluate("meters.get('mic')"));
        meters.nodes[0].levels[0] = .25f;
        assert(!scriptEvaluate("meters.get('mic')", defaultEvent, state, plan, error, sizeof(error)));
        uint32_t mask{};
        assert(!scriptInspectHooks("local x=meters.get('mic'); hook('run', function(e) end)",
                                  mask, error, sizeof(error)));
        ScriptEvent cc{0, 7, 64, false};
        cc.kind = ScriptEventKind::ControlChange;
        const char *macro = "hook('cc', function(e) effects.set('fx_1','mix',e.value/127); effects.set('fx_2','mix',e.value/127) end)";
        assert(scriptInspectHooks(macro, mask, error, sizeof(error)));
        assert(scriptEvaluate(macro, cc, state, plan, error, sizeof(error),
                              nullptr, false, true, mask));
        assert(plan.count == 2 && plan.actions[0].kind == ScriptKind::EffectSet &&
               plan.actions[1].kind == ScriptKind::EffectSet);
    }
    {
        ScriptDefinition migrated{};
        migrated.id = 42;
        strcpy(migrated.name, "Existing sequence");
        migrated.channel = 9;
        migrated.note = 62;
        migrated.idleVelocity = 12;
        migrated.pressedVelocity = 96;
        migrated.eventMask = 127;
        migrated.configWriteAllowed = true;
        const char *legacy =
            "assert(select('#', ...) == 0 and legacy == nil); "
            "state.kind=event.type; state.count=(state.count or 0)+1; return -- trailing comment";
        strcpy(migrated.script, legacy);
        assert(scriptMigrate(migrated, error, sizeof(error)));
        assert(migrated.hookMode && migrated.eventMask == 255);
        assert(strstr(migrated.script, legacy));
        assert(migrated.id == 42 && !strcmp(migrated.name, "Existing sequence"));
        assert(migrated.channel == 9 && migrated.note == 62 && migrated.midiEnabled);
        assert(migrated.idleVelocity == 12 && migrated.pressedVelocity == 96);
        assert(migrated.configWriteAllowed && !migrated.keys[0]);
        ScriptState remembered{};
        for (unsigned kind = 0; kind < 8; ++kind) {
            ScriptEvent event{};
            event.kind = static_cast<ScriptEventKind>(kind);
            assert(scriptEvaluate(migrated.script, event, remembered, plan, error, sizeof(error),
                                      nullptr, true, true, 255));
            const char *expected = kind == 7 ? "note_on" : scriptEventName(event.kind);
            const auto *kindState = findState(remembered, "kind");
            const auto *countState = findState(remembered, "count");
            assert(kindState && countState);
            assert(!strcmp(kindState->stringValue, expected));
            assert(countState->integerValue == kind + 1);
        }
        ScriptDefinition before = migrated;
        assert(scriptMigrate(migrated, error, sizeof(error)));
        assert(scriptMacroEqual(before, migrated) && !error[0]);

        ScriptDefinition shortcut{};
        strcpy(shortcut.keys, "CTRL+SHIFT+F13");
        assert(scriptMigrate(shortcut, error, sizeof(error)));
        assert(shortcut.eventMask == 129 && !shortcut.configWriteAllowed);
        assert(strstr(shortcut.script, "tap(\"CTRL+SHIFT+F13\")"));
        ScriptEvent run{};
        run.kind = ScriptEventKind::Run;
        assert(scriptEvaluate(shortcut.script, run, remembered, plan, error, sizeof(error),
                                  nullptr, false, true, 129));
        assert(plan.count == 1 && plan.actions[0].kind == ScriptKind::Tap);
        assert(!strcmp(plan.actions[0].keys, "CTRL+SHIFT+F13"));

        ScriptDefinition maximum{};
        maximum.eventMask = 127;
        std::string original = "--" + std::string(SCRIPT_MAX - 3, 'x');
        assert(original.size() == SCRIPT_MAX - 1);
        strcpy(maximum.script, original.c_str());
        assert(scriptMigrate(maximum, error, sizeof(error)));
        assert(strlen(maximum.script) > original.size() && strstr(maximum.script, original.c_str()));
        assert(scriptEvaluate(maximum.script, run, remembered, plan, error, sizeof(error),
                                  nullptr, false, true, maximum.eventMask));
        assert(plan.count == 0);

        ScriptDefinition manyLocals{};
        std::string locals = "local ";
        for (unsigned i = 0; i < 200; ++i)
            locals += (i ? ",v" : "v") + std::to_string(i);
        locals += "; assert(v199==nil)";
        strcpy(manyLocals.script, locals.c_str());
        assert(scriptMigrate(manyLocals, error, sizeof(error)));
        assert(scriptEvaluate(manyLocals.script, run, remembered, plan, error, sizeof(error),
                                  nullptr, false, true, manyLocals.eventMask));

        for (unsigned invalid = 0; invalid < 5; ++invalid) {
            ScriptDefinition bad{};
            strcpy(bad.script, "log('never executed during migration')");
            if (invalid == 0) strcpy(bad.script, "if then");
            if (invalid == 1) bad.eventMask = 128;
            if (invalid == 2) memset(bad.script, 'x', sizeof(bad.script));
            if (invalid == 3) memset(bad.keys, 'x', sizeof(bad.keys));
            if (invalid == 4) { bad.script[0] = '\0'; strcpy(bad.keys, "INVALID"); }
            ScriptDefinition originalBad = bad;
            assert(!scriptMigrate(bad, error, sizeof(error)));
            assert(error[0] && scriptMacroEqual(bad, originalBad));
        }
    }
    std::string source;
    const char *callbacks =
        "local count=0; "
        "hook('run',function(e) assert(e==event and e.type=='run'); count=count+1; "
        "assert(count==1); state.runs=(state.runs or 0)+1; log('run') end); "
        "hook('note_off',function(e) assert(not e.pressed); log('released') end); "
        "hook('run',function(e) assert(count==1); log('second') end)";
    uint32_t hookMask = 0;
    assert(scriptInspectHooks(callbacks, hookMask, error, sizeof(error)));
    assert(hookMask == 130);
    auto callbackSuccess = [&](const char *text, ScriptEvent event, uint32_t expectedMask = 0) {
        if (!scriptEvaluate(text, event, state, plan, error, sizeof(error),
                                nullptr, false, true, expectedMask)) {
            fprintf(stderr, "Callback failed: %s\n", error);
            assert(false);
        }
    };
    auto callbackFailure = [&](const char *text, const char *message) {
        ScriptState before = state;
        bool result = scriptEvaluate(text, defaultEvent, state, plan, error, sizeof(error),
                                          nullptr, false, true);
        assert(!result && strstr(error, message));
        assert(plan.count == 0 && plan.configBytes == 0);
        assert(!memcmp(&before, &state, sizeof(state)));
    };
    auto inspectFailure = [&](const char *text, const char *message) {
        uint32_t mask = 255;
        assert(!scriptInspectHooks(text, mask, error, sizeof(error)));
        assert(mask == 0 && strstr(error, message));
    };
    ScriptEvent runEvent{};
    runEvent.kind = ScriptEventKind::Run;
    runEvent.fromWeb = true;
    for (unsigned i = 1; i <= 2; ++i) {
        callbackSuccess(callbacks, runEvent, hookMask);
        assert(plan.count == 2 && !strcmp(plan.actions[0].text, "run") &&
               !strcmp(plan.actions[1].text, "second"));
        assert(findState(state, "runs")->integerValue == i);
    }
    callbackSuccess("hook('run',function(e) globals=1 end); "
                    "hook('note_off',function(e) error('must not run') end)", runEvent);
    callbackSuccess("assert(globals==nil); hook('run',function() assert(globals==nil) end)", runEvent);
    callbackSuccess(callbacks, defaultEvent);
    assert(plan.count == 0 && findState(state, "runs")->integerValue == 2);
    inspectFailure("hook('unknown',function() end)", "unknown hook");
    inspectFailure("hook('run\\0',function() end)", "unknown hook");
    inspectFailure("hook('run',1)", "function");
    inspectFailure("hook('run')", "argument count");
    inspectFailure("local n=1", "at least one hook");
    inspectFailure("while true do end", "instruction limit");
    inspectFailure("log('setup'); hook('run',function() end)", "inside hook callbacks");
    inspectFailure("config.read('config.txt'); hook('run',function() end)", "inside callbacks");
    inspectFailure("config.write('config.txt',''); hook('run',function() end)", "inside callbacks");
    inspectFailure("millis(); hook('run',function() end)", "inside callbacks");
    inspectFailure("epoch(); hook('run',function() end)", "inside callbacks");
    inspectFailure("state.x=1; hook('run',function() end)", "nil value");
    inspectFailure("if event.pressed then hook('run',function() end) end", "nil value");
    inspectFailure("for i=1,33 do hook('run',function() end) end", "hook limit");
    assert(scriptInspectHooks("for i=1,32 do hook('run',function() log('x') end) end",
                            hookMask, error, sizeof(error)));
    callbackSuccess("for i=1,32 do hook('run',function() log('x') end) end", runEvent);
    assert(plan.count == SCRIPT_HOOKS_MAX);
    callbackFailure("hook('note_on',function() state.x=1; log('discard'); error('abort') end)", "abort");
    callbackFailure("hook('note_on',function() state.x=1; log('discard') end); "
                    "hook('note_on',function() error('later callback') end)", "later callback");
    callbackFailure("hook('note_on',function() hook('run',function() end) end)", "top level");
    callbackFailure("hook('note_on',function() while true do end end)", "instruction limit");
    callbackFailure("hook('note_on',function() for i=1,129 do log('x') end end)", "action limit");
    assert(!scriptEvaluate(callbacks, runEvent, state, plan, error, sizeof(error),
                               nullptr, false, true, 1));
    assert(strstr(error, "subscriptions changed") && plan.count == 0);
    failure("hook('run',function() end)", "Lua callbacks mode");
    {
        ScriptUi ui{};
        const char *declarations =
            "ui.option('enabled',{label='Enabled',type='boolean',default=true}); "
            "ui.option('gain',{label='Gain',type='number',default=0.5,min=0,max=1}); "
            "ui.option('title',{label='Title',type='string',default='hello'}); "
            "ui.button('fire','Fire'); hook('ui',function() error('inspection must not execute') end)";
        assert(scriptInspectUi(declarations, ui, error, sizeof(error)));
        assert(ui.count == 4 && ui.controls[0].kind == ScriptUiKind::Boolean);
        assert(ui.controls[1].hasMin && ui.controls[1].hasMax && ui.controls[1].max == 1);
        assert(ui.controls[2].kind == ScriptUiKind::String && ui.controls[3].kind == ScriptUiKind::Button);
        ScriptStateEntry value = ui.controls[1].defaultValue;
        assert(scriptUiValueValid(ui.controls[1], value));
        value.numberValue = 2;
        assert(!scriptUiValueValid(ui.controls[1], value));
        assert(scriptInspectUi(
            "ui.option('i',{label='Integer',type='int',default=1,min=0,max=9}); "
            "ui.option('f',{label='Float',type='float',default=1.5}); "
            "ui.option('e',{label='Mode',type='enum',default='one',choices={'one','two'}})",
            ui, error, sizeof(error)));
        assert(ui.count == 3 && ui.controls[2].choiceCount == 2);
        value = ui.controls[0].defaultValue;
        assert(scriptUiValueValid(ui.controls[0], value));
        value.numberValue = 1.5;
        value.numberIsInteger = false;
        assert(!scriptUiValueValid(ui.controls[0], value));
        value = ui.controls[2].defaultValue;
        strcpy(value.stringValue, "two");
        assert(scriptUiValueValid(ui.controls[2], value));
        strcpy(value.stringValue, "other");
        assert(!scriptUiValueValid(ui.controls[2], value));
        auto uiFailure = [&](const char *text) {
            assert(!scriptInspectUi(text, ui, error, sizeof(error)));
            assert(ui.count == 0 && error[0]);
        };
        uiFailure("ui.option('a',{label='A',type='integer',default=1})");
        uiFailure("ui.option('a',{label='A',type='int',default=1.5})");
        uiFailure("ui.option('a',{label='A',type='int',default=1,min=0.5})");
        uiFailure("ui.option('a',{label='A',type='int',default=9007199254740992})");
        uiFailure("ui.option('a',{label='A',type='enum',default='x',choices={'y'}})");
        uiFailure("ui.option('a',{label='A',type='enum',default='x',choices={'x','x'}})");
        uiFailure("ui.option('a',{label='A',type='enum',default='x',choices={'x',bad='y'}})");
        uiFailure("ui.option('a',{label='A',type='string',default='x',choices={'x'}})");
        uiFailure("ui.option('a',{label='A',type='bt-device',default='not-a-mac'})");
        assert(scriptInspectUi(
            "ui.option('a',{label='A',type='device',default=''}); "
            "ui.option('b',{label='B',type='host-device',default=''}); "
            "ui.option('c',{label='C',type='bt-device',default='AA:BB:CC:DD:EE:FF'})",
            ui, error, sizeof(error)));
        uiFailure("ui.option('a',{label='A',type='number',default=0,min=1,max=2})");
        uiFailure("ui.option('a',{label='A',type='number',default=1,min=2,max=1})");
        uiFailure("ui.option('a',{label='A',type='number',default=0/0})");
        uiFailure("ui.option('a',{label='A',type='number',default=1,max=1/0})");
        uiFailure("ui.option('a',{label='A',type='boolean',default=true,min=0})");
        uiFailure("ui.option('a',{label='A',type='string',default=false})");
        uiFailure("ui.option('a',{label='A',type='string',default='a',secret=1})");
        uiFailure("ui.button('a','A'); ui.button('a','Again')");
        uiFailure("for i=1,17 do ui.button('a'..i,'A') end");
        uiFailure("ui.button('a',string.rep('x',64))");
        uiFailure("storage.write('a','x')");
        uiFailure("script_config.get('a')");
        assert(scriptInspectUi("ui.button('a','A')", ui, error, sizeof(error)) && ui.count == 1);
        assert(scriptInspectHooks("hook('boot',function() end); hook('timer',function() end); "
                                "hook('config_change',function() end); hook('ui',function() end)",
                                hookMask, error, sizeof(error)) && hookMask == 3840);
        ScriptEvent event{};
        event.kind = ScriptEventKind::Boot;
        callbackSuccess("hook('boot',function(e) assert(e.type=='boot' and e.source=='system') end)", event, 256);
        event.kind = ScriptEventKind::Timer;
        callbackSuccess("hook('timer',function(e) assert(e.type=='timer' and e.source=='system') end)", event, 512);
        event.kind = ScriptEventKind::Control;
        event.controlId = 42; event.pressed = true; strcpy(event.key, "main");
        callbackSuccess("hook('control',function(e) assert(e.source=='control' and e.key=='main' "
                        "and e.control_id==42 and e.pressed); "
                        "control.set(e.key,{label='Headphones',status='Ready',color='#12aBef',enabled=false}) end)",
                        event, 1U << 18);
        assert(plan.count == 1 && plan.actions[0].kind == ScriptKind::ControlStyle);
        assert(!strcmp(plan.actions[0].target, "main") && !strcmp(plan.actions[0].text, "Headphones"));
        assert(!strcmp(plan.actions[0].parameter, "Ready") && plan.actions[0].value == 0x12abef &&
               !plan.actions[0].setting.booleanValue);
        event.kind = ScriptEventKind::ControlRefresh; event.pressed = false;
        callbackSuccess("hook('control_refresh',function(e) assert(e.type=='control_refresh' and not e.pressed); "
                        "control.set(e.key,{}) end)", event, 1U << 19);
        assert(plan.actions[0].value == 0x234456 && plan.actions[0].setting.booleanValue);
        evaluationFailure("control.set('bad key',{})", "invalid button key");
        evaluationFailure("control.set('main',{color='#bad'})", "#RRGGBB");
        evaluationFailure("control.set('main',{enabled=1})", "boolean");
        evaluationFailure("control.set('main',{label='bad\\ntext'})", "control characters");
        evaluationFailure("control.set('main',{unknown=true})", "unknown appearance field");
        event.kind = ScriptEventKind::BluetoothChange;
        callbackSuccess("hook('bluetooth_change',function(e) assert(e.source=='bluetooth') end)", event, 4096);
        event.kind = ScriptEventKind::BluetoothConnect;
        strcpy(event.device, "AA:BB:CC:DD:EE:FF");
        event.pressed = true;
        callbackSuccess("hook('bluetooth_connect',function(e) assert(e.type=='bluetooth_connect' "
                        "and e.source=='bluetooth' and e.device=='AA:BB:CC:DD:EE:FF' and e.pressed) end)",
                        event, 32768);
        event.kind = ScriptEventKind::BluetoothDisconnect;
        event.pressed = false;
        callbackSuccess("hook('bluetooth_disconnect',function(e) assert(e.type=='bluetooth_disconnect' "
                        "and e.source=='bluetooth' and e.device=='AA:BB:CC:DD:EE:FF' and not e.pressed) end)",
                        event, 65536);
        event.kind = ScriptEventKind::DesktopDefaultChange;
        strcpy(event.device, "sink.name");
        event.initial = true;
        event.desktopSession = 42;
        callbackSuccess("hook('desktop_default_change',function(e) assert(e.source=='desktop' "
                        "and e.available and e.initial and e.device=='sink.name' and e.desktop_session==42) end)",
                        event, 131072);
        event.kind = ScriptEventKind::BluetoothMediaKey;
        event.pressed = true;
        strcpy(event.key, "pause");
        strcpy(event.device, "AA:BB:CC:DD:EE:FF");
        callbackSuccess("hook('bluetooth_media_key',function(e) "
                        "assert(e.type=='bluetooth_media_key' and e.source=='bluetooth'); "
                        "assert(e.key=='pause' and e.device=='AA:BB:CC:DD:EE:FF' and e.pressed); "
                        "tap('SPACE') end)", event, 8192);
        assert(plan.count == 1 && plan.actions[0].kind == ScriptKind::Tap);
        event.pressed = false;
        callbackSuccess("hook('bluetooth_media_key',function(e) assert(not e.pressed); "
                        "if e.pressed then tap('SPACE') end end)", event, 8192);
        assert(plan.count == 0);
        event.pressed = true;
        event.kind = ScriptEventKind::Ui;
        strcpy(event.key, "title");
        event.value.kind = ScriptValueKind::String;
        strcpy(event.value.stringValue, "hello");
        callbackSuccess("hook('ui',function(e) assert(e.key=='title' and e.value=='hello' and e.source=='web') end)", event, 2048);
        event.kind = ScriptEventKind::ConfigChange;
        event.value.kind = ScriptValueKind::Number; event.value.numberValue = 0.5;
        callbackSuccess("hook('config_change',function(e) assert(e.value==0.5 and e.source=='web') end)", event, 1024);
        event.value.numberValue = INFINITY;
        assert(!scriptEvaluate("hook('config_change',function() end)", event, state, plan,
                                  error, sizeof(error), nullptr, false, true));
        event.kind = ScriptEventKind::Ui;
        event.hasValue = false;
        callbackSuccess("hook('ui',function(e) assert(e.value==nil and e.key=='title') end)", event, 2048);

        const std::string storageRoot = std::string(ROOT_MOUNT_POINT) + "/scripts";
        std::error_code ec;
        assert(!std::filesystem::exists(storageRoot, ec));
        ScriptStorage persistent(91);
        assert(persistent.writeFile("old.txt", "before", 6) == RET_OK);
        ScriptStateEntry setting{};
        strcpy(setting.key, "gain"); setting.kind = ScriptValueKind::Number; setting.numberValue = 0.25;
        assert(persistent.setSetting(setting) == RET_OK);
        auto persistentEval = [&](const char *text, bool expected) {
            ScriptState before = state;
            bool result = scriptEvaluate(text, runEvent, state, plan, error, sizeof(error),
                                              nullptr, false, true, 128, 91);
            if (result != expected) fprintf(stderr, "Persistent eval: %s\n", error);
            assert(result == expected);
            if (!expected) assert(!plan.count && !plan.configBytes && !memcmp(&before, &state, sizeof(state)));
        };
        persistentEval("hook('run',function() "
                       "assert(storage.read('old.txt')=='before'); storage.write('new.txt','after'); "
                       "assert(storage.read('new.txt')=='after'); storage.remove('old.txt'); "
                       "assert(storage.read('old.txt')==nil and #storage.list()==1); "
                       "assert(script_config.get('gain')==0.25); script_config.set('gain',0.5); "
                       "assert(script_config.get('gain')==0.5); script_config.set('title','text'); "
                       "script_config.set('title',nil); assert(script_config.get('title','fallback')=='fallback') end)", true);
        assert(plan.count == 5 && plan.actions[0].kind == ScriptKind::StorageWrite);
        assert(plan.actions[0].value == 0 && plan.actions[0].number == 5 && !strcmp(plan.configText, "after"));
        assert(plan.actions[2].kind == ScriptKind::ScriptConfigSet && plan.actions[2].value == 1);
        assert(plan.actions[2].setting.numberValue == 0.5 && plan.actions[4].value == 0);
        std::string persisted;
        assert(persistent.readFile("new.txt", persisted) == RET_ERR && errno == ENOENT);
        assert(persistent.readFile("old.txt", persisted) == RET_OK && persisted == "before");
        ScriptState settings{};
        assert(persistent.readSettings(settings) == RET_OK && settings.entries[0].numberValue == 0.25);
        persistentEval("hook('run',function() storage.write('old.txt','discard'); "
                       "script_config.set('gain',0.9); state.discard=true; error('rollback') end)", false);
        assert(persistent.readFile("old.txt", persisted) == RET_OK && persisted == "before");
        persistentEval("hook('run',function() storage.read('../config.txt') end)", false);
        persistentEval("hook('run',function() storage.read('.settings') end)", false);
        persistentEval("hook('run',function() storage.write('x',string.rep('a',4096)..'a') end)", false);
        persistentEval("hook('run',function() storage.write('x','a\\0b\\1'); "
                       "assert(storage.read('x')=='a\\0b\\1') end)", true);
        assert(plan.actions[0].number == 4 && !memcmp(plan.configText, "a\0b\1", 4));
        persistentEval("hook('run',function() for i=1,33 do storage.read('missing') end end)", false);
        persistentEval("ui.option('gain',{label='Gain',type='number',default=0,min=0,max=1}); "
                       "hook('run',function() script_config.set('gain',2) end)", false);
        persistentEval("ui.option('title',{label='Title',type='string',default='default'}); "
                       "hook('run',function() assert(script_config.get('title')=='default'); "
                       "assert(script_config.get('title','explicit')=='explicit'); "
                       "script_config.set('title','new'); assert(script_config.get('title')=='new'); "
                       "script_config.set('title',nil); assert(script_config.get('title')=='default') end)", true);
        persistentEval("hook('run',function() for i=1,33 do script_config.set('k'..i,true) end end)", false);
        failure("storage.read('x')", "stable script ID");
        failure("script_config.set('x',true)", "stable script ID");
        std::filesystem::remove_all(ROOT_MOUNT_POINT, ec);
        assert(!ec);
    }
    success("local n=0; for i=1,5000 do n=n+1 end; assert(n==5000)");
    state = {};
    ScriptEvent hooked{2, 7, 42, false};
    hooked.kind = ScriptEventKind::ControlChange;
    evaluationSuccess("assert(event.type=='cc' and event.source=='midi' and "
                      "event.cc==7 and event.value==42 and not event.pressed)", hooked);
    hooked.kind = ScriptEventKind::NoteOff;
    evaluationSuccess("assert(event.type=='note_off' and not event.pressed)", hooked);
    hooked.kind = ScriptEventKind::SoundFinish;
    strcpy(hooked.sound, "test.wav");
    evaluationSuccess("assert(event.source=='audio' and event.type=='sound_finish' and event.sound=='test.wav')", hooked);
    hooked.kind = ScriptEventKind::DeviceDisconnect;
    strcpy(hooked.device, "/dev/midi1");
    evaluationSuccess("assert(event.source=='device' and event.type=='device_disconnect' and event.device=='/dev/midi1')", hooked);
    success("assert(#config.list()==6 and config.list()[1]=='config.txt')");
    failure("config.read('../config.txt')", "allowlist");
    failure("config.read('config.txt')", "device runtime");
    failure("config.write('config.txt','x=1\\n')", "acknowledgment");
    failure("_ENV[string.char(99,111,110,102,105,103)].write('config.txt','x=1\\n')", "acknowledgment");
    auto writePlan = [&](const char *text, bool expected, const char *message = "") {
        bool result = scriptEvaluate(text, defaultEvent, state, plan, error, sizeof(error), nullptr, true);
        assert(result == expected);
        if (!expected) {
            assert(strstr(error, message) && plan.count == 0 && plan.configBytes == 0);
        }
    };
    failure("bluetooth.media_key('01:02:03:04:05:06','play')", "acknowledgment");
    writePlan("bluetooth.media_key('01:02:03:04:05:06','play')", true);
    assert(plan.count == 1 && plan.actions[0].kind == ScriptKind::BluetoothMediaKey &&
           plan.actions[0].value == 0x44 && !strcmp(plan.actions[0].target, "01:02:03:04:05:06"));
    writePlan("bluetooth.media_key('bad','play')", false, "invalid MAC");
    writePlan("bluetooth.media_key('01:02:03:04:05:06','unknown')", false, "unknown media key");
    writePlan("config.write('config.txt','x=1\\n'); wait(1)", true);
    assert(plan.count == 2 && plan.actions[0].kind == ScriptKind::ConfigWrite);
    assert(plan.actions[0].number == 4 && !strcmp(plan.configText, "x=1\n"));
    writePlan("config.write('config.txt',string.rep('x',4096))", true);
    assert(plan.configBytes == 4097);
    writePlan("config.write('config.txt',string.rep('x',4096)); "
              "config.write('volumes.txt',string.rep('x',4094))", true);
    assert(plan.configBytes == SCRIPT_CONFIG_PLAN_MAX);
    writePlan("config.write('config.txt',string.rep('x',4096)); "
              "config.write('volumes.txt',string.rep('x',4094)); "
              "config.write('routing.txt','')", false, "payload limit");
    writePlan("config.write('config.txt',string.rep('x',4096)..'x')", false, "4096");
    writePlan("config.write('config.txt',string.rep('x',4096)); "
              "config.write('volumes.txt',string.rep('x',4096))", false, "payload limit");
    writePlan("config.write('config.txt','x=1\\n'); error('abort')", false, "abort");
    writePlan("config.write('config.txt','x\\0')", false, "no NUL");
    writePlan("config.write('config.txt','x\\1')", false, "control characters");
    success("");
    assert(plan.count == 0);
    success("tap('CTRL+A'); wait(100); light(127)");
    assert(plan.count == 3);
    assert(plan.actions[0].kind == ScriptKind::Tap);
    assert(std::strcmp(plan.actions[0].keys, "CTRL+A") == 0);
    assert(plan.actions[0].value == 0);
    assert(plan.actions[1].kind == ScriptKind::Wait && plan.actions[1].value == 100);
    assert(plan.actions[2].kind == ScriptKind::Light && plan.actions[2].value == 127);
    success("local n = 0; for i=1,3 do if i%2 == 1 then tap('SHIFT+F13') "
            "else light(i) end; wait(i*10); n=n+1 end; if n==3 then light(0) end");
    assert(plan.count == 7);
    assert(plan.actions[2].kind == ScriptKind::Light && plan.actions[2].value == 2);
    assert(plan.actions[5].value == 30 && plan.actions[6].value == 0);
    success("local function chord(k) tap(k) end; local a={'A','B'}; "
            "local i=1; while i<=2 do chord(a[i]); i=i+1 end");
    assert(plan.count == 2 && std::strcmp(plan.actions[1].keys, "B") == 0);
    success("wait(0); wait(60000); light(0); light(127)");
    assert(plan.count == 4 && plan.actions[1].value == 60000);
    success("for i=1,128 do tap('A') end");
    assert(plan.count == SCRIPT_ACTIONS_MAX);
    success("for i=1,60 do wait(1000) end");
    assert(plan.count == 60);
    success("return 1, 'ignored', {}");
    assert(plan.count == 0);
    success("press('CTRL'); press('SHIFT+ALT'); release()");
    assert(plan.count == 3);
    assert(plan.actions[0].kind == ScriptKind::Press &&
           std::strcmp(plan.actions[0].keys, "CTRL") == 0);
    assert(plan.actions[1].kind == ScriptKind::Press);
    assert(plan.actions[2].kind == ScriptKind::Release);

    success("type('A\\tB\\n~', 30); type('Z')");
    assert(plan.count == 2);
    assert(plan.actions[0].kind == ScriptKind::Type && plan.actions[0].value == 30);
    assert(std::strcmp(plan.actions[0].text, "A\tB\n~") == 0);
    assert(plan.actions[1].kind == ScriptKind::Type && plan.actions[1].value == 50);
    success("type('')");
    assert(plan.count == 1 && !plan.actions[0].text[0]);
    std::string fullAscii;
    for (unsigned char c = 32; c <= 126; ++c) fullAscii.push_back(static_cast<char>(c));
    source = "type('";
    for (unsigned char c : fullAscii) {
        source.push_back('\\');
        source.push_back(static_cast<char>('0' + c / 100));
        source.push_back(static_cast<char>('0' + (c / 10) % 10));
        source.push_back(static_cast<char>('0' + c % 10));
    }
    source += "')";
    success(source.c_str());
    assert(std::strcmp(plan.actions[0].text, fullAscii.c_str()) == 0);
    success(("type('" + std::string(255, 'x') + "')").c_str());
    assert(std::strlen(plan.actions[0].text) == 255);
    success("type('A', 30); wait(59970)");
    assert(plan.count == 2);
    success("type('A', 60000)");
    assert(plan.actions[0].value == 60000);

    failure(nullptr, "null");
    success("tap('MEDIA_PLAY_PAUSE'); press('media_volume_up'); release()");
    assert(plan.count == 3 && !strcmp(plan.actions[0].keys, "MEDIA_PLAY_PAUSE"));
    assert(plan.actions[1].kind == ScriptKind::Press);
    failure("tap('CTRL+MEDIA_PLAY_PAUSE')", "invalid keyboard chord");
    failure("press('MEDIA_NEXT+MEDIA_PREVIOUS')", "invalid keyboard chord");
    failure("tap('MEDIA_UNKNOWN')", "invalid keyboard chord");
    failure("tap('A'); tap('NO_SUCH_KEY')", "invalid keyboard chord");
    failure("tap('CTRL')", "invalid keyboard chord");
    failure("tap('CTRL+')", "invalid keyboard chord");
    failure("tap('A\\0B')", "invalid keyboard chord");
    failure("tap('')", "invalid keyboard chord");
    failure("tap('ABCDEFGHIJKLMNOPQRSTUVWXYZABCDEFGHIJKLMNOPQRSTUVWXYZABCDEFGHIJKL')",
            "invalid keyboard chord");
    failure("tap(1)", "string");
    failure("tap({})", "string");
    failure("tap(nil)", "string");
    failure("tap()", "exactly one");
    failure("tap('A','B')", "exactly one");
    failure("press('NO_SUCH_KEY')", "invalid keyboard chord");
    failure("press('CTRL+')", "invalid keyboard chord");
    failure("press(1)", "string");
    failure("release(1)", "no arguments");
    failure("release(nil)", "no arguments");
    failure("wait('1')", "integer");
    failure("wait(1.0)", "integer");
    failure("wait(1.5)", "integer");
    failure("wait(false)", "integer");
    failure("wait(nil)", "integer");
    failure("wait()", "exactly one");
    failure("wait(1,2)", "exactly one");
    failure("wait(-1)", "0..60000");
    failure("wait(60001)", "0..60000");
    failure("wait(9223372036854775807)", "0..60000");
    failure("wait(1/0)", "integer");
    failure("wait(0/0)", "integer");
    failure("wait(60000); wait(1)", "total duration limit");
    failure("for i=1,61 do wait(1000) end", "total duration limit");
    failure("type('A', 30); wait(59971)", "total duration limit");
    failure("light('1')", "integer");
    failure("light(1.0)", "integer");
    failure("light(true)", "integer");
    failure("light()", "exactly one");
    failure("light(1,2)", "exactly one");
    failure("light(-1)", "0..127");
    failure("light(128)", "0..127");
    failure("light(9223372036854775807)", "0..127");
    failure("for i=1,129 do light(1) end", "action limit");
    failure("type(1)", "string");
    failure("type()", "string");
    failure("type('A', 1.0)", "integer");
    failure("type('A', -1)", "30..60000");
    failure("type('A', 29)", "30..60000");
    failure("type('A', 60001)", "30..60000");
    failure("type('A', 30, 2)", "string");
    failure("type('A\\0B')", "NUL");
    failure("type('\\r')", "US ASCII");
    failure("type('\\1')", "US ASCII");
    failure("type('\\127')", "US ASCII");
    failure("type('\\195\\169')", "US ASCII");
    failure(("type('" + std::string(256, 'x') + "')").c_str(), "255 bytes");
    failure("type(string.rep('x', 256))", "255 bytes");
    failure(("type('A'); type('" + std::string(256, 'x') + "')").c_str(), "255 bytes");
    failure(("type('" + std::string(129, 'x') + "', 60000)").c_str(),
            "total duration limit");
    failure(("type('" + std::string(257, 'x') + "')").c_str(), "255 bytes");
    success("for i=1,4 do type(string.rep('x',255),30) end; type('xxxx',30)");
    failure("for i=1,4 do type(string.rep('x',255),30) end; type('xxxxx',30)", "total type character limit");
    failure("tap('A'); if then", "script");
    failure("tap('A'); local x=nil; x()", "nil value");
    failure("while true do end", "instruction limit");
    failure("local function f() return f() end; f()", "instruction limit");
    failure("local s='xxxxxxxx'; for i=1,20 do s=s..s end", "memory limit");
    failure("\x1bLua", "bytecode");

    source.assign(SCRIPT_MAX - 1, ' ');
    success(source.c_str());
    source += ' ';
    failure(source.c_str(), "at most 16384");
    char unterminated[SCRIPT_MAX];
    std::memset(unterminated, ' ', sizeof(unterminated));
    failure(unterminated, "at most 16384");

    const char *globals[] = {
        "_G", "_VERSION", "pcall", "xpcall", "print", "warn", "collectgarbage",
        "getmetatable", "setmetatable", "rawget", "rawset", "rawequal", "rawlen",
        "load", "loadfile", "dofile", "require", "os", "io", "package", "debug",
        "coroutine", "utf8"
    };
    for (const char *name : globals) {
        source = std::string("if ") + name + " ~= nil then tap('A') end";
        success(source.c_str());
        assert(plan.count == 0);
        source = std::string(name) + "()";
        failure(source.c_str(), "nil value");
    }
    success("if event ~= nil or state ~= nil or type ~= nil then light(1) end");
    assert(plan.count == 1 && plan.actions[0].kind == ScriptKind::Light);
    success("tap=nil; leaked=123");
    success("if leaked ~= nil then light(1) end; tap('A')");
    assert(plan.count == 1 && plan.actions[0].kind == ScriptKind::Tap);
    assert(scriptValidate("while true do end", error, sizeof(error)));
    assert(scriptValidate("tap('A'); local x = {", error, sizeof(error)) == false);
    assert(std::strstr(error, "script"));

    success("assert(value_type(type)=='function'); assert(value_type(1)=='number'); "
            "assert(value_type({})=='table'); assert(tonumber('ff',16)==255); "
            "assert(tonumber('no')==nil); assert(tostring(123)=='123'); "
            "assert(select('#',1,nil,3)==3); assert(select(2,1,7)==7); "
            "local t={3,4}; local n=0; for i,v in ipairs(t) do n=n+i*v end; assert(n==11); "
            "n=0; for k,v in pairs({a=3,b=4}) do n=n+v end; assert(n==7); "
            "assert(next({})==nil); assert(assert(true,7)==true)");
    failure("log('not delivered'); error('intentional')", "intentional");
    failure("assert(false,'assertion test')", "assertion test");
    success("assert(string.dump==nil and ('').dump==nil); "
            "for _,k in ipairs({'find','gsub','match','gmatch','pack','unpack','packsize'}) do "
            "assert(string[k]==nil and ('')[k]==nil) end; "
            "assert(table.sort==nil and table.pack==nil); "
            "assert(('AbC'):lower()=='abc'); assert(string.upper('ab')=='AB'); "
            "assert(string.sub('abcde',-3,-2)=='cd'); assert(string.reverse('abc')=='cba'); "
            "assert(string.len('a\\0b')==3); assert(string.char(65,0,66)=='A\\0B'); "
            "local a,b=string.byte('AZ',1,2); assert(a==65 and b==90); "
            "assert(string.rep('xy',3,'-')=='xy-xy-xy'); "
            "assert(string.format('%04d %.2f %s',7,1.25,'hi')=='0007 1.25 hi')");
    success("local t={'A','C'}; table.insert(t,2,'B'); assert(table.concat(t,',')=='A,B,C'); "
            "assert(table.remove(t,2)=='B'); assert(table.concat(t)=='AC'); "
            "table.move(t,1,2,2); assert(table.concat(t)=='AAC'); "
            "local d={}; assert(table.move(t,1,2,1,d)==d); "
            "local a,b=table.unpack(d); assert(a=='A' and b=='A'); "
            "table.insert(d,'Z'); assert(table.remove(d)=='Z'); "
            "assert(table.concat({1,2,3},'-',2,3)=='2-3')");
    success("assert(math.abs(-3)==3 and math.floor(2.9)==2 and math.ceil(2.1)==3); "
            "assert(math.min(4,2,8)==2 and math.max(4,2,8)==8); "
            "assert(math.sqrt(9)==3 and math.fmod(7,3)==1); "
            "assert(math.tointeger(3.0)==3 and math.tointeger(3.2)==nil); "
            "assert(math.type(2)=='integer' and math.type(2.0)=='float' and math.type('2')==nil); "
            "assert(math.ult(1,-1)); local a,b=math.modf(1.25); assert(a==1 and b==0.25); "
            "assert(math.sin(0)==0 and math.cos(0)==1 and math.tan(0)==0); "
            "assert(math.asin(0)==0 and math.acos(1)==0 and math.atan(0)==0); "
            "assert(math.log(1)==0 and math.exp(0)==1 and math.log(8,2)==3); "
            "assert(math.deg(math.pi)==180 and math.rad(180)==math.pi); "
            "assert(math.huge==1/0 and math.mininteger<0 and math.maxinteger>0); "
            "assert(clamp(3,0,2)==2 and clamp(-1,0,2)==0 and clamp(1,0,2)==1); "
            "assert(map(3,0,2,0,10)==15 and map(1,2,0,0,10)==5); "
            "assert(round(1.235,2)==1.24 and round(-1.5)==-2 and round(1234,-2)==1200)");
    failure("clamp(1,2,0)", "bounds");
    failure("map(1,0,0,0,1)", "range");
    failure("round(1,7)", "-6..6");
    failure("round(1,1.0)", "integer");
    failure("round(1/0)", "finite");
    failure("clamp('1',0,2)", "finite");
    failure("map(1,0,2,0/0,1)", "finite");
    failure("math.fmod(2,0)", "zero divisor");
    failure("math.sin(1/0)", "finite");

    success("math.randomseed(42); local a=math.random(); local b=math.random(-9,9); "
            "math.randomseed(42); assert(math.random()==a and math.random(-9,9)==b); "
            "for i=1,100 do local n=math.random(3); assert(n>=1 and n<=3); "
            "n=math.random(); assert(n>=0 and n<1) end; "
            "assert(math.random(7,7)==7); "
            "local n=math.random(math.mininteger,math.maxinteger); assert(math.type(n)=='integer'); "
            "local t={10,20,30}; for i=1,20 do local n=choose(t); assert(n==10 or n==20 or n==30) end");
    failure("math.random(0)", "empty random");
    failure("math.random(3,2)", "empty random");
    failure("math.random(3.0)", "integer");
    failure("math.randomseed()", "argument count");
    failure("math.randomseed(1.0)", "integer");
    failure("choose({})", "dense array");
    failure("choose({1,nil,3})", "dense array");
    failure("choose({1,extra=2})", "dense array");
    failure("choose({[1000000]=1})", "dense array");
    success("log(string.format('hit %d',1)); sound.play('kick.wav'); "
            "sound.play('snare.wav',0.25); sound.play('hat.wav',4); sound.stop_all()");
    assert(plan.count == 5 && plan.actions[0].kind == ScriptKind::Log);
    assert(std::strcmp(plan.actions[0].text, "hit 1") == 0);
    assert(plan.actions[1].kind == ScriptKind::SoundPlay && plan.actions[1].pitchRatio == 1);
    assert(std::strcmp(plan.actions[1].text, "kick.wav") == 0);
    assert(plan.actions[2].pitchRatio == 0.25 && plan.actions[3].pitchRatio == 4);
    assert(plan.actions[4].kind == ScriptKind::SoundStopAll);
    success("log(''); log(string.rep('x',255)); sound.play(string.rep('x',159))");
    failure("log(1)", "string");
    failure("log('x',1)", "argument count");
    failure("log('x\\0y')", "no NUL");
    failure("log(string.rep('x',256))", "255 bytes");
    for (const char *name : {"''", "'..'", "'a..b.wav'", "'/kick.wav'", "'a/b.wav'",
                             "'a\\\\b.wav'", "'x\\0y'", "'x\\ny'", "'x\\127y'",
                             "string.rep('x',160)"}) {
        source = std::string("sound.play(") + name + ")";
        failure(source.c_str(), "basename");
    }
    failure("sound.play('x',0.249)", "pitch");
    failure("sound.play('x',4.01)", "pitch");
    failure("sound.play('x',0/0)", "finite");
    failure("sound.play('x','1')", "finite");
    failure("sound.stop_all(1)", "argument count");
    success("midi.note_on(15,127,99); midi.note_off(2,64); midi.note_off(1,63,12); "
            "midi.cc(3,7,100); midi.program(4,8); midi.send(0xf8); midi.send(0xf1,3); "
            "midi.send(0xf2,1,2)");
    assert(plan.count == 8);
    const uint8_t expectedMidi[][4] = {{0x9f,127,99,3},{0x82,64,0,3},{0x81,63,12,3},
        {0xb3,7,100,3},{0xc4,8,0,2},{0xf8,0,0,1},{0xf1,3,0,2},{0xf2,1,2,3}};
    for (unsigned i = 0; i < plan.count; ++i) {
        assert(plan.actions[i].kind == ScriptKind::Midi);
        assert(std::memcmp(plan.actions[i].midiBytes, expectedMidi[i], 3) == 0);
        assert(plan.actions[i].midiSize == expectedMidi[i][3]);
    }
    for (int status = 0; status <= 255; ++status) {
        int data = -1;
        if (status >= 0x80 && status <= 0xef) data = (status & 0xe0) == 0xc0 ? 1 : 2;
        else if (status == 0xf1 || status == 0xf3) data = 1;
        else if (status == 0xf2) data = 2;
        else if (status == 0xf6 || status == 0xf8 || status == 0xfa || status == 0xfb ||
                 status == 0xfc || status == 0xfe || status == 0xff) data = 0;
        source = "midi.send(" + std::to_string(status);
        if (data > 0) source += ",0";
        if (data > 1) source += ",127";
        source += ")";
        if (data < 0) failure(source.c_str(), "unsupported MIDI");
        else {
            success(source.c_str());
            assert(plan.actions[0].midiBytes[0] == status && plan.actions[0].midiSize == data + 1);
            source.insert(source.size() - 1, ",0");
            failure(source.c_str(), data == 2 ? "argument count" : "length");
        }
    }
    failure("midi.send(0x90,1)", "length");
    failure("midi.send(0xf1)", "length");
    failure("midi.send(0xc0,128)", "range");
    failure("midi.send(0x90,-1,0)", "range");
    failure("midi.send(0x90,0,1.0)", "integer");
    failure("midi.send(144.0,0,0)", "integer");
    failure("midi.note_on(16,60,1)", "range");
    failure("midi.note_off(-1,60)", "range");
    failure("midi.cc(0,128,0)", "range");
    failure("midi.program(0,128)", "range");
    failure("midi.note_on(0,60)", "argument count");
    failure("midi.program(0,1,2)", "argument count");
    failure("for i=1,129 do log('x') end", "action limit");
    failure("for i=1,129 do sound.stop_all() end", "action limit");
    failure("for i=1,129 do midi.send(0xf8) end", "action limit");
    success("effects.enable('fx_7',false); effects.toggle('fx_7'); "
            "effects.set('fx_7','channels',3); volume.set('sfx',75); volume.adjust('sfx',-5)");
    assert(plan.count == 5);
    assert(plan.actions[0].kind == ScriptKind::EffectEnable && plan.actions[0].value == 0);
    assert(plan.actions[1].kind == ScriptKind::EffectToggle);
    assert(plan.actions[2].kind == ScriptKind::EffectSet &&
           !strcmp(plan.actions[2].target, "fx_7") && !strcmp(plan.actions[2].parameter, "channels") &&
           plan.actions[2].number == 3);
    assert(plan.actions[3].kind == ScriptKind::VolumeSet && plan.actions[3].number == 75);
    assert(plan.actions[4].kind == ScriptKind::VolumeAdjust && plan.actions[4].number == -5);
    failure("effects.enable('fx_7',1)", "boolean");
    failure("effects.toggle('fx_7',true)", "argument count");
    failure("effects.set('fx_7','gain',math.huge)", "finite");
    failure("effects.set('fx_7','gain','1')", "finite");
    failure("volume.set('sfx',101)", "range");
    failure("volume.set('sfx',-1)", "range");
    failure("volume.adjust('sfx',-101)", "range");
    failure("volume.adjust('sfx',0/0)", "finite");
    failure("volume.set('',1)", "ID");
    failure("effects.toggle(string.rep('x',64))", "ID");
    failure("effects.set('fx_7','ga\\0in',1)", "IDs");
    failure("for i=1,129 do effects.toggle('fx_7') end", "action limit");
    evaluationSuccess("assert(event.source=='midi')");
    ScriptEvent webEvent = defaultEvent;
    webEvent.fromWeb = true;
    evaluationSuccess("assert(event.source=='web')", webEvent);

    failure("table.move({},1,1000000000,1)", "span limit");
    failure("table.move({},math.mininteger,math.maxinteger,1)", "span limit");
    failure("table.move({},1,3,math.maxinteger)", "overflow");
    failure("table.unpack({},1,1000000000)", "span limit");
    failure("table.unpack({},math.mininteger,math.maxinteger)", "span limit");
    failure("table.concat({},1,1,1000000000)", "span limit");
    failure("string.rep('',1000000000)", "rep limit");
    failure("string.rep('a',4097)", "rep limit");
    failure("string.format('%1000000000s','x')", "width/precision");
    failure("string.format('%.1000000000f',1)", "width/precision");
    failure("string.format('%*s',1,'x')", "unsupported format");
    failure("string.format('%n',1)", "unsupported format");
    failure("string.format('%s',{})", "scalar arguments");
    failure("string.format(string.rep('%d',17),1)", "field limit");
    failure("string.byte(string.rep('x',1025),1,1025)", "span limit");
    failure("table.concat({'a','b'},string.rep('x',4096))", "string limit");
    failure("local t={}; for i=1,1025 do t[i]=i end; table.insert(t,1)", "table length");
    failure("local t={}; for i=1,1025 do t[i]=i end; choose(t)", "dense array");
    failure("local s=string.rep('x',4096)..'x'; string.lower(s)", "string limit");
    failure("local s=string.rep('1',4096)..'1'; tonumber(s)", "string limit");
    failure("local s=string.rep('1',4096)..'1'; math.tointeger(s)", "string limit");
    failure("local s=string.rep('1',4096)..'1'; select(s,1)", "string limit");
    failure("local s=string.rep('1',4096)..'1'; string.char(s)", "string limit");
    failure("local s=string.rep('1',4096)..'1'; local n=s+1", "string limit");
    failure("for i=1,100 do string.reverse(string.rep('x',1024)) end", "instruction limit");
    success("assert(table.unpack({},2,1)==nil); table.move({},3,1,math.maxinteger); "
            "assert(string.rep('x',-1)==''); assert(string.byte('abc',3,2)==nil)");

    state = {};
    const ScriptEvent clockEvent{3,64,99,true,1234567890123ULL,1793329123};
    evaluationSuccess("state.ms=millis(); state.epoch=epoch(); wait(1000); "
                      "assert(millis()==state.ms and epoch()==state.epoch); "
                      "assert(math.type(millis())=='integer' and math.type(epoch())=='integer'); "
                      "state.rand=math.random(); log('clock')", clockEvent);
    assert(findState(state,"ms")->numberValue == 1234567890123.0);
    assert(findState(state,"epoch")->numberValue == 1793329123);
    double firstRandom = findState(state,"rand")->numberValue;
    evaluationSuccess("assert(math.random()==state.rand); state.counter=1", clockEvent);
    assert(findState(state,"rand")->numberValue == firstRandom);
    evaluationSuccess("state.counter=state.counter+1; log(string.format('count %d',state.counter))");
    assert(std::strcmp(plan.actions[0].text,"count 2") == 0);
    state = {};
    for (unsigned count = 1; count <= 2; ++count) {
        evaluationSuccess("state.count=(state.count or 0)+1; type('Pressed '..state.count)");
        source = "Pressed " + std::to_string(count);
        assert(std::strcmp(plan.actions[0].text, source.c_str()) == 0);
        const ScriptStateEntry *entry = findState(state, "count");
        assert(entry->numberIsInteger && entry->integerValue == count && entry->numberValue == count);
    }
    evaluationSuccess("state.big=9223372036854775807; state.small=-9223372036854775807-1; "
                      "state.float=3.0");
    assert(findState(state,"big")->numberIsInteger && findState(state,"big")->integerValue == INT64_MAX);
    assert(findState(state,"small")->numberIsInteger && findState(state,"small")->integerValue == INT64_MIN);
    assert(!findState(state,"float")->numberIsInteger);
    evaluationSuccess("assert(state.big==math.maxinteger and state.small==math.mininteger); "
                      "assert(math.type(state.big)=='integer' and math.type(state.small)=='integer'); "
                      "assert(math.type(state.float)=='float'); state.counter=2");
    evaluationFailure("state.counter=99; log('rollback'); sound.play('kick.wav'); "
                      "midi.note_on(0,60,100); error('rollback')", "rollback");
    assert(findState(state,"counter")->numberValue == 2);
    evaluationFailure("log('rollback'); state.bad={}", "state values");
    failure("millis(1)", "argument count");
    failure("epoch(1)", "argument count");
    evaluationSuccess("assert(millis()==0 and epoch()==-1)", ScriptEvent{0,0,0,true,0,-1});
    evaluationSuccess("assert(millis()==math.maxinteger)", ScriptEvent{0,0,0,true,UINT64_MAX,0});
    success("assert(millis()==0 and epoch()==0)");

    state = {};
    evaluationSuccess("state.hits = (state.hits or 0) + 1; "
                      "state.flag = event.pressed; state.kind = 'note'; "
                      "state.channel = event.channel; if event.pressed and event.note == 64 "
                      "then press('SHIFT') else release() end",
                      ScriptEvent{3, 64, 99, true});
    assert(state.count == 4);
    assert(findState(state, "hits")->kind == ScriptValueKind::Number &&
           findState(state, "hits")->numberValue == 1);
    assert(findState(state, "flag")->booleanValue);
    assert(std::strcmp(findState(state, "kind")->stringValue, "note") == 0);
    assert(findState(state, "channel")->numberValue == 3);
    assert(plan.count == 1 && plan.actions[0].kind == ScriptKind::Press);
    evaluationSuccess("state.hits = state.hits + 1; "
                      "if event.channel == 3 and event.note == 64 and event.velocity == 99 "
                      "and not event.pressed then tap('A') end",
                      ScriptEvent{3, 64, 99, false});
    assert(findState(state, "hits")->numberValue == 2);
    assert(plan.count == 1 && plan.actions[0].kind == ScriptKind::Tap);
    evaluationFailure("state.hits = 100; tap('A'); state = nil", "state must remain a table");
    assert(findState(state, "hits")->numberValue == 2);
    evaluationFailure("state.bad = {}; tap('A')", "state values");
    evaluationFailure("state[1] = 'x'", "state keys");
    evaluationFailure("state[''] = true", "state keys");
    evaluationFailure(("state['" + std::string(32, 'x') + "'] = true").c_str(), "state keys");
    evaluationFailure(("state.long = '" + std::string(128, 'x') + "'").c_str(), "at most 127");
    evaluationFailure("state.nan = 0/0", "finite");
    evaluationFailure("state.f = function() end", "state values");
    evaluationFailure("for i=1,33 do state['k'..i] = true end", "entry limit");
    evaluationFailure("state.flag = not state.flag; wait(-1)", "0..60000");
    assert(state.count == 4 && findState(state, "flag")->booleanValue);
    evaluationFailure("state = false", "state must remain a table");

    ScriptEvent invalidEvent{16, 0, 0, true};
    ScriptState stateBefore = state;
    assert(!scriptEvaluate("tap('A')", invalidEvent, state, plan, error, sizeof(error)));
    assert(std::strstr(error, "event values") && plan.count == 0);
    assert(std::memcmp(&stateBefore, &state, sizeof(state)) == 0);
    ScriptState invalidState{};
    invalidState.count = SCRIPT_STATE_ENTRIES_MAX + 1;
    assert(!scriptEvaluate("", defaultEvent, invalidState, plan, error, sizeof(error)));
    assert(std::strstr(error, "state is invalid") && plan.count == 0);
    invalidState = {};
    invalidState.count = 1;
    std::strcpy(invalidState.entries[0].key, "number");
    invalidState.entries[0].kind = ScriptValueKind::Number;
    invalidState.entries[0].numberValue = 7;
    assert(scriptEvaluate("assert(state.number==7 and math.type(state.number)=='float')",
                              defaultEvent, invalidState, plan, error, sizeof(error)));
    invalidState.entries[0].numberIsInteger = true;
    invalidState.entries[0].integerValue = 8;
    assert(!scriptEvaluate("", defaultEvent, invalidState, plan, error, sizeof(error)));
    assert(std::strstr(error, "state is invalid") && plan.count == 0);

    assert(!scriptCompile("while true do end", plan, nullptr, 100));
    char tiny[2] = {'!', '!'};
    assert(!scriptCompile("wait(-1)", plan, tiny, sizeof(tiny)));
    assert(tiny[0] && tiny[1] == '\0');
    char untouched = '!';
    assert(!scriptCompile("wait(-1)", plan, &untouched, 0));
    assert(untouched == '!');
    for (unsigned i = 0; i < 30; ++i) {
        failure("local s='x'; for i=1,20 do s=s..s end", "memory limit");
        failure("while true do end", "instruction limit");
        success("tap('CTRL+A')");
        assert(plan.count == 1);
    }
    std::puts("Script compiler tests passed");
}
