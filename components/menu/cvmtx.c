// cvmtx — shared assignable CV matrix: state, conditioning, page, persistence.
// See cvmtx.h. The page is the synth matrix page generalized; nav state is a
// singleton (one menu page is ever active), the sample_browser idiom.
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "tft.h"
#include "tftspi.h"
#include "menutft.h"
#include "ui_events.h"
#include "cvmtx.h"
#include "machine.h"    // machine_state_dirty() for ABS knob moves

#define CVM_TAKEOVER 0.03f   // GRAB: movement that takes over, lifted verbatim
                             // from the hosts (deck's DK_PICKUP = 120/4096 = 0.029)
#define CVM_CATCH_MOVE 0.02f  // catch_move: how far the knob must have travelled since it was armed
#define CVM_CATCH_TOL 0.022f // CATCH: how close the knob must pass to the value,
                             // = tracker's TRK_PASSTOL 90/4095

// m->n is clamped at init, but the compiler cannot see that through the struct,
// and once cvmtx_src() bounds-checks explicitly GCC starts proving d can reach
// CVMTX_MAX in these loops. Clamping here fixes the warning AND means a host
// that passes a silly n cannot walk off the arrays.
static inline int cvm_n(const cvmtx_t *m)
{ return m->n < 0 ? 0 : (m->n > CVMTX_MAX ? CVMTX_MAX : m->n); }

void cvmtx_reset_defaults(cvmtx_t *m)
{
    for (int d = 0; d < CVMTX_MAX; d++) {
        m->ovr[d] = CVM_NO_OVR;      // 0 would mean "override to CV1"
        m->src[d] = (m->def_src && d < m->n) ? m->def_src[d] : -1;
        m->mode[d] = (m->src[d] >= 0) ? CVM_ABS : CVM_OFFSET;
        m->amt[d] = 0.0f;
    }
    m->rearm = 0xFFFFu;      // every dest recaptures (was a single bool)
}

void cvmtx_init(cvmtx_t *m, const char *const *labels, int n, const int8_t *def_src)
{
    memset(m, 0, sizeof(*m));
    m->labels = labels;
    m->n = (n > CVMTX_MAX) ? CVMTX_MAX : n;
    m->def_src = def_src;
    m->skip_src = -1;
    m->floor12[0] = m->floor12[1] = 4095;   // trackers converge down on first reads
    cvmtx_range_reset(m);
    cvmtx_reset_defaults(m);
}

// ---- fitted ranges ---------------------------------------------------------------
void cvmtx_range_reset(cvmtx_t *m)
{
    for (int c = 0; c < 8; c++) { m->lo12[c] = 0; m->hi12[c] = 4095; }
    m->rearm = 0xFFFFu;
}
int cvmtx_range_mask(const cvmtx_t *m)
{
    int k = 0;
    for (int c = 0; c < 8; c++) if (m->lo12[c] > 0 || m->hi12[c] < 4095) k |= 1 << c;
    return k;
}
void cvmtx_learn_begin(cvmtx_t *m)
{
    m->learn = false;
    for (int c = 0; c < 8; c++) { m->lmin[c] = 4095; m->lmax[c] = 0; }
    m->learn = true;
}
// A channel counts as moved when it swept at least a tenth of the input. Its
// ends are set a little inside what was seen, so both ends are sure to be reached.
int cvmtx_learn_end(cvmtx_t *m)
{
    m->learn = false;
    int k = 0;
    for (int c = 0; c < 8; c++) {
        int span = (int)m->lmax[c] - (int)m->lmin[c];
        if (span < 400) continue;
        int in = span / 50;
        m->lo12[c] = (uint16_t)(m->lmin[c] + in);
        m->hi12[c] = (uint16_t)(m->lmax[c] - in);
        k |= 1 << c;
    }
    if (k) m->rearm = 0xFFFFu;      // positions just changed under every knob: recapture
    return k;
}

void cvmtx_rearm(cvmtx_t *m) { m->rearm = 0xFFFFu; }
void cvmtx_rearm_dest(cvmtx_t *m, int d)
{ if (d >= 0 && d < CVMTX_MAX) m->rearm |= (1u << d); }

void cvmtx_scale_from(cvmtx_t *m, int d, float base01)
{
    if (d < 0 || d >= CVMTX_MAX) return;
    m->live[d] = false; m->rearm |= (1u << d);
    m->sbase[d] = base01 < 0.0f ? 0.0f : base01 > 1.0f ? 1.0f : base01;
    m->scl |= (1u << d);
}

