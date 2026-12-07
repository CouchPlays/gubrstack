// gubrstack GBA renderer: axis-aligned boxes, perspective-projected in fixed point, drawn in painter's
// order into a mode 4 back buffer. ARM code in IWRAM (the .iwram.c name puts it there).
//
// The original (raylib, main.c) draws every slab with DrawCube (one flat colour on all faces, no
// lighting) plus DrawCubeWires in LIGHTGRAY, under a 20 degree fovy camera that looks at the tower
// from 45 degrees up. So a slab here is: its visible faces filled in one colour, then the edges of
// those faces as 1-pixel lines.
#include <tonc_memmap.h>
#include <tonc_memdef.h>
#include <tonc_core.h>
#include "gs.h"

// Camera: distance sqrt((6*sqrt2)^2 + 6^2) = 10.3923 units from the target, pitched down
// atan(1/sqrt2) = 35.264 degrees; fovy 20 degrees over 160 lines: F = 80 / tan(10 deg) pixels.
#define CAM_DIST 20785      // 10.3923 * U
#define CAM_R    16971      // 6*sqrt(2) * U: horizontal distance camera..target
#define CAM_H    12000      // 6 * U: camera height above the target
#define COS_P    13378      // cos(35.264 deg), Q14
#define SIN_P    9459       // sin(35.264 deg), Q14
#define FOCAL    7259       // 453.708 px, Q4
#define SCR_W 240
#define SCR_H 160
// Cut-piece cost model (cycles), from profiles on the site's mGBA core: a fill (projection, its window's
// spans by pairs of rows, sprite cells) costs about GH_ROW per row (GH_PX per pixel: none, the hardware
// does the pixels) and GH_BASE; an OR edge GH_LINE per pixel; GH_HYST keeps a piece's edges from
// flickering on and off. (Cutting the windows behind opaque boxes counts in those boxes' cost.)
#define GH_ROW  30
#define GH_PX   0
#define GH_BASE 3500
#define GH_LINE 26
#define GH_HYST 2000
#define GH_FINISH 2500        // and handing over the windows and sprites after drawing
#define GH_OPAQUE_MARGIN 4000   // the opaque boxes can cost a little more than last frame
#define OP_ROW  80             // and an opaque box (generously) this per row, pixel and edge pixel
#define OP_PX   1
#define OP_LINE 20
#if defined(PROFILE) || defined(PROFILE_GUARD)
u32 prof[4];
#endif

// Division is a slow library call on the ARM7 (hundreds of cycles, from ROM), and the renderer needs
// dozens per frame. A reciprocal table instead, built once at boot (r_init), in EWRAM:
//   recip[n] = 2^32 / n for edge slopes (n = edge height in 1/16 px; taller edges divide), and
//   2^28 / (16 k) = recip[k] >> 8 for the perspective divide, linearly interpolated.
#define RECIP_N 2049
EWRAM_BSS static u32 recip[RECIP_N];

void r_init(void)
{
	recip[0] = recip[1] = 0xFFFFFFFFu;
	for (int n = 2; n < RECIP_N; n++)  // floor(2^32 / 2m) = floor(2^32 / m) / 2: only odd n divide
		recip[n] = (n & 1) ? 0xFFFFFFFFu / (u32)n : recip[n >> 1] >> 1;
}

static inline s32 inv_z(s32 z)  // ~ 2^28 / z for 1000 <= z < 32768
{
	u32 k = (u32)z >> 4, f = z & 15;
	u32 a = recip[k] >> 8, b = recip[k + 1] >> 8;
	return (s32)(a - (((a - b) * f) >> 4));
}

static inline s32 slope16(s32 dx, s32 dy)  // (dx << 16) / dy, dy > 0
{
	if (dy < RECIP_N) {
		s64 p = (s64)dx * (s64)recip[dy];
		return (s32)(p >> 16);
	}
	return (dx << 16) / dy;
}

// What was drawn into each page the last time (pixel bounding box of every box, plus a margin), so
// the clear only restores that area. Starts as the whole screen.
static s16 dirty[2][4] = {{0, SCR_W, 0, SCR_H}, {0, SCR_W, 0, SCR_H}};
static s32 bb_x0, bb_x1, bb_y0, bb_y1;  // this frame's, in Q4

static int page_index(u8 *page) { return page == (u8 *)MEM_VRAM ? 0 : 1; }

void r_clear(u8 *page)
{
	// Background: two dithered row patterns (zone x phase indices); the colours behind those indices
	// change every scanline (HDMA, main.c), which draws the curved grey gradient of the original's
	// skybox cylinder for the price of a plain clear.
	s16 *d = dirty[page_index(page)];
	int x0 = d[0] & ~3, x1 = (d[1] + 3) & ~3;
	if (x0 >= x1 || d[2] >= d[3])
		return;
	u8 *row = page + d[2] * SCR_W + x0;
	for (int y = d[2]; y < d[3]; y++, row += SCR_W) {
		REG_DMA3CNT = 0;
		REG_DMA3SAD = (u32)((u8 *)bg_pattern[y & 1] + x0);
		REG_DMA3DAD = (u32)row;
		REG_DMA3CNT = DMA_ENABLE | DMA_32 | ((x1 - x0) >> 2);
	}
}

// Fill pixels [l, r) of a row with colour c. VRAM takes 16/32-bit writes only.
static __attribute__((noinline)) void span_set(u8 *row, int l, int r, u32 c)
{
	if (l & 1) {
		vu16 *p = (vu16 *)(row + l - 1);
		*p = (*p & 0x00FF) | (c << 8);
		l++;
	}
	if (r & 1) {
		vu16 *p = (vu16 *)(row + r - 1);
		*p = (*p & 0xFF00) | c;
		r--;
	}
	if (l >= r)
		return;
	u32 c2 = c | (c << 8);
	if (l & 2) {
		*(vu16 *)(row + l) = c2;
		l += 2;
	}
	u32 c4 = c2 | (c2 << 16);
	u32 *p = (u32 *)(row + l);
	int n = (r - l) >> 2;
	if (n >= 8) {
		register u32 r4 asm("r4") = c4;
		register u32 r5 asm("r5") = c4;
		register u32 r6 asm("r6") = c4;
		register u32 r7 asm("r7") = c4;
		register u32 r8 asm("r8") = c4;
		register u32 r9 asm("r9") = c4;
		register u32 r10 asm("r10") = c4;
		register u32 r12 asm("r12") = c4;
		int blocks = n >> 3;
		asm volatile(
			"1: stmia %0!, {r4-r10, r12}\n"
			"   subs %1, %1, #1\n"
			"   bne 1b\n"
			: "+r"(p), "+r"(blocks)
			: "r"(r4), "r"(r5), "r"(r6), "r"(r7), "r"(r8), "r"(r9), "r"(r10), "r"(r12)
			: "memory", "cc");
		n &= 7;
	}
	while (n--) *p++ = c4;
	if ((r - l) & 2)
		*(vu16 *)p = c2;
}

