#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "cvmtx.h"
#include "cJSON.h"
#include "pattern.h"
#include "master.h"
#include "beats_priv.h"

enum { GV_F_DRUMS = 0, GV_F_ACID, GV_F_MIX };
enum { GVM_DRUMS = 0, GVM_ACID, GVM_MASTER, GVM_PUMP, GVM_ACIDB, GVM_IN, GVM_N };   // ACID = 303 A; 303 B is last so the knob map and old presets keep their places
// the mixer's faders (Pump = the master's PUMP pot)
// THE LINE INPUT IN THE MIX (Arlo 12-11): fader GVM_IN (0 = out of circuit), summed
// before the master, through a gate: open, ducked by the kick, or opened by the
// steps of a hat row or a 303 line
enum { GV_IG_OPEN = 0, GV_IG_PUMP, GV_IG_CH, GV_IG_OH, GV_IG_A, GV_IG_B, GV_IG_N };
enum { GV_OP_PASTE = 1, GV_OP_CLEAR = 2 };
enum { GV_REC_OFF = 0, GV_REC_ARMED, GV_REC_ON, GV_REC_ENDING };
#define GV_PATS 8
#define GV_LOOPS 4
// live tuning: see groove_state_t.tn
enum { GT_DFX_RATE = 0,   // drum FX: chance base per level, of 256 (a move is likely at x2, rare at x1/8)
       GT_DFX_THROW,      // drum FX: echo throw send, %
       GT_DFX_HAT,        // drum FX: hat decay movement with the track's energy, % of the pot's range
       GT_DFX_BD,         // drum FX: kick decay at the top of a build, %
       GT_DFX_SD,         // drum FX: snare tone drift, %
       GT_W_SPAN,         // knob wander: random drift, % of the built-in spans
       GT_W_BIAS,         // knob wander: the arranger's push into and out of builds, %
       GT_DUAL,           // two 303s (a peak borrows the pad line): the second one up by this, tenths of a dB; the first down by a quarter of it
       GT_SOLO,           // one 303 beside a pad line: the 303 up by this, tenths of a dB
       GT_LFO,            // knob wander: how often a 303 line's cutoff goes onto a tempo LFO for a few bars, % of the built-in chance
       GT_SFX_LVL,        // arrange SFX level, %
       GT_SFX_ECHO,       // SFX echo feedback, %
       GT_BUILD,          // snare builds: how many big rises in 8 get one
       GT_N };
typedef struct {
    bool used;
    uint16_t on[BT_KITS][BT_TRACKS], acc[BT_KITS][BT_TRACKS];
    bstep_t st[2][16];
    uint8_t dsrc;                   // the drums in this pattern: 0 = the kit, 1..GV_LOOPS = that sampled loop (groove_loop.c)
    uint8_t voice[2];               // each line's voice in this pattern: eng | pseq << 1 | pbars << 4 (acid_priv.h)
} gv_pat_t;
// the CV matrix's destinations: offsets, live on every page
enum { GC_A_CUT = 0, GC_A_RES, GC_A_ENV, GC_A_DEC, GC_B_CUT,
       GC_BD_DEC, GC_BD_TUNE, GC_SD_TONE, GC_HAT_DEC,
       GC_SWING, GC_DRUM_LVL, GC_ACID_LVL, GC_BEAT, GC_TRANSP, GC_DENS, GC_A_TR, GC_B_TR, GC_A_DENS, GC_N };

