'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');

const source = fs.readFileSync(require.resolve('../../web/embedded/controls.js'), 'utf8');
const tick = () => new Promise(resolve => setImmediate(resolve));

function fixture(initial) {
  class Element {
    constructor(tag = 'div') {
      this.tagName = tag; this.children = []; this.listeners = {}; this.value = ''; this.open = false;
      this.style = { setProperty(key, value) { this[key] = value; } }; this.classList = { toggle() {}, add() {} }; this.attributes = {}; this.dataset = {};
    }
    get options() { return this.children; }
    append(...children) {
      this.children.push(...children);
      if (this.tagName === 'select' && !this.value && children.length) this.value = children[0].value;
    }
    replaceChildren(...children) { this.children = []; if (this.tagName === 'select') this.value = ''; this.append(...children); }
    setAttribute(key, value) { this.attributes[key] = value; }
    addEventListener(name, listener) { (this.listeners[name] ||= []).push(listener); }
    async emit(name, data = {}) {
      for (const listener of this.listeners[name] || []) await listener({ preventDefault() {}, button: 0, pointerId: 1, ...data });
    }
    setPointerCapture() {}
    getBoundingClientRect() { return { left: 0, top: 0, width: 600, height: 400 }; }
    showModal() { this.open = true; }
    close() { this.open = false; }
  }
  const elements = new Map(), documentListeners = {}, windowListeners = {}, timers = new Map(), calls = [], notices = [];
  const get = id => {
    if (!elements.has(id)) elements.set(id, new Element(/(?:kind|action|target|param|eventKind|controls-page|controls-binding)$/.test(id) ? 'select' : 'div'));
    return elements.get(id);
  };
  for (const [id, count] of [['control-kind', 4], ['control-action', 9], ['control-eventKind', 3]])
    for (let i = 0; i < count; ++i) { const option = new Element('option'); option.value = String(i); get(id).append(option); }
  const document = { getElementById: get, createElement: tag => new Element(tag),
    addEventListener: (event, fn) => { documentListeners[event] = fn; } };
  let controls = structuredClone(initial), nextId = 10, delay = false, releaseRequest, connection;
  let meters = [{ id: 'device', levels: [1, .1, .01, .001] }];
  const binding = { id: 0, name: 'Pedal script', target: '5', param: '', kind: 0, action: 4,
    eventKind: 1, channel: 2, number: 69, source: 'script:5:2:69' };
  const api = { onConnectionChange: fn => { connection = fn; }, request: async (path, init) => {
    const fields = new URLSearchParams(init?.body);
    calls.push({ path, fields });
    if (path === '/api/controls/event' && delay) {
      delay = false;
      await new Promise(resolve => { releaseRequest = resolve; });
    }
    if (path === '/api/controls/save' || path === '/api/controls/import') {
      const next = path.endsWith('import') ? { ...binding } : { ...controls.find(c => c.id === Number(fields.get('id'))) };
      for (const field of ['kind', 'action', 'page', 'x', 'y', 'width', 'height', 'eventKind', 'channel', 'number'])
        next[field] = Number(fields.get(field));
      for (const field of ['name', 'target', 'param']) next[field] = Buffer.from(fields.get(`${field}_hex`), 'hex').toString();
      next.id = Number(fields.get('id')) || nextId++; next.available = true; next.revision = 123;
      controls = controls.filter(c => c.id !== next.id).concat(next);
    }
    const data = path === '/api/controls' ? { controls, bindings: [binding] } :
      path === '/api/effects' ? { effects: [{ id: 'fx_1', name: 'Gain', params: { level: 1 }, param_meta: [{ name: 'level', label: 'Level' }] }] } :
        path === '/api/routing/things' ? { things: [{ id: 'device', name: 'Device', outputs: 4, inputs: 0 }] } :
          path === '/api/audio/meters' ? { meters } : path === '/api/scripts' ? { scripts: [{ id: 5, name: 'Pedal' }] } :
          path === '/api/scenes' ? { scenes: [] } : {};
    return { ok: true, json: async () => structuredClone(data), text: async () => path === '/api/soundboard/order' ? 'test.wav\n' : 'saved' };
  } };
  const window = { document, crypto: { getRandomValues: array => array.fill(123) }, AudioxUI: { confirm: async () => true },
    addEventListener: (event, fn) => { windowListeners[event] = fn; },
    setInterval: (fn, ms) => { const id = timers.size + 1; timers.set(id, { fn, ms }); return id; },
    clearInterval: id => timers.delete(id), setTimeout, clearTimeout };
  vm.runInContext(source, vm.createContext({ window, TextEncoder, URLSearchParams, AbortController }));
  const manager = window.AudioxControls.create({ api, notify: (...args) => notices.push(args) });
  return { manager, get, api: window.AudioxControls, calls, timers, notices, controls: () => controls,
    delay: () => { delay = true; }, resolve: () => releaseRequest(), connection: value => connection(value),
    meters: value => { meters = value; },
    blur: () => windowListeners.blur(), visible: () => { document.hidden = true; documentListeners.visibilitychange(); },
    async start() { manager.start(); await tick(); },
  };
}

