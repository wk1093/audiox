const assert = require('node:assert/strict');
const { test } = require('node:test');
const vm = require('node:vm');
const { apiContext } = require('./support/api-context.js');
const { appSource } = require('./support/app-source.js');

const source = appSource();

function makeEl(tag = 'div') {
  const classes = new Set();
  return {
    tagName: tag.toUpperCase(),
    children: [],
    dataset: {},
    checked: false,
    disabled: false,
    textContent: '',
    className: '',
    classList: {
      toggle(name, on) {
        if (on) classes.add(name);
        else classes.delete(name);
      },
      contains(name) { return classes.has(name); },
    },
    append(...items) { this.children.push(...items); },
    replaceChildren(...items) { this.children = [...items]; },
    setAttribute(name, value) { this[name] = value; },
    addEventListener(name, cb) { this[name] = cb; },
  };
}

test('feature toggles render parent/child hierarchy, hide disabled pages, and redirect active tab', async () => {
  const tabs = new Map();
  const pages = new Map();
  const elements = new Map();
  const featureEls = [];
  const calls = [];
  const redirects = [];

  for (const name of ['routing', 'midi', 'bluetooth', 'config']) {
    tabs.set(name, makeEl('button'));
    pages.set(name, makeEl('section'));
  }
  const tuningCard = makeEl('section');
  tuningCard.dataset.feature = 'midi.tuning';
  featureEls.push(tuningCard);

  let serverFeatures = [
    { id: 'midi', parent: null, label: 'MIDI', description: 'MIDI support', page: 'midi', enabled: true, effective: true },
    { id: 'midi.tuning', parent: 'midi', label: 'Microtonal Tuning', description: 'EDO/JI/Scala', page: null, enabled: true, effective: true },
    { id: 'bluetooth', parent: null, label: 'Bluetooth', description: 'BT audio', page: 'bluetooth', enabled: true, effective: true },
  ];

  const context = apiContext({
    state: { activeTab: 'midi' },
    setActiveTab(tab) { redirects.push(tab); this.state.activeTab = tab; },
    AudioxUI: { resolve() {} },
    setStatus() {},
    document: {
      createElement: (tag) => makeEl(tag),
      getElementById(id) {
        if (!elements.has(id)) elements.set(id, makeEl('div'));
        return elements.get(id);
      },
      querySelector(sel) {
        const tabMatch = sel.match(/\.tab-btn\[data-tab="([^"]+)"\]/);
        if (tabMatch) return tabs.get(tabMatch[1]) || null;
        const pageMatch = sel.match(/\.page\[data-page="([^"]+)"\]/);
        if (pageMatch) return pages.get(pageMatch[1]) || null;
        return null;
      },
      querySelectorAll(sel) {
        if (sel === '[data-feature]') return featureEls;
        return [];
      },
    },
    fetch: async (url, options = {}) => {
      calls.push({ url, method: options.method || 'GET', body: options.body || '' });
      if (url === '/api/features' && options.method === 'POST') {
        const params = new URLSearchParams(options.body);
        if (params.get('reset') === '1') {
          serverFeatures = serverFeatures.map((f) => ({ ...f, enabled: true, effective: true }));
        } else {
          const id = params.get('id');
          const on = params.get('enabled') === '1';
          serverFeatures = serverFeatures.map((f) => (f.id === id ? { ...f, enabled: on } : f));
          const byId = new Map(serverFeatures.map((f) => [f.id, f]));
          serverFeatures = serverFeatures.map((f) => ({
            ...f,
            effective: f.enabled && (!f.parent || byId.get(f.parent).enabled),
          }));
        }
        return { ok: true, text: async () => JSON.stringify({ ok: true, features: serverFeatures }) };
      }
      return { ok: true, text: async () => JSON.stringify({ features: serverFeatures }) };
    },
  });

  const start = source.indexOf('let featuresList = [];');
  const endMarker = "document.getElementById('btn-features-reload')?.addEventListener('click', loadFeatureToggles);";
  const end = source.indexOf(endMarker, start) + endMarker.length;
  vm.runInContext(source.slice(start, end), context);

  await context.loadFeatureToggles();
  const list = elements.get('features-list');
  assert.equal(list.children.length, 2); // midi + bluetooth groups
  // When midi is enabled, its child container is rendered under midi.
  assert.equal(list.children[0].children.length, 2);
  assert.equal(tuningCard.classList.contains('feature-hidden'), false);
  assert.equal(tabs.get('midi').classList.contains('feature-hidden'), false);

  // Disabling midi hides its sub-feature list, hides MIDI tab/page & tuning card, and redirects active tab.
  await context.saveFeatureToggle('midi', false);
  assert.equal(list.children[0].children.length, 1);
  assert.equal(tabs.get('midi').classList.contains('feature-hidden'), true);
  assert.equal(pages.get('midi').classList.contains('feature-hidden'), true);
  assert.equal(tuningCard.classList.contains('feature-hidden'), true);
  assert.equal(redirects.at(-1), 'bluetooth');

  // Enable All restores everything.
  await context.resetFeatureToggles();
  assert.equal(list.children[0].children.length, 2);
  assert.equal(tabs.get('midi').classList.contains('feature-hidden'), false);
  assert.equal(tuningCard.classList.contains('feature-hidden'), false);
});
