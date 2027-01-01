# MIDI controllers and USB passthrough

AudioX opens connected raw-MIDI controllers for soundboard pads, global actions,
effect bypass, volume/effect CC control, and script triggers. The controller
must appear as a compatible ALSA raw-MIDI device. Proprietary drivers or LED
protocols may not be supported.

AudioX discovers multiple controllers automatically. Under **MIDI > MIDI Devices**,
assign each device:

- **Normal** (default): existing soundboard/actions/scripts/CC mappings and the
  configured sampler keyboard channel.
- **Synth / Keyboard**: all channels play the selected sampler sound or active
  instrument, regardless of Keyboard Enabled. Soundboard/actions/scripts and
  volume/effect CC mappings are not triggered by this device. CC, pitch bend
  and Program Change go to the instrument; sample playback remains one-shot.

Assignments persist in the MIDI map and backups. Device identity uses its
hardware connection path and raw-MIDI port, not the changing ALSA card number.
Keep identical keyboards on their assigned USB ports; moving a device to another
port may require reassigning it. Sample and instrument selection remain shared
between keyboards. The first Normal controller is the LED/Lua MIDI-output target.
GET `/api/midi/devices` lists connected devices; POST accepts `id_hex=...&mode=normal`
or `mode=keyboard`.

When USB MIDI is enabled and a computer is connected, **USB computer** also
appears in this list. Its saved mode defaults to Normal. Set it to Synth /
Keyboard to play the selected instrument or sampler from the computer; Normal
uses the same mappings and channel-based keyboard controls as a controller.
Changing the mode takes effect immediately. Computer input is not echoed back to
the computer, and is never the controller LED/Lua MIDI-output target.

## What goes on each page?

| Task | Page |
| --- | --- |
| Bind a sound to a pad | [Soundboard](./soundboard), Edit mode |
| Map Stop All, Sampler Toggle, or Passthrough Only | MIDI, Actions |
| Set sampler keyboard channel/root | MIDI, Sampler |
| Set global controller colors and Dim lights | MIDI, Lighting |
| Bind a knob to a volume | [Volume](./volume) |
| Map a parameter, bypass note, or effect LED | [Effects](./effects) |
| Bind a named automation to a channel/note | [Scripts](./macros) |
| Copy or move a binding to a virtual button, slider, or knob | [Controls](./controls) |
| Expose USB MIDI or keyboard to the computer | [Config](./config) |

Connecting a MIDI controller does not automatically forward it to a host computer.
Local mappings work independently of USB MIDI passthrough.

## Notes, channels, and learning

Note numbers and CC numbers use **0-127**. The channel fields in AudioX use
**0-15**; a controller that calls its first channel "1" corresponds to AudioX
channel **0**.

Soundboard, Stop All, Sampler Toggle, and effect bypass mappings are note-number-based.
Passthrough Only uses both channel and note, captured together by Assign MIDI.
Volume and effect parameter mappings are CC-number-based. These mappings are
not channel-isolated in the same way that scripts and the sampler keyboard are.

When assigning a pad or knob, first click the relevant **Assign** or **Learn**
control, then move the hardware control. The WebUI snapshots the latest event
before waiting so an old press is not intentionally reused. Check the resulting
number, and cancel learning before using unrelated controls.

For scripts, learning fills **both** channel and note; you still need **Save Script**
to store the edited definition. Ordinary sound/action assignment saves when the
new note is captured.

## Global actions

Under **MIDI > Actions**:

1. Choose **Assign MIDI** beside **Stop All** or **Sampler Toggle**.
2. Press the desired pad.
3. Verify the displayed note.
4. Choose **Clear** to remove that assignment later.

**Stop All** stops all soundboard voices. It does not mute all routed audio.
Put it on an easy-to-reach pad when performing.

**Sampler Toggle** toggles a runtime selection mode. While selection mode is on,
pressing a sound-mapped pad selects that sound for pitched keyboard playback
instead of playing it normally. It is not a MIDI recording function.

**Passthrough Only** temporarily disables local MIDI actions and pauses all
scripts, including timer and lifecycle hooks. It clears note-based lighting
on all 16 channels, cancels pending scripts and held keyboard/media keys,
and releases held soundboard playback. Existing one-shot clips and routed
audio continue playing.

Enable USB MIDI passthrough in Config (Unmapped or All) and restart first.
Then use **Enable Passthrough Only**, or **Assign MIDI** beside Passthrough Only
and press a pad. While active, controller messages on every channel are forwarded
to the USB host except that toggle's note messages. Normal-mode computer input
is ignored except for the toggle, and is never echoed. The toggle has priority over
sampler, scene, effect, soundboard and script bindings, even in All mode.
Only the learned channel and note toggle this mode; the same note on a different
channel is forwarded normally while the mode is active. Channels are shown as
0-15. Older passthrough bindings without a channel default to channel 0;
use Assign MIDI again to capture the desired button's channel.
Press it again, or choose **Restore MIDI Controls**, to restore normal control
and lighting. The binding is saved; the active mode resets at process restart.
Controller reconnects retain the mode and clear lighting again. Exit the mode
before learning other bindings. Synth / Keyboard devices continue playing locally
and forward all messages, including the toggle note, while this mode is active.

