// Offline BPM + beat-grid analysis (see bpm_analysis.h). Lifted from the deck's
// deck_analysis.c — the DSP is unchanged; the only edits decouple it from the
// deck singleton: the playback backpressure gate is now a busy() callback, the
// progress/result are out-params, and the caller's worker run flag lets its
// stop() bail a run out. Onset envelope (256-frame hops, ~172 Hz) -> half-wave-rectified
// flux -> autocorrelation over 60..190 BPM (80..165 preferred) with harmonic
// disambiguation, parabolic + long-lag ladder refinement -> grid phase by
// folding onsets into one beat with sub-bin interpolation.
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "ff.h"
#include "sd_lock.h"
#include "sampfile_f.h"
#include "bpm_analysis.h"

static const char *TAG = "BPM-AN";
#define ENV_RATE (44100.0f / BPM_HOP)

// Per-run, not file-static. The busy hook and a global abort flag used to be
// statics on the claim that only one analysis runs at a time — but an analysis
// that outlives its machine (it can: the wait in stop() is bounded) then shares
// them with the next machine's run, and bpm_analyze() CLEARED the abort on entry,
// so an abort landing just before a queued run started was lost (code review
// 10.1/10.4). The stop signal is now the caller's own flag.
typedef struct {
    bool (*busy)(void);
    const volatile bool *run;
} an_ctx_t;

#define AN_ABORTED(c) ((c)->run && !*(c)->run)

// pause while the caller owns the SD bus; return false if we were aborted mid-wait
static bool wait_idle(const an_ctx_t *c)
{
    while (c->busy && c->busy()) {
        if (AN_ABORTED(c)) return false;
        vTaskDelay(pdMS_TO_TICKS(30));
    }
    return !AN_ABORTED(c);
}

// one ACF evaluation at an arbitrary lag (pauses while the caller plays)
static float acf_at(const an_ctx_t *c, const float *env, uint32_t n, uint32_t lag)
{
    if (!wait_idle(c)) return 0;
    if (lag == 0 || lag >= n) return 0;
    float acc = 0;
    for (uint32_t i = 0; i + lag < n; i++) acc += env[i] * env[i + lag];
    return acc / (float)(n - lag);
}

static int cmp_float(const void *a, const void *b)
{
    float d = *(const float *)a - *(const float *)b;
    return d > 0 ? 1 : (d < 0 ? -1 : 0);
}

