// THE PANEL, FROM THE BOOTLOADER (Strämpler, 12-23). The backlight is wired on and an ILI9341 that has not been
// woken shows white, so until now the screen was white from power-on until the application's own display init,
// seconds later (image check, PSRAM test, start-up). Here the panel is woken and its memory filled with black
// within the first half second, by bit-banging the SPI pins: the bootloader has no SPI driver, and all of it is
// plain GPIO writes and ROM delays.
//
//   panel_early_a()  first thing, before bootloader_init: the magic and the pins, nothing sent
//   panel_early_b()  after bootloader_init (the CPU is at 80 MHz by then): 120 ms for the panel's power-on, reset,
//                    sleep out, the registers, a black fill, display on
//
// Only after a POWER-ON reset. On any other reset the panel is still showing what the application left (the red
// wave of a restart) and is not touched. Either way RTC_CNTL_STORE0 is set to PANEL_MAGIC, which tells the
// application (ui.c displayWake -> tft_fast_init) not to software-reset the panel again: that reset is a white
// flash of its own. An application that does not know the magic just does what it always did.
//
// This file is the only change to the IDF v4.3 bootloader component copied here (plus two calls in
// bootloader_start.c and its name in CMakeLists.txt). The bootloader is NOT updated over the network: it is
// flashed by cable (0x1000), and units with the stock bootloader simply keep the white screen.
#include <stdint.h>
#include <stdbool.h>
#include "soc/soc.h"
#include "soc/gpio_reg.h"
#include "soc/gpio_sig_map.h"
#include "soc/rtc_cntl_reg.h"
#include "esp_rom_gpio.h"
#include "esp_rom_sys.h"
#include "esp32/rom/rtc.h"

#define P_CS    5
#define P_SCK   18
#define P_MOSI  23
#define P_DC    26
#define PANEL_MAGIC 0x57A7E001u

#define HI(p) REG_WRITE(GPIO_OUT_W1TS_REG, 1u << (p))
#define LO(p) REG_WRITE(GPIO_OUT_W1TC_REG, 1u << (p))

// (no statics: panel_early_a runs before the bootloader clears its bss)
static bool cold(void) { return rtc_get_reset_reason(0) == POWERON_RESET; }

static void out8(uint8_t v)
{
    for (int i = 0; i < 8; i++, v <<= 1) {
        if (v & 0x80) HI(P_MOSI); else LO(P_MOSI);
        HI(P_SCK); HI(P_SCK);                 // (twice: the clock's high time is 40 ns at least)
        LO(P_SCK);
    }
}
static void cmd(uint8_t c, const uint8_t *d, int n)
{
    LO(P_DC); LO(P_CS);
    out8(c);
    HI(P_DC);
    for (int i = 0; i < n; i++) out8(d[i]);
    HI(P_CS);
}

void panel_early_a(void)
{
    REG_WRITE(RTC_CNTL_STORE0_REG, PANEL_MAGIC);
    if (!cold()) return;
    static const uint8_t pins[] = { P_CS, P_SCK, P_MOSI, P_DC };
    for (int i = 0; i < 4; i++) {
        esp_rom_gpio_pad_select_gpio(pins[i]);
        REG_WRITE(GPIO_FUNC0_OUT_SEL_CFG_REG + pins[i] * 4, SIG_GPIO_OUT_IDX);
    }
    HI(P_CS); LO(P_SCK); LO(P_MOSI); HI(P_DC);
    REG_WRITE(GPIO_ENABLE_W1TS_REG, (1u << P_CS) | (1u << P_SCK) | (1u << P_MOSI) | (1u << P_DC));
    // Nothing is SENT yet. The first version reset the panel here, 10 ms after power-on, and on a real power-on
    // (not a reset with the supply already up) the panel was not ready: it stayed white, and the application,
    // told it was awake, never reset it. The panel gets its full 120 ms first (panel_early_b), and the
    // application now reads the panel's state back before it believes the magic (tftspi.c TFT_display_init).
}

void panel_early_b(void)
{
    if (!cold()) return;
    esp_rom_delay_us(120000);                 // the panel's own power-on time, counted from here to be sure
    cmd(0x01, 0, 0);                          // software reset
    esp_rom_delay_us(10000);                  // (5 ms before the next command)
    cmd(0x11, 0, 0);                          // sleep out; its 120 ms pass during the fill
    esp_rom_delay_us(10000);
    // the application's own register list (tftspi.h ILI9341_init), so the black is the black it will show
    static const uint8_t init[] = {
        0xCB, 5, 0x39, 0x2C, 0x00, 0x34, 0x02,
        0xCF, 3, 0x00, 0xC1, 0x30,
        0xEF, 3, 0x03, 0x80, 0x02,
        0xE8, 3, 0x85, 0x00, 0x78,
        0xEA, 2, 0x00, 0x00,
        0xED, 4, 0x64, 0x03, 0x12, 0x81,
        0xF7, 1, 0x20,
        0xC0, 1, 0x23,
        0xC1, 1, 0x10,
        0xC5, 2, 0x3E, 0x28,
        0xC7, 1, 0x86,
        0x36, 1, 0x48,
        0x3A, 1, 0x55,                        // 16 bits a pixel for the fill below (the application sets its 18)
        0x20, 0,
        0xB1, 2, 0x00, 0x18,
        0xB6, 4, 0x08, 0x82, 0x27, 0x00,
        0x2A, 4, 0x00, 0x00, 0x00, 0xEF,      // columns 0..239
        0x2B, 4, 0x00, 0x00, 0x01, 0x3F,      // rows 0..319
        0xFF
    };
    for (const uint8_t *p = init; *p != 0xFF; p += 2 + p[1]) cmd(p[0], p + 2, p[1]);
    // black: memory write, then 240*320 pixels of zeros, which is the clock alone with the data line low
    LO(P_DC); LO(P_CS);
    out8(0x2C);
    HI(P_DC); LO(P_MOSI);
    for (uint32_t i = 0; i < 240u * 320u * 16u; i++) { HI(P_SCK); HI(P_SCK); LO(P_SCK); }
    HI(P_CS);
    esp_rom_delay_us(20000);
    cmd(0x29, 0, 0);                          // display on: black
}
