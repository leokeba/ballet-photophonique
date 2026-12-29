// <x-recorder>: the recorder (docs/DESIGN.md sections 5.6 and 7). It draws
// /recorder, {state, position, recording, loop, overdub, length, bpm, beats,
// notes[], bends[], ccs[], recordings[], playOnly, contents}, as:
//
// - a transport: the recording to work on, New, Rename, Delete; Record,
//   Play, Stop, Loop, Overdub; the position, run on the browser's clock
//   between the controller's announcements;
// - a piano roll: notes coloured by their key's output (/midi/keys/outputs),
//   a beat and bar grid at the recording's tempo, its length as a handle, a
//   playhead, and lanes under the notes: the pitch bend and each controller
//   (control change) the recording uses or a mapping writes, stacked and
//   grouped by what they write (an ensemble slot's controller and the
//   object, a motor: "/motors/1"), each in its mapping's terms
//   (/midi/cc/mappings): the value written rather than 0–127, a gate's
//   threshold and on spans, a centred mapping's middle. A lane can be hidden
//   (×) and another added (Add lane), remembered in this browser;
// - for a mapping onto a motor's target (a path ending in /target), the
//   travel each change takes at the motor's moveSpeed and acceleration, read
//   from the master's mirror of its controller (/peers/<name>), red where
//   the next change comes first; and at the end, where a loop jumps back to
//   a lane's first value.
//
// Editing: click a note (shift-click adds to the selection), drag on empty
// space to select a rectangle, Ctrl or Cmd+A selects all; drag notes to move
// them (on the grid unless Alt is held), drag a note's right edge to resize;
// double-click empty space for a note, a note to delete it; Delete removes
// the selection, the arrows move it (Shift: an octave). Lanes: drag their
// points, double-click to add or delete one; Value sets the selected points
// in the lane's terms; Simplify drops the points that change nothing, and
// thins a recorded knob's (the selected points, or every lane's). Ctrl or
// Cmd+Z undoes. Each gesture is one /recorder/edit (split under the request
// limit), shown at once and reconciled with what the controller announces.
//
// A recording too long for the controller's memory (playOnly) is edited here
// instead: its file is read (tesser.download), the same gestures change this
// page's copy, and Save puts it back in one piece (tesser.upload), which
// stops it if it plays. Until then the controller plays the file it has.
// Its copy outlives the element, not the page.
// Stop all stops replay, turns everything off (/midi/off: rest values too)
// and stops the motors of the slots the mappings write (/motors/stop).

const COLORS = ['#e4572e', '#f3a712', '#29bf12', '#00a5cf', '#9b5de5', '#ef476f', '#118ab2', '#8d6e63'];
const NAMES = ['C', 'C♯', 'D', 'D♯', 'E', 'F', 'F♯', 'G', 'G♯', 'A', 'A♯', 'B'];
const BLACK = new Set([1, 3, 6, 8, 10]);
// Grid steps in beats (a beat is a quarter note).
const GRIDS = [
  ['Off', 0],
  ['1/4', 1],
  ['1/8', 1 / 2],
  ['1/8T', 1 / 3],
  ['1/16', 1 / 4],
  ['1/16T', 1 / 6],
  ['1/32', 1 / 8],
];
const RULER = 20;
const ROW = 9;
const LANE = 64; // a value's lane
const GATE = 30; // an on and off lane
const GAP = 6;
const KEYS = 112; // the left column: pitches, then the lanes' names
const MAX_BODY = 3500; // under TesserAPI's 4 KB request limit
const STORE_GRID = 'x-recorder:grid';
const STORE_ZOOM = 'x-recorder:zoom';
const STORE_HIDDEN = 'x-recorder:hidden';
const STORE_ADDED = 'x-recorder:added';
const MAX_FILE = 262144; // kMaxPlayedFile, the longest the controller plays
const BEND = 'bend'; // the pitch bend's lane; a number is that controller's
const THIN = 3; // Simplify: how far (in 0–127 steps) a thinned knob may stray
const REST_MS = 250; // Simplify: a pause this long, the knob at rest

