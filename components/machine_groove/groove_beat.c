// Groove's drum pattern generator: one press = a new beat, as the 303 has its
// line generator. The patterns are read off Mutable Instruments Grids' drum map
// (grids/grids_tables.h — see grids/README.md): a random point on the map gives
// kick, snare and hat levels per step, a density threshold turns levels into
// hits, and the loudest become accents.
#include <string.h>
#include <stdio.h>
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

// audio task. A new beat is the whole beat, as a bank beat is: every row, both kits (it wrote five rows of the
// playing kit, so the last beat's toms and percussion played on under it and the other kit kept the old beat)
// the generated beat that is playing: where on the map it came from, and a sum of what was written, so a
// change of density can redo THE SAME beat denser or thinner (and leaves a beat that was edited since alone)
static struct { uint32_t x, y, sum; bool clap, have; } s_gen;
static uint32_t beat_sum(void)
{
    uint32_t h = 2166136261u;
    const uint8_t *p = (const uint8_t *)bt.on; for (size_t i = 0; i < sizeof(bt.on); i++) h = (h ^ p[i]) * 16777619u;
    p = (const uint8_t *)bt.acc;               for (size_t i = 0; i < sizeof(bt.acc); i++) h = (h ^ p[i]) * 16777619u;
    return h;
}
static void beat_build(uint32_t x, uint32_t y, bool clap)
{
    const int kit = bt.kit == BT_909 ? BT_909 : BT_808;
    const int cp = track_named(kit, "CP"), oh = track_named(kit, "OH");
    // density 0..100 -> how far down the map's levels count as hits (50 = Grids at noon)
    static const uint8_t k_fill[3] = { 120, 96, 150 };
    uint32_t fill[3];
    for (int c = 0; c < 3; c++) { int de = (int)gv.beat_dens + gv.dens_off; de = de < 0 ? 0 : de > 100 ? 100 : de;
                                  uint32_t f = (uint32_t)k_fill[c] * (uint32_t)de / 50u; fill[c] = f > 250u ? 250u : f; }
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
    static const char *const k_nm[5] = { "BD", "SD", "CP", "CH", "OH" };
    for (int kk = 0; kk < BT_KITS && kk < 2; kk++) {
        uint16_t o2[BT_TRACKS] = {0}, a2[BT_TRACKS] = {0};
        for (int k = 0; k < 5; k++) {
            int t = track_named(kk, k_nm[k]);
            if (t < 0 && k == 2) t = track_named(kk, "SD");          // a kit without a clap: the snare takes it
            if (t >= 0) { o2[t] |= on[k]; a2[t] |= acc[k]; }
        }
        memcpy(bt.on[kk], o2, sizeof(o2)); memcpy(bt.acc[kk], a2, sizeof(a2));
    }
    gv.bank_cur = (int8_t)gv_bank_n();
    gv_bank_tag();
    bt.redraw_seq++;
    if (!gv.arr_auto) machine_state_dirty();
    s_gen.x = x; s_gen.y = y; s_gen.clap = clap; s_gen.have = true; s_gen.sum = beat_sum();
}
// the generated beat's recipe travels with the saved state, so density still works on it after a restart
void gv_beat_gen_save(cJSON *o)
{
    if (!s_gen.have) return;
    const double v[4] = { (double)s_gen.x, (double)s_gen.y, s_gen.clap ? 1.0 : 0.0, (double)s_gen.sum };
    cJSON_AddItemToObject(o, "gen", cJSON_CreateDoubleArray(v, 4));
}
void gv_beat_gen_load(const cJSON *node)
{
    const cJSON *g = cJSON_GetObjectItemCaseSensitive(node, "gen");
    if (!cJSON_IsArray(g) || cJSON_GetArraySize(g) != 4) return;
    s_gen.x = (uint32_t)cJSON_GetArrayItem(g, 0)->valuedouble & 255u; s_gen.y = (uint32_t)cJSON_GetArrayItem(g, 1)->valuedouble & 255u;
    s_gen.clap = cJSON_GetArrayItem(g, 2)->valuedouble > 0.5; s_gen.sum = (uint32_t)cJSON_GetArrayItem(g, 3)->valuedouble; s_gen.have = true;
}
void gv_new_beat(void)
{
    s_rng ^= gv.blocks * 2654435761u + 1u;
    const uint32_t x = rnd() & 255u, y = rnd() & 255u;
    const bool clap = (rnd() & 3u) == 0;                 // one beat in four backs on the clap
    beat_build(x, y, clap);
}
// audio task: New Beat Density moved. The playing beat is redone at once if it is a generated one, untouched
// since (F18: the row did nothing until the next New Beat). A bank beat or an edited one is left as it is.
void gv_beat_redens(void)
{
    // (12-20: the test is the grid itself, not the beat tag, and the recipe is saved: after a restart or a pattern
    //  change the tag reads "own" and density, now on a CV, did nothing until the next New Beat)
    if (!s_gen.have || beat_sum() != s_gen.sum) return;
    beat_build(s_gen.x, s_gen.y, s_gen.clap);
}

