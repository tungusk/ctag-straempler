// Keys — tonal instrument sampler engine (see instsampler_priv.h). One mono
// PSRAM-resident sample, varispeed-pitched from CV1 (1V/oct) with a forward
// sustain loop, the Synth's linear ADSR + env-opened SVF low-pass, four macro
// knobs with takeover, and an 8-destination CV matrix. process() reads PSRAM
// only — no SD/heap/blocking (a loading gate keeps it silent during a swap).
#include <string.h>
#include "esp_http_server.h"
#include <strings.h>
#include <math.h>
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "cJSON.h"
#include "machine.h"
#include "audio.h"
#include "cvsmooth.h"
#include "svf.h"
#include "sample_ram.h"
#include "pitch_detect.h"
#include "preset_store.h"
#include "fxchain.h"
#include "clock.h"        // core clock: LFO tempo sync
#include "instsampler_priv.h"

is_state_t inst;
fxrack_t inst_rk;    // FX rack pointer-view (initialized in keys_start)

// 4-point cubic (Catmull-Rom) interpolation over the mono int16 buffer at the
// fractional cursor pos. Tonal material holds pitched partials, so cubic (not
// the Slicer's linear) keeps the high end clean under varispeed. Returns an
// int16-scale float.
static inline float cubic_read(const int16_t *b, uint32_t n, long i1, float t)
{
    long i0 = i1 - 1, i2 = i1 + 1, i3 = i1 + 2;
    if (i0 < 0) i0 = 0;
    if (i1 >= (long)n) i1 = n - 1;
    if (i2 >= (long)n) i2 = n - 1;
    if (i3 >= (long)n) i3 = n - 1;
    float y0 = b[i0], y1 = b[i1], y2 = b[i2], y3 = b[i3];
    float a0 = -0.5f*y0 + 1.5f*y1 - 1.5f*y2 + 0.5f*y3;
    float a1 =       y0 - 2.5f*y1 + 2.0f*y2 - 0.5f*y3;
    float a2 = -0.5f*y0            + 0.5f*y2;
    return ((a0*t + a1)*t + a2)*t + y1;
}

// CV matrix destination names (order = the ISM_* enum). Source conditioning +
// page + persistence live in the shared cvmtx widget now.
const char *const keys_mtx_labels[ISM_N] = {
    "Cutoff", "Reso", "Env>Cut", "Level", "Pitch", "Start", "LoopMov", "LoopLen"
};
// the panel knobs as ABSOLUTE matrix entries: K5 start offset, K6 cutoff,
// K7 reso, K8 env>cut (CV5..8 = 4..7); takeover lives in cvmtx
// 12-19 (Arlo): the module's knob order. K8 is the filter on every machine,
// resonance sits beside it on K7.
//   K5 start   K6 env>cut   K7 resonance   K8 cutoff
const int8_t keys_mtx_defaults[ISM_N] = { 7, 6, 5, -1, -1, 4, -1, -1 };

// PSRAM is a 4 MB HARDWARE ceiling shared with the FX slabs (delay ~690 KB,
// flanger ~90 KB, reverb tank ~170 KB) and with Tape, which wants up to 3.62 MB —
// so this buffer cannot just be reserved for the session, and keys_stop frees it.
// But asking for ONE 2 MB block after that hole has been reused is a coin flip:
// measured 2026-07-26, the largest free block sat at 1,998,848 bytes — **1,152
// short** — and every load silently returned -1 for the rest of the session
// (Arlo: "i can't seem to load a sample into keys"; only a power cycle fixed it).
// So walk a LADDER down. A shorter maximum sample is a far better failure than a
// machine that cannot load anything, and the achieved size is remembered in
// z->cap so sample_load never overruns what we actually got.
static const uint32_t is_cap_ladder[] = { IS_MAX_FRAMES, 750000u, 500000u, 250000u, 120000u };

// Allocate the shared arena once, walking the ladder. Every zone lives inside
// it (see instsampler_priv.h for why one allocation rather than one per zone).
static bool arena_ensure(void)
{
    if (inst.arena) return true;
    for (int i = 0; i < (int)(sizeof is_cap_ladder / sizeof is_cap_ladder[0]); i++) {
        inst.arena = heap_caps_malloc((size_t)is_cap_ladder[i] * sizeof(int16_t),
                                      MALLOC_CAP_SPIRAM);
        if (inst.arena) { inst.arena_cap = is_cap_ladder[i]; break; }
    }
    if (!inst.arena) {
        inst.arena_cap = 0;
        snprintf(inst.load_err, sizeof(inst.load_err), "no PSRAM");
        return false;
    }
    if (inst.arena_cap < IS_MAX_FRAMES)
        ESP_LOGW("keys", "sample arena fell back to %u frames (%.1f s) — PSRAM fragmented",
                 (unsigned)inst.arena_cap, (double)inst.arena_cap / IS_RATE);
    return true;
}

// zones a preset NAMED but that did not load (arena short, file missing): kept
// verbatim so the autosave still carries them and the next load retries,
// instead of silently dropping them from the patch (review #164). Cleared with
// the zones themselves (Load Sample, Clear Zones, a preset load).
static cJSON *s_unloaded_zones;
// preset_save reads the list on httpd (GET /remote/params) while a load on the
// UI task builds or frees it (G3-5): every touch goes under this lock. A mutex,
// not a spinlock — cJSON allocates.
static SemaphoreHandle_t s_uz_mx;
static portMUX_TYPE s_uz_init = portMUX_INITIALIZER_UNLOCKED;
static void uz_lock(void)
{
    if (!s_uz_mx) {
        static StaticSemaphore_t buf;
        portENTER_CRITICAL(&s_uz_init);
        if (!s_uz_mx) s_uz_mx = xSemaphoreCreateMutexStatic(&buf);
        portEXIT_CRITICAL(&s_uz_init);
    }
    xSemaphoreTake(s_uz_mx, portMAX_DELAY);
}
static void uz_unlock(void) { xSemaphoreGive(s_uz_mx); }
// the zone list a preset load is still working through: a GET /remote/params
// (or an autosave) mid-load listed only the zones loaded SO FAR, and a web
// Apply then posted that short list back and dropped the rest (10-11 bench).
// Under the same lock; preset_save reports this list while it is set.
static cJSON *s_loading_zones;
static void uz_clear(void)
{
    uz_lock();
    cJSON_Delete(s_unloaded_zones);
    s_unloaded_zones = NULL;
    uz_unlock();
}
static void uz_add(const cJSON *e)
{
    uz_lock();
    if (!s_unloaded_zones) s_unloaded_zones = cJSON_CreateArray();
    if (s_unloaded_zones) cJSON_AddItemToArray(s_unloaded_zones, cJSON_Duplicate(e, 1));
    uz_unlock();
}

void keys_clear_zones(void)
{
    uz_clear();
    // keys_process re-reads frames/buf per sample: zero the length (and raise
    // loading) first, let the block in flight finish, THEN drop the pointers —
    // the drum_clear_layer order. buf = NULL first read through NULL mid-block.
    inst.loading = true;
    for (int i = 0; i < IS_MAX_ZONES; i++) inst.zone[i].frames = 0;
    machine_block_wait();
    for (int i = 0; i < IS_MAX_ZONES; i++) {
        inst.zone[i].buf = NULL;
        inst.zone[i].frames = 0;
        inst.zone[i].cap = 0;
        inst.zone[i].sample[0] = 0;
    }
    inst.arena_used = 0;
    inst.nzones = 0;
    inst.edit_zone = 0;
    inst.voice[0].active = false;
    inst.voice[0].env_stage = ENV_IDLE;
    inst.loading = false;
}

// Load into zone `zi`, or APPEND when zi < 0. Appending is the multisample
// path; zi == 0 with nzones <= 1 is the plain sampler and behaves as it always
// did. Re-loading an EXISTING zone in place is only possible when it is the
// last one — an arena cannot free its middle — so anything else rebuilds.
int keys_load_zone_at(int zi, const char *name)
{
    if (!name || !name[0]) return -1;
    inst.load_err[0] = 0;
    if (!arena_ensure()) return -1;

    bool append = (zi < 0) || (zi >= inst.nzones);
    if (append) {
        if (inst.nzones >= IS_MAX_ZONES) {
            snprintf(inst.load_err, sizeof(inst.load_err), "8 zones max");
            return -1;
        }
        zi = inst.nzones;
    } else if (zi == inst.nzones - 1) {
        inst.arena_used -= inst.zone[zi].frames;   // last zone: reuse its space
    } else {
        snprintf(inst.load_err, sizeof(inst.load_err), "clear zones first");
        return -1;
    }

    uint32_t room = (inst.arena_cap > inst.arena_used) ? inst.arena_cap - inst.arena_used : 0;
    if (room < 4096) {
        snprintf(inst.load_err, sizeof(inst.load_err), "arena full");
        return -1;
    }
    is_zone_t *z = &inst.zone[zi];
    z->buf = inst.arena + inst.arena_used;
    z->cap = room;

    inst.loading = true;
    uint32_t n = sample_load(name, z->buf, z->cap, true);   // mono, DMA-staged, sd_lock
    if (n < 2) {
        z->frames = 0; z->sample[0] = 0;
        machine_block_wait();                  // see keys_clear_zones
        z->buf = NULL; inst.loading = false;
        snprintf(inst.load_err, sizeof(inst.load_err), "load failed");
        return -1;
    }
    inst.arena_used += n;
    if (zi >= inst.nzones) inst.nzones = zi + 1;
    inst.edit_zone = zi;
    z->frames = n;
    strlcpy(z->sample, name, sizeof(z->sample));
    z->root = (uint8_t)inst.base_note;
    z->fine = 0.0f;
    z->tune_src = TUNE_NONE;
    z->tune_hint = -1;
    inst.tune_hz = 0.0f;          // a new sample invalidates the last verdict
    inst.tune_conf = 0.0f;
    inst.tune_src = TUNE_NONE;
    inst.tune_hint = -1;
    z->loop_start = 0;
    // LOOP END EXCLUDES TRAILING SILENCE. The default used to be the whole file,
    // so a looping sample with any digital silence at the tail — extremely common,
    // and guaranteed for anything exported with a release tail — wrapped from
    // silence straight back to full amplitude every pass. The crossfade cannot
    // rescue that: it blends the seam over ~5 ms, but the material it is blending
    // INTO is silence, so the loop still gapped and thumped once per cycle.
    // Only the tail is trimmed; picking a loop START means guessing where the
    // attack ends, which is a judgement the player should make.
    {
        uint32_t e = n;
        while (e > 1) {
            int s = z->buf[e - 1];
            if (s < 0) s = -s;
            if (s > IS_SILENCE_LSB) break;
            e--;
        }
        // Refuse to be clever on material that is quiet throughout (a pad fade,
        // a very soft take): trimming most of the file away would be far worse
        // than leaving the old behaviour in place.
        z->loop_end = (e > n / 4) ? e : n;
    }
    if (z->loop_xfade == 0) z->loop_xfade = 220;         // ~5 ms default
    keys_build_peaks();
    if (inst.autotune_load) keys_autotune();     // sets root+fine, or leaves them
    inst.loading = false;
    return 0;
}

