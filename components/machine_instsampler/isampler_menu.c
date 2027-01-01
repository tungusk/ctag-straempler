// Keys UI — a Live dashboard (waveform + loop box + playhead, four macro dials,
// ADSR/LFO strip) and a Setup page (shared setup_menu framework). Mirrors the Synth
// dashboard: black canvas, boxed elements, redraw-on-change only. The waveform
// strip shows the sustain-loop window as a box (the box IS the loop) with a
// white playhead — the deck/slicer/sampler3 idiom.
#include <stdio.h>
#include <math.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "menusys.h"
#include "menu_types.h"
#include "menutft.h"
#include "setup_menu.h"
#include "ui_events.h"
#include "tft.h"
#include "esp_heap_caps.h"   // DMA band buffer for the waveform blit
#include "tftspi.h"
#include "machine.h"
#include "sample_browser.h"
#include "sample_ram.h"
#include "pitch_detect.h"          // Auto-Tune row: name/cents for the verdict
#include "audio.h"                 // audio_proc_us() for the FX cost-guard
#include "clock.h"                 // LFO view prints the core clock's tempo
#include "instsampler_priv.h"
#include "ui_call.h"      // ui_fast_tick_request

static const color_t GATE_ON = {40, 200, 90};    // note stays green (gate flips too fast to read)
static const color_t WF_DIM  = {85, 88, 100};    // waveform when NOT the focus (dimmer)
static const color_t WF_ORIG = {235, 238, 245};  // white zero/origin reference line
static const color_t LOOP_COL = {70, 200, 235};  // loop window (cyan)
static const color_t PH_COL  = {240, 240, 245};  // playhead (white)

// THE ZONE THE UI ACTS ON. Every per-zone row (sample, root, fine, loop) and the
// whole Live waveform reads through this, so the Zone row retargets all of them
// at once and nothing can be left pointing at zone 0 by accident. Clamped rather
// than trusted: edit_zone survives a Clear Zones that shrinks nzones under it.
static inline is_zone_t *ks_z(void)
{
    int i = inst.edit_zone;
    if (i < 0 || i >= inst.nzones) i = 0;
    return &inst.zone[i];
}

// WHAT THE LIVE PAGE SHOWS. Setup edits one zone (ks_z); Live is a PERFORMANCE
// view, so while a note is sounding it follows the zone that note actually chose
// — otherwise a multisample gives no sign it is one, the top row sits on whatever
// Setup last touched, and (worse) the playhead is drawn from the PLAYING voice's
// cursor while being SCALED by the EDIT zone's length, so it lands in the wrong
// place whenever the two differ. Falls back to the edit zone when nothing sounds.
static int kl_zone_idx(void)
{
    is_voice_t *v = &inst.voice[0];
    if (v->active && v->zone >= 0 && v->zone < inst.nzones && inst.zone[v->zone].frames)
        return v->zone;
    int i = inst.edit_zone;
    if (i < 0 || i >= inst.nzones) i = 0;
    return i;
}
static inline is_zone_t *kl_z(void) { return &inst.zone[kl_zone_idx()]; }
// inst.peaks holds ONE strip, so it has to be rebuilt when the shown zone moves
static int s_peaks_zone = -1;
static void kl_sync_peaks(void)
{
    int z = kl_zone_idx();
    if (z != s_peaks_zone) { keys_build_peaks_for(z); s_peaks_zone = z; }
}

static const char *const NOTE_NAMES[12] =
    { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };

static void note_name_midi(int midi, char *buf, size_t n)
{
    if (midi < 0) { snprintf(buf, n, "--"); return; }
    if (midi > 127) midi = 127;
    snprintf(buf, n, "%s%d", NOTE_NAMES[midi % 12], midi / 12 - 1);
}

// ---- Live geometry ---------------------------------------------------------
static int L_wy(void) { return 41; }       // under the two-row header (small line + the 24 px patch name)
#define L_WX 8
#define L_WW (_width - 16)
#define L_WH   65      // (46 until 12-23: the hint line's rows)

static int loop_x(uint32_t frame)
{
    uint32_t fr = kl_z()->frames;
    if (fr == 0) return L_WX;
    if (frame > fr) frame = fr;
    return L_WX + (int)((uint64_t)frame * L_WW / fr);
}

static int s_last_note = -9999;
// The header shows note, SOUNDING ZONE and gate state, so keying its repaint on
// the note alone missed a zone change at the same pitch and never un-greened the
// tag on release.
static unsigned s_sig_hdr = 0;
static unsigned s_sig_dial[4], s_sig_adsr = 0, s_sig_wave = 0;
// Redraw-speed discipline (2026-09-09, same as Synth): a FULL redraw clears
// the screen once and the per-element clears are skipped; ticks repaint only
// the element that changed (one dial, the note field, the zone tag); the
// waveform strip is blitted in 6-row bands.
static bool s_skip_clear = false;
#define CLEAR_RECT(x, y, w, h) do { if (!s_skip_clear) TFT_fillRect((x), (y), (w), (h), TFT_BLACK); } while (0)
#define NOTE_FIELD_W 78
static unsigned hdr_sig(void);
static int s_last_ph = -1;

// two-level encoder nav (slicer idiom): browse on-screen elements, click in to
// edit, long-press to escape. Named rather than numbered for the same reason the
// Setup rows are — these indices appear in four places and a literal in one of
// them silently edits the wrong thing.
enum {
    KL_SAMPLE = 0,                              // the waveform / file name
    KL_START, KL_CUT, KL_RES, KL_ENVCUT,        // the four dials
    KL_BOTTOM,                                  // the ENV/LFO header — press swaps view
    KL_PARAM0                                   // first param of whichever view shows
};
// The bottom strip is two views and they are different LENGTHS, so the element
// count is a function, not a constant, and the loop edges (which nav AFTER the
// strip) move with it. Same shape as Synth, where the header sits BEFORE its
// own params so the scroll reads in order (Arlo 2026-09-10).
#define KL_ENV_N 9                              // A D S R of the amp envelope, A D S R of envelope 2, its destination
#define KL_LFO_N 5                              // sync, div/rate, shape, amt, dest
static int  s_env_view = 0;                     // 0 = ADSR, 1 = LFO
// ONE RUN of stops since 12-23 (Arlo): the envelopes' points, envelope 2's destination, then the LFO's five cells.
// The strip shows whichever the encoder is in, so scrolling past envelope 2 brings the LFO up; there is no header
// to press any more (KL_BOTTOM is skipped).
static int  kl_nparam(void) { return KL_ENV_N + KL_LFO_N; }
static int  kl_loops(void)  { return KL_PARAM0 + kl_nparam(); }
static int  kl_loope(void)  { return kl_loops() + 1; }
// the last stop is the TITLE (12-23, Arlo): the patch name at the top; press it for the patch list. Being last it
// is also the one before the source, so one click back from the top of the page reaches it.
static int  kl_title(void)  { return kl_loope() + 1; }
static int  klive_n(void)   { return kl_title() + 1; }
static bool s_browse_append, s_browse_wave, s_browse_from_live;   // (the browser was opened from the Live page's source stop: it returns there)
static bool s_patch_from_live;                  // the patch list was opened from the title: it returns to Live
static inline bool kl_is_loop(int e) { return e == kl_loops() || e == kl_loope(); }
// what the encoder steps over: the four dials (the knobs set them), and the loop edges of a patch with no sample
static inline bool kl_skip(int e) { return (e >= 1 && e <= 4) || e == KL_BOTTOM || (inst.source != SRC_SAMPLE && kl_is_loop(e)); }
static int  s_live_sel  = 0;      // focused element. The encoder SKIPS the four dials (elements 1..4) since 12-23:
                                  // they sit over their knobs now, and the knobs are how they are set (Arlo)
static bool s_live_edit = false;  // false = browsing, true = editing the focus
// focus code for a drawn element: 0 none, 1 selected(browse), 2 editing
static int klive_focus(int elem) { return s_live_sel != elem ? 0 : (s_live_edit ? 2 : 1); }

// waveform trace colour: pops bright when the Sample/title element (sel 0) is
// the encoder focus, dimmer otherwise. Shared by the full strip + the
// per-column playhead-erase path so the two never disagree.
static inline color_t wf_color(void)
{
    return (s_live_sel == 0) ? (color_t){205, 210, 230} : WF_DIM;
}

// ---- header: title + sample tag + note name (green) ------------------------
// the note name in its own field at the right edge (a note change repaints
// ~2k px instead of the whole header)
static void draw_note(void)
{
    int fh = TFT_getfontheight();
    _bg = TFT_BLACK;
    CLEAR_RECT(_width - NOTE_FIELD_W, 0, NOTE_FIELD_W, fh + 12);
    char nm[12]; note_name_midi((int)lroundf(inst.note_disp), nm, sizeof(nm));
    Font f = cfont; TFT_setFont(DEJAVU18_FONT, NULL);
    _fg = GATE_ON; TFT_print(nm, _width - 10 - TFT_getStringWidth(nm), 2);
    cfont = f;
    s_last_note = (int)lroundf(inst.note_disp);
}

#define HDR_TOP_Y   2      // the small top row (was 5 until 12-31: the patch name sat right under it)
#define HDR_TITLE_Y 16     // the patch name, 24 px
// the sample / zone / loop tag between the title and the note field. Its
// colour follows the gate (zone tag) and the focus, so it repaints per note
// on a multisample — on its own, not with the whole header.
static void draw_tag(bool clear)
{
    _bg = TFT_BLACK;
    if (clear) CLEAR_RECT(43, 0, _width - NOTE_FIELD_W - 43, 14);     // the small top row only: the patch name is under it
    int hf = klive_focus(0);   // Sample element focus highlights the file name
    _fg = hf == 2 ? (color_t){130, 255, 150} : hf == 1 ? (color_t){210, 190, 120} : (color_t){130, 130, 140};
    TFT_setFont(DEF_SMALL_FONT, NULL);
    // In a multisample the strip below shows ONE zone, so say which — otherwise
    // the waveform and loop box silently belong to something you cannot identify.
    char tag[32];
    if (kl_is_loop(s_live_sel)) {
        // placing a loop edge by eye still wants the number, and the file name is
        // the least useful thing on screen at that moment
        is_zone_t *lz = kl_z();
        unsigned a = (unsigned)((uint64_t)lz->loop_start * 1000 / IS_RATE);
        unsigned b = (unsigned)((uint64_t)lz->loop_end * 1000 / IS_RATE);
        if (lz->loop_mode != LOOP_FWD)
            snprintf(tag, sizeof(tag), "loop OFF %u-%u", a, b);
        else if (s_live_sel == kl_loops())
            snprintf(tag, sizeof(tag), "loop [%u-%u ms", a, b);
        else
            snprintf(tag, sizeof(tag), "loop %u-%u] ms", a, b);
        _fg = (color_t){160, 240, 255};
    }
    else if (inst.nzones > 1) {
        // WHICH ZONE IS SOUNDING. Arlo, playing the first multisample: "how do i
        // know its playing multisamples? the top row doesnt change" — because it
        // showed the zone SETUP was editing, which does not move while you play.
        // It now tracks the note, and goes green while one is held so the change
        // reads as live rather than as a label that happens to differ.
        snprintf(tag, sizeof(tag), "%d/%d %s", kl_zone_idx() + 1, inst.nzones,
                 kl_z()->sample[0] ? kl_z()->sample : "(none)");
        if (inst.voice[0].active) _fg = GATE_ON;
    }
    else
        snprintf(tag, sizeof(tag), "%s", kl_z()->sample[0] ? kl_z()->sample : "(no sample)");
    if (inst.source != SRC_SAMPLE) {                 // an oscillator patch: which one (and the wavetable's name)
        if (inst.source == SRC_WT) snprintf(tag, sizeof(tag), "WT %.24s", inst.wave_name[0] ? inst.wave_name : "(no wave)");
        else snprintf(tag, sizeof(tag), "%s", inst.source == SRC_FM ? "FM" : "VA");
        _fg = hf == 2 ? (color_t){130, 255, 150} : hf == 1 ? (color_t){210, 190, 120} : (color_t){130, 130, 140};
    }
    if (hf) {
        // THE FOCUSED TAG IS A SOLID CHIP (12-31): a colour change alone on 10 px type was too hard to find
        color_t chip = _fg;
        int tw = TFT_getStringWidth(tag);
        if (tw > _width - NOTE_FIELD_W - 52) tw = _width - NOTE_FIELD_W - 52;
        TFT_fillRect(43, 0, tw + 6, 13, chip);
        _bg = chip; _fg = TFT_BLACK;
    }
    TFT_print(tag, 46, HDR_TOP_Y);
    _bg = TFT_BLACK;
    TFT_setFont(DEFAULT_FONT, NULL);
}

