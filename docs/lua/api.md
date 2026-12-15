# Lua API reference

Scripts use Lua 5.4 syntax in a restricted environment. The API is intentionally
small: there is no arbitrary filesystem, shell, network, dynamic loading, or unrestricted
device access. `_G`, `_VERSION`, metatables, pattern matching, module loading,
coroutines, `io`, `os`, `debug`, and `package` are not exposed. Each function
below is available globally unless shown under
`math`, `string`, `table`, `sound`, `midi`, `effects`, `volume`, `meters`, `config`,
`settings`, `system`, `bluetooth`, `script_config`, `storage`, `ui`, or `control`.
Unless shown as complete callback scripts, examples below are handler-body
snippets: put them inside `hook("run", function(event) ... end)` or another
event callback, not at top level.

## Trigger and state

| Name | Description |
| --- | --- |
| `event.type` | `note_on`, `note_off`, `cc`, `sound_start`, `sound_finish`, `device_connect`, `device_disconnect`, `run`, `boot`, `timer`, `config_change`, `ui`, `bluetooth_change`, `bluetooth_connect`, `bluetooth_disconnect`, `bluetooth_media_key`, `desktop_default_change`, `control`, or `control_refresh`. |
| `event.source` | `"web"`, `"midi"`, `"audio"`, `"device"`, `"system"`, `"bluetooth"`, `"desktop"`, or `"control"`; all hooks use the same bounded queue. |
| `event.channel` | Triggering MIDI channel, `0`–`15`. |
| `event.note` | Triggering note, `0`–`127`. |
| `event.velocity` | MIDI velocity/value, `0`–`127`; zero for audio/device hooks. |
| `event.pressed` | True for press/start/connect and Web Run; false for release/CC/finish/disconnect. Bluetooth media keys supply both press and release. |
| `event.cc`, `event.value` | MIDI controller number and value; `value` mirrors velocity for notes. |
| `event.sound`, `event.device` | Sound basename or selected controller device path; `device` is the Bluetooth MAC address for Bluetooth hooks, or the stable sink name for `desktop_default_change`. Empty when inapplicable. |
| `event.available`, `event.initial` | For `desktop_default_change`, whether a sink snapshot is available and whether it is the first available snapshot after connection or recovery. |
| `event.desktop_session` | For `desktop_default_change`, the companion session that generated the event. |
| `event.key` | Option/button key for `config_change`, `ui`, `control`, and `control_refresh`, or media-key name for `bluetooth_media_key`; empty otherwise. |
| `event.control_id` | Shared layout control ID for `control` and `control_refresh`; zero otherwise. |
| `state` | Persistent flat table for this mapping; see [events and state](/lua/events-and-state). |

## Callback registration

`hook(eventName, callback)` registers a script's event handlers. Event names
are the `event.type` values above; the second argument must be a Lua
function. Register up to 32 handlers at top level. Matching functions receive
the fresh event table as their sole argument and run in registration order.
Multiple handlers for the same event are supported; return values are ignored.

Setup reruns on each event; ordinary globals, locals and closures do **not**
persist. Use `state` explicitly inside callbacks to remember scalar values.
State and event are unavailable during registration. Device actions, configuration
I/O and clock snapshots are callback-only. Registration is inspected in a
bounded sandbox at save time to derive subscriptions, without invoking handlers.
Register unconditionally, not inside handlers or based on changing values.
Setup and all matching handlers share instruction/memory/action budgets.
Any evaluation error discards the event's entire plan and state changes.

