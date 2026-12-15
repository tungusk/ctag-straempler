// Shared clock-syncable stereo DELAY — see fxdelay.h.
//
// One PSRAM slab holds two float lines (L, R). The kernel is a straight
// feedback delay: read the tap `len` frames back, low-pass it (damping), write
// dry + fb*tap at the head, mix the tap into the output equal-power. Ping-pong
// just swaps which line each feedback tap folds into. Everything is float end to
// end; the machine format (int32<<16) is converted at the block edges only.
//
// cost_us: EMA of process time, us per 64-frame block (1450 us = 100% of the
// audio tick) — same instrumentation contract as reverb, for a live cost meter.

#include "hot_attr.h"
#include <string.h>
#include <math.h>
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "fxdelay.h"
#include "fxchain.h"

static const char *TAG = "FXDELAY";

esp_err_t fxdelay_init(fxdelay_t *d)
{
    // The fxrack frees the slab whenever the delay leaves every slot and calls
    // this again when it comes back — so this must NOT reset what the user or a
    // preset set (code review 2.3). Defaults only on a fresh struct.
    fxdelay_t keep = *d;
    memset(d, 0, sizeof(*d));
    // one slab, two lines back to back (calloc = silence, no click on first read)
    // bufL is what process() gates on, and the audio task may be running it on
    // the other core: fill in cap/bufR/params first and publish bufL LAST
    // (review #12)
    float *slab = heap_caps_calloc((size_t)FXD_MAX_FR * 2, sizeof(float), MALLOC_CAP_SPIRAM);
    if (!slab) {
        ESP_LOGE(TAG, "PSRAM slab alloc failed (%u KB)",
                 (unsigned)((size_t)FXD_MAX_FR * 2 * sizeof(float) / 1024));
        *d = keep;
        d->bufL = d->bufR = NULL; d->cap = 0;
        return ESP_ERR_NO_MEM;
    }
    d->cap  = FXD_MAX_FR;
    d->bufR = slab + d->cap;
    d->w    = 0;
    if (keep.params) {
        d->len = (keep.len >= 1 && keep.len < d->cap) ? keep.len : FXD_RATE * 3 / 8;
        d->fb = keep.fb; d->wet = keep.wet; d->damp = keep.damp;
        d->pingpong = keep.pingpong; d->sync = keep.sync; d->div = keep.div;
    } else {
        d->len  = FXD_RATE * 3 / 8;  // 375 ms default (a musical starting point)
        d->fb   = 0.35f;
        d->wet  = 0.0f;              // silent until a host opens the mix
        d->damp = 0.25f;
        d->sync = keep.sync; d->div = keep.div;   // the host's choice survives (#170)
    }
    d->params = true;
    __sync_synchronize();        // everything above lands before the publish
    d->bufL = slab;
    ESP_LOGI(TAG, "slab %u KB PSRAM",
             (unsigned)((size_t)FXD_MAX_FR * 2 * sizeof(float) / 1024));
    return ESP_OK;
}

void fxdelay_free(fxdelay_t *d)
{
    if (d->bufL) heap_caps_free(d->bufL);
    d->bufL = d->bufR = NULL;
    d->cap = 0;
}

void fxdelay_clear(fxdelay_t *d)
{
    if (d->bufL) memset(d->bufL, 0, (size_t)d->cap * 2 * sizeof(float));
    d->lpL = d->lpR = 0.0f;
}

void fxdelay_set_time_ms(fxdelay_t *d, float ms)
{
    // valid with the slab freed too: capacity is always FXD_MAX_FR once allocated
    int len = (int)(ms * (float)FXD_RATE / 1000.0f + 0.5f);
    if (len < 1) len = 1;
    if (len > FXD_MAX_FR - 1) len = FXD_MAX_FR - 1;
    d->len = len;
}

void fxdelay_set_time_beats(fxdelay_t *d, float beats, float bpm)
{
    if (bpm < 1.0f) bpm = 1.0f;
    fxdelay_set_time_ms(d, beats * 60000.0f / bpm);
}

