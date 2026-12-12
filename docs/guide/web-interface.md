# Finding your way around AudioX

The AudioX WebUI is the control panel running **on your device**. Open it using
the address in [Getting started](./getting-started). This documentation site is
separate: reading a guide or an example here does not change your Pi.

Choose **Manual** under the device version in the WebUI header to open this
guide in a new tab without leaving your current
controls or discarding unsaved edits. The documentation is hosted online, so
your browser needs internet access to open it.

The device interface itself works without internet: its graph library and
fonts are shipped locally. The online manual and optional update checks still
need internet. For a local development preview, run
`npm ci --prefix web/embedded` and
`node web/embedded/build.js --target device --out out/web-device`, then serve
`out/web-device`. To try the interface without a device, open the
[Live Demo](https://axdsp.com/demo/), which runs the same interface on
simulated data, or build it locally with `make site-serve`.

The interface is designed for both a desktop browser and a phone or tablet.
On a narrow screen, scroll the navigation tabs horizontally to reach every page.
Only one page is visible at a time; switching pages does not stop audio.

Controls share a compact, studio-style appearance: consistent panels, inset
value fields, explicit primary/destructive buttons, and visible keyboard focus.
On touch devices, action controls have larger targets. Expand chevron sections
for secondary setup and reference information; errors and safety confirmations
remain visible. Effects parameter help is available from the **i** controls.

The Scripts page keeps the editor and save/run workflow prominent. Expand
**Device requirements**, **Lua API quick reference and execution limits**, or
**Pad lighting** when you need those details. Configuration-write permission
remains beside the editor.

## Page map

| Page | Use it for | Guide |
| --- | --- | --- |
| Routing | Connect audio channels, open effect controls, compile saved routing, and capture/recall setup scenes | [Routing](./routing), [Scenes](../scenes) |
| Bluetooth | Discover, pair, connect, disconnect, or forget audio devices | [Bluetooth](./bluetooth) |
| Effects | Manage plugins and open compact shortcuts to effect dialogs | [Effects](./effects) |
| Volume | Monitor per-channel meters, set node gain, and assign MIDI knobs | [Volume](./volume) |
| Soundboard | Upload, play, replace, order, and map short audio clips | [Soundboard](./soundboard) |
| Controls | Create buttons, sliders, and knobs with shared touchscreen pages; copy or move MIDI mappings | [Virtual controls](./controls) |
| MIDI | Assign global actions, configure pitched sample playback, and set controller lights | [MIDI](./midi) |
| Scripts | Create named keyboard shortcuts or Lua automations; run them from the web or MIDI | [Scripts](./macros) |
| Config | Change USB gadget settings and back up or restore your setup | [Config and backups](./config) |
| System | Inspect device information and logs, restart, shut down, and install firmware | [System](./system) |
| Desktop | View companion status and manually move Linux audio streams | [Desktop](./desktop) |

## Virtual controls

The **Controls** page creates buttons, sliders, and knobs with shared touchscreen
pages and layouts. Assign actions directly or copy/move one exact MIDI binding.
See [Virtual controls](./controls) for editing, script hooks, and release safety.

## Understand what Save means

AudioX does not have a single global Save button.

- Drawn connections need **Save Routing**. Moving nodes and changing zoom are
  not the same as changing the saved signal path.
- **Config > Save Config** stages USB settings. Use **System > Restart Device**
  to apply them (recommended). **Reload Config** attempts a live USB reconnect
  but can cause instability or leave the system unresponsive until rebooted.
- Soundboard assignments, playback-mode changes, ordering, and the individual
  MIDI/effect mapping controls save through their own actions.
- A script's **Save Script** stores its definition. **Run** queues the saved
  version; it does not run unsaved editor text.
- Lua effect/volume actions, **Dim lights**, and a script's `state` are runtime
  state, not permanent settings.

See each page's guide before relying on a change to survive restart. Save all
pending editor changes before making a [configuration backup](./config#back-up-your-setup).

## Notifications and long-running actions

Popup notifications report successful operations, validation failures, and lost
connections. Read the notification instead of repeatedly clicking a disabled
control. Device polling warnings clear after the corresponding operation starts
succeeding; other errors may need dismissal or a corrected action.

Destructive actions such as deleting a sound, effect, script, or MIDI mapping ask
for confirmation before they are applied. If you have unsaved routing, USB
configuration, macro-editor, MIDI settings, or a staged sound upload, the
browser also asks before you close or reload the page. That browser warning is
generic, and its wording is controlled by the browser. Save or clear the pending
editor before leaving if you want to keep those changes.

Restart, shutdown, firmware installation, and backup restore use confirmation
dialogs. Read the operation name carefully: restoring a backup replaces your
saved setup, while firmware installation changes the software.

For operations that reboot, the loading dialog waits for a new device boot,
not just for the network to disappear and return. **Stop waiting** closes the
browser's wait; it does **not** cancel an update, restore, or reboot already
requested on the Pi. Reopen the device address when it is ready.

## A practical first session

1. Check **System** for the expected board and firmware version.
2. Upload one short clip on **Soundboard**, in **Edit** mode.
3. Use **Routing** to connect the soundboard source to your intended output.
4. Start with a low **Volume**, then return to Soundboard and test playback.
5. Add one effect and confirm its input and output are both connected.
6. Add MIDI mappings or a named script only after the basic audio path works.
7. Download a configuration backup once the setup is useful.

This order separates audio-path problems from controller and automation
problems. Use the [troubleshooting checklist](./troubleshooting) if any step fails.

## Browser and device requirements

The device serves its control interface over HTTP. Treat it as a trusted local
control connection, not a public website to expose to the internet. Several
interface assets are fetched from external CDNs, so some visual or routing
functionality may depend on the browser being able to fetch those assets.
See [networking](./networking) for connection details and offline limitations.

A touchscreen is optional. Its local UI is a smaller playback and monitoring
surface, not a replacement for every configuration page:
[Display and touch](./display).