// Drop zones 1..n-1, KEEP zone 0. The arena is bump-allocated and zone 0 sits at
// its base, so truncating arena_used back to zone 0's frames releases every later
// zone in one step — no per-zone free, and nothing can be left dangling.
// Deliberately not a full wipe: a single menu click that leaves Keys silent with
// no undo is not something to put on a row, and Load Sample already resets.
void keys_keep_first_zone(void)
{
    if (inst.nzones <= 1) return;
    // a voice may be mid-note in a zone about to go: stop the audio task reading
    // zones 1+ (length first), let the block in flight finish, then clear
    for (int i = 1; i < IS_MAX_ZONES; i++) inst.zone[i].frames = 0;
    machine_block_wait();
    for (int i = 1; i < IS_MAX_ZONES; i++) {
        inst.zone[i].frames = 0;
        inst.zone[i].buf = NULL;
        inst.zone[i].cap = 0;
        inst.zone[i].sample[0] = 0;
        inst.zone[i].tune_src = TUNE_NONE;
        inst.zone[i].tune_hint = -1;
    }
    inst.nzones = 1;
    inst.edit_zone = 0;
    inst.arena_used = inst.zone[0].frames;
    // a voice may be mid-note in a zone that no longer exists
    for (int v = 0; v < IS_MAX_VOICES; v++) inst.voice[v].zone = 0;
}

// Waveform preview for the zone the UI is currently EDITING (rectified max per
// column). One shared strip, not one per zone: it is redrawn whenever edit_zone
// moves, so the picture always matches the loop box drawn over it. Without that
// the Live page would show one zone's audio under another zone's loop window —
// which looks like a loop-point bug and is not one. UI/loader context (~1 ms).
void keys_build_peaks(void) { keys_build_peaks_for(inst.edit_zone); }

void keys_build_peaks_for(int zi)
{
    if (zi < 0 || zi >= inst.nzones) zi = 0;
    is_zone_t *z = &inst.zone[zi];
    uint32_t n = z->frames;
    if (!z->buf || !n) {
        memset(inst.peaks, 0, sizeof(inst.peaks));
        inst.peak_max = 0;
        return;
    }
    int hi = 0;
    for (int c = 0; c < IS_PEAKS; c++) {
        uint32_t a = (uint32_t)((uint64_t)c * n / IS_PEAKS);
        uint32_t b = (uint32_t)((uint64_t)(c + 1) * n / IS_PEAKS);
        uint32_t step = (b - a) / 48 + 1;
        int pk = 0;
        for (uint32_t s = a; s < b; s += step) { int v = z->buf[s]; if (v < 0) v = -v; if (v > pk) pk = v; }
        pk >>= 7;
        if (pk > 255) pk = 255;
        inst.peaks[c] = (uint8_t)pk;
        if (pk > hi) hi = pk;
    }
    // The strip normalises to THIS sample's own peak, floored at 16 (~-24 dB of
    // the column scale) so a nearly silent take is not blown up 200x into a wall
    // of noise. Drawn against absolute full scale instead, anything quiet is a
    // 1 px line — 808CYM on the card is exactly that, and there is no shape to
    // place a loop edge against. The strip is a MAP, not a meter; absolute level
    // lives on the VU and the Level row.
    inst.peak_max = (uint8_t)(hi < 16 ? 16 : hi);
}

// The old single-sample entry point: REPLACE everything with one zone. Kept so
// the sample browser and every existing preset behave exactly as before —
// picking a sample from the browser should not quietly build a multisample.
int keys_load_zone(const char *name)
{
    keys_clear_zones();
    return keys_load_zone_at(-1, name);
}

// Which zone plays this note: the one whose ROOT is nearest, in semitones.
// Deliberately no editable key ranges — with auto-tune writing a root per zone
// the map builds itself, and nearest-root degrades gracefully at the edges
// instead of leaving silent gaps the way explicit ranges do.
int keys_zone_for_note(float note)
{
    int best = 0;
    float bestd = 1e9f;
    for (int i = 0; i < inst.nzones; i++) {
        if (!inst.zone[i].frames) continue;
        float d = fabsf(note - ((float)inst.zone[i].root + inst.zone[i].fine));
        if (d < bestd) { bestd = d; best = i; }
    }
    return best;
}

// Auto-tune: detect the loaded sample's fundamental and write it into the
// zone's root + fine so the sample plays IN TUNE across the keyboard (root is
// the whole semitone, fine the cents remainder — root alone can only ever get
// within half a semitone). Buffer is already PSRAM-resident, so this is pure
// DSP: no SD, no lock, ~50 ms. UI/loader context only, never the audio task.
// A low-confidence verdict (chord, noise hit, percussion) is REPORTED and
// DISCARDED rather than applied — a bad auto-tune is worse than none.
int keys_autotune(void)
{
    is_zone_t *z = &inst.zone[inst.edit_zone < inst.nzones ? inst.edit_zone : 0];
    inst.tune_hz = 0.0f;
    inst.tune_conf = 0.0f;
    inst.tune_src = TUNE_NONE;
    if (!z->buf || z->frames < 4096) return -1;

    // the id often names the note it was recorded at ("EP_C4", "PNOF#3")
    bool hint_iso = false;
    int  hint = pitch_name_hint(z->sample, &hint_iso);
    inst.tune_hint = (int16_t)hint;
    z->tune_hint = (int16_t)hint;
    inst.last_tuned_zone = inst.edit_zone < inst.nzones ? inst.edit_zone : 0;

    pitch_result_t r = { 0 };     // a failed detect leaves it untouched
    bool heard = (pitch_detect_buf(z->buf, z->frames, (float)IS_RATE, &r) == 0) &&
                 r.conf >= 0.30f;
    if (heard) { inst.tune_hz = r.hz; inst.tune_conf = r.conf; }
    else if (r.hz > 0.0f) { inst.tune_hz = r.hz; inst.tune_conf = r.conf; }

    int   midi  = 0;
    float cents = 0.0f;
    if (heard) {
        midi  = r.midi;
        cents = r.cents;
        inst.tune_src = TUNE_AUDIO;
        // The audio is the authority on PITCH CLASS and cents; where detection
        // actually goes wrong is the OCTAVE (a chord or a strong sub-harmonic
        // reads an octave or two down). So a same-pitch-class name hint gets to
        // move the register, and nothing else. A hint that disagrees on pitch
        // class is reported, not obeyed — the recording beats the label.
        // ...but BOUNDED. The failure this corrects is a sub-harmonic read, which
        // lands ONE octave low (two at the outside). An unbounded correction also
        // obeys a name that is simply WRONG, and then reports fine = 0.00 cents,
        // which reads in the UI as a confident, exact verdict.
        //
        // Measured 2026-07-28: the card's TSTC2 actually contains a C4 tone. Auto-
        // tune heard 261.66 Hz (C4, dead on), matched pitch class C against the
        // name's "C2", and moved the root DOWN two octaves — so the zone played
        // 2400 cents sharp, with perfect intervals inside it and no indication
        // anything was wrong. Note that direction: moving DOWN from what was heard
        // cannot be fixing a sub-harmonic error, it can only be trusting the label
        // over the recording, which is the opposite of the rule above.
        //
        // So: accept at most one octave, and only report anything further. A rare
        // genuine two-octave detection error then shows as CONFLICT on the Setup
        // row instead of being silently "fixed" — a wrong tuning nobody can see is
        // worse than a right one flagged for a look.
        if (hint >= 0 && ((hint % 12) == (midi % 12))) {
            if (hint != midi) {
                int shift = hint - midi;
                if (shift < 0) shift = -shift;
                if (shift <= 12) { midi = hint; inst.tune_src = TUNE_BOTH; }
                else             { inst.tune_src = TUNE_CONFLICT; }
            }
        } else if (hint >= 0) {
            inst.tune_src = TUNE_CONFLICT;
        }
    } else if (hint >= 0 && hint_iso) {
        // nothing pitched heard (percussive/noisy) but the id names a note
        // outright — trust the label, and say so in the UI
        midi = hint;
        inst.tune_src = TUNE_NAME;
    } else {
        return -1;
    }

    z->root = (uint8_t)clampi(midi, 12, 108);
    z->fine = clampf(cents / 100.0f, -1.0f, 1.0f);
    z->tune_src = inst.tune_src;
    return 0;
}

