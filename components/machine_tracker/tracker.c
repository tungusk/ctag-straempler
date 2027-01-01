// Tracker engine — SD-loaded module playback via libxmp. The RENDER task owns
// the libxmp context and fills a PSRAM ring; process() only consumes the ring
// (no libxmp, no SD, no heap in the audio task). Mirrors the deck's producer/
// ring architecture and request-flag protocol.
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <math.h>
#include <dirent.h>
#include <sys/stat.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "cJSON.h"
#include "machine.h"
#include "cvsmooth.h"
#include "quant.h"
#include "audio.h"
#include "sd_lock.h"
#include "xmp.h"
#include "trig_gate.h"
#include "tracker_priv.h"
#include "worker.h"

static const char *TAG = "TRACKER";

trk_state_t trk;

static worker_t s_rd;   // render task lifecycle (worker.h)
static bool s_logged_play = false;   // one-shot stack-watermark log per load
static char s_cur_file[TRK_NAME_LEN] = "";   // module currently loaded/requested

// module extensions libxmp can load (subset shown to the browser + accepted by
// upload). libxmp autodetects the real format from content; the extension is
// just the on-card naming + browser filter.
static const char *const TRK_EXTS[] = {
    ".MOD", ".XM", ".IT", ".S3M", ".669", ".MTM", ".OKT", ".ULT", ".FAR",
    ".MED", ".DBM", ".AMF", ".PTM", ".STM", ".DMF", ".GDM", ".IMF", ".LIQ",
};
#define TRK_N_EXTS (int)(sizeof(TRK_EXTS)/sizeof(TRK_EXTS[0]))

static bool has_mod_ext(const char *name)
{
    int L = strlen(name);
    for (int i = 0; i < TRK_N_EXTS; i++) {
        int el = strlen(TRK_EXTS[i]);
        if (L > el && strcasecmp(name + L - el, TRK_EXTS[i]) == 0) return true;
    }
    return false;
}

// ---- browser list (module files, full name incl. extension) -----------------
// In PSRAM, made the first time the browser asks (12-31): as a static array it held 7.7 KB of internal RAM
// whether or not Tracker was the machine running. Only the browser and the web list read it.
#define TRK_LIST_MAX 192
static char (*s_list)[TRK_NAME_LEN];

static int cmp_name(const void *a, const void *b){ return strcasecmp((const char*)a, (const char*)b); }

int tracker_list_modules(char (**out)[TRK_NAME_LEN])
{
    if (!s_list) s_list = heap_caps_malloc(TRK_LIST_MAX * TRK_NAME_LEN, MALLOC_CAP_SPIRAM);
    if (!s_list) { *out = NULL; return 0; }
    sd_lock_take();
    DIR *d = opendir(TRK_DIR_VFS);
    int n = 0;
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL && n < TRK_LIST_MAX) {
            if (!has_mod_ext(e->d_name)) continue;
            int L = strlen(e->d_name);
            if (L > TRK_NAME_LEN - 1) continue;   // cut, it could not be opened (#113)
            memcpy(s_list[n], e->d_name, L);
            s_list[n][L] = 0;
            n++;
        }
        closedir(d);
    }
    sd_lock_give();
    qsort(s_list, n, sizeof(s_list[0]), cmp_name);
    *out = s_list;
    return n;
}

// ---- UI-side controls (set flags; render task acts) -------------------------
void tracker_request_load(const char *name)
{
    // start() and the preset loader pass trk.file itself: strlcpy's
    // arguments are restrict, and the self-copy traps on the host build
    if (name != trk.file) strlcpy(trk.file, name, sizeof(trk.file));
    strlcpy(trk.pending, name, sizeof(trk.pending));
    strlcpy(s_cur_file, name, sizeof(s_cur_file));   // track intended module
    trk.playing = false;
    trk.loading = true;
    trk.state = TRK_LOADING;
    trk.nudge_req = 0;
    trk.load_req = true;
}

void tracker_toggle_play(void)
{
    if (trk.state != TRK_READY) return;
    if (trk.playing) { trk.playing = false; return; }
    trk.playing = true;
}

// ---- render task (sole libxmp caller) ---------------------------------------
static xmp_context s_ctx;
static bool s_have_module;
#define TRK_OV_LEAD (TRK_CHUNK * 2)             // ~46 ms
static int16_t s_scratch[TRK_CHUNK * 2];   // internal RAM staging (libxmp -> ring)

// ---- PLAY OVER: what the picked channel holds, for the audio task's voice (see tracker_priv.h) ----
static struct xmp_module *s_mod;       // the loaded module (render task only)
static int s_ov_key = -2, s_ov_smp = -1, s_ov_ch = -1, s_ov_muted = -1;
extern int xmp_peek_c4rate(xmp_context);           // components/libxmp/xmp_peek.c
// the mute: the picked channel, while the voice sounds (libxmp applies it at the next tick's volume update,
// and the note carries on underneath, so letting go brings the part back mid-note). Called just BEFORE a
// chunk is rendered, so the newest state of the voice is in the very next audio.
static void ov_mute(void)
{
    const int ch = trk.ov_chan;
    const int want = (ch >= 0 && (trk.ov_sound || (trk.rec && trk.rec_pass1) || trk.rec_erase)) ? ch : -1;
    if (want != s_ov_muted) {
        if (s_ov_muted >= 0) xmp_channel_mute(s_ctx, s_ov_muted, 0);
        if (want >= 0) xmp_channel_mute(s_ctx, want, 1);
        s_ov_muted = want;
    }
}
static void ov_publish(const struct xmp_frame_info *fi)
{
    const int ch = trk.ov_chan;
    if (ch < 0 || !s_mod || ch >= s_mod->chn || ch >= XMP_MAX_CHANNELS) { trk.ov_ok = false; s_ov_key = -2; trk.rec_ov_smp = 0; return; }
    const struct xmp_channel_info *ci = &fi->channel_info[ch];
    int key = ci->note, smp = ci->sample, ins = ci->instrument;
    // RECORDING: a sample picked on the screen plays from C-1 at 0 V (three octaves up to B-3, a MOD's whole
    // range, in 3 V). With none picked it is the channel's own sample and note, as play over always was; a
    // channel that has played nothing yet (an empty module) takes the first sample that holds sound.
    const int want = trk.rec_ok ? trk.rec_smp : 0;
    if (want > 0) { smp = ins = want - 1; key = 48; }
    else if (trk.rec_ok && !trk.ov_ok && trk.rec_smp_mask && (key > 120 || smp >= s_mod->smp || ins >= s_mod->ins)) {
        smp = ins = __builtin_ctz(trk.rec_smp_mask); key = 48;
    }
    if (key == s_ov_key && smp == s_ov_smp && ch == s_ov_ch) return;
    s_ov_key = key; s_ov_smp = smp; s_ov_ch = ch;
    if (key > 120 || smp >= s_mod->smp || ins >= s_mod->ins) return;       // nothing played here yet: keep the last
    const struct xmp_sample *xs = &s_mod->xxs[smp];
    if (!xs->data || xs->len < 16 || (xs->flg & (XMP_SAMPLE_SYNTH | XMP_SAMPLE_STEREO))) return;
    const struct xmp_instrument *xi = &s_mod->xxi[ins];
    const struct xmp_subinstrument *sub = NULL;
    for (int k = 0; k < xi->nsm; k++) if (xi->sub[k].sid == smp) { sub = &xi->sub[k]; break; }
    struct trk_ovs *o = &trk.ov_slot[trk.ov_cur ^ 1];
    o->d = xs->data; o->len = xs->len; o->b16 = (xs->flg & XMP_SAMPLE_16BIT) != 0;
    o->loop = (xs->flg & XMP_SAMPLE_LOOP) && xs->lpe > xs->lps + 2 && xs->lpe <= xs->len;
    o->lps = xs->lps; o->lpe = xs->lpe;
    const float semi = (float)(key - 60) + (sub ? (float)sub->xpo + (float)sub->fin / 128.0f : 0.0f);
    o->step0 = (float)xmp_peek_c4rate(s_ctx) / (float)TRK_RATE * powf(2.0f, semi / 12.0f);
    o->vol = sub ? (float)sub->vol / 64.0f : 1.0f;
    if (o->vol > 1.0f) o->vol = 1.0f;
    o->key = (uint8_t)key; o->smp = (uint8_t)(ins + 1);
    trk.rec_ov_smp = (uint8_t)(ins + 1);
    trk.ov_cur ^= 1;
    trk.ov_ok = true;
}

static void apply_sound_mode(void)
{
    // Amiga: no interpolation + wide stereo (classic tracker crunch).
    // Clean: cubic spline + gentler stereo blend.
    if (trk.amiga) {
        xmp_set_player(s_ctx, XMP_PLAYER_INTERP, XMP_INTERP_NEAREST);
        xmp_set_player(s_ctx, XMP_PLAYER_MIX, 70);
    } else {
        xmp_set_player(s_ctx, XMP_PLAYER_INTERP, XMP_INTERP_SPLINE);
        xmp_set_player(s_ctx, XMP_PLAYER_MIX, 30);
    }
    trk.sound_dirty = false;
}

// read the whole module file into a PSRAM buffer, chunked under sd_lock with
// the load-bearing per-chunk yield (full-stride SD reads starve the bus).
static void *load_file_psram(const char *name, long *out_size)
{
    char path[80];
    snprintf(path, sizeof(path), TRK_DIR_VFS "/%s", name);
    sd_lock_take();
    FILE *f = fopen(path, "rb");
    long sz = 0;
    if (f) { fseek(f, 0, SEEK_END); sz = ftell(f); fseek(f, 0, SEEK_SET); }
    sd_lock_give();
    if (!f) { strlcpy(trk.fail_why, "open failed", sizeof(trk.fail_why)); return NULL; }
    // No size cap by stack any more: measured on the unit 2026-12-22, the load
    // path's stack use does not grow with the module (see the stack note in start).
    const long cap = TRK_MAX_FILE;
    if (sz <= 0 || sz > cap) {
        sd_lock_take(); fclose(f); sd_lock_give();
        strlcpy(trk.fail_why, sz <= 0 ? "empty" : "too big",
                sizeof(trk.fail_why));
        return NULL;
    }
    uint8_t *buf = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM);
    // stage is INTERNAL (SDMMC DMA can't target PSRAM) — 4 KB, not 16 KB:
    // internal RAM tightened (bc_srv +8 KB for shine) and with the 32 KB
    // render stack of that time claimed, a 16 KB contiguous internal alloc failed on
    // a FRESH boot ("no memory" with a clean heap, bench 2026-07-17)
    // ...and with the render stack claimed the largest internal block left is
    // about 4 KB, sometimes a little under (3456 seen 12-22, and then nothing
    // loaded at all): take a smaller stage rather than fail
    long stage_n = 4096;
    uint8_t *stage = NULL;
    for (; stage_n >= 1024 && !(stage = heap_caps_malloc(stage_n, MALLOC_CAP_DMA)); stage_n /= 2) ;
    if (!buf || !stage) {
        sd_lock_take(); fclose(f); sd_lock_give();
        if (stage) heap_caps_free(stage);
        if (buf) heap_caps_free(buf);
        snprintf(trk.fail_why, sizeof(trk.fail_why), "no mem (%s %ldK)",
                 buf ? "stage" : "file", sz / 1024);
        ESP_LOGE(TAG, "load '%s': %s alloc failed (%ld bytes)",
                 name, buf ? "stage" : "module", buf ? 1024L : sz);
        return NULL;
    }
    long off = 0;
    while (off < sz) {
        long want = sz - off; if (want > stage_n) want = stage_n;
        sd_lock_take();
        size_t got = fread(stage, 1, want, f);
        sd_lock_give();
        if (got == 0) break;
        // a 2 MB module is ~5 s of 4 KB bursts: stop() must not have to outwait it
        if (!s_rd.run) { heap_caps_free(stage); sd_lock_take(); fclose(f); sd_lock_give();
                         heap_caps_free(buf); strlcpy(trk.fail_why, "stopped", sizeof(trk.fail_why)); return NULL; }
        memcpy(buf + off, stage, got);
        off += got;
        vTaskDelay(1);                          // load-bearing SD-courtesy gap
    }
    heap_caps_free(stage);
    sd_lock_take(); fclose(f); sd_lock_give();
    if (off < sz) { heap_caps_free(buf); strlcpy(trk.fail_why, "read error", sizeof(trk.fail_why)); return NULL; }
    *out_size = sz;
    return buf;
}

