# gubrstack: redux (Game Boy Advance)

A Game Boy Advance port of computermouth's raylib stacking game **gubrstack** ("STAX",
https://github.com/computermouth/gubrstack, `main.c` at `7f4cfbf`, 2022-07-12), with sound and an
in-cart high-score table added. Written for Couch Plays (retro games with friends in the browser),
where it is on the Game Boy Advance shelf. **MIT** (`LICENSE`).

## Play

| GBA | Original | What |
| --- | --- | --- |
| A | Enter | drop the slab; choose on the title; after game over, go on |
| Start | Enter | the same, except dropping |
| Left / Right, or L / R | Left / Right | orbit the camera, 1 degree per frame, while playing |
| Up / Down | Up / Down | title menu (Play, Scores); letters when entering initials |
| B | | back (scores table, initials) |
| Select | (DrawFPS) | show/hide the frame rate and the CPU share of the last frame |

After a game over, A goes to initials entry when the score makes the top 10 (Up/Down letter,
A/Right next, B/Left back, A on the third letter saves), then to the table; A again fades the tower
and scrolls a fresh one up to the title. The table is also on the title ("Scores").

## High scores and saving

The top 10 (initials + score) live in cartridge SRAM (`SRAM_V113` ID, 32 KiB; an 81-byte record:
`"GSRX"`, version, last initials, count, 10 entries, Fletcher-16). A blank chip, garbage, or a record
that fails the magic/version/checksum/order checks reads as an empty table; the chip is written only
when a score is entered.

On Couch Plays the save chip is part of the emulator state (the whole save buffer is inside every save
state, so it rolls back and reaches late joiners). The site keeps no separate battery file: a new room
starts with an empty table, and the table survives a reload the way everything else does, by a save
state. `test/shots.mjs` checks exactly that (shot 19), plus a fresh chip (20), garbage (21) and a full
table written from outside (22).

## Sound

The GBA's PSG (the Game Boy tone and noise channels) from the game loop, so it is deterministic:
a faint click when the slab turns at either end, a thump for a landing, a hiss sweeping down for a
cut, a chime for a perfect drop that climbs a pentatonic scale with each perfect in a row, a falling
sting at game over, blips for the menu and letters, a short arpeggio for a new high score. Quiet:
the PSG is mixed at 50% and the envelopes start at a third to a half of full volume (peak about
0.13 of full scale in the test).

## Build

With devkitARM r68 (gcc 16.1.0, newlib 4.6.0), libtonc 1.4.5 and gbafix from devkitPro:

```sh
make                 # -> build/gubrstack.gba
make EXTRA=-DPROFILE # frame time split by fill/line (see Performance)
```

The ROM Couch Plays serves (sha1 `4a138af02c813346490e1bcf6e71ff60e6417637`, 46,332 bytes) is built
in a container with exactly that toolchain, offline, with this directory mounted at `/src/gubrstack`
(the path matters only for byte-identical output: `-ffile-prefix-map` maps it away for the C files,
and the linker map stays in `build/`). Next to the ROM the site serves the source of that exact build:
`gubrstack-<tree8>.tar.gz`, a `git archive` of this repository's root tree (prefix
`gubrstack-<tree8>/gubrstack/`, mtime 2026-12-02 00:00 UTC, `gzip -n`), so its bytes depend only on
the tree.

## Tests

The scripts in `test/` run the ROM on Couch Plays' own GBA core (mGBA built to WebAssembly) in Node,
so they run inside a Couch Plays checkout, where this repository is the submodule
`games/own/gubrstack`; they find the core four directories up (`core/libretro`). Any GBA emulator
plays the ROM.

```sh
node test/shots.mjs     # screenshots, timings, saves, sound level
node test/stress.mjs    # worst-case frame times (many cut pieces, orbiting); exit 1 if any frame is late
node test/ghosts.mjs    # every cut piece shows for its whole fade, translucent over the background; exit 1 if not
node test/still.mjs     # the shelf card's art (512x480)
```

`test/shots.mjs` plays a scripted game and prints the game's own frame timings (timers 2+3 from the
top of the main loop to the end of drawing; kept in EWRAM, magic `GSTK`).

## How it works

- `main.c` (ARM, IWRAM): the game, rule for rule and constant for constant from the original, at
  its frame-normalised 60 fps rates in integer world units (1 raylib unit = 2000): slide 0.05/frame
  between -3 and +3, perfect within 0.05, cut-off pieces drift 0.002/frame and fade (1.75 s here, the
  original's 3 s; x3.2 while resetting), camera rises 0.01/frame towards each new top, reset fade
  0.85 s then a 1 s scroll with the score decaying as the original's does, random hue per slab
  (`ColorFromHSV(h, 0.99, 0.70)`), the stack of 10 drawn slabs darkening to black below a fresh
  tower. Plus the title menu, the score tables, initials entry and SRAM.
- `render.iwram.c` (ARM, IWRAM): mode 4 (240x160, 8-bit, page flipped). Boxes are projected with the
  original camera (45 degrees around, 35.26 degrees down, fovy 20, distance 10.39) in fixed point,
  sorted in painter's order (lower first; side by side, the camera's side last) and drawn as one
  convex polygon each in their flat colour plus the visible edges as 1-pixel light grey lines, like
  raylib's `DrawCube` + `DrawCubeWires`. A stack slab with another on top fills only the hull of its
  sides (and the parts of its top that show), which keeps a tall tower cheap.
