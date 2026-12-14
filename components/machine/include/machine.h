#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "cJSON.h"

// A "machine" is an independent sampling/processing mode. Exactly one machine
// is active at a time. The core owns the hardware transport (I2S, CV
// acquisition, SD, display shell, WiFi) and hands the active machine one
// audio block at a time; the machine owns everything between input and
// output: its engine, its parameters/preset schema, and its menu pages.
//
// Machines are compiled into the firmware and listed in machine_registry[]
// (machine_registry.c). A build may ship any subset — core code must never
// reference a concrete machine symbol directly, so that a sampler-less
// build still links.

// One block = 64 interleaved int32 slots = 32 stereo frames @ 44100 Hz.
#define MACHINE_BLOCK 64

typedef struct {
    // raw GPIO levels of the trigger inputs (active low on this hardware);
    // bit0 = TRIG0, bit1 = TRIG1. Edge derivation from LEVEL is machine
    // policy (the sampler has latch modes) — but see trig_rising below.
    uint8_t trig_level;
    // one bit per VALIDATED gate-assert edge since the previous block,
    // measured by GPIO ISR (audio.c): the low must hold >= 200 us. A 1 ms
    // gate that falls entirely between block samples still registers here,
    // and a sub-100 us floating-input glitch never does. Teleremote soft
    // assert edges are merged in. Prefer this over deriving edges from
    // trig_level when short external triggers must be honored.
    uint8_t trig_rising;
    // corrected CV snapshot (cv_corrected applied), 0..4095 — use this
    uint16_t cv[8];
    // TEMPORARY (until M0b): raw ADC values for the legacy sampler code,
    // which applies cv_corrected() itself at every modulation call site.
    uint16_t cv_raw[8];
} machine_io_t;

// A machine's presence in the menu system. All hooks optional (NULL).
// For now machine pages use IDs from the app-wide menu enum; a dedicated
// machine ID space arrives with the physical menu split (M0c-2).
typedef struct {
    const char *const *main_items;  // labels for the main-menu entries
    const int *main_targets;        // menusys item id each entry opens
    int n_main;
    void (*register_pages)(void *menusys);       // create the machine's pages
    int  (*main_event)(int event, void *ev_data); // main-screen live area
    // optional: machine-ambient work, run on the UI task every SLOW tick on
    // WHATEVER page is open (after the page handled the tick). main_event only
    // ticks on the hub page, so background services had no home on Setup.
    void (*ambient)(void);
    // page to land on after boot/machine switch; 0 = the main menu screen
    // (machines with a dedicated live view set this to it — the samplers'
    // home IS the main screen, so they leave it 0)
    int boot_target;
    // optional web endpoints, served only while this machine is active:
    // points to a const httpd_uri_t[n_web_uris] (kept void* so machine.h
    // doesn't drag httpd types into every machine build). Handlers must only
    // touch state that survives stop() — an in-flight request can still be
    // executing while the machine is being switched away.
    const void *web_uris;
    int n_web_uris;
    // optional (2026-09-09): the machine's shared Setup page (a setup_menu_t*,
    // void* so machine.h stays free of menu types). The web Remote tab mirrors
    // it row for row (GET/POST /remote/setup) — same labels, same value
    // strings, same press/turn grammar as the TFT.
    const void *setup;
    // optional (2026-09-10): what this machine USES, so the web Remote tab can
    // drop the cards that would only sit there dead. Declared, not sniffed:
    // MIDI is a global audio_midi_note() that only some machines read, and the
    // core appends a Clock entry to EVERY machine's input map, so neither can
    // be inferred at runtime. A machine that declares nothing simply gets a
    // shorter page — which is the right answer for the thinner machines.
    // MC_SETUP is not a bit: the core derives it from `setup` above.
    uint32_t caps;
} machine_ui_t;

// machine_ui_t.caps bits
#define MC_MIDI   (1u << 0)   // reads audio_midi_note() — the MIDI keyboard applies
#define MC_CLOCK  (1u << 1)   // follows the core clock (clock_core_*)
#define MC_MATRIX (1u << 2)   // has a CV matrix (cvmtx_t)
#define MC_FX     (1u << 3)   // has an FX rack (fxrack_t)
#define MC_SETUP  (1u << 4)   // has a Setup page — DERIVED from `setup`, never declared

struct machine_input_s;
typedef struct machine_s {
    const char *name;       // shown in the machine selector, <=15 chars

    // Lifecycle. start() allocates buffers/tasks and registers menu pages;
    // stop() must free everything it allocated — the next machine needs the
    // RAM. Both run outside the audio task; audio is muted around them.
    esp_err_t (*start)(void);
    void      (*stop)(void);

    // Audio: called once per block from the audio task (core 1, ~1.45 ms).
    // in  = interleaved stereo line-in as read from the codec
    // out = interleaved stereo to the codec, pre-zeroed by the core
    // No SD access, no blocking calls, no heap allocation in here.
    void (*process)(int32_t out[MACHINE_BLOCK],
                    const int32_t in[MACHINE_BLOCK],
                    const machine_io_t *io);

    // Preset persistence: the core owns the autosave container
    // ({"machine":"<name>","state":{...}} in /sdcard/AUTOSAVE.JSN).
    // preset_save returns a freshly allocated state node (core frees it);
    // preset_load applies a node, or loads machine defaults when NULL
    // (missing file or a different machine's autosave).
    cJSON *(*preset_save)(void);
    void   (*preset_load)(const cJSON *node);

    const machine_ui_t *ui;   // menu integration, optional

    // Optional (2026-09-08): the machine's INPUT MAP — what each front-panel
    // input does here outside the assignable CV matrix, for the web page's
    // matrix view. Fill `out` (up to `max` entries), return the count. Called
    // from the httpd task: read state only, never block. An entry with a
    // preset `key` is EDITABLE (the page writes the chosen source to that key
    // and re-applies the preset); without one it is a fixed job. The CLOCK is
    // not described here: it is the core's (clock.h), appended by the core.
    int (*inputs)(struct machine_input_s *out, int max);

    // Optional (2026-10-06): this machine pushes its OWN blocks into the
    // recording service from process() (Tape prints its input chain into card
    // takes), so the core must not also push the raw line-in. With both
    // pushing, a take came out at twice its length as alternating dry and
    // processed blocks (hostsim 2026-10-04). A bounce is unaffected: that tap
    // is the core's and reads the output bus.
    bool feeds_recorder;
} machine_t;

