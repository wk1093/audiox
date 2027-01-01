let easyModeEnabled = false;
let easyModeBusy = false;
let easyTracks = [];
let easyTrackNextId = 1;
let easyTracksDirty = false;
let easyTracksInitialized = false;
const easySessionCreatedEffects = new Set();

const EASY_EFFECT_TYPES = [
  ['eq', 'Parametric EQ'],
  ['compressor', 'Compressor'],
  ['gate', 'Noise Gate'],
  ['noise_reduction', 'Noise Reduction'],
  ['limiter', 'Limiter'],
  ['gain', 'Gain'],
  ['bass_enhancer', 'Bass Enhancer'],
  ['reverb', 'Reverb'],
  ['delay', 'Delay'],
  ['distortion', 'Distortion'],
  ['pitch', 'Pitch Shift'],
  ['crossfeed', 'Crossfeed'],
  ['maximizer', 'Maximizer'],
];

function isEasyEffectThing(thing) {
  return Boolean(thing && (String(thing.id || '').startsWith('fx_') || thing.kind === 'effect'));
}

function isEasyHelperThing(thing) {
  return Boolean(thing && /^routing_helper(_[0-9]+)?$/.test(String(thing.id || '')));
}

function isEasyBluetoothThing(thing) {
  const id = String(thing?.id || '');
  if (typeof isBluetoothRouteId === 'function') return isBluetoothRouteId(id);
  return /^(bt_[0-9A-Fa-f]{12}_(in|out)|bluetooth_(in|out))$/.test(id) || id.startsWith('bt_');
}

function isEasyGadgetThing(thing) {
  const id = String(thing?.id || '').toLowerCase();
  const name = String(thing?.name || '').toLowerCase();
  return Boolean(thing?.is_gadget || id.includes('gadget') || name.includes('usb host') || name.includes('computer'));
}

function easyInputDevices(things = state.things || []) {
  return things.filter((t) => t && Number(t.outputs) > 0 && !isEasyEffectThing(t) && !isEasyHelperThing(t));
}

function easyOutputDevices(things = state.things || []) {
  return things.filter((t) => t && Number(t.inputs) > 0 && !isEasyEffectThing(t) && !isEasyHelperThing(t));
}

function buildDefaultEasyTracks(things = state.things || []) {
  const inputs = easyInputDevices(things);
  const outputs = easyOutputDevices(things);

  const computerOut = inputs.find((t) => isEasyGadgetThing(t));
  const computerIn = outputs.find((t) => isEasyGadgetThing(t));
  const mic = inputs.find((t) => !isEasyGadgetThing(t) && !isEasyBluetoothThing(t) && String(t.id) !== 'soundboard')
    || inputs.find((t) => !isEasyGadgetThing(t) && String(t.id) !== 'soundboard');
  const headphones = outputs.find((t) => !isEasyGadgetThing(t) && !isEasyBluetoothThing(t))
    || outputs.find((t) => !isEasyGadgetThing(t));

  return [
    {
      id: easyTrackNextId++,
      name: 'Input (Mic → Computer)',
      inputs: mic ? [mic.id] : [],
      effects: [],
      outputs: computerIn ? [computerIn.id] : [],
    },
    {
      id: easyTrackNextId++,
      name: 'Output (Computer → Headphones)',
      inputs: computerOut ? [computerOut.id] : [],
      effects: [],
      outputs: headphones ? [headphones.id] : [],
    },
  ];
}

function connectPairEdges(srcId, dstId, byId) {
  const src = byId.get(srcId);
  const dst = byId.get(dstId);
  if (!src || !dst) return [];
  const outCount = Math.max(0, Number(src.outputs) || 0);
  const inCount = Math.max(0, Number(dst.inputs) || 0);
  if (!outCount || !inCount) return [];
  if (outCount === 1 && inCount >= 2) {
    return [
      { src: srcId, dst: dstId, srcChannel: 0, dstChannel: 0 },
      { src: srcId, dst: dstId, srcChannel: 0, dstChannel: 1 },
    ];
  }
  const pairs = Math.min(outCount, inCount);
  const out = [];
  for (let ch = 0; ch < pairs; ch += 1) {
    out.push({ src: srcId, dst: dstId, srcChannel: ch, dstChannel: ch });
  }
  return out;
}

