#include <time.h>
#include <sys/time.h>
#include <unistd.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "menu.h"
#include "ui_call.h"
#include "tft.h"
#include "freesound.h"
#include "list.h"
#include "mp3.h"
#include "menusys.h"
#include "sampimport.h"
#include "fileio.h"
#include "storage.h"
#include "ui_events.h"
#include "esp_log.h"
#include "audio.h"
#include "menutft.h"
#include "text_entry.h"
#include "recording.h"
#include "menu_types.h"
#include "menutft_utils.h"
#include "beatlisten.h"
#include "tuner.h"
#include "pitch_detect.h"   // note names for the tuner page
#include "gpio.h"
#include "audio.h"
#include "wifi.h"
#include "esp_wifi.h"
#include "timer_utils.h"
#include "esp_timer.h"
#include "rest-api.h"
#include "menu_config.h"
#include "clock_ui.h"
#include "menu_nav.h"
#include "machine.h"
#include "setup_menu.h"   // web Setup-page mirror

#define N_MAIN_MENUS 5


static void autosave_kick(void);
static xQueueHandle s_ev_queue = NULL;

// core menu labels (machine-independent pages)
static const char* settings_menus[] = {"SSID", "Password", "Api Key", "Timezone", "Remote", "Web Lock", "Listen", "ClkOut", "Bounce", "Broadcast", "Tuner", "IP"};
static const int n_settings_menus = 12;

static void incSettingsItem(int *tz, int index){
    if (index == SID_TIMEZONE) { if(*tz + 1 >= 12) *tz = 12; else (*tz)++; }
}
static void decSettingsItem(int *tz, int index){
    if (index == SID_TIMEZONE) { if(*tz - 1 <= -12) *tz = -12; else (*tz)--; }
}
static int tz_shift = 0;
menusys_t *_ms = NULL;
// data which needs to be passed from one menu state to another
// should be only used to pass data between defined state transitions
void *_state_data = NULL;
void *_state_voice = NULL;
void *_state_json = NULL;
void *_fb_state = NULL;

// handler has format caller_id, caller_name, caller_item data, event, event data
static int timer_handler(int it_id, int event, void* event_data){
    // nav-bar REC indicator ONLY on the hub page: every other page owns its
    // top-right corner (the "About"/"System" affordance) and this tick was
    // blanking it with MENUBAR_BG twice a second — the "uneven corner" bug
    if (it_id == M_MAIN) menuTFTPrintRecordIndicator();
    if (it_id == M_MAIN) {
        const machine_t *m = machine_active();
        if (m && m->ui && m->ui->main_event)
            m->ui->main_event(EV_TIMER_REPEATING_SLOW, event_data);
    }
    return 0; // remain in current menu
}

// main menu = active machine's entries + core "System". Rebuilt on machine bind.
static const char *s_main_labels[9] = {"System"};
static int s_main_targets[9] = {M_MORE};
static int s_n_main = 1;

static const machine_ui_t *machine_ui(void){
    const machine_t *m = machine_active();
    return m ? m->ui : NULL;
}

// sampler main-screen live area (arm cycling + live displays).
// M0c-1: still in this file; moves out with the rest of the sampler UI.
// main-menu selection index: file-scope so a machine rebind can reset it —
// the entry count changes across machines and a stale index points nowhere
static int s_main_menu_pos = 0;
static bool s_boot_hold = false;      // from initMenu to the first bind: the boot screen owns the display

static int main_menu_def_handler(int it_id, int event, void* event_data){
    const machine_ui_t *mui = machine_ui();

    switch(event){
        case EV_ENTERED_MENU:
            // (start-up: initMenu makes this page the active one, and that arrives here as an entry, 12.7 s
            // after power-on and 1.7 s before the machine's page: the bar was painted across the boot screen)
            if (s_boot_hold) break;
            // repaint the whole bar (labels included): a machine's full-screen
            // page may have cleared it, and SelectMainMenu only draws the
            // highlight boxes, not the label text
            menuTFTPrintMainMenus(s_main_labels, s_n_main);
            menuTFTSelectMainMenu(s_main_menu_pos, 0, s_main_labels, s_n_main);
            if (mui && mui->main_event) mui->main_event(event, event_data);
            break;
        case EV_FWD:
            s_main_menu_pos++;
            if(s_main_menu_pos >= s_n_main) s_main_menu_pos = 0;
            menuTFTSelectMainMenu(s_main_menu_pos, 0, s_main_labels, s_n_main);
            break;
        case EV_BWD:
            s_main_menu_pos--;
            if(s_main_menu_pos < 0) s_main_menu_pos = s_n_main - 1;
            menuTFTSelectMainMenu(s_main_menu_pos, 0, s_main_labels, s_n_main);
            break;
        case EV_LONG_PRESS:
            menuTFTSelectMainMenu(s_main_menu_pos, 1, s_main_labels, s_n_main);
            return s_main_targets[s_main_menu_pos];
            break;
        default:
            if (mui && mui->main_event) return mui->main_event(event, event_data);
            break;
    }

    return 0; // remain in current menu
}

static int about_def_handler(int it_id, int event, void* event_data){
    switch(event){
        case EV_ENTERED_MENU:
            menuTFTPrintAbout();
            //unmountSDStorage();
            break;
        case EV_LONG_PRESS:
            //mountSDStorage();
            menuTFTFlushMenuDataRect();
            return M_SETTINGS;   // About nests inside Settings now
            break;
        default:
            break;
    }

    return 0; // remain in current menu
}

static void menuSwitchMachine(const machine_t *m);   // defined below

// System (M_MORE): the machine list itself, with a "Settings" affordance
// top-right. pos == -1 selects Settings; 0..n-1 select a machine to switch to.
static const char *s_sys_names[18];
static const machine_t *s_sys_machines[18];
static int s_sys_n = 0;
static int s_sys_pos = 0;   // -1 = Settings affordance
static int s_sys_top = 0;   // first visible row (scroll offset; the roster now overflows the screen)
#define SYS_RH 21           // fixed row height (fits DEJAVU18 for the selected)
#define SYS_Y0 26           // first row's top (clear of the title/affordance row)

// how many machine rows fit under the title, with a little bottom margin for
// the scroll hint
static int sys_vis(void){
    int v = (_height - SYS_Y0 - 6) / SYS_RH;
    return v < 1 ? 1 : v;
}

// keep the cursor inside the visible window; clamp the window to the list
static void sys_clamp_top(void){
    int vis = sys_vis();
    if(s_sys_pos >= 0){
        if(s_sys_pos < s_sys_top) s_sys_top = s_sys_pos;
        else if(s_sys_pos >= s_sys_top + vis) s_sys_top = s_sys_pos - vis + 1;
    }
    int maxtop = s_sys_n - vis; if(maxtop < 0) maxtop = 0;
    if(s_sys_top > maxtop) s_sys_top = maxtop;
    if(s_sys_top < 0) s_sys_top = 0;
}

