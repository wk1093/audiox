const assert = require('node:assert/strict');
const { apiContext } = require('./support/api-context.js');
const { test } = require('node:test');
const fs = require('node:fs');
const vm = require('node:vm');
const source = fs.readFileSync(require.resolve('../../web/embedded/effects.js'), 'utf8');

function fixture() {
  class Element {
    constructor(tag) {
      this.tagName = tag.toUpperCase();
      this.children = [];
      this.listeners = {};
      this.style = {};
      this.value = '';
    }
    set innerHTML(_) { this.children = []; }
    append(...children) { this.children.push(...children); }
    appendChild(child) { this.children.push(child); }
    addEventListener(name, callback) { this.listeners[name] = callback; }
    setAttribute(name, value) { this[name] = value; }
    contains(target) { return this === target || this.children.some(child => child.contains?.(target)); }
    focus() { document.activeElement = this; }
    showModal() { this.open = true; }
    close() { this.open = false; this.listeners.close?.(); }
  }
  const document = { createElement: tag => new Element(tag), activeElement: null };
  const notices = [], calls = [], timers = new Map(), intervals = new Map();
  let effects = [], failure = false, timerId = 0;
  const ui = { formatMessage: text => text, resolve() {}, confirm: async () => true };
  const context = apiContext({ document, window: { AudioxUI: ui }, AudioxUI: ui,
    URLSearchParams, TextEncoder,
    setInterval: fn => { intervals.set(++timerId, fn); return timerId; },
    clearInterval: id => intervals.delete(id),
    setTimeout: fn => { timers.set(++timerId, fn); return timerId; },
    clearTimeout: id => timers.delete(id),
    fetch: async (url, options) => {
      calls.push({ url, ...options });
      if (failure) return { ok: false, status: 500, text: async () => 'disk failure' };
      if (url === '/api/soundfonts') return { ok: true, text: async () => JSON.stringify({ soundfonts: ['Test.sf2'] }) };
      if (url.startsWith('/api/soundfonts/presets?')) return { ok: true, text: async () => JSON.stringify({
        presets: [{ index: 0, name: 'Grand <piano>', bank: 0, program: 0 },
          { index: 1, name: 'Strings', bank: 0, program: 48 }],
      }) };
      if (url.startsWith('/api/soundfonts/upload?')) return { ok: true, text: async () => '{"ok":true}' };
      if (url === '/api/effect/name') {
        const fields = new URLSearchParams(options.body);
        const name = Buffer.from(fields.get('name_hex'), 'hex').toString('utf8');
        effects = effects.map(fx => fx.id === fields.get('id')
          ? { ...fx, custom_name: name, name: name || `Gain ${fx.id.slice(3)}` } : fx);
      }
      if (url === '/api/effect/set') {
        const fields = new URLSearchParams(options.body);
        effects = effects.map(fx => fx.id !== fields.get('id') ? fx : {
          ...fx, enabled: fields.has('enabled') ? fields.get('enabled') === '1' : fx.enabled,
          ...(fields.has('soundfont_hex') ? { soundfont: Buffer.from(fields.get('soundfont_hex'), 'hex').toString('utf8'),
            soundfont_loaded: true } : {}),
          params: fields.has('param') ? { ...fx.params, [fields.get('param')]: Number(fields.get('value')) } : fx.params,
        });
      }
      return { ok: true, text: async () => JSON.stringify({ effects }) };
    },
  });
  vm.runInContext(source, context);
  const manager = context.window.AudioxEffects.createManager((...args) => notices.push(args));
  const panel = new Element('div'), launchers = new Element('div'), dialog = new Element('dialog');
  manager.mountPanel(launchers, new Element('p'));
  manager.mountDialog(dialog, panel, new Element('h2'), new Element('p'), new Element('button'), new Element('div'));
  return { manager, panel, launchers, dialog, intervals, document, calls, notices, api: context.window.AudioxEffects,
    open: async () => {
      await manager.loadEffects();
      if (!manager.openEffectId && effects.length) manager.openEffect(effects[0].id);
    },
    setEffects: value => { effects = value; }, fail: () => { failure = true; },
    flush: async () => { const pending = [...timers.values()]; timers.clear(); for (const fn of pending) await fn(); } };
}

function find(element, predicate) {
  if (predicate(element)) return element;
  for (const child of element.children) { const result = find(child, predicate); if (result) return result; }
}

