#include <string.h>
#include "esp_heap_caps.h"
#include "tftspi.h"
#include "scope.h"
#include "disp_lock.h"

// TWO GUARDS THAT ARE SWITCHED OFF (12-24). Both were added while a pixel stood in the scope, before the cause was
// found and fixed in the display library (tftspi.c: one DMA descriptor a transfer, a settle before each). With
// that fix the scope made 100,000 transfers without one resend, and the guards only cost drawing time (a frame
// of Radio's scope took about 9 ms with them, 5 before). Set to 1 to have them back if pixels are left behind again:
//   SC_GUARD_ROW0   read back each block's first row as well as its trace row (a stale first pixel passes otherwise)
//   SC_GUARD_HEAL   the standing trace sends one whole band a frame, in turn, so nothing can stay over a second
// The read-back of the trace row itself stays on: it is cheap, and its counter (/sysinfo tft.vfy) is the gauge.
#define SC_GUARD_ROW0 0
#define SC_GUARD_HEAL 0

#define SC_MAX 12          // columns a call at most (more have arrived: the oldest are skipped)
#define SC_GAP 3           // blank columns ahead of the sweep

// Send a block, then read the start of its centre line back off the panel and send again if it is not what was
// sent. About one DMA transfer in a hundred reaches this panel with stale bytes ahead of it (12-15, cause not
// found), which shifts the block and rotates its colours: a blue trace shows as a yellow square (Arlo 12-22).
// The centre line is the row checked because it is never black, so a shifted block cannot pass for a good one.
// vr is the row of the block that is read back: one that is not all black (the centre line, or a row of the trace).
static void sc_send(int x, int y, int w, int h, color_t *buf, int vr)
{
    static int8_t s_rb = -1;              // -1 untried, 1 this panel reads back, 0 it does not
    for (int attempt = 0; attempt < 3; attempt++) {
        if (disp_select() != ESP_OK) return;
        send_data(x, y, x + w - 1, y + h - 1, (uint32_t)(w * h), buf);
        disp_deselect();
        if (s_rb == 0) return;
        enum { VN = 8 };
        uint8_t rd[VN * 3 + 1];
        if (w < VN) return;
        // TWO ROWS ARE READ (12-24): the row with the trace, and the block's FIRST row. A block that arrives one
        // whole pixel late can pass on the trace row (its columns are alike there) and still leave the stale
        // pixel at its first position: that was the pixel Arlo saw stand in the scope.
        bool same = true, lit = false;
        for (int pass = 0; pass < (SC_GUARD_ROW0 && vr ? 2 : 1) && same; pass++) {
            const int row = pass ? 0 : vr;
            if (read_data(x, y + row, x + VN - 1, y + row, VN, rd, 1) != ESP_OK) { s_rb = 0; return; }
            const color_t *b = buf + row * w;
            for (int i = 0; i < VN && same; i++) {
                same = !(((rd[1 + i * 3] ^ b[i].r) | (rd[2 + i * 3] ^ b[i].g) | (rd[3 + i * 3] ^ b[i].b)) & 0xFC);
                if (!pass && (b[i].r | b[i].g | b[i].b)) lit = true;
            }
        }
        if (s_rb < 0) {
            if (!lit) return;                  // (a black row proves nothing about a panel that may not answer)
            if (same) { s_rb = 1; return; }
            if (attempt == 2) s_rb = 0;
            continue;
        }
        disp_vfy_n++;
        if (same) return;
        disp_vfy_bad++;
    }
}

// THE SLICE BUFFER, allocated once and kept (1920 bytes, 12-24). Every transfer of either trace is drawn in it:
// a block asked for on every call found no memory while a recording ran, and large transfers arrive a pixel
// late far more often than small ones (scope_draw_stand has the numbers).
#define SC_SLICE_PX 640
static color_t *sc_slice(void)
{
    static color_t *s;
    if (!s) s = heap_caps_malloc(SC_SLICE_PX * sizeof(color_t), MALLOC_CAP_DMA);
    return s;
}

void scope_reset(scope_view_t *v)
{
    v->r = 0; v->col = 0; v->pk = 0; v->fresh = true;
    if (v->gain < 1) v->gain = 4;
}