static void rec_drop(void);
static void rec_adopt(uint8_t *buf, long sz);
static void vis_build(const struct xmp_module *m);

// the module that is playing goes away (the audio task's play-over voice reads its sample memory: tell it to
// stop, and give it two ticks)
static void module_close(void)
{
    trk.playing = false;
    trk.ov_ok = false; s_mod = NULL; s_ov_key = -2; s_ov_muted = -1;
    if (s_have_module) { vTaskDelay(2); xmp_end_player(s_ctx); xmp_release_module(s_ctx); s_have_module = false; }
    trk.state = TRK_LOADING;
    trk.loading = true;
    s_logged_play = false;
}

static bool module_open(uint8_t *buf, long sz);

static void do_load(void)
{
    module_close();
    rec_drop();
    trk.rec_dirty = false; trk.rec_own = false; trk.rec_smp = 0;

    long sz = 0;
    void *buf = load_file_psram(trk.pending, &sz);
    if (!buf) { trk.state = TRK_FAIL; return; }
    module_open(buf, sz);
}

// a module file in memory becomes the playing module. Takes buf over: libxmp keeps its own copy, and the
// recorder keeps the file itself when it is a MOD it can edit (else it is freed here).
static bool module_open(uint8_t *buf, long sz)
{
    int r = xmp_load_module_from_memory(s_ctx, buf, sz);
    if (r != 0) {
        heap_caps_free(buf);
        snprintf(trk.fail_why, sizeof(trk.fail_why), "load err %d", r);
        trk.state = TRK_FAIL;
        return false;
    }

    struct xmp_module_info mi;
    xmp_get_module_info(s_ctx, &mi);
    if (mi.mod && mi.mod->name[0]) strlcpy(trk.title, mi.mod->name, sizeof(trk.title));
    else strlcpy(trk.title, trk.pending, sizeof(trk.title));
    strlcpy(trk.fmt, mi.mod ? mi.mod->type : "?", sizeof(trk.fmt));
    s_mod = mi.mod;
    trk.channels = mi.mod ? mi.mod->chn : 0;
    trk.num_pat  = mi.mod ? mi.mod->len : 0;
    trk.mod_bpm  = mi.mod ? mi.mod->bpm : 0;

    // Capture the sample/instrument name slots — composers frequently spell out
    // the song's message/credits across them. Prefer instrument names (XM/IT),
    // fall back to sample names (MOD). Trailing spaces trimmed for tidy display.
    trk.n_names = 0;
    if (mi.mod){
        int use_ins = mi.mod->ins > 0;
        int cnt = use_ins ? mi.mod->ins : mi.mod->smp;
        if (cnt > TRK_MAX_NAMES) cnt = TRK_MAX_NAMES;
        for (int i = 0; i < cnt; i++){
            const char *nm = use_ins ? mi.mod->xxi[i].name : mi.mod->xxs[i].name;
            if (!nm) nm = "";
            strlcpy(trk.names[i], nm, TRK_NM_LEN);
            for (int e = (int)strlen(trk.names[i]) - 1; e >= 0 && (unsigned char)trk.names[i][e] <= ' '; e--)
                trk.names[i][e] = 0;
            trk.n_names++;
        }
    }

    // Build the order-list step map so the loop window can span patterns:
    // order_step0[o] = absolute step (row) at which order o begins.
    trk.n_orders = 0;
    trk.total_steps = 0;
    if (mi.mod){
        struct xmp_module *m = mi.mod;
        int len = m->len; if (len > TRK_MAX_ORDERS) len = TRK_MAX_ORDERS;
        uint32_t acc = 0;
        for (int o = 0; o < len; o++){
            int pat = m->xxo[o];
            if (pat == XMP_MARK_END) break;                            // the real end
            // a '+++' skip marker (S3M/IT): libxmp steps over it and plays on,
            // so the map must too — stopping here left later orders unmapped
            // and the loop/scrub jumped to order 0 (#116). Zero rows: no time.
            if (pat == XMP_MARK_SKIP || pat >= m->pat) {
                trk.order_rows[o] = 0;
                trk.order_step0[o] = acc;
                trk.n_orders++;
                continue;
            }
            int rows = (pat < m->pat && m->xxp && m->xxp[pat]) ? m->xxp[pat]->rows : 64;
            if (rows < 1) rows = 1;
            trk.order_rows[o]  = (uint16_t)rows;
            trk.order_step0[o] = acc;
            if (trk.order_pat) trk.order_pat[o] = (uint8_t)pat;
            acc += rows;
            trk.n_orders++;
        }
        trk.total_steps = acc;
    }
    trk.hist_n = 0;
    vis_build(mi.mod);
    rec_adopt(buf, sz);
    trk.loop_engage = false;        // a fresh module starts in normal play
    trk.loop_toggle_req = false;

    int sr = xmp_start_player(s_ctx, TRK_RATE, 0);
    if (sr < 0) {                    // left LOADED, play_buffer then read as 'ended' (#115)
        xmp_release_module(s_ctx);
        s_have_module = false;
        rec_drop();
        snprintf(trk.fail_why, sizeof(trk.fail_why), "start err %d", sr);
        trk.state = TRK_FAIL;
        return false;
    }
    apply_sound_mode();
    trk.tf_cur = 1.0f;
    // stack headroom after the (deepest) load path
    ESP_LOGI(TAG, "loaded '%s' [%s] %dch; render stack low-water=%u B",
             trk.title, trk.fmt, trk.channels, uxTaskGetStackHighWaterMark(NULL));
    trk.dbg_lw = uxTaskGetStackHighWaterMark(NULL);

    trk.wpos = trk.rpos = 0;
    trk.loading = true;
    trk.state = TRK_READY;
    s_have_module = true;
    trk.playing = true;                         // autoplay on load (deck feel)
    return true;
}

// the screen's cell table: where a note starts, with its instrument and volume
static void vis_build(const struct xmp_module *mm)
{
    trk.vis_ch = 0;
    if (mm && trk.vis){
        const struct xmp_module *m = mm;
        const int nch = m->chn > TRK_VIS_CH ? TRK_VIS_CH : m->chn;
        uint32_t used = 0;
        for (int p = 0; p < 256; p++){
            trk.vis_off[p] = 0xFFFFFFFFu; trk.vis_rows[p] = 0;
            if (p >= m->pat || !m->xxp || !m->xxp[p] || nch < 1) continue;
            const int rows = m->xxp[p]->rows;
            if (rows < 1 || rows > 1024 || used + (uint32_t)rows * nch * 2 > TRK_VIS_BYTES) continue;
            uint8_t *d = trk.vis + used;
            memset(d, 0, (size_t)rows * nch * 2);
            for (int c = 0; c < nch; c++){
                const int ti = m->xxp[p]->index[c];
                const struct xmp_track *t = (ti >= 0 && ti < m->trk && m->xxt) ? m->xxt[ti] : NULL;
                if (!t) continue;
                const int tr = t->rows < rows ? t->rows : rows;
                for (int r = 0; r < tr; r++){
                    const struct xmp_event *e = &t->event[r];
                    if (e->note == 0) continue;
                    if (e->note > 120) { d[(r * nch + c) * 2] = 255; continue; }         // a key-off or a cut
                    int vq = 3;
                    if (e->vol) { const int v = e->vol - 1; vq = v >= 48 ? 3 : v >= 32 ? 2 : v >= 16 ? 1 : 0; }
                    d[(r * nch + c) * 2] = e->note;
                    d[(r * nch + c) * 2 + 1] = (uint8_t)((vq << 6) | (e->ins % 63 + 1));
                }
            }
            trk.vis_off[p] = used; trk.vis_rows[p] = (uint16_t)rows;
            used += (uint32_t)rows * nch * 2;
        }
        trk.vis_ch = nch;
    }
}

static void ring_flush(void)                    // drop buffered audio, refill
{
    trk.loading = true;
    vTaskDelay(1);                              // 1 tick; pdMS_TO_TICKS(4)==0 at 100Hz
    trk.wpos = trk.rpos = 0;
    trk.hist_n = 0;                             // the logged rows belonged to the old frames
}

// UI task. The newest logged row the play cursor has reached (the log is written by the render task; a torn
// read costs one frame of a wrong row, nothing more).
bool trk_vis_now(int *order, int *row)
{
    const uint32_t n = trk.hist_n, r = trk.rpos;
    if (n == 0 || !trk.hist) return false;
    const uint32_t lo = n > TRK_HIST ? n - TRK_HIST : 0;
    for (uint32_t i = n; i-- > lo; ) {
        if ((int32_t)(r - trk.hist[i % TRK_HIST].w) >= 0) { *order = trk.hist[i % TRK_HIST].pos; *row = trk.hist[i % TRK_HIST].row; return true; }
    }
    *order = trk.hist[lo % TRK_HIST].pos; *row = trk.hist[lo % TRK_HIST].row;
    return true;
}

// copy nf stereo int16 frames from src into the PSRAM ring at wpos (wrapping)
static void ring_write(const int16_t *src, int nf)
{
    uint32_t w = trk.wpos % TRK_RING_FRAMES;
    uint32_t first = TRK_RING_FRAMES - w;
    if (first > (uint32_t)nf) first = nf;
    memcpy(trk.ring + w * 2, src, first * 4);
    if (first < (uint32_t)nf)
        memcpy(trk.ring, src + first * 2, (nf - first) * 4);
    trk.wpos += nf;
}

// map an absolute step (row index across the whole order list) → (order, row)
static void abs_to_or(uint32_t astep, int *order, int *row)
{
    int o = 0;
    while (o < trk.n_orders && astep >= trk.order_step0[o] + trk.order_rows[o]) o++;
    if (o >= trk.n_orders) o = trk.n_orders > 0 ? trk.n_orders - 1 : 0;
    *order = o;
    uint32_t base = trk.order_step0[o];
    *row = (int)(astep > base ? astep - base : 0);
    if (trk.order_rows[o] && *row >= trk.order_rows[o]) *row = trk.order_rows[o] - 1;
}

// ---- RECORDING INTO A MOD (see tracker_priv.h and plans/tracker-recording-20261225.md) ----------------
// Everything here runs in the RENDER task, except tracker_rec_request / tracker_rec_save (UI task).
static uint8_t *s_img;                  // the MOD file as it will be saved (PSRAM); NULL = this module cannot be edited
static long     s_img_sz;
static int      s_img_npat;             // patterns the order list uses
static int      s_img_hid;              // patterns in the file past those (-1: the file's size does not add up)
static volatile bool s_img_busy;        // the UI task is writing the image out: nobody frees it
static uint8_t *s_undo;                 // one channel of every pattern as it was (12 bytes a row: the file's cell, libxmp's event)
static int      s_undo_ch = -1, s_undo_np;
static uint32_t s_lstart, s_lend;       // the loop's window in absolute steps (the loop branch publishes it)
static int      s_p1_pos, s_p1_row, s_p1_rows;      // where this take punched in, rows gone by since
static int      s_lw_pat = -1, s_lw_row; static uint32_t s_lw_n;     // the cell a note was last written to, and when
#define IMG_HDR 1084
#define IMG_PAT 1024

static void rec_say(const char *m) { strlcpy(trk.rec_msg, m, sizeof(trk.rec_msg)); trk.rec_msg_n++; }

static struct { int pat, row, ch; uint8_t img[4], ev[8]; } s_ah = { -1, 0, 0, {0}, {0} };
static void rec_drop(void)
{
    s_ah.pat = -1;
    while (s_img_busy) vTaskDelay(1);
    trk.rec_ok = false; trk.rec = false; trk.rec_pass1 = false; trk.rec_undo = false;
    trk.rec_smp_mask = 0; trk.rec_qr = trk.rec_qw;
    if (s_img) { heap_caps_free(s_img); s_img = NULL; }
    if (s_undo) { heap_caps_free(s_undo); s_undo = NULL; }
    s_undo_ch = -1; s_lw_pat = -1;
}

