#include "rest-api.h"
#include "index.html.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"    // esp_timer_get_time() — uptime in /sysinfo
#include "wifi.h"   // wifiEspnow* — the ESP-NOW spike
#include "ff.h"
#include <esp_http_server.h>
#include "ui_events.h"
#include "string_tools.h"
#include "fileio.h"
#include "sampfile.h"
#include "sample_ram.h"   // SAMPLE_ID_LEN
#include "sampimport.h"
#include "sd_lock.h"
#include "disp_lock.h"
#include "tftspi.h"
#include "esp_heap_caps.h"
#include "audio.h"
#include "menu_config.h"
#include "preset_store.h"
#include "ui_call.h"     // GET /remote/params reads machine state on the UI task
#include "machine.h"
#include "beatlisten.h"
#include "clock.h"        // the core clock (/settings, /status)
#include "tuner.h"
#include "strampler_version.h"
#include "recording.h"
#include "wifi.h"
#include "freesound.h"
#include <dirent.h>
#include <sys/stat.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <ctype.h>
#include <time.h>

static const char *TAG = "REST-API";
static httpd_handle_t server = NULL;
static xQueueHandle ui_ev_queue = NULL;
// teleremote gate — settings.remote in CONFIG.JSN (default on), toggled live
// from System→Settings via rest_remote_enable()
static int s_remote_on = 1;

void rest_remote_enable(int on)
{
    s_remote_on = on ? 1 : 0;
    ESP_LOGI(TAG, "teleremote %s", s_remote_on ? "enabled" : "disabled");
}

// ─── web lock ────────────────────────────────────────────────────────────────
// A shared key for the whole web interface (Arlo, 09-13: "so unauthenticated
// people can't just get the webpage like at a performance"). settings.weblock
// (0/1) and settings.webkey in CONFIG.JSN; System→Settings→Web Lock and the
// web Settings card toggle it, the key is set from the web card. Every URI
// except the landing page goes through gated_handler(): with the lock on and
// a key set, a request must carry the key as the `sk` cookie (the page sets
// it after asking once) or an X-Key header (tools/ota.sh). Plain HTTP, so
// the key crosses the LAN in the clear: this keeps a crowd out, not an
// attacker. The panel toggle is the way back in if the key is forgotten.
// An empty key means the lock is inactive even when toggled on.
static int  s_weblock_on = 0;
static char s_webkey[33];

void rest_weblock_set(int on, const char *key)
{
    s_weblock_on = on ? 1 : 0;
    if (key) snprintf(s_webkey, sizeof s_webkey, "%s", key);
    ESP_LOGI(TAG, "web lock %s%s", s_weblock_on ? "on" : "off", s_webkey[0] ? "" : " (no key: inactive)");
}

int rest_weblock_active(void) { return s_weblock_on && s_webkey[0]; }

// `sk=<key>` anywhere in the Cookie header, or X-Key: <key>
static int auth_ok(httpd_req_t *req)
{
    if (!rest_weblock_active()) return 1;
    char v[160];
    if (httpd_req_get_hdr_value_str(req, "X-Key", v, sizeof v) == ESP_OK)
        return strcmp(v, s_webkey) == 0;
    if (httpd_req_get_hdr_value_str(req, "Cookie", v, sizeof v) != ESP_OK) return 0;
    const char *p = v;
    while ((p = strstr(p, "sk=")) != NULL) {
        if (p == v || p[-1] == ' ' || p[-1] == ';') {
            p += 3;
            size_t n = strcspn(p, ";");
            if (n == strlen(s_webkey) && strncmp(p, s_webkey, n) == 0) return 1;
        } else p += 3;
    }
    return 0;
}

// every registered URI is a copy whose user_ctx is the real httpd_uri_t
static esp_err_t midi_ws_handler(httpd_req_t *req);
static esp_err_t gated_handler(httpd_req_t *req)
{
    const httpd_uri_t *u = (const httpd_uri_t *)req->user_ctx;
    // A WEBSOCKET FRAME ARRIVES WITH NO user_ctx (2026-12-13): after the handshake the server calls the
    // socket's handler straight from httpd_req_new(), without the URI lookup that fills user_ctx in, so
    // `u` was NULL and the first frame from the page's MIDI socket (its heartbeat, a played key) panicked
    // the unit: every page load since the web lock went in. The handshake was checked when it was made,
    // and /ws/midi is the only websocket there is.
    if (!u) return midi_ws_handler(req);
    // websocket frames arrive with no headers; only the GET handshake is checked
    int handshake_or_http = !u->is_websocket || req->method == HTTP_GET;
    if (handshake_or_http && strcmp(u->uri, "/") != 0 && !auth_ok(req)) {
        httpd_resp_set_status(req, "401 Unauthorized");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"error\":\"locked\"}");
        return ESP_OK;
    }
    return u->handler(req);
}

static esp_err_t register_gated(httpd_uri_t *copy, const httpd_uri_t *orig)
{
    *copy = *orig;
    copy->handler  = gated_handler;
    copy->user_ctx = (void *)orig;
    return httpd_register_uri_handler(server, copy);
}

// ─── helpers ────────────────────────────────────────────────────────────────

static esp_err_t send_json(httpd_req_t *req, const char *json)
{
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

static esp_err_t http_404_error_handler(httpd_req_t *req, httpd_err_code_t err)
{
    httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
    return ESP_FAIL;
}

// Extract query parameter value into buf[buflen].  Returns true on success.
// httpd_req_recv with a BOUNDED timeout retry. A bare `continue` on
// HTTPD_SOCK_ERR_TIMEOUT spun forever once a client vanished mid-body — the one
// httpd worker hung, and for OTA the audio stayed muted with the OTA handle open,
// until a power cycle (code review 6.6). drop_sample's 4-try cap, shared.
// Returns bytes received (>0), or <=0 = give up.
#define RECV_TIMEOUT_TRIES 4
static int recv_bounded(httpd_req_t *req, char *buf, size_t len)
{
    for (int t = 1; ; t++) {
        int r = httpd_req_recv(req, buf, len);
        if (r != HTTPD_SOCK_ERR_TIMEOUT || t >= RECV_TIMEOUT_TRIES) return r;
    }
}

static void urldecode_inplace(char *s);

// The value comes back DECODED: httpd_query_key_value copies it verbatim, and
// the page sends every name through encodeURIComponent, so 'PNOF#3' arrived as
// 'PNOF%233' in delete/move/rename/raw/peaks (review #181). Read at the
// encoded length, decode, and refuse what does not fit buflen.
static bool get_query_param(httpd_req_t *req, const char *key, char *buf, size_t buflen)
{
    size_t qlen = httpd_req_get_url_query_len(req) + 1;
    if (qlen < 2) return false;
    char *qs = malloc(qlen * 2);
    if (!qs) return false;
    char *val = qs + qlen;
    bool ok = false;
    if (httpd_req_get_url_query_str(req, qs, qlen) == ESP_OK &&
        httpd_query_key_value(qs, key, val, qlen) == ESP_OK) {
        urldecode_inplace(val);
        if (strlen(val) < buflen) { strcpy(buf, val); ok = true; }
    }
    free(qs);
    return ok;
}

// ─── GET / (landing page) ────────────────────────────────────────────────────

static esp_err_t landing_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    // the page ships inside the firmware: after every flash the browser's
    // cached copy is stale, so tell it to revalidate every load
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_send(req, index_html, index_html_len);
    return ESP_OK;
}

// ─── sidecar bpm cache ───────────────────────────────────────────────────────
// PSRAM, keyed (id, dir, sidecar mtime+size): a rewritten .JSN moves the key,
// so entries self-invalidate — no hooks in upload/analyze/rename to maintain.
// Linear probe over a modest table; collisions just overwrite (it's a cache).
#define SCC_N 512
typedef struct {
    char     id[SAMPLE_ID_LEN];
    uint8_t  di;
    uint32_t mtime, size;
    float    bpm;
    bool     used;
} scc_ent_t;
static scc_ent_t *s_scc = NULL;

static int scc_slot(const char *id, int di)
{
    uint32_t h = 5381 ^ (uint32_t)di;
    for (const char *c = id; *c; c++) h = h * 33 + (uint8_t)*c;
    return (int)(h % SCC_N);
}

static bool sidecar_cache_get(const char *id, int di, uint32_t mtime,
                              uint32_t size, float *bpm)
{
    if (!s_scc) return false;
    scc_ent_t *e = &s_scc[scc_slot(id, di)];
    if (e->used && e->di == di && e->mtime == mtime && e->size == size &&
        strncmp(e->id, id, sizeof(e->id)) == 0) {
        *bpm = e->bpm;
        return true;
    }
    return false;
}

// the /files folder index (one folder at a time), file scope so the boot
// reserve can take it too
typedef struct {
    char     id[SAMPLE_ID_LEN];
    uint32_t asize;          // audio container size (0 = none seen)
    uint32_t amt;            // audio FAT date<<16|time
    uint32_t jmt, jsz;       // sidecar stamp+size (bpm cache key)
    uint8_t  jsn, ot;
} fidx_t;
#define FIDX_MAX 512
static fidx_t *s_fidx = NULL;

// boot: the cache lives forever — taken before any machine so it can't land
// between machine slabs on the first /files call (09-30 PSRAM split)
void rest_files_cache_reserve(void)
{
    if (!s_scc) s_scc = heap_caps_calloc(SCC_N, sizeof(scc_ent_t), MALLOC_CAP_SPIRAM);
    if (!s_fidx) s_fidx = heap_caps_malloc(FIDX_MAX * sizeof(fidx_t), MALLOC_CAP_SPIRAM);
}

static void sidecar_cache_put(const char *id, int di, uint32_t mtime,
                              uint32_t size, float bpm)
{
    if (!s_scc) {
        s_scc = heap_caps_calloc(SCC_N, sizeof(scc_ent_t), MALLOC_CAP_SPIRAM);
        if (!s_scc) return;                    // no cache, no harm
    }
    scc_ent_t *e = &s_scc[scc_slot(id, di)];
    strlcpy(e->id, id, sizeof(e->id));
    e->di = (uint8_t)di;
    e->mtime = mtime;
    e->size = size;
    e->bpm = bpm;
    e->used = true;
}

// ─── GET /files ──────────────────────────────────────────────────────────────

static esp_err_t files_get_handler(httpd_req_t *req)
{
    // STREAMED response. Internal RAM on this board is tight enough that
    // building the whole file array + printing it in one shot OOMs (the list
    // came back empty). Instead we emit one small object per file as we walk
    // the directory, so peak memory stays flat no matter how many files exist.
    // Sidecars ARE read now (Arlo wants bpm + duration + newest-first), but under
    // the constraint that made them forbidden before: the old attempt built cJSON
    // per file into PSRAM, and SDMMC DMA cannot target PSRAM — every read failed and
    // the handler dragged until sockets reset. So: ONE small INTERNAL-RAM buffer,
    // reused per file, and a substring parse for the two numbers we want. No cJSON,
    // no allocation, flat memory, and the socket-abort path is untouched.
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    // the opening brace rides in the output batcher below (obuf)

    // KEEP IN SYNC with SAMPLE_DIR_* (sample_ram.h) and the other pool-folder
    // arrays in this file (fdirs, del_dirs, mv_dirs/mv_tags, rn_dirs).
    static const char *const jdirs[] = {"/sdcard/usr", "/sdcard/usr/REC",
                                        "/sdcard/usr/LOOPS", "/sdcard/usr/SLICES",
                                        "/sdcard/usr/DRUMS", "/sdcard/usr/KEYS",
                                        "/sdcard/usr/TAPE"};
    // short folder tag streamed with each entry so the browser can SHOW the
    // card's organization instead of flattening it (pool/takes/loops/slices)
    static const char *const jdir_tag[] = {"pool", "REC", "LOOPS", "SLICES", "DRUMS", "KEYS", "TAPE"};
    #define JN_DIRS 7
    // INTERNAL RAM, reused for every sidecar. Never PSRAM: SDMMC DMA cannot target it,
    // which is the whole reason sidecars were skipped here in the first place.
    static char sidecar_buf[512];
    // output batcher (internal RAM, reused per request — one client at a time)
    static char obuf[3072];
    int obuf_len = 0;
    obuf_len = snprintf(obuf, sizeof(obuf), "{\"files\":[");
    bool first = true;
    bool dead = false;   // client hung up mid-stream — stop sending (same
                         // disease as the /files/raw abort fix: a dead socket
                         // must not keep the worker pumping chunks at it)

    // ONE raw-FatFS pass per folder. stat()-by-name is a LINEAR scan of the
    // FAT directory, so per-entry stats made the walk O(n^2) — measured
    // ~72 ms/entry, ~18-20 s for 254 files, and neither the bpm cache nor
    // send batching moved it. f_readdir hands back name+size+timestamp in
    // the same pass (the sample_list_recent lesson); the only per-entry
    // opens left are sidecar READS on bpm-cache misses. mtime is now the
    // FAT-packed date<<16|time — a sort key, which is all the web uses.
    fidx_t *idx = s_fidx;        // PSRAM, one folder at a time (~26 KB), taken at boot
    if (!idx) idx = s_fidx = heap_caps_malloc(FIDX_MAX * sizeof(fidx_t), MALLOC_CAP_SPIRAM);
    static const char *const fdirs[] = {"usr", "usr/REC", "usr/LOOPS", "usr/SLICES", "usr/DRUMS", "usr/KEYS", "usr/TAPE"};

    for (int di = 0; idx && di < JN_DIRS && !dead; di++) {
        int n_idx = 0;
        FF_DIR d;
        // hold the bus for the WHOLE name-only scan (the sample_list rule):
        // per-dirent take/give was ~500 lock cycles + SD re-seeks and left the
        // walk at ~3 s; a held sequential dir read is ~100 ms per folder
        sd_lock_take();
        FRESULT fr = f_opendir(&d, fdirs[di]);
        if (fr != FR_OK) { sd_lock_give(); continue; }
        for (;;) {
            FILINFO fi;
            FRESULT r = f_readdir(&d, &fi);
            if (r != FR_OK || !fi.fname[0]) break;
            if (fi.fattrib & AM_DIR) continue;
            char *dot = strrchr(fi.fname, '.');
            if (!dot || dot == fi.fname) continue;
            size_t sl = (size_t)(dot - fi.fname);
            if (sl >= sizeof(((fidx_t *)0)->id)) continue;
            int cls;                              // 0 audio, 1 sidecar, 2 slice map
            if (!strcasecmp(dot, ".RAW") || !strcasecmp(dot, ".WAV") ||
                !strcasecmp(dot, ".AIF") || !strcasecmp(dot, ".AIFF")) cls = 0;
            else if (!strcasecmp(dot, ".JSN")) cls = 1;
            else if (!strcasecmp(dot, ".OT")) cls = 2;
            else continue;
            // find-or-add by stem (RAM-only linear probe; a folder tops out
            // at a few hundred entries — microseconds, not SD time)
            int k = -1;
            for (int i = 0; i < n_idx; i++)
                if (!strncasecmp(idx[i].id, fi.fname, sl) && idx[i].id[sl] == 0) { k = i; break; }
            if (k < 0) {
                if (n_idx >= FIDX_MAX) continue;
                k = n_idx++;
                memset(&idx[k], 0, sizeof(idx[k]));
                memcpy(idx[k].id, fi.fname, sl);
            }
            uint32_t w = ((uint32_t)fi.fdate << 16) | fi.ftime;
            if (cls == 0) { if (!idx[k].asize) { idx[k].asize = fi.fsize; idx[k].amt = w; } }
            else if (cls == 1) { idx[k].jsn = 1; idx[k].jmt = w; idx[k].jsz = fi.fsize; }
            else idx[k].ot = 1;
        }
        f_closedir(&d);
        sd_lock_give();

        for (int i = 0; i < n_idx && !dead; i++) {
            if (!idx[i].jsn) continue;   // a .JSN marks a complete sample
            // bpm behind the PSRAM cache keyed on the sidecar's stamp+size:
            // a rewritten .JSN moves the key and self-invalidates
            float bpm = 0.0f;
            if (!sidecar_cache_get(idx[i].id, di, idx[i].jmt, idx[i].jsz, &bpm)) {
                char jp[320];
                snprintf(jp, sizeof(jp), "%s/%s.JSN", jdirs[di], idx[i].id);
                sd_lock_take();
                FILE *jf = fopen(jp, "rb");
                if (jf) {
                    size_t got = fread(sidecar_buf, 1, sizeof(sidecar_buf) - 1, jf);
                    fclose(jf);
                    sidecar_buf[got] = 0;
                    const char *b = strstr(sidecar_buf, "\"bpm\"");
                    if (b) { b = strchr(b, ':'); if (b) bpm = strtof(b + 1, NULL); }
                }
                sd_lock_give();
                sidecar_cache_put(idx[i].id, di, idx[i].jmt, idx[i].jsz, bpm);
            }
            // duration: stereo 16-bit at 44.1k is the pool's native shape, so
            // bytes/4 is frames — a browsing aid, not a timeline
            int dur = idx[i].asize ? (int)(idx[i].asize / (4UL * 44100UL)) : 0;

            cJSON *o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "name", idx[i].id);
            cJSON_AddStringToObject(o, "dir", jdir_tag[di]);
            cJSON_AddStringToObject(o, "description", "");
            cJSON_AddStringToObject(o, "tags", "");
            cJSON_AddNumberToObject(o, "size", idx[i].asize);
            cJSON_AddNumberToObject(o, "bpm", bpm);
            cJSON_AddNumberToObject(o, "dur", dur);
            cJSON_AddNumberToObject(o, "mtime", idx[i].amt);
            cJSON_AddNumberToObject(o, "ot", idx[i].ot);
            char *os = cJSON_PrintUnformatted(o);
            cJSON_Delete(o);
            if (os) {
                // batched output: ~500 per-entry chunked sends were ~500 tiny
                // TCP writes — fill a buffer, flush in ~3 KB chunks
                int ol = strlen(os);
                if (obuf_len + ol + 2 > (int)sizeof(obuf) - 4) {
                    if (httpd_resp_send_chunk(req, obuf, obuf_len) != ESP_OK) dead = true;
                    obuf_len = 0;
                }
                if (!dead) {
                    if (!first) obuf[obuf_len++] = ',';
                    memcpy(obuf + obuf_len, os, ol);
                    obuf_len += ol;
                }
                free(os);
                first = false;
            }
        }
    }

    if (dead) return ESP_FAIL;             // socket gone — no trailer to send
    memcpy(obuf + obuf_len, "]}", 2);      // room reserved by the flush margin
    obuf_len += 2;
    httpd_resp_send_chunk(req, obuf, obuf_len);
    httpd_resp_send_chunk(req, NULL, 0);   // end of stream
    return ESP_OK;
}

// ─── DELETE /files?name=xxx ───────────────────────────────────────────────────

static esp_err_t files_delete_handler(httpd_req_t *req)
{
    char name[32];
    if (!get_query_param(req, "name", name, sizeof(name))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing name");
        return ESP_FAIL;
    }

    char path[72];
    static const char *const del_exts[] = {".RAW", ".WAV", ".AIF", ".AIFF", ".JSN", ".OT"};
    // SLICES + DRUMS were historically absent here, so a web delete couldn't
    // reach a file living in those folders; added, and the bound now derives
    // from the array so it can't drift again.
    static const char *const del_dirs[] = {"/sdcard/usr", "/sdcard/usr/REC",
                                           "/sdcard/usr/LOOPS", "/sdcard/usr/SLICES",
                                           "/sdcard/usr/DRUMS", "/sdcard/usr/KEYS",
                                           "/sdcard/usr/TAPE"};
    int removed = 0;
    sd_lock_take();
    for (int d = 0; d < (int)(sizeof(del_dirs)/sizeof(del_dirs[0])); d++)
        for (int i = 0; i < 6; i++) {
            snprintf(path, sizeof(path), "%s/%s%s", del_dirs[d], name, del_exts[i]);
            if (remove(path) == 0) removed++;
        }
    sd_lock_give();

    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    if (!removed) {                       // the page dropped the row on a 200 (#181)
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
        return ESP_FAIL;
    }
    httpd_resp_sendstr(req, "{}");
    return ESP_OK;
}

// ─── POST /files/move?name=xxx&dir=pool|REC|LOOPS ────────────────────────────
// Folder organization from the web: the same all-pieces sweep as rename (audio
// + .JSN + .OT travel together), destination = another pool folder, id kept.
static const char *const mv_dirs[] = {"/sdcard/usr", "/sdcard/usr/REC",
                                      "/sdcard/usr/LOOPS", "/sdcard/usr/SLICES",
                                      "/sdcard/usr/DRUMS", "/sdcard/usr/KEYS",
                                      "/sdcard/usr/TAPE"};
