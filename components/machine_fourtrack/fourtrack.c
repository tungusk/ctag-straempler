// Four-track card recorder — engine and reader. See fourtrack_priv.h for the design.
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "cJSON.h"
#include "sd_lock.h"
#include "machine.h"
#include "cvsmooth.h"
#include "cvmtx.h"
#include "clock.h"
#include "audio.h"
#include "trig_gate.h"
#include "worker.h"
#include "fxchain.h"
#include "fourtrack_priv.h"

static const char *TAG = "4TRK";
ft_state_t ft;
static worker_t s_rd;
static uint8_t s_e, s_fb; static float s_bar;      // what the echo was last told (start() forgets them: the delay is new each time)
static int16_t *s_stage;                  // FT_CHUNK frames, internal DMA-capable RAM (the card cannot read into PSRAM)
static FILE *s_f[FT_TRACKS];
static ft_map_t s_rmap;                   // the map in force at ft.wfill (the reader's)

#define RMASK (FT_RING - 1)
#define QMASK (FT_RECRING - 1)

const char *const fourtrack_mtx_labels[FTM_N] = { "Level", "Pan", "Send", "Tone" };
static const int8_t ft_mtx_defaults[FTM_N] = { 4, 5, 6, 7 };      // K5 level, K6 pan, K7 send, K8 tone, of the selected track
const char *const fourtrack_echo_names[FT_NECHO] = { "Off", "1/8", "1/8.", "1/4", "1/4.", "1/2" };
static const float ft_echo_beats[FT_NECHO] = { 0, 0.5f, 0.75f, 1.0f, 1.5f, 2.0f };

uint32_t fourtrack_song_len(void)
{
    uint32_t m = 0;
    for (int k = 0; k < FT_TRACKS; k++) if (ft.tr[k].len > m) m = ft.tr[k].len;
    return m;
}

// ---- peaks (reader task writes, the page reads) --------------------------------
static void pk_note(int k, uint32_t f, const int16_t *d, uint32_t n, bool fresh)
{
    uint8_t *pk = ft.tr[k].pk;
    if (!pk) return;
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t b = (f + i) >> FT_PKSH;
        if (b >= FT_PKN) break;
        if (fresh && !((f + i) & ((1u << FT_PKSH) - 1))) pk[b] = 0;      // a newly recorded stretch starts its buckets over
        int a = d[i]; if (a < 0) a = -a;
        a = (a >> 7) + 1; if (a > 255) a = 255;
        if (a > pk[b]) pk[b] = (uint8_t)a;
    }
}

// ---- the card (reader task only) ---------------------------------------------
static int s_song = 1;                   // the song whose files are open (ft.song is the UI's wish; the reader follows it in open_song)
static void track_path(int k, char *p, size_t n) { snprintf(p, n, "/sdcard/usr/LOOPS/FT%02d_%d.WAV", s_song, k + 1); }
// All bulk card traffic goes through the file descriptor, never stdio: a FILE's small buffer would cut every
// 4 KB read into dozens of single-sector ones. (The FILE is only how the file gets opened and closed.)
static bool rd_at(int k, uint32_t off, void *buf, uint32_t bytes, uint32_t *got)
{
    const int fd = fileno(s_f[k]);
    *got = 0;
    if (lseek(fd, (off_t)off, SEEK_SET) < 0) return false;
    while (*got < bytes) { const ssize_t r = read(fd, (uint8_t *)buf + *got, bytes - *got); if (r <= 0) break; *got += (uint32_t)r; }
    return true;
}
static bool wr_at(int k, uint32_t off, const void *buf, uint32_t bytes)
{
    const int fd = fileno(s_f[k]);
    if (lseek(fd, (off_t)off, SEEK_SET) < 0) return false;
    for (uint32_t done = 0; done < bytes; ) { const ssize_t r = write(fd, (const uint8_t *)buf + done, bytes - done); if (r <= 0) return false; done += (uint32_t)r; }
    return true;
}

static uint32_t s_hdr[FT_TRACKS];         // where each file's audio starts (ours: FT_HDR; a file from elsewhere: wherever its data chunk is)

static void le32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
// a new file's header: RIFF, fmt, a padding chunk, then data at byte FT_HDR
static void put_hdr(uint8_t *h)
{
    memset(h, 0, FT_HDR);
    memcpy(h, "RIFF", 4); le32(h + 4, FT_HDR - 8);
    memcpy(h + 8, "WAVEfmt ", 8);
    static const uint8_t fmt[20] = { 16, 0, 0, 0, 1, 0, 1, 0, 0x44, 0xAC, 0, 0, 0x88, 0x58, 1, 0, 2, 0, 16, 0 };   // PCM, mono, 44100, 16 bit
    memcpy(h + 16, fmt, 20);
    memcpy(h + 36, "PAD ", 4); le32(h + 40, FT_HDR - 44 - 8);
    memcpy(h + FT_HDR - 8, "data", 4);
}
// the sizes in the header follow the file (also after a power cut mid-take: the pool's reader goes by the file's length)
static void patch_hdr(int k)
{
    if (k < 0 || k >= FT_TRACKS || !s_f[k]) return;
    uint8_t b[4];
    const uint32_t data = ft.tr[k].len * 2;
    sd_lock_take();
    le32(b, s_hdr[k] - 8 + data);
    if (!wr_at(k, 4, b, 4)) ft.io_err++;
    le32(b, data);
    if (!wr_at(k, s_hdr[k] - 4, b, 4)) ft.io_err++;
    fsync(fileno(s_f[k]));                // the take is on the card now
    sd_lock_give();
}
static void close_all(void)
{
    for (int k = 0; k < FT_TRACKS; k++) {
        if (s_f[k]) { patch_hdr(k); sd_lock_take(); fclose(s_f[k]); sd_lock_give(); s_f[k] = NULL; }
        ft.tr[k].open = false;
    }
}
// find the audio in a WAV: true when it is mono 16-bit 44.1 kHz PCM
static bool parse_wav(int k, long sz, uint32_t *hdr, uint32_t *frames)
{
    uint8_t *h = (uint8_t *)s_stage;
    uint32_t got = 0;
    if (!rd_at(k, 0, h, FT_CHUNK * 2, &got)) return false;
    if (got < 44 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) return false;
    bool fmt_ok = false;
    for (size_t o = 12; o + 8 <= got; ) {
        const uint32_t cs = rd32(h + o + 4);
        if (cs > 0x7FFFFFF0u) return false;                           // a broken size must not send this round for ever
        if (!memcmp(h + o, "fmt ", 4) && o + 24 <= got)
            fmt_ok = h[o + 8] == 1 && h[o + 9] == 0 && h[o + 10] == 1 && rd32(h + o + 12) == 44100 && h[o + 22] == 16;
        else if (!memcmp(h + o, "data", 4)) {
            if (!fmt_ok) return false;
            *hdr = (uint32_t)(o + 8);
            uint32_t bytes = (uint32_t)(sz - (long)(o + 8));
            if (cs && cs < bytes) bytes = cs;
            *frames = bytes / 2;
            return true;
        }
        o += 8 + cs + (cs & 1);
    }
    return false;
}
static void open_song(void)
{
    close_all();
    s_song = ft.song;
    for (int k = 0; k < FT_TRACKS; k++) {
        char p[64]; track_path(k, p, sizeof(p));
        ft.tr[k].len = 0; ft.tr[k].scan = 0; ft.tr[k].bad = false; s_hdr[k] = FT_HDR;
        if (ft.tr[k].pk) memset(ft.tr[k].pk, 0, FT_PKN);
        sd_lock_take();
        errno = 0;
        FILE *f = fopen(p, "r+b");
        if (f) {
            s_f[k] = f;
            const long sz = (long)lseek(fileno(f), 0, SEEK_END);
            uint32_t hd = 0, fr = 0;
            if (sz > 0 && parse_wav(k, sz, &hd, &fr)) { s_hdr[k] = hd; ft.tr[k].len = fr; ft.tr[k].open = true; }
            else { s_f[k] = NULL; fclose(f); ft.tr[k].bad = true; ESP_LOGW(TAG, "%s is not a mono 16-bit 44.1k WAV: left alone", p); }
        }
        // no file is the ordinary case (an empty track). Any other refusal is a file that is there and would not open:
        // say so and keep hands off it, or the song reads as empty (seen on the unit 12-29, cause not found; gone after a restart)
        else if (errno != ENOENT) { ft.tr[k].bad = true; ft.io_err++; ESP_LOGW(TAG, "%s is there but would not open (errno %d): left alone", p, errno); }
        sd_lock_give();
    }
    ft.song_gen++;
}
static bool make_track(int k)
{
    if (s_f[k]) return true;
    if (ft.tr[k].bad) return false;       // never write over a file we could not read
    char p[64]; track_path(k, p, sizeof(p));
    uint8_t *h = (uint8_t *)s_stage;
    put_hdr(h);
    sd_lock_take();
    mkdir("/sdcard/usr/LOOPS", 0777);
    FILE *f = fopen(p, "w+b");
    s_f[k] = f;
    bool ok = f && wr_at(k, 0, h, FT_HDR);
    sd_lock_give();
    if (!ok) { s_f[k] = NULL; if (f) { sd_lock_take(); fclose(f); sd_lock_give(); } ft.io_err++; ESP_LOGE(TAG, "cannot make %s", p); return false; }
    s_hdr[k] = FT_HDR; ft.tr[k].len = 0; ft.tr[k].open = true;
    return true;
}
// write n frames from the stage at file frame `at`
static bool put_frames(int k, uint32_t at, uint32_t n)
{
    sd_lock_take();
    bool ok = wr_at(k, s_hdr[k] + at * 2, s_stage, n * 2);
    sd_lock_give();
    if (!ok) { ft.io_err++; return false; }
    if (at + n > ft.tr[k].len) ft.tr[k].len = at + n;
    return true;
}

