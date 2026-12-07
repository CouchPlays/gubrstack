// gubrstack: redux, for the Game Boy Advance: a port of computermouth's raylib stacking game
// gubrstack ("STAX", https://github.com/computermouth/gubrstack, main.c at 7f4cfbf, 2022-07-12).
// MIT licence, see LICENSE.
//
// A slab slides back and forth over the tower; A drops it, the overhang is cut off and fades away,
// the tower grows and the camera rises with it. Left/Right (or L/R) orbit the camera, 1 degree per
// frame, as in the original. Miss the tower and the slab falls away: game over. A top-10 table with
// initials is kept in cartridge SRAM; then A fades the tower, scrolls a fresh one up and goes back to
// the title.
//
// Every rule and constant below is the original's, at its 60 fps frame-normalised rates (the GBA runs
// at 59.73 fps, fixed step); see the notes against each one. World units: U = 2000 per raylib unit.
#include <math.h>
#include <string.h>
#include <tonc.h>
#include "gs.h"

#define ORIGIN_OFFSET (3 * U)     // the slab starts at -3 and bounces at +-3
#define SLAB          (U / 2)     // slab height 0.5
#define SLIDE         100         // 0.05 per frame
#define PERFECT       100         // corners within 0.05 snap to the slab below ("perfect!")
#define DRIFT         4           // cut-off pieces drift 0.002 per frame outwards
#define RISE          20          // the camera rises 0.01 per frame towards the new top
#define SCROLL        200         // reset scroll: 1/0.1667 units per second = 0.1 per frame
#define CAM_START_Y   (6 * U)
// Code run at boot or on a score only: kept in ROM (this file is otherwise ARM in IWRAM, which is full).
// The linker script puts .gnu.linkonce.t.* in ROM whatever the object's name.
#define COLD(name) __attribute__((noinline, section(".gnu.linkonce.t." #name)))
#define STACKLEN      10
#define MAX_GHOSTS    16
#define FADE_FRAMES   105         // how long a cut piece takes to fade out: 1.75 s (the original: 3 s;
                                  // shorter is fine). The one constant to change.
#define TTL_END       (FADE_FRAMES * 10)  // ghost time-to-live in 1/600 s
#define TTL_STEP      10          // 1/60 s
#define TTL_STEP_RESET 32         // x3.2 while resetting
#define GHOST_CAP     2           // cut pieces fading at once: one per hardware window (see push_ghost)
#define GHOST_HURRY   1           // a third piece retires the oldest at once (in play it is all but faded)
#define FRAME_LIMIT   236000      // cycles: 84% of the 280,896 of a frame (the guard's target; worst case lands under 85%)

typedef enum { MENU, PLAY, OVER, RESET, SCORES, ENTRY, TABLE } state_t;  // perf.state numbers
typedef enum { LEFT, RIGHT } origin_t;   // LEFT: the slab slides along x; RIGHT: along z
typedef struct { s32 x0, x1, z0, z1, y; u8 r, g, b; } slab_t;  // y = centre
typedef struct { s32 x0, x1, z0, z1, y, cost_whole; s8 dx, dz; s16 ttl; u8 slot, lod, box, hurry, a_h; } ghost_t;  // lod/box/cost: renderer's guard

static state_t state = MENU;
static int reset_scroll;           // RESET: 0 = clearing (fade), 1 = scrolling
static int clear_a;                // stack alpha while clearing
static slab_t stack[STACKLEN], top;
enum { TOP_HIDDEN, TOP_SLIDING, TOP_FALLING };
static int top_mode = TOP_SLIDING; // after a miss the slab falls past the tower and fades away
static s32 fall_v;                 // its speed, units per frame
static int fall_a;                 // its colour, 255 = own .. 0 = faded into the background
static int combo;                  // perfect drops in a row (the chime climbs)
static int menu_sel;               // title: 0 Play, 1 Scores
static origin_t origin;
static int direction = 1;
static int points;
static int angle = 45;             // camera azimuth, degrees
static s32 target_y, blend_y;      // camera target height; the height it rises towards
EWRAM_BSS static ghost_t ghosts[MAX_GHOSTS];   // (EWRAM: IWRAM is tight)
static int nghosts, ghost_serial;
static u32 rng = 0x2545F491;
static int debug;

EWRAM_BSS static s16 sin_q14[360];
static view_t view;
static box_t boxes[20];   // the stack, the moving slab, a falling one and the pieces (at most 3)
static int nboxes;

// What the VBlank interrupt hands to the hardware with the page flip.
static volatile int frame_ready;
EWRAM_BSS static u16 pal_next[256];       // (EWRAM, as oam_next: IWRAM is tight)
EWRAM_BSS static OBJ_ATTR oam_next[128];
static volatile u32 vblanks;
static int bldy_next;              // darken the 3D scene (fade to black, 0..16) under the tables
static u16 ghost_pal_next[GHOST_MAXP];  // the cut pieces' fill colours (OBJ banks GHOST_PB..)
static u32 win_next;               // their windows in use (the frame being handed over)
EWRAM_BSS static u32 winh[2][161]; // per-scanline WIN0H|WIN1H for the HBlank DMA, one per page
static u32 *winh_active;           // the table the HBlank DMA reads (the frame on screen)
static u32 *winh_next;

static u32 timer_now(void);

// Read by the headless test (tests in README): magic "GSTK", then counters.
typedef struct {
	u32 magic, frames, last_cycles, max_cycles, sum_cycles, measured, state, points;
	s32 angle;
	u32 boxes, vblanks, ghosts;
	s32 target_y;
	s32 top_c, base_c, top_w, origin;  // the moving slab along its axis: centre x2, slab below's centre x2, width
	u32 c_update, c_build, c_clear, c_boxes;  // cycles per part of the last frame
	u32 prof[4];  // PROFILE builds: cycles in opaque fills, lines; rows filled; cycles in overlay fills
	u32 c_pal, c_text;  // cycles in the palette rebuild and the text rebuild (0 when not rebuilt)
	u32 lod_n[3];       // cut-piece frames drawn not at all / fill only / whole (the budget guard)
	u32 gdbg[4];        // the 4 newest pieces: ttl | lod << 12 | box << 18 | slot << 24 | on-list << 25
	s32 guard[4];       // the guard's last decision: avail, opaque_last, grow, time left
} perf_t;
#if defined(PROFILE) || defined(PROFILE_GUARD)
extern u32 prof[4];
#endif
EWRAM_DATA volatile perf_t perf;