static const char *const mv_tags[] = {"pool", "REC", "LOOPS", "SLICES", "DRUMS", "KEYS", "TAPE"};
#define MV_DIRS 7

// sweep every piece of a sample (audio + .JSN + .OT, wherever each lives)
// into mv_dirs[dst]. Creates the folder on first use; never clobbers a twin.
// Returns pieces moved (0 = nothing found / already all there).
static int files_move_pieces(const char *name, int dst)
{
    static const char *const mv_exts[] = {".RAW", ".WAV", ".AIF", ".AIFF", ".JSN", ".OT"};
    char from_p[80], to_p[80];
    int moved = 0;
    sd_lock_take();
    mkdir(mv_dirs[dst], 0775);                         // idempotent
    for (int d = 0; d < MV_DIRS; d++) {
        if (d == dst) continue;
        for (int i = 0; i < 6; i++) {
            snprintf(from_p, sizeof(from_p), "%s/%s%s", mv_dirs[d], name, mv_exts[i]);
            struct stat st;
            if (stat(from_p, &st) != 0) continue;      // this piece isn't here
            snprintf(to_p, sizeof(to_p), "%s/%s%s", mv_dirs[dst], name, mv_exts[i]);
            struct stat dt;
            if (stat(to_p, &dt) == 0) continue;        // never clobber a twin
            if (rename(from_p, to_p) == 0) moved++;
        }
    }
    sd_lock_give();
    return moved;
}

static esp_err_t files_move_handler(httpd_req_t *req)
{
    char name[32], dir[12];
    if (!get_query_param(req, "name", name, sizeof(name)) ||
        !get_query_param(req, "dir", dir, sizeof(dir))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing name/dir");
        return ESP_FAIL;
    }
    int dst = -1;
    for (int d = 0; d < MV_DIRS; d++)
        if (strcasecmp(dir, mv_tags[d]) == 0) dst = d;
    if (dst < 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "dir must be pool/REC/LOOPS/SLICES/DRUMS/KEYS/TAPE");
        return ESP_FAIL;
    }
    if (!files_move_pieces(name, dst)) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "No such sample (or already there)");
        return ESP_FAIL;
    }
    send_json(req, "{\"ok\":true}");
    return ESP_OK;
}

// ─── POST /files/rename?name=xxx&to=yyy ───────────────────────────────────────
//
// A pool id is not just a filename: it is an audio file, a .JSN sidecar (carrying the
// bpm/grid stamp the deck and DoubleDecker depend on), and possibly an .OT slice map —
// all of which must move together, in whichever pool folder they live in. Renaming only
// the audio would orphan the analysis and the loop would then silently refuse to engage
// ("no grid"), which is exactly the class of bug we spent today chasing.
static esp_err_t files_rename_handler(httpd_req_t *req)
{
    char name[SAMPLE_ID_LEN], to[SAMPLE_ID_LEN];
    if (!get_query_param(req, "name", name, sizeof(name)) ||
        !get_query_param(req, "to", to, sizeof(to))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing name/to");
        return ESP_FAIL;
    }
    // ids are bare and up to 31 chars, the same shape the upload accepts —
    // long filenames are on; the old 1-8 A-Z rule truncated long names (#39)
    int tl = strlen(to);
    if (tl < 1 || tl >= SAMPLE_ID_LEN) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Name must be 1-31 chars");
        return ESP_FAIL;
    }
    for (int i = 0; i < tl; i++) {
        char c = to[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Use letters, digits, _ or - only");
            return ESP_FAIL;
        }
    }
    // never clobber: renaming onto an existing id would silently merge two samples
    char probe[300];
    struct stat pst;
    sd_lock_take();
    bool taken = (sample_resolve(to, probe, sizeof(probe)) == 0 && stat(probe, &pst) == 0);
    sd_lock_give();
    if (taken) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Target name already exists");
        return ESP_FAIL;
    }

    static const char *const rn_exts[] = {".RAW", ".WAV", ".AIF", ".AIFF", ".JSN", ".OT"};
    static const char *const rn_dirs[] = {"/sdcard/usr", "/sdcard/usr/REC",
                                          "/sdcard/usr/LOOPS", "/sdcard/usr/SLICES",
                                          "/sdcard/usr/DRUMS", "/sdcard/usr/KEYS",
                                          "/sdcard/usr/TAPE"};
    char from_p[80], to_p[80];
    int moved = 0;
    sd_lock_take();
    for (int d = 0; d < (int)(sizeof(rn_dirs)/sizeof(rn_dirs[0])); d++)
        for (int i = 0; i < 6; i++) {
            snprintf(from_p, sizeof(from_p), "%s/%s%s", rn_dirs[d], name, rn_exts[i]);
            struct stat st;
            if (stat(from_p, &st) != 0) continue;      // this piece does not exist
            snprintf(to_p, sizeof(to_p), "%s/%s%s", rn_dirs[d], to, rn_exts[i]);
            if (rename(from_p, to_p) == 0) moved++;
        }
    sd_lock_give();

    if (!moved) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "No such sample");
        return ESP_FAIL;
    }

    // the sidecar names ITSELF inside. Leave it stale and the pool disagrees with its
    // own metadata: the browser lists the new id while the JSN still claims the old one.
    char jp[300];
    sample_resolve_aux(to, ".JSN", jp, sizeof(jp));
    cJSON *root = readJSONFileAsCJSON(jp);
    if (root) {
        cJSON_DeleteItemFromObject(root, "id");
        cJSON_AddStringToObject(root, "id", to);
        if (cJSON_GetObjectItemCaseSensitive(root, "name")) {
            cJSON_DeleteItemFromObject(root, "name");
            cJSON_AddStringToObject(root, "name", to);
        }
        char *js = cJSON_Print(root);
        cJSON_Delete(root);
        if (js) {
            writeJSONFile(jp, js);
            free(js);
        }
    }

    ESP_LOGI(TAG, "rename %s -> %s (%d files)", name, to, moved);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

// ─── GET /files/raw?name=xxx ──────────────────────────────────────────────────

#define STREAM_CHUNK 4096

static esp_err_t files_raw_handler(httpd_req_t *req)
{
    char name[32];
    if (!get_query_param(req, "name", name, sizeof(name))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing name");
        return ESP_FAIL;
    }

    char path[72];
    size_t nl = strlen(name);
    // accept bare ids and full filenames — "REC_0147.RAW" used to become
    // REC_0147.RAW.RAW and 404. Everything goes through the resolvers so
    // foldered files (usr/REC, usr/LOOPS) are found wherever they live.
    char idtmp[32];
    if (nl > 4 && (strcasecmp(name + nl - 4, ".JSN") == 0 ||
                   strcasecmp(name + nl - 3, ".OT") == 0)) {
        int el = (strcasecmp(name + nl - 3, ".OT") == 0) ? 3 : 4;
        snprintf(idtmp, sizeof(idtmp), "%.*s", (int)nl - el, name);
        sample_resolve_aux(idtmp, name + nl - el, path, sizeof(path));
    } else if (sample_name_id(name, idtmp, sizeof(idtmp)))
        sample_resolve(idtmp, path, sizeof(path));   // full audio filename -> id
    else
        sample_resolve(name, path, sizeof(path));    // bare id
    sd_lock_take();
    FILE *f = fopen(path, "rb");
    sd_lock_give();
    if (!f) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
        return ESP_FAIL;
    }

    struct stat st;
    sd_lock_take();
    stat(path, &st);
    sd_lock_give();
    char len_str[16];
    snprintf(len_str, sizeof(len_str), "%ld", (long)st.st_size);

    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Length", len_str);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    // the real container's name: the page used to call every download .RAW,
    // though WAV/AIFF are served as they are (#183)
    char cd[96];
    const char *base = strrchr(path, '/');
    snprintf(cd, sizeof(cd), "attachment; filename=\"%.64s\"", base ? base + 1 : path);
    httpd_resp_set_hdr(req, "Content-Disposition", cd);

    char *buf = malloc(STREAM_CHUNK);
    if (!buf) { fclose(f); httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM"); return ESP_FAIL; }

    int n;
    for (;;) {
        // read one chunk under the SD lock, then release it before the (slow)
        // network send so audio file-reader refills can interleave
        sd_lock_take();
        n = fread(buf, 1, STREAM_CHUNK, f);
        sd_lock_give();
        if (n <= 0) break;
        // a client that disconnects mid-download must abort the stream, or
        // this loop pumps the rest of the file at a dead socket with the
        // (single-threaded) httpd wedged and the SD bus busy the whole time
        if (httpd_resp_send_chunk(req, buf, n) != ESP_OK) break;
        vTaskDelay(1);
    }
    httpd_resp_send_chunk(req, NULL, 0);

    sd_lock_take();
    fclose(f);
    sd_lock_give();
    free(buf);
    return ESP_OK;
}

// ─── /screenshot — the live TFT display as a BMP ────────────────────────────
// TWO SOURCES, picked once per boot by gram_readback_probe():
//
//  * GRAM READBACK (preferred, needs SJ1 bridged). Reads the panel's own
//    memory back over MISO. Costs NO PSRAM traffic and — the real win — means
//    the shadow framebuffer is never allocated, so every subsequent draw skips
//    the ~95 ms/full-page write-through tax that used to arrive with the first
//    screenshot and stay for the rest of the boot. 230 KB of PSRAM stays free.
//  * PSRAM SHADOW (fallback, SJ1 open — unit 1 and any untouched board).
//    tftspi.c write-through hooks keep tft_shadow an exact copy of every draw.
//
// Either way disp_lock is taken PER CHUNK, not for the whole image: the UI
// task holds it around menuProcessEvent, so a slow client must never be able
// to freeze the panel. BMP wants bottom-up rows.
static void put_le32(uint8_t *p, uint32_t v){ p[0]=v; p[1]=v>>8; p[2]=v>>16; p[3]=v>>24; }
static void put_le16(uint8_t *p, uint16_t v){ p[0]=v; p[1]=v>>8; }

// GRAM readback capability, probed once per boot and cached. -1 = not probed,
// 0 = no MISO path (SJ1 open) or the panel doesn't verify, 1 = reads are good.
// /tftread is the full diagnosis; this is just the yes/no /screenshot needs.
static int s_gram_rd = -1;

// Writes four known pixels top-left, reads them back, puts the originals back.
// The originals are READ first: on a dead-MISO unit they come back as garbage,
// but there the probe fails anyway and we ask the UI to repaint instead of
// restoring. Call WITHOUT disp_lock held. Reads use set_sp=1, i.e. the same
// max_rdclock the screenshot loop uses — we verify at the speed we run at.
static int gram_readback_probe(void)
{
    static const color_t test[4] = {
        {0xEC, 0xA8, 0x74}, {0x00, 0xFC, 0x00}, {0xFC, 0x00, 0x00}, {0x00, 0x00, 0xFC}
    };
    color_t orig[4];
    int ok = 1;

    disp_lock_take();
    for (int i = 0; i < 4; i++) {
        uint8_t b[sizeof(color_t) + 1] = {0};
        read_data(i, 0, i + 1, 1, 1, b, 1);
        orig[i] = (color_t){ b[1], b[2], b[3] };
    }
    for (int i = 0; i < 4; i++) drawPixel(i, 0, test[i], 1);
    for (int i = 0; i < 4; i++) {
        uint8_t b[sizeof(color_t) + 1] = {0};
        if (read_data(i, 0, i + 1, 1, 1, b, 1) != ESP_OK) { ok = 0; break; }
        if (((b[1] ^ test[i].r) & 0xFC) ||          // low 2 bits are not real
            ((b[2] ^ test[i].g) & 0xFC) ||
            ((b[3] ^ test[i].b) & 0xFC)) { ok = 0; break; }
    }
    if (ok) for (int i = 0; i < 4; i++) drawPixel(i, 0, orig[i], 1);
    disp_lock_give();

    if (!ok) {                                      // can't trust orig — repaint
        ui_ev_ts_t ev = { .event = EV_ENTERED_MENU, .event_data = NULL };
        if (ui_ev_queue) xQueueSend(ui_ev_queue, &ev, 0);
    }
    ESP_LOGI(TAG, "GRAM readback probe: %s (max_rdclock %u MHz)",
             ok ? "OK - screenshots read the panel, no shadow FB" :
                  "no readback - screenshots use the PSRAM shadow FB",
             (unsigned)(max_rdclock / 1000000u));
    return ok;
}

// Screenshot cost matters for AUDIO, not just latency (2026-09-09, Arlo:
// "it's the auto refresh on the web page" — crackling while Tape played).
// PSRAM and flash share one SPI bus; Tape streams its audio from PSRAM, and
// the old handler read 230 KB of shadow out of PSRAM, wrote the converted rows
// BACK into a PSRAM buffer, and pushed 240 one-row HTTP chunks over ~0.9 s.
// Now: RGB565 (16 bpp BMP with BI_BITFIELDS — the panel is 18-bit, nothing
// visible is lost; 153 KB), the row buffer in internal RAM (no PSRAM writes),
// eight rows per chunk (30 sends), same sparse yields.
#define SS_ROWS_PER_CHUNK 8
// GET /undlog (?arm=1 to arm): the audio passes around an underrun, one per line:
// interval, then the four segments (CV+trig, input read to end of the machine, to the output write, the write), in us
static esp_err_t undlog_get_handler(httpd_req_t *req)
{
    extern uint16_t und_log[128][5]; extern volatile int und_log_i, und_log_left;
    char q[8];
    if (get_query_param(req, "arm", q, sizeof(q))) { und_log_left = 1000; httpd_resp_sendstr(req, "armed\n"); return ESP_OK; }
    httpd_resp_set_type(req, "text/plain");
    char ln[64]; snprintf(ln, sizeof(ln), "left %d\n", und_log_left); httpd_resp_sendstr_chunk(req, ln);
    for (int k = 0; k < 128; k++) {
        uint16_t *e = und_log[(und_log_i + k) % 128];
        snprintf(ln, sizeof(ln), "%u %u %u %u %u\n", e[0], e[1], e[2], e[3], e[4]); httpd_resp_sendstr_chunk(req, ln);
    }
    httpd_resp_sendstr_chunk(req, NULL);
    return ESP_OK;
}

static esp_err_t screenshot_get_handler(httpd_req_t *req)
{
    int w = _width, h = _height;
    if (w <= 0 || h <= 0 || w > 640 || h > 640) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "bad display dims");
        return ESP_FAIL;
    }
    uint32_t row_bytes = (uint32_t)w * 2;            // 16bpp (w=320 -> 640, 4-aligned)
    uint32_t pad = (4 - (row_bytes & 3)) & 3;        // BMP rows pad to 4 bytes
    uint32_t stride = row_bytes + pad;
    uint32_t img = stride * (uint32_t)h;
    const uint32_t hdr_len = 54 + 12;                // BITMAPINFOHEADER + 3 channel masks
    uint32_t filesz = hdr_len + img;

    uint8_t hdr[66] = {0};
    hdr[0] = 'B'; hdr[1] = 'M';
    put_le32(hdr + 2,  filesz);
    put_le32(hdr + 10, hdr_len);  // pixel-data offset
    put_le32(hdr + 14, 40);       // DIB header size (BITMAPINFOHEADER)
    put_le32(hdr + 18, (uint32_t)w);
    put_le32(hdr + 22, (uint32_t)h);  // positive height => bottom-up
    put_le16(hdr + 26, 1);        // planes
    put_le16(hdr + 28, 16);       // bpp
    put_le32(hdr + 30, 3);        // BI_BITFIELDS
    put_le32(hdr + 34, img);
    put_le32(hdr + 38, 2835);     // ~72 dpi
    put_le32(hdr + 42, 2835);
    put_le32(hdr + 54, 0xF800);   // R mask
    put_le32(hdr + 58, 0x07E0);   // G mask
    put_le32(hdr + 62, 0x001F);   // B mask

    if (s_gram_rd < 0) s_gram_rd = gram_readback_probe();

    // No readback path: fall back to the shadow, allocating it on first use.
    // That first request answers 503 because the freshly calloc'd buffer is
    // black until the UI has repainted into it.
    if (!s_gram_rd && !tft_shadow) {
        tft_shadow_init();
        if (!tft_shadow) {
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "shadow fb alloc failed");
            return ESP_FAIL;
        }
        ui_ev_ts_t ev = { .event = EV_ENTERED_MENU, .event_data = NULL };
        if (ui_ev_queue) xQueueSend(ui_ev_queue, &ev, 0);
        httpd_resp_set_status(req, "503 Warming");
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_sendstr(req, "shadow fb allocated - redrawing, retry in ~1s\n");
        return ESP_OK;
    }
    // INTERNAL RAM on purpose: on the shadow path the only PSRAM traffic is the
    // shadow read itself; on the GRAM path there is none at all.
    // The send buffer takes what internal RAM can give (12-31): eight rows is 5 KB, and after a few machine
    // switches the largest free block is often 4 KB, so every screenshot (and the web page's screen mirror) was
    // refused with OOM until a restart. Fewer rows a chunk is only a little slower.
    uint32_t ss_rows = SS_ROWS_PER_CHUNK;
    uint8_t *out = NULL;
    for (; ss_rows >= 1; ss_rows /= 2) {
        out = heap_caps_malloc(stride * ss_rows, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (out) break;
    }
    uint8_t *rd  = s_gram_rd ? heap_caps_malloc((size_t)w * sizeof(color_t) + 1,
                                                MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) : NULL;
    if (!out || (s_gram_rd && !rd)) {
        free(out); free(rd);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        return ESP_FAIL;
    }

    char len_str[16];
    snprintf(len_str, sizeof(len_str), "%u", (unsigned)filesz);
    httpd_resp_set_type(req, "image/bmp");
    httpd_resp_set_hdr(req, "Content-Length", len_str);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    // ONE MOMENT OF THE SCREEN (2026-12-17). Read chunk by chunk, with the bus
    // handed back to the UI in between, the picture was stitched from several
    // frames once pages began to animate 25 times a second: a playhead in two
    // places, a header from one state over a body from the next. So the whole
    // panel is read under ONE hold of the display lock into a PSRAM buffer
    // (about 0.2 s at the read clock; the UI waits, audio does not), and sent
    // after the lock is released. If PSRAM cannot spare the 154 KB the old
    // chunked path below still answers.
    uint8_t *snap = s_gram_rd ? heap_caps_malloc(img, MALLOC_CAP_SPIRAM) : NULL;
    if (snap) {
        bool ok = true;
        disp_lock_take();
        uint32_t clk0 = spi_lobo_get_speed(disp_spi);
        if (max_rdclock < clk0) spi_lobo_set_speed(disp_spi, max_rdclock);
        for (int yy = h - 1; yy >= 0 && ok; yy--) {          // bottom-up, as the file wants it
            if (read_data(0, yy, w - 1, yy, w, rd, 0) != ESP_OK) { s_gram_rd = 0; ok = false; break; }
            const color_t *row = (const color_t *)(rd + 1);  // byte 0 is the dummy read
            uint8_t *o = snap + (size_t)(h - 1 - yy) * stride;
            for (int x = 0; x < w; x++) {
                uint16_t px = (uint16_t)(((row[x].r & 0xF8) << 8) | ((row[x].g & 0xFC) << 3) | (row[x].b >> 3));
                o[x * 2]     = (uint8_t)(px & 0xFF);
                o[x * 2 + 1] = (uint8_t)(px >> 8);
            }
            if (pad) memset(o + row_bytes, 0, pad);
            if ((yy & 15) == 0) vTaskDelay(1);               // other tasks run; the UI stays out until the give
        }
        spi_lobo_set_speed(disp_spi, clk0);
        disp_lock_give();
        if (ok) {
            esp_err_t r2 = httpd_resp_send_chunk(req, (const char *)hdr, hdr_len);
            for (uint32_t off = 0; off < img && r2 == ESP_OK; off += stride * ss_rows) {
                uint32_t n = img - off < stride * ss_rows ? img - off : stride * ss_rows;
                memcpy(out, snap + off, n);                  // send from internal RAM, not straight out of PSRAM
                r2 = httpd_resp_send_chunk(req, (const char *)out, n);
            }
            httpd_resp_send_chunk(req, NULL, 0);
            free(snap); free(out); free(rd);
            return ESP_OK;
        }
        free(snap);                                          // bus fault: the chunked path reports it
    }

    esp_err_t rc = httpd_resp_send_chunk(req, (const char *)hdr, hdr_len);
    int y = h - 1;                                   // bottom-up
    while (y >= 0 && rc == ESP_OK) {
        int n = 0;
        // ONE lock for the whole chunk on the GRAM path (~6 ms held at 10 MHz)
        // so the read clock is switched 30 times per image, not 240; the UI
        // still gets the bus back between chunks.
        disp_lock_take();
        uint32_t clk0 = 0;
        if (s_gram_rd) {
            clk0 = spi_lobo_get_speed(disp_spi);
            if (max_rdclock < clk0) spi_lobo_set_speed(disp_spi, max_rdclock);
        }
        while (n < ss_rows && y >= 0) {
            uint8_t *o = out + (size_t)n * stride;
            const color_t *row;
            if (s_gram_rd) {
                if (read_data(0, y, w - 1, y, w, rd, 0) != ESP_OK) {
                    s_gram_rd = 0;                   // bus fault: shadow from now on
                    rc = ESP_FAIL;
                    break;
                }
                row = (const color_t *)(rd + 1);     // byte 0 is the dummy read
            } else {
                row = tft_shadow + (size_t)y * w;
            }
            for (int x = 0; x < w; x++) {
                // the panel's low 2 bits per channel are not real — 565 drops
                // exactly those for R and B, and green keeps its top 6
                uint16_t px = (uint16_t)(((row[x].r & 0xF8) << 8) | ((row[x].g & 0xFC) << 3) | (row[x].b >> 3));
                o[x * 2]     = (uint8_t)(px & 0xFF);
                o[x * 2 + 1] = (uint8_t)(px >> 8);
            }
            if (pad) memset(o + row_bytes, 0, pad);
            y--; n++;
        }
        if (clk0) spi_lobo_set_speed(disp_spi, clk0);   // ALWAYS: s_gram_rd may have just been cleared
        disp_lock_give();
        if (rc != ESP_OK) break;
        rc = httpd_resp_send_chunk(req, (const char *)out, (size_t)n * stride);
        if (((h - 1 - y) & 15) == 0) vTaskDelay(1);  // sparse yields, as before
    }
    httpd_resp_send_chunk(req, NULL, 0);
    free(out);
    free(rd);
    return ESP_OK;
}