static unsigned s_patch_shown;
static unsigned patch_hash(void) { unsigned h = 2166136261u; for (const char *q = inst.patch; *q; q++) h = (h ^ (unsigned char)*q) * 16777619u; return h; }
static void draw_header(void)
{
    // Two rows since 12-23, as on Synth and Tape: machine and sample small on top, the PATCH big under it.
    _bg = TFT_BLACK; CLEAR_RECT(0, 0, _width - NOTE_FIELD_W, 40);
    TFT_setFont(DEF_SMALL_FONT, NULL);
    _fg = (color_t){150, 155, 172}; TFT_print("Synth", 6, HDR_TOP_Y);
    TFT_setFont(DEJAVU24_FONT, NULL);          // (18 px until 12-23: Arlo, a little bigger; Tape's title size)
    _fg = s_live_sel == kl_title() ? (color_t){160, 240, 255} : inst.patch[0] ? TFT_WHITE : (color_t){120, 124, 138};
    const char *ttl = inst.patch[0] ? inst.patch : "unsaved";
    TFT_print((char *)ttl, 6, HDR_TITLE_Y);
    if (s_live_sel == kl_title()) {            // focused: BOLD (the name printed again one and two pixels over) and a bar down the left edge (12-31)
        uint8_t ft = font_transparent; font_transparent = 1;
        TFT_print((char *)ttl, 7, HDR_TITLE_Y); TFT_print((char *)ttl, 8, HDR_TITLE_Y);
        font_transparent = ft;
        TFT_fillRect(0, HDR_TITLE_Y, 3, 24, _fg);
    }
    TFT_setFont(DEFAULT_FONT, NULL);
    s_patch_shown = patch_hash();
    draw_tag(false);
    draw_note();
}

// One waveform column, described: peak half-height + the loop-edge line that
// falls here (if any). The single-column painter (playhead erase) and the
// band blit (draw_wave) both paint from this, so the sweep can never quietly
// erase a bit of the edge you are dragging.
typedef struct { int16_t h; uint8_t has_edge; color_t edge; } kwcol_t;
static void kwave_col_desc(int x, kwcol_t *d)
{
    int col = x - L_WX;
    d->h = 0; d->has_edge = 0;
    if (col < 0 || col >= L_WW) return;
    int pi = clampi(col * IS_PEAKS / L_WW, 0, IS_PEAKS - 1);
    int h = inst.peaks[pi] * (L_WH / 2) / (inst.peak_max ? inst.peak_max : 255);
    if (h > L_WH / 2) h = L_WH / 2;
    if (h < 1 && kl_z()->frames) h = 1;
    d->h = (int16_t)h;
    // loop edges: drawn when looping is ON, and ALSO while a loop edge is the
    // encoder focus even if it is off (else you would place an invisible
    // marker); a focused edge gets a second handle column
    bool loop_on = (kl_z()->loop_mode == LOOP_FWD);
    if ((loop_on || kl_is_loop(s_live_sel)) && kl_z()->frames) {
        int lsx = loop_x(kl_z()->loop_start), lex = loop_x(kl_z()->loop_end);
        for (int e = 0; e < 2; e++) {
            int ex = e ? lex : lsx;
            int elem = e ? kl_loope() : kl_loops();
            int f = klive_focus(elem);
            int ex2 = (elem == kl_loops()) ? ex + 1 : ex - 1;
            if (x != ex && !(f && x == ex2)) continue;
            d->has_edge = 1;
            d->edge = !loop_on ? (color_t){45, 80, 95}          // off: dim
                    : f == 2  ? (color_t){130, 255, 150}        // editing: green
                    : f == 1  ? (color_t){160, 240, 255}        // selected: bright
                              : LOOP_COL;
        }
    }
}

// one waveform column at pixel x (used to erase the playhead cleanly)
static void wave_col(int x)
{
    int wy = L_wy(), cy = wy + L_WH / 2;
    if (x < L_WX || x >= L_WX + L_WW) return;
    kwcol_t d; kwave_col_desc(x, &d);
    _bg = TFT_BLACK; TFT_fillRect(x, wy, 1, L_WH, _bg);
    if (d.h > 0) TFT_drawLine(x, cy - d.h, x, cy + d.h, wf_color());
    TFT_drawLine(x, cy, x, cy, WF_ORIG);   // keep the origin line continuous under the playhead sweep
    if (d.has_edge) TFT_drawLine(x, wy, x, wy + L_WH, d.edge);
}