// OR mask m into pixels [l, r) (the ghost overlays).
static __attribute__((noinline)) void span_or(u8 *row, int l, int r, u32 m)
{
	if (l & 1) {
		*(vu16 *)(row + l - 1) |= m << 8;
		l++;
	}
	if (r & 1) {
		*(vu16 *)(row + r - 1) |= m;
		r--;
	}
	if (l >= r)
		return;
	u32 m2 = m | (m << 8);
	if (l & 2) {
		*(vu16 *)(row + l) |= m2;
		l += 2;
	}
	u32 m4 = m2 | (m2 << 16);
	u32 *p = (u32 *)(row + l);
	int n = (r - l) >> 2;
	if (n >= 4) {
		int blocks = n >> 2;
		asm volatile(
			"1: ldmia %0, {r4-r7}\n"
			"   orr r4, r4, %2\n"
			"   orr r5, r5, %2\n"
			"   orr r6, r6, %2\n"
			"   orr r7, r7, %2\n"
			"   stmia %0!, {r4-r7}\n"
			"   subs %1, %1, #1\n"
			"   bne 1b\n"
			: "+r"(p), "+r"(blocks)
			: "r"(m4)
			: "r4", "r5", "r6", "r7", "memory", "cc");
		n &= 3;
	}
	while (n--) { *(vu32 *)p |= m4; p++; }
	if ((r - l) & 2)
		*(vu16 *)p |= m2;
}

// Convex polygon (n <= 6 points, Q4 screen coordinates, in order around it), scanline by scanline:
// walk the two chains from the top vertex down. A pixel is inside when its centre is, so faces that
// share an edge neither overlap nor leave a gap. mode 0: set colour c; mode 1: OR mask c.
// Find the edge of a chain (dir +1/-1 around the polygon from vertex i) that spans row centre yc,
// and set x (Q16 px at yc), step (per row) and the y where it ends.
#define CHAIN_EDGE(i, dir, x, step, yend)                                   \
	do {                                                                    \
		int j_ = i + dir;                                                   \
		if (j_ < 0) j_ += n; else if (j_ >= n) j_ -= n;                     \
		while (py[j_] <= yc) {                                              \
			i = j_;                                                         \
			j_ = i + dir;                                                   \
			if (j_ < 0) j_ += n; else if (j_ >= n) j_ -= n;                 \
		}                                                                   \
		s32 s_ = slope16(px[j_] - px[i], py[j_] - py[i]);                   \
		x = (px[i] << 16) + (yc - py[i]) * s_;                              \
		step = s_ << 4;                                                     \
		yend = py[j_];                                                      \
	} while (0)

// Cut pieces are translucent by the GBA's own colour blending, at no pixel cost: each of the (at most)
// two pieces gets a hardware window whose left/right edges are rewritten every scanline by an HBlank
// DMA (main.c), and semi-transparent sprites of one solid white tile, in the piece's own palette bank
// (its brightness), over the 16x16 cells its spans touch. The windows show sprites only inside them, so
// each piece's light falls exactly on its shape, added by the hardware to whatever is under it, the
// background gradient included (BLDALPHA 16/16). A window is one span per scanline, which fits a convex
// piece; opaque boxes painted after a piece (in front of it) cut their spans out of it, so a piece
// behind a slab stays behind it (when a slab would split the span, the larger part is kept). Where the
// two pieces come within a cell of each other, the younger's light wins over the older's.
static u16 win_t[(SCR_H + 1) * 2];     // the windows' scanline table: [row][window] = left << 8 | right
static int win_lo = 0, win_hi = SCR_H - 1;    // rows of win_t written this frame (cleared next frame)
static int page_lo[2] = {0, 0}, page_hi[2] = {SCR_H - 1, SCR_H - 1};   // rows set in each page's table
static int win_ox[2], win_oy[2];       // each window's cell grid origin (its box's top left, pixels)
static u8 band_l[2][11], band_r[2][11];// and the span of its rows in each 16-row band of cells
static int win_n;                      // pieces given a window this frame
static u32 win_on;                     // and painted so far (bit per window)
static s32 win_bx0[2], win_bx1[2], win_by0[2], win_by1[2];   // each window's box, Q4
static int win_wr0[2], win_wr1[2];           // each window's rows

// mode 0: set colour c; 1: OR mask c. Inlined twice, so the pixel loop stays tight.
static inline __attribute__((always_inline)) void fill_core(u8 *page, const s32 *px, const s32 *py, int n, u32 c, int mode)
{
	int top = 0, bot = 0;
	for (int i = 1; i < n; i++) {
		if (py[i] < py[top]) top = i;
		if (py[i] > py[bot]) bot = i;
	}
	int r0 = (py[top] + 7) >> 4;          // first row whose centre r*16+8 >= top
	int r1 = ((py[bot] + 7) >> 4) - 1;    // last row whose centre < bottom
	if (r0 < 0) r0 = 0;
	if (r1 > SCR_H - 1) r1 = SCR_H - 1;
	if (r0 > r1)
		return;
	s32 yc = r0 * 16 + 8;
	int ai = top, bi = top;
	s32 ax, as, ay, bx, bs, by;
	CHAIN_EDGE(ai, 1, ax, as, ay);
	CHAIN_EDGE(bi, -1, bx, bs, by);
	u8 *row = page + r0 * SCR_W;
	ax += (8 << 16) - 1;  // pre-bias: pixel = ceil(X - 0.5) = (x + 8<<16 - 1) >> 20
	bx += (8 << 16) - 1;
	for (int r = r0; r <= r1; r++, row += SCR_W, yc += 16) {
		if (yc >= ay) { CHAIN_EDGE(ai, 1, ax, as, ay); ax += (8 << 16) - 1; }
		if (yc >= by) { CHAIN_EDGE(bi, -1, bx, bs, by); bx += (8 << 16) - 1; }
		int l = ax >> 20, rr = bx >> 20;
		ax += as;
		bx += bs;
		if (l > rr) { int t = l; l = rr; rr = t; }
		if (l < 0) l = 0;
		if (rr > SCR_W) rr = SCR_W;
		if (l >= rr) continue;
#ifdef PROFILE
		prof[2]++;
#endif
		if (mode) span_or(row, l, rr, c);
		else span_set(row, l, rr, c);
	}
}