const gain = {
  id: 'fx_7', type: 'gain', name: 'Mic level', custom_name: 'Mic level', enabled: true,
  params: { level: 1 }, param_meta: [{ name: 'level', label: 'Level', min: 0, max: 4, default: 1 }],
};

test('graph effects have one modal button and the Effects page has only compact launchers', async () => {
  const f = fixture();
  f.setEffects([gain, { ...gain, id: 'fx_8', name: 'Other effect', custom_name: 'Other effect' }]);
  await f.manager.loadEffects();
  assert.equal(f.dialog.open, undefined);
  assert.equal(f.panel.children.length, 0);
  assert.equal(f.launchers.children.length, 2);
  assert.equal(find(f.launchers, el => el.className === 'fx-parameter'), undefined);
  const node = { properties: { thingId: 'fx_8' }, inputs: [{}, {}], outputs: [{}, {}],
    addWidget(...args) { this.widgets.push(args); } };
  f.manager.registerNode(node);
  assert.equal(node.widgets.length, 1);
  assert.deepEqual(node.widgets[0].slice(0, 2), ['button', 'Open controls']);
  await node.widgets[0][3]();
  assert.equal(f.dialog.open, true);
  assert.equal(f.manager.openEffectId, 'fx_8');
  assert.equal(find(f.panel, el => el.className === 'fx-card-head').textContent, 'Other effect');
  const parameter = find(f.panel, el => el.className === 'fx-parameter');
  assert.ok(find(parameter, el => el['aria-label'] === 'Map MIDI CC to Level for Other effect'));
  assert.equal(find(f.panel, el => el.tagName === 'SUMMARY' && el.textContent === 'Pad lighting').textContent, 'Pad lighting');
  let isolated = false;
  f.dialog.listeners.keydown({ stopPropagation: () => { isolated = true; } });
  assert.equal(isolated, true);
});

test('closing cancels active and in-flight MIDI learning but still saves queued parameter edits', async () => {
  const f = fixture();
  f.setEffects([gain]);
  const trigger = f.document.createElement('button');
  f.document.activeElement = trigger;
  await f.open();
  const pending = f.manager.beginCcCapture(gain.id, 'level');
  f.dialog.close();
  assert.equal(await pending, false);
  assert.equal(f.manager.ccTarget, null);
  assert.equal(f.intervals.size, 0);
  assert.equal(f.document.activeElement, trigger);
  f.manager.openEffect(gain.id);
  assert.equal(await f.manager.beginNoteCapture(gain.id), true);
  assert.equal(f.intervals.size, 1);
  f.manager.queueParamUpdate(gain.id, 'level', 2);
  f.dialog.close();
  assert.equal(f.manager.noteTarget, null);
  assert.equal(f.intervals.size, 0);
  await f.flush();
  assert.equal(f.manager.effectsById.get(gain.id).params.level, 2);
  assert.equal(f.panel.children.length, 0);
  f.manager.openEffect(gain.id);
  f.setEffects([]);
  await f.manager.loadEffects();
  assert.equal(f.dialog.open, false);
});

test('SoundFont controls load named presets, upload SF2 bytes and report failures', async () => {
  const f = fixture();
  f.setEffects([{ ...gain, type: 'soundfont', name: 'SoundFont Synth', soundfont: '',
    params: { gain: 0.7, preset: 0 }, param_meta: [
      { name: 'gain', label: 'Output Gain', min: 0, max: 4, default: 0.7 },
      { name: 'preset', label: 'Preset Index', min: 0, max: 4095, default: 0 },
    ] }]);
  await f.open();
  await new Promise(setImmediate);
  let section = find(f.panel, el => el.className === 'fx-soundfont');
  const font = find(section, el => el['aria-label'] === 'SoundFont for SoundFont Synth');
  const preset = find(section, el => el['aria-label'] === 'SoundFont preset for SoundFont Synth');
  assert.deepEqual(font.children.map(el => el.textContent), ['Choose a SoundFont', 'Test.sf2']);
  font.value = 'Test.sf2';
  await font.listeners.change();
  assert.equal(preset.children[0].textContent, 'Grand <piano> (bank 0, program 0)');
  preset.value = '1';
  await find(section, el => el.textContent === 'Load SoundFont').listeners.click();
  let fields = new URLSearchParams(f.calls.find(call => call.url === '/api/effect/set').body);
  assert.equal(Buffer.from(fields.get('soundfont_hex'), 'hex').toString(), 'Test.sf2');
  assert.equal(fields.get('value'), '1');
  await new Promise(setImmediate);
  section = find(f.panel, el => el.className === 'fx-soundfont');
  const file = find(section, el => el.type === 'file');
  const uploaded = { name: 'Test.sf2', size: 1024 };
  file.files = [uploaded];
  await file.listeners.change();
  const upload = f.calls.find(call => call.url.startsWith('/api/soundfonts/upload?'));
  assert.equal(upload.method, 'PUT');
  assert.equal(upload.body, uploaded);
  assert.equal(upload.headers['Content-Type'], 'application/octet-stream');
  const count = f.calls.length;
  file.files = [{ name: '../unsafe.sf2', size: 1024 }];
  await file.listeners.change();
  assert.equal(f.calls.length, count);
  file.files = [{ name: 'Too Large.sf2', size: 64 * 1024 * 1024 + 1 }];
  await file.listeners.change();
  assert.equal(f.calls.length, count);
  f.fail();
  file.files = [uploaded];
  await file.listeners.change();
  assert.match(f.notices.at(-1)[0], /disk failure/);
});

