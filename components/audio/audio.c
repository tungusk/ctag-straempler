// core audio transport — machine-agnostic. CV in, I2S in/out, recording tap,
// status snapshot; the active machine does everything in between.
#include <string.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/i2s.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"                  // getaddrinfo (icecast push)
#include "mbedtls/base64.h"              // Basic auth (icecast push)
#include "layer3.h"                      // shine MP3 encoder (broadcast /live.mp3)
#include "wifi.h"
#include "audio.h"
#include "recording.h"
#include "machine.h"
#include "beatlisten.h"
#include "clock.h"                       // clock_core_block
#include "tuner.h"
#include "spi_per.h"
#include "i2s_per.h"
#include "pin_defs.h"

static xQueueHandle control_queue = NULL;
static TaskHandle_t audio_task_h;
static audio_status_t _audio_status;
static portMUX_TYPE _status_mux = portMUX_INITIALIZER_UNLOCKED;

void audio_get_status(audio_status_t *out) {
    portENTER_CRITICAL(&_status_mux);
    *out = _audio_status;
    portEXIT_CRITICAL(&_status_mux);
}

void audio_get_cv(uint16_t out[8]) {
    portENTER_CRITICAL(&_status_mux);
    memcpy(out, _audio_status.cv, sizeof(_audio_status.cv));
    portEXIT_CRITICAL(&_status_mux);
}

// The passes around an underrun (2026-12-17): per-pass interval + the four segments, frozen 80 passes after the
// first underrun since arming. GET /undlog?arm=1 arms, GET /undlog reads. It found the Tape waveform scan that
// slowed every block threefold for 45 ms; the und counters alone only said that time had been lost.
uint16_t und_log[128][5]; volatile int und_log_i, und_log_left;   // left: 0 frozen, 1000 armed
void audio_status_set_voices(const char *v0, const char *v1) {
    portENTER_CRITICAL(&_status_mux);
    strncpy(_audio_status.v0, v0 ? v0 : "", 31); _audio_status.v0[31] = 0;
    strncpy(_audio_status.v1, v1 ? v1 : "", 63); _audio_status.v1[63] = 0;
    portEXIT_CRITICAL(&_status_mux);
}

// teleremote soft triggers: each entry holds the tick until which that gate
// is held asserted; the audio task ANDs them into the hardware reading
static volatile TickType_t s_remote_trig_until[2] = {0, 0};

void audio_remote_trig(int t, int ms) {
    if (t < 0 || t > 1) return;
    // at least 2 ticks: 5..9 ms is ZERO ticks at 100 Hz, so a fresh short pulse
    // asserted nothing (review #153); a release (ms=5) still drops in 10-20 ms
    TickType_t tk = pdMS_TO_TICKS(ms > 0 ? ms : 30);
    if (tk < 2) tk = 2;
    s_remote_trig_until[t] = xTaskGetTickCount() + tk;
}

// DIAGNOSTIC: a 30 s soft trig released after ~2 s even though the handler
// received ms=30000 and there is no cap in this function. Report the arithmetic
// so the loss can be located instead of guessed at.
void audio_remote_trig_debug(int t, uint32_t *now, uint32_t *until, uint32_t *hz)
{
    if (now)   *now   = (uint32_t)xTaskGetTickCount();
    if (until) *until = (uint32_t)s_remote_trig_until[t & 1];
    if (hz)    *hz    = (uint32_t)configTICK_RATE_HZ;
}

// teleremote CV overrides — the mirror of the soft trigs: while fresh, the
// override substitutes for the ADC reading, so a web-driven knob is
// indistinguishable from a physical one; on timeout the physical knob is
// back in charge (a stale web value can never pin a channel)
static volatile TickType_t s_remote_cv_until[8] = {0};
static volatile uint16_t   s_remote_cv_val[8] = {0};

void audio_remote_cv(int ch, int v, int ms) {
    if (ch < 0 || ch > 7) return;
    if (v < 0) v = 0;
    if (v > 4095) v = 4095;
    s_remote_cv_val[ch] = (uint16_t)v;
    s_remote_cv_until[ch] = xTaskGetTickCount() + pdMS_TO_TICKS(ms > 0 ? ms : 250);
}

// ---- soft MIDI (browser bridge: musical typing / WebMIDI -> Synth/Keys) -----
// A held-note stack with LAST-note priority, fed by /ws/midi (or the /midi/*
// POST fallback) and read by pitch machines next to their CV1/TR1 inputs.
// Liveness guard: a vanished browser can't stick a gate — any note/heartbeat
// stamps s_midi_seen, and the audio-side gate() self-clears after 5 s silence
// (the web page heartbeats every 2 s while notes are held).
#define MIDI_MAX_HELD 10
static volatile uint8_t s_midi_held[MIDI_MAX_HELD];
static volatile int     s_midi_nheld = 0;
static volatile int     s_midi_cur = -1;
static volatile TickType_t s_midi_seen = 0;
static portMUX_TYPE s_midi_mux = portMUX_INITIALIZER_UNLOCKED;

void audio_midi_touch(void) { s_midi_seen = xTaskGetTickCount(); }

void audio_midi_note_on(int note, int vel)
{
    (void)vel;                                  // v1: machines have no velocity path
    if (note < 0 || note > 127) return;
    portENTER_CRITICAL(&s_midi_mux);
    int n = s_midi_nheld;
    for (int i = 0; i < n; i++)
        if (s_midi_held[i] == note) {           // re-press: move to top
            for (int j = i; j < n - 1; j++) s_midi_held[j] = s_midi_held[j + 1];
            n--; break;
        }
    if (n >= MIDI_MAX_HELD) {                   // overflow: drop the oldest
        for (int j = 0; j < n - 1; j++) s_midi_held[j] = s_midi_held[j + 1];
        n--;
    }
    s_midi_held[n++] = (uint8_t)note;
    s_midi_nheld = n;
    s_midi_cur = note;
    portEXIT_CRITICAL(&s_midi_mux);
    audio_midi_touch();
}

void audio_midi_note_off(int note)
{
    portENTER_CRITICAL(&s_midi_mux);
    int n = s_midi_nheld;
    for (int i = 0; i < n; i++)
        if (s_midi_held[i] == note) {
            for (int j = i; j < n - 1; j++) s_midi_held[j] = s_midi_held[j + 1];
            n--; break;
        }
    s_midi_nheld = n;
    s_midi_cur = n ? s_midi_held[n - 1] : -1;   // fall back to the previous held
    portEXIT_CRITICAL(&s_midi_mux);
    audio_midi_touch();
}

void audio_midi_all_off(void)
{
    portENTER_CRITICAL(&s_midi_mux);
    s_midi_nheld = 0;
    s_midi_cur = -1;
    portEXIT_CRITICAL(&s_midi_mux);
    audio_midi_touch();
}