function compileEasyTracksToEdges(tracks, things = state.things || []) {
  const byId = new Map(things.map((t) => [t.id, t]));
  const seen = new Set();
  const edges = [];
  const pushEdge = (edge) => {
    const key = `${edge.src},${edge.dst},${edge.srcChannel},${edge.dstChannel}`;
    if (seen.has(key)) return;
    seen.add(key);
    edges.push(edge);
  };

  for (const track of tracks || []) {
    const ins = [...new Set((track.inputs || []).filter((id) => byId.has(id)))];
    const outs = [...new Set((track.outputs || []).filter((id) => byId.has(id)))];
    const fxs = (track.effects || []).filter((id) => byId.has(id));
    if (!ins.length || !outs.length) continue;

    if (!fxs.length) {
      for (const src of ins) {
        for (const dst of outs) {
          connectPairEdges(src, dst, byId).forEach(pushEdge);
        }
      }
      continue;
    }

    for (const src of ins) {
      connectPairEdges(src, fxs[0], byId).forEach(pushEdge);
    }
    for (let i = 0; i + 1 < fxs.length; i += 1) {
      connectPairEdges(fxs[i], fxs[i + 1], byId).forEach(pushEdge);
    }
    const lastFx = fxs[fxs.length - 1];
    for (const dst of outs) {
      connectPairEdges(lastFx, dst, byId).forEach(pushEdge);
    }
  }
  return edges;
}

function inferEasyTracksFromEdges(edges = state.edges || [], things = state.things || []) {
  const byId = new Map(things.map((t) => [t.id, t]));
  const pairs = new Map();
  for (const e of edges) {
    if (!byId.has(e.src) || !byId.has(e.dst)) continue;
    const key = `${e.src}->${e.dst}`;
    if (!pairs.has(key)) pairs.set(key, { src: e.src, dst: e.dst });
  }
  if (!pairs.size) return buildDefaultEasyTracks(things);

  const adj = new Map();
  const rev = new Map();
  const addMap = (m, k, v) => {
    if (!m.has(k)) m.set(k, new Set());
    m.get(k).add(v);
  };
  for (const { src, dst } of pairs.values()) {
    addMap(adj, src, dst);
    addMap(rev, dst, src);
  }

  // Group linear effect chains starting from each non-effect source.
  const tracks = [];
  const usedOutputs = new Set();
  const trackBySignature = new Map();
  const nodeIds = [...new Set([...pairs.values()].flatMap((p) => [p.src, p.dst]))];
  const sources = nodeIds.filter((id) => !isEasyEffectThing(byId.get(id)) && !isEasyHelperThing(byId.get(id)) && adj.has(id));

  for (const src of sources) {
    const visited = new Set([src]);
    const walk = (curr, chain) => {
      const nexts = [...(adj.get(curr) || [])];
      if (!nexts.length) return;
      for (const next of nexts) {
        if (visited.has(next)) continue;
        const thing = byId.get(next);
        if (isEasyEffectThing(thing) || isEasyHelperThing(thing)) {
          visited.add(next);
          walk(next, [...chain, next]);
          visited.delete(next);
        } else {
          // Found output endpoint: merge sources that share the exact same chain + outputs.
          const sig = `${chain.join('>')}||${next}`;
          if (trackBySignature.has(sig)) {
            const existing = trackBySignature.get(sig);
            if (!existing.inputs.includes(src)) existing.inputs.push(src);
          } else {
            const srcThing = byId.get(src);
            const dstThing = byId.get(next);
            let name = `${srcThing?.name || src} → ${dstThing?.name || next}`;
            if (isEasyGadgetThing(dstThing) && !isEasyBluetoothThing(srcThing) && String(src) !== 'soundboard') {
              name = 'Input (Mic → Computer)';
            } else if (isEasyGadgetThing(srcThing) && !isEasyBluetoothThing(dstThing)) {
              name = 'Output (Computer → Headphones)';
            }
            const track = {
              id: easyTrackNextId++,
              name,
              inputs: [src],
              effects: chain.filter((id) => isEasyEffectThing(byId.get(id))),
              outputs: [next],
            };
            tracks.push(track);
            trackBySignature.set(sig, track);
          }
          usedOutputs.add(next);
        }
      }
    };
    walk(src, []);
  }

  // Merge tracks with identical inputs + effects into grouped outputs.
  const merged = [];
  const byInFx = new Map();
  for (const t of tracks) {
    const key = `${[...t.inputs].sort().join(',')}||${t.effects.join('>')}`;
    if (byInFx.has(key)) {
      const target = byInFx.get(key);
      for (const o of t.outputs) {
        if (!target.outputs.includes(o)) target.outputs.push(o);
      }
    } else {
      byInFx.set(key, t);
      merged.push(t);
    }
  }
  return merged.length ? merged : buildDefaultEasyTracks(things);
}