// the whole strip in 6-row bands through a DMA buffer (~8 transfers instead
// of 300 columns x 1-2 transactions); false = buffers unavailable, caller
// falls back to the per-column path
static bool kwave_blit(void)
{
    const int wcols = L_WW, wy = L_wy(), cyr = L_WH / 2, BAND = 6;
    color_t *buf  = heap_caps_malloc((size_t)wcols * BAND * sizeof(color_t), MALLOC_CAP_DMA);
    kwcol_t *desc = heap_caps_malloc((size_t)wcols * sizeof(kwcol_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf || !desc) { free(buf); free(desc); return false; }
    for (int c = 0; c < wcols; c++) kwave_col_desc(L_WX + c, &desc[c]);
    const color_t black = {0, 0, 0}, wcol = wf_color(), org = WF_ORIG;
    for (int r0 = 0; r0 < L_WH; r0 += BAND) {
        int rows = (L_WH - r0 < BAND) ? (L_WH - r0) : BAND;
        for (int r = 0; r < rows; r++) {
            int rr = r0 + r;
            color_t *row = buf + r * wcols;
            for (int c = 0; c < wcols; c++) {
                const kwcol_t *d = &desc[c];
                color_t px = black;
                if (d->h > 0 && rr >= cyr - d->h && rr <= cyr + d->h) px = wcol;
                if (rr == cyr) px = org;
                if (d->has_edge) px = d->edge;
                row[c] = px;
            }
        }
        if (disp_select() != ESP_OK) break;
        send_data(L_WX, wy + r0, L_WX + wcols - 1, wy + r0 + rows - 1, (uint32_t)(wcols * rows), buf);
        disp_deselect();
    }
    free(buf); free(desc);
    return true;
}

// An oscillator source has no sample to show: two cycles of its shape instead (from the Synth page). VA is the
// saw / square morph, FM the ratio / index modulated sine, WT a sine standing in for the table.
// WHILE AN OSCILLATOR NOTE SOUNDS THE WAVE AREA IS A SCOPE (12-23, Arlo: the standing wave from Tape, on Synth):
// what the patch is putting out, filter, envelopes and FX included. The drawn shape comes back when the note ends.
// (Not for a sample patch: its waveform carries the playhead and the loop, and its audio comes out of PSRAM.)
static scope_view_t s_scope;
static bool s_scope_up;
// One column of the FOCUSED oscillator trace: 5 px tall, and 3 px wide where the wave jumps (12-31; it was 3 px
// against 2, too little to see). Its own function, not inlined: written in place, GCC 8.4 died on draw_wave.
static void __attribute__((noinline)) osc_fat_col(int x, int a, int b, int top, int bot, bool right, color_t wc)
{
    int y0 = a - 1 < top ? top : a - 1, y1 = b + 3 > bot ? bot : b + 3;
    TFT_drawFastVLine(x, y0, y1 - y0 + 1, wc);
    if (b - a > 4) { TFT_drawFastVLine(x - 1, y0, y1 - y0 + 1, wc); if (right) TFT_drawFastVLine(x + 1, y0, y1 - y0 + 1, wc); }
}

// noinline: inlined into draw_wave with the fat trace below, GCC 8.4 dies (internal error, a float constant load at
// the saw/square line). Kept out of line it compiles.
static void __attribute__((noinline)) draw_osc(void)
{
    if (s_scope_up) { scope_reset(&s_scope); return; }     // the scope has the rectangle: it repaints itself
    const int wy = L_wy(), cy = wy + L_WH / 2, amp = L_WH / 2 - 3, cycles = 2;
    _bg = TFT_BLACK; CLEAR_RECT(L_WX, wy, L_WW, L_WH);
    const int hf = klive_focus(0);
    const color_t wc = hf == 2 ? (color_t){130, 255, 150} : hf == 1 ? (color_t){180, 225, 255} : (color_t){120, 190, 235};
    int prevy = cy;
    for (int i = 0; i < L_WW; i++) {
        float ph = (float)i / (float)L_WW * (float)cycles; ph -= (float)(int)ph;
        float yv;
        if (inst.source == SRC_FM)      yv = sinf(6.2831853f * ph + inst.fm_index * sinf(6.2831853f * inst.fm_ratio * ph));
        else if (inst.source == SRC_WT) {
            // the wave itself, at the position K5 has it (the nearer frame; a sine until one is loaded)
            const int wl = inst.wave_len, nf = inst.wave_frames;
            if (inst.wave && wl > 1) {
                const int fr = nf > 1 ? (int)(inst.wpos * (float)(nf - 1) + 0.5f) : 0;
                int k = (int)(ph * (float)wl); if (k >= wl) k = wl - 1;
                yv = (float)inst.wave[fr * wl + k] / 32768.0f;
            } else yv = sinf(6.2831853f * ph);
        }
        else { float saw = 1.0f - 2.0f * ph, sq = ph < 0.5f ? 1.0f : -1.0f; yv = (1.0f - inst.shape) * saw + inst.shape * sq; }
        int py = cy - (int)(yv * (float)amp);
        if (i > 0) { int a = prevy < py ? prevy : py, b = prevy < py ? py : prevy; 
            if (!hf) TFT_drawFastVLine(L_WX + i, a, b - a + 2, wc);
            else osc_fat_col(L_WX + i, a, b, wy, wy + L_WH - 1, i + 1 < L_WW, wc);
        }
        prevy = py;
    }
}

// full waveform strip: peaks + loop-window edges + center line
static void draw_wave(void)
{
    int wy = L_wy(), cy = wy + L_WH / 2;
    if (inst.source != SRC_SAMPLE) { draw_osc(); s_last_ph = -1; return; }
    if (kl_z()->frames && kwave_blit()) { s_last_ph = -1; return; }   // fast path paints every pixel
    _bg = TFT_BLACK; CLEAR_RECT(L_WX, wy, L_WW, L_WH);
    if (kl_z()->frames == 0) {
        // AN EMPTY SLOT STILL NEEDS A CURSOR. The Sample element's only focus cue
        // is the waveform colour, so with no waveform there was nothing at all to
        // see (Arlo 2026-07-26: "when the sample is empty there's no selection box
        // on the empty slot") — the one element you must navigate to in order to
        // FIX an empty Keys was the one element that could not show it was
        // selected. Borrow the dials' focus-ring idiom as a rectangle.
        int hf = klive_focus(0);
        if (hf) {
            color_t hc = hf == 2 ? (color_t){130, 255, 150} : (color_t){150, 150, 170};
            TFT_drawRect(L_WX, wy, L_WW, L_WH, hc);
            if (hf == 2) TFT_drawRect(L_WX + 1, wy + 1, L_WW - 2, L_WH - 2, hc);
        }
        // and SAY WHY if a load actually failed — a silent no-op is
        // indistinguishable from a browser that does not work
        char msg[40];   // TFT_print takes char*, not const char*
        snprintf(msg, sizeof(msg), "%s",
                 inst.load_err[0] ? inst.load_err : "no sample - click twice to load");
        _fg = inst.load_err[0] ? (color_t){240, 140, 120} : (color_t){90, 90, 100};
        TFT_print(msg, L_WX + 6, cy - TFT_getfontheight() / 2);
        if (inst.load_err[0]) {
            _fg = (color_t){150, 110, 100};
            TFT_print("reboot frees PSRAM", L_WX + 6, cy + TFT_getfontheight() / 2 + 2);
        }
        s_last_ph = -1;
        return;
    }
    // waveform POPS brighter when the Sample/title element is selected, dimmer otherwise
    color_t wcol = wf_color();
    for (int c = 0; c < L_WW; c++) {
        int pi = c * IS_PEAKS / L_WW;
        int h = inst.peaks[pi] * (L_WH / 2) / (inst.peak_max ? inst.peak_max : 255);
        if (h > L_WH / 2) h = L_WH / 2;
        if (h < 1) h = 1;
        TFT_drawLine(L_WX + c, cy - h, L_WX + c, cy + h, wcol);
    }
    // white zero/origin reference line across the strip
    TFT_drawLine(L_WX, cy, L_WX + L_WW - 1, cy, WF_ORIG);
    // Loop edges. Drawn when looping is ON, and ALSO while a loop edge is the
    // encoder focus even if it is off — otherwise browsing to it shows nothing at
    // all and you would be placing an invisible marker. Off + focused draws dim;
    // clicking in to edit is what turns looping on (see the handler).
    bool loop_on = (kl_z()->loop_mode == LOOP_FWD);
    if (loop_on || kl_is_loop(s_live_sel)) {
        int lsx = loop_x(kl_z()->loop_start), lex = loop_x(kl_z()->loop_end);
        for (int e = 0; e < 2; e++) {
            int ex = e ? lex : lsx;
            int elem = e ? kl_loope() : kl_loops();
            int f = klive_focus(elem);
            color_t c = !loop_on ? (color_t){45, 80, 95}          // off: dim
                      : f == 2  ? (color_t){130, 255, 150}        // editing: green
                      : f == 1  ? (color_t){160, 240, 255}        // selected: bright
                                : LOOP_COL;
            TFT_drawLine(ex, wy, ex, wy + L_WH, c);
            // a focused edge gets a second column so it reads as a grabbed handle
            // rather than as one more 1 px line among the waveform
            if (f) {
                int ex2 = (elem == kl_loops()) ? ex + 1 : ex - 1;
                if (ex2 >= L_WX && ex2 < L_WX + L_WW)
                    TFT_drawLine(ex2, wy, ex2, wy + L_WH, c);
            }
        }
    }
    s_last_ph = -1;
}

static void draw_playhead(void)
{
    int wy = L_wy();
    is_voice_t *v = &inst.voice[0];
    int ph = -1;
    if (v->active && kl_z()->frames && inst.source == SRC_SAMPLE)
        ph = loop_x(v->pi);
    if (ph == s_last_ph) return;
    if (s_last_ph >= 0) wave_col(s_last_ph);
    if (ph >= 0) TFT_drawLine(ph, wy, ph, wy + L_WH, PH_COL);
    s_last_ph = ph;
}

// ---- a knob dial: ring + pointer, label + value (lifted from Synth) --------
static void dial(int cx, int cy, int r, float v01, const char *lab, const char *val, bool live, int hi)
{
    int fh = TFT_getfontheight();
    v01 = clampf(v01, 0.0f, 1.0f);
    _bg = TFT_BLACK;
    // clear generously: the pointer now ESCAPES past the ring (to r+7) and the
    // focus ring sits at r+4 — cover both + the label row so nothing is stranded
    int m = r + 8;
    CLEAR_RECT(cx - m, cy - m, m * 2, m + r + fh + 8);
    if (hi) {                                          // encoder-nav focus ring
        color_t hc = hi == 2 ? (color_t){130, 255, 150} : (color_t){150, 150, 170};
        TFT_drawCircle(cx, cy, r + 3, hc);
        if (hi == 2) TFT_drawCircle(cx, cy, r + 4, hc);   // thicker while editing
    }
    color_t ring = live ? (color_t){0, 150, 220} : (color_t){70, 70, 80};
    TFT_drawCircle(cx, cy, r, ring);
    // pointer that ESCAPES the ring: a radial tick from just inside the rim to
    // past it, leaving the centre free for the value readout
    float ang = (-135.0f + v01 * 270.0f) * 0.01745329f;
    float sn = sinf(ang), cs = cosf(ang);
    color_t ncol = live ? (color_t){255, 255, 255} : (color_t){175, 175, 185};
    TFT_drawLine(cx + (int)(sn * (r - 3)), cy - (int)(cs * (r - 3)),
                 cx + (int)(sn * (r + 7)), cy - (int)(cs * (r + 7)), ncol);
    // value in the MIDDLE of the dial
    _fg = TFT_WHITE;
    TFT_print((char *)val, cx - TFT_getStringWidth((char *)val) / 2, cy - fh / 2);
    // label stays BELOW the circle
    _fg = (color_t){130, 130, 140};
    TFT_print((char *)lab, cx - TFT_getStringWidth((char *)lab) / 2, cy + r + 4);
}

static int dial_cy(void) { return 191; }   // along the BOTTOM since 12-23, over the knobs (was L_wy() + L_WH + 36, between wave and panel);   // +8 lower: room for the bigger dials' escaping needle above

static unsigned dial_sig(int i)
{
    switch (i) {
        case 0:  return (unsigned)((inst.start_frac + inst.shape * 3.0f + inst.fm_index + inst.fold * 5.0f + inst.wpos * 7.0f) * 1000.0f + (float)inst.wave_frames) * 17u + (unsigned)inst.source * 7919u + (inst.mtx.live[ISM_START]  ? 1u : 0u) + (unsigned)klive_focus(1) * 3u;
        case 3:  return (unsigned)(inst.cutoff_base) * 131u          + (inst.mtx.live[ISM_CUTOFF] ? 2u : 0u) + (unsigned)klive_focus(4) * 3u;
        case 2:  return (unsigned)(inst.res01 * 1000.0f) * 29u       + (inst.mtx.live[ISM_RES]    ? 4u : 0u) + (unsigned)klive_focus(3) * 3u;
        default: return (unsigned)(inst.env_to_cut * 1000.0f) * 41u  + (inst.mtx.live[ISM_ENVCUT] ? 8u : 0u) + (unsigned)klive_focus(2) * 3u + (unsigned)inst.env2_dest * 9973u;
    }
}
// one dial on its own, so a knob move repaints ONE dial (~5k px), not four
static void draw_dial(int i)
{
    int cy = dial_cy(), r = 24;
    static const int cx[4] = { 40, 120, 200, 280 };   // recentred + slightly tighter for the bigger dials
    char v[16];
    switch (i) {
        case 0:
            // K5 is the source's own control: where a sample starts, or an oscillator's timbre
            if (inst.source == SRC_FM)      { snprintf(v, sizeof(v), "%.1f", inst.fm_index); dial(cx[0], cy, r, inst.fm_index / 8.0f, "fm idx", v, inst.mtx.live[ISM_START], klive_focus(1)); }
            else if (inst.source == SRC_WT && inst.wave_frames > 1) {      // a table: K5 scans it, shown as the frame number
                snprintf(v, sizeof(v), "%d", (int)(inst.wpos * (float)(inst.wave_frames - 1) + 0.5f) + 1);
                dial(cx[0], cy, r, inst.wpos, "wave", v, inst.mtx.live[ISM_START], klive_focus(1));
            }
            else if (inst.source == SRC_WT) { snprintf(v, sizeof(v), "%.0f%%", inst.fold * 100.0f); dial(cx[0], cy, r, inst.fold, "fold", v, inst.mtx.live[ISM_START], klive_focus(1)); }
            else if (inst.source == SRC_VA) { snprintf(v, sizeof(v), "%.0f%%", inst.shape * 100.0f); dial(cx[0], cy, r, inst.shape, "shape", v, inst.mtx.live[ISM_START], klive_focus(1)); }
            else { snprintf(v, sizeof(v), "%.0f%%", inst.start_frac * 100.0f);
                   dial(cx[0], cy, r, inst.start_frac, "start", v, inst.mtx.live[ISM_START], klive_focus(1)); }
            break;
        case 3: {                                  // K8 cutoff
            float cv = logf(inst.cutoff_base / 10.0f) / logf(600.0f);
            if (inst.cutoff_base >= 1000.0f) snprintf(v, sizeof(v), "%.1fk", inst.cutoff_base / 1000.0f);
            else                             snprintf(v, sizeof(v), "%.0f", inst.cutoff_base);
            dial(cx[3], cy, r, cv, "cut", v, inst.mtx.live[ISM_CUTOFF], klive_focus(4));
            break;
        }
        case 2:
            snprintf(v, sizeof(v), "%.0f%%", inst.res01 * 100.0f);
            dial(cx[2], cy, r, inst.res01, "res", v, inst.mtx.live[ISM_RES], klive_focus(3));
            break;
        default:
            snprintf(v, sizeof(v), "%.0f%%", inst.env_to_cut * 100.0f);
            dial(cx[1], cy, r, inst.env_to_cut, inst.env2_dest == E2_PITCH ? "env>p" : inst.env2_dest == E2_TIMBRE ? "env>t" : "env>f", v, inst.mtx.live[ISM_ENVCUT], klive_focus(2));
            break;
    }
    s_sig_dial[i] = dial_sig(i);
}
static void draw_dials(void) { for (int i = 0; i < 4; i++) draw_dial(i); }
static int draw_dials_changed(void)
{
    int n = 0;
    for (int i = 0; i < 4; i++) if (dial_sig(i) != s_sig_dial[i]) { draw_dial(i); n++; }
    return n;
}

// ---- ADSR curve (lifted from Synth) ----------------------------------------
// TWO ENVELOPES SIDE BY SIDE (12-23, Arlo): the amp envelope on the left, envelope 2 on the right, each with its
// name in its upper right corner. There is no title row any more, so the graphs have its height too. The left
// name is the strip's header (press it: the LFO view); the right name is envelope 2's DESTINATION (click in, turn).
#define ENV_X 8
#define ENV_TOP 111                     // (99 and 54 tall for an hour: Arlo, shorter graphs, the wave and the title got the rows)
#define ENV_H 40
static const char *e2_name(void) { return inst.env2_dest == E2_PITCH ? "PIT" : inst.env2_dest == E2_TIMBRE ? "TMB" : "FLT"; }
static void draw_env(int x, int w, const char *name, int name_focus, float ta, float td, float sus, float tr, int pt)
{
    const int y = ENV_TOP, h = ENV_H;
    // the name: plain text in the graph's own upper right corner, hard against its edges (Arlo 12-23; it ran
    // down the left edge for an hour). The sustain plateau and release pass under it.
    TFT_setFont(DEF_SMALL_FONT, NULL);
    _fg = name_focus == 2 ? (color_t){130, 255, 150} : name_focus == 1 ? (color_t){160, 240, 255} : (color_t){110, 110, 120};
    TFT_print((char *)name, x + w - TFT_getStringWidth((char *)name), y);
    TFT_setFont(DEFAULT_FONT, NULL);
    const int gx = x, gw = w;
    float tsum = ta + td + tr; if (tsum < 1e-4f) tsum = 1e-4f;
    const float body = (float)(gw - 4) * 0.72f;                     // A+D+R share 72%, the sustain plateau the rest
    const int aw = (int)(body * ta / tsum), dw = (int)(body * td / tsum), rw = (int)(body * tr / tsum);
    const int sw = (gw - 4) - aw - dw - rw;
    const int xb = gx + 2, yb = y + h - 3, yt = y + 3;
    const int ys = yb - (int)(sus * (float)(yb - yt));
    const color_t col = pt >= 0 ? (color_t){60, 200, 120} : (color_t){30, 96, 58};   // bright while one of its points is picked
    const int x1 = xb + aw, x2 = x1 + dw, x3 = x2 + sw, x4 = x3 + rw;
    for (int o = 0; o < 3; o++) {                                     // 2 px, offset in x AND y so the steep attack thickens too
        int dx = (o == 2) ? 1 : 0, dy = (o == 1) ? 1 : 0;
        TFT_drawLine(xb + dx, yb + dy, x1 + dx, yt + dy, col);
        TFT_drawLine(x1 + dx, yt + dy, x2 + dx, ys + dy, col);
        TFT_drawLine(x2 + dx, ys + dy, x3 + dx, ys + dy, col);
        TFT_drawLine(x3 + dx, ys + dy, x4 + dx, yb + dy, col);
    }
    if (pt >= 0) {                                                    // the picked point: a dot, kept inside the panel
        int mx = pt == 0 ? x1 : pt == 1 ? x2 : pt == 2 ? x3 : x4, my = pt == 0 ? yt : pt == 3 ? yb : ys;
        const int r = s_live_edit ? 5 : 4;
        if (mx + r > gx + gw - 1) mx = gx + gw - 1 - r;
        if (mx - r < gx) mx = gx + r;
        if (my + r > y + h - 1) my = y + h - 1 - r;
        if (my - r < y) my = y + r;
        TFT_fillCircle(mx, my, r, s_live_edit ? (color_t){130, 255, 150} : (color_t){70, 255, 130});
    }
}
static void draw_adsr(void)
{
    const int w = _width - 16, half = w / 2;
    _bg = TFT_BLACK; CLEAR_RECT(ENV_X, ENV_TOP - 2, w, ENV_H + 4);
    const int k = (s_live_sel >= KL_PARAM0 && s_live_sel < kl_loops()) ? s_live_sel - KL_PARAM0 : -1;
    const int ed = s_live_edit ? 2 : 1;
    draw_env(ENV_X, half - 3, "AMP", s_live_sel == KL_BOTTOM ? ed : 0, inst.atk, inst.dec, inst.sus, inst.rel, (k >= 0 && k < 4) ? k : -1);
    draw_env(ENV_X + half + 3, half - 3, e2_name(), k == 8 ? ed : 0, inst.atk2, inst.dec2, inst.sus2, inst.rel2, (k >= 4 && k < 8) ? k - 4 : -1);
}

static unsigned adsr_sig(void)
{
    return (unsigned)(inst.atk*1000)*7u + (unsigned)(inst.dec*1000)*13u
         + (unsigned)(inst.sus*1000)*17u + (unsigned)(inst.rel*1000)*19u
         + (unsigned)(inst.atk2*1000)*23u + (unsigned)(inst.dec2*1000)*29u
         + (unsigned)(inst.sus2*1000)*31u + (unsigned)(inst.rel2*1000)*37u + (unsigned)inst.env2_dest * 41u;
}

// ---- LFO section: the other view of the bottom strip ------------------------
// Same rect as the ADSR graph, and the same five cells as Synth. "div" is a
// clock division when sync is on and a free rate in Hz when it is off — the
// cell relabels itself rather than showing a dead control.
static void draw_lfo(void)
{
    int x = 8, y = ENV_TOP + 8, w = _width - 16;
    _bg = TFT_BLACK; CLEAR_RECT(ENV_X, ENV_TOP - 2, w, ENV_H + 4);      // (the envelope view's rect)

    int tf = (s_live_sel == KL_BOTTOM);
    _fg = tf ? (s_live_edit ? (color_t){130,255,150} : (color_t){160,240,255}) : (color_t){110,110,120};
    TFT_setFont(DEF_SMALL_FONT, NULL);         // (small since 12-23: the strip is 40 rows, title + names + values must fit)
    TFT_print("LFO", x, ENV_TOP - 1);
    // the live tempo sits next to the title so sync is legible at a glance
    float bpm = clock_core_beat_bpm();
    _fg = (color_t){70,70,80};
    TFT_setFont(DEF_SMALL_FONT, NULL);
    char t[28];
    if (inst.lfo_sync) snprintf(t, sizeof(t), bpm > 0 ? "clk %.1f" : "no clock", bpm);
    else               snprintf(t, sizeof(t), "free");
    TFT_print(t, x + 34, ENV_TOP - 1);
    TFT_setFont(DEFAULT_FONT, NULL);

    static const char *lab[KL_LFO_N] = { "sync", "div", "shape", "amt", "dest" };
    char val[KL_LFO_N][12];
    snprintf(val[0], 12, "%s", inst.lfo_sync ? "on" : "off");
    if (inst.lfo_sync) snprintf(val[1], 12, "%s", lfo_div_name(inst.lfo_div));
    else               snprintf(val[1], 12, "%.1fHz", inst.lfo_rate);
    snprintf(val[2], 12, "%s", lfo_shape_name(inst.lfo_shape));
    snprintf(val[3], 12, "%.0f%%", inst.lfo_depth * 100.0f);
    snprintf(val[4], 12, "%s", inst.lfo_dest == LFO_CUT ? "cutoff"
                             : inst.lfo_dest == LFO_PITCH ? "pitch" : inst.lfo_dest == LFO_TIMBRE ? "timbre" : "off");

    int cw = w / KL_LFO_N;
    for (int i = 0; i < KL_LFO_N; i++) {
        int cx = x + i * cw + cw / 2, f = (s_live_sel == KL_PARAM0 + KL_ENV_N + i);
        _fg = f ? (color_t){130,130,140} : (color_t){80,80,90};
        TFT_setFont(DEF_SMALL_FONT, NULL);
        int lw = TFT_getStringWidth((char*)lab[i]);
        TFT_print((char*)lab[i], cx - lw / 2, y + 2);
        TFT_setFont(DEFAULT_FONT, NULL);
        // a dest of "off" means the LFO is audible nowhere — say so by dimming
        bool dim = (inst.lfo_dest == LFO_OFF) && i != 4;
        _fg = f ? (s_live_edit ? (color_t){130,255,150} : (color_t){160,240,255})
                : dim ? (color_t){70,70,80} : (color_t){190,190,200};
        int vw = TFT_getStringWidth(val[i]);
        TFT_print(val[i], cx - vw / 2, y + 16);
    }
}
static unsigned lfo_sig(void)
{
    return (unsigned)inst.lfo_sync * 3u + (unsigned)inst.lfo_div * 7u
         + (unsigned)inst.lfo_shape * 13u + (unsigned)(inst.lfo_depth * 1000.0f) * 17u
         + (unsigned)inst.lfo_dest * 19u + (unsigned)(inst.lfo_rate * 100.0f) * 23u;
}
// one entry point for the bottom strip, whichever view it is showing
static void draw_bottom(void) { if (s_env_view) draw_lfo(); else draw_adsr(); }
static unsigned bottom_sig(void) { return s_env_view ? lfo_sig() : adsr_sig(); }
// the strip follows the encoder: in the LFO's cells it shows the LFO, in the envelopes' the envelopes; elsewhere it stays
static void klive_follow_view(void)
{
    const int k = s_live_sel - KL_PARAM0;
    const int want = (k >= KL_ENV_N && k < KL_ENV_N + KL_LFO_N) ? 1 : (k >= 0 && k < KL_ENV_N) ? 0 : s_env_view;
    s_env_view = want;          // (set only: klive_repaint, called next, draws the strip once)
}
static unsigned wave_sig(void)
{
    unsigned h = kl_z()->frames * 2654435761u;
    if (inst.source != SRC_SAMPLE)      // an oscillator: its picture follows the source and what shapes it
        return (unsigned)inst.source * 977u + (unsigned)(inst.shape * 200.0f) * 31u + (unsigned)(inst.fm_ratio * 100.0f) * 53u
             + (unsigned)(inst.fm_index * 50.0f) * 131u + (unsigned)klive_focus(0) * 7u
             + (unsigned)(inst.wpos * (float)(inst.wave_frames > 1 ? inst.wave_frames - 1 : 0) + 0.5f) * 8191u + (unsigned)inst.wave_len * 13u;
    h ^= kl_z()->loop_start * 40503u;
    h ^= kl_z()->loop_end * 2246822519u;
    h ^= (unsigned)kl_z()->loop_mode * 7u;
    // edit_zone explicitly: two zones holding the SAME sample (a duplicate, or a
    // set built from one file) hash identically on every other field, so without
    // this the strip would not repaint when you moved between them
    h ^= (unsigned)kl_zone_idx() * 2654435789u;
    h ^= (unsigned)inst.nzones * 40961u;
    for (const char *p = kl_z()->sample; *p; p++) h = h * 31u + (unsigned)*p;
    return h;
}

static void live_full_redraw(void)
{
    TFT_resetclipwin();
    TFT_fillScreen(TFT_BLACK);
    _bg = TFT_BLACK; _fg = TFT_WHITE;
    s_skip_clear = true;                 // the screen is already black
    draw_header();  s_sig_hdr = hdr_sig();
    draw_wave();    s_sig_wave = wave_sig();
    draw_playhead();
    draw_dials();
    draw_bottom();    s_sig_adsr = bottom_sig();
    s_skip_clear = false;
    // (no hint line since 12-23, as on Synth; its rows went to the wave)
}

// edit the focused element by a detent (dials re-arm knob takeover so the value
// sticks until a physical knob is moved)
static void klive_edit(int dir)
{
    float d = (float)dir;
    switch (s_live_sel) {
        case 1: inst.start_frac  = clampf(inst.start_frac + d * 0.02f, 0.0f, 0.99f); break;
        case 4: inst.cutoff_base = clampf(inst.cutoff_base * (dir > 0 ? 1.06f : 0.94f), 30.0f, 12000.0f); break;
        case 3: inst.res01       = clampf(inst.res01 + d * 0.05f, 0.0f, 1.0f); break;
        case 2: inst.env_to_cut  = clampf(inst.env_to_cut + d * 0.05f, 0.0f, 1.0f); break;
        case KL_SAMPLE:                   // the SOURCE (12-23): sample, or one of the three oscillators
            inst.source = (inst.source + SRC_N + dir) % SRC_N;
            cvmtx_rearm(&inst.mtx);       // K5 means something else now
            break;
        case KL_BOTTOM: break;            // header: press switches view, turning does nothing
        default: {
            // the bottom strip's params, then the two loop edges after them
            if (s_live_sel >= KL_PARAM0 && s_live_sel < kl_loops()) {
                int k = s_live_sel - KL_PARAM0;
                if (k < KL_ENV_N) {                      // the envelopes
                    switch (k) {
                        case 0: inst.atk = clampf(inst.atk + d * 0.005f, 0.0005f, 2.0f); break;
                        case 1: inst.dec = clampf(inst.dec + d * 0.01f, 0.001f, 2.0f); break;
                        case 2: inst.sus = clampf(inst.sus + d * 0.05f, 0.0f, 1.0f); break;
                        case 3: inst.rel = clampf(inst.rel + d * 0.02f, 0.001f, 3.0f); break;
                        case 4: inst.atk2 = clampf(inst.atk2 + d * 0.005f, 0.0005f, 2.0f); break;
                        case 5: inst.dec2 = clampf(inst.dec2 + d * 0.01f, 0.001f, 2.0f); break;
                        case 6: inst.sus2 = clampf(inst.sus2 + d * 0.05f, 0.0f, 1.0f); break;
                        case 7: inst.rel2 = clampf(inst.rel2 + d * 0.02f, 0.001f, 3.0f); break;
                        case 8: inst.env2_dest = (inst.env2_dest + E2_N + dir) % E2_N; break;
                    }
                } else {                                 // the LFO's cells
                    switch (k - KL_ENV_N) {
                        case 0: inst.lfo_sync = !inst.lfo_sync; break;
                        case 1:
                            // one cell, two controls: a division when synced, a
                            // free rate when not — the cell relabels itself
                            if (inst.lfo_sync) { inst.lfo_div += dir;
                                                 if (inst.lfo_div < 0) inst.lfo_div = LFO_DIV_N - 1;
                                                 if (inst.lfo_div >= LFO_DIV_N) inst.lfo_div = 0; }
                            else inst.lfo_rate = clampf(inst.lfo_rate + d * 0.25f, 0.05f, 20.0f);
                            break;
                        case 2: inst.lfo_shape += dir;
                                if (inst.lfo_shape < 0) inst.lfo_shape = LFO_SHAPE_N - 1;
                                if (inst.lfo_shape >= LFO_SHAPE_N) inst.lfo_shape = 0;
                                break;
                        case 3: inst.lfo_depth = clampf(inst.lfo_depth + d * 0.05f, 0.0f, 1.0f); break;
                        case 4: inst.lfo_dest += dir;
                                if (inst.lfo_dest < 0) inst.lfo_dest = LFO_TIMBRE;
                                if (inst.lfo_dest > LFO_TIMBRE) inst.lfo_dest = LFO_OFF;
                                break;
                    }
                }
                break;
            }
            // the two loop edges
            is_zone_t *z = kl_z();
            if (!z->frames) break;
            // ONE DETENT ~= ONE PIXEL of the strip. This is the by-eye control —
            // the fixed 10 ms step Setup uses is 0.13 px on a 22 s sample, so the
            // box would not visibly move however long you turned. Floored at ~5 ms
            // so a very short sample does not become impossible to place finely.
            long step = (long)(z->frames / (uint32_t)L_WW);
            long floor_step = IS_RATE / 200;
            if (step < floor_step) step = floor_step;
            if (s_live_sel == kl_loops()) {
                long v = (long)z->loop_start + dir * step;
                if (v < 0) v = 0;
                if (v > (long)z->loop_end - 64) v = (long)z->loop_end - 64;
                if (v < 0) v = 0;
                v = (long)keys_snap_zero(z, (uint32_t)v);       // declick the seam
                if (v >= (long)z->loop_end) v = (long)z->loop_end - 64;
                if (v < 0) v = 0;
                z->loop_start = (uint32_t)v;
            } else {
                long v = (long)z->loop_end + dir * step;
                if (v < (long)z->loop_start + 64) v = (long)z->loop_start + 64;
                if (v > (long)z->frames) v = (long)z->frames;
                v = (long)keys_snap_zero(z, (uint32_t)v);
                if (v > (long)z->frames) v = (long)z->frames;
                if (v <= (long)z->loop_start) v = (long)z->loop_start + 64;
                z->loop_end = (uint32_t)v;
            }
        } break;
    }
    if (s_live_sel >= 1 && s_live_sel <= 4) cvmtx_rearm(&inst.mtx);   // re-arm takeover
}

// redraw the interactive elements (focus rings + values), no full-screen clear
// header tag signature: zone + gate (colour) + focus; the NOTE is its own field
static unsigned hdr_sig(void)
{
    return (unsigned)kl_zone_idx() * 17u + (inst.voice[0].active ? 7u : 0u)
         + (unsigned)klive_focus(0) * 3u + (kl_is_loop(s_live_sel) ? 1000u + (unsigned)s_live_sel : 0u)
         + (unsigned)kl_z()->loop_mode * 29u + (unsigned)inst.nzones * 5u;
}

// repaint the element that lost focus and the one that gained it (or just the
// focused one on an edit). 0 = tag + wave colour, 1..4 dials, 5..8 ADSR,
// 9..10 loop edges (tag text + wave edges).
static void klive_repaint_el(int e)
{
    if (e == kl_title())         { draw_header(); s_sig_hdr = hdr_sig(); }
    else if (e == 0 || kl_is_loop(e)) { draw_tag(true); s_sig_hdr = hdr_sig(); draw_wave(); s_sig_wave = wave_sig(); draw_playhead(); }
    else if (e <= 4)             { draw_dial(e - 1); }
    else                         { draw_bottom(); s_sig_adsr = bottom_sig(); }
}
static void klive_repaint(int prev_sel)
{
    klive_repaint_el(prev_sel);
    const bool both_strip = prev_sel > 4 && s_live_sel > 4 && !kl_is_loop(prev_sel) && !kl_is_loop(s_live_sel)
                         && prev_sel != kl_title() && s_live_sel != kl_title();      // (the strip was just drawn: not twice)
    if (s_live_sel != prev_sel && !both_strip) klive_repaint_el(s_live_sel);
    // an edit can move values other elements show
    draw_dials_changed();
    unsigned ws = wave_sig(); if (ws != s_sig_wave) { draw_wave(); s_sig_wave = ws; draw_playhead(); }
    unsigned as = bottom_sig(); if (as != s_sig_adsr) { draw_bottom(); s_sig_adsr = as; }
}

static int keys_live_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    switch (event) {
        case EV_ENTERED_MENU: s_scope_up = false; live_full_redraw(); break;
        case EV_TIMER_REPEATING_FAST: {
            // cheap + frequent: playhead + note readout ONLY. The heavy element
            // redraws (dials/wave/adsr) are gated to the SLOW tick below — knob/
            // CV ADC jitter was redrawing the dials every 300ms, and those TFT +
            // PSRAM shadow-framebuffer writes contend with the PSRAM audio path
            // (Arlo: "noise and eventual loss of audio on the keys live screen").
            if ((int)lroundf(inst.note_disp) != s_last_note) draw_note();   // the note field only
            unsigned hs = hdr_sig();
            if (hs != s_sig_hdr) { draw_tag(true); s_sig_hdr = hs; }       // zone / gate colour
            kl_sync_peaks();
            draw_playhead();
            if (inst.source != SRC_SAMPLE) {
                static uint8_t div;
                ui_fast_tick_request(40);                   // quick ticks on an oscillator patch: a note is seen as it starts
                const bool want = inst.voice[0].active;
                if (want != s_scope_up) {
                    s_scope_up = want;
                    if (want) scope_reset(&s_scope); else { draw_wave(); s_sig_wave = wave_sig(); }
                }
                if (s_scope_up && (++div & 1)) {            // the trace every other tick, as on Tape
                    const int hf = klive_focus(0);
                    static int8_t hf_was = -1;
                    if (hf != hf_was) { hf_was = (int8_t)hf; scope_recolor(&s_scope); }      // (a steady tone's columns do not move: repaint them in the new colour)
                    scope_draw_stand(&s_scope, &inst_scope, L_WX, L_wy(), L_WW, L_WH,
                                     hf == 2 ? (color_t){130, 255, 150} : hf == 1 ? (color_t){180, 225, 255} : (color_t){120, 190, 235},
                                     (color_t){24, 40, 52});
                }
            } else if (s_scope_up) { s_scope_up = false; draw_wave(); s_sig_wave = wave_sig(); }
            break;
        }
        case EV_TIMER_REPEATING_SLOW: {
            if ((int)lroundf(inst.note_disp) != s_last_note) draw_note();
            if (patch_hash() != s_patch_shown) { draw_header(); s_sig_hdr = hdr_sig(); }     // a patch was saved or loaded behind the page
            unsigned hs2 = hdr_sig();
            if (hs2 != s_sig_hdr) { draw_tag(true); s_sig_hdr = hs2; }
            kl_sync_peaks();
            unsigned ws = wave_sig();
            if (ws != s_sig_wave) { draw_wave(); s_sig_wave = ws; }
            draw_playhead();
            draw_dials_changed();                          // one dial per knob move, not four
            unsigned as = bottom_sig();
            if (as != s_sig_adsr) { draw_bottom(); s_sig_adsr = as; }
            break;
        }
        case EV_FWD: {
            int prev = s_live_sel;
            if (s_live_edit) klive_edit(+1);
            else do s_live_sel = (s_live_sel + 1) % klive_n(); while (kl_skip(s_live_sel));
            klive_follow_view();
            klive_repaint(prev);
            break;
        }
        case EV_BWD: {
            int prev = s_live_sel;
            if (s_live_edit) klive_edit(-1);
            else do s_live_sel = (s_live_sel + klive_n() - 1) % klive_n(); while (kl_skip(s_live_sel));
            klive_follow_view();
            klive_repaint(prev);
            break;
        }
        case EV_SHORT_PRESS:
            // (the wave element used to open the browser; since 12-23 it is the SOURCE: click in, turn to change it.
            //  Samples and wavetables load from Setup.)
            // Clicking INTO a loop edge turns looping on. Browsing to it only
            // shows you where the window sits (dim); committing to edit it is an
            // unambiguous statement that you want a loop, and without this the
            // control would silently do nothing until you went to Setup to arm it.
            // Reversible from Setup > Loop Mode, and the box appearing is the cue.
            if (s_live_sel == kl_title()) { s_live_edit = false; s_patch_from_live = true; return M_ISMP_PATCH; }
            // The SOURCE stop: the first click goes in (turn to change the source); the second, on a source that
            // plays a file, opens the browser for that file (Arlo 12-23). On VA / FM it just clicks out.
            if (s_live_edit && s_live_sel == KL_SAMPLE && (inst.source == SRC_SAMPLE || inst.source == SRC_WT)) {
                s_live_edit = false; s_browse_from_live = true;
                s_browse_wave = (inst.source == SRC_WT); s_browse_append = false;
                return M_ISMP_LOAD;
            }
            if (!s_live_edit && kl_is_loop(s_live_sel) && kl_z()->frames)
                kl_z()->loop_mode = LOOP_FWD;
            s_live_edit = !s_live_edit;                // click in / out of edit
            klive_repaint(s_live_sel);
            break;
        case EV_LONG_PRESS:
            if (s_live_edit) { s_live_edit = false; klive_repaint(s_live_sel); }   // escape edit
            else return M_ISMP_SETUP;                                    // leave Live
            break;
        default: break;
    }
    return 0;
}