test('pitch quality uses a named dropdown, supports reset and synchronizes MIDI changes', async () => {
  const f = fixture();
  const pitch = { ...gain, type: 'pitch', params: { quality: 0 },
    param_meta: [{ name: 'quality', label: 'Quality', min: 0, max: 2, default: 0 }] };
  f.setEffects([pitch]);
  await f.open();
  const control = find(f.panel, el => el.className === 'fx-parameter');
  const select = find(control, el => el.tagName === 'SELECT');
  assert.deepEqual(select.children.map(el => el.textContent), ['High', 'Balanced', 'Economy']);
  assert.equal(find(control, el => el.type === 'range'), undefined);
  select.value = '1';
  select.listeners.change();
  await f.flush();
  let fields = new URLSearchParams(f.calls.find(call => call.url === '/api/effect/set').body);
  assert.equal(fields.get('param'), 'quality');
  assert.equal(fields.get('value'), '1');
  f.manager.syncParamView('fx_7', 'quality', 2);
  assert.equal(select.value, '2');
  assert.ok(find(control, el => el['aria-label'] === 'Map MIDI CC to Quality for Mic level'));
  find(control, el => el.textContent === 'Reset').listeners.click();
  await f.flush();
  fields = new URLSearchParams(f.calls.filter(call => call.url === '/api/effect/set').at(-1).body);
  assert.equal(fields.get('value'), '0');
  const node = { properties: { thingId: 'fx_7' }, addWidget(...args) { this.widgets.push(args); } };
  f.manager.applyWidgets(node, pitch);
  assert.equal(node.widgets.length, 1);
  assert.equal(node.widgets[0][0], 'button');
  assert.equal(node.widgets[0][1], 'Open controls');
  await node.widgets[0][3]();
  assert.equal(f.dialog.open, true);
  f.document.activeElement = select;
  const before = f.panel.children[0];
  await f.open();
  assert.equal(f.panel.children[0], before);
});
test('advanced builtins have names, dynamic sliders and type-specific help, not plugin UI', async () => {
  const names = { compressor: 'Compressor', limiter: 'Limiter', eq: 'Parametric EQ',
    multiband: 'Multiband Compressor', noise_reduction: 'Noise Reduction' };
  for (const [type, name] of Object.entries(names)) {
    const f = fixture();
    assert.equal(f.api.effectName({ id: 'fx_9', type }), `${name} 9`);
    const param = type === 'compressor' ? 'threshold_db' : type === 'limiter' ? 'ceiling_db' :
      type === 'eq' ? 'mid_gain_db' : type === 'multiband' ? 'low_threshold_db' : 'reduction_db';
    const fx = { ...gain, type, name: `${name} 9`, params: { [param]: 0 },
      param_meta: [{ name: param, label: 'Test parameter', min: -60, max: 30, default: 0 }] };
    const [meta] = f.api.dynamicParamList(fx);
    assert.ok(meta.description.length > 20);
    if (type === 'compressor') {
      assert.match(meta.description, /above.*compressed/);
      assert.doesNotMatch(meta.description, /gate/);
    }
    f.setEffects([fx]);
    await f.open();
    assert.ok(find(f.panel, el => el.className === 'fx-parameter'));
    assert.equal(find(f.panel, el => el.textContent === 'Open custom UI'), undefined);
  }
});
test('advanced EQ shows only active bands with filter dropdowns and APO import/export', async () => {
  const f = fixture();
  assert.equal(f.api.effectName({ id: 'fx_3', type: 'advanced_eq' }), 'Advanced EQ 3');
  const param_meta = [{ name: 'preamp_db', label: 'Preamp', min: -30, max: 30, default: 0 },
    { name: 'bands', label: 'Bands', min: 1, max: 32, default: 2 }];
  const params = { preamp_db: 0, bands: 2 };
  for (let band = 1; band <= 3; ++band) {
    for (const [field, max] of [['type', 8], ['hz', 20000], ['gain_db', 30], ['q', 20]]) {
      param_meta.push({ name: `band${band}_${field}`, label: `Band ${band} ${field}`, min: 0, max, default: 1 });
      params[`band${band}_${field}`] = 1;
    }
  }
  const fx = { ...gain, id: 'fx_3', type: 'advanced_eq', name: 'Advanced EQ 3', params, param_meta };
  assert.equal(f.api.visibleParamList(fx).filter(row => row.name.startsWith('band3')).length, 0);
  assert.ok(f.api.visibleParamList(fx).some(row => row.name === 'band2_q'));
  f.setEffects([fx]);
  await f.open();
  assert.ok(find(f.panel, el => el.textContent === 'Band 2'));
  assert.equal(find(f.panel, el => el.textContent === 'Band 3'), undefined);
  const select = find(f.panel, el => el.tagName === 'SELECT' && el.children.some(o => o.textContent === 'Low Shelf'));
  assert.ok(select);
  assert.ok(find(f.panel, el => el.textContent === 'Import APO'));
  assert.ok(find(f.panel, el => el.textContent === 'Export'));
});
test('effects use saved or readable names, never internal IDs in their graph titles', async () => {
  const f = fixture();
  assert.equal(f.api.effectName({ id: 'fx_3', type: 'gate' }), 'Noise Gate 3');
  assert.equal(f.api.effectName({ id: 'fx_4', type: 'cut' }), 'Mute 4');
  f.setEffects([gain]);
  await f.open();
  const node = { properties: { thingId: gain.id }, addWidget() {} };
  f.manager.registerNode(node);
  assert.equal(node.title, 'Mic level');
  assert.equal(find(f.panel, el => el.className === 'fx-card-head').textContent, 'Mic level');
  const advanced = find(f.panel, el => el.className === 'fx-advanced');
  assert.match(advanced.children[1].textContent, /fx_7/);
  const midi = find(f.panel, el => el.className === 'fx-midi-details');
  assert.equal(midi.open, false);
});