// the map in force at count n (the pending one once its turn has come)
static uint32_t map_at(uint32_t n)
{
    if (ft.pend_valid && (int32_t)(n - ft.pend.n0) >= 0) return ft_map(&ft.pend, n);
    return ft_map(&ft.cur, n);
}

// ---- the reader task ---------------------------------------------------------
static void do_seek(uint32_t to)
{
    ft.loading = true;
    machine_block_wait();                 // the audio task has seen `loading`: pn is ours now
    ft.pend_valid = false;
    ft.cur = (ft_map_t){ .n0 = 0, .f0 = to, .loop = ft.loop_on, .a = ft.loop_a, .b = ft.loop_b };
    s_rmap = ft.cur;
    ft.pn = 0; ft.frac = 0; ft.play_pn0 = 0; ft.wfill = 0; ft.pos = ft_map(&ft.cur, 0);
}

static bool do_loop(void)                 // false: the last change has not taken hold yet, ask again next tick
{
    const bool on = ft.rq_loop; const uint32_t a = ft.rq_a, b = ft.rq_b;
    ft.loop_on = on; ft.loop_a = a; ft.loop_b = b;
    if (!ft.playing || ft.loading) { do_seek(ft.pos); return true; } // stopped: simply start over from here
    if (ft.pend_valid) { ft.loop_req = true; return false; }
    const uint32_t nx = ft.pn + FT_GUARD;
    const uint32_t fx = ft_map(&ft.cur, nx);
    ft_map_t nm = { .n0 = nx, .f0 = fx, .loop = on, .a = a, .b = b };
    // frames already read stay good up to the first place either map wraps
    uint32_t keep = ft.wfill;
    if ((int32_t)(keep - nx) > 0) {
        uint32_t lim = keep - nx;
        if (ft.cur.loop && fx < ft.cur.b && ft.cur.b - fx < lim) lim = ft.cur.b - fx;
        if (on && b > a) { if (fx >= b) lim = 0; else if (b - fx < lim) lim = b - fx; }
        keep = nx + lim;
    } else keep = nx > ft.wfill ? ft.wfill : nx;
    ft.pend = nm; ft.pend_valid = true;
    if ((int32_t)(ft.wfill - keep) > 0) ft.wfill = keep;
    // the reader's own map from wfill on
    if ((int32_t)(ft.wfill - nx) >= 0) s_rmap = nm;
    else s_rmap = ft.cur;                  // still filling the stretch before nx under the old map (switches below)
    return true;
}

// drain the record ring into the track's file
// ---- undo: a journal of what the last take replaced ---------------------------------
// The audio task already holds the old sample under every frame it records, so the journal costs no reads: one
// more write a burst, into usr/LOOPS/FTnn_U.TMP. Taking the take back writes the records home again, last first
// (a loop's passes overlap), and puts the lengths back.
#define FT_UREC   (512 + FT_CHUNK * 2)      // a record: a sector of header, then the frames
#define FT_UMAX   16384                     // records (about 12 minutes of one track, 6 of a pair); past it the take cannot be taken back
static FILE *s_uf; static int s_ufd = -1; static uint32_t s_un; static bool s_uvalid;
static bool s_ufile;                      // the journal is on the card (it is only held open while a take runs or is taken back: the card allows five open files, and the tracks are four)      // (opened as the tracks are, used through its descriptor) static bool s_uvalid;
static uint8_t *s_ustage;                  // FT_UREC bytes, internal
static uint32_t s_len0[FT_TRACKS];         // the lengths before the journalled take
static uint32_t s_lenpre[FT_TRACKS]; static bool s_latched;      // the lengths when the reader first saw this record asked for, with the last take all on the card
static void undo_path(char *p, size_t n) { snprintf(p, n, "/sdcard/usr/LOOPS/FT%02d_U.TMP", s_song); }
static void undo_drop(void)
{
    ft.undo_ok = false; s_uvalid = false; s_un = 0;
    if (s_uf || s_ufile) { char p[64]; undo_path(p, sizeof(p)); sd_lock_take(); if (s_uf) fclose(s_uf); remove(p); sd_lock_give(); s_uf = NULL; s_ufd = -1; s_ufile = false; }
}
static void undo_begin(void)
{
    undo_drop();
    if (!ft.undo1 || !s_ustage) return;
    char p[64]; undo_path(p, sizeof(p));
    sd_lock_take();
    s_uf = fopen(p, "w+b"); s_ufd = s_uf ? fileno(s_uf) : -1;
    sd_lock_give();
    s_uvalid = s_ufd >= 0; s_ufile = s_uvalid;
    memcpy(s_len0, s_lenpre, sizeof(s_len0));
}
static void undo_note(int k, uint32_t wf, uint32_t n, const int16_t *ring, uint32_t rd)
{
    if (!s_uvalid || wf >= s_len0[k]) return;             // (past the old end there was nothing: the length going back covers it)
    if (s_un >= FT_UMAX) { s_uvalid = false; return; }
    memset(s_ustage, 0, 512);
    memcpy(s_ustage, "FTUR", 4); s_ustage[4] = (uint8_t)k; le32(s_ustage + 8, wf); le32(s_ustage + 12, n);
    int16_t *d = (int16_t *)(s_ustage + 512);
    for (uint32_t i = 0; i < n; i++) d[i] = ring[(rd + i) & QMASK];
    sd_lock_take();
    const bool ok = lseek(s_ufd, (off_t)s_un * FT_UREC, SEEK_SET) >= 0 && write(s_ufd, s_ustage, FT_UREC) == FT_UREC;
    sd_lock_give();
    if (ok) s_un++; else s_uvalid = false;
}
static void do_seek(uint32_t to);
static void undo_take(void)
{
    if (!ft.undo_ok || !s_uvalid || !s_ufile) return;
    { char p[64]; undo_path(p, sizeof(p)); sd_lock_take(); s_uf = fopen(p, "r+b"); sd_lock_give(); s_ufd = s_uf ? fileno(s_uf) : -1; }
    if (s_ufd < 0) { undo_drop(); ft.io_err++; return; }
    ft.undo_ok = false; ft.loading = true;
    bool touched[FT_TRACKS] = { false };
    uint32_t i = s_un;
    while (i > 0 && s_rd.run) {
        i--;
        sd_lock_take();
        const bool ok = lseek(s_ufd, (off_t)i * FT_UREC, SEEK_SET) >= 0 && read(s_ufd, s_ustage, FT_UREC) == FT_UREC;
        sd_lock_give();
        const int k = s_ustage[4]; const uint32_t wf = rd32(s_ustage + 8), n = rd32(s_ustage + 12);
        if (!ok || memcmp(s_ustage, "FTUR", 4) || k >= FT_TRACKS || n > FT_CHUNK || !s_f[k]) { ft.io_err++; continue; }
        memcpy(s_stage, s_ustage + 512, n * 2);
        put_frames(k, wf, n); touched[k] = true;
        if (!(i & 15)) vTaskDelay(1);                     // (a long take is thousands of these: let the page draw)
    }
    // (the machine was left half way: the lengths stay, so nothing that was not put back is cut off)
    for (int k = 0; k < FT_TRACKS && i == 0; k++) {
        if (ft.tr[k].len != s_len0[k] && s_f[k]) {
            ft.tr[k].len = s_len0[k]; touched[k] = true;
            // the file itself goes back to its old size: a header that says "no audio" is read as "unfinished, go by the size"
            char p[64]; track_path(k, p, sizeof(p));
            patch_hdr(k);
            sd_lock_take();
            fclose(s_f[k]);
            if (truncate(p, (off_t)(s_hdr[k] + s_len0[k] * 2)) != 0) ft.io_err++;
            s_f[k] = fopen(p, "r+b");
            sd_lock_give();
            if (!s_f[k]) { ft.tr[k].open = false; ft.tr[k].len = 0; ft.io_err++; }
        }
    }
    for (int k = 0; k < FT_TRACKS; k++)
        if (touched[k]) { patch_hdr(k); ft.tr[k].scan = 0; if (ft.tr[k].pk) memset(ft.tr[k].pk, 0, FT_PKN); }
    undo_drop();
    ft.song_gen++;
    do_seek(ft.pos);
}

