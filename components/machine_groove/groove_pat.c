// Groove's patterns: eight slots of notes (the drum grid of both kits and the two
// 303 lines' steps). The sounds — every pot — are shared by all of them. The
// pattern playing lives in the engines (bt.on/acc, ac.line[].step), so the pages
// edit it in place; a slot is only a parking place. A change of pattern is made
// at the bar line, and a slot never used yet starts as a copy of what was playing.
#include <string.h>
#include <stdio.h>
#include "machine.h"
#include "machine_beats.h"
#include "machine_acid.h"
#include "beats_priv.h"
#include "acid_priv.h"
#include "groove_priv.h"

static gv_pat_t s_clip;                         // copy / paste
static int8_t s_clip_from = -1;
static uint8_t s_dual_was[2];                  // the pad voice each line had before a peak borrowed it (0 = not borrowed)
static void park(gv_pat_t *p)                  // the playing pattern -> a slot
{
    memcpy(p->on, bt.on, sizeof(p->on)); memcpy(p->acc, bt.acc, sizeof(p->acc));
    for (int v = 0; v < 2; v++) memcpy(p->st[v], ac.line[v].step, sizeof(p->st[v]));
    // (a pad a peak has borrowed as a 303 is stored as the pad it is: stored as the 303, a restart in a peak
    //  or the next time round made the line a 303 for good and the strings never came back, 12-12)
    for (int v = 0; v < 2; v++) { const uint8_t e = s_dual_was[v] ? s_dual_was[v] : ac.eng[v];
        p->voice[v] = (uint8_t)((e & 1) | ((ac.pseq[v] & 3) << 1) | ((e & 2) << 2) | ((ac.pbars[v] & 15) << 4)); }   // eng: bits 0 and 3
    p->dsrc = gv.dsrc;
    p->used = true;
}

static void unpark(const gv_pat_t *p)          // a slot -> the engines
{
    memcpy(bt.on, p->on, sizeof(p->on)); memcpy(bt.acc, p->acc, sizeof(p->acc));
    for (int v = 0; v < 2; v++) memcpy(ac.line[v].step, p->st[v], sizeof(p->st[v]));
    // a line is a 303 or a pad PER PATTERN (the audio task sees the change and lets the old voice go)
    for (int v = 0; v < 2; v++) {
        ac.eng[v] = (uint8_t)((p->voice[v] & 1) | ((p->voice[v] >> 2) & 2)); ac.pseq[v] = (uint8_t)(((p->voice[v] >> 1) & 3) % AC_PS_N);
        if (p->voice[v] >> 4) ac.pbars[v] = (uint8_t)(p->voice[v] >> 4);
    }
    gv.dsrc = p->dsrc <= GV_LOOPS ? p->dsrc : 0;
}

// The arranger's sections are not all one length: like a record, the intro, the
// two breaks and the outro run half as long as the mains and peaks. At Arrange 32
// that is 16 32 16 32 32 16 32 16 = 192 bars, a little over six minutes at 125.
int gv_arr_len(int pat)
{
    static const uint8_t k_half[GV_PATS] = { 1, 0, 1, 0, 0, 1, 0, 1 };
    const int b = gv.arr_bars >> k_half[((pat % GV_PATS) + GV_PATS) % GV_PATS];
    return b < 4 ? 4 : b;
}

void gv_pat_tag(void)
{
    char t[32];
    if (gv.pat_next >= 0 && gv.pat_next != gv.pat_cur) snprintf(t, sizeof(t), "P%d>%d", gv.pat_cur + 1, gv.pat_next + 1);
    else if (gv.arr_bars) {                    // the arranger: where in the arc, by name, and the bar of the section
        static const char *const k_sec[GV_PATS] = { "Intro", "Main", "Break", "Peak", "Main2", "Down", "Peak2", "Outro" };
        snprintf(t, sizeof(t), "%s %d/%d", k_sec[gv.pat_cur & 7], gv.arr_count + 1, gv_arr_len(gv.pat_cur));
    }
    else if (gv.chain_len > 1) snprintf(t, sizeof(t), "P%d/%d", gv.pat_cur + 1, gv.chain_len);
    else snprintf(t, sizeof(t), "P%d", gv.pat_cur + 1);
    t[sizeof(bt.host_tag) - 1] = 0;
    if (strcmp(t, bt.host_tag)) { memcpy(bt.host_tag, t, sizeof(bt.host_tag)); memcpy(ac.host_tag, t, sizeof(ac.host_tag)); }   // (each page's header watches its tag)
}