// ---------------------------------------------------------------------------------------------
// Randomness and colours

static u32 rnd(void)
{
	rng ^= rng << 13;
	rng ^= rng >> 17;
	rng ^= rng << 5;
	return rng;
}

// raylib 4.0 ColorFromHSV(hue, SATUR 0.99, VALUE 0.70)
static COLD(hsv) void hsv(int hue, u8 *r, u8 *g, u8 *b)
{
	const float s = 0.99f, v = 0.70f;
	u8 out[3];
	const float n[3] = {5.0f, 3.0f, 1.0f};
	for (int i = 0; i < 3; i++) {
		float k = fmodf(n[i] + hue / 60.0f, 6.0f);
		float t = 4.0f - k;
		k = t < k ? t : k;
		k = k < 1.0f ? k : 1.0f;
		k = k > 0.0f ? k : 0.0f;
		out[i] = (u8)((v - v * s * k) * 255.0f);
	}
	*r = out[0]; *g = out[1]; *b = out[2];
}

// The 361 colours a slab can have, computed once at boot (soft float costs a frame's worth of time
// per slab otherwise).
EWRAM_BSS static u8 hue_rgb[361][3];

static COLD(hue_init) void hue_init(void)
{
	for (int h = 0; h <= 360; h++)
		hsv(h, &hue_rgb[h][0], &hue_rgb[h][1], &hue_rgb[h][2]);
}

static void random_colour(slab_t *s)
{
	const u8 *c = hue_rgb[rnd() % 361];  // GetRandomValue(0, 360)
	s->r = c[0]; s->g = c[1]; s->b = c[2];
}

// ---------------------------------------------------------------------------------------------
// Game (the original's update_* functions)

static void set_centre(s32 *a0, s32 *a1, s32 c)
{
	s32 w = *a1 - *a0;
	*a0 = c - w / 2;
	*a1 = *a0 + w;
}

static void spawn_axis(void)
{
	if (origin == LEFT) set_centre(&top.x0, &top.x1, -ORIGIN_OFFSET);
	else set_centre(&top.z0, &top.z1, -ORIGIN_OFFSET);
}

static void new_stack(void)
{
	top.x0 = top.z0 = -U;
	top.x1 = top.z1 = U;
	top.y = SLAB / 2;
	random_colour(&top);
	origin = (origin + 1) % 2;
	spawn_axis();
	for (int i = 0; i < STACKLEN; i++) {
		slab_t *s = &stack[i];
		s->x0 = s->z0 = -U;
		s->x1 = s->z1 = U;
		s->y = -i * SLAB - SLAB / 2;
		if (i > 4) {
			s->r = s->g = s->b = 0;  // BLACK
		} else {                     // darker towards the bottom (uint8 maths as in the original)
			s->r = top.r - top.r / 5 * (i + 1);
			s->g = top.g - top.g / 5 * (i + 1);
			s->b = top.b - top.b / 5 * (i + 1);
		}
	}
}

// A piece's alpha, 60..0 of 255 over its fade (the original's fill alpha, RAYWHITE), or less while
// it is being hurried out.
static int ghost_alpha(const ghost_t *g)
{
	int a = (TTL_END - g->ttl) * 60 / TTL_END;
	if (g->hurry) {
		int h = g->a_h * g->hurry / GHOST_HURRY;
		if (h < a) a = h;
	}
	return a < 0 ? 0 : a;
}

static void push_ghost(s32 x0, s32 x1, s32 z0, s32 z1, s32 y, int dx, int dz)
{
	if (nghosts == MAX_GHOSTS) {
		memmove(&ghosts[0], &ghosts[1], sizeof(ghosts[0]) * (MAX_GHOSTS - 1));
		nghosts--;
	}
	// At most GHOST_CAP pieces fade at once: a new one hurries the oldest live one out (over GHOST_HURRY
	// frames). At an ordinary pace the oldest is gone by the time a third piece is cut, or nearly; only
	// drops in quick succession retire a piece early.
	int live = 0;
	for (int i = nghosts - 1; i >= 0; i--) {
		ghost_t *o = &ghosts[i];
		if (o->ttl > TTL_END || o->hurry) continue;
		if (++live >= GHOST_CAP) { o->hurry = GHOST_HURRY; o->a_h = ghost_alpha(o); }
	}
	ghost_t *g = &ghosts[nghosts++];
	g->x0 = x0; g->x1 = x1; g->z0 = z0; g->z1 = z1; g->y = y;
	g->dx = dx; g->dz = dz; g->ttl = 0;
	g->slot = ghost_serial++ & 1;
	g->lod = 2;
	g->cost_whole = 0;
	g->hurry = 0;
}

// The original's draw_destroying() side effects: drift, age, drop the oldest when expired.
static void ghosts_update(void)
{
	int step = state == RESET ? TTL_STEP_RESET : TTL_STEP;
	for (int i = 0; i < nghosts; i++) {
		ghost_t *g = &ghosts[i];
		if (g->ttl > TTL_END) continue;
		g->x0 += g->dx * DRIFT; g->x1 += g->dx * DRIFT;
		g->z0 += g->dz * DRIFT; g->z1 += g->dz * DRIFT;
		g->ttl += step;
		if (g->hurry && !--g->hurry) g->ttl = TTL_END + 1;
	}
	if (nghosts && ghosts[0].ttl > TTL_END) {
		memmove(&ghosts[0], &ghosts[1], sizeof(ghosts[0]) * (nghosts - 1));
		nghosts--;
	}
}

static int abs32(s32 v) { return v < 0 ? -v : v; }

