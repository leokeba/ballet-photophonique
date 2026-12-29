// End to end (docs/DESIGN.md section 10): a recording too long for the
// controller's memory, edited in x-recorder and saved to its file. As
// e2e_recorder.mjs, with recordings "E2E long" and "E2E other", on keys
// that map to no output.
//
//   node test/recorder/e2e_long.mjs http://127.0.0.1:8131 'http://127.0.0.1:8131/?api=/api&ws=' shot.png [notes]
import { createRequire } from 'node:module';

const tesserui = process.env.TESSERUI_DIR ?? new URL('../../../TesserUI', import.meta.url).pathname;
const { chromium } = createRequire(`${tesserui}/web/package.json`)('@playwright/test');
const [node, pageUrl, shot, count = '3000'] = process.argv.slice(2);
const NOTES = Number(count);
let failures = 0;
const check = (ok, what, extra = '') => {
  console.log(`${ok ? 'PASS' : 'FAIL'} ${what}${ok ? '' : ` ${extra}`}`);
  if (!ok) failures++;
};
const api = async (p, v) => (await fetch(`${node}/api${p}`, v === undefined ? {} : { method: 'PUT', body: JSON.stringify(v) })).json();
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const until = async (fn, ms = 15000) => {
  for (const end = Date.now() + ms; ; await sleep(150)) {
    const v = await fn();
    if (v || Date.now() > end) return v;
  }
};
const text = (s) => [...s].map((c) => c.charCodeAt(0));
const vlq = (v) => {
  const b = [v & 127];
  while ((v >>= 7)) b.unshift((v & 127) | 128);
  return b;
};
const chunk = (id, b) => [...text(id), ...[24, 16, 8, 0].map((s) => (b.length >>> s) & 255), ...b];
// 1/8 notes at 120, then at 60 from the 9th beat; a name and a program.
const file = (vel) => {
  const s = [0, 0xff, 3, 6, ...text('melody'), 0, 0xc2, 7];
  for (let i = 0; i < NOTES; i++) s.push(...(i ? [120] : [0]), 0x92, 50 + (i % 8), vel, 120, 50 + (i % 8), 0);
  const tempo = [0, 0xff, 0x51, 3, 0x07, 0xa1, 0x20, ...vlq(8 * 480), 0xff, 0x51, 3, 0x0f, 0x42, 0x40, 0, 0xff, 0x2f, 0];
  return Uint8Array.from([...chunk('MThd', [0, 1, 0, 2, 1, 0xe0]), ...chunk('MTrk', tempo), ...chunk('MTrk', [...s, 0, 0xff, 0x2f, 0])]);
};
const put = (name, bytes) => fetch(`${node}/api/recorder/upload?filename=${encodeURIComponent(name)}.mid`, { method: 'PUT', body: bytes });
const there = async () => new Uint8Array(await (await fetch(`${node}/api/recorder/recordings/E2E%20long/content`)).arrayBuffer());

for (const n of ['E2E long', 'E2E other', 'E2E moved']) await api(`/recorder/recordings/${encodeURIComponent(n)}/delete`, null);
const old = { loop: await api('/recorder/loop'), recording: await api('/recorder/recording') };
await api('/recorder/loop', false);
await put('E2E long', file(90));
await api('/recorder/recording', 'E2E long');
check((await api('/recorder/playOnly')) === true, 'the file is too long for the memory');

const browser = await chromium.launch();
const page = await browser.newPage({ viewport: { width: 1400, height: 1000 } });
page.on('pageerror', (e) => check(false, 'no page error', e.message));
let asked = [];
let answer = true;
page.on('dialog', (d) => {
  asked.push(d.message());
  if (d.type() === 'prompt') return d.accept('E2E moved');
  return answer ? d.accept() : d.dismiss();
});
await page.addInitScript(() => {
  localStorage.setItem('x-recorder:zoom', '0.15');
  localStorage.setItem('x-recorder:grid', '0.5');
});
await page.goto(pageUrl);
await page.getByText('Record', { exact: true }).first().click();
const rec = page.locator('x-recorder');
await rec.waitFor();
const value = (f) => rec.evaluate((e, f) => new Function('v', `return ${f}`)(e.value), f);
const status = () => rec.locator('.filetext').textContent();
const saveable = () => rec.locator('.save').isEnabled();
check(await until(async () => (await value('v.notes.length')) === NOTES), 'its notes are read from the file', await status());
await page.screenshot({ path: shot, fullPage: true });