void cvmtx_set_live(cvmtx_t *m, int d, bool live)
{
    if (d < 0 || d >= CVMTX_MAX) return;
    m->scl &= ~(1u << d);
    if (!live) { m->live[d] = false; m->rearm |= (1u << d); return; }
    if (m->mode[d] == CVM_ABS && cvmtx_src(m, d) >= 0) { m->live[d] = true; m->rearm &= ~(1u << d); }
}

void cvmtx_set_takeover(cvmtx_t *m, int d, int tk)
{ if (d >= 0 && d < CVMTX_MAX) m->tk[d] = (uint8_t)(tk == CVM_TK_CATCH ? CVM_TK_CATCH : CVM_TK_GRAB); }

void cvmtx_set_catch_tol(cvmtx_t *m, int d, float t)
{ if (d >= 0 && d < CVMTX_MAX) m->ctol[d] = (t > 0.0f && t <= 1.0f) ? t : 0.0f; }

// the host's current value for this destination, 0..1 — CATCH is "the knob has
// reached what the parameter already is", so the widget has to be told what
// that is whenever anything OTHER than the knob changes it (UI, preset load).
void cvmtx_set_base(cvmtx_t *m, int d, float v01)
{ if (d >= 0 && d < CVMTX_MAX) m->base01[d] = v01 < 0.0f ? 0.0f : (v01 > 1.0f ? 1.0f : v01); }

// the machine's routing wins while it is set; src[] is untouched underneath, so
// clearing the override restores the user's map with no bookkeeping in the host
void cvmtx_override(cvmtx_t *m, int d, int src)
{
    if (d < 0 || d >= CVMTX_MAX) return;
    m->ovr[d] = (src == CVM_NO_OVR) ? CVM_NO_OVR
              : (int8_t)(src < -1 ? -1 : (src > 7 ? 7 : src));
}
void cvmtx_override_clear(cvmtx_t *m)
{ for (int d = 0; d < CVMTX_MAX; d++) m->ovr[d] = CVM_NO_OVR; }

int cvmtx_src(const cvmtx_t *m, int d)
{
    if (d < 0 || d >= CVMTX_MAX) return -1;
    return (m->ovr[d] != CVM_NO_OVR) ? m->ovr[d] : m->src[d];
}

void cvmtx_hold(cvmtx_t *m, int d, bool held)
{
    if (d < 0 || d >= CVMTX_MAX) return;
    if (held) m->hold |=  (1u << d);
    else      m->hold &= ~(1u << d);
}

bool cvmtx_is_default(const cvmtx_t *m, int d)
{
    if (!m->def_src || d < 0 || d >= m->n || m->def_src[d] < 0) return false;
    return m->src[d] == m->def_src[d] && m->mode[d] == CVM_ABS;
}