// The windows never touch pixels, so their polygons are walked edge by edge into two tables of span
// ends (an edge loop is a few instructions a row), then row by row; walking both chains at once, as
// the pixel fill does, keeps too much live and costs several times as much a row.
static s16 edge_a[SCR_H], edge_b[SCR_H];   // per row: the x where its downward / upward edge crosses

// Rows r0..r1 of a convex polygon, clamped to lo..hi, into the edge tables (same pixel rule as
// fill_core), by pairs of rows: r0 even, each even row stands for itself and the next, sampled
// between the two. Returns the number of rows (whole pairs), r0 in *pr0 (0 or less: nothing).
static int poly_edges(const s32 *px, const s32 *py, int n, int lo, int hi, int *pr0)
{
	s32 ymin = py[0], ymax = py[0];
	for (int i = 1; i < n; i++) {
		if (py[i] < ymin) ymin = py[i];
		if (py[i] > ymax) ymax = py[i];
	}
	int r0 = (ymin + 7) >> 4, r1 = ((ymax + 7) >> 4) - 1;
	if (r0 < lo) r0 = lo;
	if (r1 > hi) r1 = hi;
	if (r0 < 0) r0 = 0;
	if (r1 > SCR_H - 1) r1 = SCR_H - 1;
	r0 &= ~1;
	if (r0 > r1) return 0;
	for (int i = 0; i < n; i++) {
		int j = i + 1 == n ? 0 : i + 1;
		s32 x0 = px[i], y0 = py[i], x1 = px[j], y1 = py[j];
		s16 *t = edge_a;
		if (y1 < y0) { s32 q = x0; x0 = x1; x1 = q; q = y0; y0 = y1; y1 = q; t = edge_b; }
		int ra = (y0 + 7) >> 4, rb = ((y1 + 7) >> 4) - 1;
		if (ra < r0) ra = r0;
		if (rb > r1) rb = r1;
		if (ra > rb) continue;
		// the pairs the edge passes; the first and last are held to the edge's own ends
		ra &= ~1;
		rb &= ~1;
		s32 sl = slope16(x1 - x0, y1 - y0);
		s32 x = (x0 << 16) + (ra * 16 + 16 - y0) * sl + (8 << 16) - 1;
		s32 st = sl << 5;
		s16 *e = t + ra, *end = t + rb;
		do { *e = x >> 20; x += st; } while ((e += 2) <= end);
		int xl = (x0 < x1 ? x0 : x1) >> 4, xh = ((x0 < x1 ? x1 : x0) + 15) >> 4;
		if (t[ra] < xl) t[ra] = xl; else if (t[ra] > xh) t[ra] = xh;
		if (t[rb] < xl) t[rb] = xl; else if (t[rb] > xh) t[rb] = xh;
	}
	*pr0 = r0;
	return (r1 | 1) - r0 + 1;
}

// Which edge table holds the left ends: the one that is left at the polygon's middle row (a sliver
// that rounds the other way somewhere gets empty rows there, never a span turned inside out).
static inline int left_is_a(int r0, int nr)
{
	int m = (r0 + (nr >> 1)) & ~1;
	return edge_a[m] <= edge_b[m];
}

// A piece's polygon becomes window c's spans, and its cells: in each 16-row band of the cell grid,
// the polygon's widest extent is at the band's first or last row or at a vertex inside it.
static void win_set(const s32 *px, const s32 *py, int n, int c)
{
	int r0, nr = poly_edges(px, py, n, 0, SCR_H - 1, &r0);
	if (nr <= 0) return;
	const s16 *el = edge_a, *er = edge_b;
	if (!left_is_a(r0, nr)) { el = edge_b; er = edge_a; }
	if (r0 < win_lo) win_lo = r0;
	if (r0 + nr - 1 > win_hi) win_hi = r0 + nr - 1;
	u16 *t = &win_t[r0 * 2 + c];
	for (int r = r0, r1 = r0 + nr; r < r1; r += 2, t += 4) {
		int l = el[r], rr = er[r];
		if (l < 0) l = 0;
		if (rr > SCR_W) rr = SCR_W;
		t[0] = t[2] = l < rr ? l << 8 | rr : 0;
	}
	int oy = win_oy[c], r1 = r0 + nr - 1, k0 = (r0 - oy) >> 4, k1 = (r1 - oy) >> 4;
	u8 *bl = band_l[c], *br = band_r[c];
	for (int k = k0; k <= k1; k++) {
		int ka = oy + k * 16, kb = ka + 14;
		if (ka < r0) ka = r0;
		if (kb > r1 - 1) kb = r1 - 1;
		int l = el[ka] < el[kb] ? el[ka] : el[kb], rr = er[ka] > er[kb] ? er[ka] : er[kb];
		bl[k] = l < 0 ? 0 : l > SCR_W ? SCR_W : l;
		br[k] = rr < 0 ? 0 : rr > SCR_W ? SCR_W : rr;
	}
	for (int i = 0; i < n; i++) {   // the vertices: a band's widest point can be one
		int k = ((py[i] >> 4) - oy) >> 4;
		if (k < k0 || k > k1) continue;
		int vx = px[i] >> 4;
		int l = vx - 1 < 0 ? 0 : vx - 1, rr = vx + 2 > SCR_W ? SCR_W : vx + 2;
		if (l < bl[k]) bl[k] = l;
		if (rr > br[k]) br[k] = rr;
	}
}

// An opaque polygon cuts its spans out of the windows painted so far, over their own rows (a split
// span keeps its larger side).
static void win_cut(const s32 *px, const s32 *py, int n, u32 mask)
{
	int lo = SCR_H, hi = -1;
	for (int w = 0; w < 2; w++)
		if (mask & (1u << w)) {
			if (win_wr0[w] < lo) lo = win_wr0[w];
			if (win_wr1[w] > hi) hi = win_wr1[w];
		}
	int r0, nr = poly_edges(px, py, n, lo, hi, &r0);
	if (nr <= 0) return;
	const s16 *el = edge_a, *er = edge_b;
	if (!left_is_a(r0, nr)) { el = edge_b; er = edge_a; }
	for (int w = 0; w < 2; w++) {
		if (!(mask & (1u << w))) continue;
		int ra = r0 > win_wr0[w] ? r0 : win_wr0[w] & ~1, rb = r0 + nr - 1 < win_wr1[w] ? r0 + nr - 1 : win_wr1[w];
		u16 *t = &win_t[ra * 2 + w];
		for (int r = ra; r <= rb; r += 2, t += 4) {
			int v = *t;
			if (!v) continue;
			int a = v >> 8, b = v & 0xFF, l = el[r], rr = er[r];
			if (rr <= a || l >= b) continue;
			if (l <= a) a = rr;
			else if (rr >= b) b = l;
			else if (l - a >= b - rr) b = l;
			else a = rr;
			t[0] = t[2] = a < b ? a << 8 | b : 0;
		}
	}
}