function setEasyTracksDirty(dirty) {
  easyTracksDirty = Boolean(dirty);
  const status = document.getElementById('easy-routing-dirty');
  if (status) status.textContent = easyTracksDirty ? 'Unsaved changes' : 'Tracks saved';
  if (easyModeEnabled && typeof AudioxUI?.setUnsaved === 'function') {
    AudioxUI.setUnsaved('routing', easyTracksDirty);
  }
}

function applyEasyModeVisibility(forceGraphRefresh = false) {
  const panel = document.getElementById('easy-mode-panel');
  const shell = document.querySelector('.graph-shell');
  const configToggle = document.getElementById('btn-config-easy-mode');
  const configSummary = document.getElementById('easy-mode-config-status');
  if (panel) panel.hidden = !easyModeEnabled;
  if (shell) shell.hidden = easyModeEnabled;
  if (configToggle) {
    configToggle.textContent = easyModeEnabled ? 'Switch to Full Mode' : 'Switch to Easy Mode';
  }
  if (configSummary) {
    configSummary.textContent = easyModeEnabled
      ? 'Easy Mode is active: simplified track routing and a beginner-friendly feature set.'
      : 'Full Mode is active: full routing graph and all enabled features.';
  }
  if (easyModeEnabled) {
    renderEasyTracks();
  } else if (forceGraphRefresh) {
    if (typeof buildNodesFromThings === 'function' && Array.isArray(state.things)) {
      buildNodesFromThings(state.things);
    }
    if (typeof arrangeRoutingGraph === 'function') arrangeRoutingGraph();
    if (typeof resizeRoutingCanvas === 'function') resizeRoutingCanvas();
    state.graphCanvas?.setDirty?.(true, true);
  }
}

function easyDeviceOptions(list, selectedId, placeholder) {
  const opts = [];
  const empty = document.createElement('option');
  empty.value = '';
  empty.textContent = placeholder;
  opts.push(empty);
  for (const item of list) {
    const opt = document.createElement('option');
    opt.value = item.id;
    opt.textContent = item.name || item.id;
    if (item.id === selectedId) opt.selected = true;
    opts.push(opt);
  }
  if (selectedId && !list.some((item) => item.id === selectedId)) {
    const missing = document.createElement('option');
    missing.value = selectedId;
    missing.textContent = `${selectedId} (disconnected)`;
    missing.selected = true;
    opts.push(missing);
  }
  return opts;
}