void cvmtx_track(cvmtx_t *m, const int cvm[8])
{
    for (int c = 0; c < 2; c++) {
        if (cvm[c] < m->floor12[c]) m->floor12[c] = cvm[c];
        else if (m->floor12[c] < 4095) m->floor12[c]++;   // slow drift back up
    }
    if (m->learn) for (int c = 0; c < 8; c++) {
        int v = cvm[c] < 0 ? 0 : cvm[c] > 4095 ? 4095 : cvm[c];
        if (v < m->lmin[c]) m->lmin[c] = (uint16_t)v;
        if (v > m->lmax[c]) m->lmax[c] = (uint16_t)v;
    }
    // ABS takeover: capture on (re)arm, go live past the threshold, hold on
    // the clock channel, flag committed moves for the autosave (hysteresis —
    // a live knob tracks every block)
    uint32_t rearm = m->rearm;
    m->rearm = 0;
    for (int d = 0, dn = cvm_n(m); d < dn; d++) {
        int sc = cvmtx_src(m, d);
        if (m->mode[d] != CVM_ABS || sc < 0) { m->live[d] = false; continue; }
        float k = cvmtx_cv01(m, cvm, sc);
        m->pos01[d] = k;
        // HELD behaves exactly like re-armed, every block: the capture follows
        // the knob, so releasing the hold arms it where the knob actually is
        if (((rearm >> d) & 1u) || sc == m->skip_src || ((m->hold >> d) & 1u)) {
            m->capt[d] = k; m->live[d] = false; m->last01[d] = -1.0f;
            continue;
        }
        if (!m->live[d]) {
            if (m->tk[d] != CVM_TK_CATCH) m->live[d] = fabsf(k - m->capt[d]) > CVM_TAKEOVER;
            else if (!m->catch_move) m->live[d] = fabsf(k - m->base01[d]) <= (m->ctol[d] > 0.0f ? m->ctol[d] : CVM_CATCH_TOL);
            else if (fabsf(k - m->capt[d]) > CVM_CATCH_MOVE)        // a hand is on it: picked up on reaching the value, or on passing it
                m->live[d] = fabsf(k - m->base01[d]) <= (m->ctol[d] > 0.0f ? m->ctol[d] : CVM_CATCH_TOL)
                          || (k - m->base01[d]) * (m->capt[d] - m->base01[d]) < 0.0f;
        }
        if (m->live[d] && ((m->scl >> d) & 1u)) {
            // the bent line through (where the knob stood, where the value stood), straight again at either end
            const float c = m->capt[d], b = m->sbase[d];
            float v = k >= c ? (c < 0.98f ? b + (k - c) * (1.0f - b) / (1.0f - c) : k)
                             : (c > 0.02f ? b - (c - k) * b / c : k);
            if (k <= 0.015f || k >= 0.985f || fabsf(v - k) < 0.01f) m->scl &= ~(1u << d);
            else m->pos01[d] = k = v;
        }
        // a live knob IS the value, so CATCH has something true to cross next time
        if (m->live[d]) m->base01[d] = k;
        // The autosave flag judges a SMOOTHED position (~25 ms): a one-block ADC
        // spike past the threshold used to flag twice (out and back), and a save
        // costs audio (a resting mixer page saved every 6 s, 2026-12-10).
        m->slow01[d] += (k - m->slow01[d]) * (1.0f / 32.0f);
        if (m->live[d] && !(m->nodirty & (1u << d))) {
            if (m->last01[d] < 0) m->last01[d] = m->slow01[d] = k;          // just went live: the takeover press/turn already armed a save
            else if (fabsf(m->slow01[d] - m->last01[d]) > CVM_TAKEOVER) {
                m->last01[d] = m->slow01[d];
                machine_state_dirty();
            }
        }
    }
}

bool cvmtx_abs(const cvmtx_t *m, int d, float *k01)
{
    if (d < 0 || d >= m->n || m->mode[d] != CVM_ABS || cvmtx_src(m, d) < 0 || !m->live[d]) return false;
    *k01 = m->pos01[d];   // this block's conditioned read (cvmtx_track ran first)
    return true;
}

float cvmtx_cv01(const cvmtx_t *m, const int cvm[8], int src)
{
    int c = cvm[src & 7];
    if ((src & 7) < 2) {
        int fl = m->floor12[src & 7];
        if (fl > 3800) return 0.0f;                     // not converged / dead jack
        c = (int)((int32_t)(c - fl) * 4095 / (4095 - fl));
        if (c < 0) c = 0;
        if (c > 4095) c = 4095;
    }
    int lo = m->lo12[src & 7], hi = m->hi12[src & 7];
    if (hi > lo + 100 && (lo > 0 || hi < 4095)) {       // a fitted range: lo..hi is the whole travel
        c = (int)((int32_t)(c - lo) * 4095 / (hi - lo));
        if (c < 0) c = 0;
        if (c > 4095) c = 4095;
    }
    return (float)c / 4095.0f;
}

float cvmtx_val(const cvmtx_t *m, const int cvm[8], int d)
{
    int sc = (d >= 0 && d < cvm_n(m)) ? cvmtx_src(m, d) : -1;
    if (sc < 0 || m->mode[d] == CVM_ABS) return 0.0f;
    if (sc == m->skip_src) return 0.0f;      // the clock's jack is not a modulation source (12-12: Groove's CV4 clock was pulsing line B's decay)
    return m->amt[d] * cvmtx_cv01(m, cvm, sc);
}

bool cvmtx_any(const cvmtx_t *m)
{
    for (int d = 0, dn = cvm_n(m); d < dn; d++) if (m->src[d] >= 0) return true;
    return false;
}

// ---- the page ----------------------------------------------------------------
static int s_pos = 0, s_field = 0;   // field: 0 nav / 1 edit src / 2 edit amt