// keep the file if it is a plain 4-channel MOD (M.K. and its kin: 31 samples, 64-row patterns of four cells)
static void rec_adopt(uint8_t *buf, long sz)
{
    rec_drop();
    bool ok = s_mod && s_mod->chn == 4 && sz >= IMG_HDR + IMG_PAT &&
              (!memcmp(buf + 1080, "M.K.", 4) || !memcmp(buf + 1080, "M!K!", 4) ||
               !memcmp(buf + 1080, "FLT4", 4) || !memcmp(buf + 1080, "4CHN", 4));
    int npat = 0;
    long smp_bytes = 0;
    uint32_t mask = 0;
    if (ok) {
        for (int i = 0; i < 128; i++) if (buf[952 + i] > npat) npat = buf[952 + i];
        npat++;
        if (npat > s_mod->pat || IMG_HDR + (long)npat * IMG_PAT > sz) ok = false;
        for (int i = 0; i < 31; i++) {
            const long words = ((long)buf[20 + 30 * i + 22] << 8) | buf[20 + 30 * i + 23];
            smp_bytes += words * 2;
            if (words > 1) mask |= 1u << i;
        }
    }
    if (!ok) { heap_caps_free(buf); return; }
    const long extra = sz - IMG_HDR - (long)npat * IMG_PAT - smp_bytes;
    s_img = buf; s_img_sz = sz; s_img_npat = npat;
    s_img_hid = extra < 0 ? -1 : (int)(extra / IMG_PAT);
    trk.rec_smp_mask = mask;
    trk.rec_ok = true;
}

static struct xmp_event *mod_ev(int pat, int row, int ch)
{
    if (!s_mod || pat < 0 || pat >= s_mod->pat || !s_mod->xxp || !s_mod->xxp[pat] || row < 0 || row >= s_mod->xxp[pat]->rows) return NULL;
    const int ti = s_mod->xxp[pat]->index[ch];
    if (ti < 0 || ti >= s_mod->trk || !s_mod->xxt || !s_mod->xxt[ti] || row >= s_mod->xxt[ti]->rows) return NULL;
    return &s_mod->xxt[ti]->event[row];
}
static void vis_set(int pat, int row, int ch, int note, int ins)
{
    if (!trk.vis || pat < 0 || pat > 255 || ch >= trk.vis_ch || trk.vis_off[pat] == 0xFFFFFFFFu || row >= trk.vis_rows[pat]) return;
    uint8_t *d = trk.vis + trk.vis_off[pat] + ((uint32_t)row * (uint32_t)trk.vis_ch + (uint32_t)ch) * 2;
    d[0] = (uint8_t)note;
    d[1] = (note >= 1 && note <= 120) ? (uint8_t)((3 << 6) | (ins % 63 + 1)) : 0;
}
// ProTracker's periods, C-1 .. B-3 = libxmp's keys 48 .. 83
static const uint16_t k_per[36] = {
    856, 808, 762, 720, 678, 640, 604, 570, 538, 508, 480, 453,
    428, 404, 381, 360, 339, 320, 302, 285, 269, 254, 240, 226,
    214, 202, 190, 180, 170, 160, 151, 143, 135, 127, 120, 113 };
// An effect that steers the whole song (position jump, pattern break, speed / tempo, pattern loop and delay)
// is not the channel's to lose: a take, an erase or Clear leaves it in its cell and changes only the note.
static bool fx_song(const uint8_t *c)
{
    const int fx = c[2] & 0x0F;
    return fx == 0x0B || fx == 0x0D || fx == 0x0F || (fx == 0x0E && ((c[3] >> 4) == 0x6 || (c[3] >> 4) == 0xE));
}
// one cell, in the file's image and in libxmp's copy. key 48..83 = a note with sample smp (from 1);
// -1 = empty the cell; -2 = "volume 0" on a cell that holds no note (how a MOD ends a looped note)
static void cell_write(int pat, int row, int ch, int key, int smp)
{
    if (!s_img || pat < 0 || pat >= s_img_npat || row < 0 || row > 63 || ch < 0 || ch > 3) return;
    uint8_t *c = s_img + IMG_HDR + (long)pat * IMG_PAT + (row * 4 + ch) * 4;
    struct xmp_event *e = mod_ev(pat, row, ch);
    if (!e) return;
    if (key == -1) {
        if (!(c[0] | c[1] | c[2] | c[3])) return;
        if (fx_song(c)) {
            if (!(c[0] | c[1] | (c[2] & 0xF0))) return;
            const uint8_t ft = e->fxt, fp = e->fxp;
            c[0] = c[1] = 0; c[2] &= 0x0F;
            memset(e, 0, sizeof(*e)); e->fxt = ft; e->fxp = fp;
        } else { memset(c, 0, 4); memset(e, 0, sizeof(*e)); }
        vis_set(pat, row, ch, 0, 0);
    } else if (key == -2) {
        if ((c[0] & 0x0F) | c[1] | fx_song(c)) return;
        c[2] = (uint8_t)((c[2] & 0xF0) | 0x0C); c[3] = 0;
        e->fxt = 0x0C; e->fxp = 0;                      // (libxmp's FX_VOLSET; MOD effects keep their numbers)
        vis_set(pat, row, ch, 255, 0);
    } else {
        if (key < 48 || key > 83 || smp < 1 || smp > 31) return;
        const int per = k_per[key - 48];
        const bool keep = fx_song(c);
        const uint8_t ft = e->fxt, fp = e->fxp;
        c[0] = (uint8_t)((smp & 0xF0) | (per >> 8)); c[1] = (uint8_t)(per & 0xFF);
        c[2] = (uint8_t)(((smp & 0x0F) << 4) | (keep ? (c[2] & 0x0F) : 0)); if (!keep) c[3] = 0;
        memset(e, 0, sizeof(*e));
        if (keep) { e->fxt = ft; e->fxp = fp; }
        e->note = (uint8_t)(key + 1); e->ins = (uint8_t)smp;
        vis_set(pat, row, ch, key + 1, smp);
    }
    trk.rec_dirty = true;
}
static int pat_of(int pos) { return (s_mod && pos >= 0 && pos < s_mod->len) ? s_mod->xxo[pos] : -1; }

// the step that plays after (pos, row): by the map, or inside a loop its window; outside a loop a position
// jump (Bxx) or a pattern break (Dxx) on the row is followed, as ProTracker reads them, left to right
static void rec_next(int *pos, int *row)
{
    if (*pos < 0 || *pos >= trk.n_orders) { *pos = 0; *row = 0; return; }
    const int pat = pat_of(*pos);
    if (!(trk.loop_engage && s_lend > s_lstart) && s_img && pat >= 0 && pat < s_img_npat && *row >= 0 && *row < 64) {
        int np = -1, nr = -1;
        for (int c = 0; c < 4; c++) {
            const uint8_t *q = s_img + IMG_HDR + (long)pat * IMG_PAT + (*row * 4 + c) * 4;
            const int fx = q[2] & 0x0F;
            if (fx == 0x0B) { np = q[3]; nr = 0; }
            else if (fx == 0x0D) { if (np < 0) np = *pos + 1; nr = (q[3] >> 4) * 10 + (q[3] & 0x0F); if (nr > 63) nr = 0; }
        }
        if (np >= 0) { *pos = np < trk.n_orders ? np : 0; *row = nr; return; }
    }
    uint32_t a = trk.order_step0[*pos] + (uint32_t)*row + 1;
    if (trk.loop_engage && s_lend > s_lstart) { if (a >= s_lend || a < s_lstart) a = s_lstart; }
    else if (a >= trk.total_steps) a = 0;
    abs_to_or(a, pos, row);
}
// the row a note played at cursor frame r belongs to: the nearest one (Arlo 12-25: "snap")
static bool rec_locate(uint32_t r, int *pos, int *row)
{
    const uint32_t n = trk.hist_n;
    if (!n || !trk.hist) return false;
    const uint32_t lo = n > TRK_HIST ? n - TRK_HIST : 0;
    for (uint32_t i = n; i-- > lo; ) {
        const struct trk_hist *h = &trk.hist[i % TRK_HIST];
        if ((int32_t)(r - h->w) < 0) continue;
        *pos = h->pos; *row = h->row;
        uint32_t len = 5292;                                            // a row at 125 bpm, speed 6
        if (i + 1 < n) len = trk.hist[(i + 1) % TRK_HIST].w - h->w;
        else if (i > lo) len = h->w - trk.hist[(i - 1) % TRK_HIST].w;
        if (r - h->w > len / 2) {
            if (i + 1 < n) { *pos = trk.hist[(i + 1) % TRK_HIST].pos; *row = trk.hist[(i + 1) % TRK_HIST].row; }
            else rec_next(pos, row);
        }
        return true;
    }
    return false;
}

// the picked channel of every pattern, kept for one step back
static bool rec_snapshot(int ch)
{
    if (!s_img || ch < 0 || ch > 3) return false;
    if (!s_undo || s_undo_np != s_img_npat) {
        if (s_undo) heap_caps_free(s_undo);
        s_undo = heap_caps_malloc((size_t)s_img_npat * 64 * 12, MALLOC_CAP_SPIRAM);
        s_undo_np = s_img_npat;
    }
    if (!s_undo) { trk.rec_undo = false; s_undo_ch = -1; return false; }
    uint8_t *d = s_undo;
    for (int p = 0; p < s_img_npat; p++) for (int r = 0; r < 64; r++, d += 12) {
        memcpy(d, s_img + IMG_HDR + (long)p * IMG_PAT + (r * 4 + ch) * 4, 4);
        const struct xmp_event *e = mod_ev(p, r, ch);
        if (e) memcpy(d + 4, e, 8); else memset(d + 4, 0, 8);
    }
    s_undo_ch = ch; trk.rec_undo = true;
    return true;
}
// ...and swapped with what is there now: back, and with the same press again, forward
static void rec_undo_swap(void)
{
    if (!s_img || !s_undo || s_undo_ch < 0 || s_undo_np != s_img_npat) { rec_say("NOTHING"); return; }
    uint8_t *d = s_undo, t[8];
    for (int p = 0; p < s_img_npat; p++) for (int r = 0; r < 64; r++, d += 12) {
        uint8_t *c = s_img + IMG_HDR + (long)p * IMG_PAT + (r * 4 + s_undo_ch) * 4;
        memcpy(t, c, 4); memcpy(c, d, 4); memcpy(d, t, 4);
        struct xmp_event *e = mod_ev(p, r, s_undo_ch);
        if (e) { memcpy(t, e, 8); memcpy(e, d + 4, 8); memcpy(d + 4, t, 8); }
    }
    vis_build(s_mod);
    trk.rec_dirty = true;
    rec_say("UNDO");
}
// The row AFTER the one the renderer is on is emptied early, so the player never reads the old note. If the
// take (or the erase) ends before the renderer gets there, that row was not part of it: what it held is kept
// here and put back.
static void clear_ahead(int pat, int row, int ch)
{
    s_ah.pat = -1;
    if (!s_img || pat < 0 || pat >= s_img_npat || row < 0 || row > 63 || ch < 0 || ch > 3) return;
    const uint8_t *c = s_img + IMG_HDR + (long)pat * IMG_PAT + (row * 4 + ch) * 4;
    const struct xmp_event *e = mod_ev(pat, row, ch);
    if (!e || !(c[0] | c[1] | c[2] | c[3])) return;
    memcpy(s_ah.img, c, 4); memcpy(s_ah.ev, e, 8);
    s_ah.row = row; s_ah.ch = ch; s_ah.pat = pat;
    cell_write(pat, row, ch, -1, 0);
}
static void ahead_restore(void)
{
    if (s_ah.pat < 0) return;
    const int pat = s_ah.pat;
    s_ah.pat = -1;
    if (!s_img || pat >= s_img_npat) return;
    uint8_t *c = s_img + IMG_HDR + (long)pat * IMG_PAT + (s_ah.row * 4 + s_ah.ch) * 4;
    struct xmp_event *e = mod_ev(pat, s_ah.row, s_ah.ch);
    if (!e || (c[0] | c[1] | c[2] | c[3])) return;      // a note was played onto it since: that one stays
    memcpy(c, s_ah.img, 4); memcpy(e, s_ah.ev, 8);
    vis_build(s_mod);
}
static void rec_clear_cur(int ch)        // the row the renderer is on, and the one after
{
    int pos = trk.cur_pos, row = trk.cur_row;
    cell_write(pat_of(pos), row, ch, -1, 0);
    rec_next(&pos, &row);
    clear_ahead(pat_of(pos), row, ch);
}
// CLEAR: the picked channel inside the loop's window, or in the pattern that is sounding
static void rec_clear_chan(int ch)
{
    if (ch < 0 || ch > 3) return;
    rec_snapshot(ch);
    if (trk.loop_engage && s_lend > s_lstart) {
        for (uint32_t a = s_lstart; a < s_lend; a++) { int o, r; abs_to_or(a, &o, &r); cell_write(pat_of(o), r, ch, -1, 0); }
    } else {
        int o = trk.cur_pos, r = 0;
        trk_vis_now(&o, &r);
        const int pat = pat_of(o);
        for (r = 0; r < 64; r++) cell_write(pat, r, ch, -1, 0);
    }
    rec_say("CLEARED");
}
// NEW FROM THIS (the samples kept, one empty pattern), ADD PATTERN (an empty one at the end of the song) and
// DUPLICATE (the sounding one, at the end): a new image is built and the module reopened from it.
static void rec_restructure(int op)
{
    if (!s_img || s_img_hid < 0) { rec_say("CAN'T"); return; }
    const int len = s_img[950], np = s_img_npat;
    const long smp_off = IMG_HDR + (long)(np + s_img_hid) * IMG_PAT, smp_sz = s_img_sz - smp_off;
    if (op != TRK_RQ_NEW && (np >= 100 || len >= 128 || len < 1)) { rec_say("FULL"); return; }
    const int nnp = op == TRK_RQ_NEW ? 1 : np + 1;
    const long nsz = IMG_HDR + (long)nnp * IMG_PAT + smp_sz;
    uint8_t *nb = heap_caps_malloc((size_t)nsz, MALLOC_CAP_SPIRAM);
    if (!nb) { rec_say("NO MEMORY"); return; }
    int o = trk.cur_pos, r = 0, go = 0;
    trk_vis_now(&o, &r);
    memcpy(nb, s_img, IMG_HDR);
    if (op == TRK_RQ_NEW) {
        nb[950] = 1; memset(nb + 952, 0, 128); memset(nb + IMG_HDR, 0, IMG_PAT);
    } else {
        memcpy(nb + IMG_HDR, s_img + IMG_HDR, (size_t)np * IMG_PAT);
        uint8_t *d = nb + IMG_HDR + (long)np * IMG_PAT;
        const int src = pat_of(o);
        if (op == TRK_RQ_DUPPAT && src >= 0 && src < np) memcpy(d, s_img + IMG_HDR + (long)src * IMG_PAT, IMG_PAT);
        else memset(d, 0, IMG_PAT);
        nb[952 + len] = (uint8_t)np; nb[950] = (uint8_t)(len + 1);
        go = len;
    }
    memcpy(nb + 1080, nnp > 64 ? "M!K!" : "M.K.", 4);
    memcpy(nb + IMG_HDR + (long)nnp * IMG_PAT, s_img + smp_off, (size_t)smp_sz);
    const bool was = trk.playing, own = trk.rec_own;
    module_close();
    if (!module_open(nb, nsz)) return;                  // (adopts nb, frees the old image)
    trk.rec_dirty = true;
    trk.rec_own = op == TRK_RQ_NEW ? false : own;       // a new module is a new file
    if (go > 0 && go < trk.n_orders) xmp_set_position(s_ctx, go);
    trk.playing = was;
    rec_say(op == TRK_RQ_NEW ? "NEW" : op == TRK_RQ_DUPPAT ? "PATTERN COPIED" : "PATTERN ADDED");
}

