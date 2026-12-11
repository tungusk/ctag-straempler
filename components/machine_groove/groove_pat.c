// Groove's patterns: eight slots of notes (the drum grid of both kits and the two
// 303 lines' steps). The sounds — every pot — are shared by all of them. The
// pattern playing lives in the engines (bt.on/acc, ac.line[].step), so the pages
// edit it in place; a slot is only a parking place. A change is made at the bar
// line, and a slot never used yet starts as a copy of what was playing.
#include <string.h>
#include <stdio.h>
#include "machine.h"
#include "machine_beats.h"
#include "machine_acid.h"
#include "beats_priv.h"
#include "acid_priv.h"
#include "groove_priv.h"

static void park(gv_pat_t *p)                  // the playing pattern -> a slot
{
    memcpy(p->on, bt.on, sizeof(p->on)); memcpy(p->acc, bt.acc, sizeof(p->acc));
    for (int v = 0; v < 2; v++) memcpy(p->st[v], ac.line[v].step, sizeof(p->st[v]));
    for (int v = 0; v < 2; v++) p->voice[v] = (uint8_t)((ac.eng[v] & 1) | ((ac.pseq[v] & 3) << 1) | ((ac.pbars[v] & 15) << 4));
    p->used = true;
}

static void unpark(const gv_pat_t *p)          // a slot -> the engines
{
    memcpy(bt.on, p->on, sizeof(p->on)); memcpy(bt.acc, p->acc, sizeof(p->acc));
    for (int v = 0; v < 2; v++) memcpy(ac.line[v].step, p->st[v], sizeof(p->st[v]));
    // a line is a 303 or a pad PER PATTERN (the audio task sees the change and lets the old voice go)
    for (int v = 0; v < 2; v++) {
        ac.eng[v] = p->voice[v] & 1; ac.pseq[v] = (uint8_t)(((p->voice[v] >> 1) & 3) % AC_PS_N);
        if (p->voice[v] >> 4) ac.pbars[v] = (uint8_t)(p->voice[v] >> 4);
    }
}

void gv_pat_tag(void)
{
    char t[32];
    if (gv.pat_next >= 0 && gv.pat_next != gv.pat_cur) snprintf(t, sizeof(t), "P%d>%d", gv.pat_cur + 1, gv.pat_next + 1);
    else if (gv.arr_bars) snprintf(t, sizeof(t), "P%d %d/%d", gv.pat_cur + 1, gv.arr_count + 1, gv.arr_bars);
    else if (gv.chain_len > 1) snprintf(t, sizeof(t), "P%d/%d", gv.pat_cur + 1, gv.chain_len);
    else snprintf(t, sizeof(t), "P%d", gv.pat_cur + 1);
    t[sizeof(bt.host_tag) - 1] = 0;
    if (strcmp(t, bt.host_tag)) { memcpy(bt.host_tag, t, sizeof(bt.host_tag)); memcpy(ac.host_tag, t, sizeof(ac.host_tag)); }   // (each page's header watches its tag)
}