static bool drain_rec(void)
{
    static uint32_t wf;                    // file frame of the next sample to write
    bool did = false;
    const int k = ft.rec_trk;
    for (int burst = 0; burst < 8; burst++) {
        uint32_t rd = ft.rd_rn; const uint32_t wr = ft.rn;
        if (rd == wr) break;
        if (ft.mark_r != ft.mark_w && ft.mark[ft.mark_r % FT_NMARK].rn == rd) { wf = ft.mark[ft.mark_r % FT_NMARK].f; ft.mark_r++; }
        uint32_t n = wr - rd;
        const bool jump = ft.mark_r != ft.mark_w;                     // a jump is waiting behind this stretch: write up to it
        // whole bursts only while the take runs (a trickle of small writes would keep the card and this task busy for nothing)
        if (n < FT_CHUNK && ft.rec_on && !jump) break;
        if (n > FT_CHUNK) n = FT_CHUNK;
        if (jump) { uint32_t to = ft.mark[ft.mark_r % FT_NMARK].rn - rd; if (to < n) n = to; }
        if (n > 256 && ((wf + n) & 255) && n > ((wf + n) & 255)) n -= (wf + n) & 255;      // end on a sector, so the next burst starts on one
        if (!n) continue;
        // the take must never start past a file's end (the card would leave whatever was there before in the gap)
        for (int kk = k; kk >= 0 && kk <= k + (ft.rec_pair ? 1 : 0) && kk < FT_TRACKS; kk++)
            while (s_f[kk] && ft.tr[kk].len < wf) {
                uint32_t z = wf - ft.tr[kk].len; if (z > FT_CHUNK) z = FT_CHUNK;
                memset(s_stage, 0, z * 2);
                if (!put_frames(kk, ft.tr[kk].len, z)) break;
            }
        if (k >= 0 && k < FT_TRACKS && s_f[k]) undo_note(k, wf, n, ft.undo1, rd);
        if (ft.rec_pair && k >= 0 && k + 1 < FT_TRACKS && s_f[k + 1]) undo_note(k + 1, wf, n, ft.undo2, rd);
        for (uint32_t i = 0; i < n; i++) s_stage[i] = ft.recring[(rd + i) & QMASK];
        if (k >= 0 && k < FT_TRACKS && s_f[k]) { put_frames(k, wf, n); pk_note(k, wf, s_stage, n, true); }
        if (ft.rec_pair && k >= 0 && k + 1 < FT_TRACKS && s_f[k + 1]) {
            for (uint32_t i = 0; i < n; i++) s_stage[i] = ft.recring2[(rd + i) & QMASK];
            put_frames(k + 1, wf, n); pk_note(k + 1, wf, s_stage, n, true);
        }
        wf += n; ft.rd_rn = rd + n; did = true;
    }
    return did;
}

static bool fill_rings(void)
{
    if ((int32_t)(ft.wfill - ft.pn) >= (ft.speed == 2 || (ft.speed == 1 && ft.pitch > 0) ? FT_LEAD2 : FT_LEAD)) return false;
    const uint32_t w = ft.wfill;
    if (ft.pend_valid && (int32_t)(w - ft.pend.n0) >= 0) s_rmap = ft.pend;
    else if (!ft.pend_valid) s_rmap = ft.cur;
    const uint32_t f = ft_map(&s_rmap, w);
    uint32_t n = FT_CHUNK;
    if (w == 0 || ft.loading) n = 1024;                               // the first read after a seek is short: sound sooner
    if (s_rmap.loop && s_rmap.b > s_rmap.a && f < s_rmap.b && s_rmap.b - f < n) n = s_rmap.b - f;
    if (ft.pend_valid && (int32_t)(ft.pend.n0 - w) > 0 && ft.pend.n0 - w < n) n = ft.pend.n0 - w;   // up to the change
    if ((f & 255) && n > 256 - (f & 255)) n = 256 - (f & 255);       // off a sector (after a seek or a wrap): a short read gets back on one
    for (int k = 0; k < FT_TRACKS; k++) {
        uint32_t got = 0;
        if (s_f[k] && f < ft.tr[k].len) {
            uint32_t want = ft.tr[k].len - f; if (want > n) want = n;
            sd_lock_take();
            if (rd_at(k, s_hdr[k] + f * 2, s_stage, want * 2, &got)) got /= 2; else got = 0;
            sd_lock_give();
        }
        if (got) pk_note(k, f, s_stage, got, false);
        int16_t *r = ft.ring[k];
        for (uint32_t i = 0; i < got; i++) r[(w + i) & RMASK] = s_stage[i];
        for (uint32_t i = got; i < n; i++) r[(w + i) & RMASK] = 0;
    }
    if (ft.wfill == w) ft.wfill = w + n;                              // (a loop change may have pulled wfill back meanwhile: then this read is void)
    if (ft.loading && (int32_t)(ft.wfill - ft.pn) >= 4096) ft.loading = false;
    return true;
}

static void reader_task(void *pv)
{
    (void)pv;
    open_song();
    do_seek(0);
    while (s_rd.run) {
        bool did = false;
        if (ft.song_req) {
            ft.song_req = false; ft.loading = true; machine_block_wait();
            ft.rec_on = false; ft.rec_wait = false; ft.playing = false; ft.rd_rn = ft.rn; ft.mark_r = ft.mark_w;
            undo_drop(); open_song(); ft.loop_on = false; do_seek(0); did = true;
        }
        if (ft.clear_req) {
            ft.clear_req = false;
            const int k = ft.clear_trk;
            if (k >= 0 && k < FT_TRACKS && !ft_is_rec(k)) {
                undo_drop();
                char p[64]; track_path(k, p, sizeof(p));
                sd_lock_take(); if (s_f[k]) { fclose(s_f[k]); s_f[k] = NULL; } remove(p); sd_lock_give();
                ft.tr[k].len = 0; ft.tr[k].open = false; ft.tr[k].bad = false; ft.tr[k].scan = 0; ft.song_gen++;
                if (ft.tr[k].pk) memset(ft.tr[k].pk, 0, FT_PKN);
                do_seek(ft.pos);
            }
            did = true;
        }
        if (ft.undo_req) { ft.undo_req = false; if (!ft.playing && !ft.arm_play && !ft.rec_on && !ft.rec_wait && ft.rd_rn == ft.rn && !ft.rec_fin) undo_take(); did = true; }
        if (ft.seek_req) { ft.seek_req = false; do_seek(ft.seek_to); did = true; }
        if (ft.loop_req) { ft.loop_req = false; if (do_loop()) did = true; }      // (a deferred one must not keep this task from sleeping)
        // a record was asked for: the file must exist and reach the playhead (silence up to it)
        if (!ft.rec_wait && !ft.rec_on) s_latched = false;
        if (ft.rec_wait && !ft.rec_on && !s_latched && ft.rd_rn == ft.rn && !ft.rec_fin) {      // before the file is made or padded
            for (int k = 0; k < FT_TRACKS; k++) s_lenpre[k] = ft.tr[k].len;
            s_latched = true;
        }
        if (ft.rec_wait && !ft.rec_on && s_latched) {
            const bool pair = ft.rec_src == FT_SRC_ST;
            const int k0 = pair ? (ft.sel & 2) : (ft.sel & 3), k1 = pair ? k0 + 1 : k0;
            bool ready = true;
            for (int k = k0; k <= k1 && ft.rec_wait; k++) {
                if (!make_track(k)) { ft.rec_wait = false; ready = false; break; }
                const uint32_t want = ft.pos + (ft.playing ? 2 * FT_CHUNK : 0);      // (a little past a moving playhead, so the take never starts beyond the file's end)
                if (ft.tr[k].len < ft.pos + (ft.playing ? FT_CHUNK : 0)) {
                    memset(s_stage, 0, FT_CHUNK * 2);
                    for (int i = 0; i < 8 && ft.tr[k].len < want; i++) {
                        uint32_t n = want - ft.tr[k].len; if (n > FT_CHUNK) n = FT_CHUNK;
                        if (!put_frames(k, ft.tr[k].len, n)) { ft.rec_wait = false; break; }
                    }
                    ft.song_gen++; did = true; ready = false;
                }
            }
            // ready: the audio task starts the take (once the last take is all on the card)
            if (ready && ft.rec_wait && !ft.prep_req && ft.rd_rn == ft.rn && !ft.rec_fin) { undo_begin(); s_latched = false; ft.rec_trk = k0; ft.rec_pair = pair; ft.prep_req = true; }
        }
        if (drain_rec()) did = true;
        if (ft.rec_fin && ft.rd_rn == ft.rn && !ft.rec_on) { ft.rec_fin = false; patch_hdr(ft.rec_trk); if (ft.rec_pair) patch_hdr(ft.rec_trk + 1); 
            if (s_uf) { sd_lock_take(); fclose(s_uf); sd_lock_give(); s_uf = NULL; s_ufd = -1; }      // (the take is over: give the fifth file back)
            ft.undo_ok = s_uvalid && s_ufile; ft.song_gen++; did = true; }
        if (fill_rings()) did = true;
        // stopped and idle: read through the tracks for their pictures (a few bursts a tick, never while the tape rolls)
        if (!did && !ft.playing && !ft.arm_play && !ft.rec_wait) {
            for (int k = 0, bursts = 0; k < FT_TRACKS && bursts < 6; k++) {
                while (bursts < 6 && s_f[k] && ft.tr[k].scan < ft.tr[k].len && ft.tr[k].scan < ((uint32_t)FT_PKN << FT_PKSH)) {
                    uint32_t want = ft.tr[k].len - ft.tr[k].scan; if (want > FT_CHUNK) want = FT_CHUNK;
                    sd_lock_take();
                    uint32_t got = 0;
                    if (rd_at(k, s_hdr[k] + ft.tr[k].scan * 2, s_stage, want * 2, &got)) got /= 2; else got = 0;
                    sd_lock_give();
                    if (!got) { ft.tr[k].scan = ft.tr[k].len; break; }
                    pk_note(k, ft.tr[k].scan, s_stage, got, false);
                    ft.tr[k].scan += got; bursts++;
                }
            }
        }
        if (!did) vTaskDelay(1);
    }
    undo_drop();
    close_all();
    worker_exit(&s_rd);
}

