'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const { demoHtml, demoCss } = require('../../web/embedded/build.js');

const embedded = path.resolve(__dirname, '../../web/embedded');
const read = (name) => fs.readFileSync(path.join(embedded, name), 'utf8');

function demoContext() {
  const timers = [];
  const context = vm.createContext({
    console, URL, URLSearchParams, Response, Blob, TextEncoder, TextDecoder, DOMException, ReadableStream,
    ArrayBuffer, Uint8Array, performance,
    location: { href: 'https://example.test/audiox/demo/' },
    fetch: async () => { throw new Error('demo must not reach the network for /api/'); },
    // Simulation loops are not needed; request latency resolves immediately.
    setTimeout: (fn, ms) => { if (ms < 1000) timers.push(setImmediate(fn)); return 0; },
    setInterval: () => 0,
    clearInterval: () => {},
  });
  context.globalThis = context;
  vm.runInContext(read('demo/mock-data.js'), context);
  vm.runInContext(read('demo/mock-api.js'), context);
  return context;
}

test('demo requires activity-hook consent and reports the new event mask', async () => {
  const context = demoContext();
  const body = new URLSearchParams({
    name_hex: Buffer.from('Ducking').toString('hex'),
    script_hex: Buffer.from("hook('device_active','mic',function(e) end)").toString('hex'),
  }).toString();
  const save = (payload) => context.apiFetch('/api/scripts', { method: 'POST', body: payload });
  assert.equal((await save(body)).status, 409);
  assert.equal((await save(body + '&activity_ack=1')).status, 200);
  const { scripts } = await (await context.apiFetch('/api/scripts')).json();
  assert.equal(scripts.find(script => script.name === 'Ducking').event_mask, 16384);
});