// chop_cubes(): returns 0 on a miss (game over).
static int drop(void)
{
	slab_t *b = &stack[0];
	if (!(top.x0 < b->x1 && top.x1 > b->x0 && top.z0 < b->z1 && top.z1 > b->z0)) {
		top_mode = TOP_FALLING;
		fall_v = 0;
		fall_a = 255;
		return 0;
	}
	if (abs32(b->x0 - top.x0) < PERFECT && abs32(b->z0 - top.z0) < PERFECT) {
		s32 w = top.x1 - top.x0, l = top.z1 - top.z0;  // "perfect!": snap onto the slab below
		top.x0 = b->x0; top.x1 = b->x0 + w;
		top.z0 = b->z0; top.z1 = b->z0 + l;
		return 2;
	}
	if (origin == LEFT) {
		if (top.x0 < b->x0) { push_ghost(top.x0, b->x0, top.z0, top.z1, top.y, -1, 0); top.x0 = b->x0; }
		else                { push_ghost(b->x1, top.x1, top.z0, top.z1, top.y, 1, 0);  top.x1 = b->x1; }
	} else {
		if (top.z0 < b->z0) { push_ghost(top.x0, top.x1, top.z0, b->z0, top.y, 0, -1); top.z0 = b->z0; }
		else                { push_ghost(top.x0, top.x1, b->z1, top.z1, top.y, 0, 1);  top.z1 = b->z1; }
	}
	return 1;
}

static int a_pressed;   // A/Start this frame, consumed by the first state that uses it

static int update_play(void)
{
	int stop = a_pressed;
	a_pressed = 0;
	if (key_is_down(KEY_LEFT | KEY_L)) angle += 1;
	if (key_is_down(KEY_RIGHT | KEY_R)) angle -= 1;
	if (angle >= 360) angle -= 360;
	if (angle < 0) angle += 360;

	if (target_y < blend_y)
		target_y += RISE;

	if (stop) {
		int r = drop();
		if (!r) {
			combo = 0;
			sfx_over();
			return 1;  // game over
		}
		if (r == 2) sfx_perfect(++combo);
		else { combo = 0; sfx_cut(); sfx_drop(); }
		points++;
		for (int i = STACKLEN - 1; i > 0; i--)
			stack[i] = stack[i - 1];
		stack[0] = top;
		blend_y += SLAB;
		top.y += SLAB;
		origin = (origin + 1) % 2;
		spawn_axis();
		random_colour(&top);
	}

	s32 *a0 = origin == LEFT ? &top.x0 : &top.z0;
	s32 *a1 = origin == LEFT ? &top.x1 : &top.z1;
	*a0 += direction * SLIDE;
	*a1 += direction * SLIDE;
	s32 c2 = *a0 + *a1;  // twice the centre
	if (c2 < -2 * ORIGIN_OFFSET || c2 > 2 * ORIGIN_OFFSET) {
		set_centre(a0, a1, direction * ORIGIN_OFFSET);
		direction = -direction;
		sfx_tick();
	}
	return 0;
}

static int update_reset(void)
{
	if (!reset_scroll && clear_a != 0) {
		clear_a -= 5;            // clearttl -= 3 * dt, alpha = clearttl * 100
		if (clear_a < 1) clear_a = 0;
		return 0;
	} else if (!reset_scroll) {
		// camera twice as high as the start, fresh tower, then scroll down to it
		target_y = CAM_START_Y;
		angle = 45;
		new_stack();
		top_mode = TOP_HIDDEN;  // nothing extra while the fresh tower scrolls up
		nghosts = 0;
		clear_a = 255;
		reset_scroll = 1;
	}
	if (target_y > 0) {
		target_y -= SCROLL;
		if (points > 0)
			points = points * (target_y + 20) / CAM_START_Y;  // points *= (cam.y - 6 + .01) / 6
		return 0;
	}
	points = 0;
	target_y = 0;
	blend_y = 0;
	top_mode = TOP_SLIDING;
	return 1;
}


// ---------------------------------------------------------------------------------------------
// High scores: a top-10 table with initials in cartridge SRAM (8-bit bus: byte accesses only).
// Layout: "GSRX", version 1, last initials (3), count, 10 x {initials (3), score (u32 LE)}, then a
// Fletcher-16 of everything before it. Anything that fails the check (blank 0xFF, garbage, another
// game's data) reads as an empty table; the chip is only written when a score is entered.
// mGBA (and flash carts) pick the save type from this ID string in the ROM.
__attribute__((aligned(4))) const char sram_id[] = "SRAM_V113";

#define NSCORES 10
#define SAVE_LEN (4 + 1 + 3 + 1 + NSCORES * 7)
typedef struct { char ini[3]; u32 score; } hs_t;
static hs_t scores[NSCORES];
static int nscores;
static char last_ini[3] = {'A', 'A', 'A'};
static int new_rank = -1;          // the row just entered (highlighted), -1 = none
static char entry[3];              // initials being entered
static int entry_pos;

static COLD(fletcher16) u16 fletcher16(const u8 *d, int n)
{
	u32 a = 0, b = 0;
	for (int i = 0; i < n; i++) { a = (a + d[i]) % 255; b = (b + a) % 255; }
	return (u16)((b << 8) | a);
}

static COLD(valid_ini) int valid_ini(const char *c)
{
	for (int i = 0; i < 3; i++) if (c[i] < 'A' || c[i] > 'Z') return 0;
	return 1;
}

static COLD(scores_load) void scores_load(void)
{
	u8 buf[SAVE_LEN + 2];
	vu8 *sram = (vu8 *)MEM_SRAM;
	for (int i = 0; i < SAVE_LEN + 2; i++) buf[i] = sram[i];
	nscores = 0;
	u16 sum = buf[SAVE_LEN] | (buf[SAVE_LEN + 1] << 8);
	if (memcmp(buf, "GSRX", 4) || buf[4] != 1 || buf[8] > NSCORES || fletcher16(buf, SAVE_LEN) != sum)
		return;
	if (valid_ini((char *)buf + 5)) memcpy(last_ini, buf + 5, 3);
	for (int i = 0; i < buf[8]; i++) {
		const u8 *e = buf + 9 + i * 7;
		u32 v = e[3] | (e[4] << 8) | (e[5] << 16) | ((u32)e[6] << 24);
		if (!valid_ini((const char *)e) || v > 999999 || (i && v > scores[i - 1].score)) { nscores = 0; return; }
		memcpy(scores[i].ini, e, 3);
		scores[i].score = v;
		nscores = i + 1;
	}
}