test('rename saves UTF-8 safely, updates graph, and preserves routing IDs', async () => {
  const f = fixture();
  f.setEffects([gain]);
  await f.open();
  const node = { properties: { thingId: gain.id }, addWidget() {} };
  f.manager.registerNode(node);
  await f.manager.setName(gain.id, 'Voice "café" & +');
  const fields = new URLSearchParams(f.calls.find(call => call.url === '/api/effect/name').body);
  assert.equal(fields.get('id'), gain.id);
  assert.equal(Buffer.from(fields.get('name_hex'), 'hex').toString('utf8'), 'Voice "café" & +');
  assert.equal(node.title, 'Voice "café" & +');
  await f.manager.setName(gain.id, '');
  assert.equal(node.title, 'Gain 7');
  const count = f.calls.length;
  await assert.rejects(f.manager.setName(gain.id, 'é'.repeat(32)), /63 UTF-8 bytes/);
  await assert.rejects(f.manager.setName(gain.id, 'bad\nname'), /control characters/);
  assert.equal(f.calls.length, count);
  f.fail();
  await assert.rejects(f.manager.setName(gain.id, 'unsaved'), /500.*disk failure/);
  assert.equal(node.title, 'Gain 7');
  assert.equal(f.manager.mutationInFlight, 0);
});

