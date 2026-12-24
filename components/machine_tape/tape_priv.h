// Tape — a single-track tape recorder/looper with eyes. One PSRAM tape, mono
// or stereo (Setup "Channels"), of a Setup-chosen length: record line-in onto
// it, or load any pool sample. The screen is ONE BIG WAVEFORM with the loop
// window, the playhead and a beat grid (the take's own beat when it carries a
// clock stamp, else the core clock's). Playback loops the window; a stamped
// take follows the clock and holds its bar line (Clock Lock).
// Signal path: input -> drive -> FX rack -> record head (FX Route PRE prints
// the rack, POST keeps it after the head, OFF bypasses it); the DJ filter and
// Level sit on the OUTPUT and are never recorded.
// Knobs (CV-matrix entries, tape_mtx_defaults): K5 Speed, K6 Scrub, K7 Length,
// K8 Filter. TR1 play/stop, TR2 record / overdub.
// Edits (copy/cut/paste, normalize, reverse, fade) need a stopped transport
// and hold it while they run (TP_EDIT in tape.c).
#ifndef TAPE_PRIV_H
#define TAPE_PRIV_H

#include "scope.h"
#include <stdint.h>
#include <stdbool.h>
#include <math.h>      // tp_cut_eff's powf
#include "clock.h"
#include "svf.h"
#include "reverb.h"
#include "fxdelay.h"
#include "overdrive.h"
#include "flanger.h"
#include "tremolo.h"
#include "fxfilter.h"
#include "fxrack.h"
#include "cvmtx.h"
#include "sample_ram.h"   // SAMPLE_ID_LEN

#define TP_RATE      44100
#define TP_PEAKS     300              // overview columns
#define TP_FADE_MS   15               // "Fade Edges" ramp
#define TP_LEN_OPTS  3                // the Tape Len choices (TP_LEN_SECS in tape.c)

// The tape is a BLOCK LIST, not one slab: single PSRAM allocs > ~2.1 MB are
// refused on this board (slicer lesson — and exactly how tape-v1's first
// boot failed: the 30 s tape is a 2.65 MB alloc). The clipboard uses the same
// shape.
//
// BANKS ARE 128 KB (2^16 frames), down from 1 MiB (2026-07-25). PSRAM on this
// board totals 4.00 MB — the ESP32 can only map 4 MB of external RAM into its
// address space, so that is a HARDWARE ceiling, not a config. At 1 MiB
// granularity a 30 s tape (2.52 MB of audio) rounded up to 3 whole banks and
// threw away 0.48 MB — a sixth of the entire pool — for nothing. Finer banks
// hand that back to the tape, which is what buys the extra seconds.
#define TP_BLK_SHIFT  16
#define TP_BLK_FRAMES (1u << TP_BLK_SHIFT)
#define TP_BLK_MASK   (TP_BLK_FRAMES - 1u)
#define TP_MAX_BLK    36              // ceiling is free PSRAM, not this (36 = 52 s)

typedef struct {
    int16_t *blk[TP_MAX_BLK];
    int      nblk;
    uint32_t cap;                     // frames
} tp_bank_t;

static inline int16_t bank_rd(const tp_bank_t *b, uint32_t i)
{
    return b->blk[i >> TP_BLK_SHIFT][i & TP_BLK_MASK];
}
static inline void bank_wr(tp_bank_t *b, uint32_t i, int16_t v)
{
    b->blk[i >> TP_BLK_SHIFT][i & TP_BLK_MASK] = v;
}

