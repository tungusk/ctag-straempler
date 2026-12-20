// M2 looper engine — 4 mono PSRAM tracks, CV-clock-synced bar-quantized
// recording. Runs entirely in the audio task's process() callback; the UI
// task pokes commands via the shared lp state (see looper_priv.h).
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <sys/stat.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "cJSON.h"
#include "fileio.h"
#include "sampfile.h"
#include "machine.h"
#include "cvsmooth.h"
#include "clock.h"
#include "audio.h"
#include "sd_lock.h"
#include "looper_priv.h"

lp_state_t lp;

// ---- clock detection ------------------------------------------------------
// tempo detection via the shared conditioned front-end (clockin_t,
// components/machine/clock.c); lp.bpm / lp.locked mirror it for the UI.
// "period" is samples per quarter. The floor-tracked Schmitt replaces the
// detector's fixed 1500/800 thresholds, which misfired on attenuated CV.
// (the detector is the CORE clock now — clock_core(), clock.h)

// clock level comes from the shared source helper (clock_source_level) —
// CV, TR (the looper masks its clock trig out of button handling) or AUDIO
// (the beat listener's synthesized grid).

// PPQ accessor for the menu (reads the core clock)
int looper_get_ppq(void) { return (int)(clock_core_ppb() + 0.5f); }

// ---- track helpers --------------------------------------------------------
static uint32_t bar_frames(void)
{
    if (!clock_core()->clk.period) return 0;
    // period is per PULSE; a 4/4 bar is 4 beats x ppb pulses each (the PPQ
    // row — Arlo's jig clocks at 8 PPQ and the old fixed-1 assumption meant
    // the looper could never lock it)
    uint32_t ppb = (uint32_t)(clock_core()->ppb + 0.5f);
    if (ppb < 1) ppb = 1;
    // the sub-frame pulse period, not the block-quantized median: a bar is
    // 16+ pulses, and the median's rounding added up to a loop ~136 frames
    // short at 120 BPM / 4 ppb (hostsim)
    float pf = clock_core_pulse_frames();
    if (pf <= 0.0f) pf = (float)clock_core()->clk.period;
    return (uint32_t)(pf * 4.0f * (float)ppb * (float)(lp.bars > 0 ? lp.bars : 1) + 0.5f);
}

static void track_start_record(lp_track_t *t)
{
    if (!t->buf) { t->state = LP_EMPTY; return; }   // a track started without RAM can't record
    t->pos = 0;
    t->len = 0;
    // synced: auto-stop after N bars; unsynced: cap at buffer length
    uint32_t bf = (lp.sync_on && lp.locked) ? bar_frames() : 0;
    if (bf == 0 || bf > LP_BUF_FRAMES) bf = LP_BUF_FRAMES;
    t->target = bf;
    t->state = LP_REC;
}

// ---- lifecycle ------------------------------------------------------------
// CV1 cutoff   CV2 resonance   CV6 level   CV7 pan  — the same wiring as before,
// now assignable. Cutoff and resonance stay on the 1V/oct jacks by default: they
// are the "patch an envelope at it" controls, not knob jobs.
// All four drive the SELECTED track (focus-style, see looper_priv.h). The two
// filter controls are live only while the bandpass is on; switched off they are
// held, so switching it on arms them where the control then sits.
static void lp_k_level(float k)  { lp.tr[lp.sel].vol    = (uint16_t)(k * 255.0f); }
static void lp_k_pan(float k)    { lp.tr[lp.sel].pan    = (uint16_t)(k * 4095.0f); }
static void lp_k_cutoff(float k) { lp.tr[lp.sel].cutoff = 295 + (uint16_t)(k * 3800.0f); }
static void lp_k_reso(float k)   { lp.tr[lp.sel].res    = 900 + (uint16_t)(k * 3000.0f); }

const pt_dest_t lp_dests[LPM_N] = {
    // 12-19 (Arlo): the module's knob order, for now: K5 level, K6 pan, K7 resonance, K8 cutoff
    [LPM_LEVEL]  = { "Track level", 4, .apply = lp_k_level  },
    [LPM_PAN]    = { "Track pan",   5, .apply = lp_k_pan    },
    [LPM_CUTOFF] = { "Cutoff",      7, .apply = lp_k_cutoff, .when = LPS_FILTER },
    [LPM_RESO]   = { "Resonance",   6, .apply = lp_k_reso,   .when = LPS_FILTER },
};