// the last row, on every host's matrix: FIT CV RANGE. Press, move the patched
// controls through their travel, press again: each one that moved then covers
// its whole destination. A second press with nothing moved puts every channel
// back to the full input.
static void mtx_fit_row(const cvmtx_t *m, int y, int fh)
{
    _bg = (s_pos == cvm_n(m)) ? (color_t){10, 18, 56} : TFT_BLACK;
    TFT_fillRect(0, y - 2, _width, fh + 4, _bg);
    char v[24]; int k = cvmtx_range_mask(m), o = 0;
    if (m->learn) snprintf(v, sizeof(v), "move them, press");
    else if (!k)  snprintf(v, sizeof(v), "learn >");
    else {
        o = snprintf(v, sizeof(v), "CV");
        for (int c = 0; c < 8 && o < (int)sizeof(v) - 2; c++) if (k & (1 << c)) o += snprintf(v + o, sizeof(v) - o, "%d", c + 1);
        snprintf(v + o, sizeof(v) - o, " fitted >");
    }
    _fg = TFT_WHITE; TFT_print("Fit CV Range", 8, y);
    _fg = m->learn ? TFT_CYAN : (color_t){170, 170, 180};
    TFT_print(v, _width - 10 - TFT_getStringWidth(v), y);
}

static void mtx_redraw(const cvmtx_t *m, const char *title)
{
    TFT_resetclipwin();
    _bg = TFT_BLACK; TFT_fillScreen(TFT_BLACK);
    int fh = TFT_getfontheight();
    _fg = TFT_WHITE; TFT_print((char *)title, 6, 4);
    menuTFTPrintAffordance("Setup", s_pos == -1);
    int row_h = fh + 5, y0 = fh + 14;
    int vis = (_height - fh - 6 - y0) / row_h;
    if (vis < 1) vis = 1;
    int top = 0;
    if (s_pos >= vis) top = s_pos - vis + 1;
    for (int r = 0; r < vis; r++) {
        int i = top + r;
        if (i >= cvm_n(m)) {                        // one row past the destinations: Fit CV Range
            if (i == cvm_n(m)) mtx_fit_row(m, y0 + r * row_h, fh);
            break;
        }
        int y = y0 + r * row_h;
        _bg = (i == s_pos) ? (color_t){10, 18, 56} : TFT_BLACK;
        TFT_fillRect(0, y - 2, _width, fh + 4, _bg);
        _fg = TFT_WHITE;
        char lab[20];   // a default (knob) entry that still matches its default wears a dot
        snprintf(lab, sizeof(lab), "%s%s", cvmtx_is_default(m, i) ? "\xb7" : "", m->labels[i]);
        TFT_print(lab, 8, y);
        char src[8], amt[10];
        int sc = cvmtx_src(m, i);
        bool auto_src = (m->ovr[i] != CVM_NO_OVR);
        if (sc < 0)         snprintf(src, sizeof(src), auto_src ? "off*" : "off");
        else                snprintf(src, sizeof(src), auto_src ? "CV%d*" : "CV%d", sc + 1);
        if (m->mode[i] == CVM_ABS) snprintf(amt, sizeof(amt), "knob");   // ABSOLUTE: takeover
        else snprintf(amt, sizeof(amt), "%+d%%", (int)(m->amt[i] * 100.0f));
        // fixed positions + brackets that hug the value -> nothing shifts on select
        int cw = TFT_getStringWidth("]");
        int src_x = _width - 150, src_w = TFT_getStringWidth(src);
        _fg = (i == s_pos && s_field == 1) ? TFT_CYAN : (color_t){170, 170, 180};
        TFT_print(src, src_x, y);
        if (i == s_pos && s_field == 1) { TFT_print("[", src_x - cw, y); TFT_print("]", src_x + src_w, y); }
        int amt_w = TFT_getStringWidth(amt), amt_x = _width - 10 - cw - amt_w;
        _fg = (cvmtx_src(m, i) < 0) ? (color_t){80, 80, 90}
            : (i == s_pos && s_field == 2) ? TFT_CYAN : TFT_WHITE;
        TFT_print(amt, amt_x, y);
        if (i == s_pos && s_field == 2) { TFT_print("[", amt_x - cw, y); TFT_print("]", amt_x + amt_w, y); }
    }
    _fg = (color_t){90, 90, 90};
    TFT_setFont(DEF_SMALL_FONT, NULL);
    TFT_print("press: src > amt > done   amt past +100 = knob", 8, _height - TFT_getfontheight() - 1);
    TFT_setFont(DEFAULT_FONT, NULL);
    _bg = TFT_BLACK;
}

