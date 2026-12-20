// M4 granular engine — grain-cloud playback of a mono PSRAM sample.
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "cJSON.h"
#include "sample_ram.h"
#include "clock.h"
#include "machine.h"
#include "cvsmooth.h"
#include "audio.h"
#include "granular_priv.h"

gr_state_t gr;

static float s_hann[257];   // raised-cosine window LUT (0..256, +1 guard)

static inline float rng_uni(void)   // 0..1
{
    gr.rng = gr.rng * 1664525u + 1013904223u;
    return (float)(gr.rng >> 8) / (float)(1u << 24);
}

// CUBIC read, matching Keys' cubic_read. Linear interpolation is dull and
// aliased on pitch-shifted reads and gets worse the further `inc` moves from
// 1.0 — i.e. exactly when the cloud is played chromatically, which is where
// this machine is heading (tuned texture, V/oct from a window).
static inline float gr_cubic(const int16_t *b, uint32_t n, long i1, float t)
{
    long i0 = i1 - 1, i2 = i1 + 1, i3 = i1 + 2;
    if (i0 < 0) i0 = 0;
    if (i1 >= (long)n) i1 = (long)n - 1;
    if (i2 >= (long)n) i2 = (long)n - 1;
    if (i3 >= (long)n) i3 = (long)n - 1;
    float y0 = b[i0], y1 = b[i1], y2 = b[i2], y3 = b[i3];
    float a0 = -0.5f * y0 + 1.5f * y1 - 1.5f * y2 + 0.5f * y3;
    float a1 =        y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
    float a2 = -0.5f * y0            + 0.5f * y2;
    return ((a0 * t + a1) * t + a2) * t + y1;
}

static void spawn_grain(void)
{
    grain_t *g = NULL;
    for (int i = 0; i < GR_GRAINS; i++) if (!gr.grains[i].active) { g = &gr.grains[i]; break; }
    // POOL FULL: steal the grain nearest the end of its window rather than
    // dropping this one. Overlap is density x grain length, so 40 grains/s at
    // 500 ms wants 20 voices against a pool of 16 — past that the old code
    // silently punched holes in the cloud, which is a large part of why it did
    // not sound smooth. Stealing the most-finished grain costs the tail of a
    // grain already fading under its own window, which is the least audible
    // thing available.
    if (!g) {
        float worst = -1.0f;
        for (int i = 0; i < GR_GRAINS; i++) {
            if (gr.grains[i].wphase > worst) { worst = gr.grains[i].wphase; g = &gr.grains[i]; }
        }
        if (!g) return;
    }

    uint32_t glen = (uint32_t)gr.grain_ms * GR_RATE / 1000;
    if (glen < 32) glen = 32;
    if (glen > gr.len) glen = gr.len;

    // pitch increment (unity plateau around centre like the slicer)
    float inc;
    if (gr.pitch_cv >= 1843 && gr.pitch_cv <= 2253) inc = 1.0f;
    else if (gr.pitch_cv > 2253) inc = 1.0f + (float)(gr.pitch_cv - 2253) / 1842.0f;
    else                         inc = 0.5f + (float)gr.pitch_cv / 1843.0f * 0.5f;

    // position + spray jitter (spray scales up to ~0.25 s of wander)
    double jitter = (double)((rng_uni() * 2.0f - 1.0f) * gr.spray / 100.0f) * (GR_RATE / 4);
    double p = gr.base_pos + jitter;
    double maxp = (double)gr.len - (double)glen * inc - 2.0;
    if (maxp < 0) maxp = 0;
    if (p < 0) p = 0;
    if (p > maxp) p = maxp;

    // per-grain pan for stereo spread
    float pan = 0.5f + (rng_uni() * 2.0f - 1.0f) * ((float)gr.spread / 100.0f) * 0.5f;
    if (pan < 0.0f) pan = 0.0f;
    if (pan > 1.0f) pan = 1.0f;

    g->pi = (uint32_t)p; g->pf = (float)(p - (double)g->pi);
    g->inc = inc;
    g->wphase = 0.0f;
    g->wstep = 256.0f / (float)glen;
    g->panL = 1.0f - pan;
    g->panR = pan;
    g->active = true;
}

// ---- lifecycle ------------------------------------------------------------
const char *const gr_mtx_labels[GRM_N] = {
    "Position", "Pitch", "Grain size", "Density", "Level",
};
// 12-19 (Arlo): the module's knob order, for now: K5 pitch, K6 position,
// K7 grain size, K8 density (no filter here); level stays on CV1
static const int8_t gr_mtx_defaults[GRM_N] = { 5, 4, 6, 7, 0 };