// ─── /tftread — ILI9341 readback probe (is the MISO path alive?) ───────────
// Hardware: the panel's SDO (P3 pin 9) reaches ESP32 IO19 (the SPI MISO the
// firmware is configured for) ONLY through solder jumper SJ1 on the bottom of
// the board. SJ1 was found OPEN on the test unit (2026-08-28), which explains
// the "MISO idles high / GRAM reads 0xFF" note above: the pin is floating on
// its own pull-up. This endpoint gives a yes/no on the whole path so bridging
// SJ1 can be verified without guessing:
//   1. reads ID4 (0xD3) — a fixed answer (00 93 41) independent of GRAM state
//   2. writes 4 known pixels, reads them back, restores them from the shadow
//   3. sweeps the read clock to report the fastest speed that still verifies
// Everything happens under disp_lock with the SPI clock dropped for the read
// (ILI9341 read timing tops out well below the 26 MHz write clock).
static esp_err_t tft_read_reg(uint8_t cmd, uint8_t *rx, int n)
{
    uint8_t buf[8] = {0};                         // [0] = dummy byte
    if (n > 7) n = 7;
    spi_lobo_transaction_t t;
    memset(&t, 0, sizeof(t));
    if (disp_select() != ESP_OK) return ESP_FAIL;
    disp_spi_transfer_cmd((int8_t)cmd);
    t.length = 0;
    t.tx_buffer = NULL;
    t.rxlength = 8 * (n + 1);
    t.rx_buffer = buf;
    esp_err_t r = spi_lobo_transfer_data(disp_spi, &t);
    disp_deselect();
    memcpy(rx, buf + 1, n);
    return r;
}

static int tft_read_px_ok(int x, int y, const color_t *want)
{
    uint8_t rb[sizeof(color_t) + 1] = {0};
    if (read_data(x, y, x + 1, y + 1, 1, rb, 0) != ESP_OK) return 0;
    return ((rb[1] & 0xFC) == (want->r & 0xFC)) &&
           ((rb[2] & 0xFC) == (want->g & 0xFC)) &&
           ((rb[3] & 0xFC) == (want->b & 0xFC));
}

// redraw timing + live write clock live in ui.c (no REQUIRES edge to ui —
// same reason as gpioSetEncoderResolution below: it would cycle via menu)
extern uint32_t ui_tft_stat(int which);
extern void     ui_tft_stats_clear(void);
extern uint32_t ui_tft_set_clock_hz(uint32_t hz);

// GET /tftread?pattern=1[&clk=MHz] — prove a display WRITE clock is clean.
// Writes 4 rows (1280 px) of bit-stress patterns through the normal DMA
// path at the current (or the requested, temporary) write clock, reads them
// back at 1 MHz, and counts pixels that differ (RGB666: low 2 bits masked).
// The rows are restored from the shadow FB when it exists, else the UI is
// asked to redraw. This is the pass/fail for settings.tftclk on a unit.
static esp_err_t tftread_pattern(httpd_req_t *req, int clk_mhz, int keep)
{
    const int rows = 4, w = _width, n = rows * w;
    color_t *pat   = heap_caps_malloc((size_t)n * sizeof(color_t), MALLOC_CAP_DMA);
    color_t *saved = tft_shadow ? heap_caps_malloc((size_t)n * sizeof(color_t), MALLOC_CAP_DMA) : NULL;
    uint8_t *rd    = malloc((size_t)w * sizeof(color_t) + 1);
    if (!pat || !rd || (tft_shadow && !saved)) {
        free(pat); free(saved); free(rd);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        return ESP_FAIL;
    }
    // row 0: byte-alternating extremes; row 1: ramp; row 2: 1010/0101 bit
    // stress; row 3: LCG noise. All channels pre-masked to the panel's 6 bits.
    uint32_t lcg = 0x2545F491u;
    for (int i = 0; i < n; i++) {
        int y = i / w, x = i % w;
        color_t c;
        switch (y) {
            case 0: c.r = (x & 1) ? 0xFC : 0x00; c.g = (x & 1) ? 0x00 : 0xFC; c.b = (x & 2) ? 0xFC : 0x00; break;
            case 1: c.r = (x << 2) & 0xFC; c.g = (255 - x) & 0xFC; c.b = (x << 4) & 0xFC; break;
            case 2: c.r = (x & 1) ? 0xA8 : 0x54; c.g = (x & 1) ? 0x54 : 0xA8; c.b = 0xA8; break;
            default: lcg = lcg * 1664525u + 1013904223u;
                     c.r = (lcg >> 8) & 0xFC; c.g = (lcg >> 16) & 0xFC; c.b = (lcg >> 24) & 0xFC; break;
        }
        pat[i] = c;
    }

    disp_lock_take();
    uint32_t clk0 = spi_lobo_get_speed(disp_spi);
    uint32_t clk_used = clk0;
    if (clk_mhz > 0) {
        uint32_t got = spi_lobo_set_speed(disp_spi, (uint32_t)clk_mhz * 1000000u);
        if (got) clk_used = got;
    }
    if (saved) memcpy(saved, tft_shadow, (size_t)n * sizeof(color_t));   // rows 0..3 are contiguous

    int64_t t0 = esp_timer_get_time();
    esp_err_t sel = disp_select();
    if (sel == ESP_OK) {
        send_data(0, 0, w - 1, rows - 1, n, pat);   // one address window, DMA
        disp_deselect();                            // waits for the transfer
    }
    uint32_t write_us = (uint32_t)(esp_timer_get_time() - t0);

    // read back at a conservative clock, row by row
    spi_lobo_set_speed(disp_spi, 1000000);
    int mismatch = 0, first_y = -1, first_x = -1, n_zero = 0, n_ff = 0;
    uint32_t rsum = 0;
    uint8_t first_w[3] = {0}, first_r[3] = {0};
    esp_err_t rerr = ESP_OK;
    for (int y = 0; y < rows && rerr == ESP_OK; y++) {
        rerr = read_data(0, y, w - 1, y, w, rd, 0);
        if (rerr != ESP_OK) break;
        for (int x = 0; x < w; x++) {
            const color_t *c = &pat[y * w + x];
            const uint8_t *q = rd + 1 + x * 3;
            if (!(q[0] | q[1] | q[2])) n_zero++;
            if ((q[0] & q[1] & q[2]) == 0xFF) n_ff++;
            rsum += q[0] + q[1] + q[2];
            if (((q[0] ^ c->r) & 0xFC) || ((q[1] ^ c->g) & 0xFC) || ((q[2] ^ c->b) & 0xFC)) {
                if (mismatch == 0) {
                    first_y = y; first_x = x;
                    first_w[0] = c->r; first_w[1] = c->g; first_w[2] = c->b;
                    first_r[0] = q[0]; first_r[1] = q[1]; first_r[2] = q[2];
                }
                mismatch++;
            }
        }
    }

    spi_lobo_set_speed(disp_spi, clk0);            // never persist the trial clock here
    if (keep) { free(saved); saved = NULL; }       // leave the stripe up for an eyeball check (next redraw clears it)
    if (saved && disp_select() == ESP_OK) {
        send_data(0, 0, w - 1, rows - 1, n, saved);
        disp_deselect();
    }
    disp_lock_give();

    if (!saved && !keep) {
        ui_ev_ts_t ev = { .event = EV_ENTERED_MENU, .event_data = NULL };
        if (ui_ev_queue) xQueueSend(ui_ev_queue, &ev, 0);
    }

    char buf[640];
    snprintf(buf, sizeof(buf),
        "{\"pattern\":true,\"clk_mhz\":%u,\"pixels\":%d,\"write_us\":%u,"
        "\"mismatch\":%d,\"first\":{\"y\":%d,\"x\":%d,\"wrote\":\"%02X%02X%02X\",\"read\":\"%02X%02X%02X\"},"
        "\"read_zero\":%d,\"read_ff\":%d,\"read_sum\":%u,"
        "\"read_err\":%d,\"sel_err\":%d,\"restored_from_shadow\":%s,\"verdict\":\"%s\"}",
        (unsigned)(clk_used / 1000000u), n, write_us, mismatch, first_y, first_x,
        first_w[0], first_w[1], first_w[2], first_r[0], first_r[1], first_r[2],
        n_zero, n_ff, (unsigned)rsum,
        (int)rerr, (int)sel, saved ? "true" : "false",
        (sel != ESP_OK || rerr != ESP_OK) ? "NO READBACK (bus error)" :
        mismatch == 0 ? "CLEAN" : "DIRTY — do not run this unit at this clock");
    free(pat); free(saved); free(rd);
    return send_json(req, buf);
}

// GET /tftread?soak=N&px=P&w=W — how often does a DMA block of P pixels (a window W wide) reach the panel wrong?
// (12-24: the scope's whole-band blocks, 7.8 KB, arrived a pixel late one time in five; its 1.9 KB slices almost
// never.) Each round writes fresh noise at the top of the screen through send_data, reads all of it back, and
// classifies a bad round: where the first wrong pixel is (pixel 0, before or after the first DMA descriptor's
// 4092 bytes) and whether the rest is the block one pixel late. The display lock is released between rounds, so
// the page's own drawing goes on in between as it does in use. The page is asked to redraw at the end.
static esp_err_t tftread_soak(httpd_req_t *req, int reps, int px, int w)
{
    if (w < 4) w = 4;
    if (w > _width) w = _width;
    int rows = px / w; if (rows < 1) rows = 1; if (rows > 200) rows = 200;
    px = rows * w;
    if (reps < 1) reps = 1;
    if (reps > 2000) reps = 2000;
    color_t *pat = heap_caps_malloc((size_t)px * sizeof(color_t), MALLOC_CAP_DMA);
    uint8_t *rd  = malloc((size_t)w * sizeof(color_t) + 1);
    color_t *got = heap_caps_malloc((size_t)px * sizeof(color_t), MALLOC_CAP_SPIRAM);
    if (!pat || !rd || !got) {
        free(pat); free(rd); free(got);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        return ESP_FAIL;
    }
    const int y0 = 30;
    uint32_t lcg = (uint32_t)esp_timer_get_time() | 1u;
    int bad = 0, f0 = 0, f_lo = 0, f_hi = 0, late1 = 0, rerrs = 0, nfirst = 0, wrong_px = 0;
    int firsts[8] = {0};
    for (int rep = 0; rep < reps; rep++) {
        for (int i = 0; i < px; i++) {
            lcg = lcg * 1664525u + 1013904223u;
            pat[i].r = (lcg >> 8) & 0xFC; pat[i].g = (lcg >> 16) & 0xFC; pat[i].b = (lcg >> 24) & 0xFC;
        }
        disp_lock_take();
        bool ok = disp_select() == ESP_OK;
        if (ok) { send_data(0, y0, w - 1, y0 + rows - 1, (uint32_t)px, pat); disp_deselect(); }
        for (int y = 0; y < rows && ok; y++) {
            if (read_data(0, y0 + y, w - 1, y0 + y, w, rd, 1) != ESP_OK) { ok = false; break; }
            memcpy(&got[y * w], rd + 1, (size_t)w * 3);
        }
        disp_lock_give();
        if (!ok) { rerrs++; continue; }
        int first = -1, m = 0;
        for (int i = 0; i < px; i++)
            if (((got[i].r ^ pat[i].r) | (got[i].g ^ pat[i].g) | (got[i].b ^ pat[i].b)) & 0xFC) { if (first < 0) first = i; m++; }
        if (first < 0) continue;
        bad++; wrong_px += m;
        if (first == 0) f0++; else if (first < 1364) f_lo++; else f_hi++;
        if (nfirst < 8) firsts[nfirst++] = first;
        int same = 0, tot = 0;                      // is what follows the first wrong pixel the block one pixel late?
        for (int i = first + 1; i < px; i++, tot++)
            if (!(((got[i].r ^ pat[i - 1].r) | (got[i].g ^ pat[i - 1].g) | (got[i].b ^ pat[i - 1].b)) & 0xFC)) same++;
        if (tot > 4 && same * 10 >= tot * 9) late1++;
        vTaskDelay(1);
    }
    free(pat); free(rd); free(got);
    ui_ev_ts_t ev = { .event = EV_ENTERED_MENU, .event_data = NULL };
    if (ui_ev_queue) xQueueSend(ui_ev_queue, &ev, 0);
    char buf[400];
    snprintf(buf, sizeof(buf),
        "{\"soak\":%d,\"px\":%d,\"w\":%d,\"bytes\":%d,\"bad\":%d,\"first_at_0\":%d,\"first_in_desc1\":%d,\"first_after_desc1\":%d,"
        "\"one_pixel_late\":%d,\"wrong_px\":%d,\"read_err\":%d,\"firsts\":[%d,%d,%d,%d,%d,%d,%d,%d]}",
        reps, px, w, px * 3, bad, f0, f_lo, f_hi, late1, wrong_px, rerrs,
        firsts[0], firsts[1], firsts[2], firsts[3], firsts[4], firsts[5], firsts[6], firsts[7]);
    return send_json(req, buf);
}

static esp_err_t tftread_get_handler(httpd_req_t *req)
{
    {
        char q[12];
        if (get_query_param(req, "soak", q, sizeof(q)) && atoi(q)) {
            const int reps = atoi(q);
            const int px = get_query_param(req, "px", q, sizeof(q)) ? atoi(q) : 2600;
            const int w = get_query_param(req, "w", q, sizeof(q)) ? atoi(q) : 20;
            return tftread_soak(req, reps, px, w);
        }
        if (get_query_param(req, "pattern", q, sizeof(q)) && atoi(q)) {
            int clk = get_query_param(req, "clk", q, sizeof(q)) ? atoi(q) : 0;
            int keep = get_query_param(req, "keep", q, sizeof(q)) ? atoi(q) : 0;
            return tftread_pattern(req, clk, keep);
        }
    }
    static const color_t test[4] = {
        {0xEC, 0xA8, 0x74}, {0x00, 0xFC, 0x00}, {0xFC, 0x00, 0x00}, {0x00, 0x00, 0xFC}
    };
    const int tx = 0, ty = 0;                     // top-left corner, 4 px wide
    uint8_t id4[3] = {0}, rddid[3] = {0}, px[4][sizeof(color_t) + 1];
    color_t saved[4];
    int have_shadow = (tft_shadow != NULL);
    uint32_t max_ok = 0;

    disp_lock_take();
    uint32_t clk = spi_lobo_get_speed(disp_spi);
    spi_lobo_set_speed(disp_spi, 1000000);       // conservative read clock

    esp_err_t r_id = tft_read_reg(0xD3, id4, 3);  // ID4: 00 93 41 on ILI9341
    tft_read_reg(0x04, rddid, 3);                 // RDDID: informational

    for (int i = 0; i < 4; i++) {
        if (have_shadow) saved[i] = tft_shadow[(size_t)ty * _width + tx + i];
        drawPixel(tx + i, ty, test[i], 1);        // sel=1: handles CS itself
    }
    memset(px, 0, sizeof(px));
    for (int i = 0; i < 4; i++)
        read_data(tx + i, ty, tx + i + 1, ty + 1, 1, px[i], 0);

    // Clock sweep: highest read clock at which all four pixels still verify.
    static const uint32_t sweep[] = {1000000, 2000000, 4000000, 6000000, 8000000, 10000000, 13000000, 16000000};
    for (int s = 0; s < (int)(sizeof(sweep) / sizeof(sweep[0])); s++) {
        if (spi_lobo_set_speed(disp_spi, sweep[s]) == 0) break;
        int ok = 1;
        for (int i = 0; i < 4 && ok; i++) ok = tft_read_px_ok(tx + i, ty, &test[i]);
        if (!ok) break;
        max_ok = sweep[s];
    }

    spi_lobo_set_speed(disp_spi, clk);            // restore write clock
    if (have_shadow) {
        for (int i = 0; i < 4; i++) drawPixel(tx + i, ty, saved[i], 1);
    }
    disp_lock_give();

    if (!have_shadow) {                           // can't restore — ask the UI to redraw
        ui_ev_ts_t ev = { .event = EV_ENTERED_MENU, .event_data = NULL };
        if (ui_ev_queue) xQueueSend(ui_ev_queue, &ev, 0);
    }

    int id_ok = (r_id == ESP_OK && id4[0] == 0x00 && id4[1] == 0x93 && id4[2] == 0x41);
    int px_ok = 1, all_ff = 1, all_00 = 1;
    for (int i = 0; i < 4; i++) {
        if (((px[i][1] & 0xFC) != (test[i].r & 0xFC)) ||
            ((px[i][2] & 0xFC) != (test[i].g & 0xFC)) ||
            ((px[i][3] & 0xFC) != (test[i].b & 0xFC))) px_ok = 0;
        for (int k = 1; k < 4; k++) { if (px[i][k] != 0xFF) all_ff = 0; if (px[i][k] != 0x00) all_00 = 0; }
    }
    for (int k = 0; k < 3; k++) { if (id4[k] != 0xFF) all_ff = 0; if (id4[k] != 0x00) all_00 = 0; }

    const char *verdict =
        (id_ok && px_ok) ? "READBACK OK" :
        (id_ok || px_ok) ? "READBACK PARTIAL (one of id/pixel failed — check clock or panel variant)" :
        all_ff           ? "NO READBACK: MISO stuck HIGH — pin floating on pull-up (SJ1 open, or panel SDO not driven)" :
        all_00           ? "NO READBACK: MISO stuck LOW — short to GND / wrong pin" :
                           "NO READBACK: garbage on MISO — bus contention or bad clock";

    char buf[640];
    snprintf(buf, sizeof(buf),
        "{\"verdict\":\"%s\",\"miso_gpio\":%d,\"jumper\":\"SJ1 (bottom side, IO19 <-> TFT pin 9 SDO)\","
        "\"id4\":\"%02X %02X %02X\",\"id4_expect\":\"00 93 41\",\"id_ok\":%s,"
        "\"rddid\":\"%02X %02X %02X\","
        "\"pixels\":[{\"wrote\":\"%02X%02X%02X\",\"read\":\"%02X%02X%02X\"},{\"wrote\":\"%02X%02X%02X\",\"read\":\"%02X%02X%02X\"},"
        "{\"wrote\":\"%02X%02X%02X\",\"read\":\"%02X%02X%02X\"},{\"wrote\":\"%02X%02X%02X\",\"read\":\"%02X%02X%02X\"}],"
        "\"pixel_ok\":%s,\"max_read_clock_ok_hz\":%u,\"restored_from_shadow\":%s}",
        verdict, PIN_NUM_MISO, id4[0], id4[1], id4[2], id_ok ? "true" : "false",
        rddid[0], rddid[1], rddid[2],
        test[0].r, test[0].g, test[0].b, px[0][1], px[0][2], px[0][3],
        test[1].r, test[1].g, test[1].b, px[1][1], px[1][2], px[1][3],
        test[2].r, test[2].g, test[2].b, px[2][1], px[2][2], px[2][3],
        test[3].r, test[3].g, test[3].b, px[3][1], px[3][2], px[3][3],
        px_ok ? "true" : "false", (unsigned)max_ok, have_shadow ? "true" : "false");
    return send_json(req, buf);
}

