// Radio UI — a Live page (state + station picker: turn to choose, press to play)
// and a tiny Setup (Stop + the Machine affordance to reach System).
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "menusys.h"
#include "menu_types.h"
#include "menutft.h"
#include "ui_events.h"
#include "tft.h"
#include "tftspi.h"
#include <esp_http_server.h>
#include "machine.h"
#include "radio_priv.h"
#include "ui_call.h"      // ui_fast_tick_request
#include "btnline.h"
#include "audio.h"        // the bounce: TR2 records the output to the card

static const color_t COL_STOP = {35, 120, 255};    // blue = stopped, as on Tape (the word on black, no box)
static const color_t COL_BUF  = {230, 170, 0};
static const color_t COL_PLAY = {40, 200, 90};
static const color_t COL_ERR  = {220, 60, 40};

static const char *state_word(void)
{
    switch (rd.state) { case RADIO_PLAYING: return "PLAYING";
                        case RADIO_BUFFERING: return "BUFFERING";
                        case RADIO_ERROR: return "ERROR";
                        default: return "STOPPED"; }
}
static color_t state_col(void)
{
    switch (rd.state) { case RADIO_PLAYING: return COL_PLAY;
                        case RADIO_BUFFERING: return COL_BUF;
                        case RADIO_ERROR: return COL_ERR;
                        default: return COL_STOP; }
}

static int s_last_state = -1;

// TR1 AND TR2 (12-23, Arlo): TR1 is play/stop like the press, TR2 starts and ends a recording of the output
// straight to the card (the bounce, a BNC take in the pool, as long as the card has room). The audio task only
// counts the edges; this runs on the UI task, from the live page's ticks and from the ambient hook on any page.
static bool radio_serve_trigs(void)
{
    bool did = false;
    uint8_t p = rd.req_play, q = rd.req_rec;
    if (p != rd.done_play) {
        rd.done_play = p; did = true;
        if (rd.state == RADIO_PLAYING || rd.state == RADIO_BUFFERING) radio_stop_stream();
        else radio_play_station(rd.sel);
    }
    if (q != rd.done_rec) {
        rd.done_rec = q; did = true;
        if (audio_bounce_active()) audio_bounce_stop(); else audio_bounce_start();
    }
    return did;
}
static void radio_ambient(void) { radio_serve_trigs(); }

// THE BUTTON LINE (12-23, Arlo: the big TR1 / TR2 words the other machines have, not the tiny hint line): TR1 is
// PLAY in green, or STOP (blue) while the stream runs; TR2 is REC, black on red while a take is being written.
static void btn_line(bool force)
{
    const bool run = (rd.state == RADIO_PLAYING || rd.state == RADIO_BUFFERING), rec = audio_bounce_active();
    // the length of the take so far (counted here, from when the take was seen to start)
    static TickType_t t0; static bool was;
    if (rec && !was) t0 = xTaskGetTickCount();
    was = rec;
    char len[12] = "";
    if (rec) { const unsigned sec = (unsigned)((xTaskGetTickCount() - t0) / configTICK_RATE_HZ); snprintf(len, sizeof(len), "%u:%02u", sec / 60, sec % 60); }
    // while a take runs the counter IS the TR2 word, big and red (Arlo 12-23: in place of the inverse REC)
    const btnline_t l = { .a = run ? "STOP" : "PLAY", .b = rec ? len : "REC", .r = "",
                          .ca = BTNLINE_PLAY, .cb = BTNLINE_REC, .cr = BTNLINE_PLAIN };
    btnline_draw(_height - 22, _height, &l, force);
}

// WHILE IT PLAYS THE BLOCK IS A SCOPE (12-23, Arlo: the standing wave from Tape, here): the stream itself in the
// playing green, in the rectangle the state word has when it is not playing. The word comes back for buffering,
// stopped and errors.
#define RD_BH 130                        // height of the state rectangle / the scope; station and title sit under it
static scope_view_t s_scope;            // (fitted height: a quiet stream at fixed full scale was a nearly flat line)
static void state_block(void)
{
    color_t c = state_col();
    int fh = TFT_getfontheight();
    int by = fh + 18, bh = RD_BH;
    if (rd.state == RADIO_PLAYING) {
        scope_reset(&s_scope);                      // (its first draw paints the rectangle)
        s_last_state = rd.state;
        return;
    }
    _bg = TFT_BLACK;
    TFT_fillRect(10, by, _width - 20, bh, _bg);     // just the word on black; the scope has this area while it plays
    _fg = c;
    Font f = cfont; TFT_setFont(DEJAVU24_FONT, NULL);
    const char *w = state_word();
    TFT_print((char *)w, _width / 2 - TFT_getStringWidth((char *)w) / 2, by + bh / 2 - TFT_getfontheight() / 2);
    cfont = f;
    s_last_state = rd.state;
}