// ---- lifecycle ---------------------------------------------------------------
// PSRAM is read through a small two-way cache whose sets repeat every 16 KB. Several streams that advance in step
// from bases the same distance into those 16 KB land in one set and throw each other out on every frame; so each
// stream's base is put at its own place in the 16 KB.
static void *s_rawp[8];
static int16_t *alloc_phase(int slot, size_t samples, bool zero)
{
    uint8_t *raw = heap_caps_malloc(samples * sizeof(int16_t) + 32768, MALLOC_CAP_SPIRAM);
    s_rawp[slot] = raw;
    if (!raw) return NULL;
    uint8_t *p = (uint8_t *)(((uintptr_t)raw + 16383) & ~(uintptr_t)16383) + (size_t)slot * 2048;
    if (zero) memset(p, 0, samples * sizeof(int16_t));
    return (int16_t *)p;
}
static void free_phase(void)
{
    for (int i = 0; i < 8; i++) { free(s_rawp[i]); s_rawp[i] = NULL; }
    for (int k = 0; k < FT_TRACKS; k++) ft.ring[k] = NULL;
    ft.recring = ft.recring2 = ft.undo1 = ft.undo2 = NULL;
}

static esp_err_t fourtrack_start(void)
{
    if (!worker_idle(&s_rd, 3000)) { ESP_LOGE(TAG, "old reader still running"); return ESP_ERR_INVALID_STATE; }
    memset(&ft, 0, sizeof(ft));
    bool ok = true;
    for (int k = 0; k < FT_TRACKS; k++) {
        ft.ring[k] = alloc_phase(k * 2, FT_RING, true);
        if (!ft.ring[k]) ok = false;
        ft.tr[k].level = 200; ft.tr[k].pan = 128; ft.tr[k].tone = 128;
        ft.tr[k].pk = heap_caps_calloc(FT_PKN, 1, MALLOC_CAP_SPIRAM);      // (no peaks = no pictures; the recorder still works)
    }
    ft.hist = heap_caps_calloc(FT_HIST, sizeof(*ft.hist), MALLOC_CAP_SPIRAM);
    ft.recring = alloc_phase(1, FT_RECRING, false);
    ft.recring2 = alloc_phase(3, FT_RECRING, false);
    ft.undo1 = alloc_phase(5, FT_RECRING, false);          // undo is a nicety: without the memory the machine still runs
    ft.undo2 = alloc_phase(7, FT_RECRING, false);
    s_ustage = heap_caps_malloc(FT_UREC, MALLOC_CAP_DMA);
    if (!ft.undo1 || !ft.undo2 || !s_ustage) { free(s_rawp[5]); free(s_rawp[7]); s_rawp[5] = s_rawp[7] = NULL; free(s_ustage); ft.undo1 = ft.undo2 = NULL; s_ustage = NULL; }
    ft.undo_ok = false; ft.undo_req = false; s_latched = false;
    s_stage = heap_caps_malloc(FT_CHUNK * sizeof(int16_t), MALLOC_CAP_DMA);
    ft.song = 1; ft.bars = 4; ft.bpm10 = 1200; ft.monitor = true; ft.sync = true; ft.src = FT_SRC_LR; ft.rec_trk = -1;
    ft.echo = 3; ft.echo_fb = 35; ft.echo_lv = 70; ft.rv_mode = RV_PLATE; ft.rv_lv = 60;
    ft.rv_ok = reverb_init(&ft.rv) == ESP_OK;
    if (ft.rv_ok) { reverb_set_mode(&ft.rv, ft.rv_mode); reverb_set_mix(&ft.rv, 0.6f); }
    s_e = 0; s_fb = 255; s_bar = 0;
    ft.dly_ok = fxdelay_init(&ft.dly) == ESP_OK;
    if (ft.dly_ok) { fxdelay_set_mix(&ft.dly, 1.0f); fxdelay_set_feedback(&ft.dly, 0.35f); fxdelay_set_damp(&ft.dly, 0.4f); }
    ft.click = 1; ft.countin = false; ft.autoloop = true; ft.speed = 1;
    ft.loading = true;
    cvmtx_init(&ft.mtx, fourtrack_mtx_labels, FTM_N, ft_mtx_defaults);
    if (!ok || !ft.hist || !ft.recring || !ft.recring2 || !s_stage || !worker_spawn(&s_rd, reader_task, "ft_reader", 8192, NULL, 6, NULL)) {
        ESP_LOGE(TAG, "start failed (memory or task)");
        for (int k = 0; k < FT_TRACKS; k++) { free(ft.tr[k].pk); ft.tr[k].pk = NULL; }
        free_phase(); free(ft.hist); ft.hist = NULL; free(s_ustage); s_ustage = NULL;
        heap_caps_free(s_stage); s_stage = NULL;
        if (ft.rv_ok) reverb_free(&ft.rv);
        if (ft.dly_ok) fxdelay_free(&ft.dly);
        return ESP_ERR_NO_MEM;
    }
    audio_status_set_voices("fourtrack", "");
    return ESP_OK;
}

static void fourtrack_stop(void)
{
    ft.playing = false; if (ft.rec_on) { ft.rec_on = false; ft.rec_fin = true; }
    if (ft.mixdown >= 2) audio_bounce_end();
    ft.mixdown = 0;
    // the reader drains what was recorded and patches the headers on its way out
    for (int i = 0; i < 300 && (ft.rd_rn != ft.rn || ft.rec_fin); i++) vTaskDelay(1);      // (the record ring can hold 3 s)
    if (!worker_stop(&s_rd, 5000)) { ESP_LOGE(TAG, "reader did not stop; leaking"); return; }
    for (int k = 0; k < FT_TRACKS; k++) { free(ft.tr[k].pk); ft.tr[k].pk = NULL; }
    free_phase(); free(ft.hist); ft.hist = NULL; free(s_ustage); s_ustage = NULL;
    heap_caps_free(s_stage); s_stage = NULL;
    if (ft.rv_ok) { reverb_free(&ft.rv); ft.rv_ok = false; }
    if (ft.dly_ok) { fxdelay_free(&ft.dly); ft.dly_ok = false; }
}

