#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "cvmtx.h"
#include "svf.h"
#include "reverb.h"
#include "fxdelay.h"

// FOUR-TRACK (2026-12-27): four mono tracks on the card, each its own WAV, played together with level and pan;
// one records at a time (the line input, or the other tracks mixed = a bounce) while the rest play. A loop
// over a stretch of bars for overdubbing. In spirit a cassette four-track, with the card as the tape.
//
//   play:    one reader task streams all four files into four PSRAM rings in PLAYBACK ORDER, so a loop's wrap
//            is already in the ring and the voice never seeks. Where a playback count n sits in the file is a
//            MAP (n0, f0, loop a..b); a loop change is a new map from a count just ahead of the playhead, and
//            the frames already read stay good up to the first place the old and new maps part.
//   record:  the audio task writes samples into a ring with MARKERS (count, file frame) at every start and
//            jump; the same reader task writes them into the track's file IN PLACE, before it reads, so a
//            loop's next pass plays what the last one recorded. Line input is written FT_LAT frames earlier
//            than the playhead: that is where the player heard what they played to.
#define FT_RATE     44100
#define FT_TRACKS   4
#define FT_RING     32768                 // frames per play ring (0.74 s)
#define FT_LEAD     22050                 // the reader keeps this far ahead of the playhead
#define FT_CHUNK    2048                  // frames per card burst
#define FT_RECRING  131072                // record ring (3 s)
#define FT_HIST     2048
#define FT_LAT      600                   // output + input delay in output frames (13.6 ms), NOT YET MEASURED on the unit
#define FT_LEAD2    30000                 // ...and this far at double speed
#define FT_GUARD    8192                  // a loop change takes hold this far ahead of the playhead (186 ms)
#define FT_NMARK    32
#define FT_HDR      512                   // our own files: the audio starts on a card sector, so whole-sector reads and writes go straight through

enum { FT_SRC_L = 0, FT_SRC_R, FT_SRC_LR, FT_SRC_TRACKS, FT_SRC_ST, FT_SRC_N };   // ST: left onto the odd track of the selected pair, right onto the even
enum { FTM_LEVEL = 0, FTM_PAN, FTM_SEND, FTM_TONE, FTM_N };       // the selected track's strip: K5..K8
#define FT_PKSH     11                    // one peak per 2048 frames (46 ms)
#define FT_PKN      16384                 // 12.7 minutes of peaks a track
#define FT_FADE     128                   // punch in / out crossfade, frames (3 ms)
#define FT_NECHO    6

typedef struct { uint32_t n0, f0; bool loop; uint32_t a, b; } ft_map_t;
static inline uint32_t ft_map(const ft_map_t *m, uint32_t n)
{
    uint32_t f = m->f0 + (n - m->n0);
    if (m->loop && m->b > m->a && f >= m->b) f = m->a + (f - m->a) % (m->b - m->a);
    return f;
}

typedef struct {
    volatile uint32_t len;                // frames in the file
    volatile uint8_t  level;              // 0..255 (200 = unity)
    volatile uint8_t  pan;                // 0 left .. 128 centre .. 255 right
    volatile bool     mute;
    volatile uint8_t  send;               // 0..255 to the echo / reverb bus
    volatile uint8_t  tone;               // 128 = flat; below: low-pass closes, above: high-pass opens
    svf_t             flt;
    uint8_t          *pk;                 // PSRAM: peaks, FT_PKN (0 = silent or not read yet)
    volatile uint32_t scan;               // the reader has peaks up to this frame
    volatile bool     open;               // the file exists and is open
    volatile bool     bad;                // a file is there but is not mono 16-bit 44.1 kHz WAV: left alone, the track stays shut
} ft_track_t;

