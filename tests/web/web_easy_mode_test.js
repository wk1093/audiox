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
  const unsaved = [];
  const context = apiContext({
    state: { nodes: [], edges: [], dormantEdges: [] },
    setStatus() {},
    renderFeatureToggles() {},
    applyFeatureVisibility() {},
    setFeaturesData(list) { serverFeatures = list; },
    arrangeRoutingGraph() {},
    resizeRoutingCanvas() {},
    rebuildRoutingGraph() {},
    AudioxUI: { setUnsaved(key, dirty) { unsaved.push({ key, dirty }); } },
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
  return { context, elements, shell, calls, unsaved };
}

test('Easy Mode builds default Input/Output tracks, groups inputs, compiles srcChannel/dstChannel edges, and infers tracks', () => {
  const { context } = makeFixture();
  // Match real firmware port directions from src/audio/graph.cpp:
  // usb_gadget_out is a sink (inputs=2, outputs=0); usb_gadget_in is a source (inputs=0, outputs=2).
  const things = [
    { id: 'usb_gadget_out', name: 'To computer (USB)', inputs: 2, outputs: 0 },
    { id: 'usb_gadget_in', name: 'From computer (USB)', inputs: 0, outputs: 2 },
    { id: 'mic_1', name: 'USB Mic', inputs: 0, outputs: 1 },
    { id: 'bt_001122334455_in', name: 'From Phone A (Bluetooth)', inputs: 0, outputs: 2 },
    { id: 'bluetooth_in', name: 'Legacy Bluetooth In', inputs: 0, outputs: 2 },
    { id: 'hp_1', name: 'Headphones', inputs: 2, outputs: 0 },
    { id: 'fx_1', name: 'Parametric EQ 1', inputs: 2, outputs: 2 },
    { id: 'fx_2', name: 'Compressor 2', inputs: 2, outputs: 2 },
    { id: 'usb_4ch_in', name: '4ch Interface In', inputs: 0, outputs: 4 },
    { id: 'usb_4ch_out', name: '4ch Interface Out', inputs: 4, outputs: 0 },
  ];

  const defaults = JSON.parse(JSON.stringify(context.buildDefaultEasyTracks(things)));
  assert.equal(defaults.length, 2);
  assert.deepEqual(defaults[0].inputs, ['mic_1']);
  assert.deepEqual(defaults[0].outputs, ['usb_gadget_out']);
  assert.deepEqual(defaults[1].inputs, ['usb_gadget_in']);
  assert.deepEqual(defaults[1].outputs, ['hp_1']);

  // Mono mic fans out to stereo USB capture; grouped BT inputs (including legacy ID) sum through ordered FX.
  const tracks = [
    defaults[0],
    { id: 99, name: 'Bluetooth Mix', inputs: ['bt_001122334455_in', 'bluetooth_in'], effects: ['fx_1', 'fx_2'], outputs: ['hp_1'] },
    { id: 100, name: '4ch Direct', inputs: ['usb_4ch_in'], effects: [], outputs: ['usb_4ch_out'] },
  ];
  const edges = JSON.parse(JSON.stringify(context.compileEasyTracksToEdges(tracks, things)));
  assert.deepEqual(edges, [
    { src: 'mic_1', dst: 'usb_gadget_out', srcChannel: 0, dstChannel: 0 },
    { src: 'mic_1', dst: 'usb_gadget_out', srcChannel: 0, dstChannel: 1 },
    { src: 'bt_001122334455_in', dst: 'fx_1', srcChannel: 0, dstChannel: 0 },
    { src: 'bt_001122334455_in', dst: 'fx_1', srcChannel: 1, dstChannel: 1 },
    { src: 'bluetooth_in', dst: 'fx_1', srcChannel: 0, dstChannel: 0 },
    { src: 'bluetooth_in', dst: 'fx_1', srcChannel: 1, dstChannel: 1 },
    { src: 'fx_1', dst: 'fx_2', srcChannel: 0, dstChannel: 0 },
    { src: 'fx_1', dst: 'fx_2', srcChannel: 1, dstChannel: 1 },
    { src: 'fx_2', dst: 'hp_1', srcChannel: 0, dstChannel: 0 },
    { src: 'fx_2', dst: 'hp_1', srcChannel: 1, dstChannel: 1 },
    { src: 'usb_4ch_in', dst: 'usb_4ch_out', srcChannel: 0, dstChannel: 0 },
    { src: 'usb_4ch_in', dst: 'usb_4ch_out', srcChannel: 1, dstChannel: 1 },
    { src: 'usb_4ch_in', dst: 'usb_4ch_out', srcChannel: 2, dstChannel: 2 },
    { src: 'usb_4ch_in', dst: 'usb_4ch_out', srcChannel: 3, dstChannel: 3 },
  ]);

  // Reverse-inference recovers tracks and keeps BT route labels distinct from Mic/Headphones labels.
  const btToPcEdges = [
    { src: 'bt_001122334455_in', dst: 'usb_gadget_out', srcChannel: 0, dstChannel: 0 },
    ...edges,
  ];
  const inferred = JSON.parse(JSON.stringify(context.inferEasyTracksFromEdges(btToPcEdges, things)));
  assert.equal(inferred[0].name, 'From Phone A (Bluetooth) → To computer (USB)');
  const btMix = inferred.find((t) => t.outputs.includes('hp_1'));
  assert.deepEqual(btMix.inputs.sort(), ['bluetooth_in', 'bt_001122334455_in']);
  assert.deepEqual(btMix.effects, ['fx_1', 'fx_2']);
});

test('saveEasyTracks restores previous state.edges when saveRouting fails and updates unsaved state', async () => {
  const { context, unsaved } = makeFixture();
  const originalEdges = [{ src: 'mic_1', dst: 'usb_gadget_out', srcChannel: 0, dstChannel: 0 }];
  context.state.nodes = [
    { id: 'mic_1', label: 'USB Mic', inputs: 0, outputs: 1 },
    { id: 'usb_gadget_out', label: 'To computer (USB)', inputs: 2, outputs: 0 },
  ];
  context.state.edges = originalEdges.map((e) => ({ ...e }));
  context.saveRouting = async () => false;
  await context.setEasyMode(true, true);
  context.setEasyTracksDirty(true);
  assert.equal(unsaved.at(-1).key, 'routing');
  assert.equal(unsaved.at(-1).dirty, true);

  const ok = await context.saveEasyTracks();
  assert.equal(ok, false);
  assert.deepEqual(JSON.parse(JSON.stringify(context.state.edges)), originalEdges);
});

test('Easy Mode populates dropdowns from state.nodes labels and shows real effect names instead of fx_#', async () => {
  const { context, elements } = makeFixture();
  context.state.nodes = [
    { id: 'usb_gadget_in', label: 'From computer (USB)', inputs: 0, outputs: 2 },
    { id: 'usb_gadget_out', label: 'To computer (USB)', inputs: 2, outputs: 0 },
    { id: 'mic_1', label: 'USB Mic', inputs: 0, outputs: 1 },
    { id: 'hp_1', label: 'Headphones', inputs: 2, outputs: 0 },
    { id: 'fx_4', label: 'Noise Gate (fx_4)', inputs: 2, outputs: 2 },
  ];
  context.state.edges = [
    { src: 'mic_1', dst: 'fx_4', srcChannel: 0, dstChannel: 0 },
    { src: 'fx_4', dst: 'usb_gadget_out', srcChannel: 0, dstChannel: 0 },
  ];
  context.effectsManager = {
    effectsById: new Map([['fx_4', { id: 'fx_4', type: 'gate', name: 'Studio Gate' }]]),
    displayName: (id) => (id === 'fx_4' ? 'Studio Gate' : id),
  };

  await context.setEasyMode(true, true);
  const trackCards = elements.get('easy-tracks-list').children;
  assert.equal(trackCards.length, 1);

  const flow = trackCards[0].children[1].children;
  const inputSelect = flow[0].children[1].children[0];
  const effectLabel = flow[1].children[1].children[0].children[0];
  const outputSelect = flow[2].children[1].children[0];

  assert.deepEqual(inputSelect.children.map((o) => o.textContent), ['Select input device…', 'From computer (USB)', 'USB Mic']);
  assert.deepEqual(outputSelect.children.map((o) => o.textContent), ['Select output device…', 'To computer (USB)', 'Headphones']);
  assert.equal(effectLabel.textContent, '1. Studio Gate');
});

test('Easy Mode channel selection duplicates mono to stereo and sums stereo to mono', () => {
  const { context } = makeFixture();
  const things = [
    { id: 'stereo_in', label: 'Stereo Interface', inputs: 0, outputs: 2 },
    { id: 'fx_stereo', label: 'EQ', inputs: 2, outputs: 2 },
    { id: 'hp_stereo', label: 'Headphones', inputs: 2, outputs: 0 },
    { id: 'mono_out', label: 'Mono Feed', inputs: 1, outputs: 0 },
    { id: 'usb_4ch', label: '4ch USB', inputs: 0, outputs: 4 },
  ];

  // Mono channel 1 selected from a stereo input -> stereo FX -> stereo output duplicates ch 0 to L+R.
  const monoToStereo = JSON.parse(JSON.stringify(context.compileEasyTracksToEdges([
    { id: 1, name: 'Voice', inputs: ['stereo_in'], inputChannels: { stereo_in: [0] }, effects: ['fx_stereo'], outputs: ['hp_stereo'] },
  ], things)));
  assert.deepEqual(monoToStereo, [
    { src: 'stereo_in', dst: 'fx_stereo', srcChannel: 0, dstChannel: 0 },
    { src: 'stereo_in', dst: 'fx_stereo', srcChannel: 0, dstChannel: 1 },
    { src: 'fx_stereo', dst: 'hp_stereo', srcChannel: 0, dstChannel: 0 },
    { src: 'fx_stereo', dst: 'hp_stereo', srcChannel: 1, dstChannel: 1 },
  ]);

  // Stereo input -> mono output sums both L and R into channel 0.
  const stereoToMono = JSON.parse(JSON.stringify(context.compileEasyTracksToEdges([
    { id: 2, name: 'Sum', inputs: ['stereo_in'], effects: [], outputs: ['mono_out'] },
  ], things)));
  assert.deepEqual(stereoToMono, [
    { src: 'stereo_in', dst: 'mono_out', srcChannel: 0, dstChannel: 0 },
    { src: 'stereo_in', dst: 'mono_out', srcChannel: 1, dstChannel: 0 },
  ]);

  // Specific stereo pair (3-4) from a 4ch device -> inferred back accurately.
  const pairEdges = JSON.parse(JSON.stringify(context.compileEasyTracksToEdges([
    { id: 3, name: 'Pair 3-4', inputs: ['usb_4ch'], inputChannels: { usb_4ch: [2, 3] }, effects: [], outputs: ['hp_stereo'] },
  ], things)));
  assert.deepEqual(pairEdges, [
    { src: 'usb_4ch', dst: 'hp_stereo', srcChannel: 2, dstChannel: 0 },
    { src: 'usb_4ch', dst: 'hp_stereo', srcChannel: 3, dstChannel: 1 },
  ]);
  const inferred = JSON.parse(JSON.stringify(context.inferEasyTracksFromEdges(pairEdges, things)));
  assert.deepEqual(inferred[0].inputChannels.usb_4ch, [2, 3]);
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

test('Easy Mode toggle lives only on Config page, hidden panels collapse via CSS, and sub-features have data-feature hooks', () => {
  const html = fs.readFileSync(path.join(repoRoot, 'web', 'embedded', 'index.html'), 'utf8');
  const css = fs.readFileSync(path.join(repoRoot, 'web', 'embedded', 'styles.css'), 'utf8');
  const appJs = fs.readFileSync(path.join(repoRoot, 'web', 'embedded', 'app.js'), 'utf8');
  const routingSection = html.slice(
    html.indexOf('<section class="page active" data-page="routing">'),
    html.indexOf('<section class="page" data-page="desktop">'),
  );
  assert.ok(!routingSection.includes('btn-easy-mode-toggle'));
  assert.ok(!routingSection.includes('btn-routing-to-easy'));
  const featuresCard = html.slice(html.indexOf('<section class="card stack" id="features-card">'));
  assert.ok(featuresCard.includes('id="btn-config-easy-mode"'));
  assert.match(css, /\.easy-mode-panel\[hidden\]\s*,\s*\.graph-shell\[hidden\]\s*\{\s*display:\s*none;/);
  assert.ok(html.includes('data-feature="routing.scenes"'));
  assert.ok(html.includes('data-feature="effects.plugins"'));
  assert.ok(html.includes('data-feature="routing.meters"'));
  assert.ok(html.includes('data-feature="controls.framebuffer"'));
  assert.ok(html.includes('data-feature="soundboard.grid"'));
  assert.equal((appJs.match(/\bloadFeatureToggles\(\)/g) || []).length, 1);
});
