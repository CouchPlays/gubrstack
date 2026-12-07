// Headless run of build/gubrstack.gba on the site's own GBA core (core/libretro/pkg/mgba-gba, the
// module the web app ships), scripted through a whole game: title, a tall tower with cuts, the camera
// orbited to 0/45/90/180 degrees, a miss, game over, the reset. Saves PNG screenshots and prints the
// game's own frame timings (cycles from the top of the main loop to the end of drawing, timers 2+3).
//   node test/shots.mjs [out dir]     (in the Couch Plays checkout: games/own/gubrstack)
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const here = path.dirname(fileURLToPath(import.meta.url));
const mm = path.resolve(here, '../../../..');
const { LibretroCore, gbaOptions, RP } = await import(path.join(mm, 'core/libretro/host/lrcore.mjs'));
const { png } = await import(path.join(mm, 'core/libretro/gate/png.mjs'));
const factory = (await import(path.join(mm, 'core/libretro/pkg/mgba-gba/mgba-gba.mjs'))).default;
const wasm = fs.readFileSync(path.join(mm, 'core/libretro/pkg/mgba-gba/mgba-gba.wasm'));
const rom = new Uint8Array(fs.readFileSync(path.join(here, '../build/gubrstack.gba')));
const out = path.resolve(process.argv[2] ?? path.join(here, '../build/shots'));
fs.mkdirSync(out, { recursive: true });

const core = await LibretroCore.create(factory, { wasmBinary: wasm, options: gbaOptions() });
core.retroPad = true;
core.loadRom(rom, 'gubrstack.gba');

const B = (k) => 1 << RP[k];
const FRAME_CYCLES = 280896;
let perfAddr = -1;
const FIELDS = ['magic', 'frames', 'last', 'max', 'sum', 'measured', 'state', 'points', 'angle', 'boxes', 'vblanks', 'ghosts', 'target_y', 'top_c', 'base_c', 'top_w', 'origin', 'c_update', 'c_build', 'c_clear', 'c_boxes', 'p_fill', 'p_line', 'p_rows', 'p_orfill', 'c_pal', 'c_text', 'lod0', 'lod1', 'lod2'];
// The game keeps its counters in EWRAM (perf_t in main.c, magic "GSTK"). The libretro build exposes no
// system RAM, so read them out of a save state (EWRAM is copied into it verbatim).
function perf() {
  const st = core.saveState();
  if (perfAddr < 0) {
    // The magic also sits in code literals (main.c runs from IWRAM, which is in the state too):
    // take the copy whose frame counter is running.
    for (let i = 0; i < st.length - 8; i += 4) {
      if (st[i] !== 0x47 || st[i + 1] !== 0x53 || st[i + 2] !== 0x54 || st[i + 3] !== 0x4b) continue;
      const frames = new DataView(st.buffer, st.byteOffset + i + 4, 4).getUint32(0, true);
      if (frames > 0 && frames < 10000000) { perfAddr = i; break; }
    }
    if (perfAddr < 0) return Object.fromEntries(FIELDS.map((k) => [k, 0])); // still booting
  }
  const dv = new DataView(st.buffer, st.byteOffset + perfAddr, FIELDS.length * 4);
  return Object.fromEntries(FIELDS.map((k, i) => [k, dv.getInt32(i * 4, true)]));
}

let frame = 0;
const timeline = [];
function run(n, keys = 0) {
  for (let i = 0; i < n; i++) {
    core.runFrame([keys, 0, 0, 0], true, false);
    frame++;
    const p = perf();
    timeline.push({ frame, cycles: p.last >>> 0, state: p.state, boxes: p.boxes, ghosts: p.ghosts, angle: p.angle });
  }
}
function shot(name) {
  const [w, h] = core.frameSize();
  fs.writeFileSync(path.join(out, `${name}.png`), png(core.frameRgba(), w, h));
  const p = perf();
  console.log(`shot ${name}: frame ${frame} state ${p.state} points ${p.points} angle ${p.angle} boxes ${p.boxes} ghosts ${p.ghosts} cycles ${p.last >>> 0} (${(100 * (p.last >>> 0) / FRAME_CYCLES).toFixed(1)}%) [update ${p.c_update} build ${p.c_build} clear ${p.c_clear} boxes ${p.c_boxes}${p.p_fill ? ` = fill ${p.p_fill} line ${p.p_line} rows ${p.p_rows} orfill ${p.p_orfill}` : ''}]`);
}
const tap = (k) => { run(2, B(k)); };
// Wait until the slab's centre is `off` units (x2000, centre*2 maths: off*2) from the slab below, then drop.
function dropAt(off, maxWait = 400) {
  for (let i = 0; i < maxWait; i++) {
    const p = perf();
    const d = p.top_c - p.base_c; // twice the offset
    if (Math.abs(d - 2 * off) <= 100) { tap('A'); return true; }
    run(1);
  }
  return false;
}