function renderEasyDeviceGroup(track, kind, deviceList, placeholder) {
  const section = document.createElement('div');
  section.className = 'easy-track-section';
  const heading = document.createElement('div');
  heading.className = 'easy-section-label';
  heading.textContent = kind === 'inputs' ? 'From (Inputs)' : 'To (Outputs)';
  section.append(heading);

  const list = track[kind];
  if (!list.length) list.push('');

  list.forEach((selectedId, idx) => {
    const row = document.createElement('div');
    row.className = 'easy-device-row';
    const select = document.createElement('select');
    select.setAttribute('aria-label', `${track.name} ${kind === 'inputs' ? 'input' : 'output'} ${idx + 1}`);
    select.append(...easyDeviceOptions(deviceList, selectedId, placeholder));
    select.addEventListener('change', () => {
      track[kind][idx] = select.value;
      setEasyTracksDirty(true);
    });
    row.append(select);
    if (list.length > 1) {
      const removeBtn = document.createElement('button');
      removeBtn.type = 'button';
      removeBtn.className = 'flat';
      removeBtn.textContent = 'Remove';
      removeBtn.addEventListener('click', () => {
        track[kind].splice(idx, 1);
        setEasyTracksDirty(true);
        renderEasyTracks();
      });
      row.append(removeBtn);
    }
    section.append(row);
  });

  const actions = document.createElement('div');
  actions.className = 'easy-inline-actions';
  const addBtn = document.createElement('button');
  addBtn.type = 'button';
  addBtn.className = 'flat';
  addBtn.textContent = kind === 'inputs' ? '+ Group Input' : '+ Group Output';
  addBtn.addEventListener('click', () => {
    track[kind].push('');
    setEasyTracksDirty(true);
    renderEasyTracks();
  });
  actions.append(addBtn);

  if (kind === 'inputs') {
    const btInputs = deviceList.filter((t) => isEasyBluetoothThing(t));
    if (btInputs.length) {
      const groupBt = document.createElement('button');
      groupBt.type = 'button';
      groupBt.className = 'flat';
      groupBt.textContent = '+ All Bluetooth Inputs';
      groupBt.addEventListener('click', () => {
        const cleaned = track.inputs.filter(Boolean);
        for (const bt of btInputs) {
          if (!cleaned.includes(bt.id)) cleaned.push(bt.id);
        }
        track.inputs = cleaned;
        setEasyTracksDirty(true);
        renderEasyTracks();
      });
      actions.append(groupBt);
    }
  }
  section.append(actions);
  return section;
}

