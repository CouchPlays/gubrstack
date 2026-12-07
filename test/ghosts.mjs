// Cut pieces in a normal game (reported on 1.1: "the first 8 or so white block cutoff chunks are just
// disappearing", "only transparent on top of the blocks in the center, not the gradient wallpaper").
// From the title: Play, then ten ordinary cuts (no orbit, the slab dropped when it lines up within
// 0.2-0.35 of the tower, as a person does), then the last piece fades.
//   node test/ghosts.mjs [rom] [strip.png]     (in the Couch Plays checkout: games/own/gubrstack)
// Checks, exit status 1 if any fails:
//   1. every piece is drawn (its fill, whole or without edges) on every frame from its cut until its fade
//      is nearly over (at least FADE - 6 frames), by the game's own record of each piece (perf block);
//   2. every piece has faded out FADE frames after its cut;
//   3. over the background gradient a piece is translucent: shortly after each of the first three cuts,
//      pixels where the piece covers the background are brighter than the background there, by a
//      roughly constant amount, over a range of background greys (never replaced by white).
// The background reference is taken from the run itself: the gradient never moves on screen (it does not
// change with the camera), so each pixel's most frequent grey over the run is the background there.
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const here = path.dirname(fileURLToPath(import.meta.url));
const mm = path.resolve(here, '../../../..');
const { LibretroCore, gbaOptions, RP } = await import(path.join(mm, 'core/libretro/host/lrcore.mjs'));
const { png } = await import(path.join(mm, 'core/libretro/gate/png.mjs'));
const factory = (await import(path.join(mm, 'core/libretro/pkg/mgba-gba/mgba-gba.mjs'))).default;
const wasm = fs.readFileSync(path.join(mm, 'core/libretro/pkg/mgba-gba/mgba-gba.wasm'));
const rom = new Uint8Array(fs.readFileSync(process.argv[2] ?? path.join(here, '../build/gubrstack.gba')));
const stripOut = process.argv[3];
const B = (k) => 1 << RP[k];
const FADE = +(process.env.FADE ?? 105);   // FADE_FRAMES in main.c
const MIN_FRAMES = FADE - 6;               // drawn for (nearly) its whole fade
const W = 240, H = 160;
const core = await LibretroCore.create(factory, { wasmBinary: wasm, options: gbaOptions() });
core.retroPad = true;
core.loadRom(rom, 'x.gba');
let addr = -1;
function perf() {
  const st = core.saveState();
  if (addr < 0) {
    for (let i = 0; i < st.length - 8; i += 4)
      if (st[i] === 0x47 && st[i + 1] === 0x53 && st[i + 2] === 0x54 && st[i + 3] === 0x4b) {
        const fr = new DataView(st.buffer, st.byteOffset + i + 4, 4).getUint32(0, true);
        if (fr > 0 && fr < 1e7) { addr = i; break; }
      }
    if (addr < 0) return null;
  }
  const dv = new DataView(st.buffer, st.byteOffset + addr, 38 * 4);
  const w = (i) => dv.getInt32(i * 4, true);
  // perf_t: last 2, state 6, ghosts 11, top_c 13, base_c 14, gdbg 30..33 (the 4 newest pieces:
  // ttl | lod << 12 | ... | 1 << 25)
  return { state: w(6), ghosts: w(11), top_c: w(13), base_c: w(14), last: w(2) >>> 0, gdbg: [30, 31, 32, 33].map(w),
    parts: { update: w(17), build: w(18), clear: w(19), draw: w(20), pal: w(25), text: w(26), prof: [w(21), w(22), w(23), w(24)] }, guard: [34, 35, 36, 37].map(w) };
}
const frames = [];
let f = 0;
function step(keys) {
  core.runFrame([keys, 0, 0, 0], true, false);
  f++;
  const p = perf();
  frames.push({ f, p, img: core.frameRgba().slice() });
  return p;
}
for (let i = 0; i < 90; i++) step(0);
step(B('A')); step(B('A'));
let p = step(0);
const cutAt = [];
const offs = [500, -600, 400, -500, 700, -400, 600, -500, 450, -650];  // U (2000 = 1 unit): ordinary cuts
for (const off of offs) {
  for (let k = 0; k < 400 && p.state === 1; k++) { p = step(0); if (Math.abs(p.top_c - p.base_c - 2 * off) <= 100) break; }
  if (p.state !== 1) break;
  step(B('A'));
  cutAt.push(f);
  p = step(0);
  for (let i = 0; i < 25; i++) p = step(0);
}
for (let i = 0; i < FADE + 40; i++) step(0);