int cvmtx_menu_event(cvmtx_t *m, int event, const char *title,
                     int ret_page, int live_page)
{
    switch (event) {
        case EV_ENTERED_MENU: s_pos = 0; s_field = 0; mtx_redraw(m, title); break;
        case EV_FWD:
            if (s_field == 1)      { int s = m->src[s_pos] + 1; if (s > 7)  s = -1; m->src[s_pos] = (int8_t)s; m->rearm = 0xFFFFu; }
            else if (s_field == 2) {   // amount ... +100% > knob (ABSOLUTE)
                if (m->mode[s_pos] != CVM_ABS) {
                    float a = m->amt[s_pos] + 0.05f;
                    if (a > 1.001f) { m->mode[s_pos] = CVM_ABS; m->amt[s_pos] = 1.0f; m->rearm = 0xFFFFu; }
                    else m->amt[s_pos] = a > 1.0f ? 1.0f : a;
                }
            }
            else { s_pos++; if (s_pos > m->n) s_pos = -1; }   // (row n = Fit CV Range)
            mtx_redraw(m, title);
            break;
        case EV_BWD:
            if (s_field == 1)      { int s = m->src[s_pos] - 1; if (s < -1) s = 7; m->src[s_pos] = (int8_t)s; m->rearm = 0xFFFFu; }
            else if (s_field == 2) {   // knob > +100% > ... -100%
                if (m->mode[s_pos] == CVM_ABS) { m->mode[s_pos] = CVM_OFFSET; m->amt[s_pos] = 1.0f; }
                else { float a = m->amt[s_pos] - 0.05f; if (a < -1.0f) a = -1.0f; m->amt[s_pos] = a; }
            }
            else { s_pos--; if (s_pos < -1) s_pos = m->n; }
            mtx_redraw(m, title);
            break;
        case EV_SHORT_PRESS:
            if (s_pos == -1) { m->learn = false; return ret_page; }   // (leaving withdraws a fit in progress)
            if (s_pos == m->n) {                         // Fit CV Range: start watching / fit what moved
                if (!m->learn) cvmtx_learn_begin(m);
                else { if (!cvmtx_learn_end(m)) cvmtx_range_reset(m); machine_state_dirty(); }
                mtx_redraw(m, title);
                break;
            }
            s_field = (s_field + 1) % 3;                 // nav -> src -> amt -> nav
            mtx_redraw(m, title);
            break;
        case EV_LONG_PRESS: m->learn = false; return live_page;
        default: break;
    }
    return 0;
}

// ---- persistence ---------------------------------------------------------------
void cvmtx_save(const cvmtx_t *m, cJSON *o)
{
    cJSON *ms = cJSON_AddArrayToObject(o, "mxs");
    cJSON *ma = cJSON_AddArrayToObject(o, "mxa");
    cJSON *mm = cJSON_AddArrayToObject(o, "mxm");   // modes (0 offset / 1 knob)
    cJSON *ml = cJSON_AddArrayToObject(o, "mxl");   // destination names, so the web
    cJSON *md = cJSON_AddArrayToObject(o, "mxd");   //   matrix editor can label its rows
    for (int d = 0, dn = cvm_n(m); d < dn; d++) {                //   and mark/revert the defaults
        cJSON_AddItemToArray(ms, cJSON_CreateNumber(m->src[d]));
        cJSON_AddItemToArray(mm, cJSON_CreateNumber(m->mode[d]));
        cJSON_AddItemToArray(md, cJSON_CreateNumber(m->def_src ? m->def_src[d] : -1));
        cJSON_AddItemToArray(ma, cJSON_CreateNumber(
            (int)(m->amt[d] * 100.0f + (m->amt[d] < 0 ? -0.5f : 0.5f))));
        cJSON_AddItemToArray(ml, cJSON_CreateString(m->labels && m->labels[d] ? m->labels[d] : ""));
    }
    if (cvmtx_range_mask(m)) {                      // fitted ranges, only when there are any
        cJSON *lo = cJSON_AddArrayToObject(o, "mxlo"), *hi = cJSON_AddArrayToObject(o, "mxhi");
        for (int c = 0; c < 8; c++) {
            cJSON_AddItemToArray(lo, cJSON_CreateNumber(m->lo12[c]));
            cJSON_AddItemToArray(hi, cJSON_CreateNumber(m->hi12[c]));
        }
    }
}