static COLD(scores_save) void scores_save(void)
{
	u8 buf[SAVE_LEN + 2];
	memset(buf, 0, sizeof(buf));
	memcpy(buf, "GSRX", 4);
	buf[4] = 1;
	memcpy(buf + 5, last_ini, 3);
	buf[8] = nscores;
	for (int i = 0; i < nscores; i++) {
		u8 *e = buf + 9 + i * 7;
		memcpy(e, scores[i].ini, 3);
		u32 v = scores[i].score;
		e[3] = v; e[4] = v >> 8; e[5] = v >> 16; e[6] = v >> 24;
	}
	u16 sum = fletcher16(buf, SAVE_LEN);
	buf[SAVE_LEN] = sum; buf[SAVE_LEN + 1] = sum >> 8;
	vu8 *sram = (vu8 *)MEM_SRAM;
	for (int i = 0; i < SAVE_LEN + 2; i++) sram[i] = buf[i];
}

static COLD(qualifies) int qualifies(int p)
{
	return p > 0 && (nscores < NSCORES || (u32)p > scores[NSCORES - 1].score);
}

static COLD(scores_insert) void scores_insert(const char *ini, int p)
{
	int r = 0;
	while (r < nscores && scores[r].score >= (u32)p) r++;   // ties: the older score stays ahead
	if (r >= NSCORES) return;
	int n = nscores < NSCORES ? nscores + 1 : NSCORES;
	for (int i = n - 1; i > r; i--) scores[i] = scores[i - 1];
	memcpy(scores[r].ini, ini, 3);
	scores[r].score = p > 999999 ? 999999 : p;
	nscores = n;
	new_rank = r;
	memcpy(last_ini, ini, 3);
	scores_save();
}

// Initials: Up/Down change the letter, Right/A next, Left/B back; A on the last one saves.
static int update_entry(void)
{
	if (key_hit(KEY_UP)) { entry[entry_pos] = entry[entry_pos] == 'Z' ? 'A' : entry[entry_pos] + 1; sfx_letter(); }
	if (key_hit(KEY_DOWN)) { entry[entry_pos] = entry[entry_pos] == 'A' ? 'Z' : entry[entry_pos] - 1; sfx_letter(); }
	if ((key_hit(KEY_LEFT) || key_hit(KEY_B)) && entry_pos > 0) { entry_pos--; sfx_blip(); }
	if (key_hit(KEY_RIGHT) && entry_pos < 2) { entry_pos++; sfx_blip(); }
	if (key_hit(KEY_A | KEY_START)) {
		if (entry_pos < 2) { entry_pos++; sfx_blip(); return 0; }
		scores_insert(entry, points);
		sfx_confirm();
		return 1;
	}
	return 0;
}

// The missed slab falls past the tower, speeding up, and fades into the background.
static void falling_update(void)
{
	if (top_mode != TOP_FALLING) return;
	fall_v += 6;                 // 0.003 units per frame per frame
	top.y -= fall_v;
	fall_a -= 6;
	if (fall_a <= 0) top_mode = TOP_HIDDEN;
}

// ---------------------------------------------------------------------------------------------
// Text (sprites over the bitmap): a small 5x7 font, and the same doubled for the big titles.

static const char font_chars[] = "0123456789:.!-%_<>ABCDEFGHIJKLMNOPQRSTUVWXYZabcdegiklnoprstuxy";
static const u8 font_rows[][7] = {
	{0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E},
	{0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}, {0x1F,0x02,0x04,0x02,0x01,0x11,0x0E},
	{0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E},
	{0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}, {0x1F,0x01,0x02,0x04,0x08,0x08,0x08},
	{0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C},
	{0x00,0x0C,0x0C,0x00,0x0C,0x0C,0x00}, {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C},
	{0x04,0x04,0x04,0x04,0x04,0x00,0x04}, {0x00,0x00,0x00,0x1F,0x00,0x00,0x00},
	{0x18,0x19,0x02,0x04,0x08,0x13,0x03}, {0x00,0x00,0x00,0x00,0x00,0x00,0x1F},
	{0x02,0x04,0x08,0x10,0x08,0x04,0x02}, {0x08,0x04,0x02,0x01,0x02,0x04,0x08},
	{0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}, {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E},
	{0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}, {0x1C,0x12,0x11,0x11,0x11,0x12,0x1C},
	{0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}, {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10},
	{0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}, {0x11,0x11,0x11,0x1F,0x11,0x11,0x11},
	{0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}, {0x07,0x02,0x02,0x02,0x02,0x12,0x0C},
	{0x11,0x12,0x14,0x18,0x14,0x12,0x11}, {0x10,0x10,0x10,0x10,0x10,0x10,0x1F},
	{0x11,0x1B,0x15,0x15,0x11,0x11,0x11}, {0x11,0x11,0x19,0x15,0x13,0x11,0x11},
	{0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}, {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10},
	{0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}, {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11},
	{0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}, {0x1F,0x04,0x04,0x04,0x04,0x04,0x04},
	{0x11,0x11,0x11,0x11,0x11,0x11,0x0E}, {0x11,0x11,0x11,0x11,0x11,0x0A,0x04},
	{0x11,0x11,0x11,0x15,0x15,0x15,0x0A}, {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11},
	{0x11,0x11,0x0A,0x04,0x04,0x04,0x04}, {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F},
	{0x00,0x00,0x0E,0x01,0x0F,0x11,0x0F}, {0x10,0x10,0x16,0x19,0x11,0x11,0x1E},
	{0x00,0x00,0x0E,0x10,0x10,0x11,0x0E}, {0x01,0x01,0x0D,0x13,0x11,0x11,0x0F},
	{0x00,0x00,0x0E,0x11,0x1F,0x10,0x0E}, {0x00,0x0F,0x11,0x11,0x0F,0x01,0x0E},
	{0x04,0x00,0x0C,0x04,0x04,0x04,0x0E}, {0x10,0x10,0x12,0x14,0x18,0x14,0x12},
	{0x0C,0x04,0x04,0x04,0x04,0x04,0x0E}, {0x00,0x00,0x16,0x19,0x11,0x11,0x11},
	{0x00,0x00,0x0E,0x11,0x11,0x11,0x0E}, {0x00,0x00,0x1E,0x11,0x1E,0x10,0x10},
	{0x00,0x00,0x16,0x19,0x10,0x10,0x10}, {0x00,0x00,0x0E,0x10,0x0E,0x01,0x1E},
	{0x08,0x08,0x1C,0x08,0x08,0x09,0x06}, {0x00,0x00,0x11,0x11,0x11,0x13,0x0D},
	{0x00,0x00,0x11,0x0A,0x04,0x0A,0x11}, {0x00,0x11,0x11,0x11,0x0F,0x01,0x0E},
};
#define NGLYPHS ((int)sizeof(font_rows) / 7)
#define TILE_SMALL 512                 // OBJ tiles 512+ (mode 4 keeps the lower half for the bitmap); the
                                       // big glyphs are the same tiles at double size (affine matrix 0)
