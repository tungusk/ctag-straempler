// Synth voice engine (see synth_priv.h). Monophonic subtractive voice:
// polyBLEP saw<->square osc -> SVF low-pass (env-modulated cutoff) -> ADSR VCA.
// Pitch on CV1 (1V/oct), gate on TR1. process() is pure DSP — no SD/heap/blocking.
#include <string.h>
#include <math.h>
#include "esp_heap_caps.h"
#include "cJSON.h"
#include "machine.h"
#include "audio.h"
#include "cvsmooth.h"
#include "svf.h"
#include "sample_ram.h"
#include "preset_store.h"
#include "fxchain.h"
#include "clock.h"        // core clock: LFO tempo sync
#include "synth_priv.h"

sy_state_t sy;
fxrack_t sy_rk;    // FX rack pointer-view (initialized in synth_start)

// anti-aliasing correction at a phase discontinuity (t = phase, dt = phase inc)
static inline float polyblep(float t, float dt)
{
    if (t < dt)            { t /= dt;          return t + t - t * t - 1.0f; }
    if (t > 1.0f - dt)     { t = (t - 1.0f)/dt; return t * t + t + t + 1.0f; }
    return 0.0f;
}

static void note_from_cv(int cv1)
{
    float semis = (float)(cv1 - SY_CV1_ZERO) / SY_CTS_PER_ST;   // offset from base note
    float note = (float)sy.base_note + semis;
    if (sy.quantize) note = roundf(note);
    if (note < 0) note = 0;
    if (note > 127) note = 127;
    sy.freq = 440.0f * powf(2.0f, (note - 69.0f) / 12.0f);      // MIDI note -> Hz
}

int synth_load_wave(const char *name)
{
    if (!name || !name[0]) return -1;
    if (!sy.wave) {
        sy.wave = heap_caps_malloc((size_t)SY_WT_MAX * sizeof(int16_t), MALLOC_CAP_SPIRAM);
        if (!sy.wave) return -1;
    }
    // the load overwrites the table in place: stop the oscillator reading it
    // first, or a held note plays the half-written table as noise
    sy.wave_len = 0;
    machine_block_wait();
    uint32_t n = sample_load(name, sy.wave, SY_WT_MAX, true);   // mono
    if (n < 2) { sy.wave_len = 0; sy.wave_name[0] = 0; return -1; }
    sy.wave_len = (int)n;
    strlcpy(sy.wave_name, name, sizeof(sy.wave_name));
    return 0;
}

static esp_err_t synth_start(void)
{
    memset(&sy, 0, sizeof(sy));
    sy.engine = ENG_VA;
    sy.base_note = 48;          // C3
    sy.quantize = true;
    sy.shape = 0.15f;           // mostly saw
    sy.fm_ratio = 2.0f;         // FM: modulator = 2x carrier
    sy.fm_index = 3.0f;         // FM: a bright-ish plucky depth
    sy.atk = 0.005f; sy.dec = 0.20f; sy.sus = 0.7f; sy.rel = 0.30f;
    sy.env_to_cut = 0.5f;
    sy.glide = 0.0f;
    sy.cur_freq = 0.0f;
    sy.lfo_rate = 5.0f;
    sy.lfo_depth = 0.0f;
    sy.lfo_dest = LFO_OFF;
    sy.lfo_sync = false;
    sy.lfo_div = 4;              // one beat per cycle
    sy.lfo_shape = LFO_SINE;
    sy.level = 0.8f;
    sy.cutoff_base = 1200.0f;
    sy.res01 = 0.2f;
    sy.freq = 261.6f;           // C4-ish until CV read
    sy.pitch_src = 0; sy.gate_src = 8;   // CV1 / TR1 unless the preset says otherwise
    cvmtx_init(&sy.mtx, synth_mtx_labels, SYM_N, synth_mtx_defaults);   // knobs as ABS entries, floors armed
    svf_reset(&sy.flt_l);
    fxfilter_init(&sy.filt);
    fxfilter_init(&sy.band);
    sy.fx_slot[0] = sy.fx_slot[1] = FXK_OFF;
    sy_rk = (fxrack_t){ .od = &sy.od, .flg = &sy.flg, .trem = &sy.trem, .dly = &sy.dly,
                        .filt = &sy.filt, .band = &sy.band, .rv = &sy.rv, .slot = sy.fx_slot, .no_filter = true };
    return ESP_OK;
}

