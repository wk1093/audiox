// Live Demo replacement for api.js. Implements the same AudioxApi gateway, but
// answers every /api/ request from an in-browser simulated AudioX device.
(function (root) {
  'use strict';

  const data = root.AudioxDemoData;
  const S = data.create();
  const startedAt = Date.now();
  const typeLabels = {
    gain: 'Gain', distortion: 'Distortion', pitch: 'Pitch Shift', reverb: 'Reverb', gate: 'Noise Gate',
    cut: 'Mute', compressor: 'Compressor', limiter: 'Limiter', eq: 'Parametric EQ',
    multiband: 'Multiband Compressor', noise_reduction: 'Noise Reduction',
    advanced_eq: 'Advanced EQ', bass_enhancer: 'Bass Enhancer', crossfeed: 'Crossfeed', maximizer: 'Maximizer',
    delay: 'Delay', looper: 'Looper', harp: 'Harp Synth', piano: 'Piano Synth (WIP)',
    primitive_synth: 'Primitive Synth', fm_synth: 'FM Synth', soundfont: 'SoundFont Synth',
  };

  // ---------------------------------------------------------------- helpers
  const clamp = (v, lo, hi) => Math.max(lo, Math.min(hi, v));
  const rand = (lo, hi) => lo + Math.random() * (hi - lo);
  const pick = (list) => list[Math.floor(Math.random() * list.length)];
  const dbToLin = (db) => 10 ** (db / 20);
  const linToDb = (v) => 20 * Math.log10(Math.max(v, 1e-6));
  const hex = (text) => Array.from(new TextEncoder().encode(text), (b) => b.toString(16).padStart(2, '0')).join('');
  const unhex = (h) => new TextDecoder().decode(Uint8Array.from(String(h || '').match(/../g) || [], (b) => parseInt(b, 16)));
  const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));
  const uptime = () => Math.max(0, Math.floor((Date.now() - S.bootAt) / 1000));

  function reply(body, status = 200, type) {
    const isJson = typeof body === 'object' && body !== null;
    return new Response(isJson ? `${JSON.stringify(body)}\n` : String(body ?? ''), {
      status,
      headers: { 'Content-Type': type || (isJson ? 'application/json; charset=utf-8' : 'text/plain; charset=utf-8') },
    });
  }
  const ok = (extra = {}) => reply({ ok: true, ...extra });
  const fail = (message, status = 400) => reply(`${message}\n`, status);

  async function bodyText(body) {
    if (body === undefined || body === null) return '';
    if (typeof body === 'string') return body;
    if (body instanceof URLSearchParams) return body.toString();
    if (body instanceof Blob) return body.text();
    if (body instanceof ArrayBuffer || ArrayBuffer.isView(body)) return new TextDecoder().decode(body);
    return String(body);
  }
  const bodySize = (body) => body?.size ?? body?.byteLength ?? String(body ?? '').length;
  const form = (text) => Object.fromEntries(new URLSearchParams(text));

  // ---------------------------------------------------------------- logs
  const logRows = [];
  let logId = 0;
  function log(tag, level, line, source = level === 'error' || level === 'warn' ? 'stderr' : 'stdout') {
    logRows.push({ id: String(++logId), source, level, line: `[${tag}] [${level.toUpperCase()}] ${line}`, truncated: false });
    if (logRows.length > 4000) logRows.splice(0, logRows.length - 4000);
  }
  [
    ['MAIN', 'info', `AudioX ${S.version} starting (board pi5, Raspberry Pi 5 Model B Rev 1.0)`],
    ['CONFIG', 'info', 'loaded /data/config.txt (8 keys)'],
    ['USB', 'info', 'configured gadget: UAC2 2ch/2ch 48000 Hz s16le + MIDI + HID keyboard'],
    ['AUDIO', 'info', 'scanning /dev/snd: 3 PCM devices'],
    ['AUDIO', 'info', 'capture stream opened alsa_usb-1235-8210-s3f9a1c2d7e4b6a80_dev0_in (2ch, 48000 Hz, MMAP period=128)'],
    ['AUDIO', 'info', 'playback stream opened alsa_usb-1235-8210-s3f9a1c2d7e4b6a80_dev0_out (2ch, 48000 Hz, MMAP period=128)'],
    ['AUDIO', 'info', 'playback stream opened alsa_vc4hdmi0_dev0_out (2ch, 48000 Hz, MMAP period=256)'],
    ['PLUGIN', 'info', 'loaded tape_echo 1.3.0 (6 parameters)'],
    ['AUDIO', 'info', 'routing graph ready: 15 things, 28 edges, 0 skipped'],
    ['SOUNDBOARD', 'info', `preloaded ${S.sounds.length} clips (31.4 MiB)`],
    ['MIDI', 'info', 'controller connected: Akai MPD218 (hw:4,0,0)'],
    ['BT', 'info', 'adapter hci0 ready (BlueZ-free stack, 1 link)'],
    ['BT', 'info', 'connected JBL Flip 6 (F8:5C:7D:12:A4:3B) A2DP sink, SBC 48000 Hz bitpool 53'],
    ['HTTP', 'info', 'listening on 0.0.0.0:80'],
    ['SCRIPT', 'info', 'compiled 3 scripts (6 hooks)'],
    ['AUDIO', 'warn', 'xrun on usb_gadget_out; raising period to 128 frames'],
    ['SCRIPT', 'info', 'Script 3 (Startup Volume): boot hook queued 1 action'],
    ['SYSTEM', 'info', 'fan curve active: 50/60/67/75 °C → PWM 75/125/175/250'],
  ].forEach(([tag, level, line]) => log(tag, level, line));

  // ---------------------------------------------------------------- routing model
  const routingHelpers = () => [...S.routingText.matchAll(/^node=(routing_helper(?:_[0-9]+)?)\s*$/gm)].map(match => match[1]);
  const effectNumber = (id) => Number(String(id).replace(/^fx_/, ''));
  const plugin = (type) => S.plugins.find((p) => p.id === type);
  const effectLabel = (fx) => fx.name || `${plugin(fx.type)?.name || typeLabels[fx.type] || 'Gain'} ${effectNumber(fx.id)}`;

  function specFor(type) {
    const p = plugin(type);
    if (p) return p.params.map((param) => [param.name, param.label, param.min, param.max, param.default, param]);
    return data.effectSpecs[type] || data.effectSpecs.gain;
  }
  function paramValue(fx, name) {
    const spec = specFor(fx.type).find(([n]) => n === name);
    return Number.isFinite(fx.params[name]) ? fx.params[name] : spec?.[4] ?? 0;
  }

  function bluetoothThings() {
    const out = [];
    for (const device of S.bluetooth) {
      if (!device.connected) continue;
      if (device.audio_source) out.push({ id: data.btThing(device.address, 'in'), name: `From ${device.name} (Bluetooth)`, inputs: 0, outputs: 2 });
      if (device.audio_sink) out.push({ id: data.btThing(device.address, 'out'), name: `To ${device.name} (Bluetooth)`, inputs: 2, outputs: 0 });
    }
    return out;
  }

  function things() {
    const list = [S.devices[0]];
    for (const id of routingHelpers()) list.push({ id, name: 'Audio Mixer', inputs: 2, outputs: 2 });
    for (const fx of S.effects) {
      const channels = fx.type === 'cut' ? clamp(Math.round(paramValue(fx, 'channels')), 1, 16) : 2;
      list.push({ id: fx.id, name: effectLabel(fx), inputs: channels, outputs: channels });
    }
    list.push(...S.devices.slice(1), ...bluetoothThings());
    return list;
  }

  function parsedEdges() {
    const byId = new Map(things().map((t) => [t.id, t]));
    const edges = [];
    let skipped = 0;
    for (const line of S.routingText.split(/\r?\n/)) {
      if (!line.startsWith('edge=')) continue;
      const [src, dst, sc, dc] = line.slice(5).split(',').map((s) => s.trim());
      const a = byId.get(src), b = byId.get(dst);
      const srcCh = Number(sc), dstCh = Number(dc);
      if (!a || !b || !(srcCh < a.outputs) || !(dstCh < b.inputs)) { skipped += 1; continue; }
      edges.push({ src, dst, srcCh, dstCh });
    }
    return { edges, skipped };
  }

  // ---------------------------------------------------------------- signal simulation
  const voices = [];
  const tails = new Map();
  let lastMeterAt = performance.now() / 1000;

  function sourceLevel(kind, t, ch) {
    return 0.45 * rawSourceLevel(kind, t, ch);
  }
  function rawSourceLevel(kind, t, ch) {
    const jitter = rand(0.85, 1.15);
    switch (kind) {
      case 'voice': case 'voice2': case 'podcast': {
        const o = kind === 'voice' ? 0 : kind === 'voice2' ? 17 : 41;
        const phrase = Math.sin(0.45 * t + o) + 0.6 * Math.sin(1.13 * t + 2 * o) + 0.35 * Math.sin(2.7 * t + o);
        if (phrase < 0.15) return rand(0.004, 0.012);
        const syllable = 0.55 + 0.45 * Math.abs(Math.sin(5.3 * t + o + ch));
        const scale = kind === 'podcast' ? 0.42 : kind === 'voice2' ? 0.5 : 0.62;
        return clamp(scale * syllable * Math.min(1, phrase) * jitter, 0, 1);
      }
      case 'guitar': {
        const beat = (t * 1.1) % 2;
        const strum = Math.exp(-2.2 * (beat % 1)) * (beat < 1 ? 1 : 0.7);
        const section = Math.sin(0.11 * t) > -0.35 ? 1 : 0.05;
        return clamp((0.08 + 0.55 * strum) * section * jitter, 0, 1);
      }
      case 'music': {
        const kick = Math.exp(-7 * ((t * 2) % 1));
        return clamp((0.32 + 0.22 * kick + 0.06 * Math.sin(0.3 * t)) * jitter * (ch ? 0.96 : 1), 0, 1);
      }
      default: return 0;
    }
  }

  function soundboardLevel(now) {
    for (let i = voices.length - 1; i >= 0; i -= 1) if (voices[i].end <= now) voices.splice(i, 1);
    return voices.reduce((sum, v) => {
      const age = (now - v.start) / 1000;
      return sum + 0.3 * Math.min(1, age * 12) * (0.75 + 0.25 * Math.exp(-age)) * rand(0.88, 1.08);
    }, 0);
  }

  function processEffect(fx, input, dt) {
    const p = (name) => paramValue(fx, name);
    if (fx.type === 'cut') return input.map(() => (fx.enabled ? 0 : null));
    if (!fx.enabled) return input.map(() => null);
    const tail = tails.get(fx.id) || input.map(() => 0);
    const out = input.map((x, ch) => {
      switch (fx.type) {
        case 'gain': return x * p('level');
        case 'distortion': return Math.tanh(x * p('input_gain') * (1 + p('drive'))) * 0.75 * p('output_gain');
        case 'pitch': return x * p('input_gain') * p('output_gain');
        case 'gate': return linToDb(x) < p('threshold_db') ? x * dbToLin(-p('range_db')) : x;
        case 'noise_reduction': return (linToDb(x) < p('noise_floor_db') + 12 ? x * dbToLin(-p('reduction_db')) : x) * p('output_gain');
        case 'eq': return x * p('output_gain') * dbToLin((p('low_gain_db') + p('mid_gain_db') + p('high_gain_db')) / 6);
        case 'limiter': return Math.min(x * p('input_gain'), dbToLin(p('ceiling_db')));
        case 'advanced_eq': return x * dbToLin(p('preamp_db'));
        case 'bass_enhancer': return x * (p('listen') ? 0.3 : 1 + 0.3 * dbToLin(p('amount_db'))) * p('output_gain');
        case 'crossfeed': return x * p('output_gain');
        case 'maximizer': return Math.min(x * dbToLin(p('ceiling_db') - p('threshold_db')), dbToLin(p('ceiling_db')));
        case 'compressor': case 'multiband': {
          const threshold = fx.type === 'compressor' ? p('threshold_db') : p('mid_threshold_db');
          const db = linToDb(x);
          const over = Math.max(0, db - threshold);
          return dbToLin(db - over + over / p('ratio') + p('makeup_db'));
        }
        case 'reverb': case 'tape_echo': {
          const feedback = p('feedback');
          const wet = fx.type === 'reverb' ? p('wet_mix') : p('mix');
          tail[ch] = Math.max(x, (tail[ch] || 0) * feedback ** (dt * 3));
          return (1 - wet) * x + wet * tail[ch];
        }
        default: return x;
      }
    });
    tails.set(fx.id, tail);
    return out;
  }

  function meters() {
    const nowS = performance.now() / 1000;
    const dt = clamp(nowS - lastMeterAt, 0.01, 1);
    lastMeterAt = nowS;
    const list = things();
    const { edges } = parsedEdges();
    const effects = new Map(S.effects.map((fx) => [fx.id, fx]));
    const out = new Map();
    const inputs = new Map(list.map((t) => [t.id, new Array(t.inputs).fill(0)]));
    for (const thing of list) {
      if (thing.inputs) continue;
      const kinds = S.signals[thing.id];
      const sb = thing.id === 'soundboard_out' ? soundboardLevel(Date.now()) : 0;
      out.set(thing.id, Array.from({ length: thing.outputs }, (_, ch) =>
        thing.id === 'soundboard_out' ? sb : kinds ? sourceLevel(kinds[ch] || kinds[0], nowS, ch) : 0));
    }
    // Relax the (acyclic) graph a few times; deep chains settle within the pass count.
    for (let pass = 0; pass < 12; pass += 1) {
      for (const level of inputs.values()) level.fill(0);
      for (const e of edges) {
        const source = out.get(e.src);
        if (!source) continue;
        // Uncorrelated signals add in power, not amplitude.
        inputs.get(e.dst)[e.dstCh] += ((source[e.srcCh] || 0) * (S.gains[e.src] ?? 1)) ** 2;
      }
      for (const level of inputs.values()) level.forEach((x, ch) => { level[ch] = Math.sqrt(x); });
      for (const thing of list) {
        if (!thing.inputs || !thing.outputs) continue;
        const input = inputs.get(thing.id);
        const fx = effects.get(thing.id);
        const processed = fx ? processEffect(fx, input, pass === 11 ? dt : 0) : input;
        out.set(thing.id, input.map((x, ch) => processed[ch] ?? x));
      }
    }
    return list.map((thing) => {
      const raw = thing.outputs ? out.get(thing.id) : inputs.get(thing.id);
      return { id: thing.id, levels: (raw || []).slice(0, 16).map((v) => Number(clamp(v || 0, 0, 1).toFixed(4))) };
    });
  }

  // ---------------------------------------------------------------- MIDI simulation
  const midi = { note: -1, velocity: 0, channel: 9, noteSeq: 0, cc: -1, ccValue: 0, ccSeq: 0 };
  const knobs = { 1: 64, 2: 90, 3: 92, 4: 101, 5: 127, 6: 48, 7: 41, 8: 88 };

  function playSound(name, now = Date.now()) {
    const sound = S.sounds.find((s) => s.name === name);
    if (!sound) return false;
    voices.push({ name, start: now, end: now + sound.seconds * 1000 });
    log('SOUNDBOARD', 'info', `play ${name} (${S.modes[name] || 'play'})`);
    return true;
  }

  function simulatePad() {
    const mapped = S.mappings.filter((m) => S.modes[m.sfx] !== 'hold');
    if (mapped.length) {
      const m = pick(mapped);
      midi.note = m.note;
      midi.velocity = Math.floor(rand(70, 127));
      midi.noteSeq += 1;
      playSound(m.sfx);
    }
    setTimeout(simulatePad, rand(9000, 16000));
  }
  function simulateKnob() {
    const cc = pick(Object.keys(knobs).map(Number));
    knobs[cc] = clamp(knobs[cc] + Math.round(rand(-9, 9)), 0, 127);
    midi.cc = cc;
    midi.ccValue = knobs[cc];
    midi.ccSeq += 1;
    setTimeout(simulateKnob, rand(2500, 6000));
  }
  setTimeout(simulatePad, 5000);
  setTimeout(simulateKnob, 3000);

  // ---------------------------------------------------------------- system telemetry
  const history = [];
  const runtimeId = String(Math.floor(rand(1e15, 9e15)));
  let historyId = 0;
  let xruns = 3;
  let cpuTicks = { total: 7_215_400_000, idle: 6_204_000_000 };
  let stress = { mode: 'idle', until: 0, workers: 0 };
  const monotonic = () => Math.round(performance.now()) + 9_000_000;

  function cpuNow() {
    const stressed = stress.mode !== 'idle' && Date.now() < stress.until;
    return clamp(16 + 5 * Math.sin(Date.now() / 47000) + rand(-3, 3) + (stressed ? 55 : 0), 2, 99);
  }
  const temperatureNow = () => 49 + 3 * Math.sin(Date.now() / 90000) + cpuNow() * 0.12 + rand(-0.4, 0.4);

  function seedHistory() {
    const now = monotonic();
    for (let i = 599; i >= 0; i -= 1) {
      const t = Date.now() - i * 1000;
      const cpu = clamp(16 + 5 * Math.sin(t / 47000) + rand(-3, 3) + (i > 260 && i < 290 ? 30 : 0), 2, 99);
      if (i === 275 || i === 274) xruns += 1;
      history.push({ id: ++historyId, now: now - i * 1000,
        temperature: Number((49 + 3 * Math.sin(t / 90000) + cpu * 0.12).toFixed(1)), cpu: Number(cpu.toFixed(1)), xruns: i < 275 ? xruns : xruns - 2 });
    }
  }
  seedHistory();
  setInterval(() => {
    if (stress.mode !== 'idle' && Date.now() >= stress.until) {
      log('SYSTEM', 'info', `stress test (${stress.mode}) finished`);
      stress = { mode: 'idle', until: 0, workers: 0 };
    }
    if (stress.mode === 'audio' && Math.random() < 0.5) {
      xruns += 1;
      log('AUDIO', 'warn', 'xrun on usb_gadget_out (audio thread overrun)');
    }
    const cpu = cpuNow();
    history.push({ id: ++historyId, now: monotonic(), temperature: Number(temperatureNow().toFixed(1)), cpu: Number(cpu.toFixed(1)), xruns });
    if (history.length > 600) history.shift();
    const delta = 400;
    cpuTicks = { total: cpuTicks.total + delta, idle: cpuTicks.idle + Math.round(delta * (1 - cpu / 100)) };
    if (Math.random() < 0.12) {
      log(...pick([
        ['HTTP', 'debug', 'GET /api/audio/meters 200 (1.1 KiB)'],
        ['MIDI', 'debug', `cc ${midi.cc} = ${midi.ccValue} (ch 10)`],
        ['AUDIO', 'info', 'adaptive buffer: holding 128 frames (no xruns in 60 s)'],
        ['BT', 'debug', 'JBL Flip 6: A2DP link quality 92%, rssi -54 dBm'],
        ['SCENE', 'debug', `active scene: ${S.scenes.find((s) => s.id === S.activeScene)?.name || 'none'}`],
        ['SYSTEM', 'debug', `cpu ${cpu.toFixed(1)}% temp ${temperatureNow().toFixed(1)} °C fan ${fanRpm()} RPM`],
      ]));
    }
  }, 1000);

  const fanRpm = () => Math.round(2950 + 300 * Math.sin(Date.now() / 30000) + rand(-60, 60));

  function systemInfo() {
    const totalStorage = 29_542_043_648;
    const reserved = 1_476_395_008;
    const used = 4_812_734_464 + S.sounds.length * 2_400_000;
    const curve = (c) => ({ status: 'available', temperatures_c: c.temperatures, speeds_pwm: c.speeds, hysteresis_c: c.hysteresis });
    const stressed = stress.mode !== 'idle' && Date.now() < stress.until;
    return {
      version: S.version,
      kernel: '6.12.34-v8-16k+ #1 SMP PREEMPT',
      board: 'pi5',
      model: 'Raspberry Pi 5 Model B Rev 1.0',
      hat: { detection: 'absent', confirmed: false, activation: 'inactive', checking: false,
        overlay_applied: false, fan: { pwm: null, rpm: null } },
      cpu_freq_mhz: stressed ? 2400 : Math.round(pick([1500, 1800, 2400])),
      cpu_count: 4,
      cpu_times: { total_ticks: cpuTicks.total, idle_ticks: cpuTicks.idle,
        capacity_ticks: cpuTicks.total, cpu_count: 4 },
      temperature_c: Number(temperatureNow().toFixed(1)),
      uptime_secs: uptime(),
      mem_total_mb: 8048,
      mem_avail_mb: Math.round(7310 + rand(-20, 20)),
      load1: Number((0.42 + cpuNow() / 60).toFixed(2)),
      ffmpeg: 'ffmpeg 7.1.1 (static, aarch64)',
      storage: { total_bytes: totalStorage, used_bytes: used, free_bytes: totalStorage - used - reserved, reserved_bytes: reserved },
      hardware: {
        undervoltage: { status: 'available', current: false, since_boot: false },
        throttling: { status: 'available', current: false, since_boot: false },
        soft_temperature_limit: { status: 'available', current: false, since_boot: false },
        thermal_throttling: { status: 'available', current: false, since_boot: false },
        fan: {
          module_status: 'available', device_status: 'available', driver_status: 'available',
          rpm_status: 'available', rpm: fanRpm(), cooling_status: 'available', cooling_state: 1, cooling_max_state: 4,
          pwm_status: 'available', pwm: 75, cooling_requested: true, stall_status: 'available', stall_warning: false,
          saved_curve: curve(S.fan), active_curve: curve(S.fan), saved_matches_active: true,
        },
      },
      audio_worker: { running: true, pid: 123, plugins_disabled: false,
        restarts: 0, consecutive_failures: 0, last_exit_status: 0 },
      audio_health: { xruns, warning_id: '0', warning_active: false },
      audio_buffer: {
        base_block_frames: 64, target_period_frames: 128, largest_period_frames: 256, largest_buffer_frames: 768,
        active_streams: 8, estimated_largest_buffer_ms: 16, level: 0, downshift_delay_ms: 60000, downshift_failures: 0,
        runtime_id: runtimeId, change_id: '0', increase_id: '0',
      },
      audio_stress_test: { available: true, mode: stressed ? stress.mode : 'idle',
        remaining_ms: stressed ? stress.until - Date.now() : 0, workers: stress.workers },
    };
  }

  // ---------------------------------------------------------------- JSON views
  const isMidiCapable = (fx) => fx.type === 'looper' || fx.type === 'harp' || fx.type === 'piano' ||
    fx.type === 'primitive_synth' || fx.type === 'fm_synth' || fx.type === 'soundfont' || !!plugin(fx.type)?.midi;
  function effectJson(fx) {
    const spec = specFor(fx.type);
    const meta = plugin(fx.type);
    const ccs = S.effectCc[fx.id] || {};
    const [enabledVel, bypassedVel] = S.effectLights[fx.id] || [0, 0];
    const midiCapable = isMidiCapable(fx);
    const midiHook = fx.midiHook ?? (fx.type === 'looper' ? 3 : midiCapable ? 1 : 0);
    const midiActive = fx.enabled && (midiHook === 2 || midiHook === 3 ||
      (midiHook === 1 && S.activeInstrument === fx.id));
    return {
      id: fx.id, name: effectLabel(fx), custom_name: fx.name || '', type: fx.type, enabled: fx.enabled,
      params: Object.fromEntries(spec.map(([name]) => [name, paramValue(fx, name)])),
      param_meta: spec.map(([name, label, min, max, def, extra]) => ({
        name, label, min, max, default: def,
        ...(extra ? { type: extra.type, unit: extra.unit, description: extra.description, step: extra.step, options: extra.options } : {}),
      })),
      ...(meta ? { text_controls: [] } : {}),
      midi: {
        toggle_note: S.effectToggle[fx.id] ?? -1,
        cc: Object.fromEntries(spec.map(([name]) => [name, ccs[name] ?? -1])),
        light: { enabled_vel: enabledVel, bypassed_vel: bypassedVel },
      },
      midi_capable: midiCapable,
      midi_hook: midiHook,
      midi_active: midiActive,
      ...(meta ? { plugin_ui: false, plugin_status: 'ready', plugin_error: '' } : {}),
    };
  }

  function bluetoothJson() {
    const devices = S.bluetooth.map((d) => {
      const out = d.connected && d.audio_sink, input = d.connected && d.audio_source;
      return {
        address: d.address, name: d.name, paired: !!d.paired, classic: true, connecting: !!d.connecting,
        connected: !!d.connected, streaming: !!d.connected, output_connected: !!out, output_streaming: !!out,
        input_connected: !!input, input_streaming: !!input, auto_connect: !!(d.paired && d.auto_connect),
        audio_source: !!d.audio_source, audio_sink: !!d.audio_sink,
      };
    });
    const any = (key) => devices.some((d) => d[key]);
    return {
      ok: true, ready: true, scanning: !!S.btScanning, pairing: !!S.btPairing, connecting: any('connecting'),
      connected: any('connected'), streaming: any('streaming'), output_connected: any('output_connected'),
      output_streaming: any('output_streaming'), input_connected: any('input_connected'),
      input_streaming: any('input_streaming'), max_connections: 2,
      message: S.btScanning ? 'Searching for nearby audio devices...' : '', devices,
    };
  }

  function scriptJson(script) {
    return {
      channel: script.channel, note: script.note, keys: '', id: script.id, midi_enabled: script.midi_enabled,
      name: script.name, event_mask: script.event_mask, hook_mode: true,
      config_write_allowed: script.config_write_allowed, idle_velocity: script.idle_velocity,
      pressed_velocity: script.pressed_velocity, script_hex: hex(script.script), runtime_error_hex: '', ui: script.ui || [],
    };
  }

  function streamsJson() {
    const stream = (id, capture, rate, period, mode = 'MMAP', xr = 0) =>
      ({ id, capture, active: true, rate, period_frames: period, buffer_frames: period * 3, mode, xruns: xr });
    const { SCARLETT } = data.ids;
    return [
      stream(`alsa_${SCARLETT}_dev0_in`, true, 48000, 128), stream(`alsa_${SCARLETT}_dev0_out`, false, 48000, 128),
      stream('alsa_vc4hdmi0_dev0_out', false, 48000, 256),
      stream('usb_gadget_in', true, 48000, 128, 'RW'), stream('usb_gadget_out', false, 48000, 128, 'RW', 1),
    ];
  }

  // ---------------------------------------------------------------- device lifecycle
  let offlineUntil = 0;
  function reboot(seconds = 4) {
    offlineUntil = Date.now() + seconds * 1000;
    S.bootAt = offlineUntil;
    voices.length = 0;
    log('MAIN', 'info', `AudioX ${S.version} starting (board pi5, Raspberry Pi 5 Model B Rev 1.0)`);
  }

  function setRoutingText(text) {
    S.routingText = text.endsWith('\n') ? text : `${text}\n`;
  }
  function dropEdgesFor(id) {
    setRoutingText(S.routingText.split('\n').filter((line) => {
      if (!line.startsWith('edge=')) return true;
      const [src, dst] = line.slice(5).split(',');
      return src !== id && dst !== id;
    }).join('\n'));
  }

  // ---------------------------------------------------------------- router
  const routes = [];
  const on = (method, pattern, handler) => routes.push({ method, pattern, handler });

  on('GET', '/api/version', () => reply(`${S.version}\n`));
  on('GET', '/api/telemetry', () => reply({ consent: 'disabled', pending: 0, capacity: 8640, interval_ms: 10000, error: '' }));
  on('GET', '/api/telemetry/batch', () => reply({}));
  on('POST', '/api/telemetry', () => reply({ error: 'Telemetry is disabled in the demo.' }, 403));
  on('POST', '/api/telemetry/ack', () => reply({ error: 'Telemetry is disabled in the demo.' }, 403));
  on('GET', '/api/system/info', () => reply(systemInfo()));
  on('GET', '/api/system/hat', () => fail('method not allowed', 405));
  const setHat = ({ body }) => {
    const confirmed = form(body).confirmed;
    if (confirmed !== '0' && confirmed !== '1') return fail('expected confirmed=0|1', 400);
    if (confirmed === '1') return fail('HAT signature was not detected. Recheck hardware first.', 409);
    return reply({ confirmed: false });
  };
  on('POST', '/api/system/hat', setHat);
  on('PUT', '/api/system/hat', setHat);
  on('POST', '/api/system/hat/recheck', () => reply({ checking: true }, 202));
  on('GET', '/api/system/hat/fan', () => fail('HAT fan control requires a confirmed HAT and a bound fan driver.', 409));
  on('PUT', '/api/system/hat/fan', () => fail('HAT fan control requires a confirmed HAT and a bound fan driver.', 409));
  on('GET', '/api/system/audio-worker', () => reply(systemInfo().audio_worker));
  on('POST', '/api/system/audio-worker', () => {
    voices.length = 0;
    log('AUDIO', 'info', 'Audio worker restarted; effect tails and playing sounds reset.');
    return reply({ ok: true, restart_requested: true }, 202);
  });
  on('GET', '/api/system/history', ({ query }) => {
    const limit = clamp(Number(query.get('limit')) || 600, 1, 1000);
    return reply({ runtime_id: runtimeId, sample_interval_ms: 1000, capacity: 600, retention_ms: 600000,
      now_ms: monotonic(), samples: history.slice(-limit) });
  });
  on('GET', '/api/system/audio-devices', () => reply({ detected: { devices: S.alsaDetected },
    sampled_at_ms: monotonic() - 300, stale: false, streams: streamsJson() }));
  on('GET', '/api/system/diagnostics', () => reply({ format: 'audiox-diagnostics-v1', system: systemInfo(),
    privacy: 'Raw log messages, device identifiers, configuration, pairing records, scripts and audio are omitted.',
    logs: ['stdout', 'stderr'].map((source) => ({ source, available: true, line_limit: 128, byte_limit: 65536,
      lines: logRows.filter((r) => r.source === source).slice(-128).length,
      errors: logRows.filter((r) => r.source === source && r.level === 'error').length,
      warnings: logRows.filter((r) => r.source === source && r.level === 'warn').length, xrun_messages: 1 })) }));
  on('GET', '/api/system/logs', ({ query }) => {
    const order = ['debug', 'info', 'warn', 'error'];
    const source = query.get('source') || 'both';
    const level = query.get('level') || 'all';
    const text = (query.get('text') || '').toLowerCase();
    const limit = clamp(Number(query.get('limit')) || 600, 1, 5000);
    const rows = logRows.filter((r) => (source === 'both' || r.source === source)
      && (level === 'all' || order.indexOf(r.level) >= order.indexOf(level))
      && (!text || r.line.toLowerCase().includes(text)));
    return reply({ rows: rows.slice(-limit), shown: Math.min(limit, rows.length), has_more: rows.length > limit,
      scan_limited: false, missing_sources: [] });
  });
  on('GET', '/api/system/boot-failure', () => reply('no boot failure\n', 404));
  on('GET', '/api/system/fan', () => reply(S.fan));
  on('PUT', '/api/system/fan', ({ body }) => {
    const f = form(body);
    const nums = (key) => [0, 1, 2, 3].map((i) => Number(f[`${key}${i}`] ?? f[key]?.split(',')[i]));
    const temperatures = nums('temperature'), speeds = nums('speed');
    if (temperatures.every(Number.isInteger)) S.fan.temperatures = temperatures;
    if (speeds.every(Number.isInteger)) S.fan.speeds = speeds;
    if (Number.isInteger(Number(f.hysteresis))) S.fan.hysteresis = Number(f.hysteresis);
    return reply(S.fan);
  });
  on('POST', '/api/system/audio-stress', ({ body }) => {
    const f = form(body);
    if (f.mode === 'stop') {
      stress = { mode: 'idle', until: 0, workers: 0 };
      return ok({ mode: 'idle' });
    }
    stress = { mode: f.mode === 'cpu' ? 'cpu' : 'audio', until: Date.now() + clamp(Number(f.duration_secs) || 10, 1, 60) * 1000,
      workers: f.mode === 'cpu' ? 4 : 0 };
    log('SYSTEM', 'warn', `stress test (${stress.mode}) started`);
    return ok();
  });
  on('POST', '/api/system/sync', () => reply({ status: 'synced' }));
  on('POST', '/api/system/restart', () => { setTimeout(() => reboot(4), 300); return reply({ status: 'restarting' }); });
  on('POST', '/api/system/shutdown', () => {
    setTimeout(() => reboot(6), 300);
    notify('Demo device "powered off". It will boot again in a few seconds.');
    return reply({ status: 'shutting down' });
  });

  on('GET', '/api/config/legacy', () => reply({ legacy_entries: 0 }));
  on('GET', '/api/rootfs/config/config.staging.txt', () => reply(S.configText));
  on('GET', '/api/rootfs/config/config.txt', () => reply(S.configText));
  on('PUT', '/api/rootfs/config/config.staging.txt', ({ body }) => { S.configText = body; return reply('ok\n'); });
  on('POST', '/api/config/reload', () => reply({ ok: true, sampleRate: 48000, playbackChannels: 2, captureChannels: 2,
    sampleSize: 2, soundboardMode: 'play', source: 'real' }));
  on('GET', '/api/config/restore/check', () => reply('ok\n'));
  on('GET', '/api/framebuffer/view', () => reply({ view: S.framebufferView }));
  on('POST', '/api/framebuffer/view', ({ body }) => {
    S.framebufferView = form(body).view === 'soundboard' ? 'soundboard' : 'meters';
    return reply({ view: S.framebufferView });
  });
  on('GET', '/api/updates/channel', () => reply({ channel: S.updateChannel }));
  on('POST', '/api/updates/channel', ({ body }) => {
    S.updateChannel = form(body).channel === 'nightly' ? 'nightly' : 'stable';
    return reply({ channel: S.updateChannel });
  });
  on('GET', '/api/updates/notifications', () => reply({ enabled: S.updateNotifications }));
  on('POST', '/api/updates/notifications', ({ body }) => {
    S.updateNotifications = form(body).enabled === '1';
    return reply({ enabled: S.updateNotifications });
  });

  // Routing
  let routingGeneration = 7;
  let compilationReadyAt = 0;
  on('GET', '/api/routing/things', () => reply({ ok: true, things: things() }));
  on('GET', '/api/rootfs/config/routing.txt', () => reply(S.routingText));
  on('PUT', '/api/rootfs/config/routing.txt', ({ body }) => { setRoutingText(body); return reply('ok\n'); });
  on('POST', '/api/routing/reload', () => {
    routingGeneration++;
    compilationReadyAt = Date.now() + 900;
    const { edges, skipped } = parsedEdges();
    const count = things().length;
    log('AUDIO', skipped ? 'warn' : 'info', `routing graph ready: ${count} things, ${edges.length} edges, ${skipped} skipped`);
    return reply({ ok: true, generation: routingGeneration, topologyGeneration: 5, things: count, edges: edges.length,
      skippedEdges: skipped, status: skipped ? `${skipped} edge(s) reference missing things or channels` : 'ok' });
  });
  on('GET', '/api/routing/compile_status', () => {
    const ready = Date.now() >= compilationReadyAt;
    return reply({ ok: true, generation: routingGeneration, state: ready ? 'ready' : 'compiling',
      requestedGeneration: routingGeneration, readyGeneration: ready ? routingGeneration : 0,
      failedGeneration: 0, error: '' });
  });
  on('POST', '/api/routing/helper/create', () => {
    const ids = routingHelpers();
    if (ids.length >= 32) return fail('Mixer capacity reached');
    let number = 1;
    while (ids.includes(`routing_helper_${number}`)) ++number;
    const id = `routing_helper_${number}`;
    setRoutingText(S.routingText.replace(/^(# audiox routing v1\n)?/, `# audiox routing v1\nnode=${id}\n`));
    return reply({ ok: true, id });
  });
  on('POST', '/api/routing/helper/delete', ({ body }) => {
    const id = form(body).id || 'routing_helper';
    if (!routingHelpers().includes(id)) return fail('Mixer not found');
    dropEdgesFor(id);
    setRoutingText(S.routingText.split('\n').filter(line => line.trim() !== `node=${id}`).join('\n'));
    return reply({ ok: true, id });
  });

  // Effects
  const findFx = (id) => S.effects.find((fx) => fx.id === id);
  on('GET', '/api/effects', () => reply({ effects: S.effects.map(effectJson) }));
  on('POST', '/api/effect/create', ({ body }) => {
    const type = form(body).type;
    if (!typeLabels[type] && !plugin(type)) return fail('unknown effect type');
    if (S.effects.length >= 32) return fail('effect limit reached', 409);
    const fx = { id: `fx_${S.nextEffect++}`, type, name: '', enabled: true, params: {} };
    S.effects.push(fx);
    // Ids are reused after a scene recall; don't let a new effect inherit old MIDI bindings.
    delete S.effectCc[fx.id]; delete S.effectToggle[fx.id]; delete S.effectLights[fx.id];
    tails.delete(fx.id);
    return ok({ id: fx.id, type });
  });
  on('POST', '/api/effect/delete', ({ body }) => {
    const id = form(body).id;
    if (!findFx(id)) return fail('unknown effect id', 404);
    S.effects = S.effects.filter((fx) => fx.id !== id);
    delete S.effectCc[id]; delete S.effectToggle[id]; delete S.effectLights[id]; delete S.gains[id];
    dropEdgesFor(id);
    return ok({ id });
  });
  on('POST', '/api/effect/set', ({ body }) => {
    const f = form(body);
    const fx = findFx(f.id);
    if (!fx) return fail('unknown effect id', 404);
    if (f.enabled !== undefined) fx.enabled = f.enabled === '1' || f.enabled === 'true';
    if (f.type !== undefined) {
      if (!typeLabels[f.type] && !plugin(f.type)) return fail('unknown effect type');
      fx.type = f.type;
      fx.params = {};
      delete S.effectCc[fx.id];
    }
    if (f.param !== undefined) {
      const spec = specFor(fx.type).find(([name]) => name === f.param);
      const value = Number(f.value);
      if (!spec || !Number.isFinite(value)) return fail('invalid param/value');
      fx.params[f.param] = clamp(value, spec[2], spec[3]);
    }
    const json = effectJson(fx);
    return ok({ id: fx.id, type: fx.type, enabled: fx.enabled, params: json.params });
  });
  on('POST', '/api/effect/name', ({ body }) => {
    const f = form(body);
    const fx = findFx(f.id);
    if (!fx) return fail('unknown effect id', 404);
    fx.name = unhex(f.name_hex);
    return ok({ id: fx.id });
  });
  on('POST', '/api/effect/midi_cc/set', ({ body }) => {
    const f = form(body);
    if (!findFx(f.id)) return fail('unknown effect id', 404);
    for (const map of Object.values(S.effectCc)) for (const key of Object.keys(map)) if (map[key] === Number(f.cc)) delete map[key];
    (S.effectCc[f.id] ||= {})[f.param] = Number(f.cc);
    return ok({ cc: Number(f.cc), id: f.id, param: f.param });
  });
  on('POST', '/api/effect/midi_cc/delete', ({ body }) => {
    const cc = Number(form(body).cc);
    for (const map of Object.values(S.effectCc)) for (const key of Object.keys(map)) if (map[key] === cc) delete map[key];
    return ok({ cc });
  });
  on('POST', '/api/effect/midi_toggle/set', ({ body }) => {
    const f = form(body);
    S.effectToggle[f.id] = Number(f.note);
    return ok({ note: Number(f.note), id: f.id });
  });
  on('POST', '/api/effect/midi_toggle/delete', ({ body }) => {
    const note = Number(form(body).note);
    for (const [id, n] of Object.entries(S.effectToggle)) if (n === note) delete S.effectToggle[id];
    return ok({ note });
  });
  on('POST', '/api/effect/midi_light/set', ({ body }) => {
    const f = form(body);
    S.effectLights[f.id] = [Number(f.enabled_vel), Number(f.bypassed_vel)];
    return ok({ id: f.id, enabled_vel: Number(f.enabled_vel), bypassed_vel: Number(f.bypassed_vel) });
  });
  on('POST', '/api/effect/midi_light/delete', ({ body }) => { delete S.effectLights[form(body).id]; return ok({ id: form(body).id }); });

  // Virtual controls share the device protocol, without replaying MIDI messages.
  const controlHolds = new Map();
  function controlRevision(c) {
    let hash = 2166136261;
    const add = byte => { hash = Math.imul(hash ^ byte, 16777619) >>> 0; };
    [c.kind, c.action, c.eventKind, c.channel, c.number].forEach(add);
    for (const text of [c.target, c.param]) { new TextEncoder().encode(text).forEach(add); add(0); }
    return hash || 1;
  }
  function controlTarget(c) {
    if (c.action === 0) return S.sounds.some(s => s.name === c.target);
    if ([1, 2].includes(c.action)) {
      const fx = findFx(c.target);
      return !!fx && (c.action === 2 || specFor(fx.type).some(p => p[0] === c.param));
    }
    if (c.action === 3) return things().some(t => t.id === c.target);
    if (c.action === 7) {
      const thing = things().find(t => t.id === c.target);
      const channels = Math.min(16, thing?.outputs || thing?.inputs || 0);
      const mask = c.param === 'all' ? 0 : parseInt(c.param, 16);
      return !!channels && (c.param === 'all' || (/^[0-9a-f]{4}$/.test(c.param) && mask > 0 && !(mask >>> channels)));
    }
    if (c.action === 4) {
      const script = S.scripts.find(s => String(s.id) === c.target);
      return !!script && !!(script.event_mask & (c.eventKind === 2 ? 4 : c.eventKind === 1 ? 3 : 128));
    }
    if (c.action === 8) {
      const script = S.scripts.find(s => String(s.id) === c.target);
      return !!script && !!(script.event_mask & (1 << 18));
    }
    if (c.action === 5) return ['stop_all', 'sampler_toggle', 'passthrough_toggle', 'sustain_toggle'].includes(c.target);
    return c.action === 6 && S.scenes.some(s => s.id === c.target);
  }
  function controlValue(c) {
    const fx = findFx(c.target);
    if (c.action === 1 && fx) {
      const p = specFor(fx.type).find(p => p[0] === c.param);
      return p ? clamp((paramValue(fx, c.param) - p[2]) / (p[3] - p[2]), 0, 1) : 0;
    }
    if (c.action === 2) return fx?.midiHook === 1 ? Number(S.activeInstrument === c.target) : Number(!!fx?.enabled);
    if (c.action === 3) return clamp((S.gains[c.target] ?? 1) / 2, 0, 1);
    if (c.action === 5) return Number(c.target === 'sampler_toggle' ? S.samplerActive :
      c.target === 'passthrough_toggle' ? S.passthroughOnly : c.target === 'sustain_toggle' ? S.sustain : false);
    return c.value || 0;
  }
  function controlLight(c) {
    if (c.action !== 4 || c.kind !== 0) return -1;
    const script = S.scripts.find(s => String(s.id) === String(c.target));
    if (!script) return -1;
    return (controlHolds.has(c.id) ? script.pressed_velocity : script.idle_velocity) || 0;
  }
  function controlRange(c) {
    if (c.action === 1) {
      const fx = findFx(c.target), p = fx && specFor(fx.type).find(p => p[0] === c.param);
      if (p) return { min: p[2], max: p[3], unit: '' };
    }
    if (c.action === 3) return { min: 0, max: 200, unit: '% gain' };
    if (c.action === 4) return { min: 0, max: 127, unit: ' CC' };
    return { min: 0, max: 1, unit: '' };
  }
  function releaseControl(id) {
    const hold = controlHolds.get(id);
    if (!hold) return;
    const c = hold.control;
    if (c.action === 1 && findFx(c.target)) {
      const p = specFor(findFx(c.target).type).find(p => p[0] === c.param);
      if (p) findFx(c.target).params[c.param] = p[2];
    }
    if (c.action === 0) for (let i = voices.length - 1; i >= 0; --i) if (voices[i].controlId === id) voices.splice(i, 1);
    c.value = 0;
    const current = S.controls.find(c => c.id === id);
    if (current) current.value = 0;
    controlHolds.delete(id);
  }
  function expireControls() {
    for (const [id, hold] of controlHolds) if (Date.now() >= hold.expires) releaseControl(id);
  }
  setInterval(expireControls, 250);
  function controlBindings() {
    const list = [];
    const add = (source, c, remove) => list.push({ id: 0, kind: 0, page: 0, x: 0, y: 0, width: 4, height: 2,
      eventKind: 0, channel: 0, number: 0, param: '', ...c, source, remove });
    for (const m of S.mappings) add(`sound:${m.note}:${m.sfx}`, { name: m.sfx, action: 0, target: m.sfx },
      () => { S.mappings = S.mappings.filter(other => other !== m); });
    for (const m of S.actions) add(`global:${m.note}:${m.action}:${m.channel || 0}`,
      { name: m.action, action: 5, target: m.action }, () => { S.actions = S.actions.filter(other => other !== m); });
    for (const m of S.ccVolumes) add(`volume:${m.cc}:${m.id}`, { name: m.id, action: 3, target: m.id, kind: 1 },
      () => { S.ccVolumes = S.ccVolumes.filter(other => other !== m); });
    for (const [id, parameters] of Object.entries(S.effectCc)) for (const [param, cc] of Object.entries(parameters))
      add(`effect_cc:${cc}:${id}:${param}`, { name: `${id} ${param}`, action: 1, target: id, param, kind: 1 },
        () => { delete S.effectCc[id][param]; });
    for (const [id, note] of Object.entries(S.effectToggle))
      add(`effect_note:${note}:${id}`, { name: `${id} toggle`, action: 2, target: id }, () => { delete S.effectToggle[id]; });
    for (const script of S.scripts.filter(s => s.midi_enabled)) add(`script:${script.id}:${script.channel}:${script.note}`,
      { name: script.name, action: 4, target: String(script.id), channel: script.channel, number: script.note,
        eventKind: script.event_mask & 3 ? 1 : 2, kind: script.event_mask & 3 ? 0 : 1 },
      () => { script.midi_enabled = false; });
    return list;
  }
  on('GET', '/api/controls', () => {
    expireControls();
    return reply({ controls: S.controls.map(c => ({ ...c, ...controlRange(c), revision: controlRevision(c), value: controlValue(c), light: controlLight(c), available: controlTarget(c),
      ...(c.action === 8 ? { appearance: { label: '', status: 'Scripts do not run in demo', color: '#454b57', enabled: false } } : {}) })),
      bindings: controlBindings().map(({ remove, ...c }) => c) });
  });
  function saveControl(body, importing) {
    const f = form(body);
    const source = importing && controlBindings().find(b => b.source === unhex(f.source_hex));
    if (importing && !source) return fail('MIDI mapping changed. Refresh before copying or moving it.', 409);
    const c = source ? { ...source } : { id: Number(f.id), action: Number(f.action),
      target: unhex(f.target_hex), param: unhex(f.param_hex), eventKind: Number(f.eventKind), channel: Number(f.channel), number: Number(f.number) };
    for (const key of ['kind', 'page', 'x', 'y', 'width', 'height']) c[key] = Number(f[key]);
    c.name = unhex(f.name_hex);
    if (f.invert !== undefined && !['0', '1'].includes(f.invert)) return fail('invert must be 0 or 1.');
    c.invert = f.invert === '1';
    if (c.action === 4 && c.kind !== 0) c.eventKind = 2;
    if (!c.id) { c.id = 1; while (S.controls.some(other => other.id === c.id)) ++c.id; }
    else if (!S.controls.some(other => other.id === c.id)) return fail('Control not found.', 404);
    const candidate = S.controls.filter(other => other.id !== c.id).concat(c);
    const fits = other => other.page >= 0 && other.page < 8 && other.x >= 0 && other.y >= 0 &&
      other.width > 0 && other.height > 0 && other.x + other.width <= 12 && other.y + other.height <= 8 &&
      !candidate.some(b => b.id !== other.id && b.page === other.page && other.x < b.x + b.width &&
        b.x < other.x + other.width && other.y < b.y + b.height && b.y < other.y + other.height);
    if (candidate.length > 64 || ![0, 1, 2, 3].includes(c.kind) || ![0, 1, 2, 3, 4, 5, 6, 7, 8].includes(c.action) ||
        ![c.page, c.x, c.y, c.width, c.height, c.eventKind, c.channel, c.number].every(Number.isInteger) ||
        c.eventKind < 0 || c.eventKind > 2 || c.channel < 0 || c.channel > 15 || c.number < 0 || c.number > 127 ||
        !c.name || new TextEncoder().encode(c.name).length > 63 || /[\x00-\x1f\x7f]/.test(c.name) ||
        !candidate.every(fits) || ((c.kind === 3) !== (c.action === 7)) ||
        (c.action === 8 && (c.kind !== 0 || !/^[A-Za-z0-9_-]{1,23}$/.test(c.param))) ||
        (c.kind !== 0 && c.kind !== 3 && ![1, 3, 4].includes(c.action))) return fail('Invalid control or overlapping layout.');
    if (!controlTarget(c)) return fail('Control target or script event hook is unavailable.');
    releaseControl(c.id);
    delete c.source; delete c.remove;
    S.controls = candidate;
    if (source && f.move === '1') source.remove();
    return reply('Virtual controls saved.');
  }
  on('POST', '/api/controls/save', ({ body }) => saveControl(body, false));
  on('POST', '/api/controls/import', ({ body }) => saveControl(body, true));
  on('POST', '/api/controls/delete', ({ body }) => {
    const id = Number(form(body).id);
    if (!S.controls.some(c => c.id === id)) return fail('Control not found.', 404);
    releaseControl(id); S.controls = S.controls.filter(c => c.id !== id);
    return reply('Control deleted.');
  });
  on('POST', '/api/controls/event', ({ body }) => {
    expireControls();
    const f = form(body), id = Number(f.id), value = Number(f.value), pressed = f.pressed === '1';
    const c = S.controls.find(c => c.id === id);
    if (!c) return fail('Control not found.', 404);
    if (c.kind === 3) return fail('Meters are read-only.', 409);
    if (c.action === 8) return fail('Scripts do not run in the live demo.', 409);
    if (!/^[a-zA-Z0-9_-]{1,64}$/.test(f.owner || '') || !['0', '1'].includes(f.pressed) ||
        !Number.isFinite(value) || value < 0 || value > 1) return fail('Invalid control event.');
    const hold = controlHolds.get(id);
    if (hold && hold.owner !== f.owner) return fail('This control is held by another screen.', 409);
    if (!pressed && c.kind === 0) { releaseControl(id); return ok(); }
    if (Number(f.revision) !== controlRevision(c)) return fail('Control binding changed. Release and press again.', 409);
    if (hold) { hold.expires = Date.now() + 1500; return ok(); }
    if (!controlTarget(c)) return fail('Control target is unavailable.', 409);
    if (c.action === 1) {
      const fx = findFx(c.target), p = specFor(fx.type).find(p => p[0] === c.param);
      fx.params[c.param] = p[2] + value * (p[3] - p[2]);
    } else if (c.action === 2) {
      const fx = findFx(c.target);
      if (fx.midiHook === 1) S.activeInstrument = S.activeInstrument === fx.id ? '' : fx.id;
      else fx.enabled = !fx.enabled;
    } else if (c.action === 3) S.gains[c.target] = value * 2;
    else if (c.action === 4) {
      const script = S.scripts.find(s => String(s.id) === c.target);
      log('SCRIPT', 'info', `Script ${script.id}: virtual ${c.eventKind ? 'MIDI hook' : 'run hook'} queued (${Math.round(value * 127)})`);
      if (/sound\.play\("([^"]+)"/.test(script.script)) playSound(RegExp.$1);
    } else if (c.action === 5) {
      if (c.target === 'stop_all') voices.splice(0);
      else if (c.target === 'sampler_toggle') S.samplerActive = !S.samplerActive;
      else if (c.target === 'passthrough_toggle') S.passthroughOnly = !S.passthroughOnly;
      else S.sustain = !S.sustain;
    } else if (c.action === 6) recallScene(S.scenes.find(s => s.id === c.target));
    else if (c.action === 0) {
      const holding = S.modes[c.target] === 'hold';
      if (holding && [...controlHolds.values()].some(h => h.control.action === 0 && S.modes[h.control.target] === 'hold'))
        return fail('Another held sound is already active.', 409);
      if (S.samplerActive) S.samplerSelection = c.target;
      else { playSound(c.target, holding); if (holding) voices[voices.length - 1].controlId = c.id; }
    }
    c.value = value;
    if (c.kind === 0) controlHolds.set(id, { control: { ...c }, owner: f.owner, expires: Date.now() + 1500 });
    return ok();
  });

  // Plugins
  on('GET', '/api/plugins', () => reply({ plugins: S.plugins }));
  on('GET', '/api/soundfonts', () => reply({ soundfonts: [] }));
  on('PUT', '/api/soundfonts/upload', () => fail('SoundFont uploads are disabled in the live demo.', 403));
  on('PUT', '/api/plugins/install', () => fail('Installing native plugins is disabled in the live demo.', 403));
  on('POST', '/api/plugins/reload', () => reply('plugin reloaded\n'));
  on('POST', '/api/plugins/remove', () => fail('Removing plugins is disabled in the live demo.', 403));

  // Volume & meters
  on('GET', '/api/audio/meters', () => reply({ meters: meters() }));
  on('GET', '/api/audio/spectrum', ({ query }) => {
    const meter = meters().find((m) => m.id === query.get('id'));
    if (!meter) return fail('node not found', 404);
    const level = meter.levels.length ? Math.max(...meter.levels) : 0;
    const active = level > 0.0001;
    const t = performance.now() / 1000;
    const base = active ? 20 * Math.log10(level) : -120;
    // Synthetic music: a pink-ish slope with a moving kick, vocal and hi-hat bump.
    const bands = Array.from({ length: 96 }, (_, band) => {
      const hz = 20 * 1000 ** (band / 96);
      const octave = Math.log2(hz / 1000);
      const kick = 14 * Math.exp(-(((Math.log2(hz / 60)) / 0.6) ** 2)) * (0.5 + 0.5 * Math.cos(t * 2 * Math.PI * 2));
      const vocal = 8 * Math.exp(-(((Math.log2(hz / (400 + 250 * Math.sin(t * 0.7)))) / 0.8) ** 2));
      const hat = 6 * Math.exp(-(((Math.log2(hz / 9000)) / 0.5) ** 2)) * (Math.sin(t * 2 * Math.PI * 4) > 0.6 ? 1 : 0.2);
      const db = base - 18 - 2 * octave - (hz > 12000 ? 2 * Math.log2(hz / 12000) * 6 : 0) + kick + vocal + hat + 3 * Math.random();
      return active ? Number(clamp(db, -120, 0).toFixed(1)) : -120;
    });
    return reply({ active, min_hz: 20, max_hz: 20000, bands });
  });
  on('GET', '/api/audio/volumes', () => reply({ volumes: things().map((t) => ({ id: t.id, name: t.name, gain: Number((S.gains[t.id] ?? 1).toFixed(4)) })) }));
  on('POST', '/api/audio/volume/set', ({ body }) => {
    const f = form(body);
    const gain = clamp(Number(f.gain), 0, 2);
    if (!things().some((t) => t.id === f.id) || !Number.isFinite(gain)) return fail('invalid id/gain');
    S.gains[f.id] = gain;
    return ok({ id: f.id, gain });
  });
  on('GET', '/api/midi/cc_volumes', () => reply({ mappings: S.ccVolumes }));
  on('POST', '/api/midi/cc_volume/set', ({ body }) => {
    const f = form(body);
    S.ccVolumes = S.ccVolumes.filter((m) => m.cc !== Number(f.cc) && m.id !== f.id).concat({ cc: Number(f.cc), id: f.id });
    return ok({ cc: Number(f.cc), id: f.id });
  });
  on('POST', '/api/midi/cc_volume/delete', ({ body }) => {
    const cc = Number(form(body).cc);
    S.ccVolumes = S.ccVolumes.filter((m) => m.cc !== cc);
    return ok({ cc });
  });

  // MIDI
  const midiDevices = [
    { id: 'demo:controller', name: 'Akai MPD218', path: '/dev/snd/midiC2D0', mode: 'normal' },
    { id: 'demo:keyboard', name: 'USB Keyboard', path: '/dev/snd/midiC3D0', mode: 'keyboard' },
    { id: 'audiox:usb-host', name: 'USB computer', path: '/dev/snd/midiC1D0', mode: 'normal' },
  ];
  on('GET', '/api/midi/devices', () => reply({ devices: midiDevices }));
  on('POST', '/api/midi/devices', ({ body }) => {
    const { id_hex, mode } = form(body);
    const id = unhex(id_hex);
    const device = midiDevices.find(item => item.id === id);
    if (!device || !['normal', 'keyboard'].includes(mode)) return fail('Invalid device or mode');
    device.mode = mode;
    return reply({ devices: midiDevices });
  });
  on('GET', '/api/midi/last_note', () => reply({ connected: true, device: 'Akai MPD218', last_note: midi.note,
    last_velocity: midi.velocity, last_seq: midi.noteSeq, last_channel: midi.channel }));
  on('GET', '/api/midi/last_cc', () => reply({ connected: true, last_cc: midi.cc, last_cc_value: midi.ccValue, last_seq: midi.ccSeq }));
  on('GET', '/api/midi/mappings', () => reply({ mapping_count: S.mappings.length, mappings: S.mappings }));
  on('POST', '/api/midi/mapping/set', ({ body }) => {
    const f = form(body);
    const note = Number(f.note);
    S.mappings = S.mappings.filter((m) => m.note !== note && m.sfx !== f.sfx).concat({ note, sfx: f.sfx });
    return ok({ note, sfx: f.sfx });
  });
  on('POST', '/api/midi/mapping/delete', ({ body }) => {
    const note = Number(form(body).note);
    S.mappings = S.mappings.filter((m) => m.note !== note);
    return ok({ note });
  });
  on('GET', '/api/midi/actions', () => reply({ count: S.actions.length, actions: S.actions }));
  on('POST', '/api/midi/action/set', ({ body }) => {
    const f = form(body);
    const note = Number(f.note);
    const mapping = { note, action: f.action };
    if (f.action === 'passthrough_toggle') {
      const channel = Number(f.channel);
      if (f.channel === undefined || !Number.isInteger(channel) || channel < 0 || channel > 15)
        return reply('passthrough toggle requires channel=0-15', 400);
      mapping.channel = channel;
    }
    S.actions = S.actions.filter((a) => a.note !== note && a.action !== f.action).concat(mapping);
    return ok({ note, action: f.action });
  });
  on('POST', '/api/midi/action/delete', ({ body }) => {
    const note = Number(form(body).note);
    S.actions = S.actions.filter((a) => a.note !== note);
    return ok({ note });
  });
  on('GET', '/api/midi/sampler_config', () => reply(S.sampler));
  on('POST', '/api/midi/sampler_config', ({ body }) => {
    const f = form(body);
    if (f.keyboard_enabled !== undefined) S.sampler.keyboard_enabled = f.keyboard_enabled === '1' || f.keyboard_enabled === 'true';
    if (f.keyboard_channel !== undefined) S.sampler.keyboard_channel = clamp(Number(f.keyboard_channel) || 0, 0, 15);
    if (f.root_note !== undefined) S.sampler.root_note = clamp(Number(f.root_note) || 60, 0, 127);
    return ok(S.sampler);
  });
  const demoJustPresets = [
    { id: '5-limit', label: '5-Limit (Ptolemaic)' },
    { id: 'pythagorean', label: 'Pythagorean (3-Limit)' },
    { id: '7-limit', label: '7-Limit (Septimal)' },
    { id: 'meantone', label: 'Quarter-Comma Meantone' },
    { id: 'harmonic', label: 'Harmonic Series (16–32)' },
  ];
  const demoTuning = () => (S.tuning ||= {
    mode: 'edo', edo: 12, just_preset: '5-limit', root_note: 69, reference_hz: 440,
    scala_name: '', scala_description: '', scala_degree_count: 0, scala_cents: [],
    just_presets: demoJustPresets,
  });
  on('GET', '/api/midi/tuning', () => reply(demoTuning()));
  on('POST', '/api/midi/tuning', ({ body }) => {
    const t = demoTuning();
    const f = form(body);
    if (f.mode && ['edo', 'just', 'scala'].includes(f.mode)) t.mode = f.mode;
    if (f.edo !== undefined) t.edo = clamp(Math.trunc(Number(f.edo) || 12), 1, 999);
    if (f.just_preset && demoJustPresets.some((p) => p.id === f.just_preset)) t.just_preset = f.just_preset;
    if (f.root_note !== undefined) t.root_note = clamp(Math.trunc(Number(f.root_note) || 69), 0, 127);
    if (f.reference_hz !== undefined) t.reference_hz = clamp(Number(f.reference_hz) || 440, 20, 2000);
    if (t.mode === 'scala' && !t.scala_degree_count) return fail('no custom Scala scale imported');
    return ok(t);
  });
  on('POST', '/api/midi/tuning/scala', ({ body }) => {
    const t = demoTuning();
    const f = form(body);
    const name = f.name_hex ? unhex(f.name_hex) : 'custom.scl';
    const text = f.scl_hex ? unhex(f.scl_hex) : body;
    const lines = String(text || '').split(/\r?\n/).map((l) => l.trim()).filter((l) => l && !l.startsWith('!'));
    if (lines.length < 3) return fail('Invalid Scala file');
    const count = Number(lines[1]);
    if (!Number.isInteger(count) || count < 1 || count > 128 || lines.length < 2 + count) return fail('Invalid Scala note count');
    const cents = [];
    for (let i = 0; i < count; i += 1) {
      const tok = lines[2 + i].split(/\s+/)[0];
      if (tok.includes('.')) cents.push(Number(tok));
      else if (tok.includes('/')) {
        const [a, b] = tok.split('/').map(Number);
        if (!(a > 0 && b > 0)) return fail('Invalid Scala pitch ratio');
        cents.push(1200 * Math.log2(a / b));
      } else {
        const a = Number(tok);
        if (!(a > 0)) return fail('Invalid Scala pitch value');
        cents.push(1200 * Math.log2(a));
      }
    }
    if (!(cents[cents.length - 1] > 0)) return fail('Scala period must be positive');
    t.mode = 'scala';
    t.scala_name = name;
    t.scala_description = lines[0];
    t.scala_degree_count = cents.length;
    t.scala_cents = cents;
    return ok(t);
  });
  on('DELETE', '/api/midi/tuning/scala', () => {
    const t = demoTuning();
    t.scala_name = '';
    t.scala_description = '';
    t.scala_degree_count = 0;
    t.scala_cents = [];
    if (t.mode === 'scala') t.mode = 'edo';
    return ok(t);
  });
  const demoFeatureDefs = [
    ['routing', null, 'Routing', 'Audio routing graph and track configuration', 'routing'],
    ['routing.scenes', 'routing', 'Scenes', 'Save and recall routing/effect snapshots', null],
    ['routing.helpers', 'routing', 'Mixer / Helper Nodes', 'Intermediate stereo mixer nodes in the routing graph', null],
    ['routing.meters', 'routing', 'Live Meters & Spectrum', 'Per-node level meters and spectrum analyzer', null],
    ['effects', null, 'Effects', 'Audio effect slots and management page', 'effects'],
    ['effects.plugins', 'effects', 'Custom Plugins (.axm)', 'Load and run native custom audio plugins', null],
    ['effects.synths', 'effects', 'Built-in Synths', 'Harp, Piano, Primitive, FM, and SoundFont synths', null],
    ['effects.looper', 'effects', 'Looper Pedal', 'Built-in MIDI-controlled audio looper effect', null],
    ['volume', null, 'Volume', 'Dedicated per-device volume mixer page', 'volume'],
    ['soundboard', null, 'Soundboard', 'Clip playback and soundboard page', 'soundboard'],
    ['soundboard.midi_clips', 'soundboard', 'MIDI Clip Playback', 'Play .mid/.midi clips through synths or sampler', null],
    ['soundboard.grid', 'soundboard', 'Grid Layout', 'Pad grid layout calibration and view', null],
    ['controls', null, 'Virtual Controls', 'Mappable WebUI buttons, knobs, and sliders', 'controls'],
    ['controls.framebuffer', 'controls', 'Touchscreen Controls', 'Show virtual controls on the Pi display/touchscreen', null],
    ['midi', null, 'MIDI', 'MIDI input devices, thread, and MIDI page', 'midi'],
    ['midi.devices', 'midi', 'Device Modes', 'Per-device Normal vs Synth / Keyboard mode', null],
    ['midi.actions', 'midi', 'Global Actions', 'MIDI note mappings for Stop All and toggles', null],
    ['midi.sampler', 'midi', 'Sampler & Instruments', 'Pitched sampler channel, root note, and active target', null],
    ['midi.lighting', 'midi', 'LED Lighting', 'MIDI controller LED velocity feedback', null],
    ['midi.tuning', 'midi', 'Microtonal Tuning', 'EDO, Just Intonation, and custom Scala (.scl) tuning', null],
    ['midi.forwarding', 'midi', 'USB Forwarding & Passthrough', 'Forward controller MIDI to USB host and Passthrough Only mode', null],
    ['bluetooth', null, 'Bluetooth', 'Bluetooth A2DP audio worker, pairing, and page', 'bluetooth'],
    ['bluetooth.media', 'bluetooth', 'Media Controls (AVRCP)', 'Play/pause/skip controls and media events', null],
    ['scripts', null, 'Scripts', 'Lua automation scripts and Scripts page', 'scripts'],
    ['scripts.usb_keyboard', 'scripts', 'USB Keyboard Macros', 'Allow scripts to emit USB keyboard events', null],
    ['desktop', null, 'Desktop Companion', 'Desktop companion pairing and app routing page', 'desktop'],
    ['system.telemetry', null, 'Usage Telemetry', 'Optional anonymous usage telemetry polling', null],
    ['system.logs', null, 'Diagnostics & Logs', 'Live logs viewer in the System page', null],
    ['system.fan', null, 'Fan Curve Controls', 'Custom fan curve controls (safety failsafe remains active)', null],
    ['system.updates', null, 'Update Checks', 'Firmware update panel on the System page', null],
  ];
  const demoDisabled = () => (S.featuresDisabled ||= new Set());
  const demoFeaturesJson = (includeOk = false) => {
    const dis = demoDisabled();
    const features = demoFeatureDefs.map(([id, parent, label, description, page]) => {
      const enabled = !dis.has(id);
      const effective = enabled && (!parent || !dis.has(parent));
      return { id, parent, label, description, page, enabled, effective };
    });
    return includeOk ? { ok: true, features } : { features };
  };
  on('GET', '/api/features', () => reply(demoFeaturesJson(false)));
  on('POST', '/api/features', ({ body }) => {
    const f = form(body);
    const dis = demoDisabled();
    if (f.reset === '1' || f.reset === 'true') {
      dis.clear();
      return reply(demoFeaturesJson(true));
    }
    if (f.disabled !== undefined) {
      const next = new Set();
      for (const raw of f.disabled.split(',').map((s) => s.trim()).filter(Boolean)) {
        if (!demoFeatureDefs.some(([id]) => id === raw)) return fail(`unknown feature: ${raw}`);
        next.add(raw);
      }
      S.featuresDisabled = next;
      return reply(demoFeaturesJson(true));
    }
    if (!demoFeatureDefs.some(([id]) => id === f.id)) return fail(`unknown feature: ${f.id}`);
    if (f.enabled === '1' || f.enabled === 'true') dis.delete(f.id);
    else if (f.enabled === '0' || f.enabled === 'false') dis.add(f.id);
    else return fail('expected enabled=0|1');
    return reply(demoFeaturesJson(true));
  });
  const demoEasyModeDisabled = new Set([
    'routing.scenes', 'routing.helpers', 'effects.plugins', 'effects.synths', 'effects.looper',
    'soundboard', 'soundboard.midi_clips', 'soundboard.grid', 'controls', 'controls.framebuffer',
    'midi', 'midi.devices', 'midi.actions', 'midi.sampler', 'midi.lighting', 'midi.tuning', 'midi.forwarding',
    'bluetooth.media', 'scripts', 'scripts.usb_keyboard', 'desktop', 'system.telemetry',
  ]);
  on('GET', '/api/easy_mode', () => reply({ easy_mode: Boolean(S.easyMode), ...demoFeaturesJson(false) }));
  on('POST', '/api/easy_mode', ({ body }) => {
    const f = form(body);
    if (f.enabled !== '0' && f.enabled !== '1' && f.enabled !== 'true' && f.enabled !== 'false') {
      return fail('expected enabled=0|1');
    }
    const wasEasy = Boolean(S.easyMode);
    S.easyMode = f.enabled === '1' || f.enabled === 'true';
    if (f.apply_preset === '1' || f.apply_preset === 'true') {
      if (S.easyMode) {
        if (!wasEasy) S.easyModePrevDisabled = new Set(demoDisabled());
        S.featuresDisabled = new Set(demoEasyModeDisabled);
      } else if (wasEasy) {
        S.featuresDisabled = new Set(S.easyModePrevDisabled || []);
        S.easyModePrevDisabled = new Set();
      }
    }
    return reply({ ok: true, easy_mode: Boolean(S.easyMode), ...demoFeaturesJson(false) });
  });
  on('GET', '/api/midi/sampler_mode', () => reply({ active: S.samplerActive, active_instrument: S.activeInstrument || '' }));
  on('GET', '/api/midi/passthrough_only', () => reply({ active: !!S.passthroughOnly }));
  on('POST', '/api/midi/passthrough_only', () => {
    S.passthroughOnly = !S.passthroughOnly;
    return reply({ active: S.passthroughOnly });
  });
  on('GET', '/api/midi/sustain', () => reply({ active: !!S.sustainActive }));
  on('POST', '/api/midi/sustain', ({ body }) => {
    const f = form(body);
    S.sustainActive = (f.active !== undefined) ? (f.active === '1' || f.active === 'true') : !S.sustainActive;
    return reply({ active: !!S.sustainActive });
  });
  on('POST', '/api/midi/sampler_mode', () => {
    if (S.activeInstrument) { S.activeInstrument = ''; S.samplerActive = false; }
    else { S.samplerActive = !S.samplerActive; }
    return reply({ active: S.samplerActive, active_instrument: S.activeInstrument || '' });
  });
  on('GET', '/api/midi/sampler_instrument', () => reply({ ok: true, active_instrument: S.activeInstrument || '', sampler_mode: S.samplerActive }));
  on('POST', '/api/midi/sampler_instrument', ({ body }) => {
    const f = form(body);
    const id = f.id || '';
    if (!id) { S.activeInstrument = ''; }
    else {
      const fx = findFx(id);
      if (!fx) return fail('effect not found', 404);
      if (fx.type === 'looper') return fail('looper is an effect, not a MIDI instrument', 409);
      S.activeInstrument = (f.toggle === '1' && S.activeInstrument === id) ? '' : id;
      if (S.activeInstrument) S.samplerActive = false;
    }
    return reply({ ok: true, active_instrument: S.activeInstrument || '', sampler_mode: S.samplerActive });
  });
  on('POST', '/api/effect/midi_hook', ({ body }) => {
    const f = form(body);
    const fx = findFx(f.id);
    if (!fx) return fail('effect not found', 404);
    if (fx.type === 'looper' && Number(f.hook) === 1)
      return fail('looper is an effect, not a MIDI instrument', 409);
    fx.midiHook = Number(f.hook) || 0;
    if (fx.midiHook !== 1 && S.activeInstrument === fx.id) S.activeInstrument = '';
    return ok({ id: fx.id, midi_hook: fx.midiHook });
  });
  on('GET', '/api/midi/light_config', () => reply(S.light));
  on('POST', '/api/midi/light_config', ({ body }) => {
    const f = form(body);
    for (const key of Object.keys(S.light)) if (f[key] !== undefined) S.light[key] = clamp(Number(f[key]) || 0, 0, 127);
    return reply(S.light);
  });
  on('GET', '/api/midi/light_dim', () => ok({ dimmed: S.lightsDimmed }));
  on('POST', '/api/midi/light_dim', ({ body }) => { S.lightsDimmed = form(body).dimmed === '1'; return ok({ dimmed: S.lightsDimmed }); });
  on('POST', '/api/midi/light_refresh', () => ok());

  // Soundboard
  const soundNames = () => S.sounds.map((s) => s.name);
  on('GET', '/api/soundboard/order', () => reply(soundNames().map((n) => `${n}\n`).join('')));
  on('POST', '/api/soundboard/order', ({ body }) => {
    const names = body.split('\n').map((s) => s.trim()).filter(Boolean);
    const byName = new Map(S.sounds.map((s) => [s.name, s]));
    if (names.length !== S.sounds.length || names.some((n) => !byName.has(n))) return fail('order must list every sound once', 409);
    S.sounds = names.map((n) => byName.get(n));
    return reply(soundNames().map((n) => `${n}\n`).join(''));
  });
  on('GET', '/api/rootfs/sfx/', () => reply(`rootfs listing: /sfx\n${soundNames().join('\n')}\n`));
  on('PUT', /^\/api\/rootfs\/sfx\/(.+)$/, ({ match, rawBody }) => {
    const name = decodeURIComponent(match[1]);
    const seconds = clamp(bodySize(rawBody) / (48000 * 4), 0.5, 20);
    const existing = S.sounds.find((s) => s.name === name);
    if (existing) existing.seconds = seconds;
    else S.sounds.push({ name, seconds });
    log('SOUNDBOARD', 'info', `stored ${name} (${bodySize(rawBody)} bytes)`);
    return reply('ok\n');
  });
  on('DELETE', /^\/api\/rootfs\/sfx\/(.+)$/, ({ match }) => {
    const name = decodeURIComponent(match[1]);
    S.sounds = S.sounds.filter((s) => s.name !== name);
    S.mappings = S.mappings.filter((m) => m.sfx !== name);
    S.layout.cells = S.layout.cells.filter((c) => c.sfx !== name);
    if (S.soundSynths) delete S.soundSynths[name];
    if (S.soundEdos) delete S.soundEdos[name];
    return reply('deleted\n');
  });
  on('POST', '/api/soundboard/reload', () => reply({ ok: true, loaded: S.sounds.length, max: 64 }));
  on('POST', /^\/api\/soundboard\/(trigger|press)\/(.+)$/, ({ match }) => {
    const name = decodeURIComponent(match[2]);
    if (/\.(mid|midi)$/i.test(name)) {
      const synthId = S.soundSynths?.[name] || S.activeInstrument;
      const hasWav = S.sounds.some((s) => !/\.(mid|midi)$/i.test(s.name));
      if (synthId) {
        if (!findFx(synthId)) return fail('effect not found', 409);
      } else if (!hasWav) {
        return fail('link a synth effect, select an active instrument, or upload a WAV sample for the sampler', 409);
      }
    }
    return playSound(name) ? reply('ok\n') : fail('unknown sound', 404);
  });
  on('POST', /^\/api\/soundboard\/release\/(.+)$/, ({ match }) => {
    const name = decodeURIComponent(match[1]);
    for (let i = voices.length - 1; i >= 0; i -= 1) if (voices[i].name === name) voices.splice(i, 1);
    return reply('ok\n');
  });
  on('POST', '/api/soundboard/stop_all', () => { voices.length = 0; return reply('ok\n'); });
  on('GET', '/api/soundboard/modes', () => reply({ count: Object.keys(S.modes).length,
    modes: Object.entries(S.modes).map(([sfx, mode]) => ({ sfx, mode })) }));
  on('POST', '/api/soundboard/mode/set', ({ body }) => {
    const f = form(body);
    if (f.mode === 'hold') S.modes[f.sfx] = 'hold'; else delete S.modes[f.sfx];
    return ok({ sfx: f.sfx, mode: f.mode === 'hold' ? 'hold' : 'play' });
  });
  on('GET', '/api/soundboard/synths', () => {
    const synths = Object.entries(S.soundSynths || {}).map(([sfx, effect_id]) => ({ sfx, effect_id }));
    const edos = Object.entries(S.soundEdos || {})
      .filter(([, edo]) => Number.isInteger(edo) && edo >= 1 && edo <= 999 && edo !== 12)
      .map(([sfx, edo]) => ({ sfx, edo }));
    return reply({ count: synths.length, synths, edo_count: edos.length, edos });
  });
  on('POST', '/api/soundboard/synth/set', ({ body }) => {
    const f = form(body);
    S.soundSynths = S.soundSynths || {};
    if (f.effect_id) {
      if (!findFx(f.effect_id)) return fail('effect not found', 404);
      S.soundSynths[f.sfx] = f.effect_id;
    } else {
      delete S.soundSynths[f.sfx];
    }
    return ok({ sfx: f.sfx, effect_id: f.effect_id || '' });
  });
  on('POST', '/api/soundboard/edo/set', ({ body }) => {
    const f = form(body);
    const edo = Math.round(Number(f.edo));
    if (!Number.isFinite(edo) || edo < 1 || edo > 999) return fail('edo must be between 1 and 999', 400);
    S.soundEdos = S.soundEdos || {};
    if (edo === 12) delete S.soundEdos[f.sfx];
    else S.soundEdos[f.sfx] = edo;
    return ok({ sfx: f.sfx, edo });
  });
  on('GET', '/api/soundboard/layout', () => reply(S.layout));
  on('POST', '/api/soundboard/layout', ({ body }) => {
    const f = form(body);
    const L = S.layout;
    if (f.mode !== undefined) {
      L.mode = f.mode === 'grid' ? 'grid' : 'normal';
      L.rows = clamp(Math.round(Number(f.rows)) || L.rows, 1, 8);
      L.columns = clamp(Math.round(Number(f.columns)) || L.columns, 1, 8);
      L.cells = L.cells.filter((c) => c.row < L.rows && c.column < L.columns);
    } else if (f.corner !== undefined) {
      L.corners[clamp(Number(f.corner), 0, 3)] = clamp(Number(f.note), 0, 127);
    } else {
      const sfx = f.action ? `__${f.action}__` : f.sfx;
      const previous = L.cells.find((c) => c.sfx === sfx);
      L.cells = L.cells.filter((c) => c.sfx !== sfx);
      if (f.unassign !== '1') {
        const row = Number(f.row), column = Number(f.column);
        const occupant = L.cells.find((c) => c.row === row && c.column === column);
        if (occupant) {
          L.cells = L.cells.filter((c) => c !== occupant);
          if (previous) L.cells.push({ sfx: occupant.sfx, row: previous.row, column: previous.column });
        }
        L.cells.push({ sfx, row, column });
      }
    }
    return reply(L);
  });

  // Scripts
  const findScript = (id) => S.scripts.find((s) => s.id === Number(id));
  on('GET', '/api/scripts', () => reply({ scripts: S.scripts.map(scriptJson) }));
  on('POST', '/api/scripts', ({ body }) => {
    const f = form(body);
    const source = unhex(f.script_hex);
    if (!/hook\s*\(/.test(source)) return fail('script must register at least one hook() callback');
    const activityHook = /hook\s*\(\s*['"]device_active['"]/.test(source);
    if (activityHook && f.activity_ack !== '1')
      return fail('device_active hooks can cause significant CPU usage; acknowledge before saving', 409);
    const fields = {
      name: unhex(f.name_hex), midi_enabled: f.midi_enabled === '1', channel: Number(f.channel) || 0,
      note: Number(f.note) || 0, idle_velocity: Number(f.idle_velocity) || 0, pressed_velocity: Number(f.pressed_velocity) || 0,
      config_write_allowed: f.config_write_ack === '1', script: source,
      event_mask: (/hook\(\s*"run"/.test(source) ? 128 : 0) | (/hook\(\s*"note_on"/.test(source) ? 1 : 0)
        | (/hook\(\s*"sound_/.test(source) ? 48 : 0) | (/hook\(\s*"(boot|ui)"/.test(source) ? 2048 : 0)
        | (activityHook ? 16384 : 0) | (/hook\s*\(\s*['"]control['"]/.test(source) ? (1 << 18) : 0),
    };
    const existing = f.id ? findScript(f.id) : null;
    if (existing) Object.assign(existing, fields);
    else S.scripts.push({ id: S.nextScript++, ui: [], ...fields });
    log('SCRIPT', 'info', `saved script "${fields.name}"`);
    return reply('ok\n');
  });
  on('DELETE', '/api/scripts', ({ body }) => {
    const id = Number(form(body).id);
    S.scripts = S.scripts.filter((s) => s.id !== id);
    return reply('deleted\n');
  });
  on('POST', '/api/scripts/run', ({ body }) => {
    const script = findScript(form(body).id);
    if (!script) return fail('unknown script', 404);
    log('SCRIPT', 'info', `Script ${script.id} (${script.name}): run hook queued`);
    if (/sound\.play\("([^"]+)"/.test(script.script)) playSound(RegExp.$1);
    return reply('queued\n');
  });
  on('POST', '/api/scripts/control', ({ body }) => {
    const f = form(body);
    const script = findScript(f.id);
    const key = unhex(f.key_hex);
    const control = script?.ui.find((c) => c.key === key);
    if (!control) return fail('unknown control', 404);
    if (control.type === 'button') return reply('ui queued\n');
    const raw = unhex(f.value_hex);
    control.value = control.type === 'number' ? Number(raw) : control.type === 'boolean' ? raw === 'true' : raw;
    return reply('saved; config_change queued\n');
  });

  // Scenes
  // Scenes hold a full snapshot like src/config/scenes.cpp; recall restores it in this tab only.
  const snapshot = () => JSON.parse(JSON.stringify({ effects: S.effects, gains: S.gains, routingText: S.routingText }));
  const sceneJson = (scene) => {
    const snap = scene.snapshot;
    const edgeCount = (snap.routingText.match(/^edge=/gm) || []).length;
    const volumes = things().length - S.effects.length + snap.effects.length;
    return { id: scene.id, name: scene.name, effects: snap.effects.length, routes: edgeCount, volumes,
      channel: scene.channel, note: scene.note };
  };
  const sceneView = () => ({ scenes: S.scenes.map(sceneJson), active: S.activeScene, sequence: S.sceneSequence });
  function recallScene(scene) {
    const snap = JSON.parse(JSON.stringify(scene.snapshot));
    S.effects = snap.effects;
    S.nextEffect = Math.max(0, ...S.effects.map((fx) => effectNumber(fx.id))) + 1;
    S.gains = snap.gains;
    S.routingText = snap.routingText;
    tails.clear();
    S.activeScene = scene.id;
    S.sceneSequence += 1;
    log('SCENE', 'info', `recalled "${scene.name}" (${snap.effects.length} effects, ${parsedEdges().edges.length} routes)`);
  }
  on('GET', '/api/scenes', () => reply(sceneView()));
  on('GET', '/api/scenes/status', () => reply({ sequence: S.sceneSequence }));
  on('POST', '/api/scenes/save', ({ query }) => {
    const id = query.get('id');
    const name = unhex(query.get('name_hex')).trim();
    if (!id || !name) return reply({ error: 'scene id and name are required' }, 400);
    const fields = { name, channel: Number(query.get('channel') ?? -1), note: Number(query.get('note') ?? -1),
      snapshot: snapshot() };
    const scene = S.scenes.find((s) => s.id === id);
    if (scene) Object.assign(scene, fields); else S.scenes.push({ id, ...fields });
    S.activeScene = id;
    log('SCENE', 'info', `captured "${name}" (${S.effects.length} effects, ${parsedEdges().edges.length} routes)`);
    return reply({ ok: true });
  });
  on('POST', '/api/scenes/recall', ({ query }) => {
    const scene = S.scenes.find((s) => s.id === query.get('id'));
    if (!scene) return reply({ error: 'unknown scene' }, 404);
    recallScene(scene);
    return reply({ ok: true });
  });
  on('POST', '/api/scenes/bind', ({ query }) => {
    const scene = S.scenes.find((s) => s.id === query.get('id'));
    if (!scene) return reply({ error: 'unknown scene' }, 404);
    scene.channel = Number(query.get('channel'));
    scene.note = Number(query.get('note'));
    return reply({ ok: true });
  });
  on('DELETE', '/api/scenes/delete', ({ query }) => {
    S.scenes = S.scenes.filter((s) => s.id !== query.get('id'));
    if (S.activeScene === query.get('id')) S.activeScene = '';
    return reply({ ok: true });
  });

  // The demo has no connected desktop companion.
  on('POST', '/api/desktop/route', () => reply({ error: 'Desktop routing is unavailable in the demo.' }, 409));
  on('GET', '/api/desktop/route', () => reply({ error: 'Route result is unavailable.' }, 404));
  on('POST', '/api/desktop/update', () => reply({ error: 'Desktop update is unavailable in the demo.' }, 409));
  on('GET', '/api/desktop/update', ({ query }) => query.has('id')
    ? reply({ error: 'Desktop update result is unavailable.' }, 404)
    : reply({ error: 'Invalid request ID.' }, 400));
  on('GET', '/api/desktop/rules', () => reply({
    status: 'unavailable', routing_ok: null, rules: '# audiox desktop routes v1\n',
  }));
  on('PUT', '/api/desktop/rules', () => reply({ error: 'Desktop routing is unavailable in the demo.' }, 409));
  on('POST', '/api/desktop/inventory', () => reply({ error: 'Desktop discovery is unavailable in the demo.' }, 409));
  on('GET', '/api/desktop/inventory', ({ query }) => query.has('id')
    ? reply({ error: 'Discovery result is unavailable.' }, 404)
    : reply({ error: 'Invalid request ID.' }, 400));
  on('POST', '/api/desktop/default', () => reply({ error: 'Desktop default sink is unavailable in the demo.' }, 409));
  on('GET', '/api/desktop/default', ({ query }) => query.has('session')
    ? reply({ error: 'Desktop default sink is unavailable in the demo.' }, 409)
    : query.has('id') ? reply({ error: 'Default-sink result is unavailable.' }, 404)
    : reply({ error: 'Invalid request ID.' }, 400));

  // Bluetooth
  on('GET', '/api/bluetooth/devices', () => reply(bluetoothJson()));
  on('POST', '/api/bluetooth/scan', () => {
    if (S.btScanning) return reply({ ok: false, error: 'bluetooth is busy' }, 409);
    S.btScanning = true;
    S.nearbyPool.forEach((device, i) => setTimeout(() => {
      if (!S.bluetooth.some((d) => d.address === device.address)) S.bluetooth.push({ ...device, paired: false, connected: false });
    }, 1200 + i * 1600));
    setTimeout(() => { S.btScanning = false; }, 10000);
    return ok();
  });
  const btDevice = (body) => S.bluetooth.find((d) => d.address === form(body).address);
  on('POST', '/api/bluetooth/pair', ({ body }) => {
    const device = btDevice(body);
    if (!device) return reply({ ok: false, error: 'invalid bluetooth address' }, 400);
    S.btPairing = true;
    device.connecting = true;
    setTimeout(() => Object.assign(device, { paired: true, connected: true, connecting: false, auto_connect: true }, (S.btPairing = false, {})), 3000);
    return ok();
  });
  on('POST', '/api/bluetooth/connect', ({ body }) => {
    const device = btDevice(body);
    if (!device?.paired) return reply({ ok: false, error: 'device is not paired or is not a classic device' }, 400);
    device.connecting = true;
    setTimeout(() => Object.assign(device, { connected: true, connecting: false }), 2200);
    return ok();
  });
  on('POST', '/api/bluetooth/disconnect', ({ body }) => {
    const address = form(body).address;
    for (const d of S.bluetooth) if (!address || d.address === address) d.connected = false;
    return ok();
  });
  on('POST', '/api/bluetooth/unpair', ({ body }) => {
    const address = form(body).address;
    S.bluetooth = S.bluetooth.filter((d) => d.address !== address);
    return ok();
  });
  on('POST', '/api/bluetooth/auto-connect', ({ body }) => {
    const device = btDevice(body);
    if (!device?.paired) return reply({ ok: false, error: 'device is not a saved Classic Bluetooth device' }, 400);
    device.auto_connect = form(body).enabled === 'true' || form(body).enabled === '1';
    return ok();
  });

  // ---------------------------------------------------------------- gateway
  async function request(input, init = {}) {
    const url = new URL(typeof input === 'string' ? input : input.url, root.location.href);
    if (!url.pathname.startsWith('/api/')) return root.fetch(input, init);
    const method = String(init.method || 'GET').toUpperCase();
    await sleep(rand(15, 70));
    if (init.signal?.aborted) throw init.signal.reason ?? new DOMException('Aborted', 'AbortError');
    if (Date.now() < offlineUntil) {
      await sleep(Math.min(800, offlineUntil - Date.now()));
      throw new TypeError('Failed to fetch');
    }
    const path = url.pathname;
    for (const route of routes) {
      if (route.method !== method && !(route.method === 'GET' && method === 'HEAD')) continue;
      const match = typeof route.pattern === 'string' ? (route.pattern === path ? [path] : null) : route.pattern.exec(path);
      if (!match) continue;
      const rawBody = init.body;
      const body = await bodyText(rawBody instanceof Blob || rawBody instanceof ArrayBuffer ? '' : rawBody);
      return route.handler({ method, path, query: url.searchParams, body, rawBody, match });
    }
    const known = routes.some((route) => typeof route.pattern === 'string' ? route.pattern === path : route.pattern.test(path));
    return known ? fail('method not allowed', 405) : fail(`not found: ${path}`, 404);
  }

  function upload(url, body, { onProgress, onSent } = {}) {
    return new Promise((resolve) => {
      const total = Math.max(1, bodySize(body));
      const steps = 24;
      let step = 0;
      const timer = setInterval(() => {
        step += 1;
        onProgress?.(Math.round(total * step / steps), total);
        if (step < steps) return;
        clearInterval(timer);
        onSent?.();
        setTimeout(() => {
          if (url === '/api/update') {
            log('UPDATE', 'info', `validated update archive (${total} bytes); rebooting into the new image`);
            setTimeout(() => reboot(5), 300);
            resolve({ status: 200, text: 'update installed; rebooting\n' });
          } else if (url === '/api/config/restore') {
            setTimeout(() => reboot(5), 300);
            resolve({ status: 202, text: 'restore staged; rebooting\n' });
          } else {
            resolve({ status: 404, text: 'not found\n' });
          }
        }, 900);
      }, 60);
    });
  }

  function notify(message) {
    if (root.AudioxUI?.notify) root.AudioxUI.notify(message, 'warn', 'demo');
    else root.alert?.(message);
  }

  function download(url) {
    notify(url === '/api/config/backup'
      ? 'Backups are disabled in the live demo; on a real device this downloads a .tar.gz of every setting and sound.'
      : 'Downloads are disabled in the live demo.');
  }

  // The update flow downloads a real release archive from the public mirror.
  // Serve a synthetic AXU of the advertised size instead so the demo never pulls firmware.
  const realFetch = root.fetch.bind(root);
  const archiveSizes = new Map();
  root.fetch = async (input, init) => {
    const url = String(typeof input === 'string' ? input : input?.url || '');
    if (/\/updates\.json(\?|$)/.test(url)) {
      const response = await realFetch(input, init);
      const clone = response.clone();
      clone.json().then((manifest) => {
        for (const entry of Object.values(manifest || {})) {
          for (const asset of Object.values(entry?.assets || {})) archiveSizes.set(new URL(asset.url, url).href, asset.size);
        }
      }).catch(() => {});
      return response;
    }
    if (/\.axu(\?|$)/.test(url) && archiveSizes.has(url)) {
      const size = archiveSizes.get(url);
      const chunk = Math.ceil(size / 40);
      let sent = 0;
      const stream = new ReadableStream({
        async pull(controller) {
          await sleep(45);
          if (sent >= size) { controller.close(); return; }
          const n = Math.min(chunk, size - sent);
          const bytes = new Uint8Array(n);
          if (sent === 0) bytes.set(new TextEncoder().encode('AXUPDATE'));
          sent += n;
          controller.enqueue(bytes);
        },
      });
      return new Response(stream, { status: 200, headers: { 'Content-Length': String(size) } });
    }
    return realFetch(input, init);
  };

  function banner() {
    if (!root.document?.body || root.document.getElementById('demo-banner')) return;
    const bar = root.document.createElement('div');
    const style = root.document.createElement('style');
    style.textContent = '#demo-banner{position:sticky;top:0;z-index:10000;display:flex;gap:12px;align-items:center;' +
      'justify-content:center;flex-wrap:wrap;padding:7px 14px;font:13px/1.4 system-ui,sans-serif;color:#1b1300;' +
      'background:linear-gradient(90deg,#f7b733,#fc4a1a);box-shadow:0 2px 8px rgba(0,0,0,.35)}' +
      '#demo-banner strong{text-transform:uppercase;letter-spacing:.08em}' +
      '#demo-banner a{color:inherit;font-weight:600;text-decoration:underline}';
    root.document.head.append(style);
    bar.id = 'demo-banner';
    bar.setAttribute('role', 'note');
    bar.innerHTML = '<strong>Live demo</strong><span>Everything here is simulated in your browser &mdash; ' +
      'no AudioX device is connected and nothing you change is saved.</span>' +
      '<a href="../">Back to AudioX</a>';
    root.document.body.prepend(bar);
  }
  if (root.document) {
    if (root.document.readyState === 'loading') root.document.addEventListener('DOMContentLoaded', banner);
    else banner();
  }

  const api = { demo: true, request, upload, download, state: S, startedAt };
  root.AudioxApi = api;
  root.apiFetch = (input, init) => root.AudioxApi.request(input, init);
})(globalThis);