enum { TPS_INPUT = 0, TPS_TAPE };     // record source
enum { TPT_TOGGLE = 0, TPT_RETRIG, TPT_GATE, TPT_N };
// Setup: the rules of scrub and Length on a clock-stamped take (first = as it was)
enum { TSS_BEATS = 0, TSS_LOOP, TSS_N };            // Scrub Step: the beat grid | one loop length a step
enum { TSH_KEEP = 0, TSH_RESTART, TSH_N };          // Scrub Head: keep its place in the loop | start the loop again
enum { TLF_AUTO = 0, TLF_HEAD, TLF_START, TLF_N };  // Length From: scrub point once scrub has moved | the playhead | the loop start
enum { TLL_ODD = 0, TLL_EVEN, TLL_BEFORE, TLL_N };  // Length Left: odd lengths | the same lengths | the same, ending at the point
enum { TPL_SLIDE = 0, TPL_REPEAT, TPL_HOP, TPL_N };   // Loop Feel: the five rules below, set together (tape_set_feel)
enum { TLQ_NOW = 0, TLQ_16TH, TLQ_BEAT, TLQ_N };    // Loop Change: at once | on the next sixteenth | on the next beat
enum { TPST_NONE = 0, TPST_TAKE, TPST_GUESS, TPST_FOUND };
enum { TPA_IDLE = 0, TPA_RUN, TPA_DONE, TPA_FAIL };
int  tape_tempo_start(void);        // UI: run the tempo finder on the loaded sample (background)
void tape_set_loop_beats(int n);    // UI: the tape is n beats long (sets the stamp by hand)
void tape_window_to_bars(void);     // set the play window to the whole bars that fit
int  tape_loop_beats(void);         // beats in the tape by its stamp, 0 = none
enum { TPR_PUNCH = 0, TPR_MOMENTARY }; // TR2 record behaviour: edge-toggle vs gate-held
enum { TPD_TAPE = 0, TPD_CARD };      // record destination: PSRAM loop tape / long WAV to card
// punch-out quantize: immediate / whole beats / whole bars / a PHRASE of 1, 2, 4, 8,
// 16 or 32 bars (whichever is nearest; the take rolls on to reach it)