// audio task, once a block after the engines: at the bar line (the last step has
// just fired, so the next thing read is step 1 of whatever is in the engines)
void gv_pat_block(void)
{
    const int step = bt.step;
    const bool bar_end = step == BT_STEPS - 1 && gv.prev_step != BT_STEPS - 1;
    gv.prev_step = (int8_t)step;
    if (!(bar_end || !bt.run)) return;
    int next = gv.pat_next;
    // THE ARRANGER (a song mode that writes itself): each pattern plays arr_bars
    // bars, then the next one comes in, round all eight. An unused slot brings a
    // beat from the bank AND a new 303 line. Inside its bars a pattern is laid out
    // like part of a track: four phrases, each with some parts resting (k_scene),
    // the layout turning with the pattern number: build, main, break, peak. The
    // last bar before a change plays without the kick, so the change lands. A
    // pattern picked by hand starts the count again. While it is on the one-bar
    // chain is ignored. The rests are the arranger's own (bt.host_skip,
    // ac.host_mute): the parts' own on/off settings are not touched.
    if (gv.arr_bars) {
        if (bar_end) {
            gv.arr_total++;
            if (next >= 0) gv.arr_count = 0;
            else if (++gv.arr_count >= gv.arr_bars) { next = (gv.pat_cur + 1) % GV_PATS; gv.arr_count = 0; }
            enum { K = 1, H = 2, D = 4, A = 8, B = 16, ALL = 31 };            // kick, hats, other drums, line A, line B
            static const uint8_t k_scene[4][4] = {
                { H | B,     K | H | B, K | H | D | B, ALL },                 // build
                { ALL,       ALL,       K | H | D | A, ALL },                 // main
                { H | A | B, A | B,     K | H | A | B, ALL },                 // break
                { ALL,       K | D | A, ALL,           ALL },                 // peak
            };
            const int pat = next >= 0 ? next : gv.pat_cur;
            uint8_t sc = k_scene[pat & 3][(gv.arr_count * 4 / gv.arr_bars) & 3];
            if (gv.arr_count == gv.arr_bars - 1) sc &= (uint8_t)~K;
            // hats by kit: 808 OH CH = tracks 9 10, 909 CH OH = 7 8; BD is track 0 in both
            const uint16_t hats = bt.kit ? 0x0180u : 0x0600u, all = (uint16_t)((1u << BT_TRACKS) - 1u);
            uint16_t skip = 0;
            if (!(sc & K)) skip |= 1u;
            if (!(sc & H)) skip |= hats;
            if (!(sc & D)) skip |= (uint16_t)(all & ~(hats | 1u));
            bt.host_skip = skip;
            ac.host_mute = (uint8_t)((sc & A ? 0 : 1) | (sc & B ? 0 : 2));
            // fills: the last bar of each phrase ends on one, the last bar of the pattern on a longer one
            const int pl = gv.arr_bars / 4;
            bt.host_fill = (uint8_t)(gv.arr_count == gv.arr_bars - 1 ? 2 : (gv.arr_count % pl) == pl - 1 ? 1 : 0);
            bt.host_fill_var = (uint8_t)(pat * 3 + gv.arr_count / pl);
        }
    } else {
        bt.host_skip = 0; bt.host_fill = 0; ac.host_mute = 0; gv.arr_count = 0; gv.arr_total = 0;
        if (next < 0 && bar_end && gv.chain_len > 1) next = (gv.pat_cur + 1) % gv.chain_len;
    }
    gv.pat_next = -1;
    if (next < 0 || next >= GV_PATS || next == gv.pat_cur) { gv_pat_tag(); return; }
    park(&gv.pat[gv.pat_cur]);
    // an unused slot: the 303 lines carry on, and the drums take a beat from the
    // bank, so a fresh unit has eight different patterns to switch between
    gv.bank_cur = -1;
    if (gv.pat[next].used) unpark(&gv.pat[next]);
    else {
        gv_bank_load((next * 3 + 1) % gv_bank_n());
        if (gv.arr_bars) for (int v = 0; v < 2; v++) if (ac.eng[v] == AC_ENG_303) ac_new_line(v);   // the arranger: a new line too
    }
    gv_bank_tag();
    gv.pat_cur = (int8_t)next;
    gv_pat_tag();
    bt.redraw_seq++;
    machine_state_dirty();
}

// turn on a pattern control (hub row, or the tag on the drum / 303 page): asks for
// the neighbouring pattern; the change lands on the bar line (at once when stopped)
void gv_pat_adj(int dir)
{
    int p = (gv.pat_next >= 0 ? gv.pat_next : gv.pat_cur) + dir;
    gv.pat_next = (int8_t)(p < 0 ? 0 : p >= GV_PATS ? GV_PATS - 1 : p);
    gv_pat_tag();
}

// copy / paste / clear act on the pattern PLAYING (UI task; whole rows and bytes,
// as the page editors write them)
static gv_pat_t s_clip;
static int8_t s_clip_from = -1;
int  gv_pat_clip(void) { return s_clip_from; }
void gv_pat_copy(void) { park(&s_clip); s_clip_from = gv.pat_cur; }
void gv_pat_paste(void)
{
    if (s_clip_from < 0) return;
    unpark(&s_clip);
    bt.redraw_seq++; machine_state_dirty();
}
void gv_pat_clear(void)
{
    memset(bt.on, 0, sizeof(bt.on)); memset(bt.acc, 0, sizeof(bt.acc));
    for (int v = 0; v < 2; v++)
        for (int s = 0; s < 16; s++) ac.line[v].step[s].flags = G_REST;
    bt.redraw_seq++; machine_state_dirty();
}

