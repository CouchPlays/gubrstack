// gubrstack: redux, sound effects on the GBA's PSG (the Game Boy tone and noise channels): no samples,
// no mixer, just register writes from the game loop, so the sound is as deterministic as the game.
// Channel 1 (square + sweep): thunks, slices and the game-over sting. Channel 2 (square): ticks,
// chimes and blips. Channel 4 (noise): the body of drops and cuts. Quiet by default: the PSG runs
// at 50% of the mixer and the envelopes start at a third to a half of full volume.
#include <tonc.h>
#include "gs.h"

// A tiny sequencer for multi-note effects: events fire after `wait` frames.
typedef struct { u8 wait, ch; u16 cnt, freq, sweep; } ev_t;
static ev_t q[16];
static int nq;

static u16 rate(int hz) { return (u16)(2048 - 131072 / hz); }

static void fire(const ev_t *e)
{
	switch (e->ch) {
	case 1:
		REG_SND1SWEEP = e->sweep;
		REG_SND1CNT = e->cnt;
		REG_SND1FREQ = e->freq | SFREQ_RESET;
		break;
	case 2:
		REG_SND2CNT = e->cnt;
		REG_SND2FREQ = e->freq | SFREQ_RESET;
		break;
	case 4:
		REG_SND4CNT = e->cnt;
		REG_SND4FREQ = e->freq | SFREQ_RESET;
		break;
	}
}

static void at(int wait, int ch, u16 cnt, u16 freq, u16 sweep)
{
	ev_t e = {(u8)wait, (u8)ch, cnt, freq, sweep};
	if (wait == 0) { fire(&e); return; }
	if (nq < 16) q[nq++] = e;
}

// square note: hz, start volume (0-15), envelope step (1/64 s per volume step), duty
static void sq(int wait, int ch, int hz, int vol, int step, int duty)
{
	at(wait, ch, SSQR_ENV_BUILD(vol, 0, step) | SSQR_DUTY(duty), rate(hz), SSW_OFF);
}

void sfx_init(void)
{
	REG_SNDSTAT = SSTAT_ENABLE;
	REG_SNDDMGCNT = SDMG_BUILD_LR(SDMG_SQR1 | SDMG_SQR2 | SDMG_NOISE, 5);
	REG_SNDDSCNT = SDS_DMG50;
	nq = 0;
}

void sfx_update(void)
{
	int j = 0;
	for (int i = 0; i < nq; i++) {
		if (--q[i].wait == 0) fire(&q[i]);
		else q[j++] = q[i];
	}
	nq = j;
}

void sfx_stop(void)
{
	nq = 0;
	REG_SND1CNT = 0; REG_SND2CNT = 0; REG_SND4CNT = 0;
	REG_SND1FREQ = SFREQ_RESET; REG_SND2FREQ = SFREQ_RESET; REG_SND4FREQ = SFREQ_RESET;
}

// The slab turning round at either end: a faint click.
void sfx_tick(void) { sq(0, 2, 2400, 2, 1, 0); }

// A clean landing: a low thump (noise) under a falling square.
void sfx_drop(void)
{
	at(0, 4, SSQR_ENV_BUILD(8, 0, 1), 0x63, 0);                                  // noise, low
	at(0, 1, SSQR_ENV_BUILD(7, 0, 1) | SSQR_DUTY(2), rate(150), SSW_BUILD(2, 1, 1));
}

// A cut: the thump plus a bright hiss sweeping down.
void sfx_cut(void)
{
	at(0, 4, SSQR_ENV_BUILD(7, 0, 1), 0x11, 0);                                  // noise, high
	at(0, 1, SSQR_ENV_BUILD(6, 0, 1) | SSQR_DUTY(1), rate(1400), SSW_BUILD(1, 1, 1));
}

// "Perfect!": a chime that climbs a pentatonic scale with each perfect in a row.
void sfx_perfect(int combo)
{
	static const u8 steps[] = {0, 2, 4, 7, 9, 12, 14, 16, 19, 21, 24};
	static const u16 semis[25] = {  // C6 upwards, Hz
		1047, 1109, 1175, 1245, 1319, 1397, 1480, 1568, 1661, 1760, 1865, 1976,
		2093, 2217, 2349, 2489, 2637, 2794, 2960, 3136, 3322, 3520, 3729, 3951, 4186};
	int i = combo < 1 ? 0 : combo - 1;
	if (i > 10) i = 10;
	int n = steps[i];
	at(0, 4, SSQR_ENV_BUILD(4, 0, 1), 0x63, 0);
	sq(0, 2, semis[n], 8, 2, 2);
	sq(5, 2, semis[n < 13 ? n + 12 : 24], 5, 2, 2);
}

// Game over: a falling minor sting.
void sfx_over(void)
{
	at(0, 4, SSQR_ENV_BUILD(9, 0, 2), 0x73, 0);
	sq(0, 1, 523, 9, 2, 2);
	sq(10, 1, 392, 9, 2, 2);
	sq(20, 1, 311, 9, 3, 2);
	sq(32, 1, 262, 9, 6, 2);
	sq(32, 2, 131, 6, 6, 2);
}

void sfx_blip(void) { sq(0, 2, 1320, 5, 1, 1); }
void sfx_letter(void) { sq(0, 2, 990, 4, 1, 1); }
void sfx_confirm(void) { sq(0, 2, 1047, 6, 1, 2); sq(4, 2, 1568, 6, 2, 2); }

// A new high score: a rising arpeggio.
void sfx_fanfare(void)
{
	sq(0, 2, 1047, 7, 2, 2);
	sq(6, 2, 1319, 7, 2, 2);
	sq(12, 2, 1568, 7, 2, 2);
	sq(18, 2, 2093, 7, 4, 2);
	sq(18, 1, 523, 5, 4, 2);
}