static void fill_poly(u8 *page, const s32 *px, const s32 *py, int n, u32 c, int mode)
{
	if (mode > 1) __builtin_unreachable();   // keeps the pieces' code out of this copy's loop
	fill_core(page, px, py, n, c, mode);
}

static inline void plot_set(u8 *page, int off, u32 c)
{
	vu16 *p = (vu16 *)(page + (off & ~1));
	if (off & 1) *p = (*p & 0x00FF) | (c << 8);
	else *p = (*p & 0xFF00) | c;
}

// 1-pixel line between pixel centres (Bresenham). mode 0: set colour c; mode 1: OR mask c.
// Lines fully on screen (nearly all) skip the per-pixel bounds check.
static void line_px(u8 *page, int x0, int y0, int x1, int y1, u32 c, int mode)
{
	int dx = x1 - x0, dy = y1 - y0;
	int sx = dx < 0 ? -1 : 1, sy = dy < 0 ? -SCR_W : SCR_W;
	int ix = dx < 0 ? -1 : 1, iy = dy < 0 ? -1 : 1;
	if (dx < 0) dx = -dx;
	if (dy < 0) dy = -dy;
	int off = y0 * SCR_W + x0;
	int inside = (unsigned)x0 < SCR_W && (unsigned)x1 < SCR_W && (unsigned)y0 < SCR_H && (unsigned)y1 < SCR_H;
	if (inside && mode) {
		if (dx >= dy) {
			u32 c2 = c | (c << 8);
			int err = dx >> 1, i = 0, even_first = sx > 0;
			while (i <= dx) {
				if (i < dx && err - dy >= 0 && ((off & 1) == 0) == even_first) {
					*(vu16 *)(page + (off & ~1)) |= c2;   // two pixels of one halfword at once
					off += sx; err -= dy; i++;
				} else {
					*(vu16 *)(page + (off & ~1)) |= c << ((off & 1) << 3);
				}
				off += sx; i++;
				err -= dy;
				if (err < 0) { err += dx; off += sy; }
			}
		} else {
			int err = dy >> 1;
			for (int i = 0; i <= dy; i++) {
				*(vu16 *)(page + (off & ~1)) |= c << ((off & 1) << 3);
				off += sy;
				err -= dx;
				if (err < 0) { err += dy; off += sx; }
			}
		}
		return;
	}
	if (inside) {
		if (dx >= dy) {
			// Two pixels side by side in one halfword are written together, without reading it.
			u32 c2 = c | (c << 8);
			int err = dx >> 1, i = 0, even_first = sx > 0;
			while (i <= dx) {
				if (i < dx && err - dy >= 0 && ((off & 1) == 0) == even_first) {
					*(vu16 *)(page + (off & ~1)) = c2;
					off += sx; err -= dy; i++;
				} else {
					plot_set(page, off, c);
				}
				off += sx; i++;
				err -= dy;
				if (err < 0) { err += dx; off += sy; }
			}
		} else {
			int err = dy >> 1;
			for (int i = 0; i <= dy; i++) {
				plot_set(page, off, c);
				off += sy;
				err -= dx;
				if (err < 0) { err += dy; off += sx; }
			}
		}
		return;
	}
	int x = x0, y = y0;
	if (dx >= dy) {
		int err = dx >> 1;
		for (int i = 0; i <= dx; i++) {
			if ((unsigned)x < SCR_W && (unsigned)y < SCR_H) {
				if (mode) *(vu16 *)(page + (off & ~1)) |= c << ((off & 1) << 3);
				else plot_set(page, off, c);
			}
			off += sx; x += ix;
			err -= dy;
			if (err < 0) { err += dx; off += sy; y += iy; }
		}
	} else {
		int err = dy >> 1;
		for (int i = 0; i <= dy; i++) {
			if ((unsigned)x < SCR_W && (unsigned)y < SCR_H) {
				if (mode) *(vu16 *)(page + (off & ~1)) |= c << ((off & 1) << 3);
				else plot_set(page, off, c);
			}
			off += sy; y += iy;
			err -= dx;
			if (err < 0) { err += dy; off += sx; x += ix; }
		}
	}
}

// Clip a line to the screen first (Cohen-Sutherland), so a long edge of a big box near the camera
// that runs off screen costs only its visible pixels.
static inline int outcode(int x, int y)
{
	return (x < 0) | ((x >= SCR_W) << 1) | ((y < 0) << 2) | ((y >= SCR_H) << 3);
}

static void line(u8 *page, int x0, int y0, int x1, int y1, u32 c, int mode)
{
	int c0 = outcode(x0, y0), c1 = outcode(x1, y1);
	while (c0 | c1) {
		if (c0 & c1) return;               // wholly off one side
		int co = c0 ? c0 : c1, x, y;
		if (co & 8) { x = x0 + (x1 - x0) * (SCR_H - 1 - y0) / (y1 - y0); y = SCR_H - 1; }
		else if (co & 4) { x = x0 + (x1 - x0) * (0 - y0) / (y1 - y0); y = 0; }
		else if (co & 2) { y = y0 + (y1 - y0) * (SCR_W - 1 - x0) / (x1 - x0); x = SCR_W - 1; }
		else { y = y0 + (y1 - y0) * (0 - x0) / (x1 - x0); x = 0; }
		if (co == c0) { x0 = x; y0 = y; c0 = outcode(x0, y0); }
		else { x1 = x; y1 = y; c1 = outcode(x1, y1); }
	}
	line_px(page, x0, y0, x1, y1, c, mode);
}

// Faces: 0 -x, 1 +x, 2 -y (bottom), 3 +y (top), 4 -z, 5 +z. Vertex index bits: 1 = x1, 2 = y1, 4 = z1.
static const u8 edge_v[12][2] = {
	{0, 1}, {2, 3}, {4, 5}, {6, 7},  // along x
	{0, 2}, {1, 3}, {4, 6}, {5, 7},  // along y
	{0, 4}, {1, 5}, {2, 6}, {3, 7},  // along z
};
static const u8 edge_f[12][2] = {
	{2, 4}, {3, 4}, {2, 5}, {3, 5},
	{0, 4}, {1, 4}, {0, 5}, {1, 5},
	{0, 2}, {1, 2}, {0, 3}, {1, 3},
};
// The side face each top-face edge borders (edges 1, 3, 10, 11), else -1.
static const s8 top_edge_side[12] = {-1, 4, -1, 5, -1, -1, -1, -1, -1, -1, 0, 1};