function renderEasyEffectsChain(track) {
  const section = document.createElement('div');
  section.className = 'easy-track-section';
  const heading = document.createElement('div');
  heading.className = 'easy-section-label';
  heading.textContent = 'Effects (in order)';
  section.append(heading);

  const byId = new Map((state.things || []).map((t) => [t.id, t]));
  const chainList = document.createElement('div');
  chainList.className = 'easy-effects-chain';
  if (!track.effects.length) {
    const empty = document.createElement('div');
    empty.className = 'small';
    empty.textContent = 'No effects — audio flows straight through.';
    chainList.append(empty);
  } else {
    track.effects.forEach((fxId, idx) => {
      const row = document.createElement('div');
      row.className = 'easy-effect-row';
      const label = document.createElement('span');
      label.className = 'easy-effect-name';
      label.textContent = `${idx + 1}. ${byId.get(fxId)?.name || fxId}`;

      const btns = document.createElement('div');
      btns.className = 'easy-effect-actions';

      const up = document.createElement('button');
      up.type = 'button';
      up.className = 'flat';
      up.textContent = '↑';
      up.disabled = idx === 0;
      up.setAttribute('aria-label', `Move ${label.textContent} up`);
      up.addEventListener('click', () => {
        [track.effects[idx - 1], track.effects[idx]] = [track.effects[idx], track.effects[idx - 1]];
        setEasyTracksDirty(true);
        renderEasyTracks();
      });

      const down = document.createElement('button');
      down.type = 'button';
      down.className = 'flat';
      down.textContent = '↓';
      down.disabled = idx === track.effects.length - 1;
      down.setAttribute('aria-label', `Move ${label.textContent} down`);
      down.addEventListener('click', () => {
        [track.effects[idx], track.effects[idx + 1]] = [track.effects[idx + 1], track.effects[idx]];
        setEasyTracksDirty(true);
        renderEasyTracks();
      });

      const controls = document.createElement('button');
      controls.type = 'button';
      controls.className = 'flat';
      controls.textContent = 'Controls';
      controls.addEventListener('click', () => {
        if (typeof effectsManager?.openEffect === 'function') {
          if (effectsManager.effectsById?.has?.(fxId)) {
            effectsManager.openEffect(fxId);
          } else {
            effectsManager.loadEffects?.()
              ?.then(() => effectsManager.openEffect(fxId))
              ?.catch((err) => setStatus(`Could not open effect controls: ${err?.message || err}`, 'warn'));
          }
        } else {
          setActiveTab('effects');
        }
      });

      const remove = document.createElement('button');
      remove.type = 'button';
      remove.className = 'flat';
      remove.textContent = 'Remove';
      remove.addEventListener('click', async () => {
        track.effects.splice(idx, 1);
        const stillUsed = easyTracks.some((t) => (t.effects || []).includes(fxId))
          || (state.edges || []).some((e) => e.src === fxId || e.dst === fxId);
        if (easySessionCreatedEffects.has(fxId) && !stillUsed) {
          try {
            const res = await apiFetch('/api/effect/delete', {
              method: 'POST',
              headers: { 'Content-Type': 'text/plain' },
              body: `id=${encodeURIComponent(fxId)}`,
            });
            if (res.ok) {
              easySessionCreatedEffects.delete(fxId);
              if (typeof loadRoutingThings === 'function') await loadRoutingThings();
              if (typeof effectsManager?.loadEffects === 'function') await effectsManager.loadEffects();
            }
          } catch (err) {
            setStatus(`Removed from track, but cleanup failed: ${err?.message || err}`, 'warn');
          }
        }
        setEasyTracksDirty(true);
        renderEasyTracks();
      });

      btns.append(up, down, controls, remove);
      row.append(label, btns);
      chainList.append(row);
    });
  }
  section.append(chainList);

  const addRow = document.createElement('div');
  addRow.className = 'easy-device-row';
  const select = document.createElement('select');
  select.setAttribute('aria-label', `Add effect to ${track.name}`);
  const placeholder = document.createElement('option');
  placeholder.value = '';
  placeholder.textContent = 'Choose effect to add…';
  select.append(placeholder);
  for (const [type, name] of EASY_EFFECT_TYPES) {
    const opt = document.createElement('option');
    opt.value = type;
    opt.textContent = name;
    select.append(opt);
  }
  const addBtn = document.createElement('button');
  addBtn.type = 'button';
  addBtn.textContent = '+ Add Effect';
  addBtn.addEventListener('click', async () => {
    const type = select.value;
    if (!type) return;
    addBtn.disabled = true;
    try {
      const res = await apiFetch('/api/effect/create', {
        method: 'POST',
        headers: { 'Content-Type': 'text/plain' },
        body: `type=${encodeURIComponent(type)}`,
      });
      const txt = (await res.text()).trim();
      if (!res.ok) throw new Error(`${res.status} ${txt}`);
      const data = JSON.parse(txt);
      const id = data?.id || data?.effect?.id;
      if (!id) throw new Error('Device did not return new effect ID.');
      easySessionCreatedEffects.add(id);
      if (typeof loadRoutingThings === 'function') await loadRoutingThings();
      if (typeof effectsManager?.loadEffects === 'function') {
        try {
          await effectsManager.loadEffects();
        } catch (err) {
          setStatus(`Effect created, but controls refresh failed: ${err?.message || err}`, 'warn');
        }
      }
      track.effects.push(id);
      setEasyTracksDirty(true);
      renderEasyTracks();
      setStatus(`Added ${select.options[select.selectedIndex].textContent} to ${track.name} — save tracks to keep it connected`, 'ok');
    } catch (err) {
      setStatus(`Could not add effect: ${err?.message || err}`, 'warn');
    } finally {
      addBtn.disabled = false;
    }
  });
  addRow.append(select, addBtn);
  section.append(addRow);
  return section;
}

function renderEasyTracks() {
  const container = document.getElementById('easy-tracks-list');
  if (!container) return;
  if (!easyTracksInitialized) {
    easyTracks = inferEasyTracksFromEdges(state.edges || [], state.things || []);
    easyTracksInitialized = true;
  }
  container.replaceChildren();
  const inputs = easyInputDevices(state.things || []);
  const outputs = easyOutputDevices(state.things || []);

  easyTracks.forEach((track, idx) => {
    const card = document.createElement('section');
    card.className = 'card stack easy-track-card';

    const header = document.createElement('div');
    header.className = 'easy-track-header';
    const titleInput = document.createElement('input');
    titleInput.type = 'text';
    titleInput.className = 'easy-track-title';
    titleInput.value = track.name;
    titleInput.title = 'Display name for this session (routing.txt stores connections)';
    titleInput.setAttribute('aria-label', `Track ${idx + 1} name`);
    titleInput.addEventListener('input', () => {
      track.name = titleInput.value;
    });
    const delBtn = document.createElement('button');
    delBtn.type = 'button';
    delBtn.className = 'flat';
    delBtn.textContent = 'Delete Track';
    delBtn.addEventListener('click', () => {
      easyTracks.splice(idx, 1);
      setEasyTracksDirty(true);
      renderEasyTracks();
    });
    header.append(titleInput, delBtn);

    const flow = document.createElement('div');
    flow.className = 'easy-track-flow';
    flow.append(
      renderEasyDeviceGroup(track, 'inputs', inputs, 'Select input device…'),
      renderEasyEffectsChain(track),
      renderEasyDeviceGroup(track, 'outputs', outputs, 'Select output device…'),
    );

    card.append(header, flow);
    container.append(card);
  });
}