const control = { id: 1, name: 'Gain', kind: 0, action: 1, target: 'fx_1', param: 'level',
  page: 0, x: 0, y: 0, width: 4, height: 2, eventKind: 0, channel: 0, number: 0, available: true,
  value: .25, min: 0, max: 4, unit: '', revision: 123 };

test('held buttons serialize press/release, coalesce renewals, and release on lifecycle changes', async () => {
  const f = fixture([control]); await f.start();
  const button = f.get('controls-grid').children[0].children[0];
  f.delay(); await button.emit('pointerdown');
  [...f.timers.values()].find(timer => timer.ms === 400).fn();
  await button.emit('pointercancel');
  f.resolve(); await tick();
  const events = f.calls.filter(c => c.path.endsWith('/event'));
  assert.deepEqual(events.map(c => c.fields.get('pressed')), ['1', '0']);
  assert.equal(events[0].fields.get('revision'), '123');
  for (const stop of [f.blur, f.visible, () => f.connection(false), () => f.manager.stop()]) {
    await button.emit('pointerdown'); await tick(); stop(); await tick();
    assert.equal(f.calls.at(-1).fields.get('pressed'), '0');
    assert.equal([...f.timers.values()].filter(timer => timer.ms === 400).length, 0);
  }
});

test('native script button editor stores the script key separately from MIDI emulation', async () => {
  const f = fixture([]); await f.start();
  await f.get('controls-add').emit('click'); await tick();
  f.get('control-action').value = '8'; await f.get('control-action').emit('change');
  assert.equal(f.get('control-target').value, '5');
  assert.equal(f.get('control-script-fields').hidden, true);
  f.get('control-button-key').value = 'bluetooth';
  await f.get('controls-editor').emit('submit');
  const saved = f.calls.find(c => c.path.endsWith('/save'));
  assert.equal(saved.fields.get('action'), '8');
  assert.equal(Buffer.from(saved.fields.get('param_hex'), 'hex').toString(), 'bluetooth');
  f.manager.stop();
});

test('native script appearance updates without replacing a held button and disabled releases it', async () => {
  const f = fixture([{ ...control, action: 8, target: '5', param: 'main',
    appearance: { label: 'Headphones', status: 'Disconnected', color: '#334455', enabled: true } }]);
  await f.start();
  const tile = f.get('controls-grid').children[0], button = tile.children[0];
  assert.equal(button.children[0].textContent, 'Headphones');
  assert.equal(button.children[1].textContent, 'Disconnected');
  assert.equal(button.style.backgroundColor, '#334455');
  await button.emit('pointerdown'); await tick();
  f.controls()[0].appearance = { label: 'Headphones', status: 'Connecting', color: '#ffeebb', enabled: false };
  await f.manager.load(true); await tick();
  assert.equal(f.get('controls-grid').children[0], tile);
  assert.equal(button.disabled, true);
  assert.equal(button.children[1].textContent, 'Connecting');
  assert.equal(button.style.color, '#111');
  assert.deepEqual(f.calls.filter(c => c.path.endsWith('/event')).map(c => c.fields.get('pressed')), ['1', '0']);
  await button.emit('pointerdown'); await tick();
  assert.equal(f.calls.filter(c => c.path.endsWith('/event')).length, 2);
  f.manager.stop();
});

test('meter editor saves arbitrary channel subsets and rejects invalid ranges', async () => {
  const f = fixture([]); await f.start();
  await f.get('controls-add').emit('click'); await tick();
  f.get('control-kind').value = '3';
  await f.get('control-kind').emit('change');
  assert.equal(f.get('control-action').value, '7');
  assert.equal(f.get('control-target').value, 'device');
  f.get('control-meter-channels').value = '1,3-4';
  await f.get('controls-editor').emit('submit');
  const saved = f.calls.find(c => c.path.endsWith('/save'));
  assert.equal(saved.fields.get('kind'), '3');
  assert.equal(saved.fields.get('action'), '7');
  assert.equal(Buffer.from(saved.fields.get('param_hex'), 'hex').toString(), '000d');
  await f.get('controls-edit').emit('click');
  await f.get('controls-grid').children[0].children[0].emit('click'); await tick();
  assert.equal(f.get('control-meter-channels').value, '1,3,4');
  f.get('control-meter-channels').value = '4-2';
  await f.get('controls-editor').emit('submit');
  assert.equal(f.calls.filter(c => c.path.endsWith('/save')).length, 1);
  assert.match(f.notices.at(-1)[0], /channels/i);
  f.manager.stop();
});

