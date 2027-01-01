# TODO

Roadmap for future audiox development.

Maybe replace this with using github issues eventually, this works for now since it is a solo project.

## Bugs
- [x] Desktop companion custom routes seem to somehow get stale (maybe pipewire names changing after host is rebooted or something)

# Features
- [x] Built-in looper effect with MIDI pedal controls
- [x] Multi-controller midi (ability to assign modes to different midi devices, mainly normal, the soundboard/mapping structure, and then the piano/keyboard mode for only synths/sampling)
- [x] UI for compiling DSP, when saving routing show a nice progress bar or loading popup while the compilation happens.
- [x] Better effect control ui (mostly remove the effects page, make it mainly for managing plugins)
  - [x] Make it so each effect instead of having the funky sliders inside the graph, they just have a single button that opens up a dedicated control panel for that effect, that shows all of the controls, and instead of midi mapping being a separate dropdown, it is right next to the control it maps to. and there is a dropdown for light coloring only.
- [x] Mappable virtual buttons, like midi mappings, they can also be buttons or knobs/sliders, and they can map to anything (effect parameters, toggles, and also scripts). These have their own dedicated page in the webui, and also can be put on the framebufferui/touchscreen. The button sizes and layout can be changed on the webui and fbui, and the fbui can have multiple pages like the soundboard. Features to easily copy a midi mapping into a virtual button mapping, as well as a "move" feature that will add a virtual button and remove the midi mapping (which should work with effects, toggles, and scripts)
- [ ] Support Bluetooth phone calls, routing call audio and microphone through AudioX and providing answer/end controls on the phone, WebUI, and Lua.
- [ ] Support a dedicated USB keyboard connected directly to the Pi as a controller for every MIDI-mappable action, including soundboard playback, effects, scenes, and scripts.
  - [ ] Translate keyboard input into the shared controller-event/mapping system so keyboard and MIDI bindings use the same mapping controls, without duplicate map buttons or parallel action implementations.
  - [ ] Handle key press/release, held keys, repeat suppression, and disconnect cleanup so actions cannot remain stuck.
- [ ] Option in config to use raspi AUX port as an output source (for people without an audio interface, since custom hardware is still WIP)
- [ ] Add desktop companion keyboard shortcuts that trigger actions on the Pi through an API.
  - [ ] Expose controller-event injection through the same shared mapping/action system as local keyboards and MIDI, with release cleanup on connection loss.
  - [ ] Allow scripts to trigger desktop actions and respond to desktop shortcut events.
- [ ] Feature toggles (hierarchical on/off controls for pages, features, and sub-features, with runtime shutdown when disabled for performance and simplicity).
  - [ ] Add a central, persisted feature toggle config (e.g., on Config or a dedicated Features panel) backed by an API, with safe defaults and backup support.
  - [ ] Hide disabled feature pages/tabs and sub-feature controls in the WebUI (and redirect away if the active page is disabled).
  - [ ] Stop background threads, polling, MIDI/event processing, and UI updates for disabled features so disabling a feature actually saves CPU/RAM (keep Config/System always accessible as recovery pages).
  - [ ] Support parent/child hierarchies where sub-features are only shown and active when their parent feature is enabled. Initial toggle tree:
    - [ ] **Routing**: graph editor (or Easy Mode tracks), scenes, mixer/helper nodes, live meters/spectrum
    - [ ] **Effects**: built-in effects, custom `.axm` plugins, built-in synths (Harp, Piano, Primitive, FM, SoundFont), Looper
    - [ ] **Volume**: dedicated volume page
    - [ ] **Soundboard**: WAV playback, MIDI clip playback, grid layout, hold/trigger modes
    - [ ] **Controls**: virtual buttons/knobs/sliders on WebUI and framebuffer/touchscreen
    - [ ] **MIDI**: device modes (Normal / Synth & Keyboard), global actions, sampler & instruments, lighting/LED feedback, microtonal tuning (EDO / Just Intonation / Scala `.scl`), USB MIDI forwarding/passthrough & Passthrough Only mode
    - [ ] **Bluetooth**: A2DP source/sink, device pairing/discovery, media controls (future: phone calls)
    - [ ] **Scripts**: Lua script execution, MIDI/keyboard/button/activity hooks, USB keyboard macro output
    - [ ] **Desktop**: companion integration & auto-routing
    - [ ] **System extras**: telemetry, diagnostics/logs, fan curve controls, update checks
  - [ ] Make disabling a feature clean up active state gracefully (e.g., stop soundboard playback, release held MIDI notes, disconnect/silence streams) and handle dependencies clearly (e.g., MIDI-dependent sub-features).
