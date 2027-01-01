const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const { test } = require('node:test');
const vm = require('node:vm');
const { apiContext } = require('./support/api-context.js');
const { appSource } = require('./support/app-source.js');

const repoRoot = path.resolve(__dirname, '..', '..');
const source = appSource();

function makeEl(tag = 'div') {
  return {
    tagName: tag.toUpperCase(),
    value: '',
    hidden: false,
    disabled: false,
    children: [],
    dataset: {},
    attributes: {},
    append(...items) { this.children.push(...items); },
    replaceChildren(...items) { this.children = [...items]; },
    setAttribute(k, v) { this.attributes[k] = v; },
    addEventListener(name, cb) { this[name] = cb; },
  };
}

function makeFixture() {
  const elements = new Map();
  const shell = makeEl('section');
  const calls = [];
  let serverEasy = false;
  let serverFeatures = [
    { id: 'routing', parent: null, label: 'Routing', description: '', page: 'routing', enabled: true, effective: true },
    { id: 'midi', parent: null, label: 'MIDI', description: '', page: 'midi', enabled: true, effective: true },
  ];
  const context = apiContext({
    state: { things: [], edges: [], dormantEdges: [] },
    setStatus() {},
    renderFeatureToggles() {},
    applyFeatureVisibility() {},
    setFeaturesData(list) { serverFeatures = list; },
    arrangeRoutingGraph() {},
    resizeRoutingCanvas() {},
    buildNodesFromThings() {},
    saveRouting: async () => true,
    loadRoutingFile: async () => {},
    document: {
      createElement: (tag) => makeEl(tag),
      getElementById(id) {
        if (!elements.has(id)) elements.set(id, makeEl('div'));
        return elements.get(id);
      },
      querySelector(sel) {
        if (sel === '.graph-shell') return shell;
        return null;
      },
    },
    fetch: async (url, options = {}) => {
      calls.push({ url, method: options.method || 'GET', body: options.body || '' });
      if (url === '/api/easy_mode' && options.method === 'POST') {
        const params = new URLSearchParams(options.body);
        serverEasy = params.get('enabled') === '1';
        return { ok: true, text: async () => JSON.stringify({ ok: true, easy_mode: serverEasy, features: serverFeatures }) };
      }
      if (url === '/api/easy_mode') {
        return { ok: true, text: async () => JSON.stringify({ easy_mode: serverEasy, features: serverFeatures }) };
      }
      return { ok: false, status: 404, text: async () => 'not found' };
    },
  });
  const start = source.indexOf('let easyModeEnabled = false;');
  const endMarker = "document.getElementById('btn-easy-tracks-save')?.addEventListener('click', () => {";
  const end = source.indexOf('});', source.indexOf(endMarker, start)) + 3;
  vm.runInContext(source.slice(start, end), context);
  return { context, elements, shell, calls };
}