static void synth_stop(void)
{
    if (sy.wave) { heap_caps_free(sy.wave); sy.wave = NULL; }
    sy.wave_len = 0;
    reverb_free(&sy.rv);
    fxdelay_free(&sy.dly);
    flanger_free(&sy.flg);
}

// CV matrix destination names (order = the SYM_* enum). Source conditioning +
// page + persistence all live in the shared cvmtx widget now.
const char *const synth_mtx_labels[SYM_N] = {
    "Cutoff", "Reso", "Timbre", "Env>Cut", "LFO Rate", "LFO Dep", "Level", "Pitch"
};
// the panel knobs as ABSOLUTE matrix entries: K5 timbre, K6 cutoff, K7 reso,
// K8 env>cut (CV5..8 = 4..7). Built units have all four; this dev unit's K5/K8
// are weak, which is what the takeover (default holds until moved) is for.
// 12-19 (Arlo): the module's knob order. K8 is the filter on every machine,
// resonance sits beside it on K7.
//   K5 timbre   K6 env>cut   K7 resonance   K8 cutoff
const int8_t synth_mtx_defaults[SYM_N] = { 7, 6, 4, 5, -1, -1, -1, -1 };

static void synth_process(int32_t out[MACHINE_BLOCK],
                          const int32_t in[MACHINE_BLOCK],
                          const machine_io_t *io)
{
    (void)in;
    static cvmed_t med[8];
    int cvm[8];
    for (int k = 0; k < 8; k++) cvm[k] = cvmed_step(&med[k], io->cv[k]);

    // the macro knobs are ABSOLUTE matrix entries now (synth_mtx_defaults);
    // the takeover + apply happen in the CV matrix section below
    sy.cv1_disp = cvm[0];
    // gate on TR1 (active low) or a web/soft MIDI note; computed up here so the
    // pitch holds through the release tail instead of snapping to the C3 fallback
    bool g = !(io->trig_level & (1 << (sy.gate_src - 8))) || audio_midi_gate();
    if (g) {                                          // freeze sy.freq while ungated
        if (audio_midi_gate()) {                      // web MIDI wins while held
            float n = (float)audio_midi_note();
            sy.freq = 440.0f * powf(2.0f, (n - 69.0f) / 12.0f);
        } else
            note_from_cv(cvm[sy.pitch_src & 7]);      // 1V/oct pitch (CV1 by default)
    }

    // ---- CV matrix: assigned CVs modulate params ON TOP of the knob/Setup base
    // (block-rate; median-conditioned; ch1/2 rescaled from their idle floor) ----
    { static int s_eng = -1;                          // engine change: recapture the knobs
      if (s_eng != sy.engine) { s_eng = sy.engine; cvmtx_rearm(&sy.mtx); } }
    cvmtx_track(&sy.mtx, cvm);                        // ch1/2 idle-floor follow + ABS takeover
    // ABSOLUTE entries (the knobs by default): once moved past the threshold
    // the source REPLACES the base value — the old K5..K8 code, same curves
    float kk;
    if (cvmtx_abs(&sy.mtx, SYM_CUTOFF, &kk)) sy.cutoff_base = 10.0f * powf(600.0f, kk);   // 10 Hz .. 6 kHz (log)
    if (cvmtx_abs(&sy.mtx, SYM_RES, &kk))    sy.res01 = kk;
    if (cvmtx_abs(&sy.mtx, SYM_ENVCUT, &kk)) sy.env_to_cut = kk;
    if (cvmtx_abs(&sy.mtx, SYM_TIMBRE, &kk)) {        // engine-aware: VA shape / FM index / WT fold
        if (sy.engine == ENG_FM)      sy.fm_index = kk * 8.0f;
        else if (sy.engine == ENG_WT) sy.fold     = kk;
        else                          sy.shape    = kk;
    }
    float m_cut = 0, m_res = 0, m_tmb = 0, m_e2c = 0, m_lfr = 0, m_lfd = 0, m_lvl = 0, m_semi = 0;
    for (int d = 0; d < SYM_N; d++) {
        float av = cvmtx_val(&sy.mtx, cvm, d);        // amt * conditioned CV (0 for ABS entries)
        // an ABS source on a dest with no natural absolute meaning acts as a
        // bipolar knob around centre, through the same offset scaling
        if (av == 0.0f && d >= SYM_LFORATE && cvmtx_abs(&sy.mtx, d, &kk)) av = (kk - 0.5f) * 2.0f;
        if (av == 0.0f) continue;
        switch (d) {
            case SYM_CUTOFF:   m_cut  += av * 4000.0f; break;
            case SYM_RES:      m_res  += av;           break;
            case SYM_TIMBRE:   m_tmb  += av;           break;
            case SYM_ENVCUT:   m_e2c  += av;           break;
            case SYM_LFORATE:  m_lfr  += av * 20.0f;   break;
            case SYM_LFODEPTH: m_lfd  += av;           break;
            case SYM_LEVEL:    m_lvl  += av;           break;
            case SYM_PITCH:    m_semi += av * 24.0f;   break;
        }
    }
    float cutoff_eff = sy.cutoff_base + m_cut;
    if (cutoff_eff < 8.0f) cutoff_eff = 8.0f;
    if (cutoff_eff > 6500.0f) cutoff_eff = 6500.0f;
    float res_eff = sy.res01 + m_res;       if (res_eff < 0) res_eff = 0; else if (res_eff > 1) res_eff = 1;
    float e2c_eff = sy.env_to_cut + m_e2c;  if (e2c_eff < 0) e2c_eff = 0; else if (e2c_eff > 1) e2c_eff = 1;
    float lvl_eff = sy.level + m_lvl;        if (lvl_eff < 0) lvl_eff = 0; else if (lvl_eff > 1.2f) lvl_eff = 1.2f;
    float lfr_eff = sy.lfo_rate + m_lfr;     if (lfr_eff < 0.01f) lfr_eff = 0.01f; else if (lfr_eff > 30.0f) lfr_eff = 30.0f;
    float lfd_eff = sy.lfo_depth + m_lfd;    if (lfd_eff < 0) lfd_eff = 0; else if (lfd_eff > 1) lfd_eff = 1;
    float pitch_mult = (m_semi != 0.0f) ? exp2f(m_semi / 12.0f) : 1.0f;
    float shape_eff = sy.shape + m_tmb;      if (shape_eff < 0) shape_eff = 0; else if (shape_eff > 1) shape_eff = 1;
    float fmidx_eff = sy.fm_index + m_tmb * 8.0f; if (fmidx_eff < 0) fmidx_eff = 0; else if (fmidx_eff > 12.0f) fmidx_eff = 12.0f;
    float fold_eff  = sy.fold + m_tmb;       if (fold_eff < 0) fold_eff = 0; else if (fold_eff > 1) fold_eff = 1;

    // gate on TR1 (active low); soft trigs from teleremote are already merged in
    // (g computed above so pitch can freeze through the release tail)
    if (g && !sy.gate)      sy.env_stage = ENV_ATK;   // note on (retrigger)
    else if (!g && sy.gate) sy.env_stage = ENV_REL;   // note off
    sy.gate = g;

    // per-block envelope increments (linear; clamp times so we never div by 0)
    float atk = sy.atk > 0.0005f ? sy.atk : 0.0005f;
    float dec = sy.dec > 0.0005f ? sy.dec : 0.0005f;
    float rel = sy.rel > 0.0005f ? sy.rel : 0.0005f;
    float atk_inc = 1.0f / (atk * SY_RATE);
    float dec_inc = (1.0f - sy.sus) / (dec * SY_RATE);
    float rel_inc = 1.0f / (rel * SY_RATE);

    // glide (portamento): slew the sounding frequency toward the target note
    if (sy.cur_freq <= 0.0f) sy.cur_freq = sy.freq;    // first note: snap, no glide from 0
    if (sy.glide > 0.0005f) {
        float blockdur = (float)(MACHINE_BLOCK / 2) / SY_RATE;   // one block of frames
        float coef = 1.0f - expf(-blockdur / sy.glide);
        sy.cur_freq += (sy.freq - sy.cur_freq) * coef;
    } else {
        sy.cur_freq = sy.freq;
    }
    // LFO (per block — sub-audio, so block granularity is smooth) -> pitch or cutoff
    float blockdur2 = (float)(MACHINE_BLOCK / 2) / (float)SY_RATE;
    // sync/division/shape all live in util/lfo (Keys runs the same one)
    float lfo = lfo_tick(&sy.lfo, sy.lfo_shape, lfr_eff, sy.lfo_sync, sy.lfo_div,
                         clock_core_beat_bpm(), clock_core_pulses(), clock_core_ppb(),
                         blockdur2);
    float lfo_cut = (sy.lfo_dest == LFO_CUT)   ? (1.0f + lfo * lfd_eff * 0.8f) : 1.0f;
    float lfo_pit = (sy.lfo_dest == LFO_PITCH) ? exp2f(lfo * lfd_eff * 2.0f / 12.0f) : 1.0f;

    float dt = sy.cur_freq * lfo_pit * pitch_mult / SY_RATE;   // phase increment (+ vibrato + matrix pitch)
    if (dt > 0.5f) dt = 0.5f;                          // Nyquist guard
    float q = svf_damp(res_eff, 0.6f, 2.0f);          // 0..1 -> damping (2 = clean)

    // a NaN/Inf latched in the SVF is PERMANENT silence (NaN fails the output
    // clamp below, so every sample reads 0) — it looked like "FM killed the
    // audio". Recover the filter if a prior block blew it up. The shared svf is
    // trapezoidal since 2026-09-16 and stable at any cutoff; this stays as a guard.
    if (!(fabsf(sy.flt_l.lp) < 1e9f) || !(fabsf(sy.flt_l.bp) < 1e9f))
        svf_reset(&sy.flt_l);

    int frames = MACHINE_BLOCK / 2;
    // The filter coefficient costs an asinf, a tanf and two divides, all software on
    // this CPU: work it out ONCE a block from where the envelope stands and ramp to
    // it from last block's (the cutoff follows the envelope 0.7 ms late).
    // 1.0 = Chamberlin stability ceiling (fc ~ SR/6); 1.5 let a bright, high-energy
    // FM tone drive the low-damping filter into self-oscillation and blow up to NaN.
    float fcoef = sy.fcoef_z, fcoef_inc;
    {
        float fc = (cutoff_eff + sy.env * e2c_eff * 5000.0f) * lfo_cut;
        if (fc < 8.0f) fc = 8.0f;   // let the cutoff close nearly all the way down
        float target = svf_coef(fc, SY_RATE, 1.0f);
        if (!(fcoef > 0.0f)) fcoef = target;
        fcoef_inc = (target - fcoef) * (1.0f / (float)frames);
        sy.fcoef_z = target;
    }
    for (int f = 0; f < frames; f++) {
        // envelope
        switch (sy.env_stage) {
            case ENV_ATK: sy.env += atk_inc; if (sy.env >= 1.0f) { sy.env = 1.0f; sy.env_stage = ENV_DEC; } break;
            case ENV_DEC: sy.env -= dec_inc; if (sy.env <= sy.sus) { sy.env = sy.sus; sy.env_stage = ENV_SUS; } break;
            case ENV_SUS: sy.env = sy.sus; break;
            case ENV_REL: sy.env -= rel_inc; if (sy.env <= 0.0f) { sy.env = 0.0f; sy.env_stage = ENV_IDLE; } break;
            default:      sy.env = 0.0f; break;
        }

        // oscillator
        float osc;
        if (sy.engine == ENG_FM) {
            // 2-operator FM: carrier phase-modulated by a sine at ratio*freq,
            // modulation index scaled by the envelope (classic FM pluck/bell)
            const float TWO_PI = 6.2831853f;
            float mod = sinf(TWO_PI * sy.mphase);
            osc = sinf(TWO_PI * sy.phase + fmidx_eff * sy.env * mod);
            float mdt = dt * sy.fm_ratio;
            sy.mphase += mdt; sy.mphase -= (float)(int)sy.mphase;   // wrap 0..1
        } else if (sy.engine == ENG_WT && sy.wave && sy.wave_len > 1) {
            // wavetable: one phase traversal = one pass of the loaded wave, at the
            // note pitch (linear interpolation; no band-limiting -> some alias high up)
            int wl = sy.wave_len;                     // ONE read: a load zeroes it mid-block
            if (wl < 2) wl = 2;
            float fpos = sy.phase * (float)wl;
            int i0 = (int)fpos;
            float fr = fpos - (float)i0;
            if (i0 >= wl) i0 = wl - 1;
            int i1 = i0 + 1; if (i1 >= wl) i1 = 0;
            osc = ((float)sy.wave[i0] + ((float)sy.wave[i1] - (float)sy.wave[i0]) * fr) / 32768.0f;
            if (fold_eff > 0.001f) {                  // knob7 wavefold: drive + reflect for a WT timbre sweep
                osc *= 1.0f + fold_eff * 4.0f;
                while (osc >  1.0f) osc =  2.0f - osc;
                while (osc < -1.0f) osc = -2.0f - osc;
            }
        } else {
            // polyBLEP saw <-> square morph
            float saw = 2.0f * sy.phase - 1.0f - polyblep(sy.phase, dt);
            float sq  = (sy.phase < 0.5f ? 1.0f : -1.0f) + polyblep(sy.phase, dt);
            float t2 = sy.phase + 0.5f; if (t2 >= 1.0f) t2 -= 1.0f;
            sq -= polyblep(t2, dt);
            osc = saw + (sq - saw) * shape_eff;
        }
        sy.phase += dt; if (sy.phase >= 1.0f) sy.phase -= 1.0f;

        // filter: cutoff opened by the envelope + LFO wobble; SVF low-pass tap
        fcoef += fcoef_inc;         // worked out once a block, above the loop
        float lp;
        svf_step(&sy.flt_l, osc, fcoef, q, &lp, NULL, NULL);

        // VCA + scale to int16 with headroom + hard clamp
        float y = lp * sy.env * lvl_eff * 12000.0f;
        if (y > 32767.0f) y = 32767.0f; else if (y < -32768.0f) y = -32768.0f;
        int32_t s = ((int32_t)(int16_t)y) << 16;
        out[f * 2] = s;
        out[f * 2 + 1] = s;
    }

    // FX rack: generic slots in order -> reverb, float chain + soft limiter.
    fxrack_process_i32(&sy_rk, out, frames);
}