bool audio_midi_gate(void)
{
    if (s_midi_nheld == 0) return false;
    if (xTaskGetTickCount() - s_midi_seen > pdMS_TO_TICKS(5000)) {
        audio_midi_all_off();                   // browser died with a note held
        return false;
    }
    return true;
}

int audio_midi_note(void) { return s_midi_cur; }

// ---- output bounce: record the machine's OUTPUT bus to a pool take ----------
// Core service — works for ANY active machine (radio/synth/deck blend). While
// active, the audio task feeds the recorder `out` (post-process, pre clock-out)
// instead of the line input, so "sample the radio" etc. lands a REC_ take.
static volatile bool s_bounce = false;
static volatile uint32_t s_bounce_left;
static volatile bool s_bounce_live = false;   // the bounce's take has started (audio task)
void audio_bounce_start(void) {
    // an ARMED take counts as busy too: starting here would fire the Sampler's
    // parked writer, recording the output bus under REC_ into a voice (1.3)
    if (s_bounce || recording_is_active() || recording_is_prepared()) return;
    recording_set_enabled(true);
    recording_set_prefix("BNC");                     // bounces are BNC_, not REC_
    s_bounce_live = false;
    s_bounce = true;
    recording_start(-1);                             // vid -1 = no auto-load into a voice
    if (!recording_is_active()) { s_bounce = false; recording_set_prefix("REC"); }
}
void audio_bounce_stop(void) {
    if (!s_bounce) return;
    // THE STOP GOES THROUGH THE AUDIO TASK (12-12), as a bounce that ends by itself does: it ends the take
    // after its next block, and the flag and the prefix are put back once the writer has finished.
    // Stopped from here instead (recording_stop, s_bounce and the prefix at once) the take's last write
    // timed out on the card (sdmmc 0x107) about nine times in ten and the take was left with no header
    // and no sidecar, so nothing listed it. Measured, 12-12: 1 good of 9 before, 7 of 7 after. Why the
    // old order upsets the card is NOT known.
    if (recording_is_active()) { s_bounce_left = 1; return; }
    if (recording_is_prepared()) { recording_cancel_prepared(); s_bounce = false; return; }     // armed, never started
    s_bounce_left = 0;
    recording_stop();
    s_bounce = false;
    recording_set_prefix("REC");                     // restore for sampler takes
}
bool audio_bounce_active(void) { return s_bounce; }
// a bounce that ends by itself after this many audio blocks (0 = runs until audio_bounce_stop)
void audio_bounce_start_for(uint32_t blocks) { audio_bounce_start(); s_bounce_left = s_bounce ? blocks : 0; }
// A bounce a machine starts ON A MOMENT OF ITS OWN (Groove: the bar line). arm opens the file and parks the
// writer (UI task); go and end are bare stores, safe from the audio task.
bool audio_bounce_arm(void) {
    if (s_bounce || recording_is_active() || recording_is_prepared()) return false;
    recording_set_enabled(true);
    recording_set_prefix("BNC");
    s_bounce_live = false; s_bounce_left = 0;
    recording_prepare(-1);
    if (!recording_is_prepared()) { recording_set_prefix("REC"); return false; }
    s_bounce = true;
    return true;
}
void audio_bounce_go(void)  { if (s_bounce) recording_trigger(); }
// The end goes through the block counter, so the take ends AFTER this block has been pushed and the writer wakes on
// that chunk and writes its tail at once. Ended with a bare recording_finish() from inside process() the writer
// found out on its 100 ms queue timeout instead, and that late last write timed out on the card (sdmmc 0x107, twice,
// 10 s) in about half of 4Track's mixdowns: no header, no sidecar, no take. Measured on the unit 12-29: 6 bad of 11
// before, 0 of 5 this way. The same signature as the 12-12 note in audio_bounce_stop; why the card minds is NOT known.
void audio_bounce_end(void) { if (s_bounce && recording_is_active()) s_bounce_left = 1; }

// ---- broadcast: stream the OUTPUT bus live over a dedicated socket ----------
// A raw TCP server on BC_PORT (NOT the shared httpd — a forever-streaming handler
// there would freeze the whole web UI). One client: point a browser / VLC at
// http://<ip>:8000/ (endless stereo WAV, LAN) or http://<ip>:8000/live.mp3
// (Shine 96 kbps MONO, icecast-style — #17, internet-friendly at 12 KB/s).
// "/in" and "/in.mp3" are the same two streams tapping the line INPUT instead
// of the output bus (module as a streaming bridge: mixer -> internet). The
// audio task pushes int16 stereo frames into a PSRAM ring; the server drains it,
// dropping the OLDEST audio if the client lags (a live stream stays current).
// The MP3 encoder exists only while a .mp3 client is connected (CPU is paid
// per-listen, not always-on); shine's ~100 KB state lives in PSRAM. Measured
// 2026-07-16 (see /bcast/state enc_us, budget 26.1 ms/pass): idle/synth ~18 ms,
// deck playing ~13 ms = realtime; RADIO playing ~39 ms = NOT realtime (helix
// and shine thrash the PSRAM cache) — re-broadcasting Radio drops audio, use
// the LAN WAV stream or bounce for that.
#define BC_PORT   8000
#define BC_FRAMES 44100                    // ~1 s stereo ring
static int16_t *s_bc_ring = NULL;
static volatile uint32_t s_bc_w = 0, s_bc_r = 0;
static volatile bool s_bc_on = false;      // a client is connected
static volatile bool s_ice_run;            // icecast push enabled (defined with its block below)
static volatile int  s_bc_src = 0;         // 0 = output bus, 1 = line INPUT ("/in" URLs)
static const char *s_bc_err = "ok";        // last MP3-path failure, for /bcast/state
static volatile uint32_t s_bc_enc_us = 0;  // smoothed encode cost per 26.1ms pass
static volatile uint32_t s_proc_us = 0;    // smoothed machine process() cost (1450us = 100%)
// PEAK-HOLD of the same measurement, cleared each time it is read. The EMA above
// smooths a transient stall into nothing, which is exactly the event we care
// about when chasing clicks: one block that overruns 1450 us IS the dropout.
// Read it, do the suspect gesture, read it again — a spike is objective evidence
// where "did that click?" is not (2026-07-25, chasing the reverb mode click).
static volatile uint32_t s_proc_pk = 0;
// audio-loop block-to-block interval, peak-held (see the comment at the sample
// site). Always on: it is one timestamp and one compare per block, and the whole
// point is to catch a stall nobody was watching for.
static int64_t  s_loop_prev = 0;
static volatile uint32_t s_loop_gap_pk = 0;
// last AUTOSAVE write duration + a count, reported so a burst can be lined up
// against an actual card write rather than guessed at
static volatile uint32_t s_save_us = 0, s_save_n = 0;
static volatile bool s_bc_srv_run = false; // listener task should keep running (user intent)
static volatile bool s_bc_srv_alive = false; // listener task currently exists