typedef struct {
    // tape
    tp_bank_t tape;                   // PSRAM banks: mono, or the LEFT channel
    tp_bank_t tape_r;                 // the RIGHT channel (stereo only; same length)
    bool      stereo;                 // Setup "Channels": two banks share the memory, so half the time
    uint32_t cap;                     // usable frames (== tape.cap)
    uint32_t len;                     // used extent (record/load high-water)
    int      len_sel;                 // 0/1/2 -> 15/30/60 s (realloc on change)
    // crop window (frames; out exclusive; in < out <= len when len > 0)
    uint32_t in_pt, out_pt;
    // transport
    double   pos;                     // playhead
    volatile bool playing;
    volatile bool recording;          // record state (driven by TR2)
    volatile bool rec_extend;         // this record pass started from empty -> extend len (fill)
    int      rec_mode;                // TPR_PUNCH | TPR_MOMENTARY (Setup)
    int      rec_dest;                // TPD_TAPE | TPD_CARD (Setup): loop tape vs long WAV
    uint32_t rec_stop_target;        // frame to finalize a fresh take at (0 = none pending)
    uint32_t tr2_hold;                // frames TR2 gate held (punch: long-hold = erase, arm)
    bool     tr2_armed;               // long-hold erased the tape -> record starts on release
    bool     full_latch;              // momentary: tape filled while held -> wait for a release
    volatile bool fit_req;            // a fresh take just ended: the UI task picks its loop window (tape_fit_kick)
    float    fit_bf;                  // frames per beat for that (the take's stamp, else the clock at the stop; 0 = none)
    bool     tr2_recgest;             // this TR2 press STARTED a recording (overdub or fresh take)
                                      // -> holding it converts the take into an erase + re-arm.
                                      // Not set by a punch-OUT press, so holding after punching
                                      // out can never wipe the take you just finished.
    int      rec_src;                 // TPS_INPUT | TPS_TAPE (re-print)
    bool     ovr_mix;                 // Setup Overdub: add the input to the tape (false = replace)
    float    ovr_keep;                // Setup Dub Keep: share of the old layer left by each mix pass (1 = all)
    bool     monitor;                 // hear input through FX while stopped
    int      fx_route;                // TPFX_* — where the chain sits vs the record head
    bool     play_oneshot;            // crop end: stop (one-shot) vs wrap (loop, default)
    bool     play_rev;                // PLAY MODE's other half: the window is read back to front (playback only)
    // grid
    // clock: the CORE clock (clock_core(), clock.h) — source / ppq / internal
    // BPM are module-wide settings now; Tape's Setup rows write through
    // Tape's own tone stage, distinct from the rack's FILT/BAND bricks: DRIVE
    // (cubic soft-clip) on the INCOMING audio, ahead of the rack and printed;
    // the FILTER (svf) on the OUTPUT since 2026-12-16, heard and never printed.
    float    res01;
    float    drive;                   // 0..1 cubic soft-clip amount
    svf_t    flt;
    float    dj_k;                    // the cutoff knob 0..1 as DJ mode reads it (0.5 = open)
    svf_t    flt_r;                   // right channel of the same stage (stereo)
    // FX rack: the shared curated slot rack (FX1/FX2 generic + FX3 reverb). Tape
    // owns these effect instances; tp_rk is a pointer-view over them. Rate effects
    // are clock-synced (Tape sets tp_rk.bpm each block -> dub delays lock to grid).
    reverb_t    rv;
    fxdelay_t   dly;
    overdrive_t od;
    flanger_t   flg;
    tremolo_t   trem;
    fxfilter_t  filt;                 // rack LP/HP/BP brick
    fxfilter_t  band;                 // rack base/width brick
    int8_t      fx_slot[FX_NSLOT_GEN];
    float    level;                   // output volume (post-record-tap)
    // CV matrix (the shared cvmtx widget, Tape = first host): live OFFSETS,
    // non-destructive like win_move. IN/OUT move their crop points and WIN
    // slides the whole window (each as amt * CV, in fractions of len);
    // LEVEL adds onto the output master (full-negative = VCA-style duck to
    // silence); CUTOFF offsets the Setup filter in the LOG domain (matches
    // K6's 30*200^x taper). Values are computed once per block in the audio
    // task into mx_* and read wherever the base value applies — including
    // tape_eff_window, which the UI task also calls (aligned float
    // load/store is atomic on this core, the win_move precedent).
    cvmtx_t  mtx;
    volatile float mx_in, mx_out, mx_win;   // -1..+1, fraction of len
    volatile float mx_lvl;                  // -1..+1, additive on level
    volatile float mx_cut;                  // -1..+1, log-domain octaves-ish
    // The knobs are ABSOLUTE entries of the CV matrix (tape_mtx_defaults):
    // K5 speed, K6 scrub, K7 length, K8 filter. Drive is Setup-only (Arlo 2026-07-25).
    int8_t   tr_play;                 // transport gate, 8 = TR1 / 9 = TR2 (preset "ptr", default TR1)
    // what the transport gate DOES (preset "ptm"): toggle play/stop (default), restart
    // from the window start on every hit, or play only while held
    int8_t   play_trig;               // TPT_TOGGLE | TPT_RETRIG | TPT_GATE
    int8_t   feel;                    // TPL_*: the Setup row; it sets the five below and nothing else does
    int8_t   scrub_step, scrub_head, len_from, len_left, loop_q;   // TSS_ / TSH_ / TLF_ / TLL_ / TLQ_
    // where the clock stamp (tape_bf) came from, and the tempo finder's state
    uint8_t  stamp_src;               // TPST_NONE | TPST_TAKE (recorded / sidecar) | TPST_GUESS (loop length) | TPST_FOUND (analysis)
    volatile int an_state;            // TPA_IDLE | TPA_RUN | TPA_DONE | TPA_FAIL
    volatile int an_progress;         // 0..100 while TPA_RUN
    bool     follow_now;              // playing at the clock's tempo (LOCK adds the beat-phase hold)
    char     lb_id[SAMPLE_ID_LEN];    // a hand-set Loop Beats: for this sample... (preset "lbid"/"lbf")
    float    lb_bf;                   // ...this many frames a beat
    volatile bool an_want;            // start the tempo finder once the one still running has gone (UI tick)
    int8_t   tr_rec;                  // record punch gate, 8 / 9 (preset "rtr", default TR2)
    float    win_move;                // Scrub (K6): the window shift, as a fraction of the tape
    float    spd_k;                   // Speed (K5): 0..1 (0.5 = noon = straight); performance-only
    volatile long  len_off;           // Length: where the short loop sits inside the window (frames from its start)
    volatile long  len_fr;            // Length destination: the loop's length in frames (0 = the window as cropped)
    volatile long  mov_fr;            // the window shift (Scrub + matrix) in frames, on the beat grid when the tape has one
    float    spd_user;                // the speed multiple it asks for, glided (1 = straight)
    // clipboard
    // overview peaks (rebuilt by the UI task; dirty range for live record)
    uint8_t  peaks[TP_PEAKS];
    volatile uint32_t peaks_done;     // frames covered by peaks so far
    volatile uint32_t peak_span;      // frames the 300 peak columns are spread over (= the view when built)
    // background save job (Save Crop + auto-save both route through it)
    volatile bool save_busy;
    char     save_id[16];             // last minted take id ("" = none); 16: past 9999 it grows
    uint32_t save_a, save_b;          // frames [a,b) the writer will emit
    bool     save_crop;              // true = an actively-cropped take (marked TCR_)
    bool     save_adopt;             // this save makes the file the take (see tape_spawn_save)
    bool     save_keep_dirty;        // the quiet save of a cropped take: leave/load still owes the crop
    volatile bool save_ok;           // the last writer closed a whole file (false on fopen/alloc/short write)
    volatile uint32_t dirty_gen;     // bumped per punch-in (audio task)
    uint32_t save_gen;               // dirty_gen when the running save began
    // The writer reads the bank in the background while the audio task may still
    // be recording INTO it (an overdub punch during a drop, or a fresh take
    // rolling over a deferred auto-save). The audio task sets this when it writes
    // a frame inside [save_a,save_b), so the file is reported as suspect rather
    // than quietly containing a blend of the old and new material.
    volatile bool drop_spoiled;
    // crop-drop ADOPTION: after the writer closes the file, the UI task loads it
    // back as the tape's content (the "crop" half of the gesture). Deferred
    // because the load must not race the writer, and it needs UI context (SD).
    char     adopt_id[16];           // "" = nothing pending
    bool     adopt_resume;           // transport was rolling -> play the new take
    // monitor mute while a load streams from the card: without it you sit on the
    // raw line-in for the whole read (very audible on the crop's load-back, which
    // happens mid-performance). Slewed, so muting doesn't click.
    volatile bool loading;           // a tape_load() is in flight
    float    mute_g;                 // 0..1 smoothed monitor gain
    // auto-save: takes persist to the card when you move on from them (a fresh
    // take overwrites, or you leave Tape). A recorded buffer is never lost.
    bool     take_dirty;             // buffer holds unsaved recorded audio
    bool     cropped;                // user actively set the crop on this take
    volatile bool autosave_req;      // audio task -> UI task: spawn the deferred save
    volatile bool save_missed;       // ... a request that found the writer busy: made again when it is done
    volatile bool persist_req;       // audio / writer task -> UI task: write tapelast (restore_id changed)
    // session continuity: the id of what's in the buffer (last saved take id or
    // loaded sample name); persisted to CONFIG "tapelast" on leave and reloaded
    // on return so work-in-progress survives a machine switch.
    char     restore_id[SAMPLE_ID_LEN];
    char     web_load[SAMPLE_ID_LEN];        // a web 'load to machine' request, run on the UI tick
    volatile bool web_load_req;
    bool     edit_pending;                   // an edit not yet on the card (quiet-pause save)
    int64_t  edit_us;                        // when the last edit landed
    bool     restore_pending;        // reload the persisted take on first Tape-screen entry
    int      take_num;               // session take counter -> "REC-###" title until saved
    // load progress ("" = idle) for the menu
    // Crop-drop confirmation for the Live page: the drop is a background copy
    // with no visible effect on the tape, so without this it looks like nothing
    // happened. Holds the dropped id; counts down on the SLOW menu tick.
    char     drop_note[16];
    int      drop_ticks;
    // ---- CLOCK LOCK (2026-12-09) ---------------------------------------------
    // A take recorded against a locked clock is STAMPED: how many tape frames a
    // beat of the material takes, and the clock's beat phase when frame 0 was
    // recorded. Playback then follows the clock by speed (the Deck's way): the
    // base rate is material tempo -> clock tempo, and a gentle phase term keeps
    // each tape position on the beat phase it was recorded at. tape_bf == 0 =
    // no stamp (a loaded sample, a take made with no clock): plays straight,
    // exactly as before. See tape_lock_test in the hostsim for what this fixes.
    bool     sync;                    // Setup "Clock Lock" (preset "sync", default on)
    float    tape_bf;                 // frames per BEAT of the material (0 = unknown)
    float    tape_g0;                 // clock beat phase (0..4, i.e. within the bar) at tape frame 0
    double   rec_b0;                  // running take: the clock's beat count at punch-in
    bool     rec_b0_ok;               // ...and whether the clock was locked then
    float    rec_target_b;            // running take: beats to reach before it finalizes (0 = none)
    volatile bool play_cue;           // play pressed, waiting for the loop's bar line
    float    cue_prev;                // bar phase last block (the cue fires when it wraps)
    float    speed;                   // play speed this block (1 = straight)
    volatile bool locked_now;         // the loop is being held on the clock this block (header "LOCK")
    float    save_bf, save_g0;        // the stamp of the range a save is writing (sidecar)
    uint32_t ovr_last;                // overdub at speed > 1: the last frame written (gap fill)
    volatile uint32_t rec_clip;       // input samples at full scale while this take was recorded (0 = clean)
    uint8_t  loop_view;               // Setup Loop View: what the strip shows while a LOOP plays: 0 the waveform, 1 the scope (green)
    uint8_t  scope_mode;              // Setup Input Scope: 0 sweep (the level, drawn across), 1 standing (the wave itself)
    bool     scope_out;               // the scope is fed the OUTPUT this block (playing, not recording), else the input
    scope_tap_t scope;                // the input, for the scope the page shows while the tape is empty and stopped
    volatile uint16_t in_pk[2];       // input meter: peak per side since the screen last read it (0..32767)
    // ui hints
    float    disp_bpm;                // effective grid bpm for the header
    bool     disp_clk;                // true = grid comes from the clock
} tape_state_t;

