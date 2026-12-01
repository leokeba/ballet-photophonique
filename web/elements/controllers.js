// <x-cc>: the controller mappings (docs/DESIGN.md sections 5.5 and 7). It
// draws /midi/cc, {values[120], last, mappings[], error}, as a card for
// mapping a MIDI controller's knobs and faders, and the recorder's lanes,
// onto what they drive:
//
// - each mapping on two lines: its controller (Learn takes the next one
//   moved), where it writes (this controller or an ensemble slot's, by
//   name, from /midi/keys/nodes) and the path, offered from what that
//   controller has (the master's mirror of it under /peers/<name>, or this
//   tree); then its mode (a range, centred, a gate) with that mode's
//   settings, its rest value, and what it does now: the controller's value,
//   what that writes, and the node's value as the mirror has it. Curve and
//   renewal under More;
// - the last controller moved, and the values of those moved so far;
// - the latest refused write (error).
//
// Each change writes the whole list (/midi/cc/mappings), as the tree takes
// it; what the controller announces is redrawn unless a field is being
// edited.

const MODES = [
  ['range', 'Range'],
  ['centred', 'Centred'],
  ['gate', 'Gate'],
];
// Paths offered for a slot whose controller's mirror isn't here yet: the
// motors' (ballet-motophonique, DESIGN 5.5) and an output's.
const FALLBACK = ['/motors/1/speed', '/motors/1/target', '/motors/1/pingPong/on', '/motors/1/pingPong/span', '/outputs/1/duty', '/outputs/1/frequency', '/outputs/1/on'];
const MAX_PATHS = 200;