static cJSON *synth_preset_save(void)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "eng", sy.engine);
    cJSON_AddStringToObject(o, "wave", sy.wave_name);
    cJSON_AddNumberToObject(o, "note", sy.base_note);
    cJSON_AddBoolToObject(o, "quant", sy.quantize);
    cJSON_AddNumberToObject(o, "shape", sy.shape);
    cJSON_AddNumberToObject(o, "fmr", sy.fm_ratio);
    cJSON_AddNumberToObject(o, "fmi", sy.fm_index);
    cJSON_AddNumberToObject(o, "atk", sy.atk);
    cJSON_AddNumberToObject(o, "dec", sy.dec);
    cJSON_AddNumberToObject(o, "sus", sy.sus);
    cJSON_AddNumberToObject(o, "rel", sy.rel);
    cJSON_AddNumberToObject(o, "e2c", sy.env_to_cut);
    cJSON_AddNumberToObject(o, "gld", sy.glide);
    fxrack_save(&sy_rk, o);   // slots + every effect param (shared FX rack)
    cJSON_AddNumberToObject(o, "lfr", sy.lfo_rate);
    cJSON_AddNumberToObject(o, "lfd", sy.lfo_depth);
    cJSON_AddNumberToObject(o, "lfx", sy.lfo_dest);
    cJSON_AddNumberToObject(o, "lfs", sy.lfo_sync ? 1 : 0);
    cJSON_AddNumberToObject(o, "lfv", sy.lfo_div);
    cJSON_AddNumberToObject(o, "lfw", sy.lfo_shape);
    cJSON_AddNumberToObject(o, "lvl", sy.level);
    // K6/K7/WT-fold state was knob-only (never persisted) until the autosave
    // sweep made knob edits savable — save what the save now fires for
    cJSON_AddNumberToObject(o, "cut", sy.cutoff_base);
    cJSON_AddNumberToObject(o, "res", sy.res01);
    cJSON_AddNumberToObject(o, "fold", sy.fold);
    cJSON_AddNumberToObject(o, "pcv", sy.pitch_src);
    cJSON_AddNumberToObject(o, "gtr", sy.gate_src);
    cJSON_AddStringToObject(o, "pat", sy.patch);
    cvmtx_save(&sy.mtx, o);                  // matrix ("mxs"/"mxa")
    cJSON_AddNumberToObject(o, "cvv", 2);
    return o;
}