static s32 cam_x, cam_z;
#ifdef PROFILE
static inline u32 tnow(void) { return REG_TM2D | (REG_TM3D << 16); }
#define PROF_BEGIN u32 _t = tnow();
#define PROF_END(i) prof[i] += tnow() - _t;
#else
#define PROF_BEGIN
#define PROF_END(i)
#endif
static const view_t *cur_v;

// true when a must be painted before b (b may cover a).
static int before(const box_t *a, const box_t *b)
{
	if (a->y1 <= b->y0) return 1;     // camera is above everything: lower boxes first
	if (b->y1 <= a->y0) return 0;
	if (a->x1 <= b->x0) return cam_x > a->x1;  // separated on x: the camera's side goes last
	if (b->x1 <= a->x0) return cam_x < b->x1;
	if (a->z1 <= b->z0) return cam_z > a->z1;
	if (b->z1 <= a->z0) return cam_z < b->z1;
	return 1;
}

static inline void persp(s32 xv, s32 yv, s32 zv, s32 *ox, s32 *oy)
{
	if (zv < 1000) zv = 1000;
	if (zv > 32767) zv = 32767;  // only boxes far below the screen get here
	s32 inv = inv_z(zv);
	*ox = 120 * 16 + (s32)(((s64)(xv * FOCAL) * inv) >> 28);
	*oy = 80 * 16 - (s32)(((s64)(yv * FOCAL) * inv) >> 28);
}

static void project(s32 qx, s32 qy, s32 qz, s32 *ox, s32 *oy)
{
	const view_t *v = cur_v;
	s32 h = (qx * v->cos_a + qz * v->sin_a) >> 14;
	s32 xv = (qx * v->sin_a - qz * v->cos_a) >> 14;
	s32 yv = (COS_P * qy - SIN_P * h) >> 14;
	s32 zv = CAM_DIST - ((COS_P * h + SIN_P * qy) >> 14);
	if (zv < 1000) zv = 1000;
	if (zv > 32767) zv = 32767;  // only boxes far below the screen get here
	s32 inv = inv_z(zv);
	*ox = 120 * 16 + (s32)(((s64)(xv * FOCAL) * inv) >> 28);
	*oy = 80 * 16 - (s32)(((s64)(yv * FOCAL) * inv) >> 28);
}

// A box's eight corners on screen (Q4) and their bounding box; 0 when it is off screen.
typedef struct { s32 sx[8], sy[8], minx, maxx, miny, maxy; } proj_t;
#define MAX_BOXES 20
static proj_t projs[MAX_BOXES];

static int project_box(const box_t *b, proj_t *pr)
{
	s32 *sx = pr->sx, *sy = pr->sy;
	s32 minx = 1 << 30, maxx = -(1 << 30), miny = 1 << 30, maxy = -(1 << 30);
	// Corner 0 in view space, then the other seven by adding the (linear) view-space steps along x, y, z.
	const view_t *v = cur_v;
	s32 h0 = (b->x0 * v->cos_a + b->z0 * v->sin_a) >> 14;
	s32 xv0 = (b->x0 * v->sin_a - b->z0 * v->cos_a) >> 14;
	s32 yv0 = (COS_P * b->y0 - SIN_P * h0) >> 14;
	s32 zv0 = CAM_DIST - ((COS_P * h0 + SIN_P * b->y0) >> 14);
	s32 w = b->x1 - b->x0, l = b->z1 - b->z0, hh = b->y1 - b->y0;
	s32 hx = (w * v->cos_a) >> 14, hz = (l * v->sin_a) >> 14;
	s32 dx[3] = {(w * v->sin_a) >> 14, -((SIN_P * hx) >> 14), -((COS_P * hx) >> 14)};
	s32 dy[3] = {0, (COS_P * hh) >> 14, -((SIN_P * hh) >> 14)};
	s32 dz[3] = {-((l * v->cos_a) >> 14), -((SIN_P * hz) >> 14), -((COS_P * hz) >> 14)};
	for (int i = 0; i < 8; i++) {
		s32 xv = xv0, yv = yv0, zv = zv0;
		if (i & 1) { xv += dx[0]; yv += dx[1]; zv += dx[2]; }
		if (i & 2) { yv += dy[1]; zv += dy[2]; }
		if (i & 4) { xv += dz[0]; yv += dz[1]; zv += dz[2]; }
		persp(xv, yv, zv, &sx[i], &sy[i]);
		if (sx[i] < minx) minx = sx[i];
		if (sx[i] > maxx) maxx = sx[i];
		if (sy[i] < miny) miny = sy[i];
		if (sy[i] > maxy) maxy = sy[i];
	}
	pr->minx = minx; pr->maxx = maxx; pr->miny = miny; pr->maxy = maxy;
	if (maxx < 0 || minx >= SCR_W * 16 || maxy < 0 || miny >= SCR_H * 16)
		return 0;
	if (minx < -30000 || maxx > 30000 || miny < -30000 || maxy > 30000)
		return 0; // > 1800 px off screen (never in play): keeps the fixed point in range
	return 1;
}

