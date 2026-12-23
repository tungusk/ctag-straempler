// knobstrip — see knobstrip.h
#include <string.h>
#include <stdio.h>
#include "esp_timer.h"
#include "tft.h"
#include "tftspi.h"
#include "menu_config.h"
#include "knobstrip.h"

#define LIT_US 1200000
unsigned kstrip_paint_seq;

void kstrip_reset(kstrip_t *st)
{
    memset(st, 0, sizeof(*st));
    for (int i = 0; i < KSTRIP_N; i++) { st->sig[i] = ~0u; st->lastv[i] = -1.0f; }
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

bool kstrip_draw(kstrip_t *st, int y, const kstrip_cell_t cells[KSTRIP_N], color_t accent)
{
    bool any = false;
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
        st->sig[i] = sig; any = true;
        int x = i * cw;
        TFT_fillRect(x, y, cw, KSTRIP_H, TFT_BLACK);
        // (a thin rule sat along the top of each cell until 12-20: Arlo, not needed under a button line)
        if (!c->label[0]) continue;
        TFT_setFont(DEF_SMALL_FONT, NULL);
        _bg = TFT_BLACK;
        _fg = lit ? TFT_WHITE : (color_t){150, 154, 165};
        TFT_print((char *)c->label, x + 4, y + 5);
        _fg = lit ? accent : TFT_WHITE;
        TFT_print((char *)c->val, x + cw - 5 - TFT_getStringWidth((char *)c->val), y + 5);
        int bx = x + 4, bw = cw - 8, by = y + 22, bh = 9;
        float v = c->v01 < 0 ? 0 : c->v01 > 1 ? 1 : c->v01;
        int fw = (int)(v * (float)bw + 0.5f);
        color_t dim = { (uint8_t)(accent.r * 5 / 9), (uint8_t)(accent.g * 5 / 9), (uint8_t)(accent.b * 5 / 9) };
        TFT_fillRect(bx, by, bw, bh, (color_t){34, 35, 40});
        if (fw > 0) TFT_fillRect(bx, by, fw, bh, lit ? accent : dim);
        if (c->has_mod) {                                 // where the parameter is being moved to, from where the knob left it
            float m = c->mod01 < 0 ? 0 : c->mod01 > 1 ? 1 : c->mod01;
            int mx = (int)(m * (float)bw + 0.5f), x0 = mx < fw ? mx : fw, x1 = mx < fw ? fw : mx;
            if (x1 > x0) TFT_fillRect(bx + x0, by + bh + 2, x1 - x0, 2, TFT_WHITE);
        }
        if (!c->live) {                                   // where the knob is, until it catches
            float k = c->knob01 < 0 ? 0 : c->knob01 > 1 ? 1 : c->knob01;
            int kx = bx + (int)(k * (float)(bw - 2) + 0.5f);
            TFT_fillRect(kx, by - 3, 2, bh + 6, TFT_WHITE);
        }
    }
    if (any) kstrip_paint_seq++;
    cfont = keep; _fg = kfg; _bg = kbg;
    return any;
}