uint32_t keys_snap_zero(const is_zone_t *z, uint32_t frame)
{
    // the zone being edited, not zone 0: a loop edit past zone 0's length
    // was pulled back to it (review #67)
    if (!z->buf || z->frames < 2) return frame;
    if (frame >= z->frames) frame = z->frames - 1;
    for (int r = 0; r < 512; r++)                        // nearest rising zero-cross within +/-512
        for (int s = -1; s <= 1; s += 2) {
            long i = (long)frame + (long)s * r;
            if (i < 1 || i >= (long)z->frames) continue;
            if (z->buf[i - 1] <= 0 && z->buf[i] > 0) return (uint32_t)i;
        }
    return frame;
}

// ---- the oscillator sources (from the Synth machine, 12-23) ------------------------------------------
// anti-aliasing correction at a phase discontinuity (t = phase, dt = phase inc)
static inline float polyblep(float t, float dt)
{
    if (t < dt)            { t /= dt;          return t + t - t * t - 1.0f; }
    if (t > 1.0f - dt)     { t = (t - 1.0f)/dt; return t * t + t + t + 1.0f; }
    return 0.0f;
}

int keys_load_wave(const char *name)
{
    if (!name || !name[0]) return -1;
    if (!inst.wave) {
        inst.wave = heap_caps_malloc((size_t)IS_WT_MAX * sizeof(int16_t), MALLOC_CAP_SPIRAM);
        if (!inst.wave) return -1;
    }
    // the load overwrites the table in place: stop the oscillator reading it
    // first, or a held note plays the half-written table as noise
    inst.wave_len = 0;
    machine_block_wait();
    uint32_t n = sample_load(name, inst.wave, IS_WT_MAX, true);   // mono
    if (n < 2) { inst.wave_len = 0; inst.wave_name[0] = 0; return -1; }
    if (n >= 2 * IS_WT_FRAME) { inst.wave_frames = (int)(n / IS_WT_FRAME); n = IS_WT_FRAME; }   // a table of frames
    else                        inst.wave_frames = 1;                                            // one cycle
    inst.wave_len = (int)n;                         // (the length of ONE frame; set last, it is what arms the oscillator)
    strlcpy(inst.wave_name, name, sizeof(inst.wave_name));
    return 0;
}

// One block of an oscillator source. Deliberately NOT in the hot (IRAM) section: Synth ran this from flash
// within budget, and the sample path's IRAM footprint stays what it was.
scope_tap_t inst_scope;

static __attribute__((noinline)) void keys_osc_block(int32_t *out, is_voice_t *v, float dt, float tmb, float fcoef, float fcoef_inc,
                                                     float q, float atk_inc, float dec_inc, float rel_inc, float lvl_eff)
{
    if (dt > 0.5f) dt = 0.5f;                                 // Nyquist guard
    const int frames = MACHINE_BLOCK / 2;
    const float shape = clampf(inst.shape + tmb, 0.0f, 1.0f);
    const float fmidx = clampf(inst.fm_index + tmb * 8.0f, 0.0f, 12.0f);
    const int   wfr   = inst.wave_frames;
    // the timbre modulation goes to the POSITION of a multi-frame table, to the fold of a single cycle
    const float fold  = clampf(inst.fold + (wfr > 1 ? 0.0f : tmb), 0.0f, 1.0f);
    const float wp    = clampf(inst.wpos + tmb, 0.0f, 1.0f) * (float)(wfr > 1 ? wfr - 1 : 0);
    const int   wf0   = (int)wp, wf1 = (wf0 + 1 < wfr) ? wf0 + 1 : wf0;
    const float wmix  = wp - (float)wf0;
    const int src = inst.source;
    for (int f = 0; f < frames; f++) {
        fcoef += fcoef_inc;
        switch (v->env_stage) {
            case ENV_ATK: v->env += atk_inc; if (v->env >= 1.0f) { v->env = 1.0f; v->env_stage = ENV_DEC; } break;
            case ENV_DEC: v->env -= dec_inc; if (v->env <= inst.sus) { v->env = inst.sus; v->env_stage = ENV_SUS; } break;
            case ENV_SUS: v->env = inst.sus; break;
            case ENV_REL: v->env -= rel_inc; if (v->env <= 0.0f) { v->env = 0.0f; v->env_stage = ENV_IDLE; v->active = false; } break;
            default:      v->env = 0.0f; break;
        }
        float osc;
        const int wl = inst.wave_len;                          // ONE read: a load zeroes it mid-block
        if (src == SRC_FM) {
            // 2-operator FM: carrier phase-modulated by a sine at ratio*freq, index scaled by the envelope
            const float TWO_PI = 6.2831853f;
            float mod = sinf(TWO_PI * inst.mphase);
            osc = sinf(TWO_PI * inst.phase + fmidx * v->env * mod);
            inst.mphase += dt * inst.fm_ratio; inst.mphase -= (float)(int)inst.mphase;
        } else if (src == SRC_WT && inst.wave && wl > 1) {
            float fpos = inst.phase * (float)wl;
            int i0 = (int)fpos;
            float fr = fpos - (float)i0;
            if (i0 >= wl) i0 = wl - 1;
            int i1 = i0 + 1; if (i1 >= wl) i1 = 0;
            const bool tbl = (wl == IS_WT_FRAME);                // (a single cycle may be longer than a frame: never index frames by its length)
            const int16_t *a = inst.wave + (tbl ? wf0 : 0) * wl;
            osc = ((float)a[i0] + ((float)a[i1] - (float)a[i0]) * fr) / 32768.0f;
            if (tbl && wf1 != wf0) {                                   // between two frames: crossfade them
                const int16_t *b = inst.wave + wf1 * wl;
                const float o2 = ((float)b[i0] + ((float)b[i1] - (float)b[i0]) * fr) / 32768.0f;
                osc += (o2 - osc) * wmix;
            }
            if (fold > 0.001f) {                                // wavefold: drive + reflect
                osc *= 1.0f + fold * 4.0f;
                while (osc >  1.0f) osc =  2.0f - osc;
                while (osc < -1.0f) osc = -2.0f - osc;
            }
        } else {                                               // polyBLEP saw <-> square morph
            float saw = 2.0f * inst.phase - 1.0f - polyblep(inst.phase, dt);
            float sq  = (inst.phase < 0.5f ? 1.0f : -1.0f) + polyblep(inst.phase, dt);
            float t2 = inst.phase + 0.5f; if (t2 >= 1.0f) t2 -= 1.0f;
            sq -= polyblep(t2, dt);
            osc = saw + (sq - saw) * shape;
        }
        inst.phase += dt; if (inst.phase >= 1.0f) inst.phase -= 1.0f;
        float lp;
        svf_step(&v->flt, osc, fcoef, q, &lp, NULL, NULL);
        float y = lp * v->env * lvl_eff * 12000.0f;            // (Synth's level: an oscillator is full scale all the time)
        if (y > 32000.0f) y = 32000.0f; else if (y < -32000.0f) y = -32000.0f;
        int32_t s = ((int32_t)(int16_t)y) << 16;
        out[f * 2] = s;
        out[f * 2 + 1] = s;
    }
}

static esp_err_t keys_start(void)
{
    memset(&inst, 0, sizeof(inst));
    inst.base_note = 48;          // C3
    inst.quantize = true;
    inst.atk = 0.005f; inst.dec = 0.20f; inst.sus = 0.8f; inst.rel = 0.30f;
    inst.env_to_cut = 0.4f;
    inst.atk2 = inst.atk; inst.dec2 = inst.dec; inst.sus2 = inst.sus; inst.rel2 = inst.rel; inst.env2_dest = E2_CUT;
    inst.cutoff_base = 2000.0f;
    inst.res01 = 0.15f;
    inst.glide = 0.0f;
    inst.level = 0.85f;
    inst.lfo_rate = 5.0f;
    inst.lfo_depth = 0.0f;
    inst.lfo_dest = LFO_OFF;     // silent until asked for, as on Synth
    inst.lfo_sync = false;
    inst.lfo_div = 4;            // one beat per cycle
    inst.lfo_shape = LFO_SINE;
    inst.start_frac = 0.0f;
    inst.source = SRC_SAMPLE; inst.shape = 0.0f; inst.fm_ratio = 2.0f; inst.fm_index = 2.0f; inst.fold = 0.0f;
    inst.pitch_src = 0; inst.gate_src = 8;   // CV1 / TR1 unless the preset says otherwise
    cvmtx_init(&inst.mtx, keys_mtx_labels, ISM_N, keys_mtx_defaults);   // knobs as ABS entries, floors armed
    for (int i = 0; i < IS_MAX_ZONES; i++) {
        inst.zone[i].root = 48;
        inst.zone[i].loop_mode = LOOP_FWD;
        inst.zone[i].loop_xfade = 220;
    }
    inst.nzones = 0;
    inst.edit_zone = 0;
    svf_reset(&inst.voice[0].flt);
    fxfilter_init(&inst.filt);     // FX rack filter bricks
    fxfilter_init(&inst.band);
    inst.fx_slot[0] = inst.fx_slot[1] = FXK_OFF;   // rack empty until assigned
    inst_rk = (fxrack_t){ .od = &inst.od, .flg = &inst.flg, .trem = &inst.trem, .dly = &inst.dly,
                          .filt = &inst.filt, .band = &inst.band, .rv = &inst.rv, .slot = inst.fx_slot, .no_filter = true };
    return ESP_OK;
}

static void keys_stop(void)
{
    // The buffer IS released here — Tape wants up to 3.62 MB of the 4 MB pool, so
    // holding 2 MB for a machine that is not running would break long takes. The
    // cost is that getting it back depends on PSRAM not having fragmented in the
    // meantime, which is why keys_load_zone walks a ladder instead of demanding
    // the full size.
    if (inst.arena) { heap_caps_free(inst.arena); inst.arena = NULL; }
    inst.arena_cap = inst.arena_used = 0;
    // the unloaded-zone list is cJSON in PSRAM: a few hundred bytes left behind
    // here pinned the pool between big blocks, and Looper's 4th track could not
    // allocate after a switch away mid-load (bench 09-30). The autosave already
    // ran before stop(); the next preset load rebuilds the list.
    uz_clear();
    uz_lock();
    cJSON_Delete(s_loading_zones);       // a stop mid-load: don't pin PSRAM either
    s_loading_zones = NULL;
    uz_unlock();
    for (int i = 0; i < IS_MAX_ZONES; i++) {
        inst.zone[i].buf = NULL;
        inst.zone[i].cap = 0;
        inst.zone[i].frames = 0;
    }
    inst.nzones = 0;
    reverb_free(&inst.rv);
    fxdelay_free(&inst.dly);
    flanger_free(&inst.flg);
    inst.wave_len = 0;
    if (inst.wave) { heap_caps_free(inst.wave); inst.wave = NULL; }
}