// lod (cut pieces only): 2 = fill and edges, 1 = fill only, 0 = not drawn.
static inline u32 tnow32(void);
static u32 fill_cycles;   // what the last piece's fill (its window spans) took, apart from its edges
static void draw_box(u8 *page, const box_t *b, const proj_t *pr, int lod, int gslot)
{
	const s32 *sx = pr->sx, *sy = pr->sy;
	s32 minx = pr->minx, maxx = pr->maxx, miny = pr->miny, maxy = pr->maxy;
	if (minx < bb_x0) bb_x0 = minx;
	if (maxx > bb_x1) bb_x1 = maxx;
	if (miny < bb_y0) bb_y0 = miny;
	if (maxy > bb_y1) bb_y1 = maxy;

	int vis[6];
	vis[0] = cam_x < b->x0;
	vis[1] = cam_x > b->x1;
	vis[2] = 0;                 // the camera is always above every box
	vis[3] = CAM_H > b->y1;
	vis[4] = cam_z < b->z0;
	vis[5] = cam_z > b->z1;

	int opaque = b->kind == BOX_OPAQUE;
	u32 fill = opaque ? b->colour : gslot >= 0;   // a piece's fill: its sprites, if it has a slot
	if (!opaque && lod == 0) return;
	int covered = opaque && b->covered;
	// One convex polygon per box: its silhouette (the top and the visible sides). A stack slab with the
	// next slab sitting on it (whose footprint is always inside this one's) only shows its sides and
	// the parts of its top outside that footprint, so it fills just the hull of its sides (the near
	// half of its top comes along, and the slab above paints over it) plus those parts of the top.
	if (opaque || fill) {
		u8 vi[6], hv[2] = {0, 0};   // hv: the full hull's vertices that covered leaves out, before its last one
		int nv, nhv = 0;
		int xs = vis[1], zs = vis[5] ? 4 : 0;
		if ((vis[0] | vis[1]) && (vis[4] | vis[5])) {
			int xf = xs ^ 1, zf = zs ^ 4;
			vi[0] = xs | zf; vi[1] = xs | zs; vi[2] = xf | zs; vi[3] = xf | zs | 2;
			hv[0] = xf | zf | 2; nhv = 1;
			if (covered) { vi[4] = xs | zf | 2; nv = 5; }
			else { vi[4] = xf | zf | 2; vi[5] = xs | zf | 2; nv = 6; }
		} else if (vis[0] | vis[1]) {
			int xf = xs ^ 1;
			vi[0] = xs; vi[1] = xs | 4; vi[2] = xs | 6;
			hv[0] = xf | 6; hv[1] = xf | 2; nhv = 2;
			if (covered) { vi[3] = xs | 2; nv = 4; }
			else { vi[3] = xf | 6; vi[4] = xf | 2; vi[5] = xs | 2; nv = 6; }
		} else if (vis[4] | vis[5]) {
			int zf = zs ^ 4;
			vi[0] = zs; vi[1] = zs | 1; vi[2] = zs | 3;
			hv[0] = zf | 3; hv[1] = zf | 2; nhv = 2;
			if (covered) { vi[3] = zs | 2; nv = 4; }
			else { vi[3] = zf | 3; vi[4] = zf | 2; vi[5] = zs | 2; nv = 6; }
		} else {
			vi[0] = 2; vi[1] = 3; vi[2] = 7; vi[3] = 6; nv = 4;
		}
		s32 px[6], py[6];
		for (int i = 0; i < nv; i++) { px[i] = sx[vi[i]]; py[i] = sy[vi[i]]; }
		// An opaque box cuts its silhouette (the whole hull: where a slab sits on it, that slab is opaque
		// too) out of the windows of the pieces painted before it, behind it: one walk, no pixels.
		u32 mask = 0;   // the windows painted so far whose boxes it overlaps
		for (int w = 0; w < 2 && opaque && win_on; w++)
			if ((win_on & (1u << w)) && pr->maxx >= win_bx0[w] && pr->minx <= win_bx1[w] && pr->maxy >= win_by0[w] && pr->miny <= win_by1[w])
				mask |= 1u << w;
		if (opaque && mask) {
			s32 hx[6], hy[6];
			int nh = nv;
			for (int i = 0; i < nv; i++) { hx[i] = px[i]; hy[i] = py[i]; }
			if (covered && nhv) {
				nh = nv - 1;
				for (int k = 0; k < nhv; k++) { hx[nh] = sx[hv[k]]; hy[nh] = sy[hv[k]]; nh++; }
				hx[nh] = px[nv - 1]; hy[nh] = py[nv - 1]; nh++;
			}
			win_cut(hx, hy, nh, mask);
		}
		if (covered && nv == 5) {
			// Two sides showing. Their hull would also cover the near half of the top (which the slab
			// above paints over anyway), but that triangle grows suddenly from nothing to half the top
			// as the camera swings past a face, which made the frame cost jump; so fill the two sides
			// apart, skipping one that is (nearly) edge-on: its edges are drawn anyway.
			int s1[4] = {vi[0], vi[1], vi[1] | 2, vi[0] | 2}, s2[4] = {vi[1], vi[2], vi[2] | 2, vi[1] | 2};
			const int *sides[2] = {s1, s2};
			for (int k = 0; k < 2; k++) {
				s32 qx[4], qy[4];
				for (int i = 0; i < 4; i++) { qx[i] = sx[sides[k][i]]; qy[i] = sy[sides[k][i]]; }
				s32 area2 = (qx[2] - qx[0]) * (qy[3] - qy[1]) - (qy[2] - qy[0]) * (qx[3] - qx[1]);  // Q8, x2
				if (area2 < 0) area2 = -area2;
				if (area2 >= 2 * 256 * 24)   // at least ~24 pixels
					fill_poly(page, qx, qy, 4, fill, 0);
			}
			nv = 0;
		}
		PROF_BEGIN
		if (nv) {
			if (opaque) fill_poly(page, px, py, nv, fill, 0);
			else {
				u32 t = tnow32();
				win_set(px, py, nv, gslot);
				fill_cycles = tnow32() - t;
				win_on |= 1u << gslot;
			}
		}
		PROF_END(opaque ? 0 : 3)
	}
	int strip[6] = {0, 0, 0, 0, 0, 0};
	if (covered) {
		strip[0] = b->cx0 > b->x0; strip[1] = b->cx1 < b->x1;
		strip[4] = b->cz0 > b->z0; strip[5] = b->cz1 < b->z1;
		const s32 rx[4][4] = {
			{b->x0, b->cx0, b->z0, b->z1}, {b->cx1, b->x1, b->z0, b->z1},
			{b->cx0, b->cx1, b->z0, b->cz0}, {b->cx0, b->cx1, b->cz1, b->z1},
		};
		static const u8 rs[4] = {0, 1, 4, 5};
		for (int k = 0; k < 4; k++) {
			if (!strip[rs[k]]) continue;
			s32 px[4], py[4];
			project(rx[k][0], b->y1, rx[k][2], &px[0], &py[0]);
			project(rx[k][1], b->y1, rx[k][2], &px[1], &py[1]);
			project(rx[k][1], b->y1, rx[k][3], &px[2], &py[2]);
			project(rx[k][0], b->y1, rx[k][3], &px[3], &py[3]);
			{ PROF_BEGIN fill_poly(page, px, py, 4, fill, 0); PROF_END(0) }
		}
	}

	u32 ec = opaque ? PAL_EDGE : lod >= 2 ? b->edgebits : 0;
	if (!ec)
		return;
	int evis[12];
	for (int e = 0; e < 12; e++)
		evis[e] = vis[edge_f[e][0]] | vis[edge_f[e][1]];
	int same = covered && !strip[0] && !strip[1] && !strip[4] && !strip[5];
	for (int e = 0; e < 12; e++) {
		int s = top_edge_side[e];
		if (covered && s >= 0) {
			// the slab above draws these itself when the footprints match
			if (same || !(vis[s] || strip[s])) continue;
		} else if (!evis[e]) {
			continue;
		}
		int a = edge_v[e][0], c = edge_v[e][1];
		{ PROF_BEGIN line(page, sx[a] >> 4, sy[a] >> 4, sx[c] >> 4, sy[c] >> 4, ec, !opaque); PROF_END(1) }
	}
}

static inline u32 tnow32(void)
{
	u32 hi, lo;
	do { hi = REG_TM3D; lo = REG_TM2D; } while (hi != REG_TM3D);
	return (hi << 16) | lo;
}