static esp_err_t granular_start(void)
{
    memset(&gr, 0, sizeof(gr));
    gr.buf = heap_caps_malloc((size_t)GR_MAX_FRAMES * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (!gr.buf) { ESP_LOGE("GRAN", "PSRAM alloc failed"); return ESP_ERR_NO_MEM; }
    gr.position = 0;
    gr.pitch_cv = 2048;
    gr.grain_ms = 120;
    gr.density  = 20;
    gr.spray    = 20;
    gr.spread   = 50;
    gr.level    = 255;
    gr.rng      = 0x1234567u;
    cvmtx_init(&gr.mtx, gr_mtx_labels, GRM_N, gr_mtx_defaults);
    for (int i = 0; i <= 256; i++) s_hann[i] = 0.5f * (1.0f - cosf((float)M_PI * 2.0f * i / 256.0f));

    char first[1][SAMPLE_ID_LEN];
    if (granular_list_samples(first, 1) > 0) granular_load(first[0]);
    audio_status_set_voices("granular", "");
    return ESP_OK;
}

static void granular_stop(void)
{
    free(gr.buf);
    gr.buf = NULL;
}

// ---- audio ---------------------------------------------------------------
static void granular_process(int32_t out[MACHINE_BLOCK],
                             const int32_t in[MACHINE_BLOCK],
                             const machine_io_t *io)
{
    // conditioned CV (cvsmooth.h): the ADC throws lone outliers (a channel sits at a
    // steady ~1221 and reports ONE sample of 4). CV1 drives a GAIN here, so a spike is
    // a click — and note the >900 floor-gate turns a DOWN-spike into c1 = 0, which maps
    // to UNITY, i.e. a jump to full level. The clock read stays RAW (clockin has its own
    // Schmitt and needs the edge timing).
    static cvmed_t s_med[8];
    int cvm[8];
    for (int k = 0; k < 8; k++) cvm[k] = cvmed_step(&s_med[k], io->cv[k]);

    (void)in;
    if (gr.loading || gr.len == 0 || !gr.buf) { memset(out, 0, MACHINE_BLOCK * sizeof(int32_t)); return; }

    // TR1 held (active low) = freeze the cloud position
    gr.freeze = !(io->trig_level & 1);

    // the matrix carries the routing, the clock guard (skip_src) and the ch1/2
    // floor tracking the >900 gate stood in for. Take-over means an unpatched jack
    // or an untouched knob leaves the stored value alone, which is what the old
    // "only if c1" test was reaching for.
    { int cs = clock_core_src(); gr.mtx.skip_src = (cs >= 0 && cs <= 7) ? (int8_t)cs : -1; }
    cvmtx_track(&gr.mtx, cvm);
    { float k;
      if (cvmtx_abs(&gr.mtx, GRM_POS,     &k)) gr.position = (int)(k * 4095.0f);
      if (cvmtx_abs(&gr.mtx, GRM_PITCH,   &k)) gr.pitch_cv = (int)(k * 4095.0f);
      if (cvmtx_abs(&gr.mtx, GRM_GRAIN,   &k)) gr.grain_ms = 10 + (int)(k * 490.0f);
      if (cvmtx_abs(&gr.mtx, GRM_DENSITY, &k)) gr.density  = 1 + (int)(k * 119.0f);
      if (cvmtx_abs(&gr.mtx, GRM_LEVEL,   &k)) gr.level    = (int)(k * 255.0f); }

    if (!gr.freeze)
        gr.base_pos = (double)gr.position / 4095.0 * (double)(gr.len > 1 ? gr.len - 1 : 0);

    float spawn_per_sample = (float)gr.density / (float)GR_RATE;
    int frames = MACHINE_BLOCK / 2;
    int active = 0;

    for (int f = 0; f < frames; f++) {
        gr.spawn_phase += spawn_per_sample;
        if (!(gr.spawn_phase >= 0.0f)) gr.spawn_phase = 0.0f;   // no standing deficit (or NaN)
        while (gr.spawn_phase >= 1.0f) { gr.spawn_phase -= 1.0f; spawn_grain(); }

        float l = 0.0f, r = 0.0f;
        for (int i = 0; i < GR_GRAINS; i++) {
            grain_t *g = &gr.grains[i];
            if (!g->active) continue;
            float s = gr_cubic(gr.buf, gr.len, (long)g->pi, g->pf);
            float win = s_hann[(int)g->wphase & 0xFF];
            s *= win;
            l += s * g->panL;
            r += s * g->panR;
            g->pf += g->inc;                    // inc is 0.5..2
            { int k = (int)g->pf; g->pi += (uint32_t)k; g->pf -= (float)k; }
            g->wphase += g->wstep;
            if (g->wphase >= 256.0f || g->pi >= gr.len) g->active = false;
        }

        int32_t li = (int32_t)(l * gr.level) >> 8;
        int32_t ri = (int32_t)(r * gr.level) >> 8;
        if (li > 32767) li = 32767; else if (li < -32768) li = -32768;
        if (ri > 32767) ri = 32767; else if (ri < -32768) ri = -32768;
        out[f * 2]     = li << 16;
        out[f * 2 + 1] = ri << 16;
    }
    for (int i = 0; i < GR_GRAINS; i++) if (gr.grains[i].active) active++;
    gr.active_count = active;
}

// ---- sample I/O (UI task) -------------------------------------------------
static void compute_peaks(void)
{
    for (int c = 0; c < GR_PEAKS; c++) {
        uint32_t a = (uint32_t)((uint64_t)c * gr.len / GR_PEAKS);
        uint32_t b = (uint32_t)((uint64_t)(c + 1) * gr.len / GR_PEAKS);
        int peak = 0;
        for (uint32_t i = a; i < b; i++) { int v = gr.buf[i]; if (v < 0) v = -v; if (v > peak) peak = v; }
        gr.peaks[c] = (uint8_t)((peak * 31) / 32768);
    }
    gr.peak_n = (gr.len > 0) ? GR_PEAKS : 0;
}

int granular_load(const char *name)
{
    if (!gr.buf) return -1;
    gr.loading = true;
    machine_block_wait();   // a block in flight can still spawn grains on the old length
    for (int i = 0; i < GR_GRAINS; i++) gr.grains[i].active = false;
    uint32_t n = sample_load(name, gr.buf, GR_MAX_FRAMES, true);   // mono
    if (n == 0) { gr.loading = false; return -1; }
    gr.len = n;
    strncpy(gr.sample, name, sizeof(gr.sample) - 1);
    gr.sample[sizeof(gr.sample) - 1] = 0;
    compute_peaks();
    gr.loading = false;
    ESP_LOGI("GRAN", "loaded %s (%lu samples)", name, (unsigned long)n);
    return 0;
}

int granular_list_samples(char out[][SAMPLE_ID_LEN], int max)
{
    return sample_list(out, max);
}

// ---- preset ---------------------------------------------------------------
static cJSON *granular_preset_save(void)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "grain_ms", gr.grain_ms);
    cJSON_AddNumberToObject(o, "density", gr.density);
    cJSON_AddNumberToObject(o, "spray", gr.spray);
    cJSON_AddNumberToObject(o, "spread", gr.spread);
    // knob-set since the matrix move (a knob only writes once moved): without
    // these the cloud came back at the sample start, unity pitch (review #169)
    cJSON_AddNumberToObject(o, "pos", gr.position);
    cJSON_AddNumberToObject(o, "pitch", gr.pitch_cv);
    cJSON_AddNumberToObject(o, "level", gr.level);
    cJSON_AddStringToObject(o, "sample", gr.sample);
    cvmtx_save(&gr.mtx, o);
    cJSON_AddNumberToObject(o, "cvv", 2);
    return o;
}