extern tape_state_t tp;
extern fxrack_t     tp_rk;        // pointer-view over tp's effect instances

// CV matrix destination order (tp.mtx rows; labels in tape.c). The FX rows
// modulate the rack's curated per-slot param pair (fxrack_t.cv1/cv2 — what
// A/B mean follows the loaded effect; the row label tracks it) + reverb mix.
enum { TPM_IN = 0, TPM_OUT, TPM_WIN, TPM_LVL, TPM_CUT,
       TPM_FX1A, TPM_FX1B, TPM_FX2A, TPM_FX2B, TPM_RVMX,
       TPM_RES,   // filter resonance
       TPM_SPD,   // tape speed (K5 by default)
       TPM_LEN,   // loop length (K7 by default)
       TPM_PMODE, // play mode: loop / once / reverse loop / reverse once (12-23)
       TPM_N };

// labels are LIVE (the FX rows rename with the slot's effect): tape.c owns the
// array; the menu refreshes it on CV-page entry
extern const char *tape_mtx_labels[TPM_N];
// PLAY MODE as it is right now, the matrix included: bit 0 = once, bit 1 = reverse (0 loop, 1 once, 2 rev loop, 3 rev once)
int tape_pmode_eff(void);
extern const char *const tape_pmode_name[4];
// where the head is ON THE TAPE (in reverse the playhead counts forward and the read is mirrored in the window)
uint32_t tape_head_frame(void);
extern const int8_t tape_mtx_defaults[TPM_N];   // default knob wiring (ABS entries)
void tape_mtx_refresh_labels(void);