// audio task, once a block after the engines: at the bar line (the last step has
// just fired, so the next thing read is step 1 of whatever is in the engines)
static void arr_next_track(void);
static struct { bool have; gv_pat_t pat; uint8_t swing; tb3po_cfg_t gen[2]; } s_home;      // the record as written (see arr_next_track)
// DUAL ACID (Arlo 12-10: "at some point it needs to come in with dual acid. string
// backs off after a build"): in the two peak sections a line that is a pad plays
// as a second 303 instead, on its own step line, and goes back to being the pad
// when the peak is over.
uint8_t gv_arr_borrowed(int v) { return s_dual_was[v & 1]; }
static void arr_voices(int pat)
{
    static const uint8_t k_dual[GV_PATS] = { 0, 0, 0, 1, 0, 0, 1, 0 };
    const bool dual = pat >= 0 && k_dual[pat % GV_PATS];
    for (int v = 0; v < 2; v++) {
        if (dual && AC_IS_PAD(ac.eng[v]) && !AC_IS_PAD(ac.eng[1 - v])) { s_dual_was[v] = ac.eng[v]; ac.eng[v] = AC_ENG_303; }
        else if (!dual && s_dual_was[v]) { if (!AC_IS_PAD(ac.eng[v])) ac.eng[v] = s_dual_was[v]; s_dual_was[v] = 0; }
    }
    // A LOOP HERE AND THERE (Arlo 12-11): about one section in three of the middle
    // six plays a loaded loop in place of the kit, a different pick each time
    // round. Never the intro or the outro, and never two sections running.
    static int8_t last_pat = -1;
    uint8_t d = 0;
    if (pat > 0 && pat < GV_PATS - 1 && !gv.arr_noloop && !gv.dsrc) {
        int have[GV_LOOPS], n = 0;
        for (int i = 0; i < GV_LOOPS; i++) if (gv_loop_ok(i)) have[n++] = i;
        const uint32_t hsh = ((uint32_t)(gv.arr_track * 8 + pat) + 0x3cu) * 2654435761u;       /* (seed chosen so the first track gets its loop in the break and main 2) */
        if (n && (hsh >> 24) % 3u == 0 && last_pat != pat - 1) { d = (uint8_t)(have[(hsh >> 12) % (uint32_t)n] + 1); last_pat = (int8_t)pat; }
    }
    if (pat <= 0) last_pat = -1;
    gv.arr_dsrc = d;
}

