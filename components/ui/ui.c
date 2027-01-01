#include <stdio.h>
#include "bootscreen.h"
#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"
#include "esp32/rom/rtc.h"
#include <math.h>
#include "storage.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "strampler_version.h"
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include <time.h>
#include <sys/time.h>
#include "ui.h"
#include "ui_events.h"
#include "storage.h"
#include "gpio.h"
#include "pin_defs.h"
#include "tft.h"
#include "disp_lock.h"
#include "menu.h"
#include "menu_config.h"
#include "clock.h"          // core clock settings at boot
#include "beatlisten.h"
#include "sample_ram.h"
#include "freesound.h"
#include "mp3.h"
#include "wifi.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"     // redraw timing (ui_tft_stat)
#include "c_timeutils.h"
#include "timer_utils.h"
#include "audio.h"
#include "rest-api.h"
#include "cJSON.h"
#include "esp_heap_caps.h"

#define SPI_BUS TFT_HSPI_HOST

static TaskHandle_t *ui_task;
static xQueueHandle ui_ev_queue = NULL;
static xQueueHandle ui_param_queue_v1 = NULL;
static xQueueHandle ui_param_queue_v0 = NULL;
static xQueueHandle effect_param_queue = NULL;
static xQueueHandle pbs_state_queue_v0 = NULL;
static xQueueHandle pbs_state_queue_v1 = NULL;
static xQueueHandle mode_queue_v0 = NULL;
static xQueueHandle mode_queue_v1 = NULL;
static xQueueHandle matrix_event_queue = NULL;

xQueueHandle uiGetEventQueue(void){ return ui_ev_queue; }

// ---- Display redraw timing (redraw-speed work, 2026-09-09) -----------------
// Every draw funnels through menuProcessEvent inside ui_ev_loop, so timing the
// event there measures the whole repaint: PSRAM shadow mirror + SPI wire.
// Timer ticks (300 ms fast / 1000 ms slow) are tracked separately from
// user-driven events (a machine switch is a full repaint; a tick is the
// per-machine live update, the thing that makes the screen feel choppy).
// Read via /sysinfo "tft"; cleared with /sysinfo?tftclear=1.
static uint32_t s_tft_ev_us, s_tft_worst_us, s_tft_tick_us, s_tft_tick_worst_us;
static uint32_t s_tft_events;
static uint64_t s_tft_total_us;
static int      s_tft_worst_ev = 0;

// which: 0 last non-tick event us, 1 worst us (any), 2 last tick us,
//        3 worst tick us, 4 events counted, 5 average us, 6 event id of the worst
uint32_t ui_tft_stat(int which)
{
    switch (which) {
        case 0: return s_tft_ev_us;
        case 1: return s_tft_worst_us;
        case 2: return s_tft_tick_us;
        case 3: return s_tft_tick_worst_us;
        case 4: return s_tft_events;
        case 5: return s_tft_events ? (uint32_t)(s_tft_total_us / s_tft_events) : 0;
        case 6: return (uint32_t)s_tft_worst_ev;
        default: return 0;
    }
}

static void otaValidateTick(void);

void ui_tft_stats_clear(void)
{
    s_tft_ev_us = s_tft_worst_us = s_tft_tick_us = s_tft_tick_worst_us = 0;
    s_tft_events = 0; s_tft_total_us = 0; s_tft_worst_ev = 0;
}

static inline void tft_stat_note(int ev, uint32_t dt)
{
    if (ev == EV_TIMER_REPEATING_FAST || ev == EV_TIMER_REPEATING_SLOW) {
        s_tft_tick_us = dt;
        if (dt > s_tft_tick_worst_us) s_tft_tick_worst_us = dt;
    } else {
        s_tft_ev_us = dt;
    }
    if (dt > s_tft_worst_us) { s_tft_worst_us = dt; s_tft_worst_ev = ev; }
    s_tft_total_us += dt;
    s_tft_events++;
}

// Display SPI write clock. TFT_CLOCK_DEFAULT_MHZ is what a unit runs with no
// settings.tftclk key on the card (see configDisplay for why it is 40, not the
// library's 26).
#define TFT_CLOCK_DEFAULT_MHZ 40

