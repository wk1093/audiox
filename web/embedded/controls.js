(function (root) {
  'use strict';

  const kinds = ['Button', 'Slider', 'Knob', 'Meter'];
  const globals = [
    ['stop_all', 'Stop all sounds'], ['sampler_toggle', 'Toggle sampler'],
    ['passthrough_toggle', 'Toggle MIDI passthrough'], ['sustain_toggle', 'Toggle sustain'],
  ];
  const hex = text => Array.from(new TextEncoder().encode(text), b => b.toString(16).padStart(2, '0')).join('');
  const clamp = value => Math.max(0, Math.min(1, value));
  const isStateful = control => control.kind === 0 &&
    (control.action === 2 || (control.action === 5 && String(control.target).endsWith('_toggle')));
  // Matches virtualLightColor() in include/config/controls.hpp: 0 is off, 1-127 cycle through 12 hues.
  const lightPalette = ['#e63c3c', '#f08c28', '#ebd232', '#96dc32', '#3cc85a', '#28bea0',
    '#32bee6', '#3c78eb', '#6e5ae6', '#aa50dc', '#e146aa', '#ebebeb'];
  const lightColor = velocity => velocity > 0 ? lightPalette[(velocity - 1) % 12] : '';
  function meterMask(text) {
    text = text.trim().toLowerCase();
    if (text === 'all') return 'all';
    let mask = 0;
    for (const part of text.split(',')) {
      const match = /^\s*(\d+)(?:\s*-\s*(\d+))?\s*$/.exec(part);
      if (!match) throw new Error('Enter all or channel numbers and ranges, such as 1,3-4.');
      const start = Number(match[1]), end = Number(match[2] || match[1]);
      if (start < 1 || end > 16 || end < start) throw new Error('Meter channels must be between 1 and 16.');
      for (let channel = start; channel <= end; ++channel) mask |= 1 << (channel - 1);
    }
    return mask.toString(16).padStart(4, '0');
  }
  function meterChannels(param) {
    if (param === 'all') return 'all';
    const mask = parseInt(param, 16);
    return Array.from({ length: 16 }, (_, i) => mask & (1 << i) ? i + 1 : null).filter(Boolean).join(',');
  }
  const fits = (control, controls) => control.x >= 0 && control.y >= 0 && control.width > 0 && control.height > 0 &&
    control.x + control.width <= 12 && control.y + control.height <= 8 &&
    !controls.some(other => other.id !== control.id && other.page === control.page &&
      control.x < other.x + other.width && other.x < control.x + control.width &&
      control.y < other.y + other.height && other.y < control.y + control.height);

  function placement(controls, page) {
    for (let offset = 0; offset < 8; ++offset) {
      for (let y = 0; y <= 6; ++y) for (let x = 0; x <= 8; ++x) {
        const candidate = { id: 0, page: (page + offset) % 8, x, y, width: 4, height: 2 };
        if (fits(candidate, controls)) return candidate;
      }
    }
    throw new Error('No space for a 4 x 2 control. Resize existing controls first.');
  }

  function create({ api, notify, document = root.document }) {
    const get = id => document.getElementById(id);
    const grid = get('controls-grid');
    const dialog = get('controls-dialog');
    const form = get('controls-editor');
    const held = new Map();
    const gestures = new Set();
    const queues = new Map();
    const nodes = new Map();
    const random = new Uint32Array(4);
    root.crypto.getRandomValues(random);
    const owner = `web-${[...random].map(value => value.toString(16)).join('-')}`;
    let controls = [], bindings = [], catalog = {}, page = 0, editing = false;
    let timer = null, meterTimer = null, meterUnsubscribe = null, meterBusy = false, meterData = null, meterEpoch = 0;
    let loading = false, active = false, draft = null, imported = null, revision = '', bindingRevision = '', editorGeneration = 0;

    const warn = error => notify(String(error.message || error), 'warn', 'virtual-controls');
    async function request(path, body) {
      const controller = ['/api/controls/event', '/api/audio/meters'].includes(path) ? new AbortController() : null;
      const timeout = controller ? root.setTimeout(() => controller.abort(), 3000) : null;
      try {
        const response = await api.request(path, {
          ...(body === undefined ? {} : { method: 'POST', body: new URLSearchParams(body) }),
          ...(controller ? { signal: controller.signal } : {}),
        });
        if (!response.ok) throw new Error(await response.text());
        return response;
      } finally { if (timeout !== null) root.clearTimeout(timeout); }
    }

    function send(control, pressed, value) {
      let queue = queues.get(control.id);
      if (!queue) queues.set(control.id, queue = { running: false, pending: null });
      queue.pending = { pressed, value };
      if (queue.running) return;
      queue.running = true;
      (async () => {
        try {
          while (queue.pending) {
            const next = queue.pending;
            queue.pending = null;
            try {
              await request('/api/controls/event', { id: control.id, owner, revision: control.revision,
                pressed: next.pressed ? 1 : 0, value: next.value });
            } catch (error) { warn(error); release(control); }
          }
        } finally {
          queue.running = false;
          queues.delete(control.id);
        }
      })();
    }

    function release(control) {
      const hold = held.get(control.id);
      if (!hold) return;
      root.clearInterval(hold.timer);
      held.delete(control.id);
      nodes.get(control.id)?.button?.setAttribute('aria-pressed', 'false');
      send(control, false, 0);
    }
    function releaseAll() {
      for (const hold of [...held.values()]) release(hold.control);
      gestures.clear();
    }
    function press(control) {
      if (held.has(control.id) || !control.available || control.appearance?.enabled === false) return;
      if (isStateful(control) && control.available) {
        control.value = control.value >= 0.5 ? 0 : 1;
        display(control);
      }
      send(control, true, 1);
      held.set(control.id, { control, timer: root.setInterval(() => send(control, true, 1), 400) });
      nodes.get(control.id)?.button?.setAttribute('aria-pressed', 'true');
    }
    function setValue(control, value) {
      control.value = clamp(value);
      display(control);
      send(control, true, control.value);
    }
    function showLight(control) {
      const button = nodes.get(control.id)?.button;
      if (!button || !Number.isInteger(control.light) || control.light < 0) return;
      const color = lightColor(control.light);
      button.dataset.light = color ? 'on' : 'off';
      button.style.setProperty('--light', color || 'transparent');
      button.title = color ? `MIDI light velocity ${control.light}` : 'MIDI light off';
    }
    function display(control) {
      const node = nodes.get(control.id);
      if (!node) return;
      if (control.kind === 3) { displayMeter(control); return; }
      if (control.action === 8 && node.button && node.label) {
        const appearance = control.appearance;
        if (appearance?.enabled === false) release(control);
        node.button.disabled = !control.available || appearance?.enabled === false;
        node.label.textContent = appearance?.label || control.name;
        node.status.textContent = appearance?.status || '';
        node.status.hidden = !appearance?.status;
        if (appearance?.color && /^#[0-9a-f]{6}$/i.test(appearance.color)) {
          const color = parseInt(appearance.color.slice(1), 16);
          const brightness = ((color >> 16) * 299 + ((color >> 8) & 255) * 587 + (color & 255) * 114) / 1000;
          node.button.style.backgroundColor = appearance.color;
          node.button.style.color = brightness >= 150 ? '#111' : '#fff';
        } else {
          node.button.style.backgroundColor = '';
          node.button.style.color = '';
        }
        return;
      }
      showLight(control);
      const value = clamp(control.value || 0);
      if (node.state) {
        const on = (value >= 0.5) !== !!control.invert;
        node.button.dataset.state = on ? 'on' : 'off';
        node.state.textContent = on ? 'ON' : 'OFF';
        return;
      }
      const min = control.min ?? 0, max = control.max ?? 1;
      const actual = min + value * (max - min);
      const text = control.available ? `${Number(actual.toFixed(control.action === 4 ? 0 : 4))}${control.unit || ''}` : 'Unavailable';
      node.output.textContent = text;
      if (node.input) {
        node.input.value = String(value);
        node.input.style.setProperty('--value', `${value * 100}%`);
        node.input.setAttribute('aria-valuetext', text);
      }
      if (node.knob) {
        node.knob.style.setProperty('--turn', `${-135 + value * 270}deg`);
        node.knob.style.setProperty('--sweep', `${value * 270}deg`);
        node.knob.setAttribute('aria-valuemin', String(min));
        node.knob.setAttribute('aria-valuemax', String(max));
        node.knob.setAttribute('aria-valuenow', String(Number(actual.toFixed(4))));
        node.knob.setAttribute('aria-valuetext', text);
      }
    }

    function displayMeter(control) {
      const node = nodes.get(control.id);
      if (!node?.bars) return;
      const source = meterData?.find(meter => meter.id === control.target);
      const mask = control.param === 'all' ? 0 : parseInt(control.param, 16);
      const valid = source && source.levels.length && (!mask || !(mask >>> source.levels.length));
      node.output.textContent = valid ? '' : 'Unavailable';
      if (!valid) { node.bars.replaceChildren(); node.meterKey = ''; return; }
      const key = `${source.levels.length}:${mask}`;
      if (node.meterKey !== key) {
        node.bars.replaceChildren();
        source.levels.forEach((_, index) => {
          if (mask && !(mask & (1 << index))) return;
          const row = document.createElement('div');
          row.className = 'virtual-meter-row';
          const channel = document.createElement('span');
          channel.textContent = String(index + 1);
          channel.setAttribute('aria-hidden', 'true');
          const meter = document.createElement('meter');
          meter.min = 0; meter.max = 1;
          meter.setAttribute('aria-label', `${control.name} channel ${index + 1} signal level`);
          row.append(channel, meter);
          node.bars.append(row);
        });
        node.meterKey = key;
      }
      let row = 0;
      source.levels.forEach((level, index) => {
        if (mask && !(mask & (1 << index))) return;
        const meter = node.bars.children[row++].children[1];
        const db = level > 0 ? 20 * Math.log10(Math.min(level, 1)) : -Infinity;
        meter.value = Math.max(0, (db + 60) / 60);
        meter.setAttribute('aria-valuetext', `${db > -60 ? db.toFixed(1) : '-inf'} dBFS`);
      });
    }
    function applyMeters(data) {
      if (!active || document.hidden) return;
      if (!Array.isArray(data?.meters) || data.meters.some(meter =>
        typeof meter.id !== 'string' || !Array.isArray(meter.levels) ||
        meter.levels.length > 16 || meter.levels.some(level => !Number.isFinite(level)))) {
        throw new Error('Invalid meter data');
      }
      meterData = data.meters;
      for (const control of controls) if (control.kind === 3) displayMeter(control);
    }
    async function pollMeters() {
      if (!active || document.hidden || meterBusy || !controls.some(c => c.kind === 3 && c.page === page)) return;
      meterBusy = true;
      const epoch = meterEpoch;
      try {
        const data = await (await request('/api/audio/meters')).json();
        if (epoch === meterEpoch) applyMeters(data);
      }
      catch (error) {
        if (epoch !== meterEpoch || !active) return;
        meterData = null;
        for (const control of controls) if (control.kind === 3) displayMeter(control);
        get('controls-status').textContent = `Meters unavailable: ${error.message || error}`;
      } finally { meterBusy = false; }
    }
    function syncMeterSubscription() {
      if (!active || !controls.some(c => c.kind === 3 && c.page === page)) {
        meterUnsubscribe?.(); meterUnsubscribe = null;
        return;
      }
      if (!meterUnsubscribe) {
        meterUnsubscribe = api.subscribe?.('audio.meters', data => {
          try { applyMeters(data); } catch (error) {
            meterData = null;
            for (const control of controls) if (control.kind === 3) displayMeter(control);
            warn(error);
          }
        }) || null;
        pollMeters();
      }
    }

    function render() {
      grid.replaceChildren();
      nodes.clear();
      grid.classList.toggle('editing', editing);
      get('controls-page').value = String(page);
      get('controls-edit').setAttribute('aria-pressed', String(editing));
      get('controls-edit').textContent = editing ? 'Finish editing' : 'Edit layout';
      get('controls-empty').hidden = controls.some(c => c.page === page);
      for (const control of controls.filter(c => c.page === page)) {
        const tile = document.createElement('div');
        tile.className = `virtual-control virtual-${['button', 'slider', 'rotary', 'meter'][control.kind]}`;
        tile.dataset.id = control.id;
        tile.style.gridColumn = `${control.x + 1} / span ${control.width}`;
        tile.style.gridRow = `${control.y + 1} / span ${control.height}`;
        const label = document.createElement('span');
        label.className = 'virtual-control-name';
        label.textContent = control.name;
        const output = document.createElement('output');
        output.className = 'virtual-control-value';
        const node = { tile, output };
        nodes.set(control.id, node);
        if (editing) {
          const button = document.createElement('button');
          button.className = 'virtual-control-edit';
          button.append(label);
          let drag = null, moved = false;
          button.addEventListener('pointerdown', event => {
            if (event.button !== 0) return;
            drag = { x: event.clientX, y: event.clientY, rect: grid.getBoundingClientRect(), next: { ...control } };
            moved = false;
            button.setPointerCapture(event.pointerId);
          });
          button.addEventListener('pointermove', event => {
            if (!drag) return;
            const dx = Math.round((event.clientX - drag.x) * 12 / drag.rect.width);
            const dy = Math.round((event.clientY - drag.y) * 8 / drag.rect.height);
            moved ||= dx !== 0 || dy !== 0;
            drag.next.x = Math.max(0, Math.min(12 - control.width, control.x + dx));
            drag.next.y = Math.max(0, Math.min(8 - control.height, control.y + dy));
            tile.style.gridColumn = `${drag.next.x + 1} / span ${control.width}`;
            tile.style.gridRow = `${drag.next.y + 1} / span ${control.height}`;
          });
          button.addEventListener('pointerup', () => {
            const next = drag?.next;
            drag = null;
            if (!moved || !next) return;
            if (!fits(next, controls)) { warn('Controls cannot overlap.'); render(); return; }
            save(next).catch(error => { warn(error); render(); });
          });
          button.addEventListener('pointercancel', () => { drag = null; moved = true; render(); });
          button.addEventListener('click', () => { if (!moved) openEditor(control).catch(warn); moved = false; });
          tile.append(button);
        } else if (control.kind === 0) {
          const button = document.createElement('button');
          button.className = 'virtual-control-button';
          button.disabled = !control.available;
          button.setAttribute('aria-pressed', 'false');
          button.append(label);
          if (control.action === 8) {
            const status = document.createElement('span');
            status.className = 'virtual-script-status';
            button.classList.add('virtual-script-button');
            button.append(status);
            node.label = label; node.status = status;
          }
          if (isStateful(control)) {
            const state = document.createElement('span');
            state.className = 'virtual-control-state';
            button.classList.add('virtual-control-toggle');
            button.append(state);
            node.state = state;
          }
          button.addEventListener('pointerdown', event => {
            if (event.button !== 0) return;
            event.preventDefault();
            button.setPointerCapture(event.pointerId);
            press(control);
          });
          for (const event of ['pointerup', 'pointercancel', 'lostpointercapture']) button.addEventListener(event, () => release(control));
          button.addEventListener('keydown', event => {
            if ([' ', 'Enter'].includes(event.key)) { event.preventDefault(); if (!event.repeat) press(control); }
          });
          button.addEventListener('keyup', event => {
            if ([' ', 'Enter'].includes(event.key)) { event.preventDefault(); release(control); }
          });
          button.addEventListener('blur', () => release(control));
          node.button = button;
          tile.append(button);
        } else if (control.kind === 3) {
          const bars = document.createElement('div');
          bars.className = 'virtual-meter-bars';
          node.bars = bars;
          tile.append(label, bars, output);
        } else {
          tile.append(label);
          if (control.kind === 1) {
            const input = document.createElement('input');
            input.type = 'range'; input.min = '0'; input.max = '1'; input.step = '0.005';
            input.disabled = !control.available;
            input.setAttribute('aria-label', control.name);
            input.addEventListener('input', () => setValue(control, Number(input.value)));
            input.addEventListener('pointerdown', () => gestures.add(control.id));
            for (const event of ['pointerup', 'pointercancel', 'blur']) input.addEventListener(event, () => gestures.delete(control.id));
            node.input = input;
            tile.append(input);
          } else {
            const knob = document.createElement('div');
            knob.className = 'virtual-knob';
            knob.tabIndex = control.available ? 0 : -1;
            knob.setAttribute('role', 'slider');
            knob.setAttribute('aria-label', control.name);
            knob.setAttribute('aria-disabled', String(!control.available));
            let gesture = null;
            knob.addEventListener('pointerdown', event => {
              if (!control.available || event.button !== 0) return;
              event.preventDefault();
              gesture = { y: event.clientY, value: control.value || 0 };
              gestures.add(control.id);
              knob.setPointerCapture(event.pointerId);
            });
            knob.addEventListener('pointermove', event => {
              if (gesture && gestures.has(control.id)) setValue(control, gesture.value + (gesture.y - event.clientY) / 150);
            });
            for (const event of ['pointerup', 'pointercancel', 'lostpointercapture', 'blur'])
              knob.addEventListener(event, () => { gesture = null; gestures.delete(control.id); });
            knob.addEventListener('keydown', event => {
              if (!control.available || !['ArrowUp', 'ArrowDown', 'ArrowLeft', 'ArrowRight', 'Home', 'End'].includes(event.key)) return;
              event.preventDefault();
              const delta = (event.shiftKey ? 0.1 : 0.02) * (['ArrowDown', 'ArrowLeft'].includes(event.key) ? -1 : 1);
              setValue(control, event.key === 'Home' ? 0 : event.key === 'End' ? 1 : (control.value || 0) + delta);
            });
            node.knob = knob;
            tile.append(knob);
          }
          tile.append(output);
        }
        if (!control.available) tile.title = 'Target unavailable. Edit this control to select another target.';
        grid.append(tile);
        display(control);
      }
      syncMeterSubscription();
    }

    function renderBindings() {
      const filter = get('controls-binding-filter').value.toLowerCase();
      const selected = get('controls-binding').value;
      get('controls-binding').replaceChildren();
      for (const binding of bindings) {
        const label = `${binding.name} - ${binding.source}`;
        if (filter && !label.toLowerCase().includes(filter)) continue;
        const option = document.createElement('option');
        option.value = binding.source; option.textContent = label;
        get('controls-binding').append(option);
      }
      if ([...get('controls-binding').options].some(option => option.value === selected)) get('controls-binding').value = selected;
      get('controls-copy').disabled = get('controls-move').disabled = !get('controls-binding').options.length;
    }

    async function load(force = false) {
      if (loading || (!active && !force)) return;
      loading = true;
      try {
        const data = await (await request('/api/controls')).json();
        const next = JSON.stringify(data.controls.map(({ value, light, appearance, ...layout }) => layout));
        bindings = data.bindings;
        const nextBindings = JSON.stringify(bindings);
        if (nextBindings !== bindingRevision) { bindingRevision = nextBindings; renderBindings(); }
        if (next !== revision && !held.size && !gestures.size) {
          controls = data.controls; revision = next;
          render(); renderBindings();
        } else {
          for (const current of data.controls) {
            const control = controls.find(c => c.id === current.id);
            if (control) {
              control.light = current.light; control.appearance = current.appearance;
              if (control.action === 8) display(control);
              else showLight(control);
            }
            if (control && !held.has(control.id) && !gestures.has(control.id) && !queues.get(control.id)?.running) {
              control.value = current.value;
              display(control);
            }
          }
        }
        get('controls-status').textContent = `${data.controls.length}/64 controls - shared with the touchscreen - 12 x 8 grid`;
      } finally { loading = false; }
    }
    async function loadCatalog() {
      const [effects, things, sounds, scripts, scenes] = await Promise.all([
        request('/api/effects').then(r => r.json()), request('/api/routing/things').then(r => r.json()),
        request('/api/soundboard/order').then(r => r.text()), request('/api/scripts').then(r => r.json()),
        request('/api/scenes').then(r => r.json()),
      ]);
      catalog = { effects: effects.effects, things: things.things, sounds: sounds.split('\n').filter(Boolean),
        scripts: scripts.scripts, scenes: scenes.scenes };
    }
    function options(element, list, selected) {
      element.replaceChildren();
      for (const [value, label] of list) {
        const option = document.createElement('option');
        option.value = String(value); option.textContent = label;
        element.append(option);
      }
      if (selected && ![...element.options].some(option => option.value === String(selected))) {
        const option = document.createElement('option');
        option.value = String(selected); option.textContent = `${selected} (unavailable)`;
        element.append(option);
      }
      if (selected !== undefined) element.value = String(selected);
    }
    function updateTargets(selected, param) {
      const action = Number(get('control-action').value);
      const list = action === 0 ? (catalog.sounds || []).map(name => [name, name]) :
        [1, 2].includes(action) ? (catalog.effects || []).map(fx => [fx.id, fx.name || `${fx.type} ${fx.id}`]) :
          [3, 7].includes(action) ? (catalog.things || []).filter(thing => action !== 7 || thing.outputs || thing.inputs)
            .map(thing => [thing.id, thing.name || thing.id]) :
            [4, 8].includes(action) ? (catalog.scripts || []).map(script => [script.id, script.name || `Script ${script.id}`]) :
              action === 5 ? globals : (catalog.scenes || []).map(scene => [scene.id, scene.name]);
      options(get('control-target'), list, selected);
      const effect = catalog.effects?.find(fx => fx.id === get('control-target').value);
      options(get('control-param'), (effect?.param_meta || []).map(p => [p.name, p.label || p.name]), param);
      get('control-param-field').hidden = action !== 1;
      get('control-meter-field').hidden = action !== 7;
      get('control-button-key-field').hidden = action !== 8;
      get('control-script-fields').hidden = action !== 4;
      for (const option of get('control-kind').options)
        option.disabled = Number(option.value) !== 3 && (action === 7 ||
          (Number(option.value) !== 0 && ![1, 3, 4].includes(action)));
      if (action === 7) get('control-kind').value = '3';
      else if (![1, 3, 4].includes(action) || Number(get('control-kind').value) === 3) get('control-kind').value = '0';
      updateInvert();
    }
    function updateInvert() {
      get('control-invert-field').hidden = !isStateful({ kind: Number(get('control-kind').value),
        action: Number(get('control-action').value), target: get('control-target').value });
    }
    async function openEditor(control, importing = null) {
      const generation = ++editorGeneration;
      releaseAll();
      await loadCatalog();
      if (!active || generation !== editorGeneration) return;
      draft = { ...control };
      imported = importing;
      get('controls-dialog-title').textContent = importing ? `${importing.move ? 'Move' : 'Copy'} MIDI mapping` :
        control.id ? 'Edit virtual control' : 'Add virtual control';
      get('control-name').value = control.name;
      get('control-kind').value = String(control.kind);
      get('control-action').value = String(control.action);
      get('control-invert').checked = !!control.invert;
      get('control-meter-channels').value = control.action === 7 ? meterChannels(control.param) : 'all';
      get('control-button-key').value = control.action === 8 ? control.param : 'main';
      for (const field of ['page', 'x', 'y', 'width', 'height', 'eventKind', 'channel', 'number'])
        get(`control-${field}`).value = String((control[field] || 0) + (['page', 'x', 'y', 'channel'].includes(field) ? 1 : 0));
      updateTargets(control.target, control.param);
      if (importing) get('control-kind').options[3].disabled = true;
      for (const field of ['action', 'target', 'param', 'eventKind', 'channel', 'number']) get(`control-${field}`).disabled = !!importing;
      get('control-delete').hidden = !control.id;
      get('control-import-note').hidden = !importing;
      get('control-import-note').textContent = importing?.move ?
        'Saving creates this control and removes only the selected MIDI binding. The effect or script itself is kept.' :
        'Saving creates this control without changing the original MIDI mapping.';
      dialog.showModal();
    }
    function fields(control) {
      return { id: control.id, kind: control.kind, action: control.action, page: control.page,
        x: control.x, y: control.y, width: control.width, height: control.height,
        eventKind: control.eventKind || 0, channel: control.channel || 0, number: control.number || 0,
        name_hex: hex(control.name), target_hex: hex(control.target), param_hex: hex(control.param || ''),
        invert: control.invert ? 1 : 0 };
    }
    async function save(control, source = null) {
      if (!control.name || new TextEncoder().encode(control.name).length > 63)
        throw new Error('Control names must contain 1-63 UTF-8 bytes.');
      if (!fits(control, controls)) throw new Error('Position or size is invalid, or overlaps another control.');
      await request(source ? '/api/controls/import' : '/api/controls/save', {
        ...fields(control), ...(source ? { source_hex: hex(source.source), move: source.move ? 1 : 0 } : {}),
      });
      page = control.page;
      revision = '';
      await load(true);
      notify('Virtual control saved.', 'ok');
    }
    form.addEventListener('submit', async event => {
      event.preventDefault();
      const button = get('control-save');
      if (button.disabled) return;
      button.disabled = true;
      try {
        const control = { ...draft, name: get('control-name').value, kind: Number(get('control-kind').value),
          action: Number(get('control-action').value), target: get('control-target').value,
          param: get('control-param').value };
        control.invert = !get('control-invert-field').hidden && get('control-invert').checked;
        for (const field of ['page', 'x', 'y', 'width', 'height', 'eventKind', 'channel', 'number'])
          control[field] = Number(get(`control-${field}`).value) - (['page', 'x', 'y', 'channel'].includes(field) ? 1 : 0);
        if (control.action === 8) {
          control.param = get('control-button-key').value;
          if (!/^[A-Za-z0-9_-]{1,23}$/.test(control.param))
            throw new Error('Script button key must contain 1-23 letters, digits, underscores or hyphens.');
        } else if (control.action === 7) control.param = meterMask(get('control-meter-channels').value);
        else if (control.action !== 1) control.param = '';
        await save(control, imported);
        dialog.close();
      } catch (error) { warn(error); }
      finally { button.disabled = false; }
    });
    get('control-delete').addEventListener('click', async () => {
      if (!await root.AudioxUI.confirm(`Delete "${draft.name}"?`, { title: 'Delete virtual control', label: 'Delete' })) return;
      try {
        await request('/api/controls/delete', { id: draft.id });
        revision = ''; await load(true); dialog.close();
      } catch (error) { warn(error); }
    });
    get('controls-dialog-close').addEventListener('click', () => dialog.close());
    get('control-action').addEventListener('change', () => updateTargets());
    get('control-kind').addEventListener('change', () => {
      if (Number(get('control-kind').value) === 3) {
        get('control-action').value = '7'; updateTargets();
      } else if (Number(get('control-action').value) === 7) {
        get('control-action').value = '3'; updateTargets();
      }
      updateInvert();
      if (Number(get('control-action').value) === 4)
        get('control-eventKind').value = Number(get('control-kind').value) === 0 ? String(draft.eventKind || 0) : '2';
    });
    get('control-target').addEventListener('change', () => updateTargets(get('control-target').value));
    get('controls-page').addEventListener('change', () => { releaseAll(); page = Number(get('controls-page').value); render(); });
    get('controls-edit').addEventListener('click', () => { releaseAll(); editing = !editing; render(); });
    get('controls-add').addEventListener('click', () => {
      try {
        openEditor({ ...placement(controls, page), name: 'New control', kind: 0, action: 5, target: 'stop_all' }).catch(warn);
      } catch (error) { warn(error); }
    });
    get('controls-binding-filter').addEventListener('input', renderBindings);
    for (const move of [false, true]) get(move ? 'controls-move' : 'controls-copy').addEventListener('click', () => {
      const binding = bindings.find(b => b.source === get('controls-binding').value);
      if (!binding) return;
      try {
        openEditor({ ...binding, ...placement(controls, page) }, { source: binding.source, move }).catch(warn);
      } catch (error) { warn(error); }
    });
    root.addEventListener('blur', releaseAll);
    root.addEventListener('pagehide', releaseAll);
    document.addEventListener('visibilitychange', () => { if (document.hidden) releaseAll(); });
    api.onConnectionChange?.(connected => {
      if (!connected) {
        releaseAll(); meterData = null;
        for (const control of controls) if (control.kind === 3) displayMeter(control);
      }
    });
    options(get('controls-page'), Array.from({ length: 8 }, (_, i) => [i, `Page ${i + 1}`]), 0);
    return {
      start() {
        active = true;
        ++meterEpoch;
        load().catch(warn);
        if (timer === null) timer = root.setInterval(() => { if (!document.hidden) load().catch(warn); }, 700);
        if (meterTimer === null) {
          meterTimer = root.setInterval(() => { if (!meterUnsubscribe || !api.isConnected?.()) pollMeters(); }, 250);
        }
        syncMeterSubscription();
      },
      stop() {
        ++editorGeneration;
        ++meterEpoch;
        active = false;
        releaseAll();
        root.clearInterval(timer); timer = null;
        root.clearInterval(meterTimer); meterTimer = null;
        meterUnsubscribe?.(); meterUnsubscribe = null; meterData = null;
        if (dialog.open) dialog.close();
      },
      releaseAll, load,
    };
  }
  root.AudioxControls = { create, fits, placement };
})(typeof window !== 'undefined' ? window : globalThis);