// every pass of the render loop: punches, rub-outs, the notes the audio task queued, what the UI asked for
static void rec_tick(void)
{
    static bool was_rec, was_er;
    if (!trk.rec_ok || !s_img || !s_have_module) {
        trk.rec = false; trk.rec_pass1 = false; trk.rec_qr = trk.rec_qw; trk.rec_req = TRK_RQ_NONE; was_rec = was_er = false;
        return;
    }
    const int ch = trk.ov_chan;
    const bool rec = trk.rec && ch >= 0, er = trk.rec_erase && ch >= 0;
    if (rec && !was_rec) {                               // PUNCH IN: a step to undo, and the first pass replaces
        rec_snapshot(ch);
        s_p1_pos = trk.cur_pos; s_p1_row = trk.cur_row; s_p1_rows = 0; s_lw_pat = -1;
        trk.rec_pass1 = true;
        rec_clear_cur(ch);
    }
    if (!rec) trk.rec_pass1 = false;
    if (er && !was_er) { if (!rec) rec_snapshot(ch); rec_clear_cur(ch); }
    was_rec = rec; was_er = er;
    if (!(rec && trk.rec_pass1) && !er) ahead_restore();
    while (trk.rec_qr != trk.rec_qw) {
        const struct trk_rq q = trk.rec_q[trk.rec_qr % 16];
        trk.rec_qr++;
        int pos, row;
        if (!rec || !rec_locate(q.r, &pos, &row)) continue;
        const int pat = pat_of(pos);
        cell_write(pat, row, ch, q.kind ? -2 : q.key, q.smp);
        if (!q.kind) { s_lw_pat = pat; s_lw_row = row; s_lw_n = trk.hist_n; }
    }
    const int rq = trk.rec_req;
    if (rq != TRK_RQ_NONE) {
        trk.rec_req = TRK_RQ_NONE;
        trk.rec = false; trk.rec_pass1 = false; was_rec = false;
        ahead_restore();
        if (rq == TRK_RQ_UNDO) rec_undo_swap();
        else if (rq == TRK_RQ_CLEAR) rec_clear_chan(ch);
        else rec_restructure(rq);
    }
}
// the renderer has come to a new row
static void rec_row(int pos, int row)
{
    const int ch = trk.ov_chan;
    if (!trk.rec_ok || !s_img || ch < 0) return;
    const bool p1 = trk.rec && trk.rec_pass1;
    if (!p1 && !trk.rec_erase) { ahead_restore(); return; }
    s_ah.pat = -1;                                       // the renderer got to it inside the take: it is the take's
    int np = pos, nr = row;
    rec_next(&np, &nr);
    // a note played a touch early is written before the renderer gets to its row: leave that one be
    const bool fresh = s_lw_pat >= 0 && trk.hist_n - s_lw_n <= 2;
    int pat = pat_of(pos);
    if (!(fresh && pat == s_lw_pat && row == s_lw_row)) cell_write(pat, row, ch, -1, 0);
    if (p1) {
        const uint32_t lim = (trk.loop_engage && s_lend > s_lstart) ? s_lend - s_lstart : trk.total_steps;
        s_p1_rows++;
        // the next row is where this take punched in: the first pass is over, from here on notes only add
        if ((np == s_p1_pos && nr == s_p1_row) || (uint32_t)s_p1_rows >= lim) { trk.rec_pass1 = false; if (!trk.rec_erase) return; }
    }
    pat = pat_of(np);
    if (!(fresh && pat == s_lw_pat && nr == s_lw_row)) clear_ahead(pat, nr, ch);
}

void tracker_rec_request(int rq) { if (trk.rec_ok) trk.rec_req = (uint8_t)rq; }

// SAVE (UI task). The first save of a module makes a new file beside it (NAME_01.MOD ...); after that the
// same file is written again. The original is never written.
bool tracker_rec_save(void)
{
    if (!trk.rec_ok || !s_img || trk.state != TRK_READY || trk.load_req || trk.rec_req) { rec_say("CAN'T SAVE"); return false; }
    s_img_busy = true;
    char name[TRK_NAME_LEN], path[96], tmp[96];
    struct stat stt;
    bool ok = true;
    if (trk.rec_own) strlcpy(name, trk.file, sizeof(name));
    else {
        char stem[TRK_NAME_LEN];
        strlcpy(stem, trk.file, sizeof(stem));
        char *dot = strrchr(stem, '.');
        if (dot) *dot = 0;
        int L = (int)strlen(stem);
        if (L > 3 && stem[L - 3] == '_' && stem[L - 2] >= '0' && stem[L - 2] <= '9' && stem[L - 1] >= '0' && stem[L - 1] <= '9') stem[L - 3] = 0;
        if (!stem[0]) strlcpy(stem, "NEW", sizeof(stem));
        stem[24] = 0;
        ok = false;
        for (int k = 1; k < 100 && !ok; k++) {
            char nm[64];
            snprintf(nm, sizeof(nm), "%.24s_%02d.MOD", stem, k);
            strlcpy(name, nm, sizeof(name));
            snprintf(path, sizeof(path), TRK_DIR_VFS "/%s", name);
            sd_lock_take();
            ok = stat(path, &stt) != 0;
            sd_lock_give();
        }
    }
    snprintf(path, sizeof(path), TRK_DIR_VFS "/%s", name);
    snprintf(tmp, sizeof(tmp), TRK_DIR_VFS "/RECSAVE.TMP");
    long stage_n = 4096;
    uint8_t *stage = NULL;
    for (; ok && stage_n >= 512 && !(stage = heap_caps_malloc(stage_n, MALLOC_CAP_DMA)); stage_n /= 2) ;
    FILE *f = NULL;
    if (ok && stage) { sd_lock_take(); f = fopen(tmp, "wb"); sd_lock_give(); }
    if (!f) ok = false;
    for (long off = 0, k = 0; ok && off < s_img_sz; k++) {
        long n = s_img_sz - off;
        if (n > stage_n) n = stage_n;
        memcpy(stage, s_img + off, (size_t)n);          // (the card's driver cannot read from PSRAM)
        sd_lock_take();
        ok = fwrite(stage, 1, (size_t)n, f) == (size_t)n;
        sd_lock_give();
        off += n;
        if ((k & 7) == 7) vTaskDelay(1);
    }
    if (f) { sd_lock_take(); if (fclose(f) != 0) ok = false; sd_lock_give(); }
    if (stage) heap_caps_free(stage);
    if (ok) {
        sd_lock_take();
        remove(path);
        ok = rename(tmp, path) == 0;
        sd_lock_give();
    }
    if (ok) {
        strlcpy(trk.file, name, sizeof(trk.file));
        strlcpy(s_cur_file, name, sizeof(s_cur_file));
        trk.rec_own = true; trk.rec_dirty = false;
        machine_state_dirty();                          // the module to come back to is the new file
        rec_say("SAVED");
    } else rec_say("SAVE FAILED");
    s_img_busy = false;
    return ok;
}