// Live setter. settings.tftclk (MHz) is read at boot in configDisplay; POST
// /settings applies it here under the display lock so it never lands
// mid-transaction. Returns the clock actually set (Hz), 0 if refused.
uint32_t ui_tft_set_clock_hz(uint32_t hz)
{
    if (hz < 8000000 || hz > 80000000) return 0;
    disp_lock_take();
    uint32_t got = spi_lobo_set_speed(disp_spi, hz);
    disp_lock_give();
    return got;
}

static void ui_ev_loop(void* pvParams)
{
    ui_handler_param_t *params = pvParams;
    xQueueHandle ui_evt_queue = params->ui_evt_queue;
    ui_ev_ts_t ev;
    struct timeval lastBtnEv;
    uint32_t last = 0;  

    gettimeofday(&lastBtnEv, NULL);

    for(;;) {
        if(xQueueReceive(ui_evt_queue, &ev, portMAX_DELAY)) {

            static ui_ev_t btn_state = EV_NONE, btn_serviced = 0;
            // Every draw funnels through menuProcessEvent below; hold the display
            // bus for the whole event so a /screenshot readback can't interleave
            // SPI transactions with a draw (released between events — a capture
            // waits at most one event).
            disp_lock_take();
            int64_t t_draw0 = esp_timer_get_time();
            switch(ev.event){
                case EV_ENC1_FWD:
                    menuProcessEvent(EV_FWD, NULL);
                    break;
                case EV_ENC1_BWD:
                    menuProcessEvent(EV_BWD, NULL);
                    break;
                case EV_ENC1_BT_DWN:
                    last = timeval_durationBeforeNow(&lastBtnEv);
                    //ESP_LOGI("UI", "DOWN %u", last);
                    if(last < 120 || btn_state == EV_ENC1_BT_DWN) break;
                    gettimeofday(&lastBtnEv, NULL);
                    btn_state = EV_ENC1_BT_DWN;
                    btn_serviced = 0;
                    setTimerSingleShot(500, ui_ev_queue);
                    break;
                case EV_ENC1_BT_UP:
                    last = timeval_durationBeforeNow(&lastBtnEv);
                    //ESP_LOGI("UI", "UP %u", last);
                    if(last < 20 || btn_state == EV_ENC1_BT_UP) break;
                    gettimeofday(&lastBtnEv, NULL);
                    btn_state = EV_ENC1_BT_UP;
                    if(!btn_serviced){
                        btn_serviced = 1;
                        // Fall back to duration at release: if the 500 ms one-shot
                        // timer was delayed (its service task is low priority and
                        // can be starved by WiFi), a genuine hold would otherwise
                        // be mis-serviced as a short press. Measure the real hold.
                        if(last >= 500) menuProcessEvent(EV_LONG_PRESS, NULL);
                        else            menuProcessEvent(EV_SHORT_PRESS, NULL);
                    }
                    break;
                case EV_TIMER_ONE_SHOT:
                    // ESP_LOGI("UI", "TIMER ONE SHOT, serviced: %d", btn_serviced);
                    if(!btn_serviced){
                        btn_serviced = 1;
                        menuProcessEvent(EV_LONG_PRESS, NULL);
                    }
                    menuProcessEvent(EV_TIMER_COMPLETE, NULL);
                    break;
                default:
                    menuProcessEvent(ev.event, ev.event_data);
                    break;
            }
            tft_stat_note(ev.event, (uint32_t)(esp_timer_get_time() - t_draw0));
            disp_lock_give();
            if (ev.event == EV_TIMER_REPEATING_SLOW) otaValidateTick();   // confirm a new image, on this task's stack
        }
    }
    vTaskDelete(NULL);
}