// small grey ▲/▼ at the right edge when there's more list off-screen
static void sys_scroll_hint(void){
    int vis = sys_vis();
    int x = _width - 12;
    color_t g = {90, 90, 100};
    if(s_sys_top > 0)
        TFT_fillTriangle(x, SYS_Y0 + 5, x + 8, SYS_Y0 + 5, x + 4, SYS_Y0 - 1, g);  // ▲ (clear of title)
    if(s_sys_top + vis < s_sys_n){
        int yb = SYS_Y0 + vis * SYS_RH;
        TFT_fillTriangle(x, yb - 1, x + 8, yb - 1, x + 4, yb + 5, g);
    }
}

// paint a single machine row at its current selection state (fixed height so
// the bigger selected font causes no layout shift, and incremental repaints
// don't flicker)
static void sys_row(int i){
    int r = i - s_sys_top;                 // position within the visible window
    if(r < 0 || r >= sys_vis()) return;    // scrolled off-screen — nothing to paint
    int y0 = SYS_Y0 + r * SYS_RH;
    bool active = (s_sys_machines[i] == machine_active());
    bool sel = (i == s_sys_pos);
    _bg = sel ? (color_t){10, 18, 56} : TFT_BLACK;
    TFT_fillRect(0, y0, _width, SYS_RH, _bg);
    Font save = cfont;                     // save/restore font cleanly (the
    TFT_setFont(sel ? DEJAVU18_FONT : DEFAULT_FONT, NULL);   // per-row switch
    _fg = sel ? TFT_CYAN : (active ? (color_t){40, 200, 90} : TFT_WHITE);
    TFT_print((char*)s_sys_names[i], 18, y0 + (SYS_RH - TFT_getfontheight()) / 2);
    cfont = save;                          // was leaving cfont dirty -> garble)
}

static void system_full_redraw(void){
    TFT_resetclipwin();
    _bg = TFT_BLACK; TFT_fillScreen(TFT_BLACK);
    TFT_setFont(DEFAULT_FONT, NULL);
    _fg = TFT_WHITE;
    TFT_print("Machine", 6, 3);
    menuTFTPrintAffordance("Settings", s_sys_pos == -1);
    sys_clamp_top();
    int vis = sys_vis();
    for(int r = 0; r < vis; r++){ int i = s_sys_top + r; if(i >= s_sys_n) break; sys_row(i); }
    sys_scroll_hint();
}

// incremental: repaint only the rows that changed -> no flash. Only touch the
// affordance when the selection actually crosses into/out of it (else it
// flickers fg/bg on every detent).
static void system_nav(int old){
    int prev_top = s_sys_top;
    sys_clamp_top();
    if(s_sys_top != prev_top){ system_full_redraw(); return; }  // window scrolled -> repaint all
    if(old >= 0 && old < s_sys_n) sys_row(old);
    if(s_sys_pos >= 0 && s_sys_pos < s_sys_n) sys_row(s_sys_pos);
    if(old == -1 || s_sys_pos == -1)
        menuTFTPrintAffordance("Settings", s_sys_pos == -1);
}

static int more_def_handler(int it_id, int event, void* event_data){
    switch(event){
        case EV_ENTERED_MENU:
            s_sys_n = 0;
            for(int i = 0; machine_registry[i] != NULL && s_sys_n < 18; i++){
                if(strcmp(machine_registry[i]->name, "Stub") == 0) continue;
                s_sys_machines[s_sys_n] = machine_registry[i];
                s_sys_names[s_sys_n] = machine_registry[i]->name;
                s_sys_n++;
            }
            s_sys_pos = 0;
            s_sys_top = 0;
            for(int i = 0; i < s_sys_n; i++) if(s_sys_machines[i] == machine_active()){ s_sys_pos = i; break; }
            system_full_redraw();   // clamps the scroll window to show the active machine
            break;
        case EV_FWD: {
            int old = s_sys_pos; s_sys_pos++; if(s_sys_pos >= s_sys_n) s_sys_pos = -1; system_nav(old);
            break;
        }
        case EV_BWD: {
            int old = s_sys_pos; s_sys_pos--; if(s_sys_pos < -1) s_sys_pos = s_sys_n - 1; system_nav(old);
            break;
        }
        case EV_SHORT_PRESS:
            if(s_sys_pos == -1) return M_SETTINGS;
            if(s_sys_machines[s_sys_pos] != machine_active())
                menuSwitchMachine(s_sys_machines[s_sys_pos]);
            return 0;   // machine switch re-enters via the UI rebind
        case EV_LONG_PRESS: {
            menuTFTFlushMenuDataRect();
            const machine_ui_t *mui = machine_ui();
            return (mui && mui->boot_target) ? mui->boot_target : M_MAIN;
        }
        default:
            break;
    }
    return 0; // remain in current menu
}

static void autosave_now(void);

// switch the active machine: capture the outgoing machine's state, swap
// (machine_core mutes audio around the stop/start), persist the choice, and
// queue the UI rebind — menuMachineBindNow rebuilds menusys with the new
// machine's pages and re-enters M_MAIN on the next event-loop pass
static bool s_bind_pending = false;   // activated, but its AUTOSAVE entry not loaded yet
static bool s_bind_read_failed = false;   // AUTOSAVE.JSN exists but the bind could not read it
static void autosave_disarm(void);

static void menuSwitchMachine(const machine_t *m){
    autosave_now();
    autosave_disarm();   // the save above covers the outgoing machine
    if(machine_activate(m) != ESP_OK){
        // machine_activate fell back to Stub: rebind so the old machine's pages
        // (whose state stop() just freed) are gone, but don't persist the choice
        ESP_LOGE("UI", "machine %s failed to start", m->name);
        menuBindMachineUI();
        return;
    }
    configSetStringSetting("machine", m->name);
    menuBindMachineUI();
}