// (in IRAM, 12-14: from flash it cost 40-60 us a block more in the build without the PSRAM workaround; see machine.h)
MACHINE_HOT static void keys_process(int32_t out[MACHINE_BLOCK],
                         const int32_t in[MACHINE_BLOCK],
                         const machine_io_t *io)
{
    (void)in;
    is_voice_t *v = &inst.voice[0];

    static cvmed_t med[8];
    int cvm[8];
    for (int k = 0; k < 8; k++) cvm[k] = cvmed_step(&med[k], io->cv[k]);

    // the macro knobs are ABSOLUTE matrix entries now (keys_mtx_defaults);
    // the takeover + apply happen in the CV matrix section below
    inst.cv1_disp = cvm[0];
    float note;
    if (audio_midi_gate()) {                          // web MIDI wins while held
        note = (float)audio_midi_note();
    } else {
        float semis = (float)(cvm[inst.pitch_src & 7] - IS_CV1_ZERO) / IS_CTS_PER_ST;
        note = (float)inst.base_note + semis;
    }
    if (inst.quantize) note = roundf(note);
    note = clampf(note, 0.0f, 127.0f);

    // GATE FIRST, so a note-on can choose its zone before anything reads one.
    // The zone is latched for the whole note (see is_voice_t.zone) — glide or a
    // drifting CV must not swap the buffer under a live read cursor.
    bool g = !(io->trig_level & (1 << (inst.gate_src - 8))) || audio_midi_gate();
    if (g && !v->gate) v->zone = keys_zone_for_note(note);
    if (v->zone < 0 || v->zone >= IS_MAX_ZONES) v->zone = 0;
    is_zone_t *z = &inst.zone[v->zone];
    if (!z->frames && inst.zone[0].frames) z = &inst.zone[0];
    inst.note_disp = note;

    cvmtx_track(&inst.mtx, cvm);                      // ch1/2 idle-floor follow + ABS takeover
    // ABSOLUTE entries (the knobs by default): the source REPLACES the base
    // once moved past the threshold — the old K5..K8 code, same curves
    float kk;
    { static int s_src = -1;                          // source change: K5 means something else, recapture the knobs
      if (s_src != inst.source) { s_src = inst.source; cvmtx_rearm(&inst.mtx); } }
    if (cvmtx_abs(&inst.mtx, ISM_START, &kk)) {       // K5: start point of a sample, the timbre of an oscillator
        if (inst.source == SRC_FM)      inst.fm_index = kk * 8.0f;
        else if (inst.source == SRC_WT) { if (inst.wave_frames > 1) inst.wpos = kk; else inst.fold = kk; }
        else if (inst.source == SRC_VA) inst.shape = kk;
        else                            inst.start_frac = kk;
    }
    if (cvmtx_abs(&inst.mtx, ISM_CUTOFF, &kk)) inst.cutoff_base = 10.0f * powf(600.0f, kk);   // log
    if (cvmtx_abs(&inst.mtx, ISM_RES, &kk))    inst.res01       = kk;
    if (cvmtx_abs(&inst.mtx, ISM_ENVCUT, &kk)) inst.env_to_cut  = kk;

    // ---- CV matrix -> per-destination modulation on top of the base ----
    float m_cut = 0, m_res = 0, m_e2c = 0, m_lvl = 0, m_semi = 0, m_start = 0, m_lmov = 0, m_llen = 0;
    for (int d = 0; d < ISM_N; d++) {
        float av = cvmtx_val(&inst.mtx, cvm, d);      // amt * conditioned CV (0 for ABS entries)
        // an ABS source on Level / Pitch / LoopMov / LoopLen acts as a bipolar
        // knob around centre, through the same offset scaling
        if (av == 0.0f && (d == ISM_LEVEL || d == ISM_PITCH || d == ISM_LOOPMOV || d == ISM_LOOPLEN)
            && cvmtx_abs(&inst.mtx, d, &kk)) av = (kk - 0.5f) * 2.0f;
        if (av == 0.0f) continue;
        switch (d) {
            case ISM_CUTOFF:  m_cut   += av * 4000.0f; break;
            case ISM_RES:     m_res   += av;           break;
            case ISM_ENVCUT:  m_e2c   += av;           break;
            case ISM_LEVEL:   m_lvl   += av;           break;
            case ISM_PITCH:   m_semi  += av * 24.0f;   break;
            case ISM_START:   m_start += av;           break;
            case ISM_LOOPMOV: m_lmov  += av;           break;
            case ISM_LOOPLEN: m_llen  += av;           break;
        }
    }
    float cutoff_eff = inst.cutoff_base + m_cut;
    if (cutoff_eff < 8.0f) cutoff_eff = 8.0f; else if (cutoff_eff > 6500.0f) cutoff_eff = 6500.0f;
    float res_eff = inst.res01 + m_res;      if (res_eff < 0) res_eff = 0; else if (res_eff > 1) res_eff = 1;
    float e2c_eff = inst.env_to_cut + m_e2c; if (e2c_eff < 0) e2c_eff = 0; else if (e2c_eff > 1) e2c_eff = 1;
    float lvl_eff = inst.level + m_lvl;      if (lvl_eff < 0) lvl_eff = 0; else if (lvl_eff > 1.2f) lvl_eff = 1.2f;

    // LFO (per block — sub-audio, so block granularity is smooth) -> cutoff or
    // pitch. Sync/division/shape live in util/lfo, shared with Synth; depth and
    // the two destination scalings match it too, so a patch reads the same on
    // both machines.
    float lfo = lfo_tick(&inst.lfo, inst.lfo_shape, inst.lfo_rate, inst.lfo_sync,
                         inst.lfo_div, clock_core_beat_bpm(), clock_core_pulses(),
                         clock_core_ppb(), (float)(MACHINE_BLOCK / 2) / IS_RATE);
    float lfo_cut  = (inst.lfo_dest == LFO_CUT)   ? (1.0f + lfo * inst.lfo_depth * 0.8f) : 1.0f;
    float lfo_semi = (inst.lfo_dest == LFO_PITCH) ? (lfo * inst.lfo_depth * 2.0f) : 0.0f;

    // effective loop window (matrix LOOPMOV shifts it, LOOPLEN scales it)
    long ls = (long)z->loop_start, le = (long)z->loop_end;
    if (z->loop_mode != LOOP_OFF && z->frames > 0) {
        long mov = (long)(m_lmov * (float)z->frames);
        ls += mov; le += mov;
        long len = le - ls;
        len = (long)((float)len * (1.0f + m_llen));
        if (len < 64) len = 64;
        // keep the window INSIDE the sample: a full LoopMov pushed ls past the
        // end, le = ls + 64 then exceeded frames and the voice went silent (#68)
        if (ls > (long)z->frames - 64) ls = (long)z->frames - 64;
        if (ls < 0) ls = 0;
        le = ls + len;
        if (le > (long)z->frames) le = (long)z->frames;
        if (le <= ls) le = ls + 64 <= (long)z->frames ? ls + 64 : (long)z->frames;
    }

    // note on (retrigger) — gate was read above, before the zone was chosen
    if (g && !v->gate) {
        v->env_stage = ENV_ATK;
        v->env2_stage = ENV_ATK;
        v->active = true;
        float sf = clampf(inst.start_frac + m_start, 0.0f, 0.99f);
        v->pi = (uint32_t)(sf * (float)z->frames); v->pf = 0.0f;
    } else if (!g && v->gate) {
        if (v->env_stage != ENV_IDLE) v->env_stage = ENV_REL;
        if (v->env2_stage != ENV_IDLE) v->env2_stage = ENV_REL;
    }
    v->gate = g;

    // ENVELOPE 2, one step a block (it feeds the filter coefficient, the pitch and the timbre, all block-rate)
    {
        const float n = (float)(MACHINE_BLOCK / 2) / (float)IS_RATE;
        const float a2 = inst.atk2 > 0.0005f ? inst.atk2 : 0.0005f, d2 = inst.dec2 > 0.0005f ? inst.dec2 : 0.0005f,
                    r2 = inst.rel2 > 0.0005f ? inst.rel2 : 0.0005f;
        switch (v->env2_stage) {
            case ENV_ATK: v->env2 += n / a2; if (v->env2 >= 1.0f) { v->env2 = 1.0f; v->env2_stage = ENV_DEC; } break;
            case ENV_DEC: v->env2 -= n * (1.0f - inst.sus2) / d2; if (v->env2 <= inst.sus2) { v->env2 = inst.sus2; v->env2_stage = ENV_SUS; } break;
            case ENV_SUS: v->env2 = inst.sus2; break;
            case ENV_REL: v->env2 -= n / r2; if (v->env2 <= 0.0f) { v->env2 = 0.0f; v->env2_stage = ENV_IDLE; } break;
            default:      v->env2 = 0.0f; break;
        }
    }
    const float e2 = v->env2 * e2c_eff;               // ...as far as Env>Cut (K6) lets it reach
    if (inst.env2_dest == E2_TIMBRE) m_start += e2;
    if (inst.lfo_dest == LFO_TIMBRE) m_start += lfo * inst.lfo_depth * 0.5f;   // half the range each way at full depth (oscillators only)

    // per-block envelope increments (linear; clamp times so we never div by 0)
    float atk = inst.atk > 0.0005f ? inst.atk : 0.0005f;
    float dec = inst.dec > 0.0005f ? inst.dec : 0.0005f;
    float rel = inst.rel > 0.0005f ? inst.rel : 0.0005f;
    float atk_inc = 1.0f / (atk * IS_RATE);
    float dec_inc = (1.0f - inst.sus) / (dec * IS_RATE);
    float rel_inc = 1.0f / (rel * IS_RATE);

    // glide: slew the sounding note toward the target
    if (v->cur_note <= 0.0f) v->cur_note = note;
    // freeze pitch while ungated: a released note's tail rings at its own pitch,
    // not the CV/base-note fallback (else every MIDI note-off blips to C3)
    if (!g) note = v->cur_note;
    if (inst.glide > 0.0005f) {
        float blockdur = (float)(MACHINE_BLOCK / 2) / IS_RATE;
        float coef = 1.0f - expf(-blockdur / inst.glide);
        v->cur_note += (note - v->cur_note) * coef;
    } else {
        v->cur_note = note;
    }
    float pnote = v->cur_note + m_semi + lfo_semi + (inst.env2_dest == E2_PITCH ? e2 * 24.0f : 0.0f);
    float inc = exp2f((pnote - ((float)z->root + z->fine)) / 12.0f);
    if (inc < 0.25f) inc = 0.25f; else if (inc > 4.0f) inc = 4.0f;   // +/-2 octaves

    float q = svf_damp(res_eff, 0.6f, 2.0f);
    if (!(fabsf(v->flt.lp) < 1e9f) || !(fabsf(v->flt.bp) < 1e9f)) svf_reset(&v->flt);

    int frames = MACHINE_BLOCK / 2;
    bool silent = (z->frames == 0) || z->buf == NULL || inst.loading;
    // The filter coefficient costs an asinf, a tanf and two divides, all software:
    // work it out ONCE a block from where the envelope stands and ramp to it from
    // last block's (the cutoff follows the envelope 0.7 ms late; nothing audible).
    float fcoef = v->fcoef_z, fcoef_inc;
    {
        float fc = (cutoff_eff + (inst.env2_dest == E2_CUT ? e2 * 5000.0f : 0.0f)) * lfo_cut;
        if (fc < 8.0f) fc = 8.0f;
        float target = svf_coef(fc, IS_RATE, 1.0f);
        if (!(fcoef > 0.0f)) fcoef = target;
        fcoef_inc = (target - fcoef) * (1.0f / (float)frames);
        v->fcoef_z = target;
    }
    if (inst.source != SRC_SAMPLE) {                  // an oscillator: no zone, no cursor
        const float dt = 440.0f * exp2f((pnote - 69.0f) / 12.0f) / (float)IS_RATE;
        keys_osc_block(out, v, dt, m_start, fcoef, fcoef_inc, q, atk_inc, dec_inc, rel_inc, lvl_eff);
        fxrack_process_i32(&inst_rk, out, frames);
        for (int f = 0; f < frames; f++)                    // the page's scope: what the oscillator patch puts out
            scope_put(&inst_scope, (int16_t)(((out[f * 2] >> 16) + (out[f * 2 + 1] >> 16)) >> 1));
        return;
    }
    const uint32_t loop_len = (uint32_t)(le - ls);
    const float xf_len = (float)z->loop_xfade, xf_inv = z->loop_xfade ? 1.0f / (float)z->loop_xfade : 0.0f;
    for (int f = 0; f < frames; f++) {
        fcoef += fcoef_inc;
        switch (v->env_stage) {
            case ENV_ATK: v->env += atk_inc; if (v->env >= 1.0f) { v->env = 1.0f; v->env_stage = ENV_DEC; } break;
            case ENV_DEC: v->env -= dec_inc; if (v->env <= inst.sus) { v->env = inst.sus; v->env_stage = ENV_SUS; } break;
            case ENV_SUS: v->env = inst.sus; break;
            case ENV_REL: v->env -= rel_inc; if (v->env <= 0.0f) { v->env = 0.0f; v->env_stage = ENV_IDLE; v->active = false; } break;
            default:      v->env = 0.0f; break;
        }

        float sig = 0.0f;
        if (!silent && v->active && v->env_stage != ENV_IDLE && v->pi < z->frames) {
            sig = cubic_read(z->buf, z->frames, (long)v->pi, v->pf) / 32768.0f;
            // wrap crossfade: as the cursor nears loop_end, blend with the
            // material one loop-length back (continuous through the seam)
            if (z->loop_mode == LOOP_FWD && z->loop_xfade > 0 &&
                (long)v->pi < le && (float)(le - (long)v->pi) - v->pf < xf_len) {
                long pi2 = (long)v->pi - (long)loop_len;
                if (pi2 >= 1) {
                    float fr = (xf_len - ((float)(le - (long)v->pi) - v->pf)) * xf_inv;
                    if (fr < 0) fr = 0; else if (fr > 1) fr = 1;
                    float sig2 = cubic_read(z->buf, z->frames, pi2, v->pf) / 32768.0f;
                    sig = sig * cosf(fr * 1.5707963f) + sig2 * sinf(fr * 1.5707963f);
                }
            }
            // DECLICK THE END OF A ONE-SHOT. Running off the end used to zero the
            // voice in a single sample, so any sample not ending at a zero
            // crossing — which is most of them, and every truncated one — ended
            // in an audible click. There is no more audio to fade INTO past the
            // end, so the ramp has to happen BEFORE it: taper over the last
            // IS_TAIL_FADE frames, and by the time the cursor runs out the signal
            // is already silent. Looping zones skip this; their seam is handled
            // by loop_xfade.
            if (z->loop_mode != LOOP_FWD) {
                uint32_t left = z->frames - v->pi;
                if (left <= (uint32_t)IS_TAIL_FADE) {
                    float lf = (float)left - v->pf;
                    sig *= lf > 0.0f ? lf * (1.0f / (float)IS_TAIL_FADE) : 0.0f;
                }
            }
            v->pf += inc;                               // inc is 0.25..4
            { int k = (int)v->pf; v->pi += (uint32_t)k; v->pf -= (float)k; }
            if (z->loop_mode == LOOP_FWD) {
                if ((long)v->pi >= le) v->pi -= loop_len;
            } else if (v->pi >= z->frames) {            // one-shot ended (already faded)
                v->env_stage = ENV_IDLE; v->env = 0.0f; v->active = false;
            }

            float lp;
            svf_step(&v->flt, sig, fcoef, q, &lp, NULL, NULL);
            sig = lp * v->env;
        }

        float y = sig * lvl_eff * 28000.0f;
        if (y > 32000.0f) y = 32000.0f; else if (y < -32000.0f) y = -32000.0f;
        int32_t s = ((int32_t)(int16_t)y) << 16;
        out[f * 2] = s;
        out[f * 2 + 1] = s;
    }

    // FX rack: generic slots in order -> reverb, float chain + soft limiter.
    fxrack_process_i32(&inst_rk, out, frames);
}