run(150);
shot('01-title');
console.log(`boot: first game frame at emulator frame ${timeline.findIndex((t) => t.cycles > 0) + 1}`);
if (process.env.QUICK) process.exit(0);
tap('A');
run(30);
shot('02-play-start');
// A tall tower: mostly perfect drops, a cut now and then. Offsets in U (2000 per raylib unit).
const plan = [0, 0, 300, 0, 0, -300, 0, 0, 250, 0, 0, -250, 0, 0, 200, 0, 0, 0, -200, 0, 0, 0, 0, 0];
for (const off of plan) { dropAt(off); run(8); }
run(50);
shot('03-tall-tower');
// A big cut, then the piece drifting and fading.
dropAt(700);
run(12);
shot('04-cut-piece-fading');
run(60);
shot('05-cut-piece-later');
// Orbit: 45 (start) -> 0 -> 90 -> 180, holding Right/Left at 1 degree per frame.
run(40);
shot('06-orbit-45');
tap('SELECT');
run(4);
shot('06b-debug-overlay');
tap('SELECT');
run(45, B('RIGHT'));
shot('07-orbit-0');
run(90, B('LEFT'));
shot('08-orbit-90');
run(90, B('LEFT'));
shot('09-orbit-180');
run(45, B('LEFT'));
shot('10-orbit-225');
// Hold the orbit while the slab moves and a cut fades (the worst case for drawing).
for (let i = 0; i < 3; i++) { dropAt(i % 2 ? -350 : 350); run(20, B('LEFT')); }
run(30, B('LEFT'));
shot('11-orbiting-with-cuts');
// Stress: drop as soon as the slab is within 0.1-0.15 of centre, several in a row, orbiting all the
// while, so several cut pieces fade at once.
const stressFrom = frame;
for (let i = 0; i < 8; i++) {
  for (let k = 0; k < 400; k++) {
    const p = perf();
    if (Math.abs(Math.abs(p.top_c - p.base_c) - 500) <= 100) break;
    run(1, B('LEFT'));
  }
  run(2, B('A') | B('LEFT'));
}
run(10, B('LEFT'));
shot('11b-stress-many-cuts');
const stress = timeline.filter((t) => t.frame > stressFrom);
console.log(`stress window: ${stress.length} frames, max ${(100 * Math.max(...stress.map((t) => t.cycles)) / FRAME_CYCLES).toFixed(1)}%, max ghosts ${Math.max(...stress.map((t) => t.ghosts))}`);
// Miss on purpose: drop when the slab is clear of the tower.
{
  for (let i = 0; i < 600; i++) {
    const p = perf();
    if (Math.abs(p.top_c - p.base_c) > 2 * p.top_w + 400) { tap('A'); break; }
    run(1);
  }
}
run(20);
shot('12-game-over');
run(150);
shot('13-game-over-later');
// A new high score: enter initials (from the last ones, AAA on a fresh chip) G-B-R.
tap('A');
run(30);
if (perf().state !== 5) throw new Error(`expected initials entry, state ${perf().state}`);
shot('13b-initials-entry');
const letter = (n) => { for (let i = 0; i < n; i++) { tap('UP'); run(2); } };
letter(6); tap('A'); run(2); letter(1); tap('A'); run(2); letter(17);
run(10);
shot('13c-initials-GBR');
tap('A');
run(40);
if (perf().state !== 6) throw new Error(`expected the table, state ${perf().state}`);
shot('13d-high-scores-after-game');
tap('A');
run(25);
shot('14-reset-fading');
run(45);
shot('15-reset-scroll');
run(60);
shot('16-back-to-title');
// The table from the title (Down, A), then back.
tap('DOWN'); run(4);
shot('17-title-menu-scores');
tap('A'); run(10);
shot('18-title-high-scores');
tap('B'); run(10);

const p = perf();
const play = timeline.filter((t) => t.state !== 0);
const max = Math.max(...timeline.slice(3).map((t) => t.cycles));
const avg = play.reduce((s, t) => s + t.cycles, 0) / play.length;
const over = timeline.slice(3).filter((t) => t.cycles > FRAME_CYCLES).length;
const worst = timeline.slice(3).reduce((a, t) => (t.cycles > a.cycles ? t : a));
console.log(`cut-piece frames drawn off/fill only/whole (budget guard): ${p.lod0}/${p.lod1}/${p.lod2}`);
console.log(`frames run ${frame}; game loop iterations ${p.frames}, vblanks ${p.vblanks}`);
console.log(`frame time: avg ${(avg / 16777.216).toFixed(2)} ms (${(100 * avg / FRAME_CYCLES).toFixed(1)}% of a frame), max ${(max / 16777.216).toFixed(2)} ms (${(100 * max / FRAME_CYCLES).toFixed(1)}%) at frame ${worst.frame} (state ${worst.state}, ${worst.boxes} boxes, angle ${worst.angle}); frames over budget: ${over}`);
fs.writeFileSync(path.join(out, 'timeline.json'), JSON.stringify(timeline));