test('demo build swaps api.js for the simulated device and relativizes asset URLs', () => {
  const html = demoHtml(read('index.html'));
  assert.doesNotMatch(html, /src="\/api\.js"/);
  assert.ok(html.indexOf('./demo/mock-data.js') < html.indexOf('./demo/mock-api.js'));
  assert.ok(html.indexOf('./demo/mock-api.js') < html.indexOf('./app.js'));
  assert.doesNotMatch(html, /\s(?:src|href)="\/(?!\/)/);
  assert.match(html, /<title>AudioX Live Demo<\/title>/);
  assert.equal(demoCss("a{background:url('/logo_nobg.svg')} b{src:url(//cdn/x)}"),
    "a{background:url('./logo_nobg.svg')} b{src:url(//cdn/x)}");
});

test('demo gateway answers every API path the UI requests', async () => {
  const context = demoContext();
  assert.equal(context.AudioxApi.demo, true);
  const paths = new Set();
  for (const name of fs.readdirSync(embedded, { recursive: true })
    .filter((file) => /^(?:app\/)?[^/]+\.js$/.test(file))) {
    for (const [, literal] of read(name).matchAll(/'(\/api\/[^'?]+)'/g)) paths.add(literal);
  }
  // Templated paths built at runtime by the UI.
  ['/api/scenes/save', '/api/system/history', '/api/system/logs', '/api/config/restore/check',
    '/api/soundboard/trigger/airhorn.wav', '/api/soundboard/press/airhorn.wav', '/api/rootfs/sfx/airhorn.wav']
    .forEach((p) => paths.add(p));
  // Upload/download paths are handled by AudioxApi.upload/download rather than request().
  for (const p of ['/api/update', '/api/config/restore', '/api/config/backup']) paths.delete(p);
  assert.ok(paths.size > 60);
  const missing = [];
  for (const p of paths) {
    const text = await (await context.apiFetch(p)).text();
    if (text.startsWith('not found:')) missing.push(p);
  }
  assert.deepEqual(missing, [], `API paths not simulated: ${missing.join(', ')}`);
});

test('demo reports no HAT and rejects confirmation without a detected signature', async () => {
  const context = demoContext();
  const info = await (await context.apiFetch('/api/system/info')).json();
  assert.equal(info.hat.detection, 'absent');
  assert.equal((await context.apiFetch('/api/system/hat', { method: 'POST', body: 'confirmed=1' })).status, 409);
  const forget = await context.apiFetch('/api/system/hat', { method: 'POST', body: 'confirmed=0' });
  assert.deepEqual(await forget.json(), { confirmed: false });
});

test('virtual controls copy and move one exact binding while preserving independent actions', async () => {
  const context = demoContext();
  const get = () => context.apiFetch('/api/controls').then(r => r.json());
  const send = (path, fields) => context.apiFetch(`/api/controls/${path}`, {
    method: 'POST', body: new URLSearchParams(fields).toString(),
  });
  const fields = { source_hex: Buffer.from('effect_cc:8:fx_5:drive').toString('hex'), name_hex: Buffer.from('Drive').toString('hex'),
    kind: 1, page: 1, x: 0, y: 0, width: 4, height: 2, move: 0 };
  assert.equal((await send('import', fields)).status, 200);
  let data = await get();
  assert.ok(data.bindings.some(b => b.source === 'effect_cc:8:fx_5:drive'));
  const copied = data.controls.find(c => c.name === 'Drive');
  assert.equal((await send('import', { ...fields, move: 1, x: 4 })).status, 200);
  data = await get();
  assert.equal(data.bindings.some(b => b.source === 'effect_cc:8:fx_5:drive'), false);
  assert.ok(data.bindings.some(b => b.source === 'effect_cc:6:fx_6:feedback'));
  assert.equal((await send('event', { id: copied.id, owner: 'web-test', revision: copied.revision, pressed: 1, value: .5 })).status, 200);
  const effects = await (await context.apiFetch('/api/effects')).json();
  assert.equal(effects.effects.find(fx => fx.id === 'fx_5').params.drive, 4);
  assert.equal((await send('import', { ...fields, source_hex: Buffer.from('script:1:9:44').toString('hex'),
    kind: 0, move: 1, y: 2 })).status, 200);
  const scripts = await (await context.apiFetch('/api/scripts')).json();
  assert.equal(scripts.scripts.find(s => s.id === 1).midi_enabled, false);
  assert.equal(scripts.scripts.find(s => s.id === 2).midi_enabled, true);
});

test('virtual buttons enforce ownership, suppress repeats, and expire exactly at their lease deadline', async () => {
  const context = demoContext();
  context.testNow = 1000;
  vm.runInContext('Date.now = () => testNow', context);
  const get = () => context.apiFetch('/api/controls').then(r => r.json());
  const send = (fields) => context.apiFetch('/api/controls/event', { method: 'POST', body: new URLSearchParams(fields).toString() });
  const imported = await context.apiFetch('/api/controls/import', { method: 'POST', body: new URLSearchParams({
    source_hex: Buffer.from('effect_cc:8:fx_5:drive').toString('hex'), name_hex: Buffer.from('Pedal').toString('hex'),
    kind: 0, page: 1, x: 0, y: 0, width: 4, height: 2, move: 0,
  }).toString() });
  assert.equal(imported.status, 200);
  const control = (await get()).controls.find(c => c.name === 'Pedal');
  const event = { id: control.id, owner: 'web-test', revision: control.revision, pressed: 1, value: 1 };
  assert.equal((await send(event)).status, 200);
  assert.equal((await send({ ...event, owner: 'touch' })).status, 409);
  assert.equal((await send(event)).status, 200);
  context.testNow = 2499;
  assert.equal((await get()).controls.find(c => c.id === control.id).value, 1);
  context.testNow = 2500;
  assert.equal((await get()).controls.find(c => c.id === control.id).value, 0);
});

test('desktop endpoints report that no companion is connected in the demo', async () => {
  const context = demoContext();
  const get = (url, options) => context.apiFetch(url, options);
  const rules = await get('/api/desktop/rules');
  assert.equal(rules.status, 200);
  assert.deepEqual(await rules.json(), {
    status: 'unavailable', routing_ok: null, rules: '# audiox desktop routes v1\n',
  });
  const cases = [
    ['/api/desktop/update', { method: 'POST', body: 'tag=v1.2.3' }, 409],
    ['/api/desktop/update', undefined, 400],
    ['/api/desktop/update?id=1', undefined, 404],
    ['/api/desktop/rules?session=1', { method: 'PUT', body: '# audiox desktop routes v1\n' }, 409],
    ['/api/desktop/inventory', { method: 'POST', body: 'session=1' }, 409],
    ['/api/desktop/inventory', undefined, 400],
    ['/api/desktop/inventory?id=1', undefined, 404],
    ['/api/desktop/default', { method: 'POST', body: 'session=1&name_hex=73696e6b' }, 409],
    ['/api/desktop/default', undefined, 400],
    ['/api/desktop/default?session=1', undefined, 409],
    ['/api/desktop/default?id=1', undefined, 404],
  ];
  for (const [url, options, status] of cases) {
    const response = await get(url, options);
    assert.equal(response.status, status, url);
    assert.ok((await response.json()).error, url);
  }
});

test('demo device state is consistent across routing, effects and meters', async () => {
  const context = demoContext();
  const json = async (url, init) => (await context.apiFetch(url, init)).json();
  const { things } = await json('/api/routing/things');
  const ids = new Set(things.map((thing) => thing.id));
  const reload = await json('/api/routing/reload', { method: 'POST' });
  assert.equal(reload.skippedEdges, 0, 'every demo route should resolve');
  assert.ok(reload.edges >= 20 && reload.edges <= 40);

  const { effects } = await json('/api/effects');
  assert.ok(effects.length >= 5 && effects.length <= 10);
  for (const fx of effects) {
    assert.ok(ids.has(fx.id));
    assert.deepEqual(Object.keys(fx.params), fx.param_meta.map((meta) => meta.name));
  }

  const created = await json('/api/effect/create', { method: 'POST', body: 'type=reverb' });
  assert.equal(created.ok, true);
  assert.ok((await json('/api/routing/things')).things.some((thing) => thing.id === created.id));

  const { meters } = await json('/api/audio/meters');
  assert.equal(meters.length, things.length + 1);
  assert.ok(meters.every((meter) => meter.levels.every((level) => level >= 0 && level <= 1)));
  assert.ok(meters.find((meter) => meter.id === 'usb_gadget_out').levels.some((level) => level > 0));

  const spectrum = await json('/api/audio/spectrum?id=usb_gadget_out');
  assert.equal(spectrum.active, true);
  assert.equal(spectrum.bands.length, 96);
  assert.ok(spectrum.bands.every((db) => db >= -120 && db <= 0));
  assert.equal((await context.apiFetch('/api/audio/spectrum?id=missing')).status, 404);

  const info = await json('/api/system/info');
  const { storage } = info;
  assert.equal(storage.used_bytes + storage.free_bytes + storage.reserved_bytes, storage.total_bytes);
  assert.equal(typeof info.version, 'string');
  assert.ok(Number.isFinite(info.uptime_secs));

  const { scripts } = await json('/api/scripts');
  assert.ok(scripts.every((script) => /^[0-9a-f]+$/.test(script.script_hex)));
});

test('demo scenes capture and recall the setup within the page', async () => {
  const context = demoContext();
  const json = async (url, init) => (await context.apiFetch(url, init)).json();
  const routing = async () => (await context.apiFetch('/api/rootfs/config/routing.txt')).text();
  const hex = (text) => Buffer.from(text).toString('hex');

  const initial = await json('/api/scenes');
  assert.ok(initial.scenes.length >= 3);
  for (const scene of initial.scenes) {
    assert.equal(scene.snapshot, undefined);
    assert.ok(Number.isInteger(scene.routes) && Number.isInteger(scene.effects) && Number.isInteger(scene.volumes));
  }

  const liveRouting = await routing();
  const liveEffects = (await json('/api/effects')).effects.map((fx) => fx.id);
  const clean = initial.scenes.find((scene) => scene.effects === 0);
  assert.deepEqual(await json(`/api/scenes/recall?id=${clean.id}`, { method: 'POST' }), { ok: true });
  const recalled = await json('/api/scenes');
  assert.equal(recalled.active, clean.id);
  assert.equal(recalled.sequence, initial.sequence + 1);
  assert.equal((await json('/api/effects')).effects.length, 0);
  assert.notEqual(await routing(), liveRouting);
  assert.equal((await json('/api/routing/reload', { method: 'POST' })).skippedEdges, 0);

  // Capture a new scene from the clean setup, change things, then recall it.
  await json(`/api/scenes/save?id=mine&name_hex=${hex('Mine')}&channel=-1&note=-1`, { method: 'POST' });
  const cleanRouting = await routing();
  await json('/api/effect/create', { method: 'POST', body: 'type=reverb' });
  await json(`/api/scenes/recall?id=${initial.active}`, { method: 'POST' });
  assert.equal(await routing(), liveRouting);
  assert.deepEqual((await json('/api/effects')).effects.map((fx) => fx.id), liveEffects);
  await json('/api/scenes/recall?id=mine', { method: 'POST' });
  assert.equal(await routing(), cleanRouting);
  assert.equal((await json('/api/effects')).effects.length, 0);
  assert.equal((await context.apiFetch('/api/scenes/recall?id=nope', { method: 'POST' })).status, 404);
});