static int machine_sel_def_handler(int it_id, int event, void* event_data){
    static const char *names[18];
    static const machine_t *machines[18];   // visible-position -> machine (Stub filtered out)
    static int n = 0;
    static int pos = 0;

    switch(event){
        case EV_ENTERED_MENU:
            n = 0;
            pos = 0;
            for(int i = 0; machine_registry[i] != NULL && n < 18; i++){
                if(strcmp(machine_registry[i]->name, "Stub") == 0) continue; // hidden fallback
                if(machine_registry[i] == machine_active()) pos = n;
                machines[n] = machine_registry[i];
                names[n] = machine_registry[i]->name;
                n++;
            }
            menuTFTPrintMenu(names, &n);
            menuTFTSelectMenuItem(&pos, 0, names, &n);
            break;
        case EV_FWD:
            pos++;
            if(pos >= n) pos = 0;
            menuTFTSelectMenuItem(&pos, 0, names, &n);
            break;
        case EV_BWD:
            pos--;
            if(pos < 0) pos = n - 1;
            menuTFTSelectMenuItem(&pos, 0, names, &n);
            break;
        case EV_SHORT_PRESS:
            if(machines[pos] != machine_active())
                menuSwitchMachine(machines[pos]);
            return 0; // queued EV_MACHINE_BIND re-enters M_MAIN itself
        case EV_LONG_PRESS:
            menuTFTFlushMenuDataRect();
            return M_MORE;
        default:
            break;
    }
    return 0; // remain in current menu
}

// all five listen modes are real now (P2): OFF/PULSE/KICK/FLUX/GROOVE
static int listen_cycle(int cur, int dir){
    if (cur < 0 || cur >= BL_NMODES) cur = BL_OFF;
    return (cur + (dir > 0 ? 1 : BL_NMODES - 1)) % BL_NMODES;
}