- Translucency: the original's cut-off pieces are alpha-blended white boxes. Here each piece (the
  two youngest) gets one of the GBA's two hardware windows, shaped to its silhouette scanline by
  scanline: the renderer records the piece's left/right ends per pair of rows, an opaque box painted
  later (in front) cuts its own hull out of them, and an HBlank DMA loads the table into `WIN0H`/`WIN1H`
  every line. Inside its window the piece is lit by solid semi-transparent 32x16 sprites over the
  cells it touches, blended additively (`BLDALPHA` 16/16) in an OBJ palette bank holding its
  brightness (21 steps up to the original's 60/255 of white). So it brightens whatever is under it by
  the same amount: the tower and the background gradient alike, and it costs no bitmap pixels. Its
  edges are still bitmap lines: bits 6/7 of a pixel are "ghost edge" (two slots), OR-ed in, with
  every base colour pre-blended in the palette. Text has OBJ-window copies of its sprites, so it shows
  outside the pieces' windows too.
- `bg.c`: the original's background is a cylinder textured black-to-white up its height, seen from
  inside. Its brightness for 8 column zones per half and every scanline, as dithered pairs of greys,
  is computed at boot; an HBlank DMA rewrites palette entries 0-15 every line, so clearing the
  screen draws the curved gradient.
- `sound.c`: the PSG effects and a small per-frame sequencer.
- Text is sprites (an original 5x7 font, doubled for the titles); the tables darken the 3D scene
  with the GBA's colour special effect.

## Compared with the original

Same: rules, speeds and timing, camera and orbit (smooth, every frame), flat colours with light grey
wire edges, the background gradient, the fading cut-off pieces, "Points: N", "GAME OVER".

Different:
- Named "gubrstack: redux" (title screen; cart header `GUBRSTACK RX`, code `GSTE`).
- 240x160 instead of 640x480 (vertical field of view kept, so the GBA's wider screen shows a little
  more to the sides); 1-pixel edges are relatively thicker; 15-bit colour.
- A missed slab falls past the tower and fades out in its own colour. The original left a white box
  (raylib drew the "invisible" slab, which still hid the skybox) until the reset, and another one
  rose with the fresh tower; neither is kept.
- The title has Play and Scores (the original's Options did nothing; Exit means nothing on a GBA).
- Sound and the high-score table (the original has neither).
- The FPS counter is off until Select (the original always draws it).
- Cut pieces are translucent over the background too (in raylib the transparent box writes depth,
  hides the skybox drawn after it and shows white there). They fade in 1.75 s instead of 3 s, and at
  most two show at once: a third retires the oldest at once (at a normal pace it has already faded by
  then). The two share two edge alphas (alternating slots).
- During a fade the stack's edges fade with one shared colour rather than blending over each slab.
- The GBA runs at 59.73 fps with a fixed step, so the game runs 0.4% slower than at 60.
- Faces are flat, not shaded: shading would draw each slab's two side faces as separate polygons with
  two more palette shades each (the silhouette fill and the 32-entry base palette change).

## Performance

Every frame fits in 85% of the 16.7 ms budget, so the game holds 60 fps. `test/stress.mjs` checks the
worst cases the rules allow: the biggest cuts as fast as the slab comes into reach (so as many pieces
fade at once as possible), a tall tower or not, the camera orbiting either way or parked at 45, 135 or
225 degrees (225 puts the spawning slab and its cut pieces right in front of the camera). 30
scenarios, about 52,000 frames: **worst 84.9%, none over budget** (exit status 1 otherwise); no piece
is ever left out, 97% of piece-frames have their edges. An earlier version reached 114% (19.1 ms) in
the same run, with over 1,300 frames late.

What a frame costs, and what keeps it inside:
- **Opaque boxes** are most of it (up to ~60% early in a game, when the slabs are big and near):
  one convex fill each, a covered stack slab only its sides.
- **Cut pieces** cost little: a fill is its window spans (two rows at a time, about 30 cycles a row)
  and a few sprites; each later opaque box cuts the windows it overlaps in one walk of its hull. Their
  edges are bitmap lines; edges fainter than a quarter (the last part of the fade) aren't drawn.
- **Budget guard** (`r_boxes`): each frame has to finish within `FRAME_LIMIT` cycles (84%) of its
  start. Before drawing, every piece's fill is set aside, the opaque boxes are expected to cost what
  they did last frame plus any growth on screen, and the pieces' edges get what is left, youngest
  first; a piece whose edges don't fit shows its fill alone that frame. Pieces are never dropped. (In
  1.1 the guard decided whole pieces: early in a game, when the big slabs take most of the frame, a
  piece could miss a frame, then stay off, and after 4 frames it was let go.) In the normal scripted
  game of `test/ghosts.mjs` it leaves edges out on about 1 piece-frame in 10, always for a frame or a
  few.
- Edges are clipped to the screen before drawing, a stack slab with two sides showing fills them apart
  (the hull used to add half its top in one frame as the camera swung past a face, a 25% jump), the
  slab colours come from a table built at boot and text from a glyph table.

`make EXTRA=-DPROFILE` splits frame time by fill/line; `-DPROFILE_GUARD` records the guard's estimates
against what the frame then cost. Measured on the site's mGBA core, the normal scripted game of
`test/shots.mjs` (about 3200 frames): average 59%, worst 78%. Boot to title about 0.3 s.