// a preset value inside its Setup row's range (synth_menu.c), and never NaN:
// the web form is free number boxes and sus = 5 drove the envelope wild (#119)
static float syc(double v, float lo, float hi)
{
    float f = (float)v;
    return !(f >= lo) ? lo : f > hi ? hi : f;
}

static void synth_preset_load(const cJSON *node)
{
    if (!node) return;
    cJSON *j;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "eng"))   && cJSON_IsNumber(j)) sy.engine = j->valueint;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "wave"))  && cJSON_IsString(j) && j->valuestring[0] &&
        (!sy.wave_len || strcmp(sy.wave_name, j->valuestring) != 0))   // unchanged: no reload (#163)
        synth_load_wave(j->valuestring);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "fmr"))   && cJSON_IsNumber(j)) sy.fm_ratio = syc(j->valuedouble, 0.25f, 16.0f);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "fmi"))   && cJSON_IsNumber(j)) sy.fm_index = syc(j->valuedouble, 0.0f, 12.0f);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "note"))  && cJSON_IsNumber(j)) sy.base_note = j->valueint;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "quant")) && cJSON_IsBool(j))   sy.quantize = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "shape")) && cJSON_IsNumber(j)) sy.shape = syc(j->valuedouble, 0.0f, 1.0f);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "atk"))   && cJSON_IsNumber(j)) sy.atk = syc(j->valuedouble, 0.0005f, 2.0f);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "dec"))   && cJSON_IsNumber(j)) sy.dec = syc(j->valuedouble, 0.001f, 2.0f);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "sus"))   && cJSON_IsNumber(j)) sy.sus = syc(j->valuedouble, 0.0f, 1.0f);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "rel"))   && cJSON_IsNumber(j)) sy.rel = syc(j->valuedouble, 0.001f, 3.0f);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "e2c"))   && cJSON_IsNumber(j)) sy.env_to_cut = syc(j->valuedouble, 0.0f, 1.0f);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "gld"))   && cJSON_IsNumber(j)) sy.glide = syc(j->valuedouble, 0.0f, 2.0f);
    fxrack_load(&sy_rk, node);   // slots + every effect param (shared FX rack)
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "lfr"))   && cJSON_IsNumber(j)) sy.lfo_rate = syc(j->valuedouble, 0.05f, 20.0f);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "lfd"))   && cJSON_IsNumber(j)) sy.lfo_depth = syc(j->valuedouble, 0.0f, 1.0f);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "lfx"))   && cJSON_IsNumber(j)) sy.lfo_dest = j->valueint < LFO_OFF ? LFO_OFF : j->valueint > LFO_PITCH ? LFO_PITCH : j->valueint;
    // absent in pre-LFO-sync presets: the init defaults stand (free-running sine)
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "lfs"))   && cJSON_IsNumber(j)) sy.lfo_sync = j->valueint != 0;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "lfv"))   && cJSON_IsNumber(j)) sy.lfo_div = j->valueint < 0 ? 0 : j->valueint >= LFO_DIV_N ? LFO_DIV_N - 1 : j->valueint;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "lfw"))   && cJSON_IsNumber(j)) sy.lfo_shape = j->valueint < 0 ? 0 : j->valueint >= LFO_SHAPE_N ? LFO_SHAPE_N - 1 : j->valueint;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "lvl"))   && cJSON_IsNumber(j)) sy.level = syc(j->valuedouble, 0.0f, 1.0f);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "cut")) && cJSON_IsNumber(j)) {
        float c = (float)j->valuedouble;
        sy.cutoff_base = c < 10.0f ? 10.0f : c > 6000.0f ? 6000.0f : c;
    }
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "res")) && cJSON_IsNumber(j)) {
        float r = (float)j->valuedouble;
        sy.res01 = r < 0 ? 0 : r > 1 ? 1 : r;
    }
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "fold")) && cJSON_IsNumber(j)) {
        float f = (float)j->valuedouble;
        sy.fold = f < 0 ? 0 : f > 1 ? 1 : f;
    }
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "pcv")) && cJSON_IsNumber(j)) sy.pitch_src = (int8_t)(j->valueint & 7);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "gtr")) && cJSON_IsNumber(j)) sy.gate_src = (j->valueint == 9) ? 9 : 8;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "pat")) && cJSON_IsString(j)) strlcpy(sy.patch, j->valuestring, sizeof(sy.patch));
    {   // a knob map saved before the module-wide knob order (12-19) is dropped
        const cJSON *cvv = cJSON_GetObjectItemCaseSensitive(node, "cvv");
        if (cvv && cJSON_IsNumber(cvv) && cvv->valueint >= 2) {
            cvmtx_load(&sy.mtx, node);
        }
    }
}

