#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "clock.h"
#include "svf.h"
#include "cvmtx.h"

// CV matrix destinations (2026-09-12). Like Deck, Tracker was written for the
// first prototype's two working knobs and multiplexed FOUR jobs onto them via
// trk.loop_engage: looping CV6/CV7 were the loop position and length ladder,
// released they were the DJ filter and its resonance. Demultiplexed now, one
// job per knob. The filter's takeover is CATCH (was TRK_PASSTOL) — it must not
// jump, which is the whole reason the widget grew a second takeover style.
enum { TRKM_LPOS = 0, TRKM_FILT, TRKM_LLEN, TRKM_RESO, TRKM_SPEED, TRKM_CHAN, TRKM_N };   // (new ones at the END: saved maps are by index)
extern const char *const trk_mtx_labels[TRKM_N];

// Tracker — a multi-format module player (MOD/XM/IT/S3M/669/… via libxmp).
// Architecture mirrors the deck: an unpinned RENDER task owns the libxmp
// context end-to-end (create/load/render/free) and fills a PSRAM ring;
// process() only consumes the ring, reads gates, and runs the CV clock
// detector. No libxmp or SD call ever happens in the audio task.

#define TRK_RATE         44100
#define TRK_RING_FRAMES  (TRK_RATE * 2)       // 2 s stereo int16 ring (~352 KB PSRAM)
#define TRK_LOW_WATER    (TRK_RATE / 4)       // unmute once ~0.25 s is buffered
#define TRK_CHUNK        1024                 // frames per xmp_play_buffer call
#define TRK_MAX_FILE     (2 * 1024 * 1024)    // reject modules bigger than this
// modules live in their own folder (usr/TRACKER, formerly usr/MODS — an
// existing MODS dir is migrated at boot, see fileio.c) so they don't mingle
// with the RAW sample library. TRK_DIR_VFS is for opendir/fopen; TRK_DIR_FAT
// is the bare FatFS path for f_open/f_mkdir (no /sdcard prefix — see CLAUDE.md).
#define TRK_DIR_VFS      "/sdcard/usr/TRACKER"
#define TRK_DIR_FAT      "/usr/TRACKER"
#define TRK_NAME_LEN     40                   // filename INCL. extension — not a pool
                                              // id, so not SAMPLE_ID_LEN: 32 of name
                                              // plus room for ".XM"/".MOD" and the NUL
#define TRK_TITLE_LEN    40
#define TRK_MAX_NAMES    48                   // captured sample/instrument names
#define TRK_NM_LEN       24                   // per name (libxmp gives up to 31)
#define TRK_MAX_ORDERS   256                  // order-list map for cross-pattern loop
#define TRK_VIS_BYTES     (192 * 1024)         // the screen's cell table (PSRAM), two bytes a cell
#define TRK_VIS_CH       32                   // channels the screen shows at most
#define TRK_HIST         64

enum { TRK_EMPTY = 0, TRK_LOADING, TRK_READY, TRK_FAIL };