// ---- Setup (shared framework) ----------------------------------------------
// Instrument params live here; all five effects moved to a dedicated FX
// sub-page (the "FX" action row) so this list stays readable.
// Rows are addressed by NAME, not by literal index. The value/adjust/action
// switches below used bare integers, and adding the Zone rows meant renumbering
// 24 cases across three of them by hand — where one wrong number silently makes
// a row edit a different parameter, which is invisible until someone turns it.
enum {
    KR_SOURCE = 0, KR_SHAPE, KR_FMR, KR_FMI, KR_FOLD, KR_WPOS, KR_LOADWAVE,
    KR_ZONE, KR_LOAD, KR_ADDZONE, KR_CLEARZONES,
    KR_ROOT, KR_FINE, KR_AUTOTUNE, KR_TUNELOAD,
    KR_BASE, KR_QUANT,
    KR_LOOPMODE, KR_LOOPSTART, KR_LOOPEND, KR_LOOPXFADE,
    KR_ATK, KR_DEC, KR_SUS, KR_REL, KR_ATK2, KR_DEC2, KR_SUS2, KR_REL2, KR_E2DEST, KR_ENVCUT, KR_GLIDE,
    KR_LFORATE, KR_LFODEPTH, KR_LFODEST, KR_LFOSYNC, KR_LFODIV, KR_LFOSHAPE,
    KR_LEVEL,
    KR_MATRIX, KR_FX1, KR_FX2, KR_FX3, KR_SAVE, KR_LOADPAT,
    KR_N
};