void fxdelay_set_feedback(fxdelay_t *d, float fb)
{
    if (fb < 0.0f) fb = 0.0f;
    if (fb > 0.95f) fb = 0.95f;      // >0.95 runs away into self-oscillation
    d->fb = fb;
}

void fxdelay_set_mix(fxdelay_t *d, float wet)
{
    if (wet < 0.0f) wet = 0.0f;
    if (wet > 1.0f) wet = 1.0f;
    d->wet = wet;
}

void fxdelay_set_damp(fxdelay_t *d, float d01)
{
    if (d01 < 0.0f) d01 = 0.0f;
    if (d01 > 1.0f) d01 = 1.0f;
    d->damp = d01;
}

void fxdelay_set_pingpong(fxdelay_t *d, bool on) { d->pingpong = on; }

MACHINE_HOT void fxdelay_block_f(fxdelay_t *d, float *buf, int frames)
{
    if (!d->bufL) { d->cost_us = 0; return; }
    int64_t t0 = esp_timer_get_time();

    const int   cap = d->cap;
    const int   len = d->len < 1 ? 1 : (d->len > cap - 1 ? cap - 1 : d->len);
    float fb  = d->fb + d->cv_fb;   if (fb < 0) fb = 0; else if (fb > 0.95f) fb = 0.95f;
    float w01 = d->wet + d->cv_wet; if (w01 < 0) w01 = 0; else if (w01 > 1) w01 = 1;
    const bool  pp  = d->pingpong;
    // equal-power wet/dry (matches reverb's crossfade feel)
    const float wetg = sinf(w01 * 1.5707963f);
    const float dryg = cosf(w01 * 1.5707963f);
    // damping one-pole coefficient: 1 = pass-through (bright), small = dark
    const float dc = 1.0f - 0.85f * d->damp;
    float lpL = d->lpL, lpR = d->lpR;
    int w = d->w;

    for (int f = 0; f < frames; f++) {
        int r = w - len; if (r < 0) r += cap;
        float dl = buf[f * 2];
        float dr = buf[f * 2 + 1];
        float tl = d->bufL[r], tr = d->bufR[r];        // wet taps (pre-damp)
        // darken the signal that recirculates
        lpL += dc * (tl - lpL);
        lpR += dc * (tr - lpR);
        if (pp) {
            d->bufL[w] = dl + fb * lpR;
            d->bufR[w] = dr + fb * lpL;
        } else {
            d->bufL[w] = dl + fb * lpL;
            d->bufR[w] = dr + fb * lpR;
        }
        buf[f * 2]     = dl * dryg + tl * wetg;   // no clamp (chain soft-limits)
        buf[f * 2 + 1] = dr * dryg + tr * wetg;
        if (++w >= cap) w = 0;
    }

    d->w = w;
    // NaN guard: a runaway feedback path must never latch permanent silence/noise
    if (!(fabsf(lpL) < 1e9f) || !(fabsf(lpR) < 1e9f)) { lpL = lpR = 0.0f; fxdelay_clear(d); }
    d->lpL = lpL; d->lpR = lpR;

    int us = (int)(esp_timer_get_time() - t0);
    d->cost_us += (us - d->cost_us) >> 3;              // EMA, ~8-block settle
}

// int32<<16 wrapper (single-FX callers, e.g. Drums): unpack -> worker -> clamp.
void fxdelay_block_i32(fxdelay_t *d, int32_t *out, int frames)
{
    float buf[FX_SCRATCH_N];
    if (frames * 2 > FX_SCRATCH_N) frames = FX_SCRATCH_N / 2;
    fx_unpack_i32(out, buf, frames * 2);
    fxdelay_block_f(d, buf, frames);
    for (int i = 0; i < frames * 2; i++) {
        int32_t s = (int32_t)buf[i];
        if (s > 32767) s = 32767; else if (s < -32768) s = -32768;
        out[i] = s << 16;
    }
}