// NO AUTOSAVE FOR WHAT THE ARRANGER DOES BY ITSELF (2026-12-13). Every section change flagged the state dirty, and
// 2 s later the autosave built the whole preset and wrote the card (~90 ms): the same work that made the audio late
// when the web card polled it. Arlo heard it as noise "on some transitions", hard to pin to an event. With the
// arranger running, where it has got to is saved when something else is (an edit, a machine switch, a restart).
void gv_pat_block(void)
{
    // what the UI task asked for (hub rows, the beat tag, the web card): done here, between two blocks
    if (gv.bank_ask >= 0) {
        const int i = gv.bank_ask; gv.bank_ask = -1;
        if (i >= gv_bank_n()) gv_new_beat(); else gv_bank_load(i);
    }
    if (gv.dens_ask) { gv.dens_ask = false; gv_beat_redens(); }
    if (gv.op) {
        const uint8_t op = gv.op; gv.op = 0;
        if (op & GV_OP_CLEAR) {
            memset(bt.on, 0, sizeof(bt.on)); memset(bt.acc, 0, sizeof(bt.acc));
            for (int v = 0; v < 2; v++) for (int s = 0; s < 16; s++) ac.line[v].step[s].flags = G_REST;
        }
        if ((op & GV_OP_PASTE) && s_clip_from >= 0) {
            unpark(&s_clip);
            s_dual_was[0] = s_dual_was[1] = 0;   // the pasted voices are the lines' voices now (a peak used to put the old pad back over them)
        }
        gv.bank_cur = -1; gv_bank_tag();         // the grid is no longer the beat the header names
        bt.redraw_seq++; machine_state_dirty();
    }
    const int step = bt.step;
    const bool bar_end = step == BT_STEPS - 1 && gv.prev_step != BT_STEPS - 1;
    gv.prev_step = (int8_t)step;
    if (!(bar_end || !bt.run)) return;
    int next = gv.pat_next;
    bool arr_wrap = false;                       // the arranger has come to the end of the arc
    // THE ARRANGER (a song mode that writes itself): each pattern plays arr_bars
    // bars, then the next one comes in, round all eight. An unused slot brings a
    // beat from the bank AND a new 303 line. A pattern is four phrases, each with
    // some parts resting (k_scene); the eight patterns make an arc: intro, main,
    // break, peak, main, breakdown, peak, outro.
    // TRANSITIONS FOLLOW THE ENERGY (Arlo 12-10: "it should be able to tell if the
    // energy is going up or down, and anti-fill some of the time"). Each scene has
    // a weight; the last bar of a phrase looks at the scene that follows it:
    //   going UP    a fill, climbing; a big rise gets the long fill, the drum
    //               highpass climbing through the bar (two bars at a pattern's
    //               end) and, into a new pattern, the kick held back
    //   going DOWN  an ANTI-FILL: the drums stop short of the bar line (the last
    //               beat, or the last half bar for a big drop) and the next
    //               phrase starts out of the gap. No fill, no highpass.
    //   LEVEL       by turns a small fill, a one-beat gap, or nothing at all
    // A pattern picked by hand starts the count again. While the arranger is on
    // the one-bar chain is ignored. The rests are the arranger's own
    // (bt.host_skip, ac.host_mute): the parts' own on/off settings are untouched.
    if (gv.arr_bars) {
        if (bar_end) {
            gv.arr_total++;
            if (next >= 0) gv.arr_count = 0;
            else if (++gv.arr_count >= gv_arr_len(gv.pat_cur)) { next = (gv.pat_cur + 1) % GV_PATS; gv.arr_count = 0; arr_wrap = next == 0; }
            enum { K = 1, H = 2, D = 4, A = 8, B = 16, ALL = 31 };            // kick, hats, other drums, line A, line B
            static const uint8_t k_scene[GV_PATS][4] = {
                // (12-11, Arlo: "too alternatey", of parts coming in and out: a section now changes
                //  at its half-way mark at most, and the mains and peaks play straight through.
                //  Before, most phrases rested something different.)
                { K | H | B,     K | H | B,     K | H | D | B, K | H | D | B },       // intro
                { ALL,           ALL,           ALL,           ALL },                 // main
                { H | A | B,     H | A | B,     K | H | A | B, K | H | A | B },       // break
                { ALL,           ALL,           ALL,           ALL },                 // peak
                { ALL,           ALL,           ALL,           ALL },                 // main 2
                { A | B,         A | B,         K | H | A | B, K | H | A | B },       // breakdown
                { ALL,           ALL,           ALL,           ALL },                 // peak 2
                { ALL,           ALL,           K | H | D | B, K | H | D | B },       // outro
            };
            #define SC_E(c) (((c) & K ? 3 : 0) + ((c) & H ? 1 : 0) + ((c) & D ? 2 : 0) + ((c) & A ? 2 : 0) + ((c) & B ? 1 : 0))
            const int pat = (next >= 0 ? next : gv.pat_cur) % GV_PATS;
            const int len = gv_arr_len(pat), pl = len / 4, ph = (gv.arr_count / pl) & 3;
            // (12-13, Arlo: "ok to have the kick drum disappear sometimes in the breakdowns and transitions".) By track
            // and section, one time in four the break or breakdown keeps the kick out a phrase longer, one in four it
            // stays out to the end and comes back on the next section's one; and see the level transitions below.
            const unsigned kq = ((unsigned)gv.arr_track * 5u + (unsigned)pat + 3u) * 2654435761u >> 30;
            #define SC_AT(h_) ((uint8_t)(k_scene[pat][h_] & (((pat == 2 || pat == 5) && ((kq == 1 && (h_) == 2) || (kq == 2 && (h_) >= 2))) ? ~K : 0xFF)))
            uint8_t sc = SC_AT(ph);
            const uint8_t nx = ph < 3 ? SC_AT(ph + 1) : k_scene[(pat + 1) % GV_PATS][0];
            #undef SC_AT
            const int rise = SC_E(nx) - SC_E(sc);
            const bool last = (gv.arr_count % pl) == pl - 1, pat_end = ph == 3;
            const unsigned turn = (unsigned)(pat * 4 + ph) * 2654435761u >> 30;       // 0..3, fixed for this phrase
            bt.host_fill = 0; bt.host_build = 0; bt.host_cut_from = 0; gv.arr_hp0 = gv.arr_hp1 = 0.0f; ac.host_fill = 0;
            // PUNCTUATION (groove_sfx.c). This runs as the bar's last 16th fires, so "the one" is a step away.
            const int sf = ac.step_frames > 100 ? ac.step_frames : 5000, bar_f = sf * 16;
            gv_sfx_tempo(sf);
            if (!gv.sfx_off) {
                if (gv.arr_hit == 1) gv_sfx_boom(sf);                        // (12-12, Arlo: a whoosh only rises or only falls. The arrival had the
                                                                             //  riser run straight into a two-bar fall; now the rise ends on the boom)
                else if (gv.arr_hit == 2) gv_sfx_fall(sf, bar_f * 2);
            }
            gv.arr_hit = 0;
            const bool big_up = rise >= 3 || (pat_end && rise > 0);
            // now and then (three big rises in eight, a different three each track) the fill is a SNARE BUILD:
            // the last bar, or the last two where the climb is two bars long
            const bool sbuild = big_up && (((unsigned)(gv.arr_track * 32 + pat * 4 + ph) + 5u) * 2654435761u >> 29) < (unsigned)gv.tn[GT_BUILD];
            {   // the knob wander's intensity for the bar that starts now (groove.c)
                const float base = !(sc & K) ? -0.5f : (pat == 3 || pat == 6) ? 0.3f : 0.0f;
                const int left = pl - (gv.arr_count % pl), nb = pl < 4 ? pl : 4;      // bars to the phrase's end; a build is the last four at most
                float tgt = base;
                if (big_up && left <= nb) tgt = base + (1.0f - base) * (float)(nb - left + 1) / (float)nb;
                gv.w_i0 = gv.w_i1;
                gv.w_i1 = tgt < gv.w_i0 - 0.5f ? gv.w_i0 - 0.5f : tgt;                 // down is slow: two bars from the top of a build
            }
            if (last) {
                if (rise > 0) {
                    bt.host_fill = big_up ? 2 : 1;
                    if (sbuild) { bt.host_fill = 0; bt.host_build = (pat_end && len >= 16) ? 0x22 : 0x11; ac.host_fill = 2; }
                    if (big_up) gv.arr_hit = 1;
                    if (big_up && !gv.sfx_off && !(pat_end && len >= 16)) gv_sfx_riser(sf + bar_f);
                    if (big_up) { gv.arr_hp0 = (pat_end && len >= 16) ? 0.5f : 0.0f; gv.arr_hp1 = 1.0f; }
                    if ((pat_end || (big_up && (kq & 1))) && (nx & K)) sc &= (uint8_t)~K;   // the kick comes back on the one
                } else if (rise < 0) {
                    bt.host_cut_from = rise <= -3 ? 8 : 12;
                    if (rise <= -3) gv.arr_hit = 2;
                } else if (pat_end && (kq & 1) && (nx & K)) sc &= (uint8_t)~K;   // a level change of section: half the time the kick sits the last bar out
                else if (ph == 1) bt.host_fill = 1;                         // level: a small fill at the half-way mark, else nothing
                                                                              // (12-11: the now-and-then one-beat gap is gone with the rest of the in-and-out)
            } else if (pat_end && big_up && len >= 16 && (gv.arr_count % pl) == pl - 2) {
                gv.arr_hp0 = 0.0f; gv.arr_hp1 = 0.5f;                         // the first half of a two-bar climb
                if (sbuild) bt.host_build = 0x21;
                if (!gv.sfx_off) gv_sfx_riser(sf + bar_f * 2);
            }
            // the 303 joins some of the fills: the big ones, and every other small one
            if (bt.host_fill && (big_up || (turn & 1))) ac.host_fill = bt.host_fill;
            ac.host_fill_var = (uint8_t)(turn + gv.arr_track);
            bt.host_fill_var = (uint8_t)((unsigned)(pat * 4 + ph) * 2654435761u >> 29);   // one of eight, fixed for this phrase
            // DRUM FX: this bar's move, if any (groove_sfx.c). Where the arrangement turns it is likely; in an
            // ordinary bar it is rare. A different set of bars each track.
            gv.dfx_move = GV_DFX_NONE;
            if (gv.dfx && (sc & (K | D))) {
                uint32_t hx = (uint32_t)gv.arr_track * 7919u + (uint32_t)gv.arr_count * 104729u + (uint32_t)pat * 31u + 11u;
                hx ^= hx >> 15; hx *= 0x2c1b3c6du; hx ^= hx >> 12; hx *= 0x297a2d39u; hx ^= hx >> 15;   // (a plain multiply put a throw on every third bar)
                const unsigned h = hx >> 24;                                   // 0..255 for this bar
                const unsigned p = (unsigned)gv.tn[GT_DFX_RATE] * gv.dfx;      // 30: Low 30, Mid 60, High 90
                int mv = GV_DFX_NONE, from = 12, to = 16;
                if (last && rise > 0) {
                    if (sbuild) { if (h < p) mv = GV_DFX_THROW; }                                  // the top of the build rings on
                    else if (big_up && h < p) { mv = GV_DFX_STUTTER; from = 8; }                   // the last half bar catches
                    else if (h < p * 2) { mv = GV_DFX_THROW; from = bt.host_fill == 2 ? 8 : 12; }  // the fill goes into the echo
                } else if (last && rise < 0) {
                    const int cut = bt.host_cut_from;                                              // (8 or 12: the drums stop there)
                    if (h < p) { mv = GV_DFX_DIP; from = 0; to = cut; }                            // sinking into the gap
                    else if (h < p * 2) { mv = GV_DFX_THROW; from = cut - 4; to = cut; }           // the last beat echoes across it
                } else if (!last && pl >= 4 && (sc & K)) {
                    if (h < p / 8) { mv = GV_DFX_CRUSH; from = 0; }                                // a lo-fi bar
                    else if (h < p * 3 / 8) mv = GV_DFX_THROW;                                     // the bar's last beat, thrown
                    else if (h < p / 2) mv = GV_DFX_STUTTER;                                       // or caught
                }
                gv.dfx_from = (uint8_t)from; gv.dfx_to = (uint8_t)to; gv.dfx_var = (uint8_t)(h >> 3);
                gv.dfx_move = (uint8_t)mv;
            }
            if (!gv.sfx_off) {
                const bool quiet = !(sc & K);
                const int in_ph = gv.arr_count % pl;
                if ((quiet && (gv.arr_count & 1) == 0) || (!quiet && pl >= 4 && in_ph == pl / 2 && (turn & 1))) {
                    static const int8_t k_pn[4] = { 0, 7, 12, 3 };
                    const tb3po_cfg_t *key = &ac.line[!AC_IS_PAD(ac.eng[0]) ? 0 : 1].gen;
                    gv_sfx_ping(sf + sf * 4 * (int)(turn & 3), 84 + key->root + k_pn[(gv.arr_total + turn) & 3] + ac.host_transpose, quiet ? 0 : 1);   // the glass ping over a rest, the tock over the beat (12-11: taking turns was "too alternatey")
                }
            }
            #undef SC_E
            // hats by kit: 808 OH CH = tracks 9 10, 909 CH OH = 7 8; BD is track 0 in both
            const uint16_t hats = bt.kit ? 0x0180u : 0x0600u, all = (uint16_t)((1u << BT_TRACKS) - 1u);
            uint16_t skip = 0;
            if (!(sc & K)) skip |= 1u;
            if (!(sc & H)) skip |= hats;
            if (!(sc & D)) skip |= (uint16_t)(all & ~(hats | 1u));
            bt.host_skip = skip;
            ac.host_mute = (uint8_t)((sc & A ? 0 : 1) | (sc & B ? 0 : 2));
        } else if (next >= 0) gv.arr_count = 0;      // picked by hand while stopped: the section starts again too
    } else {
        gv.dfx_move = GV_DFX_NONE;
        bt.host_skip = 0; bt.host_fill = 0; bt.host_build = 0; bt.host_cut_from = 0; gv.arr_hp0 = gv.arr_hp1 = 0.0f; gv.arr_hit = 0; ac.host_mute = 0; ac.host_fill = 0; gv.arr_count = 0; gv.arr_total = 0;
        gv.w_i0 = gv.w_i1 = 0.0f;
        // Arrange turned off in a later track: the record as written comes back, or the
        // feel that happened to be playing would be the record from here on
        if (s_home.have && (gv.arr_track & 3)) {
            unpark(&s_home.pat); bt.swing = s_home.swing;
            for (int v = 0; v < 2; v++) ac.line[v].gen = s_home.gen[v];
            gv.bank_cur = -1;
            for (int i = 0; i < GV_PATS; i++) gv.pat[i].used = false;
        }
        gv.arr_track = 0; s_home.have = false;
        arr_voices(-1);                          // a pad a peak borrowed goes back
        if (next < 0 && bar_end && gv.chain_len > 1) next = (gv.pat_cur + 1) % gv.chain_len;
    }
    gv.pat_next = -1;
    if (next < 0 || next >= GV_PATS || next == gv.pat_cur) { gv_pat_tag(); return; }
    park(&gv.pat[gv.pat_cur]);
    if (arr_wrap && !gv.arr_fixed) {
        gv.arr_dsrc = 0;
        gv.arr_auto = 1; arr_next_track(); gv.arr_auto = 0;   // round again: the next track (the engines now hold its first pattern)
        gv_bank_tag();
        gv.pat_cur = 0;
        gv_pat_tag();
        bt.redraw_seq++;
        if (gv.arr_bars) ac.regen_quiet = 3; else machine_state_dirty();
        return;
    }
    // AN UNUSED SLOT STARTS AS A COPY of what is playing: the drums and the lines carry on, to be changed
    // from there (the beat tag still walks the bank). It used to take a beat from the bank by its number, so
    // a chain over fresh slots was four unrelated beats a bar each, and stepping through the patterns once
    // left the arranger an arc of them (12-19).
    if (gv.pat[next].used) { gv.bank_cur = -1; unpark(&gv.pat[next]); }
    else if (gv.arr_bars) {
        // under the arranger a record keeps its beat: the drums and the lines carry
        // on into the new section, and the second half (main 2) brings a new 303 line
        // (12-11, Arlo: "it seems to not refresh the acid that often": also one line at the break and at each peak)
        if (next == 4) { for (int v = 0; v < 2; v++) if (!AC_IS_PAD(ac.eng[v])) ac_new_line(v); }
        else if (next == 2 || next == 6) { const int v = (!AC_IS_PAD(ac.eng[1]) && !ac.mute[1] && next == 2) ? 1 : 0; if (!AC_IS_PAD(ac.eng[v])) ac_new_line(v); }
        else if (next == 3 && !AC_IS_PAD(ac.eng[0])) ac_new_line(0);
    }
    gv_bank_tag();
    gv.pat_cur = (int8_t)next;
    if (gv.arr_bars) { arr_voices(next); gv_bank_tag(); }
    gv_pat_tag();
    bt.redraw_seq++;
    if (gv.arr_bars) ac.regen_quiet = 3; else machine_state_dirty();
}