#define PB_BLACK 0
#define PB_WHITE 1
#define PB_LIME  2

static int nobj;
static int text_win;   // also give each glyph an OBJ-window copy (text stays visible outside the piece windows)

static COLD(font_init) void font_init(void)
{
	u32 *small = (u32 *)&tile_mem[4][TILE_SMALL];
	memset32(small, 0, 8 * (TILE_GHOST - TILE_SMALL));
	memset32(&tile_mem[4][TILE_GHOST], 0x11111111, 8 * 8);   // the cut pieces' solid 32x16 block (and 16x16)
	for (int g = 0; g < NGLYPHS; g++) {
		for (int y = 0; y < 7; y++) {
			u32 w = 0;
			for (int x = 0; x < 5; x++)
				if (font_rows[g][y] & (0x10 >> x)) w |= 1u << (x * 4);
			small[g * 8 + y] = w;
		}
	}
	pal_obj_mem[PB_BLACK * 16 + 1] = RGB15(0, 0, 0);
	pal_obj_mem[PB_WHITE * 16 + 1] = RGB15(245 >> 3, 245 >> 3, 245 >> 3);  // RAYWHITE
	pal_obj_mem[PB_LIME * 16 + 1] = RGB15(0, 158 >> 3, 47 >> 3);             // LIME
}

static u8 glyph_of[128];   // character -> glyph index, 0xFF = none (space)

static void text(int x, int y, const char *s, int big, int pb)
{
	for (; *s; s++, x += big ? 12 : 6) {
		int g = (u8)*s < 128 ? glyph_of[(u8)*s] : 0xFF;
		if (g == 0xFF || nobj >= 128) continue;
		OBJ_ATTR *o = &oam_next[nobj++];
		// big: the 8x8 glyph at double size in a 16x16 box (affine matrix 0 scales by 2)
		o->attr0 = (y & 0xFF) | ATTR0_SQUARE | ATTR0_4BPP | (big ? ATTR0_AFF_DBL : 0);
		o->attr1 = (x & 0x1FF) | ATTR1_SIZE_8 | (big ? ATTR1_AFF_ID(0) : 0);
		o->attr2 = (TILE_SMALL + g) | ATTR2_PALBANK(pb);
		if (text_win && nobj < 128) {
			OBJ_ATTR *w = &oam_next[nobj++];   // (attr0-2 only: attr3 holds the affine matrices)
			w->attr0 = o->attr0 | ATTR0_WINDOW;
			w->attr1 = o->attr1;
			w->attr2 = o->attr2;
		}
	}
}

static void itoa_(int v, char *out)
{
	char tmp[12];
	int n = 0;
	if (v < 0) { *out++ = '-'; v = -v; }
	do { tmp[n++] = '0' + v % 10; v /= 10; } while (v);
	while (n) *out++ = tmp[--n];
	*out = 0;
}

// ---------------------------------------------------------------------------------------------
// Per-frame scene: boxes, palette, sprites

static void add_box(s32 x0, s32 x1, s32 z0, s32 z1, s32 y, int kind, int colour, int fill, int edgebits)
{
	box_t *b = &boxes[nboxes++];
	b->x0 = x0; b->x1 = x1; b->z0 = z0; b->z1 = z1;
	b->y0 = y - SLAB / 2 - target_y;
	b->y1 = y + SLAB / 2 - target_y;
	b->kind = kind; b->colour = colour; b->fill = fill; b->edgebits = edgebits;
	b->covered = 0;
}

static inline int lerp8(int d, int s, int a) { return d + (((s - d) * a * 257 + 32768) >> 16); }  // a/255, no division