const num = (x) => String(+x.toFixed(Math.abs(x) >= 100 ? 0 : Math.abs(x) >= 10 ? 1 : 2));
const esc = (s) => String(s).replace(/[&<>"]/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' })[c]);
const modeOf = (m) => (m.threshold ? 'gate' : m.centred ? 'centred' : 'range');
// What a mapping writes for a controller's value: Controllers::mapped().
const mappedOf = (m, v) => {
  if (m.threshold) return v >= m.threshold;
  const curve = m.curve > 0 ? m.curve : 1;
  let x;
  if (m.centred) {
    const d = v - 64;
    const band = m.deadband || 0;
    const reach = (d > 0 ? 63 : 64) - band;
    let s = Math.abs(d) > band && reach > 0 ? (Math.abs(d) - band) / reach : 0;
    s **= curve;
    x = (1 + (d < 0 ? -s : s)) / 2;
  } else {
    x = (v / 127) ** curve;
  }
  return m.min + x * (m.max - m.min);
};
const show = (w) => (typeof w === 'boolean' ? (w ? 'on' : 'off') : typeof w === 'number' ? num(w) : w === undefined ? '–' : esc(JSON.stringify(w)));
// The scalar leaves under a value: the paths a mapping can write.
const leaves = (v, at, out) => {
  if (out.length >= MAX_PATHS || v === null || v === undefined) return out;
  if (typeof v === 'number' || typeof v === 'boolean') out.push(at);
  else if (typeof v === 'object' && !Array.isArray(v)) {
    for (const [k, x] of Object.entries(v)) if (!(at === '' && k === 'sys')) leaves(x, `${at}/${k}`, out);
  }
  return out;
};

class Controllers extends HTMLElement {
  #value = { values: [], last: -1, mappings: [], error: '' };
  #rows = []; // the mappings as edited here
  #disabled = false;
  #learning = -1; // the row Learn fills, -1 none
  #learnFrom = null; // what the controllers were when Learn began
  #nodes = []; // /midi/keys/nodes
  #poll = 0;

  constructor() {
    super();
    this.attachShadow({ mode: 'open' }).innerHTML = `
      <style>
        :host { display: block; }
        select, input, button { font: inherit; color: var(--text, inherit); background: var(--surface, #fff);
          border: 1px solid var(--border, #d9dde3); border-radius: 6px; padding: 2px 6px; }
        button { cursor: pointer; }
        button[aria-pressed="true"] { background: var(--accent, #2f5bd3); border-color: var(--accent, #2f5bd3); color: #fff; }
        button:disabled, input:disabled, select:disabled { opacity: .5; cursor: default; }
        input[type=number] { width: 4em; }
        .cc { width: 3.2em; }
        .rest { width: 4em; }
        .path { flex: 1; min-width: 9em; }
        .muted, label { color: var(--muted, #5d6675); }
        label { display: inline-flex; gap: 4px; align-items: center; }
        .last { margin-bottom: 8px; }
        .error { color: var(--danger, #c62f2f); margin-bottom: 8px; }
        .row { border: 1px solid var(--border, #d9dde3); border-radius: 8px; padding: 6px 8px; margin-bottom: 6px; }
        .line { display: flex; flex-wrap: wrap; gap: 6px; align-items: center; }
        .line + .line { margin-top: 5px; }
        .now { margin-left: auto; font-variant-numeric: tabular-nums; color: var(--muted, #5d6675); }
        .now b { color: var(--text, inherit); font-weight: 600; }
        .del { margin-left: auto; }
        details { margin-top: 5px; }
        summary { cursor: pointer; color: var(--muted, #5d6675); font-size: .9em; }
        .learn[aria-pressed="true"] { animation: blink 1s steps(2) infinite; }
        @keyframes blink { 50% { opacity: .5; } }
        .empty { color: var(--muted, #5d6675); padding: 4px 0 8px; }
        .moved { font-size: .9em; color: var(--muted, #5d6675); font-variant-numeric: tabular-nums; }
      </style>
      <div class="error" hidden></div>
      <div class="last"></div>
      <div class="rows"></div>
      <button class="add">+ Add mapping</button>
      <details class="all"><summary>Controllers moved</summary><div class="moved"></div></details>`;
    const $ = (s) => this.shadowRoot.querySelector(s);
    this.$ = $;
    $('.add').addEventListener('click', () => this.#add());
    const rows = $('.rows');
    rows.addEventListener('change', (e) => this.#changed(e.target));
    rows.addEventListener('click', (e) => {
      const b = e.target.closest('button');
      if (!b) return;
      const i = Number(b.closest('.row')?.dataset.i);
      if (b.classList.contains('del')) this.#remove(i);
      if (b.classList.contains('learn')) this.#learn(i);
    });
    // A field left: what the controller announced meanwhile is drawn.
    rows.addEventListener('focusout', () => setTimeout(() => this.#editing() || this.#render(), 0));
  }

  connectedCallback() {
    this.#readNodes();
    this.#poll = setInterval(() => this.#readNodes(), 2000);
  }
  disconnectedCallback() {
    clearInterval(this.#poll);
  }

  set value(v) {
    if (!v || typeof v !== 'object') return;
    const was = this.#value;
    this.#value = { values: [], last: -1, mappings: [], error: '', ...v };
    if (this.#learning >= 0) this.#heard(was);
    if (!this.#editing()) this.#rows = (this.#value.mappings ?? []).map((m) => ({ ...m }));
    this.#render();
  }
  get value() {
    return this.#value;
  }
  set schema(_) {}
  set disabled(d) {
    this.#disabled = !!d;
    this.#render();
  }
  set label(_) {}
  set error(_) {}

  #editing() {
    const a = this.shadowRoot.activeElement;
    return !!a && a.matches('input, select') && !!a.closest('.rows');
  }

  #readNodes() {
    try {
      const s = this.tesser?.get('/midi/keys/nodes');
      if (Array.isArray(s) && JSON.stringify(s) !== JSON.stringify(this.#nodes)) {
        this.#nodes = s;
        if (!this.#editing()) this.#render();
      } else if (!this.#editing()) {
        this.#renderNow(); // the nodes' values, as the mirror has them
      }
    } catch {}
  }

  // A value of the controller a slot names (0: this one), from the master's
  // mirror of it; undefined while unknown.
  #read(slot, path) {
    try {
      if (!slot) return this.tesser?.get(path);
      const name = this.#nodes[slot - 1];
      return name ? this.tesser?.get(`/peers/${name}${path}`) : undefined;
    } catch {
      return undefined;
    }
  }

  // Writes.

  #save() {
    this.tesser?.set('mappings', this.#rows.map((m) => ({ ...m })));
  }

  #add() {
    const last = this.#value.last;
    const used = new Set(this.#rows.map((m) => m.cc));
    const cc = last >= 0 && !used.has(last) ? last : [...Array(120).keys()].find((c) => c && !used.has(c)) ?? 1;
    this.#rows.push({ cc, slot: 0, path: '', min: 0, max: 1, curve: 1, centred: false, deadband: 0, threshold: 0, renew: 0, rest: '' });
    this.#render();
    this.shadowRoot.querySelector(`.row[data-i="${this.#rows.length - 1}"] .path`)?.focus();
  }

  #remove(i) {
    if (!(i >= 0)) return;
    this.#rows.splice(i, 1);
    if (this.#learning === i) this.#learning = -1;
    this.#save();
    this.#render();
  }

  #changed(el) {
    const row = el.closest('.row');
    if (!row) return;
    const i = Number(row.dataset.i);
    const m = this.#rows[i];
    if (!m) return;
    const f = el.dataset.f;
    const n = Number(el.value);
    if (f === 'mode') {
      m.centred = el.value === 'centred';
      m.threshold = el.value === 'gate' ? m.threshold || 64 : 0;
    } else if (f === 'path' || f === 'rest') {
      m[f] = el.value.trim();
    } else if (el.value !== '' && Number.isFinite(n)) {
      m[f] = n;
    } else {
      return this.#render();
    }
    this.#save();
    if (f === 'mode' || f === 'slot') this.#render();
  }

  // Learn: the next controller moved becomes the row's.
  #learn(i) {
    if (this.#learning === i) {
      this.#learning = -1;
    } else {
      this.#learning = i;
      this.#learnFrom = { last: this.#value.last, values: [...(this.#value.values ?? [])] };
    }
    this.#render();
  }

  #heard() {
    const from = this.#learnFrom;
    const v = this.#value;
    let cc = -1;
    if (v.last >= 0 && v.last !== from.last) cc = v.last;
    else if (v.last >= 0 && (v.values ?? [])[v.last] !== from.values[v.last]) cc = v.last;
    if (cc < 0) return;
    const m = this.#rows[this.#learning];
    this.#learning = -1;
    if (!m || m.cc === cc) return;
    m.cc = cc;
    this.#save();
  }

  // Drawing.

  #render() {
    const $ = this.$;
    const v = this.#value;
    const off = this.#disabled;
    const err = $('.error');
    err.hidden = !v.error;
    err.textContent = v.error ? `Last refused write: ${v.error}` : '';
    $('.last').innerHTML =
      v.last >= 0
        ? `<span class="muted">Last moved:</span> CC ${v.last} = ${v.values?.[v.last] ?? '–'}`
        : '<span class="muted">Move a knob or fader to see its number.</span>';
    const slots = [[0, 'This controller']];
    this.#nodes.forEach((name, i) => {
      if (name) slots.push([i + 1, `${i + 1} · ${name}`]);
    });
    const rows = this.#rows.map((m, i) => this.#row(m, i, slots));
    $('.rows').innerHTML = rows.length ? rows.join('') : '<div class="empty">No mappings: Add one, then Learn its controller.</div>';
    for (const s of this.shadowRoot.querySelectorAll('.rows select')) s.value = s.dataset.v;
    for (const e of this.shadowRoot.querySelectorAll('.rows input, .rows select, .rows button, .add')) e.disabled = off;
    const moved = (v.values ?? []).map((x, c) => [c, x]).filter(([, x]) => x >= 0);
    $('.moved').textContent = moved.length ? moved.map(([c, x]) => `${c} = ${x}`).join(' · ') : 'none yet';
  }

  #row(m, i, slots) {
    const mode = modeOf(m);
    const slotOpts = [...slots];
    if (!slotOpts.some(([n]) => n === m.slot)) slotOpts.push([m.slot, `${m.slot} · (empty)`]);
    const list = `paths-${i}`;
    const field = (f, label, attrs = '') =>
      `<label>${label} <input type="number" data-f="${f}" value="${esc(m[f] ?? '')}" ${attrs}></label>`;
    const settings =
      mode === 'gate'
        ? field('threshold', 'On from', 'min="1" max="127" step="1"')
        : `<input type="number" data-f="min" step="any" value="${esc(m.min)}" title="Written at 0"><span class="muted">to</span><input type="number" data-f="max" step="any" value="${esc(m.max)}" title="Written at 127">` +
          (mode === 'centred' ? field('deadband', '±', 'min="0" max="32" step="1" title="Dead band: values this close to 64 write the middle"') : '');
    return `<div class="row" data-i="${i}">
      <div class="line">
        <label>CC <input class="cc" type="number" data-f="cc" min="0" max="119" step="1" value="${m.cc}"></label>
        <button class="learn" aria-pressed="${this.#learning === i}" title="Takes the next controller moved">${this.#learning === i ? 'Move one…' : 'Learn'}</button>
        <span class="muted">→</span>
        <select data-f="slot" data-v="${m.slot}" title="Where it writes: this controller, or an ensemble slot's (/ensemble)">${slotOpts.map(([n, t]) => `<option value="${n}">${esc(t)}</option>`).join('')}</select>
        <input class="path" data-f="path" list="${list}" placeholder="/motors/1/target" value="${esc(m.path)}" title="The node written, from that controller's root">
        <datalist id="${list}">${this.#paths(m.slot).map((p) => `<option value="${esc(p)}">`).join('')}</datalist>
        <button class="del" title="Delete this mapping">×</button>
      </div>
      <div class="line">
        <select data-f="mode" data-v="${mode}" title="Range: 0 to 127 from At 0 to At 127. Centred: 64 the middle, both ways. Gate: on from a value">${MODES.map(([k, t]) => `<option value="${k}">${t}</option>`).join('')}</select>
        ${settings}
        <label title="Written when playing stops (all notes off, the recorder's stop); empty: nothing">Rest <input class="rest" data-f="rest" placeholder="none" value="${esc(m.rest ?? '')}"></label>
        <span class="now" data-now="${i}">${this.#now(m)}</span>
      </div>
      <details><summary>More</summary><div class="line">
        ${mode === 'gate' ? '' : field('curve', 'Curve', 'min="0.25" max="4" step="0.25" title="1 linear; above 1 finer near At 0 (near the middle if centred)"')}
        ${field('renew', 'Renew every', 'min="0" max="60000" step="100" title="Writes the last value again this often, for nodes that stop when not rewritten; 0 never"')}<span class="muted">ms</span>
      </div></details>
    </div>`;
  }

  // What a mapping does now: its controller's value, what that writes, and
  // the node's value (and a motor's position) as the mirror has them.
  #now(m) {
    const raw = this.#value.values?.[m.cc];
    const parts = [];
    parts.push(raw >= 0 ? `CC ${raw} → <b>${show(mappedOf(m, raw))}</b>` : `<span title="Not moved yet">CC –</span>`);
    if (m.path) {
      const at = this.#read(m.slot, m.path);
      if (at !== undefined) parts.push(`node ${show(at)}`);
      if (m.path.endsWith('/target')) {
        const pos = this.#read(m.slot, `${m.path.slice(0, -'/target'.length)}/position`);
        if (typeof pos === 'number') parts.push(`at ${num(pos)}`);
      }
    }
    return parts.join(' · ');
  }

  #renderNow() {
    for (const e of this.shadowRoot.querySelectorAll('[data-now]')) {
      const m = this.#rows[Number(e.dataset.now)];
      if (m) e.innerHTML = this.#now(m);
    }
  }

  // Paths a slot's controller has (scalars), as the mirror or this tree
  // holds them, then the other mappings' and the usual ones.
  #paths(slot) {
    let found = [];
    if (slot) {
      const name = this.#nodes[slot - 1];
      if (name) found = leaves(this.#read(0, `/peers/${name}`), '', []);
    } else {
      for (const top of ['outputs', 'midi']) found = found.concat(leaves(this.#read(0, `/${top}`), `/${top}`, []));
    }
    const others = this.#rows.filter((m) => m.slot === slot && m.path).map((m) => m.path);
    return [...new Set([...found, ...others, ...(found.length ? [] : FALLBACK)])].slice(0, MAX_PATHS);
  }
}

if (!customElements.get('x-cc')) customElements.define('x-cc', Controllers);