// turn on a pattern control (hub row, or the tag on the drum / 303 page): asks for
// the neighbouring pattern; the change lands on the bar line (at once when stopped)
void gv_pat_adj(int dir)
{
    int p = (gv.pat_next >= 0 ? gv.pat_next : gv.pat_cur) + dir;
    gv.pat_next = (int8_t)(p < 0 ? 0 : p >= GV_PATS ? GV_PATS - 1 : p);
    gv_pat_tag();
}

// copy / paste / clear act on the pattern PLAYING. UI task: paste and clear are asked for here and done by the
// audio task (gv_pat_block); copy only reads
int  gv_pat_clip(void) { return s_clip_from; }
void gv_pat_copy(void) { park(&s_clip); s_clip_from = gv.pat_cur; }
void gv_pat_paste(void) { if (s_clip_from >= 0) gv.op |= GV_OP_PASTE; }
// THE NEXT TRACK (Arlo 12-10: "eventually it needs to hit another mode, like a
// second track's worth of energy shift. swing, harder beats, funkier acid").
// Each time the arranger comes round to the intro again it is a new track with a
// new FEEL, as a DJ's next record would be: the swing, the drum beat and the way
// the 303 lines are written all change together; then the arc plays again.
// Round 0 is the record as written (HOME); it comes back every fourth round.
// The seven other slots are emptied so the new beat carries through the arc.
typedef struct { const char *name; uint8_t swing; const char *beat[3]; uint8_t dens, acc, sld, oct, scale; int8_t root; uint8_t glass; } gv_feel_t;
static const gv_feel_t k_feel[3] = {
    //          swing (48 = 62%)                                   density accents slides octaves scale      root
    // (12-11, Arlo: "too funky ... stay on the house beats more": House took the place of
    //  Funk { 48, Garage / Electro / UK Funky, 70 45 55 2 DOR, the modded 303 }, and Hard comes last)
    { "House", 24, { "Disco", "Tech Hs", "Italo" },                    55,    35,    30,    1,     0 /*MIN*/,  0, 0 },
    { "Deep", 24, { "Dub Tek", "Deep", "Minimal" },                    40,    25,    45,    2,     8 /*R57*/,  5, 1 },   // the pad turns to glass; a sparse line (12-12)
    { "Hard",  0, { "Techno", "Industr", "Stomp" },                    90,    65,    15,    2,     9 /*DARK*/, 0, 0 },   // (12-12: the sparse phrygian set over two octaves; was PHRY over one)
};