static void render_task(void *pv)
{
    s_ctx = xmp_create_context();
    s_have_module = false;
    if (!s_ctx) {
        // no RAM for libxmp's context (PSRAM nearly gone): every xmp_* call
        // and the free at exit would dereference NULL (review #117). Stay
        // alive so worker_stop() works, failing each load with a reason.
        ESP_LOGE(TAG, "xmp_create_context failed");
        strlcpy(trk.fail_why, "no RAM for player", sizeof(trk.fail_why));
        while (s_rd.run) {
            if (trk.load_req) { trk.load_req = false; trk.state = TRK_FAIL; }
            vTaskDelay(1);
        }
        worker_exit(&s_rd);
    }

    bool     cv6_grabbed = false;   // CV6 has MOVED since engage: it owns the window
    int      win_idx = -1;          // the start slot the knob last chose (quant.h), -1 = none
    uint32_t win_start = 0;         // the window start, in absolute steps — its OWN
                                    // position, so the LENGTH knob can never drag it
    int      loop_engage_ms = 0;    // module time captured when the loop engaged
    uint32_t loop_anchor_w  = 0;    // wpos at engage (frames rendered = real time)
    uint32_t loop_prev_start = 0xFFFFFFFFu;  // last window start (detect a move)
    uint32_t loop_prev_len   = 0;   // last window length (detect a resize)
    bool     loop_resync = false;   // window moved/resized → jump at next step
    int      last_norm_row = -1;    // row tracking for the quantized scrub seek
    uint32_t loop_anchor_abs = 0;   // absolute step where the loop engaged
    int      cv6_engage = 0;        // CV6 at engage — position is relative to it

    while (s_rd.run) {
        if (trk.load_req) { trk.load_req = false; do_load(); continue; }
        rec_tick();

        // a scrub (encoder) request exits loop mode; the reposition itself is
        // applied on a row boundary in the play path below so it doesn't click
        if (s_have_module && trk.seek_req && trk.loop_engage) trk.loop_engage = false;
        if (s_have_module && trk.restart_req) {
            trk.restart_req = false;
            trk.loop_engage = false;
            trk.nudge_req = 0;
            xmp_restart_module(s_ctx);
            ring_flush();
        }
        // TR2 loop toggle. Engage: snapshot the current module time + write
        // pointer. Release: jump to the phantom position (where linear playback
        // would be now = engage_time + real time elapsed) so the song resumes as
        // if it had never looped. xmp_seek_time maps through the module's own
        // sequence timing, so multi-pattern + position-jump effects are handled.
        if (s_have_module && trk.loop_toggle_req) {
            trk.loop_toggle_req = false;
            if (!trk.loop_engage) {
                struct xmp_frame_info fi; xmp_get_frame_info(s_ctx, &fi);
                loop_engage_ms = fi.time;
                loop_anchor_w  = trk.wpos;
                // the loop grabs the CURRENT playing position; CV6 only shifts it
                // when the knob is actually turned (delta from its value at engage)
                loop_anchor_abs = (fi.pos >= 0 && fi.pos < trk.n_orders)
                                ? trk.order_step0[fi.pos] + (uint32_t)fi.row : 0;
                cv6_engage = trk.loop_pos_cv;
                cv6_grabbed = false;            // dead until the knob actually moves
                win_idx = -1;
                win_start = loop_anchor_abs;
                loop_prev_start = 0xFFFFFFFFu;
                // seed the UI loop band at the engage position so it doesn't flash
                // a stale spot for a frame before the first loop render updates it
                {
                    uint32_t tot = trk.total_steps ? trk.total_steps : 1;
                    int ll = trk.loop_len > 0 ? trk.loop_len : 1;
                    trk.loop_a_pm = (int)((uint64_t)loop_anchor_abs * 1000 / tot);
                    trk.loop_b_pm = (int)((uint64_t)(loop_anchor_abs + ll) * 1000 / tot);
                }
                trk.loop_engage = true;
            } else {
                trk.loop_engage = false;
                trk.rec = false;                    // (Arlo 12-25: "punch out when the loop is released")
                if (!trk.loop_freeze) {
                    // keeps-running: jump to where linear playback would be now
                    int elapsed_ms = (int)((int64_t)(trk.wpos - loop_anchor_w) * 1000 / TRK_RATE);
                    xmp_seek_time(s_ctx, loop_engage_ms + elapsed_ms);
                    ring_flush();
                }
                // freeze mode: leave the position at the loop, playback continues
            }
        }
        if (s_have_module && trk.sound_dirty) apply_sound_mode();

        // Keep the render only modestly ahead of playback: a deep buffer meant
        // loop edits took "a couple of plays" to be heard. ~0.5 s free-running;
        // ~0.25 s while looping OR synced+locked (convergence S3: halves the
        // nudge latency; revert to /2 if S starts climbing in /status).
        // (Module is fully in PSRAM — no SD latency needs a big read-ahead.)
        uint32_t fill_ahead = (trk.loop_engage ||
                               (trk.sync && clock_core()->clk.locked))
                                  ? (uint32_t)(TRK_RATE / 4)
                                  : (uint32_t)(TRK_RATE / 2);
        // PLAY OVER: the mute of the picked channel is heard this much after the press
        if (trk.ov_chan >= 0) fill_ahead = TRK_OV_LEAD;
        bool room = (trk.wpos - trk.rpos) < fill_ahead;
        if (trk.playing && trk.state == TRK_READY && s_have_module && room) {
            struct xmp_frame_info fi;

            if (trk.loop_engage) {
                // Loop mode: render ONE tick at a time so we can wrap exactly on
                // a row boundary. The window spans the whole order list (absolute
                // steps) so it can cross patterns; read live from CV7 (length) +
                // CV6 (position across the song). Tempo-syncs like normal play
                // (the loop rides the external clock too).
                int lb = trk.cur_bpm > 0 ? trk.cur_bpm : trk.mod_bpm;
                if (trk.sync && clock_core()->clk.locked && clock_core()->clk.bpm > 0 && lb > 0) {
                    float ext_beat = clock_core()->clk.bpm / TRK_PPB_EFF();
                    float tgt = (float)lb / ext_beat;   // time factor: live mod bpm / ext
                    if (tgt < 0.5f) tgt = 0.5f;
                    if (tgt > 2.0f) tgt = 2.0f;
                    tgt /= trk.speed_mult;              // K5: half / double (a TIME factor: smaller = faster)
                    trk.tf_cur += 0.05f * (tgt - trk.tf_cur);
                } else {
                    trk.tf_cur += 0.05f * (1.0f / trk.speed_mult - trk.tf_cur);
                }
                xmp_set_tempo_factor(s_ctx, trk.tf_cur);
                ov_mute();                          // (the loop never called it: a looped channel was not muted under the voice)
                xmp_play_frame(s_ctx);
                xmp_get_frame_info(s_ctx, &fi);
                ring_write((const int16_t *)fi.buffer, fi.buffer_size / 4);

                int spd = fi.speed > 0 ? fi.speed : 6;
                uint32_t total = trk.total_steps > 0 ? trk.total_steps : 1;
                int len = trk.loop_len;
                if (len < 1) len = 1;
                // GRID SNAP (Arlo: "the tracker loop start needs to figure out
                // where to put the loop start to stay on grid — if clock is
                // active"): while the clock drives us, a window that isn't a
                // whole number of BEATS restarts off-phase and the servo spends
                // the loop fighting it. 24 ticks = one beat at every speed, so
                // rows-per-beat = 24/speed. Snap the LENGTH to whole beats; the
                // START has its own beat grid below, it is never derived from
                // the length. Free-running keeps raw row lengths.
                int rpb = 1;
                if (trk.sync && clock_core()->clk.locked) {
                    rpb = 24 / spd;
                    if (rpb < 1) rpb = 1;
                    int snapped = ((len + rpb / 2) / rpb) * rpb;   // nearest beat
                    if (snapped < rpb) snapped = rpb;              // never sub-beat
                    len = snapped;
                }
                if ((uint32_t)len > total) len = (int)total;
                // CV6 = WINDOW POSITION, ABSOLUTE across the WHOLE SONG (Arlo:
                // "cv6 needs to scale to a % and be able to reach the whole
                // track"). It was a DELTA from the knob at engage — one block per
                // ~128 counts — so a full sweep crossed at most 32 blocks and most
                // of a long module was unreachable.
                //
                // The start is its OWN position on a FIXED beat grid (quant.h:
                // whole beats, <=128 slots across the song) — NOT whole
                // loop-lengths. Quantising it by the length made the length knob
                // drag it: a longer window re-quantised the same position onto a
                // coarser grid and the start walked backwards (Arlo: "changing
                // the length moves the start point back again" — the identical
                // bug the deck had). Index-tracked with hysteresis, so the start
                // moves ONLY when CV6 moves: the grid is taken at that moment and
                // a later speed effect or clock lock/unlock re-snaps nothing.
                // Until the knob is grabbed the engage anchor follows the grid,
                // so a loop engaged free-running lands on the beat once locked.
                uint32_t snap = 1;
                if (trk.sync && clock_core()->clk.locked && rpb > 1) snap = (uint32_t)rpb;
                if (!cv6_grabbed &&
                    (trk.loop_pos_cv - cv6_engage > 120 || cv6_engage - trk.loop_pos_cv > 120)) {
                    cv6_grabbed = true;              // the knob MOVED: it owns the window
                    win_idx = -1;
                }
                if (cv6_grabbed) {
                    uint32_t step = quant_grid_step(total, snap, 128);
                    uint32_t nwin = step ? total / step : 0;
                    if (nwin) {
                        int idx = quant_idx((float)trk.loop_pos_cv / 4095.0f, (int)nwin, win_idx,
                                            quant_hyst12((int)nwin, 10, 40));
                        if (idx != win_idx) { win_idx = idx; win_start = (uint32_t)idx * step; }
                    }
                } else win_start = (loop_anchor_abs / snap) * snap;
                uint32_t lstart = win_start;
                if (lstart + (uint32_t)len > total)                // ran off the end:
                    len = total > lstart ? (int)(total - lstart) : 1;   // keep the start, give way at the tail
                if (len < 1) len = 1;                              // (the old clamp pulled the start back)
                uint32_t lend = lstart + (uint32_t)len;
                if (lend > total) lend = total;
                s_lstart = lstart; s_lend = lend;   // (the recorder's view of the window)
                int lo, lr;
                abs_to_or(lstart, &lo, &lr);
                trk.loop_start_ord = lo;
                trk.loop_start_row = lr;
                trk.loop_a_pm = (int)((uint64_t)lstart * 1000 / total);
                trk.loop_b_pm = (int)((uint64_t)lend   * 1000 / total);
                // window moved OR resized (knobs/engage) → re-anchor at the next
                // step boundary — makes both position AND length changes instant
                if (lstart != loop_prev_start || (uint32_t)len != loop_prev_len) {
                    loop_resync = true;
                    loop_prev_start = lstart;
                    loop_prev_len   = (uint32_t)len;
                }
                uint32_t cur_abs = (fi.pos >= 0 && fi.pos < trk.n_orders)
                                 ? trk.order_step0[fi.pos] + (uint32_t)fi.row : 0;
                // relocate ONLY on a row boundary — jumping mid-row while a knob
                // sweeps produces a burst of sub-row note fragments ("catch up")
                if (fi.frame >= spd - 1) {
                    if (loop_resync || cur_abs + 1 >= lend ||
                        cur_abs < lstart || cur_abs >= lend) {
                        // set_row alone within the current order preserves replay
                        // speed; set_position resets it — only re-seat on a real
                        // cross-pattern move
                        if (lo != fi.pos) xmp_set_position(s_ctx, lo);
                        xmp_set_row(s_ctx, lr);
                        loop_resync = false;
                        // the ring frame where the window's first row starts —
                        // the retrig anchors its stutter here
                        trk.loop_wrap_w = trk.wpos;
                    }
                }
            } else {
                // sync: rate-match the module tempo to the external clock via the
                // tempo factor (pitch-preserving). Slew so clock jitter drifts
                // instead of warbling. Nominal factor 1.0 when unsynced/unlocked.
                int live_bpm = trk.cur_bpm > 0 ? trk.cur_bpm : trk.mod_bpm;
                if (trk.sync && clock_core()->clk.locked && clock_core()->clk.bpm > 0 && live_bpm > 0) {
                    float ext_beat = clock_core()->clk.bpm / TRK_PPB_EFF();
                    // xmp_set_tempo_factor is a TIME multiplier (bigger = slower),
                    // bench-verified inverted 2026-07-11 — so the ratio is mod/ext.
                    // LIVE bpm, not load-time: IT songs change tempo mid-song and
                    // a stale ratio makes the servo fight the module.
                    float tgt = (float)live_bpm / ext_beat;
                    // PHASE PULL: rate-matching alone lets the row grid float
                    // against the pulses — also steer rows ONTO the clock.
                    // Beat phase is measured in TICKS (24 ticks = 1 beat holds
                    // for every speed: MOD speed 6 x 4 rows = IT speed 3 x 8
                    // rows) — a row-based phase breaks on IT modules. The
                    // audible position trails the render by the ring lead, so
                    // subtract it. Compare in PULSE phase (like the deck) so
                    // clock mult/div keeps working.
                    if (trk.ph_speed > 0 && clock_core()->clk.period > 0) {
                        float beat_fr = 44100.0f * 60.0f / ext_beat;
                        float ph_r = fmodf((float)trk.ph_row * (float)trk.ph_speed
                                           + (float)trk.ph_frame, 24.0f) / 24.0f;
                        float lead_b = (float)(trk.wpos - trk.rpos) / beat_fr;
                        // (K5 half / double: a module beat is 1 / mult clock beats long)
                        const float sm = trk.speed_mult, ppmb = TRK_PPB_EFF() / sm;
                        float p_trk = (ph_r - lead_b * sm) * ppmb;
                        p_trk -= floorf(p_trk);
                        float p_ext = (float)clock_core()->clk.since / (float)clock_core()->clk.period;
                        if (p_ext > 1.0f) p_ext = 1.0f;
                        float err = p_ext - p_trk;          // >0: rows behind the clock
                        if (err > 0.5f)  err -= 1.0f;
                        if (err < -0.5f) err += 1.0f;
                        if (err > 0.3f)  err = 0.3f;        // bounded pull (~15% bend max)
                        if (err < -0.3f) err = -0.3f;
                        if (ppmb >= 0.999f)                 // (under one pulse a module beat there is no phase to pull to)
                        tgt *= (1.0f - 0.5f * err);         // behind -> smaller factor = faster
                    }
                    if (tgt < 0.5f) tgt = 0.5f;
                    if (tgt > 2.0f) tgt = 2.0f;
                    tgt /= trk.speed_mult;              // K5: half / double
                    trk.tf_cur += 0.05f * (tgt - trk.tf_cur);
                } else {
                    trk.tf_cur += 0.05f * (1.0f / trk.speed_mult - trk.tf_cur);
                    trk.nudge_req = 0;    // sync dropped: no stale nudge firings
                }
                xmp_set_tempo_factor(s_ctx, trk.tf_cur);

                ov_mute();
                int r = xmp_play_buffer(s_ctx, s_scratch, TRK_CHUNK * 4, trk.loop ? 0 : 1);
                if (r < 0) trk.playing = false;       // module ended (loop off)
                else       ring_write(s_scratch, TRK_CHUNK);
                xmp_get_frame_info(s_ctx, &fi);
                // apply a pending scrub at the end of the current BAR (every 16th
                // step is a bar boundary), landing on the step that CONTINUES the
                // groove: same row phase as where we left (wrapped into the target
                // pattern) — which at a bar line is itself bar-aligned.
                if (trk.seek_req && last_norm_row >= 0 && fi.row != last_norm_row
                    && (fi.row % 16) == 0) {
                    trk.seek_req = false;
                    xmp_set_position(s_ctx, trk.seek_pos);
                    int tgt_rows = (trk.seek_pos >= 0 && trk.seek_pos < trk.n_orders)
                                 ? trk.order_rows[trk.seek_pos] : 0;
                    if (tgt_rows > 0) {
                        int land = fi.row % tgt_rows;
                        if (land > 0) xmp_set_row(s_ctx, land);
                    }
                    // NO ring_flush: the render is ~0.5 s ahead, so the ring still
                    // holds the tail of the current bar. Flushing would DROP it
                    // (cutting the bar short); instead we let it play out and the
                    // target lands right after, seamlessly on the bar line.
                    trk.nudge_req = 0;             // a scrub obsoletes pending nudges
                }
                // STEP-NUDGE (convergence S2): shift the row grid by whole
                // external-pulse quanta. The servo measures phase mod ONE pulse,
                // so a whole-pulse jump is invisible to it and the nudge STICKS
                // (a fractional jump would be pulled straight back out).
                // Known flag (plan): speeds >12 at ppb x4 overshoot via the
                // min-1-row clamp; the bounded pull absorbs the residue.
                if (trk.nudge_req != 0 && trk.sync && clock_core()->clk.locked &&
                    last_norm_row >= 0 && fi.row != last_norm_row &&
                    fi.speed > 0 && trk.total_steps > 0 &&
                    fi.pos >= 0 && fi.pos < trk.n_orders) {
                    int det = trk.nudge_req;
                    trk.nudge_req = 0;
                    float rpp = (24.0f / TRK_PPB_RAW()) / (float)fi.speed;
                    int rows = (int)lroundf(rpp * (float)det);
                    if (rows == 0) rows = det > 0 ? 1 : -1;   // never a no-op
                    int64_t tgt = (int64_t)trk.order_step0[fi.pos] + fi.row + rows;
                    int64_t ts = (int64_t)trk.total_steps;
                    tgt %= ts; if (tgt < 0) tgt += ts;
                    int no, nr;
                    abs_to_or((uint32_t)tgt, &no, &nr);
                    // set_position resets replay speed (house precedent) —
                    // only re-seat on a real cross-pattern move
                    if (no != fi.pos) xmp_set_position(s_ctx, no);
                    xmp_set_row(s_ctx, nr);
                    // NO ring_flush here either — same rationale as the scrub
                }
                last_norm_row = fi.row;
            }

            const bool newrow = fi.pos != trk.cur_pos || fi.row != trk.cur_row;
            if (trk.hist && (newrow || trk.hist_n == 0)) {      // a new row: log where it starts
                const uint32_t n = trk.hist_n;
                trk.hist[n % TRK_HIST].w = trk.wpos; trk.hist[n % TRK_HIST].pos = (uint16_t)fi.pos; trk.hist[n % TRK_HIST].row = (uint16_t)fi.row;
                trk.hist_n = n + 1;
            }
            trk.cur_pos = fi.pos; trk.cur_pat = fi.pattern; trk.cur_row = fi.row;
            if (newrow) rec_row(fi.pos, fi.row);
            trk.time_ms = fi.time; trk.total_ms = fi.total_time; trk.cur_bpm = fi.bpm;
            trk.ph_row = fi.row; trk.ph_frame = fi.frame; trk.ph_speed = fi.speed;
            ov_publish(&fi);
            if (trk.wpos - trk.rpos >= (trk.ov_chan >= 0 ? TRK_OV_LEAD / 2 : TRK_LOW_WATER)) trk.loading = false;
            if (!s_logged_play) {                 // one-shot: stack after first mix
                s_logged_play = true;
                trk.dbg_lw = uxTaskGetStackHighWaterMark(NULL);
                ESP_LOGI(TAG, "first play fill; render stack low-water=%u B",
                         uxTaskGetStackHighWaterMark(NULL));
            }
            continue;                             // keep filling, no delay
        }
        vTaskDelay(1);   // >=1 tick: pdMS_TO_TICKS(5)==0 at 100Hz = busy-spin
    }

    trk.ov_ok = false; s_mod = NULL; vTaskDelay(2);
    if (s_have_module) { xmp_end_player(s_ctx); xmp_release_module(s_ctx); }
    rec_drop();
    xmp_free_context(s_ctx);
    worker_exit(&s_rd);
}