// cache of the last-drawn lines so a timer tick only repaints on real change
// (was clearing + reprinting every tick -> a constant flicker). Cleared by
// live_full_redraw so a page (re)entry always repaints.
static char s_info_s[48], s_info_t[84];

static void info_block(void)
{
    int fh = TFT_getfontheight();
    int y = fh + 18 + RD_BH + 8;

    // the station line: while stopped/errored, show the SELECTED station (turn
    // to pick); while active, show what's playing
    bool browsing = (rd.state == RADIO_STOPPED || rd.state == RADIO_ERROR);
    const char *nm = browsing
                     ? rd_stations[rd.sel % rd_n_stations].name
                     : (rd.station[0] ? rd.station : "—");
    char s[48];
    if (browsing) snprintf(s, sizeof(s), "< %s >", nm);   // (12-23, Arlo: < > here, turning steps through the stations)
    else          snprintf(s, sizeof(s), "%s", nm);

    char t[84];
    if (rd.state == RADIO_ERROR)      snprintf(t, sizeof(t), "%s", rd.err);
    else if (rd.state == RADIO_PLAYING && rd.title[0]) snprintf(t, sizeof(t), "%.76s", rd.title);
    // steady playback: kbps/Hz only — the buffer% churned every tick and forced
    // a repaint; it belongs on the BUFFERING line, not the settled one
    else if (rd.state == RADIO_PLAYING) snprintf(t, sizeof(t), "%d kbps  %d Hz", rd.bitrate, rd.samprate);
    else if (rd.state == RADIO_BUFFERING) snprintf(t, sizeof(t), "buffering  %d%%",
             (int)((uint64_t)(rd.wpos - rd.rpos) * 100 / RADIO_LOW_WATER));
    else                              t[0] = 0;                          // (stopped: nothing; PLAY on the button line says it)

    if (strcmp(s, s_info_s) == 0 && strcmp(t, s_info_t) == 0) return;   // unchanged -> no repaint
    strlcpy(s_info_s, s, sizeof(s_info_s));
    strlcpy(s_info_t, t, sizeof(s_info_t));

    // station name in a bigger font; detail line stays default
    Font f0 = cfont;
    TFT_setFont(DEJAVU18_FONT, NULL);
    int nh = TFT_getfontheight();
    _bg = TFT_BLACK; TFT_fillRect(0, y, _width, nh + fh + 12, _bg);
    _fg = TFT_WHITE;
    TFT_print(s, _width / 2 - TFT_getStringWidth(s) / 2, y);
    cfont = f0;
    _fg = (rd.state == RADIO_ERROR) ? COL_ERR : (rd.state == RADIO_STOPPED) ? COL_PLAY : TFT_LIGHTGREY;
    TFT_print(t, _width / 2 - TFT_getStringWidth(t) / 2, y + nh + 4);
}

static void live_full_redraw(void)
{
    TFT_resetclipwin();
    TFT_fillScreen(TFT_BLACK);
    _bg = TFT_BLACK; _fg = TFT_WHITE;
    TFT_print("Radio", 6, 4);
    s_info_s[0] = 0; s_info_t[0] = 0;   // force info_block to repaint after the screen clear
    state_block();
    info_block();
    btn_line(true);
}