const noteName = (n) => `${NAMES[n % 12]}${Math.floor(n / 12) - 1}`;
const clamp = (v, lo, hi) => Math.min(hi, Math.max(lo, v));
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
const num = (x) => String(+x.toFixed(Math.abs(x) >= 100 ? 0 : Math.abs(x) >= 10 ? 1 : 2));
// A path's object and the rest: "/motors/1/pingPong/on" is "/motors/1" and
// "pingPong/on", lanes of one motor grouped.
const splitPath = (p) => {
  const s = p.split('/').filter(Boolean);
  return s.length > 2 ? ['/' + s.slice(0, 2).join('/'), s.slice(2).join('/')] : ['', s.join('/')];
};
// A move as the motor plans it (TesserMotion, as ballet-motophonique
// describes it, 2026-12-01): from position p (°) at signed speed v (°/s) to
// `to`, at most vmax °/s, accelerating and braking at a °/s². Moving away,
// or too fast to stop there, it brakes to rest first; otherwise it goes on
// from its speed: a trapezoid, a triangle when short. Segments of constant
// acceleration, {t (s), a}.
const plan = (p, v, to, vmax, a) => {
  const segs = [];
  const seg = (t, acc) => {
    if (!(t > 0)) return;
    segs.push({ t, a: acc });
    p += v * t + (acc * t * t) / 2;
    v += acc * t;
  };
  if (v && (Math.sign(v) !== Math.sign(to - p) || (v * v) / (2 * a) > Math.abs(to - p))) {
    seg(Math.abs(v) / a, -Math.sign(v) * a);
    v = 0;
  }
  const s = Math.sign(to - p);
  let u = Math.abs(v);
  if (u > vmax) {
    seg((u - vmax) / a, -s * a); // a limit lowered meanwhile
    u = vmax;
  }
  const dist = Math.abs(to - p);
  if (!s) return segs;
  const peak = Math.min(vmax, Math.sqrt((2 * a * dist + u * u) / 2));
  const accel = (peak * peak - u * u) / (2 * a);
  const brake = (peak * peak) / (2 * a);
  seg((peak - u) / a, s * a);
  seg(Math.max(0, (dist - accel - brake) / vmax), 0);
  seg(peak / a, -s * a);
  return segs;
};
// Where a planned move is after t seconds: {p, v}.
const along = (p, v, segs, t) => {
  for (const g of segs) {
    const d = Math.min(t, g.t);
    p += v * d + (g.a * d * d) / 2;
    v += g.a * d;
    t -= d;
    if (t <= 0) break;
  }
  return { p, v };
};
const cut = (s, n) => (s.length > n ? s.slice(0, n - 1) + '…' : s);
const esc = (s) => String(s).replace(/[&<>"]/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' })[c]);
const time = (ms) => {
  ms = Math.max(0, Math.round(ms));
  const m = Math.floor(ms / 60000);
  const s = ((ms % 60000) / 1000).toFixed(3).padStart(6, '0');
  return `${m}:${s}`;
};
const local = (key) => ({
  get: () => {
    try {
      return localStorage.getItem(key);
    } catch {
      return null;
    }
  },
  set: (v) => {
    try {
      localStorage.setItem(key, v);
    } catch {}
  },
});
const gridChoice = local(STORE_GRID);
const zoomChoice = local(STORE_ZOOM);
const hiddenChoice = local(STORE_HIDDEN);
const addedChoice = local(STORE_ADDED);
const keySet = (store) => {
  try {
    const a = JSON.parse(store.get() ?? '[]');
    return new Set(Array.isArray(a) ? a.map(String) : []);
  } catch {
    return new Set();
  }
};

// A Standard MIDI file, edited here: a recording too long for the
// controller's memory (play-only). It is read by the controller's own rules
// (src/photophonique/smf.cpp), which test/recorder/smf_test.mjs checks, and
// written back with what they pass over: its tracks, channels, tempo map,
// names, programs. Its notes and points have their place in ticks, `at`
// (and `to`, a note's end), beside the milliseconds shown.
const byTime = (a, b) => a.at - b.at;
const END = 'end'; // the marker of a recording's length
class MidiFile {
  #tempos = [{ at: 0, ms: 0, us: 500000 }];
  #smpte = 0; // ms per tick, in SMPTE time
  #id = 1;

  constructor(bytes) {
    let p = 0;
    let stop = bytes.length;
    const fail = (why) => {
      throw new Error(why);
    };
    const byte = () => (p < stop ? bytes[p++] : fail('truncated file'));
    const be = (n) => {
      let v = 0;
      while (n--) v = v * 256 + byte();
      return v;
    };
    const vlq = () => {
      let v = 0;
      for (let i = 0; i < 4; i++) {
        const b = byte();
        v = (v << 7) | (b & 0x7f);
        if (b < 0x80) return v;
      }
      return fail('bad length');
    };
    if (be(4) !== 0x4d546864) fail('not a Standard MIDI file');
    const header = be(4);
    this.type = be(2);
    const count = be(2);
    this.division = be(2);
    p += header - 6;
    if (header < 6 || this.type > 1 || !this.division) fail('not a type 0 or 1 file');
    if (this.division & 0x8000) {
      const fps = 256 - (this.division >> 8);
      this.#smpte = 1000 / ((fps === 29 ? 29.97 : fps) * (this.division & 0xff));
    }

    // Every track's events, then merged: at one tick, the earlier track's
    // first.
    this.tracks = [];
    const events = [];
    this.beats = 0;
    this.markAt = -1; // the end marker's tick
    while (this.tracks.length < count && bytes.length - p >= 8) {
      const id = be(4);
      const size = be(4);
      if (size > bytes.length - p) fail('truncated file');
      if (id !== 0x4d54726b) {
        p += size;
        continue;
      }
      stop = p + size;
      const track = this.tracks.length;
      let at = 0;
      let running = 0;
      while (p < stop) {
        at += vlq();
        let s = running;
        if (bytes[p] & 0x80) s = byte();
        else if (!running || p >= stop) fail('data without a status');
        const from = p;
        if (s >= 0xf0) {
          const type = s === 0xff ? byte() : -1;
          const n = vlq();
          const body = p;
          if (n > stop - p) fail('truncated track');
          p += n;
          if (type === 0x2f) break;
          if (type === 6 && String.fromCharCode(...bytes.subarray(body, Math.min(p, body + 4))) === END) {
            this.markAt = at;
            continue;
          }
          if (type === 0x58 && n && !this.beats) this.beats = Math.min(16, bytes[body] || 4);
          const us = type === 0x51 && n === 3 ? (bytes[body] << 16) | (bytes[body + 1] << 8) | bytes[body + 2] : 0;
          events.push({ at, track, s, d: bytes.subarray(from, p), us });
          continue;
        }
        running = s;
        const a = byte() & 0x7f;
        const kind = s >> 4;
        const b = kind === 0xc || kind === 0xd ? 0 : byte() & 0x7f;
        events.push({ at, track, s, kind, a, b, d: bytes.subarray(from, p) });
      }
      p = stop;
      stop = bytes.length;
      this.tracks.push({ end: at, kept: [] });
    }
    events.sort(byTime);

    this.beats ||= 4;
    const first = events.find((e) => e.us);
    this.bpm = first ? clamp(6e7 / first.us, 20, 300) : 120;
    if (!this.#smpte) {
      for (const e of events) if (e.us) this.#tempos.push({ at: e.at, ms: this.msAt(e.at), us: e.us });
    }

    // Notes, by the pitch that sounds, on whatever channel.
    const notes = [];
    const bends = [];
    const ccs = [];
    const open = new Map();
    const close = (n, at, off = null) => {
      const note = open.get(n);
      if (!note) return;
      note.to = at;
      note.off = off;
      open.delete(n);
    };
    for (const e of events) {
      const { at, track, kind, a, b } = e;
      const ch = e.s & 15;
      const place = { id: this.#id, t: Math.round(this.msAt(at)), at, track, ch };
      if (kind === 9 || kind === 8) {
        close(a, at, kind === 8 ? b : null);
        if (kind === 8 || !b) continue;
        const note = { ...place, n: a, v: b };
        open.set(a, note);
        notes.push(note);
      } else if (kind === 14) {
        bends.push({ ...place, v: ((b << 7) | a) - 8192 });
      } else if (kind === 11 && a < 120) {
        ccs.push({ ...place, c: a, v: b });
      } else if (kind === 11 && (a === 120 || a === 123)) {
        // All notes off: each note has its own end from here on.
        for (const n of [...open.keys()]) close(n, at);
        continue;
      } else {
        this.tracks[track].kept.push(e);
        continue;
      }
      this.#id++;
    }
    const end = Math.max(0, ...this.tracks.map((t) => t.end));
    for (const n of [...open.keys()]) close(n, end);
    let last = Math.round(this.msAt(end));
    for (const n of notes) {
      n.d = Math.max(1, Math.round(this.msAt(n.to)) - n.t);
      last = Math.max(last, n.t + n.d);
    }
    for (const x of bends) last = Math.max(last, x.t);
    for (const x of ccs) last = Math.max(last, x.t);
    const length = this.markAt < 0 ? last : Math.round(this.msAt(this.markAt));
    this.start = this.#sorted({ notes, bends, ccs, length });
  }

  msAt(tick) {
    if (this.#smpte) return tick * this.#smpte;
    const m = this.#tempos.findLast((x) => x.at <= tick);
    return m.ms + ((tick - m.at) * (m.us / 1000)) / this.division;
  }
  tickAt(ms) {
    if (this.#smpte) return Math.round(ms / this.#smpte);
    const m = this.#tempos.findLast((x) => x.ms <= ms) ?? this.#tempos[0];
    return m.at + Math.round(((ms - m.ms) * this.division) / (m.us / 1000));
  }
  // Beats, for the grid: along the tempo map.
  beatAt(ms) {
    if (this.#smpte) return (ms * this.bpm) / 60000;
    const m = this.#tempos.findLast((x) => x.ms <= ms) ?? this.#tempos[0];
    return m.at / this.division + (ms - m.ms) / (m.us / 1000);
  }
  msOfBeat(beat) {
    return this.#smpte ? (beat * 60000) / this.bpm : this.msAt(beat * this.division);
  }

  #sorted({ notes, bends, ccs, length }) {
    const byMs = (a, b) => a.t - b.t;
    return { notes: notes.sort((a, b) => a.t - b.t || a.n - b.n), bends: bends.sort(byMs), ccs: ccs.sort(byMs), length };
  }

  // `state` after an edit, /recorder/edit's: what doesn't change is shared
  // with it, so earlier ones cost little to keep.
  edited(state, edit) {
    const gone = new Set(edit.remove ?? []);
    const set = new Map((edit.set ?? []).map((x) => [x.id, x]));
    const note = (x, moved, sized) => {
      if (moved) x.at = this.tickAt(x.t);
      if (moved || sized) x.to = Math.max(x.at + 1, this.tickAt(x.t + x.d));
      x.t = Math.round(this.msAt(x.at));
      x.d = Math.max(1, Math.round(this.msAt(x.to)) - x.t);
      return x;
    };
    const point = (x, moved) => {
      if (moved) x.at = this.tickAt(x.t);
      x.t = Math.round(this.msAt(x.at));
      return x;
    };
    const each = (list, put) => {
      const out = [];
      for (const x of list) {
        if (gone.has(x.id)) continue;
        const s = set.get(x.id);
        out.push(s ? put({ ...x, ...s }, 't' in s, 'd' in s) : x);
      }
      return out;
    };
    const next = { notes: each(state.notes, note), bends: each(state.bends, point), ccs: each(state.ccs, point), length: state.length };
    // A new one goes with its like: on their track and channel.
    const place = (like) => {
      const x = like ?? state.notes[0] ?? state.ccs[0] ?? state.bends[0];
      return { id: this.#id++, track: x?.track ?? this.tracks.length - 1, ch: x?.ch ?? 0 };
    };
    for (const a of edit.add ?? []) next.notes.push(note({ v: 100, off: null, ...a, ...place(state.notes.find((x) => x.n === a.n)) }, true));
    for (const a of edit.addBends ?? []) next.bends.push(point({ ...a, ...place(state.bends[0]) }, true));
    for (const a of edit.addCcs ?? []) next.ccs.push(point({ ...a, ...place(state.ccs.find((x) => x.c === a.c)) }, true));
    return this.#sorted(next);
  }

  // The file's bytes with `state` in it. The end marker only where the
  // length isn't what the tracks give.
  bytes(state) {
    if (this.markAt < 0) {
      const plain = this.#written(state, false);
      if (new MidiFile(plain).start.length === state.length) return plain;
    }
    return this.#written(state, true);
  }

  #written(state, marked) {
    const tracks = this.tracks.map((t) => t.kept.map((e) => ({ at: e.at, o: 0, s: e.s, d: e.d })));
    if (!tracks.length) tracks.push([]);
    const order = [...state.notes].sort((a, b) => a.at - b.at || a.track - b.track);
    // A pitch sounds once: a note ends where the next one of its pitch
    // starts, before it in the order the tracks are read. One that starts
    // with the next one ends with its start, and needs no end.
    const next = new Array(128);
    for (let i = order.length - 1; i >= 0; i--) {
      const n = order[i];
      const after = next[n.n];
      next[n.n] = n;
      let to = Math.max(n.to, n.at + 1);
      if (after && to >= after.at) to = after.track < n.track ? after.at - 1 : after.at;
      const ends = n.off === null || n.off === undefined ? { s: 0x90 | n.ch, d: [n.n, 0] } : { s: 0x80 | n.ch, d: [n.n, n.off] };
      if (to > n.at) tracks[n.track].push({ at: to, o: 1, ...ends });
    }
    for (const b of state.bends) tracks[b.track].push({ at: b.at, o: 2, s: 0xe0 | b.ch, d: [(b.v + 8192) & 0x7f, (b.v + 8192) >> 7] });
    for (const c of state.ccs) tracks[c.track].push({ at: c.at, o: 2, s: 0xb0 | c.ch, d: [c.c, c.v] });
    for (const n of order) tracks[n.track].push({ at: n.at, o: 3, s: 0x90 | n.ch, d: [n.n, n.v] });
    if (marked) {
      const at = this.markAt >= 0 && state.length === this.start.length ? this.markAt : this.tickAt(state.length);
      tracks[0].push({ at, o: 4, s: 0xff, d: [6, END.length, ...[...END].map((c) => c.charCodeAt(0))] });
    }

    const out = [];
    const be = (v, n) => {
      while (n--) out.push((v >>> (8 * n)) & 0xff);
    };
    const vlq = (v) => {
      for (let shift = 21; shift; shift -= 7) if (v >> shift) out.push(((v >> shift) & 0x7f) | 0x80);
      out.push(v & 0x7f);
    };
    be(0x4d546864, 4);
    be(6, 4);
    be(this.type, 2);
    be(tracks.length, 2);
    be(this.division, 2);
    tracks.forEach((events, i) => {
      be(0x4d54726b, 4);
      const from = out.length;
      be(0, 4);
      let at = 0;
      let running = 0;
      for (const e of events.sort((a, b) => a.at - b.at || a.o - b.o)) {
        vlq(e.at - at);
        at = e.at;
        if (e.s !== running) out.push(e.s);
        running = e.s < 0xf0 ? e.s : 0;
        for (const b of e.d) out.push(b);
      }
      vlq(Math.max(0, (this.tracks[i]?.end ?? 0) - at));
      out.push(0xff, 0x2f, 0);
      const size = out.length - from - 4;
      for (let k = 0; k < 4; k++) out[from + k] = (size >>> (24 - 8 * k)) & 0xff;
    });
    return Uint8Array.from(out);
  }
}

// The files edited here, by node and recording, kept while its element comes
// and goes: {node, name, base (the bytes the controller has), file, saved, state,
// undo, theirs (it was replaced there meanwhile)}.
const docs = new Map();
const dirty = (doc) => !!doc && doc.state !== doc.saved;
const same = (a, b) => a.length === b.length && a.every((x, i) => x === b[i]);
globalThis.addEventListener?.('beforeunload', (e) => {
  if ([...docs.values()].some(dirty)) e.preventDefault();
});

class Recorder extends HTMLElement {
  static MidiFile = MidiFile; // for its test
  #value = { notes: [], bends: [], ccs: [], recordings: [] };
  #live = this.#value; // as the controller has it; #value: with this page's copy in it
  #doc = null; // the file edited here, of docs
  #seen = ''; // which file it was read from, or tried
  #busy = null; // {text, f}: a file on its way
  #trouble = ''; // why the file couldn't be read
  #drawn = [0, 0]; // the stretch drawn, px
  #schema = null;
  #disabled = false;
  #selected = new Set(); // note, bend and controller point ids (one id space)
  #preview = null; // id → {t, d, n} or {t, v}, during a drag
  #drag = null;
  #marquee = null; // {x0, y0, x1, y1}
  #undo = []; // earlier {notes, bends, ccs}
  #zoom = 0.1; // px per ms
  #grid = 1 / 4; // beats, 0 off
  #velocity = 100;
  #outputs = []; // each note's output, from /midi/keys/outputs
  #mappings = []; // /midi/cc/mappings, to name the controllers
  #nodes = []; // /midi/keys/nodes: each slot's controller, its name under /peers
  #hidden = keySet(hiddenChoice); // lanes hidden ("bend", "74")
  #added = keySet(addedChoice); // lanes shown though unused and unmapped
  #lanes = []; // as laid out by #layout(): {key, c, kind, m, group, name, top, h}
  #range = [48, 84]; // pitches shown, low and high
  #base = { pos: 0, at: 0 }; // the announced position, and when it came
  #raf = 0;
  #sizes = null;
  #poll = 0;
  #last = null; // the last press, {x, y, at}: a double click is two

  constructor() {
    super();
    this.attachShadow({ mode: 'open' }).innerHTML = `
      <style>
        :host { display: block; }
        .bar { display: flex; flex-wrap: wrap; gap: 6px 8px; align-items: center; margin-bottom: 8px; }
        select, input, button { font: inherit; color: var(--text, inherit); background: var(--surface, #fff);
          border: 1px solid var(--border, #d9dde3); border-radius: 6px; padding: 3px 8px; }
        button { cursor: pointer; }
        button[aria-pressed="true"] { background: var(--accent, #2f5bd3); border-color: var(--accent, #2f5bd3); color: #fff; }
        button:disabled, input:disabled, select:disabled { opacity: .5; cursor: default; }
        .rec { color: var(--danger, #c62f2f); font-weight: 600; }
        .rec.on { background: var(--danger, #c62f2f); border-color: var(--danger, #c62f2f); color: #fff; }
        .rec.armed { animation: blink 1s steps(2) infinite; }
        @keyframes blink { 50% { opacity: .45; } }
        .sep { width: 1px; align-self: stretch; background: var(--border, #d9dde3); }
        .pos { font-variant-numeric: tabular-nums; color: var(--muted, #5d6675); min-width: 12em; }
        input[type=number] { width: 5em; }
        label { display: inline-flex; gap: 4px; align-items: center; color: var(--muted, #5d6675); }
        .roll { display: flex; border: 1px solid var(--border, #d9dde3); border-radius: 6px; overflow: hidden;
          outline: none; background: var(--surface, #fff); }
        .roll:focus-visible { border-color: var(--accent, #2f5bd3); }
        .scroll { overflow-x: auto; flex: 1; }
        svg { display: block; user-select: none; touch-action: none; }
        .keys { flex: none; border-right: 1px solid var(--border, #d9dde3); }
        .keys text { font: 8px system-ui, sans-serif; fill: var(--muted, #5d6675); }
        .blackrow { fill: var(--text, #1a1d23); opacity: .05; }
        .beat { stroke: var(--border, #d9dde3); stroke-width: .5; }
        .barline { stroke: var(--muted, #5d6675); stroke-width: .6; opacity: .5; }
        .sub { stroke: var(--border, #d9dde3); stroke-width: .5; stroke-dasharray: 1 2; }
        .ruler { fill: var(--surface-2, #eceef2); }
        .ruler text { font: 9px system-ui, sans-serif; fill: var(--muted, #5d6675); }
        .past { fill: var(--text, #1a1d23); opacity: .06; pointer-events: none; }
        .note { stroke: rgba(0,0,0,.35); stroke-width: .6; cursor: grab; }
        .note.out { opacity: .4; }
        .note.sel { stroke: var(--text, #1a1d23); stroke-width: 1.6; }
        .lane { fill: var(--surface-2, #eceef2); }
        .centre { stroke: var(--border, #d9dde3); stroke-dasharray: 3 3; }
        .thr { stroke: var(--warn, #b7791f); stroke-dasharray: 2 3; opacity: .8; }
        .on { fill: var(--accent, #2f5bd3); fill-opacity: .18; pointer-events: none; }
        .travel { fill: var(--ok, #1f9d55); fill-opacity: .55; }
        .travel.late { fill: var(--danger, #c62f2f); }
        .wrapmark { font: 11px system-ui, sans-serif; fill: var(--warn, #b7791f); }
        .wrapmark.loop { fill: var(--danger, #c62f2f); }
        .keys .grp { font-weight: 600; fill: var(--text, #1a1d23); }
        .keys .axis { font-size: 7px; }
        .keys .x { cursor: pointer; font-size: 10px; }
        .keys .x:hover { fill: var(--danger, #c62f2f); }
        .keys .sep { stroke: var(--border, #d9dde3); }
        .val { width: 6em; }
        .bendline { fill: none; stroke: var(--accent, #2f5bd3); stroke-width: 1.4; }
        .point { fill: var(--accent, #2f5bd3); stroke: var(--surface, #fff); stroke-width: 1; cursor: grab; }
        .point.sel { stroke: var(--text, #1a1d23); stroke-width: 2; }
        .end { fill: var(--danger, #c62f2f); cursor: ew-resize; }
        .endline { stroke: var(--danger, #c62f2f); stroke-width: 1; opacity: .6; pointer-events: none; }
        .head { stroke: var(--ok, #1f9d55); stroke-width: 1.5; pointer-events: none; }
        .marquee { fill: var(--accent, #2f5bd3); fill-opacity: .1; stroke: var(--accent, #2f5bd3); stroke-dasharray: 3 2; pointer-events: none; }
        .hint { color: var(--muted, #5d6675); font-size: .85em; margin-top: 6px; }
        .file { margin: 8px 0 0; color: var(--muted, #5d6675); }
        .file.dirty .filetext { color: var(--warn, #b7791f); }
        [hidden] { display: none !important; }
      </style>
      <div class="bar">
        <label>Recording <select class="clip"></select></label>
        <button class="new" title="A new, empty recording">New</button>
        <button class="rename">Rename</button>
        <button class="delete">Delete</button>
        <span class="sep"></span>
        <button class="rec" title="Record: a new take, or onto this recording with Overdub on">● Record</button>
        <button class="play">▶ Play</button>
        <button class="stop">■ Stop</button>
        <button class="loop" aria-pressed="false" title="Replay starts over at the end">Loop</button>
        <button class="overdub" aria-pressed="false" title="Record onto this recording instead of a new take">Overdub</button>
        <button class="all" title="Stop replay, turn every output off, write the mappings' rest values, and stop the motors the mappings drive">Stop all</button>
        <span class="pos"></span>
      </div>
      <div class="bar">
        <label>Tempo <input class="bpm" type="number" min="20" max="300" step="0.1"> BPM</label>
        <label><input class="beats" type="number" min="1" max="16" step="1"> beats a bar</label>
        <label>Grid <select class="grid"></select></label>
        <button class="quantize" title="The selection's starts (or every note's) to the grid">Quantize</button>
        <label>Velocity <input class="vel" type="number" min="1" max="127" step="1"></label>
        <select class="lanes" title="Show another lane under the notes"></select>
        <label title="The selected points' value, as their mapping writes it">Value <input class="val" type="text" placeholder="–"></label>
        <button class="simplify" title="Drop the points that change nothing, and thin a recorded knob's: the selected points, or every lane's">Simplify</button>
        <span class="sep"></span>
        <button class="zout" title="Zoom out (Ctrl or Cmd and the wheel)">−</button>
        <button class="zin" title="Zoom in">+</button>
        <button class="undo" title="Undo (Ctrl or Cmd+Z)">Undo</button>
      </div>
      <div class="roll" tabindex="0">
        <svg class="keys" width="${KEYS}"></svg>
        <div class="scroll"><svg class="main"></svg></div>
      </div>
      <div class="bar file" hidden>
        <button class="save" title="Replace the recording's file on the controller">Save</button>
        <button class="discard">Discard changes</button>
        <button class="export" title="This page's copy, as a MIDI file on this computer">Download</button>
        <button class="retry">Try again</button>
        <span class="filetext" role="status"></span>
      </div>
      <div class="hint edits">Double-click for a note or a point, drag to move, a note's right edge to resize; Delete removes, arrows move, Shift-click or drag to select. Under the notes, a lane for the bend and for each controller, in its mapping's terms: × hides one, Add lane shows another.</div>`;
    const $ = (s) => this.shadowRoot.querySelector(s);
    this.$ = $;
    const grid = $('.grid');
    for (const [label, beats] of GRIDS) grid.append(new Option(label, String(beats)));
    const g = gridChoice.get();
    if (g !== null && GRIDS.some(([, b]) => b === Number(g))) this.#grid = Number(g);
    grid.value = String(this.#grid);
    const z = Number(zoomChoice.get() ?? 0);
    if (z > 0) this.#zoom = clamp(z, 0.005, 2);

    $('.clip').addEventListener('change', (e) => this.#set('recording', e.target.value));
    $('.new').addEventListener('click', () => this.#create());
    $('.rename').addEventListener('click', () => this.#rename());
    $('.delete').addEventListener('click', () => this.#remove());
    $('.rec').addEventListener('click', () => this.#call('record'));
    $('.play').addEventListener('click', () => this.#call('play'));
    $('.stop').addEventListener('click', () => this.#call('stop'));
    $('.loop').addEventListener('click', () => this.#set('loop', !this.#value.loop));
    $('.overdub').addEventListener('click', () => this.#set('overdub', !this.#value.overdub));
    $('.bpm').addEventListener('change', (e) => this.#set('bpm', +e.target.value));
    $('.beats').addEventListener('change', (e) => this.#set('beats', +e.target.value));
    grid.addEventListener('change', (e) => {
      this.#grid = +e.target.value;
      gridChoice.set(String(this.#grid));
      this.#paint();
    });
    $('.quantize').addEventListener('click', () => this.#quantize());
    $('.vel').addEventListener('change', (e) => this.#setVelocity(+e.target.value));
    $('.lanes').addEventListener('change', (e) => this.#addLane(e.target.value));
    $('.val').addEventListener('change', (e) => this.#setValue(e.target.value));
    $('.simplify').addEventListener('click', () => this.#simplify());
    $('.all').addEventListener('click', () => this.#stopAll());
    $('.keys').addEventListener('click', (e) => {
      const key = e.target?.dataset?.hide;
      if (key !== undefined) this.#hideLane(key);
    });
    $('.zin').addEventListener('click', () => this.#zoomBy(1.5));
    $('.zout').addEventListener('click', () => this.#zoomBy(1 / 1.5));
    $('.undo').addEventListener('click', () => this.#undoLast());
    $('.save').addEventListener('click', () => this.#save());
    $('.discard').addEventListener('click', () => this.#discard());
    $('.export').addEventListener('click', () => this.#export());
    $('.retry').addEventListener('click', () => {
      this.#seen = '';
      this.#follow();
    });
    $('.scroll').addEventListener('scroll', () => this.#scrolled());
    this.#sizes = new ResizeObserver(() => this.#scrolled());

    const main = $('.main');
    main.addEventListener('pointerdown', (e) => this.#down(e));
    main.addEventListener('pointermove', (e) => this.#move(e));
    main.addEventListener('pointerup', (e) => this.#up(e));
    main.addEventListener('pointercancel', () => this.#cancel());
    $('.scroll').addEventListener(
      'wheel',
      (e) => {
        if (!e.ctrlKey && !e.metaKey) return;
        e.preventDefault();
        this.#zoomBy(e.deltaY < 0 ? 1.25 : 0.8, e.clientX);
      },
      { passive: false },
    );
    $('.roll').addEventListener('keydown', (e) => this.#key(e));
  }

  connectedCallback() {
    this.#fetchOutputs();
    this.#poll = setInterval(() => this.#fetchOutputs(), 5000);
    this.#tick();
    this.#sizes.observe(this.$('.scroll'));
    this.#follow();
  }

  disconnectedCallback() {
    this.#sizes.disconnect();
    clearInterval(this.#poll);
    cancelAnimationFrame(this.#raf);
  }

  set value(v) {
    if (!v || typeof v !== 'object') return;
    const was = this.#live;
    this.#live = { notes: [], bends: [], ccs: [], recordings: [], ...v };
    if (v.position !== was.position || v.state !== was.state || v.recording !== was.recording) {
      this.#base = { pos: v.position ?? 0, at: performance.now() };
    }
    if (v.recording !== was.recording) {
      this.#selected.clear();
      this.#undo = [];
    }
    this.#show();
    this.#follow();
  }
  get value() {
    return this.#value;
  }
  set schema(s) {
    this.#schema = s;
  }
  set disabled(d) {
    this.#disabled = !!d;
    this.#paint();
    this.#follow();
  }
  set label(_) {}
  set error(_) {}

  // The file edited here.

  #docOf(name) {
    return docs.get(`${this.tesser?.node} ${name}`);
  }
  #keep(doc) {
    docs.set(`${doc.node} ${doc.name}`, doc);
  }
  #forget(doc) {
    return docs.delete(`${doc?.node} ${doc?.name}`);
  }

  // Whether the recording is edited here: too long for the controller, or
  // changed here and not saved.
  #here() {
    return !!this.#live.recording && (this.#live.playOnly || dirty(this.#docOf(this.#live.recording)));
  }

  // The controller's value, with this page's copy of a long recording in it.
  #show() {
    const doc = this.#here() ? this.#docOf(this.#live.recording) : null;
    this.#doc = doc ?? null;
    this.#value = doc ? { ...this.#live, ...doc.state, bpm: doc.file.bpm, beats: doc.file.beats } : this.#live;
    if (!this.#drag) this.#fit();
    this.#paint();
  }

  // Reads the current recording's file, when it is edited here and this
  // page's copy may not be of the one there.
  async #follow() {
    if (this.#busy || !this.isConnected || !this.tesser || this.#disabled) return;
    const { recording: name, version } = this.#live;
    const seen = `${version} ${name}`;
    if (!this.#here() || seen === this.#seen) return;
    this.#seen = seen;
    this.#trouble = '';
    if (!this.tesser.node) {
      this.#trouble = 'too long to edit without a newer interface: update the launcher or the bridge this page comes from.';
      return this.#paint();
    }
    try {
      const bytes = await this.#fetch(name, 'Reading the recording');
      const node = this.tesser.node;
      let doc = this.#docOf(name);
      if (!doc) {
        // One renamed takes its copy along.
        const names = new Set((this.#live.recordings ?? []).map((r) => r.name));
        doc = [...docs.values()].find((d) => d.node === node && !names.has(d.name) && same(d.base, bytes));
        if (doc) {
          this.#forget(doc);
          doc.name = name;
          this.#keep(doc);
        }
      }
      if (doc && same(doc.base, bytes)) {
        doc.theirs = false;
      } else if (dirty(doc)) {
        doc.theirs = true;
      } else {
        const file = new MidiFile(bytes);
        this.#keep({ node, name, base: bytes, file, saved: file.start, state: file.start, undo: [], theirs: false });
        this.#selected.clear();
      }
    } catch (e) {
      this.#trouble = `couldn't be read: ${e?.message ?? e?.error ?? e}`;
    }
    this.#show();
    this.#follow(); // replaced, or another chosen, meanwhile
  }

  // A transfer, with its progress shown.
  async #transfer(text, run) {
    this.#busy = { text, f: 0 };
    this.#paintFile();
    try {
      return await run((f) => {
        this.#busy = { text, f };
        this.#paintFile();
      });
    } finally {
      this.#busy = null;
      this.#paintFile();
    }
  }

  async #fetch(name, text) {
    const file = await this.#transfer(text, (f) => this.tesser.download(`recordings/${name}/content`, f));
    return new Uint8Array(await file.arrayBuffer());
  }

  async #save() {
    const doc = this.#doc;
    if (!dirty(doc) || this.#busy || this.#disabled) return;
    const { name, state } = doc;
    const toast = (text, kind) => this.tesser?.toast?.(text, kind);
    const bytes = doc.file.bytes(state);
    if (bytes.length > MAX_FILE) return toast(`${Math.ceil(bytes.length / 1024)} KB: the controller plays files of ${MAX_FILE / 1024} KB at most`, 'warn');
    if (this.#live.state === 'playing' && !confirm(`Saving stops “${name}”, which is playing. Save now?`)) return;
    try {
      const there = await this.#fetch(name, 'Saving');
      if (!same(there, doc.base) && !confirm(`“${name}” was changed on the controller since this page read it. Replace it with this page's copy?`)) {
        doc.theirs = true;
        return this.#paint();
      }
      await this.#transfer('Saving', (f) => this.tesser.upload(`recordings/${name}/content`, new File([bytes], `${name}.mid`), f));
      doc.base = bytes;
      doc.saved = state;
      doc.theirs = false;
      toast(`“${name}” saved`, 'ok');
    } catch (e) {
      toast(`“${name}” wasn't saved: ${e?.message ?? e?.error ?? e}. Your changes are still here; Download keeps a copy of them`, 'warn');
    }
    this.#show();
    this.#follow();
  }

  #discard() {
    const doc = this.#doc;
    if (!doc || this.#busy || !confirm(`Discard the changes made to “${doc.name}” on this page?`)) return;
    this.#forget(doc);
    this.#selected.clear();
    if (!doc.theirs) this.#keep({ ...doc, state: doc.saved, undo: [] });
    else this.#seen = '';
    this.#show();
    this.#follow();
  }

  #export() {
    if (!this.#doc) return;
    const a = document.createElement('a');
    a.href = URL.createObjectURL(new Blob([this.#doc.file.bytes(this.#doc.state)], { type: 'audio/midi' }));
    a.download = `${this.#doc.name}.mid`;
    a.click();
    setTimeout(() => URL.revokeObjectURL(a.href), 1000);
  }

  #setState(state) {
    this.#doc.undo.push(this.#doc.state);
    if (this.#doc.undo.length > 100) this.#doc.undo.shift();
    this.#doc.state = state;
    this.#show();
  }

  #paintFile() {
    const $ = this.$;
    const here = this.#here();
    $('.file').hidden = !here;
    if (!here) return;
    const changed = dirty(this.#doc);
    const busy = this.#busy;
    $('.file').classList.toggle('dirty', changed);
    for (const s of ['.save', '.discard']) $(s).disabled = !changed || !!busy || this.#disabled;
    $('.export').disabled = !this.#doc;
    $('.retry').hidden = !this.#trouble || !!busy;
    const count = (n, what) => `${n} ${what}${n === 1 ? '' : 's'}`;
    let text = '';
    if (busy) text = `${busy.text}… ${Math.round(busy.f * 100)} %`;
    else if (this.#trouble) text = `${this.#live.contents}: ${this.#trouble}`;
    else if (!this.#doc) text = this.#live.contents ?? '';
    else if (this.#doc.theirs) text = 'Changed on the controller since this page read it: Save replaces that with your changes, Discard shows it.';
    else if (changed) text = 'Not saved: the controller plays the recording as it was.';
    else text = `${count(this.#value.notes.length, 'note')}. A long recording: changes are made on this page, then saved.`;
    $('.filetext').textContent = text;
  }

  // The controller.

  #call(path, arg = null) {
    if (!this.tesser) return Promise.resolve();
    return Promise.resolve(this.tesser.call(path, arg)).catch((e) => {
      this.tesser?.toast?.(`${path}: ${e?.message ?? e?.error ?? e}`, 'warn');
      throw e;
    });
  }

  #set(path, v) {
    this.tesser?.set(path, v);
  }

  #fetchOutputs() {
    try {
      const o = this.tesser?.get('/midi/keys/outputs');
      const m = this.tesser?.get('/midi/cc/mappings');
      const s = this.tesser?.get('/midi/keys/nodes');
      let changed = false;
      if (Array.isArray(o)) {
        this.#outputs = o;
        changed = true;
      }
      if (Array.isArray(m)) {
        this.#mappings = m;
        changed = true;
      }
      if (Array.isArray(s)) {
        this.#nodes = s;
        changed = true;
      }
      if (changed) this.#paint();
    } catch {}
  }

  // Lanes.

  // A value of the controller a slot names (0: this one), as the master's
  // mirror of it has it (TesserAPI's remote nodes, mounted by TesserKIT's
  // Peers under /peers); undefined while unknown.
  #read(slot, path) {
    try {
      if (!slot) return this.tesser?.get(path);
      const name = this.#nodes[slot - 1];
      return name ? this.tesser?.get(`/peers/${name}${path}`) : undefined;
    } catch {
      return undefined;
    }
  }

  #slotName(slot) {
    return slot ? this.#nodes[slot - 1] || `slot ${slot}` : 'this controller';
  }

  // The lanes shown, top to bottom: the bend, then the controllers grouped
  // by what they write, then the unmapped; each with its place.
  #layout() {
    const v = this.#value;
    const keys = new Set([...this.#added]);
    if (v.bends.length) keys.add(BEND);
    for (const p of v.ccs) keys.add(String(p.c));
    for (const m of this.#mappings) if (m.path) keys.add(String(m.cc));
    const lanes = [];
    for (const key of keys) {
      if (this.#hidden.has(key)) continue;
      if (key === BEND) {
        lanes.push({ key, kind: 'bend', group: '', order: '', name: 'Pitch bend', h: LANE });
        continue;
      }
      const c = Number(key);
      if (!Number.isInteger(c) || c < 0 || c > 119) continue;
      const ms = this.#mappings.filter((x) => x.cc === c && x.path);
      const m = ms[0] ?? null;
      let kind = 'raw';
      let group = '';
      let name = `CC ${c}`;
      if (m) {
        const [obj, rest] = splitPath(m.path);
        group = `${this.#slotName(m.slot)}${obj ? ` ${obj.slice(1)}` : ''}`;
        name = `${rest || m.path} · CC ${c}${ms.length > 1 ? ` +${ms.length - 1}` : ''}`;
        kind = m.threshold || typeof this.#read(m.slot, m.path) === 'boolean' ? 'gate' : 'value';
      }
      const order = m ? `1 ${String(m.slot).padStart(2, '0')} ${splitPath(m.path)[0]} ${String(c).padStart(3, '0')}` : `2 ${String(c).padStart(3, '0')}`;
      lanes.push({ key, c, kind, m, ms, group, order, name, h: kind === 'gate' ? GATE : LANE });
    }
    lanes.sort((a, b) => (a.order < b.order ? -1 : a.order > b.order ? 1 : 0));
    let top = RULER + this.#notesH + GAP;
    let group = null;
    for (const l of lanes) {
      if (group !== null && l.group !== group) top += GAP;
      l.first = l.group !== group;
      group = l.group;
      l.top = top;
      top += l.h;
    }
    this.#lanes = lanes;
    return lanes;
  }

  #laneOf(key) {
    return this.#lanes.find((l) => l.key === String(key));
  }
  #laneAtY(y) {
    return this.#lanes.find((l) => y >= l.top && y < l.top + l.h);
  }

  // A gate's threshold: the mapping's, 64 for a boolean node.
  #threshold(l) {
    return l.m?.threshold || 64;
  }
  // A lane's value as it is written, and as text.
  #written(l, v) {
    if (l.kind === 'bend') return v / 8192;
    if (l.kind === 'gate') return v >= this.#threshold(l);
    if (l.kind === 'value') return mappedOf(l.m, v);
    return v;
  }
  #text(l, v) {
    const w = this.#written(l, v);
    return typeof w === 'boolean' ? (w ? 'on' : 'off') : num(w);
  }
  // The raw value (0–127, the bend's -8192–8191) nearest to `x` written.
  #rawOf(l, x) {
    if (l.kind === 'bend') return clamp(Math.round(x * 8192), -8192, 8191);
    if (l.kind === 'gate') return x ? 127 : 0;
    if (l.kind === 'raw') return clamp(Math.round(x), 0, 127);
    let best = 0;
    for (let v = 1; v <= 127; v++) if (Math.abs(mappedOf(l.m, v) - x) < Math.abs(mappedOf(l.m, best) - x)) best = v;
    return best;
  }

  #addLane(value) {
    const select = this.$('.lanes');
    select.value = '';
    let key = value;
    if (value === 'other') {
      const c = Number(prompt('Controller number (0–119)', '1'));
      if (!Number.isInteger(c) || c < 0 || c > 119) return;
      key = String(c);
    }
    if (!key) return;
    this.#hidden.delete(key);
    this.#added.add(key);
    hiddenChoice.set(JSON.stringify([...this.#hidden]));
    addedChoice.set(JSON.stringify([...this.#added]));
    this.#paint();
  }

  #hideLane(key) {
    this.#hidden.add(key);
    this.#added.delete(key);
    hiddenChoice.set(JSON.stringify([...this.#hidden]));
    addedChoice.set(JSON.stringify([...this.#added]));
    const gone = new Set(this.#rawPoints(this.#laneOf(key) ?? { key }).map((p) => p.id));
    for (const id of gone) this.#selected.delete(id);
    this.#paint();
  }

  // The selected points, if they are all in one lane: [lane, points].
  #selectedPoints() {
    const ids = this.#selected;
    if (!ids.size) return null;
    for (const l of this.#lanes) {
      const pts = this.#rawPoints(l).filter((p) => ids.has(p.id));
      if (pts.length) return pts.length === ids.size ? [l, pts] : null;
    }
    return null;
  }

  #setValue(text) {
    const sel = this.#selectedPoints();
    if (!sel) return;
    const [l, pts] = sel;
    const s = String(text).trim().toLowerCase();
    let x;
    if (l.kind === 'gate') {
      if (['on', 'true', '1', 'yes'].includes(s)) x = true;
      else if (['off', 'false', '0', 'no'].includes(s)) x = false;
    } else if (s !== '' && Number.isFinite(Number(s))) {
      x = Number(s);
    }
    if (x === undefined) return this.#paint();
    const v = this.#rawOf(l, x);
    const set = pts.filter((p) => p.v !== v).map((p) => ({ id: p.id, v }));
    if (set.length) this.#edit({ set });
    else this.#paint();
  }

  // Points that change nothing (a gate's that leave it as it was), and a
  // recorded knob's run thinned to a staircase within THIN steps: of the
  // selected points, or of every lane.
  #simplify() {
    const ids = this.#selected;
    const remove = [];
    for (const l of this.#lanes) {
      const all = this.#rawPoints(l);
      const pts = ids.size ? all.filter((p) => ids.has(p.id)) : all;
      if (pts.length < 2) continue;
      const level = (v) => (l.kind === 'gate' ? this.#written(l, v) : v);
      // Unchanged values: each against the point before it in the lane.
      const keep = [];
      for (const p of pts) {
        const i = all.indexOf(p);
        if (i > 0 && level(all[i - 1].v) === level(p.v)) remove.push(p.id);
        else keep.push(p);
      }
      if (l.kind === 'gate' || keep.length < 3) continue;
      // Replay holds each value until the next point, so a thinned run is
      // a staircase: a point kept once it strays more than THIN steps from
      // the last one kept, and where the knob comes to rest (the last point,
      // or one followed by a pause).
      const tol = l.kind === 'bend' ? THIN * 64 : THIN;
      const kept = new Set([keep[0]]);
      let last = keep[0];
      for (let i = 1; i < keep.length; i++) {
        const p = keep[i];
        const next = keep[i + 1];
        if (Math.abs(p.v - last.v) > tol || !next || next.t - p.t > REST_MS) {
          kept.add(p);
          last = p;
        }
      }
      for (const p of keep) if (!kept.has(p)) remove.push(p.id);
    }
    if (!remove.length) return this.tesser?.toast?.('Nothing to simplify', 'info');
    for (const id of remove) this.#selected.delete(id);
    this.#edit({ remove });
    this.tesser?.toast?.(`${remove.length} point${remove.length > 1 ? 's' : ''} removed (Undo brings them back)`, 'info');
  }

  // Stops replay, then everything: the outputs and the rest values
  // (/midi/off), and the motors of the slots the mappings write.
  async #stopAll() {
    await this.#call('stop').catch(() => {});
    await this.#call('/midi/off').catch(() => {});
    await this.#call('/outputs/off').catch(() => {});
    const slots = new Set(this.#mappings.filter((m) => m.slot && m.path?.startsWith('/motors/')).map((m) => m.slot));
    for (const slot of slots) {
      const name = this.#nodes[slot - 1];
      if (name) await this.#call(`/peers/${name}/motors/stop`).catch(() => {});
    }
  }

  #create() {
    const names = new Set((this.#value.recordings ?? []).map((r) => r.name));
    let n = 1;
    while (names.has(`Recording ${n}`)) n++;
    const name = prompt('Name of the new recording', `Recording ${n}`);
    if (name) this.#call('new', name).catch(() => {});
  }

  #rename() {
    const from = this.#value.recording;
    if (!from) return;
    const to = prompt(`Rename “${from}” to`, from);
    if (to && to !== from) this.#call(`recordings/${from}/rename`, to).catch(() => {});
  }

  #remove() {
    const name = this.#value.recording;
    if (!name || !confirm(`Delete “${name}”?`)) return;
    this.#call(`recordings/${name}/delete`).then(() => this.#forget(this.#docOf(name)) && this.#show(), () => {});
  }

  // Edits: applied here at once, then sent in pieces under the request limit
  // (ids are stable, so the pieces needn't arrive together).
  async #edit(edit, snapshot = true) {
    if (!this.tesser || this.#disabled) return;
    if (this.#doc) return this.#setState(this.#doc.file.edited(this.#doc.state, edit));
    if (this.#value.playOnly) return;
    if (snapshot) this.#remember();
    this.#applyLocally(edit);
    this.#paint();
    for (const piece of this.#split(edit)) {
      try {
        await this.#call('edit', piece);
      } catch {
        return;
      }
    }
  }

  #remember() {
    const copy = (a) => a.map((x) => ({ ...x }));
    this.#undo.push({ notes: copy(this.#value.notes), bends: copy(this.#value.bends), ccs: copy(this.#value.ccs) });
    if (this.#undo.length > 30) this.#undo.shift();
  }

  #undoLast() {
    if (this.#doc) {
      if (!this.#doc.undo.length) return;
      this.#doc.state = this.#doc.undo.pop();
      return this.#show();
    }
    const last = this.#undo.pop();
    if (!last) return;
    // Everything replaced by what was: new ids, so the selection goes.
    this.#selected.clear();
    this.#edit(
      {
        remove: [...this.#value.notes, ...this.#value.bends, ...this.#value.ccs].map((x) => x.id),
        add: last.notes.map(({ t, d, n, v }) => ({ t, d, n, v })),
        addBends: last.bends.map(({ t, v }) => ({ t, v })),
        addCcs: last.ccs.map(({ t, c, v }) => ({ t, c, v })),
      },
      false,
    );
  }

  #applyLocally(edit) {
    const gone = new Set(edit.remove ?? []);
    let notes = this.#value.notes.filter((n) => !gone.has(n.id)).map((n) => ({ ...n }));
    let bends = this.#value.bends.filter((b) => !gone.has(b.id)).map((b) => ({ ...b }));
    let ccs = this.#value.ccs.filter((p) => !gone.has(p.id)).map((p) => ({ ...p }));
    for (const s of edit.set ?? []) {
      const x = notes.find((n) => n.id === s.id) ?? bends.find((b) => b.id === s.id) ?? ccs.find((p) => p.id === s.id);
      Object.assign(x ?? {}, s);
    }
    // Ids the controller will give; until then, none to select.
    for (const a of edit.add ?? []) notes.push({ id: -1, v: 100, ...a });
    for (const a of edit.addBends ?? []) bends.push({ id: -1, ...a });
    for (const a of edit.addCcs ?? []) ccs.push({ id: -1, ...a });
    notes = notes.sort((a, b) => a.t - b.t || a.n - b.n);
    bends = bends.sort((a, b) => a.t - b.t);
    ccs = ccs.sort((a, b) => a.t - b.t);
    this.#value = { ...this.#value, notes, bends, ccs };
  }

  *#split(edit) {
    if (JSON.stringify(edit).length <= MAX_BODY) {
      yield edit;
      return;
    }
    let piece = {};
    let size = 2;
    for (const key of ['remove', 'set', 'add', 'addBends', 'addCcs']) {
      for (const item of edit[key] ?? []) {
        const n = JSON.stringify(item).length + 1;
        if (size + n + key.length + 4 > MAX_BODY && Object.keys(piece).length) {
          yield piece;
          piece = {};
          size = 2;
        }
        (piece[key] ??= []).push(item);
        size += n + (piece[key].length === 1 ? key.length + 4 : 0);
      }
    }
    if (Object.keys(piece).length) yield piece;
  }

  #quantize() {
    if (!this.#grid) return;
    const ids = this.#selectedNotes().map((n) => n.id);
    if (this.#doc) {
      const notes = ids.length ? this.#selectedNotes() : this.#value.notes;
      const set = notes.map((n) => ({ id: n.id, t: this.#snap(n.t) })).filter((x, i) => x.t !== notes[i].t);
      if (set.length) this.#edit({ set });
      return;
    }
    this.#remember();
    this.#call('quantize', ids.length ? { grid: this.#grid, ids } : { grid: this.#grid }).catch(() => {});
  }

  #setVelocity(v) {
    if (!(v >= 1 && v <= 127)) return;
    this.#velocity = Math.round(v);
    const sel = this.#selectedNotes();
    if (sel.length) this.#edit({ set: sel.map((n) => ({ id: n.id, v: this.#velocity })) });
  }

  // Geometry.

  get #beatMs() {
    return 60000 / (this.#value.bpm || 120);
  }
  get #stepMs() {
    return this.#grid ? this.#grid * this.#beatMs : 0;
  }
  // Beats: along a file's tempo map, or at the recording's one tempo.
  #beatAt(ms) {
    return this.#doc ? this.#doc.file.beatAt(ms) : ms / this.#beatMs;
  }
  #msOfBeat(beat) {
    return this.#doc ? this.#doc.file.msOfBeat(beat) : beat * this.#beatMs;
  }
  #snap(ms, free, round = Math.round) {
    if (!this.#grid || free) return Math.max(0, Math.round(ms));
    return Math.max(0, Math.round(this.#msOfBeat(round(this.#beatAt(ms) / this.#grid) * this.#grid)));
  }
  get #notesH() {
    return (this.#range[1] - this.#range[0] + 1) * ROW;
  }
  get #height() {
    const last = this.#lanes[this.#lanes.length - 1];
    return last ? last.top + last.h : RULER + this.#notesH;
  }
  #y(n) {
    return RULER + (this.#range[1] - n) * ROW;
  }
  #pitchAt(y) {
    return clamp(this.#range[1] - Math.floor((y - RULER) / ROW), 0, 127);
  }
  // A lane's raw value at a height, and back: the bend (-8192–8191, the
  // centre in the middle), or a controller (0–127).
  #laneY(l, v) {
    if (l.kind === 'bend') return l.top + l.h / 2 - (v / 8192) * (l.h / 2 - 5);
    return l.top + l.h - 5 - (v / 127) * (l.h - 10);
  }
  #laneAt(l, y) {
    if (l.kind === 'bend') return clamp(Math.round(((l.top + l.h / 2 - y) / (l.h / 2 - 5)) * 8192), -8192, 8191);
    return clamp(Math.round(((l.top + l.h - 5 - y) / (l.h - 10)) * 127), 0, 127);
  }
  #laneRange(l) {
    return l.kind === 'bend' ? [-8192, 8191] : [0, 127];
  }
  #point(e) {
    const r = this.$('.main').getBoundingClientRect();
    return { x: e.clientX - r.left, y: e.clientY - r.top };
  }

  // The pitches shown: those used, and at least two octaves.
  #fit() {
    const ns = this.#value.notes;
    let lo = ns.length ? ns.reduce((m, n) => Math.min(m, n.n), 127) - 4 : 48;
    let hi = ns.length ? ns.reduce((m, n) => Math.max(m, n.n), 0) + 4 : 72;
    while (hi - lo < 24) {
      lo--;
      hi++;
    }
    this.#range = [clamp(lo, 0, 127), clamp(hi, 0, 127)];
  }

  #zoomBy(f, clientX) {
    const scroll = this.$('.scroll');
    const r = scroll.getBoundingClientRect();
    const at = clientX === undefined ? r.width / 2 : clientX - r.left;
    const ms = (scroll.scrollLeft + at) / this.#zoom;
    this.#zoom = clamp(this.#zoom * f, 0.005, 2);
    zoomChoice.set(String(this.#zoom));
    this.#paint();
    scroll.scrollLeft = ms * this.#zoom - at;
    this.#scrolled();
  }

  // Only what is on screen is drawn, and half a screen on each side.
  #scrolled() {
    const { scrollLeft: x, clientWidth: w } = this.$('.scroll');
    const [from, to] = this.#drawn;
    if ((x < from && from > 0) || x + w > to) this.#draw();
  }

  // Notes and points as drawn: with a drag's preview.
  #notes() {
    const p = this.#preview;
    return p ? this.#value.notes.map((n) => (p.has(n.id) ? { ...n, ...p.get(n.id) } : n)) : this.#value.notes;
  }
  // A lane's points, and as drawn (with a drag's preview).
  #rawPoints(l) {
    if (l.key === BEND) return this.#value.bends;
    const c = Number(l.key);
    return this.#value.ccs.filter((x) => x.c === c);
  }
  #points(l) {
    const p = this.#preview;
    const mine = this.#rawPoints(l);
    return p ? mine.map((x) => (p.has(x.id) ? { ...x, ...p.get(x.id) } : x)) : mine;
  }
  #selectedNotes() {
    return this.#value.notes.filter((n) => this.#selected.has(n.id));
  }

  // What is under a point, by coordinates: the drawing is rebuilt on each
  // change, so a double click's second click may land on a new element.
  #hit(x, y) {
    const z = this.#zoom;
    const length = this.#value.length ?? 0;
    if (this.#value.recording && y < RULER && Math.abs(x - length * z) <= 8) return { end: true };
    if (y >= RULER + this.#notesH) {
      const l = this.#laneAtY(y);
      if (!l) return null;
      const b = this.#points(l).findLast((p) => Math.hypot(p.t * z - x, this.#laneY(l, p.v) - y) <= 6);
      return b ? { id: b.id, lane: l } : null;
    }
    const n = this.#notes().findLast((q) => {
      const nx = q.t * z;
      const ny = this.#y(q.n);
      return x >= nx && x <= nx + Math.max(2, q.d * z) && y >= ny && y < ny + ROW;
    });
    if (!n) return null;
    const w = Math.max(2, n.d * z);
    return { id: n.id, edge: w > 10 && x > n.t * z + w - 6 };
  }

  // Pointer gestures.

  #down(e) {
    if (this.#disabled || (this.#value.playOnly && !this.#doc) || e.button !== 0) return;
    e.preventDefault(); // no text selected by a drag
    this.$('.roll').focus({ preventScroll: true });
    const { x, y } = this.#point(e);
    // Double clicks from the presses themselves: the drawing is rebuilt on
    // each press, and a shape gone from under the pointer gets no dblclick.
    const last = this.#last;
    this.#last = { x, y, at: e.timeStamp };
    if (last && e.timeStamp - last.at < 400 && Math.hypot(x - last.x, y - last.y) < 5) {
      this.#last = null;
      e.preventDefault();
      this.#double(e, x, y);
      return;
    }
    const target = this.#hit(x, y);
    const svg = this.$('.main');
    if (target?.end) {
      this.#drag = { kind: 'length', x, length: this.#value.length };
    } else if (target && target.id >= 0) {
      const id = target.id;
      const lane = target.lane;
      if (e.shiftKey) {
        this.#selected.has(id) ? this.#selected.delete(id) : this.#selected.add(id);
      } else if (!this.#selected.has(id)) {
        this.#selected = new Set([id]);
      }
      if (!this.#selected.has(id)) {
        this.#paint();
        return;
      }
      if (lane) {
        const points = this.#rawPoints(lane);
        const items = points.filter((b) => this.#selected.has(b.id));
        this.#drag = { kind: 'lane', lane, x, y, anchor: points.find((b) => b.id === id), items };
      } else {
        const items = this.#selectedNotes();
        this.#drag = { kind: target.edge ? 'resize' : 'move', x, y, anchor: this.#value.notes.find((n) => n.id === id), items };
      }
    } else {
      // Empty space: a selection rectangle.
      if (!e.shiftKey) this.#selected.clear();
      this.#drag = { kind: 'marquee', x, y, kept: new Set(this.#selected) };
      this.#marquee = { x0: x, y0: y, x1: x, y1: y };
    }
    svg.setPointerCapture(e.pointerId);
    this.#paint();
  }

  #move(e) {
    const d = this.#drag;
    if (!d) return;
    const { x, y } = this.#point(e);
    const dms = (x - d.x) / this.#zoom;
    const free = e.altKey;
    d.moved ||= Math.abs(x - d.x) > 2 || Math.abs(y - (d.y ?? y)) > 2;
    if (d.kind === 'length') {
      this.#preview = null;
      d.to = clamp(this.#snap(d.length + dms, free), 1, 14400000);
    } else if (d.kind === 'move') {
      const t = this.#snap(d.anchor.t + dms, free);
      const least = (k) => d.items.reduce((m, n) => Math.min(m, n[k]), Infinity);
      const dt = Math.max(t - d.anchor.t, -least('t'));
      const dn = clamp(Math.round((d.y - y) / ROW), -least('n'), 127 - d.items.reduce((m, n) => Math.max(m, n.n), 0));
      this.#preview = new Map(d.items.map((n) => [n.id, { t: n.t + dt, n: n.n + dn }]));
    } else if (d.kind === 'resize') {
      const end = this.#snap(d.anchor.t + d.anchor.d + dms, free);
      const dd = end - (d.anchor.t + d.anchor.d);
      const least = this.#stepMs && !free ? Math.round(this.#stepMs) : 1;
      this.#preview = new Map(d.items.map((n) => [n.id, { d: Math.max(least, n.d + dd) }]));
    } else if (d.kind === 'lane') {
      const t = this.#snap(d.anchor.t + dms, free);
      const minT = Math.min(...d.items.map((b) => b.t));
      const dt = Math.max(t - d.anchor.t, -minT);
      const dv = this.#laneAt(d.lane, y) - this.#laneAt(d.lane, d.y);
      const [lo, hi] = this.#laneRange(d.lane);
      this.#preview = new Map(d.items.map((b) => [b.id, { t: b.t + dt, v: clamp(b.v + dv, lo, hi) }]));
    } else if (d.kind === 'marquee') {
      this.#marquee = { ...this.#marquee, x1: x, y1: y };
      const [x0, x1] = [Math.min(this.#marquee.x0, x), Math.max(this.#marquee.x0, x)];
      const [y0, y1] = [Math.min(this.#marquee.y0, y), Math.max(this.#marquee.y0, y)];
      const sel = new Set(d.kept);
      for (const n of this.#value.notes) {
        const nx = n.t * this.#zoom;
        const ny = this.#y(n.n);
        if (nx < x1 && nx + Math.max(2, n.d * this.#zoom) > x0 && ny < y1 && ny + ROW > y0) sel.add(n.id);
      }
      for (const l of this.#lanes) {
        for (const b of this.#rawPoints(l)) {
          const bx = b.t * this.#zoom;
          const by = this.#laneY(l, b.v);
          if (bx >= x0 && bx <= x1 && by >= y0 && by <= y1) sel.add(b.id);
        }
      }
      this.#selected = sel;
    }
    this.#paint();
  }

  #up(e) {
    const d = this.#drag;
    if (!d) return;
    this.$('.main').releasePointerCapture?.(e.pointerId);
    this.#drag = null;
    this.#marquee = null;
    const preview = this.#preview;
    this.#preview = null;
    if (d.kind === 'length') {
      if (this.#doc) {
        if (d.to && d.to !== d.length) this.#setState({ ...this.#doc.state, length: d.to });
      } else if (d.to && d.to !== d.length) {
        this.#value = { ...this.#value, length: d.to };
        this.#set('length', d.to);
      }
    } else if (preview && d.moved) {
      const set = [];
      const all = new Map([...this.#value.notes, ...this.#value.bends, ...this.#value.ccs].map((x) => [x.id, x]));
      for (const [id, p] of preview) {
        const was = all.get(id);
        const changed = Object.fromEntries(Object.entries(p).filter(([k, v]) => was?.[k] !== v));
        if (Object.keys(changed).length) set.push({ id, ...changed });
      }
      if (set.length) this.#edit({ set });
    }
    this.#fit();
    this.#paint();
  }

  #cancel() {
    this.#drag = null;
    this.#marquee = null;
    this.#preview = null;
    this.#paint();
  }

  #double(e, x, y) {
    const target = this.#hit(x, y);
    if (target?.end) return;
    if (target) {
      const id = target.id;
      if (id < 0) return; // not yet given by the controller
      this.#selected.delete(id);
      this.#edit({ remove: [id] });
      return;
    }
    const s = this.#stepMs;
    const t = this.#snap(x / this.#zoom, e.altKey, (k) => Math.floor(k + 1e-6));
    const l = this.#laneAtY(y);
    if (l) {
      const v = this.#laneAt(l, y);
      this.#edit(l.key === BEND ? { addBends: [{ t: Math.round(t), v }] } : { addCcs: [{ t: Math.round(t), c: Number(l.key), v }] });
    } else if (y >= RULER && y < RULER + this.#notesH) {
      const d = Math.round(s || this.#beatMs / 2);
      this.#edit({ add: [{ t: Math.round(t), d, n: this.#pitchAt(y), v: this.#velocity }] });
    }
  }

  // Keys, while the roll has the focus.
  #key(e) {
    if (this.#disabled) return;
    const mod = e.ctrlKey || e.metaKey;
    if (mod && e.key.toLowerCase() === 'z') {
      e.preventDefault();
      this.#undoLast();
    } else if (mod && e.key.toLowerCase() === 'a') {
      e.preventDefault();
      this.#selected = new Set(this.#value.notes.map((n) => n.id));
      this.#paint();
    } else if (e.key === 'Escape') {
      this.#selected.clear();
      this.#paint();
    } else if ((e.key === 'Delete' || e.key === 'Backspace') && this.#selected.size) {
      e.preventDefault();
      const ids = [...this.#selected];
      this.#selected.clear();
      this.#edit({ remove: ids });
    } else if (e.key.startsWith('Arrow') && this.#selected.size) {
      e.preventDefault();
      const notes = this.#selectedNotes();
      if (!notes.length) return;
      const step = Math.round(this.#stepMs || 10);
      let dt = 0;
      let dn = 0;
      if (e.key === 'ArrowLeft') dt = -notes.reduce((m, n) => Math.min(m, n.t), step);
      if (e.key === 'ArrowRight') dt = step;
      if (e.key === 'ArrowUp') dn = e.shiftKey ? 12 : 1;
      if (e.key === 'ArrowDown') dn = e.shiftKey ? -12 : -1;
      if (notes.some((n) => n.n + dn < 0 || n.n + dn > 127)) return;
      this.#edit({ set: notes.map((n) => ({ id: n.id, t: n.t + dt, n: n.n + dn })) });
    }
  }

  // The playhead: the announced position, run on this browser's clock.
  #tick() {
    this.#raf = requestAnimationFrame(() => this.#tick());
    const head = this.shadowRoot.querySelector('.head');
    const pos = this.#position();
    if (head) {
      const x = pos * this.#zoom;
      head.setAttribute('x1', x);
      head.setAttribute('x2', x);
    }
    const v = this.#value;
    this.$('.pos').textContent = `${time(pos)} / ${time(v.length ?? 0)}${v.state && v.state !== 'stopped' ? ` · ${v.state}` : ''}`;
  }

  #position() {
    const v = this.#doc ? this.#live : this.#value; // what plays is the saved one
    if (v.state !== 'playing' && v.state !== 'recording') return v.state === 'armed' ? 0 : this.#base.pos;
    let pos = this.#base.pos + (performance.now() - this.#base.at);
    const takes = v.state === 'recording' && !v.overdub;
    if (!takes && v.length > 0) pos = v.loop ? pos % v.length : Math.min(pos, v.length);
    return pos;
  }

  // Drawing.

  #paint() {
    const v = this.#value;
    const $ = this.$;
    const off = this.#disabled;
    const names = (v.recordings ?? []).map((r) => r.name);
    const clip = $('.clip');
    const options = ['', ...names];
    if (v.recording && !names.includes(v.recording)) options.push(v.recording); // a take, not yet a file
    if (clip.options.length !== options.length || [...clip.options].some((o, i) => o.value !== options[i])) {
      clip.innerHTML = '';
      for (const n of options) clip.append(new Option(n || '(none)', n));
    }
    clip.value = v.recording ?? '';
    const recording = v.state === 'recording' || v.state === 'armed';
    const has = !!v.recording;
    for (const s of ['.clip', '.new', '.rec', '.stop', '.loop', '.overdub', '.all']) $(s).disabled = off;
    for (const s of ['.rename', '.delete', '.play']) $(s).disabled = off || !has || recording;
    // A long recording is edited here once its file is read; its tempo map
    // and metre stay the file's.
    const long = !!v.playOnly && !this.#doc;
    for (const s of ['.vel', '.quantize', '.undo']) $(s).disabled = off || !has || recording || long;
    for (const s of ['.bpm', '.beats']) {
      $(s).disabled = off || !has || recording || long || !!this.#doc;
      $(s).title = this.#doc ? "The file's own, which keeps its tempo changes: change it in the program it comes from" : '';
    }
    $('.quantize').disabled ||= !this.#grid;
    $('.undo').disabled ||= !(this.#doc?.undo ?? this.#undo).length;
    this.#paintFile();
    const rec = $('.rec');
    rec.classList.toggle('on', recording);
    rec.classList.toggle('armed', v.state === 'armed');
    $('.play').setAttribute('aria-pressed', String(v.state === 'playing'));
    $('.loop').setAttribute('aria-pressed', String(!!v.loop));
    $('.overdub').setAttribute('aria-pressed', String(!!v.overdub));
    const active = this.shadowRoot.activeElement;
    if (active !== $('.bpm')) $('.bpm').value = v.bpm ? String(+(+v.bpm).toFixed(2)) : '';
    if (active !== $('.beats')) $('.beats').value = v.beats ?? '';
    if (active !== $('.vel')) {
      const sel = this.#selectedNotes();
      $('.vel').value = String(sel.length && sel.every((n) => n.v === sel[0].v) ? sel[0].v : this.#velocity);
    }
    // Lanes to add: those hidden, the bend if not shown, any other controller.
    const shown = new Set(this.#layout().map((l) => l.key));
    const hidden = [...new Set([BEND, ...v.ccs.map((p) => String(p.c)), ...this.#mappings.filter((m) => m.path).map((m) => String(m.cc)), ...this.#hidden])]
      .filter((k) => !shown.has(k))
      .sort((a, b) => (a === BEND ? -1 : b === BEND ? 1 : a - b));
    const name = (k) => {
      if (k === BEND) return 'Pitch bend';
      const m = this.#mappings.find((x) => x.cc === Number(k) && x.path);
      return m ? `CC ${k} · ${this.#slotName(m.slot)} ${m.path}` : `CC ${k}`;
    };
    const lanes = [['', 'Add lane…'], ...hidden.map((k) => [k, name(k)]), ['other', 'Other controller…']];
    const select = $('.lanes');
    if (select.options.length !== lanes.length || lanes.some(([val, text], i) => select.options[i].value !== val || select.options[i].text !== text)) {
      select.innerHTML = '';
      for (const [val, text] of lanes) select.append(new Option(text, val));
    }
    select.value = '';
    select.disabled = off || !has || long;
    // The selected points' value, in their lane's terms.
    const sel = this.#selectedPoints();
    const val = $('.val');
    val.disabled = off || !has || !sel;
    if (active !== val) {
      const texts = sel ? new Set(sel[1].map((p) => this.#text(sel[0], p.v))) : new Set();
      val.value = texts.size === 1 ? [...texts][0] : '';
      val.placeholder = sel ? (sel[0].kind === 'gate' ? 'on / off' : 'mixed') : '–';
    }
    $('.simplify').disabled = off || !has || recording || !(v.ccs.length || v.bends.length);
    this.#draw();
  }

  #draw() {
    const v = this.#value;
    const notes = this.#notes();
    const z = this.#zoom;
    const length = this.#drag?.kind === 'length' && this.#drag.to ? this.#drag.to : v.length ?? 0;
    const last = notes.reduce((m, n) => Math.max(m, n.t + n.d), Math.max(length, this.#position()));
    const end = Math.max(last, v.bends.at(-1)?.t ?? 0, v.ccs.at(-1)?.t ?? 0);
    const scroll = this.$('.scroll');
    const screen = scroll.clientWidth || 600;
    const view = screen / z;
    const width = Math.ceil(Math.max(end + 2 * this.#beatMs, view) * z);
    const [x0, x1] = (this.#drawn = [scroll.scrollLeft - screen / 2, scroll.scrollLeft + 1.5 * screen]);
    const seen = (from, to) => to * z >= x0 && from * z <= x1; // ms
    const height = this.#height;
    const [lo, hi] = this.#range;
    const out = [];

    // Rows, then the grid.
    for (let n = lo; n <= hi; n++) {
      if (BLACK.has(n % 12)) out.push(`<rect class="blackrow" x="0" y="${this.#y(n)}" width="${width}" height="${ROW}"/>`);
    }
    out.push(`<rect class="ruler" x="0" y="0" width="${width}" height="${RULER}"/>`);
    for (const l of this.#lanes) out.push(`<rect class="lane" x="0" y="${l.top}" width="${width}" height="${l.h}"/>`);
    const beat = this.#beatMs;
    const beats = v.beats || 4;
    const beatPx = beat * z;
    const barEvery = Math.max(1, Math.ceil(28 / (beatPx * beats))); // labels at least 28 px apart
    const sub = this.#stepMs * z >= 6 ? this.#stepMs : 0;
    const until = Math.min(width, x1) / z;
    for (let i = Math.max(0, Math.floor(this.#beatAt(Math.max(0, x0 / z)) + 1e-6)), t; (t = this.#msOfBeat(i)) <= until; i++) {
      const x = t * z;
      const bar = i % beats === 0;
      if (bar || beatPx >= 5) {
        out.push(`<line class="${bar ? 'barline' : 'beat'}" x1="${x}" y1="${RULER}" x2="${x}" y2="${height}"/>`);
      }
      if (bar && (i / beats) % barEvery === 0) out.push(`<text x="${x + 3}" y="13">${i / beats + 1}</text>`);
      if (sub && sub < beat) {
        for (let k = 1; k * this.#grid < 1 - 1e-6; k++) {
          const s = this.#msOfBeat(i + k * this.#grid) * z;
          out.push(`<line class="sub" x1="${s}" y1="${RULER}" x2="${s}" y2="${RULER + this.#notesH}"/>`);
        }
      }
    }
    // Each lane's middle (the bend's centre, a centred mapping's 64), or a
    // gate's threshold.
    for (const l of this.#lanes) {
      const mid = l.kind === 'bend' ? 0 : l.kind === 'value' && l.m.centred ? 64 : null;
      if (mid !== null) out.push(`<line class="centre" x1="0" y1="${this.#laneY(l, mid)}" x2="${width}" y2="${this.#laneY(l, mid)}"/>`);
      if (l.kind === 'gate') {
        const y = this.#laneY(l, this.#threshold(l) - 0.5);
        out.push(`<line class="thr" x1="0" y1="${y}" x2="${width}" y2="${y}"><title>On from ${this.#threshold(l)}</title></line>`);
      }
    }
    // Past the length: shaded.
    if (length > 0) out.push(`<rect class="past" x="${length * z}" y="${RULER}" width="${Math.max(0, width - length * z)}" height="${height - RULER}"/>`);

    // Notes.
    for (const n of notes) {
      if (!seen(n.t, n.t + n.d)) continue;
      const o = this.#outputs[n.n] ?? 0;
      const fill = o ? COLORS[((o >= 10 ? o % 10 : o) - 1) % COLORS.length] : '#9aa1ab';  // 10 × slot + output: its output's
      const cls = `note${this.#selected.has(n.id) ? ' sel' : ''}${n.t >= length && length ? ' out' : ''}`;
      const opacity = 0.45 + (0.55 * n.v) / 127;
      out.push(
        `<rect class="${cls}" data-id="${n.id}" data-kind="n" x="${n.t * z}" y="${this.#y(n.n) + 0.5}" width="${Math.max(2, n.d * z)}" height="${ROW - 1}" rx="1.5" fill="${fill}" fill-opacity="${opacity.toFixed(2)}"><title>${noteName(n.n)} · ${time(n.t)} · ${Math.round(n.d)} ms · velocity ${n.v}${o ? ` · output ${o}` : ''}</title></rect>`,
      );
    }

    // The lanes: each value held until the next point; before the first, the
    // bend's centre, or a controller's first value (as replay plays it).
    for (const l of this.#lanes) out.push(...this.#drawLane(l, width, length));

    // The length, its handle, and the playhead.
    if (v.recording) {
      const x = length * z;
      out.push(`<line class="endline" x1="${x}" y1="0" x2="${x}" y2="${height}"/>`);
      out.push(`<path class="end" data-end="" d="M${x} ${RULER} l-8 -${RULER - 4} h16 z"><title>The end: ${time(length)}</title></path>`);
    }
    out.push(`<line class="head" x1="0" y1="0" x2="0" y2="${height}"/>`);
    if (this.#marquee) {
      const m = this.#marquee;
      out.push(`<rect class="marquee" x="${Math.min(m.x0, m.x1)}" y="${Math.min(m.y0, m.y1)}" width="${Math.abs(m.x1 - m.x0)}" height="${Math.abs(m.y1 - m.y0)}"/>`);
    }
    const main = this.$('.main');
    main.setAttribute('width', width);
    main.setAttribute('height', height);
    main.innerHTML = out.join('');

    // The pitch column.
    const keys = [];
    for (let n = lo; n <= hi; n++) {
      const y = this.#y(n);
      if (BLACK.has(n % 12)) keys.push(`<rect class="blackrow" x="0" y="${y}" width="${KEYS}" height="${ROW}"/>`);
      if (n % 12 === 0) keys.push(`<text x="3" y="${y + ROW - 1.5}">${noteName(n)}</text>`);
    }
    // Each lane's name: its group (the controller and the object it
    // writes) over its first lane, what it writes, the range, and × to hide it.
    for (const l of this.#lanes) {
      const range =
        l.kind === 'bend' ? '−1 – 1' : l.kind === 'gate' ? `on from ${this.#threshold(l)}` : l.kind === 'raw' ? '0 – 127'
          : `${num(mappedOf(l.m, 0))} – ${num(mappedOf(l.m, 127))}${l.m.centred ? ', centred' : ''}`;
      let y = l.top + 9;
      keys.push(`<line class="sep" x1="0" y1="${l.top - 0.5}" x2="${KEYS}" y2="${l.top - 0.5}"/>`);
      if (l.first && l.group) {
        keys.push(`<text class="grp" x="3" y="${y}"><title>${esc(l.group)}</title>${esc(cut(l.group, 20))}</text>`);
        y += 9;
      }
      const all = l.ms?.length > 1 ? l.ms.map((m) => `${this.#slotName(m.slot)} ${m.path}`).join(', ') : l.m ? `${this.#slotName(l.m.slot)} ${l.m.path}` : l.name;
      keys.push(`<text x="3" y="${y}"><title>${esc(all)}</title>${esc(cut(l.name, 21))}</text>`);
      if (y + 9 <= l.top + l.h - 2) keys.push(`<text class="axis" x="3" y="${y + 9}">${esc(range)}</text>`);
      keys.push(`<text class="x" data-hide="${esc(l.key)}" x="${KEYS - 10}" y="${l.top + 10}"><title>Hide this lane</title>×</text>`);
    }
    const k = this.$('.keys');
    k.setAttribute('height', height);
    k.innerHTML = keys.join('');
    this.#tickHead();
  }

  // A lane's drawing: its line and points, a gate's on spans, a target's
  // travel, and where a loop jumps back.
  #drawLane(l, width, length) {
    const out = [];
    const z = this.#zoom;
    const points = this.#points(l);
    if (!points.length) return out;
    const bend = l.kind === 'bend';
    const start = bend ? 0 : points[0].v;
    if (l.kind === 'gate') {
      // The spans the gate is on.
      const thr = this.#threshold(l);
      let from = start >= thr ? 0 : null;
      for (const b of points) {
        if (b.v >= thr && from === null) from = b.t;
        if (b.v < thr && from !== null) {
          out.push(`<rect class="on" x="${from * z}" y="${l.top + 2}" width="${(b.t - from) * z}" height="${l.h - 4}"/>`);
          from = null;
        }
      }
      if (from !== null) out.push(`<rect class="on" x="${from * z}" y="${l.top + 2}" width="${Math.max(0, width - from * z)}" height="${l.h - 4}"/>`);
    }
    // From the value held where the drawing starts, to its end.
    const [x0, x1] = [Math.max(0, this.#drawn[0]), Math.min(width, this.#drawn[1])];
    const before = points.findLast((b) => b.t * z < x0);
    const seen = points.filter((b) => b.t * z >= x0 && b.t * z <= x1);
    let d = `M${x0} ${this.#laneY(l, before?.v ?? start)}`;
    for (const b of seen) d += ` H${b.t * z} V${this.#laneY(l, b.v)}`;
    d += ` H${x1}`;
    out.push(`<path class="bendline" d="${d}"/>`);
    out.push(...this.#drawTravel(l, points, length));
    // A loop's next pass starts at the first value: where the last differs,
    // the end shows the jump back.
    const inside = points.filter((b) => b.t < length);
    if (length > 0 && inside.length) {
      const first = bend && inside[0].t > 0 ? 0 : inside[0].v;
      const last = inside[inside.length - 1].v;
      if (this.#text(l, first) !== this.#text(l, last)) {
        const loop = !!this.#value.loop;
        out.push(
          `<text class="wrapmark${loop ? ' loop' : ''}" x="${length * z - 13}" y="${l.top + 12}">↺<title>${loop ? 'On a loop, the' : 'If looped, the'} next pass starts at ${this.#text(l, first)}: from ${this.#text(l, last)}, a jump back at the end</title></text>`,
        );
      }
    }
    for (const b of seen) {
      const raw = bend ? '' : l.kind === 'raw' ? '' : ` (${b.v})`;
      out.push(
        `<circle class="point${this.#selected.has(b.id) ? ' sel' : ''}" data-id="${b.id}" data-kind="b" cx="${b.t * z}" cy="${this.#laneY(l, b.v)}" r="4"><title>${time(b.t)} · ${this.#text(l, b.v)}${raw}</title></circle>`,
      );
    }
    return out;
  }

  // A motor's target lane (a mapping onto .../target): each change's travel,
  // as the master's mirror of its controller gives the motor's settings.
  // Its speed is the least of moveSpeed, limit, and the step generator's
  // maxSpeed (µsteps/s, through microsteps, stepsPerTurn and ratio); its
  // acceleration brakes too (0: as fast as it goes); targets are clamped to
  // its travel window. A change mid-move goes on from the motor's speed.
  // Red where the next change comes before the motor arrives. A few ms off
  // (whole µsteps/s, the first pulse, ~30 queued pulses before a retarget).
  #drawTravel(l, points, length) {
    const m = l.m;
    if (l.kind !== 'value' || !m.path.endsWith('/target') || !length) return [];
    const base = m.path.slice(0, -'/target'.length);
    const get = (p) => {
      const x = this.#read(m.slot, `${base}/${p}`);
      return typeof x === 'number' ? x : undefined;
    };
    const rpm = get('moveSpeed');
    const acc = get('acceleration');
    if (rpm === undefined || acc === undefined) return [];
    const caps = [rpm, get('limit') || Infinity];
    const [steps, micro, ratio, max] = [get('mechanics/stepsPerTurn'), get('microsteps'), get('mechanics/ratio'), get('settings/maxSpeed')];
    if (steps && micro && ratio && max) caps.push((max / (steps * micro)) * 60 * ratio);
    const speed = Math.min(...caps);
    if (!(speed > 0)) return [];
    const lo = get('mechanics/travelMin') ?? -Infinity;
    const hi = get('mechanics/travelMax') ?? Infinity;
    const deg = (v) => clamp(mappedOf(m, v), lo, hi);
    const inside = points.filter((b) => b.t < length);
    if (!inside.length) return [];
    // The changes: from the last value at a loop's start, then each point.
    const changes = [];
    const loop = !!this.#value.loop;
    let prev = loop ? deg(inside[inside.length - 1].v) : deg(inside[0].v);
    if (inside[0].t > 0 && loop) changes.push({ t: 0, to: deg(inside[0].v) });
    if (inside[0].t > 0) prev = deg(inside[0].v);
    for (const b of inside) {
      const to = deg(b.v);
      if (to !== prev || (changes.length && b.t === 0)) changes.push({ t: b.t, to });
      prev = to;
    }
    const vmax = speed * 6;
    const a = acc > 0 ? acc * 6 : 1e9;
    const z = this.#zoom;
    const out = [];
    // The motor: at rest where the pass starts, then each change's plan.
    let at = { p: loop ? deg(inside[inside.length - 1].v) : deg(inside[0].v), v: 0 };
    let since = 0;
    let segs = [];
    changes.forEach((c, i) => {
      at = along(at.p, at.v, segs, (c.t - since) / 1000);
      since = c.t;
      const from = at.p;
      segs = plan(at.p, at.v, c.to, vmax, a);
      const ms = segs.reduce((t, g) => t + g.t, 0) * 1000;
      if (!(ms > 0)) return;
      const next = i + 1 < changes.length ? changes[i + 1].t : loop ? length + (changes[0]?.t ?? 0) : Infinity;
      const late = c.t + ms > next;
      const tip = `${num(from)} → ${num(c.to)}: about ${(ms / 1000).toFixed(2)} s at ${num(speed)} rpm, ${acc > 0 ? `${num(acc)} rpm/s` : 'acceleration as fast as it goes'}${late ? '; the next change comes first, so the motor turns to it before arriving' : ''}`;
      out.push(
        `<rect class="travel${late ? ' late' : ''}" x="${c.t * z}" y="${l.top + l.h - 4}" width="${Math.max(1.5, ms * z)}" height="3"><title>${esc(tip)}</title></rect>`,
      );
    });
    return out;
  }

  #tickHead() {
    const head = this.shadowRoot.querySelector('.head');
    if (!head) return;
    const x = this.#position() * this.#zoom;
    head.setAttribute('x1', x);
    head.setAttribute('x2', x);
  }
}

if (!customElements.get('x-recorder')) customElements.define('x-recorder', Recorder);