static int settings_def_handler(int it_id, int event, void* event_data){
    const int menu_items[] = {SID_WIFI_SSID, SID_WIFI_PASSWD, SID_APIKEY, SID_TIMEZONE, SID_REMOTE, SID_WEBLOCK, SID_LISTEN, SID_CLKOUT, SID_BOUNCE, SID_BROADCAST, SID_TUNER};
    const int items = sizeof(menu_items)/sizeof(int);
    static int menu_pos = 0, selected = 0;
    static int remote_on = 1, broadcast_on = 0, weblock_on = 0;
    static int listen_mode = 0, clkout_ch = 0, listen_entry = 0;
    static cJSON *cfgData = NULL, *settings = NULL;
    switch(event){
        case EV_ENTERED_MENU:
            selected = 0;
            TFT_resetclipwin();
            _bg = TFT_BLACK; TFT_fillScreen(TFT_BLACK);
            TFT_setFont(DEFAULT_FONT, NULL);
            _fg = TFT_WHITE; TFT_print("Settings", 6, 3);
            menuTFTPrintAffordance("About", menu_pos == -1);   // About nests here
            menuTFTPrintMenu(settings_menus, &n_settings_menus);
            menuTFTSelectMenuItem(&menu_pos, 0, settings_menus, &n_settings_menus);
            if(_state_json != NULL)cfgData = (cJSON*) _state_json;
            else {
                // a re-entry from About/Tuner (no exit in between) used to drop
                // the tree it still held (09-16 4.3, #26)
                if(cfgData != NULL) cJSON_Delete(cfgData);
                cfgData = readJSONFileAsCJSON("/sdcard/CONFIG.JSN");
            }
            settings = NULL;   // never carry a pointer into the config freed on the last exit
            if(cfgData != NULL){
                settings = cJSON_GetObjectItemCaseSensitive(cfgData, "settings");
                if(settings != NULL)menuTFTPrintSettings(settings);
                remote_on = 1;
                broadcast_on = audio_broadcast_enabled() ? 1 : 0;   // live state is the truth
                if(settings != NULL){
                    cJSON *r = cJSON_GetObjectItemCaseSensitive(settings, "remote");
                    if(r != NULL && cJSON_IsNumber(r)) remote_on = r->valueint ? 1 : 0;
                    cJSON *w = cJSON_GetObjectItemCaseSensitive(settings, "weblock");
                    weblock_on = (w != NULL && cJSON_IsNumber(w)) ? (w->valueint ? 1 : 0) : 0;
                }
                menuTFTPrintTimezone(settings_menus, &n_settings_menus, &tz_shift);
                menuTFTPrintRemote(settings_menus, &n_settings_menus, &remote_on);
                menuTFTPrintWebLock(settings_menus, &n_settings_menus, &weblock_on);
                menuTFTPrintBroadcast(settings_menus, &n_settings_menus, &broadcast_on);
                // live service values are the truth (boot-applied from settings)
                listen_mode = listen_entry = beatlisten_get_mode();
                clkout_ch = beatlisten_get_out();
                menuTFTPrintListen(settings_menus, &n_settings_menus, &listen_mode);
                menuTFTPrintClkOut(settings_menus, &n_settings_menus, &clkout_ch);
                menuTFTPrintBounce(settings_menus, &n_settings_menus);
                menuTFTPrintIP(settings_menus, &n_settings_menus);
            }else ESP_LOGE("UI", "couldn't fetch cfgData from state or file");
            break;
        case EV_FWD:
            if(!selected){
                menu_pos++;
                if(menu_pos >= items) menu_pos = -1;   // past bottom -> About
                menuTFTSelectMenuItem(&menu_pos, 0, settings_menus, &n_settings_menus);
                menuTFTPrintAffordance("About", menu_pos == -1);
            }else if(menu_items[menu_pos] == SID_REMOTE){
                remote_on = !remote_on;
                menuTFTPrintRemote(settings_menus, &n_settings_menus, &remote_on);
            }else if(menu_items[menu_pos] == SID_WEBLOCK){
                weblock_on = !weblock_on;
                menuTFTPrintWebLock(settings_menus, &n_settings_menus, &weblock_on);
            }else if(menu_items[menu_pos] == SID_LISTEN){
                listen_mode = listen_cycle(listen_mode, +1);
                menuTFTPrintListen(settings_menus, &n_settings_menus, &listen_mode);
            }else if(menu_items[menu_pos] == SID_CLKOUT){
                clkout_ch = (clkout_ch + 1) % 3;
                menuTFTPrintClkOut(settings_menus, &n_settings_menus, &clkout_ch);
            }else if(menu_items[menu_pos] == SID_BROADCAST){
                broadcast_on = !broadcast_on;
                menuTFTPrintBroadcast(settings_menus, &n_settings_menus, &broadcast_on);
            }else{
                incSettingsItem(&tz_shift, menu_items[menu_pos]);
                menuTFTPrintTimezone(settings_menus, &n_settings_menus, &tz_shift);
            }
            break;
        case EV_BWD:
            if(!selected){
                menu_pos--;
                if(menu_pos < -1) menu_pos = items - 1;   // past About -> bottom
                menuTFTSelectMenuItem(&menu_pos, 0, settings_menus, &n_settings_menus);
                menuTFTPrintAffordance("About", menu_pos == -1);
            }else if(menu_items[menu_pos] == SID_REMOTE){
                remote_on = !remote_on;
                menuTFTPrintRemote(settings_menus, &n_settings_menus, &remote_on);
            }else if(menu_items[menu_pos] == SID_WEBLOCK){
                weblock_on = !weblock_on;
                menuTFTPrintWebLock(settings_menus, &n_settings_menus, &weblock_on);
            }else if(menu_items[menu_pos] == SID_LISTEN){
                listen_mode = listen_cycle(listen_mode, -1);
                menuTFTPrintListen(settings_menus, &n_settings_menus, &listen_mode);
            }else if(menu_items[menu_pos] == SID_CLKOUT){
                clkout_ch = (clkout_ch + 2) % 3;
                menuTFTPrintClkOut(settings_menus, &n_settings_menus, &clkout_ch);
            }else if(menu_items[menu_pos] == SID_BROADCAST){
                broadcast_on = !broadcast_on;
                menuTFTPrintBroadcast(settings_menus, &n_settings_menus, &broadcast_on);
            }else{
                decSettingsItem(&tz_shift, menu_items[menu_pos]);
                menuTFTPrintTimezone(settings_menus, &n_settings_menus, &tz_shift);
            }
            break;
        case EV_SHORT_PRESS:
            if(menu_pos == -1) return M_ABOUT;   // About affordance
            if(menu_items[menu_pos] == SID_BOUNCE){   // press-to-act: toggle output-bus record
                if(audio_bounce_active()) audio_bounce_stop(); else audio_bounce_start();
                menuTFTPrintBounce(settings_menus, &n_settings_menus);
                break;
            }
            if(menu_items[menu_pos] == SID_TUNER) return M_TUNER;   // press-to-open
            if(menu_items[menu_pos] != SID_TIMEZONE && menu_items[menu_pos] != SID_REMOTE &&
               menu_items[menu_pos] != SID_WEBLOCK && menu_items[menu_pos] != SID_LISTEN && menu_items[menu_pos] != SID_CLKOUT &&
               menu_items[menu_pos] != SID_BROADCAST && menu_items[menu_pos] != SID_TUNER){
                _state_json = (void*) cfgData;
                _state_data = (void*) &menu_pos;
                return M_SETTINGS_INPUT;
            }else{
                selected = !selected;
                menuTFTSelectMenuItem(&menu_pos, selected, settings_menus, &n_settings_menus);
            }
            break;
        case EV_LONG_PRESS: ;
            if(cfgData == NULL || settings == NULL){
                // the config didn't load on entry (code review 4.1: this path used
                // to cJSON_Print(NULL) and write through a stale `settings`).
                // Apply the live toggles, persist nothing.
                ESP_LOGE("UI", "settings exit without a loaded config: not saving");
                rest_remote_enable(remote_on);
                rest_weblock_set(weblock_on, NULL);
                audio_broadcast_set_enabled(broadcast_on);
                beatlisten_set_mode(listen_mode);
                beatlisten_set_out(clkout_ch);
                if(cfgData != NULL) cJSON_Delete(cfgData);
                cfgData = NULL; settings = NULL;
                menuTFTFlushMenuDataRect();
                _state_data = NULL;
                _state_json = NULL;
                menu_pos = 0;
                return M_MORE;
            }
            int wifiChanged = wifiSettingsChanged(settings);
            //replace tz_shift value
            cJSON_ReplaceItemInObjectCaseSensitive(settings, "tz_shift", cJSON_CreateNumber(tz_shift));
            //persist + apply the teleremote toggle
            cJSON_DeleteItemFromObjectCaseSensitive(settings, "remote");
            cJSON_AddNumberToObject(settings, "remote", remote_on);
            rest_remote_enable(remote_on);
            //persist + apply the web lock (the key itself is set from the web card)
            cJSON_DeleteItemFromObjectCaseSensitive(settings, "weblock");
            cJSON_AddNumberToObject(settings, "weblock", weblock_on);
            rest_weblock_set(weblock_on, NULL);
            //persist + apply the broadcast listener (off by default; frees internal RAM)
            cJSON_DeleteItemFromObjectCaseSensitive(settings, "broadcast");
            cJSON_AddNumberToObject(settings, "broadcast", broadcast_on);
            audio_broadcast_set_enabled(broadcast_on);
            //persist + apply the beat listener (mode change implies relock)
            cJSON_DeleteItemFromObjectCaseSensitive(settings, "blisten");
            cJSON_AddNumberToObject(settings, "blisten", listen_mode);
            cJSON_DeleteItemFromObjectCaseSensitive(settings, "blisten_out");
            cJSON_AddNumberToObject(settings, "blisten_out", clkout_ch);
            beatlisten_set_mode(listen_mode);
            beatlisten_set_out(clkout_ch);
            // picking a SYNC mode makes the line input the clock in the same step (12-12)
            const bool sync_picked = (BL_IS_SYNC(listen_mode) || listen_mode == BL_AUTO) && listen_mode != listen_entry;
            if (sync_picked) clock_core_set_src(CLK_SRC_AUDIO);
            //save current settings on menu exit
            {
                // Save ONLY the keys this page owns, onto a FRESH read. Writing back
                // the snapshot taken on entry rolled back everything changed while
                // the page was open — web POST /settings, the tftclk/clock
                // setters, the machine choice (code review 4.2). Replace in place:
                // the text-entry page finds ssid/passwd/apikey by POSITION.
                static const char *const own[] = {"ssid", "passwd", "apikey", "tz_shift",
                                                  "remote", "weblock", "broadcast", "blisten", "blisten_out"};
                config_lock();                   // read..write as one step (review #29)
                cJSON *fresh = readJSONFileAsCJSON("/sdcard/CONFIG.JSN");
                cJSON *fs = fresh ? cJSON_GetObjectItemCaseSensitive(fresh, "settings") : NULL;
                if(fs){
                    for(int k = 0; k < (int)(sizeof(own)/sizeof(own[0])); k++){
                        cJSON *v = cJSON_GetObjectItemCaseSensitive(settings, own[k]);
                        if(!v) continue;
                        cJSON *dup = cJSON_Duplicate(v, 1);
                        if(!dup) continue;
                        if(cJSON_GetObjectItemCaseSensitive(fs, own[k]))
                            cJSON_ReplaceItemInObjectCaseSensitive(fs, own[k], dup);
                        else
                            cJSON_AddItemToObject(fs, own[k], dup);
                    }
                    char *js = cJSON_Print(fresh);   // the printed string was leaked on every exit
                    if(js){ writeJSONFile("/sdcard/CONFIG.JSN", js); free(js); }
                }else ESP_LOGE("UI", "settings exit: CONFIG.JSN re-read failed, not saving (won't roll back)");
                if(fresh) cJSON_Delete(fresh);
                config_unlock();
            }
            if(sync_picked) configSetIntSetting("clk_src", CLK_SRC_AUDIO);
            //set token 
            cJSON *tok = cJSON_GetObjectItem(settings, "apikey");
            if(cJSON_IsString(tok)) freesoundSetToken(tok->valuestring);
            //if wifi settings changed reconnect wifi with new config
            cJSON *jssid = cJSON_GetObjectItem(settings, "ssid");
            cJSON *jpass = cJSON_GetObjectItem(settings, "passwd");
            if(wifiChanged && cJSON_IsString(jssid) && cJSON_IsString(jpass)){
                ESP_LOGI("UI", "Wifi settings have changed. Reconnecting...");
                wifi_config_t wifi_config;
                memset(&wifi_config, 0, sizeof(wifi_config));
                strlcpy((char*) wifi_config.sta.ssid, jssid->valuestring, sizeof(wifi_config.sta.ssid));
                strlcpy((char*) wifi_config.sta.password, jpass->valuestring, sizeof(wifi_config.sta.password));
                restartWifi(&wifi_config);
            }
            menuTFTFlushMenuDataRect();
            _state_data = NULL;
            _state_json = NULL;
            menu_pos = 0;
            cJSON_Delete(cfgData);
            cfgData = NULL; settings = NULL;
            return M_MORE;
            break;
        default:
            break;
    }

    return 0; // remain in current menu
}