static int radio_live_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    switch (event) {
        case EV_ENTERED_MENU: live_full_redraw(); break;
        case EV_TIMER_REPEATING_SLOW:
        case EV_TIMER_REPEATING_FAST:
            radio_serve_trigs();
            if (rd.state != s_last_state) state_block();
            info_block();
            btn_line(false);
            if (rd.state == RADIO_PLAYING) {
                static uint8_t div;
                ui_fast_tick_request(40);           // 25 ticks a second while it plays; the trace every other one, as on Tape
                // the trace is red while a take is being written (red = recording), green otherwise
                static int8_t rec_was = -1;
                const int8_t rec = audio_bounce_active() ? 1 : 0;
                if (rec != rec_was) { rec_was = rec; scope_recolor(&s_scope); }
                if (++div & 1) scope_draw_stand(&s_scope, &rd_scope, 10, TFT_getfontheight() + 18, _width - 20, RD_BH,
                                                rec ? BTNLINE_REC : COL_PLAY, rec ? (color_t){70, 18, 14} : (color_t){16, 60, 30});
            }
            break;
        // browse in STOPPED *and* ERROR — a failed connect must not freeze the
        // picker (press then retries the newly-selected station)
        case EV_FWD:
            if (rd.state == RADIO_STOPPED || rd.state == RADIO_ERROR) { rd.sel = (rd.sel + 1) % rd_n_stations; info_block(); }
            break;
        case EV_BWD:
            if (rd.state == RADIO_STOPPED || rd.state == RADIO_ERROR) { rd.sel = (rd.sel + rd_n_stations - 1) % rd_n_stations; info_block(); }
            break;
        case EV_SHORT_PRESS:
            // press toggles: playing/buffering -> stop; otherwise play the selection
            if (rd.state == RADIO_PLAYING || rd.state == RADIO_BUFFERING) radio_stop_stream();
            else radio_play_station(rd.sel);
            state_block(); info_block(); btn_line(false);
            break;
        case EV_LONG_PRESS: return M_MORE;   // (12-23, Arlo) straight to the machine list; the stream plays on until another is picked
        default: break;
    }
    return 0;
}

// ---- Setup: Stop + Machine affordance --------------------------------------
static const char *setup_labels[] = { "Stop" };
#define RADIO_SETUP_N 1

static void setup_redraw(int pos)
{
    TFT_resetclipwin();
    _bg = TFT_BLACK; TFT_fillScreen(TFT_BLACK);
    int fh = TFT_getfontheight();
    _fg = TFT_WHITE; TFT_print("Radio Setup", 6, 4);
    menuTFTPrintAffordance("Machine", pos == -1);
    for (int i = 0; i < RADIO_SETUP_N; i++) {
        int y = fh + 20 + i * (fh + 8);
        _bg = (i == pos) ? (color_t){10, 18, 56} : TFT_BLACK;
        _fg = TFT_WHITE;
        TFT_fillRect(0, y - 2, _width, fh + 6, _bg);
        TFT_print((char *)setup_labels[i], 8, y);
    }
    _fg = (color_t){90, 90, 90};
    TFT_setFont(DEF_SMALL_FONT, NULL);
    TFT_print("press Stop to end the stream", 8, _height - TFT_getfontheight() - 1);
    TFT_setFont(DEFAULT_FONT, NULL);
}

static int radio_setup_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    static int pos = 0;
    switch (event) {
        case EV_ENTERED_MENU: pos = 0; setup_redraw(pos); break;
        case EV_FWD: pos++; if (pos >= RADIO_SETUP_N) pos = -1; setup_redraw(pos); break;
        case EV_BWD: pos--; if (pos < -1) pos = RADIO_SETUP_N - 1; setup_redraw(pos); break;
        case EV_SHORT_PRESS:
            if (pos == -1) return M_MORE;      // System affordance
            radio_stop_stream();               // pos 0 = Stop
            setup_redraw(pos);
            break;
        case EV_LONG_PRESS: return M_RADIO_LIVE;
        default: break;
    }
    return 0;
}

static void radio_register_pages(void *menusys)
{
    menusys_t *_ms = (menusys_t *)menusys;
    menusys_new_item(_ms, M_RADIO_LIVE);  menusys_item_set_default_cb(_ms, M_RADIO_LIVE, radio_live_handler);
    menusys_new_item(_ms, M_RADIO_SETUP); menusys_item_set_default_cb(_ms, M_RADIO_SETUP, radio_setup_handler);
}

static int radio_main_event(int event, void *ev_data)
{
    (void)ev_data;
    if (event == EV_ENTERED_MENU || event == EV_TIMER_REPEATING_SLOW) {
        int fh = TFT_getfontheight();
        _bg = TFT_BLACK; TFT_fillRect(0, fh + 12, _width, 24, _bg);
        _fg = state_col();
        char s[40];
        snprintf(s, sizeof(s), "Radio: %s", state_word());
        TFT_print(s, 6, fh + 16);
    }
    return 0;
}

extern const httpd_uri_t radio_web_uris[];

static const char *const radio_main_items[] = { "Live", "Setup" };
static const int radio_main_targets[] = { M_RADIO_LIVE, M_RADIO_SETUP };

const machine_ui_t radio_menu_ui = {
    .main_items = radio_main_items,
    .main_targets = radio_main_targets,
    .n_main = 2,
    .register_pages = radio_register_pages,
    .main_event = radio_main_event,
    .ambient = radio_ambient,
    .boot_target = M_RADIO_LIVE,
    .web_uris = radio_web_uris,
    .n_web_uris = 5,
};