static inline float tp_clampf(float x, float lo, float hi){ return x < lo ? lo : x > hi ? hi : x; }
static inline int   tp_clampi(int x, int lo, int hi){ return x < lo ? lo : x > hi ? hi : x; }
static inline int16_t tp_rd(uint32_t i){ return bank_rd(&tp.tape, i); }
static inline void    tp_wr(uint32_t i, int16_t v){ bank_wr(&tp.tape, i, v); }
// per channel (0 = left / mono, 1 = right); TP_NCH is what the edits loop over
static inline bool    tp_st(void){ return tp.stereo && tp.tape_r.nblk > 0; }
#define TP_NCH        (tp_st() ? 2 : 1)
static inline int16_t tp_rdc(int c, uint32_t i){ return bank_rd(c ? &tp.tape_r : &tp.tape, i); }
static inline void    tp_wrc(int c, uint32_t i, int16_t v){ bank_wr(c ? &tp.tape_r : &tp.tape, i, v); }

// FX ROUTE — where the chain sits relative to the RECORD HEAD:
//   PRE   chain colours incoming audio and is PRINTED to tape; playback dry
//         (the original Tape behaviour, and what old presets load as)
//   POST  tape records DRY, chain colours the OUTPUT including playback — audition
//         and change effects over a take without committing them
//   OFF   chain bypassed entirely — dry in, dry out, nothing printed
//
// POST LATCHES: the first punch-in flips the route to PRE and leaves it there,
// so you audition effects over a dry take live and the moment you commit, what
// you were hearing starts being printed. (This began as a separate AUTO mode;
// Arlo 2026-07-25: "maybe there doesn't need to be an auto, that can just be
// the post behavior".) Set it back by hand to audition again.
enum { TPFX_PRE = 0, TPFX_POST, TPFX_OFF, TPFX_N };
static const char *const TPFX_NAMES[TPFX_N] = { "pre", "post", "off" };
// the route resolved for THIS block — the one thing the engine actually asks
static inline bool tp_fx_is_post(void){ return tp.fx_route == TPFX_POST; }

