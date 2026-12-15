# Virtual controls

The **Controls** page provides buttons, sliders, knobs, and audio meters
without a MIDI controller. The same controls appear on the local
touchscreen, with shared pages, positions, and sizes.

## Creating and arranging controls

Choose **Add control**, then select its kind, action, target, and name.
Available targets include sounds, effect parameters and bypass, routing volumes,
scripts, global actions, and saved scenes.

Choose **Meter** as the kind or action to display a routing device or effect's
channel peaks. Enter `all` to follow all available channels, or select individual
channels and ranges such as `1,3-4`. Channels are numbered from 1, with up to 16
per source. Meters are read-only and use the same -60 to 0 dBFS scale as the
volume page. If the source disappears or selected channels are no longer
available, the meter shows **Unavailable** until they return.

The surface supports up to **64 controls** across **eight pages**, using a
**12-column by 8-row grid**. Choose a page, column, row, width, and height in the
editor. Positions in the WebUI editor start at 1; sizes are measured in cells.
Controls cannot overlap or extend outside the grid.

Choose **Edit layout** to drag controls. Select a control while editing to
change its name, target, size, or page, or delete it. Editing does not trigger
the control. On the touchscreen, open **Controls**, choose **Edit**, and use
the **X/Y**, **W/H**, and **Pg** buttons to position, resize, and move the selected
control between pages. Create controls and assign targets in the WebUI.
See [Display and touch](./display) for local navigation.

Layouts and mappings are saved on the Pi in its MIDI map and included in
configuration backups. Saving on either interface updates the shared layout.

## Copying and moving MIDI mappings

Under **Copy or move a MIDI mapping**, filter and select one exact binding.
Effect parameters, bypass notes, volume CCs, sound mappings, global actions, and
script mappings are supported.

- **Copy** opens an editor for a new control and keeps the MIDI binding.
- **Move** opens an editor for a new control and removes only the selected
  binding when you save. Other bindings sharing the note or CC are retained.
- Canceling without saving changes nothing.

Moving a script keeps the script definition and disables its original MIDI
binding. A virtual control points to the action directly; it does not depend
on that MIDI binding remaining present.

If a source binding changes while the editor is open, refresh and select it
again. Failed saves are reported explicitly; inspect device logs before
retrying a Move that reports a persistence error.

## Playing controls

Buttons act on press and release. Toggles and scene recalls run on press only;
effect-parameter and volume buttons return to their minimum on release.
Sound buttons respect their per-sound Play/Hold mode and sampler selection.

Effect-toggle buttons and the sampler, sustain, and passthrough toggle buttons
show their target's live state: green with **ON** when enabled, grey with
**OFF** when bypassed or disabled, on both the WebUI and the touchscreen.
Enable **Invert ON/OFF indicator** in the control editor when the button's
label describes the opposite state, for example a bypass toggle labeled
"Mute". This changes only the indicator, not what the button does.

Script (MIDI emulation / Run) buttons emulate the LED of a MIDI pad. They show the script's idle or
pressed velocity, the value set by `light()` while the script runs, and any
Note On, Note Off, or CC message the script sends with `midi.*`. Note and CC
buttons use their own channel and number. Run buttons use the script's MIDI
note. Velocity 0 means off. Values 1–127 cycle through 12 colors: red,
orange, yellow, lime, green, teal, cyan, blue, indigo, purple, magenta, and
white. For example, 1 is red, 5 is green, and 13 is red again. The newest
message or light change takes priority. A light set with `midi.note_on` stays
on after the script ends until the script sends a Note Off or another value. Scripts that have a
virtual control can use `light()` and `midi.*` without a connected controller.
If a controller is connected, it receives the messages too.

For a script-controlled appearance instead, choose **Script button** as the
action, select a script, and enter its button key. This is separate from the
**Script (MIDI emulation / Run)** action: it sends control press/release events,
not MIDI or Run events. The script can set the label, status, color, and enabled
state on both screens. Buttons sharing a script and key share their appearance.
See the [Lua API](../lua/api#control-surface-buttons) and the
[Bluetooth button example](../lua/cookbook#bluetooth-connect-disconnect-button).

Sliders adjust horizontally; rotary knobs adjust with a vertical drag or the
arrow keys. Home/End select the minimum/maximum. Sliders show a filled track
and handle; knobs show a circular sweep and pointer in both the WebUI and the
touchscreen. Both display the actual effect parameter value, not a normalized
percentage: for example, a gain effect's Level ranges from **0 to 4**, with
unity gain shown as **1**. Sliders and knobs retain their latest runtime value.
Volume controls cover the same **0-200% gain** range as MIDI volume mappings;
script controls show **0-127 CC**. Controls still send normalized values
internally; their mapping and gesture behavior are unchanged.

On the touchscreen, releasing a slider or knob keeps its final dragged value.
Button labels are centered and automatically grow with the button size, while
small buttons keep the standard font. Long labels shrink or truncate to fit;
toggle buttons leave space below the label for their centered ON/OFF indicator.

Script (MIDI emulation / Run) buttons configured for Run use the script's
`run` hook. Copied note mappings send
`note_on`/`note_off` to that script alone, retaining its original channel and
number. Script sliders and knobs send `cc` events. The matching hook must exist.
As with other WebUI script actions, MIDI passthrough-only mode pauses scripts.

Release buttons before changing page or editing. The browser also releases
held buttons on cancellation, navigation, loss of focus, and connection loss.
Abandoned presses have a **1.5-second runtime lease**. Another screen cannot
take over the same held button. An unavailable target is disabled; enter edit
mode to choose another target.

Ordinary knob/slider values are live controls, like MIDI, rather than a saved
preset. Use [Scenes](../scenes) when you want to store effect and volume settings.