// ─── /import — convert-on-import (POST = start scan, GET = progress) ─────────

static esp_err_t import_post_handler(httpd_req_t *req)
{
    int r = samp_import_start();
    if (r == -2)   // not busy: no internal RAM for the 20 KB task (e.g. under Tracker)
        return send_json(req, "{\"ok\":false,\"why\":\"no RAM for the import task, will retry\"}");
    if (r != 0)
        return send_json(req, "{\"ok\":false,\"why\":\"busy\"}");
    return send_json(req, "{\"ok\":true}");
}

static esp_err_t import_get_handler(httpd_req_t *req)
{
    char j[160];
    snprintf(j, sizeof(j),
             "{\"busy\":%s,\"done\":%d,\"fail\":%d,\"seen\":%d,\"pct\":%d,\"cur\":\"%s\"}",
             samp_import_busy ? "true" : "false",
             samp_import_done, samp_import_fail, samp_import_seen,
             samp_import_pct, samp_import_cur);
    return send_json(req, j);
}

// ─── GET /settings ─────────────────────────────────────────────────────────────

static esp_err_t settings_get_handler(httpd_req_t *req)
{
    cJSON *root = readJSONFileAsCJSON("/sdcard/CONFIG.JSN");
    if (!root) { send_json(req, "{}"); return ESP_OK; }
    cJSON *settings = cJSON_GetObjectItem(root, "settings");
    if (!settings) { cJSON_Delete(root); send_json(req, "{}"); return ESP_OK; }

    cJSON *out = cJSON_CreateObject();
    cJSON *j;
    if ((j = cJSON_GetObjectItem(settings, "ssid")))    cJSON_AddStringToObject(out, "ssid", j->valuestring);
    // The freesound API key is NEVER returned. /settings is unauthenticated, so
    // anything that can reach the module on the LAN could read the credential
    // with one GET; the panel has always masked it (menutft.c hidden_items) and
    // the web card only ever needs to know whether one is SET, not what it is.
    // Writes still go through POST /settings.
    if ((j = cJSON_GetObjectItem(settings, "apikey")))
        cJSON_AddBoolToObject(out, "apikey_set",
                              j->valuestring && j->valuestring[0] &&
                              strcmp(j->valuestring, "myapikey") != 0);
    else
        cJSON_AddBoolToObject(out, "apikey_set", false);
    // web lock: the toggle and whether a key is stored, never the key (as apikey)
    cJSON_AddNumberToObject(out, "weblock", s_weblock_on);
    cJSON_AddBoolToObject(out, "webkey_set", s_webkey[0] != 0);
    if ((j = cJSON_GetObjectItem(settings, "hostname"))) cJSON_AddStringToObject(out, "hostname", j->valuestring);
    if ((j = cJSON_GetObjectItem(settings, "tz_shift"))) cJSON_AddNumberToObject(out, "tz_shift", j->valuedouble);
    if ((j = cJSON_GetObjectItem(settings, "txpwr")))   cJSON_AddNumberToObject(out, "txpwr", j->valuedouble);
    if ((j = cJSON_GetObjectItem(settings, "encres")))  cJSON_AddNumberToObject(out, "encres", j->valuedouble);
    if ((j = cJSON_GetObjectItem(settings, "encdir")))  cJSON_AddNumberToObject(out, "encdir", j->valuedouble);
    // display SPI write clock: the LIVE value (persisted tftclk, or our 40 MHz
    // default when the key is absent)
    cJSON_AddNumberToObject(out, "tftclk", (int)(spi_lobo_get_speed(disp_spi) / 1000000u));
    // the CORE clock (clock.h): report the LIVE values, which equal the persisted
    // ones except on a fresh card where the defaults apply
    cJSON_AddNumberToObject(out, "clk_src",  clock_core_src());
    cJSON_AddNumberToObject(out, "clk_ppq",  (int)(clock_core_ppb() + 0.5f));
    cJSON_AddNumberToObject(out, "clk_bpm",  (int)(clock_core_int_bpm() + 0.5f));
    cJSON_AddNumberToObject(out, "clk_auto", clock_core_auto() ? 1 : 0);
    // NOTE: password intentionally omitted

    char *s = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    cJSON_Delete(root);
    if (s) { send_json(req, s); free(s); } else send_json(req, "{}");
    return ESP_OK;
}

// ─── POST /settings ────────────────────────────────────────────────────────────

static esp_err_t settings_post_handler(httpd_req_t *req)
{
    int total = req->content_len;
    if (total < 2 || total > 512) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad body"); return ESP_FAIL; }
    char *body = malloc(total + 1);
    if (!body) { httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM"); return ESP_FAIL; }
    int received = 0;
    while (received < total) {
        int r = recv_bounded(req, body + received, total - received);
        if (r <= 0) { free(body); httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Recv failed"); return ESP_FAIL; }
        received += r;
    }
    body[total] = 0;

    cJSON *in = cJSON_Parse(body);
    free(body);
    if (!in) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad JSON"); return ESP_FAIL; }

    int tft_mhz = 0;                      // display clock to apply once unlocked
    config_lock();                        // read..write as one step (review #29)
    cJSON *cfg = readJSONFileAsCJSON("/sdcard/CONFIG.JSN");
    if (!cfg) { config_unlock(); cJSON_Delete(in); send_json(req, "{}"); return ESP_OK; }
    cJSON *settings = cJSON_GetObjectItem(cfg, "settings");
    if (!settings) { config_unlock(); cJSON_Delete(in); cJSON_Delete(cfg); send_json(req, "{}"); return ESP_OK; }

    bool wifiChanged = false;
    cJSON *j, *cur;
    if ((j = cJSON_GetObjectItem(in, "ssid")) && j->valuestring && strlen(j->valuestring) > 0) {   // as passwd/apikey: blank never overwrites (#52)
        cur = cJSON_GetObjectItem(settings, "ssid");
        if (!cur || !cur->valuestring || strcmp(cur->valuestring, j->valuestring) != 0) wifiChanged = true;
        cJSON_ReplaceItemInObject(settings, "ssid", cJSON_CreateString(j->valuestring));
    }
    if ((j = cJSON_GetObjectItem(in, "passwd")) && j->valuestring && strlen(j->valuestring) > 0) {
        cur = cJSON_GetObjectItem(settings, "passwd");
        if (!cur || !cur->valuestring || strcmp(cur->valuestring, j->valuestring) != 0) wifiChanged = true;
        cJSON_ReplaceItemInObject(settings, "passwd", cJSON_CreateString(j->valuestring));
    }
    // empty means UNCHANGED, exactly like passwd above. Required now that the
    // web row renders blank (it can no longer be seeded with the current value),
    // or every Save with an untouched Api Key row would wipe the stored key.
    if ((j = cJSON_GetObjectItem(in, "apikey")) && j->valuestring && strlen(j->valuestring) > 0) {
        cJSON_ReplaceItemInObject(settings, "apikey", cJSON_CreateString(j->valuestring));
        freesoundSetToken(j->valuestring);
    }
    // per-device mDNS/DHCP hostname ("<name>.local"); sanitized to RFC-safe
    if ((j = cJSON_GetObjectItem(in, "hostname")) && j->valuestring) {
        char hn[33];
        int w = 0;
        for (const char *pc = j->valuestring; *pc && w < 32; pc++) {
            char c = *pc;
            if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-') hn[w++] = c;
            else if (c >= 'A' && c <= 'Z') hn[w++] = c + 32;
        }
        hn[w] = 0;
        if (hn[0]) {
            cJSON_DeleteItemFromObjectCaseSensitive(settings, "hostname");
            cJSON_AddStringToObject(settings, "hostname", hn);
            wifiApplyHostname(hn);
        }
    }
    // display timezone shift (hours vs UTC), persisted like the System menu's
    // Timezone row; the device clock itself is SNTP/UTC
    if ((j = cJSON_GetObjectItem(in, "tz")) && cJSON_IsNumber(j) &&
        j->valueint >= -12 && j->valueint <= 14) {
        cJSON_DeleteItemFromObjectCaseSensitive(settings, "tz_shift");
        cJSON_AddNumberToObject(settings, "tz_shift", j->valueint);
    }
    // teleremote toggle from the web — same persist+apply the System menu does.
    // (Turning it OFF from the web disables /remote/* but not this endpoint,
    // so the web can always turn it back on.)
    if ((j = cJSON_GetObjectItem(in, "remote")) && cJSON_IsNumber(j)) {
        cJSON_DeleteItemFromObjectCaseSensitive(settings, "remote");
        cJSON_AddNumberToObject(settings, "remote", j->valueint ? 1 : 0);
        rest_remote_enable(j->valueint);
    }
    // optional WiFi TX power cap in quarter-dBm (8..84) — antenna-less units
    // brown out on full-power TX bursts; applied live and persisted
    // web lock toggle + key (blank key never overwrites, as passwd/apikey)
    if ((j = cJSON_GetObjectItem(in, "weblock")) && cJSON_IsNumber(j)) {
        cJSON_DeleteItemFromObjectCaseSensitive(settings, "weblock");
        cJSON_AddNumberToObject(settings, "weblock", j->valueint ? 1 : 0);
        rest_weblock_set(j->valueint, NULL);
    }
    if ((j = cJSON_GetObjectItem(in, "webkey")) && j->valuestring && j->valuestring[0] && strlen(j->valuestring) < sizeof s_webkey) {
        cJSON_DeleteItemFromObjectCaseSensitive(settings, "webkey");
        cJSON_AddStringToObject(settings, "webkey", j->valuestring);
        rest_weblock_set(s_weblock_on, j->valuestring);
    }
    if ((j = cJSON_GetObjectItem(in, "txpwr")) && cJSON_IsNumber(j) && j->valueint >= 8 && j->valueint <= 84) {
        if (cJSON_GetObjectItem(settings, "txpwr"))
            cJSON_ReplaceItemInObject(settings, "txpwr", cJSON_CreateNumber(j->valueint));
        else
            cJSON_AddNumberToObject(settings, "txpwr", j->valueint);
        wifiApplyTxPower(j->valueint);
    }
    // per-unit encoder resolution (quadrature counts per detent): 2 = prototype
    // half-cycle part, 4 = the EC11-class parts on new builds (double-step at 2).
    // Applied live and persisted; initGPIO re-reads it on every boot.
    if ((j = cJSON_GetObjectItem(in, "encres")) && cJSON_IsNumber(j) &&
        (j->valueint == 2 || j->valueint == 4)) {
        extern void gpioSetEncoderResolution(int);   // drivers; a REQUIRES edge here would cycle via menu
        if (cJSON_GetObjectItem(settings, "encres"))
            cJSON_ReplaceItemInObject(settings, "encres", cJSON_CreateNumber(j->valueint));
        else
            cJSON_AddNumberToObject(settings, "encres", j->valueint);
        gpioSetEncoderResolution(j->valueint);
    }
    // encoder direction: 1 = reversed lot (new builds), 0 = prototype sense.
    // Applied live and persisted, same as encres.
    if ((j = cJSON_GetObjectItem(in, "encdir")) && cJSON_IsNumber(j)) {
        extern void gpioSetEncoderDirection(int);
        int rev = j->valueint ? 1 : 0;
        if (cJSON_GetObjectItem(settings, "encdir"))
            cJSON_ReplaceItemInObject(settings, "encdir", cJSON_CreateNumber(rev));
        else
            cJSON_AddNumberToObject(settings, "encdir", rev);
        gpioSetEncoderDirection(rev);
    }

    // display SPI write clock in MHz (per unit; 26 = library default, 40 = the
    // usual ILI9341 overclock). Applied live under the display lock and
    // persisted; PROVE it first with GET /tftread?pattern=1&clk=N (readback).
    if ((j = cJSON_GetObjectItem(in, "tftclk")) && cJSON_IsNumber(j) &&
        j->valueint >= 8 && j->valueint <= 80) {
        // applied AFTER config_unlock below: it takes disp_lock, and the UI
        // task takes config_lock while holding disp_lock — never nest them
        // the other way (8..80 MHz always applies, so persisting first is safe)
        tft_mhz = j->valueint;
        if (cJSON_GetObjectItem(settings, "tftclk"))
            cJSON_ReplaceItemInObject(settings, "tftclk", cJSON_CreateNumber(j->valueint));
        else
            cJSON_AddNumberToObject(settings, "tftclk", j->valueint);
    }

    // the CORE clock's global settings (clock.h): applied live, persisted.
    // clk_src = CLK_SRC_* (0-7 CV, 8/9 TR, 10 AUDIO, 11 INT, 12 OFF);
    // clk_ppq = pulses per beat 1/2/4/8; clk_bpm = INT/fallback tempo;
    // clk_auto = INT stands in while an external source is unlocked
    {
        static const char *const ck[4] = { "clk_src", "clk_ppq", "clk_bpm", "clk_auto" };
        for (int i = 0; i < 4; i++) {
            if (!(j = cJSON_GetObjectItem(in, ck[i])) || !cJSON_IsNumber(j)) continue;
            int v = j->valueint;
            bool ok = true;
            switch (i) {
                case 0: ok = (v >= 0 && v < CLK_SRC_COUNT); if (ok) clock_core_set_src(v); break;
                case 1: ok = (v == 1 || v == 2 || v == 4 || v == 8); if (ok) clock_core_set_ppb((float)v); break;
                case 2: ok = (v >= 20 && v <= 300); if (ok) clock_core_set_int_bpm((float)v); break;
                case 3: v = v ? 1 : 0; clock_core_set_auto(v != 0); break;
            }
            if (!ok) continue;
            if (cJSON_GetObjectItem(settings, ck[i]))
                cJSON_ReplaceItemInObject(settings, ck[i], cJSON_CreateNumber(v));
            else
                cJSON_AddNumberToObject(settings, ck[i], v);
        }
    }

    // capture the final credentials before cfg is freed (same flow as the menu
    // settings path: save, then reconnect with the new config)
    wifi_config_t wifi_config;
    if (wifiChanged) {
        memset(&wifi_config, 0, sizeof(wifi_config));
        if ((cur = cJSON_GetObjectItem(settings, "ssid")) && cur->valuestring)
            strlcpy((char*)wifi_config.sta.ssid, cur->valuestring, sizeof(wifi_config.sta.ssid));
        if ((cur = cJSON_GetObjectItem(settings, "passwd")) && cur->valuestring)
            strlcpy((char*)wifi_config.sta.password, cur->valuestring, sizeof(wifi_config.sta.password));
    }

    char *s = cJSON_Print(cfg);
    cJSON_Delete(in);
    cJSON_Delete(cfg);
    if (s) { writeJSONFile("/sdcard/CONFIG.JSN", s); free(s); }
    config_unlock();
    if (tft_mhz) ui_tft_set_clock_hz((uint32_t)tft_mhz * 1000000u);

    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_sendstr(req, "{\"ok\":true}");

    if (wifiChanged) {
        ESP_LOGI(TAG, "WiFi settings changed via web — reconnecting");
        vTaskDelay(pdMS_TO_TICKS(500));   // let the response reach the client before WiFi drops
        restartWifi(&wifi_config);
    }
    return ESP_OK;
}

// ─── GET /status ───────────────────────────────────────────────────────────────

static esp_err_t status_get_handler(httpd_req_t *req)
{
    audio_status_t st;
    audio_get_status(&st);
    bool rec = recording_is_active();
    const machine_t *m = machine_active();

    bl_status_t bl;
    beatlisten_get_status(&bl);

    // tuner: one extra object, and only while the service is actually on —
    // this is the 500 ms hot poll, so an idle tuner costs the poll nothing
    tuner_status_t tu;
    tuner_get_status(&tu);
    char tun[80] = "";
    if (tu.on)
        snprintf(tun, sizeof(tun), ",\"tun\":{\"hv\":%d,\"hz\":%.2f,\"n\":%d,\"c\":%.1f,\"cf\":%.2f,\"us\":%d}",
                 tu.have ? 1 : 0, (double)tu.hz, tu.midi, (double)tu.cents,
                 (double)tu.conf, tu.cost_us);

    // Per-stage FX meters — OPT IN with ?fx=1. Reading them ARMS the per-sample
    // measurement in the audio path for a few seconds (see audio.h), so the
    // 500 ms hot poll must not do it implicitly: the web UI would then hold the
    // instrumentation on forever, and it is not free. Measured why this matters:
    // polling at 4 Hz while a Keys note sustained pushed auspk to 1495-1517 us
    // against a 1450 us budget and Arlo heard it. One read clears the peak-holds,
    // so ONE poller owns this. fxpk keeps its old meaning (the chain-end peak,
    // stage FXST_END) and is reported either way, from whatever the last armed
    // window left behind.
    int fpk[AUDIO_FX_STAGES] = {0}, fjp[AUDIO_FX_STAGES] = {0};
    char fxst[160] = "";
    char fxq[8];
    if (get_query_param(req, "fx", fxq, sizeof(fxq)) && fxq[0] == '1') {
        int rvwpk = 0, rvus = 0, rvstpk = 0; uint32_t rvnan = 0, rvstn = 0;
        audio_rv_steps(&rvstpk, &rvstn, true);
        audio_fx_meters(fpk, fjp, true);
        audio_rv_meters2(&rvwpk, &rvnan, &rvus, true);
        snprintf(fxst, sizeof(fxst),
                 ",\"fxst\":{\"pk\":[%d,%d,%d,%d],\"jp\":[%d,%d,%d,%d]}"
                 ",\"rv\":{\"wpk\":%d,\"nan\":%u,\"us\":%d,\"stp\":%u,\"stpk\":%d}",
                 fpk[0], fpk[1], fpk[2], fpk[3], fjp[0], fjp[1], fjp[2], fjp[3],
                 rvwpk, rvnan, rvus, rvstn, rvstpk);
    } else {
        audio_fx_meters(fpk, NULL, false);   // fxpk only: no arm, no clear
    }

    uint32_t sav_us = 0, sav_n = 0;
    audio_save_stats(&sav_us, &sav_n);

    // the CORE clock: source, lock, BEAT tempo, ppq, fallback, accepted pulses
    // (the Remote tab's CLOCK card readout; bench scripts read it here too)
    const clockin_t *cc = clock_core();
    char clk[320];
    // blk/tms: blocks completed and the ms clock they were read at. (blk2-blk1)/(tms2-tms1)*1000
    // = blocks a second; under 1378.1 the audio loop is running late
    snprintf(clk, sizeof(clk), ",\"blk\":%u,\"tms\":%u,\"clk\":{\"src\":%d,\"lock\":%d,\"bpm\":%.2f,\"ppq\":%d,\"fb\":%d,\"pulses\":%u}",
             (unsigned)audio_blocks(), (unsigned)(esp_timer_get_time() / 1000),
             clock_core_src(), cc->clk.locked ? 1 : 0, (double)clock_core_beat_bpm(),
             (int)(cc->ppb + 0.5f), clock_core_fallback() ? 1 : 0, (unsigned)clock_core_pulses());
    {   audio_underrun_t u; audio_underruns(&u);
        const size_t k = strlen(clk);
        snprintf(clk + k, sizeof(clk) - k, ",\"und\":{\"n\":%u,\"us\":%u,\"at\":%u,\"room\":%u,\"have\":%u,\"seg\":[%u,%u,%u,%u]}",
                 (unsigned)u.n, (unsigned)u.us, (unsigned)u.at_ms, (unsigned)u.room_us, (unsigned)u.have_us, (unsigned)u.seg[0], (unsigned)u.seg[1], (unsigned)u.seg[2], (unsigned)u.seg[3]); }

    // build compact JSON by hand to avoid cJSON overhead in hot path
    char buf[1100];
    int n = snprintf(buf, sizeof(buf),
        "{\"machine\":\"%s\",\"caps\":%u,\"recording\":%s,\"v0\":\"%s\",\"v1\":\"%s\","
        "\"cv\":[%u,%u,%u,%u,%u,%u,%u,%u],\"trig\":%u,"
        "\"vu\":[%u,%u,%u,%u],"
        "\"bl\":{\"m\":%d,\"e\":%d,\"st\":%d,\"bpm\":%.2f,\"cf\":%.2f,\"us\":%d},\"aus\":%u,\"auspk\":%u,"
        "\"ausgap\":%u,\"sav\":{\"us\":%u,\"n\":%u},\"fxpk\":%d%s%s%s}",
        m ? m->name : "",
        // what the active machine USES, so the page can drop the cards that
        // would sit there dead (machine.h MC_*). MC_SETUP is derived here
        // rather than declared: a Setup page IS the setup pointer.
        (unsigned)((m && m->ui ? m->ui->caps : 0u) |
                   (m && m->ui && m->ui->setup ? MC_SETUP : 0u)),
        rec ? "true" : "false",
        st.v0, st.v1,
        st.cv[0], st.cv[1], st.cv[2], st.cv[3],
        st.cv[4], st.cv[5], st.cv[6], st.cv[7],
        st.trig,
        st.vu[0], st.vu[1], st.vu[2], st.vu[3],
        bl.mode, beatlisten_effective_mode(), bl.state, (double)bl.bpm, (double)bl.conf, bl.cost_us,
        audio_proc_us(), audio_proc_peak_us(true), audio_loop_gap_us(true),
        sav_us, sav_n, fpk[AUDIO_FX_STAGES - 1], fxst, tun, clk);
    (void)n;
    send_json(req, buf);
    return ESP_OK;
}

// ─── PUT /drop_sample (existing upload, kept unchanged) ─────────────────────

static esp_err_t drop_sample_put_handler(httpd_req_t *req)
{
    int ret, remaining = req->content_len, total = 0;
    char *buf;
    size_t buf_len;
    FIL raw_file;
    UINT bw;
    ui_ev_ts_t ev;
    int file_len_d100 = req->content_len / 100;
    char file_name[64] = "";      // "/usr/<id>.RAW", id < SAMPLE_ID_LEN
    char file_name_jsn[64] = "";  // "/sdcard/usr/<id>.JSN"
    char up_id[SAMPLE_ID_LEN] = "";
    cJSON *val;
    cJSON *root = cJSON_CreateObject();

    buf_len = httpd_req_get_hdr_value_len(req, "Name") + 1;
    if (buf_len > 1) {
        buf = malloc(buf_len);
        if (buf && httpd_req_get_hdr_value_str(req, "Name", buf, buf_len) == ESP_OK) {
            cleanStringSpace(buf);
            if (strlen(buf) >= SAMPLE_ID_LEN) {   // the page caps names at 31; refuse, never truncate
                free(buf);
                cJSON_Delete(root);
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Name too long");
                return ESP_FAIL;
            }
            snprintf(file_name, sizeof(file_name), "%s.raw", buf);
            val = cJSON_CreateString(file_name);
            cJSON_AddItemToObject(root, "name", val);
            snprintf(file_name, sizeof(file_name), "%s", buf);
            val = cJSON_CreateString(file_name);
            cJSON_AddItemToObject(root, "id", val);
            snprintf(file_name, sizeof(file_name), "/usr/%s.RAW", buf);
            snprintf(file_name_jsn, sizeof(file_name_jsn), "/sdcard/usr/%s.JSN", buf);
            strlcpy(up_id, buf, sizeof(up_id));
        }
        free(buf);
    } else {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, 0);
        cJSON_Delete(root);
        return ESP_FAIL;
    }

    buf_len = httpd_req_get_hdr_value_len(req, "Description") + 1;
    if (buf_len > 1) {
        buf = malloc(buf_len);
        if (buf && httpd_req_get_hdr_value_str(req, "Description", buf, buf_len) == ESP_OK) { cleanString(buf); val = cJSON_CreateString(buf); cJSON_AddItemToObject(root, "description", val); }
        free(buf);
    } else { cJSON_AddStringToObject(root, "description", ""); }

    buf_len = httpd_req_get_hdr_value_len(req, "Tags") + 1;
    if (buf_len > 1) {
        buf = malloc(buf_len);
        if (buf && httpd_req_get_hdr_value_str(req, "Tags", buf, buf_len) == ESP_OK) { cleanString(buf); val = cJSON_CreateString(buf); cJSON_AddItemToObject(root, "tags_s", val); }
        free(buf);
    } else { cJSON_AddStringToObject(root, "tags_s", ""); }

    // one id, one file: an id already living in a machine folder (moved to
    // DRUMS/KEYS, or a card copy) would get a twin in usr/, and delete/rename
    // sweep every folder by id, so the twins went together (review #184). A
    // re-upload of a usr/ sample is fine — the importer replaces it (#137).
    {
        char rp[96];
        sd_lock_take();
        int have = sample_resolve(up_id, rp, sizeof(rp)) == 0;
        sd_lock_give();
        const char *rest = rp + strlen("/sdcard/usr/");
        if (have && strncmp(rp, "/sdcard/usr/", 12) == 0 && strchr(rest, '/')) {
            char msg[80];
            snprintf(msg, sizeof(msg), "Name already used in %.*s", (int)(strchr(rest, '/') - rest), rest);
            cJSON_Delete(root);
            httpd_resp_set_status(req, "409 Conflict");
            httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
            httpd_resp_sendstr(req, msg);
            return ESP_OK;
        }
    }

    // FS_LOCK makes this fail with FR_LOCKED if a voice is streaming the file —
    // refuse rather than truncate a sample that is currently playing
    sd_lock_take();
    FRESULT fr = f_open(&raw_file, file_name, FA_CREATE_ALWAYS | FA_WRITE);
    sd_lock_give();
    if (fr != FR_OK) {
        ESP_LOGE(TAG, "drop_sample: f_open %s failed (%d)", file_name, fr);
        cJSON_Delete(root);
        httpd_resp_send_err(req, fr == FR_LOCKED ? HTTPD_400_BAD_REQUEST : HTTPD_500_INTERNAL_SERVER_ERROR,
                            fr == FR_LOCKED ? "File in use" : "SD open failed");
        return ESP_FAIL;
    }

    buf = malloc(4096);
    if (!buf) {                              // internal RAM is thin while Radio plays (6.10)
        sd_lock_take(); f_close(&raw_file); f_unlink(file_name); sd_lock_give();
        cJSON_Delete(root);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        return ESP_FAIL;
    }
    remaining = req->content_len;

    int timeouts = 0;
    while (remaining > 0) {
        if ((ret = httpd_req_recv(req, buf, MIN(remaining, 4096))) <= 0) {
            // bounded timeout retries: a client that silently vanished used to
            // spin this loop forever, wedging the worker with the file open
            if (ret == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 4) continue;
            sd_lock_take();
            f_close(&raw_file); f_unlink(file_name);
            sd_lock_give();
            free(buf); cJSON_Delete(root);
            return ESP_FAIL;
        }
        timeouts = 0;
        total += ret; remaining -= ret;
        if (ret > 0) {
            sd_lock_take();
            FRESULT wr = f_write(&raw_file, buf, ret, &bw);
            sd_lock_give();
            if (wr != FR_OK || bw != (UINT)ret) {
                // card full / write error: this used to return 200 and start the
                // importer on a truncated take (code review 6.8)
                ESP_LOGE(TAG, "drop_sample: write failed (%d, %u/%d)", wr, (unsigned)bw, ret);
                sd_lock_take();
                f_close(&raw_file); f_unlink(file_name);
                sd_lock_give();
                free(buf); cJSON_Delete(root);
                ev.event = EV_DECODING_DONE;
                xQueueSend(ui_ev_queue, &ev, pdMS_TO_TICKS(100));
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "SD write failed");
                return ESP_FAIL;
            }
        }
        // progress is best-effort: never block the httpd worker on the UI queue
        // (the UI task can itself be waiting on httpd during a machine switch)
        ev.event = EV_DECODING_PROGRESS;
        ev.event_data = (void *)(total / (file_len_d100 ? file_len_d100 : 1));
        xQueueSend(ui_ev_queue, &ev, 0);
    }

    // frame-align by padding at the END — the old leading pad shifted every
    // non-4-multiple upload by 1-3 bytes, which was invisible for RAW audio
    // but corrupted byte-exact containers (bench: every MP3 upload arrived
    // with 0x00 bytes prepended and helix refused the stream)
    FRESULT tail_fr = FR_OK;
    if (req->content_len % 4 != 0) {
        int pad = 4 - (req->content_len % 4);
        const char zeros[3] = {0};
        sd_lock_take();
        tail_fr = f_write(&raw_file, zeros, pad, &bw);
        if (tail_fr == FR_OK && bw != (UINT)pad) tail_fr = FR_DISK_ERR;
        sd_lock_give();
    }

    cJSON_AddStringToObject(root, "username", "myself");
    cJSON_AddStringToObject(root, "url", "local");
    cJSON_AddStringToObject(root, "license", "own license");
    {
        char *js = cJSON_Print(root);        // was leaked on every upload
        if (js) { writeJSONFile(file_name_jsn, js); free(js); }
    }

    sd_lock_take();
    FRESULT close_fr = f_close(&raw_file);
    if (tail_fr != FR_OK || close_fr != FR_OK) { f_unlink(file_name); remove(file_name_jsn); }
    sd_lock_give();
    free(buf);
    cJSON_Delete(root);
    if (tail_fr != FR_OK || close_fr != FR_OK) {
        // the flush or directory update failed: the entry may say 0 bytes —
        // don't answer 200 and start the importer on it (review #138)
        ESP_LOGE(TAG, "drop_sample: finish failed (pad %d, close %d)", tail_fr, close_fr);
        ev.event = EV_DECODING_DONE;
        xQueueSend(ui_ev_queue, &ev, pdMS_TO_TICKS(100));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "SD write failed");
        return ESP_FAIL;
    }

    // the upload IS the sample now: a usr/ WAV/AIF twin of the same id would
    // sit orphaned behind it (a native RAW never reaches imp_publish's replace,
    // and the Upload tab sends native RAW), so drop the twin here (G4-6)
    {
        static const char *const ext[] = { "WAV", "AIF", "AIFF" };
        char tw[96];
        sd_lock_take();
        for (int k = 0; k < 3; k++) {
            snprintf(tw, sizeof(tw), "/sdcard/usr/%s.%s", up_id, ext[k]);
            struct stat tst;
            if (stat(tw, &tst) == 0 && remove(tw) != 0)
                ESP_LOGW(TAG, "drop_sample: could not remove twin %s (in use?)", tw);
        }
        sd_lock_give();
    }

    // convert-on-import: the upload landed verbatim as <name>.RAW — kick the
    // background importer to sniff and convert it. NOT done inline: helix +
    // the resampler need a ~20 KB stack and seconds of runtime; the httpd
    // worker has neither (the import task owns both). Native uploads pass
    // the scan untouched.
    samp_import_start();

    httpd_resp_send(req, NULL, 0);
    ev.event = EV_DECODING_DONE;
    xQueueSend(ui_ev_queue, &ev, pdMS_TO_TICKS(500));
    return ESP_OK;
}