// Source encoding = clock.h's: 0-7 = CV1-8, 8 = TR1, 9 = TR2, 10 = AUDIO,
// 11 = INT, 12 = OFF; -1 = none.
typedef struct machine_input_s {
    const char *label;   // "Pitch (V/oct)", "K6 cutoff", "Clock" ...
    const char *key;     // preset key holding the source when editable, else NULL
    int8_t src;          // current source
    int8_t def;          // default source (editable entries)
    uint8_t opts;        // MI_* bits: which sources the key accepts
} machine_input_t;
#define MI_CV   1        // CV1-8
#define MI_TR   2        // TR1 / TR2
#define MI_CLK  4        // AUDIO / INT / OFF (clock-source extras)
#define MI_GLOBAL 8      // the key is a MODULE-WIDE setting (POST /settings), not a
                         // preset key — the core appends the Clock entry for every
                         // machine (2026-09-08); machines never list one themselves
#define MACHINE_INPUTS_MAX 24
static inline machine_input_t mi(const char *label, int src)
{ machine_input_t m = { label, NULL, (int8_t)src, (int8_t)src, 0 }; return m; }
static inline machine_input_t mi_pick(const char *label, const char *key, int src, int def, uint8_t opts)
{ machine_input_t m = { label, key, (int8_t)src, (int8_t)def, opts }; return m; }
#define MI_ADD(x) do { if (n < max) o[n++] = (x); } while (0)

// compile-time registry, terminated by NULL (machine_registry.c)
extern const machine_t *const machine_registry[];

// core-side accessors (machine_core.c)
const machine_t *machine_active(void);
esp_err_t machine_activate(const machine_t *m);   // stop old, start new
const machine_t *machine_by_name(const char *name);

// AUDIO BLOCK HANDSHAKE. To take something away from the audio task (free a
// buffer, clear a zone, swap a pointer): first make process() stop reading it
// (zero the length / NULL the pointer the block gates on), then call
// machine_block_wait(), THEN free. It returns once the audio task has finished a
// block that started after the call, so nothing is left reading. This replaces
// the house rule vTaskDelay(1): a tick can arrive 0.1 ms later, well inside a
// 1.45 ms block still running on the other core. false = the audio task did not
// finish a block within ~1 s (stalled or not running); the caller carries on.
void machine_block_done(void);   // audio task only, once per block after process()
bool machine_block_wait(void);   // any other task

// Autosave dirty flag for edits that never enter the UI event queue — the
// polled performance knobs (CV6/CV7 take-over, filter sweeps). The engine
// flags a committed change (plain volatile store, any task); the menu's
// autosave poll consumes it and arms the same debounced save the encoder
// path uses. Flag only on an actual value change, not every block, or the
// backstop saves forever.
void machine_state_dirty(void);
bool machine_state_dirty_consume(void);   // read-and-clear (UI side)

// rest-api hookup: the web server installs a callback fired on every
// activate/deactivate (m = new machine, NULL while switching/stopped).
// Installing fires immediately with the currently active machine, so the
// boot order of WiFi vs. machine start doesn't matter. The server uses it
// to (un)register the machine's web_uris.
void machine_set_web_cb(void (*cb)(const machine_t *m));

// PER-BLOCK CODE THAT MUST NOT RUN FROM FLASH (2026-12-14). Flash code and the PSRAM share one 32 KB cache, so a
// machine that reads samples evicts its own sequencer and control code, which is then fetched again from flash on
// most blocks. Measured in Groove: the drum sequencer 35 us a block for a few comparisons, the 303's control code
// 19-27, the knobs 45; with these functions in IRAM 13, 9 and 28, the loop 370-560 us where it had been 580-790,
// and no audio lost in eight minutes where 1.2 s had been.
// IRAM only has the room (12 KB) when the PSRAM cache workaround is off, which needs CONFIG_ESP32_REV_MIN_3 (the
// workaround's libc alone is 12 KB of IRAM). A build for older chips keeps this code in flash and is slower.
#if defined(ESP_PLATFORM)
#include "sdkconfig.h"
#endif
#if defined(ESP_PLATFORM) && !defined(CONFIG_SPIRAM_CACHE_WORKAROUND)
#include "esp_attr.h"
#define MACHINE_HOT IRAM_ATTR
#else
#define MACHINE_HOT
#endif