let bad = 0, plainAll = 0, drawnAll = 0;
if (cutAt.length < offs.length) { bad++; console.log(`FAIL: only ${cutAt.length} cuts`); }
// (a record: ttl | lod << 12 | box << 18 | slot << 24 | on-list << 25; 1.1 had none there)
const rec = (g) => (g & (1 << 25)) !== 0 && ((g >> 14) & 15) === 0 && (g >>> 26 === 0 || g >>> 24 === 0xff);
if (!frames.some((x) => x.p && x.p.gdbg.some(rec)) || frames.some((x) => x.p && x.p.gdbg.some((g) => g && !rec(g)))) {
  bad++;
  console.log('FAIL: no per-piece records in the perf block (an older ROM?)');
} else {
  // 1 + 2: follow each piece by its age (ttl = 10 per frame since the cut, +/- a frame).
  for (const [n, c] of cutAt.entries()) {
    let drawn = 0, firstOff = -1, gone = -1, plain = 0;
    for (const x of frames) {
      if (x.f <= c) continue;
      const age = x.f - c;
      const g = x.p.gdbg.find((v) => v && Math.abs((v & 0xfff) - 10 * age) <= 10);
      if (!g) { if (gone < 0) gone = age; continue; }
      if (gone >= 0) { gone = -2; break; }   // came back: tracking lost
      const lod = (g >> 12) & 3;
      if (lod > 0) drawn++; else if (firstOff < 0) firstOff = age;
      if (lod === 1) plain++;
    }
    const ok = drawn >= MIN_FRAMES && gone > 0 && gone <= FADE + 1;
    if (!ok) bad++;
    plainAll += plain; drawnAll += drawn;
    console.log(`piece ${n + 1} cut at frame ${c}: drawn ${drawn} frames (${plain} without edges), gone ${gone} frames after the cut` +
      `${firstOff >= 0 ? `, first left out ${firstOff} frames after the cut` : ''} ${ok ? 'ok' : 'FAIL'}`);
  }
}

// 3: translucency over the background.
// grey: the background and a piece over it (the piece's colour rounds r, g and b apart by a level)
const grey = (img, i) => Math.abs(img[i * 4] - img[i * 4 + 1]) <= 8 && Math.abs(img[i * 4 + 1] - img[i * 4 + 2]) <= 8;
const bg = new Int16Array(W * H).fill(-1);
{
  const sample = frames.filter((x, i) => i % 7 === 0);
  const hist = new Uint16Array(256);
  for (let i = 0; i < W * H; i++) {
    hist.fill(0);
    // (the core's 15-bit to RGB conversion can put green a step off red and blue on a grey)
    for (const x of sample) if (Math.abs(x.img[i * 4] - x.img[i * 4 + 1]) <= 4 && x.img[i * 4] === x.img[i * 4 + 2]) hist[x.img[i * 4]]++;
    let best = 0;
    for (let v = 1; v < 256; v++) if (hist[v] > hist[best]) best = v;
    if (hist[best] >= sample.length / 3) bg[i] = best;   // background in at least a third of the run
  }
}
for (const [n, c] of cutAt.slice(0, 3).entries()) {
  for (const age of [3, 30]) {
    const fr = frames.find((x) => x.f === c + age);
    let lit = 0, white = 0, sum = 0, sum2 = 0, gmin = 255, gmax = 0;
    for (let i = 0; i < W * H; i++) {
      if (bg[i] < 0 || !grey(fr.img, i)) continue;
      const v = fr.img[i * 4], d = v - bg[i];
      if (v >= 240 && bg[i] < 200) white++;
      else if (d >= 3 && d <= 100) { lit++; sum += d; sum2 += d * d; gmin = Math.min(gmin, bg[i]); gmax = Math.max(gmax, bg[i]); }
    }
    const mean = lit ? sum / lit : 0, sd = lit ? Math.sqrt(Math.max(0, sum2 / lit - mean * mean)) : 0;
    // translucent: enough lit pixels, over a range of background greys; whited-out background (an
    // opaque piece) at most a few stray edge pixels
    const ok = lit >= 60 && gmax - gmin >= 8 && white <= lit / 10;
    if (!ok) bad++;
    console.log(`piece ${n + 1} +${age} frames: over the background ${lit} px brighter by ${mean.toFixed(1)} ` +
      `(sd ${sd.toFixed(1)}) over greys ${gmin}..${gmax}, ${white} px turned white ${ok ? 'ok' : 'FAIL'}`);
  }
}

if (stripOut) {
  // For the first three cuts, frames +1, +10, +30, +60, +90 and +FADE after the cut.
  const offsets = [1, 10, 30, 60, 90, FADE], rows = Math.min(3, cutAt.length);
  const out = new Uint8Array(W * offsets.length * H * rows * 4);
  for (let r = 0; r < rows; r++)
    offsets.forEach((o, col) => {
      const fr = frames.find((x) => x.f === cutAt[r] + o);
      if (!fr) return;
      for (let y = 0; y < H; y++)
        out.set(fr.img.subarray(y * W * 4, (y + 1) * W * 4), ((r * H + y) * W * offsets.length + col * W) * 4);
    });
  fs.writeFileSync(stripOut, png(out, W * offsets.length, H * rows));
  console.log(`strip ${stripOut}: rows = cuts 1-${rows}, columns = +${offsets.join(', +')} frames after the cut`);
}
const worst = frames.slice(95).reduce((a, x) => (x.p.last > a.p.last ? x : a));
const since = Math.min(...cutAt.filter((c) => c <= worst.f).map((c) => worst.f - c));
console.log(`worst frame in this game: ${(100 * worst.p.last / 280896).toFixed(1)}% at frame ${worst.f} (${worst.p.ghosts} pieces, ${since} frames after a cut) ${JSON.stringify(worst.p.parts)} guard ${worst.p.guard}`);
console.log(`the frame-budget guard left a piece's edges out on ${plainAll} of ${drawnAll} piece-frames`);
console.log(bad ? `FAIL: ${bad} check(s)` : `ok: every piece drawn for at least ${MIN_FRAMES} of its ${FADE} frames, gone by then, translucent over the background`);
process.exit(bad ? 1 : 0);