static void build_frame(void)
{
	nboxes = 0;
	for (int i = 0; i < STACKLEN; i++)
	{
		add_box(stack[i].x0, stack[i].x1, stack[i].z0, stack[i].z1, stack[i].y, BOX_OPAQUE, PAL_STACK + i, 0, 0);
		if (i > 0) {
			box_t *b = &boxes[nboxes - 1];
			b->covered = 1;
			b->cx0 = stack[i - 1].x0; b->cx1 = stack[i - 1].x1;
			b->cz0 = stack[i - 1].z0; b->cz1 = stack[i - 1].z1;
		}
	}

	// Ghost alphas, as the original's but over FADE_FRAMES: fill 60..0 of 255 (RAYWHITE), edges 4x that
	// (LIGHTGRAY). Each piece's fill is its own sprites' brightness; each edge slot follows its piece.
	int ae[2] = {0, 0};
	if (state != MENU && state != SCORES) {
		ghosts_update();
		for (int i = 0; i < nghosts; i++) {
			ghost_t *g = &ghosts[i];
			if (g->ttl > TTL_END) continue;
			int a = ghost_alpha(g);
			// Edge alpha quantised to steps the 15-bit palette can show anyway, so the blended palette is
			// rebuilt a few times per second rather than every frame. Edges fainter than half (the
			// second half of the fade) aren't drawn: over the background their colour is approximate.
			ae[g->slot] = (a * 4) & ~15;
			g->box = nboxes;
			add_box(g->x0, g->x1, g->z0, g->z1, g->y, BOX_GHOST, 0, (a * FILL_LEVELS + 30) / 60,
			        a * 4 < 128 ? 0 : (g->slot ? OV_EDGE_B : OV_EDGE_A));
			boxes[g->box].lod_prev = g->lod;
			boxes[g->box].cost_whole = g->cost_whole;
		}
		falling_update();
		if (top_mode != TOP_HIDDEN && state != SCORES)
			add_box(top.x0, top.x1, top.z0, top.z1, top.y, BOX_OPAQUE, PAL_TOP, 0, 0);
	}

	// Palette: base colours, then every overlay combination blended in.
	u8 base[32][3];
	int sa = (state == RESET && !reset_scroll) ? clear_a : 255;  // stack fade (towards white)
	for (int i = 0; i < 32; i++) base[i][0] = base[i][1] = base[i][2] = 255;
	for (int c = 0; c < 3; c++) base[PAL_EDGE][c] = lerp8(255, 200, sa);
	// a falling (missed) slab fades towards the dark grey of the background below the tower
	int ta = top_mode == TOP_FALLING ? fall_a : 255;
	base[PAL_TOP][0] = lerp8(60, top.r, ta); base[PAL_TOP][1] = lerp8(60, top.g, ta); base[PAL_TOP][2] = lerp8(60, top.b, ta);
	for (int i = 0; i < STACKLEN; i++) {
		base[PAL_STACK + i][0] = lerp8(255, stack[i].r, sa);
		base[PAL_STACK + i][1] = lerp8(255, stack[i].g, sa);
		base[PAL_STACK + i][2] = lerp8(255, stack[i].b, sa);
	}
	// Recompute the blended entries only when something they depend on changed.
	static u8 last_base[32][3];
	static int last_a[3] = {-1, -1, -1};
	// the background's grey where the youngest piece is (its edges blend with it there)
	int gy = r_ghost_cy < 0 ? 0 : r_ghost_cy > 159 ? 159 : r_ghost_cy;
	int gx = r_ghost_cx < 0 ? 0 : r_ghost_cx > 239 ? 239 : r_ghost_cx;
	int gz = (gx >= 120 ? gx - 120 : 119 - gx) / 15;
	int gbg = ((bg_rows[gy][gz * 2] & 31) + (bg_rows[gy][gz * 2 + 1] & 31)) << 2;
	if (!ae[0] && !ae[1]) gbg = last_a[0];   // (no edges: the grey under them doesn't matter)
	if (gbg != last_a[0] || ae[0] != last_a[1] || ae[1] != last_a[2] || memcmp(base, last_base, sizeof(base))) {
		u32 tp = timer_now();
		r_palette((const u8 (*)[3])base, ae[0], ae[1], gbg, pal_next);
		perf.c_pal = timer_now() - tp;
		memcpy(last_base, base, sizeof(base));
		last_a[0] = gbg; last_a[1] = ae[0]; last_a[2] = ae[1];
	}

	// Text: the original's DrawText calls at 1/3 scale (640x480 -> 240x160). Rebuilt when it changes.
	static int last_key[6] = {-1, -1, -1, -1, -1, -1};
	static int last_nobj = 128;
	int key[6] = {state, points, debug ? (int)(perf.last_cycles * 100 / 280896) : -1, menu_sel,
	              entry_pos | (entry[0] << 8) | (entry[1] << 16) | (entry[2] << 24), (vblanks >> 4) & 1};
	if (!memcmp(key, last_key, sizeof(key)))
		goto text_done;
	memcpy(last_key, key, sizeof(key));
	u32 tt = timer_now();
	nobj = 0;
	text_win = state == PLAY || state == OVER || state == RESET;   // where cut pieces can be
	char buf[24];
	int blink = key[5];
	if (state == MENU) {
		text(20, 22, "gubrstack:", 1, PB_WHITE);
		text(56, 40, "redux", 1, PB_WHITE);
		text(56, 47, "_____", 1, PB_WHITE);
		text(32, 76, "Play", 1, PB_WHITE);
		text(32, 96, "Scores", 1, PB_WHITE);
		text(18, menu_sel ? 96 : 76, ">", 1, PB_WHITE);
	} else if (state == SCORES || state == TABLE) {
		text(54, 8, "HIGH SCORES", 0, PB_WHITE);
		if (!nscores)
			text(72, 70, "NO SCORES YET", 0, PB_WHITE);
		for (int i = 0; i < nscores; i++) {
			int y = 24 + i * 12, pb = i == new_rank && blink ? PB_LIME : PB_WHITE;  // the new row flashes
			itoa_(i + 1, buf);
			text(i < 9 ? 66 : 60, y, buf, 0, pb);
			char ini[4] = {scores[i].ini[0], scores[i].ini[1], scores[i].ini[2], 0};
			text(84, y, ini, 0, pb);
			itoa_(scores[i].score, buf);
			text(174 - 6 * (int)strlen(buf), y, buf, 0, pb);
		}
		if (state == TABLE && new_rank < 0) {
			strcpy(buf, "Points: ");
			itoa_(points, buf + 8);
			text(84, 148, buf, 0, PB_WHITE);
		}
	} else if (state == ENTRY) {
		text(36, 30, "NEW HIGH SCORE", 0, PB_WHITE);
		itoa_(points, buf);
		text(120 - 6 * (int)strlen(buf), 46, buf, 1, PB_LIME);
		for (int i = 0; i < 3; i++) {
			char c[2] = {entry[i], 0};
			text(96 + i * 18, 80, c, 1, i == entry_pos ? PB_LIME : PB_WHITE);
		}
		if (blink) text(96 + entry_pos * 18, 92, "-", 1, PB_LIME);
		text(42, 120, "UP DOWN  LETTER", 0, PB_WHITE);
		text(42, 132, "A  NEXT   B  BACK", 0, PB_WHITE);
	} else {
		strcpy(buf, "Points: ");
		itoa_(points, buf + 8);
		text(3, 13, buf, 0, PB_BLACK);
		if (state == OVER)
			text(33, 33, "GAME OVER", 1, PB_BLACK);
	}
	if (debug) {
		// DrawFPS at (10, 10), plus the CPU share of the last frame
		u32 f = perf.last_cycles;
		int fps = f <= 280896 ? 60 : f <= 2 * 280896 ? 30 : 20;
		itoa_(fps, buf);
		strcat(buf, " FPS");
		text(3, 3, buf, 0, PB_LIME);
		itoa_(f * 100 / 280896, buf);
		strcat(buf, "%");
		text(200, 3, buf, 0, PB_LIME);
	}
	for (int i = nobj; i < last_nobj; i++)
		oam_next[i].attr0 = ATTR0_HIDE;
	last_nobj = nobj;
	perf.c_text = timer_now() - tt;
text_done:

	bldy_next = (state == SCORES || state == TABLE || state == ENTRY) ? 11 : 0;
	view.sin_a = sin_q14[angle];
	view.cos_a = sin_q14[(angle + 90) % 360];
}