// ---- the beat BANK ----------------------------------------------------------
// (36 beats since 12-10 night.) Sixteen steps a row: x = hit, X = accent, . = rest. Rows by ROLE, so one beat
// serves both kits: PC is the 808's cowbell / the 909's ride, CY the 808's
// cymbal / the 909's crash.
enum { R_BD, R_SD, R_CP, R_RS, R_CH, R_OH, R_LT, R_MT, R_HT, R_PC, R_CY, R_N };
typedef struct { const char *name; const char *row[R_N]; } gv_beat_t;
#define _ NULL
static const gv_beat_t k_bank[] = {
    { "House",    { "X...x...x...x...", _, "....x.......x...", _, "x.xxx.xxx.xxx.xx", "..x...x...x...x.", _, _, _, _, _ } },
    { "Deep",     { "X...x...x...x...", "...............x", "....x.......x...", ".......x..x.....", "..x...x...x...x.", _, _, _, _, _, _ } },
    { "Disco",    { "X...x...x...x...", "....x.......x...", "....x.......x...", _, "x.x.x.x.x.x.x.x.", "..x...x...x...x.", _, _, _, _, _ } },
    { "Techno",   { "X...x...x...x...", _, "....x.......x...", "..x..x....x..x..", "x.x.x.x.x.x.x.x.", "..x...x...x...x.", _, _, _, _, _ } },
    { "Rumble",   { "X...x...x...x..x", _, _, _, "XxxxXxxxXxxxXxxx", "..x...x...x...x.", _, _, _, "...x.....x......", _ } },
    { "Detroit",  { "X...x...x...x...", _, "....x.......x...", "x..x..x..x..x...", ".xx..xx..xx..xx.", _, _, _, "......x.......x.", _, _ } },
    { "Minimal",  { "X...x...x...x...", _, _, "......x......x..", "..x...x...x..xx.", _, _, _, _, ".....x..........", _ } },
    { "Acid",     { "X...x...x...x.x.", _, "....x.......x...", _, "xx.xxx.xxx.xxx.x", "..x...x...x...x.", _, _, _, "x..x..x..x..x...", _ } },
    { "Electro",  { "X.....x...x.....", "....X.......X...", _, _, "x.x.x.x.x.x.x.x.", "...............x", _, _, _, "..x.....x.......", _ } },
    { "Planet",   { "X..x..x...x..x..", "....X.......X...", "....x.......x...", _, "xxxxxxxxxxxxxxxx", _, _, _, _, _, _ } },
    { "Boom Bap", { "X.......x.x.....", "....X.......X...", _, _, "x.x.x.x.x.x.x.x.", _, _, _, _, _, _ } },
    { "Hip Hop",  { "X..x......x..x..", "....X.......X...", _, _, "x.x.x.x.x.x.x.xx", _, _, _, _, _, _ } },
    { "Trap",     { "X......x..x.....", "........X.......", _, _, "x.x.x.x.xxx.x.xx", "......x.........", _, _, _, _, _ } },
    { "Half",     { "X.........x.....", "........X.......", _, _, "x.x.x.x.x.x.x.x.", "..............x.", _, _, _, _, _ } },
    { "Break",    { "X.........x.....", "....X..x.x..X...", _, _, "x.x.x.x.x.x.x.x.", _, _, _, _, _, _ } },
    { "Amen",     { "X.x.......xx....", "....X..x.x..X..x", _, _, "x.x.x.x.x.x.x.x.", _, _, _, _, "x...x...x...x...", _ } },
    { "2-Step",   { "X......x..x.....", "....X.......X...", _, ".........x.....x", "..x...x...x...x.", _, _, _, _, _, _ } },
    { "DnB",      { "X.........x.....", "....X.......X...", _, ".......x.x......", "x.x.x.x.x.x.x.x.", _, _, _, _, _, _ } },
    { "Dembow",   { "X...x...x...x...", "...x..x....x..x.", _, _, "x.x.x.x.x.x.x.x.", _, _, _, _, _, _ } },
    { "Toms",     { "X...x...x...x...", _, _, "..x..x....x..x..", "x.x.x.x.x.x.x.x.", _, "...x......x.....", "......x......x..", ".x.......x......", _, _ } },
    { "Tech Hs",  { "X...x...x...x...", _, "....x.......x...", ".x....x..x....x.", "x.xxx.xxx.xxx.xx", "..x...x...x...x.", _, _, _, "...x......x.....", _ } },
    { "Dub Tek",  { "X...x...x...x...", _, _, "...x......x.....", "..x...x...x...x.", _, _, _, _, _, "x..............." } },
    { "Italo",    { "X...x...x...x...", "....X.......X...", _, _, "..xx..xx..xx..xx", "..x...x...x...x.", _, _, _, _, _ } },
    { "EBM",      { "X..x..x.X..x..x.", "....X.......X...", _, _, "x.x.x.x.x.x.x.x.", _, _, _, _, _, _ } },
    { "Garage",   { "X.........x..x..", "....X.......X...", _, "..x......x......", "x.xxx.x.x.xxx.x.", "......x.......x.", _, _, _, _, _ } },
    { "UK Funky", { "X..x..x.X..x..x.", "....x.......x...", _, "..x..x....x..x..", "x.x.x.x.x.x.x.x.", _, _, "......x........x", _, _, _ } },
    { "Jungle",   { "X.....x...x.....", "....X..x.x..X.x.", _, _, "x.x.x.x.x.x.x.x.", "..............x.", _, _, _, "x...x...x...x...", _ } },
    { "Footwork", { "X..x..x...x..x..", "............X...", "....x.....x.....", "..x..x..x..x..x.", "x.x.x.x.x.x.x.x.", _, _, _, _, _, _ } },
    { "Jersey",   { "X..x..x...x.x...", "....X.......X...", "....x.......x...", _, "x.x.x.x.x.x.x.x.", _, _, _, _, _, _ } },
    { "Drill",    { "X.....x...x.....", "....X.........X.", _, _, "x..x..x.x..x..x.", "......x.......x.", _, _, _, _, _ } },
    { "Afro",     { "X..x..x...x.x...", _, _, "x..x..x..x..x...", "x.x.x.x.x.x.x.x.", _, "......x.......x.", "...x.......x....", _, "..x...x...x...x.", _ } },
    { "Clave",    { "X...x...x...x...", _, "....x.......x...", "x..x..x...x.x...", "x.x.x.x.x.x.x.x.", "..x...x...x...x.", _, _, _, _, _ } },
    { "Shuffle",  { "X...x...x...x...", _, "....x.......x...", _, "x..xx..xx..xx..x", "..x...x...x...x.", _, _, _, _, _ } },
    { "Stomp",    { "X.x.X.x.X.x.X.x.", "....X.......X...", "....x.......x...", _, "..x...x...x...x.", _, _, _, _, _, _ } },
    { "Industr",  { "X..x..x.X.x..x..", "....X.......X..x", _, "x.x..x.x.x..x.x.", "xxxxxxxxxxxxxxxx", _, _, _, _, _, "X..............." } },
    { "Broken",   { "X.....x..x......", "....X......x..X.", _, ".x.....x........", "x.x.x.xxx.x.x.x.", "..........x.....", _, _, _, _, _ } },
};
#undef _
#define GV_BANK_N ((int)(sizeof(k_bank) / sizeof(k_bank[0])))
int gv_bank_n(void) { return GV_BANK_N; }
int gv_bank_find(const char *name) { for (int i = 0; i < GV_BANK_N; i++) if (!strcmp(k_bank[i].name, name)) return i; return 0; }