// Host for the shared text-entry widget (components/menu/text_entry.c). The
// character wheel, cursor and buffer used to live here; this now only supplies
// the title + seed value and writes the accepted string back into the settings
// cJSON. Behaviour on the device is unchanged.
static int settings_input_def_handler(int it_id, int event, void* event_data){
    static cJSON *settings = NULL;
    static int menu_pos = 0;

    if(event == EV_ENTERED_MENU){
        settings = NULL;
        if(_state_json != NULL){
            cJSON *root = (cJSON*) _state_json;
            settings = cJSON_GetObjectItemCaseSensitive(root, "settings");
            menu_pos = *((int*) _state_data);
            char title[32];
            snprintf(title, sizeof(title), "Enter %s:", settings_menus[menu_pos]);
            // BY KEY: a hand-edited CONFIG.JSN reordered the keys and the
            // position lookup edited the wrong one (#32)
            static const char *const te_keys[] = { "ssid", "passwd", "apikey" };
            cJSON *val = (settings && menu_pos >= 0 && menu_pos < 3)
                         ? cJSON_GetObjectItemCaseSensitive(settings, te_keys[menu_pos]) : NULL;
            // the Api Key (index 2) is longer than the other fields
            text_entry_enter(title,
                             (val && cJSON_IsString(val)) ? val->valuestring : NULL,
                             menu_pos == 2 ? 42 : 32);
        }else{
            ESP_LOGE("PRESET", "_state_json is NULL");
            text_entry_enter("Enter:", NULL, 32);
        }
        return 0;
    }

    int r = text_entry_event(event);
    if(r == 2){                                   // '^' cancel
        _state_data = NULL;
        menuTFTFlushMenuDataRect();
        return M_SETTINGS;
    }
    if(r == 1){                                   // '=' accept
        static const char *const te_keys[] = { "ssid", "passwd", "apikey" };
        if(settings != NULL && menu_pos >= 0 && menu_pos < 3){
            const char *k = te_keys[menu_pos];     // by key, replace or add (#32)
            if(cJSON_GetObjectItemCaseSensitive(settings, k))
                cJSON_ReplaceItemInObjectCaseSensitive(settings, k, cJSON_CreateString(text_entry_result()));
            else
                cJSON_AddStringToObject(settings, k, text_entry_result());
        }
        _state_data = NULL;
        return M_SETTINGS;
    }
    return 0;
}

static void autosave_now(void);
static void menuMachineBindNow(void);

// ---- ui_call_sync (ui_call.h) -------------------------------------------------
// The request lives on the heap; whoever finishes LAST frees it: the caller
// after a result, or the UI task when the caller already gave up (state 2).
typedef struct {
    void *(*fn)(void);
    void (*late_free)(void *);
    void *out;
    SemaphoreHandle_t done;
    int state;                 // 0 pending, 1 answered, 2 abandoned by the caller
} ui_call_t;
static portMUX_TYPE s_call_mux = portMUX_INITIALIZER_UNLOCKED;

static void ui_call_free(ui_call_t *c)
{
    if (c->done) vSemaphoreDelete(c->done);
    free(c);
}