// ---- lifecycle --------------------------------------------------------------
const char *const trk_mtx_labels[TRKM_N] = {
    "Loop Pos", "Filter", "Loop Len", "Reso", "Speed", "Channel"
};
// TAPE'S ORDER (Arlo 12-19), shared by the sample players (Tape, Deck,
// DoubleDecker): K6 loop position, K7 loop length, K8 filter. Resonance is a
// Setup row (still a matrix row, unassigned, for anyone who wants it on a
// knob or a jack); K5 is free.
static const int8_t trk_mtx_defaults[TRKM_N] = {
    /* LPOS */ 5, /* FILT */ 7, /* LLEN */ 6, /* RESO */ -1, /* SPEED */ -1, /* CHAN */ 4      // (K5 was Speed for a day, 12-21)
};

static esp_err_t tracker_start(void)
{
    // a render task that outlived the last stop() owns the ONE static libxmp
    // context: a second task on it frees it under the first (a panic)
    if (!worker_idle(&s_rd, 3000)) { ESP_LOGE(TAG, "old render task still running"); return ESP_ERR_INVALID_STATE; }
    char keep_file[TRK_NAME_LEN];
    bool keep_loop = trk.loop, keep_sync = trk.sync, keep_amiga = trk.amiga;
    strlcpy(keep_file, trk.file, sizeof(keep_file));   // survive the memset

    memset(&trk, 0, sizeof(trk));
    trk.ring = heap_caps_malloc((size_t)TRK_RING_FRAMES * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (!trk.ring) { ESP_LOGE(TAG, "PSRAM ring alloc failed"); return ESP_ERR_NO_MEM; }
    {   // the screen's tables, one PSRAM block (none: the screen shows the map without shades and no scroll)
        uint8_t *b = heap_caps_malloc(256 * 4 + TRK_HIST * sizeof(struct trk_hist) + 256 * 2 + TRK_MAX_ORDERS + TRK_VIS_BYTES, MALLOC_CAP_SPIRAM);
        if (b) {
            trk.vis_off = (uint32_t *)b; b += 256 * 4;
            trk.hist = (struct trk_hist *)b; b += TRK_HIST * sizeof(struct trk_hist);
            trk.vis_rows = (uint16_t *)b; b += 256 * 2;
            trk.order_pat = b; b += TRK_MAX_ORDERS;
            trk.vis = b;
            memset(trk.order_pat, 0, TRK_MAX_ORDERS);
        }
    }
    // ensure the module folder exists (harmless if already there); uploads and
    // the browser both live under it
    sd_lock_take();
    mkdir(TRK_DIR_VFS, 0777);
    sd_lock_give();
    trk.loop = keep_loop; trk.sync = keep_sync; trk.amiga = keep_amiga;
    // These were recomputed from CV every block, so they never needed a sensible
    // starting value. As CATCH bases they do: filt_cv 0 would boot the filter
    // fully LP-closed and the knob could only catch it at the far left.
    trk.filt_cv = 2048;              // the bypass notch
    trk.flt_res_cv = 0;
    cvmtx_init(&trk.mtx, trk_mtx_labels, TRKM_N, trk_mtx_defaults);
    cvmtx_set_takeover(&trk.mtx, TRKM_FILT, CVM_TK_CATCH);   // was TRK_PASSTOL
    cvmtx_set_takeover(&trk.mtx, TRKM_RESO, CVM_TK_CATCH);
    cvmtx_set_takeover(&trk.mtx, TRKM_SPEED, CVM_TK_CATCH);
    trk.speed_cv = 2048; trk.speed_mult = 1.0f;
    trk.mtx.nodirty = (uint16_t)(1u << TRKM_LPOS);   // window moves are performance
    strlcpy(trk.file, keep_file, sizeof(trk.file));
    trk.tf_cur = 1.0f;
    trk.loop_len = 4;               // sane until process() reads CV7
    trk.state = TRK_EMPTY;

    // 16 KB stack. It was 32 KB (falling back to 26.6 / 22.5), because loading
    // peaked at 18.9 KB — but 16.5 KB of that was ONE frame, a 16 KB buffer on
    // the stack in libxmp's set_md5sum (now 512 bytes, see libxmp/UPSTREAM.md).
    // Measured on the unit 2026-12-22 after that: 4.5 KB peak over load and play,
    // .IT up to 982 KB / 18 channels and .MOD. 16 KB leaves room for the deepest
    // frame in any other loader (8.4 KB, the inflate one). Task stacks are
    // INTERNAL RAM and it is scarce: at 26.6 KB the Tracker left 13 KB free with
    // 4 KB the largest block, so screenshots and OTA failed while it was loaded.
    // An unchecked create failure once left the machine WEDGED in LOADING
    // (bench 2026-07-17), so still descend fail-soft and say so.
    static const uint32_t trk_stacks[] = { 16384, 12288, 10240 };
    bool task_ok = false;
    for (int i = 0; i < 3 && !task_ok; i++) {
        // ON THE AUDIO CORE (12-27). Left to the scheduler, the task stayed on whichever core it started on. On
        // core 0 it sat behind the UI (11), WiFi and the web server: its 10 ms wait ran to 20-50 ms and one render
        // call took up to 90 ms during a screenshot, more than the 46 ms a picked channel keeps ahead, so every
        // web request dropped audio (70-250 blocks a screenshot). Here only the audio task (about a tenth of the
        // core) is above it: the same requests cost nothing.
        task_ok = worker_spawn_core(&s_rd, render_task, "trk_render", trk_stacks[i], NULL, 5, NULL, 1);
        if (task_ok) {
            trk.dbg_stk = trk_stacks[i];
            if (i > 0)
                ESP_LOGW(TAG, "render task on a TRIMMED %u B stack (internal RAM tight)", trk_stacks[i]);
        }
    }
    audio_status_set_voices("tracker", "");
    if (!task_ok) {
        ESP_LOGE(TAG, "render task create FAILED at every stack size — no internal RAM");
        strlcpy(trk.fail_why, "no RAM for render", sizeof(trk.fail_why));
        trk.state = TRK_FAIL;
        return ESP_OK;                 // machine switches in; screen says WHY
    }

    if (trk.file[0]) tracker_request_load(trk.file);   // restore last module
    return ESP_OK;
}

static void tracker_stop(void)
{
    trk.playing = false;
    if (!worker_stop(&s_rd, 3000)) { ESP_LOGE(TAG, "render task did not stop; leaking ring"); return; }
    free(trk.ring);
    trk.ring = NULL;
    trk.vis_ch = 0; trk.hist_n = 0;
    { void *b = trk.vis_off; trk.vis = NULL; trk.order_pat = NULL; trk.vis_rows = NULL; trk.hist = NULL; trk.vis_off = NULL; free(b); }
}

static void tracker_process(int32_t out[MACHINE_BLOCK], const int32_t in[MACHINE_BLOCK],
                            const machine_io_t *io)
{
    if (!trk.ring) return;

    // conditioned CV (cvsmooth.h): every knob read in this function goes through the
    // median. The clock input is NOT median-filtered — clockin_block has its own
    // Schmitt + period gates and needs the raw edge timing.
    static cvmed_t s_tmed[8];
    static int s_cvm[8];
    for (int k = 0; k < 8; k++) s_cvm[k] = cvmed_step(&s_tmed[k], io->cv[k]);
    { int cs = clock_core_src(); trk.mtx.skip_src = (cs >= 0 && cs <= 7) ? (int8_t)cs : -1; }
    cvmtx_track(&trk.mtx, s_cvm);

    // transport gates — the unified TR grammar (convergence S4, shared
    // trig_gate.h): TR1 tap = play/pause (fires on RELEASE now), TR1
    // hold-release = restart from the top; TR2 press = loop toggle (engage
    // ON PRESS — instant, beat-true), TR2 held past the threshold =
    // MOMENTARY loop (the long release toggles back out).
    static trig_gate_t tg1, tg2;
    const int nfr = MACHINE_BLOCK / 2;
    tg_event_t e1 = trig_gate_step_ex(&tg1, !(io->trig_level & 1), io->trig_rising & 1, nfr);
    tg_event_t e2 = trig_gate_step_ex(&tg2, !(io->trig_level & 2), io->trig_rising & 2, nfr);
    const int oc = trk.ov_chan;
    if (oc >= 0) e1 = TG_NONE;                       // PLAY OVER: TR1 is the trigger (the encoder press plays / stops)
    if (e1 == TG_REL_SHORT) trk.playing = !trk.playing;
    else if (e1 == TG_REL_LONG) trk.restart_req = true;
    // RECORDING: with a channel picked on a module that can be edited, TR2 is the punch (a tap) and the rub-out
    // (held). The loop is set before the channel is picked (K5 fully left gives TR2 back to it).
    {
        static int rec_ch = -1;
        static bool er_press;                           // this press rubbed out: letting go is not a punch
        const bool rk = oc >= 0 && trk.rec_ok && trk.state == TRK_READY;
        if (rk) {
            const bool er = tg2.held > 11025 && trk.playing;        // a quarter of a second
            if (er) er_press = true;
            if (e2 == TG_REL_SHORT && !er_press) {
                if (trk.rec) trk.rec = false;
                else if (trk.playing) { trk.rec = true; rec_ch = oc; }
            }
            if (e2 == TG_REL_SHORT || e2 == TG_REL_LONG) er_press = false;
            trk.rec_erase = er;
            e2 = TG_NONE;
        } else { trk.rec_erase = false; er_press = false; }
        if (trk.rec && (!rk || !trk.playing || oc != rec_ch)) trk.rec = false;
    }
    if (e2 == TG_PRESS || e2 == TG_REL_LONG) trk.loop_toggle_req = true;
    trk.tr_held = (uint8_t)((tg1.held > 6600 && oc < 0 ? 1 : 0) | (tg2.held > 6600 ? 2 : 0));

    // loop window from CV: CV7 (idx 6) = length selector, CV6 (idx 5) = position.
    // Deadband the raw CVs so ADC noise can't jitter length/position — otherwise
    // the loop resizes/relocates every block and retriggers constantly.
    // THE CV7 LADDER. Below one step it stops being a pattern loop and becomes a
    // RETRIG (audio-domain stutter — see retrig_div in the header); at one step
    // and above it is the pattern-cursor loop, now up to 256 steps because a
    // pattern is typically 64 rows and the old 32-step ceiling could not hold even
    // one. Windows clamp to the song and snap to whole beats when synced, so long
    // rungs cap out gracefully on short modules.
    // ...up to 1024 steps (Arlo), which on a typical 64-row pattern is sixteen
    // patterns — most modules end well before that, and the window simply clamps
    // to the song when it does.
    static const int lad_len[15] = {1, 1, 1, 1,  1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1024};
    static const int lad_div[15] = {16, 8, 4, 2, 0, 0, 0, 0,  0,  0,  0,   0,   0,   0,    0};
    #define TRK_LEN_STEPS 15
    static int cv_len_h = -1, cv_pos_h = -1;
    // mtx.skip_src replaces the per-channel clock_src_is_cv holds: the deadband
    // below is a JITTER filter, not a gate, and a pulse train sails through it
    // and resizes the loop every pulse. Unassigned or not-yet-taken-over leaves
    // the held value standing, exactly as the old guard did.
    // The SEED is load-bearing: loop_len and loop_pos_cv have no stored value of
    // their own, so before the knob is touched there is nothing to hold and the
    // window has to come from somewhere. It reads the destination's ASSIGNED
    // channel — it used to be hardwired to CV7/CV6, which was right when the
    // routing was too, but wrong the moment the matrix could point elsewhere.
    float kk;
    int lsc = cvmtx_src(&trk.mtx, TRKM_LLEN), psc = cvmtx_src(&trk.mtx, TRKM_LPOS);
    int cv_len = (cv_len_h >= 0) ? cv_len_h : (lsc >= 0 ? s_cvm[lsc] : 0);
    int cv_pos = (cv_pos_h >= 0) ? cv_pos_h : (psc >= 0 ? s_cvm[psc] : 0);
    if (cvmtx_abs(&trk.mtx, TRKM_LLEN, &kk)) cv_len = (int)(kk * 4095.0f);
    if (cvmtx_abs(&trk.mtx, TRKM_LPOS, &kk)) cv_pos = (int)(kk * 4095.0f);
    // (median: the +/-60 deadband below is a
                                                // JITTER filter — a 1200-count outlier
                                                // sails straight through it and resizes
                                                // the loop for a block
    if (cv_len_h < 0) cv_len_h = cv_len;
    if (cv_pos_h < 0) cv_pos_h = cv_pos;
    if (cv_len - cv_len_h > 60 || cv_len_h - cv_len > 60) cv_len_h = cv_len;
    if (cv_pos - cv_pos_h > 60 || cv_pos_h - cv_pos > 60) cv_pos_h = cv_pos;
    int li = cv_len_h * TRK_LEN_STEPS / 4096;
    if (li < 0) li = 0;
    if (li > TRK_LEN_STEPS - 1) li = TRK_LEN_STEPS - 1;
    trk.loop_len = lad_len[li];

    trk.retrig_div = trk.loop_engage ? lad_div[li] : 0;   // retrig lives INSIDE the loop
    trk.loop_pos_cv = cv_pos_h;

    // ---- RETRIG: stutter the HEAD OF THE SELECTED ROW.
    // The pattern loop is holding a ONE-STEP window at CV6's position, so the
    // renderer is producing that row over and over. The retrig wraps the first
    // 1/div of each rendered row — which means CV6 chooses WHICH LINE stutters
    // (Arlo: "can retrig be shifted by start position to choose a different line
    // to retrig on"). The cursor keeps ADVANCING, so the renderer keeps running,
    // the clock keeps ticking and the PLL never notices; only the read pointer
    // wraps. A row = `speed` ticks and 24 ticks make a beat at any speed, so
    // step = beat * speed / 24.
    static uint32_t rt_len = 0, rt_base = 0, rt_pending = 0, rt_seen = 0;
    uint32_t want_len = 0;
    if (trk.retrig_div > 0) {
        int bpm = trk.cur_bpm > 20 ? trk.cur_bpm : 125;
        int spd = trk.ph_speed > 0 ? trk.ph_speed : 6;
        float beat_fr = (float)TRK_RATE * 60.0f / (float)bpm;
        float step_fr = beat_fr * (float)spd / 24.0f;
        want_len = (uint32_t)(step_fr / (float)trk.retrig_div);
        if (want_len < 256) want_len = 256;                    // ~6 ms floor
        if (want_len > TRK_RING_FRAMES / 3) want_len = TRK_RING_FRAMES / 3;
    }
    rt_len = want_len;
    trk.retrig_len = rt_len;
    if (!rt_len) { rt_base = 0; rt_pending = 0; }   // released: straight back to play
    // the render task marks the ring frame where the window's first row begins.
    // Adopt it only once the CURSOR reaches it (the renderer runs ahead).
    if (trk.loop_wrap_w != rt_seen) { rt_seen = trk.loop_wrap_w; rt_pending = rt_seen; }
    bool retrig = (rt_len > 0 && rt_base > 0);

    // ---- DJ FILTER (CV6 sweep / CV7 resonance) — what the knobs do when the loop
    // is NOT engaged. The loop BORROWS both knobs; on release each comes back by
    // PASS-THROUGH pickup: inert until it crosses back through the value the engine
    // is still using, so leaving a loop cannot slam the filter (the deck's lesson).
    #define TRK_FLT_FMAX  1.0f
    #define TRK_Q_CLEAN   2.0f
    #define TRK_Q_SQUELCH 0.10f
    // pk6/pk7 + TRK_PASSTOL are gone: CVM_TK_CATCH is that mechanism, and the
    // tolerance moved into the widget verbatim as CVM_CATCH_TOL. The rearm on
    // loop release survives per destination, for the case where the user has
    // assigned Filter or Reso to a channel the loop pair also uses.
    static bool loop_was = false;
    if (!trk.loop_engage && loop_was) {
        cvmtx_rearm_dest(&trk.mtx, TRKM_FILT);
        cvmtx_rearm_dest(&trk.mtx, TRKM_RESO);
    }
    loop_was = trk.loop_engage;

    // Filter and Reso have their own knobs now — no longer borrowed by the loop,
    // so no loop_engage gate. CATCH takeover (was TRK_PASSTOL, now the widget's):
    // the knob is inert until it reaches the value in use, so nothing jumps. The
    // conditioned read cvmtx uses is the same median that stopped a lone ADC
    // outlier from both slamming the cutoff and falsely releasing the pickup.
    cvmtx_set_base(&trk.mtx, TRKM_FILT, (float)trk.filt_cv    / 4095.0f);
    cvmtx_set_base(&trk.mtx, TRKM_RESO, (float)trk.flt_res_cv / 4095.0f);
    if (cvmtx_abs(&trk.mtx, TRKM_FILT, &kk)) trk.filt_cv    = (int)(kk * 4095.0f);
    if (cvmtx_abs(&trk.mtx, TRKM_RESO, &kk)) trk.flt_res_cv = (int)(kk * 4095.0f);
    {   // K5: the channel to play over. Fully left = off, then the channels left to right; a slot is held until
        // the knob is well into the next (a knob on a boundary must not flap)
        const int nch = trk.channels > TRK_VIS_CH ? TRK_VIS_CH : trk.channels;
        int c = trk.ov_chan;
        if (cvmtx_abs(&trk.mtx, TRKM_CHAN, &kk) && nch > 0) {
            const float p = kk * (float)(nch + 1);
            if (fabsf(p - ((float)c + 1.5f)) > 0.7f) c = (int)p - 1;
            if (c >= nch) c = nch - 1;
        } else if (cvmtx_src(&trk.mtx, TRKM_CHAN) < 0 || nch < 1) c = -1;
        if (c >= nch) c = -1;
        trk.ov_chan = c;
    }
    cvmtx_set_base(&trk.mtx, TRKM_SPEED, (float)trk.speed_cv / 4095.0f);
    if (cvmtx_abs(&trk.mtx, TRKM_SPEED, &kk)) trk.speed_cv = (int)(kk * 4095.0f);
    {   // the Deck's curve: snapped while a clock is followed (hysteresis, a knob on a boundary must not flap)
        const int pc = trk.speed_cv;
        float m = trk.speed_mult;
        if (trk.sync && clock_core()->clk.locked) {
            if (m != 0.5f && m != 2.0f) m = 1.0f;
            if (pc < 964) m = 0.5f; else if (pc > 3132) m = 2.0f; else if (pc > 1084 && pc < 3012) m = 1.0f;
        } else if (pc >= 1843 && pc <= 2253) m = 1.0f;
        else if (pc > 2253) m = 1.0f + (float)(pc - 2253) / 1842.0f;
        else m = 0.5f + (float)pc / 1843.0f * 0.5f;
        trk.speed_mult = m;
    }
    {
        int fcv = trk.filt_cv;
        int mode = 0;
        float fc = 0;
        if (fcv < 2048 - 150) {                  // LP zone: sweeps DOWN to the left
            mode = 1;
            float t = (float)fcv / (2048.0f - 150.0f);
            fc = 80.0f * powf(150.0f, t);                    // 80 Hz .. 12 kHz
        } else if (fcv > 2048 + 150) {           // HP zone: sweeps UP to the right
            mode = 2;
            float t = (float)(fcv - 2048 - 150) / (4095.0f - 2048.0f - 150.0f);
            fc = 30.0f * powf(200.0f, t);                    // 30 Hz .. 6 kHz
        }
        trk.flt_mode = mode;
        float f_t = mode ? svf_coef(fc, (float)TRK_RATE, TRK_FLT_FMAX) : 0.0f;
        trk.flt_f += 0.2f * (f_t - trk.flt_f);   // slewed: no zipper on a fast sweep
        // a Chamberlin with low damping AND a high coefficient self-oscillates, so
        // the damping floor has to rise with the cutoff (the drums lesson)
        float q_t = svf_damp((float)trk.flt_res_cv / 4095.0f, TRK_Q_SQUELCH, TRK_Q_CLEAN);
        float qfloor = TRK_Q_SQUELCH + 0.8f * (trk.flt_f > 0.85f ? (trk.flt_f - 0.85f) : 0.0f);
        if (q_t < qfloor) q_t = qfloor;
        trk.flt_q += 0.2f * (q_t - trk.flt_q);
    }
    int fmode = trk.flt_mode;

    int frames = MACHINE_BLOCK / 2;
    static int16_t last_l = 0, last_r = 0;
    bool starved = false;
    for (int fno = 0; fno < frames; fno++) {
        bool can_play = trk.playing && !trk.loading && trk.rpos + 1 < trk.wpos;
        if (!can_play && trk.playing && !trk.loading && !trk.seek_req && trk.wpos > 0
            && trk.rpos + 1 >= trk.wpos)
            starved = true;
        float gt = can_play ? 1.0f : 0.0f;
        trk.out_gain += (gt - trk.out_gain) * 0.015f;
        if (!can_play) {
            last_l = (int16_t)(last_l * 0.94f);
            last_r = (int16_t)(last_r * 0.94f);
            out[fno * 2]     = (int32_t)last_l << 16;
            out[fno * 2 + 1] = (int32_t)last_r << 16;
            continue;
        }
        // adopt the row anchor as the cursor arrives at it
        if (rt_pending && trk.rpos >= rt_pending) { rt_base = rt_pending; rt_pending = 0; }
        retrig = (rt_len > 0 && rt_base > 0 && trk.rpos >= rt_base);
        // RETRIG: wrap the first rt_len frames of the CURRENT ROW. The cursor still
        // advances (so the renderer keeps filling and nothing starves) — only the
        // READ pointer folds back. Frames we re-read sit at most one step behind
        // the cursor, comfortably inside the 2 s ring.
        uint32_t rf = retrig ? (rt_base + ((trk.rpos - rt_base) % rt_len)) : trk.rpos;
        uint32_t i = rf % TRK_RING_FRAMES;
        float fl = (float)trk.ring[i * 2]     * trk.out_gain;
        float fr = (float)trk.ring[i * 2 + 1] * trk.out_gain;
        if (fmode) {                             // the DJ sweep (util/svf.h)
            float lo, hi;
            svf_step(&trk.flt_l, fl, trk.flt_f, trk.flt_q, &lo, NULL, &hi);
            fl = (fmode == 1) ? lo : hi;
            svf_step(&trk.flt_r, fr, trk.flt_f, trk.flt_q, &lo, NULL, &hi);
            fr = (fmode == 1) ? lo : hi;
            if (fl > 32767) fl = 32767;
            if (fl < -32768) fl = -32768;
            if (fr > 32767) fr = 32767;
            if (fr < -32768) fr = -32768;
        } else {
            svf_park(&trk.flt_l, fl);            // park at the signal: no thump when
            svf_park(&trk.flt_r, fr);            // the filter re-engages
        }
        int16_t l = (int16_t)fl, r = (int16_t)fr;
        last_l = l; last_r = r;
        out[fno * 2]     = (int32_t)l << 16;
        out[fno * 2 + 1] = (int32_t)r << 16;
        trk.rpos++;
    }
    if (starved) trk.dbg_starve++;

    {   // THE PLAY-OVER VOICE. Mono, linear interpolation, the sample's own forward loop. A sample with a loop
        // sounds while the gate is held; one without plays out (a trigger pulse must not cut a drum short).
        static struct { struct trk_ovs s; bool on, rel; uint32_t ip; float fr, env; } ov;
        // a take with no sample picked keeps the sample and the note the channel had at the punch: the notes it
        // records play back on that channel, and "the channel's last note" must not chase them
        static struct trk_ovs latch; static bool was_rec;
        const bool recn = trk.rec;
        if (recn && !was_rec) latch = trk.ov_slot[trk.ov_cur];
        was_rec = recn;
        const bool gate = !(io->trig_level & 1);
        bool trig = false;
        if (!trk.ov_ok || trk.ov_chan < 0) ov.on = false;          // the module is going away, or K5 let go
        else if (io->trig_rising & 1) {
            ov.s = (recn && !trk.rec_smp) ? latch : trk.ov_slot[trk.ov_cur];
            ov.on = true; ov.rel = false; ov.ip = 0; ov.fr = 0.0f; ov.env = 0.0f;
            trig = true;
        }
        if (ov.on) {
            int semis = (s_cvm[0] - 877 + 24) / 49;                // CV1, 1 V/oct above the jack's idle (Synth's scale)
            if (semis < 0) semis = 0;
            if (semis > 60) semis = 60;
            if (recn) {                                            // in a take: a MOD's three octaves, folded, so what sounds is what is written
                int key = (int)ov.s.key + semis;
                while (key > 83) key -= 12;
                while (key < 48) key += 12;
                semis = key - (int)ov.s.key;
                if (trig && recn) {
                    const uint32_t w = trk.rec_qw;
                    if (w - trk.rec_qr < 16) { trk.rec_q[w % 16] = (struct trk_rq){ trk.rpos, (uint8_t)key, ov.s.smp, 0 }; trk.rec_qw = w + 1; }
                }
            }
            float step = ov.s.step0 * powf(2.0f, (float)semis / 12.0f);
            if (step > 16.0f) step = 16.0f;
            if (ov.s.loop && !gate && !ov.rel) {
                ov.rel = true;
                if (recn) {                                        // a looped sample let go: the pattern needs to hear that too
                    const uint32_t w = trk.rec_qw;
                    if (w - trk.rec_qr < 16) { trk.rec_q[w % 16] = (struct trk_rq){ trk.rpos, 0, 0, 1 }; trk.rec_qw = w + 1; }
                }
            }
            const float g = ov.s.vol * 0.3f;
            for (int fno = 0; fno < frames && ov.on; fno++) {
                const uint32_t i0 = ov.ip;
                uint32_t i1 = i0 + 1;
                if (ov.s.loop && i1 >= (uint32_t)ov.s.lpe) i1 = (uint32_t)ov.s.lps;
                if (i1 >= (uint32_t)ov.s.len) i1 = i0;
                float a, b;
                if (ov.s.b16) { a = (float)((const int16_t *)ov.s.d)[i0]; b = (float)((const int16_t *)ov.s.d)[i1]; }
                else { a = (float)((int)(int8_t)ov.s.d[i0] << 8); b = (float)((int)(int8_t)ov.s.d[i1] << 8); }
                if (ov.rel) { ov.env -= 1.0f / 400.0f; if (ov.env <= 0.0f) { ov.on = false; break; } }
                else if (ov.env < 1.0f) ov.env += 1.0f / 48.0f;
                float tail = 1.0f;                                 // a one-shot's last frames, faded
                if (!ov.s.loop && (uint32_t)ov.s.len - i0 < 64) tail = (float)((uint32_t)ov.s.len - i0) / 64.0f;
                const int32_t v = (int32_t)((a + (b - a) * ov.fr) * g * ov.env * tail);
                for (int c = 0; c < 2; c++) {
                    int32_t x = (out[fno * 2 + c] >> 16) + v;
                    if (x > 32767) x = 32767;
                    if (x < -32768) x = -32768;
                    out[fno * 2 + c] = x << 16;
                }
                ov.fr += step;
                const uint32_t adv = (uint32_t)ov.fr;
                ov.fr -= (float)adv; ov.ip += adv;
                if (ov.s.loop) { if (ov.ip >= (uint32_t)ov.s.lpe) ov.ip = (uint32_t)ov.s.lps + (ov.ip - (uint32_t)ov.s.lpe) % (uint32_t)(ov.s.lpe - ov.s.lps); }
                else if (ov.ip + 1 >= (uint32_t)ov.s.len) ov.on = false;
            }
        }
        trk.ov_sound = ov.on;
    }

    // CV clock conditioning: the shared front-end (clockin_t) — floor-tracked
    // Schmitt + ppb-scaled gates; drops the lock for a clean relock when the
    // ppb setting actually changes
    // (the CORE clock is ticked by the audio task before process() — clock.h)
}

// ---- preset -----------------------------------------------------------------
static cJSON *tracker_preset_save(void)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "file", trk.file);
    cJSON_AddBoolToObject(o, "loop", trk.loop);
    cJSON_AddBoolToObject(o, "sync", trk.sync);
    cJSON_AddBoolToObject(o, "amiga", trk.amiga);
    cJSON_AddBoolToObject(o, "show_text", trk.show_text);
    cJSON_AddBoolToObject(o, "loop_freeze", trk.loop_freeze);
    cvmtx_save(&trk.mtx, o);                // "mxs"/"mxa"/"mxm"
    cJSON_AddNumberToObject(o, "cvv", 2);   // knob-map version: 2 = Tape's order
    cJSON_AddNumberToObject(o, "res", trk.flt_res_cv);
    return o;
}