// THE PANEL IS WOKEN FIRST THING (Arlo 12-23). Its backlight is hard-wired on, and an ILI9341 that has not been
// initialised shows white: the card mount and the boot reserves used to run before this, all of it on a white
// screen. The init ends in a black fill. What needs the card (the SPI clock setting, the boot screen) is in
// configDisplay, after the mount. White before app_main (the bootloader, the PSRAM test) cannot be reached from here.
static spi_lobo_device_handle_t s_disp_spi_early;
// THE WAIT MARK: the wave-shaped LED window between the two buttons, in red, in the middle of a black screen
// (Arlo 12-23: the screen went blank across a restart). The shape is the panel's own: rasterised from the F.Mask
// layer of strampler_panel_v2_3.kicad_pcb (7.53 x 2.79 mm) to 88 x 33, one bit a pixel, MSB left. Shown just
// before the firmware restarts itself and again the moment the panel wakes, so it is up until the boot screen
// replaces it. No font or setting is needed to draw it.
#define WAITMARK_W 88
#define WAITMARK_H 33
static const uint8_t WAITMARK[WAITMARK_H][WAITMARK_W / 8] = {
    { 0x00, 0x00, 0x3e, 0x00, 0x00, 0x7e, 0x00, 0x00, 0x7c, 0x00, 0x00 },
    { 0x00, 0x00, 0xff, 0x80, 0x00, 0xff, 0x00, 0x01, 0xff, 0x00, 0x00 },
    { 0x00, 0x01, 0xff, 0xc0, 0x01, 0xff, 0x80, 0x03, 0xff, 0x80, 0x00 },
    { 0x00, 0x03, 0xff, 0xe0, 0x03, 0xff, 0xc0, 0x07, 0xff, 0xc0, 0x00 },
    { 0x00, 0x07, 0xff, 0xe0, 0x03, 0xff, 0xc0, 0x07, 0xff, 0xe0, 0x00 },
    { 0x00, 0x07, 0xff, 0xe0, 0x07, 0xff, 0xe0, 0x0f, 0xff, 0xe0, 0x00 },
    { 0x00, 0x0f, 0xf7, 0xf0, 0x07, 0xff, 0xe0, 0x0f, 0xef, 0xf0, 0x00 },
    { 0x00, 0x0f, 0xe3, 0xf0, 0x0f, 0xe7, 0xf0, 0x0f, 0xc7, 0xf0, 0x00 },
    { 0x00, 0x0f, 0xc3, 0xf0, 0x0f, 0xe7, 0xf0, 0x1f, 0xc3, 0xf0, 0x00 },
    { 0x00, 0x0f, 0xc3, 0xf8, 0x0f, 0xc3, 0xf0, 0x1f, 0xc3, 0xf0, 0x00 },
    { 0x00, 0x0f, 0xc1, 0xf8, 0x0f, 0xc3, 0xf0, 0x1f, 0x83, 0xf0, 0x00 },
    { 0x00, 0x1f, 0xc1, 0xf8, 0x0f, 0xc3, 0xf0, 0x1f, 0x83, 0xf8, 0x00 },
    { 0x00, 0x1f, 0xc1, 0xf8, 0x1f, 0xc3, 0xf8, 0x1f, 0x83, 0xf8, 0x00 },
    { 0x00, 0x1f, 0x81, 0xf8, 0x1f, 0xc3, 0xf8, 0x1f, 0x81, 0xf8, 0x00 },
    { 0x00, 0x3f, 0x81, 0xf8, 0x1f, 0x81, 0xf8, 0x1f, 0x81, 0xfc, 0x00 },
    { 0x7f, 0xff, 0x81, 0xf8, 0x1f, 0x81, 0xf8, 0x3f, 0x81, 0xff, 0xfe },
    { 0xff, 0xff, 0x01, 0xfc, 0x1f, 0x81, 0xf8, 0x3f, 0x80, 0xff, 0xff },
    { 0xff, 0xff, 0x01, 0xfc, 0x1f, 0x81, 0xf8, 0x3f, 0x80, 0xff, 0xff },
    { 0xff, 0xfe, 0x00, 0xfc, 0x1f, 0x81, 0xf8, 0x3f, 0x00, 0x7f, 0xff },
    { 0xff, 0xfc, 0x00, 0xfc, 0x1f, 0x81, 0xf8, 0x3f, 0x00, 0x3f, 0xff },
    { 0x7f, 0xf0, 0x00, 0xfc, 0x1f, 0x81, 0xf8, 0x3f, 0x00, 0x0f, 0xfe },
    { 0x00, 0x00, 0x00, 0xfc, 0x3f, 0x81, 0xfc, 0x3f, 0x00, 0x00, 0x00 },
    { 0x00, 0x00, 0x00, 0xfc, 0x3f, 0x81, 0xfc, 0x3f, 0x00, 0x00, 0x00 },
    { 0x00, 0x00, 0x00, 0xfe, 0x3f, 0x00, 0xfc, 0x7f, 0x00, 0x00, 0x00 },
    { 0x00, 0x00, 0x00, 0xfe, 0x3f, 0x00, 0xfc, 0x7f, 0x00, 0x00, 0x00 },
    { 0x00, 0x00, 0x00, 0x7e, 0x7f, 0x00, 0xfe, 0x7e, 0x00, 0x00, 0x00 },
    { 0x00, 0x00, 0x00, 0x7f, 0x7f, 0x00, 0xfe, 0xfe, 0x00, 0x00, 0x00 },
    { 0x00, 0x00, 0x00, 0x7f, 0xfe, 0x00, 0x7f, 0xfe, 0x00, 0x00, 0x00 },
    { 0x00, 0x00, 0x00, 0x3f, 0xfe, 0x00, 0x7f, 0xfc, 0x00, 0x00, 0x00 },
    { 0x00, 0x00, 0x00, 0x3f, 0xfc, 0x00, 0x3f, 0xfc, 0x00, 0x00, 0x00 },
    { 0x00, 0x00, 0x00, 0x1f, 0xfc, 0x00, 0x3f, 0xf8, 0x00, 0x00, 0x00 },
    { 0x00, 0x00, 0x00, 0x0f, 0xf8, 0x00, 0x1f, 0xf0, 0x00, 0x00, 0x00 },
    { 0x00, 0x00, 0x00, 0x03, 0xe0, 0x00, 0x07, 0xc0, 0x00, 0x00, 0x00 },
};
// the wave alone, its top left at x0,y0 (the boot page draws it under the name)
void ui_wave_draw(int x0, int y0)
{
    const color_t c = {255, 0, 0};                                       // (235,40,40 at first: Arlo, more saturated)
    for (int y = 0; y < WAITMARK_H; y++) {
        int run = -1;                                                    // start of the run of set pixels being collected
        for (int x = 0; x <= WAITMARK_W; x++) {
            const bool on = x < WAITMARK_W && (WAITMARK[y][x >> 3] & (0x80 >> (x & 7)));
            if (on && run < 0) run = x;
            else if (!on && run >= 0) { TFT_fillRect(x0 + run, y0 + y, x - run, 1, c); run = -1; }
        }
    }
}
void ui_wait_mark(void)
{
    TFT_resetclipwin();
    TFT_fillScreen(TFT_BLACK);
    ui_wave_draw((_width - WAITMARK_W) / 2, (_height - WAITMARK_H) / 2);
}