// ---------------------------------------------------------------------------------------------

// Cycles since boot (timers 2+3 cascaded at 16.78 MHz).
static u32 timer_now(void)
{
	u32 hi, lo;
	do {
		hi = REG_TM3D;
		lo = REG_TM2D;
	} while (hi != REG_TM3D);
	return (hi << 16) | lo;
}

static void vblank_isr(void)
{
	vblanks++;
	if (frame_ready) {
		REG_DISPCNT ^= DCNT_PAGE;
		memcpy32(&pal_bg_mem[16], &pal_next[16], 240 / 2);
		oam_copy(oam_mem, oam_next, 128);
		for (int i = 0; i < GHOST_MAXP; i++) pal_obj_mem[(GHOST_PB + i) * 16 + 1] = ghost_pal_next[i];
		// Tables darken the scene; otherwise only the cut pieces' sprites blend (always additively, by
		// BLDALPHA, onto the bitmap under them), shown only inside the pieces' windows.
		REG_BLDCNT = bldy_next ? BLD_BUILD(BLD_BG2 | BLD_BACKDROP, BLD_BG2 | BLD_BACKDROP, 3)
		                       : BLD_BUILD(0, BLD_BG2 | BLD_BACKDROP, 0);
		REG_BLDY = bldy_next;
		if (win_next) REG_DISPCNT |= DCNT_WIN0 | DCNT_WIN1 | DCNT_WINOBJ;
		else REG_DISPCNT &= ~(DCNT_WIN0 | DCNT_WIN1 | DCNT_WINOBJ);
		winh_active = win_next ? winh_next : 0;
		frame_ready = 0;
	}
	// The windows' left/right edges, one table row per scanline (as the background palette below).
	REG_DMA1CNT = 0;
	if (winh_active) {
		REG_WIN0H = winh_active[0] & 0xFFFF;
		REG_WIN1H = winh_active[0] >> 16;
		REG_DMA1SAD = (u32)&winh_active[1];
		REG_DMA1DAD = (u32)&REG_WIN0H;
		REG_DMA1CNT = DMA_ENABLE | DMA_AT_HBLANK | DMA_REPEAT | DMA_DST_RELOAD | DMA_32 | 1;
	}
	// Background gradient: entries 0..15 from bg_rows, one row per scanline.
	REG_DMA0CNT = 0;
	memcpy32(pal_bg_mem, bg_rows[0], 8);
	REG_DMA0SAD = (u32)bg_rows[1];
	REG_DMA0DAD = (u32)pal_bg_mem;
	REG_DMA0CNT = DMA_ENABLE | DMA_AT_HBLANK | DMA_REPEAT | DMA_DST_RELOAD | DMA_32 | 8;
}

