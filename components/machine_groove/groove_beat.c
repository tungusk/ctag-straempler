// Groove's drum pattern generator: one press = a new beat, as the 303 has its
// line generator. The patterns are read off Mutable Instruments Grids' drum map
// (grids/grids_tables.h — see grids/README.md): a random point on the map gives
// kick, snare and hat levels per step, a density threshold turns levels into
// hits, and the loudest become accents.
#include <string.h>
#include "machine.h"
#include "machine_beats.h"
#include "beats_priv.h"
#include "groove_priv.h"
#include "grids/grids_tables.h"

static const uint8_t k_map[5][5] = {          // drum_map[x][y]: node numbers (Grids)
    {10, 8, 0, 9, 11}, {15, 7, 13, 12, 6}, {18, 14, 4, 5, 3}, {23, 16, 21, 1, 2}, {24, 19, 17, 20, 22},
};
static uint32_t s_rng = 0x2545F491u;
static uint32_t rnd(void) { s_rng ^= s_rng << 13; s_rng ^= s_rng >> 17; s_rng ^= s_rng << 5; return s_rng; }
static uint32_t mix8(uint32_t a, uint32_t b, uint32_t bal) { return (a * (255u - bal) + b * bal) >> 8; }

// ReadDrumMap: the level 0..255 of channel ch at 1/32 step, between the four nodes around x, y
static uint32_t level(uint32_t step, uint32_t ch, uint32_t x, uint32_t y)
{
    uint32_t i = x >> 6, j = y >> 6, off = ch * 32u + (step & 31u), xb = (x << 2) & 255u, yb = (y << 2) & 255u;
    const uint8_t *a = GRIDS_NODE[k_map[i][j]], *b = GRIDS_NODE[k_map[i + 1u][j]];
    const uint8_t *c = GRIDS_NODE[k_map[i][j + 1u]], *d = GRIDS_NODE[k_map[i + 1u][j + 1u]];
    return mix8(mix8(a[off], b[off], xb), mix8(c[off], d[off], xb), yb);
}

static int track_named(int kit, const char *name)
{
    for (int t = 0; t < BT_TRACKS; t++) if (!strcmp(bt_track_name(kit, t), name)) return t;
    return -1;
}

// audio task or UI task: writes whole uint16 rows, as the grid editor does
void gv_new_beat(void)
{
    s_rng ^= gv.blocks * 2654435761u + 1u;
    const int kit = bt.kit == BT_909 ? BT_909 : BT_808;
    const uint32_t x = rnd() & 255u, y = rnd() & 255u;
    const bool clap = (rnd() & 3u) == 0;                 // one beat in four backs on the clap
    const int bd = track_named(kit, "BD"), sd = track_named(kit, "SD"), cp = track_named(kit, "CP");
    const int ch = track_named(kit, "CH"), oh = track_named(kit, "OH");
    if (bd < 0 || sd < 0 || ch < 0) return;
    // density 0..100 -> how far down the map's levels count as hits (50 = Grids at noon)
    static const uint8_t k_fill[3] = { 120, 96, 150 };
    uint32_t fill[3];
    for (int c = 0; c < 3; c++) { uint32_t f = (uint32_t)k_fill[c] * gv.beat_dens / 50u; fill[c] = f > 250u ? 250u : f; }
    uint16_t on[5] = {0}, acc[5] = {0};                  // BD, SD, CP, CH, OH
    for (int s = 0; s < 16; s++) {
        const uint16_t m = (uint16_t)(1u << s);
        for (uint32_t c = 0; c < 3; c++) {
            uint32_t lv = level((uint32_t)s * 2u, c, x, y);
            if (lv <= 255u - fill[c]) continue;
            bool a = lv > 192u;
            if (c == 0)      { on[0] |= m; if (a) acc[0] |= m; }
            else if (c == 1) { int k = (clap && cp >= 0) ? 2 : 1; on[k] |= m; if (a) acc[k] |= m; }
            else if (a && oh >= 0 && (s & 1)) on[4] |= m;    // a strong off-step hat opens
            else             { on[3] |= m; if (a) acc[3] |= m; }
        }
    }
    const int trk[5] = { bd, sd, cp, ch, oh };
    for (int k = 0; k < 5; k++) if (trk[k] >= 0) { bt.on[kit][trk[k]] = on[k]; bt.acc[kit][trk[k]] = acc[k]; }
    bt.redraw_seq++;
    machine_state_dirty();
}