static void arr_next_track(void)
{
    if (!s_home.have) {                          // going round for the first time: remember the record as written
        if (gv.pat[0].used) s_home.pat = gv.pat[0]; else park(&s_home.pat);
        s_home.swing = bt.swing;
        for (int v = 0; v < 2; v++) s_home.gen[v] = ac.line[v].gen;
        s_home.have = true;
    }
    gv.arr_track++;
    const int m = gv.arr_track & 3;
    if (m == 0) {                                // home
        unpark(&s_home.pat); bt.swing = s_home.swing;
        for (int v = 0; v < 2; v++) ac.line[v].gen = s_home.gen[v];
        gv.bank_cur = -1;
    } else {
        const gv_feel_t *f = &k_feel[m - 1];
        bt.swing = f->swing;
        gv_bank_load(gv_bank_find(f->beat[(gv.arr_track >> 2) % 3]));
        for (int v = 0; v < 2; v++) {
            tb3po_cfg_t *g = &ac.line[v].gen;
            g->density = (uint8_t)(v ? f->dens * 2 / 3 : f->dens);       // the second line stays the sparser one
            g->accent = f->acc; g->slide = f->sld; g->oct_range = f->oct; g->scale = f->scale;
            // A KEY CHANGE WITH THE TRACK (Arlo 12-13: "could probably use an occasional key change"). The feels' own
            // roots left House and Hard in the home key every time. Each track away from home now moves by its place
            // in an eight-track round as well (a fourth, a tone, a fifth, ...), and the home track is the key as written.
            static const uint8_t k_shift[8] = { 0, 5, 2, 7, 0, 10, 3, 8 };
            g->root = (uint8_t)((s_home.gen[v].root + f->root + k_shift[gv.arr_track & 7]) % 12);
            if (AC_IS_PAD(ac.eng[v])) ac.eng[v] = f->glass ? AC_ENG_GLASS : AC_ENG_PAD;
            else { ac.eng[v] = AC_ENG_303; ac_new_line(v); }
        }
    }
    for (int i = 0; i < GV_PATS; i++) gv.pat[i].used = false;
}