void *ui_call_sync(void *(*fn)(void), void (*late_free)(void *), int timeout_ms, bool *ran)
{
    *ran = false;
    if (!s_ev_queue || !fn) return NULL;
    ui_call_t *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->fn = fn; c->late_free = late_free;
    c->done = xSemaphoreCreateBinary();
    if (!c->done) { free(c); return NULL; }
    ui_ev_ts_t ev = { .event = EV_UI_CALL, .event_data = c };
    if (xQueueSend(s_ev_queue, &ev, 0) != pdTRUE) { ui_call_free(c); return NULL; }
    if (xSemaphoreTake(c->done, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        portENTER_CRITICAL(&s_call_mux);
        bool answered = c->state == 1;
        if (!answered) c->state = 2;          // the UI task frees it when it gets there
        portEXIT_CRITICAL(&s_call_mux);
        if (!answered) return NULL;
    }
    void *out = c->out;
    ui_call_free(c);
    *ran = true;
    return out;
}

static void ui_call_run(ui_call_t *c)
{
    void *out = c->fn();
    portENTER_CRITICAL(&s_call_mux);
    bool abandoned = c->state == 2;
    if (!abandoned) { c->out = out; c->state = 1; }
    portEXIT_CRITICAL(&s_call_mux);
    if (abandoned) {
        if (out && c->late_free) c->late_free(out);
        ui_call_free(c);
        return;
    }
    xSemaphoreGive(c->done);
}

void menuProcessEvent(int ev, void * ev_data){
    // autosave runs here (UI event loop task) rather than in any menu handler
    if(ev == EV_AUTOSAVE){
        autosave_now();
        return;
    }
    // s_bind_pending is the truth; the queued EV_MACHINE_BIND is only a wake-up.
    // Whatever event arrives first after a switch runs the bind before it is
    // handled, so a full queue (the post below is non-blocking) can't strand it.
    if(ev == EV_MACHINE_BIND){
        if(s_bind_pending) menuMachineBindNow();
        return;
    }
    // the event that triggers a late bind was queued for the machine just
    // STOPPED: bind, then drop it if it is input for its pages (below)
    bool stale = s_bind_pending;
    if(stale) menuMachineBindNow();
    // a web handler's read of machine state: after any pending bind, so it
    // sees the machine that is really active
    if(ev == EV_UI_CALL){
        if(ev_data) ui_call_run((ui_call_t*) ev_data);
        return;
    }
    // teleremote machine switch: runs here (UI task) so the autosave/activate/
    // rebind sequence is identical to a front-panel switch
    if(ev == EV_REMOTE_MACHINE){
        char *name = (char*) ev_data;
        const machine_t *m = name ? machine_by_name(name) : NULL;
        if(m != NULL && strcmp(m->name, "Stub") != 0 && m != machine_active())
            menuSwitchMachine(m);
        free(name);
        return;
    }
    // teleremote settings apply: same JSON shape as the autosave state, fed
    // through preset_load on the UI task, then persisted by the autosave
    if(ev == EV_REMOTE_PRESET){
        char *js = (char*) ev_data;
        const machine_t *m = machine_active();
        if(js != NULL && m != NULL && m->preset_load != NULL){
            cJSON *node = cJSON_Parse(js);
            if(node != NULL){
                m->preset_load(node);
                cJSON_Delete(node);
                autosave_kick();
                // re-enter the page, as EV_REMOTE_SETUP does: a host caches its
                // rows (the FX page's kind and params) and a preset can change
                // what they point at (review #9). Not on the machine's main /
                // live page: no cached rows there, and a full repaint right
                // after a machine switch flashed the screen twice (Arlo 09-30)
                const machine_ui_t *mui = machine_ui();
                int cur = (_ms && _ms->active_item) ? _ms->active_item->id : -1;
                bool live = (cur == M_MAIN) || (mui && mui->boot_target && cur == mui->boot_target);
                ui_ev_ts_t re = { .event = EV_ENTERED_MENU, .event_data = NULL };
                if(!live && s_ev_queue) xQueueSend(s_ev_queue, &re, 0);
            }
        }
        free(js);
        return;
    }
    // web Setup-page mirror: one row stepped like a knob turn, on this task
    if(ev == EV_REMOTE_SETUP){
        int *a = (int*) ev_data;
        if(a != NULL && stale){ free(a); return; }   // rows of the machine just stopped
        if(a != NULL){
            setup_menu_remote_adjust(a[0], a[1], a[2]);
            free(a);
            autosave_kick();
            // re-enter the current page so the TFT shows the new value (the
            // Setup page keeps its cursor on the edited row)
            ui_ev_ts_t re = { .event = EV_ENTERED_MENU, .event_data = NULL };
            if(s_ev_queue) xQueueSend(s_ev_queue, &re, 0);
        }
        return;
    }
    if(s_boot_hold) return;                // nothing is on the screen but the boot picture: no page to hand this to
    // any user input may change a parameter — (re)arm the debounced state save,
    // so edits are captured even if power is cut while still inside a submenu
    if(ev == EV_FWD || ev == EV_BWD || ev == EV_SHORT_PRESS || ev == EV_LONG_PRESS)
        autosave_kick();
    // Between machine_activate() and EV_MACHINE_BIND the registered pages still
    // belong to the machine that was just STOPPED. An event already queued (a
    // page's slow timer tick, an encoder turn) ran its handler on freed state:
    // Deck's tick started an analysis on a stopped Deck (bench 2026-09-16), and
    // Tape's tick would spawn a save from freed banks. Drop the one that ran
    // the late bind above; the bind has re-entered the new machine's main page.
    if(stale) return;
    menusys_process_ev(_ms, ev, ev_data);
    if(ev == EV_TIMER_REPEATING_SLOW){
        const machine_ui_t *mui = machine_ui();
        if(mui && mui->ambient) mui->ambient();
    }
}

static esp_timer_handle_t s_autosave_timer = NULL;
static esp_timer_handle_t s_dirty_timer = NULL;      // 1 s poll of machine_state_dirty
static int64_t s_autosave_last_us = 0;               // stamped by autosave_now

// esp_timer task stack (2048) is too small for cJSON + SD writes; defer to the UI event loop
static void autosave_cb(void *arg) {
    ui_ev_ts_t ev = { .event = EV_AUTOSAVE, .event_data = NULL };
    xQueueSend(s_ev_queue, &ev, 0);
}

// Knob edits never enter the UI event queue (they're polled CV channels), so
// the encoder-driven autosave_kick never fires for them — a kit dialed in
// entirely by knob was lost on power-off. The engine flags committed knob
// changes via machine_state_dirty(); this poll arms the same debounced save.
// A continuous gesture re-flags every second and would postpone the debounce
// forever, so while dirty-kicks keep arriving a save is FORCED every ~10 s.
static void dirty_poll_cb(void *arg) {
    samp_import_retry();            // an import kick that found no RAM, once it's back
    if (!machine_state_dirty_consume()) return;
    if (esp_timer_get_time() - s_autosave_last_us > 10000000LL)
        autosave_cb(NULL);          // long gesture: checkpoint now
    else
        autosave_kick();            // normal case: save 2 s after the last edit
}

// AUTOSAVE.JSN keeps each machine's state under its own name key, so every
// machine remembers its settings independently across switches:
//   { "Sampler": {...}, "Looper": {...}, "Slicer": {...} }
static void autosave_path(const machine_t *m, char *out, size_t n) { snprintf(out, n, "/sdcard/AS_%s.JSN", m->name); }

static void autosave_now(void) {
    // Between machine_activate() and EV_MACHINE_BIND the new machine runs on its
    // start() defaults; the bind is what loads its AUTOSAVE.JSN entry. A save in
    // that gap (a 2 s debounce armed by the picker press, a slow SD start) wrote
    // the defaults over the saved state (code review 4.4).
    if (s_bind_pending) { ESP_LOGW("AUTOSAVE", "skipped: machine bind pending"); return; }
    // the bind could not read this machine's saved entry (it runs on defaults):
    // saving now would write those defaults over it (review #24)
    if (s_bind_read_failed) { ESP_LOGW("AUTOSAVE", "skipped: saved state was not loaded"); return; }
    int64_t t_save0 = esp_timer_get_time();
    s_autosave_last_us = t_save0;                // the backstop paces off this
    clock_ui_flush();                            // core-clock Setup-row edits ride the same debounce
    const machine_t *m = machine_active();
    if (!m || !m->preset_save) return;
    cJSON *node = m->preset_save();
    if (!node) return;
    // ONE FILE PER MACHINE (2026-12-10). The single AUTOSAVE.JSN made every save
    // read, parse, reprint and rewrite EVERY machine's state: 210 ms with Groove's
    // patterns in it, and about 12 audio blocks lost each time (counted). Now a
    // save prints and writes this machine's state only. The old file is still
    // read by the bind when a machine has no file of its own yet.
    char path[48];
    autosave_path(m, path, sizeof(path));
    char *out = cJSON_PrintUnformatted(node);
    cJSON_Delete(node);
    if (out) {
        if (writeJSONFile(path, out) != 0)
            ESP_LOGE("AUTOSAVE", "write failed — previous %s kept", path);
        free(out);
    }
    // TIMED (2026-07-26): Arlo hears one short burst ~1 s after ANY edit gesture —
    // a knob move with no FX involved does it too, which is this timer's debounce,
    // not anything in the FX chain. Note that this function is not just a write:
    // it READS the whole file back first (a DMA-capable internal alloc), parses,
    // reprints and writes. Compare against audio_loop_gap_us() for the same window.
    audio_note_save((uint32_t)(esp_timer_get_time() - t_save0));
    ESP_LOGI("AUTOSAVE", "State saved (%s)", m->name);
}

static void autosave_disarm(void) {
    if (s_autosave_timer) esp_timer_stop(s_autosave_timer);
}

static void autosave_kick(void) {
    if (!s_autosave_timer) return;
    esp_timer_stop(s_autosave_timer);
    esp_timer_start_once(s_autosave_timer, 2000000);
}

// called by the app after machine_activate(). The actual bind (page
// registration, machine preset boot-load, full main-screen draw) runs on the
// UI event task — app_main's 4KB stack is too small for the cJSON + TFT work
// (suspected cause of the intermittent boot loop seen on 2026-07-03).
//
// Non-blocking: a switch calls this ON the UI task, the queue's only consumer,
// and after a slow stop (Radio ~7 s, a Tape save) the timers and encoder can
// have filled it — a blocking send then slept forever holding disp_lock (review
// #27). If the wake-up is dropped, the next event (the 300 ms tick at worst)
// runs the bind from s_bind_pending in menuProcessEvent.
void menuBindMachineUI(void){
    s_bind_pending = true;
    ui_ev_ts_t ev = { .event = EV_MACHINE_BIND, .event_data = NULL };
    if(xQueueSend(s_ev_queue, &ev, 0) != pdTRUE)
        ESP_LOGW("UI", "bind wake-up dropped (queue full) — next event binds");
}

// ---- System > Settings > Tuner ---------------------------------------------
// Live chromatic tuner on the LINE INPUT (components/machine/tuner.c). The
// service is enabled on entry and disabled on the way out, so it costs one
// branch per audio block whenever this page is closed. Redraws are PARTIAL and
// change-gated (the keysui lesson: heavy full-screen repaints starve the PSRAM
// audio path — a 300 ms tick blindly repainting the screen is exactly that).
#define TUN_BAR_X0  20
#define TUN_BAR_W   280
#define TUN_BAR_Y   150
#define TUN_BAR_H   16
#define TUN_MID     (TUN_BAR_X0 + TUN_BAR_W / 2)
#define TUN_NOTE_Y  50            // big note name band
#define TUN_INFO_Y  105           // cents + Hz line

static void tuner_frame(void){
    TFT_resetclipwin();
    _bg = TFT_BLACK; TFT_fillScreen(TFT_BLACK);
    TFT_setFont(DEFAULT_FONT, NULL);
    _fg = TFT_WHITE; TFT_print("Tuner", 6, 3);
    menuTFTPrintAffordance("Settings", 0);
    color_t g = {90, 90, 100};
    TFT_fillRect(TUN_BAR_X0, TUN_BAR_Y + TUN_BAR_H + 2, TUN_BAR_W, 1, g);
    for(int c = -50; c <= 50; c += 10){                 // cents ruler
        int x = TUN_MID + (c * TUN_BAR_W) / 100;
        int h = c ? 5 : 11;
        TFT_fillRect(x, TUN_BAR_Y + TUN_BAR_H + 2 - h, 1, h, c ? g : TFT_WHITE);
    }
    TFT_setFont(DEF_SMALL_FONT, NULL);
    _fg = g;
    TFT_print("-50c", TUN_BAR_X0 - 2, TUN_BAR_Y + TUN_BAR_H + 6);
    TFT_print("+50c", TUN_BAR_X0 + TUN_BAR_W - 20, TUN_BAR_Y + TUN_BAR_H + 6);
    TFT_print("line in    hold: back", 8, _height - TFT_getfontheight() - 1);
    TFT_setFont(DEFAULT_FONT, NULL);
}

// green in tune, amber close, white otherwise — the needle and the cents
// readout share one colour so "is it green yet" is the whole interaction
static color_t tuner_colour(int cents){
    int a = cents < 0 ? -cents : cents;
    if(a <= 5)  return (color_t){40, 200, 90};
    if(a <= 15) return (color_t){220, 170, 40};
    return TFT_WHITE;
}

static void tuner_readout(int force){
    static int  last_midi = -999, last_cents = -999, last_x = -1;
    static int  last_have = -1;
    tuner_status_t st;
    tuner_get_status(&st);
    int cents_i = (int)lroundf(st.cents);
    if(cents_i < -50) cents_i = -50; else if(cents_i > 50) cents_i = 50;
    int have = st.have ? 1 : 0;

    if(force){ last_midi = -999; last_cents = -999; last_have = -1; last_x = -1; }
    if(!have){
        if(last_have != 0){
            _bg = TFT_BLACK;
            TFT_fillRect(0, TUN_NOTE_Y, _width, TUN_INFO_Y + 20 - TUN_NOTE_Y, TFT_BLACK);
            if(last_x >= 0){ TFT_fillRect(last_x, TUN_BAR_Y, 5, TUN_BAR_H, TFT_BLACK); last_x = -1; }
            TFT_setFont(DEJAVU18_FONT, NULL);
            _fg = (color_t){120, 120, 130};
            TFT_print("listening...", CENTER, TUN_NOTE_Y + 8);
            TFT_setFont(DEFAULT_FONT, NULL);
            last_have = 0; last_midi = -999; last_cents = -999;
        }
        return;
    }
    color_t col = tuner_colour(cents_i);
    if(st.midi != last_midi || last_have != 1){         // the note itself
        char nm[12];
        pitch_note_name(st.midi, nm, sizeof(nm));
        _bg = TFT_BLACK;
        TFT_fillRect(0, TUN_NOTE_Y, _width, 46, TFT_BLACK);
        TFT_setFont(DEJAVU24_FONT, NULL);
        _fg = col;
        TFT_print(nm, CENTER, TUN_NOTE_Y + 4);
        TFT_setFont(DEFAULT_FONT, NULL);
        last_midi = st.midi;
    }
    if(cents_i != last_cents || last_have != 1){        // cents + Hz
        char buf[32];
        snprintf(buf, sizeof(buf), "%+d cents   %.1f Hz", cents_i, st.hz);
        _bg = TFT_BLACK;
        TFT_fillRect(0, TUN_INFO_Y, _width, TFT_getfontheight() + 4, TFT_BLACK);
        _fg = col;
        TFT_print(buf, CENTER, TUN_INFO_Y);
        last_cents = cents_i;
    }
    int x = TUN_MID + (cents_i * TUN_BAR_W) / 100 - 2;  // the needle
    if(x != last_x || last_have != 1){
        if(last_x >= 0) TFT_fillRect(last_x, TUN_BAR_Y, 5, TUN_BAR_H, TFT_BLACK);
        TFT_fillRect(x, TUN_BAR_Y, 5, TUN_BAR_H, col);
        last_x = x;
    }
    last_have = 1;
}

static int tuner_def_handler(int it_id, int event, void* event_data){
    (void)it_id; (void)event_data;
    switch(event){
        case EV_ENTERED_MENU:
            tuner_set_enabled(true);
            tuner_frame();
            tuner_readout(1);
            break;
        case EV_TIMER_REPEATING_FAST:
            tuner_readout(0);
            break;
        case EV_LONG_PRESS:
            tuner_set_enabled(false);      // costs nothing once the page is shut
            menuTFTFlushMenuDataRect();
            return M_SETTINGS;
        default:
            break;
    }
    return 0;
}

// core pages, machine-agnostic. Rebuilt (together with the machine's pages)
// on every bind: menusys has no item removal, so a fresh instance is the only
// way to drop the outgoing machine's pages and avoid duplicate ids.
static void register_core_pages(void){
    _ms = menusys_create();
    menusys_new_item(_ms, M_MAIN);
    menusys_item_set_default_cb(_ms, M_MAIN, main_menu_def_handler);

    menusys_new_item(_ms, M_MORE);
    menusys_item_set_default_cb(_ms, M_MORE, more_def_handler);
        menusys_new_item(_ms, M_MACHINE_SEL);
        menusys_item_set_default_cb(_ms, M_MACHINE_SEL, machine_sel_def_handler);
        menusys_new_item(_ms, M_ABOUT);
        menusys_item_set_default_cb(_ms, M_ABOUT, about_def_handler);
        menusys_new_item(_ms, M_SETTINGS);
        menusys_item_set_default_cb(_ms, M_SETTINGS, settings_def_handler);
            menusys_new_item(_ms, M_SETTINGS_INPUT);
            menusys_item_set_default_cb(_ms, M_SETTINGS_INPUT, settings_input_def_handler);
            menusys_new_item(_ms, M_TUNER);
            menusys_item_set_default_cb(_ms, M_TUNER, tuner_def_handler);

    menusys_all_set_ev_cb(_ms, EV_TIMER_REPEATING_SLOW, timer_handler);
}

static void menuMachineBindNow(void){
    s_bind_pending = false;
    s_boot_hold = false;
    if(_ms) menusys_free(_ms);
    register_core_pages();
    s_main_menu_pos = 0;   // entry count differs per machine; stale index is invalid

    const machine_ui_t *mui = machine_ui();
    int n = 0;
    if (mui) {
        if (mui->register_pages) mui->register_pages(_ms);
        for (; n < mui->n_main && n < 8; n++) {
            s_main_labels[n] = mui->main_items[n];
            s_main_targets[n] = mui->main_targets[n];
        }
    }
    s_main_labels[n] = "System";
    s_main_targets[n] = M_MORE;
    s_n_main = n + 1;

    // per-machine state restore: AUTOSAVE.JSN keys each machine's state under
    // its name; a missing entry means "load your defaults" (NULL)
    const machine_t *m = machine_active();
    if (m && m->preset_load) {
        // the machine's own file (AS_<name>.JSN); the old shared AUTOSAVE.JSN only
        // when it has none yet
        char own[48];
        autosave_path(m, own, sizeof(own));
        json_recover(own);
        const bool has_own = getFileSize(own) > 2;
        const char *path = has_own ? own : "/sdcard/AUTOSAVE.JSN";
        cJSON *root = readJSONFileAsCJSON(path);
        // a NULL from a file that EXISTS is a failed read (DMA alloc, card),
        // not "no saved state": retry once, and if it still fails run on
        // defaults but keep autosave from writing them over the entry (#24)
        if (!root && getFileSize(path) > 2)
            root = readJSONFileAsCJSON(path);
        s_bind_read_failed = !root && getFileSize(path) > 2;
        if (s_bind_read_failed) ESP_LOGE("AUTOSAVE", "could not read saved state — autosave held off");
        cJSON *node = !root ? NULL : has_own ? root : cJSON_GetObjectItemCaseSensitive(root, m->name);
        m->preset_load(node);
        cJSON_Delete(root);
    }

    // a machine switch redraws over whatever page was on screen, and menu
    // pages leave the TFT clip window set below the menu bar — reset and
    // clear so the rebuilt UI starts from a clean slate like boot does
    TFT_resetclipwin();
    TFT_fillScreen(TFT_BLACK);
    // (a machine that lands on its own page paints the whole screen: the menu bar would only flash under it)
    if (!(mui && mui->boot_target)) menuTFTPrintMainMenus(s_main_labels, s_n_main);
    // land on the machine's declared boot page (its live view); machines
    // whose home IS the main screen (the samplers) leave boot_target unset
    menusys_set_active_item(_ms, (mui && mui->boot_target) ? mui->boot_target : M_MAIN);
    menuProcessEvent(EV_ENTERED_MENU, NULL);
}

void initMenu(xQueueHandle ev_queue){
    s_ev_queue = ev_queue;
    recording_set_arm_monitor(configGetIntSetting("rec_monitor", 1) != 0);
    beatlisten_set_mode(configGetIntSetting("blisten", 0));
    beatlisten_set_out(configGetIntSetting("blisten_out", 0));
    initTimeshift(&tz_shift);
    // THE BOOT SCREEN STAYS UP until the machine's own page is ready (Arlo 12-23). The bare main menu used to
    // be painted here and stood for the whole of WiFi start-up, the machine's start and its saved state loading:
    // a short boot screen, then a long menu with nothing behind it. s_boot_hold keeps ticks and the encoder off
    // the screen until the first bind.
    TFT_resetclipwin();
    s_boot_hold = true;

    esp_timer_create_args_t autosave_args = { .callback = autosave_cb, .name = "autosave" };
    esp_timer_create(&autosave_args, &s_autosave_timer);
    esp_timer_create_args_t dirty_args = { .callback = dirty_poll_cb, .name = "as_dirty" };
    if (esp_timer_create(&dirty_args, &s_dirty_timer) == ESP_OK)
        esp_timer_start_periodic(s_dirty_timer, 1000000);   // 1 s knob-edit poll

    register_core_pages();
    menusys_set_active_item(_ms, M_MAIN);
}