int main(void)
{
	REG_WAITCNT = WS_STANDARD;  // ROM 3/1 wait states with prefetch
	REG_DISPCNT = DCNT_MODE4 | DCNT_BG2 | DCNT_OBJ | DCNT_OBJ_1D | DCNT_BLANK;
	// Semi-transparent sprites (the cut pieces' fills) add their colour to the bitmap under them.
	REG_BLDALPHA = BLDA_BUILD(16, 16);
	REG_BLDCNT = BLD_BUILD(0, BLD_BG2 | BLD_BACKDROP, 0);
	// The pieces' windows: full height, spans per scanline (HBlank DMA); sprites only inside them and
	// inside the OBJ window (the text's own copies), so the text shows everywhere.
	REG_WIN0V = 160; REG_WIN1V = 160;   // top 0, bottom 160
	memset32(winh, 0, sizeof(winh) / 4);
	REG_WININ = WIN_BUILD(WIN_BG2 | WIN_OBJ | WIN_BLD, WIN_BG2 | WIN_OBJ | WIN_BLD);
	REG_WINOUT = WIN_BUILD(WIN_BG2 | WIN_BLD, WIN_BG2 | WIN_OBJ | WIN_BLD);
	memset32((void *)&perf, 0, sizeof(perf) / 4);
	perf.magic = 0x4B545347;  // "GSTK"
	for (int i = 0; i <= 90; i++) {
		s16 v = (s16)lroundf(sinf(i * 3.14159265f / 180.0f) * 16384.0f);
		sin_q14[i] = sin_q14[180 - i] = v;
		sin_q14[(180 + i) % 360] = sin_q14[(360 - i) % 360] = -v;
	}
	bg_init();
	r_init();
	font_init();
	hue_init();
	memset(glyph_of, 0xFF, sizeof(glyph_of));
	for (int g = 0; font_chars[g]; g++) glyph_of[(u8)font_chars[g]] = g;
	oam_init(oam_next, 128);
	oam_init(oam_mem, 128);
	// Affine matrix 0: scale by 2 (the big glyphs).
	OBJ_AFFINE *aff = (OBJ_AFFINE *)oam_next;
	aff[0].pa = aff[0].pd = 0x80;
	aff[0].pb = aff[0].pc = 0;
	REG_TM2CNT = 0; REG_TM3CNT = 0;
	REG_TM2D = 0; REG_TM3D = 0;
	REG_TM3CNT = TM_CASCADE | TM_ENABLE;
	REG_TM2CNT = TM_FREQ_1 | TM_ENABLE;

	origin = rnd() & 1;
	new_stack();
	top_mode = TOP_SLIDING;
	scores_load();
	sfx_init();
	if (sram_id[0] != 'S') for (;;);  // keeps the save ID in the ROM

	irq_init(NULL);
	irq_add(II_VBLANK, vblank_isr);

	// Draw the first frame into the back page before showing anything.
	int first = 1;
	for (;;) {
		u32 t0 = timer_now();
		key_poll();
		if (key_hit(KEY_SELECT)) debug ^= 1;
		a_pressed = key_hit(KEY_A | KEY_START) != 0;
		rnd();  // the sequence also depends on how long the title waits

		// The original's main loop, state by state, plus the title menu and the score tables.
		sfx_update();
		if (state == MENU) {
			if (key_hit(KEY_UP) && menu_sel) { menu_sel = 0; sfx_blip(); }
			if (key_hit(KEY_DOWN) && !menu_sel) { menu_sel = 1; sfx_blip(); }
			if (a_pressed) {
				a_pressed = 0;
				sfx_confirm();
				if (menu_sel == 0) {
					rng ^= vblanks * 2654435761u;  // seed from how long the title waited
					if (!rng) rng = 1;
					combo = 0;
					new_rank = -1;
					state = PLAY;
				} else {
					new_rank = -1;
					state = SCORES;
				}
			}
		} else if (state == SCORES) {
			if (a_pressed || key_hit(KEY_B)) { a_pressed = 0; sfx_blip(); state = MENU; }
		}
		if (state == PLAY && update_play()) {
			state = OVER;
		} else if (state == OVER && a_pressed) {
			a_pressed = 0;
			if (qualifies(points)) {
				memcpy(entry, last_ini, 3);
				entry_pos = 0;
				sfx_fanfare();
				state = ENTRY;
			} else {
				new_rank = -1;
				sfx_blip();
				state = TABLE;
			}
		} else if (state == ENTRY) {
			a_pressed = 0;
			if (update_entry()) state = TABLE;
		} else if (state == TABLE && a_pressed) {
			a_pressed = 0;
			sfx_blip();
			reset_scroll = 0;
			clear_a = 255;
			state = RESET;
		} else if (state == RESET && update_reset()) {
			state = MENU;
		}

		u32 ta = timer_now();
		build_frame();
		u32 tb = timer_now();
		u8 *back = (REG_DISPCNT & DCNT_PAGE) ? (u8 *)MEM_VRAM : (u8 *)(MEM_VRAM + 0xA000);
		r_clear(back);
		u32 tc = timer_now();
#if defined(PROFILE) || defined(PROFILE_GUARD)
		prof[0] = prof[1] = prof[2] = prof[3] = 0;
#endif
		// Everything (game, palette, clear, drawing) inside FRAME_LIMIT cycles of the frame's start: the
		// renderer thins out the cut pieces when they would not fit.
		// The cut pieces' sprites go at the end of OAM, behind the text (none under the tables, which
		// darken the scene).
		static int ghost_obj_last;
		u32 *wt = winh[back == (u8 *)MEM_VRAM ? 0 : 1];
		ghost_out_t go = {oam_next, bldy_next ? 0 : 128 - nobj, wt, {0}, 0, 0};
		int gobj = r_boxes(back, &view, boxes, nboxes, t0 + FRAME_LIMIT, &go);
		win_next = go.windows;
		winh_next = wt;
		for (int i = gobj; i < ghost_obj_last; i++)
			if (127 - i >= nobj) oam_next[127 - i].attr0 = ATTR0_HIDE;
		ghost_obj_last = gobj;
		for (int i = 0; i < GHOST_MAXP; i++) {   // level 0..FILL_LEVELS: r, g, b rounded apart (thirds)
			int l = go.pal[i];
			ghost_pal_next[i] = RGB15((l + 1) / 3, (l + 2) / 3, l / 3);
		}
		for (int i = 0; i < nghosts; i++)
			if (ghosts[i].ttl <= TTL_END) {
				ghost_t *g = &ghosts[i];
				g->lod = boxes[g->box].lod_prev;
				g->cost_whole = boxes[g->box].cost_whole;
				perf.lod_n[g->lod]++;
			}
#if defined(PROFILE) || defined(PROFILE_GUARD)
		for (int i = 0; i < 4; i++) perf.prof[i] = prof[i];
#endif

		u32 t1 = timer_now();
		perf.c_update = ta - t0;
		perf.c_build = tb - ta;
		perf.c_clear = tc - tb;
		perf.c_boxes = t1 - tc;
		u32 dt = t1 - t0;
		perf.frames++;
		perf.last_cycles = dt;
		if (perf.frames > 2) {
			if (dt > perf.max_cycles) perf.max_cycles = dt;
			perf.sum_cycles += dt;
			perf.measured++;
		}
		perf.state = state;
		perf.points = points;
		perf.angle = angle;
		perf.boxes = nboxes;
		perf.vblanks = vblanks;
		perf.ghosts = nghosts;
		perf.target_y = target_y;
		{ extern s32 guard_dbg[4]; for (int i = 0; i < 4; i++) perf.guard[i] = guard_dbg[i]; }
		for (int i = 0; i < 4; i++) {
			int k = nghosts - 1 - i;
			perf.gdbg[i] = k < 0 ? 0 : (u32)(ghosts[k].ttl & 0xFFF) | (ghosts[k].lod << 12) |
			               ((u32)ghosts[k].box << 18) | ((u32)ghosts[k].slot << 24) | (1u << 25);
		}
		perf.origin = origin;
		perf.top_c = origin == LEFT ? top.x0 + top.x1 : top.z0 + top.z1;
		perf.base_c = origin == LEFT ? stack[0].x0 + stack[0].x1 : stack[0].z0 + stack[0].z1;
		perf.top_w = origin == LEFT ? top.x1 - top.x0 : top.z1 - top.z0;

		frame_ready = 1;
		if (first) {
			REG_DISPCNT &= ~DCNT_BLANK;
			first = 0;
		}
		VBlankIntrWait();
	}
}