void gv_bank_tag(void)
{
    char lt[20]; snprintf(lt, sizeof(lt), "Loop %d", (int)GV_DSRC());
    const char *t = GV_DSRC() ? lt : gv.bank_cur < 0 ? "own" : gv.bank_cur >= GV_BANK_N ? "Random" : k_bank[gv.bank_cur].name;
    if (strcmp(t, bt.host_beat)) { strlcpy(bt.host_beat, t, sizeof(bt.host_beat)); bt.redraw_seq++; }
}

void gv_bank_load(int i)
{
    if (i < 0 || i >= GV_BANK_N) return;
    static const char *const k_role[2][R_N] = {
        { "BD", "SD", "CP", "RS", "CH", "OH", "LT", "MT", "HT", "CB", "CY" },      // 808
        { "BD", "SD", "CP", "RS", "CH", "OH", "LT", "MT", "HT", "RD", "CR" },      // 909
    };
    const gv_beat_t *b = &k_bank[i];
    for (int kit = 0; kit < BT_KITS && kit < 2; kit++) {
        uint16_t on[BT_TRACKS] = {0}, acc[BT_TRACKS] = {0};
        for (int r = 0; r < R_N; r++) {
            int t = track_named(kit, k_role[kit][r]);
            if (t < 0 || !b->row[r]) continue;
            for (int s = 0; s < 16 && b->row[r][s]; s++) {
                if (b->row[r][s] == '.') continue;
                on[t] |= (uint16_t)(1u << s);
                if (b->row[r][s] == 'X') acc[t] |= (uint16_t)(1u << s);
            }
        }
        memcpy(bt.on[kit], on, sizeof(on)); memcpy(bt.acc[kit], acc, sizeof(acc));
    }
    gv.bank_cur = (int8_t)i;
    gv_bank_tag();
    bt.redraw_seq++;
    if (!gv.arr_auto) machine_state_dirty();
}

// UI task: ask; the audio task loads it at the top of its next block (gv_pat_block)
void gv_bank_ask(int i) { gv.bank_ask = (int8_t)(i < 0 ? 0 : i > GV_BANK_N ? GV_BANK_N : i); }
void gv_bank_adj(int dir)
{
    const int at = gv.bank_ask >= 0 ? gv.bank_ask : gv.bank_cur;      // (a fast turn: from the one already asked for)
    gv_bank_ask(at + dir);                                           // past the end: a fresh random one each turn
}