// Instrument params live here; all five effects moved to a dedicated FX
// sub-page (the "FX" action row) so this list stays readable. The four rows
// above Root act on ONE ZONE — the one the Zone row selects.
static const setup_item_t ks_setup_items[] = {
    {"Source",       ST_TOGGLE},
    {"Shape",        ST_RANGE},  {"FM Ratio",    ST_RANGE},  {"FM Index",  ST_RANGE},
    {"Fold",         ST_RANGE},  {"Wave Pos",    ST_RANGE},  {"Load Wave",   ST_ACTION},
    {"Zone",         ST_RANGE},  {"Load Sample", ST_ACTION},
    {"Add Zone",     ST_ACTION}, {"Clear Zones", ST_ACTION},
    {"Root Note",    ST_RANGE},  {"Fine",        ST_RANGE},
    {"Auto-Tune",    ST_ACTION}, {"Tune on Load", ST_TOGGLE},
    {"Base Note",    ST_RANGE},
    {"Quantize",     ST_TOGGLE},
    {"Loop Mode",    ST_TOGGLE}, {"Loop Start",  ST_RANGE},
    {"Loop End",     ST_RANGE},  {"Loop Xfade",  ST_RANGE},
    {"Attack",       ST_RANGE},  {"Decay",       ST_RANGE},  {"Sustain",   ST_RANGE},
    {"Release",      ST_RANGE},
    {"Env2 Attack",  ST_RANGE},  {"Env2 Decay",  ST_RANGE},  {"Env2 Sustain", ST_RANGE},
    {"Env2 Release", ST_RANGE},  {"Env2 Dest",   ST_TOGGLE},
    {"Env2 Amount",  ST_RANGE},  {"Glide",     ST_RANGE},
    {"LFO Rate",     ST_RANGE},  {"LFO Depth",   ST_RANGE},  {"LFO Dest",  ST_TOGGLE},
    {"LFO Sync",     ST_TOGGLE}, {"LFO Div",     ST_TOGGLE},  {"LFO Shape", ST_TOGGLE},
    {"Level",        ST_RANGE},
    {"CV Matrix",    ST_ACTION},
    {"FX1",          ST_ACTION}, {"FX2",         ST_ACTION}, {"FX3 Reverb", ST_ACTION},
    {"Save Patch",   ST_ACTION}, {"Load Patch",  ST_ACTION},
};
_Static_assert(sizeof(ks_setup_items) / sizeof(ks_setup_items[0]) == KR_N,
               "ks_setup_items and the KR_* enum must stay in step");