// Frame-budget guard for the cut pieces. A piece's fill is a hardware window lit by sprites (cheap: its
// spans per pair of rows), but its edges are bitmap pixels (a read-modify-write each), and on a busy
// frame they can push it past 16.7 ms. Before drawing, every fill's cost is set aside (from its height on
// screen), the opaque boxes are expected to cost what they did last frame, and the edges get what is
// left, youngest piece first: a piece whose edges don't fit shows its fill alone this frame. So the
// pieces never disappear and the game never slows (1.1 could leave a whole piece out, and then let it
// go: the "first 8 or so" vanishing pieces). Deterministic: the timers are part of the emulated machine.
s32 guard_dbg[4];         // for the tests: avail, opaque_last, grow, time left at the decision
static u32 opaque_last;   // cycles the opaque boxes took last frame
static s32 omodel_last;   // and the size model of them then (to catch jumps, e.g. a new slab appearing)

// Silhouette area (pixels) and outline length (pixels) of a box from its projected corners.
static void ghost_size(const proj_t *pr, s32 *area, s32 *rows, s32 *perim)
{
	s32 w = (pr->maxx - pr->minx) >> 4, h = (pr->maxy - pr->miny) >> 4;
	s32 x0 = pr->minx < 0 ? 0 : pr->minx, x1 = pr->maxx > SCR_W * 16 ? SCR_W * 16 : pr->maxx;
	s32 y0 = pr->miny < 0 ? 0 : pr->miny, y1 = pr->maxy > SCR_H * 16 ? SCR_H * 16 : pr->maxy;
	s32 cw = (x1 - x0) >> 4, ch = (y1 - y0) >> 4;   // clipped to the screen
	if (cw < 0) cw = 0;
	if (ch < 0) ch = 0;
	*area = cw * ch * 3 / 4;                         // a box's hull fills about 3/4 of its bounding box
	*rows = ch;
	*perim = (w + h) * 3;                            // outline plus the three inner edges
}

int r_ghost_cx = 120, r_ghost_cy = 80;   // screen centre of the youngest piece (main.c: edge colour over the background)

// After painting: the windows' scanline table for the HBlank DMA (WIN0H in the low half, WIN1H in the
// high half: left << 8 | right, right exclusive; 0/0 = empty; row 160 is loaded after the last line),
// and each piece's sprites over the 16-pixel cells its spans touch (the window trims them to the piece's
// exact shape). Returns the OAM entries used.
static int win_finish(ghost_out_t *go)
{
	int nobj = 0;
	for (int w = 0; w < win_n; w++) {
		if (!(win_on & (1u << w))) continue;
		int x0 = win_ox[w], y0 = win_oy[w];
		// per 16-row band, the run of 16-pixel cells its spans touch (a superset of the spans after
		// cutting): 32x16 sprites, and a 16x16 one for an odd cell at the end
		u16 a2 = TILE_GHOST | ATTR2_PALBANK(GHOST_PB + w);
		for (int k = 0; k < 11; k++) {
			if (band_l[w][k] >= band_r[w][k]) continue;
			int c = (band_l[w][k] - x0) >> 4, c1 = (band_r[w][k] - 1 - x0) >> 4;
			u16 a0 = ((y0 + k * 16) & 0xFF) | ATTR0_4BPP | ATTR0_BLEND;
			for (; c <= c1 && nobj < go->oam_free; c += 2) {
				OBJ_ATTR *o = &go->oam[127 - nobj++];
				int wide = c < c1;
				o->attr0 = a0 | (wide ? ATTR0_WIDE : ATTR0_SQUARE);
				o->attr1 = ((x0 + c * 16) & 0x1FF) | (wide ? ATTR1_SIZE_32x16 : ATTR1_SIZE_16);
				o->attr2 = a2;
			}
		}
	}
	go->windows = win_on;
	// Hand over the table: only the rows set now or in this page's table last time (the rest are 0).
	int pg = go->page, lo = win_lo < page_lo[pg] ? win_lo : page_lo[pg], hi = win_hi > page_hi[pg] ? win_hi : page_hi[pg];
	if (lo <= hi) memcpy32(go->winh + lo, &win_t[lo * 2], hi - lo + 1);
	page_lo[pg] = win_lo; page_hi[pg] = win_hi;
	return nobj;
}

