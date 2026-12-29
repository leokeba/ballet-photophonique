// x-recorder's MIDI files (docs/DESIGN.md section 7) against the controller's
// reader: random files, read, written back and edited by the element's
// MidiFile, and read by smf.cpp (test/host/controller.cpp --read).
//
//   node test/recorder/smf_test.mjs build/photophonique_host [files] [seed]
import { spawnSync } from 'node:child_process';
import { mkdtempSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';

let MidiFile;
globalThis.HTMLElement = class {};
globalThis.customElements = { get: () => undefined, define: (_, c) => (MidiFile = c.MidiFile) };
await import('../../web/elements/recorder.js');

const [host, count = '1500', seedArg = '1'] = process.argv.slice(2);
let seed = Number(seedArg);
const pick = (n) => {
  seed = (Math.imul(seed, 1664525) + 1013904223) >>> 0;
  return Math.floor((seed / 2 ** 32) * n);
};
const text = (s) => [...s].map((c) => c.charCodeAt(0));
const vlq = (v) => {
  const b = [v & 127];
  while ((v >>= 7)) b.unshift((v & 127) | 128);
  return b;
};
const chunk = (id, b) => [...text(id), ...[24, 16, 8, 0].map((s) => (b.length >>> s) & 255), ...b];

// As anything may write one: tracks and channels, running status, tempo
// changes, notes over themselves, ends missing, an end marker.
function randomFile() {
  const tracks = 1 + pick(pick(4) ? 5 : 30);
  const scale = pick(3) ? 200 : 4;
  const out = chunk('MThd', [0, tracks > 1 ? 1 : pick(2), 0, tracks, ...(pick(5) ? [pick(2) * 1, 96] : [0xe7, 40])]);
  for (let t = 0; t < tracks; t++) {
    const s = [];
    let running = -1;
    if (!pick(4)) s.push(0, 0xff, 3, 5, ...text('piano'));
    for (let i = pick(60); i > 0; i--) {
      s.push(...vlq(pick(3) ? pick(scale) : 0));
      const kind = pick(22);
      if (kind < 3) {
        running = -1;
        if (kind === 0) s.push(0xff, 0x51, 3, pick(12), pick(256), 1 + pick(255));
        else if (kind === 1 && !pick(4)) s.push(0xff, 6, 3, ...text('end'));
        else if (kind === 1) s.push(0xff, 0x58, 4, pick(9), 2, 24, 8);
        else s.push(0xf0, 3, 1, 2, 0xf7);
        continue;
      }
      let e;
      if (kind < 10) e = [0x90, 60 + pick(5), pick(3) ? 1 + pick(127) : 0];
      else if (kind < 14) e = [0x80, 60 + pick(5), pick(128)];
      else if (kind < 16) e = [0xe0, pick(128), pick(128)];
      else if (kind < 19) e = [0xb0, 18 + pick(6), pick(128)];
      else if (kind < 20) e = [0xb0, [120, 121, 123, 127][pick(4)], 0];
      else e = [0xc0, pick(128)];
      e[0] |= pick(3) ? 0 : pick(16);
      if (e[0] === running && pick(4)) e.shift();
      else running = e[0];
      s.push(...e);
    }
    if (pick(5)) s.push(...vlq(pick(scale)), 0xff, 0x2f, 0);
    out.push(...chunk('MTrk', s));
    if (!pick(6)) out.push(...chunk('XFIH', text('other')));
  }
  return Uint8Array.from(out);
}

function randomEdit(state, file) {
  const all = [...state.notes, ...state.bends, ...state.ccs];
  const some = (l) => l.filter(() => !pick(4));
  const end = Math.max(1000, state.length);
  const set = some(state.notes).map((n) => ({ id: n.id, ...(pick(2) && { t: pick(end) }), ...(pick(2) && { d: 1 + pick(400) }), ...(pick(2) && { n: 58 + pick(9) }) }));
  set.push(...some(state.ccs).map((c) => ({ id: c.id, t: pick(end), v: pick(128) })));
  return {
    remove: some(all).map((x) => x.id),
    set,
    add: Array.from({ length: pick(6) }, () => ({ t: pick(end * 1.2), d: 1 + pick(300), n: 58 + pick(9), v: 1 + pick(127) })),
    addBends: Array.from({ length: pick(3) }, () => ({ t: pick(end), v: pick(16384) - 8192 })),
    addCcs: Array.from({ length: pick(3) }, () => ({ t: pick(end), c: pick(120), v: pick(128) })),
  };
}

// The controller's reading, in batches.
function controller(files) {
  const dir = mkdtempSync(join(tmpdir(), 'smf-'));
  const names = files.map((f, i) => {
    const p = join(dir, `${i}.mid`);
    writeFileSync(p, f);
    return p;
  });
  const r = spawnSync(host, ['--read'], { input: names.join('\n') + '\n', maxBuffer: 1 << 30, encoding: 'utf8' });
  rmSync(dir, { recursive: true });
  if (r.status !== 0) throw new Error(`${host}: ${r.stderr || r.error}`);
  return r.stdout.trim().split('\n').map((l) => JSON.parse(l));
}

const flat = (s) => ({
  notes: s.notes.map((n) => [n.t, n.d, n.n, n.v]),
  bends: s.bends.map((b) => [b.t, b.v]),
  ccs: s.ccs.map((c) => [c.t, c.c, c.v]),
});
// At one time and pitch, two notes are in either order.
const sorted = (l) => l.map((x) => x.join()).sort().join(' ');
let failures = 0;
const expect = (ok, what, i, extra = '') => {
  if (!ok && ++failures <= 10) console.log(`FAIL file ${i}: ${what} ${extra}`.slice(0, 900));
};
const same = (mine, theirs, what, i) => {
  if (theirs.error) return expect(false, `${what}: the controller refuses it`, i, theirs.error);
  const a = flat(mine);
  for (const k of ['notes', 'bends', 'ccs']) expect(sorted(a[k]) === sorted(theirs[k]), `${what}: ${k}`, i, `\n  ${sorted(a[k])}\n  ${sorted(theirs[k])}`);
  expect(mine.length === theirs.length, `${what}: length`, i, `${mine.length} ${theirs.length}`);
};

const files = Array.from({ length: Number(count) }, randomFile);
const read = controller(files);
const kept = [];
const changed = [];
files.forEach((bytes, i) => {
  let file = null;
  try {
    file = new MidiFile(bytes);
  } catch (e) {
    expect(!!read[i].error, 'refused here only', i, e.message);
    return;
  }
  if (read[i].error) return expect(false, 'read here only', i, read[i].error);
  same(file.start, read[i], 'read', i);
  expect(Math.abs(file.bpm - read[i].bpm) < 0.01 && file.beats === read[i].beats, 'tempo', i);
  kept.push({ i, file, bytes: file.bytes(file.start) });
  let state = file.start;
  for (let k = 0; k < 3; k++) state = file.edited(state, randomEdit(state, file));
  changed.push({ i, file, state, bytes: file.bytes(state) });
});

// Written unchanged, it plays the same: but for a note of no length, a tick
// long now, and one cut a tick short of the next in an earlier track.
controller(kept.map((k) => k.bytes)).forEach((r, k) => {
  const { i, file } = kept[k];
  if (r.error) return expect(false, 'rewritten: refused', i, r.error);
  const tick = Math.max(...[0, ...file.start.notes.map((n) => n.at)].map((at) => file.msAt(at + 1) - file.msAt(at))) + 2;
  const a = file.start;
  const key = (l, ...f) => l.map((x) => f.map((g) => x[g]).join()).sort().join(' ');
  expect(key(a.notes, 't', 'n', 'v') === key(r.notes, 0, 2, 3), 'rewritten: notes', i, `\n ${key(a.notes, 't', 'n', 'v')}\n ${key(r.notes, 0, 2, 3)}`);
  const total = (l, d) => l.reduce((s, x) => s + x[d], 0);
  expect(Math.abs(total(a.notes, 'd') - total(r.notes, 1)) <= tick * (a.notes.length + 1), 'rewritten: durations', i);
  expect(sorted(flat(a).bends) === sorted(r.bends) && sorted(flat(a).ccs) === sorted(r.ccs), 'rewritten: points', i);
  expect(Math.abs(a.length - r.length) <= tick, 'rewritten: length', i, `${a.length} ${r.length}`);
  // What isn't a note or a point is all there still.
  const others = (f) => f.tracks.map((t) => t.kept.map((e) => `${e.at}:${e.s}:${[...e.d]}`).join(' ')).join('|');
  expect(others(new MidiFile(kept[k].bytes)) === others(file), 'rewritten: the rest', i);
});

// Edited: the controller reads what the element shows, but for notes of one
// pitch over each other, which end where the next starts.
controller(changed.map((k) => k.bytes)).forEach((r, k) => {
  const { i, file, state, bytes } = changed[k];
  if (r.error) return expect(false, 'edited: refused', i, r.error);
  same(new MidiFile(bytes).start, r, 'edited, read back', i);
  const starts = (l, t, n, v) => l.map((x) => [x[t], x[n], x[v]].join()).sort().join(' ');
  expect(starts(state.notes, 't', 'n', 'v') === starts(r.notes, 0, 2, 3), 'edited: notes', i, `\n ${starts(state.notes, 't', 'n', 'v')}\n ${starts(r.notes, 0, 2, 3)}`);
  // (One of no length is a tick long now.)
  const alone = state.notes.filter((n) => n.to > n.at && !state.notes.some((m) => m !== n && m.n === n.n && m.at <= n.to && n.at <= m.to));
  const ends = new Set(r.notes.map((n) => n.join()));
  for (const n of alone) expect(ends.has([n.t, n.d, n.n, n.v].join()), 'edited: a note', i, JSON.stringify(n));
  expect(sorted(flat(state).ccs) === sorted(r.ccs) && sorted(flat(state).bends) === sorted(r.bends), 'edited: points', i);
  const tick = file.msAt(file.tickAt(state.length) + 1) - file.msAt(file.tickAt(state.length));
  expect(Math.abs(state.length - r.length) <= tick + 1, 'edited: length', i, `${state.length} ${r.length}`);
});

console.log(`${failures ? 'FAIL' : 'PASS'} ${files.length} files, ${kept.length} read, ${kept.reduce((s, k) => s + k.file.start.notes.length, 0)} notes, ${failures} differences`);
process.exit(failures ? 1 : 0);