// last saved patch id, shown inline on the Save Patch row as confirmation
static char s_last_saved[12];

static int s_cur_slot = 0;      // which FX slot the shared FX sub-page is editing
static int s_setup_return = -1; // Setup row to restore on return from a sub-page
// Load Sample REPLACES the whole set, Add Zone APPENDS — same browser, and this
// says which one asked for it. Cleared as soon as the browser returns so a later
// plain load can never inherit it.
// (s_browse_append / s_browse_wave, the latter for Load Wave, are declared at the top)

// ONLY THE ROWS THE SOURCE USES are listed (12-23): a sample patch has no Shape, an oscillator no zones or loop.
static setup_item_t s_ks_rows[KR_N];
static uint8_t s_ks_map[KR_N];
static setup_menu_t ks_setup;
static bool kr_shown(int r)
{
    const int src = inst.source;
    switch (r) {
        case KR_SHAPE: return src == SRC_VA;
        case KR_FMR: case KR_FMI: return src == SRC_FM;
        case KR_FOLD: case KR_LOADWAVE: return src == SRC_WT;
        case KR_WPOS: return src == SRC_WT && inst.wave_frames > 1;
        case KR_ZONE: case KR_LOAD: case KR_ADDZONE: case KR_CLEARZONES: case KR_ROOT: case KR_FINE: case KR_AUTOTUNE: case KR_TUNELOAD:
        case KR_LOOPMODE: case KR_LOOPSTART: case KR_LOOPEND: case KR_LOOPXFADE: return src == SRC_SAMPLE;
        default: return true;
    }
}
static void ks_rebuild(void)
{
    int n = 0;
    for (int r = 0; r < KR_N; r++) if (kr_shown(r)) { s_ks_rows[n] = ks_setup_items[r]; s_ks_map[n++] = (uint8_t)r; }
    ks_setup.n = n;
    if (ks_setup.pos >= n) ks_setup.pos = n - 1;
}
static int ks_pos_of(int r) { for (int i = 0; i < ks_setup.n; i++) if (s_ks_map[i] == r) return i; return 0; }

static void ks_val(int i, char *v, size_t n)
{
    is_zone_t *z = ks_z();
    char nm[12];
    if (i < 0 || i >= ks_setup.n) { v[0] = 0; return; }
    i = s_ks_map[i];
    switch (i) {
        case KR_SOURCE: snprintf(v, n, "%s", inst.source == SRC_VA ? "Osc VA" : inst.source == SRC_FM ? "Osc FM" : inst.source == SRC_WT ? "Wavetable" : "Sample"); break;
        case KR_SHAPE: snprintf(v, n, "%.0f%%", inst.shape * 100.0f); break;
        case KR_FMR: snprintf(v, n, "%.2f", inst.fm_ratio); break;
        case KR_FMI: snprintf(v, n, "%.1f", inst.fm_index); break;
        case KR_FOLD: snprintf(v, n, "%.0f%%", inst.fold * 100.0f); break;
        case KR_WPOS: snprintf(v, n, "%d / %d", (int)(inst.wpos * (float)(inst.wave_frames - 1) + 0.5f) + 1, inst.wave_frames); break;
        case KR_LOADWAVE: snprintf(v, n, "%s", inst.wave_name[0] ? inst.wave_name : "(none)"); break;
        case KR_ZONE:
            if (inst.nzones <= 0) { snprintf(v, n, "(empty)"); break; }
            snprintf(v, n, "%d/%d %s", inst.edit_zone + 1, inst.nzones,
                     z->sample[0] ? z->sample : "(none)");
            break;
        case KR_LOAD: snprintf(v, n, "%s", z->sample[0] ? z->sample : "(none)"); break;
        case KR_ADDZONE:
            snprintf(v, n, "%s", inst.nzones >= IS_MAX_ZONES ? "full" : "add >");
            break;
        case KR_CLEARZONES:
            // says what it will actually do, so it is never a surprise
            if (inst.nzones > 1) snprintf(v, n, "drop %d >", inst.nzones - 1);
            else                 snprintf(v, n, "-");
            break;
        case KR_ROOT: note_name_midi(z->root, nm, sizeof(nm)); snprintf(v, n, "%s (%d)", nm, z->root); break;
        case KR_FINE: snprintf(v, n, "%+d c", (int)lroundf(z->fine * 100.0f)); break;
        case KR_AUTOTUNE: {   // the zone's OWN verdict + WHERE it came from, so a
                    // name-derived tuning never passes for a heard one. Per zone:
                    // inst.tune_src only holds the last LOAD's verdict, which says
                    // nothing about zone 2 of 6.
                    char hn[12];
                    // tune_hz/tune_conf are per-LOAD, not per-zone, so they may
                    // describe a different zone than the one on screen
                    bool cur = (inst.edit_zone == inst.last_tuned_zone);
                    switch (z->tune_src) {
                        case TUNE_NAME:
                            pitch_note_name(z->tune_hint, nm, sizeof(nm));
                            snprintf(v, n, "%s (name)", nm);
                            break;
                        case TUNE_CONFLICT:
                            note_name_midi(z->root, nm, sizeof(nm));
                            if (z->tune_hint >= 0) {
                                pitch_note_name(z->tune_hint, hn, sizeof(hn));
                                snprintf(v, n, "%s %+dc !%s", nm, (int)lroundf(z->fine * 100.0f), hn);
                            } else {
                                snprintf(v, n, "%s %+dc !name", nm, (int)lroundf(z->fine * 100.0f));
                            }
                            break;
                        case TUNE_AUDIO:
                        case TUNE_BOTH:
                            note_name_midi(z->root, nm, sizeof(nm));
                            snprintf(v, n, "%s %+dc%s", nm, (int)lroundf(z->fine * 100.0f),
                                     z->tune_src == TUNE_BOTH ? " (nm oct)" : "");
                            break;
                        default:
                            if (cur && inst.tune_hz > 0.0f) {   // heard something, too weak to apply
                                pitch_result_t r = { .hz = inst.tune_hz };
                                pitch_from_hz(inst.tune_hz, &r);
                                pitch_note_name(r.midi, nm, sizeof(nm));
                                snprintf(v, n, "unsure (%s?)", nm);
                            } else snprintf(v, n, "run >");
                            break;
                    }
                } break;
        case KR_TUNELOAD: snprintf(v, n, "%s", inst.autotune_load ? "ON" : "OFF"); break;
        case KR_BASE: note_name_midi(inst.base_note, nm, sizeof(nm)); snprintf(v, n, "%s (%d)", nm, inst.base_note); break;
        case KR_QUANT: snprintf(v, n, "%s", inst.quantize ? "ON" : "OFF"); break;
        case KR_LOOPMODE: snprintf(v, n, "%s", z->loop_mode == LOOP_FWD ? "Fwd" : "Off"); break;
        case KR_LOOPSTART: snprintf(v, n, "%u ms", (unsigned)((uint64_t)z->loop_start * 1000 / IS_RATE)); break;
        case KR_LOOPEND: snprintf(v, n, "%u ms", (unsigned)((uint64_t)z->loop_end * 1000 / IS_RATE)); break;
        case KR_LOOPXFADE: snprintf(v, n, "%u ms", (unsigned)((uint64_t)z->loop_xfade * 1000 / IS_RATE)); break;
        case KR_ATK: snprintf(v, n, "%d ms", (int)(inst.atk * 1000.0f)); break;
        case KR_DEC: snprintf(v, n, "%d ms", (int)(inst.dec * 1000.0f)); break;
        case KR_SUS: snprintf(v, n, "%.0f%%", inst.sus * 100.0f); break;
        case KR_REL: snprintf(v, n, "%d ms", (int)(inst.rel * 1000.0f)); break;
        case KR_ATK2: snprintf(v, n, "%d ms", (int)(inst.atk2 * 1000.0f)); break;
        case KR_DEC2: snprintf(v, n, "%d ms", (int)(inst.dec2 * 1000.0f)); break;
        case KR_SUS2: snprintf(v, n, "%.0f%%", inst.sus2 * 100.0f); break;
        case KR_REL2: snprintf(v, n, "%d ms", (int)(inst.rel2 * 1000.0f)); break;
        case KR_E2DEST: snprintf(v, n, "%s", inst.env2_dest == E2_PITCH ? "pitch" : inst.env2_dest == E2_TIMBRE ? "timbre" : "filter"); break;
        case KR_ENVCUT: snprintf(v, n, "%.0f%%", inst.env_to_cut * 100.0f); break;
        case KR_GLIDE: snprintf(v, n, "%d ms", (int)(inst.glide * 1000.0f)); break;
        case KR_LFORATE: snprintf(v, n, "%.1f Hz", inst.lfo_rate); break;
        case KR_LFODEPTH: snprintf(v, n, "%.0f%%", inst.lfo_depth * 100.0f); break;
        case KR_LFODEST: snprintf(v, n, "%s", inst.lfo_dest == LFO_CUT ? "cutoff"
                                            : inst.lfo_dest == LFO_PITCH ? "pitch" : inst.lfo_dest == LFO_TIMBRE ? "timbre" : "off"); break;
        case KR_LFOSYNC: snprintf(v, n, "%s", inst.lfo_sync ? "ON" : "OFF"); break;
        case KR_LFODIV: snprintf(v, n, "%s", lfo_div_name(inst.lfo_div)); break;
        case KR_LFOSHAPE: snprintf(v, n, "%s", lfo_shape_name(inst.lfo_shape)); break;
        case KR_LEVEL: snprintf(v, n, "%.0f%%", inst.level * 100.0f); break;
        case KR_MATRIX: { int on = 0; for (int d = 0; d < ISM_N; d++) if (inst.mtx.src[d] >= 0) on++;
                   if (on) snprintf(v, n, "%d on >", on); else snprintf(v, n, "edit >"); break; }
        case KR_FX1: snprintf(v, n, "%s >", fxrack_slot_name(&inst_rk, 0)); break;
        case KR_FX2: snprintf(v, n, "%s >", fxrack_slot_name(&inst_rk, 1)); break;
        case KR_FX3: snprintf(v, n, "%s >", fxrack_slot_name(&inst_rk, 2)); break;
        case KR_SAVE: snprintf(v, n, "%s", s_last_saved[0] ? s_last_saved : "save >"); break;
        case KR_LOADPAT: snprintf(v, n, "load >"); break;
    }
}

