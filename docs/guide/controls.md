# Virtual controls

The **Controls** page provides buttons, sliders, and knobs that execute actions
on your Pi without a MIDI controller. The same controls appear on the local
touchscreen, with shared pages, positions, and sizes.

## Creating and arranging controls

Choose **Add control**, then select its kind, action, target, and name.
Available targets include sounds, effect parameters and bypass, routing volumes,
scripts, global actions, and saved scenes.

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

Sliders adjust horizontally; knobs adjust with a vertical drag or the arrow
keys. Home/End select the minimum/maximum. Sliders and knobs retain their latest
runtime value. Volume controls cover the same **0-200% gain** range as MIDI
volume mappings; effect parameters use normalized percentages.

Direct script buttons use the script's `run` hook. Copied note mappings send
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