// ---- preset: one hex string a slot (a cJSON number array of ~300 values a slot
// would take tens of KB of internal heap at every autosave) -------------------
#define PAT_HEX (BT_KITS * BT_TRACKS * 8 + 2 * 16 * 4)
static const char k_hex[] = "0123456789abcdef";
static char *put(char *o, unsigned v, int nib) { for (int i = nib - 1; i >= 0; i--) *o++ = k_hex[(v >> (4 * i)) & 15u]; return o; }
static int hexv(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; }
static bool get(const char **s, int nib, unsigned *v)
{
    unsigned r = 0;
    for (int i = 0; i < nib; i++) { int h = hexv(*(*s)++); if (h < 0) return false; r = r * 16u + (unsigned)h; }
    *v = r; return true;
}

void gv_pat_save(cJSON *o)
{
    cJSON_AddNumberToObject(o, "pat", gv.pat_cur);
    cJSON_AddNumberToObject(o, "chain", gv.chain_len);
    cJSON_AddNumberToObject(o, "arr", gv.arr_bars);
    cJSON *arr = cJSON_AddArrayToObject(o, "pats");
    static char buf[PAT_HEX + 1];              // UI task only
    for (int i = 0; i < GV_PATS; i++) {
        gv_pat_t tmp; const gv_pat_t *p = &gv.pat[i];
        if (i == gv.pat_cur) { park(&tmp); p = &tmp; }          // the playing one is in the engines
        if (!p->used) { cJSON_AddItemToArray(arr, cJSON_CreateString("")); continue; }
        char *w = buf;
        for (int k = 0; k < BT_KITS; k++) for (int t = 0; t < BT_TRACKS; t++) { w = put(w, p->on[k][t], 4); w = put(w, p->acc[k][t], 4); }
        for (int v = 0; v < 2; v++) for (int s = 0; s < 16; s++) { w = put(w, p->st[v][s].note, 2); w = put(w, p->st[v][s].flags, 2); }
        for (int v = 0; v < 2; v++) w = put(w, p->voice[v], 2);
        *w = 0;
        cJSON_AddItemToArray(arr, cJSON_CreateString(buf));
    }
}

void gv_pat_load(const cJSON *node)
{
    const cJSON *j;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "chain")) && cJSON_IsNumber(j))
        gv.chain_len = (uint8_t)(j->valueint < 1 ? 1 : j->valueint > GV_PATS ? GV_PATS : j->valueint);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "arr")) && cJSON_IsNumber(j)) {
        const int b = j->valueint;
        gv.arr_bars = (uint8_t)(b >= 64 ? 64 : b >= 32 ? 32 : b >= 16 ? 16 : b >= 8 ? 8 : 0);
    }
    const cJSON *arr = cJSON_GetObjectItemCaseSensitive(node, "pats");
    if (cJSON_IsArray(arr)) {
        for (int i = 0; i < GV_PATS; i++) {
            const cJSON *it = cJSON_GetArrayItem(arr, i);
            gv_pat_t p; memset(&p, 0, sizeof(p));
            const char *s = cJSON_IsString(it) ? it->valuestring : NULL;
            const size_t sl = s ? strlen(s) : 0;
            bool ok = s && (sl == PAT_HEX || sl == PAT_HEX - 4);       // (- 4: before the lines had voices; both 303)
            unsigned a = 0, b = 0;
            for (int k = 0; ok && k < BT_KITS; k++) for (int t = 0; ok && t < BT_TRACKS; t++) {
                ok = get(&s, 4, &a) && get(&s, 4, &b); p.on[k][t] = (uint16_t)a; p.acc[k][t] = (uint16_t)b; }
            for (int v = 0; ok && v < 2; v++) for (int st = 0; ok && st < 16; st++) {
                ok = get(&s, 2, &a) && get(&s, 2, &b); p.st[v][st].note = (uint8_t)a; p.st[v][st].flags = (uint8_t)b; }
            if (ok && sl == PAT_HEX) for (int v = 0; ok && v < 2; v++) { ok = get(&s, 2, &a); p.voice[v] = (uint8_t)a; }
            p.used = ok;
            gv.pat[i] = p;
        }
        // the engines' own preset (loaded just before) already holds the playing pattern
        if ((j = cJSON_GetObjectItemCaseSensitive(node, "pat")) && cJSON_IsNumber(j) && j->valueint >= 0 && j->valueint < GV_PATS)
            gv.pat_cur = (int8_t)j->valueint;
        gv.pat_next = -1;
    } else if ((j = cJSON_GetObjectItemCaseSensitive(node, "pat")) && cJSON_IsNumber(j) && j->valueint >= 0 && j->valueint < GV_PATS) {
        gv.pat_next = (int8_t)j->valueint;     // a bare "pat": ask for that pattern at the bar line (remote)
    }
    gv_pat_tag();
}