static void ks_adj(int i, int dir)
{
    is_zone_t *z = ks_z();
    float d = (float)dir;
    long step = IS_RATE / 100;                        // ~10 ms for loop points
    if (i < 0 || i >= ks_setup.n) return;
    i = s_ks_map[i];
    switch (i) {
        case KR_SOURCE:
            inst.source = (inst.source + SRC_N + (dir < 0 ? -1 : 1)) % SRC_N;
            cvmtx_rearm(&inst.mtx);
            ks_rebuild();                              // other rows belong to the new source
            break;
        case KR_SHAPE: inst.shape = clampf(inst.shape + d * 0.05f, 0.0f, 1.0f); break;
        case KR_FMR: inst.fm_ratio = clampf(inst.fm_ratio + d * 0.25f, 0.25f, 16.0f); break;
        case KR_FMI: inst.fm_index = clampf(inst.fm_index + d * 0.25f, 0.0f, 8.0f); break;
        case KR_FOLD: inst.fold = clampf(inst.fold + d * 0.05f, 0.0f, 1.0f); break;
        case KR_WPOS: inst.wpos = clampf(inst.wpos + d / (float)(inst.wave_frames > 1 ? inst.wave_frames - 1 : 1), 0.0f, 1.0f); break;
        case KR_ZONE:
            // retargets every per-zone row AND the Live waveform, so the preview
            // has to be rebuilt or it keeps showing the previous zone's audio
            if (inst.nzones > 0) {
                inst.edit_zone = clampi(inst.edit_zone + dir, 0, inst.nzones - 1);
                keys_build_peaks();
            }
            break;
        case KR_ROOT: z->root = (uint8_t)clampi((int)z->root + dir, 12, 108); break;
        case KR_FINE: z->fine = clampf(z->fine + d * 0.02f, -1.0f, 1.0f); break;   // 2 cents/detent
        case KR_TUNELOAD: inst.autotune_load = !inst.autotune_load; break;
        case KR_BASE: inst.base_note = clampi(inst.base_note + dir, 12, 108); break;
        case KR_QUANT: inst.quantize = !inst.quantize; break;
        case KR_LOOPMODE: z->loop_mode = (z->loop_mode == LOOP_FWD) ? LOOP_OFF : LOOP_FWD; break;
        case KR_LOOPSTART: if (z->frames) {            // Loop Start (zero-cross snapped)
                    long ls = clampi((int)((long)z->loop_start + dir * step), 0, (int)z->loop_end - 64);
                    if (ls < 0) ls = 0;
                    ls = (long)keys_snap_zero(z, (uint32_t)ls);
                    if (ls >= (long)z->loop_end) ls = (long)z->loop_end - 64;
                    if (ls < 0) ls = 0;
                    z->loop_start = (uint32_t)ls;
                } break;
        case KR_LOOPEND: if (z->frames) {              // Loop End (zero-cross snapped)
                    long le = clampi((int)((long)z->loop_end + dir * step), (int)z->loop_start + 64, (int)z->frames);
                    le = (long)keys_snap_zero(z, (uint32_t)le);
                    if (le > (long)z->frames) le = (long)z->frames;
                    if (le <= (long)z->loop_start) le = (long)z->loop_start + 64;
                    z->loop_end = (uint32_t)le;
                } break;
        case KR_LOOPXFADE: z->loop_xfade = (uint32_t)clampi((int)z->loop_xfade + dir * (IS_RATE / 1000), 0, 4096); break;
        case KR_ATK: inst.atk = clampf(inst.atk + d * 0.005f, 0.0005f, 2.0f); break;
        case KR_DEC: inst.dec = clampf(inst.dec + d * 0.01f, 0.001f, 2.0f); break;
        case KR_SUS: inst.sus = clampf(inst.sus + d * 0.05f, 0.0f, 1.0f); break;
        case KR_REL: inst.rel = clampf(inst.rel + d * 0.02f, 0.001f, 3.0f); break;
        case KR_ATK2: inst.atk2 = clampf(inst.atk2 + d * 0.005f, 0.0005f, 2.0f); break;
        case KR_DEC2: inst.dec2 = clampf(inst.dec2 + d * 0.01f, 0.001f, 2.0f); break;
        case KR_SUS2: inst.sus2 = clampf(inst.sus2 + d * 0.05f, 0.0f, 1.0f); break;
        case KR_REL2: inst.rel2 = clampf(inst.rel2 + d * 0.02f, 0.001f, 3.0f); break;
        case KR_E2DEST: inst.env2_dest = (inst.env2_dest + E2_N + (dir < 0 ? -1 : 1)) % E2_N; break;
        case KR_ENVCUT: inst.env_to_cut = clampf(inst.env_to_cut + d * 0.05f, 0.0f, 1.0f); break;
        case KR_GLIDE: inst.glide = clampf(inst.glide + d * 0.02f, 0.0f, 2.0f); break;
        case KR_LFORATE: inst.lfo_rate = clampf(inst.lfo_rate + d * 0.25f, 0.05f, 20.0f); break;
        case KR_LFODEPTH: inst.lfo_depth = clampf(inst.lfo_depth + d * 0.05f, 0.0f, 1.0f); break;
        case KR_LFODEST: {
            inst.lfo_dest += dir;
            if (inst.lfo_dest < 0) inst.lfo_dest = LFO_TIMBRE;
            else if (inst.lfo_dest > LFO_TIMBRE) inst.lfo_dest = LFO_OFF;
        } break;
        case KR_LFOSYNC: inst.lfo_sync = !inst.lfo_sync; break;
        case KR_LFODIV: {
            inst.lfo_div += dir;
            if (inst.lfo_div < 0) inst.lfo_div = LFO_DIV_N - 1;
            else if (inst.lfo_div >= LFO_DIV_N) inst.lfo_div = 0;
        } break;
        case KR_LFOSHAPE: {
            inst.lfo_shape += dir;
            if (inst.lfo_shape < 0) inst.lfo_shape = LFO_SHAPE_N - 1;
            else if (inst.lfo_shape >= LFO_SHAPE_N) inst.lfo_shape = 0;
        } break;
        case KR_LEVEL: inst.level = clampf(inst.level + d * 0.05f, 0.0f, 1.0f); break;
    }
}

static int ks_action(int i)
{
    if (i < 0 || i >= ks_setup.n) return 0;
    i = s_ks_map[i];
    if (i == KR_LOADWAVE) { s_browse_wave = true; s_browse_append = false; s_setup_return = KR_LOADWAVE; return M_ISMP_LOAD; }
    if (i == KR_LOAD)     { s_browse_append = false; s_browse_wave = false; return M_ISMP_LOAD; }
    if (i == KR_ADDZONE) {
        if (inst.nzones >= IS_MAX_ZONES) return 0;    // row already reads "full"
        s_browse_append = true; s_browse_wave = false;
        return M_ISMP_LOAD;
    }
    if (i == KR_CLEARZONES) {
        // Drops zones 1..n-1 and KEEPS zone 0, rather than emptying the machine.
        // A single click that leaves Keys silent with no undo is not a thing to
        // put on a menu; a full reset is what Load Sample already does.
        keys_keep_first_zone();
        keys_build_peaks();
        return 0;
    }
    if (i == KR_AUTOTUNE) { keys_autotune(); return 0; }   // detect + apply; row shows the verdict
    if (i == KR_MATRIX) { s_setup_return = KR_MATRIX; return M_ISMP_MATRIX; }
    if (i == KR_FX1) { s_setup_return = KR_FX1; s_cur_slot = 0; return M_ISMP_FX; }
    if (i == KR_FX2) { s_setup_return = KR_FX2; s_cur_slot = 1; return M_ISMP_FX; }
    if (i == KR_FX3) { s_setup_return = KR_FX3; s_cur_slot = 2; return M_ISMP_FX; }
    if (i == KR_SAVE) {                  // Save Patch: mint + write, stay on Setup
        if (keys_patch_save(s_last_saved, sizeof(s_last_saved)) != 0)
            snprintf(s_last_saved, sizeof(s_last_saved), "err");
        return 0;                        // framework redraws -> row shows the id
    }
    if (i == KR_LOADPAT) return M_ISMP_PATCH;    // Load Patch -> patch browser
    return 0;
}

