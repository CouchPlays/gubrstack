// The shelf card's cartridge art (web/public/media/gubrstack-still.png): a real frame of the ROM, a tall
// tower seen from an angle with a cut piece mid-fade, cropped to 171x160 around the tower and scaled 3x
// nearest-neighbour to 512x480 (the NES carts' still size, web/tools/clips.sh). Deterministic.
//   node test/still.mjs [rom] [out.png] [frames-after-last-cut]   (in the Couch Plays checkout: games/own/gubrstack)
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
const out = process.argv[3] ?? path.join(mm, 'web/public/media/gubrstack-still.png');
const AFTER = +(process.argv[4] ?? 40);   // 40 of the piece's 105 frames: mid-fade
const ORBIT = +(process.env.ORBIT ?? 10);   // degrees to orbit (Right, 1 per frame; negative: Left) after the last cut
const B = (k) => 1 << RP[k];
const core = await LibretroCore.create(factory, { wasmBinary: wasm, options: gbaOptions() });
core.retroPad = true;
core.loadRom(rom, 'x.gba');
let addr = -1;
function perf() {
  const st = core.saveState();
  if (addr < 0)
    for (let i = 0; i < st.length - 8; i += 4)
      if (st[i] === 0x47 && st[i + 1] === 0x53 && st[i + 2] === 0x54 && st[i + 3] === 0x4b) {
        const fr = new DataView(st.buffer, st.byteOffset + i + 4, 4).getUint32(0, true);
        if (fr > 0 && fr < 1e7) { addr = i; break; }
      }
  if (addr < 0) return { state: 0, top_c: 0, base_c: 0 };
  const dv = new DataView(st.buffer, st.byteOffset + addr, 16 * 4);
  return { state: dv.getInt32(6 * 4, true), top_c: dv.getInt32(13 * 4, true), base_c: dv.getInt32(14 * 4, true) };
}
const step = (k = 0) => { core.runFrame([k, 0, 0, 0], true, false); return perf(); };
for (let i = 0; i < 90; i++) step();
step(B('A')); step(B('A'));
let p = step();
// Small, ordinary misses keep the tower tall and wide; the last one is a big cut, so its piece shows.
const LAST = +(process.env.LAST ?? 1300);
const offs = [120, -150, 100, -120, 140, -100, 130, -140, 110, -130, 120, -110, 100, -140, 130, -120, LAST];
for (const [n, off] of offs.entries()) {
  // (the perf block is a frame behind and the drop lands a frame after the press: aim one step ahead)
  let prev = null;
  for (let k = 0; k < 600 && p.state === 1; k++) {
    p = step();
    const d = p.top_c - p.base_c, v = prev === null ? 0 : d - prev;
    prev = d;
    if (v && Math.abs(d + 2 * v - 2 * off) <= Math.abs(v) / 2 + 1) break;
  }
  if (p.state !== 1) throw new Error(`game over before cut ${n + 1}`);
  if (process.env.DBG) console.log(n, off, p.top_c - p.base_c);
  step(B('A'));
  const last = n === offs.length - 1;
  for (let i = 0; i < (last ? AFTER : 30); i++) p = step(last && i < Math.abs(ORBIT) ? B(ORBIT > 0 ? 'RIGHT' : 'LEFT') : 0);
}
const W = 240, H = 160, img = core.frameRgba().slice();
// Crop 171x160 around the tower and its piece (a little left of the screen centre here), scale 3x, trim to 512 wide.
const cx0 = 120 - 85 - +(process.env.SHIFT ?? 10), OW = 512, OH = 480;
// The score is the only text on screen; on a label it would be cut in half, so its letters (black)
// get the background back from the other side of the screen (the gradient is left/right symmetric;
// the mirror column is moved by one to keep the dither phase).
for (let y = 0; y < 24; y++)
  for (let x = 0; x < 100; x++) {
    const i = (y * W + x) * 4, j = (y * W + (240 - x)) * 4;
    if (img[i] + img[i + 1] + img[i + 2] < 90 && img[j] === img[j + 2]) img.set(img.subarray(j, j + 4), i);
  }
const o = new Uint8Array(OW * OH * 4);
for (let y = 0; y < OH; y++)
  for (let x = 0; x < OW; x++) {
    const sx = cx0 + Math.floor(x / 3), sy = Math.floor(y / 3);
    o.set(img.subarray((sy * W + sx) * 4, (sy * W + sx) * 4 + 4), (y * OW + x) * 4);
  }
fs.writeFileSync(out, png(o, OW, OH));
console.log(`wrote ${out}`);