// ---- audio -------------------------------------------------------------------
static bool ft_clock_beats(double *beats)
{
    const clockin_t *c = clock_core();
    float pf = clock_core_pulse_frames(), ppb = clockin_ppb_eff(c);
    if (!c->clk.locked || pf < 8.0f || ppb <= 0) return false;
    float fr = (float)c->clk.since / pf;
    if (fr > 1.0f) fr = 1.0f;
    *beats = ((double)clock_core_pulses() + (double)fr) / (double)ppb;
    return true;
}
static float ft_bar_frames(void)
{
    const clockin_t *c = clock_core();
    const float pf = clock_core_pulse_frames();
    if (ft.sync && c->clk.locked && pf >= 8.0f) return pf * clockin_ppb_eff(c) * 4.0f;
    return 4.0f * 60.0f * FT_RATE * 10.0f / (float)(ft.bpm10 ? ft.bpm10 : 1200);
}
static void rec_stop(void)            // at once (the transport stopped): no fade to run
{
    if (ft.rec_on) { ft.rec_on = false; ft.rec_fin = true; }
    ft.rec_wait = false; ft.rec_out = false; ft.rec_out_arm = false; ft.prep_req = false; ft.rg = 0;
}
static void set_loop(bool on)
{
    const double bar = (double)ft_bar_frames();
    uint32_t a = ft.loop_a, b = ft.loop_b;
    if (on) {
        a = (uint32_t)((double)ft.la_bar * bar + 0.5);
        b = a + (uint32_t)((double)ft.bars * bar + 0.5);
        if (b < a + FT_RATE) b = a + FT_RATE;                         // never shorter than a second: the next pass must find what was recorded
    }
    ft.rq_loop = on; ft.rq_a = a; ft.rq_b = b; ft.loop_req = true;
}
static const uint8_t ft_bar_ladder[6] = { 1, 2, 4, 8, 16, 32 };

static int16_t  s_raw[FT_TRACKS][MACHINE_BLOCK / 2];
static float    s_strip[FT_TRACKS][MACHINE_BLOCK / 2], s_rgv[MACHINE_BLOCK / 2];
// the tape frames that passed the head in this block (two per output frame at double speed)
static struct { uint8_t f; int16_t old, old2; uint32_t pn, pos; } s_x[MACHINE_BLOCK * 2];      // (at the top speed, 2.24 frames a frame, a block passes 72)
static bool     s_adv[MACHINE_BLOCK / 2];
static int16_t  s_send16[MACHINE_BLOCK];
static int32_t  s_echo[MACHINE_BLOCK], s_dry[MACHINE_BLOCK];
static inline int32_t sat16(float v) { return v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : (int32_t)v; }