## Play a sound at different pitches

1. Upload a short clip and map it to a soundboard pad.
2. Assign a separate pad to **Sampler Toggle**.
3. Under **Sampler**, enable **Keyboard Enabled**, choose a keyboard channel,
   set the root note, and choose **Save**.
4. Press the Sampler Toggle pad to enter selection mode.
5. Press the sound's mapped pad to select it.
6. Play notes on the configured keyboard channel.
7. Toggle selection mode off when you want ordinary sound-pad playback again.

The root note plays at the original rate. Notes above and below it change the
playback ratio by semitone intervals. This changes pitch and duration together;
it is sample-rate-style pitch playback, not time-stretched sampling.

Pitched notes start one-shot playback. Note-off does not implement a sustained
polyphonic sampler envelope. The selected sound and selection-mode flag are
runtime state; do not rely on them surviving restart.

::: tip Reserve separate channels and notes
Once a sample is selected, note-on messages on the enabled sampler keyboard
channel take priority over ordinary sound/action/effect-toggle handling.
Use a different channel for pads and the sampler keyboard, and avoid putting
Stop All or Sampler Toggle on notes intercepted by the keyboard. Scripts are
matched separately and can still be queued by their own bindings.
:::

Disabling **Keyboard Enabled** disables the pitched keyboard path, not MIDI
input generally. **Reload** reads the saved sampler configuration.

## MIDI instruments and synthesizers

AudioX reads MIDI devices on a dedicated real-time input thread. Notes,
sustain, controllers, pitch bend and Program Change from devices in **Keyboard** mode go from
that thread straight to the active instrument's audio thread through shared
memory, so they do not wait for screen drawing, web requests or other control
work. Mappings, lights, scripts and passthrough are still handled by the
control loop, which wakes as soon as input arrives. Audio buffer settings are
unchanged. If the input thread cannot start, AudioX logs a warning and reads
MIDI on the control loop instead.

**Modulation (CC1)** is sent to synths as a regular MIDI controller message.
Each synth can use it or ignore it. **Channel Volume (CC7)** on the keyboard
path sets the active instrument's level from mute (0) to full (127), even
for notes already sounding. The level is shared across instrument switches
for the current AudioX session and does not change saved effect gains. It
scales only the generated sound for built-in synths, or the output of an
active third-party instrument plugin. It does not change sampler volume.
In Normal mode, use the enabled **Keyboard Channel**; in **Synth / Keyboard**
mode, any channel can set the level. Note that CC7 is captured locally on the
keyboard channel even while the sampler is active (so it does not pass through
to the USB host in `unmapped` mode), while leaving sampler volume unchanged.

Built-in synthesizers (**Harp Synth** and **Piano Synth (WIP)**) and MIDI-capable
`.axm` plugins (`midi=1`) can hook into the same configured **Keyboard Channel**
as the sampler:

- In its **Open controls** dialog, any MIDI-capable effect exposes **Keyboard MIDI** (`Instrument (Toggle)`, `Always Follow`, or `Off`).
- In **Instrument (Toggle)** mode (the default for synths), mapping a pad under **Instrument Toggle** lets you switch the keyboard channel to that synth with one button press, disabling any previously active synth. Pressing that synth's pad again or pressing **Sampler Toggle** disables all synths and switches the keyboard back to the soundboard sampler.
- In **Always Follow** mode, an effect receives keyboard-channel MIDI alongside
  the active instrument/sampler, preserving Normal mode's existing behavior.
- In **Controller (All Channels)** mode, an effect receives MIDI notes, CCs, pitch bend, and Program Change
  from all Normal controller channels and Synth / Keyboard devices, alongside
  whichever instrument or sampler is active. Passthrough Only suppresses Normal
  devices' local MIDI hooks.

## Global tuning

Use the **Tuning** card on the **MIDI** page to set the global pitch system for all built-in synthesizers, external MIDI plugins (translated via nearest key and pitch bend), and pitched sampler playback. Built-in synths receive resolved frequencies (Hz) rather than raw MIDI note numbers.

- **Equal Division (EDO)**: 1–999 equal divisions per octave (default `12`), with quick preset suggestions (`12`, `19`, `24`, `31`, `53`).
- **Just Intonation**: built-in 12-note presets — **5-Limit (Ptolemaic)**, **Pythagorean (3-Limit)**, **7-Limit (Septimal)**, **Quarter-Comma Meantone**, and **Harmonic Series (16–32)**.
- **Custom Scala (`.scl`)**: upload a `.scl` file supporting comments (`!`), description, 1–128 degrees, cents, rational ratios (`num/den`), integer ratios (`num/1`), and non-octave equaves (such as tritave scales). WebUI uploads are hex-encoded and limited to ~24 KiB; raw API uploads accept up to 48 KiB.
- **Root MIDI Note & Reference Frequency**: anchor degree `0` (`1/1`) to any MIDI note (`0`–`127`, default `69` / A4) and frequency (`20`–`2000` Hz, default `440`).
- **SoundFont percussion**: MIDI channel 9 preserves standard GM percussion key mapping instead of applying microtonal retuning.
- **Mid-note tuning changes**: active notes are tracked per node so changing tuning while holding keys still releases cleanly without stuck notes.