test('parameter controls pair sliders and numeric fields with help, units and reset', async () => {
  const f = fixture();
  f.setEffects([gain]);
  await f.open();
  const control = find(f.panel, el => el.className === 'fx-parameter');
  assert.match(control.children[0].children[0].textContent, /Level \(x\)/);
  const info = control.children[0].children[1];
  assert.equal(info.tagName, 'DETAILS');
  assert.equal(info.open, undefined);
  assert.equal(info.children[0]['aria-label'], 'Help for Level');
  assert.match(info.children[0].title, /1 is unchanged/);
  assert.match(info.children[1].textContent, /1 is unchanged/);
  const [slider, number, reset] = control.children[1].children;
  assert.equal(number['aria-describedby'], info.children[1].id);
  number.value = '2.5';
  number.listeners.change();
  assert.equal(slider.value, '2.5');
  await f.flush();
  assert.equal(new URLSearchParams(f.calls.at(-1).body).get('value'), '2.5');
  assert.match(f.notices.at(-1)[0], /Mic level: Level saved/);
  number.value = '5';
  number.listeners.change();
  await f.flush();
  assert.match(f.notices.at(-1)[0], /between 0 and 4/);
  reset.listeners.click();
  await f.flush();
  assert.equal(number.value, '1');
  assert.equal(new URLSearchParams(f.calls.at(-1).body).get('value'), '1');
});

test('parameter help closes on Escape and effect disclosures survive rerendering', async () => {
  const f = fixture();
  f.setEffects([gain]);
  await f.open();
  const info = find(f.panel, el => el.className === 'fx-param-info');
  let focused = false, stopped = false;
  info.children[0].focus = () => { focused = true; };
  info.open = true;
  info.listeners.keydown({ key: 'Escape', stopPropagation: () => { stopped = true; } });
  assert.equal(info.open, false);
  assert.equal(focused, true);
  assert.equal(stopped, true);
  const midi = find(f.panel, el => el.className === 'fx-midi-details');
  midi.open = true;
  midi.listeners.toggle();
  f.manager.renderPanel();
  assert.equal(find(f.panel, el => el.className === 'fx-midi-details').open, true);
  const reopened = find(f.panel, el => el.className === 'fx-midi-details');
  reopened.open = false;
  reopened.listeners.toggle();
  f.manager.renderPanel();
  assert.equal(find(f.panel, el => el.className === 'fx-midi-details').open, false);
});

test('noise floor keeps four decimals, channels stay integral, and failures are visible', async () => {
  const f = fixture();
  const pitch = { ...gain, type: 'pitch', params: { noise_floor: 0.001 },
    param_meta: [{ name: 'noise_floor', label: 'Noise Floor', min: 0.0001, max: 0.02, default: 0.001 }] };
  const [meta] = f.api.dynamicParamList(pitch);
  assert.equal(meta.precision, 4);
  assert.equal(meta.step, 0.0001);
  assert.ok(meta.description.length > 20);
  f.setEffects([pitch]);
  await f.open();
  await f.manager.setParam(gain.id, 'noise_floor', 0.0011);
  assert.equal(new URLSearchParams(f.calls.at(-1).body).get('value'), '0.0011');
  f.fail();
  f.manager.queueParamUpdate(gain.id, 'noise_floor', 0.0012);
  await f.flush();
  assert.match(f.notices.at(-1)[0], /500.*disk failure/);
  const channels = f.api.dynamicParamList({ type: 'cut', params: { channels: 2 },
    param_meta: [{ name: 'channels', min: 1, max: 16, default: 2 }] })[0];
  assert.equal(channels.step, 1);
  assert.equal(channels.precision, 0);
});

test('background refresh does not destroy a focused name or parameter draft', async () => {
  const f = fixture();
  f.setEffects([gain]);
  await f.open();
  const name = find(f.panel, el => el.type === 'text');
  name.value = 'Draft';
  name.listeners.input();
  f.document.activeElement = name;
  const count = f.calls.length;
  f.setEffects([{ ...gain, name: 'Remote' }]);
  await f.open();
  assert.equal(f.calls.length, count);
  assert.equal(name.value, 'Draft');
  f.document.activeElement = null;
  await f.open();
  assert.equal(find(f.panel, el => el.className === 'fx-card-head').textContent, 'Remote');
  assert.equal(find(f.panel, el => el.type === 'text').value, 'Draft');
});

test('failed enable leaves the displayed state unchanged', async () => {
  const f = fixture();
  f.setEffects([gain]);
  await f.open();
  f.fail();
  await assert.rejects(f.manager.setEnabled(gain.id, false), /500/);
  assert.equal(f.manager.effectsById.get(gain.id).enabled, true);
});