test('meters display selected live channels, clear unavailable sources and never send events', async () => {
  const f = fixture([{ ...control, kind: 3, action: 7, target: 'device', param: '000a' }]);
  await f.start();
  const tile = f.get('controls-grid').children[0];
  const poll = [...f.timers.values()].find(timer => timer.ms === 250).fn;
  poll(); await tick();
  assert.equal(tile.children[1].children.length, 2);
  assert.equal(tile.children[1].children[0].children[0].textContent, '2');
  assert.equal(tile.children[1].children[0].children[1].attributes['aria-label'], 'Gain channel 2 signal level');
  assert.equal(tile.children[1].children[0].children[1].value, 2 / 3);
  assert.equal(tile.children[1].children[1].children[1].attributes['aria-label'], 'Gain channel 4 signal level');
  f.meters([{ id: 'device', levels: [1, .2] }]);
  poll(); await tick();
  assert.equal(tile.children[1].children.length, 0);
  assert.equal(tile.children[2].textContent, 'Unavailable');
  f.meters([{ id: 'device', levels: [1, .2, .3, .4] }]);
  poll(); await tick();
  assert.equal(tile.children[1].children.length, 2);
  assert.equal(f.calls.filter(c => c.path.endsWith('/event')).length, 0);
  f.manager.stop();
  assert.equal([...f.timers.values()].some(timer => timer.ms === 250), false);
});

test('all channels follow topology changes and channel 16 can be selected', async () => {
  const f = fixture([{ ...control, kind: 3, action: 7, target: 'device', param: 'all' }]);
  await f.start();
  const poll = [...f.timers.values()].find(timer => timer.ms === 250).fn;
  f.meters([{ id: 'device', levels: Array(16).fill(.5) }]);
  poll(); await tick();
  assert.equal(f.get('controls-grid').children[0].children[1].children.length, 16);
  f.controls()[0].param = '8000';
  await f.manager.load(true);
  const rows = f.get('controls-grid').children[0].children[1].children;
  assert.equal(rows.length, 1);
  assert.equal(rows[0].children[0].textContent, '16');
  f.manager.stop();
});

test('continuous controls retain their focused DOM and deliver the latest queued value', async () => {
  const f = fixture([{ ...control, kind: 1 }]); await f.start();
  const tile = f.get('controls-grid').children[0], input = tile.children[1];
  await input.emit('pointerdown'); f.delay();
  for (const value of [.3, .6, .9]) { input.value = String(value); await input.emit('input'); }
  await f.manager.load(true);
  assert.equal(f.get('controls-grid').children[0], tile);
  assert.equal(input.value, '0.9');
  f.resolve(); await tick();
  const events = f.calls.filter(c => c.path.endsWith('/event'));
  assert.deepEqual(events.map(c => c.fields.get('value')), ['0.3', '0.9']);
  await input.emit('pointerup'); f.manager.stop();
});

test('layout dragging saves grid coordinates, and the editor uses real effect metadata', async () => {
  const f = fixture([control]); await f.start();
  await f.get('controls-edit').emit('click');
  const button = f.get('controls-grid').children[0].children[0];
  await button.emit('pointerdown', { clientX: 20, clientY: 20 });
  await button.emit('pointermove', { clientX: 120, clientY: 70 });
  await button.emit('pointerup'); await tick();
  const saved = f.calls.find(c => c.path.endsWith('/save'));
  assert.equal(saved.fields.get('x'), '2'); assert.equal(saved.fields.get('y'), '1');
  await f.get('controls-grid').children[0].children[0].emit('click'); await tick();
  assert.equal(f.get('controls-dialog').open, true);
  assert.equal(f.get('control-param').value, 'level');
  assert.equal(f.get('control-param').options[0].textContent, 'Level');
  f.manager.stop();
});

test('knobs support keyboard adjustment without replacing the active element', async () => {
  const f = fixture([{ ...control, kind: 2 }]); await f.start();
  const tile = f.get('controls-grid').children[0], knob = tile.children[1];
  await knob.emit('keydown', { key: 'ArrowUp' });
  await knob.emit('keydown', { key: 'End' }); await tick();
  assert.equal(knob.attributes['aria-valuenow'], '4');
  assert.equal(knob.attributes['aria-valuemax'], '4');
  assert.equal(knob.attributes['aria-valuetext'], '4');
  assert.equal(tile.children[2].textContent, '4');
  assert.equal(f.get('controls-grid').children[0], tile);
  assert.equal(f.calls.filter(c => c.path.endsWith('/event')).at(-1).fields.get('value'), '1');
  f.manager.stop();
});