uint16_t lp_state(void)
{
    return lp.filter_on ? LPS_FILTER : 0;
}

static esp_err_t looper_start(void)
{
    // a web save that outlived the last stop() still reads lp.tr[].buf
    if (!looper_web_save_idle(0)) { ESP_LOGE("LOOPER", "web save still running"); return ESP_ERR_INVALID_STATE; }
    memset(&lp, 0, sizeof(lp));
    lp.sync_on = true;
    lp.bars = 4;
    lp.sel = 0;
    ptab_mtx_init(&lp_tab, &lp.mtx, &lp.pmx);
    bool short_pool = false;     // one track already failed after its retries
    for (int i = 0; i < LP_TRACKS; i++) {
        // four separate 705 KB blocks is tight: the machine just stopped can
        // still be releasing PSRAM from its own task for a moment — retry
        // briefly before falling back to Stub (bench 09-30)
        lp.tr[i].buf = heap_caps_malloc(LP_BUF_FRAMES * sizeof(int16_t), MALLOC_CAP_SPIRAM);
        // retry only until one track has failed: the pool is short then, and
        // 5 x 100 ms per missing track stalled the switch (G2-6)
        for (int t = 0; !lp.tr[i].buf && !short_pool && t < 5; t++) {
            vTaskDelay(pdMS_TO_TICKS(100));
            lp.tr[i].buf = heap_caps_malloc(LP_BUF_FRAMES * sizeof(int16_t), MALLOC_CAP_SPIRAM);
        }
        if (!lp.tr[i].buf) {
            short_pool = true;
            ESP_LOGE("LOOPER", "PSRAM alloc failed for track %d (free %u, largest %u)", i,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
            // four separate 705 KB blocks is tight on a split pool: run with the
            // tracks we got (a missing one refuses to record) rather than fall
            // back to Stub. Track 1 is required — the bounce lands there.
            if (i > 0) { ESP_LOGW("LOOPER", "starting without track %d", i + 1); }
            else {
                // free nothing allocated: activate() won't call stop() on a
                // failed start, and the next start's memset would drop pointers
                return ESP_ERR_NO_MEM;
            }
        }
        lp.tr[i].state = LP_EMPTY;
        lp.tr[i].vol = 255;      // unity
        lp.tr[i].pan = 2048;     // center
        lp.tr[i].cutoff = 4095;  // filter open (bright)
        lp.tr[i].res = 900;
        svf_reset(&lp.tr[i].svf);
    }
    audio_status_set_voices("looper", "");
    return ESP_OK;
}

static void looper_stop(void)
{
    // a long /looper/save copies from these buffers: never free under it
    if (!looper_web_save_idle(10000)) { ESP_LOGE("LOOPER", "web save did not finish; leaking tracks"); return; }
    for (int i = 0; i < LP_TRACKS; i++) {
        free(lp.tr[i].buf);
        lp.tr[i].buf = NULL;
    }
}

// consume a queued UI command for track i
static void apply_cmd(int i)
{
    lp_track_t *t = &lp.tr[i];
    // a save or bounce is reading this track's buffer on the UI task: a TR1
    // re-arm here zeroed len under it (divide by zero) or recorded over what
    // was being written (review #105 #106). Drop the action.
    if (lp.busy_mask & (1u << i)) { lp.cmd_action[i] = 0; lp.cmd_clear[i] = 0; return; }
    // a track started without a buffer (short PSRAM) can't record: don't arm
    // it, or it showed ARMED and then fell silently back to EMPTY (G2-6)
    if (!t->buf) { lp.cmd_action[i] = 0; lp.cmd_clear[i] = 0; return; }
    if (lp.cmd_clear[i]) {
        lp.cmd_clear[i] = 0;
        t->state = LP_EMPTY;
        t->len = t->pos = t->target = 0;
    }
    if (lp.cmd_action[i]) {
        lp.cmd_action[i] = 0;
        switch (t->state) {
            case LP_EMPTY:
                // arm: wait for the next bar boundary when synced, else record now
                if (lp.sync_on && lp.locked) t->state = LP_ARMED;
                else track_start_record(t);
                break;
            case LP_ARMED:  t->state = LP_EMPTY; break;    // cancel arm
            case LP_REC:    t->len = t->pos; t->pos = 0; t->state = LP_PLAY; break; // punch out early
            case LP_PLAY:   t->state = LP_STOP; break;
            case LP_STOP:
                // re-arm: clear the loop and record over it (the encoder-only
                // way to redo a track). Play/stop cycle: PLAY -> STOP -> re-arm
                t->len = 0; t->pos = 0;
                if (lp.sync_on && lp.locked) t->state = LP_ARMED;
                else track_start_record(t);
                break;
        }
    }
}

// ---- audio ---------------------------------------------------------------
// in/out are interleaved stereo int32 (left-justified); one MACHINE_BLOCK =
// 32 stereo frames. Mix all playing tracks to mono, fan out to both channels.
static void looper_process(int32_t out[MACHINE_BLOCK],
                           const int32_t in[MACHINE_BLOCK],
                           const machine_io_t *io)
{
    for (int i = 0; i < LP_TRACKS; i++) apply_cmd(i);

    // TR inputs are ACTIVE LOW: idle reads high (bit set), a gate pulls low.
    // Detect the falling edge (1 -> 0), prev seeded idle-high so a fresh start
    // sees no phantom edge. TR1 = context action (arm/rec/punch/stop/re-arm),
    // TR2 = play/stop on the selected lane. A trig used as the clock source is
    // masked so it doesn't double as a button.
    uint8_t clk_mask = (clock_core_src() == LP_CLK_TR1) ? 1 :
                       (clock_core_src() == LP_CLK_TR2) ? 2 : 0;
    static uint8_t prev_trig = 0x03;
    uint8_t pressed = prev_trig & (~io->trig_level) & 0x03 & ~clk_mask;
    prev_trig = io->trig_level;
    if (pressed & 1) lp.cmd_action[lp.sel] = 1;
    if (pressed & 2) {
        lp_track_t *t = &lp.tr[lp.sel];
        if (t->state == LP_PLAY) t->state = LP_STOP;
        else if (t->len > 0) { t->pos = 0; t->state = LP_PLAY; }
    }

    // MEDIAN-OF-5 (cvsmooth.h). CV6 drives a per-sample GAIN, which is the most
    // spike-exposed thing in the instrument: the ADC throws lone outliers (a channel
    // sits at a steady ~1221 and reports ONE sample of 4), and here that drops the
    // selected track to near-silence for a block and snaps back — a broadband click.
    // Identical failure mode to DoubleDecker's crossfader, which is what motivated
    // the shared helper. A median REJECTS the outlier; a slew only smears it.
    static cvmed_t s_lmed[8];
    int cvm[8];
    for (int k = 0; k < 8; k++) cvm[k] = cvmed_step(&s_lmed[k], io->cv[k]);

    // All four destinations are FOCUS-STYLE: they shape the SELECTED track and the
    // values persist per track when you move away. The matrix carries the routing,
    // the clock guard (skip_src, all eight channels rather than the two that used
    // to be hand-checked) and the ch1/2 floor tracking the >900 gate stood in for.
    //
    // Selecting another track re-arms all four, which is what the old "only
    // overwrite when the jack is actually driven (c > 0)" test was reaching for,
    // done properly: an untouched control leaves the landed-on track's stored
    // value alone, and a moving one takes over. It also now covers LEVEL and PAN,
    // which had no such guard and did slam on select.
    { int cs = clock_core_src(); lp.mtx.skip_src = (cs >= 0 && cs <= 7) ? (int8_t)cs : -1; }
    { static int s_sel_prev = -1;              // survives stop()/start() harmlessly:
      if (lp.sel != s_sel_prev) {              // cvmtx_init re-arms everything anyway
          s_sel_prev = lp.sel;
          cvmtx_rearm(&lp.mtx);
      } }
    ptab_knobs(&lp_tab, &lp.mtx, cvm);   // holds, takeover, lp_dests' apply()

    // per-block SVF coeffs for every track (cheap: 4 sinf per 1.45ms block)
    for (int i = 0; i < LP_TRACKS; i++) {
        float fc = 120.0f + ((float)lp.tr[i].cutoff / 4095.0f) * 5800.0f;  // Hz
        lp.tr[i].f = svf_coef(fc, (float)LP_RATE, 0.95f);
        lp.tr[i].q = svf_damp((float)lp.tr[i].res / 4095.0f, 0.1f, 2.0f);  // 2.0..0.1
    }

    int frames = MACHINE_BLOCK / 2;
    // CV is sampled once per block, so the old per-frame tick could only ever
    // fire on the first frame anyway — the block-level front-end keeps that
    // timing exactly. An ACCEPTED pulse shows up as a ring_n change (Schmitt
    // fires that fail the sanity gate don't count, same as before).
    // (the CORE clock is ticked before process() — clock.h); an ACCEPTED pulse
    // is a ring_n change since the previous block, exactly as before
    static uint32_t s_rn_prev = 0;
    bool clk_acc = (clock_core()->clk.ring_n != (int)s_rn_prev);
    s_rn_prev = (uint32_t)clock_core()->clk.ring_n;
    lp.bpm = clock_core()->clk.bpm;                  // mirror to the UI-facing fields
    lp.locked = clock_core()->clk.locked;            // (also reflects clock-stop promptly)

    // /status diag (the deck's house pattern): sync/lock/ppq + track states,
    // so the web can SEE why an arm is or isn't converting to a record
    {
        static int s_diag = 0;
        if (++s_diag >= 480) {              // ~350 ms cadence
            s_diag = 0;
            static const char st_ch[] = {'E', 'A', 'R', 'P', 'S'};
            char d[64];
            snprintf(d, sizeof(d), "%s%s q%d b%.1f f%lu T%c%c%c%c",
                     lp.sync_on ? "SYN " : "free ",
                     lp.locked ? "LOCK" : "----",
                     (int)(clock_core()->ppb + 0.5f), lp.bpm,
                     (unsigned long)clock_core()->raw_fires,
                     st_ch[lp.tr[0].state], st_ch[lp.tr[1].state],
                     st_ch[lp.tr[2].state], st_ch[lp.tr[3].state]);
            audio_status_set_voices("looper", d);
        }
    }

    for (int f = 0; f < frames; f++) {
        bool bar_edge = false;
        if (f == 0 && clk_acc) {
            // each clock pulse = one quarter; a bar (4/4) is every 4 pulses.
            // Armed tracks start on the next bar boundary; the record LENGTH
            // (bars) is handled separately by track_start_record's target.
            int ppb = (int)(clock_core()->ppb + 0.5f);
            if (ppb < 1) ppb = 1;
            if (clock_core()->clk.locked && (clock_core()->clk.ring_n % (4 * ppb)) == 0)
                bar_edge = true;
        }

        // mono input = (L+R)/2 from the 32-bit left-justified samples
        int32_t l = in[f * 2] >> 16;
        int32_t r = in[f * 2 + 1] >> 16;
        int16_t mono_in = (int16_t)((l + r) / 2);

        int32_t mixL = 0, mixR = 0;
        for (int i = 0; i < LP_TRACKS; i++) {
            lp_track_t *t = &lp.tr[i];

            if (t->state == LP_ARMED && bar_edge)
                track_start_record(t);

            if (t->state == LP_REC) {
                t->buf[t->pos] = mono_in;
                t->pos++;
                if (t->pos >= t->target) {
                    t->len = t->pos;
                    t->pos = 0;
                    t->state = LP_PLAY;
                }
            } else if (t->state == LP_PLAY && t->len > 0) {
                int32_t raw = t->buf[t->pos];
                if (lp.filter_on) {                                    // bandpass SVF
                    float bp;
                    svf_step(&t->svf, (float)raw, t->f, t->q, NULL, &bp, NULL);
                    raw = (int32_t)bp;                                 // truncation, not a round
                }
                int32_t s = (raw * t->vol) >> 8;                       // level
                mixL += (s * (4095 - t->pan)) >> 12;                   // linear pan
                mixR += (s * t->pan) >> 12;
                t->pos++;
                if (t->pos >= t->len) t->pos = 0;
            }
        }

        if (lp.monitor) { mixL += mono_in; mixR += mono_in; }

        if (mixL > 32767) mixL = 32767; else if (mixL < -32768) mixL = -32768;
        if (mixR > 32767) mixR = 32767; else if (mixR < -32768) mixR = -32768;
        out[f * 2]     = mixL << 16;
        out[f * 2 + 1] = mixR << 16;
    }
}

// Save a track's RAM loop to the SD library as LOOP_NNNN.RAW + .JSN sidecar,
// in the same stereo-packed int32 format the recording service writes (mono
// duplicated L=R), so the samplers can load it and it survives reboot. Runs on
// the UI task (explicit action); playback keeps reading the buffer read-only.
static int save_track_inner(int i)
{
    if (i < 0 || i >= LP_TRACKS) return -1;
    lp_track_t *t = &lp.tr[i];
    if (t->len == 0 || !t->buf) return -1;
    // hold the track still for the write: apply_cmd ignores it while busy, and
    // the block wait means a command already in flight has landed (#105)
    lp.busy_mask |= (uint8_t)(1u << i);
    machine_block_wait();
    if (t->len == 0 || !(t->state == LP_PLAY || t->state == LP_STOP)) {
        lp.busy_mask &= (uint8_t)~(1u << i);
        return -1;                            // re-armed before we got it
    }

    char name[16], path[48];
    // saves land SORTED in usr/LOOPS (folder org); numbering = one readdir
    // MAX pass across every pool folder so legacy flat LOOP_ files count
    // 8 chars, not 9: this build is FATFS_LFN_NONE (8.3 only), so the
    // original "LOOP_%04d" stem could never be created — fopen failed on
    // every save and the path shipped unexercised. LOOP%04d matches the
    // REC_%04d width convention.
    snprintf(name, sizeof(name), "LOOP%04d", sample_next_index("LOOP"));
    snprintf(path, sizeof(path), "/sdcard/usr/LOOPS/%s.WAV", name);

    // MALLOC_CAP_DMA (not bare _INTERNAL): _INTERNAL alone can return the
    // 32-bit-only IRAM heap under memory pressure, and fwrite()'s memmove
    // byte-copies the buffer -> LoadStoreError on IRAM. DMA memory is
    // byte-accessible internal DRAM, matching deck.c/dualdeck.c's WAV chunk.
    int32_t *chunk = heap_caps_malloc(512 * sizeof(int32_t), MALLOC_CAP_DMA);
    if (!chunk) { lp.busy_mask &= (uint8_t)~(1u << i); return -1; }

    // every SD burst under sd_lock, as Tape's save_task does (#104); every
    // write checked, so a full card reports FAILED and leaves no truncated
    // take behind instead of saying SAVED (#110)
    bool io_err = false;
    sd_lock_take();
    mkdir("/sdcard/usr/LOOPS", 0777);        // idempotent
    FILE *f = fopen(path, "wb");
    if (f && sampwav_start(f) != 0) io_err = true;
    sd_lock_give();
    if (!f) {
        ESP_LOGE("LOOPER", "save: cannot open %s", path);
        free(chunk);
        lp.busy_mask &= (uint8_t)~(1u << i);
        return -1;
    }
    uint32_t len = t->len;                    // stable: the track is held
    uint32_t pos = 0, left = io_err ? 0 : len;
    while (left) {
        int nfr = left > 512 ? 512 : (int)left;
        for (int k = 0; k < nfr; k++) {
            uint16_t s = (uint16_t)t->buf[pos + k];
            chunk[k] = ((uint32_t)s << 16) | s;   // mono -> L=R
        }
        sd_lock_take();
        size_t w = fwrite(chunk, sizeof(int32_t), nfr, f);
        sd_lock_give();
        if (w != (size_t)nfr) { io_err = true; break; }
        pos += nfr; left -= nfr;
    }
    free(chunk);
    lp.busy_mask &= (uint8_t)~(1u << i);      // the buffer is no longer read
    sd_lock_take();
    if (sampwav_finish(f) != 0) io_err = true;
    if (fclose(f) != 0) io_err = true;
    if (io_err) remove(path);
    sd_lock_give();
    if (io_err) {
        ESP_LOGE("LOOPER", "save: write failed (card full?) — %s removed", path);
        return -3;
    }

    char jsn[48], field[24];
    snprintf(jsn, sizeof(jsn), "/sdcard/usr/LOOPS/%s.JSN", name);
    cJSON *root = cJSON_CreateObject();
    snprintf(field, sizeof(field), "%s.wav", name);
    cJSON_AddStringToObject(root, "name", field);
    cJSON_AddStringToObject(root, "id", name);
    cJSON_AddStringToObject(root, "description", "Looper capture");
    cJSON_AddStringToObject(root, "tags_s", "loop");
    cJSON_AddStringToObject(root, "username", "myself");
    cJSON_AddStringToObject(root, "url", "local");
    cJSON_AddStringToObject(root, "license", "own license");
    // tempo stamp when the loop was cut against a locked clock — dualdeck
    // and the deck read this to grid the loop without an analysis pass
    float bpm = clock_core_beat_bpm();
    if (bpm > 20.0f && bpm < 320.0f)
        cJSON_AddNumberToObject(root, "bpm", bpm);
    char *s = cJSON_Print(root);
    cJSON_Delete(root);
    if (s) { writeJSONFile(jsn, s); free(s); }
    ESP_LOGI("LOOPER", "saved track %d -> %s (%lu frames)", i, name, (unsigned long)len);
    return 0;
}

// Bounce all playing tracks down into track 1 (index 0): sum every
// contributing loop to mono, baking in each track's level and (when the BP
// filter is on) its bandpass, then clear tracks 2-4 so they're free to overdub
// on top. Length = the longest contributing loop; shorter loops wrap to fill
// it (sample-exact when lengths are bar multiples of each other, the normal
// synced case). Pan is dropped — the destination is a mono track. Runs on the
// UI task (explicit action). The audio task keeps playing the old mix until we
// swap; sources are read-only here so concurrent playback is safe.
static int bounce_inner(void)
{
    // refuse while any track is capturing — its buf/len/state are in flux
    for (int i = 0; i < LP_TRACKS; i++)
        if (lp.tr[i].state == LP_REC || lp.tr[i].state == LP_ARMED) return -2;

    // hold every track still for the mix (apply_cmd ignores busy tracks), let
    // a command already in flight land, then SNAPSHOT each source's length:
    // len is volatile, and a re-arm between the zero test and the modulo was a
    // divide by zero (review #106)
    lp.busy_mask = (uint8_t)((1u << LP_TRACKS) - 1);
    machine_block_wait();
    uint32_t slen[LP_TRACKS] = {0};          // 0 = not a source
    uint32_t bounce_len = 0;
    int n_src = 0;
    for (int i = 0; i < LP_TRACKS; i++) {
        lp_track_t *t = &lp.tr[i];
        uint32_t l = t->len;
        if (l > 0 && (t->state == LP_PLAY || t->state == LP_STOP)) {
            slen[i] = l;
            if (l > bounce_len) bounce_len = l;
            n_src++;
        }
    }
    if (n_src == 0 || bounce_len == 0) { lp.busy_mask = 0; return -1; }

    int16_t *scratch = heap_caps_malloc(bounce_len * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (!scratch) { lp.busy_mask = 0; return -1; }

    // per-track running bandpass state, advanced in playback (wrap) order so
    // the baked filter tracks what the engine renders at looper.c's play path
    svf_t bsv[LP_TRACKS] = {0};

    for (uint32_t j = 0; j < bounce_len; j++) {
        int32_t acc = 0;
        for (int i = 0; i < LP_TRACKS; i++) {
            lp_track_t *t = &lp.tr[i];
            if (!slen[i]) continue;
            int32_t raw = t->buf[j % slen[i]];
            if (lp.filter_on) {                                    // bandpass SVF
                float bp;                                          // same kernel + same
                svf_step(&bsv[i], (float)raw, t->f, t->q, NULL, &bp, NULL);
                raw = (int32_t)bp;                                 // truncation as the engine
            }
            acc += (raw * t->vol) >> 8;                            // level
        }
        if (acc > 32767) acc = 32767; else if (acc < -32768) acc = -32768;
        scratch[j] = (int16_t)acc;
    }

    // swap in: silence all lanes, let the audio task drain a few blocks (it
    // stops reading a track the frame its state != PLAY), then install the
    // bounce on track 1 at unity/center and leave 2-4 empty
    for (int i = 0; i < LP_TRACKS; i++) {
        lp.tr[i].state = LP_EMPTY;
        lp.tr[i].len = lp.tr[i].pos = lp.tr[i].target = 0;
    }
    // a block that started before the store may still be reading track 1:
    // the handshake, not a tick (a tick can land inside a running block).
    // busy_mask (set above) keeps TR1 from re-arming it meanwhile (#107)
    machine_block_wait();

    lp_track_t *d = &lp.tr[0];
    memcpy(d->buf, scratch, bounce_len * sizeof(int16_t));
    free(scratch);
    d->len = bounce_len;
    d->pos = 0;
    d->vol = 255;                 // unity — the balance is already baked in
    d->pan = 2048;                // center
    svf_reset(&d->svf);
    d->state = LP_PLAY;
    lp.busy_mask = 0;             // tracks take commands again

    ESP_LOGI("LOOPER", "bounced %d track(s) -> track 1 (%lu frames)",
             n_src, (unsigned long)bounce_len);
    return 0;
}

// one save OR bounce at a time: the web save runs on its own worker while the
// panel's Save/Bounce run on the UI task, and both write busy_mask and read
// (or, for the bounce, rewrite) track 1 — an overlap tore a saved WAV and
// released the other party's hold. Busy -> -4, the caller says so.
static portMUX_TYPE s_io_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_io_busy;

static bool io_take(void)
{
    portENTER_CRITICAL(&s_io_mux);
    bool ok = !s_io_busy;
    if (ok) s_io_busy = true;
    portEXIT_CRITICAL(&s_io_mux);
    return ok;
}

static void io_give(void)
{
    portENTER_CRITICAL(&s_io_mux);
    s_io_busy = false;
    portEXIT_CRITICAL(&s_io_mux);
}

int looper_save_track(int i)
{
    if (!io_take()) return -4;
    int r = save_track_inner(i);
    io_give();
    return r;
}

int looper_bounce(void)
{
    if (!io_take()) return -4;
    int r = bounce_inner();
    io_give();
    return r;
}

// persist the machine settings (not the RAM loops) so the looper remembers
// its configuration across machine switches and reboots
static cJSON *looper_preset_save(void)
{
    cJSON *o = cJSON_CreateObject();
    ptab_save(&lp_tab, o);     // sync / bars / monitor / filter — the keyed rows
    cvmtx_save(&lp.mtx, o);
    cJSON_AddNumberToObject(o, "cvv", 2);
    return o;
}

static void looper_preset_load(const cJSON *node)
{
    if (!node) return;   // no saved state — keep start() defaults
    // "clk_src" / "ppq" (pre-core-clock presets) are ignored: the clock is a
    // module-wide setting now and a preset must not silently repoint it. "bars"
    // is clamped to its Setup row's range by the table (#109).
    ptab_load(&lp_tab, node);
    {   // a knob map saved before the module-wide knob order (12-19) is dropped
        const cJSON *cvv = cJSON_GetObjectItemCaseSensitive(node, "cvv");
        if (cvv && cJSON_IsNumber(cvv) && cvv->valueint >= 2) {
            cvmtx_load(&lp.mtx, node);
            cvmtx_rearm(&lp.mtx);      // knobs recapture against the loaded values
        }
    }
}

extern const machine_ui_t looper_menu_ui;

static int lp_inputs(machine_input_t *o, int max)
{
    int n = 0;
    // level / pan / cutoff / resonance are CV MATRIX rows now
    if (clock_core_src() != LP_CLK_TR1) MI_ADD(mi("record / action (selected track)", 8));
    if (clock_core_src() != LP_CLK_TR2) MI_ADD(mi("play/stop (selected track)", 9));
    return n;
}

const machine_t machine_looper = {
    .name = "Looper",
    .start = looper_start,
    .stop = looper_stop,
    .process = looper_process,
    .preset_save = looper_preset_save,
    .preset_load = looper_preset_load,
    .inputs = lp_inputs,
    .ui = &looper_menu_ui,
    // audio loops stay RAM-only (save-to-library is the explicit gesture)
};
