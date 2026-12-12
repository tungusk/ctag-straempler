// groove_loop.c — A SAMPLED BEAT IN PLACE OF THE DRUMS (Arlo 12-11: "could we drop
// in a loop player in place of the drums, per pattern?"). Up to four loops from
// the card sit in PSRAM as mono 16-bit; a pattern says whether its drums are the
// kit or one of them (gv.dsrc, stored in the pattern slot).
//
// The loop is SLICED to the sequencer, not stretched: it is taken to be 1, 2, 4
// or 8 bars long (whichever makes its tempo 88..176 BPM), cut into 16ths, and
// each sequencer step starts its slice at the loop's own pitch. So it follows
// the clock, the swing and the arranger's cuts at any tempo. At the loop's own
// tempo each slice runs into the next unbroken; faster, slices are cut short
// (a 1.5 ms crossfade); slower, a slice fills the wait by playing back out of
// its own tail as it dies away (12-11: a plain gap sounded choppy).
//
// TAPE play (gv.loop_tape, 12-11 later): the slices are read at clock tempo /
// loop tempo, as a tape would be, so each one lasts exactly its step: nothing is
// cut short and nothing has to be filled, and the pitch moves with the tempo.
// The slicing stays (it is what keeps the swing and the arranger's cuts).
// Reading costs ~10 us a block. Original code.
#include <string.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "sampfile.h"
#include "sd_lock.h"
#include "sample_ram.h"
#include "groove_priv.h"

#define GL_MAX_FRAMES (44100 * 9)    // 9 s: eight bars down to 107 BPM, four down to 54. 794 KB.
#define GL_XF 64                     // crossfade, frames

typedef struct { int16_t *buf; volatile uint32_t frames; uint8_t bars; float gain, bpm; char name[SAMPLE_ID_LEN]; } gl_loop_t;
typedef struct { const int16_t *buf; uint32_t pos, end, lo, hi, frac, inc; int8_t dir; float g, dg, lvl; } gl_head_t;   // frac, inc: 16.16 of a frame; hi = where the slice ends (0 = already past it)
static gl_loop_t s_loop[GV_LOOPS];
static gl_head_t s_head[2];
static int s_cur;                    // which head is the new one
static float s_rate = 1.0f;          // tape play: the reading speed, eased from step to step

const char *gv_loop_name(int i) { return (i >= 0 && i < GV_LOOPS && s_loop[i].frames) ? s_loop[i].name : ""; }
bool gv_loop_ok(int i) { return i >= 0 && i < GV_LOOPS && s_loop[i].frames > 0; }
int gv_loop_bars(int i) { return gv_loop_ok(i) ? s_loop[i].bars : 0; }
int gv_loop_bpm(int i) { return gv_loop_ok(i) ? (int)(s_loop[i].bpm + 0.5f) : 0; }

void gv_loop_unload(int i)
{
    if (i < 0 || i >= GV_LOOPS) return;
    int16_t *old = s_loop[i].buf;
    s_loop[i].frames = 0;                        // the audio task stops starting slices from it...
    s_loop[i].name[0] = 0;
    if (old) {
        vTaskDelay(pdMS_TO_TICKS(60));           // ...and the ones playing run out or are faded (gv_loop_render) before the memory goes
        s_loop[i].buf = NULL;
        heap_caps_free(old);
    }
}

// UI task. 0 = loaded; < 0 = why not (the slot is left empty)
int gv_loop_load(int i, const char *id)
{
    if (i < 0 || i >= GV_LOOPS) return -1;
    gv_loop_unload(i);
    if (!id || !id[0]) return 0;
    char path[300];
    if (sample_resolve(id, path, sizeof(path)) != 0) return -2;
    sampfile_t sf;
    sd_lock_take();
    FILE *f = fopen(path, "rb");
    bool ok = f && sampfile_probe(f, &sf) == 0;
    sd_lock_give();
    if (!ok) { if (f) { sd_lock_take(); fclose(f); sd_lock_give(); } return -3; }
    uint32_t n = sf.frames > GL_MAX_FRAMES ? GL_MAX_FRAMES : sf.frames;
    enum { STG = 1024 };
    int16_t *buf = n >= 4410 ? heap_caps_malloc(sizeof(int16_t) * n, MALLOC_CAP_SPIRAM) : NULL;
    int16_t *stage = buf ? heap_caps_malloc(sizeof(int16_t) * 2 * STG, MALLOC_CAP_DMA)      /* SD reads cannot land in PSRAM */ : NULL;
    uint32_t got_all = 0;
    while (stage && got_all < n) {
        const uint32_t want = n - got_all < STG ? n - got_all : STG;
        sd_lock_take();
        const size_t got = sampfile_read(f, &sf, stage, want);
        sd_lock_give();
        if (!got) break;
        for (size_t k = 0; k < got; k++) buf[got_all + k] = (int16_t)(((int)stage[2 * k] + (int)stage[2 * k + 1]) / 2);
        got_all += (uint32_t)got;
        vTaskDelay(1);                           // let the audio task have the card and the CPU between chunks
    }
    sd_lock_take(); fclose(f); sd_lock_give();
    if (stage) heap_caps_free(stage);
    if (!buf || got_all < 4410) { if (buf) heap_caps_free(buf); return -4; }
    // how many bars: the count that puts its tempo in 88..176 BPM
    const float secs = (float)got_all / 44100.0f;
    int bars = 1;
    for (int b = 1; b <= 8; b *= 2) { const float bpm = (float)b * 240.0f / secs; if (bpm >= 88.0f && bpm < 176.0f) bars = b; }
    int pk = 1;                                  // every loop plays at the same peak, whatever it was recorded at
    for (uint32_t k = 0; k < got_all; k++) { const int a = buf[k] < 0 ? -buf[k] : buf[k]; if (a > pk) pk = a; }
    s_loop[i].gain = 0.9f / (float)pk;
    s_loop[i].buf = buf; s_loop[i].bars = (uint8_t)bars; s_loop[i].bpm = (float)bars * 240.0f / secs;
    strlcpy(s_loop[i].name, id, sizeof(s_loop[i].name));
    s_loop[i].frames = got_all;                  // last: now the audio task may use it
    return 0;
}