// ─── GET /sysinfo ─────────────────────────────────────────────────────────────
// Device IP + SD free/total bytes. Fetched on-demand by the web page (not the
// hot /status poll), so the one-off f_getfree FAT scan is fine.

static esp_err_t sysinfo_get_handler(httpd_req_t *req)
{
    char ip[20] = {0};
    wifiGetIPString(ip, sizeof(ip));

    uint64_t freeb = 0, totb = 0;
    FATFS *fs = NULL;
    DWORD fre_clust = 0;
    sd_lock_take();
    if (f_getfree("0:", &fre_clust, &fs) == FR_OK && fs) {
        uint64_t bytes_per_clust = (uint64_t)fs->csize * 512; // SD sectors are 512B
        totb  = (uint64_t)(fs->n_fatent - 2) * bytes_per_clust;
        freeb = (uint64_t)fre_clust * bytes_per_clust;
    }
    sd_lock_give();

    // registry names for the Remote tab (Stub stays hidden here too)
    char machines[192] = "";
    int mp = 0;
    for (int i = 0; machine_registry[i] != NULL; i++) {
        if (strcmp(machine_registry[i]->name, "Stub") == 0) continue;
        mp += snprintf(machines + mp, sizeof(machines) - mp, "%s\"%s\"",
                       mp ? "," : "", machine_registry[i]->name);
        if (mp >= (int)sizeof(machines) - 1) break;
    }

    // device clock (SNTP, UTC) + the display timezone shift from settings —
    // servers-facing features (radio, certs) will lean on this being right
    int tzs = 0;
    {
        cJSON *root = readJSONFileAsCJSON("/sdcard/CONFIG.JSN");
        cJSON *st = root ? cJSON_GetObjectItemCaseSensitive(root, "settings") : NULL;
        cJSON *tj = st ? cJSON_GetObjectItemCaseSensitive(st, "tz_shift") : NULL;
        if (tj && cJSON_IsNumber(tj)) tzs = tj->valueint;
        if (root) cJSON_Delete(root);
    }

    // RAM report (on-demand only — never the hot /status poll). "big" is the
    // largest single block, which is what actually decides whether a slab-sized
    // alloc (tape banks, reverb/delay slabs) succeeds or silently fail-softs.
    unsigned pfree = (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    unsigned pbig  = (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
    unsigned ptot  = (unsigned)heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    unsigned ifree = (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    unsigned ibig  = (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);

    // WHY THE MODULE LAST RESET, and how long it has been up. Without this a
    // crash-and-reboot is INVISIBLE from the network: the device answers again a
    // few seconds later looking perfectly healthy, and whatever operation killed
    // it just appears to have quietly done nothing. That is exactly how the
    // Freesound download hid for so long (2026-07-28) — it panics mid-download,
    // and /fs/state comes back "idle" with an empty error because the machine
    // simply started over.
    const char *rr;
    switch (esp_reset_reason()) {
        case ESP_RST_POWERON:  rr = "poweron";  break;
        case ESP_RST_SW:       rr = "sw";       break;   // esp_restart (our /reboot, OTA)
        case ESP_RST_PANIC:    rr = "PANIC";    break;   // crash: load/store fault, assert, abort
        case ESP_RST_INT_WDT:  rr = "INT_WDT";  break;
        case ESP_RST_TASK_WDT: rr = "TASK_WDT"; break;   // a task hogged the CPU
        case ESP_RST_WDT:      rr = "WDT";      break;
        case ESP_RST_BROWNOUT: rr = "BROWNOUT"; break;   // power, not software
        case ESP_RST_DEEPSLEEP:rr = "deepsleep";break;
        case ESP_RST_EXT:      rr = "ext";      break;
        default:               rr = "unknown";  break;
    }
    unsigned uptime_s = (unsigned)(esp_timer_get_time() / 1000000ULL);

    // display redraw timing (ui.c): ev = last user-driven draw (a machine
    // switch is a full repaint), tick = last/worst timer-tick repaint, avg over
    // all events, wev = event id of the worst. ?tftclear=1 resets the counters.
    {
        char q[4];
        if (get_query_param(req, "tftclear", q, sizeof(q)) && atoi(q)) ui_tft_stats_clear();
    }

    esp_chip_info_t chip; esp_chip_info(&chip);
    char buf[1024];
    snprintf(buf, sizeof(buf),
             "{\"ip\":\"%s\",\"free\":%llu,\"total\":%llu,\"remote\":%d,\"weblock\":%d,"
             "\"version\":\"%s\",\"blisten\":%d,\"blout\":%d,"
             "\"psram\":{\"free\":%u,\"big\":%u,\"total\":%u},"
             "\"iram\":{\"free\":%u,\"big\":%u},"
             "\"uptime\":%u,\"astk\":%u,\"reset\":\"%s\",\"chip\":{\"rev\":%d,\"min\":%d},"
             "\"tft\":{\"clk\":%u,\"shadow\":%d,\"gramrd\":%d,\"ev\":%u,\"worst\":%u,\"wev\":%d,"
             "\"tick\":%u,\"tickw\":%u,\"avg\":%u,\"n\":%u,\"vfy\":[%u,%u]},"
             "\"time\":%ld,\"tz\":%d,\"machines\":[%s]}",
             ip, (unsigned long long)freeb, (unsigned long long)totb,
             s_remote_on ? 1 : 0, rest_weblock_active() ? 1 : 0,
             STRAMPLER_FW_VERSION, beatlisten_get_mode(), beatlisten_get_out(),
             pfree, pbig, ptot, ifree, ibig,
             uptime_s, audio_task_stack_free(), rr, (int)chip.revision, CONFIG_ESP32_REV_MIN,   // min = the oldest chip this IMAGE boots on
             (unsigned)(spi_lobo_get_speed(disp_spi) / 1000000u), tft_shadow ? 1 : 0, s_gram_rd,
             (unsigned)ui_tft_stat(0), (unsigned)ui_tft_stat(1), (int)ui_tft_stat(6),
             (unsigned)ui_tft_stat(2), (unsigned)ui_tft_stat(3), (unsigned)ui_tft_stat(5), (unsigned)ui_tft_stat(4),
             (unsigned)disp_vfy_n, (unsigned)disp_vfy_bad,
             (long)time(NULL), tzs, machines);
    send_json(req, buf);
    return ESP_OK;
}

// ─── PUT /bootlogo ────────────────────────────────────────────────────────────
// Accepts a bootlogo.bmp and writes it to the SD root (read at every boot by
// ui.c). The browser converts any image to the exact legacy format first;
// here we just enforce it: 320x240, 24-bit, classic 54-byte header, exact
// size — the boot-time BMP loader silently shows nothing for anything else.

#define BOOTLOGO_SIZE 230454

static esp_err_t bootlogo_put_handler(httpd_req_t *req)
{
    if (req->content_len != BOOTLOGO_SIZE) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Not a 320x240x24 bootlogo BMP");
        return ESP_FAIL;
    }
    char *buf = malloc(4096);
    if (!buf) { httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM"); return ESP_FAIL; }

    sd_lock_take();
    FILE *f = fopen("/sdcard/bootlogo.bmp", "wb");
    sd_lock_give();
    if (!f) { free(buf); httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "SD open failed"); return ESP_FAIL; }

    int remaining = req->content_len, total = 0;
    bool ok = true;
    while (remaining > 0) {
        int r = recv_bounded(req, buf, remaining > 4096 ? 4096 : remaining);
        if (r <= 0) { ok = false; break; }
        if (total == 0) {
            // header sanity: 'BM', pixel offset 54, 320x240, 24 bpp, uncompressed
            if (r < 34 || buf[0] != 'B' || buf[1] != 'M' ||
                *(uint32_t *)(buf + 10) != 54 ||
                *(int32_t *)(buf + 18) != 320 || *(int32_t *)(buf + 22) != 240 ||
                *(uint16_t *)(buf + 28) != 24 || *(uint32_t *)(buf + 30) != 0) {
                ok = false;
                break;
            }
        }
        sd_lock_take();
        size_t w = fwrite(buf, 1, r, f);
        sd_lock_give();
        if ((int)w != r) { ok = false; break; }
        total += r;
        remaining -= r;
    }
    sd_lock_take();
    fclose(f);
    if (!ok) remove("/sdcard/bootlogo.bmp");   // don't leave a broken logo behind
    sd_lock_give();
    free(buf);

    if (!ok) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid bootlogo upload");
        return ESP_FAIL;
    }
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

// DELETE /bootlogo: put the logo aside (bootlogo.bmp -> bootlogo.off) so the next
// boot shows the text boot screen. DELETE /bootlogo?restore=1 brings it back.
// Nothing is deleted except an older bootlogo.off that the rename would land on.
static esp_err_t bootlogo_delete_handler(httpd_req_t *req)
{
    char v[4];
    bool restore = get_query_param(req, "restore", v, sizeof(v));
    const char *from = restore ? "/sdcard/bootlogo.off" : "/sdcard/bootlogo.bmp";
    const char *to   = restore ? "/sdcard/bootlogo.bmp" : "/sdcard/bootlogo.off";
    struct stat st;
    sd_lock_take();
    bool ok = stat(from, &st) == 0;
    if (ok) { remove(to); ok = rename(from, to) == 0; }
    sd_lock_give();
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    if (!ok) { httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "No logo to move"); return ESP_FAIL; }
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

// ─── teleremote: /remote/* ────────────────────────────────────────────────────
// Always-on core endpoints (gated by the System→Settings→Remote toggle):
// encoder events into the UI queue, soft trigger pulses into the audio task,
// and machine switching via the UI task (same path as a front-panel switch).

static esp_err_t remote_gate(httpd_req_t *req)
{
    if (s_remote_on) return ESP_OK;
    httpd_resp_set_status(req, "403 Forbidden");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_sendstr(req, "{\"error\":\"remote disabled on device\"}");
    return ESP_FAIL;
}

// ---- /remote/setup: the active machine's Setup page, mirrored row for row.
// GET -> {"title","aff","pos","rows":[{"l","k","v"}]} (menu component builds
// it from the machine's own setup table, so labels/order/values match the
// TFT). POST ?i=<row>&dir=<-1|1>[&n=<count>] steps that row on the UI task,
// exactly like a press (TOGGLE) or a turn in edit mode (RANGE).
extern int setup_menu_remote_json(char *out, size_t n);   // menu; no REQUIRES edge (would cycle)
static esp_err_t remote_setup_get_handler(httpd_req_t *req)
{
    char *b = malloc(4096);
    if (!b) { httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM"); return ESP_FAIL; }
    setup_menu_remote_json(b, 4096);
    esp_err_t r = send_json(req, b);
    free(b);
    return r;
}
static esp_err_t remote_setup_post_handler(httpd_req_t *req)
{
    if (remote_gate(req) != ESP_OK) return ESP_OK;
    char q[12];
    if (!get_query_param(req, "i", q, sizeof(q))) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing i"); return ESP_FAIL; }
    int *a = malloc(3 * sizeof(int));
    if (!a) { httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM"); return ESP_FAIL; }
    a[0] = atoi(q);
    a[1] = get_query_param(req, "dir", q, sizeof(q)) ? atoi(q) : 1;
    a[2] = get_query_param(req, "n", q, sizeof(q)) ? atoi(q) : 1;
    ui_ev_ts_t uev = { .event = EV_REMOTE_SETUP, .event_data = a };
    if (xQueueSend(ui_ev_queue, &uev, 0) != pdTRUE) { free(a); httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "busy"); return ESP_FAIL; }
    send_json(req, "{\"ok\":true}");
    return ESP_OK;
}

static esp_err_t remote_event_handler(httpd_req_t *req)
{
    if (remote_gate(req) != ESP_OK) return ESP_OK;
    char evs[12];
    if (!get_query_param(req, "ev", evs, sizeof(evs))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing ev");
        return ESP_FAIL;
    }
    int ev;
    if      (strcmp(evs, "fwd")   == 0) ev = EV_FWD;
    else if (strcmp(evs, "bwd")   == 0) ev = EV_BWD;
    else if (strcmp(evs, "press") == 0) ev = EV_SHORT_PRESS;
    else if (strcmp(evs, "long")  == 0) ev = EV_LONG_PRESS;
    else if (strcmp(evs, "enter") == 0) ev = EV_ENTERED_MENU;   // full page repaint (bench: redraw load while audio plays)
    else {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad ev");
        return ESP_FAIL;
    }
    ui_ev_ts_t uev = { .event = ev, .event_data = NULL };
    xQueueSend(ui_ev_queue, &uev, 0);
    send_json(req, "{\"ok\":true}");
    return ESP_OK;
}

static esp_err_t remote_trig_handler(httpd_req_t *req)
{
    if (remote_gate(req) != ESP_OK) return ESP_OK;
    char ts[8], ms_s[8];
    if (!get_query_param(req, "t", ts, sizeof(ts)) || (ts[0] != '1' && ts[0] != '2') || ts[1]) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "t must be 1 or 2");
        return ESP_FAIL;
    }
    int ms = 40;
    if (get_query_param(req, "ms", ms_s, sizeof(ms_s))) ms = atoi(ms_s);
    if (ms < 5) ms = 5;
    // 60 s, not 2 s. Sustaining a note used to need a POST every ~1.9 s, and
    // since ~28% of HTTP requests glitch the audio (see i2s_per.c) that made the
    // bench rig's own traffic the dominant source of the events it was trying to
    // measure — a dry capture's entire event rate was the gate refreshes. One
    // post per capture instead of sixteen removes almost all of that floor.
    // Safe to overshoot: a later trig sets an ABSOLUTE deadline, so a short
    // pulse cancels a long one rather than queueing behind it.
    if (ms > 60000) ms = 60000;
    audio_remote_trig(ts[0] - '1', ms);
    // echo the ms actually used: a stale flash is otherwise indistinguishable
    // from a cap somewhere else, and that cost half an hour
    uint32_t dnow = 0, duntil = 0, dhz = 0;
    audio_remote_trig_debug(ts[0] - '1', &dnow, &duntil, &dhz);
    char resp[128];
    snprintf(resp, sizeof(resp),
             "{\"ok\":true,\"ms\":%d,\"now\":%u,\"until\":%u,\"hz\":%u}",
             ms, dnow, duntil, dhz);
    send_json(req, resp);
    return ESP_OK;
}

// POST /remote/cv?ch=1..8&v=0..4095[&ms=..] — the knob mirror of /remote/trig:
// while fresh, the value substitutes for the ADC in the audio task, then decays
// back to the physical knob. This is what makes the web page an instrument.
static esp_err_t remote_cv_handler(httpd_req_t *req)
{
    if (remote_gate(req) != ESP_OK) return ESP_OK;
    char chs[8], vs[8], ms_s[8];
    if (!get_query_param(req, "ch", chs, sizeof(chs))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "ch must be 1..8");
        return ESP_FAIL;
    }
    int ch = atoi(chs);
    if (ch < 1 || ch > 8) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "ch must be 1..8");
        return ESP_FAIL;
    }
    if (!get_query_param(req, "v", vs, sizeof(vs))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "v must be 0..4095");
        return ESP_FAIL;
    }
    int v = atoi(vs);
    if (v < 0 || v > 4095) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "v must be 0..4095");
        return ESP_FAIL;
    }
    int ms = 250;                       // a dragging web knob re-posts well within this
    if (get_query_param(req, "ms", ms_s, sizeof(ms_s))) ms = atoi(ms_s);
    if (ms < 20) ms = 20;
    if (ms > 5000) ms = 5000;
    audio_remote_cv(ch - 1, v, ms);
    send_json(req, "{\"ok\":true}");
    return ESP_OK;
}