bool audio_broadcast_active(void) { return s_bc_on; }
const char *audio_broadcast_diag(void) { return s_bc_err; }
uint32_t audio_broadcast_enc_us(void) { return s_bc_enc_us; }
uint32_t audio_proc_us(void) { return s_proc_us; }
uint32_t audio_proc_peak_us(bool clear)
{
    uint32_t v = s_proc_pk;
    if (clear) s_proc_pk = 0;
    return v;
}

uint32_t audio_loop_gap_us(bool clear)
{
    uint32_t v = s_loop_gap_pk;
    if (clear) s_loop_gap_pk = 0;
    return v;
}

void audio_note_save(uint32_t us)
{
    s_save_us = us;
    s_save_n++;
}

void audio_save_stats(uint32_t *us, uint32_t *count)
{
    if (us) *us = s_save_us;
    if (count) *count = s_save_n;
}

// FX-chain meters. The measurement happens in components/fxrack (it owns the
// float scratch); only the peak-HOLD storage lives here, because /status is CORE
// and must link with every machine excluded (tools/proof_build.sh) — nothing
// pulls fxrack into that image. Same reason s_proc_pk lives here.
//
// ARMED ON DEMAND, off by default. The measurement is per-SAMPLE work in the
// shared audio path (four buffer scans per block for the stage taps, plus the
// reverb's wet peak) and Keys + FX + reverb already runs near 65% of the block
// budget — instrumentation must not be what tips it over. So: reading the meters
// arms them for ARM_MS, a poller keeps them alive, and they go quiet a few
// seconds after the last read. Same shape as the teleremote CV overrides below
// and the tuner service (off until opened) — one tick comparison per block when
// nobody is measuring.
// 4 s was sized for a script polling in a loop. A HANDS-ON test is slower — read,
// walk to the module, make the gesture, play a note — so the arm has to outlast a
// human, or the meters are asleep for the event we are trying to catch.
#define AUDIO_FX_ARM_MS 20000
static volatile TickType_t s_fx_arm_until = 0;
static volatile int s_fx_pk[AUDIO_FX_STAGES];
static volatile int s_fx_jp[AUDIO_FX_STAGES];

bool audio_fx_meters_armed(void)
{
    TickType_t u = s_fx_arm_until;
    return u != 0 && xTaskGetTickCount() < u;
}

void audio_fx_report(int stage, int pk_pct, int jp_pct)
{
    if (stage < 0 || stage >= AUDIO_FX_STAGES) return;
    if (pk_pct > s_fx_pk[stage]) s_fx_pk[stage] = pk_pct;
    if (jp_pct > s_fx_jp[stage]) s_fx_jp[stage] = jp_pct;
}

void audio_fx_meters(int *pk, int *jp, bool clear)
{
    for (int i = 0; i < AUDIO_FX_STAGES; i++) {
        if (pk) pk[i] = s_fx_pk[i];
        if (jp) jp[i] = s_fx_jp[i];
        if (clear) { s_fx_pk[i] = 0; s_fx_jp[i] = 0; }
    }
    // A CLEARING read is what an active poller does, so that is what arms the
    // measurement. A peek (clear=false) must not — /status reports fxpk on every
    // 500 ms poll and would otherwise hold the instrumentation on forever.
    if (clear) s_fx_arm_until = xTaskGetTickCount() + pdMS_TO_TICKS(AUDIO_FX_ARM_MS);
}

// reverb tank diagnostics — see audio.h. The NaN count is CUMULATIVE and never
// cleared: the question it answers is "did this ever fire", and a poll that
// cleared it would lose the one event we are hunting.
static volatile int      s_rv_wet_pk = 0;
static volatile uint32_t s_rv_nan_n  = 0;
// Reverb block cost, microseconds (the reverb's own EMA). Reported UNCONDITIONALLY
// rather than behind the meter arm: it is one store per block, and the question
// "how expensive is this mode" should not require arming anything.
static volatile int      s_rv_cost_us = 0;

void audio_rv_report(int wet_pk_pct, bool nan_flush)
{
    if (wet_pk_pct > s_rv_wet_pk) s_rv_wet_pk = wet_pk_pct;
    if (nan_flush) s_rv_nan_n++;
}

void audio_rv_cost(int us) { s_rv_cost_us = us; }

// Wet-step detector (see reverb.c rv_step_watch). Peak is peak-held and
// cleared on read; the count is cumulative and never cleared — the NaN-count
// idiom, because the state that makes the steps cannot be summoned and the
// counter must catch one that fires while nobody is looking.
static volatile int      s_rv_step_pk = 0;
static volatile uint32_t s_rv_step_n  = 0;

void audio_rv_step(int step_pk, int count)
{
    if (step_pk > s_rv_step_pk) s_rv_step_pk = step_pk;
    s_rv_step_n += (uint32_t)count;
}

void audio_rv_meters2(int *wet_pk, uint32_t *nan_count, int *cost_us, bool clear_pk)
{
    if (cost_us) *cost_us = s_rv_cost_us;
    audio_rv_meters(wet_pk, nan_count, clear_pk);
}

void audio_rv_steps(int *step_pk, uint32_t *step_count, bool clear_pk)
{
    if (step_pk) *step_pk = s_rv_step_pk;
    if (step_count) *step_count = s_rv_step_n;
    if (clear_pk) s_rv_step_pk = 0;
}

void audio_rv_meters(int *wet_pk, uint32_t *nan_count, bool clear_pk)
{
    if (wet_pk) *wet_pk = s_rv_wet_pk;
    if (nan_count) *nan_count = s_rv_nan_n;
    if (clear_pk) s_rv_wet_pk = 0;
    // the wet peak rides the same arm as the stage taps; the NaN COUNT does not
    // (it is one comparison that was already in the guard, and it must catch a
    // flush that happens when nobody is looking)
    s_fx_arm_until = xTaskGetTickCount() + pdMS_TO_TICKS(AUDIO_FX_ARM_MS);
}