- [ ] Easy Mode (simplified first-launch experience built on top of feature toggles and auto-routing).
  - [ ] Default new setups (fresh install / no existing config) to Easy Mode, with a clear toggle to switch between Easy Mode and full/advanced mode without losing saved settings.
  - [ ] Automatically enable a minimal beginner-friendly feature set via feature toggles (hiding advanced features like Scripts, MIDI, Controls, etc. until enabled).
  - [ ] Auto-configure two default routing tracks on first launch:
    - [ ] **Input track**: Microphone -> Computer (USB capture)
    - [ ] **Output track**: Computer (USB playback) -> Headphones
  - [ ] Replace the node graph in Easy Mode with a simple role-based device picker (choose which device is mic, headphones, etc.) and ordered linear effect-chain lists for each track.
  - [ ] Allow users to add new simple input -> output chains and group inputs/outputs (e.g., routing all Bluetooth inputs together into Headphones).
  - [ ] Compile Easy Mode tracks and groups into the existing routing graph under the hood so the audio engine stays unified and switching to the full routing graph remains seamless.

## Things that require extra licensing or budget
- [ ] Add Windows desktop companion support, including independent stereo virtual audio endpoints, native installation/signing, and hardware validation. (Needs licensing and LLC to get a proper Windows driver signed)
- [ ] Add macOS desktop companion support, native audio integration, packaging, and hardware validation. (I have no idea how to make a macos app or how the mac audio pipeline works)

- [ ] Hardware... (budget and licensing considerations may apply)
  - [ ] Big one, this is probably the first hardware milestone: Power supply for pi (so we don't rely on user having a 1.5A or higher USB port on their computer), and screen, as well as a 3d printed case containing the power regulation, screen, pi, and cooling fan.
  - [ ] Built-in audio interface taking advantage of Pi 5's improved I/O capabilities (or just reverting back to basic 2in/2out if a pi 4 is used), a bunch of 1/4in jacks or maybe mixed 1/4in and 3.5mm jacks for flexibility
  - [ ] Design modular synth modules.
  - [ ] IMPORTANT: Sell the hardware as an incomplete package without the Pi, just the custom PCBs for power, audio interface, and stuff. This allows us to bypass the FCC requirement because selling it integrated with the Pi could require bluetooth certification (maybe look into this further)


## Hardware TODO
- [ ] Make hole for pi 5 display (only pi 4 display has a cutout)
- [ ] Make cutout for pi 4 reverse ethernet layout to pi 5
- [ ] Move fan pin to hardware PWM so we don't use software PWM
- [x] AudioX HAT v1 on Pi 4: power, first stereo input/output pair, and HAT fan control verified on hardware. (RPM report not working)
- [ ] AudioX HAT v1 on Pi 5:
  - [x] From a cold boot, verify detection, recheck, and immediate activation after confirmation. Reboot and check that confirmation persists.
  - [x] Route and test each of the four stereo input/output pairs individually, then test all eight capture and eight playback channels together.
  - [ ] Verify the Pi 5 power button and HAT fan. Check that the HAT curve applies live, reports RPM, and leaves the built-in fan header unchanged.

## Hardware stuff

Design a spec for a modular synth type thing. It will be like a mini-eurorack, using 3.5mm jacks instead of 1/4 inch jacks, and it will be designed to be good, but budget friendly (single pcb for a module and some 3d printed parts). Basically everything will be CV, since you don't want to have to reach through cables to get to a knob. and there will be simple modules that is just an array of knobs and CV outputs. Eventually I might even make haptic software-controlled knobs, so that when a value is changed via software, the knob will move to that position. I could even use brushless and an absolute encoder so that the knob's boundaries and click positions are completely software controlled. This would allow for a lot of flexibility, and would be a really cool feature. But that is a long way off, and I will probably just make simple modules with knobs and CV outputs for now.

Figure out a connector so that modules can click together and transmit power. This will NOT transmit data, because it is all patch cables.

I don't think I could do a grid because that would create ground loops, so I will have to make rows, and then have a special power supply module and side connector module that goes in a column and spreads power to all modules.

This is meant to be compatible with sitting on a desk (horizontal) OR vertical (like eurorack). Each module will have a 3D printed case. The modules click together with some type of power connector, and maybe even some mechanical connectors to increase stability. The spec for a single module is going to be tiny, but if more space is needed, it can just be a double module, or a triple module, etc.

I will probably not start with the module containing the pi because it will be the most advanced one. Probably start with power supply and a basic mixer or something to test out the spec (will probably need revision).