test('Easy Mode builds default Input/Output tracks, groups inputs, compiles linear effect chains, and infers tracks', () => {
  const { context } = makeFixture();
  const things = [
    { id: 'usb_gadget_out', name: 'USB Host Playback', inputs: 0, outputs: 2, is_gadget: true },
    { id: 'usb_gadget_in', name: 'USB Host Capture', inputs: 2, outputs: 0, is_gadget: true },
    { id: 'mic_1', name: 'USB Mic', inputs: 0, outputs: 1 },
    { id: 'bt_a_in', name: 'From Phone A (Bluetooth)', inputs: 0, outputs: 2 },
    { id: 'bt_b_in', name: 'From Phone B (Bluetooth)', inputs: 0, outputs: 2 },
    { id: 'hp_1', name: 'Headphones', inputs: 2, outputs: 0 },
    { id: 'fx_1', name: 'Parametric EQ 1', inputs: 2, outputs: 2 },
    { id: 'fx_2', name: 'Compressor 2', inputs: 2, outputs: 2 },
  ];

  const defaults = JSON.parse(JSON.stringify(context.buildDefaultEasyTracks(things)));
  assert.equal(defaults.length, 2);
  assert.deepEqual(defaults[0].inputs, ['mic_1']);
  assert.deepEqual(defaults[0].outputs, ['usb_gadget_in']);
  assert.deepEqual(defaults[1].inputs, ['usb_gadget_out']);
  assert.deepEqual(defaults[1].outputs, ['hp_1']);

  // Mono mic fans out to stereo USB capture; grouped BT inputs sum through ordered FX into Headphones.
  const tracks = [
    defaults[0],
    { id: 99, name: 'Bluetooth Mix', inputs: ['bt_a_in', 'bt_b_in'], effects: ['fx_1', 'fx_2'], outputs: ['hp_1'] },
  ];
  const edges = JSON.parse(JSON.stringify(context.compileEasyTracksToEdges(tracks, things)));
  assert.deepEqual(edges, [
    { src: 'mic_1', dst: 'usb_gadget_in', srcCh: 0, dstCh: 0 },
    { src: 'mic_1', dst: 'usb_gadget_in', srcCh: 0, dstCh: 1 },
    { src: 'bt_a_in', dst: 'fx_1', srcCh: 0, dstCh: 0 },
    { src: 'bt_a_in', dst: 'fx_1', srcCh: 1, dstCh: 1 },
    { src: 'bt_b_in', dst: 'fx_1', srcCh: 0, dstCh: 0 },
    { src: 'bt_b_in', dst: 'fx_1', srcCh: 1, dstCh: 1 },
    { src: 'fx_1', dst: 'fx_2', srcCh: 0, dstCh: 0 },
    { src: 'fx_1', dst: 'fx_2', srcCh: 1, dstCh: 1 },
    { src: 'fx_2', dst: 'hp_1', srcCh: 0, dstCh: 0 },
    { src: 'fx_2', dst: 'hp_1', srcCh: 1, dstCh: 1 },
  ]);

  // Reverse-inference recovers both the mono input track and the grouped BT chain.
  const inferred = JSON.parse(JSON.stringify(context.inferEasyTracksFromEdges(edges, things)));
  assert.equal(inferred.length, 2);
  assert.deepEqual(inferred[1].inputs.sort(), ['bt_a_in', 'bt_b_in']);
  assert.deepEqual(inferred[1].effects, ['fx_1', 'fx_2']);
  assert.deepEqual(inferred[1].outputs, ['hp_1']);
});

test('Easy Mode toggle switches panel visibility and posts apply_preset to /api/easy_mode', async () => {
  const { context, elements, shell, calls } = makeFixture();
  await context.loadEasyMode();
  assert.equal(elements.get('easy-mode-panel').hidden, true);
  assert.equal(shell.hidden, false);

  await context.setEasyMode(true, true);
  assert.equal(calls.at(-1).url, '/api/easy_mode');
  assert.equal(calls.at(-1).body, 'enabled=1&apply_preset=1');
  assert.equal(elements.get('easy-mode-panel').hidden, false);
  assert.equal(shell.hidden, true);

  await context.setEasyMode(false, true);
  assert.equal(calls.at(-1).body, 'enabled=0&apply_preset=1');
  assert.equal(elements.get('easy-mode-panel').hidden, true);
  assert.equal(shell.hidden, false);
});

test('Easy Mode toggle lives only on Config page and hidden panels collapse via CSS', () => {
  const html = fs.readFileSync(path.join(repoRoot, 'web', 'embedded', 'index.html'), 'utf8');
  const css = fs.readFileSync(path.join(repoRoot, 'web', 'embedded', 'styles.css'), 'utf8');
  const routingSection = html.slice(
    html.indexOf('<section class="page active" data-page="routing">'),
    html.indexOf('<section class="page" data-page="desktop">'),
  );
  assert.ok(!routingSection.includes('btn-easy-mode-toggle'));
  assert.ok(!routingSection.includes('btn-routing-to-easy'));
  const featuresCard = html.slice(html.indexOf('<section class="card stack" id="features-card">'));
  assert.ok(featuresCard.includes('id="btn-config-easy-mode"'));
  assert.match(css, /\.easy-mode-panel\[hidden\]\s*,\s*\.graph-shell\[hidden\]\s*\{\s*display:\s*none;/);
});
