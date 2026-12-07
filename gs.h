// gubrstack GBA: shared definitions between the game (main.c, Thumb, ROM) and the renderer
// (render.iwram.c, ARM, IWRAM).
#ifndef GS_H
#define GS_H

#include <tonc_types.h>

// World units: 1 raylib unit = 2000. Every constant of the original's 60 fps feel is a whole number here
// (slide 0.05/frame = 100, ghost drift 0.002/frame = 4, camera rise 0.01/frame = 20, slab 0.5 = 1000).
#define U 2000

// Mode 4 palette layout (8-bit pixels). Bits 0-4: base colour; bits 6/7: cut-piece edge overlay for
// edge slot A/B, drawn by OR-ing the bits into what is already there, so the palette does the alpha
// blend: entry (base | bits) = base blended with the edge colour. Bit 5 is unused (the fills of the cut
// pieces are sprites, render.iwram.c).
#define PAL_BG0      0   // 0..15: background (8 zones x 2 dither phases), rewritten every scanline by HDMA
#define PAL_EDGE     16  // the light grey wire edges of the stack and the moving slab
#define PAL_TOP      17  // the moving slab
#define PAL_STACK    18  // 18..27: stack[0..9]
#define OV_EDGE_A    0x40
#define OV_EDGE_B    0x80

// Cut-piece fills: a hardware window each (its shape, per scanline) lit by semi-transparent sprites of
// one solid tile, blended additively (BLDALPHA 16/16), one OBJ palette bank per piece holding its
// brightness: FILL_LEVELS steps from invisible to full (60/255 of white, the original's fill alpha), a
// third of a 15-bit grey level each (r, g, b rounded apart). render.iwram.c.
#define FILL_LEVELS  21
#define GHOST_PB     3   // OBJ palette banks GHOST_PB, GHOST_PB + 1: window 0's piece, window 1's
#define GHOST_MAXP   2   // pieces with a fill (a window) a frame
#define TILE_GHOST   576 // OBJ tiles 576..583: the solid 32x16 block the piece sprites use (16x16: the first 4)

enum { BOX_OPAQUE = 0, BOX_GHOST = 1 };

typedef struct {
	s32 x0, x1, y0, y1, z0, z1; // world units, y relative to the camera target
	u8 kind;                    // BOX_OPAQUE: fill with colour, edges PAL_EDGE; BOX_GHOST: cut piece
	u8 colour;                  // opaque: palette index of the fill
	u8 fill;                    // ghost: fill brightness 0..FILL_LEVELS (a sprite), 0 = none
	u8 edgebits;                // ghost: OR mask for the edges (OV_EDGE_x), 0 = none
	u8 covered;                 // opaque stack slab with another stack slab on top, footprint below
	u8 lod_prev;                // cut piece: the detail it was drawn with last frame (in: from the ghost; out: this frame's)
	s32 cost_whole;             // cut piece: cycles it last took to draw with its edges, 0 = not yet (in/out)
	s32 cx0, cx1, cz0, cz1;     // covered: the footprint of the slab on top (inside this one's)
} box_t;

typedef struct {
	s32 sin_a, cos_a; // camera azimuth, Q14
} view_t;

#define IWRAM_CALL __attribute__((long_call))

IWRAM_CALL void r_clear(u8 *page);
IWRAM_CALL void r_init(void);
// What r_boxes hands back for the cut pieces: sprites written downwards from oam[127] (at most oam_free
// of them), each piece's brightness (0..FILL_LEVELS), the windows in use (bits) and their scanline
// table (161 words, see win_finish).
typedef struct {
	OBJ_ATTR *oam;
	int oam_free;
	u32 *winh;
	u16 pal[GHOST_MAXP];
	u32 windows;
	int page;   // (renderer's own: which page's table winh is)
} ghost_out_t;

IWRAM_CALL int r_boxes(u8 *page, const view_t *v, box_t *boxes, int n, u32 deadline, ghost_out_t *go);  // -> sprites used
IWRAM_CALL void r_palette(const u8 (*base)[3], int ae0, int ae1, int gbg, u16 *out);
extern int r_ghost_cx, r_ghost_cy;
void bg_init(void);

// sound.c
void sfx_init(void);
void sfx_update(void);
void sfx_stop(void);
void sfx_tick(void);
void sfx_drop(void);
void sfx_cut(void);
void sfx_perfect(int combo);
void sfx_over(void);
void sfx_blip(void);
void sfx_letter(void);
void sfx_confirm(void);
void sfx_fanfare(void);

extern u16 bg_rows[161][16];  // per-scanline background colours (HDMA source), row 160 = padding
extern u32 bg_pattern[2][60]; // the two dithered row patterns the back buffer is cleared with

#endif