// ---- preset (autosave + named recall reuse the same (de)serializers) --------
static cJSON *keys_preset_save(void)
{
    is_zone_t *z = &inst.zone[0];
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "base", inst.base_note);
    cJSON_AddBoolToObject(o, "quant", inst.quantize);
    cJSON_AddNumberToObject(o, "atk", inst.atk);
    cJSON_AddNumberToObject(o, "dec", inst.dec);
    cJSON_AddNumberToObject(o, "sus", inst.sus);
    cJSON_AddNumberToObject(o, "rel", inst.rel);
    cJSON_AddNumberToObject(o, "e2c", inst.env_to_cut);
    cJSON_AddNumberToObject(o, "at2", inst.atk2);
    cJSON_AddNumberToObject(o, "de2", inst.dec2);
    cJSON_AddNumberToObject(o, "su2", inst.sus2);
    cJSON_AddNumberToObject(o, "re2", inst.rel2);
    cJSON_AddNumberToObject(o, "e2d", inst.env2_dest);
    cJSON_AddNumberToObject(o, "cut", inst.cutoff_base);
    cJSON_AddNumberToObject(o, "res", inst.res01);
    cJSON_AddNumberToObject(o, "gld", inst.glide);
    cJSON_AddNumberToObject(o, "lvl", inst.level);
    cJSON_AddNumberToObject(o, "lfr", inst.lfo_rate);
    cJSON_AddNumberToObject(o, "lfd", inst.lfo_depth);
    cJSON_AddNumberToObject(o, "lfx", inst.lfo_dest);
    cJSON_AddNumberToObject(o, "lfs", inst.lfo_sync ? 1 : 0);
    cJSON_AddNumberToObject(o, "lfv", inst.lfo_div);
    cJSON_AddNumberToObject(o, "lfw", inst.lfo_shape);
    fxrack_save(&inst_rk, o);   // slots + every effect param (shared FX rack)
    // ZONES array. The legacy flat keys (smp/root/fn/lm/ls/le/lx) are still
    // written for zone 0 so an older build — or a patch file read by one — still
    // loads something sensible instead of silence.
    cJSON *zs = cJSON_AddArrayToObject(o, "zones");
    uz_lock();
    bool mid_load = s_loading_zones != NULL;
    if (mid_load) {
        const cJSON *le = NULL;
        cJSON_ArrayForEach(le, s_loading_zones) cJSON_AddItemToArray(zs, cJSON_Duplicate(le, 1));
    }
    uz_unlock();
    for (int i = 0; !mid_load && i < inst.nzones; i++) {
        is_zone_t *zz = &inst.zone[i];
        if (!zz->frames) continue;
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "smp", zz->sample);
        cJSON_AddNumberToObject(e, "root", zz->root);
        cJSON_AddNumberToObject(e, "fn", zz->fine);
        cJSON_AddNumberToObject(e, "ts", zz->tune_src);   // TUNE_* (read-only)
        cJSON_AddNumberToObject(e, "lm", zz->loop_mode);
        cJSON_AddNumberToObject(e, "ls", (double)zz->loop_start);
        cJSON_AddNumberToObject(e, "le", (double)zz->loop_end);
        cJSON_AddNumberToObject(e, "lx", (double)zz->loop_xfade);
        cJSON_AddItemToArray(zs, e);
    }
    const cJSON *ue = NULL;                    // zones named but not loaded (#164)
    uz_lock();
    if (!mid_load) cJSON_ArrayForEach(ue, s_unloaded_zones) cJSON_AddItemToArray(zs, cJSON_Duplicate(ue, 1));
    uz_unlock();
    cJSON_AddStringToObject(o, "smp", z->sample);
    cJSON_AddNumberToObject(o, "root", z->root);
    cJSON_AddNumberToObject(o, "fn", z->fine);      // cents-as-semitones (auto-tune)
    cJSON_AddBoolToObject(o, "atl", inst.autotune_load);
    cJSON_AddNumberToObject(o, "lm", z->loop_mode);
    cJSON_AddNumberToObject(o, "ls", (double)z->loop_start);
    cJSON_AddNumberToObject(o, "le", (double)z->loop_end);
    cJSON_AddNumberToObject(o, "lx", (double)z->loop_xfade);
    // K5 start offset was knob-only (never persisted) until the autosave
    // sweep made knob edits savable
    cJSON_AddNumberToObject(o, "stf", inst.start_frac);
    cJSON_AddNumberToObject(o, "src", inst.source);
    cJSON_AddNumberToObject(o, "shape", inst.shape);
    cJSON_AddNumberToObject(o, "fmr", inst.fm_ratio);
    cJSON_AddNumberToObject(o, "fmi", inst.fm_index);
    cJSON_AddNumberToObject(o, "fold", inst.fold);
    cJSON_AddNumberToObject(o, "wpos", inst.wpos);
    cJSON_AddStringToObject(o, "wave", inst.wave_name);
    cJSON_AddNumberToObject(o, "pcv", inst.pitch_src);
    cJSON_AddNumberToObject(o, "gtr", inst.gate_src);
    cvmtx_save(&inst.mtx, o);                // matrix ("mxs"/"mxa")
    cJSON_AddNumberToObject(o, "cvv", 2);
    // DIAGNOSTIC, read-only: how many zones are loaded and which one the last
    // note actually chose. Inferring zone selection from the outside does not
    // work — pitch is right from ANY zone because varispeed corrects it, and
    // duration is set by the gate, not the sample. Three proxy attempts failed
    // before this went in. It is in the preset rather than /status so the hot
    // poll stays untouched; preset_load ignores unknown keys.
    cJSON_AddNumberToObject(o, "nz", inst.nzones);
    cJSON_AddNumberToObject(o, "vz", inst.voice[0].zone);
    cJSON_AddNumberToObject(o, "au", (double)inst.arena_used);
    cJSON_AddStringToObject(o, "pat", inst.patch);
    return o;
}

