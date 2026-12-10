// Groove hub — the page between the acid line and the drum grid on the
// long-press walk: jumps to the four pages underneath, and the settings that
// belong to the pair rather than to either engine.
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "menusys.h"
#include "menu_types.h"
#include "menutft.h"
#include "ui_events.h"
#include "tft.h"
#include "tftspi.h"
#include "machine.h"
#include "clock.h"
#include "menu_config.h"
#include "setup_menu.h"
#include "clock_ui.h"
#include "machine_beats.h"
#include "machine_acid.h"
#include "beats_priv.h"
#include "acid_priv.h"
#include "groove_priv.h"

enum { H_DRUMS = 0, H_LINE, H_DSETUP, H_ASETUP, H_KIT, H_ALVL, H_SWING, H_RUN, H_CLK, H_N };
static const setup_item_t gv_items[H_N] = {
    {"Drum Grid", ST_ACTION}, {"Acid Line", ST_ACTION}, {"Drum Setup", ST_ACTION}, {"Acid Setup", ST_ACTION},
    {"Kit", ST_TOGGLE}, {"Acid Level", ST_RANGE}, {"Swing", ST_RANGE}, {"Run", ST_TOGGLE}, {"Clock Src", ST_TOGGLE},
};

static void gv_val(int i, char *v, size_t n)
{
    switch (i) {
        case H_DRUMS: case H_LINE: case H_DSETUP: case H_ASETUP: snprintf(v, n, ">"); break;
        case H_KIT:   snprintf(v, n, "%s", bt_kit_name(bt.kit)); break;
        case H_ALVL:  snprintf(v, n, "%d", gv.acid_level); break;
        case H_SWING: snprintf(v, n, "%d%%", 50 + bt.swing / 4); break;
        case H_RUN:   snprintf(v, n, "%s", bt.run ? "ON" : "OFF"); break;
        case H_CLK:   snprintf(v, n, "%s", clock_source_name(clock_core_src())); break;
    }
}

static void gv_adj(int i, int dir)
{
    int v;
    switch (i) {
        case H_KIT:   bt.kit = bt.kit ? BT_808 : BT_909; break;
        case H_ALVL:  v = gv.acid_level + dir * 2; gv.acid_level = (uint8_t)(v < 0 ? 0 : v > 127 ? 127 : v); break;
        case H_SWING: v = bt.swing + dir * 4; bt.swing = (uint8_t)(v < 0 ? 0 : v > 100 ? 100 : v); break;
        case H_RUN:   bt.run = !bt.run; break;
        case H_CLK:   clock_ui_cycle_src(dir); break;
    }
}

static int gv_action(int i)
{
    switch (i) {
        case H_DRUMS:  return M_BEATS_LIVE;
        case H_LINE:   return M_ACID_LIVE;
        case H_DSETUP: return M_BEATS_SETUP;
        case H_ASETUP: return M_ACID_SETUP;
    }
    return 0;
}

static setup_menu_t gv_setup = {
    .items = gv_items, .n = H_N,
    .title = "Groove",
    .aff_label = "Machine", .aff_target = M_MORE,
    .live_target = M_BEATS_LIVE,
    .render = gv_val, .adjust = gv_adj, .action = gv_action,
};

static int groove_hub_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    return setup_menu_event(&gv_setup, event);
}

static void groove_register_pages(void *menusys)
{
    menusys_t *_ms = (menusys_t *)menusys;
    machine_beats.ui->register_pages(menusys);      // the grid, its Setup and FX pages
    machine_acid.ui->register_pages(menusys);       // the line, its Setup and matrix
    menusys_new_item(_ms, M_GROOVE_HUB); menusys_item_set_default_cb(_ms, M_GROOVE_HUB, groove_hub_handler);
}

static int groove_main_event(int event, void *ev_data)
{
    (void)ev_data;
    if (event == EV_ENTERED_MENU || event == EV_TIMER_REPEATING_SLOW) {
        int fh = TFT_getfontheight();
        _bg = TFT_BLACK; TFT_fillRect(0, fh + 12, _width, 24, _bg);
        _fg = bt.run ? (color_t){40, 200, 90} : (color_t){140, 145, 160};
        char s[40];
        snprintf(s, sizeof(s), "Groove %s: %s", bt_kit_name(bt.kit), bt.run ? "running" : "stopped");
        TFT_print(s, 6, fh + 16);
    }
    return 0;
}

static const char *const groove_main_items[] = {"Drums", "Acid", "Groove"};
static const int groove_main_targets[] = {M_BEATS_LIVE, M_ACID_LIVE, M_GROOVE_HUB};

const machine_ui_t groove_menu_ui = {
    .main_items = groove_main_items,
    .main_targets = groove_main_targets,
    .n_main = 3,
    .register_pages = groove_register_pages,
    .main_event = groove_main_event,
    .boot_target = M_BEATS_LIVE,
    .setup = &gv_setup,
    .caps = MC_CLOCK | MC_FX,
};