// POST /blisten?mode=0..6 (5/6 = a sync signal on the left / right line input; picking one makes AUDIO the clock source) | ?out=0..2 | ?relock=1 — remote control of the
// beat listener (mode/clock-out persist into CONFIG.JSN settings like the
// System menu does; relock is momentary). Any combination of params works.
static esp_err_t blisten_post_handler(httpd_req_t *req)
{
    char v[8];
    bool did = false, persist = false;
    if (get_query_param(req, "mode", v, sizeof(v))) {
        int m = atoi(v);
        if (m < 0 || m >= BL_NMODES) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "mode 0..4");
            return ESP_FAIL;
        }
        if ((BL_IS_SYNC(m) || m == BL_AUTO) && m != beatlisten_get_mode()) clock_core_set_src(CLK_SRC_AUDIO);   // one step, not two
        beatlisten_set_mode(m);
        did = persist = true;
    }
    if (get_query_param(req, "out", v, sizeof(v))) {
        int o = atoi(v);
        if (o < 0 || o > 2) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "out 0..2");
            return ESP_FAIL;
        }
        beatlisten_set_out(o);
        did = persist = true;
    }
    if (get_query_param(req, "relock", v, sizeof(v)) && v[0] == '1') {
        beatlisten_relock();
        did = true;
    }
    if (!did) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "need mode/out/relock");
        return ESP_FAIL;
    }
    if (persist) {
        config_lock();
        cJSON *root = readJSONFileAsCJSON("/sdcard/CONFIG.JSN");
        cJSON *settings = root ? cJSON_GetObjectItemCaseSensitive(root, "settings") : NULL;
        if (settings) {
            cJSON_DeleteItemFromObjectCaseSensitive(settings, "blisten");
            cJSON_AddNumberToObject(settings, "blisten", beatlisten_get_mode());
            cJSON_DeleteItemFromObjectCaseSensitive(settings, "clk_src");
            cJSON_AddNumberToObject(settings, "clk_src", clock_core_src());
            cJSON_DeleteItemFromObjectCaseSensitive(settings, "blisten_out");
            cJSON_AddNumberToObject(settings, "blisten_out", beatlisten_get_out());
            char *s = cJSON_Print(root);
            if (s) { writeJSONFile("/sdcard/CONFIG.JSN", s); free(s); }
        }
        if (root) cJSON_Delete(root);
        config_unlock();
    }
    send_json(req, "{\"ok\":true}");
    return ESP_OK;
}

// GET = the active machine's full settings (same JSON as its autosave state);
// POST = apply edited settings via preset_load on the UI task + autosave
// the active machine's state + its input map, as GET /remote/params returns it.
// Runs on the UI task through ui_call_sync (preset_save read machine state on
// the httpd task while the UI task loaded or switched under it — the Keys
// partial zone list was one case of the class); on httpd only as a fallback.
static void *params_build(void)
{
    const machine_t *m = machine_active();
    if (!m || !m->preset_save) return NULL;
    cJSON *o = m->preset_save();
    if (o) {   // input map: fixed jobs + editable picks (see machine.h)
        machine_input_t in[MACHINE_INPUTS_MAX];
        int n = m->inputs ? m->inputs(in, MACHINE_INPUTS_MAX) : 0;
        // the CORE clock is one entry on EVERY machine's map: a global pick
        // (MI_GLOBAL) the page writes through POST /settings, never the preset
        if (n < MACHINE_INPUTS_MAX)
            in[n++] = mi_pick("Clock", "clk_src", clock_core_src(), 3,
                              MI_CV | MI_TR | MI_CLK | MI_GLOBAL);
        cJSON *a = cJSON_AddArrayToObject(o, "imap");
        for (int i = 0; i < n; i++) {
            cJSON *e = cJSON_CreateObject();
            cJSON_AddStringToObject(e, "l", in[i].label);
            cJSON_AddNumberToObject(e, "s", in[i].src);
            if (in[i].key) {
                cJSON_AddStringToObject(e, "k", in[i].key);
                cJSON_AddNumberToObject(e, "d", in[i].def);
                cJSON_AddNumberToObject(e, "o", in[i].opts);
            }
            cJSON_AddItemToArray(a, e);
        }
    }
    return o;
}

static void params_free(void *p) { cJSON_Delete((cJSON *)p); }

static esp_err_t remote_params_get_handler(httpd_req_t *req)
{
    if (remote_gate(req) != ESP_OK) return ESP_OK;
    bool ran;
    cJSON *o = ui_call_sync(params_build, params_free, 1500, &ran);
    if (!ran) o = params_build();   // UI task busy (a long load): answer as before
    char *s = o ? cJSON_PrintUnformatted(o) : NULL;
    cJSON_Delete(o);
    if (s) { send_json(req, s); free(s); } else send_json(req, "{}");
    return ESP_OK;
}

static esp_err_t remote_params_post_handler(httpd_req_t *req)
{
    if (remote_gate(req) != ESP_OK) return ESP_OK;
    int total = req->content_len;
    if (total < 2 || total > 8192) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad body"); return ESP_FAIL; }
    char *body = malloc(total + 1);
    if (!body) { httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM"); return ESP_FAIL; }
    int received = 0;
    while (received < total) {
        int r = recv_bounded(req, body + received, total - received);
        if (r <= 0) { free(body); httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Recv failed"); return ESP_FAIL; }
        received += r;
    }
    body[total] = 0;

    cJSON *chk = cJSON_Parse(body);      // reject garbage before queueing
    if (!chk) { free(body); httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad JSON"); return ESP_FAIL; }
    cJSON_Delete(chk);

    ui_ev_ts_t uev = { .event = EV_REMOTE_PRESET, .event_data = body };
    if (xQueueSend(ui_ev_queue, &uev, 0) != pdTRUE) {
        free(body);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Queue full");
        return ESP_FAIL;
    }
    send_json(req, "{\"ok\":true}");
    return ESP_OK;
}

// POST /espnow?hz=N — ESP-NOW COEXISTENCE SPIKE (see wifi/espnow_probe.c).
// Measurement scaffolding for the ad-hoc unit-to-unit plan, not a feature: it
// broadcasts N packets/s so the analog output can be measured with the radio busy
// and idle. hz=0 stops. GET reports what it has sent.
static esp_err_t espnow_post_handler(httpd_req_t *req)
{
    if (remote_gate(req) != ESP_OK) return ESP_OK;
    char hs[8];
    int hz = 0;
    if (get_query_param(req, "hz", hs, sizeof(hs))) hz = atoi(hs);
    if (wifiEspnowSetHz(hz) != 0) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "esp-now init failed");
        return ESP_FAIL;
    }
    if (hz == 0) wifiEspnowResetStats();
    char resp[96];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"hz\":%d}", hz);
    send_json(req, resp);
    return ESP_OK;
}

static esp_err_t espnow_get_handler(httpd_req_t *req)
{
    int hz = 0; unsigned sent = 0, failed = 0;
    wifiEspnowStats(&hz, &sent, &failed);
    char resp[128];
    snprintf(resp, sizeof(resp), "{\"hz\":%d,\"sent\":%u,\"failed\":%u}", hz, sent, failed);
    send_json(req, resp);
    return ESP_OK;
}

static esp_err_t remote_machine_handler(httpd_req_t *req)
{
    if (remote_gate(req) != ESP_OK) return ESP_OK;
    char name[16];
    if (!get_query_param(req, "name", name, sizeof(name)) || !name[0]) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing name");
        return ESP_FAIL;
    }
    if (!machine_by_name(name) || strcmp(name, "Stub") == 0) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "No such machine");
        return ESP_FAIL;
    }
    // switch on the UI task so autosave/activate/rebind matches the front panel
    ui_ev_ts_t uev = { .event = EV_REMOTE_MACHINE, .event_data = strdup(name) };
    if (!uev.event_data || xQueueSend(ui_ev_queue, &uev, 0) != pdTRUE) {
        free(uev.event_data);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Queue full");
        return ESP_FAIL;
    }
    send_json(req, "{\"ok\":true}");
    return ESP_OK;
}

// ─── machine-contributed endpoints ───────────────────────────────────────────
// The active machine may publish extra URIs (machine_ui_t.web_uris); they are
// registered on activate and dropped on deactivate. We remember what we
// registered so a machine switch swaps them cleanly, and the last-seen machine
// so URIs registered before WiFi/httpd came up are applied when it does.

#define MAX_MACHINE_URIS 8
static const httpd_uri_t *machine_uris[MAX_MACHINE_URIS];
static httpd_uri_t machine_gated[MAX_MACHINE_URIS];   // the registered copies (web lock)
static int n_machine_uris = 0;
static const machine_t *web_machine = NULL;

// Swap the URI set for `web_machine`. MUST run on the httpd task, or before the
// server serves anything: IDF 4.3's httpd frees an entry on unregister with no
// lock against its own task matching a request against the same table.
static void machine_web_apply_now(void)
{
    const machine_t *m = web_machine;
    for (int i = 0; i < n_machine_uris; i++)
        httpd_unregister_uri_handler(server, machine_uris[i]->uri, machine_uris[i]->method);
    n_machine_uris = 0;
    if (!m || !m->ui || !m->ui->web_uris) return;
    const httpd_uri_t *u = (const httpd_uri_t *)m->ui->web_uris;
    for (int i = 0; i < m->ui->n_web_uris && n_machine_uris < MAX_MACHINE_URIS; i++)
        if (register_gated(&machine_gated[n_machine_uris], &u[i]) == ESP_OK)
            machine_uris[n_machine_uris++] = &u[i];
    if (n_machine_uris)
        ESP_LOGI(TAG, "%s: %d machine URIs registered", m->name, n_machine_uris);
}

// Generations, not a semaphore: a swap that timed out still runs later, and its
// completion must not be mistaken for the next one's. The work always applies
// the LATEST web_machine, so a late run is harmless.
static volatile uint32_t s_web_req = 0, s_web_done = 0;

static void machine_web_apply_work(void *arg)
{
    uint32_t g = s_web_req;
    machine_web_apply_now();
    s_web_done = g;
}

// machine_activate's callback (UI task). Called with NULL before the old
// machine's stop() and with the new machine after its start(). Queued onto the
// httpd task and WAITED for, which also lets a machine handler already in
// flight finish before stop() frees the state it reads (code review 6.11).
static void machine_web_apply(const machine_t *m)
{
    web_machine = m;
    if (!server) return;
    uint32_t g = ++s_web_req;
    if (httpd_queue_work(server, machine_web_apply_work, NULL) != ESP_OK) {
        ESP_LOGE(TAG, "URI swap: httpd_queue_work failed");
        return;
    }
    for (int t = 0; s_web_done < g; t += 10) {
        if (t >= 10000) { ESP_LOGE(TAG, "URI swap: httpd busy for 10 s, not waiting"); return; }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

// ─── tracker module files (usr/TRACKER) ─────────────────────────────────────────
// Upload / list / download / delete for tracker modules. These live in the
// CORE (not the Tracker machine) so they work regardless of the active machine
// — a module is just a file. Path mirrors tracker_priv.h's TRK_DIR_* (the
// on-device Module browser reads the same folder).
#ifndef MIN
#define MIN(a,b) ((a)<(b)?(a):(b))
#endif
#define MOD_DIR_VFS  "/sdcard/usr/TRACKER"    // was usr/MODS (see tracker_priv.h)
#define MOD_DIR_FAT  "/usr/TRACKER"
#define MOD_TMP      "/usr/TRACKER/UPLOAD.TMP"   // atomic-upload scratch (8.3-safe)
#define MOD_MAX_FILE (2 * 1024 * 1024)

static const char *const MOD_UP_EXTS[] = {
    "MOD","XM","IT","S3M","669","MTM","OKT","ULT","FAR","MED","DBM","AMF",
    "PTM","STM","DMF","GDM","IMF","LIQ","MDL","PT3","OXM","DIGI","EMOD",
};
static bool mod_ext_ok(const char *e){
    for (int i = 0; i < (int)(sizeof(MOD_UP_EXTS)/sizeof(MOD_UP_EXTS[0])); i++)
        if (strcasecmp(e, MOD_UP_EXTS[i]) == 0) return true;
    return false;
}
// reject path traversal / subdirs in a query-supplied filename
static bool mod_name_safe(const char *n){
    if (!n[0]) return false;
    for (const char *p = n; *p; p++) if (*p == '/' || *p == '\\') return false;
    return strstr(n, "..") == NULL;
}

// PUT /trk/upload — headers Name + Ext; body = raw bytes, stored verbatim (no
// conversion) to usr/TRACKER/<NAME>.<EXT>. Long filenames are on: a name is
// refused, never cut — the old 8.3 clamp made AMBIENT_PART1.xm and
// AMBIENT_PART2.xm the same AMBIENT_.XM, the second overwriting the first (#182).
static esp_err_t mod_upload_handler(httpd_req_t *req)
{
    char name[SAMPLE_ID_LEN + 8] = "", ext[8] = "";
    size_t nl = httpd_req_get_hdr_value_len(req, "Name") + 1;
    if (nl > 1) {
        char *b = malloc(nl);
        if (b && httpd_req_get_hdr_value_str(req, "Name", b, nl) == ESP_OK) {
            cleanStringSpace(b);
            strlcpy(name, b, sizeof(name));
        }
        free(b);
    }
    size_t el = httpd_req_get_hdr_value_len(req, "Ext") + 1;
    if (el > 1) {
        char *b = malloc(el);
        if (b && httpd_req_get_hdr_value_str(req, "Ext", b, el) == ESP_OK) strlcpy(ext, b, sizeof(ext));
        free(b);
    }
    if (!name[0] || !mod_ext_ok(ext)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad name/ext"); return ESP_FAIL;
    }
    // /trk/list and /trk/get handle filenames under 32 chars
    if (strlen(name) + 1 + strlen(ext) >= SAMPLE_ID_LEN) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Name too long"); return ESP_FAIL;
    }
    if (req->content_len == 0 || req->content_len > MOD_MAX_FILE) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Module too big or empty"); return ESP_FAIL;
    }

    char up[8]; strlcpy(up, ext, sizeof(up));
    for (char *p = up; *p; p++) *p = toupper((unsigned char)*p);
    char path[80];
    snprintf(path, sizeof(path), MOD_DIR_FAT "/%s.%s", name, up);

    // ATOMIC WRITE: stream to a temp file, rename to the real name only after
    // the full body arrives. A partial/interrupted upload leaves only MOD_TMP
    // (which no machine loads), so the tracker never sees a truncated module —
    // truncated modules can crash libxmp. (8.3-safe fixed temp; uploads are
    // serialized by the single-threaded httpd so there's no collision.)
    FIL f;
    sd_lock_take();
    f_mkdir(MOD_DIR_FAT);                    // ensure the folder exists (ok if present)
    FRESULT fr = f_open(&f, MOD_TMP, FA_CREATE_ALWAYS | FA_WRITE);
    sd_lock_give();
    if (fr != FR_OK) {
        ESP_LOGE(TAG, "module f_open %s failed (%d)", MOD_TMP, fr);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "SD open failed"); return ESP_FAIL;
    }

    char *buf = malloc(4096);
    if (!buf) {                              // internal RAM is thin while Radio plays (6.10)
        sd_lock_take(); f_close(&f); f_unlink(MOD_TMP); sd_lock_give();
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM"); return ESP_FAIL;
    }
    int remaining = req->content_len, ret; UINT bw;
    while (remaining > 0) {
        if ((ret = recv_bounded(req, buf, MIN(remaining, 4096))) <= 0) {
            sd_lock_take(); f_close(&f); f_unlink(MOD_TMP); sd_lock_give();
            free(buf); return ESP_FAIL;      // drop the partial temp
        }
        remaining -= ret;
        sd_lock_take();
        FRESULT wr = f_write(&f, buf, ret, &bw);
        sd_lock_give();
        if (wr != FR_OK || bw != (UINT)ret) {   // card full / write error: never publish a short module
            ESP_LOGE(TAG, "module write failed (%d, %u/%d)", wr, (unsigned)bw, ret);
            sd_lock_take(); f_close(&f); f_unlink(MOD_TMP); sd_lock_give();
            free(buf);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "SD write failed"); return ESP_FAIL;
        }
    }
    sd_lock_take();
    FRESULT cr = f_close(&f);
    FRESULT rr = cr;
    if (cr == FR_OK) {                       // a failed flush must not replace a good module
        f_unlink(path);                      // replace any existing same-named module
        rr = f_rename(MOD_TMP, path);        // publish atomically
    }
    if (rr != FR_OK) f_unlink(MOD_TMP);
    sd_lock_give();
    free(buf);
    if (rr != FR_OK) {
        ESP_LOGE(TAG, "module rename %s -> %s failed (%d)", MOD_TMP, path, rr);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "SD rename failed"); return ESP_FAIL;
    }
    ESP_LOGI(TAG, "module upload %s (%d bytes)", path, (int)req->content_len);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