int r_boxes(u8 *page, const view_t *v, box_t *boxes, int n, u32 deadline, ghost_out_t *go)
{
	cur_v = v;
	cam_x = (CAM_R * v->cos_a) >> 14;
	cam_z = (CAM_R * v->sin_a) >> 14;
	u8 order[MAX_BOXES];
	if (n > MAX_BOXES) n = MAX_BOXES;
	// Insertion sort into painter's order (n is ~12-20).
	for (int i = 0; i < n; i++) {
		int j = i;
		while (j > 0 && before(&boxes[i], &boxes[order[j - 1]]) && !before(&boxes[order[j - 1]], &boxes[i])) {
			order[j] = order[j - 1];
			j--;
		}
		order[j] = i;
	}
	bb_x0 = bb_y0 = 1 << 30;
	bb_x1 = bb_y1 = -(1 << 30);
	u8 on[MAX_BOXES], lod[MAX_BOXES];
	for (int i = 0; i < n; i++) {
		on[i] = project_box(&boxes[i], &projs[i]);
		lod[i] = 2;
	}
	// The opaque boxes will cost about what they did last frame, plus whatever their screen size grew by.
	s32 omodel = 0;
	for (int i = 0; i < n; i++) {
		if (boxes[i].kind != BOX_OPAQUE || !on[i]) continue;
		s32 area, rows, perim;
		ghost_size(&projs[i], &area, &rows, &perim);
		omodel += OP_ROW * rows + OP_PX * area + OP_LINE * perim;
	}
	s32 grow = omodel - omodel_last;
	omodel_last = omodel;
	// The youngest pieces on screen (last added) get the sprite slots for their fills, and their cells.
	s8 gslot[MAX_BOXES];
	win_n = 0;
	win_on = 0;
	for (int i = n - 1; i >= 0; i--) {
		gslot[i] = -1;
		if (boxes[i].kind != BOX_OPAQUE && on[i] && boxes[i].fill && win_n < 2 && go->oam_free > 0) {
			const proj_t *pr = &projs[i];
			go->pal[win_n] = boxes[i].fill;
			gslot[i] = win_n++;
			win_ox[win_n - 1] = pr->minx < 0 ? 0 : pr->minx >> 4;
			win_oy[win_n - 1] = pr->miny < 0 ? 0 : (pr->miny >> 4) & ~1;   // even: the windows go by pairs of rows
			win_wr0[win_n - 1] = win_oy[win_n - 1];
			win_wr1[win_n - 1] = pr->maxy >> 4;
			if (win_n == 1) { r_ghost_cx = (pr->minx + pr->maxx) >> 5; r_ghost_cy = (pr->miny + pr->maxy) >> 5; }
			win_bx0[win_n - 1] = pr->minx; win_bx1[win_n - 1] = pr->maxx;
			win_by0[win_n - 1] = pr->miny; win_by1[win_n - 1] = pr->maxy;
		}
	}
	if (win_lo <= win_hi) memset32(&win_t[win_lo * 2], 0, win_hi - win_lo + 1);
	win_lo = SCR_H; win_hi = -1;
	go->page = page_index(page);
	for (int k = 0; k < 11; k++) { band_l[0][k] = band_l[1][k] = 255; band_r[0][k] = band_r[1][k] = 0; }

	// Share what the frame has left among the pieces' edges (the only bitmap pixels a piece draws),
	// youngest first, after setting aside what every fill costs (its window spans, the sprites); a piece
	// whose edges don't fit this frame shows its fill alone (lod 1).
	// (growth on screen costs more than the size model says: a new slab is drawn whole, the one it sits
	// on only turns cheaper the frame after; counted twice)
	s32 avail = (s32)(deadline - tnow32()) - (s32)opaque_last - (grow > 0 ? 2 * grow : 0) - GH_OPAQUE_MARGIN;
	for (int i = 0; i < n; i++) {
		if (boxes[i].kind == BOX_OPAQUE || !on[i]) continue;
		s32 area, rows, perim;
		ghost_size(&projs[i], &area, &rows, &perim);
		avail -= GH_ROW * rows + GH_PX * area + GH_BASE;
	}
	if (win_n) avail -= GH_FINISH;
	guard_dbg[0] = avail; guard_dbg[1] = opaque_last; guard_dbg[2] = grow; guard_dbg[3] = (s32)(deadline - tnow32());
#ifdef PROFILE_GUARD
	prof[0] = avail; prof[2] = opaque_last + (grow > 0 ? grow : 0) + GH_OPAQUE_MARGIN;
#endif
	for (int i = n - 1; i >= 0; i--) {
		box_t *b = &boxes[i];
		if (b->kind == BOX_OPAQUE || !on[i]) continue;
		s32 area, rows, perim;
		ghost_size(&projs[i], &area, &rows, &perim);
		s32 edges = b->edgebits ? GH_LINE * perim : 0;
		// A piece drawn whole last frame: its edges cost about what they did then (pieces drift slowly).
		if (b->cost_whole && b->edgebits) edges = b->cost_whole + (b->cost_whole >> 4) + 300;
		s32 margin = b->lod_prev < 2 ? GH_HYST : 0;    // hysteresis against flicker
		if (!b->edgebits || edges + margin <= avail) { lod[i] = 2; avail -= edges; }
		else lod[i] = 1;
		if (gslot[i] < 0 && lod[i] == 1) lod[i] = 0;   // neither fill nor edges (never in play)
	}
	u32 opaque_cycles = 0;
	for (int k = 0; k < n; k++) {
		int i = order[k];
		if (!on[i]) continue;
		if (boxes[i].kind == BOX_OPAQUE) {
			u32 t = tnow32();
			draw_box(page, &boxes[i], &projs[i], 2, -1);
			opaque_cycles += tnow32() - t;
		} else {
			fill_cycles = 0;
			u32 t = tnow32();
			draw_box(page, &boxes[i], &projs[i], lod[i], gslot[i]);
			u32 c = tnow32() - t;                              // what it really cost, for next frame
			if (lod[i] == 2 && boxes[i].edgebits) boxes[i].cost_whole = c - fill_cycles;   // its edges
#ifdef PROFILE_GUARD
			prof[1] += c;
#endif
		}
	}
#ifdef PROFILE_GUARD
	prof[3] = opaque_cycles;
#endif
	opaque_last = opaque_cycles;
	int nobj = win_finish(go);
	for (int i = 0; i < n; i++)
		if (boxes[i].kind != BOX_OPAQUE) boxes[i].lod_prev = on[i] ? lod[i] : 0;
	// Lines and rounding can stray a pixel or two past the projected corners.
	s16 *d = dirty[page_index(page)];
	int x0 = (bb_x0 >> 4) - 2, x1 = (bb_x1 >> 4) + 3, y0 = (bb_y0 >> 4) - 2, y1 = (bb_y1 >> 4) + 3;
	d[0] = x0 < 0 ? 0 : x0 > SCR_W ? SCR_W : x0;
	d[1] = x1 < 0 ? 0 : x1 > SCR_W ? SCR_W : x1;
	d[2] = y0 < 0 ? 0 : y0 > SCR_H ? SCR_H : y0;
	d[3] = y1 < 0 ? 0 : y1 > SCR_H ? SCR_H : y1;
	return nobj;
}

// Palette entries 16..255: base colours (8-bit RGB) with the edge overlays blended in. Only the bases
// in use (16..27, and the background 0..15) are computed.
void r_palette(const u8 (*base)[3], int ae0, int ae1, int gbg, u16 *out)
{
	// Combinations: base | edge A (0x40), | edge B (0x80), | both (0xC0). Over the background the edge
	// blends with a grey taken where the youngest piece is (the gradient changes slowly down a piece).
	const int m[2] = {ae0 * 257, ae1 * 257};
	for (int b = 15; b < 28; b++) {
		int c0[3];
		if (b < 16) { c0[0] = c0[1] = c0[2] = gbg; }
		else {
			c0[0] = base[b][0]; c0[1] = base[b][1]; c0[2] = base[b][2];
			out[b] = (c0[0] >> 3) | ((c0[1] >> 3) << 5) | ((c0[2] >> 3) << 10);
		}
		for (int e = 1; e < 4; e++) {
			if (((e & 1) && !ae0) || ((e & 2) && !ae1)) continue;   // a slot without edges: no pixels
			int c[3];
			for (int k = 0; k < 3; k++) {
				int x = c0[k];
				if (e & 1) x += ((200 - x) * m[0] + 32768) >> 16;
				if (e & 2) x += ((200 - x) * m[1] + 32768) >> 16;
				c[k] = x;
			}
			u32 v = (c[0] >> 3) | ((c[1] >> 3) << 5) | ((c[2] >> 3) << 10);
			u16 *o = out + e * 64;
			if (b < 16) {
				u32 w = v | (v << 16), *ow = (u32 *)o;
				for (int k = 0; k < 8; k++) ow[k] = w;
			} else {
				o[b] = v;
			}
		}
	}
}