int keys_patch_save_as(const char *name);
int keys_patch_delete(const char *name);
static void keys_preset_load(const cJSON *node)
{
    { const cJSON *pj = cJSON_GetObjectItemCaseSensitive(node, "pat"); if (pj && cJSON_IsString(pj)) strlcpy(inst.patch, pj->valuestring, sizeof(inst.patch)); }
    if (!node) return;
    is_zone_t *z = &inst.zone[0];
    cJSON *j;
    bool old_synth = false;       // a patch the old Synth machine wrote: other key names, and its matrix in another order
    // the source and its oscillator values. A patch written by the old Synth machine has "eng" (0 VA / 1 FM / 2 WT)
    // and "note" where this one has "src" and "base": it loads as the matching oscillator patch.
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "src")) && cJSON_IsNumber(j)) inst.source = clampi(j->valueint, 0, SRC_N - 1);
    else if ((j = cJSON_GetObjectItemCaseSensitive(node, "eng")) && cJSON_IsNumber(j)) {
        old_synth = true;
        inst.source = clampi(j->valueint + 1, SRC_VA, SRC_WT);
        if ((j = cJSON_GetObjectItemCaseSensitive(node, "note")) && cJSON_IsNumber(j)) inst.base_note = j->valueint;
    }
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "shape")) && cJSON_IsNumber(j)) inst.shape = clampf((float)j->valuedouble, 0.0f, 1.0f);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "fmr")) && cJSON_IsNumber(j))   inst.fm_ratio = clampf((float)j->valuedouble, 0.25f, 16.0f);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "fmi")) && cJSON_IsNumber(j))   inst.fm_index = clampf((float)j->valuedouble, 0.0f, 8.0f);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "fold")) && cJSON_IsNumber(j))  inst.fold = clampf((float)j->valuedouble, 0.0f, 1.0f);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "wpos")) && cJSON_IsNumber(j))  inst.wpos = clampf((float)j->valuedouble, 0.0f, 1.0f);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "wave")) && cJSON_IsString(j) && j->valuestring[0] &&
        (!inst.wave_len || strcmp(inst.wave_name, j->valuestring) != 0)) keys_load_wave(j->valuestring);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "base"))  && cJSON_IsNumber(j)) inst.base_note = j->valueint;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "quant")) && cJSON_IsBool(j))   inst.quantize = cJSON_IsTrue(j);
    // read BEFORE "smp": it decides whether the reload below auto-tunes at all
    // (the stored root/fine then land on top either way)
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "atl"))   && cJSON_IsBool(j))   inst.autotune_load = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "atk"))   && cJSON_IsNumber(j)) inst.atk = clampf((float)j->valuedouble, 0.0005f, 2.0f);   // the Setup ranges (#72)
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "dec"))   && cJSON_IsNumber(j)) inst.dec = clampf((float)j->valuedouble, 0.001f, 2.0f);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "sus"))   && cJSON_IsNumber(j)) inst.sus = clampf((float)j->valuedouble, 0.0f, 1.0f);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "rel"))   && cJSON_IsNumber(j)) inst.rel = clampf((float)j->valuedouble, 0.001f, 3.0f);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "e2c"))   && cJSON_IsNumber(j)) inst.env_to_cut = clampf((float)j->valuedouble, 0.0f, 1.0f);
    // envelope 2: a patch from before it existed gets a copy of envelope 1 aimed at the filter (what it was)
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "at2")) && cJSON_IsNumber(j)) {
        inst.atk2 = clampf((float)j->valuedouble, 0.0005f, 2.0f);
        if ((j = cJSON_GetObjectItemCaseSensitive(node, "de2")) && cJSON_IsNumber(j)) inst.dec2 = clampf((float)j->valuedouble, 0.001f, 2.0f);
        if ((j = cJSON_GetObjectItemCaseSensitive(node, "su2")) && cJSON_IsNumber(j)) inst.sus2 = clampf((float)j->valuedouble, 0.0f, 1.0f);
        if ((j = cJSON_GetObjectItemCaseSensitive(node, "re2")) && cJSON_IsNumber(j)) inst.rel2 = clampf((float)j->valuedouble, 0.001f, 3.0f);
        if ((j = cJSON_GetObjectItemCaseSensitive(node, "e2d")) && cJSON_IsNumber(j)) inst.env2_dest = clampi(j->valueint, 0, E2_N - 1);
    } else if (cJSON_GetObjectItemCaseSensitive(node, "cvv") || cJSON_GetObjectItemCaseSensitive(node, "eng")) {
        // (only a WHOLE saved patch: a partial update from the web, {"cut":1200} or {"patsave":..}, has no "at2"
        //  either, and this used to throw envelope 2 away on every one of them -- review 12-23)
        inst.atk2 = inst.atk; inst.dec2 = inst.dec; inst.sus2 = inst.sus; inst.rel2 = inst.rel; inst.env2_dest = E2_CUT;
    }
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "cut"))   && cJSON_IsNumber(j)) inst.cutoff_base = clampf((float)j->valuedouble, 30.0f, 12000.0f);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "res"))   && cJSON_IsNumber(j)) inst.res01 = clampf((float)j->valuedouble, 0.0f, 1.0f);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "gld"))   && cJSON_IsNumber(j)) inst.glide = clampf((float)j->valuedouble, 0.0f, 2.0f);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "lvl"))   && cJSON_IsNumber(j)) inst.level = clampf((float)j->valuedouble, 0.0f, 1.0f);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "lfr"))   && cJSON_IsNumber(j)) inst.lfo_rate = clampf((float)j->valuedouble, 0.05f, 20.0f);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "lfd"))   && cJSON_IsNumber(j)) inst.lfo_depth = clampf((float)j->valuedouble, 0.0f, 1.0f);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "lfx"))   && cJSON_IsNumber(j)) inst.lfo_dest = clampi(j->valueint, LFO_OFF, LFO_TIMBRE);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "lfs"))   && cJSON_IsNumber(j)) inst.lfo_sync = j->valueint != 0;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "lfv"))   && cJSON_IsNumber(j)) inst.lfo_div = clampi(j->valueint, 0, LFO_DIV_N - 1);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "lfw"))   && cJSON_IsNumber(j)) inst.lfo_shape = clampi(j->valueint, 0, LFO_SHAPE_N - 1);
    // ZONES array wins when present: clear, then append each entry and restore
    // its tuning and loop after the load (loading resets both). Falls back to
    // the legacy single "smp" key so every existing patch and autosave still
    // loads — this is also the path /remote/params uses, which is how the
    // multisample was tested before it had any UI.
    const cJSON *zs = cJSON_GetObjectItemCaseSensitive(node, "zones");
    bool used_zones = false;
    // Samples load BEFORE the FX rack (fxrack_load moved below the zone
    // section, 2026-07-31). On the session's FIRST load — the boot autosave,
    // or a patch recall on a fresh machine — the arena ladder runs here, and
    // every FX slab allocated ahead of it (reverb tank ~170 KB, delay
    // ~690 KB, flanger ~90 KB) comes out of the largest PSRAM block the
    // ladder can win, permanently for the session (arena_ensure never
    // re-allocates). PAT_001 (5 zones + hall) restored only 4 zones under the
    // old order. The reverb is also faded OFF across the loads: loading under
    // a running hall lost the last zone twice on hardware while the OFF-first
    // sequence restored all 5 both times — that same-boot difference is NOT
    // explained by the arena ordering alone (the arena is session-sticky), so
    // the mechanism is not fully pinned; this keeps the sequence that has the
    // hardware evidence. fxrack_load below restores the preset's mode.
    // the zones array naming exactly the zones already loaded (a web Apply
    // posts them back): apply root/fine/loop in place instead of clearing and
    // reloading the whole arena, with the reverb forced off meanwhile (#163)
    bool same = cJSON_IsArray(zs) && cJSON_GetArraySize(zs) == inst.nzones && inst.nzones > 0 && !s_unloaded_zones;
    if (same) {
        int k = 0;
        const cJSON *e = NULL;
        cJSON_ArrayForEach(e, zs) {
            const cJSON *sj = cJSON_GetObjectItemCaseSensitive(e, "smp");
            if (!cJSON_IsString(sj) || !inst.zone[k].frames || strcmp(inst.zone[k].sample, sj->valuestring) != 0) { same = false; break; }
            k++;
        }
    }
    bool will_load = !same && (cJSON_IsArray(zs) && cJSON_GetArraySize(zs) > 0);
    if (!will_load) {
        const cJSON *sj = cJSON_GetObjectItemCaseSensitive(node, "smp");
        will_load = cJSON_IsString(sj) && sj->valuestring[0];
    }
    if (will_load && inst.rv.slab && inst.rv.mode != RV_OFF)
        reverb_set_mode(&inst.rv, RV_OFF);
    if (cJSON_IsArray(zs) && cJSON_GetArraySize(zs) > 0) {
        used_zones = true;
        if (!same) {
            keys_clear_zones();
            uz_lock();                           // readers see the whole list meanwhile
            cJSON_Delete(s_loading_zones);
            s_loading_zones = cJSON_Duplicate(zs, 1);
            uz_unlock();
        }
        const cJSON *e = NULL;
        int zk = 0;
        cJSON_ArrayForEach(e, zs) {
            const cJSON *sj = cJSON_GetObjectItemCaseSensitive(e, "smp");
            if (!cJSON_IsString(sj) || !sj->valuestring[0]) continue;
            if (same) zk++;
            else if (keys_load_zone_at(-1, sj->valuestring) != 0) {
                ESP_LOGW("keys", "zone %s did not load — kept in the patch", sj->valuestring);
                uz_add(e);
                continue;
            }
            is_zone_t *zz = same ? &inst.zone[zk - 1] : &inst.zone[inst.nzones - 1];
            const cJSON *q;
            if ((q = cJSON_GetObjectItemCaseSensitive(e, "root")) && cJSON_IsNumber(q))
                zz->root = (uint8_t)clampi(q->valueint, 0, 127);
            if ((q = cJSON_GetObjectItemCaseSensitive(e, "fn"))   && cJSON_IsNumber(q))
                zz->fine = clampf((float)q->valuedouble, -1.0f, 1.0f);   // as the flat path (#71)
            if ((q = cJSON_GetObjectItemCaseSensitive(e, "lm"))   && cJSON_IsNumber(q))
                zz->loop_mode = (uint8_t)q->valueint;
            if ((q = cJSON_GetObjectItemCaseSensitive(e, "ls"))   && cJSON_IsNumber(q))
                zz->loop_start = (uint32_t)q->valuedouble;
            if ((q = cJSON_GetObjectItemCaseSensitive(e, "le"))   && cJSON_IsNumber(q))
                zz->loop_end = (uint32_t)q->valuedouble;
            if ((q = cJSON_GetObjectItemCaseSensitive(e, "lx"))   && cJSON_IsNumber(q))
                zz->loop_xfade = (uint32_t)q->valuedouble;
            if (zz->loop_end > zz->frames) zz->loop_end = zz->frames;
            if (zz->loop_start >= zz->loop_end) zz->loop_start = 0;
        }
        if (!same) { inst.edit_zone = 0; keys_build_peaks(); }   // peaks showed the LAST zone loaded (#69)
        uz_lock();
        cJSON_Delete(s_loading_zones);
        s_loading_zones = NULL;
        uz_unlock();
    }
    // load the sample FIRST (it resets loop points), then restore them
    else if ((j = cJSON_GetObjectItemCaseSensitive(node, "smp"))   && cJSON_IsString(j) && j->valuestring[0]) keys_load_zone(j->valuestring);
    // The flat keys describe ZONE 0 ONLY, and only in the pre-multisample layout.
    // They must not run after a "zones" array: preset_save writes both, so a
    // round trip is harmless, but /remote/params is a PARTIAL preset and any
    // caller sending zones alongside a leftover flat key (a readback edited and
    // re-posted, which is exactly how the multisample gets driven with no UI yet)
    // silently loses zone 0's tuning and loop to the legacy copy.
    if (!used_zones) {
        if ((j = cJSON_GetObjectItemCaseSensitive(node, "root"))  && cJSON_IsNumber(j)) z->root = (uint8_t)clampi(j->valueint, 0, 127);   // #71
        if ((j = cJSON_GetObjectItemCaseSensitive(node, "fn"))    && cJSON_IsNumber(j)) z->fine = clampf((float)j->valuedouble, -1.0f, 1.0f);
        if ((j = cJSON_GetObjectItemCaseSensitive(node, "lm"))    && cJSON_IsNumber(j)) z->loop_mode = (uint8_t)j->valueint;
        if ((j = cJSON_GetObjectItemCaseSensitive(node, "ls"))    && cJSON_IsNumber(j)) z->loop_start = (uint32_t)j->valuedouble;
        if ((j = cJSON_GetObjectItemCaseSensitive(node, "le"))    && cJSON_IsNumber(j)) z->loop_end = (uint32_t)j->valuedouble;
        if ((j = cJSON_GetObjectItemCaseSensitive(node, "lx"))    && cJSON_IsNumber(j)) z->loop_xfade = (uint32_t)j->valuedouble;
        if (z->frames) {
            if (z->loop_end > z->frames) z->loop_end = z->frames;
            if (z->loop_start >= z->loop_end) z->loop_start = 0;
        }
    }
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "stf")) && cJSON_IsNumber(j)) {
        float s = (float)j->valuedouble;
        inst.start_frac = s < 0 ? 0 : s > 0.99f ? 0.99f : s;
    }
    fxrack_load(&inst_rk, node);   // slots + every effect param — AFTER the
                                   // zone loads, see the ordering note above
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "pcv")) && cJSON_IsNumber(j)) inst.pitch_src = (int8_t)(j->valueint & 7);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "gtr")) && cJSON_IsNumber(j)) inst.gate_src = (j->valueint == 9) ? 9 : 8;
    {   // a knob map saved before the module-wide knob order (12-19) is dropped
        const cJSON *cvv = cJSON_GetObjectItemCaseSensitive(node, "cvv");
        if (cvv && cJSON_IsNumber(cvv) && cvv->valueint >= 2) {
            cvmtx_load(&inst.mtx, node);
            if (old_synth) {
                // The old Synth's destinations were Cutoff, Reso, Timbre, Env>Cut, LFO Rate, LFO Depth, Level, Pitch.
                // Read as ours they put K5 on Env>Cut and K6 on Level (Arlo, 12-23, the day of the merge). Move each
                // to its place here; LFO Rate and LFO Depth have no destination in this machine and are dropped.
                static const int8_t from[ISM_N] = { 0, 1, 3, 6, 7, 2, -1, -1 };     // ISM_* <- old index
                int8_t src[ISM_N]; uint8_t mode[ISM_N]; float amt[ISM_N];
                for (int d = 0; d < ISM_N; d++) {
                    const int o = from[d];
                    src[d]  = o >= 0 ? inst.mtx.src[o] : -1;
                    mode[d] = o >= 0 ? (uint8_t)inst.mtx.mode[o] : (uint8_t)CVM_OFFSET;
                    amt[d]  = o >= 0 ? inst.mtx.amt[o] : 0.0f;
                }
                for (int d = 0; d < ISM_N; d++) { inst.mtx.src[d] = src[d]; inst.mtx.mode[d] = mode[d]; inst.mtx.amt[d] = amt[d]; }
            }
            cvmtx_rearm(&inst.mtx);   // re-arm knob takeover against the loaded values
        }
    }
    // "patsave": save the state as it now stands as a NAMED patch (last, so the rest of the message is in it)
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "patsave")) && cJSON_IsString(j)) keys_patch_save_as(j->valuestring);
    // (the web page's patch list: load one, delete one. A patch file holds none of these keys, so nothing recurses.)
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "patload")) && cJSON_IsString(j)) keys_patch_load(j->valuestring);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "patdel")) && cJSON_IsString(j)) keys_patch_delete(j->valuestring);
}