// PUT /drop_ot — header Name = sample basename; body = an Octatrack .ot
// slice sidecar (832 bytes), stored VERBATIM as usr/<NAME>.OT. The slicer
// auto-applies it the next time that sample loads. Bounded timeout retries
// and atomic temp+rename like the module upload.
#define OT_TMP "/usr/OT_UP.TMP"
static esp_err_t drop_ot_put_handler(httpd_req_t *req)
{
    char name[SAMPLE_ID_LEN] = "";   // matches sample-id length (usr/<name>.RAW pairing)
    size_t nl = httpd_req_get_hdr_value_len(req, "Name") + 1;
    if (nl > 1) {
        char *b = malloc(nl);
        if (b && httpd_req_get_hdr_value_str(req, "Name", b, nl) == ESP_OK) {
            cleanStringSpace(b);
            // a truncated name would never pair with its sample: refuse it
            if (strlen(b) < sizeof(name)) strlcpy(name, b, sizeof(name));
        }
        free(b);
    }
    if (!name[0] || !mod_name_safe(name)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad name"); return ESP_FAIL;
    }
    if (req->content_len != 832) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, ".ot must be 832 bytes"); return ESP_FAIL;
    }

    char path[48];
    snprintf(path, sizeof(path), "/usr/%s.OT", name);
    FIL f;
    sd_lock_take();
    FRESULT fr = f_open(&f, OT_TMP, FA_CREATE_ALWAYS | FA_WRITE);
    sd_lock_give();
    if (fr != FR_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "SD open failed"); return ESP_FAIL;
    }
    char buf[832];
    int remaining = req->content_len, ret, timeouts = 0; UINT bw;
    while (remaining > 0) {
        if ((ret = httpd_req_recv(req, buf, MIN(remaining, (int)sizeof(buf)))) <= 0) {
            if (ret == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 4) continue;
            sd_lock_take(); f_close(&f); f_unlink(OT_TMP); sd_lock_give();
            return ESP_FAIL;
        }
        timeouts = 0;
        remaining -= ret;
        sd_lock_take();
        FRESULT wr = f_write(&f, buf, ret, &bw);
        sd_lock_give();
        if (wr != FR_OK || bw != (UINT)ret) {   // as mod_upload: never replace the old map with a short one (#38)
            ESP_LOGE(TAG, "ot write failed (%d, %u/%d)", wr, (unsigned)bw, ret);
            sd_lock_take(); f_close(&f); f_unlink(OT_TMP); sd_lock_give();
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "SD write failed"); return ESP_FAIL;
        }
    }
    sd_lock_take();
    FRESULT rr = f_close(&f);
    if (rr == FR_OK) {
        f_unlink(path);
        rr = f_rename(OT_TMP, path);
    }
    if (rr != FR_OK) f_unlink(OT_TMP);
    sd_lock_give();
    if (rr != FR_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "SD write failed"); return ESP_FAIL;
    }
    ESP_LOGI(TAG, "ot upload %s", path);
    // a sample with a slice map belongs in usr/SLICES (Arlo) — sweep every
    // piece there now that the .OT exists (no-op if it already lives there)
    files_move_pieces(name, 3 /* SLICES, mv_dirs[] */);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

// GET /trk/list — JSON {"modules":[{"name","size"}...]} from usr/TRACKER
static esp_err_t mod_list_handler(httpd_req_t *req)
{
    char *out = malloc(4096);
    if (!out) { httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM"); return ESP_FAIL; }
    int len = snprintf(out, 4096, "{\"modules\":[");
    sd_lock_take();
    DIR *d = opendir(MOD_DIR_VFS);
    if (d) {
        struct dirent *e; struct stat st; char p[300]; bool first = true;
        while ((e = readdir(d)) != NULL && len < 4096 - 160) {
            if (e->d_name[0] == '.') continue;
            if (strcasecmp(e->d_name, "UPLOAD.TMP") == 0) continue;   // hide upload scratch
            // With long filenames on, a name can run to 255 chars, and the old
            // `len +=` of an untruncated snprintf walked past the 4096 buffer
            // (code review 6.7). List only what /trk/get can fetch (name[32]),
            // and nothing that would break the JSON string.
            if (strlen(e->d_name) >= 32 || strpbrk(e->d_name, "\"\\") || !mod_name_safe(e->d_name)) continue;
            snprintf(p, sizeof(p), MOD_DIR_VFS "/%s", e->d_name);
            long sz = (stat(p, &st) == 0) ? (long)st.st_size : 0;
            int n = snprintf(out + len, 4096 - len, "%s{\"name\":\"%s\",\"size\":%ld}",
                             first ? "" : ",", e->d_name, sz);
            if (n < 0 || n >= 4096 - len - 3) break;   // keep room for the closing "]}"
            len += n;
            first = false;
        }
        closedir(d);
    }
    sd_lock_give();
    len += snprintf(out + len, 4096 - len, "]}");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_send(req, out, len);
    free(out);
    return ESP_OK;
}

// GET /trk/get?name=FOO.MOD — stream a module file back verbatim
static esp_err_t mod_get_handler(httpd_req_t *req)
{
    char name[32];
    if (!get_query_param(req, "name", name, sizeof(name)) || !mod_name_safe(name)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad name"); return ESP_FAIL;
    }
    char path[80];
    snprintf(path, sizeof(path), MOD_DIR_VFS "/%s", name);
    sd_lock_take(); FILE *f = fopen(path, "rb"); sd_lock_give();
    if (!f) { httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found"); return ESP_FAIL; }

    struct stat st; sd_lock_take(); stat(path, &st); sd_lock_give();
    char len_str[16]; snprintf(len_str, sizeof(len_str), "%ld", (long)st.st_size);
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Length", len_str);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    char *buf = malloc(STREAM_CHUNK);
    if (!buf) { fclose(f); httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM"); return ESP_FAIL; }
    int n;
    for (;;) {
        sd_lock_take(); n = fread(buf, 1, STREAM_CHUNK, f); sd_lock_give();
        if (n <= 0) break;
        if (httpd_resp_send_chunk(req, buf, n) != ESP_OK) break;
        vTaskDelay(1);
    }
    httpd_resp_send_chunk(req, NULL, 0);
    sd_lock_take(); fclose(f); sd_lock_give();
    free(buf);
    return ESP_OK;
}

// DELETE /trk/delete?name=FOO.MOD
static esp_err_t mod_delete_handler(httpd_req_t *req)
{
    char name[32];
    if (!get_query_param(req, "name", name, sizeof(name)) || !mod_name_safe(name)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad name"); return ESP_FAIL;
    }
    char path[80];
    snprintf(path, sizeof(path), MOD_DIR_VFS "/%s", name);
    sd_lock_take(); int r = remove(path); sd_lock_give();
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    if (r == 0) { httpd_resp_sendstr(req, "{}"); return ESP_OK; }
    httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
    return ESP_FAIL;
}

// ─── /log: the serial log over the network (12-12) ─────────────────────────────
// A fault that only says itself on the serial port (an SD error, a failed save) is
// invisible here, and attaching the cable reboots the module. GET /log?on=1 starts
// keeping the log's last 6 KB in a ring, GET /log reads it, /log?on=0 stops. Off at
// boot. A line that arrives while another is being stored is dropped, not waited for.
#include <stdatomic.h>
#include <stdarg.h>
#include "esp_log.h"
#define WLOG_SZ 6144
static char *s_wlog; static volatile uint32_t s_wlog_w; static atomic_flag s_wlog_busy = ATOMIC_FLAG_INIT;
static vprintf_like_t s_wlog_prev;
static int wlog_vprintf(const char *fmt, va_list ap)
{
    va_list cp; va_copy(cp, ap);
    if (s_wlog && !atomic_flag_test_and_set(&s_wlog_busy)) {
        static char line[200];
        int n = vsnprintf(line, sizeof(line), fmt, cp);
        if (n > (int)sizeof(line) - 1) n = sizeof(line) - 1;
        for (int i = 0; i < n; i++) s_wlog[s_wlog_w++ % WLOG_SZ] = line[i];
        atomic_flag_clear(&s_wlog_busy);
    }
    va_end(cp);
    return s_wlog_prev ? s_wlog_prev(fmt, ap) : vprintf(fmt, ap);
}
static esp_err_t log_handler(httpd_req_t *req)
{
    char v[4];
    if (get_query_param(req, "on", v, sizeof(v))) {
        if (v[0] == '1' && !s_wlog) {
            char *b = heap_caps_calloc(1, WLOG_SZ, MALLOC_CAP_SPIRAM);
            if (b) { s_wlog_w = 0; s_wlog = b; if (!s_wlog_prev) s_wlog_prev = esp_log_set_vprintf(wlog_vprintf); }
        } else if (v[0] == '0' && s_wlog) { char *b = s_wlog; s_wlog = NULL; vTaskDelay(2); free(b); }
        return send_json(req, s_wlog ? "{\"on\":true}" : "{\"on\":false}");
    }
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    if (!s_wlog) { httpd_resp_sendstr(req, "(off: GET /log?on=1)\n"); return ESP_OK; }
    const uint32_t w = s_wlog_w, from = w > WLOG_SZ ? w - WLOG_SZ : 0;
    char chunk[256];
    for (uint32_t i = from; i < w; ) {
        int n = 0;
        while (i < w && n < (int)sizeof(chunk)) chunk[n++] = s_wlog[i++ % WLOG_SZ];
        httpd_resp_send_chunk(req, chunk, n);
    }
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

// ─── bounce: record the machine output bus to a pool take ────────────────────
static esp_err_t bounce_start_handler(httpd_req_t *req)
{
    char v[8];
    if (get_query_param(req, "secs", v, sizeof(v)) && atoi(v) > 0) audio_bounce_start_for((uint32_t)atoi(v) * 1378u);   // ?secs=N: stops itself
    else audio_bounce_start();
    return send_json(req, audio_bounce_active() ? "{\"ok\":true}" : "{\"ok\":false,\"err\":\"busy\"}");
}
static esp_err_t bounce_stop_handler(httpd_req_t *req)
{
    audio_bounce_stop();
    return send_json(req, "{\"ok\":true}");
}
static esp_err_t bounce_state_handler(httpd_req_t *req)
{
    char buf[192];
    int w, fin, cl, en; uint32_t ch;
    recording_last_result(&w, &fin, &cl, &en, &ch);
    snprintf(buf, sizeof(buf), "{\"active\":%s,\"drops\":%u,\"retries\":%u,\"last\":{\"write\":%d,\"finish\":%d,\"close\":%d,\"errno\":%d,\"chunks\":%u}}",
             audio_bounce_active() ? "true" : "false", (unsigned)recording_get_drops(), (unsigned)recording_first_write_retries(), w, fin, cl, en, (unsigned)ch);
    return send_json(req, buf);
}

// GET /presets?m=Drums|Synth -- the saved kits / patches on the card, for the page's list. Names only; saving,
// loading and deleting go through POST /remote/params (kitsave/kitload/kitdel, patsave/patload/patdel), which
// runs on the UI task. (A machine's built-in presets are not files and are not listed.)
static esp_err_t presets_get_handler(httpd_req_t *req)
{
    char m[16] = "";
    get_query_param(req, "m", m, sizeof(m));
    const preset_store_t ps = { strcmp(m, "Drums") == 0 ? "/sdcard/usr/kits" : strcmp(m, "Synth") == 0 ? "/sdcard/usr/synth" : NULL, "" };
    if (!ps.dir) return send_json(req, "{\"names\":[]}");
    enum { MAXP = 64 };
    char (*ids)[12] = malloc(MAXP * 12);
    char *out = malloc(MAXP * 16 + 32);
    if (!ids || !out) { free(ids); free(out); return send_json(req, "{\"error\":\"oom\"}"); }
    const int n = preset_store_list(&ps, ids, MAXP);
    int o = sprintf(out, "{\"names\":[");
    for (int i = 0; i < n; i++) o += sprintf(out + o, "%s\"%s\"", i ? "," : "", ids[i]);   // (a name is letters, digits, space . _ - : nothing to escape)
    sprintf(out + o, "]}");
    const esp_err_t r = send_json(req, out);
    free(ids); free(out);
    return r;
}

// DELETE /presets?m=Drums|Synth&name= -- remove a saved kit / patch file from the card. For the FILES card when that
// machine is NOT the one running (when it is, the page posts kitdel / patdel so the machine's title follows).
static esp_err_t presets_delete_handler(httpd_req_t *req)
{
    char m[16] = "", name[16] = "";
    get_query_param(req, "m", m, sizeof(m));
    if (!get_query_param(req, "name", name, sizeof(name))) return send_json(req, "{\"error\":\"no name\"}");
    const preset_store_t ps = { strcmp(m, "Drums") == 0 ? "/sdcard/usr/kits" : strcmp(m, "Synth") == 0 ? "/sdcard/usr/synth" : NULL, "" };
    if (!ps.dir) return send_json(req, "{\"error\":\"no such store\"}");
    const int r = preset_store_delete(&ps, name);       // (checks the name: letters, digits, space . _ - only, so no path can ride in)
    return send_json(req, r == 0 ? "{\"ok\":true}" : r == -2 ? "{\"error\":\"bad name\"}" : "{\"error\":\"no such file\"}");
}

static esp_err_t bcast_state_handler(httpd_req_t *req)
{
    char buf[140];
    snprintf(buf, sizeof(buf), "{\"enabled\":%s,\"live\":%s,\"diag\":\"%s\",\"enc_us\":%u}",
             audio_broadcast_enabled() ? "true" : "false",
             audio_broadcast_active() ? "true" : "false", audio_broadcast_diag(),
             (unsigned)audio_broadcast_enc_us());
    return send_json(req, buf);
}

// GET /bcast/enable?on=0|1 — the :8000 listener is OFF at boot (its 12 KB task
// stack is INTERNAL RAM the tracker's render task needs). Turn it on here right
// before opening the stream; persisted as settings.broadcast so it survives reboot.
static esp_err_t bcast_enable_handler(httpd_req_t *req)
{
    char v[8];
    if (!get_query_param(req, "on", v, sizeof(v)))
        return send_json(req, "{\"err\":\"need ?on=0|1\"}");
    int on = atoi(v) ? 1 : 0;
    audio_broadcast_set_enabled(on);
    configSetIntSetting("broadcast", on);
    char buf[48];
    snprintf(buf, sizeof(buf), "{\"enabled\":%s}", on ? "true" : "false");
    return send_json(req, buf);
}

// GET /tuner/enable?on=0|1 — the line-in tuner service. Normally the System >
// Tuner page owns this (on when open, off when shut); this endpoint is for the
// web UI and for testing it without standing at the module. NOT persisted: a
// tuner is a thing you open, not a mode you leave running.
static esp_err_t tuner_enable_handler(httpd_req_t *req)
{
    char v[8];
    if (!get_query_param(req, "on", v, sizeof(v)))
        return send_json(req, "{\"err\":\"need ?on=0|1\"}");
    int on = atoi(v) ? 1 : 0;
    tuner_set_enabled(on);
    char buf[48];
    snprintf(buf, sizeof(buf), "{\"enabled\":%s}", tuner_get_enabled() ? "true" : "false");
    return send_json(req, buf);
}

// ─── /ws/midi + /midi/* — the web MIDI bridge (musical typing / WebMIDI) ────
// WS frames are tiny text: "n <note> [vel]" on, "f <note>" off, "x" all off,
// "h" heartbeat (liveness while notes are held). POST fallback mirrors them.
// Gated by the same Remote switch as the teleremote.

static void midi_msg(const char *m)
{
    if (m[0] == 'n')      audio_midi_note_on(atoi(m + 1), 100);
    else if (m[0] == 'f') audio_midi_note_off(atoi(m + 1));
    else if (m[0] == 'x') audio_midi_all_off();
    else                  audio_midi_touch();          // heartbeat
}

static esp_err_t midi_ws_handler(httpd_req_t *req)
{
    if (req->method == HTTP_GET) return ESP_OK;        // WS handshake done
    if (!s_remote_on) return ESP_OK;                   // remote disabled: ignore
    uint8_t buf[24] = {0};
    httpd_ws_frame_t f = { .type = HTTPD_WS_TYPE_TEXT, .payload = buf };
    if (httpd_ws_recv_frame(req, &f, sizeof(buf) - 1) != ESP_OK) return ESP_FAIL;
    midi_msg((const char *)buf);
    return ESP_OK;
}

static esp_err_t midi_post_handler(httpd_req_t *req)
{
    if (!s_remote_on) { httpd_resp_sendstr(req, "{\"ok\":false}"); return ESP_OK; }
    char note[8] = "";
    get_query_param(req, "note", note, sizeof(note));
    if (strstr(req->uri, "/midi/on"))          { char m[12]; snprintf(m, sizeof(m), "n%s", note); midi_msg(m); }
    else if (strstr(req->uri, "/midi/off"))    { char m[12]; snprintf(m, sizeof(m), "f%s", note); midi_msg(m); }
    else if (strstr(req->uri, "/midi/alloff")) midi_msg("x");
    return send_json(req, "{\"ok\":true}");
}

// ─── /ice/* — icecast push (module as a SOURCE client) ──────────────────────
// Config lives in usr/ICECAST.JSN so the web form prefills; /ice/start with
// any param overrides + re-saves. Always-on core endpoints (like /bounce).
#define ICE_CFG_PATH "/sdcard/usr/ICECAST.JSN"

// httpd_query_key_value does NOT url-decode — %20 etc. arrive literal
static void urldecode_inplace(char *s)
{
    char *o = s;
    while (*s) {
        if (*s == '+') { *o++ = ' '; s++; }
        else if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
            char h[3] = { s[1], s[2], 0 };
            *o++ = (char)strtol(h, NULL, 16);
            s += 3;
        } else *o++ = *s++;
    }
    *o = 0;
}

static esp_err_t ice_start_handler(httpd_req_t *req)
{
    char host[64] = "", ports[8] = "", mount[48] = "", pass[48] = "", name[48] = "";
    cJSON *saved = readJSONFileAsCJSON(ICE_CFG_PATH);
    if (saved) {
        cJSON *j;
        if ((j = cJSON_GetObjectItemCaseSensitive(saved, "host"))  && cJSON_IsString(j)) strlcpy(host,  j->valuestring, sizeof(host));
        if ((j = cJSON_GetObjectItemCaseSensitive(saved, "port"))  && cJSON_IsNumber(j)) snprintf(ports, sizeof(ports), "%d", j->valueint);
        if ((j = cJSON_GetObjectItemCaseSensitive(saved, "mount")) && cJSON_IsString(j)) strlcpy(mount, j->valuestring, sizeof(mount));
        if ((j = cJSON_GetObjectItemCaseSensitive(saved, "pass"))  && cJSON_IsString(j)) strlcpy(pass,  j->valuestring, sizeof(pass));
        if ((j = cJSON_GetObjectItemCaseSensitive(saved, "name"))  && cJSON_IsString(j)) strlcpy(name,  j->valuestring, sizeof(name));
        cJSON_Delete(saved);
    }
    get_query_param(req, "host",  host,  sizeof(host));   // decoded inside (review #181)
    get_query_param(req, "port",  ports, sizeof(ports));   // decoded inside (review #181)
    get_query_param(req, "mount", mount, sizeof(mount));   // decoded inside (review #181)
    get_query_param(req, "pass",  pass,  sizeof(pass));   // decoded inside (review #181)
    get_query_param(req, "name",  name,  sizeof(name));   // decoded inside (review #181)
    int port = atoi(ports);

    int rc = audio_icepush_start(host, port, mount, pass, name);
    if (rc == 0) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "host", host);
        cJSON_AddNumberToObject(o, "port", port > 0 ? port : 8000);
        cJSON_AddStringToObject(o, "mount", mount);
        cJSON_AddStringToObject(o, "pass", pass);
        cJSON_AddStringToObject(o, "name", name);
        char *txt = cJSON_Print(o);
        cJSON_Delete(o);
        if (txt) { writeJSONFile(ICE_CFG_PATH, txt); free(txt); }
        return send_json(req, "{\"ok\":true}");
    }
    char buf[80];
    snprintf(buf, sizeof(buf), "{\"ok\":false,\"why\":\"%s\"}",
             rc == -1 ? "already running" : rc == -2 ? "need host+mount" : "task create failed");
    return send_json(req, buf);
}

static esp_err_t ice_stop_handler(httpd_req_t *req)
{
    audio_icepush_stop();
    return send_json(req, "{\"ok\":true}");
}

static esp_err_t ice_state_handler(httpd_req_t *req)
{
    char host[64] = "", mount[48] = "", pass[48] = "", name[48] = "";
    int port = 8000;
    cJSON *saved = readJSONFileAsCJSON(ICE_CFG_PATH);
    if (saved) {
        cJSON *j;
        if ((j = cJSON_GetObjectItemCaseSensitive(saved, "host"))  && cJSON_IsString(j)) strlcpy(host,  j->valuestring, sizeof(host));
        if ((j = cJSON_GetObjectItemCaseSensitive(saved, "port"))  && cJSON_IsNumber(j)) port = j->valueint;
        if ((j = cJSON_GetObjectItemCaseSensitive(saved, "mount")) && cJSON_IsString(j)) strlcpy(mount, j->valuestring, sizeof(mount));
        if ((j = cJSON_GetObjectItemCaseSensitive(saved, "pass"))  && cJSON_IsString(j)) strlcpy(pass,  j->valuestring, sizeof(pass));
        if ((j = cJSON_GetObjectItemCaseSensitive(saved, "name"))  && cJSON_IsString(j)) strlcpy(name,  j->valuestring, sizeof(name));
        cJSON_Delete(saved);
    }
    char buf[384];
    snprintf(buf, sizeof(buf),
             "{\"run\":%s,\"up\":%s,\"err\":\"%s\",\"retries\":%u,"
             "\"cfg\":{\"host\":\"%s\",\"port\":%d,\"mount\":\"%s\",\"pass\":\"%s\",\"name\":\"%s\"}}",
             audio_icepush_running() ? "true" : "false",
             audio_icepush_connected() ? "true" : "false",
             audio_icepush_err(), (unsigned)audio_icepush_retries(),
             host, port, mount, pass, name);
    return send_json(req, buf);
}

// ─── server lifecycle ────────────────────────────────────────────────────────

// ─── POST /ota — stream a new firmware image into the inactive OTA slot ──────
// (esptool-free updates over WiFi; reboots into the new image on success)
//   curl -X POST --data-binary @build/ctag-straempler.bin http://<ip>/ota
// the hourglass, drawn by the UI task (it owns the display) just before a restart
static void *wait_mark_fn(void) { ui_wait_mark(); return NULL; }
// ...and then the display is KEPT: this task takes the display lock and never gives it back, so a page's own
// tick (Drums redraws 25 times a second) cannot paint over the mark in the moment before the restart (review 12-23).
// Only ever called with the restart as the next thing.
static void restart_wait_mark(void) { bool ran = false; ui_call_sync(wait_mark_fn, NULL, 400, &ran); if (ran) disp_lock_take(); }

static esp_err_t ota_post_handler(httpd_req_t *req)
{
    // the restart at the end would destroy a take or bounce in flight, as
    // /reboot already refuses for (review #37). A PREPARED writer is fine: Tape's
    // card mode keeps one parked all the time, and its empty file is swept.
    if (recording_is_active()) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
        httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"recording\"}");
        return ESP_OK;
    }
    const esp_partition_t *upd = esp_ota_get_next_update_partition(NULL);
    if (!upd) { httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no OTA slot"); return ESP_FAIL; }
    if (req->content_len < 0x10000) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "image too small"); return ESP_FAIL; }
    // MUTE FIRST, and let the fade and the I2S buffers run out (12-12, Arlo: "it makes a crazy sound when
    // flashing"): esp_ota_begin ERASES the slot, seconds of flash work during which the audio task stalls
    // and the DMA replays whatever its buffers last held. The mute used to come after it, so that was music.
    audio_output_mute(true);
    vTaskDelay(pdMS_TO_TICKS(60));
    esp_ota_handle_t h = 0;
    if (esp_ota_begin(upd, OTA_SIZE_UNKNOWN, &h) != ESP_OK) {
        audio_output_mute(false);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ota_begin failed"); return ESP_FAIL;
    }
    // Silence the rack for the whole flash (Arlo 2026-07-25): streaming the image
    // and the reboot itself otherwise dump garbage into the mix. Slewed, so this
    // is a fade. Every FAILURE path below re-opens it; the success path
    // deliberately does NOT -- it stays muted straight through esp_restart().
    audio_output_mute(true);
    char *buf = malloc(4096);
    if (!buf) { esp_ota_abort(h); audio_output_mute(false); httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom"); return ESP_FAIL; }
    int remaining = req->content_len, total = 0;
    while (remaining > 0) {
        int r = recv_bounded(req, buf, remaining > 4096 ? 4096 : remaining);
        if (r <= 0) {
            free(buf); esp_ota_abort(h); audio_output_mute(false);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "recv failed"); return ESP_FAIL;
        }
        if (esp_ota_write(h, buf, r) != ESP_OK) {
            free(buf); esp_ota_abort(h); audio_output_mute(false);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ota_write failed"); return ESP_FAIL;
        }
        total += r; remaining -= r;
    }
    free(buf);
    esp_err_t err = esp_ota_end(h);
    if (err != ESP_OK) {
        audio_output_mute(false);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            err == ESP_ERR_OTA_VALIDATE_FAILED ? "image validation failed (damaged, or the rev 3 image on an older chip)" : "ota_end failed");
        return ESP_FAIL;
    }
    // a take started during the tens-of-seconds upload: a reboot now would
    // destroy it. The image is written but not activated — re-flash after (G2-3)
    if (recording_is_active()) {
        audio_output_mute(false);
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
        httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"recording started during the upload; not activated\"}");
        return ESP_OK;
    }
    if (esp_ota_set_boot_partition(upd) != ESP_OK) {
        audio_output_mute(false);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "set_boot failed"); return ESP_FAIL;
    }
    ESP_LOGI(TAG, "OTA: %d bytes -> %s, rebooting", total, upd->label);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_sendstr(req, "{\"ok\":true,\"rebooting\":true}");
    // flush the active machine's live state to AUTOSAVE.JSN before the reboot:
    // an OTA reboot is immediate, so any edits since the last debounced save
    // (knob tweaks never arm autosave at all) would otherwise be lost across the
    // flash — "drums lost settings between flashes". Runs on the UI task.
    if (ui_ev_queue) {
        ui_ev_ts_t ae = { .event = EV_AUTOSAVE, .event_data = NULL };
        xQueueSend(ui_ev_queue, &ae, 0);
    }
    vTaskDelay(pdMS_TO_TICKS(800));   // let the response flush AND the autosave land
    restart_wait_mark();
    audio_restart_mute();
    esp_restart();
    return ESP_OK;
}