// "Song From This": the playing pattern becomes pattern 1 of a record and the
// other seven slots are emptied, so the arranger carries this beat and these
// lines through the whole arc (it writes a new 303 line for the second half).
// Switches the arranger on (32 bars) if it was off.
// machine start: nothing is borrowed and no record is remembered (review 12-12: both lived in statics and
// outlasted a machine switch: a line came back as a pad it no longer was, 'home' restored an old record)
void gv_pat_start(void) { s_dual_was[0] = s_dual_was[1] = 0; s_home.have = false; s_clip_from = -1; gv.bank_ask = -1; }

void gv_arr_song(void)
{
    for (int i = 0; i < GV_PATS; i++) gv.pat[i].used = false;
    gv.pat_cur = 0; gv.pat_next = -1; gv.arr_count = 0; gv.arr_total = 0;
    gv.arr_track = 0; s_home.have = false;
    if (!gv.arr_bars) gv.arr_bars = 32;
    gv_pat_tag();
    bt.redraw_seq++; machine_state_dirty();
}

void gv_pat_clear(void) { gv.op |= GV_OP_CLEAR; }

// ---- preset: one hex string a slot (a cJSON number array of ~300 values a slot
// would take tens of KB of internal heap at every autosave) -------------------
#define PAT_HEX (BT_KITS * BT_TRACKS * 8 + 2 * 16 * 4 + 4 + 2)      // grids, lines, voices, drum source
static const char k_hex[] = "0123456789abcdef";
static char *put(char *o, unsigned v, int nib) { for (int i = nib - 1; i >= 0; i--) *o++ = k_hex[(v >> (4 * i)) & 15u]; return o; }
static int hexv(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; }
static bool get(const char **s, int nib, unsigned *v)
{
    unsigned r = 0;
    for (int i = 0; i < nib; i++) { int h = hexv(*(*s)++); if (h < 0) return false; r = r * 16u + (unsigned)h; }
    *v = r; return true;
}