void cvmtx_load(cvmtx_t *m, const cJSON *node)
{
    if (!node) return;
    cJSON *ms = cJSON_GetObjectItemCaseSensitive(node, "mxs");
    cJSON *ma = cJSON_GetObjectItemCaseSensitive(node, "mxa");
    bool legacy = false;
    if (!cJSON_IsArray(ms)) {
        // pre-cvmtx synth/keys matrices: "msrc"/"mamt", amounts as raw floats
        ms = cJSON_GetObjectItemCaseSensitive(node, "msrc");
        ma = cJSON_GetObjectItemCaseSensitive(node, "mamt");
        if (!cJSON_IsArray(ms)) return;                 // pre-matrix preset: leave defaults
        legacy = true;
    }
    cJSON *mm = cJSON_GetObjectItemCaseSensitive(node, "mxm");
    bool have_modes = cJSON_IsArray(mm);
    {   // fitted ranges travel with the matrix; a matrix without them means the full input
        cJSON *lo = cJSON_GetObjectItemCaseSensitive(node, "mxlo"), *hi = cJSON_GetObjectItemCaseSensitive(node, "mxhi");
        for (int c = 0; c < 8; c++) {
            cJSON *l = cJSON_IsArray(lo) ? cJSON_GetArrayItem(lo, c) : NULL, *h = cJSON_IsArray(hi) ? cJSON_GetArrayItem(hi, c) : NULL;
            int a = cJSON_IsNumber(l) ? l->valueint : 0, b = cJSON_IsNumber(h) ? h->valueint : 4095;
            if (a < 0 || b > 4095 || b < a + 100) { a = 0; b = 4095; }
            m->lo12[c] = (uint16_t)a; m->hi12[c] = (uint16_t)b;
        }
    }
    // A stored matrix REPLACES the routing: start every destination from its
    // default, or one past the end of a shorter stored array (a destination
    // added since) kept the PREVIOUS preset's routing, and autosave then wrote
    // it into this one (code review 5.2). A node with no matrix at all is a
    // partial update (POST /remote/params) and keeps the routing, above. The
    // machine's own overrides (ovr) are not preset state and stay.
    for (int d = 0; d < CVMTX_MAX; d++) {
        m->src[d] = (m->def_src && d < m->n) ? m->def_src[d] : -1;
        m->mode[d] = (m->src[d] >= 0) ? CVM_ABS : CVM_OFFSET;
        m->amt[d] = 0.0f;
    }
    for (int d = 0, dn = cvm_n(m); d < dn; d++) {
        cJSON *si = cJSON_GetArrayItem(ms, d);
        cJSON *ai = cJSON_IsArray(ma) ? cJSON_GetArrayItem(ma, d) : NULL;
        cJSON *mi = have_modes ? cJSON_GetArrayItem(mm, d) : NULL;
        if (cJSON_IsNumber(si)) {
            int v = si->valueint;
            m->src[d] = (v < -1 || v > 7) ? -1 : (int8_t)v;
        }
        if (cJSON_IsNumber(ai)) {
            float a = legacy ? (float)ai->valuedouble
                             : (float)ai->valueint / 100.0f;
            m->amt[d] = a < -1.0f ? -1.0f : a > 1.0f ? 1.0f : a;
        }
        // an entry past a SHORTER stored modes array keeps its default mode (review 5.1)
        if (have_modes) { if (cJSON_IsNumber(mi)) m->mode[d] = (mi->valueint == CVM_ABS) ? CVM_ABS : CVM_OFFSET; }
        else if (cJSON_IsNumber(si)) m->mode[d] = CVM_OFFSET;   // pre-stage-3 preset: a STORED entry was an offset
        // (an entry beyond the stored arrays — a destination added since, e.g.
        // Tape's Reso — keeps the init default)
    }
    if (!have_modes && m->def_src) {
        // MIGRATION: the knobs this preset relied on were hard-wired in the
        // host; re-create them as ABS entries wherever the destination is still
        // free. A destination already carrying an OFFSET keeps it, single-driven.
        for (int d = 0, dn = cvm_n(m); d < dn; d++)
            if (m->def_src[d] >= 0 && m->src[d] < 0) {
                m->src[d] = m->def_src[d];
                m->mode[d] = CVM_ABS;
                m->amt[d] = 0.0f;
            }
    }
    m->rearm = 0xFFFFu;   // ALL dests, as before the bitmask
}