// POST /reboot — soft restart. Exists for ONE recurring failure: a long OTA
// session fragments internal RAM until esp_ota_begin cannot get its contiguous
// buffer ("ota_begin failed"), and the only recovery was walking to the module
// and pulling power. esp_restart() reinitialises the heap, so this clears it
// remotely. Reuses the OTA handler's shutdown sequence exactly (queue
// EV_AUTOSAVE, let it land, then restart) so machine state survives. REFUSES
// while recording — a reboot destroys the PSRAM take with no trace. Ungated like
// /ota: gating a reboot more strictly than an endpoint that can replace the
// firmware would be incoherent, and this is a LAN device. It cannot rescue a
// genuinely WEDGED device — if the httpd task is starved, nothing answers this
// either; it is for the fragmentation case.
static esp_err_t reboot_post_handler(httpd_req_t *req)
{
    if (recording_is_active()) {            // a reboot would destroy the take
        httpd_resp_set_status(req, "409 Conflict");   // IDF 4.3 has no HTTPD_409_* enum
        httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
        httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"recording\"}");
        return ESP_OK;
    }
    ESP_LOGI(TAG, "soft reboot requested");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_sendstr(req, "{\"ok\":true,\"rebooting\":true}");
    if (ui_ev_queue) {                       // flush live machine state first
        ui_ev_ts_t ae = { .event = EV_AUTOSAVE, .event_data = NULL };
        xQueueSend(ui_ev_queue, &ae, 0);
    }
    audio_output_mute(true);                 // don't dump garbage into the rack
    vTaskDelay(pdMS_TO_TICKS(800));          // response flush + autosave land
    restart_wait_mark();
    audio_restart_mute();
    esp_restart();
    return ESP_OK;
}

// GET /ota/state — running partition + which slot the next update lands in
static esp_err_t ota_state_handler(httpd_req_t *req)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    const esp_partition_t *nxt = esp_ota_get_next_update_partition(NULL);
    const esp_app_desc_t *desc = esp_ota_get_app_description();
    char s[192];
    snprintf(s, sizeof(s), "{\"running\":\"%s\",\"next\":\"%s\",\"ver\":\"%s\"}",
             run ? run->label : "?", nxt ? nxt->label : "?", desc ? desc->version : "?");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_sendstr(req, s);
}

// GET /peaks?name=<id>[&n=<cols>] — a waveform THUMBNAIL: n peak columns
// (0..255), one raw byte each. Stride-reads a small window at n evenly spaced
// points, so the cost is independent of file size (a 24 MB take is as cheap as a
// 100 KB one). Feeds the web file manager's inline waveforms. Bursts hold sd_lock
// per-read (never across the whole scan) so audio SD reads aren't starved.
static esp_err_t peaks_handler(httpd_req_t *req)
{
    char name[32];
    if (!get_query_param(req, "name", name, sizeof(name))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing name");
        return ESP_FAIL;
    }
    char ns[8];
    int n = 48;
    if (get_query_param(req, "n", ns, sizeof(ns))) n = atoi(ns);
    if (n < 8) n = 8; else if (n > 128) n = 128;

    char path[72];
    sample_resolve(name, path, sizeof(path));

    sd_lock_take();
    FILE *f = fopen(path, "rb");
    sampfile_t sf;
    int ok = (f && sampfile_probe(f, &sf) == 0 && sf.frames > 0);
    sd_lock_give();
    if (!ok) {
        if (f) fclose(f);
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
        return ESP_FAIL;
    }

    static uint8_t  peaks[128];        // handlers are serialized (single httpd task)
    static int16_t  win[256 * 2];      // 256-frame stereo staging window
    const uint32_t  wf = 256;
    uint32_t frames = sf.frames;
    for (int c = 0; c < n; c++) {
        uint32_t start = (uint32_t)((uint64_t)c * frames / (uint32_t)n);
        sd_lock_take();
        fseek(f, sf_seek_pos(&sf, start), SEEK_SET);
        size_t got = sampfile_read(f, &sf, win, wf);
        sd_lock_give();
        int peak = 0;
        for (size_t i = 0; i < got; i++) {
            int a = win[2 * i];     if (a < 0) a = -a; if (a > peak) peak = a;
            int b = win[2 * i + 1]; if (b < 0) b = -b; if (b > peak) peak = b;
        }
        peaks[c] = (uint8_t)(((peak > 32767 ? 32767 : peak) * 255) / 32767);
    }
    sd_lock_take();
    fclose(f);
    sd_lock_give();

    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_send(req, (const char *)peaks, n);
    return ESP_OK;
}

static httpd_uri_t uris[] = {
    { .uri = "/",           .method = HTTP_GET,    .handler = landing_handler },
    { .uri = "/ota",        .method = HTTP_POST,   .handler = ota_post_handler },
    { .uri = "/ota/state",  .method = HTTP_GET,    .handler = ota_state_handler },
    { .uri = "/reboot",     .method = HTTP_POST,   .handler = reboot_post_handler },
    { .uri = "/sysinfo",    .method = HTTP_GET,    .handler = sysinfo_get_handler },
    { .uri = "/files",      .method = HTTP_GET,    .handler = files_get_handler },
    { .uri = "/files",      .method = HTTP_DELETE, .handler = files_delete_handler },
    { .uri = "/files/rename", .method = HTTP_POST, .handler = files_rename_handler },
    { .uri = "/files/move",   .method = HTTP_POST, .handler = files_move_handler },
    { .uri = "/files/raw",  .method = HTTP_GET,    .handler = files_raw_handler },
    { .uri = "/peaks",      .method = HTTP_GET,    .handler = peaks_handler },
    { .uri = "/screenshot", .method = HTTP_GET,    .handler = screenshot_get_handler },
    { .uri = "/tftread",    .method = HTTP_GET,    .handler = tftread_get_handler },
    { .uri = "/undlog",     .method = HTTP_GET,    .handler = undlog_get_handler },
    { .uri = "/import",     .method = HTTP_POST,   .handler = import_post_handler },
    { .uri = "/import",     .method = HTTP_GET,    .handler = import_get_handler },
    { .uri = "/settings",   .method = HTTP_GET,    .handler = settings_get_handler },
    { .uri = "/settings",   .method = HTTP_POST,   .handler = settings_post_handler },
    { .uri = "/status",     .method = HTTP_GET,    .handler = status_get_handler },
    { .uri = "/drop_sample",.method = HTTP_PUT,    .handler = drop_sample_put_handler },
    { .uri = "/bootlogo",   .method = HTTP_PUT,    .handler = bootlogo_put_handler },
    { .uri = "/bootlogo",   .method = HTTP_DELETE, .handler = bootlogo_delete_handler },
    { .uri = "/trk/upload", .method = HTTP_PUT,    .handler = mod_upload_handler },
    { .uri = "/drop_ot",    .method = HTTP_PUT,    .handler = drop_ot_put_handler },
    { .uri = "/trk/list",   .method = HTTP_GET,    .handler = mod_list_handler },
    { .uri = "/trk/get",    .method = HTTP_GET,    .handler = mod_get_handler },
    { .uri = "/trk/delete", .method = HTTP_DELETE, .handler = mod_delete_handler },
    { .uri = "/remote/event",  .method = HTTP_POST, .handler = remote_event_handler },
    { .uri = "/remote/setup",  .method = HTTP_GET,  .handler = remote_setup_get_handler },
    { .uri = "/remote/setup",  .method = HTTP_POST, .handler = remote_setup_post_handler },
    { .uri = "/remote/trig",   .method = HTTP_POST, .handler = remote_trig_handler },
    { .uri = "/remote/cv",     .method = HTTP_POST, .handler = remote_cv_handler },
    { .uri = "/bounce/start",  .method = HTTP_POST, .handler = bounce_start_handler },
    { .uri = "/bounce/stop",   .method = HTTP_POST, .handler = bounce_stop_handler },
    { .uri = "/bounce/state",  .method = HTTP_GET,  .handler = bounce_state_handler },
    { .uri = "/log",           .method = HTTP_GET,  .handler = log_handler },
    { .uri = "/bcast/state",   .method = HTTP_GET,  .handler = bcast_state_handler },
    { .uri = "/bcast/enable",  .method = HTTP_GET,  .handler = bcast_enable_handler },
    { .uri = "/ws/midi",       .method = HTTP_GET,  .handler = midi_ws_handler, .is_websocket = true },
    { .uri = "/midi/on",       .method = HTTP_POST, .handler = midi_post_handler },
    { .uri = "/midi/off",      .method = HTTP_POST, .handler = midi_post_handler },
    { .uri = "/midi/alloff",   .method = HTTP_POST, .handler = midi_post_handler },
    { .uri = "/ice/start",     .method = HTTP_POST, .handler = ice_start_handler },
    { .uri = "/ice/stop",      .method = HTTP_POST, .handler = ice_stop_handler },
    { .uri = "/ice/state",     .method = HTTP_GET,  .handler = ice_state_handler },
    { .uri = "/blisten",       .method = HTTP_POST, .handler = blisten_post_handler },
    { .uri = "/tuner/enable",  .method = HTTP_GET,  .handler = tuner_enable_handler },
    { .uri = "/espnow",       .method = HTTP_POST, .handler = espnow_post_handler },
    { .uri = "/espnow",       .method = HTTP_GET,  .handler = espnow_get_handler },
    { .uri = "/remote/machine",.method = HTTP_POST, .handler = remote_machine_handler },
    { .uri = "/remote/params", .method = HTTP_GET,  .handler = remote_params_get_handler },
    { .uri = "/presets",       .method = HTTP_GET,  .handler = presets_get_handler },
    { .uri = "/presets",       .method = HTTP_DELETE, .handler = presets_delete_handler },
    { .uri = "/remote/params", .method = HTTP_POST, .handler = remote_params_post_handler },
};
#define N_URIS (sizeof(uris)/sizeof(uris[0]))

static httpd_handle_t start_webserver(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size      = 4096 * 2;
    config.core_id         = 0;
    config.task_priority   = 5;
    config.max_uri_handlers = N_URIS + 2 + MAX_MACHINE_URIS;
    // abandoned sockets (aborted polls, vanished clients) used to pile up
    // until all ~7 session slots were dead and every new connection got RST
    // ("REST died" while the firmware ran fine). Purge the LRU session
    // instead of refusing the connection.
    config.lru_purge_enable = true;
    // RESERVE SOCKETS FOR OUTBOUND CONNECTIONS. LWIP has a FIXED total
    // (CONFIG_LWIP_MAX_SOCKETS), and the httpd default of 7 clients plus its
    // listener and control sockets took 9 of the 10 we used to have — leaving
    // ONE for everything the firmware dials out to. With the web page open its
    // six pollers keep those slots warm, so a Freesound search could not get a
    // socket for its TLS session and failed with ESP_ERR_HTTP_CONNECT, which
    // read as "freesound unreachable" (2026-09-13). The total is 16 now; this
    // caps the server so the rest of the system keeps room to dial out.
    config.max_open_sockets = 8;

    ESP_LOGI(TAG, "Starting server on port %d", config.server_port);
    if (httpd_start(&server, &config) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start server");
        return NULL;
    }
    static httpd_uri_t gated[N_URIS];
    for (int i = 0; i < (int)N_URIS; i++)
        register_gated(&gated[i], &uris[i]);
    httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, http_404_error_handler);
    machine_web_apply_now();          // machine activated before the server? apply now (nothing served yet)
    return server;
}

void startRestAPI(xQueueHandle queueui)
{
    ui_ev_queue = queueui;
    // boot-time teleremote flag (menu_config lives above us in the dep graph,
    // so read the config file directly)
    cJSON *cfg = readJSONFileAsCJSON("/sdcard/CONFIG.JSN");
    if (cfg) {
        cJSON *settings = cJSON_GetObjectItemCaseSensitive(cfg, "settings");
        cJSON *r = settings ? cJSON_GetObjectItemCaseSensitive(settings, "remote") : NULL;
        if (r && cJSON_IsNumber(r)) s_remote_on = r->valueint ? 1 : 0;
        cJSON *wl = settings ? cJSON_GetObjectItemCaseSensitive(settings, "weblock") : NULL;
        cJSON *wk = settings ? cJSON_GetObjectItemCaseSensitive(settings, "webkey")  : NULL;
        rest_weblock_set(wl && cJSON_IsNumber(wl) ? wl->valueint : 0,
                         wk && cJSON_IsString(wk) ? wk->valuestring : "");
        cJSON_Delete(cfg);
    }
    start_webserver();
    machine_set_web_cb(machine_web_apply);
}

void stopRestAPI(void)
{
    machine_set_web_cb(NULL);
    n_machine_uris = 0;
    httpd_stop(server);
    server = NULL;
}