bool scope_draw(scope_view_t *v, const scope_tap_t *t, int x, int y, int w, int h, color_t fg, color_t dim)
{
    const int cols = w / SCOPE_CW, cy = h / 2;
    if (cols < SC_MAX + SC_GAP + 1 || h < 8 || h > 255) return true;
    if (v->fixed) v->gain = 1;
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
    color_t *buf = sc_slice();
    if (!buf) return false;
    const color_t black = {0, 0, 0};
    uint8_t c0[SC_MAX], c1[SC_MAX];
    for (uint32_t k = 0; k < n; k++) {
        const uint32_t i = (v->r + k) & (SCOPE_N - 1);
        int lo = t->mn[i], hi = t->mx[i];
        const int a = -lo > hi ? -lo : hi;
        if (a > v->pk) v->pk = (int8_t)(a > 127 ? 127 : a);
        int y0 = cy - hi * v->gain * cy / 128, y1 = cy - lo * v->gain * cy / 128;      // (up is positive)
        if (y0 < 0) y0 = 0;
        if (y1 > h - 1) y1 = h - 1;
        if (y1 < y0) y1 = y0;
        c0[k] = (uint8_t)y0; c1[k] = (uint8_t)y1;
    }
    // in slices of a few rows (12-24, as the standing trace): the one with the centre line is read back on that
    // line, which is never black; the others on their first row
    const int rows = SC_SLICE_PX / wpx;
    for (int r0 = 0; r0 < h; r0 += rows) {
        const int m = h - r0 < rows ? h - r0 : rows;
        for (int i = 0; i < wpx * m; i++) buf[i] = black;
        if (cy >= r0 && cy < r0 + m) for (int c = 0; c < wpx; c++) buf[(cy - r0) * wpx + c] = dim;
        for (uint32_t k = 0; k < n; k++)
            for (int yy = c0[k] < r0 ? r0 : c0[k]; yy <= c1[k] && yy < r0 + m; yy++)
                for (int p = 0; p < SCOPE_CW; p++) buf[(yy - r0) * wpx + (int)k * SCOPE_CW + p] = fg;
        sc_send(x + v->col * SCOPE_CW, y + r0, wpx, m, buf, cy >= r0 && cy < r0 + m ? cy - r0 : 0);
    }
    v->r += n; v->col += (int)n;
    if (v->col >= cols) {
        // a sweep is done: fit the height to what it saw (a step of two at a time, between x1 and x16)
        const int top = v->pk * v->gain;
        if (v->fixed) ;
        else if (top > 120 && v->gain > 1) v->gain >>= 1;
        else if (top < 44 && v->gain < 16) v->gain <<= 1;
        v->col = 0; v->pk = 0;
    }
    return true;
}

