// M5 glitch UI — Live status view (big LIVE/GLITCH state + params) and a
// Setup page (Window / Reverse). No sample browser — it works on line-in.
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
#include "cvmtx.h"
#include "clock.h"
#include "beatlisten.h"
#include "menu_config.h"
#include "setup_menu.h"
#include "glitch_priv.h"
#include "clock_ui.h"
#include <string.h>
#include "knobstrip.h"
#include "btnline.h"

static const color_t LIVE_COL   = {40, 160, 90};
static const color_t GLITCH_COL = {230, 90, 40};

static bool s_last_stutter = false;
static int  s_last_win = -1;

static void state_block(void){
    bool st = gl.stutter;
    color_t c = st ? GLITCH_COL : LIVE_COL;
    int fh = TFT_getfontheight();
    int by = fh + 20, bh = 70;
    _bg = (color_t){ (uint8_t)(c.r/5), (uint8_t)(c.g/5), (uint8_t)(c.b/5) };
    TFT_fillRect(10, by, _width - 20, bh, _bg);
    _fg = c;
    TFT_drawRect(10, by, _width - 20, bh, _fg);
    Font f = cfont; TFT_setFont(DEJAVU24_FONT, NULL);
    _fg = st ? GLITCH_COL : LIVE_COL;
    const char *w = st ? "GLITCH" : "LIVE";
    TFT_print((char*)w, _width/2 - TFT_getStringWidth((char*)w)/2, by + bh/2 - TFT_getfontheight()/2);
    cfont = f;
    s_last_stutter = st;
}

static const char *div_name(int d){
    switch(d){ case 0: return "1/4"; case 1: return "1/8"; case 2: return "1/16"; default: return "1/32"; }
}

static void info_block(void){
    int fh = TFT_getfontheight();
    int y = fh + 100;
    _bg = TFT_BLACK; TFT_fillRect(0, y, _width, (fh + 4) * 2, _bg);
    _fg = TFT_WHITE;
    char s[48];
    snprintf(s, sizeof(s), "window %d ms   %s%s",
             gl.win_ms, gl.reverse ? "REV " : "", gl.latch ? "LATCH" : "");
    TFT_print(s, _width/2 - TFT_getStringWidth(s)/2, y + 2);
    char t[40];
    if (gl.sync){
        bool lk = clock_core()->clk.locked;
        if (lk) snprintf(t, sizeof(t), "SYNC %s  %.1f BPM", div_name(gl.division), clock_core_beat_bpm());
        else    snprintf(t, sizeof(t), "SYNC %s  (no clock)", div_name(gl.division));
        _fg = lk ? (color_t){40,200,90} : TFT_LIGHTGREY;
        TFT_print(t, _width/2 - TFT_getStringWidth(t)/2, y + fh + 6);
    }
    s_last_win = gl.win_ms;
}

// ---- the bottom of the page: TR1 / TR2 and K5..K8, as on the other machines (12-22) ----
#define STRIP_Y (_height - KSTRIP_H)
static kstrip_t s_strip;
static void bottom_update(bool force){
    kstrip_cell_t c[KSTRIP_N];
    memset(c, 0, sizeof(c));
    const bool lk = clock_core()->clk.locked;
    for (int k = 0; k < KSTRIP_N; k++){
        int d = -1;
        for (int j = 0; j < GLM_N; j++) if (cvmtx_src(&gl.mtx, j) == 4 + k){ d = j; break; }
        if (d < 0) continue;
        c[k].knob01 = gl.mtx.pos01[d]; c[k].live = gl.mtx.live[d];
        switch (d){
            case GLM_WIN:    snprintf(c[k].label, sizeof(c[k].label), "Win");
                             if (gl.sync && lk) KSTRIP_VAL(c[k].val, "%s", div_name(gl.division)); else KSTRIP_VAL(c[k].val, "%dms", gl.win_ms);
                             c[k].v01 = (float)(gl.win_ms - 20) / 480.0f; break;
            case GLM_PITCH: { const int pc = gl.pitch_cv;
                             const int x100 = pc > 2253 ? 100 + (pc - 2253) * 100 / 1842 : pc >= 1843 ? 100 : 50 + pc * 50 / 1843;
                             snprintf(c[k].label, sizeof(c[k].label), "Pitch"); KSTRIP_VAL(c[k].val, "x%d.%02d", x100 / 100, x100 % 100);
                             c[k].v01 = (float)pc / 4095.0f; break; }
            case GLM_LEVEL:  snprintf(c[k].label, sizeof(c[k].label), "Level"); KSTRIP_VAL(c[k].val, "%d", gl.level * 100 / 255);
                             c[k].v01 = (float)gl.level / 255.0f; break;
        }
    }
    const bool again = kstrip_draw(&s_strip, STRIP_Y, c, LIVE_COL);
    const bool held = gl.stutter && !gl.latch;
    const btnline_t l = { .a = "GLITCH", .b = "LATCH", .r = !gl.sync ? "FREE" : lk ? "LOCK" : "NO CLOCK",
                          .ca = held ? BTNLINE_WAIT : BTNLINE_PLAIN, .cb = gl.latch ? BTNLINE_WAIT : BTNLINE_PLAIN,
                          .cr = !gl.sync ? BTNLINE_PLAIN : lk ? BTNLINE_PLAY : BTNLINE_WAIT, .badge_a = held, .badge_b = gl.latch };
    btnline_over_strip(STRIP_Y, &l, force || again);
    _bg = TFT_BLACK;
}