typedef struct {
    volatile bool up;               // both engines started
    uint32_t seen_bt, seen_ac, seen_mix;   // focus counters, last seen (audio task)
    volatile uint32_t mix_seq;      // bumped when the Mix page is entered
    int focus;                      // GV_F_*: who has the four knobs
    uint8_t level[GVM_N];           // 100 = unity (square law, as X0X's mixer)
    cvmtx_t mtx;                    // K5..K7 on the three faders while the Mix page has the knobs
    int settle;                     // blocks before a knob may pick a fader up
    volatile float peak;            // mix peak after the master, before the limiter (1.0 = full scale); UI clears
    volatile int stack_free;        // audio task stack high-water mark, bytes (diagnostic)
    // the drum load governor (see bt.shed): the drums' cost over the last beat
    uint32_t gov_sum, gov_n, gov_hash; int16_t gov_budget; int8_t gov_step; uint8_t gov_skip, gov_quiet, gov_back;
    volatile uint32_t t_us[4];      // smoothed cost: mixer knobs / drums / 303 / out+rack (diagnostic)
    volatile uint16_t t_wst[9];     // the costliest 16-block stretch since the last read (mean per block): the four stages, then pat, bar, drum FX move, build, fill ("wst")
    volatile uint16_t t_rush;       // times the fast load guard stepped in since the last read ("rush")
    struct { float ph, beats, depth, amt; uint8_t bars; } lfo[2];     // the wander's LFO, a line each: phase 0..1, beats a cycle, pot units, fade 0..1, bars left
    uint16_t lfo_n;                 // LFO spells started (diagnostic)
    volatile uint16_t t_over;       // 16-block stretches averaging over 640 us since the last read
    volatile uint32_t blocks;       // process() calls since start (diagnostic: 1378.1/s when on time)
    bool lite_auto;                 // Groove picks the 303's light mode itself (drive on / two lines)
    bool part_on[2];                // drums / 303: off = the engine stops, not just a closed fader
    cvmtx_t cmtx;                   // the CV matrix (GC_*)
    float lvl_off[2];               // CV onto the drum / 303 fader, in fader units
    int8_t mod_kit;                 // the kit the drum destinations were resolved for (-1 = redo)
    // patterns
    gv_pat_t pat[GV_PATS];
    uint8_t clk_seen;               // the external clock as last seen: 0 unknown, 1 quiet, 2 locked (see groove_process)
    volatile uint8_t arr_dsrc;      // the arranger has dropped a loop in for this section (1..GV_LOOPS; 0 = no): it wins over dsrc and is never stored
    uint8_t arr_noloop;             // the arranger leaves the loops alone
    uint8_t loop_tape;              // loops are read at the clock's tempo, as tape (pitch follows); 0 = sliced at their own pitch
    volatile uint8_t dsrc;          // the playing pattern's drum source (gv_pat_t.dsrc)
    // asked for by the UI task, done by the audio task at the top of a block (the grids and lines are being
    // sequenced: written from the UI they were heard half old, half new)
    volatile uint8_t op;            // GV_OP_* bits
    volatile bool dens_ask;         // the density row moved: redo the playing generated beat (audio task)
    volatile int8_t bank_ask;       // a bank beat to load: -1 none, gv_bank_n() = a new random one
    int8_t pat_cur, pat_next;       // playing / asked for at the next bar line (-1 = none)
    uint8_t arr_fixed;              // 1 = the arranger repeats one record; 0 = each time round is a new TRACK with a new feel
    uint8_t arr_track;              // times round the arc (0 = the record as written)
    uint8_t sfx_off;                // the arranger's punctuation sounds switched off
    // DRUM FX (12-12, Arlo: "the beats vary but the drum sounds stay pretty static"): with the arranger on, the
    // kit's voices move with the track's energy, and now and then a bar gets a MOVE on the drum bus.
    uint8_t dfx;                    // 0 off, 1 Low, 2 Mid, 3 High
    uint8_t dfx_move;               // this bar's move: GV_DFX_* (groove_pat.c picks it as the bar starts)
    uint8_t dfx_from, dfx_to;       // the steps it covers, [from, to)
    uint8_t dfx_var;                // a number for the move to vary by
    // LIVE TUNING (12-12, Arlo: "can we make it so that changes to groove dont need a full restart"): the
    // numbers that keep getting adjusted, as settings. Preset object "tune" (GET/POST /remote/params), saved.
    int16_t tn[GT_N];
    uint8_t arr_hit;                // what the arranger owes the next bar's one: 1 = boom (a big arrival, where the riser ends), 2 = fall (a drop)
    uint8_t arr_bars;               // THE ARRANGER: 0 off, else bars a pattern (8/16/32/64) before it moves on
    uint16_t arr_count;             // bars this pattern has played
    uint32_t arr_total;             // bars since the arranger was switched on (its slow LFO's clock)
    float arr_hp0, arr_hp1;         // this bar's share of the drum highpass climb, 0..1 (both 0 = none)
    float dhp_a, dhp_z[2];          // the arranger's highpass on the drums: coefficient (0 = out of circuit), state
    uint8_t chain_len;              // 1 = off; N = play patterns 1..N in turn, a bar each
    int8_t prev_step;
    int8_t  cv_beat;                // the bank slot the Beat CV last sat in (-1 = not read yet)
    int8_t  bank_cur;               // the beat bank entry last loaded: -1 none, GV_BANK_N = Random
    // THE LOOP (Arlo 12-19): TR2 holds the drums and both lines in a window of steps. K6 moves the window and
    // K7 sets its length while it is on (borrowed from the page). The song carries on underneath.
    volatile uint8_t sl_on;       // audio task writes
    int16_t tr_ref[2];              // CV1 / CV2 transpose: the lowest level seen since the machine started (its 0)
    volatile uint8_t tr_held;       // bit 0 / 1: TR1 / TR2 has been down ~0.15 s (the button line shows the hold's job)
    int8_t dens_off;                // the CV matrix's push on Beat Density, in its 0..100 units (GC_DENS)
    uint8_t sl_tgt;                 // what it holds: 0 all, 1 drums, 2 line A, 3 line B (saved "lpt"; a long TR2 press steps it)
    uint8_t sl_stay;                // release: 0 = the song is where it would have been, 1 = it goes on from the loop (saved "lps")
    uint8_t sl_li;                // length, an index into gv_sl_len[] (saved "lpn")
    uint8_t beat_dens;              // the beat generator's density, 0..100
    // master bus (X0X): compressor + pump, filter, limiter
    master_t mst;
    int16_t mst_want[MST_NPARAMS];  // pot values asked for by the UI / a preset, -1 = none (applied in the audio task)
    uint8_t seen_kick;
    volatile float gr_db;           // gain reduction for the screen
    int sel;                        // Mix page: the fader the encoder turns
    uint8_t in_gate;                // GV_IG_*
    uint8_t seen_kick_in; int in_att;   // the input's own duck: kick counter last seen, attack samples left
    float in_env, in_duck;          // step gate 0..1 (slewed); duck 0..1 (1 = fully down)
    // KNOB WANDER (Arlo 12-12, after the Endless Acid Banger): each 303 line's Cutoff / Reso / EnvMod / Decay
    // drifts on a slow random walk around where its pot sits; a pot you move holds still for a while
    volatile uint8_t arr_auto;      // the arranger is loading its next track: nothing it does here asks for an autosave
    uint8_t wander;                 // ALWAYS 0 since 12-19 (Arlo: drop the wander, keep the arranger's sweep). The drift,
                                    // its LFO and its bias are still in groove.c, switched off by this; nothing sets it.
    uint8_t sweep;                  // the arranger's 16-bar cutoff sweep on the 303 lines (saved "sweep", default on)
    float w_off[2][4], w_vel[2][4]; // the drift, in pot units, and its speed
    uint8_t w_seen[2][4];           // the pots as last seen
    uint8_t w_touch[2][4];          // 100 ms ticks left of "hands on": 200..100 still, 100..0 easing back in
    // THE WANDER KNOWS THE ARRANGEMENT (Arlo 12-12: "fades the knobs up and down intelligently leading into and
    // out of builds"): an intensity the arranger sets a bar at a time, -1..1, this bar's start and end. Up through
    // the bars before a big rise (cutoff, resonance, env mod and decay all climb), let down over the bars after
    // it, low and closed while the kick rests, a little up in the peaks.
    float w_i0, w_i1;
    // RECORD TO CARD (Arlo 12-11: "record this to card as it plays"): the core's output bounce (a BNC_ take in
    // usr/REC), started and ended on a bar line so a take is a whole number of bars
    volatile uint8_t rec;           // GV_REC_*
    volatile uint16_t rec_bars;     // bars recorded so far
} groove_state_t;