// ---- named patch files: usr/keys/PAT_NNN.jsn (shared preset_store) ---------
// The autosave (de)serializers above do the state work; keys_preset_load
// already re-arms knob takeover (cvmtx_rearm) and reloads the sample.
// (usr/synth since 12-23, when this machine took the name Synth: the old Synth machine's patches are there and load)
static const preset_store_t KS_PS = { "/sdcard/usr/synth", "PAT_" };

// ---- BUILT-IN PATCHES (12-23, Arlo: a couple of simple presets using the synth voices) ----------------------
// They live in the firmware, so they are there on a blank card; the patch list shows them after the saved ones.
// Each is the same JSON a saved patch holds, but only the SOUND: no knob routing and no sample, and the two FX
// slots and the reverb are switched off. K5-K8 pick a value up again when they are moved.
static const struct { const char *name, *json; } KS_BUILTIN[] = {
    { "BASS", "{\"fold\":0,\"wpos\":0,\"gld\":0,\"lvl\":0.8,\"lfx\":0,\"lfs\":0,\"lfw\":0,\"lfr\":5,\"lfd\":0,\"fxsl\":[0,0],\"rvmx\":0,\"e2d\":0,\"fmr\":2,\"fmi\":2,\"shape\":0.0,\"res\":0.3,\"src\":1,\"cut\":380,\"e2c\":0.55,\"atk\":0.002,\"dec\":0.25,\"sus\":0.7,\"rel\":0.12,\"at2\":0.001,\"de2\":0.2,\"su2\":0.0,\"re2\":0.1}" },
    { "ACID", "{\"fold\":0,\"wpos\":0,\"gld\":0.05,\"lvl\":0.8,\"lfx\":0,\"lfs\":0,\"lfw\":0,\"lfr\":5,\"lfd\":0,\"fxsl\":[0,0],\"rvmx\":0,\"e2d\":0,\"fmr\":2,\"fmi\":2,\"shape\":0.0,\"res\":0.82,\"src\":1,\"cut\":240,\"e2c\":0.85,\"atk\":0.002,\"dec\":0.2,\"sus\":0.8,\"rel\":0.06,\"at2\":0.001,\"de2\":0.13,\"su2\":0.0,\"re2\":0.08}" },
    { "SQ LEAD", "{\"fold\":0,\"wpos\":0,\"gld\":0.04,\"lvl\":0.8,\"lfx\":2,\"lfs\":0,\"lfw\":0,\"lfr\":5.5,\"lfd\":0.08,\"fxsl\":[0,0],\"rvmx\":0,\"e2d\":0,\"fmr\":2,\"fmi\":2,\"shape\":1.0,\"res\":0.25,\"src\":1,\"cut\":1900,\"e2c\":0.3,\"atk\":0.005,\"dec\":0.3,\"sus\":0.8,\"rel\":0.2,\"at2\":0.005,\"de2\":0.4,\"su2\":0.5,\"re2\":0.2}" },
    { "PLUCK", "{\"fold\":0,\"wpos\":0,\"gld\":0,\"lvl\":0.8,\"lfx\":0,\"lfs\":0,\"lfw\":0,\"lfr\":5,\"lfd\":0,\"fxsl\":[0,0],\"rvmx\":0,\"e2d\":0,\"fmr\":2,\"fmi\":2,\"shape\":0.5,\"res\":0.35,\"src\":1,\"cut\":300,\"e2c\":1.0,\"atk\":0.001,\"dec\":0.35,\"sus\":0.0,\"rel\":0.25,\"at2\":0.001,\"de2\":0.09,\"su2\":0.0,\"re2\":0.09}" },
    { "PAD", "{\"fold\":0,\"wpos\":0,\"gld\":0,\"lvl\":0.8,\"lfx\":1,\"lfs\":0,\"lfw\":0,\"lfr\":0.3,\"lfd\":0.3,\"fxsl\":[0,0],\"rvmx\":0,\"e2d\":0,\"fmr\":2,\"fmi\":2,\"shape\":0.2,\"res\":0.2,\"src\":1,\"cut\":800,\"e2c\":0.4,\"atk\":0.6,\"dec\":0.8,\"sus\":0.8,\"rel\":1.4,\"at2\":1.2,\"de2\":1.0,\"su2\":0.6,\"re2\":1.4}" },
    { "E PIANO", "{\"fold\":0,\"wpos\":0,\"gld\":0,\"lvl\":0.8,\"lfx\":0,\"lfs\":0,\"lfw\":0,\"lfr\":5,\"lfd\":0,\"fxsl\":[0,0],\"rvmx\":0,\"e2d\":0,\"fmr\":1.0,\"fmi\":2.5,\"shape\":0,\"res\":0.05,\"src\":2,\"cut\":6000,\"e2c\":0.0,\"atk\":0.002,\"dec\":1.4,\"sus\":0.0,\"rel\":0.35,\"at2\":0.002,\"de2\":1.4,\"su2\":0.0,\"re2\":0.35}" },
    { "BELL", "{\"fold\":0,\"wpos\":0,\"gld\":0,\"lvl\":0.8,\"lfx\":0,\"lfs\":0,\"lfw\":0,\"lfr\":5,\"lfd\":0,\"fxsl\":[0,0],\"rvmx\":0,\"e2d\":0,\"fmr\":3.5,\"fmi\":5.0,\"shape\":0,\"res\":0.05,\"src\":2,\"cut\":6000,\"e2c\":0.0,\"atk\":0.001,\"dec\":2.0,\"sus\":0.0,\"rel\":1.5,\"at2\":0.001,\"de2\":2.0,\"su2\":0.0,\"re2\":1.5}" },
    { "FM BASS", "{\"fold\":0,\"wpos\":0,\"gld\":0,\"lvl\":0.8,\"lfx\":0,\"lfs\":0,\"lfw\":0,\"lfr\":5,\"lfd\":0,\"fxsl\":[0,0],\"rvmx\":0,\"e2d\":0,\"fmr\":1.0,\"fmi\":6.0,\"shape\":0,\"res\":0.15,\"src\":2,\"cut\":2500,\"e2c\":0.3,\"atk\":0.001,\"dec\":0.3,\"sus\":0.3,\"rel\":0.1,\"at2\":0.001,\"de2\":0.15,\"su2\":0.0,\"re2\":0.1}" },
    { "ZAP", "{\"fold\":0,\"wpos\":0,\"gld\":0,\"lvl\":0.8,\"lfx\":0,\"lfs\":0,\"lfw\":0,\"lfr\":5,\"lfd\":0,\"fxsl\":[0,0],\"rvmx\":0,\"e2d\":1,\"fmr\":2,\"fmi\":2,\"shape\":1.0,\"res\":0.2,\"src\":1,\"cut\":3000,\"e2c\":0.8,\"atk\":0.001,\"dec\":0.28,\"sus\":0.0,\"rel\":0.1,\"at2\":0.001,\"de2\":0.07,\"su2\":0.0,\"re2\":0.07}" },
};
#define KS_NBUILTIN ((int)(sizeof(KS_BUILTIN) / sizeof(KS_BUILTIN[0])))