static void live_full_redraw(void){
    TFT_resetclipwin();
    TFT_fillScreen(TFT_BLACK);
    _bg = TFT_BLACK; _fg = TFT_WHITE;
    TFT_print("Glitch", 6, 4);
    state_block();
    info_block();
    kstrip_reset(&s_strip);
    bottom_update(true);
}

static int glitch_live_handler(int it_id, int event, void *ev_data){
    switch(event){
        case EV_ENTERED_MENU: live_full_redraw(); break;
        case EV_TIMER_REPEATING_SLOW:
        case EV_TIMER_REPEATING_FAST:
            if (gl.stutter != s_last_stutter) state_block();
            info_block();   // refresh window/BPM/lock
            bottom_update(false);
            break;
        case EV_LONG_PRESS: return M_GLITCH_SETUP;   // toggle Live -> Setup
        default: break;
    }
    return 0;
}

// ---- Setup (shared framework: press cycles TOGGLEs, [ ] edits RANGEs) -------
static const setup_item_t gl_setup_items[] = {
    {"Window ms", ST_RANGE},  {"Reverse", ST_TOGGLE}, {"Sync", ST_TOGGLE},
    {"Division",  ST_TOGGLE}, {"Clock Src", ST_TOGGLE}, {"CV Matrix", ST_ACTION},
};
#define GL_ROW_MATRIX 5

static void gl_setup_val(int i, char *v, size_t n){
    switch(i){
        case 0: snprintf(v, n, "%d", gl.win_ms); break;
        case 1: snprintf(v, n, "%s", gl.reverse ? "ON" : "OFF"); break;
        case 2: snprintf(v, n, "%s", gl.sync ? "ON" : "OFF"); break;
        case 3: snprintf(v, n, "%s", div_name(gl.division)); break;
        case 4: snprintf(v, n, "%s", clock_source_name(clock_core_src())); break;   // core clock
        case GL_ROW_MATRIX: snprintf(v, n, "..."); break;
    }
}

static void gl_adj(int i, int dir){
    switch(i){
        case 0: gl.win_ms += dir * 10; if(gl.win_ms < 20) gl.win_ms = 20; if(gl.win_ms > 500) gl.win_ms = 500; break;
        case 1: gl.reverse = !gl.reverse; break;
        case 2: gl.sync = !gl.sync; break;
        case 3: gl.division += dir; if(gl.division < 0) gl.division = 3; if(gl.division > 3) gl.division = 0; break;
        case 4:
            clock_ui_cycle_src(dir);   // the CORE clock's source (write-through, wakes the ear on AUDIO)
            break;
    }
}

static int gl_setup_action(int i){ return (i == GL_ROW_MATRIX) ? M_GLITCH_MATRIX : 0; }

static int glitch_matrix_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    return cvmtx_menu_event(&gl.mtx, event, "Glitch CV Matrix",
                            M_GLITCH_SETUP, M_GLITCH_LIVE);
}

static setup_menu_t gl_setup = {
    .items = gl_setup_items,
    .n = (int)(sizeof(gl_setup_items) / sizeof(gl_setup_items[0])),
    .title = "Glitch Setup",
    .aff_label = "Machine", .aff_target = M_MORE,
    .live_target = M_GLITCH_LIVE,
    .render = gl_setup_val, .adjust = gl_adj, .action = gl_setup_action,
};

static int glitch_setup_handler(int it_id, int event, void *ev_data){
    (void)it_id; (void)ev_data;
    return setup_menu_event(&gl_setup, event);
}

// ---- registration ---------------------------------------------------------
static void glitch_register_pages(void *menusys){
    menusys_t *_ms = (menusys_t *)menusys;
    menusys_new_item(_ms, M_GLITCH_LIVE);  menusys_item_set_default_cb(_ms, M_GLITCH_LIVE, glitch_live_handler);
    menusys_new_item(_ms, M_GLITCH_SETUP); menusys_item_set_default_cb(_ms, M_GLITCH_SETUP, glitch_setup_handler);
    menusys_new_item(_ms, M_GLITCH_MATRIX);
    menusys_item_set_default_cb(_ms, M_GLITCH_MATRIX, glitch_matrix_handler);
}

static int glitch_main_event(int event, void *ev_data){
    if (event == EV_ENTERED_MENU || event == EV_TIMER_REPEATING_SLOW){
        int fh = TFT_getfontheight();
        _bg = TFT_BLACK; TFT_fillRect(0, fh + 12, _width, 24, _bg);
        _fg = gl.stutter ? GLITCH_COL : LIVE_COL;
        char s[40];
        snprintf(s, sizeof(s), "Glitch: %s  win %dms", gl.stutter ? "GLITCH" : "live", gl.win_ms);
        TFT_print(s, 6, fh + 16);
    }
    return 0;
}

static const char *const glitch_main_items[] = {"Live", "Setup"};
static const int glitch_main_targets[] = {M_GLITCH_LIVE, M_GLITCH_SETUP};

const machine_ui_t glitch_menu_ui = {
    .main_items = glitch_main_items,
    .main_targets = glitch_main_targets,
    .n_main = 2,
    .register_pages = glitch_register_pages,
    .main_event = glitch_main_event,
    .boot_target = M_GLITCH_LIVE,
    .setup = &gl_setup,
    .caps = MC_CLOCK | MC_MATRIX,
};