#define ST_BAND 10         // snapshot points a transfer
#define ST_ROWS (SC_SLICE_PX / (ST_BAND * SCOPE_CW))      // rows a transfer at most: 32, 1920 bytes
bool scope_draw_stand(scope_view_t *v, const scope_tap_t *t, int x, int y, int w, int h, color_t fg, color_t dim)
{
    int pts = w / SCOPE_CW; if (pts > SCOPE_CAP) pts = SCOPE_CAP;
    const int cy = h / 2;
    if (pts < ST_BAND || h < 8 || h > 255) return true;
    if (v->fresh) {
        TFT_fillRect(x, y, w, h, (color_t){0, 0, 0});
        TFT_fillRect(x, y + cy, w, 1, dim);
        memset(v->ylo, 255, sizeof(v->ylo)); memset(v->yhi, 255, sizeof(v->yhi));    // (nothing matches: all of it is sent)
        v->fresh = false; v->seq = t->cap_seq - 1;
        if (v->sgain < 1) v->sgain = 4;
    }
    if (t->cap_seq == v->seq) return true;
    int16_t c[SCOPE_CAP];
    memcpy(c, t->cap[t->cap_cur], sizeof(c));
    v->seq = t->cap_seq;
    int pk = 0;
    for (int i = 0; i < pts; i++) { const int a = c[i] < 0 ? -c[i] : c[i]; if (a > pk) pk = a; }
    const int top = pk * v->sgain;
    if (v->fixed) v->sgain = 1;
    else if (top > 30000 && v->sgain > 1) v->sgain >>= 1;             // fit the height, a step of two at a time
    else if (top < 10000 && v->sgain < 64) v->sgain <<= 1;
    uint8_t yy[SCOPE_CAP];
    for (int i = 0; i < pts; i++) {
        int p = cy - (int)c[i] * v->sgain * cy / 32768;               // (up is positive)
        yy[i] = (uint8_t)(p < 0 ? 0 : p > h - 1 ? h - 1 : p);
    }
    const int bw = ST_BAND * SCOPE_CW;
    const color_t black = {0, 0, 0};
    // ONLY THE ROWS THAT CHANGE ARE SENT (12-23): a band's transfer runs from the top of the old and new trace to
    // their bottom, not the whole height. The whole height of a tall view (Radio's, 130 rows) was a 7.8 KB DMA
    // block a band, and with a recording running there was no such block left: nothing was drawn and the scope
    // stood still. If even the small block is refused, the columns are drawn as plain rectangles instead.
    // ONE BAND A CALL IS SENT WHOLE, in turn (12-24). A pixel that lands outside the rows a band is known to hold
    // was wiped by the next frame when every band was sent whole; with changed rows only it would stay until the
    // trace passed over it. This bounds it to one turn round the bands, about a second. When the whole band's
    // block cannot be had, that turn is skipped.
    // AND NO TRANSFER IS MORE THAN ST_ROWS ROWS (measured on Radio, 12-24): of the whole-band transfers, 7.8 KB
    // each, about one in five arrived shifted and was sent again (163 of some 870), while 16814 changed-rows
    // transfers before them had none. So a block goes out in slices, each read back on its own.
    static uint8_t s_heal;
    const int nb = pts / ST_BAND;
    const int heal = SC_GUARD_HEAL && nb > 0 ? (s_heal = (uint8_t)((s_heal + 1) % nb)) : -1;
    for (int b = 0; b + ST_BAND <= pts; b += ST_BAND) {
        uint8_t lo[ST_BAND], hi[ST_BAND];
        bool same = true;
        int y0 = h, y1 = -1;
        for (int k = 0; k < ST_BAND; k++) {
            const int i = b + k, a = yy[i], n = yy[i + 1 < pts ? i + 1 : i];       // a column runs to its neighbour: one line
            lo[k] = (uint8_t)(a < n ? a : n); hi[k] = (uint8_t)(a < n ? n : a);
            if (hi[k] == lo[k]) { if (hi[k] < h - 1) hi[k]++; else lo[k]--; }      // two pixels thick at least
            if (lo[k] != v->ylo[i] || hi[k] != v->yhi[i]) same = false;
            if (lo[k] < y0) y0 = lo[k];
            if (hi[k] > y1) y1 = hi[k];
            if (v->ylo[i] == 255) { y0 = 0; y1 = h - 1; }                          // (unknown: first draw, or a new colour)
            else { if (v->ylo[i] < y0) y0 = v->ylo[i]; if (v->yhi[i] > y1) y1 = v->yhi[i]; }
        }
        // THE SLICE BUFFER IS ALLOCATED ONCE AND KEPT (1920 bytes, 12-24). A block asked for on every band found
        // no memory while a recording ran, and the plain rectangles drawn in its place left single pixels behind
        // (the same late-by-a-pixel transfers, with nothing reading them back).
        color_t *buf = sc_slice();                                          // (bw * ST_ROWS is its size)
        if (b / ST_BAND == heal && buf) { y0 = 0; y1 = h - 1; }
        else if (same) continue;
        if (buf) {
            const int vr = lo[0];                                           // (the first column's trace is on that row)
            for (int r0 = y0; r0 <= y1; r0 += ST_ROWS) {
                const int n = y1 + 1 - r0 < ST_ROWS ? y1 + 1 - r0 : ST_ROWS;
                for (int i = 0; i < bw * n; i++) buf[i] = black;
                if (cy >= r0 && cy < r0 + n) for (int p = 0; p < bw; p++) buf[(cy - r0) * bw + p] = dim;
                for (int k = 0; k < ST_BAND; k++)
                    for (int q = lo[k] < r0 ? r0 : lo[k]; q <= hi[k] && q < r0 + n; q++)
                        for (int p = 0; p < SCOPE_CW; p++) buf[(q - r0) * bw + k * SCOPE_CW + p] = fg;
                sc_send(x + b * SCOPE_CW, y + r0, bw, n, buf, vr >= r0 && vr < r0 + n ? vr - r0 : 0);
            }
        } else {
            for (int k = 0; k < ST_BAND; k++) {
                const int i = b + k, xk = x + i * SCOPE_CW;
                if (v->ylo[i] == 255) TFT_fillRect(xk, y, SCOPE_CW, h, black);
                else TFT_fillRect(xk, y + v->ylo[i], SCOPE_CW, v->yhi[i] - v->ylo[i] + 1, black);
                TFT_fillRect(xk, y + cy, SCOPE_CW, 1, dim);
                TFT_fillRect(xk, y + lo[k], SCOPE_CW, hi[k] - lo[k] + 1, fg);
            }
        }
        for (int k = 0; k < ST_BAND; k++) { v->ylo[b + k] = lo[k]; v->yhi[b + k] = hi[k]; }
    }
    return true;
}
