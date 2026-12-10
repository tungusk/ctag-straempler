// "Beats" engine — see beats_priv.h
#include <string.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "cJSON.h"
#include "machine.h"
#include "audio.h"
#include "clock.h"
#include "beats_priv.h"

static const char *TAG = "beats";
beats_state_t bt;
const char *const bt_track_names[D8_NUM] = { "BD", "SD", "LT", "MT", "HT", "RS", "CP", "CB", "CY", "OH", "CH" };
// what a pot reads when the kit isn't up (and what a preset load restores into)
static uint8_t s_pots[D8_NUM + 1][12];
static uint8_t s_npots[D8_NUM + 1];

static void bt_default_pattern(void)
{
    memset(bt.on, 0, sizeof(bt.on)); memset(bt.acc, 0, sizeof(bt.acc));
    bt.on[D8_BD] = 0x0111 | 0x0400 | 0x1000;      // 1 . . . 5 . . . 9 . 11 . 13 . . .
    bt.acc[D8_BD] = 0x0001;
    bt.on[D8_SD] = 0x1010;                        // 5, 13
    bt.on[D8_CH] = 0x5555;                        // eighths
    bt.on[D8_OH] = 0x4000;                        // 15
    bt.on[D8_CP] = 0x1000;                        // 13
    bt.on[D8_CB] = 0x0240;                        // 7, 10
}

void bt_set(int track, int idx, int val)
{
    if (track < 0 || track > D8_NUM || idx < 0 || idx >= 12) return;
    const x0x_param_t *p = drum808_param(track, idx);
    if (!p) return;
    if (val < 0) val = 0;
    if (val > p->max) val = p->max;
    s_pots[track][idx] = (uint8_t)val;
    bt.pot_dirty[track] |= (uint16_t)(1u << idx);
}
int bt_get(int track, int idx)
{
    if (track < 0 || track > D8_NUM || idx < 0 || idx >= 12) return 0;
    return s_pots[track][idx];
}