static void pat_enc(char *w, const gv_pat_t *p)          // PAT_HEX + 1 bytes
{
    for (int k = 0; k < BT_KITS; k++) for (int t = 0; t < BT_TRACKS; t++) { w = put(w, p->on[k][t], 4); w = put(w, p->acc[k][t], 4); }
    for (int v = 0; v < 2; v++) for (int s = 0; s < 16; s++) { w = put(w, p->st[v][s].note, 2); w = put(w, p->st[v][s].flags, 2); }
    for (int v = 0; v < 2; v++) w = put(w, p->voice[v], 2);
    w = put(w, p->dsrc, 2);
    *w = 0;
}
static bool pat_dec(const char *s, gv_pat_t *out)
{
    gv_pat_t p; memset(&p, 0, sizeof(p));
    const size_t sl = s ? strlen(s) : 0;
    bool ok = s && (sl == PAT_HEX || sl == PAT_HEX - 2 || sl == PAT_HEX - 6);       // (- 2: before a pattern had a drum source; - 6: before the lines had voices, both 303)
    unsigned a = 0, b = 0;
    for (int k = 0; ok && k < BT_KITS; k++) for (int t = 0; ok && t < BT_TRACKS; t++) {
        ok = get(&s, 4, &a) && get(&s, 4, &b); p.on[k][t] = (uint16_t)a; p.acc[k][t] = (uint16_t)b; }
    for (int v = 0; ok && v < 2; v++) for (int st = 0; ok && st < 16; st++) {
        ok = get(&s, 2, &a) && get(&s, 2, &b); p.st[v][st].note = (uint8_t)a; p.st[v][st].flags = (uint8_t)b; }
    if (ok && sl >= PAT_HEX - 2) for (int v = 0; ok && v < 2; v++) { ok = get(&s, 2, &a); p.voice[v] = (uint8_t)a; }
    if (ok && sl == PAT_HEX) { ok = get(&s, 2, &a); p.dsrc = (uint8_t)(a <= GV_LOOPS ? a : 0); }
    p.used = ok;
    *out = p;
    return ok;
}