typedef struct {
    int16_t *ring[FT_TRACKS];             // PSRAM
    int16_t *undo1, *undo2;               // PSRAM: what each recorded frame replaced (NULL: no undo)
    volatile bool undo_ok, undo_req;      // the last take can be taken back; take it back
    int16_t *recring, *recring2;          // PSRAM (the second one is the even track of a stereo take)
    ft_track_t tr[FT_TRACKS];

    // transport (audio task)
    volatile bool playing, loading;       // loading: the reader is refilling after a seek; the voice waits
    volatile bool arm_play;               // Sync: start asked for, waits for the beat
    volatile uint32_t pn;                 // playback count (tape frames)
    volatile uint32_t frac;               // ...and the fraction of a frame past it, Q16 (the tape speed is not always 1)
    volatile int8_t   pitch;              // fine speed, -12..+12 %: a Portastudio's pitch knob
    volatile uint8_t  speed;              // 0 half, 1 normal, 2 double: plays AND records at that speed, as a tape does
    volatile uint32_t pos;                // file frame under the playhead
    volatile uint32_t wfill;              // playback-order frames the reader has delivered
    ft_map_t cur, pend;                   // the map in force, and the one that takes over at pend.n0
    volatile bool pend_valid;
    uint32_t play_pn0;                    // pn when play last started (the latency history is good from here)

    // requests to the reader
    volatile bool seek_req; volatile uint32_t seek_to;
    volatile bool loop_req; volatile bool rq_loop; volatile uint32_t rq_a, rq_b;
    volatile bool song_req;               // open ft.song's files
    volatile bool clear_req; volatile int clear_trk;
    volatile bool prep_req;               // make the selected track's file reach the playhead (zeros), then record

    // loop (as last asked for)
    volatile bool loop_on; volatile uint32_t loop_a, loop_b;

    // record
    volatile bool rec_on, rec_wait;       // rec_wait: asked for, the file is being made ready or the beat awaited (amber)
    volatile bool rec_out, rec_out_arm;   // rec_out: fading out of the take; _arm: waits for the beat first
    float rg;                             // record gain: 0..1 over FT_FADE frames at a punch
    volatile int  rec_trk;
    volatile uint8_t rec_src;             // the source of the take asked for or running (latched at the press: Setup may move ft.src meanwhile)
    volatile bool rec_pair;               // this take is stereo: rec_trk and rec_trk + 1
    volatile uint32_t rn, rd_rn;          // record ring: written by the audio task / drained by the reader
    struct { uint32_t rn, f; } mark[FT_NMARK];
    volatile uint32_t mark_w, mark_r;
    uint32_t rec_expect, rec_pn0;
    volatile bool rec_fin;                // a take ended: the reader patches the header once it has drained
    volatile uint32_t rec_drop;           // frames lost to a full record ring
    struct ft_hist { uint32_t pos; int16_t old, old2; } *hist;      // FT_HIST of them, PSRAM (as statics these 16 KB of internal RAM were missing under every other machine: Slicer no longer started)

    // settings
    volatile int  song;                   // 1..99
    volatile int  sel;                    // selected track
    volatile uint8_t src, mix;            // record source; mix: 0 = replace, 1 = add to what is there
    volatile uint8_t bars;                // loop length in bars
    volatile uint16_t la_bar;             // the bar the loop starts on (0 = the first)
    volatile bool focus_loop;             // the encoder is on LOOP: K6 moves the loop, K7 sets its length
    volatile uint8_t echo, echo_fb, echo_lv, rv_mode, rv_lv;   // the send bus: echo time (0 = off), feedback %, levels %, reverb mode
    reverb_t rv; fxdelay_t dly; bool rv_ok, dly_ok;
    volatile bool sync, monitor;
    volatile bool tr2_hold;               // TR2 Mode hold: records while the gate is high (a sequencer's gate punches in and out)
    volatile uint8_t click;               // the metronome: 0 off, 1 while recording, 2 whenever the tape rolls
    volatile bool autoloop;               // the first take of an empty song, punched out, becomes the loop (a looper's way in)
    bool take_first;                      // this take began at the song's start with nothing else on the tape
    volatile bool countin;                // a record from a stop counts one bar in first
    volatile int32_t count;               // frames of count-in left (0 = none running)
    volatile uint8_t mixdown;             // 0 idle, 1 asked for, 2 winding back, 3 running (the core records the output to a REC take)
    volatile uint16_t bpm10;              // the song's tempo x10 when no clock gives one
    cvmtx_t mtx;

    // commands from the UI (the audio task consumes)
    volatile uint8_t cmd_play, cmd_rec, cmd_home, cmd_loop, cmd_seek;
    volatile uint32_t seek_want;          // cmd_seek: wind to this frame

    volatile int16_t vu[FT_TRACKS], vu_in;   // block peaks (the page lets them fall)
    volatile uint32_t dbg_starve;
    volatile uint32_t io_err;             // card errors seen by the reader
    volatile uint32_t song_gen;           // bumped when the files change (the page repaints)
    volatile float bar_frames;            // frames per bar in force (for the screen)
    volatile bool locked;
} ft_state_t;

extern ft_state_t ft;
extern const char *const fourtrack_mtx_labels[FTM_N];
uint32_t fourtrack_song_len(void);
extern const char *const fourtrack_echo_names[FT_NECHO];
void fourtrack_set_reverb(int mode, int level);
static inline bool ft_is_rec(int k) { return ft.rec_on && (k == ft.rec_trk || (ft.rec_pair && k == ft.rec_trk + 1)); }
static inline bool ft_is_wait(int k) { return ft.rec_wait && (ft.rec_src == FT_SRC_ST ? (k >> 1) == ((ft.sel & 3) >> 1) : k == (ft.sel & 3)); }