static void tracker_preset_load(const cJSON *node)
{
    // defaults ONLY for "no saved state": a body is otherwise a partial update
    // that overwrites just the keys it carries — resetting first meant a web
    // post of {"file":..} alone wiped sync, the flags and the matrix (#166)
    if (!node) {
        trk.loop = true; trk.sync = false; trk.amiga = true;
        trk.show_text = false;      // the sample-name panel is opt-in now (Arlo):
                                    // the play bar is the page, not a caption block
        trk.loop_freeze = false;
        trk.flt_res_cv = 0;
        trk.file[0] = 0;
        cvmtx_reset_defaults(&trk.mtx);
        return;
    }
    cJSON *j;
    // a map saved before the Tape order is dropped (the defaults apply); the
    // web page sends "cvv" along with a matrix edit
    j = cJSON_GetObjectItemCaseSensitive(node, "cvv");
    if (j && cJSON_IsNumber(j) && j->valueint >= 2) {
        cvmtx_load(&trk.mtx, node);
        // a map saved while K5 was Speed: the channel pick takes the knob, Speed stays a matrix row
        if (trk.mtx.src[TRKM_CHAN] >= 0 && trk.mtx.src[TRKM_CHAN] == trk.mtx.src[TRKM_SPEED]) trk.mtx.src[TRKM_SPEED] = -1;
        cvmtx_rearm(&trk.mtx);     // knobs recapture against the loaded values
    }
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "res")) && cJSON_IsNumber(j)) {
        int r = j->valueint;
        trk.flt_res_cv = r < 0 ? 0 : r > 4095 ? 4095 : r;
    }
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "loop")))  trk.loop  = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "sync")))  trk.sync  = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "amiga"))) trk.amiga = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "show_text"))) trk.show_text = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "loop_freeze"))) trk.loop_freeze = cJSON_IsTrue(j);
    // the recorder's screen items, for the web page and the bench (not saved): the sample, and one action
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "rsmp")) && cJSON_IsNumber(j)) trk.rec_smp = (uint8_t)(j->valueint < 0 ? 0 : j->valueint > 31 ? 31 : j->valueint);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "rcmd")) && cJSON_IsString(j)) {
        static const char *const k_cmd[] = { "", "undo", "clear", "new", "addpat", "duppat" };
        if (!strcmp(j->valuestring, "save")) tracker_rec_save();
        else if (!strcmp(j->valuestring, "revert")) { if (trk.file[0]) tracker_request_load(trk.file); }
        else for (int k = 1; k < 6; k++) if (!strcmp(j->valuestring, k_cmd[k])) tracker_rec_request(k);
    }
    // "clk_src" / "ppb" (pre-core-clock presets) are ignored: the clock is a
    // module-wide setting now and a preset must not silently repoint it
    // file restore happens in start() (needs the render task up) — stash it
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "file")) && cJSON_IsString(j) && j->valuestring[0]) {
        strlcpy(trk.file, j->valuestring, sizeof(trk.file));
        // live change via teleremote (render task already running): hot-reload
        // if the picked module differs from what's loaded. At machine-start
        // restore the render task isn't up yet (s_rd.run false), so start() does
        // the initial load and this stays quiet — avoiding a double load.
        if (s_rd.run && strcmp(trk.file, s_cur_file) != 0)
            tracker_request_load(trk.file);
    }
}

extern const machine_ui_t tracker_menu_ui;

static int trk_inputs(machine_input_t *o, int max)
{
    int n = 0;
    // the four continuous jobs are CV MATRIX destinations now, one per knob;
    // the clock_src_is_cv guards that hid them are mtx.skip_src
    MI_ADD(mi("play/stop (hold: restart)", 8));
    MI_ADD(mi("loop on/off", 9));
    return n;
}

const machine_t machine_tracker = {
    .name = "Tracker",
    .start = tracker_start,
    .stop = tracker_stop,
    .process = tracker_process,
    .preset_save = tracker_preset_save,
    .preset_load = tracker_preset_load,
    .inputs = trk_inputs,
    .ui = &tracker_menu_ui,
};