// THE BOOT PAGE, IN TWO STEPS (12-23, Arlo: "can't we do it all in firmware font and have it appear right away"):
// the name, the wave, the version and the two lines that need no card are drawn the moment the panel wakes;
// the card and host lines are added once the card is mounted. The card's bootlogo.bmp no longer replaces it.
static void boot_page_early(void)
{
    esp_chip_info_t ci; esp_chip_info(&ci);
    char l0[44], l1[44];
    snprintf(l0, sizeof l0, "esp32-wrover rev %d, %d cores, %d MHz",
             ci.revision, ci.cores, CONFIG_ESP32_DEFAULT_CPU_FREQ_MHZ);
    snprintf(l1, sizeof l1, "psram %u KB, internal %u KB free",
             (unsigned)(heap_caps_get_total_size(MALLOC_CAP_SPIRAM) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
    const char *lines[] = { l0, l1 };
    TFT_resetclipwin();
    bootscreen_draw(STRAMPLER_FW_VERSION, lines, 2);
}

static void displayWake(void){
    esp_err_t ret;
    // set up TFT
    TFT_PinsInit();
    // ====  CONFIGURE SPI DEVICES(s)  ====================================================================================

    spi_lobo_device_handle_t spi;
    
    spi_lobo_bus_config_t buscfg={
        .miso_io_num=SPI_TFT_MISO_PIN,				// set SPI MISO pin
        .mosi_io_num=SPI_TFT_MOSI_PIN,				// set SPI MOSI pin
        .sclk_io_num=SPI_TFT_SCK_PIN,				// set SPI CLK pin
        .quadwp_io_num=-1,
        .quadhd_io_num=-1,
        .max_transfer_sz = 6*1024,
    };
    spi_lobo_device_interface_config_t devcfg={
        .clock_speed_hz=8000000,                // Initial clock out at 8 MHz
        .mode=0,                                // SPI mode 0
        .spics_io_num=-1,                       // we will use external CS pin
        .spics_ext_io_num=SPI_TFT_CS_PIN,           // external CS pin
        .flags=LB_SPI_DEVICE_HALFDUPLEX            // ALWAYS SET  to HALF DUPLEX MODE!! for display spi
              | LB_SPI_DEVICE_NO_DUMMY,            // writes at >=40 MHz through the GPIO matrix must not get the read-side dummy clock (reads stay <=10 MHz, see /tftread)
    };
    vTaskDelay(120 / portTICK_RATE_MS);        // (was 500: the panel's own power-up time is long past by now)
    // ==== Initialize the SPI bus and attach the LCD to the SPI bus ====

	ret=spi_lobo_bus_add_device(SPI_BUS, &buscfg, &devcfg, &spi);
    assert(ret==ESP_OK);
	printf("SPI: display device added to spi bus (%d)\r\n", SPI_BUS);
	disp_spi = spi;

	// ==== Test select/deselect ====
	ret = spi_lobo_device_select(spi, 1);
    assert(ret==ESP_OK);
	ret = spi_lobo_device_deselect(spi);
    assert(ret==ESP_OK);

	printf("SPI: attached display device, speed=%u\r\n", spi_lobo_get_speed(spi));
    printf("SPI: bus uses native pins: %s\r\n", spi_lobo_uses_native_pins(spi) ? "true" : "false");
    
    {   // set by our bootloader (components/bootloader panel_early.c): the panel is awake, do not reset it
        extern bool tft_fast_init;
        tft_fast_init = (REG_READ(RTC_CNTL_STORE0_REG) == 0x57A7E001u);
        REG_WRITE(RTC_CNTL_STORE0_REG, 0);
        extern bool tft_cold_boot;
        tft_cold_boot = (rtc_get_reset_reason(0) == POWERON_RESET);
        const bool told = tft_fast_init;
        printf("SPI: display init...\r\n");
        TFT_display_init();
        printf("SPI: panel %s\r\n", tft_fast_init ? "was awake, not reset" : told ? "did not confirm it was awake, full init" : "full init");
    }
    printf("OK\r\n");
    TFT_setRotation(LANDSCAPE_FLIP);       // (configDisplay sets it again with the rest; the hourglass needs it now)
    // ---- Detect maximum read speed ---- (before the page: its test line is painted over)
    max_rdclock = find_rd_speed();
    printf("SPI: Max rd speed = %u\r\n", max_rdclock);
    boot_page_early();
    s_disp_spi_early = spi;
}

void configDisplay(){
    spi_lobo_device_handle_t spi = s_disp_spi_early;
	
	// (the read-speed test and the rotation moved to displayWake, 12-23: the test draws a line across the middle
	// of the screen and TFT_setRotation clears it, and the boot page is already up by now)

    // ==== Set SPI clock used for display operations ====
    // settings.tftclk (MHz, per unit). WE default to 40, not the library's 26:
    // 40 is the usual ILI9341 overclock, ~27% quicker on a full repaint, and
    // bit-exact 25/25 here once the driver's dummy-clock bug was fixed (lib
    // LB_SPI_DEVICE_NO_DUMMY). Note the GPIO-matrix 40 MHz ceiling does NOT
    // apply: tftspi.c clocks every READ down to max_rdclock and restores this
    // write clock after. If a panel ever speckles or tears at 40, set 26 (or
    // any of 26/40/80 — the only real dividers) over POST /settings, and
    // prove a unit with GET /tftread?pattern=1 (needs SJ1 bridged).
    {
        int mhz = configGetIntSetting("tftclk", TFT_CLOCK_DEFAULT_MHZ);
        if (mhz < 8 || mhz > 80) mhz = TFT_CLOCK_DEFAULT_MHZ;
        spi_lobo_set_speed(spi, (uint32_t)mhz * 1000000u);
    }
    printf("SPI: Changed speed to %u\r\n", spi_lobo_get_speed(spi));
    TFT_setGammaCurve(DEFAULT_GAMMA_CURVE);
	// NOTE: tft_shadow_init() is NOT called at boot anymore — its 230 KB PSRAM
	// claim starved libxmp (tracker "FAIL: no memory"). The /screenshot handler
	// allocates it lazily on first use and kicks a redraw to fill it.
	TFT_setFont(DEFAULT_FONT, NULL);
    TFT_resetclipwin();
    _fg = TFT_CYAN;
    //TFT_print("Freesound Sampler", CENTER, CENTER); 
    {   // the boot page is up since the panel woke (boot_page_early): the two lines the card answers
        char l2[48], l3[44], card[16], host[32];
        if (sdStorageInfo(card, sizeof card)) snprintf(l2, sizeof l2, "card: %s", card);
        else                                  snprintf(l2, sizeof l2, "card: none");
        if (!configGetStringSetting("hostname", host, sizeof host) || !host[0]) strcpy(host, "ctag-modular");
        snprintf(l3, sizeof l3, "host: %s.local", host);
        const char *lines[] = { l2, l3 };
        bootscreen_more(lines, 2);
    }
    // No hold of its own any more (it was 3 s at power-on, 0.2 s after a flash): the boot screen now stays up
    // through the rest of start-up, until the machine's page is drawn (menu.c s_boot_hold), which is seconds.
    vTaskDelay(200 / portTICK_RATE_MS);
    
}

static void timerRepeatSlow(){
    ui_ev_ts_t ev;
    for(;;){
        //ESP_LOGI("", "Tick");
        ev.event = EV_TIMER_REPEATING_SLOW;
        xQueueSend(ui_ev_queue, &ev, portMAX_DELAY);
        vTaskDelay(1000 / portTICK_RATE_MS);
    }
    vTaskDelete(NULL);
}

static volatile int s_fast_ms = 300;
static volatile TickType_t s_fast_until = 0;
void ui_fast_tick_request(int ms)
{
    s_fast_ms = ms < 20 ? 20 : ms > 300 ? 300 : ms;
    s_fast_until = xTaskGetTickCount() + pdMS_TO_TICKS(600);
}

static void timerRepeatFast(){
    ui_ev_ts_t ev;
    for(;;){
        //ESP_LOGI("", "Tick");
        ev.event = EV_TIMER_REPEATING_FAST;
        // a quick tick that the UI has not caught up with is dropped, not queued:
        // the encoder shares this queue and must not wait behind stale frames
        int ms = ((int32_t)(s_fast_until - xTaskGetTickCount()) > 0) ? s_fast_ms : 300;
        if (ms >= 300) xQueueSend(ui_ev_queue, &ev, portMAX_DELAY);
        else if (uxQueueMessagesWaiting(ui_ev_queue) == 0) xQueueSend(ui_ev_queue, &ev, 0);
        vTaskDelay(ms / portTICK_RATE_MS);
    }
    vTaskDelete(NULL);
}

// OTA rollback: a freshly-pushed image boots PENDING_VERIFY. Mark it valid only
// once WiFi (the OTA lifeline) is up + a few seconds of stable runtime — so a
// bad image that crashes early or can't reach the network auto-reverts to the
// last good slot on the next reset instead of stranding the device with no OTA
// path. Requires CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE (bootloader-side).
//
// It has NO TASK OF ITS OWN (12-31). It used to wait in one, holding a 3 KB internal stack through the seconds in
// which the machine starts. On Groove that was the last of the internal RAM: on every first boot after an update
// the card could not read AUTOSAVE.JSN (sdmmc 0x101), WiFi and the web server failed allocations, and about one
// boot in three lwip dereferenced a semaphore it had not got and the unit panicked. It is counted on the UI
// task's one-second tick now, on that task's stack.
static int8_t s_ota_pending = -1;      // -1 not looked yet, 1 waiting to be confirmed, 0 nothing to do
static volatile bool s_ota_wifi_ready;  // initWifi has returned: isWiFiConnected asserts before that (no event group yet)
static void otaValidateTick(void){
    static uint8_t secs = 0, up = 0;
    if (!s_ota_wifi_ready) return;
    if (s_ota_pending < 0) {
        esp_ota_img_states_t st;
        s_ota_pending = (esp_ota_get_state_partition(esp_ota_get_running_partition(), &st) == ESP_OK
                         && st == ESP_OTA_IMG_PENDING_VERIFY);
    }
    if (!s_ota_pending) return;
    secs++;
    if (isWiFiConnected()) up++; else up = 0;
    if (up >= 5) {                                              // a few seconds of stable runtime with WiFi up
        if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK)
            ESP_LOGI("OTA", "image marked VALID (rollback cancelled)");
        s_ota_pending = 0;
    } else if (secs >= 45) {
        ESP_LOGW("OTA", "WiFi never came up -> image left unverified (rolls back on reset)");
        s_ota_pending = 0;
    }
}

// cJSON allocates EVERY node with malloc, and with CONFIG_SPIRAM_USE_CAPS_ALLOC
// malloc never reaches PSRAM: parsing the ~5 KB AUTOSAVE.JSN took tens of KB of
// the scarce internal heap, and during a machine switch it ran out partway
// ("parse failed ... error at <varies>"), so autosave skipped the save — the
// 09-16 bench logged it on most switches. PSRAM first, internal as the fallback.
// Nothing parses JSON from an ISR or with the flash cache off. free() releases
// either region, so callers freeing cJSON_Print output with free() stay correct.
static void *cjson_malloc(size_t n)
{
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : heap_caps_malloc(n, MALLOC_CAP_8BIT);
}

void initUI(){
    cJSON_Hooks hooks = { .malloc_fn = cjson_malloc, .free_fn = free };
    cJSON_InitHooks(&hooks);    // before anything parses (config reads start just below)
    ui_ev_queue = xQueueCreate(64, sizeof(ui_ev_ts_t));
    ui_handler_param_t *params = calloc(1, sizeof(ui_handler_param_t));
    params->ui_evt_queue = ui_ev_queue;
    params->user_data = NULL;

    displayWake();
    mountSDStorage();
    // PSRAM buffers that live for the whole boot, taken FIRST so they sit at the
    // bottom of the heap: allocated lazily (first /files call, first browse,
    // first listener enable) they landed between machine slabs and split
    // PSRAM, and Looper's 4th track or Deck's ring later failed (bench 09-30)
    sample_lists_reserve();
    rest_files_cache_reserve();
    beatlisten_reserve();
    configDisplay();
    // settings.encres = quadrature counts per detent: 2 = prototype encoder
    // (rests at both states; default), 4 = the EC11-class parts on new units
    // (rest at one state — they double-step at 2). AFTER mountSDStorage().
    initGPIO(ui_ev_queue, configGetIntSetting("encres", 2));
    gpioSetEncoderDirection(configGetIntSetting("encdir", 0)); // 1 = reversed lot
    // the CORE clock's global settings (clock.h): source (CLK_SRC_*; 3 = CV4),
    // pulses per beat, internal BPM, auto-fallback to INT when unlocked
    clock_core_set_src(configGetIntSetting("clk_src", 3));
    clock_core_set_ppb((float)configGetIntSetting("clk_ppq", 4));
    clock_core_set_int_bpm((float)configGetIntSetting("clk_bpm", 120));
    clock_core_set_auto(configGetIntSetting("clk_auto", 0) != 0);

    initAudio();
    initMenu(ui_ev_queue);

    //xTaskCreatePinnedToCore(ui_task, "ui_task", usStackDepth, params, 10, gpio_task, 1);
    disp_lock_init();   // guard the TFT/SPI bus before drawing goes multi-task (screenshot reader)
    xTaskCreatePinnedToCore(ui_ev_loop, "ui_ev_loop", 4096*2, params, 11, ui_task, 0);
    
    //initGPIO(ui_ev_queue, au_q);
    xTaskCreatePinnedToCore(timerRepeatSlow, "timerRepeatSlow", 2048, NULL, 10, NULL, 0);
    xTaskCreatePinnedToCore(timerRepeatFast, "timerRepeatFast", 2048, NULL, 10, NULL, 0);
    
    initWifi();
    s_ota_wifi_ready = true;                 // otaValidateTick may look at WiFi from here on
    audio_broadcast_set_enabled(configGetIntSetting("broadcast", 0));   // OFF by default (frees 12 KB internal for the tracker); AFTER initWifi. Toggle in System→Settings / web.
    freesoundInit(ui_ev_queue);
    initMP3Engine(ui_ev_queue);
    startRestAPI(ui_ev_queue);
}