async function saveEasyTracks() {
  const prevEdges = Array.isArray(state.edges) ? state.edges.map((e) => ({ ...e })) : [];
  const edges = compileEasyTracksToEdges(easyTracks, state.things || []);
  state.edges = edges;
  try {
    const ok = await saveRouting();
    if (!ok) {
      state.edges = prevEdges;
      return false;
    }
    easySessionCreatedEffects.clear();
    setEasyTracksDirty(false);
    if (typeof loadRoutingFile === 'function') await loadRoutingFile();
    return true;
  } catch (err) {
    state.edges = prevEdges;
    setStatus(`Could not save tracks: ${err?.message || err}`, 'warn');
    return false;
  }
}

async function loadEasyMode() {
  try {
    const res = await apiFetch('/api/easy_mode', { method: 'GET' });
    const txt = await res.text();
    if (!res.ok) throw new Error(`${res.status} ${txt.trim()}`);
    const data = JSON.parse(txt);
    const wasEnabled = easyModeEnabled;
    easyModeEnabled = Boolean(data.easy_mode);
    if (Array.isArray(data.features) && typeof setFeaturesData === 'function') {
      setFeaturesData(data.features);
      renderFeatureToggles();
      applyFeatureVisibility();
    }
    easyTracksInitialized = false;
    applyEasyModeVisibility(wasEnabled && !easyModeEnabled);
  } catch (err) {
    setStatus(`Easy Mode load failed: ${err?.message || err}`, 'warn', 'easy-mode');
  }
}

async function setEasyMode(enabled, applyPreset = true) {
  if (easyModeBusy) return;
  easyModeBusy = true;
  try {
    const res = await apiFetch('/api/easy_mode', {
      method: 'POST',
      headers: { 'Content-Type': 'text/plain' },
      body: `enabled=${enabled ? 1 : 0}&apply_preset=${applyPreset ? 1 : 0}`,
    });
    const txt = (await res.text()).trim();
    if (!res.ok) throw new Error(`${res.status} ${txt}`);
    const data = JSON.parse(txt);
    const wasEnabled = easyModeEnabled;
    easyModeEnabled = Boolean(data.easy_mode);
    if (Array.isArray(data.features) && typeof setFeaturesData === 'function') {
      setFeaturesData(data.features);
      renderFeatureToggles();
      applyFeatureVisibility();
    }
    easyTracksInitialized = false;
    applyEasyModeVisibility(wasEnabled && !easyModeEnabled);
    setStatus(easyModeEnabled ? 'Switched to Easy Mode' : 'Switched to Full Mode', 'ok', 'easy-mode');
  } catch (err) {
    setStatus(`Mode switch failed: ${err?.message || err}`, 'warn', 'easy-mode');
  } finally {
    easyModeBusy = false;
  }
}

document.getElementById('btn-config-easy-mode')?.addEventListener('click', () => {
  void setEasyMode(!easyModeEnabled, true);
});
document.getElementById('btn-easy-track-add')?.addEventListener('click', () => {
  easyTracks.push({
    id: easyTrackNextId++,
    name: `Track ${easyTracks.length + 1}`,
    inputs: [''],
    effects: [],
    outputs: [''],
  });
  setEasyTracksDirty(true);
  renderEasyTracks();
});
document.getElementById('btn-easy-tracks-reset')?.addEventListener('click', () => {
  easyTracks = buildDefaultEasyTracks(state.things || []);
  easyTracksInitialized = true;
  setEasyTracksDirty(true);
  renderEasyTracks();
});
document.getElementById('btn-easy-tracks-save')?.addEventListener('click', () => {
  void saveEasyTracks();
});