int keys_patch_save(char *id_out, size_t n)
{
    char id[12] = "";
    const int r = preset_store_save(&KS_PS, keys_preset_save(), id, sizeof(id));
    if (r == 0) strlcpy(inst.patch, id, sizeof(inst.patch));
    if (id_out && n) strlcpy(id_out, id, n);
    return r;
}

// a NAMED patch (the web's way to name one: POST /remote/params {"patsave":"MY BASS"})
int keys_patch_save_as(const char *name)
{
    if (!preset_store_name_ok(name)) return -2;
    char was[sizeof(inst.patch)]; strlcpy(was, inst.patch, sizeof(was));
    strlcpy(inst.patch, name, sizeof(inst.patch));
    const int r = preset_store_save_as(&KS_PS, keys_preset_save(), name);
    if (r != 0) strlcpy(inst.patch, was, sizeof(inst.patch));
    return r;
}
int keys_patch_delete(const char *name)
{
    const int r = preset_store_delete(&KS_PS, name);
    if (r == 0 && strcmp(inst.patch, name) == 0) inst.patch[0] = 0;
    return r;
}
int keys_patch_load(const char *id)
{
    cJSON *root = preset_store_load(&KS_PS, id);       // the card first: a saved patch with a built-in's name is the user's
    for (int b = 0; b < KS_NBUILTIN && !root; b++)
        if (strcmp(id, KS_BUILTIN[b].name) == 0) root = cJSON_Parse(KS_BUILTIN[b].json);
    if (!root) return -1;
    keys_preset_load(root);
    cJSON_Delete(root);
    strlcpy(inst.patch, id, sizeof(inst.patch));
    return 0;
}

int keys_patch_list(char ids[][12], int max)
{
    int n = preset_store_list(&KS_PS, ids, max);
    if (n < 0) n = 0;
    const int saved = n;
    for (int b = 0; b < KS_NBUILTIN && n < max; b++) {          // the built-in ones, after the saved (once: a saved one of that name stands for it)
        bool dup = false;
        for (int k = 0; k < saved; k++) if (strcasecmp(ids[k], KS_BUILTIN[b].name) == 0) dup = true;
        if (!dup) strlcpy(ids[n++], KS_BUILTIN[b].name, 12);
    }
    return n;
}

// GET /synth/builtin -- the names of the built-in patches, for the web page's patch list (they are not files, so
// GET /presets cannot see them). Served only while Synth is the machine. A constant table: nothing to lock.
static esp_err_t keys_builtin_get(httpd_req_t *req)
{
    char out[KS_NBUILTIN * 16 + 24];
    int o = sprintf(out, "{\"names\":[");
    for (int b = 0; b < KS_NBUILTIN; b++) o += sprintf(out + o, "%s\"%s\"", b ? "," : "", KS_BUILTIN[b].name);
    sprintf(out + o, "]}");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}
const httpd_uri_t keys_web_uris[] = {
    { .uri = "/synth/builtin", .method = HTTP_GET, .handler = keys_builtin_get },
};

extern const machine_ui_t keys_menu_ui;

static int keys_inputs(machine_input_t *o, int max)
{
    int n = 0;
    MI_ADD(mi_pick("Pitch (V/oct)", "pcv", inst.pitch_src, 0, MI_CV));
    MI_ADD(mi_pick("Gate", "gtr", inst.gate_src, 8, MI_TR));
    // K5..K8 are ABSOLUTE matrix entries (mxs/mxm), not fixed jobs
    return n;
}

const machine_t machine_instsampler = {
    .name = "Synth",     // (it was "Keys" until 12-23; the old Synth machine is merged into it)
    .start = keys_start,
    .stop = keys_stop,
    .process = keys_process,
    .preset_save = keys_preset_save,
    .preset_load = keys_preset_load,
    .inputs = keys_inputs,
    .ui = &keys_menu_ui,
};