// audio task: the sequencer has reached `step` (0..15) of bar `bar`; start that slice.
// bpm = the clock's tempo for tape play; 0 = read at the loop's own speed
void gv_loop_step(int i, uint32_t bar, int step, float bpm)
{
    if (!gv_loop_ok(i) || step < 0) return;
    const gl_loop_t *L = &s_loop[i];
    const uint32_t frames = L->frames, slices = 16u * L->bars;
    const uint32_t k = (bar % L->bars) * 16u + (uint32_t)step;
    const uint32_t start = (uint32_t)(((uint64_t)k * frames) / slices), sl = frames / slices;
    gl_head_t *old = &s_head[s_cur];
    if (old->g > 0.0f || old->hi) { old->dg = -1.0f / GL_XF; old->hi = 0; }               // the last slice bows out
    float want = (bpm > 20.0f && L->bpm > 20.0f) ? bpm / L->bpm : 1.0f;
    if (want < 0.5f) want = 0.5f; else if (want > 2.0f) want = 2.0f;                      // past an octave either way it is the slicing again
    if (bpm <= 0.0f || s_rate == 1.0f) s_rate = want;                                    // from plain play: at once
    else s_rate += 0.25f * (want - s_rate);                                               // a jittery clock must not wobble the pitch
    s_cur ^= 1;
    gl_head_t *h = &s_head[s_cur];
    h->buf = L->buf; h->pos = start; h->lo = start; h->hi = start + sl; h->end = frames; h->dir = 1;
    h->frac = 0; h->inc = (uint32_t)(s_rate * 65536.0f + 0.5f);
    h->g = 0.0f; h->dg = 1.0f / GL_XF; h->lvl = L->gain;
}

// audio task: fade whatever is playing (a cut, a pattern that is not a loop, a stop)
void gv_loop_cut(void)
{
    for (int k = 0; k < 2; k++) if (s_head[k].g > 0.0f) { s_head[k].dg = -1.0f / GL_XF; s_head[k].hi = 0; }
}

// adds the loop to out (mono, +-1); false = nothing sounding
bool gv_loop_render(float *out, int n)
{
    bool any = false;
    for (int k = 0; k < 2; k++) {
        gl_head_t *h = &s_head[k];
        if (!h->buf || (h->g <= 0.0f && h->dg <= 0.0f)) continue;
        // its loop was unloaded under it: stop at once (the buffer is still there for 60 ms)
        bool live = false;
        for (int q = 0; q < GV_LOOPS; q++) if (s_loop[q].frames && s_loop[q].buf == h->buf) live = true;
        if (!live) { h->g = 0.0f; h->dg = 0.0f; h->buf = NULL; continue; }
        any = true;
        float g = h->g, dg = h->dg;
        uint32_t pos = h->pos, frac = h->frac;
        const uint32_t inc = h->inc, end = h->end;
        const int16_t *const buf = h->buf;
        const float lvl = h->lvl;
        for (int i = 0; i < n; i++) {
            if (pos >= end) { g = 0.0f; dg = 0.0f; break; }
            g += dg;
            if (g >= 1.0f) { g = 1.0f; dg = 0.0f; }
            else if (g <= 0.0f) { g = 0.0f; dg = 0.0f; break; }
            const float a = (float)buf[pos], b = (float)buf[pos + 1 < end ? pos + 1 : pos];
            out[i] += (a + (b - a) * (float)frac * (1.0f / 65536.0f)) * lvl * g;
            if (h->dir > 0) {
                frac += inc; pos += frac >> 16; frac &= 0xffffu;
                // the slice is over and no step has come (the clock is slower than the loop,
                // or this is a swung step): it plays back out of its own tail, dying away, so
                // the gap is a decay and not a hole, and the next slice's hit is not heard early
                if (h->hi && pos >= h->hi) { h->hi = 0; h->dir = -1; pos = pos ? pos - 1 : 0; frac = 0; if (dg >= 0.0f) dg = -1.0f / 3500.0f; }
            } else {
                frac += inc; const uint32_t d = frac >> 16; frac &= 0xffffu;
                if (pos >= h->lo + d && pos >= d) pos -= d; else { g = 0.0f; dg = 0.0f; break; }
            }
        }
        h->g = g; h->dg = dg; h->pos = pos; h->frac = frac;
    }
    return any;
}
