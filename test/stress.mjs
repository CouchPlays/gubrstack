// Worst-case frame times for gubrstack: redux on the site's own GBA core (core/libretro/pkg/mgba-gba).
// Each scenario boots the ROM, optionally builds a tall tower with perfect drops, then drops every slab as
// soon as it overlaps the tower by a fraction f of its width (the biggest cut pieces the timing allows,
// one after another, so as many fade at once as the rules let), orbiting the camera all the while,
// until the game is over and the last piece has faded. Reports, per scenario, the worst frame (cycles
// from the top of the main loop to the end of drawing, the game's own timers 2+3), frames over budget and
// the most cut pieces alive at once.
//   node test/stress.mjs [rom]        (in the Couch Plays checkout: games/own/gubrstack)
// Exit status 1 if any frame went over budget.
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const here = path.dirname(fileURLToPath(import.meta.url));
const mm = path.resolve(here, '../../../..');
const { LibretroCore, gbaOptions, RP } = await import(path.join(mm, 'core/libretro/host/lrcore.mjs'));
const factory = (await import(path.join(mm, 'core/libretro/pkg/mgba-gba/mgba-gba.mjs'))).default;
const wasm = fs.readFileSync(path.join(mm, 'core/libretro/pkg/mgba-gba/mgba-gba.wasm'));
const rom = new Uint8Array(fs.readFileSync(process.argv[2] ?? path.join(here, '../build/gubrstack.gba')));
const B = (k) => 1 << RP[k];
const FRAME = 280896;
const FIELDS = ['magic', 'frames', 'last', 'max', 'sum', 'measured', 'state', 'points', 'angle', 'boxes', 'vblanks', 'ghosts', 'target_y', 'top_c', 'base_c', 'top_w', 'origin', 'c_update', 'c_build', 'c_clear', 'c_boxes', 'p_fill', 'p_line', 'p_rows', 'p_orfill', 'c_pal', 'c_text', 'lod0', 'lod1', 'lod2',
  'gdbg0', 'gdbg1', 'gdbg2', 'gdbg3', 'g_avail', 'g_opaque', 'g_grow', 'g_left'];   // the guard's decision, last frame

async function scenario({ name, tower = 0, f = 0.6, orbit = 'LEFT', angle0 = 0 }) {
  const core = await LibretroCore.create(factory, { wasmBinary: wasm, options: gbaOptions() });
  core.retroPad = true;
  core.loadRom(rom, 'x.gba');
  let addr = -1;
  const perf = () => {
    const st = core.saveState();
    if (addr < 0) {
      for (let i = 0; i < st.length - 8; i += 4)
        if (st[i] === 0x47 && st[i + 1] === 0x53 && st[i + 2] === 0x54 && st[i + 3] === 0x4b) {
          const fr = new DataView(st.buffer, st.byteOffset + i + 4, 4).getUint32(0, true);
          if (fr > 0 && fr < 1e7) { addr = i; break; }
        }
      if (addr < 0) return null;
    }
    const dv = new DataView(st.buffer, st.byteOffset + addr, FIELDS.length * 4);
    return Object.fromEntries(FIELDS.map((k, i) => [k, dv.getInt32(i * 4, true)]));
  };
  const byG = [];
  let detail = null;
  let worst = 0, worstAt = null, over = 0, maxGhosts = 0, frames = 0, playing = false;
  const step = (keys) => {
    core.runFrame([keys, 0, 0, 0], true, false);
    const p = perf();
    if (!p) return null;
    if (playing) {
      frames++;
      const c = p.last >>> 0;
      if (c > worst) { worst = c; worstAt = { ghosts: p.ghosts, boxes: p.boxes, angle: p.angle, state: p.state, build: p.c_build, clear: p.c_clear, draw: p.c_boxes, ...(p.p_fill ? { fill: p.p_fill, line: p.p_line, rows: p.p_rows, orfill: p.p_orfill } : {}), guard: [p.g_avail, p.g_opaque, p.g_grow, p.g_left] }; }
      if (c > FRAME) over++;
      if (p.ghosts > maxGhosts) maxGhosts = p.ghosts;
      byG[p.ghosts] = Math.max(byG[p.ghosts] ?? 0, c);
      if (process.env.DETAIL && p.ghosts == +process.env.DETAIL && c >= (byG[p.ghosts] ?? 0)) detail = { c, build: p.c_build, clear: p.c_clear, draw: p.c_boxes, fill: p.p_fill, line: p.p_line, rows: p.p_rows, orfill: p.p_orfill, boxes: p.boxes, angle: p.angle };
    }
    return p;
  };
  for (let i = 0; i < 60; i++) step(0);
  step(B('A')); step(B('A'));
  playing = true;
  const ob = orbit ? B(orbit) : 0;
  let p = step(0);
  // Turn the camera to the starting angle first.
  while (p.angle !== angle0 && frames < 400) p = step(B('LEFT'));
  // A tall tower: perfect drops.
  for (let n = 0; n < tower; n++) {
    for (let k = 0; k < 400; k++) { p = step(0); if (Math.abs(p.top_c - p.base_c) <= 100) break; }
    step(B('A')); step(0);
  }
  // Then the biggest cuts, as fast as the slab comes into reach, orbiting.
  for (let n = 0; n < 40 && p.state === 1; n++) {
    for (let k = 0; k < 400 && p.state === 1; k++) {
      p = step(ob);
      const d = Math.abs(p.top_c - p.base_c) / 2;   // offset between centres, U
      if (d <= (1 - f) * p.top_w && d > 100) break;    // overhang = (1-f) of the width, never perfect
    }
    p = step(ob | B('A'));
    p = step(ob);
  }
  for (let i = 0; i < 240; i++) step(ob);
  const lp = perf(); const lods = [lp.lod0, lp.lod1, lp.lod2];
  core.free?.();
  return { name, lods, worst, pct: (100 * worst) / FRAME, over, frames, maxGhosts, worstAt, detail, byG: byG.map((c) => +(100 * c / FRAME).toFixed(1)) };
}

const scenarios = [];
if (process.env.ONLY) { const [tower, f, orbit, angle0] = process.env.ONLY.split(','); scenarios.push({ name: process.env.ONLY, tower: +tower, f: +f, orbit: orbit === 'none' ? null : orbit, angle0: +angle0 }); }
else for (const tower of [0, 12])
  for (const f of [0.5, 0.65, 0.8])
    for (const [orbit, angle0] of [['LEFT', 45], ['RIGHT', 45], [null, 45], [null, 225], [null, 135]])
      scenarios.push({ name: `tower ${tower} f ${f} orbit ${orbit ?? 'none'} from ${angle0}`, tower, f, orbit, angle0 });
let worstAll = null, overAll = 0;
for (const s of scenarios) {
  const r = await scenario(s);
  overAll += r.over;
  if (!worstAll || r.worst > worstAll.worst) worstAll = r;
  console.log(`${r.name.padEnd(40)} worst ${r.pct.toFixed(1)}% (${(r.worst / 16777.216).toFixed(2)} ms) over ${r.over}/${r.frames} max ghosts ${r.maxGhosts} piece-frames off/fill/whole ${r.lods.join('/')} by-ghosts% ${JSON.stringify(r.byG)} at ${JSON.stringify(r.worstAt)}${r.detail ? ' DETAIL ' + JSON.stringify(r.detail) : ''}`);
}
console.log(`ALL: worst ${worstAll.pct.toFixed(1)}% (${(worstAll.worst / 16777.216).toFixed(2)} ms) in "${worstAll.name}"; frames over budget ${overAll}`);
process.exit(overAll ? 1 : 0);