Tuning settings persist in `config/midi_map.txt` and are included in backups.

## Looper pedal effect

Add the built-in **Looper** from **Routing > Add > effects**, then route the source
through it. No plugin installation is required. It is an audio effect, not a
synthesizer, and never appears in the sampler's instrument selector.
Its MIDI hook defaults to **Controller (All Channels)**.
Scenes preserve this MIDI hook setting and the looper's parameter mappings.
Saved `plugin_looper` instances load as built-in loopers, retaining their IDs and
mappings. If its old package is installed, it can be removed from Plugins.

The default MIDI notes are **60** (record/play/overdub), **61** (stop), and
**62** (clear), on any channel. Change **Pedal MIDI Note**, **Stop MIDI Note**,
and **Clear MIDI Note** in the effect dialog to match your controller. Each press
must be followed by note-off (or note-on with velocity zero). Alternatively, use
the effect parameter **MIDI Learn** controls to map momentary CCs to **Record /
Play / Overdub**, **Stop**, and **Clear**: send 127 on press and 0 on release.
Avoid assigning these notes to other soundboard/actions unless both should fire.

Press the pedal to record live input, press again to play the loop, again to
overdub, and again to return to playback. Stop preserves the recording; pressing
the pedal resumes it from the start. Clear erases it. Each instance records up
to **60 seconds**, then automatically plays; live input stays audible throughout.
Overdub Feedback controls retained audio, and Loop Level controls playback.
The effect dialog provides the same three buttons, without a plugin iframe. Loops are held in memory, not
saved in scenes or across reload/restart; disabling or resetting an effect can
clear its history. Recording uses about 22 MiB per stereo instance at 48 kHz.

## Controller lighting

AudioX sends note-on messages back to the selected controller. The global
**MIDI Channel** chooses the LED output channel. Velocities are controller-specific
color/state values:

- **0** means off.
- **Mapped** is an assigned sound pad while idle.
- **Playing** is a running clip, or the active held pad.
- **Stop All** is the global stop-action pad.

Choose **Save Lighting** to store the values, and **Refresh LEDs** to resend
the current desired state. Some controllers need a particular mode or channel
before incoming notes affect LEDs; check the controller's own documentation.
AudioX does not translate velocity values into named RGB colors.

Advanced clients can set per-sound lighting overrides through the
[HTTP interface](./reference#soundboard-and-midi). There is no dedicated
per-sound color editor on the current soundboard cards.

Effect LEDs use their own enabled/bypassed configuration. MIDI-bound scripts have
idle and pressed colors, and Lua can temporarily override its bound pad.
The resulting LED precedence is sound state, then global action, then effect
bypass, then a valid MIDI-bound script on the same note. Avoid overlapping notes
if you need an unambiguous indication.

**Dim lights** temporarily blanks all controller LEDs without stopping MIDI
control or audio. **Restore lights** restores the computed colors. Dimming is
not saved or included in backups and resets at reboot; reconnecting the
controller or refreshing LEDs does not silently undim it.

## Forward MIDI to a USB host

In **Config**, set **USB MIDI Passthrough**:

| Mode | Result |
| --- | --- |
| Disabled | No USB MIDI gadget function |
| Unmapped messages only | Forward controller messages that AudioX does not claim as local mappings |
| All messages, including mapped | Forward local-control messages too; one press can affect both AudioX and the host |

Choose **Save Config**, then **System > Restart Device** (recommended).
**Reload Config** is unreliable: it disconnects all USB gadget functions,
including networking, and can cause instability requiring a reboot.

Controller forwarding goes **to the USB host**, including Synth / Keyboard
devices. Their messages are forwarded in both Unmapped and All modes, even while
they play a local instrument or sampler. In the other direction, the USB computer
can control AudioX or play its instruments as described above; received messages
are not echoed back to the computer or sent to controller LEDs.
Lua's `midi.*` functions send to the **controller**, not this host endpoint.

Start with **Unmapped** to avoid a pad triggering a sound both locally and in
host software. The reserved sampler channel is treated as mapped while enabled.
Messages are queued nonblockingly; overload/disconnection cleanup is best effort,
not a guarantee that a disconnected host receives every final note-off.

## Troubleshooting

- **Waiting for MIDI device:** check the data cable, power, USB host connection,
  controller compatibility, and logs. A charge-only cable cannot carry MIDI.
- **The wrong pad triggers:** verify zero-based channels for scripts/sampler,
  and remember ordinary note/CC mappings are not channel-specific.
- **A pad does two things:** check scripts as well as sound/action/effect mappings,
  and check whether passthrough is set to All.
- **No LED response:** verify the controller's note-driven LED protocol and output
  channel, choose Refresh LEDs, and check Dim lights.
- **The host sees no MIDI device:** enable passthrough and apply Config; merely
  connecting a controller to the Pi is not sufficient.

For automation, continue to [Scripts](./macros) and the [Lua reference](/lua/api).