const main = rec.locator('svg.main');
// Below the cards of a controller with mappings, the roll may be off screen.
const inView = () => main.evaluate((e) => e.scrollIntoView({ block: 'center', inline: 'nearest' }));
await inView();
const drawn = () => main.locator('.note').count();
check((await drawn()) > 5 && (await drawn()) < 200, 'only those on screen are drawn', String(await drawn()));
await rec.locator('.scroll').evaluate((e) => (e.scrollLeft = e.scrollWidth));
check(await until(() => rec.evaluate((e) => {
  const last = e.value.notes.at(-1).id;
  return !!e.shadowRoot.querySelector(`.note[data-id="${last}"]`);
})), 'and the last ones once scrolled to');
await rec.locator('.scroll').evaluate((e) => (e.scrollLeft = 0));
await until(() => rec.evaluate((e) => !!e.shadowRoot.querySelector(`.note[data-id="${e.value.notes[0].id}"]`)));
check(!(await saveable()), 'nothing to save yet');

// Edits: this page's only.
const spot = async (id) => {
  const r = await main.locator(`.note[data-id="${id}"]`).boundingBox();
  return { x: r.x + r.width / 3, y: r.y + r.height / 2 };
};
const Z = 0.15;
const base = await there();
let id = await value('v.notes[2].id'); // at 500 ms, 125 long
let p = await spot(id);
await page.mouse.move(p.x, p.y);
await page.mouse.down();
await page.mouse.move(p.x + 60 * Z, p.y - 5, { steps: 3 });
await page.mouse.move(p.x + 250 * Z, p.y - 36, { steps: 5 });
await page.mouse.up();
let n = await value(`v.notes.find((n) => n.id === ${id})`);
check(n.t === 750 && n.n === 56 && n.ch === 2, 'a drag moves a note', JSON.stringify(n));
check((await saveable()) && /Not saved/.test(await status()), 'it is said not saved', await status());
await sleep(500);
check((await there()).join() === base.join(), 'and the controller has the file it had');
await rec.locator('.roll').focus();
await page.keyboard.press('ControlOrMeta+z');
check((await value(`v.notes.find((n) => n.id === ${id}).t`)) === 500 && !(await saveable()), 'undone, there is nothing to save');

p = await spot(id);
await page.mouse.click(p.x, p.y);
await page.keyboard.press('Delete');
check((await value('v.notes.length')) === NOTES - 1, 'Delete removes a note');
// Past the tempo change, the grid is the file's: a beat is a second.
await rec.locator('.scroll').evaluate((e) => (e.scrollLeft = 500));
await sleep(200);
await inView();
const r = await main.boundingBox();
const row = await main.locator('.note').first().boundingBox();
await sleep(500);
await page.mouse.dblclick(r.x + 5650 * Z, row.y + row.height / 2);
n = await value(`v.notes.find((n) => n.id > ${NOTES * 2 - 1} || ![125, 250].includes(n.d))`);
const added = await value('v.notes.filter((n) => n.t === 5500 && n.v === 100)');
check(added.length === 1, 'a double click adds one on the grid of the tempo map', JSON.stringify([n, added]));

// It survives leaving the page's Record tab.
await page.getByText('Outputs', { exact: true }).first().click();
await until(async () => (await rec.count()) === 0);
await page.getByText('Record', { exact: true }).first().click();
await rec.waitFor();
check(await until(async () => (await value('v.notes.length')) === NOTES && (await saveable())), 'unsaved changes are there after another page');

