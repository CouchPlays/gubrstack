// gubrstack GBA: the background.
//
// The original draws a "skybox": a cylinder (radius 9, height 20, culling off) around the tower,
// textured with GenImageGradientH(BLACK -> WHITE). raylib's GenMeshCylinder maps the texture's u to
// the cylinder's height, so the inside wall is black at the bottom (13 units below the camera target)
// and white at the top (7 above), and the cylinder moves with the target. Seen from inside, through
// the 20 degree camera, that is a grey gradient, lighter at the top and towards the sides, which
// never changes with the orbit (the cylinder is round and the texture constant around it). It is
// drawn after the slabs, so it only shows where nothing else was drawn.
//
// Here: for each scanline and each of 8 column zones per half (the picture is left/right symmetric),
// the wall's brightness at the zone's centre, as a pair of 15-bit greys that a checkerboard dither
// mixes to about 6 bits. The back buffer is cleared to fixed zone/phase indices (bg_pattern) and an
// HBlank DMA rewrites palette entries 0..15 from bg_rows every line. Computed once at boot (float).
#include <math.h>
#include <tonc.h>
#include "gs.h"

EWRAM_DATA u16 bg_rows[161][16];
IWRAM_DATA u32 bg_pattern[2][60] __attribute__((aligned(4)));

static float wall(float px, float py)
{
	// Camera at azimuth 0: position (R, 6, 0) relative to the target, looking at it.
	const float invF = 0.0022040873f;  // tan(10 deg) / 80
	const float R = 6.0f * 1.41421356f, cp = 0.81649658f, sp = 0.57735027f;
	float x = (px - 120.0f) * invF, y = -(py - 80.0f) * invF;
	// forward (-cp, -sp, 0), right (0, 0, -1), up (-sp, cp, 0)
	float dx = -cp - y * sp, dy = -sp + y * cp, dz = -x;
	float a = dx * dx + dz * dz, b = 2.0f * R * dx, c = R * R - 81.0f;
	float t = (-b + sqrtf(b * b - 4.0f * a * c)) * 0.5f / a;
	float h = 6.0f + t * dy;            // height relative to the target
	float v = (h + 13.0f) * (255.0f / 20.0f);
	if (v < 0.0f) v = 0.0f;
	if (v > 255.0f) v = 255.0f;
	return v;
}

void bg_init(void)
{
	// The wall exactly every 8th line, linear in between (the curve is smooth; soft float is slow).
	EWRAM_BSS static s32 knot[21][8];  // brightness 0..255, Q8 (EWRAM: IWRAM is tight)
	for (int j = 0; j <= 20; j++)
		for (int k = 0; k < 8; k++)
			knot[j][k] = (s32)(wall(120.0f + 15.0f * k + 7.5f, j * 8 + 0.5f) * 256.0f);
	for (int y = 0; y < 160; y++) {
		int j = y >> 3, t = y & 7;
		for (int k = 0; k < 8; k++) {
			s32 v = knot[j][k] + (((knot[j + 1][k] - knot[j][k]) * t) >> 3);  // Q8, 0..255
			int lo = v >> 11, f = (v >> 9) & 3;    // 5-bit level, and quarters of a level
			int a = lo, b = lo;
			if (f == 3) a = b = lo + 1;           // >= 0.75: round up
			else if (f >= 1) b = lo + 1;          // 0.25..0.75: half way (checkerboard)
			if (a > 31) a = 31;
			if (b > 31) b = 31;
			bg_rows[y][2 * k] = RGB15(a, a, a);
			bg_rows[y][2 * k + 1] = RGB15(b, b, b);
		}
	}
	for (int k = 0; k < 16; k++)
		bg_rows[160][k] = bg_rows[159][k];
	for (int p = 0; p < 2; p++) {
		u8 *row = (u8 *)bg_pattern[p];
		for (int x = 0; x < 240; x++) {
			int d = x >= 120 ? x - 120 : 119 - x;
			int zone = d / 15;
			row[x] = PAL_BG0 + zone * 2 + ((x + p) & 1);
		}
	}
}