typedef struct {
    // streaming ring (render task writes, process reads)
    int16_t *ring;                 // PSRAM, TRK_RING_FRAMES * 2
    volatile uint32_t wpos;        // render write head (frames, absolute)
    volatile uint32_t rpos;        // play cursor (frames, absolute)
    volatile bool playing;
    volatile bool loading;         // render (re)filling after load/seek — process mutes

    // request protocol: UI/audio ONLY set these flags; the render task is the
    // sole caller of libxmp and the sole writer of wpos/rpos (mirrors the
    // deck's hard-won seek protocol — concurrent context access = crash).
    volatile bool load_req;
    char pending[TRK_NAME_LEN];    // filename (incl. ext) to load
    volatile bool seek_req;
    volatile int  seek_pos;        // target pattern-order position
    volatile bool restart_req;
    volatile int  nudge_req;       // STEP-NUDGE (sync mode): pending encoder
                                   // detents; render applies whole-pulse row
                                   // jumps on a row boundary. UI adds, render
                                   // consumes; cleared on load/restart/scrub/
                                   // sync-drop so stale detents never fire.

    // published module snapshot (render task writes after each render)
    volatile int  state;           // TRK_*
    char  title[TRK_TITLE_LEN];    // internal module title (fallback: filename)
    char  fmt[20];                 // e.g. "Protracker", "Fast Tracker II"
    char  fail_why[40];
    // sample/instrument names — composers often hide the song's message/credits
    // here. Captured once at load; read by the UI (scrolled on knob7/CV7).
    char  names[TRK_MAX_NAMES][TRK_NM_LEN];
    int   n_names;
    volatile int  channels;
    volatile int  cur_pos, cur_pat, cur_row, num_pat;
    volatile int  time_ms, total_ms;
    volatile int  mod_bpm;         // module nominal BPM (captured at tf=1.0)
    volatile int  cur_bpm;         // current effective BPM (frame_info)

    // settings (persisted)
    char  file[TRK_NAME_LEN];
    volatile bool loop;
    volatile bool sync;            // follow the external CV clock
    volatile bool amiga;           // Amiga (nearest+wide) vs Clean (spline+narrow)
    volatile bool show_text;       // Live page shows the sample-name message panel
    // clock source + pulses-per-beat: the CORE clock's (clock_core(), clock.h)
    volatile bool sound_dirty;     // menu flipped amiga → render re-applies

    // --- sequence loop ("loop mode": a live step-region loop, PO/KO-II style) ---
    // process() sets loop_len/loop_pos_cv from CV7/CV6 and raises loop_toggle_req
    // on a TR2 edge; the render task owns loop_engage + the transition (snapshot
    // on engage, xmp_seek_time to the phantom position on release).
    volatile bool loop_engage;     // loop mode active
    volatile bool loop_toggle_req; // TR2 edge → render flips loop_engage
    volatile bool loop_freeze;     // release: freeze (resume at loop) vs keep-running (setting)
    volatile int  loop_len;        // window length in steps/rows (CV7 selector)
    // RETRIG — the sub-step rungs of the CV7 ladder (Arlo: "is it possible to go
    // sub 1 step on the looper and make it into a retrig under there? ... kind of
    // like the old old sampler used to"). Below one step the SCORE has no finer
    // address (libxmp seeks to a row at best), so the retrig happens in the AUDIO
    // domain instead: the play cursor stops advancing and wraps a short window of
    // the rendered ring. Freezing the cursor also stalls the renderer, so libxmp's
    // clock stops with it — the window cannot be overwritten and the song cannot
    // drift underneath the stutter.
    volatile int  retrig_div;      // 0 = off, else 2/4/8/16 = 1/2, 1/4, 1/8, 1/16 step
    volatile uint32_t retrig_len;  // the live window, in frames (UI)
    volatile uint32_t loop_wrap_w; // wpos at the last loop wrap = the frame where
                                   // the window's FIRST ROW begins in the ring.
                                   // The retrig anchors on this, so it stutters the
                                   // head of the row CV6 selected — not whatever
                                   // audio happened to be under the cursor.
    volatile int  loop_pos_cv;     // CV6 raw 0..4095 → position block across the song
    volatile int  loop_start_ord;  // render-published window origin (UI): order...
    volatile int  loop_start_row;  //  ...and row within it
    volatile int  loop_a_pm;       // loop window start as per-mille of the song (bar)
    volatile int  loop_b_pm;       // loop window end as per-mille of the song (bar)
    // order-list map (built at load) so the loop window can span patterns
    uint16_t order_rows[TRK_MAX_ORDERS];   // rows per order position
    uint32_t order_step0[TRK_MAX_ORDERS];  // cumulative absolute step at each order
    int      n_orders;
    uint32_t total_steps;          // sum of all order rows = song length in steps

    // CV clock (process fills, render reads for sync) — the shared
    // conditioned front-end (clock.h): floor-tracked Schmitt + ppb-scaled
    // gates replace the private near-copy of the deck pattern
    float tf_cur;                  // current tempo factor (render-owned)
    int   ph_row, ph_frame, ph_speed;  // last rendered row/tick position
                                       // (render-owned; feeds the sync phase pull)

    // DJ FILTER on CV6/CV7 (Arlo: "what do the knobs even do not in loop mode?
    // scroll the text, come on. maybe we can put the dj filter there too"). The
    // house sweep: centre = bypass, left = LP closing down, right = HP opening up,
    // CV7 = resonance. While a loop is engaged the knobs belong to the LOOP
    // (window + length); on release the filter comes back by PASS-THROUGH pickup —
    // inert until the knob crosses back through the value the engine is using — so
    // leaving a loop can never slam the filter open or shut.
    cvmtx_t  mtx;                  // assignable CV matrix (destinations above)
    volatile int  filt_cv;         // DJ filter position, 2048 +/- 150 = bypass
    volatile int  flt_res_cv;
    volatile int  flt_mode;        // 0 off, 1 LP, 2 HP (UI)
    float flt_f, flt_q;
    svf_t flt_l, flt_r;

    // --- THE SCREEN'S VIEW OF THE SCORE (12-21: song map, block scroll, channel meters) ---
    // order_pat: the pattern each order plays. vis: two bytes a cell, built at load, PSRAM, allocated once at
    // start: [0] the note (0 = nothing, 1..120 = libxmp's note number, 255 = a key-off or cut), [1] where a note
    // starts (volume quarter << 6) | (instrument % 63 + 1), else 0. vis_off[pat] is that pattern's first byte
    // (0xFFFFFFFF = did not fit), rows x vis_ch cells each.
    // ALL OF IT LIVES IN PSRAM, one block carved up at start (any pointer may be NULL: no table, plain screen).
    // As plain members these 2.3 KB of internal RAM were enough that the render task's stack no longer fit on
    // the unit ("no RAM for render", 12-21).
    uint8_t  *order_pat;           // [TRK_MAX_ORDERS]
    uint8_t  *vis;                 // [TRK_VIS_BYTES]
    uint32_t *vis_off;             // [256]
    uint16_t *vis_rows;            // [256]
    volatile int vis_ch;           // channels in the table (0 = no table)
    // WHAT IS SOUNDING: the renderer runs up to half a second ahead of the cursor, so cur_pos / cur_row are
    // the future. It logs each new row with the ring frame it starts at; the screen takes the newest one the
    // cursor has passed (trk_vis_now).
    struct trk_hist { uint32_t w; uint16_t pos, row; } *hist;    // [TRK_HIST]
    volatile uint32_t hist_n;      // entries logged so far (index = n % TRK_HIST)
    // SPEED on K5 (Arlo 12-21: "we need a 4th knob function for tracker too"; K5 = how it plays, as on Tape and
    // the Deck). Following a locked clock it snaps: half / straight / double. Free, it is continuous, 0.5 .. 2
    // with a flat spot at noon. The knob CATCHES (starts at noon whatever the knob says). Not saved.
    volatile int   speed_cv;       // 0..4095, 2048 = straight
    volatile float speed_mult;     // what the renderer plays at, x the module's (or the clock's) tempo
    volatile uint8_t tr_held;      // bit 0 / 1: TR1 / TR2 held long enough that letting go is the long action

    // PLAY OVER (Arlo 12-21: "an additional sampler track that can play a track's sample by cv, tr1"; "tr1 to
    // become the trigger, possibly k5 would be the channel select"; "it should also effectively mute the selected
    // channel when being played over"; the mute follows the GATE). K5 picks a channel (fully left = off). While
    // one is picked TR1 is the trigger: it plays the sample that channel last played, at the note it last played
    // plus CV1 (1 V/oct above the jack's idle), in a voice of the audio task's own, so there is no delay. The
    // renderer mutes that channel in the song for as long as the voice sounds, and runs only ~70 ms ahead of the
    // cursor while a channel is picked so the mute lands near the press. Play / stop moves to the encoder press.
    // The renderer publishes what the channel holds in ov_slot[ov_cur] (written in the OTHER slot, then flipped).
    volatile int  ov_chan;         // -1 = off (audio task writes)
    volatile bool ov_sound;        // the voice is sounding (audio task writes; the renderer mutes on it)
    volatile bool ov_ok;           // ov_slot[ov_cur] is playable (renderer writes; false = the voice must stop)
    volatile int  ov_cur;
    struct trk_ovs { const uint8_t *d; int len, lps, lpe; bool b16, loop; float step0, vol; uint8_t key, smp; } ov_slot[2];
                                   // (key: the note step0 plays, libxmp's key number; smp: the sample's number, from 1)

    // RECORDING INTO A MOD (plans/tracker-recording-20261225.md; Arlo 12-25: "lets try to build this thing").
    // Play over with the notes kept. Only a 4-channel MOD can be edited: its FILE IMAGE stays in PSRAM, a note
    // is four bytes patched in that image plus the same cell in libxmp's copy, and Save writes the image out,
    // so everything that was not touched goes back to the card bit for bit. TR2 (while a channel is picked):
    // a tap punches in / out, a hold rubs the channel out as the playhead passes. The first pass of a take
    // replaces what the channel held, later passes add. Notes snap to the row. The AUDIO task owns rec and
    // rec_erase and queues the notes; the RENDER task is the only one that edits (it owns libxmp).
    volatile bool rec_ok;          // the loaded module can be edited
    volatile bool rec;             // punched in
    volatile bool rec_erase;       // TR2 held: rubbing out
    volatile bool rec_pass1;       // the first pass of this take: replacing (renderer)
    volatile bool rec_dirty;       // edits that are not on the card yet
    volatile bool rec_undo;        // there is a step to take back (or to bring forward again)
    volatile bool rec_own;         // the loaded file is one the recorder made: Save writes it. Else Save makes a new file
    volatile uint8_t rec_req;      // UI -> renderer, TRK_RQ_*
    volatile uint8_t rec_smp;      // the sample to play and record: 0 = the channel's own (and its note), 1..31 = that one, 0 V = C-1
    volatile uint8_t rec_ov_smp;   // the sample the voice holds now (from 1; 0 = none)
    volatile uint32_t rec_smp_mask;// samples that hold sound (bit n = sample n + 1)
    char rec_msg[16];              // the last thing the recorder said (the screen shows it for a moment)
    volatile uint32_t rec_msg_n;   // ...counted up each time
    struct trk_rq { uint32_t r; uint8_t key, smp, kind; } rec_q[16];      // notes played (kind 0) and let go (1), by cursor frame
    volatile uint32_t rec_qw, rec_qr;

    float out_gain;                // declick ramp (0..1)
    volatile uint32_t dbg_stk, dbg_lw;  // render task: stack granted, least stack ever left free (bytes)
    volatile uint32_t dbg_starve;  // blocks muted mid-play: render fell behind
} trk_state_t;

extern trk_state_t trk;
// RAW ppb feeds the detector's sanity gates; EFFECTIVE (x the octave fold)
// feeds tempo math — mixing them makes the fold move the gates and the lock
// never settles (bench-caught on the deck).
#define TRK_PPB_RAW() (clock_core_ppb())
#define TRK_PPB_EFF() (clockin_ppb_eff(clock_core()))

// render-task-only libxmp entry (implemented in tracker.c, called by menu)
int  tracker_list_modules(char (**out)[TRK_NAME_LEN]);   // browser list
void tracker_request_load(const char *name);
void tracker_toggle_play(void);
bool trk_vis_now(int *order, int *row);       // the row that is SOUNDING (false: nothing logged yet)
enum { TRK_RQ_NONE = 0, TRK_RQ_UNDO, TRK_RQ_CLEAR, TRK_RQ_NEW, TRK_RQ_ADDPAT, TRK_RQ_DUPPAT };
void tracker_rec_request(int rq);             // UI task: ask the renderer for one of the above
bool tracker_rec_save(void);                  // UI task: write the image to the card (a new file the first time)