static setup_menu_t ks_setup = {
    .items = s_ks_rows,
    .n = 0,                       // set by ks_rebuild()
    .title = "Synth Setup",
    .aff_label = "Machine", .aff_target = M_MORE,
    .live_target = M_ISMP_LIVE,
    .render = ks_val, .adjust = ks_adj, .action = ks_action,
};

// ---- FX sub-page: all five effects, reached from the Setup "FX" row --------
// ===== FX rack: the FX sub-page edits ONE slot (s_cur_slot); rows/params come
// from the shared fxrack module. FX1/FX2 generic, FX3 = reverb. ==============
#define KFX_MAXROWS FXRACK_MAXROWS
static setup_item_t s_kfx_items[KFX_MAXROWS];
static int8_t s_kfx_param[KFX_MAXROWS];
static int s_kfx_n;
static setup_menu_t ks_fx;   // defined below

static void kfx_rebuild(void){
    s_kfx_n = fxrack_menu_rows(&inst_rk, s_cur_slot, s_kfx_items, s_kfx_param);
    ks_fx.n = s_kfx_n;
    ks_fx.title = s_cur_slot==0?"Synth FX1":s_cur_slot==1?"Synth FX2":"Synth FX3";
    if (ks_fx.sel >= s_kfx_n) ks_fx.sel = s_kfx_n-1;
    if (ks_fx.sel < 0) ks_fx.sel = 0;
}

static void ks_fx_val(int i, char *v, size_t n){
    if (i < 0 || i >= s_kfx_n) { v[0] = 0; return; }
    fxrack_menu_val(&inst_rk, s_cur_slot, s_kfx_param[i], v, n);
}

static void ks_fx_adj(int i, int dir){
    if (i < 0 || i >= s_kfx_n) return;
    int p = s_kfx_param[i];
    fxrack_menu_adj(&inst_rk, s_cur_slot, p, dir);
    if (p < 0) kfx_rebuild();   // effect changed -> param rows changed
}

static setup_menu_t ks_fx = {
    .items = s_kfx_items,
    .n = 0,                       // set by kfx_rebuild()
    .title = "Synth FX",          // overwritten per-slot by kfx_rebuild()
    .aff_label = "Setup", .aff_target = M_ISMP_SETUP,
    .live_target = M_ISMP_SETUP,  // long-press = up one level to Setup
    .render = ks_fx_val, .adjust = ks_fx_adj, .action = NULL,
};

static int keys_fx_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    if (event == EV_ENTERED_MENU) kfx_rebuild();   // dynamic row set
    return setup_menu_event(&ks_fx, event);
}

static int keys_setup_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    if (event == EV_ENTERED_MENU) ks_rebuild();              // the rows follow the source
    if (event == EV_ENTERED_MENU && s_setup_return >= 0) {   // came back from a sub-page
        int p = ks_pos_of(s_setup_return); s_setup_return = -1;
        setup_menu_enter_at(&ks_setup, p);                   // land on the line we left
        return 0;
    }
    return setup_menu_event(&ks_setup, event);
}

// ---- Load Sample / Add Zone: the shared sample browser --------------------
static int keys_load_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    if (event == EV_ENTERED_MENU) {
        // plain browse (opens in POOL, remembers position, all folders reachable).
        // NOT forced into usr/KEYS: that folder starts empty, and landing there
        // leaves nothing to load. KEYS is still a folder row + web destination.
        sample_browser_enter(true, s_browse_wave ? "Load Wave" : s_browse_append ? "Add Zone" : "Load Sample",
                             s_browse_wave ? inst.wave_name : ks_z()->sample);
        return 0;
    }
    int r = sample_browser_event(event);
    if (r == 1 && s_browse_wave) {                  // the wavetable: load it, stay a wavetable patch
        s_browse_wave = false;
        if (keys_load_wave(sample_browser_selected()) == 0) inst.source = SRC_WT;
        if (s_browse_from_live) { s_browse_from_live = false; return M_ISMP_LIVE; }
        return M_ISMP_SETUP;
    }
    if (r == 1) {
        // APPEND builds the multisample; a plain load REPLACES the whole set, so
        // picking a sample from the browser can never quietly turn a one-shot
        // instrument into a multisample (or silently discard one).
        if (s_browse_append) {
            s_browse_append = false;
            if (keys_load_zone_at(-1, sample_browser_selected()) != 0)
                return M_ISMP_SETUP;    // load_err is on the Setup page
            keys_build_peaks();
            return M_ISMP_SETUP;        // stay put: you are usually adding several
        }
        keys_load_zone(sample_browser_selected());
        keys_build_peaks();
        s_browse_from_live = false;
        return M_ISMP_LIVE;             // loaded: jump straight to Live to play it
    }
    if (r == 2) {                                                                          // cancelled
        const int back = s_browse_from_live ? M_ISMP_LIVE : M_ISMP_SETUP;
        s_browse_append = false; s_browse_wave = false; s_browse_from_live = false;
        return back;
    }
    return 0;
}

// ---- CV Matrix page: the shared cvmtx widget drives everything --------------
static int keys_matrix_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    return cvmtx_menu_event(&inst.mtx, event, "Synth CV Matrix",
                            M_ISMP_SETUP, M_ISMP_LIVE);
}

// ---- Load Patch: a scrollable list of usr/keys/PAT_NNN.jsn (newest first) ---
// The Synth #23 browser page verbatim (over the shared preset_store).
#define KS_PATCH_MAX 64
static char s_patches[KS_PATCH_MAX][12];
static int  s_npatch = 0, s_patch_sel = 0;

static void patch_redraw(void)
{
    TFT_resetclipwin();
    _bg = TFT_BLACK; TFT_fillScreen(TFT_BLACK);
    int fh = TFT_getfontheight();
    _fg = TFT_WHITE; TFT_print("Load Patch", 6, 4);
    menuTFTPrintAffordance("Setup", s_patch_sel == -1);
    if (s_npatch == 0) {
        _fg = (color_t){150, 150, 160};
        TFT_print("(no saved patches)", 8, fh + 20);
        return;
    }
    int row_h = fh + 5, y0 = fh + 14;
    int vis = (_height - fh - 6 - y0) / row_h;
    if (vis < 1) vis = 1;
    int top = 0;
    if (s_patch_sel >= vis) top = s_patch_sel - vis + 1;
    for (int r = 0; r < vis; r++) {
        int i = top + r;
        if (i >= s_npatch) break;
        int y = y0 + r * row_h;
        _bg = (i == s_patch_sel) ? (color_t){10, 18, 56} : TFT_BLACK;
        _fg = (i == s_patch_sel) ? TFT_CYAN : TFT_WHITE;
        TFT_fillRect(0, y - 2, _width, fh + 4, _bg);
        TFT_print(s_patches[i], 8, y);
    }
    _fg = (color_t){90, 90, 90};
    TFT_setFont(DEF_SMALL_FONT, NULL);
    TFT_print("turn: pick   press: load   hold: back", 8, _height - TFT_getfontheight() - 1);
    TFT_setFont(DEFAULT_FONT, NULL);
}

static int keys_patch_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    switch (event) {
        case EV_ENTERED_MENU:
            s_npatch = keys_patch_list(s_patches, KS_PATCH_MAX);
            s_patch_sel = s_npatch ? 0 : -1;
            patch_redraw();
            break;
        case EV_FWD:
            if (s_npatch) { s_patch_sel++; if (s_patch_sel >= s_npatch) s_patch_sel = -1; patch_redraw(); }
            break;
        case EV_BWD:
            if (s_npatch) { s_patch_sel--; if (s_patch_sel < -1) s_patch_sel = s_npatch - 1; patch_redraw(); }
            break;
        case EV_SHORT_PRESS:
        {
            const int back = s_patch_from_live ? M_ISMP_LIVE : M_ISMP_SETUP;    // back to where the list was opened
            s_patch_from_live = false;
            if (s_patch_sel < 0) return back;                   // affordance / empty
            keys_patch_load(s_patches[s_patch_sel]);
            return back;
        }
        case EV_LONG_PRESS: { const int back = s_patch_from_live ? M_ISMP_LIVE : M_ISMP_SETUP; s_patch_from_live = false; return back; }
        default: break;
    }
    return 0;
}

static void keys_register_pages(void *menusys)
{
    menusys_t *_ms = (menusys_t *)menusys;
    menusys_new_item(_ms, M_ISMP_LIVE);   menusys_item_set_default_cb(_ms, M_ISMP_LIVE, keys_live_handler);
    menusys_new_item(_ms, M_ISMP_SETUP);  menusys_item_set_default_cb(_ms, M_ISMP_SETUP, keys_setup_handler);
    menusys_new_item(_ms, M_ISMP_LOAD);   menusys_item_set_default_cb(_ms, M_ISMP_LOAD, keys_load_handler);
    menusys_new_item(_ms, M_ISMP_MATRIX); menusys_item_set_default_cb(_ms, M_ISMP_MATRIX, keys_matrix_handler);
    menusys_new_item(_ms, M_ISMP_PATCH);  menusys_item_set_default_cb(_ms, M_ISMP_PATCH, keys_patch_handler);
    menusys_new_item(_ms, M_ISMP_FX);     menusys_item_set_default_cb(_ms, M_ISMP_FX, keys_fx_handler);
}

static int keys_main_event(int event, void *ev_data)
{
    (void)ev_data;
    if (event == EV_ENTERED_MENU || event == EV_TIMER_REPEATING_SLOW) {
        int fh = TFT_getfontheight();
        _bg = TFT_BLACK; TFT_fillRect(0, fh + 12, _width, 24, _bg);
        char nm[12]; note_name_midi((int)lroundf(inst.note_disp), nm, sizeof(nm));
        _fg = TFT_LIGHTGREY;
        char s[64]; snprintf(s, sizeof(s), "Synth: %s  %s", nm, ks_z()->sample[0] ? ks_z()->sample : "(no sample)");
        TFT_print(s, 6, fh + 16);
    }
    return 0;
}

static const char *const keys_main_items[] = { "Live", "Setup", "Matrix" };
static const int keys_main_targets[] = { M_ISMP_LIVE, M_ISMP_SETUP, M_ISMP_MATRIX };

#include "esp_http_server.h"
extern const httpd_uri_t keys_web_uris[];
const machine_ui_t keys_menu_ui = {
    .web_uris = keys_web_uris,
    .n_web_uris = 1,           // /synth/builtin (instsampler.c)
    .main_items = keys_main_items,
    .main_targets = keys_main_targets,
    .n_main = 3,
    .register_pages = keys_register_pages,
    .main_event = keys_main_event,
    .boot_target = M_ISMP_LIVE,
    .setup = &ks_setup,
    .caps = MC_MIDI | MC_CLOCK | MC_MATRIX | MC_FX,
};