static int gr_clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static void granular_preset_load(const cJSON *node)
{
    if (!node) return;
    cJSON *j;
    // the Setup rows' ranges (granular_menu.c gr_adj): the web form is a free
    // number box, and density in the millions stopped the audio task (#118)
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "grain_ms")) && cJSON_IsNumber(j)) gr.grain_ms = gr_clampi(j->valueint, 10, 500);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "density")) && cJSON_IsNumber(j))  gr.density = gr_clampi(j->valueint, 1, 120);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "spray")) && cJSON_IsNumber(j))    gr.spray = gr_clampi(j->valueint, 0, 100);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "spread")) && cJSON_IsNumber(j))   gr.spread = gr_clampi(j->valueint, 0, 100);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "pos")) && cJSON_IsNumber(j))      gr.position = gr_clampi(j->valueint, 0, 4095);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "pitch")) && cJSON_IsNumber(j))    gr.pitch_cv = gr_clampi(j->valueint, 0, 4095);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "level")) && cJSON_IsNumber(j))    gr.level = gr_clampi(j->valueint, 0, 255);
    // reload only a changed (or unloaded) sample: a web Apply posts it back (#163)
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "sample")) && cJSON_IsString(j) && j->valuestring[0] &&
        (!gr.len || strcmp(gr.sample, j->valuestring) != 0))
        granular_load(j->valuestring);
    {   // a knob map saved before the module-wide knob order (12-19) is dropped
        const cJSON *cvv = cJSON_GetObjectItemCaseSensitive(node, "cvv");
        if (cvv && cJSON_IsNumber(cvv) && cvv->valueint >= 2) {
            cvmtx_load(&gr.mtx, node);
            cvmtx_rearm(&gr.mtx);      // knobs recapture against the loaded values
        }
    }
}

extern const machine_ui_t granular_menu_ui;

static int gr_inputs(machine_input_t *o, int max)
{
    int n = 0;
    // level / position / pitch / grain size / density are CV MATRIX rows now
    MI_ADD(mi("freeze (hold)", 8));
    return n;
}

const machine_t machine_granular = {
    .name = "Granular",
    .start = granular_start,
    .stop = granular_stop,
    .process = granular_process,
    .preset_save = granular_preset_save,
    .preset_load = granular_preset_load,
    .inputs = gr_inputs,
    .ui = &granular_menu_ui,
};