test('continuous readouts use real parameter ranges for gestures and polled values', async () => {
  const f = fixture([{ ...control, kind: 1 }]); await f.start();
  const tile = f.get('controls-grid').children[0], input = tile.children[1], output = tile.children[2];
  assert.equal(output.textContent, '1');
  input.value = '.5'; await input.emit('input'); await tick();
  assert.equal(output.textContent, '2');
  assert.equal(input.attributes['aria-valuetext'], '2');
  assert.equal(input.style['--value'], '50%');
  f.controls()[0].value = .3125;
  await f.manager.load(true);
  assert.equal(f.get('controls-grid').children[0], tile);
  assert.equal(output.textContent, '1.25');
  f.controls()[0].min = -12; f.controls()[0].max = 12; f.controls()[0].unit = ' dB';
  f.controls()[0].value = .25;
  await f.manager.load(true);
  assert.equal(f.get('controls-grid').children[0].children[2].textContent, '-6 dB');
  f.manager.stop();
});

test('Copy/Move waits for Save, preserving script channel/note metadata and exact source identity', async () => {
  const f = fixture([control]); await f.start();
  f.get('controls-binding').value = 'script:5:2:69';
  await f.get('controls-move').emit('click'); await tick();
  assert.equal(f.get('control-eventKind').value, '1');
  assert.equal(f.get('control-channel').value, '3');
  assert.equal(f.get('control-number').value, '69');
  assert.equal(f.calls.filter(c => c.path.endsWith('/import')).length, 0);
  await f.get('controls-dialog-close').emit('click');
  await f.get('controls-copy').emit('click'); await tick();
  await f.get('controls-editor').emit('submit');
  const copied = f.calls.find(c => c.path.endsWith('/import'));
  assert.equal(copied.fields.get('move'), '0');
  assert.equal(Buffer.from(copied.fields.get('source_hex'), 'hex').toString(), 'script:5:2:69');
  assert.equal(f.get('controls-dialog').open, false);
  assert.equal(f.notices.some(n => n[1] === 'warn'), false);
  f.manager.stop();
});

test('toggle buttons show target on/off state, flip on press, and follow polled state', async () => {
  const f = fixture([{ ...control, action: 2, param: '', value: 0 }]); await f.start();
  const tile = f.get('controls-grid').children[0], button = tile.children[0], state = button.children[1];
  assert.equal(button.dataset.state, 'off'); assert.equal(state.textContent, 'OFF');
  await button.emit('pointerdown');
  assert.equal(button.dataset.state, 'on'); assert.equal(state.textContent, 'ON');
  await button.emit('pointerup'); await tick();
  f.controls()[0].value = 0;
  await f.manager.load(true);
  assert.equal(f.get('controls-grid').children[0], tile);
  assert.equal(button.dataset.state, 'off');
  f.manager.stop();
});

test('inverted toggle buttons swap the indicator, and the editor saves the invert option only for toggles', async () => {
  const f = fixture([{ ...control, action: 2, param: '', value: 0, invert: true }]); await f.start();
  const button = f.get('controls-grid').children[0].children[0];
  assert.equal(button.dataset.state, 'on'); assert.equal(button.children[1].textContent, 'ON');
  await f.get('controls-edit').emit('click');
  await f.get('controls-grid').children[0].children[0].emit('click'); await tick();
  assert.equal(f.get('control-invert-field').hidden, false);
  assert.equal(f.get('control-invert').checked, true);
  f.get('control-invert').checked = false;
  await f.get('controls-editor').emit('submit'); await tick();
  assert.equal(f.calls.filter(c => c.path.endsWith('/save')).at(-1).fields.get('invert'), '0');
  await f.get('controls-grid').children[0].children[0].emit('click'); await tick();
  f.get('control-invert').checked = true;
  f.get('control-action').value = '1'; await f.get('control-action').emit('change');
  assert.equal(f.get('control-invert-field').hidden, true);
  await f.get('controls-editor').emit('submit'); await tick();
  assert.equal(f.calls.filter(c => c.path.endsWith('/save')).at(-1).fields.get('invert'), '0');
  f.manager.stop();
});

test('script buttons show emulated MIDI light colors and follow polled light state', async () => {
  const f = fixture([{ ...control, action: 4, target: '5', param: '', eventKind: 1, number: 40, light: 1 }]); await f.start();
  const tile = f.get('controls-grid').children[0], button = tile.children[0];
  assert.equal(button.dataset.light, 'on'); assert.match(button.style['--light'], /^#|rgb/);
  const first = button.style['--light'];
  f.controls()[0].light = 2;
  await f.manager.load(true);
  assert.equal(f.get('controls-grid').children[0], tile);
  assert.notEqual(button.style['--light'], first);
  f.controls()[0].light = 0;
  await f.manager.load(true);
  assert.equal(button.dataset.light, 'off'); assert.equal(button.style['--light'], 'transparent');
  f.manager.stop();
});