// Saved, while it plays: asked first.
await rec.locator('.play').click();
await until(async () => (await value('v.state')) === 'playing');
answer = false;
await rec.locator('.save').click();
await until(async () => asked.length > 0);
check(/stops/.test(asked[0] ?? '') && (await api('/recorder/state')) === 'playing', 'saving asks before it stops the replay', asked.join());
answer = true;
await rec.locator('.save').click();
check(await until(async () => !(await saveable()) && !/Saving/.test(await status())), 'Save saves', await status());
check((await api('/recorder/state')) === 'stopped' && (await api('/recorder/contents')).startsWith(`${NOTES} note`), 'the controller has it', await api('/recorder/contents'));
const saved = String.fromCharCode(...(await there()).slice(0, 200));
check(saved.includes('melody') && saved.includes('\xff\x51\x03\x0f\x42\x40') && saved.includes('\xc2\x07'), 'its name, tempo map and program kept');
await sleep(800);
check((await value('v.notes.length')) === NOTES, 'the page shows it still');

// Replaced meanwhile by another: shown, when nothing is unsaved here.
await put('E2E long', file(33));
check(await until(() => value('v.notes.length > 0 && v.notes.every((n) => n.v === 33)')), "another's file is read again");
// With changes here, they are kept, and Save asks.
await rec.locator('.roll').focus();
await page.keyboard.press('ControlOrMeta+a');
await rec.locator('.vel').fill('77');
await rec.locator('.vel').press('Enter');
check(await value('v.notes.every((n) => n.v === 77)'), 'the velocity of every note');
await put('E2E long', file(44));
check(await until(async () => /Changed on the controller/.test(await status())), "a change on both sides is said", await status());
check(await value('v.notes.every((n) => n.v === 77)'), 'with the changes here kept');
asked = [];
answer = false;
await rec.locator('.save').click();
await until(async () => asked.length > 0);
await sleep(300);
check(/changed on the controller/.test(asked[0] ?? '') && (await there()).includes(44), 'Save asks before it replaces it', asked.join());
answer = true;
await rec.locator('.discard').click();
check(await until(() => value('v.notes.every((n) => n.v === 44)')), 'Discard shows the one there');

// Quantize, the length, and a download.
await rec.locator('select.grid').selectOption('1');
await rec.locator('.quantize').click();
check(await value('v.notes.every((n) => n.t <= 4000 ? n.t % 500 === 0 : n.t % 1000 === 0)'), 'Quantize follows the tempo map');
const download = page.waitForEvent('download');
await rec.locator('.export').click();
check((await download).suggestedFilename() === 'E2E long.mid', 'Download keeps this copy');
await rec.locator('.discard').click();

// Renamed with changes, it keeps them; another recording is live as ever.
await rec.locator('.roll').focus();
await page.keyboard.press('ControlOrMeta+a');
await page.keyboard.press('ArrowUp');
await rec.locator('.rename').click();
check(await until(async () => (await value('v.recording')) === 'E2E moved' && (await saveable()) && (await value('v.notes[0].n')) === 51), 'renamed, it keeps its changes', await status());
await api('/recorder/new', 'E2E other');
check(await until(async () => (await value('v.recording')) === 'E2E other' && !(await rec.locator('.file').isVisible())), 'a short recording has no Save');
await api('/recorder/edit', { add: [{ t: 0, d: 200, n: 50 }] });
check(await until(async () => (await value('v.notes.length')) === 1), 'and is edited live');
await api('/recorder/recording', 'E2E moved');
check(await until(async () => (await saveable()) && (await value('v.notes[0].n')) === 51), 'the long one has its changes, back to it');

// Short enough once cut, it is saved, then edited live.
await rec.evaluate((e) => { const s = e.shadowRoot; s.querySelector('.zout').click(); });
await rec.locator('.roll').focus();
await page.keyboard.press('ControlOrMeta+a');
await page.keyboard.press('Delete');
await rec.locator('.save').click();
check(await until(async () => (await api('/recorder/playOnly')) === false && !(await rec.locator('.file').isVisible())), 'cut short and saved, it is a recording like another');

await browser.close();
for (const name of ['E2E long', 'E2E other', 'E2E moved']) await api(`/recorder/recordings/${encodeURIComponent(name)}/delete`, null);
await api('/recorder/loop', old.loop);
if (old.recording) await api('/recorder/recording', old.recording);
console.log(failures ? `${failures} failed` : 'all passed');
process.exit(failures ? 1 : 0);
