// "Groove" — a drum kit and a 303 line together: the Beats and Acid engines run
// side by side on the core clock, into Beats' FX rack. It owns no DSP and no
// pages of its own beyond a hub: the drum grid IS Beats' Live page and the line
// IS Acid's, working on the same state. A long press walks
//   drum grid > acid line > hub > drum grid
// and the four knobs belong to whichever of the two you were last looking at.
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "cJSON.h"
#include "machine.h"
#include "audio.h"
#include "clock.h"
#include "menu_types.h"
#include "machine_beats.h"
#include "machine_acid.h"
#include "beats_priv.h"
#include "acid_priv.h"
#include "groove_priv.h"

groove_state_t gv;

static esp_err_t groove_start(void)
{
    memset(&gv, 0, sizeof(gv));
    esp_err_t e = machine_beats.start();
    if (e != ESP_OK) return e;
    e = machine_acid.start();
    if (e != ESP_OK) { machine_beats.stop(); return e; }
    ac.mute[1] = true;                         // one line; B is still there in Acid Setup
    bt.long_target = M_ACID_LIVE;
    ac.long_target = M_GROOVE_HUB;
    gv.acid_level = 80;
    gv.up = true;
    audio_status_set_voices("groove", "");
    return ESP_OK;
}

static void groove_stop(void)
{
    gv.up = false;
    machine_acid.stop();
    machine_beats.stop();
}

static void groove_process(int32_t out[MACHINE_BLOCK], const int32_t in[MACHINE_BLOCK], const machine_io_t *io)
{
    (void)in;
    enum { N = MACHINE_BLOCK / 2 };
    if (!gv.up) { memset(out, 0, MACHINE_BLOCK * sizeof(int32_t)); return; }

    // who has the knobs: the engine whose page was entered last
    if (bt.focus_seq != gv.seen_bt) { gv.seen_bt = bt.focus_seq; gv.focus_acid = false; }
    if (ac.focus_seq != gv.seen_ac) { gv.seen_ac = ac.focus_seq; gv.focus_acid = true; }

    float l[N], r[N], mix[N];
    bt_engine_block(l, r, io, true, !gv.focus_acid);     // TR1 = run/stop, taken by the drums...
    ac.run = bt.run;                                     // ...and the line follows
    ac.swing = bt.swing;
    ac_engine_block(mix, io, false, gv.focus_acid);
    const float g = (float)gv.acid_level * (float)gv.acid_level * (1.0f / 10000.0f);
    for (int f = 0; f < N; f++) { float a = mix[f] * g; l[f] += a; r[f] += a; }
    bt_out_block(l, r, out);                             // FX1 > FX2 > limiter
}

static cJSON *groove_preset_save(void)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddItemToObject(o, "drums", machine_beats.preset_save());
    cJSON_AddItemToObject(o, "acid", machine_acid.preset_save());
    cJSON_AddNumberToObject(o, "alvl", gv.acid_level);
    return o;
}

static void groove_preset_load(const cJSON *node)
{
    if (!node) return;
    const cJSON *j;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "drums"))) machine_beats.preset_load(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "acid")))  machine_acid.preset_load(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "alvl")) && cJSON_IsNumber(j))
        gv.acid_level = (uint8_t)(j->valueint < 0 ? 0 : j->valueint > 127 ? 127 : j->valueint);
}

extern const machine_ui_t groove_menu_ui;

static int gv_inputs(machine_input_t *o, int max)
{
    int n = 0;
    MI_ADD(mi("run / stop", 8));
    MI_ADD(mi("new line", 9));
    return n;
}

const machine_t machine_groove = {
    .name = "Groove",
    .start = groove_start,
    .stop = groove_stop,
    .process = groove_process,
    .preset_save = groove_preset_save,
    .preset_load = groove_preset_load,
    .inputs = gv_inputs,
    .ui = &groove_menu_ui,
};