extern groove_state_t gv;
#define GV_DSRC() (gv.arr_dsrc ? gv.arr_dsrc : gv.dsrc)     // what the drums are right now

void gv_beat_redens(void);       // AUDIO TASK: the playing generated beat again, at the density now set
void gv_beat_gen_save(cJSON *o); void gv_beat_gen_load(const cJSON *node);   // the generated beat's recipe (density redoes it)
void gv_strip_cells(void *cells);                  // UI task: K6 / K7 read Pos / Length while the loop is on
#define GV_SL_N 10
extern const uint8_t gv_sl_sub[GV_SL_N];          // retriggers a step for the sub-step cells (8 4 3 2), 1 for the rest
extern const uint8_t gv_sl_len[GV_SL_N];          // steps: 1 2 3 4 6 8 16
extern const char *const gv_sl_name[GV_SL_N];
void gv_new_beat(void);          // AUDIO TASK (the UI asks with gv_bank_ask(gv_bank_n()))
void gv_btn_line(int y, bool force);     // the status line of the three play pages: what TR1 / TR2 do now, and the recorder (UI task)
void gv_rec_toggle(void);        // the hub's Record row (UI task)
void gv_pat_block(void);
void gv_pat_tag(void);
void gv_pat_start(void);
// the arranger's punctuation (groove_sfx.c)
void gv_sfx_init(void);
void gv_sfx_tempo(int step_frames);
void gv_sfx_riser(int frames);                    // noise climbing for this long, then cut
void gv_sfx_fall(int in_frames, int frames);      // noise coming down, starting in_frames from now
void gv_sfx_boom(int in_frames);
void gv_sfx_ping(int in_frames, int note, int kind);   // kind 0 glass ping, 1 tock, -1 take turns
void gv_sfx_stop(void);
extern const struct gv_tune { const char *key; int16_t def, lo, hi; } gv_tune[GT_N];
#define GT(i) ((float)gv.tn[i])
enum { GV_DFX_NONE = 0, GV_DFX_THROW, GV_DFX_STUTTER, GV_DFX_CRUSH, GV_DFX_DIP };
void gv_dfx_block(float *l, float *r, int n, int step, int step_frames);   // audio task: the drum bus (int16 scale) through this bar's move
bool gv_sfx_render(float *out, int n);
// sampled loops in place of the drums (groove_loop.c)
int  gv_loop_load(int i, const char *id);         // UI task; "" = empty the slot
void gv_loop_unload(int i);
bool gv_loop_ok(int i);
const char *gv_loop_name(int i);
int  gv_loop_bars(int i);
void gv_loop_step(int i, uint32_t bar, int step, float bpm);
int  gv_loop_bpm(int i);
uint8_t gv_arr_borrowed(int v);                  // the pad voice the arranger's peak has borrowed from line v (0 = none)
void gv_loop_cut(void);
bool gv_loop_render(float *out, int n);
void gv_arr_song(void);          // the playing pattern -> a whole record (empties the other slots)
int  gv_arr_len(int pat);         // bars the arranger gives this pattern
void gv_pat_save(cJSON *o);
void gv_pat_load(const cJSON *node);
void gv_pat_adj(int dir);
int  gv_bank_n(void);
int  gv_bank_find(const char *name);              // beats in the bank
void gv_bank_load(int i);          // a bank beat into the playing pattern's drums (both kits). AUDIO TASK
void gv_bank_ask(int i);           // the same, asked for from the UI task; gv_bank_n() = a new random beat
void gv_bank_adj(int dir);         // the drum page's beat tag: through the bank, then Random (each turn a new one)
void gv_bank_tag(void);
void gv_pat_copy(void);
void gv_pat_paste(void);
void gv_pat_clear(void);
int  gv_pat_clip(void);            // the slot the clipboard was copied from, -1 = empty