// ---- named patch files: usr/synth/PAT_NNN.jsn (shared preset_store) --------
// The #23 mint/write/list/read code moved to components/util/preset_store
// when Keys became its second consumer; these wrappers keep the machine-local
// bits (the (de)serializers + the knob-takeover re-arm on load).
static const preset_store_t SY_PS = { "/sdcard/usr/synth", "PAT_" };

int synth_patch_save(char *id_out, size_t n)
{
    char id[12] = "";
    const int r = preset_store_save(&SY_PS, synth_preset_save(), id, sizeof(id));
    if (r == 0) strlcpy(sy.patch, id, sizeof(sy.patch));      // (the file itself still carries the name it was made from)
    if (id_out && n) strlcpy(id_out, id, n);
    return r;
}

// load a patch by id (0 ok). Re-arms knob takeover against the new values.
int synth_patch_load(const char *id)
{
    cJSON *root = preset_store_load(&SY_PS, id);
    if (!root) return -1;
    synth_preset_load(root);
    cJSON_Delete(root);
    strlcpy(sy.patch, id, sizeof(sy.patch));
    cvmtx_rearm(&sy.mtx);       // knobs recapture against the loaded values
    return 0;
}

int synth_patch_list(char ids[][12], int max)
{
    return preset_store_list(&SY_PS, ids, max);
}

extern const machine_ui_t synth_menu_ui;

static int synth_inputs(machine_input_t *o, int max)
{
    int n = 0;
    MI_ADD(mi_pick("Pitch (V/oct)", "pcv", sy.pitch_src, 0, MI_CV));
    MI_ADD(mi_pick("Gate", "gtr", sy.gate_src, 8, MI_TR));
    // K5..K8 are ABSOLUTE matrix entries (mxs/mxm), not fixed jobs
    return n;
}

const machine_t machine_synth = {
    .name = "Synth",
    .start = synth_start,
    .stop = synth_stop,
    .process = synth_process,
    .preset_save = synth_preset_save,
    .preset_load = synth_preset_load,
    .inputs = synth_inputs,
    .ui = &synth_menu_ui,
};
