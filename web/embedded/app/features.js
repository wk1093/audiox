let featuresList = [];
let featuresById = new Map();
let featuresBusy = false;

function isFeatureEnabled(id) {
  const entry = featuresById.get(id);
  return entry ? Boolean(entry.effective) : true;
}

function setFeaturesData(list) {
  featuresList = Array.isArray(list) ? list : [];
  featuresById = new Map(featuresList.map((item) => [item.id, item]));
}

function syncFeatureGraphTemplates() {
  const types = typeof window !== 'undefined' ? window.LiteGraph?.registered_node_types : null;
  if (!types) return;
  const setFilter = (key, enabled) => {
    if (types[key]) types[key].filter = enabled ? 'audiox' : 'audiox-internal';
  };
  setFilter('utility/mixer', isFeatureEnabled('routing.helpers'));
  setFilter('effects/looper', isFeatureEnabled('effects.looper'));
  const synthsOn = isFeatureEnabled('effects.synths');
  for (const synth of ['harp', 'piano', 'primitive_synth', 'fm_synth', 'soundfont']) {
    setFilter(`effects/${synth}`, synthsOn);
  }
  const pluginsOn = isFeatureEnabled('effects.plugins');
  for (const key of Object.keys(types)) {
    if (key.startsWith('plugin/')) setFilter(key, pluginsOn);
  }
}

function applyFeatureVisibility() {
  let activeDisabled = false;
  for (const item of featuresList) {
    if (!item.page) continue;
    const enabled = Boolean(item.effective);
    const tab = document.querySelector(`.tab-btn[data-tab="${item.page}"]`);
    const page = document.querySelector(`.page[data-page="${item.page}"]`);
    if (tab) tab.classList.toggle('feature-hidden', !enabled);
    if (page) page.classList.toggle('feature-hidden', !enabled);
    if (!enabled && state.activeTab === item.page) activeDisabled = true;
  }

  document.querySelectorAll('[data-feature]').forEach((el) => {
    const id = el.dataset.feature;
    el.classList.toggle('feature-hidden', !isFeatureEnabled(id));
  });

  syncFeatureGraphTemplates();

  if (activeDisabled && typeof setActiveTab === 'function') {
    const fallback = featuresList.find((item) => item.page && item.effective)?.page || 'config';
    setActiveTab(fallback);
  }
}

function makeFeatureRow(item, isChild) {
  const row = document.createElement('label');
  row.className = isChild ? 'feature-row feature-row--child' : 'feature-row';
  const checkbox = document.createElement('input');
  checkbox.type = 'checkbox';
  checkbox.checked = Boolean(item.enabled);
  checkbox.disabled = featuresBusy;
  checkbox.dataset.featureToggle = item.id;
  checkbox.setAttribute('aria-label', item.label);
  checkbox.addEventListener('change', () => {
    void saveFeatureToggle(item.id, checkbox.checked);
  });

  const info = document.createElement('span');
  info.className = 'feature-info';
  const title = document.createElement('span');
  title.className = 'feature-title';
  title.textContent = item.label;
  const desc = document.createElement('span');
  desc.className = 'small feature-desc';
  desc.textContent = item.description;
  info.append(title, desc);
  row.append(checkbox, info);
  return row;
}

function renderFeatureToggles() {
  const container = document.getElementById('features-list');
  if (!container) return;
  container.replaceChildren();
  if (!featuresList.length) {
    container.textContent = 'No feature toggles available.';
    return;
  }

  const childrenByParent = new Map();
  const topLevel = [];
  const systemExtras = [];

  for (const item of featuresList) {
    if (item.parent) {
      if (!childrenByParent.has(item.parent)) childrenByParent.set(item.parent, []);
      childrenByParent.get(item.parent).push(item);
    } else if (item.id.startsWith('system.')) {
      systemExtras.push(item);
    } else {
      topLevel.push(item);
    }
  }

  for (const item of topLevel) {
    const group = document.createElement('div');
    group.className = 'feature-group';
    group.append(makeFeatureRow(item, false));
    const children = childrenByParent.get(item.id) || [];
    if (children.length && item.enabled) {
      const sub = document.createElement('div');
      sub.className = 'feature-children';
      for (const child of children) {
        sub.append(makeFeatureRow(child, true));
      }
      group.append(sub);
    }
    container.append(group);
  }

  if (systemExtras.length) {
    const group = document.createElement('div');
    group.className = 'feature-group';
    const heading = document.createElement('div');
    heading.className = 'feature-group-heading small';
    heading.textContent = 'System Extras (System page remains available for recovery)';
    group.append(heading);
    const sub = document.createElement('div');
    sub.className = 'feature-children';
    for (const item of systemExtras) {
      sub.append(makeFeatureRow(item, true));
    }
    group.append(sub);
    container.append(group);
  }
}

async function loadFeatureToggles() {
  try {
    const res = await apiFetch('/api/features', { method: 'GET' });
    const txt = await res.text();
    if (!res.ok) throw new Error(`${res.status} ${txt.trim()}`);
    const data = JSON.parse(txt);
    if (!Array.isArray(data?.features)) throw new Error('Invalid feature list.');
    setFeaturesData(data.features);
    renderFeatureToggles();
    applyFeatureVisibility();
    AudioxUI.resolve('features-load');
  } catch (err) {
    setStatus(`Features load failed: ${err?.message || err}`, 'warn', 'features-load');
  }
}

async function saveFeatureToggle(id, enabled) {
  if (featuresBusy) return;
  featuresBusy = true;
  renderFeatureToggles();
  try {
    const res = await apiFetch('/api/features', {
      method: 'POST',
      headers: { 'Content-Type': 'text/plain' },
      body: `id=${encodeURIComponent(id)}&enabled=${enabled ? 1 : 0}`,
    });
    const txt = (await res.text()).trim();
    if (!res.ok) throw new Error(`${res.status} ${txt}`);
    const data = JSON.parse(txt);
    if (!Array.isArray(data?.features)) throw new Error('Invalid feature response.');
    setFeaturesData(data.features);
    applyFeatureVisibility();
    setStatus(`Feature "${id}" ${enabled ? 'enabled' : 'disabled'}`, 'ok', 'features-save');
  } catch (err) {
    setStatus(`Feature update failed: ${err?.message || err}`, 'warn', 'features-save');
  } finally {
    featuresBusy = false;
    renderFeatureToggles();
  }
}

async function resetFeatureToggles() {
  if (featuresBusy) return;
  featuresBusy = true;
  renderFeatureToggles();
  try {
    const res = await apiFetch('/api/features', {
      method: 'POST',
      headers: { 'Content-Type': 'text/plain' },
      body: 'reset=1',
    });
    const txt = (await res.text()).trim();
    if (!res.ok) throw new Error(`${res.status} ${txt}`);
    const data = JSON.parse(txt);
    if (!Array.isArray(data?.features)) throw new Error('Invalid feature response.');
    setFeaturesData(data.features);
    applyFeatureVisibility();
    setStatus('All features enabled', 'ok', 'features-save');
  } catch (err) {
    setStatus(`Feature reset failed: ${err?.message || err}`, 'warn', 'features-save');
  } finally {
    featuresBusy = false;
    renderFeatureToggles();
  }
}

document.getElementById('btn-features-reset')?.addEventListener('click', resetFeatureToggles);
document.getElementById('btn-features-reload')?.addEventListener('click', loadFeatureToggles);