static void fourtrack_process(int32_t out[MACHINE_BLOCK], const int32_t in[MACHINE_BLOCK], const machine_io_t *io)
{
    static cvmed_t s_med[8];
    int cvm[8];
    for (int k = 0; k < 8; k++) cvm[k] = cvmed_step(&s_med[k], io->cv[k]);
    { int cs = clock_core_src(); ft.mtx.skip_src = (cs >= 0 && cs <= 7) ? (int8_t)cs : -1; }
    { static int s_sel_prev = -1; const int key = ft.focus_loop ? 100 : ft.sel;      // another strip under the knobs: they pick up afresh
      if (key != s_sel_prev) { s_sel_prev = key; cvmtx_rearm(&ft.mtx); } }
    cvmtx_track(&ft.mtx, cvm);
    const int frames = MACHINE_BLOCK / 2;
    if (!ft.ring[0] || !ft.recring || !ft.recring2 || !ft.hist) { memset(out, 0, MACHINE_BLOCK * sizeof(int32_t)); return; }
    ft.locked = clock_core()->clk.locked;
    const float bar = ft_bar_frames();
    ft.bar_frames = bar;
    { float kk; ft_track_t *t = &ft.tr[ft.sel & 3];
      if (ft.focus_loop) {
          // K6 = where the loop sits (whole bars across the song), K7 = how long it is
          if (cvmtx_abs(&ft.mtx, FTM_PAN, &kk)) {
              const int nb = (int)((float)fourtrack_song_len() / bar + 0.999f) - 1;
              const int b = nb > 0 ? (int)(kk * (float)nb + 0.5f) : 0;
              if (b != ft.la_bar) { ft.la_bar = (uint16_t)b; if (ft.loop_on) set_loop(true); machine_state_dirty(); }
          }
          if (cvmtx_abs(&ft.mtx, FTM_SEND, &kk)) {
              const uint8_t nb = ft_bar_ladder[(int)(kk * 5.999f)];
              if (nb != ft.bars) { ft.bars = nb; if (ft.loop_on) set_loop(true); machine_state_dirty(); }
          }
      } else {
          if (cvmtx_abs(&ft.mtx, FTM_LEVEL, &kk)) t->level = (uint8_t)(kk * 255.0f);
          if (cvmtx_abs(&ft.mtx, FTM_PAN, &kk))   t->pan = (uint8_t)(kk * 255.0f);
          if (cvmtx_abs(&ft.mtx, FTM_SEND, &kk))  t->send = (uint8_t)(kk * 255.0f);
          if (cvmtx_abs(&ft.mtx, FTM_TONE, &kk))  t->tone = fabsf(kk - 0.5f) < 0.03f ? 128 : (uint8_t)(kk * 255.0f);     // a flat spot at noon
      } }

    // TR1: tap = play / stop, hold = back to the start (of the loop, or the song)
    // TR2: tap = record in / out on the selected track, hold = loop on / off from this bar
    static trig_gate_t s_tg[2];
    const bool d1 = !(io->trig_level & 1), d2 = !(io->trig_level & 2);
    const tg_event_t e1 = trig_gate_step_ex(&s_tg[0], d1, io->trig_rising & 1, frames);
    const tg_event_t e2 = trig_gate_step_ex(&s_tg[1], d2, io->trig_rising & 2, frames);
    if (e1 == TG_REL_SHORT) ft.cmd_play = 1;
    if (e1 == TG_HOLD)      ft.cmd_home = 1;
    if (ft.tr2_hold) {                // the gate IS the punch: in when it rises, out when it falls
        const bool busy = ft.rec_on || ft.rec_wait;
        if (e2 == TG_PRESS && !busy) ft.cmd_rec = 1;
        if ((e2 == TG_REL_SHORT || e2 == TG_REL_LONG) && busy && !ft.rec_out && !ft.rec_out_arm) ft.cmd_rec = 1;
    } else {
        if (e2 == TG_REL_SHORT) ft.cmd_rec = 1;
        if (e2 == TG_HOLD)      ft.cmd_loop = 1;
    }

    double cb = 0; const bool lk = ft_clock_beats(&cb);
    static double s_cb_prev;
    const bool beat = lk && floor(cb) != floor(s_cb_prev);
    s_cb_prev = cb;
    const bool quant = ft.sync && lk;     // with a clock, things happen on the beat

    // mixdown: wind back, roll the whole song (and two seconds of tails) into a stereo take, stop
    if (ft.mixdown == 1) {
        rec_stop(); ft.playing = false; ft.arm_play = false; ft.count = 0;
        if (ft.loop_on) set_loop(false);
        ft.seek_to = 0; ft.loading = true; ft.seek_req = true; ft.mixdown = 2;
    } else if (ft.mixdown == 2 && !ft.loading && !ft.seek_req && !ft.loop_req) {
        audio_bounce_go(); ft.playing = true; ft.play_pn0 = ft.pn; ft.mixdown = 3;
    } else if (ft.mixdown == 3 && (!ft.playing || ft.pos >= fourtrack_song_len() + 2 * FT_RATE)) {
        audio_bounce_end(); ft.playing = false; ft.mixdown = 0;
    }
    if (ft.mixdown) { ft.cmd_rec = 0; ft.cmd_loop = 0; ft.cmd_home = 0; ft.cmd_seek = 0; if (ft.cmd_play) { ft.cmd_play = 0; ft.playing = false; } }      // TR1 ends it early

    if (ft.cmd_seek) { ft.cmd_seek = 0; rec_stop(); ft.seek_to = ft.seek_want; ft.loading = true; ft.seek_req = true; }
    // the tape stops by itself a bar past the end of the song (unless it is recording or looping)
    if (ft.playing && !ft.rec_on && !ft.rec_wait && !ft.loop_on && !ft.mixdown && (float)ft.pos > (float)fourtrack_song_len() + bar) ft.playing = false;
    if (ft.cmd_home) { ft.cmd_home = 0; rec_stop(); ft.seek_to = ft.loop_on ? ft.loop_a : 0; ft.loading = true; ft.seek_req = true; }
    if (ft.cmd_loop) {                    // 1 = on / off from the bar under the playhead; 2 = the length or place changed: lay it again
        const int c = ft.cmd_loop; ft.cmd_loop = 0;
        if (c == 1 && !ft.loop_on) ft.la_bar = (uint16_t)((float)ft.pos / bar);
        set_loop(c == 2 ? true : !ft.loop_on);
    }
    if (ft.cmd_play) {
        ft.cmd_play = 0;
        if (ft.playing || ft.arm_play) { ft.playing = false; ft.arm_play = false; ft.count = 0; rec_stop(); }
        else ft.arm_play = true;
    }
    if (ft.cmd_rec) {
        ft.cmd_rec = 0;
        if (ft.rec_wait || ft.count > 0) { rec_stop(); ft.arm_play = false; ft.count = 0; }  // changed their mind
        else if (ft.rec_on) { if (ft.rec_out || ft.rec_out_arm) { } else if (quant && ft.playing) ft.rec_out_arm = true; else ft.rec_out = true; }
        else { ft.rec_src = ft.src; ft.rec_wait = true; if (!ft.playing) ft.arm_play = true; }                     // record from a stop: roll the tape too
    }
    if (ft.prep_req && !ft.rec_wait) ft.prep_req = false;            // the record was called off while the file was being made
    if (ft.rec_out_arm && (beat || !quant)) { ft.rec_out_arm = false; ft.rec_out = true; }
    if (ft.prep_req && (beat || !quant || !ft.playing)) {             // the reader has the file ready (and the beat has come)
        ft.prep_req = false;
        if (ft.rec_wait) { ft.rec_wait = false; ft.rec_out = false; ft.rec_out_arm = false; ft.rec_expect = 0xFFFFFFFFu; ft.rec_pn0 = ft.pn; ft.rg = ft.playing ? 0.0f : 1.0f;
                           ft.take_first = !ft.playing && ft.pos == 0 && !ft.loop_on && fourtrack_song_len() == 0;
                           if (ft.rec_pair) { ft_track_t *a = &ft.tr[ft.rec_trk & 2], *b = &ft.tr[(ft.rec_trk & 2) + 1];
                                              if (a->pan >= 126 && a->pan <= 130 && b->pan >= 126 && b->pan <= 130) { a->pan = 0; b->pan = 255; } }
                           ft.rec_on = true; }      // (from a stop there is nothing to fade from)
    }
    // (a record from a stop rolls only once its file is ready, so the take has its first frame)
    static float s_ck_env, s_ck_w;      // the click: a short decaying tone, higher on the bar
    bool tick = false, tick_bar = false;
    if (ft.arm_play && !ft.loading && !ft.rec_wait && ft.count == 0 && (!quant || beat)) {
        if (ft.rec_on && ft.countin) { ft.count = (int32_t)bar; tick = tick_bar = true; }      // one bar of clicks first
        else { ft.arm_play = false; ft.playing = true; ft.play_pn0 = ft.pn; }
    } else if (ft.count > 0) {
        const float bt = bar * 0.25f;
        const int32_t before = ft.count;
        ft.count -= frames;
        if (ft.count <= 0) { ft.count = 0; ft.arm_play = false; ft.playing = true; ft.play_pn0 = ft.pn; }
        else if ((int)((bar - (float)ft.count) / bt) != (int)((bar - (float)before) / bt)) tick = true;
    }

    const int rk = ft.rec_on ? ft.rec_trk : -1;
    const int rk2 = rk >= 0 && ft.rec_pair ? rk + 1 : -1;
    const int src = ft.rec_on || ft.rec_wait ? ft.rec_src : ft.src;       // (a take's source was fixed at the press)
    const uint32_t step0 = ft.speed == 0 ? 32768u : ft.speed == 2 ? 131072u : 65536u;
    const uint32_t step = (uint32_t)((int32_t)step0 + (int32_t)step0 * ft.pitch / 100);  // tape frames per output frame, Q16
    const uint32_t lat = src == FT_SRC_TRACKS ? 0 : (uint32_t)(((uint64_t)FT_LAT * step) >> 16);   // the round trip, in tape frames
    bool starved = false;
    uint32_t pn = ft.pn, pos = ft.pos, frac = ft.frac;
    float rg = ft.rg;
    int nx = 0;

    // 1. the tape: what the four tracks hold under the head for each frame of this block, and which tape frames passed it
    for (int f = 0; f < frames; f++) {
        s_adv[f] = false;
        if (ft.playing && !ft.loading) {
            if ((int32_t)(ft.wfill - pn) <= 2) starved = true;        // the card is behind: hold here
            else {
                for (int k = 0; k < FT_TRACKS; k++) {
                    const int a = ft.ring[k][pn & RMASK];
                    s_raw[k][f] = frac ? (int16_t)(a + ((((int)ft.ring[k][(pn + 1) & RMASK] - a) * (int)(frac >> 1)) >> 15)) : (int16_t)a;      // (a 16-bit step times a 15-bit fraction fits in 32 bits)
                }
                s_adv[f] = true;
                frac += step;
                while (frac >= 65536u) {
                    frac -= 65536u;
                    if (ft.pend_valid && (int32_t)(pn - ft.pend.n0) >= 0) { ft.cur = ft.pend; ft.pend_valid = false; }
                    pos = ft_map(&ft.cur, pn);
                    ft.hist[pn & (FT_HIST - 1)].pos = pos;
                    // (kept whether or not a take is running: a punch-in reaches back `lat` frames for what was there)
                    const int hk = rk >= 0 ? rk : src == FT_SRC_ST ? (ft.sel & 2) : (ft.sel & 3);
                    const int16_t old = ft.ring[hk][pn & RMASK], old2 = ft.ring[(hk + 1) & 3][pn & RMASK];
                    ft.hist[pn & (FT_HIST - 1)].old = old; ft.hist[pn & (FT_HIST - 1)].old2 = old2;
                    if (nx < MACHINE_BLOCK * 2) { s_x[nx].f = (uint8_t)f; s_x[nx].old = old; s_x[nx].old2 = old2; s_x[nx].pn = pn; s_x[nx].pos = pos; nx++; }
                    pn++;
                }
                if (rk >= 0) { if (!ft.rec_out) { rg += 1.0f / FT_FADE; if (rg > 1.0f) rg = 1.0f; } else { rg -= 1.0f / FT_FADE; if (rg < 0.0f) rg = 0.0f; } }
            }
        }
        if (!s_adv[f]) for (int k = 0; k < FT_TRACKS; k++) s_raw[k][f] = 0;
        s_rgv[f] = rk >= 0 ? rg : 0.0f;
    }

    // 2. the four strips: tone, level, pan, send
    static float s_l[MACHINE_BLOCK / 2], s_r[MACHINE_BLOCK / 2], s_snd[MACHINE_BLOCK / 2];
    memset(s_l, 0, sizeof(s_l)); memset(s_r, 0, sizeof(s_r)); memset(s_snd, 0, sizeof(s_snd));
    bool any_send = false;
    for (int k = 0; k < FT_TRACKS; k++) {
        ft_track_t *t = &ft.tr[k];
        // gains and the filter's coefficient are worked out when a control moves, not every block
        static struct { int key; float lv, gl, gr, sd, fc; } s_c[FT_TRACKS];
        const int key = 1 + t->level + (t->pan << 8) + (t->tone << 16) + (t->mute ? 1 << 24 : 0);
        const int tone = t->tone;
        if (key != s_c[k].key) {
            s_c[k].key = key;
            s_c[k].lv = t->mute ? 0.0f : (float)t->level / 200.0f;
            const float p = (float)t->pan / 255.0f;
            s_c[k].gl = cosf(p * 1.5707963f) * 1.41421356f; s_c[k].gr = sinf(p * 1.5707963f) * 1.41421356f;
            if (t->pan >= 126 && t->pan <= 130) s_c[k].gl = s_c[k].gr = 1.0f;           // centre is unity on both sides
            s_c[k].fc = 0;
            if (tone < 126)      s_c[k].fc = svf_coef(120.0f * powf(150.0f, (float)tone / 126.0f), (float)FT_RATE, 2.0f);            // low-pass, 120 Hz .. 18 kHz
            else if (tone > 130) s_c[k].fc = svf_coef(20.0f * powf(250.0f, (float)(tone - 130) / 125.0f), (float)FT_RATE, 1.2f);     // high-pass, 20 Hz .. 5 kHz
        }
        const float lv = s_c[k].lv, gl = s_c[k].gl, gr = s_c[k].gr, fc = s_c[k].fc, fq = 1.2f;
        const float sd = (float)t->send / 255.0f;
        if (sd > 0.004f && lv > 0.0f) any_send = true;
        const bool heard_fades = (k == rk || k == rk2) && !ft.mix;                   // being replaced: it gives way as the take fades in
        int pk = 0;
        for (int f = 0; f < frames; f++) {
            float y = (float)s_raw[k][f];
            if (tone < 126)      { float lp; svf_step(&t->flt, y, fc, fq, &lp, NULL, NULL); y = lp; }
            else if (tone > 130) { float hp; svf_step(&t->flt, y, fc, fq, NULL, NULL, &hp); y = hp; }
            y *= lv;
            s_strip[k][f] = y;
            if (heard_fades) y *= 1.0f - s_rgv[f];
            const int a = (int)fabsf(y); if (a > pk) pk = a;
            s_l[f] += y * gl; s_r[f] += y * gr; s_snd[f] += y * sd;
        }
        if (tone >= 126 && tone <= 130) { t->flt.lp = 0; t->flt.bp = 0; }
        if (pk > ft.vu[k]) ft.vu[k] = (int16_t)(pk > 32767 ? 32767 : pk);
    }

    // 3. the mix, then the send bus through the echo and the reverb
    int pkin = 0;
    for (int f = 0; f < frames; f++) {
        const int inl = in ? (int)(in[f * 2] >> 16) : 0, inr = in ? (int)(in[f * 2 + 1] >> 16) : 0;
        { const int ai = abs(inl) > abs(inr) ? abs(inl) : abs(inr); if (ai > pkin) pkin = ai; }
        s_dry[f * 2] = (int32_t)fx_softclip1(s_l[f]); s_dry[f * 2 + 1] = (int32_t)fx_softclip1(s_r[f]);      // four loud tracks bend, they do not flat-top
        const int32_t sv = sat16(s_snd[f]);
        s_send16[f * 2] = s_send16[f * 2 + 1] = (int16_t)sv;
        s_echo[f * 2] = s_echo[f * 2 + 1] = sv << 16;
        out[f * 2] = s_dry[f * 2] << 16; out[f * 2 + 1] = s_dry[f * 2 + 1] << 16;
    }
    if (pkin > ft.vu_in) ft.vu_in = (int16_t)(pkin > 32767 ? 32767 : pkin);
    static int s_tail;                    // blocks the effects still ring after the last send
    if (any_send) s_tail = 12000; else if (s_tail > 0) s_tail--;
    if (ft.dly_ok && ft.echo) {           // (kept in step even while nothing is sent: the time is right when the first send arrives)
        if (s_e != ft.echo || s_bar != bar) { s_e = ft.echo; s_bar = bar; fxdelay_set_time_ms(&ft.dly, ft_echo_beats[ft.echo % FT_NECHO] * bar * 0.25f * 1000.0f / FT_RATE); }
        if (s_fb != ft.echo_fb) { s_fb = ft.echo_fb; fxdelay_set_feedback(&ft.dly, (float)ft.echo_fb / 100.0f); }
    }
    if (s_tail > 0) {
        if (ft.dly_ok && ft.echo) {
            fxdelay_block_i32(&ft.dly, s_echo, frames);
            const float eg = (float)ft.echo_lv / 100.0f;
            for (int i = 0; i < MACHINE_BLOCK; i++) out[i] = sat16((float)(out[i] >> 16) + (float)(s_echo[i] >> 16) * eg) << 16;
        }
        if (ft.rv_ok && ft.rv_mode != RV_OFF) reverb_send_i32(&ft.rv, out, s_send16, frames);
    }

    // 4. the record head: one sample for every tape frame that passed. At half speed two input frames make one
    //    (their mean); at double speed one input frame makes two.
    if (rk >= 0) {
        static float s_acc, s_acc2; static int s_cnt;
        int x = 0;
        for (int f = 0; f < frames; f++) {
            const int inl = in ? (int)(in[f * 2] >> 16) : 0, inr = in ? (int)(in[f * 2 + 1] >> 16) : 0;
            if (src == FT_SRC_ST) { s_acc += (float)inl; s_acc2 += (float)inr; }
            else s_acc += src == FT_SRC_L ? (float)inl : src == FT_SRC_R ? (float)inr : (float)(inl + inr) * 0.5f;
            s_cnt++;
            if (x >= nx || s_x[x].f != f) continue;
            // (a float divide is a library call on this chip: at normal speed there is nothing to divide)
            const float vin = s_cnt == 1 ? s_acc : s_cnt == 2 ? s_acc * 0.5f : s_acc / (float)s_cnt, vin2 = rk2 < 0 ? 0.0f : s_cnt == 1 ? s_acc2 : s_cnt == 2 ? s_acc2 * 0.5f : s_acc2 / (float)s_cnt;
            s_acc = 0; s_acc2 = 0; s_cnt = 0;
            for (; x < nx && s_x[x].f == f; x++) {
                const uint32_t n = s_x[x].pn;
                if (n - ft.play_pn0 < lat) continue;      // (the take lands `lat` before the punch: where the player heard it)
                float v, v2 = 0; uint32_t fp; int old, old2 = 0;
                if (src == FT_SRC_TRACKS) {   // a bounce: the other tracks as they sound in the mix, effects and all, to mono
                    v = 0;
                    for (int k = 0; k < FT_TRACKS; k++) if (k != rk) v += s_strip[k][f];
                    v += (float)(((out[f * 2] >> 16) - s_dry[f * 2]) + ((out[f * 2 + 1] >> 16) - s_dry[f * 2 + 1])) * 0.5f;
                    fp = s_x[x].pos; old = s_x[x].old;
                } else { v = vin; v2 = vin2; const struct ft_hist *hh = &ft.hist[(n - lat) & (FT_HIST - 1)]; fp = hh->pos; old = hh->old; old2 = hh->old2; }
                const float g = s_rgv[f];
                v = ft.mix ? (float)old + v * g : (float)old * (1.0f - g) + v * g;
                if (rk2 >= 0) v2 = ft.mix ? (float)old2 + v2 * g : (float)old2 * (1.0f - g) + v2 * g;
                const int16_t sv = (int16_t)sat16(v), sv2 = (int16_t)sat16(v2);
                if (ft.rn - ft.rd_rn >= FT_RECRING - 1 || (fp != ft.rec_expect && ft.mark_w - ft.mark_r >= FT_NMARK)) ft.rec_drop++;
                else {
                    if (fp != ft.rec_expect) { ft.mark[ft.mark_w % FT_NMARK].rn = ft.rn; ft.mark[ft.mark_w % FT_NMARK].f = fp; ft.mark_w++; }
                    ft.recring[ft.rn & QMASK] = sv; if (rk2 >= 0) ft.recring2[ft.rn & QMASK] = sv2;
                    if (ft.undo1) { ft.undo1[ft.rn & QMASK] = (int16_t)old; if (rk2 >= 0) ft.undo2[ft.rn & QMASK] = (int16_t)old2; }
                    ft.rn++; ft.rec_expect = fp + 1;
                }
            }
        }
        if (ft.rec_out && rg <= 0.0f) {   // faded out: the take is over
            ft.rec_on = false; ft.rec_out = false; ft.rec_fin = true;
            if (ft.take_first && ft.autoloop && src != FT_SRC_TRACKS) {
                // the first take sets the loop: its length to the nearest whole bar, and the tape keeps rolling round it
                int nb = (int)((float)pos / bar + 0.5f); if (nb < 1) nb = 1; if (nb > 64) nb = 64;
                ft.bars = (uint8_t)nb; ft.la_bar = 0; set_loop(true); machine_state_dirty();
            }
            ft.take_first = false;
        }
    }
    ft.rg = ft.rec_on ? rg : 0.0f;

    // the click follows the tape's own bars (it is never recorded: a bounce takes the strips, a take the input)
    if (ft.playing && !ft.loading && (ft.click == 2 || (ft.click == 1 && ft.rec_on)) && !ft.mixdown) {
        static int s_bt = -1;
        const float bt = bar * 0.25f;
        const int b = (int)((float)pos / bt);
        if (b != s_bt) { if (s_bt >= 0 || pos < 64) { tick = true; tick_bar = (b & 3) == 0; } s_bt = b; }
    }
    static float s_ck_k, s_ck_y1, s_ck_y2;        // a two-term sine: one multiply a frame
    if (tick) { s_ck_env = 9000.0f; s_ck_w = tick_bar ? 0.2508f : 0.1881f;      // 1760 Hz / 1320 Hz
                s_ck_k = 2.0f * cosf(s_ck_w); s_ck_y1 = 0.0f; s_ck_y2 = -sinf(s_ck_w); }
    if (s_ck_env > 1.0f) for (int f = 0; f < frames; f++) {
        const float c = s_ck_y1 * s_ck_env; const float y = s_ck_k * s_ck_y1 - s_ck_y2; s_ck_y2 = s_ck_y1; s_ck_y1 = y; s_ck_env *= 0.9925f;
        out[f * 2] = sat16((float)(out[f * 2] >> 16) + c) << 16; out[f * 2 + 1] = sat16((float)(out[f * 2 + 1] >> 16) + c) << 16;
    }
    if (ft.monitor && in && ft.mixdown != 3) for (int i = 0; i < MACHINE_BLOCK; i++) out[i] = sat16((float)(out[i] >> 16) + (float)(in[i] >> 16)) << 16;
    // the master bends into full scale instead of flat-topping (exactly linear below about -3 dB)
    for (int i = 0; i < MACHINE_BLOCK; i++) out[i] = (int32_t)fx_softclip1((float)(out[i] >> 16)) << 16;
    if (!ft.loading) { ft.pn = pn; ft.pos = pos; ft.frac = frac; }
    if (starved) ft.dbg_starve++;
}

