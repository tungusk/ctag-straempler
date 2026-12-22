#include <string.h>
#include "esp_heap_caps.h"
#include "tftspi.h"
#include "scope.h"

#define SC_MAX 12          // columns a call at most (more have arrived: the oldest are skipped)
#define SC_GAP 3           // blank columns ahead of the sweep

void scope_reset(scope_view_t *v)
{
    v->r = 0; v->col = 0; v->pk = 0; v->fresh = true;
    if (v->gain < 1) v->gain = 4;
}

bool scope_draw(scope_view_t *v, const scope_tap_t *t, int x, int y, int w, int h, color_t fg, color_t dim)
{
    const int cols = w / SCOPE_CW, cy = h / 2;
    if (cols < SC_MAX + SC_GAP + 1 || h < 8) return true;
    if (v->fresh) {
        TFT_fillRect(x, y, w, h, (color_t){0, 0, 0});
        TFT_fillRect(x, y + cy, w, 1, dim);
        v->fresh = false; v->col = 0; v->r = t->w; v->pk = 0;
        if (v->gain < 1) v->gain = 4;
        return true;
    }
    uint32_t n = t->w - v->r;
    if (n == 0) return true;
    if (n > SC_MAX) { v->r += n - SC_MAX; n = SC_MAX; }
    if (v->col + (int)n > cols) n = (uint32_t)(cols - v->col);          // up to the right edge now, the rest next tick
    const int bw = ((int)n + SC_GAP) * SCOPE_CW;
    const int wpx = (v->col * SCOPE_CW + bw > w) ? w - v->col * SCOPE_CW : bw; // the gap does not wrap: it is cut at the edge
    color_t *buf = heap_caps_malloc((size_t)wpx * h * sizeof(color_t), MALLOC_CAP_DMA);
    if (!buf) return false;
    const color_t black = {0, 0, 0};
    for (int i = 0; i < wpx * h; i++) buf[i] = black;
    for (int c = 0; c < wpx; c++) buf[cy * wpx + c] = dim;
    for (uint32_t k = 0; k < n; k++) {
        const uint32_t i = (v->r + k) & (SCOPE_N - 1);
        int lo = t->mn[i], hi = t->mx[i];
        const int a = -lo > hi ? -lo : hi;
        if (a > v->pk) v->pk = (int8_t)(a > 127 ? 127 : a);
        int y0 = cy - hi * v->gain * cy / 128, y1 = cy - lo * v->gain * cy / 128;      // (up is positive)
        if (y0 < 0) y0 = 0;
        if (y1 > h - 1) y1 = h - 1;
        if (y1 < y0) y1 = y0;
        for (int yy = y0; yy <= y1; yy++)
            for (int p = 0; p < SCOPE_CW; p++) buf[yy * wpx + (int)k * SCOPE_CW + p] = fg;
    }
    if (disp_select() == ESP_OK) {
        send_data(x + v->col * SCOPE_CW, y, x + v->col * SCOPE_CW + wpx - 1, y + h - 1, (uint32_t)(wpx * h), buf);
        disp_deselect();
    }
    free(buf);
    v->r += n; v->col += (int)n;
    if (v->col >= cols) {
        // a sweep is done: fit the height to what it saw (a step of two at a time, between x1 and x16)
        const int top = v->pk * v->gain;
        if (top > 120 && v->gain > 1) v->gain >>= 1;
        else if (top < 44 && v->gain < 16) v->gain <<= 1;
        v->col = 0; v->pk = 0;
    }
    return true;
}