void gv_pat_save(cJSON *o)
{
    cJSON_AddNumberToObject(o, "pat", gv.pat_cur);
    cJSON_AddNumberToObject(o, "chain", gv.chain_len);
    cJSON_AddNumberToObject(o, "arr", gv.arr_bars);
    cJSON_AddBoolToObject(o, "sfx", !gv.sfx_off);
    cJSON_AddNumberToObject(o, "wander", gv.wander);
    cJSON_AddNumberToObject(o, "dfx", gv.dfx);
    // "tune" (the engineering numbers) is NOT saved any more (12-19): a bench tool. POST it to /remote/params to
    // try a value; it holds until the machine restarts.
    cJSON_AddNumberToObject(o, "dfxm", gv.dfx_move);
    cJSON_AddNumberToObject(o, "leng", ac.eng[0] * 10 + ac.eng[1]);      // (diagnostic) the engines playing NOW, line A x 10 + line B: a peak's borrowed 303 shows here, not in the saved "eng"
    cJSON_AddBoolToObject(o, "evolve", !gv.arr_fixed);
    cJSON_AddNumberToObject(o, "track", gv.arr_track);
    cJSON_AddNumberToObject(o, "arrc", gv.arr_count);                    // the bar within the section: a restart comes back where it left (12-12)
    cJSON_AddNumberToObject(o, "arrt", gv.arr_total);
    cJSON_AddBoolToObject(o, "arrloop", !gv.arr_noloop);
    cJSON_AddNumberToObject(o, "adsrc", gv.arr_dsrc);
    cJSON *arr = cJSON_AddArrayToObject(o, "pats");
    static char buf[PAT_HEX + 1];              // UI task only
    for (int i = 0; i < GV_PATS; i++) {
        gv_pat_t tmp; const gv_pat_t *p = &gv.pat[i];
        if (i == gv.pat_cur) { park(&tmp); p = &tmp; }          // the playing one is in the engines
        if (!p->used) { cJSON_AddItemToArray(arr, cJSON_CreateString("")); continue; }
        pat_enc(buf, p);
        cJSON_AddItemToArray(arr, cJSON_CreateString(buf));
    }
    // THE RECORD AS WRITTEN, while a later track plays: without it a restart in a
    // later track made that track's feel the record (12-11: a flash in "Hard" left
    // the swing at 0 and Arlo heard it "less funky")
    if (s_home.have && (gv.arr_track & 3)) {
        cJSON *h = cJSON_AddObjectToObject(o, "home");
        cJSON_AddNumberToObject(h, "sw", s_home.swing);
        pat_enc(buf, &s_home.pat);
        cJSON_AddStringToObject(h, "pat", buf);
        cJSON *ga = cJSON_AddArrayToObject(h, "gen");
        for (int v = 0; v < 2; v++) {
            const tb3po_cfg_t *g = &s_home.gen[v];
            const double t[8] = { (double)g->seed, g->density, g->accent, g->slide, g->oct_range, g->root, g->scale, g->base_oct };
            cJSON_AddItemToArray(ga, cJSON_CreateDoubleArray(t, 8));
        }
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
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "sfx")) && cJSON_IsBool(j)) gv.sfx_off = !cJSON_IsTrue(j);
    { const cJSON *t = cJSON_GetObjectItemCaseSensitive(node, "tune");
      if (cJSON_IsObject(t)) for (int i = 0; i < GT_N; i++)
          if ((j = cJSON_GetObjectItemCaseSensitive(t, gv_tune[i].key)) && cJSON_IsNumber(j))
              gv.tn[i] = (int16_t)(j->valueint < gv_tune[i].lo ? gv_tune[i].lo : j->valueint > gv_tune[i].hi ? gv_tune[i].hi : j->valueint); }
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "dfx")) && cJSON_IsNumber(j)) gv.dfx = (uint8_t)(j->valueint < 0 ? 0 : j->valueint > 3 ? 3 : j->valueint);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "wander")) && cJSON_IsNumber(j)) gv.wander = (uint8_t)(j->valueint < 0 ? 0 : j->valueint > 3 ? 3 : j->valueint);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "arrloop")) && cJSON_IsBool(j)) gv.arr_noloop = !cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "evolve")) && cJSON_IsBool(j)) gv.arr_fixed = !cJSON_IsTrue(j);
    const cJSON *arr = cJSON_GetObjectItemCaseSensitive(node, "pats");
    if (cJSON_IsArray(arr)) {
        for (int i = 0; i < GV_PATS; i++) {
            const cJSON *it = cJSON_GetArrayItem(arr, i);
            gv_pat_t p;
            pat_dec(cJSON_IsString(it) ? it->valuestring : NULL, &p);
            gv.pat[i] = p;
        }
        // the engines' own preset (loaded just before) already holds the playing pattern
        if ((j = cJSON_GetObjectItemCaseSensitive(node, "pat")) && cJSON_IsNumber(j) && j->valueint >= 0 && j->valueint < GV_PATS)
            gv.pat_cur = (int8_t)j->valueint;
        gv.pat_next = -1;
    } else if ((j = cJSON_GetObjectItemCaseSensitive(node, "pat")) && cJSON_IsNumber(j) && j->valueint >= 0 && j->valueint < GV_PATS) {
        gv.pat_next = (int8_t)j->valueint;     // a bare "pat": ask for that pattern at the bar line (remote)
    }
    // a save made in a later track: carry on in that track, with the record it came from
    // (only as the machine starts: a preset posted back while it plays must not wind the arrangement back)
    if (gv.blocks < 1400) {
        if ((j = cJSON_GetObjectItemCaseSensitive(node, "arrc")) && cJSON_IsNumber(j) && j->valueint >= 0 && j->valueint < 64) gv.arr_count = (uint16_t)j->valueint;
        if ((j = cJSON_GetObjectItemCaseSensitive(node, "arrt")) && cJSON_IsNumber(j) && j->valueint >= 0) gv.arr_total = (uint32_t)j->valueint;
    }
    const cJSON *h = cJSON_GetObjectItemCaseSensitive(node, "home"), *tk = cJSON_GetObjectItemCaseSensitive(node, "track");
    const cJSON *hp = h ? cJSON_GetObjectItemCaseSensitive(h, "pat") : NULL, *ga = h ? cJSON_GetObjectItemCaseSensitive(h, "gen") : NULL;
    if (cJSON_IsObject(h) && cJSON_IsNumber(tk) && (tk->valueint & 3) && cJSON_IsString(hp) && cJSON_IsArray(ga) && cJSON_GetArraySize(ga) == 2) {
        gv_pat_t p;
        bool ok = pat_dec(hp->valuestring, &p);
        tb3po_cfg_t g[2];
        for (int v = 0; ok && v < 2; v++) {
            const cJSON *e = cJSON_GetArrayItem(ga, v);
            ok = cJSON_IsArray(e) && cJSON_GetArraySize(e) == 8;
            if (!ok) break;
            g[v] = ac.line[v].gen;
            double t[8];
            for (int k = 0; k < 8; k++) { const cJSON *n = cJSON_GetArrayItem(e, k); t[k] = cJSON_IsNumber(n) ? n->valuedouble : 0.0; }
            #define CL(x, lo, hi) ((uint8_t)((x) >= (double)(lo) ? ((x) <= (double)(hi) ? (x) : (double)(hi)) : (double)(lo)))   /* (the same limits as the lines' own preset: root and scale index tables) */
            g[v].seed = (t[0] >= 0.0 && t[0] < 4294967296.0) ? (uint32_t)t[0] : g[v].seed;
            g[v].density = CL(t[1], 0, 100); g[v].accent = CL(t[2], 0, 100); g[v].slide = CL(t[3], 0, 100);
            g[v].oct_range = CL(t[4], 1, 3); g[v].root = CL(t[5], 0, 11); g[v].scale = CL(t[6], 0, TB3PO_NSCALES - 1); g[v].base_oct = CL(t[7], 0, 4);
            #undef CL
        }
        if (ok) {
            s_home.have = false;                 // (the audio task reads it only at a bar line, and only when have)
            s_home.pat = p; s_home.gen[0] = g[0]; s_home.gen[1] = g[1];
            const cJSON *sw = cJSON_GetObjectItemCaseSensitive(h, "sw");
            s_home.swing = (uint8_t)(cJSON_IsNumber(sw) ? sw->valueint : bt.swing);
            gv.arr_track = (uint8_t)tk->valueint;
            s_home.have = true;
        }
    }
    else if (cJSON_IsNumber(tk) && !(tk->valueint & 3) && tk->valueint >= 0 && tk->valueint < 256 && gv.blocks < 1400)
        gv.arr_track = (uint8_t)tk->valueint;     // a home track later in the round (4, 8): no record to carry, but the count is kept
    gv_pat_tag();
}