// ---- state -------------------------------------------------------------------
static cJSON *fourtrack_preset_save(void)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "song", ft.song);
    cJSON_AddNumberToObject(o, "src", ft.src);
    cJSON_AddBoolToObject(o, "mix", ft.mix);
    cJSON_AddNumberToObject(o, "bars", ft.bars);
    cJSON_AddBoolToObject(o, "sync", ft.sync);
    cJSON_AddBoolToObject(o, "mon", ft.monitor);
    cJSON_AddNumberToObject(o, "bpm10", ft.bpm10);
    cJSON_AddNumberToObject(o, "sel", ft.sel);
    cJSON_AddNumberToObject(o, "labar", ft.la_bar);
    cJSON_AddBoolToObject(o, "aloop", ft.autoloop); cJSON_AddBoolToObject(o, "t2h", ft.tr2_hold);
    cJSON_AddNumberToObject(o, "spd", ft.speed); cJSON_AddNumberToObject(o, "pit", ft.pitch);
    cJSON_AddNumberToObject(o, "click", ft.click); cJSON_AddBoolToObject(o, "cin", ft.countin);
    cJSON_AddNumberToObject(o, "echo", ft.echo); cJSON_AddNumberToObject(o, "efb", ft.echo_fb); cJSON_AddNumberToObject(o, "elv", ft.echo_lv);
    cJSON_AddNumberToObject(o, "rv", ft.rv_mode); cJSON_AddNumberToObject(o, "rlv", ft.rv_lv);
    cJSON *lv = cJSON_AddArrayToObject(o, "lv"), *pn = cJSON_AddArrayToObject(o, "pan"), *mu = cJSON_AddArrayToObject(o, "mute");
    cJSON *sn = cJSON_AddArrayToObject(o, "send"), *tn = cJSON_AddArrayToObject(o, "tone");
    for (int k = 0; k < FT_TRACKS; k++) {
        cJSON_AddItemToArray(lv, cJSON_CreateNumber(ft.tr[k].level));
        cJSON_AddItemToArray(pn, cJSON_CreateNumber(ft.tr[k].pan));
        cJSON_AddItemToArray(mu, cJSON_CreateBool(ft.tr[k].mute));
        cJSON_AddItemToArray(sn, cJSON_CreateNumber(ft.tr[k].send));
        cJSON_AddItemToArray(tn, cJSON_CreateNumber(ft.tr[k].tone));
    }
    cvmtx_save(&ft.mtx, o);
    return o;
}
static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
void fourtrack_set_reverb(int mode, int level)
{
    ft.rv_mode = (uint8_t)mode; ft.rv_lv = (uint8_t)level;
    if (ft.rv_ok) { reverb_set_mode(&ft.rv, mode); reverb_set_mix(&ft.rv, (float)level / 100.0f); }
}
static void fourtrack_preset_load(const cJSON *node)
{
    if (!node) return;
    cJSON *j;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "src")) && cJSON_IsNumber(j)) ft.src = (uint8_t)clampi(j->valueint, 0, FT_SRC_N - 1);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "mix")))  ft.mix = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "bars")) && cJSON_IsNumber(j)) ft.bars = (uint8_t)clampi(j->valueint, 1, 64);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "sync"))) ft.sync = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "mon")))  ft.monitor = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "bpm10")) && cJSON_IsNumber(j)) ft.bpm10 = (uint16_t)clampi(j->valueint, 400, 2400);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "sel")) && cJSON_IsNumber(j)) ft.sel = clampi(j->valueint, 0, FT_TRACKS - 1);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "click")) && cJSON_IsNumber(j)) ft.click = (uint8_t)clampi(j->valueint, 0, 2);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "pit")) && cJSON_IsNumber(j)) ft.pitch = (int8_t)clampi(j->valueint, -12, 12);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "spd")) && cJSON_IsNumber(j)) ft.speed = (uint8_t)clampi(j->valueint, 0, 2);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "t2h"))) ft.tr2_hold = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "aloop"))) ft.autoloop = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "cin"))) ft.countin = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "labar")) && cJSON_IsNumber(j)) ft.la_bar = (uint16_t)clampi(j->valueint, 0, 9999);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "echo")) && cJSON_IsNumber(j)) ft.echo = (uint8_t)clampi(j->valueint, 0, FT_NECHO - 1);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "efb")) && cJSON_IsNumber(j)) ft.echo_fb = (uint8_t)clampi(j->valueint, 0, 90);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "elv")) && cJSON_IsNumber(j)) ft.echo_lv = (uint8_t)clampi(j->valueint, 0, 100);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "rlv")) && cJSON_IsNumber(j)) fourtrack_set_reverb(ft.rv_mode, clampi(j->valueint, 0, 100));
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "rv")) && cJSON_IsNumber(j)) fourtrack_set_reverb(clampi(j->valueint, 0, RV_N_MODES - 1), ft.rv_lv);
    cJSON *sn = cJSON_GetObjectItemCaseSensitive(node, "send"), *tn = cJSON_GetObjectItemCaseSensitive(node, "tone");
    cJSON *lv = cJSON_GetObjectItemCaseSensitive(node, "lv"), *pn = cJSON_GetObjectItemCaseSensitive(node, "pan"), *mu = cJSON_GetObjectItemCaseSensitive(node, "mute");
    for (int k = 0; k < FT_TRACKS; k++) {
        cJSON *e;
        if (cJSON_IsArray(lv) && (e = cJSON_GetArrayItem(lv, k)) && cJSON_IsNumber(e)) ft.tr[k].level = (uint8_t)clampi(e->valueint, 0, 255);
        if (cJSON_IsArray(pn) && (e = cJSON_GetArrayItem(pn, k)) && cJSON_IsNumber(e)) ft.tr[k].pan = (uint8_t)clampi(e->valueint, 0, 255);
        if (cJSON_IsArray(mu) && (e = cJSON_GetArrayItem(mu, k))) ft.tr[k].mute = cJSON_IsTrue(e);
        if (cJSON_IsArray(sn) && (e = cJSON_GetArrayItem(sn, k)) && cJSON_IsNumber(e)) ft.tr[k].send = (uint8_t)clampi(e->valueint, 0, 255);
        if (cJSON_IsArray(tn) && (e = cJSON_GetArrayItem(tn, k)) && cJSON_IsNumber(e)) ft.tr[k].tone = (uint8_t)clampi(e->valueint, 0, 255);
    }
    cvmtx_load(&ft.mtx, node);
    cvmtx_rearm(&ft.mtx);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "song")) && cJSON_IsNumber(j)) {
        const int s = clampi(j->valueint, 1, 99);
        if (s != ft.song) { ft.song = s; ft.song_req = true; }
    }
    // remote control (the web page, the bench): one-shot transport words
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "do")) && cJSON_IsString(j)) {
        const char *w = j->valuestring;
        if (!strcmp(w, "play")) ft.cmd_play = 1; else if (!strcmp(w, "rec")) ft.cmd_rec = 1;
        else if (!strcmp(w, "home")) ft.cmd_home = 1; else if (!strcmp(w, "loop")) ft.cmd_loop = 1;
        else if (!strcmp(w, "clear")) { ft.clear_trk = ft.sel; ft.clear_req = true; }
        else if (!strcmp(w, "undo")) ft.undo_req = true;
        else if (!strcmp(w, "mix")) { if (!ft.mixdown && fourtrack_song_len() && audio_bounce_arm()) ft.mixdown = 1; }      // as Setup's Mixdown row
    }
}

extern const machine_ui_t fourtrack_menu_ui;

static int ft_inputs(machine_input_t *o, int max)
{
    int n = 0;
    MI_ADD(mi("play / stop (hold: to the start)", 8));
    MI_ADD(mi(ft.tr2_hold ? "record while high" : "record in / out (hold: loop)", 9));
    return n;
}

const machine_t machine_fourtrack = {
    .name = "4Track",
    .start = fourtrack_start,
    .stop = fourtrack_stop,
    .process = fourtrack_process,
    .preset_save = fourtrack_preset_save,
    .preset_load = fourtrack_preset_load,
    .inputs = ft_inputs,
    .ui = &fourtrack_menu_ui,
};