static esp_err_t beats_start(void)
{
    memset(&bt, 0, sizeof(bt));
    // 8BIT: a bare MALLOC_CAP_INTERNAL can hand back IRAM
    bt.kit = heap_caps_malloc(sizeof(drum808_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!bt.kit) bt.kit = heap_caps_malloc(sizeof(drum808_t), MALLOC_CAP_SPIRAM);
    if (!bt.kit) { ESP_LOGE(TAG, "no RAM for the kit (%u bytes)", (unsigned)sizeof(drum808_t)); return ESP_ERR_NO_MEM; }
    drum808_init(bt.kit);
    for (int t = 0; t <= D8_NUM; t++) {
        int n = drum808_nparams(t);
        if (n > 12) n = 12;
        s_npots[t] = (uint8_t)n;
        for (int i = 0; i < n; i++) s_pots[t][i] = (uint8_t)drum808_get(bt.kit, t, i);
    }
    bt_default_pattern();
    bt.run = true;
    bt.step = -1;
    bt.level = 100;
    audio_status_set_voices("beats", "");
    ESP_LOGI(TAG, "kit %u bytes", (unsigned)sizeof(drum808_t));
    return ESP_OK;
}

static void beats_stop(void)
{
    drum808_t *k = bt.kit;
    bt.kit = NULL;
    if (k) heap_caps_free(k);
}

// the clock's position in 16th notes, and how far one frame moves it
static bool bt_clock_16(double *pos, double *inc)
{
    const clockin_t *c = clock_core();
    float pf = clock_core_pulse_frames(), ppb = clockin_ppb_eff(c);
    if (clock_core_src() == CLK_SRC_OFF || !c->clk.locked || pf < 8.0f || ppb <= 0) return false;
    float fr = (float)c->clk.since / pf;
    if (fr > 1.0f) fr = 1.0f;                     // a late pulse: hold at the boundary
    *pos = ((double)clock_core_pulses() + (double)fr) * 4.0 / (double)ppb;
    *inc = 4.0 / ((double)pf * (double)ppb);
    return true;
}

static void bt_fire(int step)
{
    uint16_t m = (uint16_t)(1u << step);
    // the closed hat goes last: it chokes an open hat fired on the same step
    for (int t = 0; t < D8_NUM; t++)
        if (bt.on[t] & m) drum808_trigger(bt.kit, t, (bt.acc[t] & m) ? 1.0f : D8_VEL_NORMAL);
    bt.step = step;
}

static void beats_process(int32_t out[MACHINE_BLOCK], const int32_t in[MACHINE_BLOCK], const machine_io_t *io)
{
    (void)in;
    enum { N = MACHINE_BLOCK / 2 };
    drum808_t *kit = bt.kit;
    if (!kit) { memset(out, 0, MACHINE_BLOCK * sizeof(int32_t)); return; }

    // pot changes from the UI: at most 8 a block (a preset load is ~90), the
    // switches first — a track's knobs edit the sound its switch selects
    {
        int budget = 8;
        for (int pass = 0; pass < 2 && budget > 0; pass++)
            for (int t = 0; t <= D8_NUM && budget > 0; t++) {
                uint16_t d = bt.pot_dirty[t];
                for (int i = 0; d && i < 12 && budget > 0; i++) {
                    if (!(d & (1u << i))) continue;
                    const x0x_param_t *p = drum808_param(t, i);
                    if (p && (p->max != 127) != (pass == 0)) continue;
                    bt.pot_dirty[t] &= (uint16_t)~(1u << i);
                    d &= (uint16_t)~(1u << i);
                    if (p) { drum808_set(kit, t, i, s_pots[t][i]); budget--; }
                }
            }
    }

    // TR1 (active low, falling edge) = run / stop
    static uint8_t prev_trig = 0x03;
    uint8_t pressed = prev_trig & (~io->trig_level) & 0x03;
    prev_trig = io->trig_level;
    if (pressed & 1) { bt.run = !bt.run; bt.have_idx = false; if (!bt.run) bt.step = -1; }

    float l[N], r[N], rev[N], dly[N];
    memset(l, 0, sizeof(l)); memset(r, 0, sizeof(r));
    memset(rev, 0, sizeof(rev)); memset(dly, 0, sizeof(dly));

    // Steps fall where the clock's 16th-note count crosses a whole number, to
    // the frame; the block is rendered in pieces between them. The step number
    // is the clock's own bar position, so the pattern sits on the same bar
    // line as everything else that follows the core clock.
    double pos, inc;
    int done = 0;
    if (bt.run && bt_clock_16(&pos, &inc)) {
        if (!bt.have_idx) { bt.last_idx = (int64_t)floor(pos) - (pos - floor(pos) < 0.02 ? 1 : 0); bt.have_idx = true; }
        for (int f = 0; f < N; f++) {
            int64_t idx = (int64_t)floor(pos + inc * (double)f);
            if (idx == bt.last_idx) continue;
            if (idx < bt.last_idx && bt.last_idx - idx < 8) continue;     // clock jitter: never replay a step
            bt.last_idx = idx;
            if (f > done) { drum808_render_st(kit, l + done, r + done, rev + done, dly + done, f - done); done = f; }
            bt_fire((int)(((idx % BT_STEPS) + BT_STEPS) % BT_STEPS));
        }
    } else {
        bt.have_idx = false;
    }
    if (done < N) drum808_render_st(kit, l + done, r + done, rev + done, dly + done, N - done);

    const float g = (float)bt.level * (1.0f / 100.0f) * 32767.0f;
    float pk = 0.0f;
    for (int f = 0; f < N; f++) {
        float a = l[f] * g, b = r[f] * g, m;
        m = a < 0 ? -a : a; if (m > pk) pk = m;
        m = b < 0 ? -b : b; if (m > pk) pk = m;
        if (a > 32767.0f) a = 32767.0f; else if (a < -32768.0f) a = -32768.0f;
        if (b > 32767.0f) b = 32767.0f; else if (b < -32768.0f) b = -32768.0f;
        out[f * 2]     = (int32_t)a * 65536;
        out[f * 2 + 1] = (int32_t)b * 65536;
    }
    bt.peak = pk * (1.0f / 32767.0f);
}

// ---- preset ---------------------------------------------------------------
static cJSON *beats_preset_save(void)
{
    cJSON *o = cJSON_CreateObject();
    int v[D8_NUM];
    for (int t = 0; t < D8_NUM; t++) v[t] = bt.on[t];
    cJSON_AddItemToObject(o, "on", cJSON_CreateIntArray(v, D8_NUM));
    for (int t = 0; t < D8_NUM; t++) v[t] = bt.acc[t];
    cJSON_AddItemToObject(o, "acc", cJSON_CreateIntArray(v, D8_NUM));
    cJSON *pots = cJSON_AddArrayToObject(o, "pots");
    for (int t = 0; t <= D8_NUM; t++) {
        int p[12];
        for (int i = 0; i < s_npots[t]; i++) p[i] = s_pots[t][i];
        cJSON_AddItemToArray(pots, cJSON_CreateIntArray(p, s_npots[t]));
    }
    cJSON_AddNumberToObject(o, "lvl", bt.level);
    cJSON_AddBoolToObject(o, "run", bt.run);
    return o;
}

static void beats_preset_load(const cJSON *node)
{
    if (!node) return;
    const cJSON *j, *e;
    int t = 0;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "on")) && cJSON_IsArray(j))
        cJSON_ArrayForEach(e, j) { if (t < D8_NUM && cJSON_IsNumber(e)) bt.on[t] = (uint16_t)e->valueint; t++; }
    t = 0;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "acc")) && cJSON_IsArray(j))
        cJSON_ArrayForEach(e, j) { if (t < D8_NUM && cJSON_IsNumber(e)) bt.acc[t] = (uint16_t)e->valueint & bt.on[t]; t++; }
    t = 0;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "pots")) && cJSON_IsArray(j))
        cJSON_ArrayForEach(e, j) {
            if (t <= D8_NUM && cJSON_IsArray(e)) {
                int i = 0; const cJSON *v;
                cJSON_ArrayForEach(v, e) { if (cJSON_IsNumber(v) && v->valueint != bt_get(t, i)) bt_set(t, i, v->valueint); i++; }
            }
            t++;
        }
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "lvl")) && cJSON_IsNumber(j))
        bt.level = j->valueint < 0 ? 0 : j->valueint > 127 ? 127 : j->valueint;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "run")) && cJSON_IsBool(j)) bt.run = cJSON_IsTrue(j);
}

extern const machine_ui_t beats_menu_ui;

static int bt_inputs(machine_input_t *o, int max)
{
    int n = 0;
    MI_ADD(mi("run / stop", 8));
    return n;
}

const machine_t machine_beats = {
    .name = "Beats",
    .start = beats_start,
    .stop = beats_stop,
    .process = beats_process,
    .preset_save = beats_preset_save,
    .preset_load = beats_preset_load,
    .inputs = bt_inputs,
    .ui = &beats_menu_ui,
};