The Web Run button invokes `hook("run", callback)` only. Without a run hook it
is disabled and the Run API rejects execution.
See [callback examples and lifetime rules](/lua/events-and-state#register-callbacks-in-one-script).

### Startup and utility hooks

- `hook("device_active", "routing_id", callback)`: after startup stabilization,
  polls the node's published peaks at most every 100 ms. Runs while any channel
  exceeds the engine noise floor (`0.001` linear amplitude, about -60 dBFS),
  then once with `event.active=false` when activity stops or the node disappears.
  Active ticks supply `event.active=true`; `event.device` is the routing ID,
  `event.source` is `"system"`, and `event.pressed` mirrors activity.
  Nodes with outputs monitor their outputs; sinks monitor inputs. It is not a
  connection event or an audio/sample-accurate detector. Short bursts between
  polls may be missed. Avoid monitoring the very branch your script mutes.
  Up to eight distinct IDs per script, within the existing 32-handler limit.
  Pending ticks coalesce to the latest activity state per script/device; missed
  ticks are not replayed, and inactive transitions retry if the queue is full.
  Coalesced events retain their original queue-time clock values. Unknown IDs
  remain inactive until a matching node is present.
  Saving requires acknowledging a high-CPU warning (`activity_ack=1` for HTTP
  clients). Repeated Lua evaluation can compete with audio even though all
  polling and Lua execution stay off the audio thread. Keep callbacks small.

- `boot`: once after the main runtime has been ready for **60 seconds**, using
  the same healthy-startup interval as OS update recovery. Fires on ordinary
  boots too, without needing a trial update. A watchdog runtime restart starts
  a new interval; scripts saved after dispatch do not retroactively receive it.
- `timer`: once per second after startup stabilizes. Pending timer events for
  the same script coalesce; missed intervals are not replayed. This is a
  control-loop timer, not an audio/sample-accurate clock.
- `bluetooth_change`: Bluetooth adapter, discovery, pairing, device, or
  connection status changed. Read `bluetooth.devices()` for the latest snapshot.
- `bluetooth_connect`, `bluetooth_disconnect`: a Bluetooth audio connection
  appeared or disappeared. `event.device` is its uppercase MAC address and
  `event.pressed` is true on connect. Already-connected devices generate a
  connect event after startup stabilizes or scripts change. These hooks sample
  status and cannot observe a connection that starts and ends between polls.
- `bluetooth_media_key`: a paired Classic Bluetooth device sent an AVRCP
  pass-through media key. `event.key` is `play`, `pause`, `stop`, `next`,
  `previous`, `rewind`, `fast_forward`, `volume_up`, `volume_down`, `mute`,
  `record`, or `eject`. `event.device` is its uppercase colon-separated MAC
  address; `event.pressed` distinguishes press from release. MIDI fields are
  zero. Unlike boot/timer hooks, this is available before startup stabilizes.
  A bounded 64-event Bluetooth queue feeds the normal script queue; overflow
  drops events and is logged. These hooks do not automatically change playback
  or volume. See the [keyboard bridge example](./cookbook#bluetooth-media-keys-to-computer-keyboard).
- `desktop_default_change`: the companion reports an initial, changed, or
  unavailable default playback sink. `event.source` is `"desktop"`;
  `event.available` is false when unavailable, otherwise `event.device` is the
  stable sink name. `event.initial` marks the first available snapshot or
  recovery. Companion-side polling is approximately once per second, so
  intermediate changes may be missed. Events are dispatched after startup
  stabilizes. Successful script-initiated sets do not generate this hook;
  WebUI and external changes do. Use `event.device` for the event's value:
  `desktop.default_sink()` can already contain a newer snapshot.
- `config_change`: a WebUI option was persisted; `event.key` names it and
  `event.value` is its typed value. Script-side `script_config.set()` does not
  retrigger this hook, avoiding feedback loops.
- `ui`: a registered WebUI button was pressed; `event.key` identifies it and
  `event.value` is nil.

No MIDI binding is needed for these hooks. All use the existing bounded action
queue and evaluation limits; successful HTTP requests confirm queuing, not
callback completion.

## Control surface buttons

Select **Script button** in the Controls editor, choose the script, and enter a
key of 1–23 ASCII letters, digits, underscores, or hyphens. The script must
register `hook("control", function(event) ... end)`. That callback receives
`event.key`, `event.control_id`, and `event.pressed` for both press and release
on the browser or touchscreen. It does not emit MIDI or call `run`. Press and
release use the existing bounded button lease and queue; cancellation, script
edits, or MIDI passthrough-only mode can interrupt queued work.

`hook("control_refresh", function(event) ... end)` is optional. It runs once
when a matching button is added and approximately once per second thereafter,
including before the normal 60-second startup interval. Refreshes are coalesced
and deferred under load; keep callbacks short and use them for display rather
than repeated device changes. They run even when the Controls page is hidden.

`control.set(key, {label = "...", status = "...", color = "#RRGGBB",
enabled = true})` queues a complete appearance for this script's buttons with
that key. Each field is optional: an empty or omitted label uses the saved
button name, status defaults to empty, color to `#234456`, and enabled to true.
Label and status are each at most 63 UTF-8 bytes with no control characters.
Disabled buttons cannot be pressed but remain editable. Use a refresh or other
event to re-enable them. A call before a matching button exists has no effect.
Appearance is runtime-only and resets on script edits/restarts; refresh
reconstructs it. Existing MIDI-emulated script controls are unaffected.

```lua callbacks
hook("control_refresh", function(event)
    control.set(event.key, {status = "Ready", color = "#1f704b"})
end)
hook("control", function(event)
    if event.pressed then log("Pressed " .. event.key) end
end)
```

See the [Bluetooth connect/disconnect example](./cookbook#bluetooth-connect-disconnect-button).

## Script-owned configuration and WebUI

| Call | Description |
| --- | --- |
| `script_config.get(key[, default])` | Read this script's saved scalar option; missing keys return the supplied default or nil. |
| `script_config.set(key, value)` | Queue a persistent boolean, finite number, or string; nil removes the key. |
| `ui.option(key, descriptor)` | Declare a native WebUI option at top level. Descriptor fields: `label`, `type`, `default`, optional numeric `min` and `max`. Types: `"boolean"`, `"number"`, `"int"`, `"float"`, `"string"`, `"enum"`, `"device"`, `"host-device"`, `"bt-device"`. |
| `ui.button(key, label)` | Declare a native WebUI button at top level; handled by `hook("ui", ...)`. |

Up to 16 controls and 32 saved scalar keys per script. Keys are bounded to 31
bytes; strings to 127 bytes. Declared options validate both Lua and HTTP writes
against their type/range. Defaults are used when no saved value exists and are
not automatically written to flash. `script_config.get(key)` uses a declared
option's default when unset; an explicit fallback overrides that default.
Register declarations unconditionally,
alongside hooks; read/write saved options inside callbacks.

`int` values and bounds must be integers within JavaScript's safe integer
range (±9,007,199,254,740,991). `float` and the existing `number` type accept
finite numbers. An `enum` requires a `choices` array of 1–16 distinct,
nonempty strings of at most 63 bytes; its default and saved value must be one
of those choices:

```lua callbacks
ui.option("mode", {label="Mode", type="enum", default="normal",
                   choices={"normal", "quiet"}})
hook("run", function() log("Run") end)
```

`device` lists AudioX routing devices and stores their routing ID. `bt-device`
lists paired Bluetooth devices and stores their MAC address. `host-device`
uses the connected companion's PipeWire inventory and stores the stable node
name; it is available on Linux. Use an empty string as the default for an
initially unselected device. A previously selected but unavailable device is
preserved and shown as unavailable.

Controls appear beside the saved script on **Scripts**, not arbitrary pages.
Labels and values are rendered as text; scripts cannot inject HTML, JavaScript,
CSS, or external resources. Editing an option persists it before queuing
`config_change`. These settings do not require official-device write permission.
Script identity, not display name or MIDI binding, owns the stored data.

## Script-owned files

| Call | Description |
| --- | --- |
| `storage.list()` | List this script's custom file basenames. |
| `storage.read(name)` | Read a custom file; nil if missing. |
| `storage.write(name, data)` | Queue an atomic, flushed custom-file replacement. |
| `storage.remove(name)` | Queue deletion of a custom file. |

Custom files can contain arbitrary bytes, including NUL. Limits are **32 files**,
**4,096 bytes per file**, and **65,536 bytes total per script**, including its
reserved options store. Basenames are at most 63 ASCII bytes (`A–Z`, `a–z`,
digits, `_`, `-`, `.`); leading dots and `..` are rejected. Reads/listing share
a 32-call per-event limit and see earlier queued file changes from that event.
Option reads also see earlier queued option changes.

Storage is confined to `/audiox/config/scripts/<stable-script-id>/` on the persistent
partition. Only flat, validated basenames are accepted: no absolute paths,
directory traversal, symlinks, hard links, or access to another script.
The options store is reserved and cannot be accessed through the file API.
**Official device configuration and Bluetooth credentials are never exposed
through this directory**; use `settings`, `effects`, `volume`, `bluetooth`,
or the allowlisted `config` API instead.

Custom files and options survive reboot and source/name edits. Removing a
script retains its data; newly allocated script IDs do not reuse stored
directories. Configuration backups include both script definitions and this
script-owned storage.
Writes share the per-event action/payload budgets and occur only after successful
evaluation. An execution failure does not undo earlier actions. Avoid writing
on every timer, CC, or sound event to limit flash wear and control-loop stalls.

## Structured device settings

`settings.get()` returns an active-configuration table. `settings.set(key, value)`
queues a validated update of one field, preserving the other supported fields:

| Key | Value |
| --- | --- |
| `usb_sample_rate` | Integer 8000–192000; descriptors only, not DSP engine retuning. |
| `usb_playback_channels`, `usb_capture_channels` | Integer 1–16. |
| `usb_sample_size` | Integer 1–4 bytes. |
| `keyboard_macros` | Boolean. |
| `soundboard_mode` | `"play"` or `"hold"`. |
| `framebuffer_view` | `"meters"` or `"soundboard"`. |
| `midi_passthrough` | `"off"`, `"unmapped"`, or `"all"`. |

Writes require **Allow device management/configuration writes**. Unlike the
Config page's staged USB editor, these update active persistent configuration.
USB descriptor changes need a gadget reload or reboot; they do not apply
silently during the callback. Runtime-only effects/volume actions remain
preferable for live control.

## System and Bluetooth utilities

| Call | Description |
| --- | --- |
| `system.restart()` | Queue a flushed whole-device reboot; requires device-management permission. |
| `system.logs([source[, limit]])` | Read recent `"stdout"` (default) or `"stderr"` lines as text; default 32, maximum 128 lines, bounded output. |
| `bluetooth.devices()` | Snapshot with `ready`, `scanning`, `pairing`, `message`, and a `devices` array. Entries contain `address`, `name`, `paired`, `auto_connect`, `connected`, `connecting`, `audio_source`, and `audio_sink`; no pairing keys. |
| `bluetooth.scan()` | Queue discovery. |
| `bluetooth.pair(address)` | Queue pairing of a discovered device. |
| `bluetooth.connect(address)` | Queue connection. |
| `bluetooth.disconnect([address])` | Queue disconnection; omitted address disconnects all audio links. |
| `bluetooth.unpair(address)` | Queue removal of pairing. |
| `bluetooth.auto_connect(address, enabled)` | Persist a boolean auto-connect preference. |
| `bluetooth.media_key(address, key)` | Queue an AVRCP key press and release for a connected paired device. Keys are `play`, `pause`, `stop`, `record`, `rewind`, `fast_forward`, `next`, `previous`, `eject`, `volume_up`, `volume_down`, and `mute`. |

Bluetooth mutations require device-management permission and use the existing
worker request APIs. Busy/unavailable requests fail explicitly; request
acceptance does not imply connection/pairing completion. Wait for
`bluetooth_change` and inspect the snapshot rather than issuing several
concurrent requests. Media-key actions require an active AVRCP channel; a
full queue or disconnected device fails the script. Remote rejection, timeout,
or disconnect after queuing is reported in device logs, not synchronously to
the script. Disconnects can prevent delivery of the release packet.
Logs/settings/Bluetooth reads are callback-only and
bounded; unavailable resources raise Lua errors.

## Persistent configuration

| Call | Description |
| --- | --- |
| `config.list()` | Array of six allowed file names. |
| `config.read(name)` | Read a regular, non-symlink UTF-8/raw text file, up to 65,536 bytes, with no NUL bytes. Missing or invalid files raise an error. |
| `config.lines(name)` | Read the same file as a dense line array, without LF/CRLF terminators. At most 1,024 lines, 4,096 bytes per line; empty files yield an empty array. |
| `config.write(name, text)` | Queue a complete file replacement, up to 4,096 bytes, without NUL or non-whitespace control characters. Requires saved write permission. |

Allowed names are `config.txt`, `config.staging.txt`, `routing.txt`,
`midi_map.txt`, `fx_params.txt`, and `volumes.txt`. Paths and arbitrary files
are rejected. Bluetooth pairing storage is excluded because it contains credentials.

Reads happen during evaluation and are limited to four file reads per trigger
(`read` and `lines` combined). Different reads are not a transactional snapshot.
Use `config.lines` to process large files with the bounded string helpers:
the ordinary string-operation limit remains 4,096 bytes.

The editor warns before saving scripts referencing device-management APIs, including read-only
scripts and comments. **Allow device management/configuration writes** explicitly requests
permission for dynamically accessed APIs. Every permission-granting save
requires confirmation; cancellation sends no request. The device persists that
permission with the script and rejects writes without it, even through aliases.

Writes execute only after successful evaluation, alongside other queued actions.
Payloads share an 8,192-byte per-plan buffer, including one NUL terminator per
write. An evaluation failure discards all pending writes. Each successful write
is an atomic, flushed replacement; multiple files/actions are **not** one
transaction, and an execution failure does not undo earlier successful actions.

These are raw text edits, **not format-validated settings changes**. Back up
first, preserve the documented file format, and reload/restart the relevant
subsystem afterwards. Some subsystems periodically reload their files.
Files with an unsupported or invalid existing schema marker cannot be overwritten.
These allowlisted names resolve inside `/audiox/config/`. Script definitions
are stored separately in `scripts.txt`, which is not exposed by this API.
Avoid writes on every CC or sound event: filesystem sync can stall the control
loop and repeated writes wear flash storage. Use runtime `effects`/`volume`
actions when persistence is unnecessary.

## Keyboard, timing, and logging

| Call | Description |
| --- | --- |
| `tap(keys)` | Tap a chord or one consumer media key and release it. Examples: `tap("CTRL+A")`, `tap("MEDIA_PLAY_PAUSE")`. |
| `press(keys)` | Replace the currently held chord or media key. Modifier-only ordinary chords are allowed. |
| `release()` | Release all keys held by the script. |
| `type(text, interval_ms)` | Type supported US-ASCII text. The interval defaults to 50 ms. |
| `wait(ms)` | Add a playback delay, `0`–`60000` ms. |
| `light(level)` | Temporarily set the bound pad light, `0`–`127`. Requires an enabled MIDI binding and the selected connected controller, including for web Run; no binding is an explicit runtime error. |
| `millis()` | Monotonic milliseconds captured at the original trigger. |
| `epoch()` | Unix seconds captured at the original trigger; the device clock may be unset. |
| `log(message)` | Queue a string as a device diagnostic message, at most 255 bytes and no NUL. |

Keyboard specifics and playback behavior are in
[keyboard and lighting](/lua/keyboard-and-lighting).

## MIDI output

MIDI output goes to the connected MIDI controller, not to the USB host. Output
is bounded and nonblocking; unavailable or invalid output is reported as an
error. Raw messages must be complete valid MIDI short messages and use valid
7-bit data bytes.

| Call | Description |
| --- | --- |
| `midi.send(status[, data1[, data2]])` | Send a complete short MIDI message. Supply exactly the data bytes required by its status. |
| `midi.note_on(channel, note, velocity)` | Send a channel note-on. |
| `midi.note_off(channel, note, velocity)` | Send a channel note-off; velocity defaults to `0`. |
| `midi.cc(channel, controller, value)` | Send a Control Change. |
| `midi.program(channel, program)` | Send a Program Change. |

Channel values are `0`–`15`; note, controller, program, velocity, and data
values are 7-bit (`0`–`127`). Note-on velocity zero has the standard MIDI
meaning of note-off. `midi.note_on()` does not schedule a note-off in the
script; pair it with `midi.note_off()`. See
[MIDI and soundboard](/lua/midi-and-soundboard) for safe timing examples.

Raw `midi.send()` supports channel messages (`0x80`–`0xEF`), the defined
system-common statuses `0xF1`, `0xF2`, `0xF3`, `0xF6`, and the supported
real-time statuses `0xF8`, `0xFA`–`0xFC`, `0xFE`, and `0xFF`. Supply exactly
the status-specific number of data bytes. Each data byte must be `0`–`127`;
SysEx and unsupported statuses are rejected.

## Soundboard

| Call | Description |
| --- | --- |
| `sound.play(basename, pitch)` | Play an AudioX sound by its basename, optionally changing pitch. Pitch defaults to `1.0` and must be `0.25`–`4.0`. |
| `sound.stop_all()` | Stop all sounds started by the soundboard. |

The sound name is a single preloaded basename, not a path; names containing
`..`, slashes, backslashes, controls, or NUL are rejected. The basename is
limited to 159 bytes. Upload and refresh the sound library in AudioX before
using a new sound; the trigger does not scan storage. See
[MIDI and soundboard](/lua/midi-and-soundboard).

## Effects and volume

### Desktop playback status

`desktop.media_status()` returns the latest companion snapshot: `playing`,
`paused`, `stopped`, `none`, `error`, or `unavailable` (disconnected or
unsupported). `desktop.is_playing()` returns true if any player is playing,
false for paused, stopped, or no players, and raises an error when status is
unavailable or the query failed. Both calls are callback-only. Linux requires
`playerctl`; updates arrive approximately every five seconds. Status is a
snapshot at script evaluation, not a synchronous desktop query.

### Desktop stream routing

`desktop.route(stream_id, sink_id)` queues an experimental Linux `pactl`
stream move. IDs are unsigned 32-bit numbers from `pactl list short
sink-inputs` and `pactl list short sinks`; they may change as devices and
streams reconnect. This requires the device-management permission and a
connected companion advertising `route_stream`. Only one request can be
pending; another request fails the script.

The call queues work asynchronously, not confirmation that routing succeeded.
Failures and timeouts are reported in the device logs. On disconnect or
termination the companion attempts to restore streams it moved, unless they
have since been moved elsewhere. Restoration is best-effort, including when
streams disappear or the audio server restarts. Automatic app matching,
persisted routing rules, and stereo-pair selection are not yet available. The
Desktop page also provides automatic app matching and stereo-pair selection.

### Desktop default playback device

`desktop.default_sink()` returns the latest stable sink name, or `nil` and a
diagnostic error if it is unavailable (disconnected, unsupported, waiting for
a snapshot, or unreadable on the host).
`desktop.default_sink_status()` returns the same error when unavailable, or a
snapshot table with `name`, `session` (a connection-specific integer), and
`pending` (whether a default-sink request is in flight). The three fields are
captured together; the result can become stale after evaluation.
`desktop.set_default_sink(name)` queues an asynchronous change and requires
device-management permission. It accepts a stable nonnumeric sink name, not a
transient numeric ID. Linux requires a connected companion advertising
`default_sink` and either `pactl` or both `wpctl` and `pw-dump`; Windows and
macOS are not supported. The companion
checks that the sink exists and verifies the result. A queued call is not a
success acknowledgment: failures and timeouts are logged. Only one request is
in flight; script actions wait for a pending request, subject to the normal
macro timeout. Other requests may be rejected while one is pending. A queued
script action is bound to the desktop session observed during evaluation (or
the session that generated a desktop-default event) and fails rather than
changing a replacement desktop.

### Meter readings

`meters.get(id[, channel])` reads a routing node's published linear peak meter.
Channel indices are zero-based (`0` by default, at most `15`) and must exist
on that node. Use exact routing IDs, not display names. Unknown IDs, invalid
channels, unavailable audio, and nonfinite readings raise a script error.
Reads are callback-only and limited to 32 per event. Every callback in an event
uses the same captured meter snapshot; it does not observe queued volume changes.
Nodes with outputs expose output peaks; nodes without outputs expose input peaks.
Readings are linear sample amplitudes (not percentages or dB, and may exceed 1).
They are latest published block peaks, not sample-accurate or an atomic snapshot
of all audio channels. A known offline node may read zero.
Lua and meter snapshot capture remain on the control thread.

The existing `timer` hook fires once per second, so meter-driven scripts can
perform slow automatic mixing or coarse ducking, not fast sidechain compression.
Do not use `wait()` as a polling loop: it delays actions, not Lua execution.

| Call | Description |
| --- | --- |
| `effects.enable(id, enabled)` | Enable/disable an existing effect; `enabled` must be a boolean. |
| `effects.toggle(id)` | Toggle an existing effect's enabled state. |
| `effects.set(id, parameter, value)` | Set an existing effect parameter to a finite number in its actual range, not a normalized value. Unknown IDs/parameters and out-of-range values are runtime errors shown in the script list. |
| `volume.set(id, percent)` | Set an existing routing thing's gain to `0`–`100` percent: `0` is mute, `100` is unity (`gain = 1`). |
| `volume.adjust(id, delta)` | Adjust by `-100`–`100` percentage points, clamping the result to `0`–`100`. |

Effect targets must already exist and be connected into the intended audio path.
Find IDs and parameter metadata with `GET /api/effects`; use `fx_N` IDs, not
display labels. `effects.enable(id, false)` bypasses an ordinary effect.
For **Cut**, enabled means **muted** and disabled means **passing**.
`effects.toggle` flips that enabled flag, so the same function also toggles a
Cut mute.

`effects.set` changes a numeric parameter, not the effect type or its routes.
Built-in type names are `gain`, `distortion`, `pitch`, `reverb`, `gate`, `cut`,
`compressor`, `limiter`, `eq`, `multiband`, `noise_reduction`, `advanced_eq`,
`bass_enhancer`, `crossfeed`, and `maximizer`.
The new effects use the same API; for example a Compressor supports
`threshold_db`, `ratio`, `attack_ms`, `release_ms`, `knee_db`, `makeup_db`, and
`mix`. EQ band controls use `low_hz`/`low_gain_db`, `mid_hz`/`mid_gain_db`, and
`high_hz`/`high_gain_db`, plus shared `q` and `output_gain`.
Advanced EQ uses `preamp_db`, `bands`, and `bandN_type`, `bandN_hz`,
`bandN_gain_db`, `bandN_q` for N = 1–32.
See [Effects](../guide/effects.md) for every range, default and latency caveat.
For example, with an existing Pitch effect whose ID is `fx_2`:

```lua
effects.enable("fx_2", true)
effects.set("fx_2", "semitones", 7)
effects.set("fx_2", "mix", 0.5)
```

Replace the example ID with your device's ID. The
[Effects guide](/guide/effects#effect-controls-and-defaults) lists all ranges,
and its [Lua section](/guide/effects#control-effects-from-lua) lists exact parameter
keys for every effect. For toggle and preset recipes, use the
[cookbook](/lua/cookbook#toggle-an-effect).

Use the exact routing thing `id` returned by `GET /api/audio/volumes`
(`{"volumes":[{"id":"…","name":"…","gain":0.8}]}`), not its display `name`.
IDs come from the current routing graph: for example `usb_gadget_out` or
`usb_gadget_in` when present, ALSA device IDs, and existing effect IDs such as
`fx_1`. Do not assume a generic `"master"`, `"input"` or `"output"` target.
Inspect the device's response before copying an ID into a script:

```sh
curl http://172.31.73.1/api/audio/volumes
```

For example, **only if `usb_gadget_in` appears in that response**:

```lua
volume.set("usb_gadget_in", 80)
volume.adjust("usb_gadget_in", -5)
```

Gain applies to a thing's outgoing routes. A final sink such as `usb_gadget_out`
does not attenuate its incoming signal using that gain; choose the source or
an intermediate processing node for audible level changes. See [Volume](/guide/volume).

The mixer allows gains up to `2`, but script volume controls cap at unity.
Percentages are not dB. Effect and volume actions are runtime-only; they do not
rewrite saved configuration and need no USB keyboard host or MIDI controller.
The Lua API does not change routing.

## Utility functions

| Call | Description |
| --- | --- |
| `value_type(value)` | Return the Lua value type name (`"nil"`, `"boolean"`, `"number"`, `"string"`, or `"table"`). The global `type(text[, interval])` queues keyboard text instead. |
| `clamp(value, min, max)` | Limit a finite number to the inclusive range; `min` must not exceed `max`. |
| `map(value, inMin, inMax, outMin, outMax)` | Linearly map a finite number between ranges; input endpoints must differ. Values outside the input range extrapolate. |
| `round(value, decimals)` | Round a finite number to the nearest value at the requested decimal places (half away from zero); `decimals` defaults to `0` and must be an integer from `-6` to `6`. |
| `choose(array)` | Return one randomly selected item from a dense array indexed `1` through `1024`. |

### Selected Lua libraries

The safe base functions are `assert`, `error`, `ipairs`, `pairs`, `next`,
`select`, `tonumber`, and `tostring`. The type-inspection function is
`value_type`, because `type(text[, interval])` queues keyboard text.

Available `string` helpers: `byte`, `char`, `len`, `lower`, `upper`, `sub`,
`rep`, `reverse`, and `format`. String method syntax such as
`("Hi"):upper()` is supported. Pattern searching is not available.

Available `table` helpers: `concat`, `insert`, `remove`, `move`, and `unpack`.

Available `math` helpers: `abs`, `acos`, `asin`, `atan`, `ceil`, `cos`, `deg`,
`exp`, `floor`, `fmod`, `log`, `max`, `min`, `modf`, `rad`, `sin`, `sqrt`,
`tan`, `tointeger`, `type`, and `ult`, plus `pi`, `huge`, `mininteger`,
`maxinteger`, `random`, and `randomseed`. The deterministic pseudorandom
generator is seeded for each evaluation as `millis() XOR (channel << 24) XOR
(note << 8) XOR velocity`. The seed resets on each evaluation.
`math.randomseed(integer)` overrides it within that evaluation.
`math.random()` returns a number from 0 inclusive to 1 exclusive;
`math.random(n)` returns an integer from 1 through `n`;
`math.random(low, high)` returns an integer in the inclusive range.
Randomness is deterministic, not cryptographically secure.
Math functions require finite numeric arguments; constants such as `math.huge`
can be compared, but passing infinity to a math function is rejected.

Library work is bounded. Strings are limited to 4,096 bytes, table and string
spans to 1,024 items, and one evaluation to 65,536 units of cumulative library
work. `string.format` accepts at most 16 format fields with width and precision
up to 256.

## Example

```lua
state.count = (state.count or 0) + 1
local note = 60 + (event.note % 12)
local pitch = map(event.velocity, 1, 127, 0.75, 1.5)

log("play " .. tostring(note) .. " (#" .. state.count .. ")")
sound.play("hit.wav", pitch)
midi.note_on(0, note, event.velocity)
wait(150)
midi.note_off(0, note)
```

The event values and pitch are captured during evaluation. `wait(150)` delays
the queued MIDI note-off during playback. MIDI messages share an ordered,
nonblocking controller-output queue; waits begin after pending bytes have been
delivered.

## Device and failure requirements

These are firmware automation scripts, not browser scripts or always-on
automation. Only keyboard action plans require **USB Keyboard** enabled and a
connected USB host. Light/MIDI plans require the selected controller connected.
Sound, effects, volume, timing and logging need neither device. Sounds must be loaded
into AudioX before triggering.

A Lua evaluation error is atomic: no actions or state updates from that
evaluation are applied. A playback failure (for example, an unavailable
preloaded sound or controller output) cancels other pending scripts and resets
state. Already-delivered actions cannot be undone. AudioX best-effort releases
macro-generated MIDI notes and sustain when a sequence completes or is
canceled, including on disconnect.