int bpm_analyze(const char *id, bool (*busy)(void), const volatile bool *run,
                volatile int *progress, bpm_result_t *out)
{
    const an_ctx_t ctx = { .busy = busy, .run = run };
    if (progress) *progress = 0;

    char path[64];
    if (sample_resolve_f(id, path, sizeof(path)) != 0) {   // .RAW/.WAV/.AIF(F)
        ESP_LOGE(TAG, "resolve failed: %s", id);
        return -1;
    }
    ESP_LOGI(TAG, "analysis start: %s (heap %u, largest %u)", id,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));

    float *env = heap_caps_malloc(BPM_ENV_MAX * sizeof(float), MALLOC_CAP_SPIRAM);
    // 16 hops per read (16 KB): 1 KB reads made analysis crawl (~30k SD
    // round-trips competing with the playback reader for sd_lock). DMA-capable
    // internal RAM per the SD house rule.
    #define AN_CHUNK_HOPS 16
    int16_t *chunk = heap_caps_malloc(AN_CHUNK_HOPS * BPM_HOP * 2 * sizeof(int16_t), MALLOC_CAP_DMA);
    FIL *f = malloc(sizeof(FIL));    // FatFS handle off the task stack
    sampfile_t sfa = {0};
    bool open_ok = false;
    if (f) {
        sd_lock_take();
        open_ok = (f_open(f, path, FA_READ) == FR_OK);
        if (open_ok && sampfile_probe_f(f, &sfa) != 0) {
            ESP_LOGE(TAG, "%s: %s", path, sfa.why);
            f_close(f);
            open_ok = false;
        }
        sd_lock_give();
    }
    if (!env || !chunk || !open_ok) {
        ESP_LOGE(TAG, "analysis setup failed");
        if (open_ok) { sd_lock_take(); f_close(f); sd_lock_give(); }
        free(f);
        free(chunk);
        if (env) heap_caps_free(env);
        return -1;
    }

    // 1) onset envelope
    uint32_t total_hops = sfa.frames / BPM_HOP;
    if (total_hops > BPM_ENV_MAX) total_hops = BPM_ENV_MAX;   // cap ~5 min
    uint32_t n = 0;
    bool aborted = false;
    while (n < total_hops) {
        // ANALYSE ONLY WHILE STOPPED: pause entirely during playback so we never
        // touch the SD bus while a ring reader needs it — that contention was
        // what hurt the audio.
        if (!wait_idle(&ctx)) { aborted = true; break; }
        uint32_t hops = total_hops - n;
        if (hops > AN_CHUNK_HOPS) hops = AN_CHUNK_HOPS;
        sd_lock_take();
        size_t got_fr = sampfile_read_f(f, &sfa, chunk, hops * BPM_HOP);
        sd_lock_give();
        uint32_t got_hops = (uint32_t)(got_fr / BPM_HOP);
        for (uint32_t h = 0; h < got_hops && n < total_hops; h++) {
            int32_t acc = 0;
            const int16_t *p = chunk + h * BPM_HOP * 2;
            for (int i = 0; i < BPM_HOP; i++)
                acc += abs((int)p[i * 2]) + abs((int)p[i * 2 + 1]);
            env[n++] = (float)acc;
        }
        if (progress) *progress = (int)((uint64_t)n * 70 / total_hops);
        if (got_hops < hops) break;      // EOF/short read
        // per-chunk pace (this gap is load-bearing — removing it thrashed
        // sd_lock/scheduling and made analysis SLOWER, not faster)
        vTaskDelay(1);
    }
    // the file stays open: the grid is refined against the audio itself (step 5)
    #define AN_CLOSE() do { sd_lock_take(); f_close(f); sd_lock_give(); free(f); free(chunk); } while (0)
    if (aborted) { AN_CLOSE(); heap_caps_free(env); return -2; }

    if (n < (uint32_t)(ENV_RATE * 10)) {         // need at least ~10 s
        AN_CLOSE();
        heap_caps_free(env);
        ESP_LOGE(TAG, "track too short to analyse");
        return -1;
    }

    // 2) onset strength (half-wave rectified flux), in place
    for (uint32_t i = n - 1; i > 0; i--) {
        float d = env[i] - env[i - 1];
        env[i] = d > 0 ? d : 0;
    }
    env[0] = 0;

    // 3) autocorrelation over the BPM range, mild preference for 80..165
    int lag_min = (int)(ENV_RATE * 60.0f / 190.0f);   // ~54
    int lag_max = (int)(ENV_RATE * 60.0f / 60.0f);    // ~172
    float best = -1, r_prev = 0, r_best = 0, r_next = 0;
    int best_lag = 0;
    float *rr = malloc((lag_max + 2) * sizeof(float));
    if (!rr) { AN_CLOSE(); heap_caps_free(env); return -1; }
    for (int lag = lag_min; lag <= lag_max; lag++) {
        if (!wait_idle(&ctx)) { free(rr); AN_CLOSE(); heap_caps_free(env); return -2; }
        float acc = 0;
        for (uint32_t i = 0; i + lag < n; i++) acc += env[i] * env[i + lag];
        acc /= (float)(n - lag);
        rr[lag] = acc;
        float bpm = ENV_RATE * 60.0f / lag;
        float w = (bpm >= 80 && bpm <= 165) ? 1.0f : 0.7f;
        if (acc * w > best) { best = acc * w; best_lag = lag; }
        if (progress) *progress = 70 + (lag - lag_min) * 20 / (lag_max - lag_min);
        if ((lag & 7) == 0) vTaskDelay(1);   // the periodic yield is load-bearing
    }

    // 3b) harmonic disambiguation: a strong half-beat pulse can park the raw
    // peak at half/double the true beat lag. The true beat lag also scores at
    // its double, a spurious one doesn't: score = acf(c) + 0.5*acf(2c).
    {
        int cands[3];
        int nc = 0;
        cands[nc++] = best_lag;
        if (best_lag / 2 >= lag_min) cands[nc++] = best_lag / 2;
        if (best_lag * 2 <= lag_max) cands[nc++] = best_lag * 2;
        float sc_best = -1;
        int chosen = best_lag;
        for (int ci = 0; ci < nc; ci++) {
            int c = cands[ci];
            // snap onto the local rr peak — integer halving can land 1 off
            while (c > lag_min && rr[c - 1] > rr[c]) c--;
            while (c < lag_max && rr[c + 1] > rr[c]) c++;
            float a2 = (2 * c <= lag_max) ? rr[2 * c] : acf_at(&ctx, env, n, 2 * c);
            float bpmc = ENV_RATE * 60.0f / c;
            float w = (bpmc >= 80 && bpmc <= 165) ? 1.0f : 0.7f;
            float sc = w * (rr[c] + 0.5f * a2);
            if (sc > sc_best) { sc_best = sc; chosen = c; }
        }
        best_lag = chosen;
    }

    // 3c) peak salience -> confidence
    float conf = 0;
    {
        int nl = lag_max - lag_min + 1;
        float *srt = malloc(nl * sizeof(float));
        if (srt) {
            memcpy(srt, rr + lag_min, nl * sizeof(float));
            qsort(srt, nl, sizeof(float), cmp_float);
            if (rr[best_lag] > 0) conf = 1.0f - srt[nl / 2] / rr[best_lag];
            if (conf < 0) conf = 0;
            if (conf > 1) conf = 1;
            free(srt);
        }
    }

    r_best = rr[best_lag];
    r_prev = best_lag > lag_min ? rr[best_lag - 1] : r_best;
    r_next = best_lag < lag_max ? rr[best_lag + 1] : r_best;
    free(rr);

    // parabolic refinement around the peak
    float denom = r_prev - 2 * r_best + r_next;
    float shift = (denom != 0) ? 0.5f * (r_prev - r_next) / denom : 0;
    if (shift > 0.5f) shift = 0.5f;
    if (shift < -0.5f) shift = -0.5f;
    float lag_f = (float)best_lag + shift;

    // 3d) long-lag refinement ladder: re-find the ACF peak at k beats and divide
    // the +/-0.5-lag quantization by k (k=256 -> ~0.003 BPM at 120). No second
    // file pass — works on the envelope already in PSRAM.
    double L = lag_f;
    static const int ks[3] = { 8, 64, 256 };
    for (int ki = 0; ki < 3; ki++) {
        int k = ks[ki];
        double center_f = (double)k * L;
        if (center_f > (double)n * 0.5) break;   // not enough overlap left
        int center = (int)(center_f + 0.5);
        float rv[17];
        float rb = -1;
        int lb = center;
        for (int d = -8; d <= 8; d++) {
            rv[d + 8] = acf_at(&ctx, env, n, (uint32_t)(center + d));
            if (rv[d + 8] > rb) { rb = rv[d + 8]; lb = center + d; }
            if ((d & 7) == 0) vTaskDelay(1);
        }
        if (AN_ABORTED(&ctx)) { AN_CLOSE(); heap_caps_free(env); return -2; }
        int bi = lb - center + 8;
        float rp = bi > 0 ? rv[bi - 1] : rb;
        float rn = bi < 16 ? rv[bi + 1] : rb;
        float dn = rp - 2 * rb + rn;
        float sh = (dn != 0) ? 0.5f * (rp - rn) / dn : 0;
        if (sh > 0.5f) sh = 0.5f;
        if (sh < -0.5f) sh = -0.5f;
        L = ((double)lb + sh) / (double)k;
        if (progress) *progress = 90 + (ki + 1) * 7 / 3;
    }
    float bpm = ENV_RATE * 60.0f / (float)L;

    // 4) grid phase: fold onsets into one beat period, strongest bin wins,
    // circular parabolic interpolation between bins refines the anchor
    float P = (float)L;
    int BINS = 64;
    float acc_bin[64] = {0};
    for (uint32_t i = 0; i < n; i++) {
        int b = (int)(fmodf((float)i, P) / P * BINS);
        if (b >= 0 && b < BINS) acc_bin[b] += env[i];
    }
    int bb = 0;
    for (int b = 1; b < BINS; b++) if (acc_bin[b] > acc_bin[bb]) bb = b;
    float ap = acc_bin[(bb + BINS - 1) % BINS];
    float an2 = acc_bin[(bb + 1) % BINS];
    float dnb = ap - 2 * acc_bin[bb] + an2;
    float shb = (dnb != 0) ? 0.5f * (ap - an2) / dnb : 0;
    if (shb > 0.5f) shb = 0.5f;
    if (shb < -0.5f) shb = -0.5f;
    float phase_env = ((float)bb + 0.5f + shb) / BINS * P;    // env samples
    if (phase_env < 0) phase_env += P;
    // a flux peak at hop i means the level rose INSIDE hop i, so the onset sits
    // half a hop past the hop's start on average (the old grid was that much early)
    double grid_d = ((double)phase_env + 0.5) * BPM_HOP;       // audio frames
    heap_caps_free(env);

    // 5) REFINE the grid against the audio. The envelope's hops are 5.8 ms, so
    // the anchor above is good to a few ms at best (measured 0.1 .. 5.3 ms early
    // on click tracks). Go back to the file: around up to 48 predicted beats
    // spread over the track, take the level in 16-frame steps and fold the RISES
    // on top of each other. Where they pile up is the attack, to ~0.2 ms.
    {
        #define RF_HOP  16
        #define RF_HALF 768                       // look +/-17 ms around the prediction
        #define RF_N    (2 * RF_HALF / RF_HOP)
        double beat_fr = 60.0 * 44100.0 / (double)bpm;
        // two piles, the first and the second half of the track: where each one
        // peaks also says how far the TEMPO is out (the autocorrelation leaves
        // 5-20 ppm, which is 1-5 ms of smear across a five-minute fold)
        float racc[2][RF_N];
        double ksum[2] = {0, 0};
        int kcnt[2] = {0, 0};
        memset(racc, 0, sizeof(racc));
        uint32_t nbeats = (beat_fr > 1.0) ? (uint32_t)(((double)sfa.frames - grid_d) / beat_fr) : 0;
        uint32_t stride = nbeats / 48 ? nbeats / 48 : 1;
        int used = 0;
        for (uint32_t k = 1; k < nbeats && used < 48; k += stride) {
            if (!wait_idle(&ctx)) { AN_CLOSE(); return -2; }
            double c = grid_d + (double)k * beat_fr;
            if (c < RF_HALF + RF_HOP || c + RF_HALF >= (double)sfa.frames) continue;
            uint32_t st = (uint32_t)(c + 0.5) - RF_HALF - RF_HOP;   // one extra step for the first rise
            sd_lock_take();
            f_lseek(f, (FSIZE_t)sf_seek_pos(&sfa, st));
            size_t got = sampfile_read_f(f, &sfa, chunk, 2 * RF_HALF + RF_HOP);
            sd_lock_give();
            if (got < 2 * RF_HALF + RF_HOP) continue;
            int32_t prev = 0;
            for (int j = 0; j <= RF_N; j++) {
                int32_t a = 0;
                const int16_t *q = chunk + j * RF_HOP * 2;
                for (int i = 0; i < RF_HOP * 2; i++) a += abs((int)q[i]);
                if (j > 0 && a > prev) racc[k >= nbeats / 2][j - 1] += (float)(a - prev);
                prev = a;
            }
            ksum[k >= nbeats / 2] += (double)k; kcnt[k >= nbeats / 2]++;
            used++;
            vTaskDelay(1);
        }
        // each pile's peak, to a fraction of a step (parabola through the top)
        double off[2] = {0, 0};
        bool clear[2] = {false, false};
        for (int h = 0; h < 2; h++) {
            int best = 0;
            float tot = 0;
            for (int j = 0; j < RF_N; j++) { tot += racc[h][j]; if (racc[h][j] > racc[h][best]) best = j; }
            // only a CLEAR pile-up counts (a pad or a swung hat has none)
            if (kcnt[h] < 4 || tot <= 0 || racc[h][best] <= 4.0f * tot / RF_N) continue;
            double sh = 0;
            if (best > 0 && best < RF_N - 1) {
                double a0 = racc[h][best - 1], a1 = racc[h][best], a2 = racc[h][best + 1];
                double dn = a0 - 2 * a1 + a2;
                if (dn != 0) sh = 0.5 * (a0 - a2) / dn;
                if (sh > 0.5) sh = 0.5;
                if (sh < -0.5) sh = -0.5;
            }
            off[h] = ((double)best + sh) * RF_HOP - RF_HALF;   // the step the level rose in
            clear[h] = true;
        }
        if (clear[0] && clear[1]) {
            double k0 = ksum[0] / kcnt[0], k1 = ksum[1] / kcnt[1];
            double nb = beat_fr + (off[1] - off[0]) / (k1 - k0);     // frames per beat, corrected
            // the anchor is the first pile's beat, walked back to the start on the NEW beat
            double g = grid_d + k0 * beat_fr + off[0] - k0 * nb;
            if (nb > 1.0 && fabs(nb / beat_fr - 1.0) < 2e-4) {       // a trim, never a different tempo
                beat_fr = nb;
                bpm = (float)(60.0 * 44100.0 / nb);
                grid_d = g;
            } else grid_d += 0.5 * (off[0] + off[1]);
        } else if (clear[0] || clear[1]) grid_d += clear[0] ? off[0] : off[1];
        while (grid_d < 0) grid_d += beat_fr;
        while (grid_d >= beat_fr) grid_d -= beat_fr;
    }
    AN_CLOSE();
    uint32_t grid = (uint32_t)(grid_d + 0.5);
    if (progress) *progress = 100;
    out->bpm = bpm;
    out->grid = grid;
    out->conf = conf;
    ESP_LOGI(TAG, "detected %.4f BPM (lag %.4f, conf %.2f), grid %lu frames",
             bpm, L, conf, (unsigned long)grid);
    return 0;
}
