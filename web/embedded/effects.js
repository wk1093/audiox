(() => {
  function parseJson(text) {
    try {
      return JSON.parse(text);
    } catch (_) {
      return null;
    }
  }

  function formBody(obj) {
    const params = new URLSearchParams();
    for (const [k, v] of Object.entries(obj)) {
      params.set(String(k), String(v));
    }
    return params.toString();
  }

  function stopCaptureSubscription(timer, unsubscribe) {
    if (timer) clearInterval(timer);
    unsubscribe?.();
  }

  function normalizeEffectId(v) {
    const id = String(v || '').trim();
    return /^fx_[a-zA-Z0-9_]+$/.test(id) ? id : '';
  }

  function toNumber(v, fallback = 0) {
    const n = Number(v);
    return Number.isFinite(n) ? n : fallback;
  }

  function toEnabled(v) {
    if (typeof v === 'boolean') return v;
    if (typeof v === 'number') return v !== 0;
    if (typeof v === 'string') {
      const s = v.trim().toLowerCase();
      if (!s) return false;
      if (s === '0' || s === 'false' || s === 'off' || s === 'no') return false;
      if (s === '1' || s === 'true' || s === 'on' || s === 'yes') return true;
      const n = Number(s);
      if (Number.isFinite(n)) return n !== 0;
      return true;
    }
    return !!v;
  }

  function paramMetaForType(type) {
    const t = String(type || 'gain').trim();
    if (t === 'cut') {
      return {
        channels: { label: 'Channels', min: 1, max: 16, step: 1, precision: 0 },
      };
    }
    if (t === 'pitch') {
      return {
        gain: { label: 'Input Gain', min: 0, max: 4, step: 0.01, precision: 2 },
        drive: { label: 'Semitones', min: -12, max: 12, step: 0.01, precision: 2 },
        clip: { label: 'Mix', min: 0, max: 1, step: 0.01, precision: 2 },
        output: { label: 'Output Gain', min: 0, max: 4, step: 0.01, precision: 2 },
      };
    }
    if (t === 'reverb') {
      return {
        gain: { label: 'Input Gain', min: 0, max: 4, step: 0.01, precision: 2 },
        drive: { label: 'Feedback', min: 0.05, max: 0.95, step: 0.01, precision: 2 },
        clip: { label: 'Damping', min: 0, max: 1, step: 0.01, precision: 2 },
        output: { label: 'Wet Mix', min: 0, max: 1, step: 0.01, precision: 2 },
      };
    }
    if (t === 'gate') {
      return {
        gain: { label: 'Threshold dB', min: -80, max: 0, step: 0.1, precision: 1 },
        drive: { label: 'Attack ms', min: 0.2, max: 100, step: 0.1, precision: 1 },
        clip: { label: 'Release ms', min: 5, max: 600, step: 1, precision: 0 },
        output: { label: 'Range dB', min: 0, max: 80, step: 0.1, precision: 1 },
      };
    }
    if (t === 'distortion') {
      return {
        gain: { label: 'Input Gain', min: 0, max: 4, step: 0.01, precision: 2 },
        drive: { label: 'Drive', min: 0, max: 8, step: 0.01, precision: 2 },
        clip: { label: 'Clip', min: 0.05, max: 1, step: 0.01, precision: 2 },
        output: { label: 'Output', min: 0, max: 4, step: 0.01, precision: 2 },
      };
    }
    return {
      gain: { label: 'Gain', min: 0, max: 4, step: 0.01, precision: 2 },
      drive: { label: 'Drive', min: 0, max: 8, step: 0.01, precision: 2 },
      clip: { label: 'Clip', min: 0, max: 1, step: 0.01, precision: 2 },
      output: { label: 'Output', min: 0, max: 4, step: 0.01, precision: 2 },
    };
  }

  function dynamicParamList(fx) {
    const params = fx?.params || {};
    const out = [];

    const explicit = Array.isArray(fx?.param_meta) ? fx.param_meta : [];
    for (const raw of explicit) {
      const name = String(raw?.name || '').trim();
      if (!name) continue;
      out.push({
        name,
        label: String(raw?.label || name),
        min: Number.isFinite(Number(raw?.min)) ? Number(raw.min) : 0,
        max: Number.isFinite(Number(raw?.max)) ? Number(raw.max) : 1,
        ...(normalizePluginId(fx?.type) ? {
          unit: String(raw.unit || ''),
          description: String(raw.description || ''),
          type: raw.type || 'float',
          step: Number(raw.step) > 0 ? Number(raw.step) : 0.01,
          precision: raw.type && raw.type !== 'float' ? 0 : 6,
          ...(raw.type === 'boolean' ? { options: ['Off', 'On'] } :
            raw.type === 'enum' && Array.isArray(raw.options) ? { options: raw.options } : {}),
        } : parameterHelp(name, fx?.type)),
        defaultValue: Number(raw.default),
        value: toNumber(params[name], Number(raw?.default) || 0),
      });
    }
    if (out.length || normalizePluginId(fx?.type)) {
      return out;
    }

    const fallback = paramMetaForType(fx?.type || 'gain');
    const keys = Object.keys(fallback);
    for (const key of keys) {
      const m = fallback[key];
      out.push({
        name: key,
        label: m.label,
        min: m.min,
        max: m.max,
        step: m.step,
        precision: m.precision,
        value: toNumber(params[key], m.min),
      });
    }
    return out;
  }

  const effectTypes = {
    gain: 'Gain', distortion: 'Distortion', pitch: 'Pitch Shift',
    reverb: 'Reverb', gate: 'Noise Gate', cut: 'Mute',
    compressor: 'Compressor', limiter: 'Limiter', eq: 'Parametric EQ',
    multiband: 'Multiband Compressor', noise_reduction: 'Noise Reduction',
    advanced_eq: 'Advanced EQ', bass_enhancer: 'Bass Enhancer', crossfeed: 'Crossfeed', maximizer: 'Maximizer',
    delay: 'Delay', looper: 'Looper', harp: 'Harp Synth', piano: 'Piano Synth (WIP)',
    primitive_synth: 'Primitive Synth', fm_synth: 'FM Synth', soundfont: 'SoundFont Synth',
  };
  const advancedEqFilters = ['Off', 'Peak', 'Low Shelf', 'High Shelf', 'Low Pass', 'High Pass', 'Band Pass', 'Notch', 'All Pass'];

  // Advanced EQ stores all 32 bands; only the first `bands` are processed or shown.
  function visibleParamList(fx) {
    const rows = dynamicParamList(fx);
    if (fx?.type === 'soundfont') return rows.filter(row => row.name !== 'preset');
    if (fx?.type !== 'advanced_eq') return rows;
    const count = Math.round(toNumber(fx.params?.bands, 0));
    return rows.filter(row => {
      const band = row.name.match(/^band(\d+)_/);
      return !band || Number(band[1]) <= count;
    });
  }

  const pluginStatusText = {
    starting: 'Plugin loading in the audio worker.',
    ready: 'Plugin running.',
    fault: 'Plugin fault: processing stopped. Reload the plugin from Plugins after fixing the cause.',
    unavailable: 'Plugin unavailable: it is not installed or failed to load. Install or reload it from Plugins.',
  };

  function normalizePluginId(value) {
    const id = String(value ?? '').trim();
    return /^[A-Za-z0-9][A-Za-z0-9_-]{0,63}$/.test(id) && !effectTypes[id] ? id : '';
  }

  function pluginAssetUrl(id) {
    const safe = normalizePluginId(id);
    return safe ? `/api/plugins/${encodeURIComponent(safe)}/assets/index.html` : '';
  }

  function effectName(fx) {
    return fx?.name || `${effectTypes[fx?.type] || (normalizePluginId(fx?.type) ? fx.type : 'Effect')} ${String(fx?.id || '').replace(/^fx_/, '')}`.trim();
  }

  function parameterHelp(name, type) {
    if (type === 'looper') {
      const descriptions = {
        pedal: 'Record, play, overdub, then return to playback. Send 1 on press and 0 on release.',
        stop: 'Stop playback without erasing the loop. Release before pressing again.',
        clear: 'Erase the recorded loop. Release before pressing again.',
        pedal_note: 'MIDI note for record/play/overdub, on any channel.',
        stop_note: 'MIDI note for stop, on any channel.',
        clear_note: 'MIDI note for clear, on any channel.',
        feedback: 'How much existing audio is retained while overdubbing.',
        level: 'Playback level of the recorded loop; live input remains audible.',
      };
      return { unit: '', description: descriptions[name] || '',
        ...(name.endsWith('_note') ? { type: 'integer', step: 1, precision: 0 } :
          ['pedal', 'stop', 'clear'].includes(name) ? { type: 'boolean', step: 1, precision: 0 } :
            { step: 0.01, precision: 2 }) };
    }
    const help = {
      __proto__: null,
      level: ['Level', 'x', 'Multiplies the signal level. 1 is unchanged; 0 silences it.'],
      input_gain: ['Input gain', 'x', 'Level entering the effect. 1 leaves the input unchanged.'],
      output_gain: ['Output gain', 'x', 'Level after processing. Reduce this if the result is too loud.'],
      drive: ['Drive', 'x', 'Pushes the distortion harder for a more saturated sound.'],
      clip: ['Clip threshold', '', 'Lower values clip the waveform sooner, adding more distortion.'],
      semitones: ['Pitch shift', 'st', 'Moves pitch down or up. 12 semitones is one octave.'],
      mix: ['Effect mix', '', 'Blends dry and processed sound. 0 is dry; 1 is fully processed. Delayed effects align their dry signal internally.'],
      noise_floor: ['Noise floor', '', 'Suppresses very quiet input in the pitch shifter. Increase to reduce low-level artifacts.'],
      wet_lpf_hz: ['Wet tone cutoff', 'Hz', 'Low-pass filter on the shifted signal. Lower values make it darker.'],
      quality: ['Quality', '', type === 'piano'
        ? 'High: full 3-string contact & 4096-tap board. Balanced: 2-string & 2048-tap (Recommended). Economy: lightweight synth.'
        : 'High: 8× overlap. Balanced: 4×. Economy: 2×. Lower modes use less CPU but may add artifacts. Changing mode clears the audio history.'],
      velocity_curve: ['Velocity curve', '', 'Controls how MIDI key velocity maps to hammer loudness and brightness. Lower boosts soft notes; higher widens dynamic contrast.'],
      feedback: ['Reverb length', '', 'Higher feedback makes the reverb tail last longer.'],
      damping: ['High-frequency damping', '', 'Higher values absorb more high frequencies for a darker reverb tail.'],
      wet_mix: ['Reverb mix', '', 'Blends the reverb with the original sound. 0 is dry; 1 is wet.'],
      threshold_db: ['Threshold', 'dB', 'The gate turns down signals quieter than this level.'],
      attack_ms: ['Attack', 'ms', 'How quickly the gate opens when input rises above the threshold.'],
      release_ms: ['Release', 'ms', 'How gradually the gate closes when input becomes quiet.'],
      range_db: ['Attenuation', 'dB', 'How much the gate reduces quiet input. Higher values silence more noise.'],
      channels: ['Channels', '', 'Number of audio channels. Changing this can remove routing sockets; check your connections.'],
      ratio: ['Ratio', ':1', 'Compression ratio above the threshold. 1 leaves dynamics unchanged.'],
      knee_db: ['Knee', 'dB', 'Width of the gradual transition into compression. 0 uses a hard knee.'],
      makeup_db: ['Makeup gain', 'dB', 'Gain after compression. Positive values can overload downstream effects or outputs.'],
      ceiling_db: ['Ceiling', 'dBFS', 'Maximum output sample peak; this is not a true-peak or intersample limiter.'],
      lookahead_ms: ['Lookahead', 'ms', 'Delays the signal so the limiter can react before peaks reach the output. Changing this clears its delay history.'],
      q: ['Q', '', 'Width of all three peaking EQ bands. Higher Q makes a narrower band.'],
      reduction_db: ['Noise reduction', 'dB', 'Maximum suppression of estimated stationary noise. High values can make speech sound watery.'],
      noise_floor_db: ['Noise floor', 'dBFS', 'Starting noise estimate. Set below the quietest speech you want to preserve.'],
      adaptation: ['Adaptation', '', 'How quickly the estimated noise floor tracks quiet background noise. 0 freezes the estimate.'],
      smoothing: ['Smoothing', '', 'Smooths spectral suppression across time to reduce musical noise.'],
      preamp_db: ['Preamp', 'dB', 'Gain applied before the bands. Lower it when boosting bands to avoid clipping.'],
      bands: ['Bands', '', 'Number of active bands, up to 32. Hidden bands keep their settings.'],
      amount_db: ['Amount', 'dB', 'Level of the generated bass harmonics added to the original signal.'],
      blend: ['Blend', '', 'Balance between even (positive) and odd (negative) harmonics.'],
      scope_hz: ['Scope', 'Hz', 'Only bass below this frequency is used to generate harmonics.'],
      floor_hz: ['Floor', 'Hz', 'Bass below this frequency is ignored when Floor is on, avoiding rumble.'],
      floor_active: ['Floor', '', 'Turns on the floor high-pass filter for the harmonics.'],
      listen: ['Listen', '', 'Outputs only the generated harmonics so you can tune them.'],
      fcut_hz: ['Cutoff', 'Hz', 'Frequency below which sound bleeds into the opposite channel.'],
      feed_db: ['Feed', 'dB', 'Crossfeed level. Higher values narrow the stereo image more.'],
      delay_ms: ['Delay', 'ms', 'Delay time in milliseconds. Set Feedback to 0 and Mix to 1 for a pure signal delay with no echo.'],
      decay: ['Decay', '', 'String sustain and decay time. Higher values let notes ring longer.'],
      brightness: ['Brightness', '', 'Controls high-frequency harmonic content and pluck/hammer tone.'],
      damping: ['Release damping', '', 'How quickly strings damp when you release a key. 0 lets notes ring freely.'],
      stereo_width: ['Stereo width', '', 'Spreads low and high notes across the stereo field.'],
      body: ['Body resonance', '', 'Adds subtle acoustic body warmth to the plucked strings.'],
      detune: ['Unison detune', '', type === 'primitive_synth'
        ? 'Spreads Supersaw voices apart in pitch and stereo width.'
        : 'Detunes the coupled unison string pair for natural acoustic warmth.'],
      hammer: ['Hammer thump', '', 'Level of the short percussive key-strike transient.'],
      waveform: ['Waveform', '', 'Oscillator waveform shape for the Primitive Synth.'],
      decay_ms: ['Decay', 'ms', 'How long the ADSR envelope takes to fall from peak to the sustain level.'],
      sustain: ['Sustain', '', 'Held amplitude level while a key remains pressed after the decay stage.'],
      cutoff_hz: ['Filter cutoff', 'Hz', 'Low-pass filter corner frequency. Lower values sound warmer and darker.'],
      resonance: ['Resonance', '', 'Emphasizes frequencies near the low-pass filter cutoff.'],
      ratio: ['Modulator ratio', 'x', 'Frequency ratio of the FM modulator relative to the note pitch.'],
      fm_depth: ['FM index', '', 'Amount of phase modulation applied by the modulator for brighter, richer harmonics.'],
      mod_decay_ms: ['Modulator decay', 'ms', 'How quickly the FM brightness envelope decays during a held note.'],
    }[name];
    const dynamics = type === 'compressor' || type === 'limiter' || type === 'multiband' || type === 'maximizer';
    const synth = type === 'harp' || type === 'piano' || type === 'primitive_synth' || type === 'fm_synth' || type === 'soundfont';
    const waveforms = ['Sine', 'Triangle', 'Saw', 'Supersaw', 'Square', 'Pulse'];
    if (type === 'maximizer' && name === 'threshold_db') {
      return { label: 'Threshold', unit: 'dB', step: 0.1, precision: 1,
        description: 'Input is boosted by the distance between this threshold and the ceiling, then peaks are limited.' };
    }
    if (type === 'maximizer' && name === 'ceiling_db') {
      return { label: 'Ceiling', unit: 'dBFS', step: 0.1, precision: 1,
        description: 'Maximum output sample peak after 2 ms lookahead limiting; not a true-peak limiter.' };
    }
    if (type === 'bass_enhancer' && name === 'drive') {
      return { label: 'Harmonics', unit: '', step: 0.01, precision: 2,
        description: 'Saturation driving the harmonic generator. Higher values add more harmonics.' };
    }
    if (type === 'bass_enhancer' && (name === 'floor_active' || name === 'listen')) {
      return { label: help[0], unit: '', description: help[2], options: ['Off', 'On'], step: 1, precision: 0 };
    }
    const aeq = type === 'advanced_eq' && name.match(/^band(\d+)_(type|hz|gain_db|q)$/);
    if (aeq) {
      const [, n, field] = aeq;
      return {
        type: field === 'type' ? 'integer' : 'float',
        label: `Band ${n} ${{ type: 'type', hz: 'frequency', gain_db: 'gain', q: 'Q' }[field]}`,
        unit: field === 'hz' ? 'Hz' : field === 'gain_db' ? 'dB' : '',
        description: {
          type: 'Filter shape. Gain applies to Peak and shelf filters; Q sets width or resonance.',
          hz: 'Center or corner frequency.',
          gain_db: 'Boost or cut for Peak and shelf filters.',
          q: 'Bandwidth. Higher Q is narrower; for shelves it sets the slope.',
        }[field],
        ...(field === 'type' ? { options: advancedEqFilters } : {}),
        step: field === 'type' ? 1 : field === 'q' ? 0.01 : 0.1,
        precision: field === 'type' ? 0 : field === 'q' ? 2 : 1,
      };
    }
    if (type === 'advanced_eq' && name === 'bands') {
      return { label: help[0], unit: '', description: help[2], type: 'integer', step: 1, precision: 0 };
    }
    if (type === 'fm_synth' && name === 'feedback') {
      return { label: 'Mod feedback', unit: '', step: 0.01, precision: 2,
        description: 'Modulator self-feedback for grittier or more complex harmonic spectra.' };
    }
    if (dynamics && name === 'threshold_db') help[2] = 'Signals above this dBFS level are compressed.';
    if (dynamics && name === 'attack_ms') help[2] = 'How quickly gain reduction responds to a rising signal.';
    if (dynamics && name === 'release_ms') help[2] = 'How gradually gain recovers after a peak.';
    if (synth && name === 'attack_ms') help[2] = 'How quickly each note rises from silence to peak level after key press.';
    if (synth && name === 'release_ms') help[2] = 'How gradually each note fades out after key release or pedal lift.';
    const band = name.match(/^(low|mid|high)_(hz|gain_db|threshold_db)$/);
    const bandHelp = band ? {
      unit: band[2] === 'hz' ? 'Hz' : 'dB',
      description: band[2] === 'hz' ? (type === 'multiband' ?
        'Crossover dividing the independently compressed bands.' : 'Center frequency of this peaking EQ band.') :
        band[2] === 'gain_db' ? 'Boost or cut around this band center.' : 'Signals above this level are compressed in this band.',
    } : {};
    return {
      ...(help ? { label: help[0], unit: help[1], description: help[2] } : { unit: '', description: '' }),
      ...bandHelp,
      ...((type === 'pitch' || type === 'piano') && name === 'quality' ? { options: ['High', 'Balanced', 'Economy'] } : {}),
      ...(type === 'primitive_synth' && name === 'waveform' ? { options: waveforms } : {}),
      step: name === 'preset' || ((type === 'pitch' || type === 'piano') && name === 'quality') || (type === 'primitive_synth' && name === 'waveform') || name === 'channels' || name.endsWith('_hz') ? 1 :
        name === 'noise_floor' ? 0.0001 : (type === 'harp' && name === 'decay') ? 0.001 :
        name.endsWith('_ms') || name.endsWith('_db') ? 0.1 : 0.01,
      precision: name === 'preset' || ((type === 'pitch' || type === 'piano') && name === 'quality') || (type === 'primitive_synth' && name === 'waveform') || name === 'channels' || name.endsWith('_hz') ? 0 :
        name === 'noise_floor' ? 4 : (type === 'harp' && name === 'decay') ? 3 :
        name.endsWith('_ms') || name.endsWith('_db') ? 1 : 2,
    };
  }

  class EffectsManager {
    constructor(setStatus, onLayoutChange = () => {}) {
      this.setStatus = typeof setStatus === 'function' ? setStatus : (() => {});
      this.onLayoutChange = onLayoutChange;
      this.effectsById = new Map();
      this.nodeById = new Map();
      this.textValues = new Map();
      this.panelEl = null;
      this.panelStatusEl = null;
      this.dialog = null;
      this.editorEl = null;
      this.editorStatusEl = null;
      this.editorTitleEl = null;
      this.openEffectId = '';
      this.captureEpoch = 0;
      this.ccPoll = null;
      this.ccUnsubscribe = null;
      this.notePoll = null;
      this.noteUnsubscribe = null;
      this.ccTarget = null;
      this.noteTarget = null;
      this.lastCcSeq = 0;
      this.lastNoteSeq = 0;
      this.paramUpdateTimers = new Map();
      this.mutationInFlight = 0;
      this.loadEpoch = 0;
      this.effectsSignature = '';
      this.nameDrafts = new Map();
      this.openSections = new Set();
      this.pluginCatalog = new Map();
      this.paramViews = new Map();
      this.customUiOpen = new Set();
      this.customUiViews = new Map();
      this.frames = new Map();
      this.messageListener = null;
      this.soundFontPresets = new Map();
    }

    setPluginCatalog(plugins) {
      const next = new Map();
      for (const plugin of Array.isArray(plugins) ? plugins : []) {
        const id = normalizePluginId(plugin?.id);
        if (id) next.set(id, plugin);
      }
      const signature = JSON.stringify([...next.entries()]);
      if (signature === this.catalogSignature) return;
      this.catalogSignature = signature;
      this.pluginCatalog = next;
      if (this.editorEl?.contains(document.activeElement) &&
          ['INPUT', 'TEXTAREA', 'SELECT'].includes(document.activeElement?.tagName)) {
        this.effectsSignature = '';
        return;
      }
      this.refreshAllNodes();
      this.renderPanel();
    }

    isPluginEffect(fx) {
      if (!fx || effectTypes[fx.type]) return false;
      return fx.plugin_status !== undefined || fx.plugin_ui !== undefined ||
        this.pluginCatalog.has(normalizePluginId(fx.type));
    }

    typeLabel(fx) {
      if (!this.isPluginEffect(fx)) return effectTypes[fx.type] || 'Effect';
      const plugin = this.pluginCatalog.get(normalizePluginId(fx.type));
      if (!plugin) return `Plugin: ${String(fx.type || 'unknown')}`;
      return `Plugin: ${plugin.name || plugin.id}${plugin.version ? ` ${plugin.version}` : ''}`;
    }

    appendPluginSection(card, fx) {
      const effectId = normalizeEffectId(fx.id);
      const status = typeof fx.plugin_status === 'string' ? fx.plugin_status : '';
      const statusEl = document.createElement('p');
      statusEl.className = `small fx-plugin-status ${pluginStatusText[status] ? status : 'unknown'}`;
      statusEl.setAttribute('role', 'status');
      statusEl.textContent = pluginStatusText[status] || 'Plugin status unknown. Reload the plugin from Plugins.';
      card.appendChild(statusEl);
      if (typeof fx.plugin_error === 'string' && fx.plugin_error.trim()) {
        const error = document.createElement('p');
        error.className = 'small fx-plugin-error';
        error.textContent = `Plugin error: ${fx.plugin_error}`;
        card.appendChild(error);
      }
      if (fx.plugin_ui !== true) {
        this.destroyFrame(effectId);
        return;
      }

      const section = document.createElement('div');
      section.className = 'fx-plugin-ui';
      const warning = document.createElement('p');
      warning.className = 'small fx-plugin-warning';
      warning.textContent = 'The custom UI runs scripts from the plugin package in a sandbox. A malicious package can show ' +
        'misleading controls; it can only change this effect\'s listed parameters. Open it only for plugins you trust.';
      const toggle = document.createElement('button');
      const host = this.customUiEl;
      host.className = 'fx-plugin-frame-host';
      const ready = status === 'ready' && !!pluginAssetUrl(fx.type);
      const view = {
        setOpen: (open) => {
          if (open && ready) {
            this.customUiOpen.add(effectId);
            this.openFrame(effectId, host);
          } else {
            if (!open) this.customUiOpen.delete(effectId);
            this.destroyFrame(effectId);
          }
          const isOpen = this.frames.has(effectId);
          host.hidden = !isOpen;
          toggle.textContent = isOpen ? 'Close custom UI' : 'Open custom UI';
          toggle.setAttribute('aria-expanded', isOpen ? 'true' : 'false');
          toggle.disabled = !ready && !isOpen;
          toggle.title = ready ? '' : 'The custom UI is available only while the plugin is running.';
        },
      };
      toggle.setAttribute('aria-label', `Custom UI for ${effectName(fx)}`);
      toggle.addEventListener('click', () => view.setOpen(!this.frames.has(effectId)));
      this.customUiViews.set(effectId, view);
      section.append(warning, toggle);
      card.appendChild(section);
      view.setOpen(ready && this.customUiOpen.has(effectId));
    }

    openFrame(effectId, host) {
      const fx = this.effectsById.get(effectId);
      const pluginId = normalizePluginId(fx?.type);
      const src = pluginAssetUrl(pluginId);
      if (!fx || !src) return;
      const existing = this.frames.get(effectId);
      if (existing?.pluginId === pluginId) {
        existing.iframe.title = `Custom UI for ${effectName(fx)}`;
        this.postParameters(effectId);
        return;
      }
      this.destroyFrame(effectId);
      const iframe = document.createElement('iframe');
      iframe.setAttribute('sandbox', 'allow-scripts');
      iframe.setAttribute('referrerpolicy', 'no-referrer');
      iframe.referrerPolicy = 'no-referrer';
      iframe.className = 'fx-plugin-frame';
      iframe.title = `Custom UI for ${effectName(fx)}`;
      const onLoad = () => this.postParameters(effectId);
      iframe.addEventListener('load', onLoad);
      iframe.src = src;
      host.appendChild(iframe);
      this.frames.set(effectId, { iframe, host, onLoad, pluginId });
      this.ensureMessageListener();
    }

    destroyFrame(effectId) {
      const entry = this.frames.get(effectId);
      if (!entry) return;
      this.frames.delete(effectId);
      entry.iframe.removeEventListener?.('load', entry.onLoad);
      if (typeof entry.iframe.remove === 'function') entry.iframe.remove();
      else entry.iframe.parentNode?.removeChild(entry.iframe);
      if (!this.frames.size) {
        this.removeMessageListener();
        this.customUiEl.hidden = true;
      }
    }

    destroyFrames() {
      for (const id of [...this.frames.keys()]) this.destroyFrame(id);
      this.customUiViews.clear();
    }

    closeCustomUis() {
      for (const [id, view] of this.customUiViews) {
        if (this.frames.has(id) || this.customUiOpen.has(id)) view.setOpen(false);
      }
      for (const id of [...this.frames.keys()]) this.destroyFrame(id);
      this.customUiOpen.clear();
    }

    ensureMessageListener() {
      if (this.messageListener || typeof window.addEventListener !== 'function') return;
      this.messageListener = event => this.handleFrameMessage(event);
      window.addEventListener('message', this.messageListener);
    }

    removeMessageListener() {
      if (!this.messageListener) return;
      window.removeEventListener?.('message', this.messageListener);
      this.messageListener = null;
    }

    frameParameters(fx) {
      const meta = [];
      const params = {};
      for (const raw of Array.isArray(fx?.param_meta) ? fx.param_meta : []) {
        const name = typeof raw?.name === 'string' ? raw.name : '';
        if (!name) continue;
        const row = { ...raw, name, label: String(raw.label || name), min: toNumber(raw.min, 0), max: toNumber(raw.max, 1),
          default: toNumber(raw.default, toNumber(raw.min, 0)) };
        meta.push(row);
        params[name] = toNumber(fx.params?.[name], row.default);
      }
      return { params, param_meta: meta };
    }

    postParameters(effectId) {
      const entry = this.frames.get(effectId);
      const target = entry?.iframe.contentWindow;
      const fx = this.effectsById.get(effectId);
      if (!target || !fx || typeof target.postMessage !== 'function') return;
      // Sandboxed frames have an opaque origin, so no narrower target origin can match.
      target.postMessage({ type: 'audiox:parameters', id: effectId, ...this.frameParameters(fx) }, '*');
    }

    handleFrameMessage(event) {
      if (!event || !event.source || event.origin !== 'null') return;
      let effectId = '';
      let entry = null;
      for (const [id, candidate] of this.frames) {
        if (candidate.iframe.contentWindow === event.source) {
          effectId = id;
          entry = candidate;
          break;
        }
      }
      if (!entry) return;
      const data = event.data;
      if (!data || typeof data !== 'object' || Array.isArray(data) || data.type !== 'audiox:set-param') return;
      const fx = this.effectsById.get(effectId);
      if (!fx || normalizePluginId(fx.type) !== entry.pluginId || fx.plugin_status !== 'ready') return;
      const param = data.param;
      const value = data.value;
      const meta = typeof param === 'string' && Array.isArray(fx.param_meta)
        ? fx.param_meta.find(row => row && row.name === param) : null;
      const min = Number(meta?.min);
      const max = Number(meta?.max);
      if (!meta || typeof value !== 'number' || !Number.isFinite(value) || !Number.isFinite(min) ||
          !Number.isFinite(max) || value < min || value > max ||
          (meta.type && meta.type !== 'float' && !Number.isInteger(value))) {
        this.setPanelStatus(`${effectName(fx)} custom UI sent an invalid parameter change; it was ignored.`, 'warn');
        return;
      }
      this.queueParamUpdate(effectId, param, value);
    }

    syncParamView(effectId, param, value) {
      const view = this.paramViews.get(`${effectId}\n${param}`);
      if (!view) return;
      if (document.activeElement !== view.number) view.number.value = String(value);
      if (document.activeElement !== view.slider) view.slider.value = String(value);
      if (view.meta) view.meta.textContent = `${view.row.label}: ${view.row.options?.[Math.round(value)] || toNumber(value, 0).toFixed(view.row.precision)}`;
    }

    mountPanel(panelEl, statusEl) {
      this.panelEl = panelEl || null;
      this.panelStatusEl = statusEl || null;
      this.renderPanel();
    }

    mountDialog(dialog, editorEl, titleEl, statusEl, closeButton, customUiEl) {
      this.dialog = dialog;
      this.editorEl = editorEl;
      this.editorTitleEl = titleEl;
      this.editorStatusEl = statusEl;
      this.customUiEl = customUiEl;
      closeButton.addEventListener('click', () => dialog.close());
      dialog.addEventListener('close', () => {
        const closedId = this.openEffectId;
        this.cancelMidiCapture();
        this.customUiOpen.delete(this.openEffectId);
        this.openEffectId = '';
        this.destroyFrames();
        customUiEl.hidden = true;
        this.paramViews.clear();
        editorEl.innerHTML = '';
        if (this.previousFocus?.isConnected !== false) this.previousFocus?.focus();
        else (this.panelEl.querySelector(`[data-effect-id="${closedId}"]`) ||
          this.panelEl.querySelector('button'))?.focus();
      });
      dialog.addEventListener('keydown', event => event.stopPropagation());
    }

    openEffect(effectId) {
      const id = normalizeEffectId(effectId);
      if (!this.dialog || !this.effectsById.has(id)) {
        this.setStatus('Effect controls are unavailable. Refresh the page and try again.', 'warn');
        return false;
      }
      if (id !== this.openEffectId) {
        this.cancelMidiCapture();
        this.destroyFrames();
        this.customUiEl.hidden = true;
      }
      if (!this.dialog.open) this.previousFocus = document.activeElement;
      this.openEffectId = id;
      this.editorStatusEl.textContent = 'Parameter changes save automatically; names require Save name. MIDI Learn is beside each control.';
      this.renderPanel();
      if (!this.dialog.open) this.dialog.showModal();
      return true;
    }

    cancelMidiCapture() {
      this.captureEpoch++;
      stopCaptureSubscription(this.ccPoll, this.ccUnsubscribe);
      stopCaptureSubscription(this.notePoll, this.noteUnsubscribe);
      this.ccPoll = this.notePoll = null;
      this.ccUnsubscribe = this.noteUnsubscribe = null;
      this.ccTarget = this.noteTarget = null;
    }

    setPanelStatus(text, kind = '') {
      const host = this.openEffectId ? this.editorStatusEl : this.panelStatusEl;
      if (!host) {
        return;
      }
      host.textContent = AudioxUI.formatMessage(text);
      host.className = `small ${kind}`.trim();
      if (kind === 'warn') this.setStatus(text, kind);
    }

    displayName(id) {
      return effectName(this.effectsById.get(id) || { id });
    }

    parameterName(id, param) {
      return dynamicParamList(this.effectsById.get(id)).find(row => row.name === param)?.label || param;
    }

    appendParameterControl(parent, row, fx) {
      const control = document.createElement('div');
      control.className = 'fx-parameter';
      const label = document.createElement('label');
      const inputId = `${fx.id}-${row.name}-value`;
      label.htmlFor = inputId;
      label.textContent = row.label + (row.unit ? ` (${row.unit})` : '');
      const heading = document.createElement('div');
      heading.className = 'fx-param-heading';
      heading.appendChild(label);
      const info = document.createElement('details');
      info.className = 'fx-param-info';
      const infoToggle = document.createElement('summary');
      infoToggle.textContent = 'i';
      infoToggle.setAttribute('aria-label', `Help for ${row.label}`);
      const help = document.createElement('p');
      help.className = 'small fx-param-help';
      help.id = `${inputId}-help`;
      help.textContent = row.description || (this.isPluginEffect(fx) ? '' :
        `Adjust ${row.label.toLowerCase()} between ${row.min} and ${row.max}.`);
      infoToggle.title = help.textContent;
      info.addEventListener('keydown', event => {
        if (event.key === 'Escape') {
          info.open = false;
          infoToggle.focus();
          event.stopPropagation();
        }
      });
      info.append(infoToggle, help);
      if (row.description || !this.isPluginEffect(fx)) heading.appendChild(info);
      control.appendChild(heading);
      const inputs = document.createElement('div');
      inputs.className = 'fx-param-inputs';
      const slider = document.createElement('input');
      slider.type = 'range';
      slider.setAttribute('aria-label', `${row.label} slider for ${effectName(fx)}`);
      const number = document.createElement(row.options ? 'select' : 'input');
      if (row.options) {
        row.options.forEach((name, value) => {
          const option = document.createElement('option');
          option.value = String(value);
          option.textContent = name;
          number.appendChild(option);
        });
      } else number.type = 'number';
      number.id = inputId;
      for (const input of [slider, number]) {
        input.min = String(row.min);
        input.max = String(row.max);
        input.step = String(row.step);
        input.value = String(row.value);
        input.title = help.textContent;
        input.setAttribute('aria-describedby', help.id);
      }
      const save = value => {
        number.value = String(value);
        slider.value = String(value);
        this.queueParamUpdate(fx.id, row.name, value);
      };
      slider.addEventListener('input', () => save(Number(slider.value)));
      number.addEventListener('change', () => {
        const value = Number(number.value);
        if (!number.value.trim() || !Number.isFinite(value) || value < row.min || value > row.max ||
          ((row.type === 'integer' || row.name === 'channels' || row.options) && !Number.isInteger(value))) {
          this.setPanelStatus(`${row.label} must be ${row.name === 'channels' ? 'a whole number ' : ''}between ${row.min} and ${row.max}.`, 'warn');
          return;
        }
        save(value);
      });
      const reset = document.createElement('button');
      reset.className = 'flat';
      reset.textContent = 'Reset';
      reset.setAttribute('aria-label', `Reset ${row.label} for ${effectName(fx)}`);
      reset.title = `Factory default: ${row.defaultValue}${row.unit ? ` ${row.unit}` : ''}`;
      reset.disabled = !Number.isFinite(row.defaultValue);
      reset.addEventListener('click', () => save(row.defaultValue));
      if (row.options) inputs.append(number, reset);
      else inputs.append(slider, number, reset);
      control.appendChild(inputs);
      parent.appendChild(control);
      this.paramViews.set(`${fx.id}\n${row.name}`, { slider, number, row, meta: null });
      return control;
    }

    appendTextControls(parent, fx) {
      for (const text of Array.isArray(fx.text_controls) ? fx.text_controls : []) {
        const control = document.createElement('div');
        control.className = 'fx-parameter';
        const label = document.createElement('label');
        const input = document.createElement('input');
        const key = `${fx.id}\n${text.name}`;
        input.id = `${fx.id}-${text.name}-text`;
        input.type = 'text';
        input.maxLength = 255;
        input.value = this.textValues.get(key) ?? String(text.default || '');
        input.title = String(text.description || '');
        label.htmlFor = input.id;
        label.textContent = String(text.label || text.name);
        input.addEventListener('input', () => {
          this.textValues.set(key, input.value);
          this.refreshAllNodes();
        });
        const reset = document.createElement('button');
        reset.className = 'flat';
        reset.textContent = 'Reset';
        reset.addEventListener('click', () => {
          input.value = String(text.default || '');
          this.textValues.set(key, input.value);
          this.refreshAllNodes();
        });
        control.append(label, input, reset);
        parent.appendChild(control);
      }
    }

    appendApoControls(parent, fx) {
      const row = document.createElement('div');
      row.className = 'fx-map-row';
      const meta = document.createElement('div');
      meta.className = 'fx-map-meta';
      meta.textContent = 'Equalizer APO / EasyEffects preset';
      const file = document.createElement('input');
      file.type = 'file';
      file.accept = '.txt,text/plain';
      file.hidden = true;
      const importBtn = document.createElement('button');
      importBtn.textContent = 'Import APO';
      importBtn.setAttribute('aria-label', `Import Equalizer APO file into ${effectName(fx)}`);
      importBtn.title = 'Replaces the preamp and bands with the Preamp and Filter lines from an Equalizer APO text file.';
      importBtn.addEventListener('click', () => file.click());
      file.addEventListener('change', async () => {
        const chosen = file.files?.[0];
        file.value = '';
        if (!chosen) return;
        if (chosen.size > 49152) {
          this.setPanelStatus('That file is too large for an Equalizer APO preset (48 KB maximum).', 'warn');
          return;
        }
        if (!await window.AudioxUI.confirm(`Replace the bands of ${effectName(fx)} with ${chosen.name}?`, {
          title: 'Import Equalizer APO file?', label: 'Import',
        })) return;
        try {
          importBtn.disabled = true;
          const result = await this.importApo(fx.id, await chosen.text());
          const notes = (result.warnings || []).join(' ');
          this.setPanelStatus(`Imported ${result.bands} band${result.bands === 1 ? '' : 's'} into ${this.displayName(fx.id)}.` +
            (notes ? ` ${notes}` : ''), notes ? 'warn' : 'ok');
        } catch (error) {
          this.setPanelStatus(String(error?.message || error), 'warn');
        } finally {
          importBtn.disabled = false;
        }
      });
      const exportBtn = document.createElement('button');
      exportBtn.className = 'flat';
      exportBtn.textContent = 'Export';
      exportBtn.setAttribute('aria-label', `Export ${effectName(fx)} as an Equalizer APO file`);
      exportBtn.addEventListener('click', async () => {
        try {
          const res = await apiFetch(`/api/effect/apo?id=${encodeURIComponent(fx.id)}`, { method: 'GET' });
          if (!res.ok) throw new Error((await res.text()).trim() || `Export failed (${res.status}).`);
          const link = document.createElement('a');
          link.href = URL.createObjectURL(new Blob([await res.text()], { type: 'text/plain' }));
          link.download = `${effectName(fx).replace(/[^A-Za-z0-9_-]+/g, '_')}.txt`;
          link.click();
          setTimeout(() => URL.revokeObjectURL(link.href), 1000);
        } catch (error) {
          this.setPanelStatus(String(error?.message || error), 'warn');
        }
      });
      row.append(meta, importBtn, exportBtn, file);
      parent.appendChild(row);
    }

    async importApo(effectId, text) {
      this.loadEpoch++;
      this.mutationInFlight++;
      try {
        const res = await apiFetch(`/api/effect/apo?id=${encodeURIComponent(effectId)}`, {
          method: 'POST',
          headers: { 'Content-Type': 'text/plain; charset=utf-8' },
          body: text,
        });
        const raw = await res.text();
        let data = null;
        try { data = JSON.parse(raw); } catch { /* plain-text error */ }
        if (!res.ok || !data?.ok) {
          const warnings = Array.isArray(data?.warnings) ? ` ${data.warnings.join(' ')}` : '';
          throw new Error(`${data?.error || raw.trim() || `Import failed (${res.status}).`}${warnings}`);
        }
        await this.loadEffects();
        return data;
      } finally {
        this.mutationInFlight--;
      }
    }

    rememberSection(section, key) {
      section.open = this.openSections.has(key);
      section.addEventListener('toggle', () => {
        if (section.open) this.openSections.add(key);
        else this.openSections.delete(key);
      });
    }

    async soundFontRequest(url, options = {}) {
      const response = await apiFetch(url, options);
      const text = await response.text();
      if (!response.ok) throw new Error(`SoundFont request failed: ${response.status} ${text}`);
      const result = parseJson(text);
      if (!result) throw new Error('Invalid SoundFont response');
      return result;
    }

    soundFontNameHex(name) {
      return [...new TextEncoder().encode(name)].map(byte => byte.toString(16).padStart(2, '0')).join('');
    }

    async appendSoundFontSection(card, fx) {
      const section = document.createElement('div');
      section.className = 'fx-soundfont';
      const status = document.createElement('p');
      status.className = 'small';
      status.textContent = fx.soundfont && !fx.soundfont_loaded
        ? `SoundFont unavailable: ${fx.soundfont}. Upload the missing file or choose another.`
        : 'Upload an SF2 file (up to 64 MiB), then choose a font and preset. No bank is bundled.';
      const font = document.createElement('select');
      font.setAttribute('aria-label', `SoundFont for ${effectName(fx)}`);
      const preset = document.createElement('select');
      preset.setAttribute('aria-label', `SoundFont preset for ${effectName(fx)}`);
      const apply = document.createElement('button');
      apply.textContent = 'Load SoundFont';
      apply.disabled = true;
      const file = document.createElement('input');
      file.type = 'file';
      file.accept = '.sf2';
      file.setAttribute('aria-label', 'Upload SoundFont');
      const refresh = document.createElement('button');
      refresh.textContent = 'Refresh SoundFonts';
      section.append(status, font, preset, apply, file, refresh);
      card.appendChild(section);

      let presetEpoch = 0;
      const loadPresets = async () => {
        const epoch = ++presetEpoch;
        const name = font.value;
        apply.disabled = true;
        preset.innerHTML = '';
        if (!name) return;
        let request = this.soundFontPresets.get(name);
        if (!request) {
          request = this.soundFontRequest(`/api/soundfonts/presets?name_hex=${this.soundFontNameHex(name)}`);
          this.soundFontPresets.set(name, request);
        }
        let data;
        try { data = await request; }
        catch (error) { this.soundFontPresets.delete(name); throw error; }
        if (epoch !== presetEpoch) return;
        if (!Array.isArray(data.presets)) throw new Error('Invalid SoundFont preset list');
        for (const row of data.presets) {
          const option = document.createElement('option');
          option.value = String(row.index);
          option.textContent = `${row.name} (bank ${row.bank}, program ${row.program})`;
          preset.appendChild(option);
        }
        preset.value = String(name === fx.soundfont ? toNumber(fx.params?.preset) : 0);
        apply.disabled = !preset.children.length;
      };
      const loadFonts = async (selected = fx.soundfont) => {
        const data = await this.soundFontRequest('/api/soundfonts');
        if (!Array.isArray(data.soundfonts)) throw new Error('Invalid SoundFont list');
        font.innerHTML = '';
        const placeholder = document.createElement('option');
        placeholder.value = '';
        placeholder.textContent = 'Choose a SoundFont';
        font.appendChild(placeholder);
        for (const name of data.soundfonts) {
          const option = document.createElement('option');
          option.value = name;
          option.textContent = name;
          font.appendChild(option);
        }
        font.value = selected || '';
        await loadPresets();
      };
      const report = error => {
        status.textContent = String(error);
        this.setPanelStatus(String(error), 'warn');
      };
      font.addEventListener('change', () => loadPresets().catch(report));
      refresh.addEventListener('click', () => {
        this.soundFontPresets.clear();
        return loadFonts(font.value).catch(report);
      });
      apply.addEventListener('click', async () => {
        apply.disabled = true;
        this.loadEpoch++;
        this.mutationInFlight++;
        try {
          await this.postSet({ id: fx.id, soundfont_hex: this.soundFontNameHex(font.value),
            param: 'preset', value: preset.value });
          await this.loadEffects();
          this.setPanelStatus('SoundFont loaded', 'ok');
        } catch (error) { report(error); }
        finally { this.mutationInFlight--; apply.disabled = false; }
      });
      file.addEventListener('change', async () => {
        const selected = file.files?.[0];
        if (!selected) return;
        file.disabled = true;
        try {
          if (!/^[A-Za-z0-9 _.-]+\.sf2$/i.test(selected.name) || selected.name.startsWith('.') ||
              new TextEncoder().encode(selected.name).length >= 160)
            throw new Error('Use an .sf2 filename with letters, numbers, spaces, dots, underscores or hyphens (under 160 bytes).');
          if (!selected.size || selected.size > 64 * 1024 * 1024)
            throw new Error('SoundFont must be nonempty and no larger than 64 MiB.');
          status.textContent = 'Uploading SoundFont...';
          await this.soundFontRequest(`/api/soundfonts/upload?name_hex=${this.soundFontNameHex(selected.name)}`,
            { method: 'PUT', headers: { 'Content-Type': 'application/octet-stream' }, body: selected });
          this.soundFontPresets.delete(selected.name);
          await loadFonts(selected.name);
          status.textContent = 'Uploaded. Choose a preset and click Load SoundFont.';
        } catch (error) { report(error); }
        finally { file.disabled = false; file.value = ''; }
      });
      try { await loadFonts(); } catch (error) { report(error); }
    }

    appendLooperSection(card, fx) {
      const section = document.createElement('div');
      section.className = 'fx-map-row';
      for (const [param, label] of [['pedal', 'Record / Play / Overdub'], ['stop', 'Stop'], ['clear', 'Clear']]) {
        const button = document.createElement('button');
        button.textContent = label;
        button.addEventListener('click', async () => {
          button.disabled = true;
          try {
            await this.setParam(fx.id, param, 1);
            await new Promise(resolve => setTimeout(resolve, 250));
            await this.setParam(fx.id, param, 0);
          } catch (error) {
            this.setStatus(`Looper ${label} failed: ${error}`, 'warn');
          } finally { button.disabled = false; }
        });
        section.appendChild(button);
      }
      card.appendChild(section);
    }

    renderPanel(force = true) {
      if (!this.panelEl) {
        return;
      }

      const effects = [...this.effectsById.values()]
        .filter((fx) => normalizeEffectId(fx?.id))
        .sort((a, b) => String(a.id).localeCompare(String(b.id)));

      if (!effects.length) {
        if (this.openEffectId) this.dialog.close();
        this.panelEl.innerHTML = '';
        this.launcherSignature = '';
        const empty = document.createElement('div');
        empty.className = 'small';
        empty.textContent = 'No effects. Add a processor from the Routing menu.';
        this.panelEl.appendChild(empty);
        return;
      }

      const launcherSignature = JSON.stringify(effects.map(fx => [fx.id, effectName(fx), this.typeLabel(fx)]));
      if (launcherSignature !== this.launcherSignature) {
        this.launcherSignature = launcherSignature;
        this.panelEl.innerHTML = '';
        for (const fx of effects) {
          const button = document.createElement('button');
          button.className = 'fx-launcher flat';
          button.setAttribute('aria-haspopup', 'dialog');
          button.setAttribute('aria-controls', 'effect-dialog');
          button.setAttribute('data-effect-id', fx.id);
          button.textContent = `${effectName(fx)} · ${this.typeLabel(fx)}`;
          button.addEventListener('click', () => this.openEffect(fx.id));
          this.panelEl.appendChild(button);
        }
      }
      if (!this.openEffectId) return;
      const selected = this.effectsById.get(this.openEffectId);
      if (!selected) {
        this.dialog.close();
        return;
      }
      const signature = JSON.stringify({ ...selected, params: {
        channels: selected.params?.channels, bands: selected.params?.bands, preset: selected.params?.preset,
      } });
      if (!force && signature === this.editorSignature) {
        for (const row of visibleParamList(selected)) this.syncParamView(selected.id, row.name, row.value);
        this.postParameters(selected.id);
        return;
      }
      this.editorSignature = signature;
      if (!this.isPluginEffect(selected)) this.destroyFrames();
      this.editorTitleEl.textContent = effectName(selected);
      this.editorEl.innerHTML = '';
      this.paramViews.clear();
      this.customUiViews.clear();
      {
        const fx = selected;
        const effectId = normalizeEffectId(fx.id);
        const params = fx.params || {};
        const midi = fx.midi || {};
        const isCut = fx.type === 'cut';
        const cc = midi.cc || {};
        const light = midi.light || {};
        const paramList = visibleParamList(fx);
        const enabled = toEnabled(fx.enabled);

        const card = document.createElement('section');
        card.className = 'card fx-card';

        const header = document.createElement('div');
        header.className = 'fx-card-head';
        header.textContent = effectName(fx);
        card.appendChild(header);
        const typeLabel = document.createElement('p');
        typeLabel.className = 'small';
        typeLabel.textContent = this.typeLabel(fx);
        card.appendChild(typeLabel);
        if (this.isPluginEffect(fx)) this.appendPluginSection(card, fx);
        if (fx.type === 'soundfont') this.appendSoundFontSection(card, fx);
        if (fx.type === 'looper') this.appendLooperSection(card, fx);

        const renameRow = document.createElement('div');
        renameRow.className = 'fx-name-row';
        const name = document.createElement('input');
        name.type = 'text';
        name.maxLength = 63;
        name.value = this.nameDrafts.get(effectId) ?? fx.custom_name ?? '';
        name.placeholder = effectName({ ...fx, name: '' });
        name.setAttribute('aria-label', `Name for ${effectName(fx)}`);
        name.addEventListener('input', () => this.nameDrafts.set(effectId, name.value));
        const rename = document.createElement('button');
        rename.textContent = 'Save name';
        rename.setAttribute('aria-label', `Save name for ${effectName(fx)}`);
        rename.addEventListener('click', async () => {
          try {
            rename.disabled = true;
            await this.setName(effectId, name.value.trim());
          } catch (error) {
            this.setPanelStatus(String(error), 'warn');
          } finally {
            rename.disabled = false;
          }
        });
        renameRow.append(name, rename);
        card.appendChild(renameRow);

        const enabledRow = document.createElement('div');
        enabledRow.className = 'fx-map-row';
        const enabledMeta = document.createElement('div');
        enabledMeta.className = 'fx-map-meta';
        enabledMeta.textContent = isCut
          ? `State: ${enabled ? 'Muted' : 'Passing'}`
          : `State: ${enabled ? 'Enabled' : 'Bypassed'}`;
        const enabledBtn = document.createElement('button');
        enabledBtn.textContent = isCut ? (enabled ? 'Unmute' : 'Mute') : (enabled ? 'Bypass' : 'Enable');
        enabledBtn.addEventListener('click', async () => {
          try {
            enabledBtn.disabled = true;
            await this.setEnabled(effectId, !toEnabled(this.effectsById.get(effectId)?.enabled));
            const nowEnabled = toEnabled(this.effectsById.get(effectId)?.enabled);
            this.setPanelStatus(isCut
              ? `${this.displayName(effectId)} ${nowEnabled ? 'muted' : 'passing'}`
              : `${this.displayName(effectId)} ${nowEnabled ? 'enabled' : 'bypassed'}`, 'ok');
          } catch (err) {
            this.setPanelStatus(String(err), 'warn');
          } finally {
            enabledBtn.disabled = false;
          }
        });
        enabledRow.appendChild(enabledMeta);
        enabledRow.appendChild(enabledBtn);
        card.appendChild(enabledRow);
        if (fx.midi_capable) {
          const hookMode = toNumber(fx.midi_hook, 0);
          const midiActive = !!fx.midi_active;
          const hookRow = document.createElement('div');
          hookRow.className = 'fx-map-row';
          const hookMeta = document.createElement('div');
          hookMeta.className = 'fx-map-meta';
          hookMeta.textContent = 'Keyboard MIDI';
          const hookSelect = document.createElement('select');
          hookSelect.setAttribute('aria-label', `MIDI channel hook for ${effectName(fx)}`);
          for (const [val, text] of [['1', 'Instrument (Toggle)'], ['2', 'Always Follow'],
            ['3', 'Controller (All Channels)'], ['0', 'Off']]) {
            if (fx.type === 'looper' && val === '1') continue;
            const opt = document.createElement('option');
            opt.value = val;
            opt.textContent = text;
            hookSelect.appendChild(opt);
          }
          hookSelect.value = String(hookMode);
          hookSelect.addEventListener('change', async () => {
            try {
              hookSelect.disabled = true;
              await this.setMidiHook(effectId, Number(hookSelect.value));
              this.setPanelStatus(`Updated MIDI hook for ${this.displayName(effectId)}`, 'ok');
            } catch (err) {
              this.setPanelStatus(String(err), 'warn');
            } finally {
              hookSelect.disabled = false;
            }
          });
          hookRow.append(hookMeta, hookSelect);
          if (hookMode === 1) {
            const actBtn = document.createElement('button');
            actBtn.className = midiActive ? 'primary' : '';
            actBtn.textContent = midiActive ? 'Active (Switch to Sampler)' : 'Activate on Keyboard';
            actBtn.addEventListener('click', async () => {
              try {
                actBtn.disabled = true;
                await this.toggleKeyboardInstrument(effectId);
              } catch (err) {
                this.setPanelStatus(String(err), 'warn');
              } finally {
                actBtn.disabled = false;
              }
            });
            hookRow.appendChild(actBtn);
          }
          card.appendChild(hookRow);
        }
        if (fx.type === 'advanced_eq') this.appendApoControls(card, fx);

        const mapping = document.createElement('details');
        mapping.className = 'fx-midi-details';
        this.rememberSection(mapping, `${effectId}-midi`);
        const summary = document.createElement('summary');
        summary.textContent = 'Pad lighting';
        mapping.appendChild(summary);
        for (const row of paramList) {
          const bandStart = row.name.match(/^band(\d+)_type$/);
          if (fx.type === 'advanced_eq' && bandStart) {
            const heading = document.createElement('h4');
            heading.className = 'fx-band-heading';
            heading.textContent = `Band ${bandStart[1]}`;
            card.appendChild(heading);
          }
          const control = this.appendParameterControl(card, row, fx);
          const line = document.createElement('div');
          line.className = 'fx-map-row';

          const left = document.createElement('div');
          left.className = 'fx-map-meta';
          left.textContent = 'MIDI';

          const badge = document.createElement('span');
          const rowCc = toNumber(cc[row.name], -1);
          badge.className = `fx-map-badge${rowCc >= 0 ? '' : ' unset'}`;
          badge.textContent = rowCc >= 0 ? `CC ${rowCc}` : 'unmapped';

          const mapBtn = document.createElement('button');
          mapBtn.textContent = this.ccTarget?.effectId === effectId && this.ccTarget.param === row.name
            ? 'Listening…' : 'MIDI Learn';
          mapBtn.setAttribute('aria-label', `Map MIDI CC to ${row.label} for ${effectName(fx)}`);
          mapBtn.disabled = isCut && row.name === 'channels';
          mapBtn.addEventListener('click', async () => {
            if (await this.beginCcCapture(effectId, row.name))
              this.setPanelStatus(`Move a MIDI CC for ${effectName(fx)}: ${row.label}`, 'ok');
          });

          const clearBtn = document.createElement('button');
          clearBtn.className = 'flat';
          clearBtn.textContent = 'Clear';
          clearBtn.setAttribute('aria-label', `Clear MIDI CC for ${row.label} on ${effectName(fx)}`);
          clearBtn.disabled = rowCc < 0;
          clearBtn.addEventListener('click', async () => {
            const ccNum = rowCc;
            if (ccNum < 0) {
              return;
            }
            if (!await window.AudioxUI.confirm(`Remove the MIDI CC ${ccNum} mapping for ${effectName(fx)}: ${row.label}?`, {
              title: 'Remove MIDI mapping?', label: 'Remove mapping',
            })) return;
            try {
              await this.deleteEffectCc(ccNum);
              this.setPanelStatus(`Cleared CC ${ccNum}`, 'ok');
            } catch (err) {
              this.setPanelStatus(String(err), 'warn');
            }
          });

          line.appendChild(left);
          line.appendChild(badge);
          line.appendChild(mapBtn);
          line.appendChild(clearBtn);
          control.appendChild(line);
        }
        if (this.isPluginEffect(fx)) this.appendTextControls(card, fx);

        const bypassRow = document.createElement('div');
        bypassRow.className = 'fx-map-row';
        const bypassMeta = document.createElement('div');
        bypassMeta.className = 'fx-map-meta';
        bypassMeta.textContent = isCut ? 'Mute Toggle'
          : (toNumber(fx.midi_hook, 0) === 1 ? 'Instrument Toggle' : 'Bypass Toggle');
        const note = toNumber(midi.toggle_note, -1);
        const bypassBadge = document.createElement('span');
        bypassBadge.className = `fx-map-badge${note >= 0 ? '' : ' unset'}`;
        bypassBadge.textContent = note >= 0 ? `Note ${note}` : 'unmapped';
        const bypassMap = document.createElement('button');
        bypassMap.textContent = this.noteTarget?.effectId === effectId ? 'Listening…' : 'MIDI Learn';
        bypassMap.setAttribute('aria-label', `Map MIDI note to ${isCut ? 'mute' : 'bypass'} for ${effectName(fx)}`);
        bypassMap.addEventListener('click', async () => {
          if (await this.beginNoteCapture(effectId))
            this.setPanelStatus(`Press a MIDI note for ${effectName(fx)} ${isCut ? 'mute' : 'bypass'}`, 'ok');
        });
        const bypassClear = document.createElement('button');
        bypassClear.className = 'flat';
        bypassClear.textContent = 'Clear';
        bypassClear.disabled = note < 0;
        bypassClear.addEventListener('click', async () => {
          if (note < 0) {
            return;
          }
          if (!await window.AudioxUI.confirm(`Remove the MIDI toggle mapping for ${effectName(fx)}?`, {
            title: 'Remove MIDI mapping?', label: 'Remove mapping',
          })) return;
          try {
            await this.deleteEffectToggle(note);
            this.setPanelStatus(`Cleared bypass note ${note}`, 'ok');
          } catch (err) {
            this.setPanelStatus(String(err), 'warn');
          }
        });
        bypassRow.appendChild(bypassMeta);
        bypassRow.appendChild(bypassBadge);
        bypassRow.appendChild(bypassMap);
        bypassRow.appendChild(bypassClear);
        enabledRow.appendChild(bypassRow);

        const lightRow = document.createElement('div');
        lightRow.className = 'fx-map-row';
        const lightMeta = document.createElement('div');
        lightMeta.className = 'fx-map-meta';
        lightMeta.textContent = isCut ? 'LED Colors (muted / passing)' : 'LED Colors (enabled / bypassed)';

        const enabledInput = document.createElement('input');
        enabledInput.type = 'number';
        enabledInput.min = '0';
        enabledInput.max = '127';
        enabledInput.step = '1';
        enabledInput.value = String(toNumber(light.enabled_vel, 0));
        enabledInput.setAttribute('aria-label', `${effectName(fx)} ${isCut ? 'muted' : 'enabled'} LED velocity`);
        enabledInput.style.width = '62px';

        const bypassedInput = document.createElement('input');
        bypassedInput.type = 'number';
        bypassedInput.min = '0';
        bypassedInput.max = '127';
        bypassedInput.step = '1';
        bypassedInput.value = String(toNumber(light.bypassed_vel, 0));
        bypassedInput.setAttribute('aria-label', `${effectName(fx)} ${isCut ? 'passing' : 'bypassed'} LED velocity`);
        bypassedInput.style.width = '62px';

        const lightSave = document.createElement('button');
        lightSave.textContent = 'Save';
        lightSave.addEventListener('click', async () => {
          const enabledVel = Math.max(0, Math.min(127, Math.round(toNumber(enabledInput.value, 0))));
          const bypassedVel = Math.max(0, Math.min(127, Math.round(toNumber(bypassedInput.value, 0))));
          try {
            lightSave.disabled = true;
            await this.setEffectLight(effectId, enabledVel, bypassedVel);
            this.setPanelStatus(`Saved LED colors for ${effectName(fx)}`, 'ok');
          } catch (err) {
            this.setPanelStatus(String(err), 'warn');
          } finally {
            lightSave.disabled = false;
          }
        });

        const lightClear = document.createElement('button');
        lightClear.className = 'flat';
        lightClear.textContent = 'Default';
        lightClear.addEventListener('click', async () => {
          if (!await window.AudioxUI.confirm(`Reset the custom LED colors for ${effectName(fx)}?`, {
            title: 'Reset effect lighting?', label: 'Reset lighting',
          })) return;
          try {
            lightClear.disabled = true;
            await this.deleteEffectLight(effectId);
            this.setPanelStatus(`Using default LED colors for ${effectName(fx)}`, 'ok');
          } catch (err) {
            this.setPanelStatus(String(err), 'warn');
          } finally {
            lightClear.disabled = false;
          }
        });

        lightRow.appendChild(lightMeta);
        lightRow.appendChild(enabledInput);
        lightRow.appendChild(bypassedInput);
        lightRow.appendChild(lightSave);
        lightRow.appendChild(lightClear);
        mapping.appendChild(lightRow);
        card.appendChild(mapping);
        const advanced = document.createElement('div');
        advanced.className = 'fx-advanced';
        const advancedTitle = document.createElement('h3');
        advancedTitle.textContent = 'Effect settings';
        advanced.appendChild(advancedTitle);
        const identity = document.createElement('p');
        identity.className = 'small';
        identity.textContent = `Script / routing ID: ${effectId}. Renaming does not change connections or scripts. Clear the name to restore the default.`;
        advanced.appendChild(identity);

        const deleteRow = document.createElement('div');
        deleteRow.className = 'fx-map-row';
        const deleteMeta = document.createElement('div');
        deleteMeta.className = 'fx-map-meta';
        deleteMeta.textContent = 'Delete Effect';
        const deleteBtn = document.createElement('button');
        deleteBtn.textContent = 'Delete';
        deleteBtn.addEventListener('click', async () => {
          try {
            deleteBtn.disabled = true;
            let deleted = true;
            if (typeof window.deleteEffectThing === 'function') {
              deleted = await window.deleteEffectThing(effectId);
            } else {
              if (!await window.AudioxUI.confirm(`Delete ${effectName(fx)}? Its settings and routing connections will be removed.`, {
                title: 'Delete effect?', label: 'Delete effect',
              })) return;
              await this.deleteEffect(effectId);
            }
            if (deleted !== false) this.setPanelStatus(`Deleted ${effectName(fx)}`, 'ok');
          } catch (err) {
            this.setPanelStatus(String(err), 'warn');
          } finally {
            deleteBtn.disabled = false;
          }
        });
        deleteRow.appendChild(deleteMeta);
        deleteRow.appendChild(deleteBtn);
        advanced.appendChild(deleteRow);
        card.appendChild(advanced);

        this.editorEl.appendChild(card);
      }
    }

    async loadEffects() {
      if (!this.mutationInFlight && this.editorEl?.contains(document.activeElement) &&
          ['INPUT', 'TEXTAREA', 'SELECT'].includes(document.activeElement?.tagName)) return false;
      const myEpoch = this.loadEpoch;
      const res = await apiFetch('/api/effects', { method: 'GET' });
      const txt = await res.text();
      if (!res.ok) {
        throw new Error(`effects load failed: ${res.status} ${txt.trim()}`);
      }
      const data = JSON.parse(txt);
      if (!data || !Array.isArray(data.effects)) {
        throw new Error('Effects data is not available. Refresh the page and try again.');
      }
      AudioxUI.resolve('effects-load');
      if (myEpoch !== this.loadEpoch) return false;
      this.effectsById.clear();
      for (const fx of data.effects) {
        const id = normalizeEffectId(fx?.id);
        if (!id) continue;
        this.effectsById.set(id, fx);
      }
      for (const key of this.textValues.keys()) {
        const [id, name] = key.split('\n');
        if (!this.effectsById.get(id)?.text_controls?.some(text => text.name === name))
          this.textValues.delete(key);
      }
      const nextSig = this.buildEffectsSignature();
      if (nextSig === this.effectsSignature) {
        return true;
      }
      this.effectsSignature = nextSig;
      this.refreshAllNodes();
      this.onLayoutChange();
      this.renderPanel(false);
      return true;
    }

    registerNode(node) {
      const id = normalizeEffectId(node?.properties?.thingId);
      if (!id) {
        return;
      }
      this.nodeById.set(id, node);
      this.applyWidgets(node, this.effectsById.get(id));
    }

    unregisterNode(effectId) {
      const id = normalizeEffectId(effectId);
      if (!id) {
        return;
      }
      this.nodeById.delete(id);
    }

    refreshAllNodes() {
      for (const [, node] of this.nodeById.entries()) {
        const id = normalizeEffectId(node?.properties?.thingId);
        if (!id) continue;
        this.applyWidgets(node, this.effectsById.get(id));
      }
    }

    async postSet(body) {
      const res = await apiFetch('/api/effect/set', {
        method: 'POST',
        headers: { 'Content-Type': 'application/x-www-form-urlencoded; charset=UTF-8' },
        body: formBody(body),
      });
      const txt = await res.text();
      if (!res.ok) {
        throw new Error(`effect update failed: ${res.status} ${txt.trim()}`);
      }
      return parseJson(txt) || {};
    }

    async setName(effectId, name) {
      if (new TextEncoder().encode(name).length > 63 || /[\u0000-\u001f\u007f-\u009f]/.test(name)) {
        throw new Error('Effect names allow up to 63 UTF-8 bytes and no control characters.');
      }
      const nameHex = Array.from(new TextEncoder().encode(name), byte => byte.toString(16).padStart(2, '0')).join('');
      this.loadEpoch++;
      this.mutationInFlight++;
      try {
        const res = await apiFetch('/api/effect/name', { method: 'POST',
          headers: { 'Content-Type': 'text/plain' }, body: `id=${effectId}&name_hex=${nameHex}` });
        if (!res.ok) throw new Error(`Could not save effect name: ${res.status} ${await res.text()}`);
        this.nameDrafts.delete(effectId);
        await this.loadEffects();
        this.setPanelStatus(`Saved name: ${this.displayName(effectId)}`, 'ok');
      } finally {
        this.mutationInFlight--;
      }
    }

    async setEnabled(effectId, enabled) {
      const nextEnabled = toEnabled(enabled);

      this.loadEpoch++;
      this.mutationInFlight++;
      try {
        await this.postSet({ id: effectId, enabled: nextEnabled ? 1 : 0 });
        await this.loadEffects();
        const isCut = this.effectsById.get(effectId)?.type === 'cut';
        this.setStatus(isCut
          ? `${this.displayName(effectId)} ${nextEnabled ? 'muted' : 'passing'}`
          : `${this.displayName(effectId)} ${nextEnabled ? 'enabled' : 'bypassed'}`, 'ok');
      } finally {
        this.mutationInFlight--;
      }
    }

    async setMidiHook(effectId, hook) {
      this.loadEpoch++;
      this.mutationInFlight++;
      try {
        const res = await apiFetch('/api/effect/midi_hook', {
          method: 'POST',
          headers: { 'Content-Type': 'text/plain' },
          body: `id=${effectId}&hook=${Math.trunc(hook)}`,
        });
        if (!res.ok) throw new Error(`MIDI hook update failed: ${res.status} ${await res.text()}`);
        await this.loadEffects();
      } finally {
        this.mutationInFlight--;
      }
    }

    async toggleKeyboardInstrument(effectId) {
      this.loadEpoch++;
      this.mutationInFlight++;
      try {
        const res = await apiFetch('/api/midi/sampler_instrument', {
          method: 'POST',
          headers: { 'Content-Type': 'text/plain' },
          body: `id=${effectId}&toggle=1`,
        });
        const txt = await res.text();
        if (!res.ok) throw new Error(`Instrument switch failed: ${res.status} ${txt}`);
        const data = parseJson(txt) || {};
        await this.loadEffects();
        this.setStatus(data.active_instrument
          ? `${this.displayName(data.active_instrument)} active on keyboard`
          : 'Switched back to Soundboard Sampler', 'ok');
      } finally {
        this.mutationInFlight--;
      }
    }

    async setType(effectId, type) {
      this.loadEpoch++;
      this.mutationInFlight++;
      try {
        await this.postSet({ id: effectId, type });
        await this.loadEffects();
        this.setStatus(`${this.displayName(effectId)} type set to ${effectTypes[type] || type}`, 'ok');
      } finally {
        this.mutationInFlight--;
      }
    }

    async setParam(effectId, param, value) {
      const numeric = Number(value);
      if (!Number.isFinite(numeric)) {
        throw new Error('Effect parameter value must be a finite number.');
      }

      const fx = this.effectsById.get(effectId);
      const prev = Number(fx?.params?.[param]);
      if (Number.isFinite(prev) && prev === numeric) {
        return;
      }

      this.loadEpoch++;
      this.mutationInFlight++;
      try {
        const result = await this.postSet({ id: effectId, param, value: String(numeric) });
        const saved = typeof result.params?.[param] === 'number' && Number.isFinite(result.params[param])
          ? result.params[param] : numeric;
        const rendered = this.effectsSignature === this.buildEffectsSignature();
        if (fx && fx.params) fx.params[param] = saved;
        // Keep the open panel (and any custom UI frame) instead of re-rendering for our own save.
        if (rendered) this.effectsSignature = this.buildEffectsSignature();
        this.syncParamView(effectId, param, saved);
        if (fx?.type === 'advanced_eq' && param === 'bands') this.renderPanel();
        this.refreshAllNodes();
        this.postParameters(effectId);
      } finally {
        this.mutationInFlight--;
      }
    }

    buildEffectsSignature() {
      const rows = [];
      for (const fx of this.effectsById.values()) {
        const id = normalizeEffectId(fx?.id);
        if (!id) {
          continue;
        }
        const type = String(fx?.type || 'gain');
        const enabled = fx?.enabled ? 1 : 0;
        const params = fx?.params || {};
        const paramList = dynamicParamList(fx);
        const midi = fx?.midi || {};
        const cc = midi?.cc || {};
        const light = midi?.light || {};
        const paramSig = paramList.map((p) => `${JSON.stringify(p)}:${toNumber(params[p.name], p.value)}`).join(';') +
          JSON.stringify(fx.text_controls || []);
        const ccSig = paramList.map((p) => `${p.name}:${toNumber(cc[p.name], -1)}`).join(';');
        rows.push([
          id,
          fx.name || '',
          fx.custom_name || '',
          fx.soundfont || '',
          fx.soundfont_loaded ? 1 : 0,
          type,
          enabled,
          paramSig,
          toNumber(midi.toggle_note, -1),
          `l:${toNumber(light.enabled_vel, -1)}:${toNumber(light.bypassed_vel, -1)}`,
          ccSig,
          `m:${fx.midi_capable ? 1 : 0}:${toNumber(fx.midi_hook, 0)}:${fx.midi_active ? 1 : 0}`,
          `p:${fx.plugin_ui === true ? 1 : 0}:${String(fx.plugin_status ?? '')}:${String(fx.plugin_error ?? '')}`,
        ].join('|'));
      }
      rows.sort((a, b) => a.localeCompare(b));
      return rows.join('\n');
    }

    queueParamUpdate(effectId, param, value) {
      const key = `${effectId}:${param}`;
      const prev = this.paramUpdateTimers.get(key);
      if (prev) {
        clearTimeout(prev);
      }
      const timer = setTimeout(async () => {
        this.paramUpdateTimers.delete(key);
        try {
          await this.setParam(effectId, param, value);
          this.setStatus(`${this.displayName(effectId)}: ${this.parameterName(effectId, param)} saved`, 'ok');
        } catch (err) {
          this.setStatus(String(err), 'warn');
        }
      }, 80);
      this.paramUpdateTimers.set(key, timer);
    }

    async setEffectCc(effectId, param, cc) {
      const res = await apiFetch('/api/effect/midi_cc/set', {
        method: 'POST',
        headers: { 'Content-Type': 'application/x-www-form-urlencoded; charset=UTF-8' },
        body: formBody({ id: effectId, param, cc }),
      });
      const txt = await res.text();
      if (!res.ok) {
        throw new Error(`effect CC mapping failed: ${res.status} ${txt.trim()}`);
      }
      await this.loadEffects();
      this.setStatus(`Mapped CC ${cc} to ${this.displayName(effectId)}: ${this.parameterName(effectId, param)}`, 'ok');
    }

    async deleteEffectCc(cc) {
      const res = await apiFetch('/api/effect/midi_cc/delete', {
        method: 'POST',
        headers: { 'Content-Type': 'application/x-www-form-urlencoded; charset=UTF-8' },
        body: formBody({ cc }),
      });
      const txt = await res.text();
      if (!res.ok) {
        throw new Error(`effect CC unmap failed: ${res.status} ${txt.trim()}`);
      }
      await this.loadEffects();
      this.setStatus(`Removed CC ${cc} effect mapping`, 'ok');
    }

    async setEffectToggle(effectId, note) {
      const res = await apiFetch('/api/effect/midi_toggle/set', {
        method: 'POST',
        headers: { 'Content-Type': 'application/x-www-form-urlencoded; charset=UTF-8' },
        body: formBody({ id: effectId, note }),
      });
      const txt = await res.text();
      if (!res.ok) {
        throw new Error(`effect toggle mapping failed: ${res.status} ${txt.trim()}`);
      }
      await this.loadEffects();
      this.setStatus(`Mapped note ${note} to ${this.displayName(effectId)} toggle`, 'ok');
    }

    async deleteEffectToggle(note) {
      const res = await apiFetch('/api/effect/midi_toggle/delete', {
        method: 'POST',
        headers: { 'Content-Type': 'application/x-www-form-urlencoded; charset=UTF-8' },
        body: formBody({ note }),
      });
      const txt = await res.text();
      if (!res.ok) {
        throw new Error(`effect toggle unmap failed: ${res.status} ${txt.trim()}`);
      }
      await this.loadEffects();
      this.setStatus(`Removed note ${note} bypass mapping`, 'ok');
    }

    async setEffectLight(effectId, enabledVel, bypassedVel) {
      const res = await apiFetch('/api/effect/midi_light/set', {
        method: 'POST',
        headers: { 'Content-Type': 'application/x-www-form-urlencoded; charset=UTF-8' },
        body: formBody({ id: effectId, enabled_vel: enabledVel, bypassed_vel: bypassedVel }),
      });
      const txt = await res.text();
      if (!res.ok) {
        throw new Error(`effect light mapping failed: ${res.status} ${txt.trim()}`);
      }
      await this.loadEffects();
      this.setStatus(`Updated LED colors for ${this.displayName(effectId)}`, 'ok');
    }

    async deleteEffectLight(effectId) {
      const res = await apiFetch('/api/effect/midi_light/delete', {
        method: 'POST',
        headers: { 'Content-Type': 'application/x-www-form-urlencoded; charset=UTF-8' },
        body: formBody({ id: effectId }),
      });
      const txt = await res.text();
      if (!res.ok) {
        throw new Error(`effect light mapping delete failed: ${res.status} ${txt.trim()}`);
      }
      await this.loadEffects();
      this.setStatus(`Reset LED colors for ${this.displayName(effectId)}`, 'ok');
    }

    async deleteEffect(effectId) {
      const name = this.displayName(effectId);
      const res = await apiFetch('/api/effect/delete', {
        method: 'POST',
        headers: { 'Content-Type': 'application/x-www-form-urlencoded; charset=UTF-8' },
        body: formBody({ id: effectId }),
      });
      const txt = await res.text();
      if (!res.ok) {
        throw new Error(`effect delete failed: ${res.status} ${txt.trim()}`);
      }
      this.nameDrafts.delete(effectId);
      await this.loadEffects();
      this.setStatus(`Deleted ${name}`, 'ok');
    }

    async beginCcCapture(effectId, param) {
      this.cancelMidiCapture();
      const epoch = this.captureEpoch;
      try {
        const snap = await apiFetch('/api/midi/last_cc', { method: 'GET' });
        const text = await snap.text();
        if (!snap.ok) throw new Error(`MIDI CC capture failed: ${snap.status} ${text.trim()}`);
        const d = JSON.parse(text);
        if (epoch !== this.captureEpoch) return false;
        this.lastCcSeq = toNumber(d.last_seq, 0);
      } catch (err) {
        if (epoch === this.captureEpoch) this.setPanelStatus(String(err), 'warn');
        return false;
      }

      this.ccTarget = { effectId, param };
      if (this.ccPoll) {
        stopCaptureSubscription(this.ccPoll, this.ccUnsubscribe);
        this.ccPoll = null;
        this.ccUnsubscribe = null;
      }

      this.setStatus(`Move a MIDI CC to map ${this.displayName(effectId)}: ${this.parameterName(effectId, param)}...`, 'ok');
      this.renderPanel();
      this.ccUnsubscribe = window.AudioxApi?.subscribe?.('midi.cc',
        (data) => this.pollCcCapture(data)) || null;
      this.ccPoll = setInterval(() => {
        if (!this.ccUnsubscribe || !window.AudioxApi?.isConnected?.()) this.pollCcCapture();
      }, 220);
      return true;
    }

    async pollCcCapture(pushedData) {
      if (!this.ccTarget) {
        if (this.ccPoll) {
          stopCaptureSubscription(this.ccPoll, this.ccUnsubscribe);
          this.ccPoll = null;
          this.ccUnsubscribe = null;
        }
        return;
      }

      const epoch = this.captureEpoch;
      try {
        let data = pushedData;
        if (data === undefined) {
          const res = await apiFetch('/api/midi/last_cc', { method: 'GET' });
          const txt = await res.text();
          if (!res.ok) throw new Error(`MIDI CC capture failed: ${res.status} ${txt.trim()}`);
          data = JSON.parse(txt);
        }
        if (epoch !== this.captureEpoch) return;
        if (!data.connected) return;

        const seq = toNumber(data.last_seq, 0);
        const cc = toNumber(data.last_cc, -1);
        if (seq > this.lastCcSeq && cc >= 0 && cc <= 127) {
          this.lastCcSeq = seq;
          const target = this.ccTarget;
          this.ccTarget = null;
          if (this.ccPoll) {
            stopCaptureSubscription(this.ccPoll, this.ccUnsubscribe);
            this.ccPoll = null;
            this.ccUnsubscribe = null;
          }
          await this.setEffectCc(target.effectId, target.param, cc);
          this.setPanelStatus(`Mapped CC ${cc} to ${this.displayName(target.effectId)}: ${this.parameterName(target.effectId, target.param)}`, 'ok');
        }
      } catch (err) {
        if (epoch === this.captureEpoch) {
          this.cancelMidiCapture();
          this.renderPanel();
          this.setPanelStatus(String(err), 'warn');
        }
      }
    }

    async beginNoteCapture(effectId) {
      this.cancelMidiCapture();
      const epoch = this.captureEpoch;
      try {
        const snap = await apiFetch('/api/midi/last_note', { method: 'GET' });
        const text = await snap.text();
        if (!snap.ok) throw new Error(`MIDI note capture failed: ${snap.status} ${text.trim()}`);
        const d = JSON.parse(text);
        if (epoch !== this.captureEpoch) return false;
        this.lastNoteSeq = toNumber(d.last_seq, 0);
      } catch (err) {
        if (epoch === this.captureEpoch) this.setPanelStatus(String(err), 'warn');
        return false;
      }

      this.noteTarget = { effectId };
      if (this.notePoll) {
        stopCaptureSubscription(this.notePoll, this.noteUnsubscribe);
        this.notePoll = null;
        this.noteUnsubscribe = null;
      }

      const isCut = this.effectsById.get(effectId)?.type === 'cut';
      this.setStatus(`Press a MIDI note to map ${this.displayName(effectId)} ${isCut ? 'mute' : 'bypass'} toggle...`, 'ok');
      this.renderPanel();
      this.noteUnsubscribe = window.AudioxApi?.subscribe?.('midi.note',
        (data) => this.pollNoteCapture(data)) || null;
      this.notePoll = setInterval(() => {
        if (!this.noteUnsubscribe || !window.AudioxApi?.isConnected?.()) this.pollNoteCapture();
      }, 220);
      return true;
    }

    async pollNoteCapture(pushedData) {
      if (!this.noteTarget) {
        if (this.notePoll) {
          stopCaptureSubscription(this.notePoll, this.noteUnsubscribe);
          this.notePoll = null;
          this.noteUnsubscribe = null;
        }
        return;
      }

      const epoch = this.captureEpoch;
      try {
        let data = pushedData;
        if (data === undefined) {
          const res = await apiFetch('/api/midi/last_note', { method: 'GET' });
          const txt = await res.text();
          if (!res.ok) throw new Error(`MIDI note capture failed: ${res.status} ${txt.trim()}`);
          data = JSON.parse(txt);
        }
        if (epoch !== this.captureEpoch) return;
        if (!data.connected) return;

        const seq = toNumber(data.last_seq, 0);
        const note = toNumber(data.last_note, -1);
        if (seq > this.lastNoteSeq && note >= 0 && note <= 127) {
          this.lastNoteSeq = seq;
          const target = this.noteTarget;
          this.noteTarget = null;
          if (this.notePoll) {
            stopCaptureSubscription(this.notePoll, this.noteUnsubscribe);
            this.notePoll = null;
            this.noteUnsubscribe = null;
          }
          await this.setEffectToggle(target.effectId, note);
          const isCut = this.effectsById.get(target.effectId)?.type === 'cut';
          this.setPanelStatus(`Mapped note ${note} to ${this.displayName(target.effectId)} ${isCut ? 'mute' : 'bypass'}`, 'ok');
        }
      } catch (err) {
        if (epoch === this.captureEpoch) {
          this.cancelMidiCapture();
          this.renderPanel();
          this.setPanelStatus(String(err), 'warn');
        }
      }
    }

    applyWidgets(node, fx) {
      if (!node) {
        return;
      }
      const effectId = normalizeEffectId(node?.properties?.thingId);
      if (!effectId) {
        return;
      }

      const hasFx = !!fx;
      const type = String(fx?.type || 'gain');
      const enabled = toEnabled(fx?.enabled);
      node.widgets = [];
      node.size = [260, Math.max(100, 60 + Math.max(node.inputs?.length || 0, node.outputs?.length || 0) * 20)];
      node.title = hasFx
        ? `${effectName(fx)}${type === 'cut' ? (enabled ? ' (muted)' : '') : (enabled ? '' : ' (bypassed)')}`
        : 'Effect (loading...)';

      node.addWidget('button', 'Open controls', null, () => {
        if (this.effectsById.has(effectId)) return this.openEffect(effectId);
        return this.loadEffects().then(() => this.openEffect(effectId))
          .catch(err => this.setStatus(String(err), 'warn'));
      });
    }
  }

  window.AudioxEffects = {
    effectName, dynamicParamList, visibleParamList, normalizePluginId, pluginAssetUrl,
    createManager(setStatus, onLayoutChange) {
      return new EffectsManager(setStatus, onLayoutChange);
    },
  };
})();