// Persistence the way the site does it: the cart's SRAM lives in the save chip that every save state
// carries (ENGINE.md: the whole 128 KiB save buffer is in the state; a fresh room starts with an
// empty chip). Save a state, "reload" into a new core instance, load it, open the table.
const info = core.saveRamInfo();
console.log(`save chip after the game: ${info.size} bytes, written ${info.written}`);
const saved = core.saveState();
async function freshCore() {
  const c = await LibretroCore.create(factory, { wasmBinary: wasm, options: gbaOptions() });
  c.retroPad = true;
  c.loadRom(rom, 'gubrstack.gba');
  return c;
}
async function tableShot(c, name, before) {
  if (before) before(c);
  for (let i = 0; i < 60; i++) c.runFrame([0, 0, 0, 0], true, false);
  for (const [k, n] of [['DOWN', 3], [null, 6], ['A', 3], [null, 20]]) for (let i = 0; i < n; i++) c.runFrame([k ? B(k) : 0, 0, 0, 0], true, false);
  const [w, h] = c.frameSize();
  fs.writeFileSync(path.join(out, `${name}.png`), png(c.frameRgba(), w, h));
  console.log(`shot ${name}`);
}
{
  const c = await freshCore();
  for (let i = 0; i < 30; i++) c.runFrame([0, 0, 0, 0], true, false);
  c.loadState(saved);
  for (let i = 0; i < 20; i++) c.runFrame([B('B'), 0, 0, 0], true, false);  // back to the title if the table was up
  for (let i = 0; i < 10; i++) c.runFrame([0, 0, 0, 0], true, false);
  await tableShot(c, '19-high-scores-after-reload-from-save-state');
}
await tableShot(await freshCore(), '20-fresh-room-empty-table');
await tableShot(await freshCore(), '21-garbage-sram-empty-table', (c) => {
  const ptr = c.m._lr_mem_ptr(0), n = c.m._lr_mem_size(0);
  let x = 12345;
  for (let i = 0; i < Math.min(n, 4096); i++) { x = (x * 1103515245 + 12345) >>> 0; c.m.HEAPU8[ptr + i] = x >>> 24; }
  c.m.HEAPU8.set([0x47, 0x53, 0x52, 0x58, 1], ptr);  // even with the right magic, the checksum fails
});
await tableShot(await freshCore(), '22-full-table-from-a-valid-chip', (c) => {
  // A chip image written the way the cart writes it: checks the layout and checksum from outside.
  const b = new Uint8Array(4 + 1 + 3 + 1 + 70 + 2);
  b.set([0x47, 0x53, 0x52, 0x58, 1, 65, 65, 65, 10]);
  const names = ['ACE', 'BOB', 'CAT', 'DOT', 'EGG', 'FOX', 'GUM', 'HAT', 'INK', 'JAM'];
  names.forEach((n, i) => {
    const v = [912, 640, 455, 301, 230, 128, 77, 42, 17, 5][i];
    b.set([...n].map((ch) => ch.charCodeAt(0)), 9 + i * 7);
    b.set([v & 255, (v >> 8) & 255, (v >> 16) & 255, v >>> 24], 12 + i * 7);
  });
  let s1 = 0, s2 = 0;
  for (let i = 0; i < 79; i++) { s1 = (s1 + b[i]) % 255; s2 = (s2 + s1) % 255; }
  b[79] = s1; b[80] = s2;
  c.m.HEAPU8.set(b, c.m._lr_mem_ptr(0));
});

// Sound: play a little with audio on and report the level (the PSG must be audible but quiet).
{
  const c = await freshCore();
  let peak = 0, sum = 0, n = 0;
  const step = (keys) => { c.runFrame([keys, 0, 0, 0], true, true); for (const v of c.audioSamples()) { const a = Math.abs(v); if (a > peak) peak = a; sum += a * a; n++; } };
  for (let i = 0; i < 60; i++) step(0);
  for (let i = 0; i < 2; i++) step(B('A'));
  for (let k = 0; k < 6; k++) { for (let i = 0; i < 37; i++) step(0); for (let i = 0; i < 2; i++) step(B('A')); }
  for (let i = 0; i < 120; i++) step(0);
  console.log(`audio: ${n} samples, peak ${peak.toFixed(3)}, rms ${Math.sqrt(sum / n).toFixed(4)} (full scale 1.0)`);
}
