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
    h = (h ^ (c->live ? 1000u : 0u)) * 16777619u;      // (no bar to follow the parameter, the knob or a CV any more: text and catch only)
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
        // The VALUE on top, its NAME under it in small capitals (Arlo 12-23, from Tape:
        // "put the values above the assignments"). A value whose knob has not caught yet is dim, as on Tape.
        _bg = TFT_BLACK;
        TFT_setFont(DEFAULT_FONT, NULL);
        if (TFT_getStringWidth((char *)c->val) > cw - 6) TFT_setFont(DEF_SMALL_FONT, NULL);
        _fg = lit ? accent : c->live ? (color_t){225, 228, 236} : (color_t){120, 124, 138};
        TFT_print((char *)c->val, x + 4, y + 9 + (17 - TFT_getfontheight()) / 2);
        char up[sizeof(c->label)]; int n = 0;
        for (; c->label[n]; n++) up[n] = (c->label[n] >= 'a' && c->label[n] <= 'z') ? c->label[n] - 32 : c->label[n];
        up[n] = 0;
        TFT_setFont(DEF_SMALL_FONT, NULL);
        _fg = lit ? TFT_WHITE : (color_t){110, 114, 130};
        TFT_print(up, x + 4, y + 29);
        // No bar since 12-23 (Arlo: "drop the bars"): the dim value is what says a knob has not caught yet.
    }
    if (any) kstrip_paint_seq++;
    cfont = keep; _fg = kfg; _bg = kbg;
    return any;
}
