// knobstrip — see knobstrip.h
#include <string.h>
#include <stdio.h>
#include "esp_timer.h"
#include "tft.h"
#include "tftspi.h"
#include "menu_config.h"
#include "knobstrip.h"

#define LIT_US 1200000

void kstrip_reset(kstrip_t *st)
{
    memset(st, 0, sizeof(*st));
    for (int i = 0; i < KSTRIP_N; i++) { st->sig[i] = st->sig2[i] = ~0u; st->lastv[i] = st->lastv2[i] = -1.0f; }
}
void kstrip_two_rows(kstrip_t *st, bool on) { st->two = on; }

#define ROW1_H 27          // the knob row when the CV row is under it
void kstrip_draw_cv(kstrip_t *st, int y, const kstrip_cv_t cells[KSTRIP_N], color_t accent)
{
    const int cw = _width / KSTRIP_N;
    int64_t now = esp_timer_get_time();
    Font keep = cfont;
    color_t kfg = _fg, kbg = _bg;
    y += ROW1_H;
    for (int i = 0; i < KSTRIP_N; i++) {
        const kstrip_cv_t *c = &cells[i];
        if (st->lastv2[i] >= 0.0f && (c->v01 - st->lastv2[i] > 0.01f || st->lastv2[i] - c->v01 > 0.01f)) st->touch2_us[i] = now;
        st->lastv2[i] = c->v01;
        const bool lit = st->touch2_us[i] && now - st->touch2_us[i] < LIT_US;
        unsigned h = 2166136261u;
        for (const char *p = c->label; *p; p++) h = (h ^ (unsigned char)*p) * 16777619u;
        for (const char *p = c->val; *p; p++)   h = (h ^ (unsigned char)*p) * 16777619u;
        h = (h ^ (unsigned)(c->v01 * 72.0f) ^ (lit ? 4096u : 0u)) * 16777619u;
        if (h == st->sig2[i]) continue;
        st->sig2[i] = h;
        const int x = i * cw;
        TFT_fillRect(x, y, cw, KSTRIP_H - ROW1_H, TFT_BLACK);
        char name[8]; snprintf(name, sizeof(name), "CV%d", i + 1);
        const bool used = c->label[0] != 0;
        TFT_setFont(DEF_SMALL_FONT, NULL);
        _bg = TFT_BLACK;
        _fg = lit ? TFT_WHITE : used ? (color_t){120, 124, 136} : (color_t){70, 72, 82};
        TFT_print((char *)(used ? c->label : name), x + 4, y + 2);
        _fg = lit ? accent : used ? (color_t){185, 188, 198} : (color_t){95, 98, 108};
        TFT_print((char *)c->val, x + cw - 5 - TFT_getStringWidth((char *)c->val), y + 2);
        const int bx = x + 4, bw = cw - 8;
        float v = c->v01 < 0 ? 0 : c->v01 > 1 ? 1 : c->v01;
        const int fw = (int)(v * (float)bw + 0.5f);
        const color_t dim = { (uint8_t)(accent.r * 4 / 9), (uint8_t)(accent.g * 4 / 9), (uint8_t)(accent.b * 4 / 9) };
        TFT_fillRect(bx, y + 11, bw, 2, (color_t){30, 31, 36});
        if (fw > 0) TFT_fillRect(bx, y + 11, fw, 2, lit ? accent : dim);
    }
    cfont = keep; _fg = kfg; _bg = kbg;
}

static unsigned cell_sig(const kstrip_cell_t *c, bool lit)
{
    unsigned h = 2166136261u;
    for (const char *p = c->label; *p; p++) h = (h ^ (unsigned char)*p) * 16777619u;
    for (const char *p = c->val; *p; p++)   h = (h ^ (unsigned char)*p) * 16777619u;
    h = (h ^ (unsigned)(c->v01 * 200.0f)) * 16777619u;
    h = (h ^ (c->live ? 1000u : (unsigned)(c->knob01 * 70.0f))) * 16777619u;
    h = (h ^ (c->has_mod ? 1u + (unsigned)(c->mod01 * 36.0f) : 0u)) * 16777619u;      // (two pixels a step: a slow drift repaints a few times a second at most)
    return (h ^ (lit ? 1u : 0u)) * 16777619u;
}

void kstrip_draw(kstrip_t *st, int y, const kstrip_cell_t cells[KSTRIP_N], color_t accent)
{
    const int cw = _width / KSTRIP_N;
    int64_t now = esp_timer_get_time();
    Font keep = cfont;
    color_t kfg = _fg, kbg = _bg;
    for (int i = 0; i < KSTRIP_N; i++) {
        const kstrip_cell_t *c = &cells[i];
        if (st->lastv[i] >= 0.0f && c->label[0] && (c->v01 - st->lastv[i] > 0.004f || st->lastv[i] - c->v01 > 0.004f))
            st->touch_us[i] = now;
        st->lastv[i] = c->label[0] ? c->v01 : -1.0f;
        bool lit = st->touch_us[i] && now - st->touch_us[i] < LIT_US;
        unsigned sig = cell_sig(c, lit);
        if (sig == st->sig[i]) continue;
        st->sig[i] = sig;
        int x = i * cw;
        TFT_fillRect(x, y, cw, st->two ? ROW1_H : KSTRIP_H, TFT_BLACK);
        // (a thin rule sat along the top of each cell until 12-20: Arlo, not needed under a button line)
        if (!c->label[0]) continue;
        TFT_setFont(DEF_SMALL_FONT, NULL);
        _bg = TFT_BLACK;
        _fg = lit ? TFT_WHITE : (color_t){150, 154, 165};
        const int ty = y + (st->two ? 2 : 5);
        TFT_print((char *)c->label, x + 4, ty);
        _fg = lit ? accent : TFT_WHITE;
        TFT_print((char *)c->val, x + cw - 5 - TFT_getStringWidth((char *)c->val), ty);
        int bx = x + 4, bw = cw - 8, by = y + (st->two ? 14 : 22), bh = st->two ? 7 : 9;
        const int over = st->two ? 2 : 3;
        float v = c->v01 < 0 ? 0 : c->v01 > 1 ? 1 : c->v01;
        int fw = (int)(v * (float)bw + 0.5f);
        color_t dim = { (uint8_t)(accent.r * 5 / 9), (uint8_t)(accent.g * 5 / 9), (uint8_t)(accent.b * 5 / 9) };
        TFT_fillRect(bx, by, bw, bh, (color_t){34, 35, 40});
        if (fw > 0) TFT_fillRect(bx, by, fw, bh, lit ? accent : dim);
        if (c->has_mod) {                                 // where the parameter is being moved to, from where the knob left it
            float m = c->mod01 < 0 ? 0 : c->mod01 > 1 ? 1 : c->mod01;
            int mx = (int)(m * (float)bw + 0.5f), x0 = mx < fw ? mx : fw, x1 = mx < fw ? fw : mx;
            if (x1 > x0) TFT_fillRect(bx + x0, by + bh + (st->two ? 1 : 2), x1 - x0, 2, TFT_WHITE);
        }
        if (!c->live) {                                   // where the knob is, until it catches
            float k = c->knob01 < 0 ? 0 : c->knob01 > 1 ? 1 : c->knob01;
            int kx = bx + (int)(k * (float)(bw - 2) + 0.5f);
            TFT_fillRect(kx, by - over, 2, bh + over * 2, TFT_WHITE);
        }
    }
    cfont = keep; _fg = kfg; _bg = kbg;
}