// Lazily allocate the ~176 KB PSRAM ring shared by the :8000 listener and the
// icecast push. Allocated on first streaming use (broadcast is off at boot),
// then kept for the session — freeing it would race the audio-task writer, and
// PSRAM is abundant. The INTERNAL-RAM cost the tracker cares about is the task
// stack + send buffer, which ARE released on teardown, not this ring.
static bool bc_ring_ensure(void)
{
    if (s_bc_ring) return true;
    s_bc_ring = heap_caps_malloc((size_t)BC_FRAMES * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    return s_bc_ring != NULL;
}

static void broadcast_push(const int32_t *out, int frames)
{
    if (!s_bc_on || !s_bc_ring) return;
    for (int f = 0; f < frames; f++) {
        // ring full: the oldest frame is simply overwritten. s_bc_r belongs to the
        // READER (it snaps forward) — two tasks incrementing it raced (#5)
        uint32_t idx = (s_bc_w % BC_FRAMES) * 2;
        s_bc_ring[idx] = (int16_t)(out[f * 2] >> 16);
        s_bc_ring[idx + 1] = (int16_t)(out[f * 2 + 1] >> 16);
        s_bc_w++;
    }
}

static void bc_put_le32(uint8_t *p, uint32_t v){ p[0]=v; p[1]=v>>8; p[2]=v>>16; p[3]=v>>24; }
static void bc_put_le16(uint8_t *p, uint16_t v){ p[0]=v; p[1]=v>>8; }

// Encode the broadcast ring as MONO 96k MP3 into `sock` until the socket
// errors or `run` (optional) goes false. Caller owns/claims the ring
// (s_bc_on) and closes the socket. MONO 96k: measured 2026-07-16 — stereo's
// subband+MDCT is PSRAM-cache-bound at ~34 ms per 26.1 ms pass (-O3 bought
// 3%); mono halves the DSP AND the hot working set, and 96k iterates the
// quantizer less than 64k. Shared by the port-8000 listener stream AND the
// icecast push client.
static void bc_stream_mp3(int sock, volatile bool *run)
{
    shine_config_t cfg;
    cfg.wave.channels = PCM_MONO;
    cfg.wave.samplerate = 44100;
    shine_set_config_mpeg_defaults(&cfg.mpeg);
    cfg.mpeg.mode = MONO;
    cfg.mpeg.bitr = 96;
    shine_t enc = shine_initialise(&cfg);
    if (!enc) { ESP_LOGE("BCAST", "shine init failed"); s_bc_err = "shine-init"; return; }
    int pass = shine_samples_per_pass(enc);              // 1152 @ MPEG-1
    // PSRAM: internal RAM is NOT reliably available while radio's helix path
    // is live (bench-caught: pcm-alloc failed on 4.6 KB)
    int16_t *pcm = heap_caps_malloc((size_t)pass * sizeof(int16_t),
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!pcm) { ESP_LOGE("BCAST", "pcm alloc failed"); s_bc_err = "pcm-alloc"; shine_close(enc); return; }
    s_bc_err = "ok";
    bool ok = true;
    while (ok && (!run || *run)) {
        if (s_bc_w - s_bc_r > BC_FRAMES) s_bc_r = s_bc_w - BC_FRAMES;   // overrun: skip to the oldest kept
        if (s_bc_w - s_bc_r < (uint32_t)pass) { vTaskDelay(pdMS_TO_TICKS(10)); continue; }
        for (int f = 0; f < pass; f++) {                 // stereo bus -> mono mid
            uint32_t idx = (s_bc_r % BC_FRAMES) * 2;
            pcm[f] = (int16_t)(((int32_t)s_bc_ring[idx] + s_bc_ring[idx + 1]) >> 1);
            s_bc_r++;
        }
        int written = 0;
        int64_t t0 = esp_timer_get_time();
        uint8_t *frame = shine_encode_buffer_interleaved(enc, pcm, &written);
        uint32_t us = (uint32_t)(esp_timer_get_time() - t0);
        s_bc_enc_us = s_bc_enc_us ? (s_bc_enc_us * 7 + us) / 8 : us;
        if (written > 0 && send(sock, frame, written, 0) < 0) ok = false;
    }
    free(pcm);
    shine_close(enc);
}

static void broadcast_server_task(void *pv)
{
    // sbuf = the :8000 WAV send-staging buffer. PSRAM, not DMA: send() copies it
    // into the lwip pbuf, so it never needs INTERNAL/DMA RAM — keep it off the
    // internal heap the tracker's render stack competes for. The ring is PSRAM
    // too (bc_ring_ensure). The only internal-RAM this feature costs is this
    // task's 12 KB stack, released when the task exits (audio_broadcast_set_enabled).
    int16_t *sbuf = heap_caps_malloc(1024 * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (!bc_ring_ensure() || !sbuf) {
        ESP_LOGE("BCAST", "alloc failed");
        if (sbuf) heap_caps_free(sbuf);
        s_bc_srv_alive = false; s_bc_srv_run = false;
        vTaskDelete(NULL); return;
    }

    // WAIT for the network: enable can race a not-yet-connected radio — calling
    // socket() before the TCP/IP stack is up asserts (Invalid mbox).
    // isWiFiConnected() implies tcpip_adapter_init + GOT_IP are done. Bail early
    // if the user disabled us while we waited.
    while (s_bc_srv_run && !isWiFiConnected()) vTaskDelay(pdMS_TO_TICKS(200));
    if (!s_bc_srv_run) { heap_caps_free(sbuf); s_bc_srv_alive = false; vTaskDelete(NULL); return; }

    // streaming WAV header: 16-bit 44.1k stereo, max sizes so players keep going
    uint8_t wav[44] = {0};
    memcpy(wav, "RIFF", 4);      bc_put_le32(wav + 4, 0xFFFFFFFF);
    memcpy(wav + 8, "WAVE", 4);  memcpy(wav + 12, "fmt ", 4);
    bc_put_le32(wav + 16, 16);   bc_put_le16(wav + 20, 1);   bc_put_le16(wav + 22, 2);
    bc_put_le32(wav + 24, 44100); bc_put_le32(wav + 28, 44100 * 4);
    bc_put_le16(wav + 32, 4);    bc_put_le16(wav + 34, 16);
    memcpy(wav + 36, "data", 4); bc_put_le32(wav + 40, 0xFFFFFFFF);

    static const char HDR[] = "HTTP/1.0 200 OK\r\nContent-Type: audio/wav\r\n"
                              "Connection: close\r\nAccess-Control-Allow-Origin: *\r\n\r\n";
    static const char HDR_MP3[] = "HTTP/1.0 200 OK\r\nContent-Type: audio/mpeg\r\n"
                                  "icy-name: strampler live\r\nicy-br: 96\r\n"
                                  "Connection: close\r\nAccess-Control-Allow-Origin: *\r\n\r\n";

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) {
        ESP_LOGE("BCAST", "socket failed");
        heap_caps_free(sbuf); s_bc_srv_alive = false; s_bc_srv_run = false;
        vTaskDelete(NULL); return;
    }
    int yes = 1; setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    // accept() timeout so the loop wakes ~2x/s to notice s_bc_srv_run going
    // false (disable) and tear down instead of blocking forever.
    struct timeval atv = { .tv_sec = 0, .tv_usec = 500000 };
    setsockopt(srv, SOL_SOCKET, SO_RCVTIMEO, &atv, sizeof(atv));
    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET; sa.sin_port = htons(BC_PORT); sa.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(srv, (struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(srv, 1) < 0) {
        ESP_LOGE("BCAST", "bind/listen failed"); close(srv);
        heap_caps_free(sbuf); s_bc_srv_alive = false; s_bc_srv_run = false;
        vTaskDelete(NULL); return;
    }
    ESP_LOGI("BCAST", "output broadcast on :%d (http://<ip>:%d/)", BC_PORT, BC_PORT);

    while (s_bc_srv_run) {
        int cl = accept(srv, NULL, NULL);
        if (cl < 0) { continue; }   // accept timeout / error: re-check run flag
        if (s_ice_run) {   // the icecast push owns the ring — refuse listeners
            static const char BUSY[] = "HTTP/1.0 503 Busy\r\n\r\nicecast push active\n";
            send(cl, BUSY, strlen(BUSY), 0);
            close(cl);
            continue;
        }

        // read the request line just far enough to route: ".mp3" -> encoder
        // (else the original WAV stream), "/in" -> tap the line INPUT instead
        // of the output bus (module as a streaming bridge: mixer -> internet)
        bool want_mp3 = false, want_in = false;
        {
            struct timeval tv = { .tv_sec = 0, .tv_usec = 500000 };
            setsockopt(cl, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            char req[160];
            int rn = recv(cl, req, sizeof(req) - 1, 0);
            if (rn > 0) {
                req[rn] = 0;
                char *eol = strpbrk(req, "\r\n");
                if (eol) *eol = 0;
                want_mp3 = strstr(req, ".mp3") != NULL;
                want_in  = strstr(req, "/in") != NULL;
            }
        }

        s_bc_src = want_in ? 1 : 0;
        s_bc_w = s_bc_r = 0;
        s_bc_on = true;
        // a stalled listener must not hold the task (and its 12 KB stack) in a
        // blocked send forever, and a disable must end the stream (09-16 1.5, #2)
        {
            struct timeval stv = { .tv_sec = 2, .tv_usec = 0 };
            setsockopt(cl, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));
        }

        if (want_mp3) {
            if (send(cl, HDR_MP3, strlen(HDR_MP3), 0) > 0)
                bc_stream_mp3(cl, &s_bc_srv_run);
        } else {
            bool ok = send(cl, HDR, strlen(HDR), 0) > 0 && send(cl, wav, 44, 0) > 0;
            while (ok && s_bc_srv_run) {
                int fr = 0;
                if (s_bc_w - s_bc_r > BC_FRAMES) s_bc_r = s_bc_w - BC_FRAMES;   // overrun (#5)
                while (fr < 1024 && s_bc_r < s_bc_w) {
                    uint32_t idx = (s_bc_r % BC_FRAMES) * 2;
                    sbuf[fr * 2] = s_bc_ring[idx]; sbuf[fr * 2 + 1] = s_bc_ring[idx + 1];
                    s_bc_r++; fr++;
                }
                if (fr > 0) { if (send(cl, sbuf, fr * 4, 0) < 0) ok = false; }
                else vTaskDelay(1);   // pdMS_TO_TICKS(8) is ZERO at 100 Hz: it spun (#2)
            }
        }
        s_bc_on = false;
        close(cl);
    }
    // disabled (s_bc_srv_run went false): drop the listener + its INTERNAL send
    // buffer + 12 KB stack back to the heap the tracker needs. The PSRAM ring
    // stays (see bc_ring_ensure).
    close(srv);
    heap_caps_free(sbuf);
    s_bc_srv_alive = false;
    ESP_LOGI("BCAST", "broadcast server stopped (freed internal RAM)");
    vTaskDelete(NULL);
}

// ---- trig edge acquisition ----------------------------------------------------
// The audio task samples the trig pins once per block (0.726 ms), so a real
// ~1 ms eurorack gate and a floating-input glitch are indistinguishable at
// the sample level — no block-counted debounce can separate them (HANDOFF:
// TG_DEBOUNCE 2 drops short gates; 1 lets a floating TR2 toggle the loop).
// An edge ISR measures the true LOW width instead: gate-assert edges are
// timestamped and validated at >= TRIG_MIN_US, and the audio task publishes
// one machine_io_t.trig_rising bit per validated assert — a 1 ms gate can no
// longer fall between block samples, and sub-100 us noise never registers.
#define TRIG_MIN_US 200
// 32-bit stamps: one load is atomic, so the audio task can never read a torn
// value the ISR is writing (an int64 is two loads — review #6). Unsigned
// differences wrap cleanly; the period is ~71 min.
static volatile uint32_t s_trig_t_assert[2] = {0, 0};   // stamp of last assert edge
static volatile bool    s_trig_low[2] = {false, false}; // ISR's view of the line
static volatile bool    s_trig_pulse[2] = {false, false}; // completed valid pulse

static void IRAM_ATTR trig_isr(void *arg)
{
    int t = (int)(intptr_t)arg;
    uint32_t now = (uint32_t)esp_timer_get_time();
    if (gpio_get_level(t ? TRIG1_PIN : TRIG0_PIN) == 0) {   // assert (active low)
        s_trig_t_assert[t] = now;
        s_trig_low[t] = true;
    } else if (s_trig_low[t]) {                              // release: validate
        s_trig_low[t] = false;
        if ((uint32_t)(now - s_trig_t_assert[t]) >= TRIG_MIN_US) s_trig_pulse[t] = true;
    }
}

// one rising bit per validated assert: sticky completed pulses OR a gate
// still held past the validation width; s_rep_t de-dupes by assert stamp
static uint8_t trig_rising_bits(void)
{
    static uint32_t s_rep_t[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};   // "none reported yet"
    uint32_t now = (uint32_t)esp_timer_get_time();
    uint8_t bits = 0;
    for (int t = 0; t < 2; t++) {
        uint32_t ta = s_trig_t_assert[t];
        bool valid = s_trig_pulse[t] ||
                     (s_trig_low[t] && (uint32_t)(now - ta) >= TRIG_MIN_US);
        s_trig_pulse[t] = false;
        if (valid && ta != s_rep_t[t]) {
            bits |= (uint8_t)(1 << t);
            s_rep_t[t] = ta;
        }
    }
    return bits;
}

// global output mute (OTA): request flag + its slewed gain. Written from the
// httpd task, read only by the audio task — a plain bool is fine here.
static volatile bool s_mute_req = false;
static float s_out_mute_g = 1.0f;
void audio_output_mute(bool on) { s_mute_req = on; }
// the last thing before esp_restart(): the fade has run, now the DAC itself (spi_per.c)
void audio_restart_mute(void) { s_mute_req = true; codec_dac_mute(true); }

// DIAGNOSTIC (2026-12-10): smoothed x256 cost of the loop outside process():
// [0] top..i2s_read  [1] i2s_read call  [2] read..process  [3] process..i2s_write  [4] i2s_write call
volatile uint32_t g_audio_ovh[5];
// blocks completed since boot. ON TIME = 44100 / 32 = 1378.1 a second; fewer means
// the loop is running late and the I2S ring is replaying stale buffers (2026-12-10).
static volatile uint32_t s_audio_blocks;
uint32_t audio_blocks(void) { return s_audio_blocks; }
static volatile audio_underrun_t s_und;
void audio_underruns(audio_underrun_t *out) { *out = s_und; }
#define AUDIO_PREFILL 11
#define OVH(i, d) g_audio_ovh[i] += ((int32_t)((uint32_t)(d) * 256u) - (int32_t)g_audio_ovh[i]) / 256
static void audio_task(void *pvParams)
{
    int32_t out[BUF_SZ], in[BUF_SZ];
    size_t nb;
    uint16_t ctrlData[8];
    machine_io_t io = {0};

    // PRE-FILL THE OUTPUT (2026-12-13). The loop is paced by the INPUT: it reads a block, makes one, writes one, so
    // the output buffer holds only what was in it when the loop began, plus whatever past stalls have left there,
    // and that is all the lateness the loop can ever absorb. Started empty, a pass a millisecond late was an
    // underrun (a click) however deep the buffer was configured. Eleven blocks of silence first: 8 ms in hand
    // from the first block, for 8 ms of output latency (the buffer holds twelve).
    memset(out, 0, sizeof(out));
    for (int i = 0; i < AUDIO_PREFILL; i++) i2s_write(I2S_NUM_0, out, BUF_SZ * 4, &nb, portMAX_DELAY);

    for (;;)
    {

        int64_t ov0 = esp_timer_get_time();
        s_audio_blocks++;
        // get control data
        xQueueReceive(control_queue, &ctrlData, 0);

        // machine I/O snapshot (teleremote CV overrides substitute for the
        // ADC while fresh — both views, so legacy cv_raw readers agree)
        TickType_t cvnow = xTaskGetTickCount();
        for (int i = 0; i < 8; i++) {
            if (cvnow < s_remote_cv_until[i]) {
                io.cv[i] = s_remote_cv_val[i];
                io.cv_raw[i] = s_remote_cv_val[i];
            } else {
                io.cv[i] = cv_corrected(i, ctrlData);
                io.cv_raw[i] = ctrlData[i];
            }
        }
        io.trig_level = (gpio_get_level(TRIG0_PIN) ? 1 : 0) | (gpio_get_level(TRIG1_PIN) ? 2 : 0);
        io.trig_rising = trig_rising_bits();
        // merge teleremote soft pulses (assert = pull low, like the jacks);
        // a soft assert edge also counts as a validated rising event
        static uint8_t s_soft_prev = 0;
        TickType_t now = xTaskGetTickCount();
        uint8_t soft = (now < s_remote_trig_until[0] ? 1 : 0) |
                       (now < s_remote_trig_until[1] ? 2 : 0);
        io.trig_level &= (uint8_t)~soft;
        io.trig_rising |= (uint8_t)(soft & ~s_soft_prev);
        s_soft_prev = soft;

        // v0/v1 names are pushed by the machine via audio_status_set_voices()
        portENTER_CRITICAL(&_status_mux);
        for (int i = 0; i < 8; i++) _audio_status.cv[i] = io.cv[i];
        _audio_status.trig = io.trig_level;
        portEXIT_CRITICAL(&_status_mux);

        // always read I2S to drain the RX buffer; route to machine or recording
        int64_t ov1 = esp_timer_get_time();
        i2s_read(I2S_NUM_0, in, 256, &nb, portMAX_DELAY);
        int64_t ov2 = esp_timer_get_time();
        const machine_t *m = machine_active();
        // beat listener: core input tap like the recorder's, runs every block
        // regardless of machine (OFF = one branch). Runs BEFORE the machine so
        // this block's synthesized clock level is what the machine consumes.
        beatlisten_push(in);
        // a SYNC signal on the line input is a clock, not audio: gone from the block before anything else
        // reads it (12-12). The recorder's tap sits after it for that reason.
        beatlisten_blank(in);
        // a machine that feeds the recorder itself (Tape's card takes) gets no
        // second copy of the block from here — see machine_t.feeds_recorder
        if (recording_is_active() && !s_bounce && !(m && m->feeds_recorder))
            recording_push(in);
        // chromatic tuner: the same core input tap, OFF by default (one branch)
        tuner_push(in);
        // the CORE clock: one detector for the whole module, ticked here so the
        // machine reads this block's lock/phase (clock.h, 2026-09-08)
        clock_core_block(&io, MACHINE_BLOCK / 2);

        // AUDIO-LOOP GAP — the peak interval between consecutive blocks. `aus`
        // times how long process() TAKES, which cannot see the task being LATE:
        // when something else blocks the audio task (an SD write under sd_lock, or
        // an internal-flash write, which disables the instruction cache and halts
        // every task not in IRAM) process() still measures fast and the audio
        // still drops out. Measured 2026-07-26 chasing the burst Arlo hears ~1 s
        // after ANY edit gesture: auspk stayed at 1200 us of a 1450 us budget
        // while the burst was plainly audible. One block is ~1450 us, so anything
        // much above that is starvation, and the excess is how long we were gone.
        {
            int64_t now = esp_timer_get_time();
            if (s_loop_prev) {
                uint32_t gap = (uint32_t)(now - s_loop_prev);
                if (gap > s_loop_gap_pk) s_loop_gap_pk = gap;
            }
            s_loop_prev = now;
        }

        // machine.h promises process() a pre-zeroed out[]; until 2026-10-06 it
        // only held when NO machine was active, so a machine that skipped a
        // block got its previous one back (hostsim). 512 bytes, well under 1 us.
        memset(out, 0, sizeof(out));
        if (m) {
            int64_t pt0 = esp_timer_get_time();
            m->process(out, in, &io);                    // includes the machine's FX chain
            uint32_t pus = (uint32_t)(esp_timer_get_time() - pt0);
            OVH(2, pt0 - ov2); ov2 = pt0 + pus;
            s_proc_us = s_proc_us ? (s_proc_us * 7 + pus) / 8 : pus;   // EMA; 1450us = 100%
            if (pus > s_proc_pk) s_proc_pk = pus;                       // peak-hold (see above)
        }
        machine_block_done();   // the block handshake (machine_block_wait)

        // BOUNCE tap: capture the machine's output HERE (before clock-out
        // overwrites a channel), so a bounce is the pure musical signal
        if (recording_is_active() && s_bounce)
            recording_push(out);
        if (s_bounce && s_bounce_left && recording_is_active() && --s_bounce_left == 0) recording_finish();
        // a bounce that ended ON ITS OWN (card full, write error) left s_bounce
        // set: later Sampler takes then recorded the output tap as BNC_ and a
        // new bounce was refused until a stop (1.6). Drop it once its take ends.
        if (s_bounce) {
            if (recording_is_active()) s_bounce_live = true;
            else if (s_bounce_live && !recording_is_prepared()) { s_bounce = false; s_bounce_live = false; }
        }

        // optional clock OUT: overwrite one channel with beat pulses
        beatlisten_out_render(out);

        // rough STEREO VU: decayed per-block peak per channel (16-bit
        // magnitude >> 7 => 0..255), order inL/inR/outL/outR. A "is signal
        // arriving / leaving, and on which side" meter, no more.
        {
            static uint8_t vu[4] = {0};
            int32_t pk[4] = {0};
            for (int i = 0; i < BUF_SZ; i += 2) {
                int32_t il = in[i] >> 16, ir = in[i + 1] >> 16;
                int32_t ol = out[i] >> 16, orr = out[i + 1] >> 16;
                if (il < 0) il = -il;
                if (ir < 0) ir = -ir;
                if (ol < 0) ol = -ol;
                if (orr < 0) orr = -orr;
                if (il > pk[0]) pk[0] = il;
                if (ir > pk[1]) pk[1] = ir;
                if (ol > pk[2]) pk[2] = ol;
                if (orr > pk[3]) pk[3] = orr;
            }
            portENTER_CRITICAL(&_status_mux);
            for (int k = 0; k < 4; k++) {
                uint8_t n = (uint8_t)(pk[k] >> 7 > 255 ? 255 : pk[k] >> 7);
                vu[k] = n > vu[k] ? n : (uint8_t)((vu[k] * 15) >> 4);   // fast up, decayed down
                _audio_status.vu[k] = vu[k];
            }
            portEXIT_CRITICAL(&_status_mux);
        }

        broadcast_push(s_bc_src ? in : out, BUF_SZ / 2);   // live stream tap: output bus or line-in

        // GLOBAL OUTPUT MUTE — used by the OTA handler so a flash doesn't dump
        // garbage/half-processed audio into the rack while the image streams in
        // and the device reboots (Arlo 2026-07-25). Slewed (~2 ms) so the mute
        // itself is a fade, not a click. Costs one compare per block when idle.
        if (s_mute_req || s_out_mute_g < 0.9999f) {
            float t = s_mute_req ? 0.0f : 1.0f;
            for (int i = 0; i < BUF_SZ; i += 2) {
                s_out_mute_g += (t - s_out_mute_g) * 0.01f;
                out[i]     = ((int32_t)((float)(int16_t)(out[i] >> 16)     * s_out_mute_g)) << 16;
                out[i + 1] = ((int32_t)((float)(int16_t)(out[i + 1] >> 16) * s_out_mute_g)) << 16;
            }
        }
        int64_t ov3 = esp_timer_get_time();
        i2s_write(I2S_NUM_0, out, BUF_SZ * 4, &nb, portMAX_DELAY);
        const int64_t ov4 = esp_timer_get_time();
        OVH(0, ov1 - ov0); OVH(1, ov2 > ov1 ? 0 : 0); OVH(3, ov3 - ov2); OVH(4, ov4 - ov3);
        {   // the underrun recorder (audio.h)
            // (slack in 1/8 us. A pass earns 726.5 us, a hair over the true 725.62: the codec's clock and this one differ
            //  by some ppm, and at exactly a block the model drained in seconds and counted 795 underruns in 45 s that were not)
            // The model: `have` is what the output holds, `room` the most it can (what the loop started with, grown
            // by every underrun since: silence played while the input piled up, which then comes through as extra fill).
            enum { SLK_MAX = 8700 * 8 };
            static int32_t s_room = AUDIO_PREFILL * 5805, s_slack = AUDIO_PREFILL * 5805; static int64_t s_pass0; static uint32_t s_mx[4];
            const uint32_t sg[4] = { (uint32_t)(ov1 - ov0), (uint32_t)(ov2 - ov1), (uint32_t)(ov3 - ov2), (uint32_t)(ov4 - ov3) };
            for (int i = 0; i < 4; i++) if (sg[i] > s_mx[i]) s_mx[i] = sg[i];
            if (s_pass0 && und_log_left) {   // see und_log
                uint16_t *e = und_log[und_log_i]; und_log_i = (und_log_i + 1) % 128;
                uint32_t iv = (uint32_t)(ov0 - s_pass0);
                e[0] = iv > 65535 ? 65535 : iv; for (int i = 0; i < 4; i++) e[1 + i] = sg[i] > 65535 ? 65535 : sg[i];
                if (und_log_left < 1000) und_log_left--;
            }
            if (s_pass0) {
                s_slack += 5812 - 8 * (int32_t)(ov0 - s_pass0);
                if (s_slack >= s_room) { s_slack = s_room; for (int i = 0; i < 4; i++) s_mx[i] = sg[i]; }
                else if (s_slack < 0) {
                    s_und.n++; s_und.us += (uint32_t)(-s_slack / 8); s_und.at_ms = (uint32_t)(ov0 / 1000);
                    if (und_log_left == 1000) und_log_left = 80;
                    for (int i = 0; i < 4; i++) { s_und.seg[i] = s_mx[i]; s_mx[i] = 0; }
                    s_room -= s_slack; if (s_room > SLK_MAX) s_room = SLK_MAX;
                    s_slack = 0;
                }
            }
            s_und.room_us = (uint32_t)(s_room / 8); s_und.have_us = (uint32_t)(s_slack / 8);
            s_pass0 = ov0;
        }
    }
}

void initAudio(void)
{
    control_queue = xQueueCreate(10, sizeof(uint16_t) * 8);
    initSpiPer(control_queue);
    init_i2s();
    recording_init();
    beatlisten_init();
    // trig edge ISRs (service may already be installed by the encoder init)
    esp_err_t ie = gpio_install_isr_service(0);
    if (ie != ESP_OK && ie != ESP_ERR_INVALID_STATE)
        ESP_LOGE("AUDIO", "gpio isr service: %d", ie);
    gpio_set_intr_type(TRIG0_PIN, GPIO_INTR_ANYEDGE);
    gpio_set_intr_type(TRIG1_PIN, GPIO_INTR_ANYEDGE);
    gpio_isr_handler_add(TRIG0_PIN, trig_isr, (void *)0);
    gpio_isr_handler_add(TRIG1_PIN, trig_isr, (void *)1);
    ESP_LOGI("AUDIO", "Starting audio task");
    // (4096 until 12-20: Groove overflowed it on the unit, a hang with no reboot. 6144 leaves room; watch `astk` in /status.)
    xTaskCreatePinnedToCore(audio_task, "audio_task", 6144, NULL, 23, &audio_task_h, 1);
}

// Enable/disable the port-8000 output-broadcast listener. OFF by default: its
// 12 KB task stack is INTERNAL RAM, which permanently shrank the heap the
// tracker's render task needs — enabling only on demand hands that block back.
// Idempotent; safe only AFTER initWifi() (the task calls socket()/isWiFiConnected()).
// The task self-frees its stack + send buffer on disable (see broadcast_server_task).
bool audio_broadcast_enabled(void) { return s_bc_srv_run; }

void audio_broadcast_set_enabled(bool on)
{
    if (on) {
        if (s_bc_srv_run) return;                     // already up
        // an off-then-on while the old task is still tearing down used to be
        // dropped (the new one never started): give it a moment to go (#2)
        for (int i = 0; i < 30 && s_bc_srv_alive; i++) vTaskDelay(pdMS_TO_TICKS(100));
        if (s_bc_srv_alive) { ESP_LOGW("BCAST", "old server still stopping — enable dropped"); return; }
        s_bc_srv_run = true;
        s_bc_srv_alive = true;
        if (xTaskCreate(broadcast_server_task, "bc_srv", 12288, NULL, 5, NULL) != pdPASS) {
            s_bc_srv_run = false; s_bc_srv_alive = false;
            ESP_LOGE("BCAST", "task create failed (heap?)");
        }
    } else {
        s_bc_srv_run = false;   // the task closes its socket, frees RAM, self-deletes
    }
}

// ---- icecast PUSH: the module as a SOURCE CLIENT (broadcast v2) --------------
// Streams the same shine MONO 96k MP3 to an icecast mountpoint via the legacy
// SOURCE handshake (icecast2 + compatibles). One push at a time, mutually
// exclusive with a port-8000 listener (one ring, one consumer). Reconnects
// with backoff while enabled; stop is user intent (s_ice_run). Task exists
// only while enabled — created by audio_icepush_start (httpd context, so the
// network is up; the post-initWifi rule is satisfied by construction).
// s_ice_run (user intent) is declared with the broadcast globals above —
// the accept loop reads it to refuse listeners while a push owns the ring.
static volatile bool s_ice_up = false;     // handshake accepted, streaming
static volatile bool s_ice_alive = false;  // task exists
static char s_ice_host[64], s_ice_mount[48], s_ice_pass[48], s_ice_name[48];
static int  s_ice_port = 8000;
static char s_ice_err[64] = "";
static volatile uint32_t s_ice_retries = 0;

bool audio_icepush_running(void)   { return s_ice_run; }
bool audio_icepush_connected(void) { return s_ice_up; }
const char *audio_icepush_err(void){ return s_ice_err; }
uint32_t audio_icepush_retries(void){ return s_ice_retries; }

static void icepush_task(void *pv)
{
    (void)pv;
    while (s_ice_run) {
        struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM };
        struct addrinfo *res = NULL;
        char ports[8]; snprintf(ports, sizeof(ports), "%d", s_ice_port);
        if (getaddrinfo(s_ice_host, ports, &hints, &res) != 0 || !res) {
            snprintf(s_ice_err, sizeof(s_ice_err), "dns fail: %.40s", s_ice_host);
            s_ice_retries++; vTaskDelay(pdMS_TO_TICKS(3000)); continue;
        }
        int sk = socket(res->ai_family, res->ai_socktype, 0);
        if (sk < 0) { freeaddrinfo(res); snprintf(s_ice_err, sizeof(s_ice_err), "socket fail"); vTaskDelay(pdMS_TO_TICKS(3000)); continue; }
        struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
        setsockopt(sk, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(sk, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        int rc = connect(sk, res->ai_addr, res->ai_addrlen);
        freeaddrinfo(res);
        if (rc < 0) {
            close(sk); snprintf(s_ice_err, sizeof(s_ice_err), "connect refused");
            s_ice_retries++; vTaskDelay(pdMS_TO_TICKS(3000)); continue;
        }

        // SOURCE handshake with Basic auth (user is always "source")
        char up[64], b64[96]; size_t b64n = 0;
        snprintf(up, sizeof(up), "source:%s", s_ice_pass);
        mbedtls_base64_encode((unsigned char *)b64, sizeof(b64) - 1, &b64n,
                              (const unsigned char *)up, strlen(up));
        b64[b64n] = 0;
        char req[384];
        snprintf(req, sizeof(req),
                 "SOURCE %s HTTP/1.0\r\n"
                 "Authorization: Basic %s\r\n"
                 "Content-Type: audio/mpeg\r\n"
                 "Ice-Name: %s\r\n"
                 "Ice-Public: 0\r\n"
                 "Ice-Audio-Info: bitrate=96;channels=1;samplerate=44100\r\n\r\n",
                 s_ice_mount, b64, s_ice_name[0] ? s_ice_name : "strampler");
        char resp[128] = {0};
        bool shook = send(sk, req, strlen(req), 0) > 0 &&
                     recv(sk, resp, sizeof(resp) - 1, 0) > 0 &&
                     strstr(resp, " 200 ") != NULL;
        if (!shook) {
            close(sk); snprintf(s_ice_err, sizeof(s_ice_err), "handshake refused (auth/mount?)");
            s_ice_retries++; vTaskDelay(pdMS_TO_TICKS(3000)); continue;
        }
        if (s_bc_on) {   // a :8000 listener owns the ring — wait, don't fight
            close(sk); snprintf(s_ice_err, sizeof(s_ice_err), "listener active on :8000");
            vTaskDelay(pdMS_TO_TICKS(2000)); continue;
        }
        s_bc_src = 0;
        s_bc_w = s_bc_r = 0;
        s_bc_on = true;
        s_ice_up = true;
        s_ice_err[0] = 0;
        bc_stream_mp3(sk, &s_ice_run);
        s_ice_up = false;
        s_bc_on = false;
        close(sk);
        if (s_ice_run) {   // dropped by the server/network — back off + retry
            snprintf(s_ice_err, sizeof(s_ice_err), "reconnecting");
            s_ice_retries++;
            vTaskDelay(pdMS_TO_TICKS(2000));
        }
    }
    s_ice_err[0] = 0;
    s_ice_alive = false;
    vTaskDelete(NULL);
}

int audio_icepush_start(const char *host, int port, const char *mount,
                        const char *pass, const char *name)
{
    if (s_ice_run || s_ice_alive) return -1;           // already pushing
    if (!host || !host[0] || !mount || !mount[0]) return -2;
    strlcpy(s_ice_host, host, sizeof(s_ice_host));
    s_ice_port = (port > 0 && port < 65536) ? port : 8000;
    if (mount[0] != '/') snprintf(s_ice_mount, sizeof(s_ice_mount), "/%s", mount);
    else                 strlcpy(s_ice_mount, mount, sizeof(s_ice_mount));
    strlcpy(s_ice_pass, pass ? pass : "", sizeof(s_ice_pass));
    strlcpy(s_ice_name, name ? name : "", sizeof(s_ice_name));
    // the push reads the shared PSRAM ring; broadcast may be off (ring not yet
    // allocated), so ensure it before the writer (broadcast_push) or reader touch it.
    if (!bc_ring_ensure()) { snprintf(s_ice_err, sizeof(s_ice_err), "no ram for ring"); return -3; }
    s_ice_retries = 0;
    s_ice_err[0] = 0;
    s_ice_run = true;
    s_ice_alive = true;
    if (xTaskCreate(icepush_task, "icepush", 12288, NULL, 5, NULL) != pdPASS) {
        s_ice_run = false; s_ice_alive = false;
        snprintf(s_ice_err, sizeof(s_ice_err), "task create failed (heap?)");
        return -3;
    }
    return 0;
}

void audio_icepush_stop(void) { s_ice_run = false; }

// the audio task's stack: bytes never touched since boot (it overflowed under Groove 12-20)
unsigned audio_task_stack_free(void)
{
    return audio_task_h ? (unsigned)uxTaskGetStackHighWaterMark(audio_task_h) : 0u;
}