// One mute step per output frame (~2.3 ms time constant, so a fade rather than
// a click). Call EXACTLY once per frame, in the final output loop.
#define TP_MUTE_SLEW 0.01f
static inline float tp_mute_step(void){
    float t = tp.loading ? 0.0f : 1.0f;
    tp.mute_g += (t - tp.mute_g) * TP_MUTE_SLEW;
    return tp.mute_g;
}

// effective (matrix-offset) output level
static inline float tp_lvl_eff(void){ return tp_clampf(tp.level + tp.mx_lvl, 0.0f, 1.2f); }

// effective crop window after the K5 window-move performance offset
void tape_eff_window(uint32_t *in, uint32_t *out);
// grid beat length in frames (clock if locked, else manual bpm)
uint32_t tape_beat_frames(void);
uint32_t tape_grid_frames(void);         // the tape's own beat when it is stamped, else the clock's

// ---- UI-context operations -------------------------------------------------
// All of these MUTATE the buffer and so refuse unless the transport is stopped —
// except tape_save_crop, which only reads (see its note below).
void tape_set_feel(int feel);             // TPL_*: slide / repeat / hop
int  tape_set_len_sel(int sel);           // realloc tape (clears it). 0 ok
int  tape_load(const char *name);         // pool sample -> tape. 0 ok
void tape_clear(void);
void tape_norm(void);                     // normalize crop to -0.5 dBFS
void tape_reverse(void);                  // reverse crop
void tape_fade(void);                     // TP_FADE_MS ramps at crop edges
int  tape_set_stereo(bool on);            // Setup Channels; clears the tape. 0 ok
// CROP: write the audible loop to usr/TAPE/TLP_NNNN.WAV, then load that file
// back as the tape's content. Legal WHILE PLAYING (refuses only while
// recording). Nothing is lost — an unsaved take is persisted whole before the
// buffer is replaced. 0 = the writer started.
int  tape_save_crop(void);
void tape_drop_adopt_kick(void);          // UI task: finish the crop once the writer closes
uint32_t tape_snap(uint32_t frame);       // grid beat (bpm known) else zero-cross
void tape_rebuild_peaks(bool full);       // UI task; incremental while recording
void tape_peaks_refresh(uint32_t a, uint32_t b);   // UI task: redo the columns over frames [a, b) (overdub)
uint32_t tape_view_span(void);            // frames the waveform strip shows
void tape_fit_kick(void);             // UI task: a long fresh take gets a 32-beat window from its best first beat
void tape_autosave_kick(void);            // UI task: spawn the deferred auto-save if requested
void tape_restore_last(void);             // UI task: reload the persisted take (session continuity)
extern char tape_card_last[48];           // card mode: the name of the last take saved, "" before the first
void tape_card_service(void);             // UI task: re-arm the streaming recorder in card mode

void tape_edit_save_tick(void);    // UI task: save an edited take once edits go quiet
void tape_ambient(void);           // machine_ui_t.ambient
bool tape_web_load_service(void);   // UI task: run a queued web 'load to machine' (true = loaded)

#endif
