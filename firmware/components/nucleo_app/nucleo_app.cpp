// App framework for the Cardputer: a registry of single-foreground native apps + the run
// loop that drives the Wear OS-style launcher. Keyboard-only.
//
// This file is intentionally thin — it orchestrates, it doesn't draw. The pieces live in:
//   launcher_theme.h    shared palette + screen geometry
//   launcher_menu.*     the menu tree + navigation (mirror of web/device/nav.js)
//   launcher_render.*   chrome, the animated list band (the tearing fix), overlays
//   app_info.cpp        built-in Connection app      app_remote.cpp  built-in Remote app
//   app_*.cpp           one file per native app (clock, files, player, ...)
//
// NOTE: M5GFX UI — verify on hardware. Assumes nucleo_ui_init() already began the display.
#include "nucleo_app.h"
#include "ota_listen_fsm.h"    // pure OTA listening-handshake decision core (host-tested)
#include "nucleo_exclusive.h"  // declarative exclusive_flags: framework enters on open, restores on close
#include "nucleo_update.h"     // release-update: boot dialog decision + background check kick
#include "nucleo_sdcontent.h"  // boot reminder when the card is behind this firmware
#include "nucleo_notify.h"     // ...posted on the unified notification backbone
#include "launcher_theme.h"
#include "launcher_menu.h"
#include "launcher_render.h"
#include "gamefront.h"
#include "gameshots.h"
#include <M5GFX.h>
#include "nucleo_kbd.h"
#include <string.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_timer.h"
#include "app_large.h"       // lg::capture: Fn+P also saves the second screen
#include <ctype.h>
#include <sys/stat.h>        // ...into /data/Screenshots
#include "nucleo_board.h"    // NUCLEO_SD_MOUNT
#include "esp_task_wdt.h"
#include "esp_heap_caps.h"     // remote smartwatch monitor: live internal-SRAM free/used
#include <time.h>              // header clock on the watch faces
#include "driver/gpio.h"
extern "C" {
#include "nucleo_storage.h"    // SD free/used for the Storage face (REQUIRES already lists it)
#include "nucleo_ui.h"         // nucleo_ui_panel_size / read_row for the /api/screen readback
#include "nucleo_voice.h"      // Voice engine state for the PTT overlay
#include "nucleo_anima.h"      // anima_action_t for the voice result toast (include dir via CMakeLists)
#include "nucleo_i18n.h"       // OS language flag + generation counter (live launcher repaint on a web-side change)
#include "nucleo_prefs.h"      // persist brightness/volume/mute to settings.json (survives reboot)
#include "nucleo_audio.h"      // volume/mute getters for the prefs snapshot
}
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"         // esp_restart for the ANIMA Solo reboot
#include "esp_attr.h"           // RTC_NOINIT_ATTR for the Solo reboot flag
#include "nucleo_auth.h"        // NUCLEO_AUTH_GUARD (include dir pulled in via CMakeLists)

#include "app_gfx.h"
#include "nucleo_surface.h"     // large (external 320x240) vs compact surface for the launcher home
#include "nucleo_touch.h"       // touch targets: apps mark what a tap on the external panel means
#include "nucleo_tcp.h"         // apps' TCP connections: closed with the app
#include "nucleo_mic.h"         // apps' microphone: closed with the app
#include "nucleo_extdisp.h"     // /api/screen?display=ext: the external panel, rebuilt from the internal one

// Network info (resolved at link; declared here for the stub screen, no component dep).
extern "C" const char *nucleo_setup_mode(void);
extern "C" const char *nucleo_setup_ip(void);

// Panel backlight (implemented in nucleo_ui). Wrapped below so brightness has one owner.
extern "C" void nucleo_ui_set_brightness(unsigned char b);

// ─── ANIMA Solo personality (see nucleo_app.h) ───────────────────────────────
// Warm-reset flag in RTC no-init RAM: survives esp_restart(), cleared by a cold power-on so a
// power-cycle can never strand the device in Solo. Mirrors nucleo_usbmsc's reboot-flag pattern.
// Solo (dedicated-boot) personality: a heavy-TLS native app reboots into a stripped boot that NEVER
// starts httpd/mDNS/recorder/auth/IR (+ TTS/voice for the recorder profile) so the heap comes up large
// and UNFRAGMENTED — the only way this no-PSRAM chip fits a cloud-TLS handshake (mbedTLS+AES need a big
// CONTIGUOUS block that the runtime NX_NET_APP reclaim frees but can't DEFRAGMENT). The low byte of the
// magic carries WHICH app to open: 1=ANIMA, 2=Recorder. Legacy ANIMA_SOLO_MAGIC stays for back-compat.
#define ANIMA_SOLO_MAGIC 0xA11A5010u
#define SOLO_MAGIC_BASE  0x5010A100u           // generic: (BASE | app-code) in the low byte
enum { SOLO_NONE = 0, SOLO_ANIMA = 1, SOLO_RECORDER = 2, SOLO_APPID = 3, SOLO_REMOTE = 4 };  // 3 = open the app named in s_solo_id; 4 = Web Client server-Solo (httpd + auth UP, everything else off)
RTC_NOINIT_ATTR static uint32_t s_solo_req;
RTC_NOINIT_ATTR static char     s_solo_id[24];   // SOLO_APPID target app id (e.g. "slots") — survives the warm reboot
RTC_NOINIT_ATTR static uint32_t s_solo_stack_kb; // its Solo task stack in KB (0 = the default 8), checked on read
extern "C" int nucleo_store_app_solo_stack_kb(const char *id);   // store_apps.cpp: a store app's stack need
RTC_NOINIT_ATTR static char     s_solo_open_file[256];   // "open with" path for a Solo target (Files -> .nfv): rides the warm reboot too
static char s_open_file[256] = "";               // "open with" handoff: Files passes the exact file; the viewer's on_enter consumes it
static bool s_solo_active = false;
static int  s_solo_app = SOLO_NONE;

// Transient "bring this one Solo boot up WITHOUT Wi-Fi" flag — same one-shot RTC_NOINIT shape as the
// BLE keep-once flag, and consumed the same way (magic filters the cold-boot garbage).
// Why it exists: esp_wifi_init()+start() costs ~48 KB and HALVES the largest contiguous block, 31 KB
// down to 15 KB (measured — see the USB-web branch in main.c). A Solo boot exists precisely to hand an
// app an unfragmented arena, so for an app that needs a big contiguous run and no network at all (the
// MP3 decoder needs ~24 KB across Helix's 8 allocations), starting Wi-Fi destroys the very thing the
// reboot was for. An app opts in by OR-ing NX_WIFI into its exclusive_flags alongside NX_SOLO.
// Safe by construction: leaving the app is a reboot back into the full OS, so Wi-Fi is never restored
// in-place — that fragile teardown/restore path is what previously broke audio+SD on the ADV.
static RTC_NOINIT_ATTR uint32_t s_wifi_skip_once;
#define WIFI_SKIP_MAGIC 0x5749464Fu   // 'WIFO'
extern "C" void nucleo_app_wifi_skip_next_boot(void) { s_wifi_skip_once = WIFI_SKIP_MAGIC; }
// Consumed ONCE, early in app_main. Clearing it here is what makes it one-shot: if the Solo session
// crashes, the next boot comes up with Wi-Fi normally instead of stranding the device offline.
extern "C" bool nucleo_app_wifi_skip_take(void)
{
    if (s_wifi_skip_once != WIFI_SKIP_MAGIC) return false;
    s_wifi_skip_once = 0;
    return true;
}
// "Hold GO in the launcher" on a heap that cannot host the recognizer (the full OS) reboots into the Voice app's
// Solo boot and asks it to start listening by itself: this one-shot RTC mark rides the warm reboot. Magic-guarded
// (RTC_NOINIT is garbage on a cold boot), cleared on any non-software reset, and honoured only by the voice app.
#define SOLO_LISTEN_MAGIC 0x4C535354u   // 'LSST'
RTC_NOINIT_ATTR static uint32_t s_solo_listen;
extern "C" bool nucleo_app_solo_listen_take(void)
{
    if (!s_solo_active || s_solo_app != SOLO_APPID || strcmp(s_solo_id, "voice") || s_solo_listen != SOLO_LISTEN_MAGIC) return false;
    s_solo_listen = 0;                      // consumed: a later entry of the app does not listen by itself
    return true;
}
// Did the PREVIOUS boot run the Web Client server-Solo profile? A crash lands in the full OS (see the
// ESP_RST_SW gate in nucleo_anima_solo_pending), so the reset reason ALONE can't tell whether server-Solo
// itself failed or the full OS did. Blanket-suppressing server-Solo after ANY crash was the bug: it stranded
// a full-OS crash in the RAM-heavy launcher that CAUSED the crash → more OOM → more crashes (the death spiral
// on this no-PSRAM unit). This RTC mark is set while server-Solo is the live profile and captured into
// s_prev_server_solo at the next boot, so we suppress server-Solo ONLY when server-Solo was what crashed —
// a full-OS crash now correctly PREFERS the lean server-Solo (the safe mode) on the next client connect.
// Magic-guarded: RTC_NOINIT is garbage on a cold boot, but a cold boot isn't a crash so it can't mis-suppress.
#define SERVER_SOLO_MARK 0x53525653u    // 'SRVS'
RTC_NOINIT_ATTR static uint32_t s_server_solo_mark;
static bool s_prev_server_solo = false;   // captured once at boot (nucleo_anima_solo_pending)
// Raised by httpd's ota_post the instant an OTA image starts arriving. Defined here, early, so
// maybe_solo_launch can read it: an OTA-driven Remote Control launch must open INLINE, never warm-reboot
// into server Solo mid-transfer (that would reset the in-flight POST). The run loop's OTA handshake and the
// extern-C setters (further down) own the rest of the OTA state.
static volatile bool s_force_listen = false;
extern "C" bool nucleo_recorder_is_busy(void);   // mic lifecycle: true until the WAV is fully closed + flushed
extern "C" void nucleo_ota_health_tick(void);   // main.c: deferred OTA confirm — the app loop proves the OS runs

// Bounded, WDT-fed wait for the mic to FULLY release (WAV finalized) before a reboot — a Solo reboot must
// NEVER outrace record_task's fflush/fseek/write_header/fclose or it corrupts the FAT + the take.
static void wait_recorder_idle_then_restart(void)
{
    for (int i = 0; i < 100 && nucleo_recorder_is_busy(); i++) {
        if (esp_task_wdt_status(NULL) == ESP_OK) esp_task_wdt_reset();
        vTaskDelay(pdMS_TO_TICKS(20));               // <= 2 s; record_task drains + finalizes in ~200 ms
    }
    esp_restart();                                    // NEVER returns
}
extern "C" void nucleo_anima_solo_request(void) { s_solo_req = ANIMA_SOLO_MAGIC; wait_recorder_idle_then_restart(); }   // legacy = ANIMA
extern "C" void nucleo_app_solo_request(int app) { s_solo_req = SOLO_MAGIC_BASE | (app & 0xFF); wait_recorder_idle_then_restart(); }
// Reboot into Solo with an ARBITRARY native app as the target (heavy games flagged NX_SOLO). The id rides
// in RTC_NOINIT across the warm reboot; the fresh boot brings up ONLY display+SD+power and opens it on an
// unfragmented heap. Esc closes the app -> close_app() warm-reboots back to the full OS (same as ANIMA Solo).
extern "C" void nucleo_app_solo_request_id(const char *id)
{
    snprintf(s_solo_id, sizeof s_solo_id, "%s", (id && id[0]) ? id : "");
    s_solo_stack_kb = (uint32_t)nucleo_store_app_solo_stack_kb(s_solo_id);
    s_solo_req = SOLO_MAGIC_BASE | SOLO_APPID;
    wait_recorder_idle_then_restart();   // never returns
}
extern "C" bool nucleo_anima_solo_pending(void)
{
    // Capture the PREVIOUS session's profile (was it server-Solo?) before we overwrite the mark for THIS one.
    s_prev_server_solo = (s_server_solo_mark == SERVER_SOLO_MARK);
    s_server_solo_mark = 0;                       // default: this boot is NOT server-Solo (set below if it is)
    // Honor the Solo latch ONLY on a clean software reboot (our esp_restart). A COLD boot / brownout leaves
    // RTC_NOINIT as garbage (could match a magic -> spurious Solo), and a PANIC/WDT during Solo would else
    // re-enter Solo -> reboot loop. ESP_RST_SW gates both: a crash lands in the FULL OS, deterministically.
    if (esp_reset_reason() != ESP_RST_SW) { s_solo_req = 0; s_solo_listen = 0; return false; }
    if (s_solo_req == ANIMA_SOLO_MAGIC) { s_solo_req = 0; s_solo_active = true; s_solo_app = SOLO_ANIMA; }   // consume once, latch
    else if ((s_solo_req & 0xFFFFFF00u) == SOLO_MAGIC_BASE) { s_solo_app = (int)(s_solo_req & 0xFF); s_solo_req = 0; s_solo_active = true; }
    if (s_solo_active && s_solo_app == SOLO_REMOTE) s_server_solo_mark = SERVER_SOLO_MARK;   // this boot IS server-Solo
    return s_solo_active;
}
extern "C" bool nucleo_anima_solo_active(void) { return s_solo_active; }
extern "C" int  nucleo_app_solo_app(void) { return s_solo_app; }   // SOLO_ANIMA / SOLO_RECORDER while active
// Per-profile policy (owned here, not hardcoded in main.c): only ANIMA Solo needs speech (TTS + voice/PTT).
// The Recorder Solo (and any future non-speech profile) skips them to free heap for the cloud TLS.
extern "C" bool nucleo_app_solo_needs_speech(void) { return s_solo_app == SOLO_ANIMA; }
// The Voice app (train, bind, test words) needs the recognizer engine in their Solo boot, but NOT TTS:
// the engine's PTT gate wants a ~26 KB contiguous block and its ANIMA worker a 30 KB stack, which only the
// fresh Solo heap (~32 KB largest) can give — the full OS leaves ~18 KB (issue #14).
extern "C" bool nucleo_app_solo_needs_voice(void)
{
    return s_solo_app == SOLO_APPID && !strcmp(s_solo_id, "voice");
}
// Generic Solo target (a heavy game via NX_SOLO, not ANIMA/Recorder): main.c registers ALL builtins in this
// case so the run loop's launch_id(s_solo_id) finds the game (registration is just pointers — cheap; the
// RAM win is from skipping httpd/mDNS, not from registering fewer apps). No speech/TTS brought up.
extern "C" bool nucleo_app_solo_is_generic(void) { return s_solo_app == SOLO_APPID; }
// The generic Solo target's task stack in bytes, 0 = the default. A voice app (store permission "mic") runs an
// audio codec and a TLS handshake on its own task: 8 KB is not enough (Opus's SILK encoder alone has a 9.5 KB
// frame). RTC_NOINIT survives only a software reboot and is range-checked, so garbage can never ask for more.
extern "C" uint32_t nucleo_app_solo_stack(void)
{
    if (s_solo_app != SOLO_APPID || s_solo_stack_kb < 8 || s_solo_stack_kb > 24) return 0;
    return s_solo_stack_kb * 1024u;
}
// Web Client server-Solo: unlike every other Solo profile, main.c KEEPS httpd + auth (the pairing PIN)
// up — the web OS needs a server to talk to. Everything else (offline L1, voice, TTS, IR, recorder,
// calendar) stays down, so the browser's first, heaviest shell load meets a fresh, unfragmented heap
// instead of the full-OS heap that was OOM-rebooting the device.
extern "C" bool nucleo_app_solo_is_server(void) { return s_solo_app == SOLO_REMOTE; }
// A crash reset (panic / any watchdog) on the LAST boot means a prior server-Solo attempt may have failed —
// re-entering it (the automatic connect trigger OR the manual Web Client tile) would risk a reboot loop, so
// BOTH entry points fall through to the safe inline posture in that case. esp_reset_reason() is constant for
// the whole boot, so this is cheap to call from either path.
static bool boot_was_crash_reset(void)
{
    esp_reset_reason_t r = esp_reset_reason();
    return r == ESP_RST_PANIC || r == ESP_RST_INT_WDT || r == ESP_RST_TASK_WDT || r == ESP_RST_WDT;
}

// Reopen-after-Solo: the Recorder Solo job warm-reboots back to the FULL OS; this RTC flag (set right
// before that reboot) tells the full-OS launcher to open the Recorder straight away so the user lands on
// the freshly-saved transcript/summary instead of a bare launcher. Consumed once, warm-reboot only.
#define REOPEN_RECORDER_MAGIC 0x5EC0DE02u
RTC_NOINIT_ATTR static uint32_t s_reopen_req;
extern "C" void nucleo_app_request_reopen_recorder(void) { s_reopen_req = REOPEN_RECORDER_MAGIC; }
static bool reopen_recorder_pending(void) { return esp_reset_reason() == ESP_RST_SW && s_reopen_req == REOPEN_RECORDER_MAGIC; }
extern "C" const char *nucleo_anima_take_launch(void);   // ANIMA "open app" handoff (RTC, one-shot, only after ESP_RST_SW)
extern "C" void nucleo_anima_stage_launch(const char *id);   // ...and its writer (app_anima.cpp)

// ---- shared display brightness ----------------------------------------------
static int s_brightness = 100;                 // percent; the Control Center + video share this
void nucleo_app_set_brightness(int pct)
{
    if (pct < 10)  pct = 10;                    // never let the screen go fully dark
    if (pct > 100) pct = 100;
    s_brightness = pct;
    nucleo_ui_set_brightness((unsigned char)(pct * 255 / 100));
}
int nucleo_app_brightness(void) { return s_brightness; }

// Persist the current display/audio prefs (brightness + volume + mute) to settings.json so they
// survive a reboot; the boot path (main.c) reads them back and re-applies. Call this ONLY from the
// deliberate user controls (Control Center, native settings app, ANIMA) — NEVER from the transient
// boosts in games / torch / QR / video, which must not overwrite the saved baseline. One write per
// adjustment session (call at edit-mode exit or on a toggle), so the SD is not hammered per keystroke.
extern "C" void nucleo_app_persist_prefs(void)
{
    nucleo_prefs_save(s_brightness, nucleo_audio_volume(), nucleo_audio_is_muted());
}

// ---- HTTP: remote display power --------------------------------------------
// POST /api/display?on=0|1 — blank the Cardputer screen (backlight 0) or re-light it (restore
// the user's brightness). nucleo_app owns the brightness state, so it hosts this endpoint;
// nucleo_httpd registers it at boot. "off" drives the panel to 0 directly (bypassing the 10%
// floor in nucleo_app_set_brightness) WITHOUT changing s_brightness, so "on" can restore it.
// Lets a web app (the live-dictation app) keep the screen dark during use and guarantee it
// comes back on exit. The async mic stream keeps the server responsive, so this works mid-stream.
//
// DEADMAN SAFETY NET: turning the screen off arms a one-shot timer. The web app heartbeats
// (re-sends on=0) every ~45 s while it wants the screen dark; if those stop — the tab was
// closed, crashed, or lost the network — the timer fires and restores the screen on its own.
// So the display is GUARANTEED to come back even if the client never sends the on=1 on exit.
#define DISP_DEADMAN_US  (90LL * 1000 * 1000)   // 90 s without a heartbeat -> auto-restore
static esp_timer_handle_t s_disp_deadman = NULL;
static bool s_disp_off = false;
static bool s_disp_sleep = false;            // idle screen-off active (backlight 0 + 32 KB framebuffer freed). Declared
                                             // here (not with the other web-focus flags below) because display_post and
                                             // the deadman — which run on the httpd / esp_timer tasks — must yield to it.
static volatile bool s_disp_wake_req = false; // httpd-task -> launcher-task wake request: display_post(on=1) sets it when
                                             // idle screen-off had frozen the panel; the run loop consumes it and
                                             // re-acquires the 32 KB canvas (canvas/GFX ops stay on their single owner).

static void disp_deadman_cb(void *arg)
{
    (void)arg;
    if (s_disp_off) {                            // client went silent while the screen was dark
        s_disp_off = false;                      // release the web client's hold either way
        if (!s_disp_sleep)                       // if idle screen-off owns the panel, let display_wake restore it
            nucleo_app_set_brightness(s_brightness);  // (don't light the backlight over a freed/blank canvas)
        ESP_LOGW("display", "deadman: client silent, screen restored");
    }
}

static esp_err_t display_post(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);
    char q[48] = {0}, on[8] = {0};
    if (httpd_req_get_url_query_len(req) > 0 &&
        httpd_req_get_url_query_str(req, q, sizeof q) == ESP_OK)
        httpd_query_key_value(q, "on", on, sizeof on);

    bool turn_on = (on[0] != '0');                          // default ON unless explicitly "0"
    if (turn_on) {
        s_disp_off = false;
        if (s_disp_deadman) esp_timer_stop(s_disp_deadman); // ESP_ERR_INVALID_STATE if idle: ignore
        // If the device had already drifted into idle screen-off (backlight 0 AND the 32 KB canvas freed),
        // re-lighting the backlight here alone would only show a frozen/stale frame. Hand the wake to the
        // launcher task (sole owner of the canvas) via a one-shot flag; it re-acquires the buffer + repaints.
        if (s_disp_sleep) s_disp_wake_req = true;
        else nucleo_app_set_brightness(s_brightness);       // reapply the user's stored level
    } else {
        nucleo_ui_set_brightness(0);                        // backlight fully off (no UI visible)
        s_disp_off = true;
        if (!s_disp_deadman) {
            esp_timer_create_args_t a = { .callback = disp_deadman_cb, .name = "disp_dead" };
            esp_timer_create(&a, &s_disp_deadman);
        }
        if (s_disp_deadman) { esp_timer_stop(s_disp_deadman); esp_timer_start_once(s_disp_deadman, DISP_DEADMAN_US); }
    }

    httpd_resp_set_type(req, "application/json");
    char out[64];
    snprintf(out, sizeof out, "{\"ok\":true,\"on\":%s,\"brightness\":%d}",
             turn_on ? "true" : "false", s_brightness);
    httpd_resp_sendstr(req, out);
    return ESP_OK;
}

// GET /api/screen — stream the current shared UI canvas as a 24-bit BMP, so a paired client can grab
// the EXACT native screen over Wi-Fi. The canvas (RAM) is the trustworthy source — the ST7789 panel's
// own readback is byte-swapped (handled below). Reads the PHYSICAL PANEL, not the off-screen canvas,
// so it works whatever the device is doing: on this no-PSRAM chip the 32 KB canvas is usually NOT
// allocated (apps draw direct-to-panel to save RAM), so a canvas read would almost always be empty.
// Streamed row-by-row (one scanline buffer) → ~no heap.
static inline void scr_put32(uint8_t *b, uint32_t v) { b[0] = v; b[1] = v >> 8; b[2] = v >> 16; b[3] = v >> 24; }
static inline void scr_put16(uint8_t *b, uint16_t v) { b[0] = v; b[1] = v >> 8; }
static esp_err_t screen_get(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);
    // ?display=ext -> the external panel (ADV second screen), rebuilt from the internal one; it cannot be read.
    char q[32] = "", disp[8] = "";
    bool ext = httpd_req_get_url_query_str(req, q, sizeof q) == ESP_OK &&
               httpd_query_key_value(q, "display", disp, sizeof disp) == ESP_OK && !strcmp(disp, "ext");
    int w = 0, h = 0;
    if (ext && !nucleo_extdisp_screen_size(1, &w, &h)) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, nucleo_extdisp_active()
            ? "{\"ok\":false,\"err\":\"the external panel shows a native screen right now (no readback): only the internal panel can be captured\"}"
            : "{\"ok\":false,\"err\":\"no external display\"}");
        return ESP_OK;
    }
    if (!ext) nucleo_ui_panel_size(&w, &h);
    if (w <= 0 || h <= 0 || w > 320) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"panel size unavailable\"}");
        return ESP_OK;
    }
    int rowSize = (w * 3 + 3) & ~3;
    uint32_t imgSize = (uint32_t)rowSize * h;
    uint8_t hdr[54]; memset(hdr, 0, sizeof hdr);
    hdr[0] = 'B'; hdr[1] = 'M'; scr_put32(hdr + 2, 54 + imgSize); scr_put32(hdr + 10, 54);
    scr_put32(hdr + 14, 40); scr_put32(hdr + 18, w); scr_put32(hdr + 22, h);
    scr_put16(hdr + 26, 1); scr_put16(hdr + 28, 24); scr_put32(hdr + 38, 2835); scr_put32(hdr + 42, 2835);
    httpd_resp_set_type(req, "image/bmp");
    if (httpd_resp_send_chunk(req, (const char *)hdr, 54) != ESP_OK) return ESP_FAIL;
    static uint16_t prow[320];                // one panel scanline, byte-swapped RGB565
    static uint8_t orow[320 * 3 + 4];
    for (int y = h - 1; y >= 0; y--) {        // BMP rows are bottom-up
        bool got = ext ? nucleo_extdisp_screen_row(1, y, w, prow) : nucleo_ui_read_row(y, w, prow);
        if (!got) memset(prow, 0, (size_t)w * 2);
        memset(orow, 0, rowSize);
        for (int x = 0; x < w; x++) {
            uint16_t raw = prow[x];
            uint16_t p = (uint16_t)((raw >> 8) | (raw << 8));   // un-swap the panel's readback byte order
            uint8_t r = (uint8_t)(((p >> 11) & 0x1F) * 255 / 31);
            uint8_t g = (uint8_t)(((p >> 5)  & 0x3F) * 255 / 63);
            uint8_t b = (uint8_t)(( p        & 0x1F) * 255 / 31);
            orow[x * 3 + 0] = b; orow[x * 3 + 1] = g; orow[x * 3 + 2] = r;   // BMP is BGR
        }
        if (httpd_resp_send_chunk(req, (const char *)orow, rowSize) != ESP_OK) return ESP_FAIL;
    }
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

// POST /api/play?path=<a file on the card> — play a cartridge in its emulator, as Files' "open with" does (the Solo
// boot). Paired clients only. The answer comes first ({"ok":true,"app":"<emulator>"}); the run loop then launches it
// (the UI task owns the apps). {"ok":false,"err":"not found"|"no emulator"} otherwise.
static char s_play_path[256];
static volatile bool s_play_req;
static esp_err_t play_post(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);
    char q[300] = "", raw[240] = "", path[256];
    if (httpd_req_get_url_query_str(req, q, sizeof q) == ESP_OK) httpd_query_key_value(q, "path", raw, sizeof raw);
    int o = 0;                                                // %XX and + decoded
    for (int i = 0; raw[i] && o < (int)sizeof path - 1; i++) {
        if (raw[i] == '%' && isxdigit((unsigned char)raw[i + 1]) && isxdigit((unsigned char)raw[i + 2])) {
            char h[3] = { raw[i + 1], raw[i + 2], 0 }; path[o++] = (char)strtol(h, nullptr, 16); i += 2;
        } else path[o++] = raw[i] == '+' ? ' ' : raw[i];
    }
    path[o] = 0;
    char full[256];
    if (!strncmp(path, NUCLEO_SD_MOUNT "/", strlen(NUCLEO_SD_MOUNT) + 1)) snprintf(full, sizeof full, "%s", path);
    else snprintf(full, sizeof full, NUCLEO_SD_MOUNT "%s%s", path[0] == '/' ? "" : "/", path);
    httpd_resp_set_type(req, "application/json");
    struct stat st;
    if (!path[0] || strstr(path, "..") || stat(full, &st) != 0 || S_ISDIR(st.st_mode))
        return httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"not found\"}");
    char emu[32];
    if (!gamefront_emulator_for(full, emu, sizeof emu)) return httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"no emulator\"}");
    char out[80];
    snprintf(out, sizeof out, "{\"ok\":true,\"app\":\"%s\"}", emu);
    httpd_resp_sendstr(req, out);                             // before the Solo reboot the launch leads to
    if (!s_play_req) { snprintf(s_play_path, sizeof s_play_path, "%s", full); s_play_req = true; }
    ESP_LOGW("play", "api play %s -> %s", full, emu);
    return ESP_OK;
}

// POST /api/input?key=enter|back|left|right|up|down|tab|del|char&ch=x — inject one key exactly as the
// external panel's touch does (the same ring the run loop reads). Paired clients only. For remote tests
// and automation: "does a key reach the launcher / the app" without touching the device.
static esp_err_t input_post(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);
    char q[48] = "", kv[12] = "", cv[4] = "";
    if (httpd_req_get_url_query_str(req, q, sizeof q) == ESP_OK) {
        httpd_query_key_value(q, "key", kv, sizeof kv);
        httpd_query_key_value(q, "ch", cv, sizeof cv);
    }
    static const struct { const char *n; int k; } K[] = {
        { "enter", NK_ENTER }, { "back", NK_BACK }, { "left", NK_LEFT }, { "right", NK_RIGHT },
        { "up", NK_UP }, { "down", NK_DOWN }, { "tab", NK_TAB }, { "del", NK_DEL }, { "char", NK_CHAR } };
    int key = NK_NONE;
    for (unsigned i = 0; i < sizeof K / sizeof K[0]; i++) if (!strcmp(kv, K[i].n)) key = K[i].k;
    httpd_resp_set_type(req, "application/json");
    if (key == NK_NONE || (key == NK_CHAR && !cv[0])) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"key=enter|back|left|right|up|down|tab|del|char (+ch)\"}");
    }
    bool ok = nucleo_kbd_inject(nucleo_key_t{ key, key == NK_CHAR ? cv[0] : (char)0 });
    ESP_LOGW("input", "api key %s%s%s -> %s", kv, cv[0] ? " " : "", cv, ok ? "queued" : "ring full");
    return httpd_resp_sendstr(req, ok ? "{\"ok\":true}" : "{\"ok\":false,\"err\":\"queue full\"}");
}

extern "C" esp_err_t nucleo_app_register_display(httpd_handle_t server)
{
    // Single-line designated init (fields in declaration order) so the api-spec generator
    // (tools/gen-api-spec.mjs) discovers the route from this source line.
    httpd_uri_t display = { .uri = "/api/display", .method = HTTP_POST, .handler = display_post };
    esp_err_t e = httpd_register_uri_handler(server, &display);
    httpd_uri_t screen = { .uri = "/api/screen", .method = HTTP_GET, .handler = screen_get };
    httpd_register_uri_handler(server, &screen);
    httpd_uri_t input = { .uri = "/api/input", .method = HTTP_POST, .handler = input_post };
    httpd_register_uri_handler(server, &input);
    httpd_uri_t play = { .uri = "/api/play", .method = HTTP_POST, .handler = play_post };
    httpd_register_uri_handler(server, &play);
    return e;
}

// ---- registered foreground apps --------------------------------------------
// Static array (no heap), sized by NUCLEO_APP_MAX (nucleo_app.h), shared with launcher_menu.cpp.
// Overflow used to be a silent `return`: at 64 slots v0.4.0 lost Payloads + Device Info (and on the
// ADV also Sentinel/Airspace/FIDO) with no trace. Now it logs, and launcher:test gates the count.
#define MAX_APPS NUCLEO_APP_MAX
static nucleo_app_def_t s_apps[MAX_APPS];
static int s_app_count;

void nucleo_app_register(const nucleo_app_def_t *app)
{
    if (!app) return;
    if (s_app_count >= MAX_APPS) {
        ESP_LOGE("applaunch", "app registry full (%d): '%s' dropped — raise NUCLEO_APP_MAX", MAX_APPS, app->id ? app->id : "?");
        return;
    }
    // Discipline guard: native games are heavy (fx3d + WAV SFX) and must dedicate RAM for their whole
    // foreground life. A game registered without exclusive_flags starves the audio player task under
    // fragmentation — the "game is mute" class. Flag it at boot so a new game can't regress silently.
    if (app && app->category && app->exclusive_flags == 0 && !strcmp(app->category, "Games"))
        ESP_LOGW("applaunch", "game '%s' registered without exclusive_flags (RAM/audio may starve; use NX_NET_APP)", app->id ? app->id : "?");
    s_apps[s_app_count++] = *app;
}

// Read access for the menu builder (plain C++ linkage; see launcher_menu.cpp).
int                     nucleo_app_count(void) { return s_app_count; }
// id + registry name of app i (the Voice app's "open with" picker); false when out of range.
extern "C" bool nucleo_app_info_at(int i, const char **id, const char **title)
{
    if (i < 0 || i >= s_app_count) return false;
    if (id)    *id    = s_apps[i].id;
    if (title) *title = s_apps[i].name;
    return true;
}

// Apps installed from the store (store_apps.cpp) live in the TAIL of the registry, after every built-in
// app: replacing them as a block never moves a built-in's index (the app in the foreground, the Store, is
// one of those). The launcher tree is rebuilt the next time it is shown.
static int  s_builtin_n = -1;
static bool s_menu_dirty;
void nucleo_app_set_dynamic(const nucleo_app_def_t *defs, int n)
{
    if (s_builtin_n < 0) s_builtin_n = s_app_count;
    s_app_count = s_builtin_n;
    for (int i = 0; i < n && s_app_count < MAX_APPS; i++) s_apps[s_app_count++] = defs[i];
    if (n > MAX_APPS - s_builtin_n)
        ESP_LOGW("applaunch", "store apps: %d installed, %d fit the registry", n, MAX_APPS - s_builtin_n);
    s_menu_dirty = true;
}
int nucleo_app_dynamic_room(void) { return MAX_APPS - (s_builtin_n < 0 ? s_app_count : s_builtin_n); }
static bool is_dynamic(int idx) { return s_builtin_n >= 0 && idx >= s_builtin_n; }
const nucleo_app_def_t *nucleo_app_at(int i)   { return &s_apps[i]; }

// Built-in apps (each registers itself).
extern "C" void nucleo_register_info(void);
extern "C" void nucleo_register_clock(void);
extern "C" void nucleo_register_chrono(void);         // app_chrono.cpp — Office: stopwatch + countdown timer
extern "C" void nucleo_register_pomodoro(void);       // app_pomodoro.cpp — Office: Pomodoro focus timer (cycles + stats)
extern "C" void nucleo_register_updates(void);        // app_updates.cpp — System: release check + on-device OTA install
extern "C" void nucleo_register_sysmon(void);
extern "C" void nucleo_register_calc(void);
extern "C" void nucleo_register_recorder(void);
extern "C" void nucleo_register_files(void);
extern "C" void nucleo_register_photos(void);
extern "C" void nucleo_register_player(void);
extern "C" void nucleo_register_gbemu(void);
extern "C" void nucleo_register_ggemu(void);
extern "C" void nucleo_register_video(void);
extern "C" void nucleo_register_remote(void);
extern "C" void nucleo_register_notepad(void);
extern "C" void nucleo_register_usb(void);
extern "C" void nucleo_register_usbweb(void);
extern "C" void nucleo_register_calendar(void);
extern "C" void nucleo_register_notify(void);
extern "C" void nucleo_register_radio(void);
extern "C" void nucleo_register_anima(void);
extern "C" void nucleo_register_usbkbd(void);
extern "C" void nucleo_register_keydeck(void);
extern "C" void nucleo_register_torch(void);
extern "C" void nucleo_register_evilportal(void);
extern "C" void nucleo_register_wifiatk(void);
extern "C" void nucleo_register_sniffer(void);
extern "C" void nucleo_register_beacon(void);
extern "C" void nucleo_register_ethernet(void);
extern "C" void nucleo_register_ble(void);
extern "C" void nucleo_register_sentinel(void);
extern "C" void nucleo_register_airspace(void);
extern "C" void nucleo_register_presence(void);
extern "C" void nucleo_register_store(void);
extern "C" void nucleo_ble_keep_next_boot(void);   // keep BLE for the next (Solo) boot — NX_BLE apps
extern "C" void nucleo_register_fido(void);
extern "C" void nucleo_register_payloads(void);
extern "C" void nucleo_register_weather(void);

extern "C" void nucleo_register_voice(void);
extern "C" void nucleo_register_ssh(void);
extern "C" void nucleo_register_wifi(void);
extern "C" void nucleo_register_mail(void);   // SMTP mail client (Gmail/Outlook/Yahoo/iCloud)
extern "C" void nucleo_register_ir(void);
extern "C" void nucleo_register_link(void);   // "Vicino" — device-to-device file/command transfer
extern "C" void nucleo_register_swarm(void);  // "Sciame" — ESP-NOW swarm presence + ping (nucleo_mesh)
extern "C" void nucleo_register_micspec(void);
extern "C" void nucleo_register_qr(void);
extern "C" void nucleo_register_theme(void);   // app_theme.cpp — replaces the empty nucleo_setup.c stub
extern "C" void nucleo_register_reactor(void); // app_reactor.cpp — Games: reactor-management game
extern "C" void nucleo_register_constellations(void); // app_constellations.cpp — Games: space-trader
extern "C" bool nucleo_store_app_is_native(const char *id);          // store_apps.cpp
extern "C" const char *nucleo_native_loaded(void);                  // native_apps.cpp: the resident module's id
extern "C" unsigned nucleo_native_flags(void);                      // ...and its NAP_FLAG_*
extern "C" void nucleo_store_app_prepare(nucleo_app_def_t *slot);    // store_apps.cpp: load a native app's module
extern "C" void nucleo_register_sandgarden(void);     // app_sandgarden.cpp — Games: falling-sand garden
extern "C" void nucleo_register_slots(void);          // app_slots.cpp — Games: slot machine
extern "C" void nucleo_register_poker(void);          // app_poker.cpp — Games: 5-card draw video poker
extern "C" void nucleo_register_pinball(void);        // app_pinball.cpp — Games: portrait pinball
extern "C" void nucleo_register_pong(void);           // app_pong.cpp — Games: 1v1 networked Pong (ESP-NOW) + vs CPU
extern "C" void nucleo_register_tanks(void);          // app_tanks.cpp — Games: turn-based artillery (destructible terrain) vs CPU
extern "C" void nucleo_register_tankduel(void);       // app_tankduel.cpp — Games: top-down 1v1 arena (40×40 map, shop zones, ESP-NOW)
extern "C" void nucleo_register_brawler(void);        // app_brawler.cpp — Games: SCORRIBANDA noir belt-scroll beat'em up (+ ESP-NOW co-op)
extern "C" void nucleo_register_dice(void);           // app_dice.cpp — Games: 3D dice roll (shake / ENTER); IMU shake is ADV-only
extern "C" void nucleo_register_yahtzee(void);        // app_yahtzee.cpp — Games: turn-based Yahtzee (hot-seat 1-4 + CPU), 3D dice fx3d
extern "C" void nucleo_register_snake(void);          // app_snake.cpp — Games: Snake Duel 1v1 over the network (ESP-NOW) or vs AI, power-ups
extern "C" void nucleo_register_vs(void);             // app_vs.cpp — Games: Orde, mini vampire-survivors (Solo boot)
extern "C" void nucleo_register_cardler(void);        // app_cardler.cpp — Games: Cardler, mini RPG (Solo boot)
extern "C" void nucleo_register_level(void);          // app_level.cpp — Hardware (ADV-only): BMI270 bubble level
extern "C" void nucleo_register_goniometer(void);     // app_goniometer.cpp — Hardware (ADV-only): angle finder
extern "C" void nucleo_register_pedometer(void);      // app_pedometer.cpp — Hardware (ADV-only): step counter
extern "C" void nucleo_register_alarm(void);          // app_alarm.cpp — Hardware (ADV-only): motion alarm / anti-theft
extern "C" void nucleo_register_pixelfix(void);       // app_pixelfix.cpp — Tools: LCD pixel rehabilitation (6 full-screen patterns)
extern "C" void nucleo_register_screensaver(void);    // app_screensaver.cpp — Tools: animated screensaver + screen-off
extern "C" bool nucleo_screensaver_should_activate(int64_t idle_ms);  // app_screensaver.cpp hook per main loop
extern "C" void nucleo_screensaver_set_trigger(void);
extern "C" int  nucleo_screensaver_timeout_s(void);                  // the display power manager's timeout (0 = never)                 // app_screensaver.cpp hook per main loop
extern "C" int  nucleo_screensaver_mode(void);                       // its style: 0 screen off, 1 clock, 2 stars, 3 fire
extern "C" bool nucleo_ui_is_adv(void);               // Cardputer ADV? (M5GFX board detect — robust, independent of IMU init)

// Registration order defines BOTH the category order in the root menu (first app of a category seen
// fixes that category's slot) and the app order within each category. Grouped one category per line,
// everyday apps first and Security last; each register call now sits under the category its app
// actually declares (the old comments had drifted — "Connect" registered wifi/link/swarm, "Office"
// registered usb — describing a menu that no longer existed). Change a call's line = change the menu.
void nucleo_app_register_builtins(void)
{
    nucleo_register_anima();                                                    // hoisted to Home top-level (launcher_build_menu); its "Tools" category is ignored
    // Office (time + productivity): clock/chrono/pomodoro/alarm are the time cluster
    nucleo_register_clock();
#if !CONFIG_NUCLEO_STORE_CHRONO
    nucleo_register_chrono();
#endif
#if !CONFIG_NUCLEO_STORE_POMODORO
    nucleo_register_pomodoro();
#endif
    nucleo_register_alarm(); nucleo_register_calc(); nucleo_register_calendar(); nucleo_register_notepad(); nucleo_register_files();
    // Tools (everyday gadgets)
    nucleo_register_weather(); nucleo_register_torch(); nucleo_register_qr(); nucleo_register_ir(); nucleo_register_screensaver();
#if !CONFIG_NUCLEO_STORE_PIXELFIX
    nucleo_register_pixelfix();
#endif
    // Media
    nucleo_register_radio(); nucleo_register_player();
#if !CONFIG_NUCLEO_STORE_GBEMU
    nucleo_register_gbemu();            // the two emulators can ship from the store too (Kconfig, below)
#endif
#if !CONFIG_NUCLEO_STORE_GGEMU
    nucleo_register_ggemu();
#endif
    nucleo_register_video(); nucleo_register_photos(); nucleo_register_recorder(); nucleo_register_micspec();
    // Web OS: the two transports to the browser web OS — cable (usbweb) and LAN (remote)
    nucleo_register_usbweb(); nucleo_register_remote();
    // Games
#if !CONFIG_NUCLEO_STORE_REACTOR
    nucleo_register_reactor();
#endif
#if !CONFIG_NUCLEO_STORE_CONSTELLATIONS
    nucleo_register_constellations();   // the games that ship from the store: Kconfig "Games that ship from the store"
#endif
#if !CONFIG_NUCLEO_STORE_SANDGARDEN
    nucleo_register_sandgarden();
#endif
#if !CONFIG_NUCLEO_STORE_SLOTS
    nucleo_register_slots();
#endif
#if !CONFIG_NUCLEO_STORE_POKER
    nucleo_register_poker();
#endif
#if !CONFIG_NUCLEO_STORE_PINBALL
    nucleo_register_pinball();
#endif
#if !CONFIG_NUCLEO_STORE_PONG
    nucleo_register_pong();
#endif
#if !CONFIG_NUCLEO_STORE_TANKS
    nucleo_register_tanks();
#endif
#if !CONFIG_NUCLEO_STORE_TANKDUEL
    nucleo_register_tankduel();
#endif
#if !CONFIG_NUCLEO_STORE_BRAWLER
    nucleo_register_brawler();
#endif
#if !CONFIG_NUCLEO_STORE_DICE
    nucleo_register_dice();
#endif
#if !CONFIG_NUCLEO_STORE_YAHTZEE
    nucleo_register_yahtzee();
#endif
#if !CONFIG_NUCLEO_STORE_SNAKE
    nucleo_register_snake();
#endif
#if !CONFIG_NUCLEO_STORE_ORDE
    nucleo_register_vs();
#endif
#if !CONFIG_NUCLEO_STORE_CARDLER
    nucleo_register_cardler();
#endif
    // Measure (ADV-only): BMI270 measuring instruments
    if (nucleo_ui_is_adv()) {
#if !CONFIG_NUCLEO_STORE_LEVEL
        nucleo_register_level();
#endif
#if !CONFIG_NUCLEO_STORE_GONIOMETER
        nucleo_register_goniometer();
#endif
#if !CONFIG_NUCLEO_STORE_PEDOMETER
        nucleo_register_pedometer();
#endif
    }
    // Connect: the Cardputer as a peripheral or terminal of another machine (USB keyboard/disk, SSH)
    nucleo_register_usbkbd(); nucleo_register_usb(); nucleo_register_keydeck();
#if !CONFIG_NUCLEO_STORE_SSH
    nucleo_register_ssh();
#endif
    // Messaging: device-to-device / mail
    nucleo_register_mail(); nucleo_register_link(); nucleo_register_swarm();
    // System (settings, device, voice control)
    nucleo_register_wifi(); nucleo_register_info(); nucleo_register_sysmon(); nucleo_register_theme(); nucleo_register_notify(); nucleo_register_voice(); nucleo_register_updates();
    // Security (authorized testing)
    nucleo_register_evilportal(); nucleo_register_wifiatk(); nucleo_register_beacon(); nucleo_register_sniffer(); nucleo_register_ethernet(); nucleo_register_ble(); nucleo_register_sentinel(); nucleo_register_airspace(); nucleo_register_presence(); nucleo_register_store(); nucleo_register_fido(); nucleo_register_payloads();
}

// ---- app lifecycle ----------------------------------------------------------
static int s_active = -1;                  // index into s_apps, -2 = stub, -1 = launcher
static const MenuNode *s_stub = nullptr;   // app launched without a native impl
static bool s_dirty = true;                // animated list band needs a redraw
static bool s_chrome_dirty = true;         // status/hint chrome needs a redraw
static bool s_hint_dirty   = true;         // bottom hint bar needs a redraw (set on hint/color change)
static uint32_t s_lang_gen = 0;            // last-seen i18n generation; a web-side language change forces a launcher repaint
static bool s_control_center = false;      // global Control Center overlay active
static bool s_wake_pending  = false;       // screen was blanked by CC "screen off" — first key restores
static int  s_wake_saved_bright = 80;      // brightness to restore on wake
static int  s_pm_state = 0;                // display power manager: 0 on, 1 dimmed, 2 off (see pm_hook)
static bool s_gamefront     = false;       // GameFront (HyperSpin-style game launcher) state active
static bool s_gf_return     = false;       // re-open GameFront when the game it launched closes
static bool s_shot_req       = false;      // Fn+P -> a real full-frame screenshot on the next composite
static bool s_cover_req      = false;      // in-game 'C' -> refresh this game's carousel cover on the next composite
static int64_t s_shot_toast_until = 0;     // ms deadline to keep the confirm toast overlaid (NON-blocking)
static bool s_shot_toast_ok  = false;      // did the last capture write succeed?
static bool s_torch = false;               // global flashlight overlay active (G0 quick-tap)
static int  s_torch_prev_bright = 100;     // brightness to restore when the torch overlay closes
static void (*s_app_tab)(void) = nullptr;  // foreground app's TAB handler (else Control Center)
static bool (*s_app_back)(int key) = nullptr; // foreground app's Back/Esc/Left interceptor (gets the key; else close_app)
static bool (*s_app_typing)(void) = nullptr;  // foreground app's "a text field has the focus" query (; . , / are typed)
static bool s_app_direct = false;          // app freed the shared canvas -> draw direct, don't re-acquire
static bool s_cc_canvas_borrowed = false;  // CC re-acquired the canvas from a direct-draw app; release on close
static bool s_app_fullscreen = false;      // app reclaims the hint-bar rows: blit clipped to H, footer not drawn
static int64_t s_loop_prev_ms = 0;          // run-loop heartbeat: a big gap = a blocking modal held the user
static bool s_app_keep_awake = false;      // app vetoes the idle screen-off (e.g. a viewer that must stay lit)
static void (*s_app_ptt)(bool) = nullptr;  // foreground app owns the GO-hold (recorder PTT); else voice PTT
static bool (*s_app_poll)(void) = nullptr; // live app's per-loop poll: returns true to request a blit (gates the redraw to the app's data rate, not the loop rate)
static bool s_app_excl   = false;          // framework entered exclusive for this app (declarative) -> it restores it

// Idle-reblit guard (ANTI-FLICKER, system-wide). The ST7789 has no vsync, so pushing a frame that is
// byte-identical to the one already on screen still costs an SPI transaction and can tear/shimmer — the
// "idle flicker" of any app whose poll() keeps returning true on a static screen (menus, game-over,
// paused, a held poker hand). We composite as usual, then SKIP the blit when the freshly drawn canvas
// hashes identical to what we last pushed. Genuine animation differs every frame, so it always blits;
// a still screen pushes once and then rests. s_fg_was_fg forces a blit the frame the app regains the
// screen from an overlay/launcher (the canvas may match a stale pre-overlay frame). One owner of the rule.
static uint32_t s_fg_last_hash = 0;
static bool     s_fg_was_fg    = false;
// Was the foreground app's LAST frame drawn DIRECT (no canvas)? Then the panel no longer matches the last
// buffered push, so the next buffered frame must blit in full (the band hashes would skip "unchanged"
// bands that direct draws have since overwritten -> stale rows), and a direct frame after a buffered one
// bumps s_repaint_gen so incremental direct painters re-sync with one full paint.
static bool     s_fg_direct_last = false;
static uint32_t fg_canvas_hash(M5Canvas *cv)
{
    const uint8_t *b = (const uint8_t *)cv->getBuffer();
    if (!b) return 0;
    size_t n = (size_t)cv->width() * cv->height();          // shared canvas is 8bpp -> 1 byte/px, rows word-aligned
    const uint32_t *w = (const uint32_t *)b;
    uint32_t h = 2166136261u;                               // FNV-1a over 32-bit words (≈8 k iters for 240x135)
    for (size_t i = 0; i < n / 4; i++) { h ^= w[i]; h *= 16777619u; }
    for (size_t i = (n / 4) * 4; i < n; i++) { h ^= b[i]; h *= 16777619u; }
    return h;
}

// ANTI-FLICKER (technique 1, refined): the ST7789 has no vsync, so a full-frame blit during animation
// (recorder waveform @20 Hz, launcher smooth-scroll) shimmers/tears the WHOLE screen even where nothing
// changed (the big timer, the title, static rows). Push only the horizontal BANDS whose pixels actually
// changed since the last frame: the unchanged regions are never re-sent, so they can't tear. Same
// 8bpp/no-PSRAM canvas — just a smarter blit. `force` repushes everything (app just regained the screen,
// or a stale-panel frame the per-band hash can't see). Returns true if any band was pushed.
#define BLIT_BANDS 9                              // 135 rows / 9 = 15-px bands (whole-row word hashing is cheap)
static uint32_t s_band_hash[BLIT_BANDS];
static bool blit_dirty_bands(M5Canvas *cv, int clip_bottom, bool force)
{
    const uint8_t *base = (const uint8_t *)cv->getBuffer();
    if (!base) return false;
    const int wpx = cv->width(), hpx = cv->height();
    const int band = (hpx + BLIT_BANDS - 1) / BLIT_BANDS;

    // Pass 1: hash every band, mark the dirty ones. Detection is separated from pushing so the
    // pushes can be MERGED — see below.
    bool dirty[BLIT_BANDS] = {};
    int  ytop[BLIT_BANDS], ybot[BLIT_BANDS];
    int  nb = 0;
    for (int bi = 0; bi < BLIT_BANDS; bi++) {
        int y0 = bi * band, y1 = y0 + band;
        if (y1 > hpx) y1 = hpx;
        if (y0 >= y1 || y0 >= clip_bottom) break;
        int yb = (y1 < clip_bottom) ? y1 : clip_bottom;          // don't hash/push past the hint bar
        uint32_t h = 2166136261u;                                // FNV-1a over this band's rows
        const uint32_t *w = (const uint32_t *)(base + (size_t)y0 * wpx);
        for (size_t i = 0; i < (size_t)wpx * (yb - y0) / 4; i++) { h ^= w[i]; h *= 16777619u; }
        if (!h) h = 1;
        dirty[bi] = force || h != s_band_hash[bi];
        s_band_hash[bi] = h;
        ytop[bi] = y0; ybot[bi] = yb; nb = bi + 1;
    }

    // Pass 2: push CONTIGUOUS dirty runs, all inside ONE SPI transaction. The old loop issued each
    // band as its own separately-arbitrated transaction (CS toggle + address-window setup + gap),
    // so a frame's update reached the panel as up to nine bursts spread over many milliseconds. The
    // ST7789 has no vsync: its own refresh repeatedly scanned a HALF-updated frame in those gaps,
    // which the eye reads as shimmer/flicker on anything that repaints continuously (the IMU
    // instruments, the mic analyzer) — games mask it because the whole scene moves. One transaction
    // + merged runs makes the panel-visible update window as short as this bus can make it.
    bool pushed = false;
    d.startWrite();
    for (int bi = 0; bi < nb; ) {
        if (!dirty[bi]) { bi++; continue; }
        int be = bi;
        while (be + 1 < nb && dirty[be + 1]) be++;               // extend the run over adjacent dirty bands
        d.setClipRect(0, ytop[bi], wpx, ybot[be] - ytop[bi]);    // clip restricts the push to the run's rows
        cv->pushSprite(0, 0);
        pushed = true;
        bi = be + 1;
    }
    d.clearClipRect();
    d.endWrite();
    return pushed;
}

static int find_app(const char *id) { for (int i = 0; i < s_app_count; i++) if (!strcmp(s_apps[i].id, id)) return i; return -1; }

// "Open this app in your browser" placeholder for apps with no native screen yet.
static void stub_draw(void)
{
    int top_y = nucleo_app_content_top();
    d.fillRect(0, top_y, W, nucleo_app_content_height(), BG);
    d.setTextSize(2); d.setTextColor(s_stub ? s_stub->color : C_BLUE, BG);
    d.setCursor(10, top_y + 8); d.print(s_stub ? s_stub->label : "");
    d.setTextSize(1); d.setTextColor(MUTED, BG);
    d.setCursor(10, top_y + 26); d.print(s_stub ? s_stub->desc : "");

    bool sta = !strcmp(nucleo_setup_mode(), "sta") && nucleo_setup_ip()[0];
    char url[48];
    if (sta) snprintf(url, sizeof(url), "%s", nucleo_setup_ip());
    else     snprintf(url, sizeof(url), "192.168.4.1");

    d.setTextColor(DIM, BG); d.setCursor(10, top_y + 48); d.print("Open this IP in your browser:");
    d.setTextSize(2); d.setTextColor(C_GREEN, BG); d.setCursor(10, top_y + 60); d.print(url);
}
static void stub_enter(void) { nucleo_app_set_hint("esc back"); }
static const nucleo_app_def_t STUB = { "stub", "", "System", "", ' ', C_GREY, stub_enter, nullptr, nullptr, stub_draw, nullptr };

// Free ANIMA L1's ~24 KB RAM working set (hot-row cache + directory; centroids stream from SD) when a
// foreground app opens — the assistant lives at the launcher, so while you're in any app that memory
// belongs to the app/audio decoder. The next
// assistant query transparently reloads the index from SD. Guarded (_if_idle): freeing it under the
// native worker's running query is a use-after-free; if busy we just skip the reclaim.
// (extern: no REQUIRES cycle on nucleo_anima.)
extern "C" bool nucleo_anima_l1_unload_if_idle(void);

// Per-app working RAM (nucleo_app_ram_t): allocated right before on_enter, freed right after on_exit, so an
// app that is not open costs nothing. s_app_ram is the table currently held (one app is foreground at a time).
static const nucleo_app_ram_t *s_app_ram = nullptr;
static void app_ram_free(void)
{
    if (!s_app_ram) return;
    for (const nucleo_app_ram_t *r = s_app_ram; r->ptr; r++) { free(*r->ptr); *r->ptr = nullptr; }
    s_app_ram = nullptr;
}
static bool app_ram_alloc(const nucleo_app_def_t *def)
{
    app_ram_free();
    if (!def || !def->ram) return true;
    for (const nucleo_app_ram_t *r = def->ram; r->ptr; r++) {
        *r->ptr = calloc(1, r->bytes);
        if (!*r->ptr) {
            ESP_LOGW("applaunch", "'%s' needs %u B, largest=%u: not opened", def->id ? def->id : "?", r->bytes,
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));
            for (const nucleo_app_ram_t *q = def->ram; q < r; q++) { free(*q->ptr); *q->ptr = nullptr; }
            return false;
        }
    }
    s_app_ram = def->ram;
    return true;
}

// The launcher's companion on the Cardputer's own panel while its home lives on the external one.
static void companion_cb(void *g) { launcher_render_companion((lgfx::LovyanGFX *)g); }
// Two-screen apps: their compact frame (composited in the shared canvas) goes to the Cardputer's panel.
static M5Canvas *s_compact_cv = nullptr;
// The ADV's canvas is fitted to 130 rows (nucleo_screen_acquire): the Cardputer's last rows lie below it and kept
// whatever was drawn there before (the launcher's companion keys under the screensaver's status). They get the
// colour of the canvas' own bottom row, so the frame reads as one piece. No-op with a full-height canvas.
static void compact_cb(void *g)
{
    if (!s_compact_cv) return;
    lgfx::LovyanGFX *panel = (lgfx::LovyanGFX *)g;
    s_compact_cv->pushSprite(panel, 0, 0);
    const int ch = s_compact_cv->height(), ph = panel->height();
    if (ch > 0 && ch < ph) panel->fillRect(0, ch, panel->width(), ph - ch, (uint16_t)s_compact_cv->readPixel(0, ch - 1));
}
// A direct-draw app (no canvas: it gave the 32 KB back) on two screens: its compact frame is drawn straight on the
// Cardputer's own panel. Without this its on_draw never ran there and the small screen kept the launcher's last frame.
static const nucleo_app_def_t *s_compact_def;
static void compact_direct_cb(void *g)
{
    if (!s_compact_def || !s_compact_def->on_draw) return;
    nucleo_app_set_gfx((lgfx::LovyanGFX *)g);
    s_compact_def->on_draw();
    nucleo_app_set_gfx(nullptr);
}

extern "C" void nucleo_native_trace(const char *id, const char *step);   // native_apps.cpp: maintainer breadcrumbs
static void open_app_def(const nucleo_app_def_t *def)
{
    nucleo_native_trace(def ? def->id : "?", "open");
    if (!def || !def->on_draw_large) nucleo_surface_set_large(false);   // compact apps: back to 240x135 before on_enter draws
    nucleo_touch_clear(); nucleo_touch_commit();   // the previous screen's touch targets end here
    // DIAG breadcrumbs (WARN -> visible in /api/logs): bracket on_enter with heap stats so a hang/OOM
    // during an app's entry (e.g. the 2nd launch-from-ANIMA freeze) shows up as an "enter" with no
    // matching "done" in the live log. Cheap; one line each side.
    ESP_LOGW("applaunch", "enter '%s' free=%u largest=%u", def && def->id ? def->id : "?",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DEFAULT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));
    nucleo_anima_l1_unload_if_idle();
    // Declarative exclusive mode: heavy apps that need dedicated RAM for their whole foreground life
    // (e.g. SSH) just set exclusive_flags; the framework suspends the requested subsystems here and
    // restores them in close_app(). Apps that want reclaim only during a heavy action keep flags=0 and
    // call nucleo_exclusive_enter/exit themselves (e.g. Video play, the Recorder's background AI worker
    // which OUTLIVES the app on purpose) — the framework must NOT tear those down, so we only restore
    // what WE entered, tracked by s_app_excl.
    // App-to-app launch() bypasses close_app, so first restore any exclusive WE hold for the outgoing
    // app — never strand suspended services on a direct switch.
    if (s_app_excl) { s_app_excl = false; nucleo_exclusive_exit(); }
    if (def && def->exclusive_flags) {
        uint32_t xf = def->exclusive_flags;
        // NX_WIFI paired with NX_SOLO is a BOOT-TIME decision: main.c simply never starts the radio for
        // that boot. Feeding it to the runtime path as well would esp_wifi_stop() a radio that was never
        // initialised and, worse, esp_wifi_start() + re-join it on exit — allocating ~48 KB and
        // re-fragmenting the heap inside the very session the Solo reboot was meant to keep clean. That
        // in-place restore is the path that previously broke audio + SD on the ADV. Strip it here; a
        // non-Solo app asking for NX_WIFI still gets the runtime behaviour unchanged.
        if ((xf & NX_SOLO) && (xf & NX_WIFI)) xf &= ~NX_WIFI;
        // Inside the Solo boot itself there is nothing to suspend: main.c never started the services (no
        // httpd, no mDNS, no voice; with NX_WIFI not even the network stack). Entering exclusive mode here made
        // the exit RESTORE them — start them from scratch — and httpd_start() on a network stack that was never
        // initialised aborts (the crash on leaving the Video app of the media-center boot).
        if (s_solo_active) xf = 0;
        bool was_active = nucleo_exclusive_active();   // a background worker (Recorder AI) may already hold it
        if (xf) {
            nucleo_exclusive_enter(xf, NULL);          // idempotent: adds nothing if already active
            s_app_excl = !was_active;                  // own the restore ONLY if WE activated it (no false latch)
        }
    }
    // The app's working RAM, after exclusive mode freed what it frees. No RAM -> the app does not open (no
    // on_enter, no on_exit): back to the launcher with a clear message, never a half-initialised app.
    if (!app_ram_alloc(def)) {
        if (s_app_excl) { s_app_excl = false; nucleo_exclusive_exit(); }
        const char *lines[] = { TR5("Non c'e' abbastanza RAM per aprire questa app.", "Not enough RAM to open this app.",
                                    "No hay RAM suficiente para abrir esta app.", "Pas assez de RAM pour ouvrir cette app.",
                                    "Nicht genug RAM fuer diese App."),
                                TR5("Chiudi altre attivita' e riprova.", "Close other activities and retry.",
                                    "Cierra otras tareas y reintenta.", "Fermez d'autres activites et reessayez.",
                                    "Andere Aktivitaeten beenden und erneut versuchen.") };
        nucleo_ui_message(TR5("RAM insufficiente", "Not enough RAM", "RAM insuficiente", "RAM insuffisante", "RAM knapp"), lines, 2);
        if (s_solo_active) esp_restart();       // Solo has no launcher to return to: back to the full OS
        s_active = -1; s_stub = nullptr; s_dirty = true; s_chrome_dirty = true;
        return;
    }
    s_app_tab = nullptr;                        // each app starts without a TAB claim; on_enter may set one
    s_app_typing = nullptr;
    s_app_back = nullptr; s_app_direct = false; s_app_fullscreen = false; s_app_keep_awake = false; // ...nor a Back claim / direct-draw / fullscreen pin; on_enter may set them
    s_app_ptt = nullptr;                        // ...nor a GO-hold (PTT) claim; the recorder sets it on_enter
    s_app_poll = nullptr;                       // ...nor a per-loop data poll; a live app (mic spectrum) sets it on_enter
    launcher_render_reset_hint_colors();        // default dark footer; on_enter may override (e.g. Torch)
    d.fillRect(0, 0, W, H - HINT, BG);
    nucleo_native_trace(def->id, "on_enter");
    if (def->on_enter) def->on_enter();
    nucleo_native_trace(def->id, "on_enter done");
    ESP_LOGW("applaunch", "enter '%s' DONE free=%u", def && def->id ? def->id : "?",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DEFAULT));
    // Universal anti-flicker guarantee. Any app that draws BUFFERED (s_app_direct still false after on_enter)
    // MUST have the shared 32 KB canvas, or the run loop falls back to DIRECT draw and a full-frame/animated
    // repaint (tanks/pong/pinball/constellations/brawler... the whole-screen games) flickers. A preceding
    // media/voice app may have released the canvas, and the fragmented heap returns it only after the
    // subsystems exclusive_enter just suspended coalesce — so retry briefly (≤150 ms), exactly like close_app().
    // This is the single owner of the invariant: individual apps no longer need their own acquire, and it also
    // covers the app->app path (launch_by_id, e.g. ANIMA "apri tanks") which bypasses close_app's re-acquire.
    // Direct-draw apps (ANIMA/radio/video/SSH/recorder) opt OUT by setting s_app_direct in on_enter — they
    // released the RAM on purpose, so we must not fight them for it.
    if (!s_app_direct) for (int i = 0; i < 6 && !nucleo_screen_acquire(); i++) vTaskDelay(pdMS_TO_TICKS(25));
    s_dirty = true; s_hint_dirty = true;        // paint the footer once on entry
    s_fg_was_fg = false;                        // force the first frame's blit (don't trust a stale hash)
}
// A game flagged NX_SOLO wants a FRESH unfragmented heap: reboot into Solo with it as the target instead of
// opening it inline on the running (fragmented) heap (the OOM-32KB-canvas / Task-WDT case). Skipped when
// ALREADY in Solo — the Solo boot's own open of the target must run for real, not reboot again (else loop).
static bool maybe_solo_launch(int idx)
{
    // ANIMA runs on its own Solo profile (a 26 KB task, the radio up): opened from ANOTHER app's Solo boot (the Voice app
    // listening for a word) it would run on that boot's 8 KB task with no radio, so reboot into ITS Solo instead.
    if (idx >= 0 && s_solo_active && s_solo_app == SOLO_APPID && !strcmp(s_apps[idx].id, "anima")) {
        launcher_capture_return();
        nucleo_anima_solo_request();                       // never returns
        return true;
    }
    // Any other app opened from the Voice Solo boot (a bound word heard after GO was held in the launcher, issue #20):
    // that boot has no radio and no httpd, and the word is matched on the voice task, so an inline open ran the app
    // there, on that heap and without Wi-Fi (Weather crashed back to the launcher). Stage it in the RTC launch slot
    // and reboot into the full OS, whose run loop opens it like a launcher tap — an NX_SOLO app then still gets its
    // own Solo boot with its Wi-Fi/BLE flags. The slot holds 15 characters; a longer id keeps the inline open.
    if (idx >= 0 && s_solo_active && s_solo_app == SOLO_APPID && !strcmp(s_solo_id, "voice")
        && strcmp(s_apps[idx].id, "voice") && strlen(s_apps[idx].id) < 16) {
        nucleo_anima_stage_launch(s_apps[idx].id);
        nucleo_native_trace(s_apps[idx].id, "voice solo -> full OS");
        wait_recorder_idle_then_restart();                 // never returns
        return true;
    }
    if (s_solo_active || idx < 0) return false;
    // A store app opens inline, except a NATIVE game: it gets the same fresh-heap Solo boot as a built-in one
    // (main.c syncs the store apps in that boot so launch_id finds it; the id must fit the RTC slot).
    if (is_dynamic(idx) && (!nucleo_store_app_is_native(s_apps[idx].id) || strlen(s_apps[idx].id) >= sizeof s_solo_id))
        return false;
    const nucleo_app_def_t *a = &s_apps[idx];
    // Remote Control boots a DEDICATED server-Solo profile: httpd + auth stay up, but the offline brain,
    // voice, TTS, IR, recorder and calendar service never come up — the web OS gets a fresh, unfragmented
    // heap (fixes the reboot when the first, heaviest shell load hit the fragmented full-OS heap). This is
    // distinct from the generic game Solo below, which skips httpd entirely. The ONE exception is an
    // OTA-driven launch (s_force_listen): it must open INLINE so the in-flight image POST is never reset
    // by a warm reboot — the proven inline posture (remote_enter frees canvas + L1) still lets it through.
    if (!strcmp(a->id, "remote")) {
        if (s_force_listen) return false;                // OTA in progress: keep the inline listening posture
        if (boot_was_crash_reset() && s_prev_server_solo) return false;   // suppress ONLY if server-Solo ITSELF
                                                         // crashed last boot (avoid its reboot loop); a full-OS
                                                         // crash must NOT strand a manual tap in the heavy inline posture
        launcher_capture_return();                       // remember where the cursor was — restore it on the way back
        nucleo_app_solo_request(SOLO_REMOTE);            // never returns (warm reboot into server Solo)
        return true;
    }
    // Every GAME launches in Solo (fresh, unfragmented heap) — the user wants games to behave like ANIMA/
    // Recorder: reboot in, full heap, Esc reboots back to the OS. The 32KB canvas + game buffers couldn't be
    // carved inline on the fragmented running heap (OOM / Task-WDT). Category covers all games at once (and
    // future ones); the explicit NX_SOLO flag lets a non-game opt in too.
    bool wants_solo = (a->exclusive_flags & NX_SOLO) || (a->category && !strcmp(a->category, "Games"));
    if (!wants_solo) return false;
    // A BLE app (Sentinel / the BLE suite) reboots into a Solo session with Bluetooth
    // kept for that one boot, so it opens seamlessly instead of the old "enable BT +
    // reboot + reopen" dance. Transient — the RAM-saving default returns on exit.
    if (a->exclusive_flags & NX_BLE) nucleo_ble_keep_next_boot();   // keep Bluetooth for the Solo session
    // NX_WIFI alongside NX_SOLO = "this app needs the contiguous heap more than it needs the radio".
    // Wi-Fi costs ~48 KB and halves the largest free block, which defeats the point of the Solo reboot.
    if (a->exclusive_flags & NX_WIFI) nucleo_app_wifi_skip_next_boot();
    // Carry a pending "open with" path (e.g. Files -> a .nfv for the Video player) across the warm reboot;
    // s_open_file is plain RAM and would be lost. Empty for a normal menu launch -> self-clears, no stale file.
    snprintf(s_solo_open_file, sizeof s_solo_open_file, "%s", s_open_file);
    launcher_capture_return();            // remember the launch frame (Home/category + search + row) for the return boot
    nucleo_native_trace(a->id, "solo reboot");
    nucleo_app_solo_request_id(a->id);   // never returns (warm reboot into Solo)
    return true;
}
// GO held in the launcher on a heap that cannot host the recognizer: reboot into the Voice app's Solo boot (a fresh
// heap, no radio: ~40 KB contiguous) with the one-shot "listen by yourself" mark. Called when GO is RELEASED, never
// while it is held: GPIO0 is the chip's boot-mode strapping pin and must be high when the reset happens.
static void solo_listen_launch(void)
{
    nucleo_app_wifi_skip_next_boot();       // the radio would halve the block the recognizer needs
    s_solo_listen = SOLO_LISTEN_MAGIC;
    launcher_capture_return();               // the return boot restores the launcher where it was
    nucleo_native_trace("voice", "solo listen reboot");
    nucleo_app_solo_request_id("voice");     // never returns
}
extern "C" void nucleo_settings_search_preset(const char *q);   // app_wifi.cpp
extern "C" void nucleo_settings_onboard(void);                  // app_wifi.cpp: next open = first-boot network step
extern "C" bool nucleo_setup_onboarding(void);                  // nucleo_setup.c
static void (*s_g0_app_ptt)(bool) = nullptr;   // the app PTT handler latched for the current GO hold
static void launch_by_id(const char *id);
static void launch(const MenuNode *app)
{
    if (!strcmp(app->id, LAUNCHER_SETTINGS_SEARCH_ID)) {           // Spotlight "N settings": open Settings on that search
        nucleo_settings_search_preset(launcher_filter());
        launch_by_id("wifi");
        return;
    }
    int idx = find_app(app->id);
    if (idx >= 0) launcher_note_launch(app->id);         // Recent tile (before a Solo reboot, so it sticks)
    if (maybe_solo_launch(idx)) return;
    if (idx >= 0 && is_dynamic(idx)) nucleo_store_app_prepare(&s_apps[idx]);   // a native app: load its module now
    if (idx >= 0) { s_active = idx; s_stub = nullptr; open_app_def(&s_apps[idx]); }
    else          { s_active = -2; s_stub = app;     open_app_def(&STUB); }
}
static void launch_by_id(const char *id)
{
    int idx = find_app(id);
    if (idx < 0) return;
    launcher_note_launch(id);
    if (maybe_solo_launch(idx)) return;
    // App-to-app switch (Files "open with", ANIMA "apri musica"): give the OUTGOING app its on_exit
    // so it frees its buffers (e.g. Files' ~6 KB listing, ANIMA's worker) BEFORE the incoming app
    // allocates — more RAM for the viewer, and no leaked buffer. (close_app covers the app->launcher
    // path; this is the missing app->app path.) Guarded to a real app: not the launcher (-1) or stub (-2).
    if (s_active >= 0 && s_apps[s_active].on_exit) s_apps[s_active].on_exit();
    app_ram_free();                                       // ...and its working RAM, before the incoming app's
    s_active = -1;                                        // nothing in the foreground while a module may be swapped
    // Every hook the outgoing app set dies with it HERE, not only if the incoming one opens: loading a native
    // app may unmap the outgoing one's code, and a hook left behind would jump into it.
    s_app_tab = nullptr; s_app_back = nullptr; s_app_typing = nullptr; s_app_poll = nullptr; s_app_ptt = nullptr; s_g0_app_ptt = nullptr;
    if (is_dynamic(idx)) nucleo_store_app_prepare(&s_apps[idx]);   // a native app: load its module now
    s_active = idx; s_stub = nullptr;
    open_app_def(&s_apps[idx]);
}

// Public: open a registered native app by id (used by the ANIMA shell to act on a
// LAUNCH intent like "apri musica"). Returns false if no app with that id exists, so
// the caller can tell the user it isn't available on the device.
bool nucleo_app_launch_id(const char *id)
{
    if (!id || !id[0] || find_app(id) < 0) return false;
    launch_by_id(id);
    return true;
}

// ANIMA returns WEB registry ids (app-aliases.json); the native launcher uses short ids. Single source
// for the ANIMA app AND the voice path so "apri musica" -> "music" opens the right app. Web-only apps
// (paint/spreadsheet/...) have no native id: they pass through and nucleo_app_launch_id() then returns
// false (the caller shows "only in the web app" / "not on the device").
const char *nucleo_app_native_id(const char *anima_id)
{
    if (!anima_id) return anima_id;
    static const struct { const char *web, *nat; } M[] = {
        {"photo-viewer","photos"}, {"media-player","music"}, {"video-player","video"},
        {"file-commander","files"}, {"calculator","calc"},  {"system-monitor","sysmon"},
        {"ir-remote","ir"},         {"notepad","notepad"},   {"clock","clock"},   // web "ir-remote" -> native IR app "ir" (NOT the Web Client "remote" app, which now warm-reboots into server Solo)
        {"calendar","calendar"},    {"recorder","recorder"}, {"radio","radio"},
    };
    for (int i = 0; i < (int)(sizeof(M) / sizeof(M[0])); i++)
        if (!strcmp(M[i].web, anima_id)) return M[i].nat;
    return anima_id;   // already a native id (torch/usb/...) or unknown
}

// ---- "open with" file handoff ------------------------------------------------------------
// Files passes the EXACT file it wants opened; the target viewer (Notes/Music/Photos) reads it
// once in its on_enter via nucleo_app_take_open_file() and opens THAT file instead of its own
// default folder. One small static buffer, consumed once (cleared on read) so it never leaks into
// the next launch. (Declared up top so maybe_solo_launch can stash it into RTC before a Solo reboot.)
const char *nucleo_app_take_open_file(void)
{
    if (!s_open_file[0]) return nullptr;
    static char p[256]; snprintf(p, sizeof p, "%s", s_open_file); s_open_file[0] = 0;
    return p;
}

// Open the app associated with a file's extension (file manager "open-with"). The exact path is
// stashed for the viewer's on_enter (nucleo_app_take_open_file), so an .mp3 from ANY folder
// actually plays and a .txt opens in Notes — not just the app's default directory.
bool nucleo_app_launch_file(const char *path)
{
    if (!path) return false;
    const char *ext = strrchr(path, '.');
    const char *id = nullptr;
    if (ext) {
        if (!strcasecmp(ext, ".jpg") || !strcasecmp(ext, ".jpeg") || !strcasecmp(ext, ".png") ||
            !strcasecmp(ext, ".bmp") || !strcasecmp(ext, ".gif")) id = "photos";
        else if (!strcasecmp(ext, ".mp3") || !strcasecmp(ext, ".wav")) id = "music";
        else if (!strcasecmp(ext, ".nfv")) id = "video";       // native clip format only (others: web app)
        else if (!strcasecmp(ext, ".txt") || !strcasecmp(ext, ".md") || !strcasecmp(ext, ".json") ||
                 !strcasecmp(ext, ".log") || !strcasecmp(ext, ".csv") || !strcasecmp(ext, ".ini")) id = "notepad";
    }
    char emu[32];                                             // a cartridge: its emulator (in its Solo boot)
    if (!id && gamefront_emulator_for(path, emu, sizeof emu)) { id = emu; gamefront_library_played(path); }
    if (!id) return false;                                    // no native viewer for this type
    snprintf(s_open_file, sizeof s_open_file, "%s", path);     // hand the exact file to the viewer's on_enter
    launch_by_id(id);
    return true;
}

static const nucleo_app_def_t *active_def()
{
    if (s_active == -2) return &STUB;
    if (s_active >= 0)  return &s_apps[s_active];
    return nullptr;
}
static void close_app(void)
{
    nucleo_touch_clear(); nucleo_touch_commit();   // back to the launcher: no app targets
    launcher_render_companion_invalidate();      // two screens: the launcher's companion comes back on the next tick
    const nucleo_app_def_t *def = active_def();
    // ANIMA Solo: there is no launcher to return to — let the app save its state (anima's leave() writes
    // the chat), then reboot into the full OS. esp_restart() runs the registered storage-sync shutdown
    // hook (FAT flush), and the cold path on the next boot brings the normal OS back up.
    if (s_solo_active) {
        // Solo non-game apps (ANIMA, Voice Recorder) reboot on exit with httpd down, so grab their last
        // frame off the panel here into /data/Screenshots. Games are NOT captured on exit — that would
        // grab the exit/menu screen; their carousel cover is refreshed from live play in the run loop.
        if (def && def->id && def->id[0] && !(def->category && !strcmp(def->category, "Games")))
            gameshots_save_panel(def->id);
        if (def && def->on_exit) def->on_exit();
        esp_restart();   // NEVER returns
    }
    // Covers are captured ONLY on explicit request in-game ('C' / Ctrl+P), never automatically on exit.
    if (def && def->on_exit) def->on_exit();
    app_ram_free();                             // the app's working RAM goes back to the system
    // Restore ONLY exclusive we entered declaratively for this app (back/crash/early exit all land here).
    // We deliberately do NOT touch exclusive entered imperatively by an app or a background worker (the
    // Recorder's AI task self-restores when it finishes) — tearing it down here would restart httpd/voice
    // while that worker is still mid-TLS. Runs before the canvas re-acquire: network back first, canvas after.
    if (s_app_excl) { s_app_excl = false; nucleo_exclusive_exit(); }
    // An audio app may have freed the shared canvas for its decoder. The decoder frees on stop but
    // the Wi-Fi RX buffers that grew during streaming take a beat to coalesce, so a single acquire
    // here often still fails and the launcher would render direct (flickery scroll). Retry briefly
    // (≤150 ms) so the common exit-to-launcher path comes back buffered at once; the timed self-heal
    // in nucleo_screen() covers the slower cases.
    for (int i = 0; i < 6 && !nucleo_screen_acquire(); i++) vTaskDelay(pdMS_TO_TICKS(25));
    s_app_tab = nullptr;                        // app gone -> TAB returns to the Control Center
    s_app_back = nullptr; s_app_typing = nullptr; s_app_direct = false; // ...Back returns to close, drawing back to buffered
    if (s_app_fullscreen) { s_app_fullscreen = false; s_hint_dirty = true; } // restore the footer on app close
    s_app_keep_awake = false;
    nucleo_touch_raw(false);                    // ...the panel's touch back to targets and gestures
    nucleo_tcp_close_all();                     // ...and no connection outlives the app that opened it
    nucleo_mic_close_all();                     // ...nor its microphone (the speaker is free again)
    s_app_ptt = nullptr;                        // ...GO-hold returns to the voice recognizer
    s_app_poll = nullptr;                       // ...no live app polling once back at the launcher
    launcher_render_reset_hint_colors();        // restore the default dark footer for the launcher
    s_active = -1; s_stub = nullptr; s_dirty = true; s_chrome_dirty = true;
    // A game launched FROM GameFront returns to it, not to the home carousel — the front-end keeps
    // its selection so you land back on the game you just played.
    if (s_menu_dirty) {                           // the store changed what is installed: the tree follows
        s_menu_dirty = false;
        launcher_build_menu();
        launcher_reset();
    }
    if (s_gf_return) { s_gf_return = false; gamefront_open(); s_gamefront = true; }
}
void nucleo_app_exit(void) { close_app(); }
extern "C" void nucleo_anima_stage_launch(const char *id);   // app_anima.cpp: the RTC slot of "Enter = open <app>"
void nucleo_app_exit_to(const char *id) { if (id && id[0]) nucleo_anima_stage_launch(id); close_app(); }
const char *nucleo_app_active_id(void) { return s_active >= 0 ? s_apps[s_active].id : nullptr; }

// Global flashlight overlay (G0 quick-tap). Unlike opening the Torch app, this paints a solid light
// panel over WHATEVER is on screen and, when dismissed, restores it exactly — your place in any app,
// the launcher, or the Control Center is never disturbed. On a Cardputer the LCD is the only light
// emitter, so "max light" = every subpixel on at 100% backlight. Colour + level are the Torch app's
// (white / 100% until you pick otherwise there): a dim red set for the night stays a dim red here.
extern "C" void nucleo_torch_overlay_style(unsigned short *col, int *pct);   // app_torch.cpp
static unsigned short s_torch_col = 0xFFFF;
static void torch_off(void)
{
    if (!s_torch) return;
    ESP_LOGW("torch", "off");
    s_torch = false;
    nucleo_app_set_brightness(s_torch_prev_bright);                       // give the user's level back
    d.fillScreen(BG);                                                    // wipe white before the layer below repaints
    s_dirty = true; s_chrome_dirty = true; s_hint_dirty = true;          // force whatever was underneath back on screen
}
static void torch_on(void)
{
    s_torch_prev_bright = nucleo_app_brightness();                        // remember to restore on dismiss
    int pct = 100;
    nucleo_torch_overlay_style(&s_torch_col, &pct);
    ESP_LOGW("torch", "on (bright %d -> %d)", s_torch_prev_bright, pct);
    s_torch = true;
    nucleo_app_set_brightness(pct);
    s_dirty = true;                                                      // the run loop paints the white overlay
}
static void toggle_torch(void) { if (s_torch) torch_off(); else torch_on(); }

// ---- helpers apps draw with --------------------------------------------------
// Idempotent: only dirty the footer when the text actually changes. Apps call this every draw()
// (often every animation frame); the run loop repaints the hint bar DIRECT to the panel whenever
// s_hint_dirty, so an unconditional dirty made the footer re-blit ~10-50x/s during any animation
// (exactly the "footer flickers" the run-loop comment warns about). Real chrome changes (theme,
// fullscreen exit, control center) set s_hint_dirty on their own paths, so guarding here is safe.
void nucleo_app_set_hint(const char *h) {
    const char *n = h ? h : "";
    if (strcmp(launcher_render_hint(), n) != 0) { launcher_render_set_hint(n); s_hint_dirty = true; }
}
void nucleo_app_set_hint_colors(unsigned short bg, unsigned short fg) { launcher_render_set_hint_colors(bg, fg); s_hint_dirty = true; }
void nucleo_app_set_tab_handler(void (*fn)(void)) { s_app_tab = fn; }
void nucleo_app_set_back_handler(bool (*fn)(int key)) { s_app_back = fn; }
void nucleo_app_set_ptt_handler(void (*fn)(bool on)) { s_app_ptt = fn; }
void nucleo_app_set_poll_handler(bool (*fn)(void)) { s_app_poll = fn; }
void nucleo_app_set_typing_handler(bool (*fn)(void)) { s_app_typing = fn; }
void nucleo_app_set_direct_draw(bool on)
{
    s_app_direct = on;
    // A direct-draw app does NOT composite through the shared 32 KB back-buffer, so while it is
    // foreground the launcher's menu canvas is dead weight: free it and hand those 32 KB to the app
    // (SSH terminal, the recorder's capture, photo view...). Re-acquire when the app goes back to
    // buffered drawing. Idempotent — release()/acquire() no-op if already in that state.
    if (on) nucleo_screen_release();
    else    nucleo_screen_acquire();
}
int  nucleo_app_content_top(void)    { return 0; }
int  nucleo_app_content_height(void) { return (nucleo_surface_large() && !nucleo_app_is_buffered()) ? (int)d.height() : s_app_fullscreen ? H : (H - HINT); }   // large: no footer there
void nucleo_app_set_keep_awake(bool on) { s_app_keep_awake = on; }
void nucleo_app_set_fullscreen(bool on)
{
    if (s_app_fullscreen == on) return;
    s_app_fullscreen = on;
    s_dirty = true;                  // recomposite at the new height
    if (!on) s_hint_dirty = true;    // leaving fullscreen -> repaint the footer over the reclaimed rows
    // A fitted (shorter-than-panel) canvas cannot reach the last few rows a fullscreen app claims
    // (see nucleo_screen_acquire): blank them once here so they never show stale pixels. No-op with
    // a full-height canvas.
    if (on && !s_app_direct) {
        M5Canvas *cv = nucleo_screen();
        if (cv && cv->height() < H) d.fillRect(0, cv->height(), W, H - cv->height(), 0x0000);
    }
}
void nucleo_app_request_draw(void)   { s_dirty = true; }
// Invalidate the idle-reblit cache so the next composite pushes EVERY band, not just the changed
// ones. Needed whenever the PANEL no longer matches what our canvas hashes say it does — i.e. after
// an app drew direct-to-panel behind the run loop (a blocking playback modal that freed the canvas).
// Without this, bands identical to the pre-modal frame are skipped and the direct-drawn residue
// (a black video frame) stays on screen — the "black film list on exit" bug. See ANTI-FLICKER.md.
static unsigned int s_repaint_gen = 1;   // see nucleo_app_repaint_gen() in the header
unsigned int nucleo_app_repaint_gen(void) { return s_repaint_gen; }
bool nucleo_app_two_screens(void)
{
    return s_active >= 0 && s_apps[s_active].on_draw_large && nucleo_surface_large();
}

void nucleo_app_force_repaint(void)
{
    s_dirty = true; s_chrome_dirty = true; s_hint_dirty = true;
    s_repaint_gen++;                              // incremental direct-draw apps must redraw in full
    s_fg_was_fg = false;                          // makes the next blit force=true (see the run loop)
    s_fg_last_hash = 0;                           // whole-canvas gate can't short-circuit either
    for (int i = 0; i < BLIT_BANDS; i++) s_band_hash[i] = 0;   // no band can hash-match a stale frame
}

// Audio apps (radio, music) call this before starting playback: free the 32 KB shared canvas so
// the Helix MP3 decoder can grab the contiguous block it needs (else MP3InitDecoder fails OOM and
// playback is silent on this PSRAM-less chip). The launcher re-acquires the canvas lazily on
// return. NOTE: video does NOT call this — it BORROWS the canvas as its frame buffer instead.
void nucleo_app_release_buffers(void) { nucleo_screen_release(); }

// ---- launcher input ----------------------------------------------------------
// Keyboard-first carousel: the apps are a single horizontal rail, so all four arrows step the focus
// by one — Left/Up = previous, Right/Down = next (both wrap). Enter opens; backtick (Esc) goes back /
// clears the filter; any printable character type-to-filters (digits included — no numeric quick-select).
// Open the Games gallery (gamefront.cpp: systems, then titles) instead of descending into the plain Games
// category. It's a launcher state, so s_active stays -1 the whole time.
static void open_gamefront(void)
{
    gamefront_open();
    s_gamefront = true;
    d.fillScreen(BG);
    s_dirty = true; s_chrome_dirty = true; s_hint_dirty = true;
}

// Enter the focused launcher row: Games opens the dedicated front-end, a category descends, an app opens.
static void launcher_open_focused(void)
{
    const MenuNode *f = launcher_focused();
    if (f && f->kind == N_MENU && !strcmp(f->id, "Games")) { open_gamefront(); return; }
    const MenuNode *a = launcher_enter(); if (a) launch(a);
}

static void handle_launcher(int k, char ch)
{
    int s = launcher_sel();
    int cols = launcher_render_large_cols();     // >0 on the external panel: a 2-D grid, not the 1-D rail
    if (k == NK_CHAR && (ch == NUCLEO_TOUCH_VIEW_BACK || ch == NUCLEO_TOUCH_VIEW_FWD)) {   // a drag on the grid
        if (launcher_render_grid_view(ch == NUCLEO_TOUCH_VIEW_FWD ? 1 : -1)) s_dirty = true;
        return;
    }
    if (cols > 1) {                              // the panel's quick menu: it takes every key while it is open
        const int q = launcher_qm_key(k, ch);
        if (q) { if (q == 2) launcher_open_focused(); s_dirty = true; return; }
        int px, py, i = -1;
        if (nucleo_touch_is_hold(k, ch) && nucleo_touch_last(&px, &py)) i = launcher_render_grid_item_at(px, py);   // a long press
        else if (k == NK_CHAR && ch == '*') i = s;                                                                  // or '*'
        if (i >= 0 && i < launcher_visible_count()) { launcher_set_sel(i); launcher_qm_open(i); s_dirty = true; return; }
        if (nucleo_touch_is_hold(k, ch)) return;
    }
    if (nucleo_touch_is_row(k, ch)) {            // the panel: a tapped tile opens straight away
        int i = launcher_render_grid_first() + (ch - NUCLEO_TOUCH_ROW);
        if (i >= 0 && i < launcher_visible_count()) { launcher_set_sel(i); launcher_open_focused(); }
        s_dirty = true; return;
    }
    if (cols > 1) {                              // grid: left/right step one (wrapping through the rows), up/down a row
        int n = launcher_visible_count();
        const int rows = (n + cols - 1) / cols, row = s / cols, col = s % cols;
        if      (k == NK_LEFT)  launcher_set_sel(s - 1);
        else if (k == NK_RIGHT) launcher_set_sel(s + 1);
        else if (k == NK_UP) {                   // the top row wraps to the bottom of the same column (or the last tile)
            if (row > 0) launcher_set_sel(s - cols);
            else if (rows > 1) { const int t = (rows - 1) * cols + col; launcher_set_sel(t < n ? t : n - 1); }
        }
        else if (k == NK_DOWN) {                 // a shorter last row: from a column with nothing below, its last tile;
            if (s + cols < n) launcher_set_sel(s + cols);                     // the bottom row wraps to the top
            else if (row < rows - 1) launcher_set_sel(n - 1);
            else if (rows > 1) launcher_set_sel(col);
        }
        else if (k == NK_ENTER) { launcher_open_focused(); s_dirty = true; return; }   // a category: repaint its tiles now
        else if (k == NK_BACK)  launcher_back();
        else if (k == NK_DEL) {                  // Del erases the search; with nothing typed it steps back, like Esc
            if (launcher_filter()[0]) launcher_filter_backspace(); else launcher_back();
        }
        else if (k == NK_CHAR && ch == '*') { const MenuNode *f = launcher_focused(); if (f && f->kind == N_APP) launcher_toggle_pin(f->id); }
        else if (k == NK_CHAR && ch > ' ') launcher_filter_push(ch);
        s_dirty = true; return;
    }
    if      (k == NK_LEFT  || k == NK_UP)   launcher_set_sel(s - 1);   // previous (wraps to the last)
    else if (k == NK_RIGHT || k == NK_DOWN) launcher_set_sel(s + 1);   // next (wraps to the first)
    else if (k == NK_ENTER) {
        // The Games tile opens the dedicated game front-end; everything else behaves as before.
        const MenuNode *f = launcher_focused();
        if (f && f->kind == N_MENU && !strcmp(f->id, "Games")) { open_gamefront(); return; }
        const MenuNode *a = launcher_enter(); if (a) launch(a);
    }
    else if (k == NK_BACK)  launcher_back();
    else if (k == NK_DEL)   launcher_filter_backspace();
    else if (k == NK_CHAR && ch == '*') {                        // '*' = pin/unpin the focused app on Home
        const MenuNode *f = launcher_focused();
        if (f && f->kind == N_APP) launcher_toggle_pin(f->id);
    }
    else if (k == NK_CHAR && ch > ' ') launcher_filter_push(ch);
    s_dirty = true;
}

// ---- remote handoff: a connected web client takes priority. While remote we suspend ALL
// local input + rendering and free the UI buffers, concentrating CPU+RAM on the server. ----
extern "C" int  nucleo_ws_client_count(void);
extern "C" int  nucleo_ws_shell_count(void);   // web clients that identified as the OS shell (/ws?shell=1) — drives handoff
extern "C" bool nucleo_remote_enabled(void);
extern "C" unsigned int nucleo_event_publish(const char *topic, const char *payload);
// Per-core CPU load from the idle-hook probe in nucleo_httpd (resolved at final link).
extern "C" int  nucleo_cpu_core_count(void);
extern "C" int  nucleo_cpu_load_pct(int core);   // 0..100, or -1 if the core index is out of range
// Connection info for the watch INFO/NETWORK faces (same sources as the native Connection app).
extern "C" const char *nucleo_auth_pin(void);
extern "C" const char *nucleo_setup_ssid(void);
extern "C" bool        nucleo_setup_time_synced(void);
extern "C" int         nucleo_setup_rssi(void);      // dBm (negative), 0 = not associated
extern "C" int         nucleo_setup_channel(void);   // 2.4 GHz channel
#define REMOTE_GRACE_MS 10000            // tolerate this long at 0 shell clients before reclaiming. 4000 was too
                                         // short: on weak Wi-Fi the /ws drops + reconnects (backoff starts 3s),
                                         // and each gap >grace woke the panel — the screen wouldn't STAY off
                                         // while a client was driving. 10s absorbs the reconnect flaps.
static bool s_remote = false;
static int  s_remote_clients = 0;

// OTA handshake (the definitive fix for "OTA only works after I open Remote Control by hand"). The moment
// an OTA request lands, httpd raises s_force_listen; the run loop then LAUNCHES the Remote Control app,
// whose enter frees the 32 KB launcher canvas + the ~24 KB L1 index — the proven server-listening posture.
// Only once that posture is actually live does the loop raise s_listen_ready, and ota_post BLOCKS on it
// before streaming the image in — so the flash never starts RAM-starved. All cross-task state is plain
// volatile bools written by one side (no shared draw, no lock). Cleared when the OTA ends; on success the
// device reboots anyway. nucleo_app_request_remote_listen(false) also drops the ready latch.
// (s_force_listen itself is defined early, up with the Solo statics, so maybe_solo_launch can read it.)
static volatile bool s_listen_ready = false;
static bool          s_listen_owned = false;   // WE auto-launched Remote Control for an OTA -> WE close it after
extern "C" void nucleo_app_request_remote_listen(bool on) { s_force_listen = on; if (!on) s_listen_ready = false; }
extern "C" bool nucleo_app_remote_listen_ready(void) { return s_listen_ready; }

// ---- web focus + idle screen-off ------------------------------------------------------------
// Extra symbols, resolved at final link (main pulls these components in) — same escape hatch
// nucleo_exclusive.c uses, so nucleo_app needs no REQUIRES cycle. nucleo_voice_enable comes from
// the already-included nucleo_voice.h; nucleo_anima_l1_unload is declared above (line ~212).
extern "C" bool      nucleo_anima_teacher_configured(void);   // an online model key is set (Grok/Claude/Groq/OpenAI)
extern "C" void      nucleo_anima_l1_set_external_brain(bool); // force the offline ANIMA brain to stand down
extern "C" void      nucleo_discovery_stop(void);             // stop mDNS advertising (client already connected)
extern "C" esp_err_t nucleo_discovery_resume(void);           // resume mDNS advertising
extern "C" bool      nucleo_webfs_take_heap_request(void);    // webfs: a heavy asset asks to free the 32 KB canvas
extern "C" void      nucleo_webfs_set_handoff_cb(bool (*wanted)(void));   // webfs: hand off BEFORE the shell loads
extern "C" bool      nucleo_webfs_take_handoff(void);         // webfs: a browser got the handoff page -> reboot now

// Asked by the httpd task when a browser navigates to "/": must this boot hand serving to server Solo?
// The SAME conditions as the WebSocket-connect trigger in the app loop (one-shot, never mid-OTA, anti-loop).
static bool web_handoff_wanted(void)
{
    return !s_solo_active && !s_force_listen && !(boot_was_crash_reset() && s_prev_server_solo);
}

static bool s_web_focus = false;            // deep RAM teardown active (online key + signal while a client drives)
static bool s_mdns_off  = false;            // mDNS stopped while the OS shell is connected (s_remote; frees ~10KB, unconditional re: online key / AP-vs-STA)
// s_disp_sleep is declared up with s_disp_off (top of file) so the httpd/esp_timer display paths can read it.
static bool s_voice_dark = false;           // PTT low-power capture: backlight 0 + canvas freed for the voice session
#define SCREEN_OFF_MS  4000                  // idle (no on-device key) before the panel sleeps ("a few seconds")
#define G0_HOLD_MS     350                   // GO held past this = Push-to-Talk; below = a torch tap

// While the OS web shell is connected the device's offline L1 brain stands down — ALWAYS, regardless of
// an online key. On this no-PSRAM chip the L1 cascade can't serve a web client (its ~30 KB worker OOMs),
// so keeping L1 unloaded just hands the web server the contiguous RAM it needs. The web OS does offline
// ANIMA in its OWN browser (WASM), and proposes downloading that brain when it isn't installed — it never
// asks the Cardputer for offline answers. The HTTP server is KEPT up (unlike nucleo_exclusive). Fully
// restored (L1 reloads lazily on the next on-device query) the moment the client leaves.
static void web_focus_enter(void)
{
    if (s_web_focus) return;
    // The stand-down frees the L1 index: only under the spine gate (a cascade may be mid-query on the
    // worker/httpd task). If busy, DON'T latch s_web_focus — web_focus_update() retries next tick.
    if (!nucleo_anima_try_lock()) return;
    s_web_focus = true;
    nucleo_anima_l1_set_external_brain(true);   // offline L1 stands down (never reloads) while the web shell is connected
    nucleo_anima_unlock();
    // Voice stays ENABLED: on-device PTT now streams templates from SD (~7 KB, cheap),
    // and disabling it would break the Voice Manager web app and the voice→web command
    // routing — both need PTT live WHILE a web client is connected.
    // (mDNS is stopped UNCONDITIONALLY for the OS shell client in web_focus_update, not here.)
    nucleo_event_publish("system.focus", "{\"active\":true}");
}
static void web_focus_exit(void)
{
    if (!s_web_focus) return;
    s_web_focus = false;
    // No spine gate needed on the way OUT: external_brain(false) only flips the policy flag back to
    // serving (frees nothing — the index reloads lazily inside the next gated query), so there is no
    // use-after-free to guard and exit_remote can never get stuck behind a long online query.
    nucleo_anima_l1_set_external_brain(false);
    // mDNS resume is handled in web_focus_update when the last client leaves (not tied to the key).
    nucleo_event_publish("system.focus", "{\"active\":false}");
}
// Engage/release from the live predicate. Called on connect and periodically while remote, so adding a
// key mid-session takes effect. rssi()<0 means STA is associated WITH signal (0 in AP mode / unassociated)
// — without upstream Wi-Fi the cloud models are unreachable, so we KEEP the offline brain in that case.
static void web_focus_update(void)
{
    // mDNS off whenever the OS shell is connected (s_remote; it already found us): frees ~10KB UNCONDITIONALLY,
    // independent of an online key or AP-vs-STA. Resumed only when the last client leaves.
    if (s_remote && !s_mdns_off)      { nucleo_discovery_stop();   s_mdns_off = true; }
    else if (!s_remote && s_mdns_off) { nucleo_discovery_resume(); s_mdns_off = false; }
    // L1 stands down WHENEVER the OS web shell is connected — unconditionally, regardless of an online
    // key or Wi-Fi signal. The Cardputer (no-PSRAM) can't run the offline L1 cascade for a web client
    // anyway (the ~30 KB worker OOMs -> 503), so loading it only fragments the heap the web server needs.
    // The web OS uses its IN-BROWSER WASM offline brain instead (and proposes its download when absent);
    // the device's L1 is for the NATIVE on-device app + PTT, restored the moment the client leaves.
    bool eligible = s_remote;
    if (eligible) web_focus_enter(); else web_focus_exit();
}

// ---- Remote smartwatch monitor ----------------------------------------------
// While a web client drives the device, its own apps are suspended — so the panel becomes a
// glanceable, multi-face watch instead of a dead "remote session" card. TAB pages through:
//   CONNECTION (SSID / IP / pairing PIN) · MEMORY (SRAM) · CPU (per-core) · STORAGE (SD).
// Every face is composited into the shared canvas and blitted ONCE (ANTI-FLICKER technique 1),
// and the blit is gated by a per-face value signature so the panel only repaints when a number
// it shows actually changes — a single ~1 ms canvas blit, leaving CPU+RAM for the HTTP task.
enum { FACE_INFO = 0, FACE_RAM, FACE_CPU, FACE_STO, FACE_NET, NFACES };
static int      s_remote_face  = FACE_INFO; // CONNECTION is the default: shows IP+PIN to pair more devices
static bool     s_remote_force = true;      // force a repaint (entry / face switch / value change)
static uint32_t s_remote_sig   = 0;         // last painted value signature

// Tiny trend ring-buffers for the MEMORY/CPU sparklines. 60 bytes each — negligible, and they
// advance once per second on ANY face so a trend is already there when you page to it.
#define SPN 60
static uint8_t s_h_cpu[SPN], s_h_ram[SPN];
static int     s_h_head = 0, s_h_n = 0, s_h_sec = -1;

static unsigned short watch_level_col(int pct) { return pct >= 85 ? C_RED : pct >= 60 ? C_YELLOW : C_GREEN; }
static unsigned short watch_accent(int face) {
    switch (face) {
        case FACE_RAM: return C_GREEN;  case FACE_CPU: return C_PURPLE;
        case FACE_STO: return C_YELLOW; case FACE_NET: return C_PINK;
        default:       return C_BLUE;   // CONNECTION
    }
}
// RSSI (dBm) -> 0..100% bars, the usual Wi-Fi mapping (-90 dBm ≈ 0, -40 dBm ≈ full).
static int watch_rssi_pct(int rssi) { if (!rssi) return 0; int p = 2 * (rssi + 90); return p < 0 ? 0 : p > 100 ? 100 : p; }
// FNV-1a over a C string, for change-detection of the textual INFO face.
static uint32_t watch_shash(const char *s) { uint32_t h = 2166136261u; while (s && *s) h = (h ^ (unsigned char)*s++) * 16777619u; return h; }

template <typename T> static void watch_ring(T *g, int cx, int cy, int rad, int pct, unsigned short col)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    int r0 = rad - 8, r1 = rad;
    g->fillArc(cx, cy, r0, r1, 0, 360, LINE);                         // dim full track (theme role, not a literal)
    if (pct > 0) g->fillArc(cx, cy, r0, r1, 0, 360 * pct / 100, col); // value arc
    char b[6]; snprintf(b, sizeof b, "%d%%", pct);
    g->setTextSize(2); g->setTextColor(col, BG);
    g->setCursor(cx - (int)strlen(b) * 6, cy - 7); g->print(b);
}

template <typename T> static void watch_bar(T *g, int x, int y, int w, const char *lbl, int pct, unsigned short col)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    g->setTextSize(1); g->setTextColor(MUTED, BG); g->setCursor(x, y); g->print(lbl);
    char b[6]; snprintf(b, sizeof b, "%d%%", pct);
    g->setTextColor(col, BG); g->setCursor(x + w - (int)strlen(b) * 6, y); g->print(b);
    g->drawRoundRect(x, y + 11, w, 6, 2, LINE);
    g->fillRoundRect(x, y + 11, w * pct / 100, 6, 2, col);
}

// Trend line into a small strip (the watch "history" trick). Reads the ring buffer oldest->newest.
template <typename T> static void watch_spark(T *g, int x, int y, int w, int h, const uint8_t *hist, unsigned short col)
{
    g->drawFastHLine(x, y + h, w, LINE);
    if (s_h_n < 2) return;
    int show = s_h_n < SPN ? s_h_n : SPN;
    int px = -1, py = 0;
    for (int i = 0; i < show; i++) {
        int idx = (s_h_head - show + i + SPN * 2) % SPN;
        int v = hist[idx]; if (v > 100) v = 100;
        int cx = x + (w - 1) * i / (show - 1);
        int cy = y + h - 1 - v * (h - 1) / 100;
        if (px >= 0) g->drawLine(px, py, cx, cy, col);
        px = cx; py = cy;
    }
}

// Top status strip: live dot + client count (left), centred face name (accent), clock (right).
template <typename T> static void watch_chrome(T *g, int face)
{
    static const char *NM[NFACES] = { "CONNECTION", "MEMORY", "CPU", "STORAGE", "NETWORK" };
    g->setTextSize(1);
    g->fillCircle(10, 8, 3, C_GREEN);
    char cc[8]; snprintf(cc, sizeof cc, "%dc", s_remote_clients);
    g->setTextColor(MUTED, BG); g->setCursor(18, 5); g->print(cc);
    const char *nm = NM[face];
    g->setTextColor(watch_accent(face), BG); g->setCursor((W - (int)strlen(nm) * 6) / 2, 5); g->print(nm);
    char clk[6] = "--:--";
    if (nucleo_setup_time_synced()) { time_t t = time(NULL); struct tm tmv; localtime_r(&t, &tmv); snprintf(clk, sizeof clk, "%02d:%02d", tmv.tm_hour, tmv.tm_min); }
    g->setTextColor(MUTED, BG); g->setCursor(W - (int)strlen(clk) * 6 - 8, 5); g->print(clk);
    g->drawFastHLine(8, 16, W - 16, LINE);
}

// Bottom pager dots — the active face is a larger, accent-colored dot (smartwatch pagination).
template <typename T> static void watch_footer(T *g, int face)
{
    int gap = 12, x0 = (W - (NFACES - 1) * gap) / 2, y = 128;
    for (int i = 0; i < NFACES; i++) {
        if (i == face) g->fillCircle(x0 + i * gap, y, 3, watch_accent(i));
        else           g->fillCircle(x0 + i * gap, y, 2, DIM);
    }
}

struct WatchData {
    int ramFree, ramUsed, ramTotal, ramPct;
    int n, l0, l1, avg, tasks;
    int stoPct, up, rssi, ch;
    uint64_t stoFree, stoTotal;
    const char *fs, *ssid, *ip, *pin; bool sta;
};

template <typename T> static void watch_face_info(T *g, const WatchData *w)
{
    watch_chrome(g, FACE_INFO);
    g->setTextSize(1); g->setTextColor(MUTED, BG); g->setCursor(10, 23); g->print(w->sta ? "WI-FI" : "MODE");
    char net[22]; snprintf(net, sizeof net, "%.18s", (w->sta && w->ssid[0]) ? w->ssid : "Setup AP");
    g->setTextSize(2); g->setTextColor(C_BLUE, BG); g->setCursor(10, 32); g->print(net);
    g->setTextSize(1); g->setTextColor(MUTED, BG); g->setCursor(10, 56); g->print("ADDRESS");
    char url[40]; if (w->sta && w->ip[0]) snprintf(url, sizeof url, "%s", w->ip); else snprintf(url, sizeof url, "192.168.4.1");
    g->setTextSize(2); g->setTextColor(C_GREEN, BG); g->setCursor(10, 65); g->print(url);
    int by = 88, bh = 24; g->drawRoundRect(8, by, W - 16, bh, 6, C_YELLOW);
    g->setTextSize(1); g->setTextColor(MUTED, BG); g->setCursor(16, by + 9); g->print("PIN");
    if (w->sta && w->ip[0]) { g->setTextSize(2); g->setTextColor(C_YELLOW, BG); g->setCursor(54, by + 5); g->print(w->pin); }
    else                    { g->setTextSize(1); g->setTextColor(MUTED, BG);   g->setCursor(54, by + 9); g->print("join Wi-Fi to pair"); }
    watch_footer(g, FACE_INFO);
}

template <typename T> static void watch_face_ram(T *g, const WatchData *w)
{
    watch_chrome(g, FACE_RAM);
    watch_ring(g, 48, 52, 30, w->ramPct, watch_level_col(w->ramPct));
    g->setTextSize(1); g->setTextColor(MUTED, BG); g->setCursor(48 - 9, 84); g->print("RAM");
    struct { const char *k; int kb; unsigned short c; } r[] = {
        { "FREE", w->ramFree, C_GREEN }, { "USED", w->ramUsed, C_BLUE }, { "TOTAL", w->ramTotal, MUTED } };
    int x = 100;
    for (int i = 0; i < 3; i++) {
        int y = 22 + i * 25;
        g->setTextSize(1); g->setTextColor(MUTED, BG); g->setCursor(x, y); g->print(r[i].k);
        char v[16]; snprintf(v, sizeof v, "%d KB", r[i].kb);
        g->setTextSize(2); g->setTextColor(r[i].c, BG); g->setCursor(x, y + 9); g->print(v);
    }
    watch_spark(g, 8, 100, W - 16, 12, s_h_ram, C_GREEN);
    watch_footer(g, FACE_RAM);
}

template <typename T> static void watch_face_cpu(T *g, const WatchData *w)
{
    watch_chrome(g, FACE_CPU);
    watch_ring(g, 48, 52, 30, w->avg, watch_level_col(w->avg));
    g->setTextSize(1); g->setTextColor(MUTED, BG); g->setCursor(48 - 9, 84); g->print("CPU");
    int x = 100, bw = W - x - 8;
    watch_bar(g, x, 24, bw, "Core 0", w->l0, watch_level_col(w->l0));
    if (w->n > 1) watch_bar(g, x, 50, bw, "Core 1", w->l1, watch_level_col(w->l1));
    char ln[28]; snprintf(ln, sizeof ln, "%d MHz / %d tasks", CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ, w->tasks);
    g->setTextSize(1); g->setTextColor(DIM, BG); g->setCursor(x, 76); g->print(ln);
    watch_spark(g, 8, 100, W - 16, 12, s_h_cpu, C_PURPLE);
    watch_footer(g, FACE_CPU);
}

template <typename T> static void watch_face_sto(T *g, const WatchData *w)
{
    watch_chrome(g, FACE_STO);
    watch_ring(g, 48, 52, 30, w->stoPct, C_YELLOW);
    g->setTextSize(1); g->setTextColor(MUTED, BG); g->setCursor(48 - 6, 84); g->print("SD");
    int x = 100;
    int ftn = (int)(w->stoFree / 100000000ULL), ttn = (int)(w->stoTotal / 100000000ULL);  // tenths of GB (no float)
    g->setTextSize(1); g->setTextColor(MUTED, BG); g->setCursor(x, 24); g->print("FREE");
    char v[20]; snprintf(v, sizeof v, "%d.%d GB", ftn / 10, ftn % 10);
    g->setTextSize(2); g->setTextColor(C_GREEN, BG); g->setCursor(x, 33); g->print(v);
    g->setTextSize(1); g->setTextColor(MUTED, BG); g->setCursor(x, 58); g->print("TOTAL");
    snprintf(v, sizeof v, "%d.%d GB", ttn / 10, ttn % 10);
    g->setTextSize(2); g->setTextColor(MUTED, BG); g->setCursor(x, 67); g->print(v);
    char up[30]; snprintf(up, sizeof up, "up %dh %dm  %s", w->up / 3600, (w->up % 3600) / 60, w->fs);
    g->setTextSize(1); g->setTextColor(DIM, BG); g->setCursor(8, 100); g->print(up);
    watch_footer(g, FACE_STO);
}

// Smartwatch signal-bars glyph: `bars`/5 lit, ascending heights.
template <typename T> static void watch_signal(T *g, int x, int y, int bars, unsigned short col)
{
    for (int i = 0; i < 5; i++) {
        int bh = 4 + i * 4, bx = x + i * 7, by = y - bh;
        if (i < bars) g->fillRoundRect(bx, by, 5, bh, 1, col);
        else          g->drawRoundRect(bx, by, 5, bh, 1, DIM);
    }
}

template <typename T> static void watch_face_net(T *g, const WatchData *w)
{
    watch_chrome(g, FACE_NET);
    if (!w->sta) {   // AP/setup mode: no upstream link to rate
        g->setTextSize(2); g->setTextColor(C_PINK, BG); g->setCursor(10, 50); g->print("Access Point");
        g->setTextSize(1); g->setTextColor(DIM, BG);  g->setCursor(10, 74); g->print("no upstream Wi-Fi link");
        watch_footer(g, FACE_NET); return;
    }
    int pct = watch_rssi_pct(w->rssi), bars = (pct + 19) / 20;   // 0..5
    unsigned short col = watch_level_col(pct);
    watch_ring(g, 48, 52, 30, pct, col);                         // % in the ring centre
    g->setTextSize(1); g->setTextColor(MUTED, BG); g->setCursor(48 - 12, 84); g->print("WIFI");
    int x = 104;
    watch_signal(g, x, 40, bars, col);                           // bars top-right (baseline y40)
    g->setTextSize(1); g->setTextColor(MUTED, BG); g->setCursor(x, 46); g->print("SIGNAL");
    char v[16]; snprintf(v, sizeof v, "%d dBm", w->rssi);
    g->setTextSize(2); g->setTextColor(col, BG); g->setCursor(x, 55); g->print(v);
    snprintf(v, sizeof v, "ch %d", w->ch);
    g->setTextSize(1); g->setTextColor(DIM, BG); g->setCursor(x, 80); g->print(v);
    g->setTextSize(1); g->setTextColor(DIM, BG); g->setCursor(8, 104); g->print(w->ssid[0] ? w->ssid : "-");
    watch_footer(g, FACE_NET);
}

template <typename T> static void watch_draw_face(T *g, const WatchData *w)
{
    switch (s_remote_face) {
        case FACE_RAM: watch_face_ram(g, w); break;
        case FACE_CPU: watch_face_cpu(g, w); break;
        case FACE_STO: watch_face_sto(g, w); break;
        case FACE_NET: watch_face_net(g, w); break;
        default:       watch_face_info(g, w); break;
    }
}

// Gather live values, advance the trend buffers, gate on a per-face signature, blit once on change.
static void remote_monitor_render(void)
{
    int up = (int)(esp_timer_get_time() / 1000000);
    bool tick1s = (up != s_h_sec);
    int face = s_remote_face;

    // CPU loads are just reads of the probe's smoothed floats — no lock, ~free.
    int n  = nucleo_cpu_core_count(); if (n < 1) n = 1;
    int l0 = nucleo_cpu_load_pct(0); if (l0 < 0) l0 = 0;
    int l1 = n > 1 ? nucleo_cpu_load_pct(1) : 0; if (l1 < 0) l1 = 0;
    int avg = n > 1 ? (l0 + l1) / 2 : l0;
    int tasks = (int)uxTaskGetNumberOfTasks();

    // RAM costs a heap walk (briefly takes the heap lock the client's HTTP/TLS allocs also want),
    // so only do it when a value actually needs it: the MEMORY face, or the 1 Hz trend sample.
    int totalKB = 0, freeKB = 0, usedKB = 0, ramPct = 0;
    if (face == FACE_RAM || tick1s) {
        multi_heap_info_t hi; heap_caps_get_info(&hi, MALLOC_CAP_INTERNAL);
        totalKB = (int)((hi.total_free_bytes + hi.total_allocated_bytes) / 1024);
        freeKB  = (int)(hi.total_free_bytes / 1024);
        usedKB  = totalKB - freeKB;
        ramPct  = totalKB ? usedKB * 100 / totalKB : 0;
    }
    if (tick1s) {   // advance the sparkline trend once per second, on any face
        s_h_sec = up;
        s_h_cpu[s_h_head] = (uint8_t)avg; s_h_ram[s_h_head] = (uint8_t)ramPct;
        s_h_head = (s_h_head + 1) % SPN; if (s_h_n < SPN) s_h_n++;
    }

    // Storage (cached; refreshed only on landing the face) and Wi-Fi RSSI (driver call) are each
    // computed only for the face that shows them — nothing the client's session pays for otherwise.
    const nucleo_storage_info_t *st = nucleo_storage_info();
    int stoPct = (face == FACE_STO && st->total_bytes) ? (int)(100 - st->free_bytes * 100 / st->total_bytes) : 0;
    int rssi = 0, ch = 0;
    if (face == FACE_NET) { rssi = nucleo_setup_rssi(); ch = nucleo_setup_channel(); }

    int clkMin = 0;
    if (nucleo_setup_time_synced()) { time_t t = time(NULL); struct tm tmv; localtime_r(&t, &tmv); clkMin = tmv.tm_hour * 60 + tmv.tm_min; }

    // Per-face signature: the panel only repaints when a number THIS face shows changed. The live
    // faces fold in `up` so their sparkline scrolls (and the clock ticks) at 1 Hz.
    uint32_t sig = ((uint32_t)face << 28) ^ ((uint32_t)s_remote_clients << 24) ^ ((uint32_t)clkMin << 6);
    switch (face) {
        case FACE_RAM: sig ^= (uint32_t)freeKB ^ ((uint32_t)usedKB << 10) ^ ((uint32_t)up << 1); break;
        case FACE_CPU: sig ^= (uint32_t)l0 ^ ((uint32_t)l1 << 7) ^ ((uint32_t)tasks << 14) ^ ((uint32_t)up << 1); break;
        case FACE_STO: sig ^= (uint32_t)(st->free_bytes >> 20) ^ ((uint32_t)stoPct << 12); break;
        case FACE_NET: sig ^= (uint32_t)(rssi & 0xff) ^ ((uint32_t)ch << 8) ^ ((uint32_t)up << 12); break;
        default:       sig ^= watch_shash(nucleo_setup_ssid()) ^ watch_shash(nucleo_setup_ip()) ^ watch_shash(nucleo_auth_pin()); break;
    }
    if (!s_remote_force && sig == s_remote_sig) return;
    s_remote_force = false; s_remote_sig = sig;

    WatchData w = {
        freeKB, usedKB, totalKB, ramPct,
        n, l0, l1, avg, tasks,
        stoPct, up, rssi, ch, st->free_bytes, st->total_bytes,
        st->mounted ? st->fs_type : "no SD", nucleo_setup_ssid(), nucleo_setup_ip(), nucleo_auth_pin(),
        !strcmp(nucleo_setup_mode(), "sta"),
    };

    // Server mode draws the faces DIRECT to the panel and NEVER holds the 32 KB shared canvas — that block
    // is released in enter_remote and kept free for the HTTP/TLS path the whole session (the single biggest
    // RAM win on this PSRAM-less chip; the canvas couldn't even allocate under load before). FACE_INFO is
    // static so the direct redraw is flicker-free; the live faces (RAM/CPU) only repaint on a value change.
    d.startWrite(); d.fillScreen(BG); watch_draw_face(&d, &w); d.endWrite();   // direct (no 32 KB canvas)
}

// Page to a face (TAB / arrows). Storage needs a fresh statvfs; refresh only on landing there.
static void remote_set_face(int face)
{
    s_remote_face = (face + NFACES) % NFACES;
    s_remote_force = true;
    if (s_remote_face == FACE_STO) nucleo_storage_refresh();
}

static void enter_remote(int clients)
{
    s_remote = true; s_remote_clients = clients;
    s_remote_face = FACE_INFO; s_remote_force = true;    // open on CONNECTION (IP + pairing PIN)
    // Hand the client every spare byte: the assistant's ~24 KB L1 working set isn't needed while the device
    // is just a monitor, and freeing it gives the HTTP/TLS path contiguous RAM. It reloads from SD on
    // the next query once the client disconnects. Skipped if a query is running (no use-after-free).
    nucleo_anima_l1_unload_if_idle();
    web_focus_update();                                   // deep teardown if an online key + Wi-Fi signal
    if (!s_app_direct) nucleo_screen_release();           // hand the 32 KB canvas to the server NOW (faces draw direct)
    if (!s_disp_sleep && !s_disp_off) remote_monitor_render();   // first face, drawn DIRECT (no 32 KB canvas)
    char p[40]; snprintf(p, sizeof(p), "{\"active\":true,\"clients\":%d}", clients);
    nucleo_event_publish("system.remote", p);
}
static void exit_remote(void)
{
    s_remote = false; s_remote_clients = 0;
    web_focus_update();                                  // s_remote now false -> restores L1 policy AND resumes mDNS
    // TAKE THE 32 KB BACK. enter_remote() hands the shared back-buffer to the HTTP/TLS path (the watch
    // faces draw direct and don't need it) and nothing here reclaimed it: the only route back was the
    // lazy 400 ms retry inside nucleo_screen(), which loses the race against a heap the web session has
    // just fragmented. The device then kept running the whole UI on the DIRECT path, where every app
    // clear-then-draws straight to a panel with no vsync — invisible on an app that repaints on a
    // keypress, and a permanent flicker on one that repaints continuously (Livella, Goniometro).
    // Reclaim it here, with the same bounded retry as close_app(), while the heap is settling.
    if (!s_app_direct) for (int i = 0; i < 6 && !nucleo_screen_acquire(); i++) vTaskDelay(pdMS_TO_TICKS(25));
    if (!s_disp_sleep) d.fillScreen(BG);
    // force_repaint(), not just s_dirty/s_chrome_dirty: a buffered foreground app (e.g. Connection)
    // that was up during the remote session hash-matches its pre-remote frame, so the composite blit
    // is skipped and it stays BLACK until content changes. force_repaint bumps the gen, clears
    // s_fg_was_fg + s_fg_last_hash + the band hashes and sets s_hint_dirty — the forced full blit for
    // both buffered and incremental-direct apps.
    nucleo_app_force_repaint();
    nucleo_event_publish("system.remote", "{\"active\":false}");
}

// ---- idle screen-off --------------------------------------------------------------------------
// Blank the backlight AND free the 32 KB framebuffer (the single biggest RAM win on this PSRAM-less chip): while a
// web client is driving the device (s_remote) after SCREEN_OFF_MS with no on-device key, handing that block to the
// web OS; without one, at the launcher or in the Games gallery, when the screensaver set in Settings is "off" and
// its time has passed. Any key wakes it; so does the client going away
// (handled in the run loop). Independent of the web /api/display path (s_disp_off): we never fight a
// client that is deliberately holding the screen dark.
static void display_sleep(void)
{
    if (s_disp_sleep) return;
    s_disp_sleep = true;
    s_disp_wake_req = false;                      // drop any /api/display wake racing in: honor only requests posted while THIS sleep holds the panel
    nucleo_ui_set_brightness(0);                 // backlight off; the stored level (s_brightness) is untouched
    if (!s_app_direct) nucleo_screen_release();  // give the 32 KB canvas back (unless an app owns that RAM)
    nucleo_event_publish("system.display", "{\"on\":false,\"reason\":\"idle\"}");
}
static void display_wake(void)
{
    s_disp_wake_req = false;                      // any wake satisfies a pending /api/display wake request
    if (!s_disp_sleep) return;
    s_wake_pending = false;                       // the idle sleep took over a CC "screen off": this wake ends both,
    s_pm_state = 0;
                                                  // else the NEXT real key is swallowed as the (stale) CC wake key
    s_disp_sleep = false;
    s_disp_off = false;                           // a physical wake also ends a web client's dark-hold, else it strands until the <=90s deadman (blocking idle screen-off + 32 KB reclaim)
    // Don't reclaim the 32 KB canvas on a mid-session remote wake: the watch faces draw DIRECT (cv is forced
    // NULL in remote_monitor_render), so re-acquiring it would only take the block back from the server for
    // one ~SCREEN_OFF_MS window until the next idle re-sleep. Keep it freed for the whole remote session.
    if (!s_app_direct && !s_remote) for (int i = 0; i < 6 && !nucleo_screen_acquire(); i++) vTaskDelay(pdMS_TO_TICKS(20));
    nucleo_app_set_brightness(s_brightness);     // restore the user's stored brightness
    d.fillScreen(BG);
    if (s_gamefront) gamefront_invalidate();       // the gallery: the whole of it, on both screens
    s_dirty = true; s_chrome_dirty = true; s_hint_dirty = true; s_remote_force = true;  // force a full repaint
    nucleo_event_publish("system.display", "{\"on\":true}");
}

// ---- reminder banner: a global overlay fed by the background calendar service -----------
// The service (calendar_svc.cpp) runs on its own task and can't draw; it posts here and the
// UI task renders. While remote the device UI is suspended, so the service routes the alert
// to the web client instead and never posts a banner.
extern "C" void nucleo_calendar_svc_start(void);
extern "C" bool nucleo_ui_is_remote(void) { return s_remote; }

struct notify_t { char title[64]; char body[96]; };
static QueueHandle_t s_notify_q = nullptr;
static bool s_notify_show = false;
static int64_t s_notify_at = 0;            // ms when the banner was raised (for auto-dismiss)
static char s_notify_title[64] = "", s_notify_body[96] = "";

extern "C" void nucleo_notify_post(const char *title, const char *body)
{
    if (!s_notify_q) return;
    notify_t n;
    snprintf(n.title, sizeof n.title, "%s", title ? title : "");
    snprintf(n.body, sizeof n.body, "%s", body ? body : "");
    xQueueSend(s_notify_q, &n, 0);
}

// Wrap `src` into `lines` of at most `maxc` chars (break on spaces), drawing each centered at
// `cw` px/char from `y0`, stepping `dy`. Returns the next free y. Tiny helper so title + body
// share one word-wrap path. Mutates a local copy only.
static int notify_wrap(const char *src, int lines, int maxc, int cw, int y0, int dy)
{
    char buf[96]; snprintf(buf, sizeof buf, "%s", src);
    char *p = buf; int y = y0;
    for (int line = 0; line < lines && *p; line++) {
        int len = (int)strlen(p);
        if (len > maxc) { int cut = maxc; while (cut > 6 && p[cut] != ' ') cut--; if (p[cut] == ' ') { p[cut] = 0; len = cut; } }
        d.setCursor((W - len * cw) / 2, y); d.print(p);
        p += len; while (*p == ' ') p++; y += dy;
    }
    return y;
}

static void draw_notify_banner(void)
{
    d.fillRect(0, 0, W, H - HINT, C_GREEN);
    d.setTextColor(INK, C_GREEN);
    d.setTextSize(1); d.setCursor(10, 8); d.print(TR("NOTIFICA", "NOTICE"));
    d.drawFastHLine(10, 18, 220, INK);

    d.setTextSize(2); notify_wrap(s_notify_title, 2, 19, 12, 28, 18);     // title: prominent, up to 2 lines
    d.setTextSize(1); notify_wrap(s_notify_body, 2, 38, 6, 72, 12);       // body: secondary

    const char *hint = "press any key";
    d.setCursor((W - (int)strlen(hint) * 6) / 2, 104); d.print(hint);
}

// ---- voice overlay: real-time dictation preview -------------------------------
static void draw_voice_overlay(void)
{
    d.fillRect(0, 0, W, H, BG);
    
    // Status header
    d.setTextSize(2); d.setTextColor(C_GREEN, BG); d.setCursor(16, 16); 
    d.print(TR("IN ASCOLTO", "LISTENING"));
    
    // Mic pulse animation
    int64_t t = esp_timer_get_time() / 150000;
    int radius = 10 + (t % 4);
    unsigned short pulse = (t & 1) ? C_RED : C_YELLOW;
    d.fillCircle(W - 24, 24, radius, pulse);
    d.fillCircle(W - 24, 24, 6, 0xFFFF);
    
    // Live text
    char live[128];
    nucleo_voice_get_live_sentence(live, sizeof(live));
    
    d.setTextSize(1); d.setTextColor(MUTED, BG); d.setCursor(16, 48);
    d.print(TR("Trascrizione in tempo reale:", "Real-time transcription:"));
    
    d.setTextSize(2); d.setCursor(16, 68);
    if (live[0]) {
        d.setTextColor(0xFFFF, BG); d.print(live);
    } else {
        d.setTextColor(DIM, BG); d.print("...");
    }
    
    // Footer instruction
    d.setTextSize(1); d.setTextColor(C_BLUE, BG); d.setCursor(16, H - 20);
    d.print(TR("Rilascia GO per elaborare, tieni per parlare", "Release GO to process, hold to speak"));
}

// Toast pill over a just-captured frame: green check + "Screenshot salvato", or red X + error.
static void draw_shot_toast(M5Canvas *c, bool ok)
{
    const char *msg = ok ? TR("Screenshot salvato", "Screenshot saved") : TR("Errore salvataggio", "Save failed");
    uint16_t col = ok ? C_GREEN : C_RED;
    c->setFont(&fonts::Font2); c->setTextSize(1);
    int tw = (int)c->textWidth(msg);
    int ph = 24, pw = tw + 34, px = (W - pw) / 2, py = H - ph - 8;
    c->fillRoundRect(px + 2, py + 3, pw, ph, 7, (uint16_t)0x0000);         // shadow
    c->fillRoundRect(px, py, pw, ph, 7, INK);
    c->drawRoundRect(px, py, pw, ph, 7, col);
    int ix = px + 15, iy = py + ph / 2;                                    // status glyph
    c->fillCircle(ix, iy, 7, col);
    if (ok) { c->drawLine(ix - 3, iy, ix - 1, iy + 3, INK); c->drawLine(ix - 1, iy + 3, ix + 4, iy - 3, INK); }
    else    { c->drawLine(ix - 3, iy - 3, ix + 3, iy + 3, INK); c->drawLine(ix + 3, iy - 3, ix - 3, iy + 3, INK); }
    c->setTextColor(FG, INK); c->setCursor(px + 28, py + (ph - c->fontHeight()) / 2);
    c->print(msg);
}

// ---- run loop ----------------------------------------------------------------
// The card's web OS / apps / ANIMA knowledge behind THIS firmware (updated from M5Launcher, a card from another
// unit...): say so once per firmware version, with where it is fixed. Posted from the loop ~10 s after it starts —
// not in the boot prologue, where the heap is at its tightest and a chime would sound at power-on. Allowed in the
// web profile too: there a client is connected, so the device stays silent and the browser's Notification Center
// shows it. Never during the wizard. Body <= 56 chars (the journal/web clip), ASCII (the native banner is Font0).
static int64_t s_sdc_remind_at;   // ms: 0 = not scheduled yet, -1 = done this boot
static bool sdc_boot_reminder(void)    // false = not now, ask again later (web profile, no browser yet)
{
    if ((s_solo_active && s_solo_app != SOLO_REMOTE) || nucleo_setup_onboarding()) return true;
    // The web profile exists to give the browser's first load the heap: post there only to a connected client
    // (the device then stays silent) — never a chime + audio task while nobody is driving it.
    if (s_solo_active && !s_remote) return false;
    if (!nucleo_sdcontent_remind_due()) return true;
    const char *l = nucleo_i18n_lang();
    const int li = l[0] == 'i' ? 0 : l[0] == 'f' ? 3 : l[0] == 'd' ? 4 : (l[0] == 'e' && l[1] == 's') ? 2 : 1;
    static const char *const TITLE[5] = { "Contenuti SD da aggiornare", "SD content needs an update",
        "Contenido SD por actualizar", "Contenu SD a mettre a jour", "SD-Inhalt veraltet" };
    static const char *const BODY[5] = { "Aggiorna da Impostazioni > Dispositivo > Contenuti SD",
        "Update it in Settings > Device > SD content", "Actualiza en Ajustes > Dispositivo > Contenido SD",
        "Mettez a jour : Reglages > Appareil > Contenu SD", "Aktualisieren: Einstellungen > Geraet > SD-Inhalte" };
    nucleo_notify_emit("system", NOTIFY_INFO, "sdc-remind", TITLE[li], BODY[li], "app:settings@updates");
    nucleo_sdcontent_reminded();
    return true;
}

// ---- display power manager: ONE place decides when the screens dim, go dark and wake ------------------
// The phone/watch model (Android's PowerManager, Wear OS): user activity resets an inactivity timer; a few
// seconds before the timeout the backlight DIMS (the warning: any key brings it back, and is delivered); at the
// timeout the screen goes OFF (backlight 0 on the Cardputer, the external panel black and fenced off) and the
// first key only wakes it — it never reaches the app, so a wake can't press anything.
// It runs inside nucleo_kbd_read() (the keyboard's activity hook), so EVERY input path drives it: the run loop,
// a game's own frame loop, a blocking player, a modal; touch too (its taps arrive as keys). Held keys count as
// activity (a game played on a held direction never dims). The timeout is Settings > Display > Screensaver
// (0 = never). Wake locks: an app's keep_awake, nucleo_app_display_hold() (video while a clip plays), and the
// system states that own the screen (torch, voice, a web client, a reminder banner, the Control Center).
// The launcher home and the saver itself are not governed here: the launcher opens the screensaver instead.
static int64_t s_pm_act = 0;            // ms of the last user input
static int     s_pm_hold = 0;           // nucleo_app_display_hold() count
enum { PM_ON = 0, PM_DIM, PM_OFF };
static bool    s_g0_eat = false;        // the side-button press that woke the screen does nothing else
#define PM_GAME_X 3                     // games: watched more than typed at; three times the timeout

void nucleo_app_display_hold(bool on) { s_pm_hold += on ? 1 : (s_pm_hold > 0 ? -1 : 0); }

static bool pm_inhibited(void)
{
    if (s_pm_hold > 0 || s_app_keep_awake || s_remote || s_disp_sleep || s_disp_off || s_torch || s_voice_dark ||
        s_control_center || s_notify_show || nucleo_voice_is_listening()) return true;
    if (s_active < 0) return true;                                   // launcher / GameFront: the saver's job
    const nucleo_app_def_t *a = active_def();
    return !a || (a->id && !strcmp(a->id, "screensaver"));
}
// Back to full brightness from DIM (the key is delivered) or from OFF (the caller swallows it).
static void pm_wake(int64_t now)
{
    const bool was_off = s_pm_state == PM_OFF || s_wake_pending;
    s_pm_state = PM_ON; s_pm_act = now;
    if (s_wake_pending) { s_wake_pending = false; nucleo_app_set_brightness(s_wake_saved_bright); }
    else nucleo_app_set_brightness(s_brightness);
    if (was_off) nucleo_app_force_repaint();                         // the external panel missed every frame
}
static void pm_off(void)
{
    if (s_wake_pending) return;
    s_wake_saved_bright = s_brightness;                              // the level, not the dimmed one
    nucleo_ui_set_brightness(0);                                     // both panels (the external follows)
    s_wake_pending = true; s_pm_state = PM_OFF;
}
static bool pm_hook(nucleo_key_t k, bool held)
{
    const int64_t now = esp_timer_get_time() / 1000;
    if (s_wake_pending) {                                            // off (idle, or the Control Center's action)
        if (k.key != NK_NONE) { pm_wake(now); return true; }         // the wake key: swallowed
        return false;                                                // a key held from before does not wake
    }
    if (k.key != NK_NONE || held) {                                  // activity
        s_pm_act = now;
        if (s_pm_state == PM_DIM) pm_wake(now);
        return false;
    }
    if (pm_inhibited()) {                                            // a wake lock: the timer restarts after it
        s_pm_act = now;
        if (s_pm_state == PM_DIM) pm_wake(now);
        return false;
    }
    int64_t to = (int64_t)nucleo_screensaver_timeout_s() * 1000;
    if (to <= 0) return false;
    const nucleo_app_def_t *a = active_def();
    if (a && a->category && !strcmp(a->category, "Games")) to *= PM_GAME_X;
    int64_t lead = to / 5; if (lead < 2000) lead = 2000; if (lead > 10000) lead = 10000;
    const int64_t idle = now - s_pm_act;
    if (idle >= to) pm_off();
    else if (idle >= to - lead && s_pm_state == PM_ON) {             // the warning: a quarter of the light
        int raw = s_brightness * 255 / 100 / 4; if (raw < 6) raw = 6;
        nucleo_ui_set_brightness((unsigned char)raw);
        s_pm_state = PM_DIM;
    }
    return false;
}
// Any input that does not come through the keyboard (the side button, a reminder) wakes or keeps it lit.
static void pm_poke(void) { const int64_t now = esp_timer_get_time() / 1000; if (s_pm_state != PM_ON || s_wake_pending) pm_wake(now); else s_pm_act = now; }

void nucleo_app_run(void)
{
    launcher_build_menu();
    d.setRotation(1);
    d.fillScreen(BG);
    launcher_reset();
    // Coming back from a Solo (NX_SOLO) app? Re-enter the exact frame the user launched from — Home or a
    // category, their type-to-search filter, and the focused row — instead of dumping them on Home/ANIMA.
    // Skipped in the Solo boot itself (that boot opens the target app, not the launcher). One-shot: the
    // snapshot self-consumes and the gate is a warm reset, so a cold power-on always starts clean at Home.
    if (!s_solo_active) {
        launcher_apply_return();
        if (gamefront_take_return()) open_gamefront();   // a game from the Games gallery: back on it, in the gallery
    }
    int64_t last_tick = 0, last_clock = 0, remote_gone_ms = 0, last_remote = 0, last_remote_input = 0;
    int64_t last_act = esp_timer_get_time() / 1000, focus_chk = 0;   // idle screen-off + web-focus recheck timers
    s_pm_act = last_act;
    nucleo_kbd_set_hook(pm_hook);                                    // the display power manager sees every input

    // A web OS shell connecting hands the device to the server; on this no-PSRAM chip that means warm-rebooting
    // into the lean server-Solo (connect handler below). But if THIS boot was itself a CRASH, a prior server-Solo
    // attempt may have failed — don't auto-reboot again or we'd loop; serve inline instead. A clean esp_restart
    // (our Solo request) is ESP_RST_SW, never a crash, so the healthy path always gets server-Solo.
    bool boot_was_crash = boot_was_crash_reset();
    nucleo_webfs_set_handoff_cb(web_handoff_wanted);   // a browser opening "/" hands off before the shell loads

    // Watchdog the loop: if an iteration wedges >8 s the chip resets instead of freezing.
    // Tolerate ESP_ERR_INVALID_STATE if the TWDT is disabled in this build.
    esp_task_wdt_add(NULL);

    // Background reminder service + the queue it posts on-screen banners through.
    // ANIMA Solo runs EXCLUSIVE (like USB-MSC): do NOT start the calendar service — it is a second task
    // doing periodic SD reads (fopen calendar.json on a 4 KB stack) that competes with the ANIMA worker's
    // SD access. Reminders belong to the full OS; in Solo only the assistant runs.
    s_notify_q = xQueueCreate(4, sizeof(notify_t));
    if (!s_solo_active) nucleo_calendar_svc_start();

    // G0 side button (GPIO0), active-low with an internal pull-up. We are its ONLY reader: a quick
    // tap toggles the torch, a hold is Push-to-Talk. It is NOT on the keyboard matrix, so polling
    // it here is conflict-free.
    gpio_config_t g0cfg = { .pin_bit_mask = 1ULL << 0, .mode = GPIO_MODE_INPUT,
                            .pull_up_en = GPIO_PULLUP_ENABLE, .pull_down_en = GPIO_PULLDOWN_DISABLE,
                            .intr_type = GPIO_INTR_DISABLE };
    gpio_config(&g0cfg);
    int64_t g0_down_ms = 0; int64_t g0_cooldown_ms = 0;
    bool    g0_ptt = false;                    // this press already crossed into a talk-hold (PTT engaged)
    bool    g0_solo_listen = false;            // this hold could not start a voice session here: on release, reboot into the Voice app
    // (the app PTT handler latched for a GO hold is s_g0_app_ptt, file scope: an app switch can drop it)
    int64_t g0_dark_since = 0;                 // when the PTT low-power blank started (safety-timeout anchor)

    // Solo: we booted as a dedicated personality — open the target app straight away and never show the
    // launcher. close_app() reboots back to the full OS instead of returning here.
    if (s_solo_active) {
        const char *sid = (s_solo_app == SOLO_RECORDER)               ? "recorder"
                        : (s_solo_app == SOLO_REMOTE)                 ? "remote"    // Web Client server-Solo
                        : (s_solo_app == SOLO_APPID && s_solo_id[0])  ? s_solo_id   // heavy game in its fresh-heap Solo
                        :                                               "anima";
        if (s_solo_app == SOLO_APPID && s_solo_open_file[0]) {        // restore a Files "open with" handoff (e.g. a .nfv)
            snprintf(s_open_file, sizeof s_open_file, "%s", s_solo_open_file);
            s_solo_open_file[0] = 0;                                  // consume once
        }
        nucleo_app_launch_id(sid);
    }
    // Full OS after a Recorder Solo job: re-open the Recorder so the user lands on the saved result.
    else if (reopen_recorder_pending()) { s_reopen_req = 0; nucleo_app_launch_id("recorder"); }
    // Full OS after ANIMA Solo said "open Music": open the app it staged, like a launcher tap.
    else if (const char *aid = nucleo_anima_take_launch()) { nucleo_native_trace(aid, "launch after reboot"); nucleo_app_launch_id(aid); }
    // First boot: the wizard did the language; the network step IS Settings ▸ Nearby networks (the real
    // scan list + password editor + join), not a second blocking copy of it.
    else if (nucleo_setup_onboarding()) { nucleo_settings_onboard(); nucleo_app_launch_id("wifi"); }
    // Release-update dialog: a newer, non-dismissed release was learned on a previous boot (pure
    // NVS decision — no network on this path). Update now / next boot (Esc) / ignore this version.
    else if (nucleo_update_dialog_pending()) { nucleo_app_launch_id("updates"); }


    // Kick THIS boot's background release check, now that the dialog decision above has run and
    // (via nvs_ready(), inside nucleo_update_dialog_pending()) safely opened the "nucupd" NVS
    // namespace on this, the sole task, before any other task can touch it — nvs_ready() has no
    // lock by design (nvs_open must never run inside a spinlock) and relies on exactly this
    // ordering, so the check must be kicked AFTER dialog_pending(), never before. from_boot=true
    // makes the worker self-throttling (24 h via NVS), wifi-gated and heap-gated (see nucleo_update.c)
    // — it can only ever notify (nucleo_notify_emit -> native banner + web Notification Center) on
    // this boot; the dialog itself follows on the NEXT boot via the pure-NVS check just above.
    if (!s_solo_active) nucleo_update_kick_check(true);

    for (;;) {
        esp_task_wdt_reset();
        nucleo_ota_health_tick();   // a freshly-OTA'd image is confirmed only after the OS has run (main.c)
        int64_t now = esp_timer_get_time() / 1000;
        if (s_sdc_remind_at >= 0) {                      // once per boot, ~10 s into the loop
            if (!s_sdc_remind_at) s_sdc_remind_at = now + 10000;
            else if (now >= s_sdc_remind_at) s_sdc_remind_at = sdc_boot_reminder() ? -1 : now + 10000;
        }
        // Once a day, a minute into the launcher's screensaver: the release check and the Store's catalog, on the
        // screen canvas lent for the TLS handshake (nucleo_update.c). Only there: nobody is looking, and nothing
        // allocates into the hole the canvas leaves (the games gallery's pictures did, and the canvas could not
        // come back). Meanwhile everything draws direct.
        const nucleo_app_def_t *bg_a = active_def();
        const bool bg_saver = bg_a && bg_a->id && !strcmp(bg_a->id, "screensaver");
        switch (nucleo_update_bg_tick(bg_saver && !s_remote && !s_solo_active && now - last_act > 60000)) {
        case UPD_BG_LEND: nucleo_screen_hold(true); break;
        case UPD_BG_RETURN:
            nucleo_screen_hold(false);
            if (!s_app_direct && !s_remote) for (int i = 0; i < 6 && !nucleo_screen_acquire(); i++) vTaskDelay(pdMS_TO_TICKS(20));
            nucleo_app_force_repaint();
            break;
        }
        // A blocking modal (video playback, file dialogs) owns the keyboard without passing through here:
        // a long gap since the last iteration means the user was busy in it, so count it as activity —
        // else the idle screen-off/saver would fire the instant the modal returns.
        if (now - s_loop_prev_ms > 2000) last_act = now;
        s_loop_prev_ms = now;

        // NOTE: the release check now runs SYNCHRONOUSLY at boot (main.c, pre-httpd window) where the
        // contiguous heap is large enough for the external TLS handshake. A +60 s async check here
        // could never fetch — once httpd/L1/mDNS/canvas are up the largest block is ~7 KB, far under
        // what mbedTLS needs — so it was removed. Manual re-check stays available via the Updates app.

        // OTA listening-handshake (ota_listen_fsm.h is the tested decision core). An OTA request raised
        // s_force_listen from the httpd task; bring the device into the server-listening posture by LAUNCHING
        // Remote Control — its enter frees the 32 KB canvas + the L1 index, exactly what made a hand-opened
        // Remote Control let the flash through. ota_post() blocks on s_listen_ready (set only once Remote
        // Control is truly foreground). When the OTA ends we close the Remote Control WE opened so everything
        // returns as before (a Remote Control the user opened by hand is left alone). Runs before everything
        // else so the posture comes up regardless of screen-off / a foreground app / GameFront.
        {
            const nucleo_app_def_t *cur = active_def();
            ota_listen_state_t ls = {
                .force = s_force_listen,
                .active_is_remote = (cur && cur->id && !strcmp(cur->id, "remote")),
                .owned = s_listen_owned,
                .ready = s_listen_ready,
            };
            ota_listen_action_t act = ota_listen_step(&ls);
            s_listen_owned = ls.owned;
            s_listen_ready = ls.ready;
            if (act == OTA_LISTEN_LAUNCH) {
                if (s_disp_sleep) display_wake();          // asleep -> wake so the app can enter cleanly
                nucleo_app_launch_id("remote");            // closes whatever's open, runs remote_enter() (frees canvas+L1)
                last_act = now;
                esp_task_wdt_reset();
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;                                  // re-tick; next pass sees "remote" foreground -> READY
            } else if (act == OTA_LISTEN_RESTORE) {
                close_app();                               // OTA done -> close the Remote Control we opened, back to launcher
                last_act = now;
                continue;
            }
        }

        // SAFETY — the web-OS handoff, hoisted here so it runs BEFORE the idle screen-off early-continue below
        // and INDEPENDENT of the auto-handoff UX toggle. A web-OS shell connecting to this no-PSRAM device MUST
        // hand serving to the lean server-Solo, or httpd serves the shell's asset+API storm on the fragmented
        // full-OS heap and OOM-reboots (the exact bug this feature closes). Two reasons it can't live lower down:
        //   • the device is most often IDLE-ASLEEP (the screensaver "off") exactly when the user first opens the web UI,
        //     and the s_disp_sleep branch below `continue`s before any lower check would run;
        //   • the reboot is a hard requirement, not a preference, so it must ignore nucleo_remote_enabled()
        //     (the "Auto handoff" toggle) — which only governs the watch-face UX below. The manual Web Client
        //     tile already reboots unconditionally, so this just makes the automatic path consistent.
        // One-shot (s_solo_active bails once we're in it), never mid-OTA (keep the inline posture). Anti-loop:
        // suppress ONLY if server-Solo ITSELF crashed last boot (boot_was_crash && s_prev_server_solo) — a
        // full-OS crash must PREFER the lean server-Solo, not stay stranded in the RAM-heavy launcher that
        // caused it. Raw shell count on purpose.
        // Two triggers: the handoff page webfs served to a browser opening "/" (the normal path — the shell
        // has NOT loaded yet, so nothing is cut), and a shell's WebSocket (fallback: a tab left open across a
        // device reboot reconnects without navigating).
        if ((nucleo_webfs_take_handoff() || nucleo_ws_shell_count() > 0) && !s_solo_active && !s_force_listen && !(boot_was_crash && s_prev_server_solo))
            nucleo_app_solo_request(SOLO_REMOTE);   // never returns (warm reboot into server Solo)

        // Idle screen-off: while the panel sleeps we draw NOTHING (the 32 KB canvas is freed and given to
        // the web OS), but still track the web client so connect/disconnect + web-focus stay correct. Any
        // on-device key — or the G0 side button — wakes it.
        if (s_disp_sleep) {
            // A web app asked to re-light the screen via /api/display while idle screen-off had frozen the panel:
            // honor it here on the launcher task (display_wake re-acquires the 32 KB canvas + forces a full repaint).
            if (s_disp_wake_req) { s_disp_wake_req = false; display_wake(); last_act = now; continue; }
            int clients = nucleo_remote_enabled() ? nucleo_ws_shell_count() : 0;
            if (clients > 0 || s_force_listen) { remote_gone_ms = 0; if (!s_remote) enter_remote(clients); else s_remote_clients = clients; }
            else if (s_remote) { if (remote_gone_ms == 0) remote_gone_ms = now;
                                 // Client gone for good → wake the panel: with no client it must stay on.
                                 if (now - remote_gone_ms >= REMOTE_GRACE_MS) { exit_remote(); display_wake(); last_act = now; } }
            nucleo_key_t wk = nucleo_kbd_read();
            if (wk.key != NK_NONE || gpio_get_level(GPIO_NUM_0) == 0) { ESP_LOGW("g0", "wake from display sleep"); display_wake(); last_act = now; last_remote_input = now; }
            esp_task_wdt_reset();
            vTaskDelay(pdMS_TO_TICKS(40));
            continue;
        }
        // Awake: blank the panel once the device has been untouched for SCREEN_OFF_MS — but ONLY while a
        // web client is connected (s_remote), since the whole point is to free that RAM for it. With
        // nobody connected the panel stays on indefinitely. Never while the torch overlay or PTT voice is
        // up, nor while a web app holds the screen dark via /api/display.
        // ...also blank immediately (not after the SCREEN_OFF_MS idle) when the webfs raises a heap request: a
        // heavy asset (Vosk lib/model) is being pulled and needs the 32 KB canvas back NOW. take_*()
        // consumes the one-shot flag; all the same guards apply (only while remote, no torch/PTT/etc.).
        // Free the 32 KB canvas while a web client is connected (s_remote): blank after SCREEN_OFF_MS, the canvas goes
        // to the web OS. Without a client the screen follows Settings > Display > Screensaver, below.
        bool blank_for_client = s_remote && (nucleo_webfs_take_heap_request() || now - last_act >= SCREEN_OFF_MS);
        if (blank_for_client &&
            !s_disp_off && !s_torch && !s_voice_dark && !nucleo_voice_is_listening()) {
            display_sleep();
            continue;
        }
        // First boot: the network step must reach its end ("All set"). Whatever closed Settings before
        // that, the launcher is not usable yet: open the step again.
        static int64_t s_ob_try = -10000;                           // at most one re-open every 2 s
        if (s_active == -1 && !s_gamefront && nucleo_setup_onboarding() && now - s_ob_try >= 2000) {
            s_ob_try = now; nucleo_settings_onboard(); nucleo_app_launch_id("wifi"); last_act = now;
        }
        // A cartridge asked for over the web (/api/play): its emulator, as Files' "open with" (the Solo boot).
        if (s_play_req) {
            s_play_req = false; last_act = now;
            if (s_disp_sleep) display_wake();
            if (s_control_center) { s_control_center = false; launcher_render_control_center_close(); }
            if (s_gamefront) { s_gamefront = false; s_gf_return = false; }
            if (!nucleo_app_launch_file(s_play_path)) s_dirty = true;
        }
        // The screensaver, one rule for the launcher and the Games gallery (no app open, no web client): after the
        // time set in Settings > Display > Screensaver (0 = never), its style: "off" puts the screen to sleep (backlight
        // 0 and the 32 KB canvas freed, so httpd always has heap to serve: OTA, pairing, the web OS); any other style
        // opens the screensaver app on it. Leaving it returns to where the player was (s_gf_return for the gallery;
        // s_gamefront is cleared first, else the gallery's render branch would keep the saver from drawing). Inside an
        // app the display power manager (pm_hook) turns the screen off after the same time: a running app is not covered.
        if (s_active == -1 && !s_remote && !s_torch && !s_voice_dark && !s_disp_sleep && !s_disp_off &&
            nucleo_screensaver_should_activate(now - last_act)) {
            if (nucleo_screensaver_mode() == 0) {
                if (!nucleo_voice_is_listening()) { display_sleep(); continue; }
            } else {
                nucleo_screensaver_set_trigger();
                if (s_gamefront) { s_gamefront = false; s_gf_return = true; }
                nucleo_app_launch_id("screensaver");
            }
            last_act = now;  // reset so it doesn't re-trigger immediately after
        }
        // PTT low-power capture finished: the voice engine has captured, recognized, and played the
        // end beep, then released VH_PTT. Bring the panel back and force a full repaint. The 32 KB
        // back-buffer is re-acquired lazily by the render path (once the voice task's buffers free),
        // so we don't force a createSprite here that could briefly race the recognizer's RAM.
        // Safety net: also restore if the blank has lasted > 15 s WITHOUT the mic being open — covers
        // the (rare) case where the engine never came up (e.g. OOM creating the task) and so never
        // releases VH_PTT, which would otherwise strand the panel dark. A genuine long hold keeps the
        // mic open (is_listening true), so it never trips this.
        if (s_voice_dark && (!nucleo_voice_ptt_engaged() ||
                             (!nucleo_voice_is_listening() && now - g0_dark_since > 15000))) {
            s_voice_dark = false;
            nucleo_app_set_brightness(s_brightness);           // restore the user's stored backlight level
            d.fillScreen(BG);
            s_dirty = true; s_chrome_dirty = true; s_hint_dirty = true; s_remote_force = true;
        }

        // G0 ("GO" side button) is dual-action, split by how long it is held:
        //   • quick tap  (< G0_HOLD_MS) → toggle the flashlight overlay
        //   • press-hold (≥ G0_HOLD_MS) → Push-to-Talk: bring the voice engine up, sound a "ready"
        //                                  chime, capture while held, recognize on release.
        // We own the GPIO0 timing (the single reader) and drive the engine via nucleo_voice_ptt();
        // the engine no longer polls the pin, so a tap and a talk-hold can never both fire on one
        // press. (The old long-press jump to the ANIMA app is gone — hold now talks instead.)
        if (gpio_get_level(GPIO_NUM_0) == 0 && !s_g0_eat && g0_down_ms == 0 && (s_wake_pending || s_pm_state != PM_ON)) {
            const bool off = s_wake_pending;                    // the side button wakes the screen first
            pm_poke(); last_act = now;
            s_g0_eat = off;                                     // from off: this press is spent on the wake
        }
        if (s_g0_eat) { if (gpio_get_level(GPIO_NUM_0) != 0) s_g0_eat = false; }   // ...until it is released
        else if (gpio_get_level(GPIO_NUM_0) == 0) {            // pressed (active-low)
            last_act = now; s_pm_act = now;
            if (g0_down_ms == 0) { g0_down_ms = now; ESP_LOGW("g0", "down"); }
            else if (!g0_ptt && now - g0_down_ms >= G0_HOLD_MS) {
                g0_ptt = true;                                 // crossed the threshold → start talking
                if (s_torch) torch_off();                      // a hold past a torch tap dismisses the light first
                if (s_app_ptt) {
                    // A foreground app (Voice Recorder) owns the GO-hold: it records while held. We do NOT
                    // blank the panel or free the canvas — the user watches the live waveform/timer, and the
                    // app provides its own audio start/end cues. Latch the handler so THIS hold's release is
                    // delivered even if the app exits mid-hold (s_app_ptt would clear).
                    s_g0_app_ptt = s_app_ptt;
                    s_g0_app_ptt(true);
                } else if (nucleo_exclusive_active()) {
                    // Exclusive app foreground: NX_VOICE already disabled the engine, so a GO-hold
                    // can do nothing useful — but the old path freed the 32 KB canvas BEFORE the
                    // engine could refuse, and on a fragmented heap that block never came back:
                    // one accidental side-button hold turned the rest of the session into flickering
                    // direct draw. Ignore the hold outright; the canvas is never touched.
                } else {
                    // Enter low-power capture for the WHOLE voice session: blank the panel (backlight 0)
                    // AND free the 32 KB shared back-buffer. Two wins: (1) the recognizer needs ~38 KB of
                    // buffers — vdsp_acc alone is one ~24 KB contiguous block — and the idle heap frees only
                    // ~49 KB with a ~21 KB largest block, so without this the PTT heap gate refuses it
                    // SILENTLY (no chime); freeing the canvas opens the contiguous room. (2) the screen is
                    // off anyway during recognition, so this also saves power. No overlay is drawn — the
                    // ready chime and the end beep are the feedback. Skipped when an app owns the buffer as
                    // its framebuffer (video), mirroring display_sleep(). Restored once the engine releases
                    // VH_PTT (i.e. AFTER the end beep), polled below. Same canvas-free pattern as radio/music.
                    s_voice_dark = true; g0_dark_since = now;
                    nucleo_ui_set_brightness(0);                   // backlight off; the stored level (s_brightness) is untouched
                    if (!s_app_direct) nucleo_app_release_buffers();
                    if (!s_solo_active && !nucleo_voice_ptt_possible()) {
                        // Even with the canvas given back this heap cannot host the recognizer (the full OS keeps ~15 KB
                        // contiguous, it needs 26 KB + its task stack): starting it would be refused silently. Undo the
                        // blank and tell the user to release: the Voice app's Solo boot has the room and listens by itself.
                        s_voice_dark = false;
                        nucleo_app_set_brightness(s_brightness);
                        d.fillScreen(BG);
                        s_dirty = true; s_chrome_dirty = true; s_hint_dirty = true; s_remote_force = true;
                        g0_solo_listen = true;
                        snprintf(s_notify_title, sizeof s_notify_title, "%s", "Voice");
                        snprintf(s_notify_body, sizeof s_notify_body, "%s", TR5("Rilascia GO: avvio l'ascolto", "Release GO: starting to listen", "Suelta GO: empiezo a escuchar", "Relachez GO : j'ecoute", "GO loslassen: Zuhoeren startet"));
                        s_notify_show = true; s_notify_at = now;
                    } else {
                        nucleo_voice_ptt(true);                    // engine up + "ready" chime, then it captures
                    }
                }
            }
        } else {                                               // released
            if (g0_down_ms) ESP_LOGW("g0", "up after %d ms ptt=%d cooldown=%d", (int)(now - g0_down_ms), (int)g0_ptt, (int)(now < g0_cooldown_ms));
            if (g0_ptt) {
                if (s_g0_app_ptt) { s_g0_app_ptt(false); s_g0_app_ptt = nullptr; }  // app PTT (recorder): stop + end cue
                else if (g0_solo_listen) { g0_solo_listen = false; g0_ptt = false; g0_down_ms = 0; solo_listen_launch(); }   // never returns
                else            { nucleo_voice_ptt(false); }                  // voice PTT → recognize (screen dark until end beep)
                g0_ptt = false;
            } else if (g0_down_ms != 0 && now - g0_down_ms >= 30 && now >= g0_cooldown_ms) {
                toggle_torch(); g0_cooldown_ms = now + 350;    // quick tap -> flashlight
            }
            g0_down_ms = 0;
        }

        // Drain pending reminders. While remote the device UI is suspended and the web client
        // owns the alert, so we discard rather than show; otherwise raise the banner.
        if (s_notify_q) {
            notify_t nq;
            while (xQueueReceive(s_notify_q, &nq, 0) == pdTRUE) {
                if (!s_remote && !s_notify_show) {
                    snprintf(s_notify_title, sizeof s_notify_title, "%s", nq.title);
                    snprintf(s_notify_body, sizeof s_notify_body, "%s", nq.body);
                    s_notify_show = true; s_dirty = true; s_notify_at = now;
                    pm_poke();                                           // a reminder must be seen
                }
            }
        }
        // Auto-dismiss the banner after a few seconds: a glanceable peek, not a modal that blocks
        // the device until a keypress. (Any key still dismisses it sooner.)
        if (s_notify_show && now - s_notify_at >= 6000) {
            s_notify_show = false; d.fillScreen(BG); s_dirty = true; s_chrome_dirty = true; s_hint_dirty = true;
        }

        // Capture confirm toast: a small pill, overlaid for ~1.2 s WITHOUT freezing the frame.
        // The game keeps running underneath; we just force a redraw each frame so the pill stays
        // composited on top until it expires (then one more redraw clears it).
        if (s_shot_toast_until && now < s_shot_toast_until + 120) s_dirty = true;

        // Toggle-gated shell count — drives ONLY the watch-face UX (enter_remote/exit_remote) below. The
        // safety warm-reboot into server-Solo is hoisted above (ungated, before the screen-off continue); by
        // the time we reach here a fresh shell connect in the FULL OS has already rebooted us, so this branch
        // only runs in the residual cases the safety check bails on: already in server-Solo, an in-flight OTA,
        // or a crash-boot fallback. There the auto-handoff toggle decides whether the panel shows the watch.
        int clients = nucleo_remote_enabled() ? nucleo_ws_shell_count() : 0;
        // An in-flight OTA forces listening mode too (frees the 32 KB canvas), even with no shell client and
        // even if the auto-handoff toggle is off — a flash is the heaviest download and needs that contiguous block.
        bool listen = clients > 0 || s_force_listen;
        if (listen) {
            remote_gone_ms = 0;
            if (!s_remote) { enter_remote(clients); last_act = now; }   // give the first face its full SCREEN_OFF_MS window (else a connect >SCREEN_OFF_MS after the last local key blanks it instantly)
            else if (clients != s_remote_clients) { s_remote_clients = clients; s_remote_force = true; }
        } else if (s_remote) {
            if (remote_gone_ms == 0) remote_gone_ms = now;
            if (now - remote_gone_ms >= REMOTE_GRACE_MS) exit_remote();
        }
        if (s_remote) {
            // Smartwatch monitor: TAB (or Left/Right) flips RAM <-> CPU face; otherwise just refresh
            // the live values at ~3 Hz (the signature gate blits only when a number changed).
            // Zero-cost smart nav: TAB / arrows page, number keys 1..N jump straight to a face, and
            // after 30 s of no input the watch drifts back to its CONNECTION home (ambient behaviour).
            nucleo_key_t rk = nucleo_kbd_read();
            if (rk.key != NK_NONE) { last_remote_input = now; last_act = now; }
            if (now - focus_chk >= 3000) { focus_chk = now; web_focus_update(); }  // key/signal added mid-session?
            if      (rk.key == NK_TAB || rk.key == NK_RIGHT) remote_set_face(s_remote_face + 1);
            else if (rk.key == NK_LEFT)                      remote_set_face(s_remote_face - 1);
            else if (rk.key == NK_CHAR && rk.ch >= '1' && rk.ch <= '0' + NFACES) remote_set_face(rk.ch - '1');
            if (s_remote_face != FACE_INFO && now - last_remote_input >= 30000) remote_set_face(FACE_INFO);
            // !s_voice_dark: a PTT on the device blanks the watch and frees its canvas for the recognizer —
            // don't re-acquire/redraw it here mid-session (it would starve the recognizer's contiguous block).
            if (!s_voice_dark && !s_disp_off && (s_remote_force || now - last_remote >= 300)) { last_remote = now; remote_monitor_render(); }
            vTaskDelay(pdMS_TO_TICKS(80));   // poll TAB responsively; render stays gated to ~3 Hz + signature
            continue;
        }

        // A key read ahead while coalescing a drag (below) and not part of it: it is the next key, in order.
        static nucleo_key_t s_held = { NK_NONE, 0 };
        nucleo_key_t nk = s_held.key != NK_NONE ? s_held : nucleo_kbd_read();
        s_held = nucleo_key_t{ NK_NONE, 0 };
        // A text field has the focus: bare ; . , / are the characters they print, not arrows (nor the Left that
        // closes the app). Fn/Ctrl + the key stays the arrow.
        if (s_active >= 0 && s_app_typing && !s_gamefront && s_app_typing()) nucleo_kbd_legend_typed(&nk);
        if (nk.key != NK_NONE) {
            last_act = now;                      // any key counts as activity (resets the idle screen-off timer)
            // Capture: Fn+P is an OS-wide screenshot -> a real full-frame image in /data/Screenshots
            // (EVERYWHERE, games included — it used to save only a tiny cover for games, so "screenshot"
            // seemed broken in a game). While a game is foreground, Ctrl+P (or a plain 'C') instead
            // refreshes THAT game's carousel cover -> /data/GameShots/<id>.bmp, overwriting the old one.
            // Ctrl+P is the primary binding: games routinely use letter keys for play, so a bare 'C'
            // gets eaten by gameplay — the Ctrl modifier keeps the cover gesture unambiguous. Saved after
            // the next composite (the canvas holds the clean frame). Key consumed; a toast confirms.
            const nucleo_app_def_t *cap_def = active_def();
            bool cap_in_game = (cap_def && cap_def->category && !strcmp(cap_def->category, "Games"));
            unsigned cap_mods = nucleo_kbd_mods();
            bool cap_is_p    = (nk.ch == 'p' || nk.ch == 'P' || nk.ch == 0x10);   // Ctrl+P may arrive as DLE (0x10)
            bool cap_fnp     = (cap_mods & NK_MOD_FN)   && cap_is_p;              // Fn+P   -> OS-wide screenshot
            bool cap_ctrlp   = (cap_mods & NK_MOD_CTRL) && cap_is_p;              // Ctrl+P -> game carousel cover
            bool cap_cover   = cap_in_game && (cap_ctrlp || nk.ch == 'c' || nk.ch == 'C');
            if (nk.key == NK_CHAR && (cap_cover || cap_fnp)) {
                if (cap_cover) s_cover_req = true; else s_shot_req = true;   // in-game cover (Ctrl+P/'C') vs Fn+P screenshot
                // Two screens: the external panel too, as <shot>_2.bmp. It cannot be read back, so the app's next
                // whole frame is written while it is composed (lg::capture): repaint everything now.
                if (cap_fnp && nucleo_app_two_screens()) {
                    char nm[32], p[96]; gameshots_name(nm, sizeof nm);
                    mkdir(NUCLEO_SD_MOUNT "/data", 0775); mkdir(NUCLEO_SD_MOUNT "/data/Screenshots", 0775);
                    snprintf(p, sizeof p, NUCLEO_SD_MOUNT "/data/Screenshots/%s_2.bmp", nm);
                    lg::capture(p);
                    nucleo_app_force_repaint();
                }
                s_dirty = true;
            } else if (s_torch) {                // flashlight overlay is up — any key turns it off
                ESP_LOGW("torch", "key %d ch %d dismisses", nk.key, (int)nk.ch);
                torch_off();
            } else if (s_notify_show) {           // a reminder banner is up — any key dismisses it
                s_notify_show = false; d.fillScreen(BG); s_dirty = true; s_chrome_dirty = true; s_hint_dirty = true;
            } else if (nk.key == NK_TAB) {
                // A foreground app may claim TAB for its own overlay (e.g. ANIMA settings);
                // otherwise TAB toggles the global Control Center.
                if (!s_control_center && s_app_tab) { s_app_tab(); s_dirty = true; }
                else {
                    s_control_center = !s_control_center; s_dirty = true; s_chrome_dirty = true; s_hint_dirty = true;
                    if (s_control_center) {
                        launcher_render_control_center_open();
                        launcher_render_control_center_invalidate();   // it lands over another screen: paint it whole
                        // Direct-draw apps release the 32 KB canvas; the CC needs it for flicker-free
                        // composite. The app won't draw while the CC is up, so borrow the canvas now
                        // and give it back when the CC closes (s_cc_canvas_borrowed tracks the loan).
                        if (s_app_direct) s_cc_canvas_borrowed = nucleo_screen_acquire();
                    } else {
                        launcher_render_control_center_close();
                        if (s_cc_canvas_borrowed) { nucleo_screen_release(); s_cc_canvas_borrowed = false; }
                        d.fillScreen(BG);
                    }
                }
            } else if (s_control_center) {
                // The panel owns every key while up (Back closes it). Codes: CC_CLOSE (2), CC_SCREEN_OFF (3),
                // CC_LAUNCH (4, app id from _launch_id()), CC_TORCH (5); CC_REDRAW (1) repaints.
                int r = launcher_render_control_center_key(nk.key, nk.ch);
                if (r >= 2) {
                    s_control_center = false; launcher_render_control_center_close();
                    if (s_cc_canvas_borrowed) { nucleo_screen_release(); s_cc_canvas_borrowed = false; }
                    d.fillScreen(BG); s_dirty = true; s_chrome_dirty = true; s_hint_dirty = true;   // repaint what's underneath
                }
                if (r == 3) {
                    // Backlight fully OFF (the app-level setter floors at 10% on purpose, so go to the panel
                    // driver). s_brightness is untouched, so the wake key restores the exact level.
                    pm_off();
                }
                else if (r == 4) { const char *lid = launcher_render_control_center_launch_id(); if (lid) nucleo_app_launch_id(lid); }
                else if (r == 5) torch_on();
                else if (r == 1) s_dirty = true;
            } else if (s_gamefront) {
                // GameFront owns input while up (s_active is still -1). It returns an id to launch.
                char gid[40];                        // a store id is up to 32 characters
                int r = gamefront_key(nk.key, nk.ch, gid, sizeof gid);
                // A held arrow queues keys faster than a cover decodes: apply every queued step, render once.
                for (int q = 0; q < 8 && r == GF_REDRAW; q++) {
                    nucleo_key_t more = nucleo_kbd_read();
                    if (more.key == NK_NONE) break;
                    r = gamefront_key(more.key, more.ch, gid, sizeof gid);
                    if (r == GF_NONE) r = GF_REDRAW;
                }
                if (r == GF_CLOSE)       { s_gamefront = false; d.fillScreen(BG); s_dirty = true; s_chrome_dirty = true; s_hint_dirty = true;
                                           launcher_render_companion_invalidate();   // two screens: the launcher's companion returns
                                           if (nucleo_surface_large() && launcher_render_companion_changed()) nucleo_extdisp_draw_internal(companion_cb); }
                else if (r == GF_LAUNCH) {
                    // A cartridge rides the "open with" handoff to its emulator (across the Solo reboot too).
                    const char *rom = gamefront_launch_file();
                    snprintf(s_open_file, sizeof s_open_file, "%s", rom ? rom : "");
                    s_gamefront = false; s_gf_return = true; launch_by_id(gid);
                }
                else if (r == GF_REDRAW) s_dirty = true;
            } else if (s_active == -1) {
                // The LIST always animates on a key (s_dirty inside handle_launcher) — it's buffered, one
                // blit, no flicker. The CHROME (top/bottom bars) is drawn DIRECT, so mark it dirty ONLY when
                // its content really changed (category/filter/Wi-Fi/hint) — not on every scroll key, which
                // re-wiped the static bars and flickered. ANTI-FLICKER.md rule 69.
                handle_launcher(nk.key, nk.ch);
                // A drag queues a key per few px: apply every queued step, paint once (as for apps below).
                for (int q = 0; q < 24 && nk.key == NK_CHAR && (nk.ch == NUCLEO_TOUCH_VIEW_BACK || nk.ch == NUCLEO_TOUCH_VIEW_FWD); q++) {
                    nucleo_key_t more = nucleo_kbd_read();
                    if (more.key == NK_NONE) break;
                    if (more.key != NK_CHAR || (more.ch != NUCLEO_TOUCH_VIEW_BACK && more.ch != NUCLEO_TOUCH_VIEW_FWD)) { s_held = more; break; }
                    handle_launcher(more.key, more.ch);
                }
                if (launcher_render_chrome_changed()) s_chrome_dirty = true;
                // Two screens: the Cardputer's companion follows the focus at once (what is selected, the keys
                // that work now), not on the next 1 Hz tick. Repainted only when its signature moved.
                if (nucleo_surface_large() && s_active == -1 && !s_gamefront && launcher_render_companion_changed())
                    nucleo_extdisp_draw_internal(companion_cb);
            } else if (nk.key == NK_BACK || nk.key == NK_LEFT) {
                // The app may intercept Back/Left (e.g. ANIMA's sheet returns to its chat); only
                // close to the launcher when it doesn't consume the key.
                if (!(s_app_back && s_app_back(nk.key))) close_app();
            } else {
                const nucleo_app_def_t *def = active_def(); if (def && def->on_key) def->on_key(nk.key, nk.ch);
                // A drag on a view-scroll list queues one key per few px, faster than a frame is painted: apply
                // every queued step now and paint once, so the list keeps up with the finger. A different key
                // read here waits in s_held and is handled next, exactly as if it had not been read.
                const bool view = nk.key == NK_CHAR && (nk.ch == NUCLEO_TOUCH_VIEW_BACK || nk.ch == NUCLEO_TOUCH_VIEW_FWD);
                for (int q = 0; view && def && def->on_key && q < 24; q++) {
                    nucleo_key_t more = nucleo_kbd_read();
                    if (more.key == NK_NONE) break;
                    if (more.key != NK_CHAR || (more.ch != NUCLEO_TOUCH_VIEW_BACK && more.ch != NUCLEO_TOUCH_VIEW_FWD)) { s_held = more; break; }
                    def->on_key(more.key, more.ch);
                }
            }
        }
        
        bool voice_active = nucleo_voice_is_listening();
        static bool s_voice_was_active = false;
        if (voice_active != s_voice_was_active) {
            s_voice_was_active = voice_active;
            s_dirty = true;
            if (!voice_active) { d.fillScreen(BG); s_chrome_dirty = true; s_hint_dirty = true; }
        }
        if (voice_active && now - last_tick >= 100) s_dirty = true; // force animation update

        // Voice result toast: a PTT recognized locally otherwise ONLY speaks its answer (silent
        // without the TTS pack) and shows nothing. Surface it on-screen. Polled because the engine
        // can't push to a native consumer. Skipped while remote (the web client owns the UI), in
        // test mode (the Voce console renders results itself), and for a successful app launch
        // (the app opening is the feedback). One toast per dispatch, via the seq counter.
        static uint32_t s_voice_res_seen = 0;
        if (!s_remote && !voice_active && !nucleo_voice_test_mode()) {
            nucleo_voice_result_t vr;
            if (nucleo_voice_last_result(&vr) && vr.seq != s_voice_res_seen) {
                s_voice_res_seen = vr.seq;
                bool launched_ok = (vr.action == ANIMA_ACT_LAUNCH) && vr.launched;
                if (!launched_ok) {
                    char body[96];
                    if (!vr.matched)
                        snprintf(body, sizeof body, TR("Non ho capito: %.40s", "Didn't catch that: %.40s"), vr.sentence);
                    else if (vr.action == ANIMA_ACT_LAUNCH)
                        snprintf(body, sizeof body, TR("App non trovata: %.40s", "App not found: %.40s"), vr.reply);
                    else
                        snprintf(body, sizeof body, "%.80s", vr.reply[0] ? vr.reply : vr.sentence);
                    nucleo_notify_post(TR("Voce", "Voice"), body);
                }
            }
        }

        // A language change from the WEB (POST /api/lang, applied on the httpd task) flips the native
        // flag but cannot repaint the screen from that task. Detect it here and force the launcher home
        // to repaint so the on-TFT UI follows the new language live. One counter compare per loop; acts
        // only on an actual change, and only touches the launcher (a running app repaints on re-enter).
        if (nucleo_i18n_gen() != s_lang_gen) {
            s_lang_gen = nucleo_i18n_gen();
            if (s_active == -1) { s_chrome_dirty = true; s_hint_dirty = true; s_dirty = true; }
        }

        if (now - last_tick >= 200) {
            last_tick = now;
            // !s_voice_dark: across the whole PTT session the back-buffer is freed, so an app's on_tick
            // must not draw (it would re-acquire the 32 KB canvas and starve the recognizer). This spans
            // the async dispatch tail AFTER button release too, not just while GO is held.
            if (!s_control_center && !s_notify_show && !s_torch && !s_voice_dark) {
                const nucleo_app_def_t *def = active_def();
                if (def && def->on_tick) def->on_tick();      // foreground apps tick ~5x/s
            }
        }
        // Once-a-second refresh: the launcher chrome (clock digits) or the Control Center status strip
        // (clock, battery, link, hotspot) — the panel repaints only when its content signature changed,
        // so a static panel is never re-blitted. Suppressed during PTT.
        if (!s_torch && !s_voice_dark && now - last_clock >= 1000) {
            last_clock = now;
            if (s_control_center) { if (launcher_render_control_center_tick()) s_dirty = true; }
            // Launcher home: tick only the clock digits in place — repainting the whole chrome
            // every second flashed all three bars black. Skip while the list is mid-scroll so
            // the direct write can't race the band blit.
            else if (s_active == -1 && !s_gamefront && !s_chrome_dirty && !s_dirty) launcher_render_clock_tick();
            if (nucleo_surface_large() && !s_gamefront && s_active == -1 && launcher_render_companion_changed()) nucleo_extdisp_draw_internal(companion_cb);
        }

        // Smooth-scroll toward the focused row (the only animation). Suppressed during the PTT session
        // (launcher_render_step_scroll composites into the back-buffer = re-acquires the freed canvas).
        if (s_active == -1 && !s_gamefront && !s_control_center && !s_torch && !s_voice_dark && launcher_render_step_scroll()) s_dirty = true;
        if (s_control_center && !s_torch && !s_voice_dark && launcher_render_control_center_animating()) s_dirty = true;   // CC scroll easing
        if (s_gamefront && !s_control_center && !s_torch && !s_voice_dark && gamefront_step()) s_dirty = true;   // the walk for cartridges

        if (nucleo_extdisp_take_repaint()) nucleo_app_force_repaint();   // the calibration screen covered the panel

        // The system bar (Back + the app's name) over a store app on the panel: built-ins draw their own Back
        // (lg::header / lg::back); a native module from the store gets the bar unless it declares NAP_FLAG_NO_HUD.
        {
            static const char *s_hud_for = nullptr;
            const nucleo_app_def_t *fg = s_active >= 0 ? &s_apps[s_active] : nullptr;
            const bool hud = fg && fg->on_draw_large && nucleo_surface_large() && nucleo_store_app_is_native(fg->id) &&
                             nucleo_native_loaded()[0] && !strcmp(nucleo_native_loaded(), fg->id) &&
                             !(nucleo_native_flags() & 0x0002u /* NAP_FLAG_NO_HUD */);
            // NAP_FLAG_AUTO_HUD: the same bar, shown only on a tap and gone 3 s later (a game wants the panel whole).
            const bool autohud = hud && (nucleo_native_flags() & 0x0004u /* NAP_FLAG_AUTO_HUD */);
            const char *want = hud ? fg->id : nullptr;
            if (!nucleo_surface_large()) s_hud_for = nullptr;      // leaving the large surface took the bar away
            if (want != s_hud_for) {
                bool resized = autohud ? nucleo_extdisp_set_hud_auto(fg->name, fg->color)
                                       : (nucleo_extdisp_set_hud_auto(nullptr, 0),
                                          nucleo_extdisp_set_hud(hud ? fg->name : nullptr, fg ? fg->color : 0));
                if (resized) {                                      // the surface changed size
                    d.fillScreen(BG);
                    nucleo_app_force_repaint();
                }
                s_hud_for = want;
            }
        }

        // Primary surface. Only the launcher home lays itself out at 320x240 so far: it takes the large surface
        // whenever an external panel can host it, and every other screen (apps, Control Center, GameFront,
        // overlays) runs compact. No external panel = never large, nothing to do. A switch repaints all.
        if (!s_disp_sleep) {
            const nucleo_app_def_t *fg = s_active >= 0 ? &s_apps[s_active] : nullptr;
            bool want_large = (s_active == -1 || (fg && fg->on_draw_large)) && !(s_control_center && s_active >= 0) && !s_notify_show && !s_torch &&
                              !voice_active && !s_voice_dark && !s_remote;
            if (nucleo_surface_set_large(want_large)) {
                // Wipe the panel once at the switch: the new layout repaints only its own regions, so
                // whatever the old one left outside them (the mirrored Control Center over an app, its
                // letterbox) would otherwise stay on the external panel as a ghost.
                d.fillScreen(BG);
                s_dirty = true; s_chrome_dirty = true; s_hint_dirty = true; s_repaint_gen++;
                launcher_render_companion_invalidate();
                gamefront_invalidate();
                if (want_large && !s_gamefront && s_active == -1 && launcher_render_companion_changed()) nucleo_extdisp_draw_internal(companion_cb);
                if (s_control_center) launcher_render_control_center_invalidate();
            }
        }

        bool fg_taken = false;   // did the foreground-app branch own the screen this iteration? (idle-reblit guard)
        // An overlay above the Control Center owns the panel this frame (PTT, torch, voice, reminder): the
        // CC's direct-draw snapshot no longer matches the screen, so its next paint must be a full one.
        if (s_control_center && (s_voice_dark || s_torch || voice_active || s_notify_show)) launcher_render_control_center_invalidate();
        if (s_voice_dark) {
            // PTT low-power capture: the panel is off and the 32 KB back-buffer is freed for the
            // recognizer (held across the async dispatch tail too). Draw NOTHING — never fall through
            // to a branch that would re-acquire the canvas and starve the engine of its contiguous
            // block. The ready chime + end beep are the feedback; the panel returns after the beep.
            s_dirty = false;
        } else if (s_torch) {
            // Flashlight overlay: a single full-panel blit, then idle until a key/tap dismisses it.
            if (s_dirty) { s_dirty = false; d.fillScreen(s_torch_col); }
        } else if (voice_active) {
            if (s_dirty) { s_dirty = false; draw_voice_overlay(); }   // overlay paints DIRECT to d (no back-buffer)
        } else if (s_notify_show) {
            if (s_dirty) { s_dirty = false; draw_notify_banner(); }
        } else if (s_control_center) {
            if (s_dirty) { s_dirty = false; launcher_render_control_center(); }
        } else if (s_gamefront) {
            // The Games gallery composes its whole screen with lg::frame (strips of the shared canvas), on a key
            // only; a picture is unpacked once per selection and then streamed from the card.
            if (s_dirty) { s_dirty = false; gamefront_render(); }
        } else if (s_active == -1) {
            // Chrome is static during a scroll -> draw it directly, only when it changes. The
            // scrolling list band composites into the shared back-buffer and blits once.
            if (s_chrome_dirty) { s_chrome_dirty = false; launcher_render_update_chrome(); launcher_render_chrome(); }
            if (s_dirty) { s_dirty = false; launcher_render_list(); }
        } else {
            // A foreground app owns the content area. Composite its whole frame into the shared
            // back-buffer and blit once (no cleared-then-redrawn flicker). The buffer persists
            // across launcher<->app transitions, so nothing re-allocates here. Only the blocking
            // media modals (video/music) release it for the decoder, then draw direct.
            fg_taken = true;
            // The app is regaining the screen (launcher / overlay / modal owned it last frame): the
            // panel no longer matches what it last drew. Buffered apps get force=true below; apps that
            // repaint incrementally on the direct path watch this counter to invalidate their cache.
            if (!s_fg_was_fg) s_repaint_gen++;
            const nucleo_app_def_t *def = active_def();
            // Live apps (mic spectrum) drive their own data source: poll it every loop (~50 Hz) and
            // ask for a blit ONLY when a new frame actually arrived, so the full-frame composite+push
            // runs at the data rate (~31 Hz), not the loop rate. Blitting duplicate frames at 50 Hz is
            // exactly the cadence redraw ANTI-FLICKER.md #4 forbids. Null for ordinary apps (no change).
            if (s_app_poll && s_app_poll()) s_dirty = true;
            if (s_dirty && def && def->on_draw_large && nucleo_surface_large()) {
                // Two screens: the large view natively on the external panel, the compact one (keyboard-side
                // controls) on the Cardputer. Same shared canvas for the compact frame, no extra RAM.
                s_dirty = false;
                if (!s_fg_was_fg) s_repaint_gen++;
                M5Canvas *cv = s_app_direct ? nullptr : nucleo_screen();
                if (cv) {
                    nucleo_app_set_gfx(cv);
                    cv->fillSprite(BG);
                    if (def->on_draw) def->on_draw();       // the Cardputer's summary (no touch there)
                    nucleo_app_set_gfx(nullptr);
                    uint32_t h = fg_canvas_hash(cv);         // pushed only when it changed: no re-send per key
                    static uint32_t s_compact_hash = 0;
                    if (h != s_compact_hash || !s_fg_was_fg) {
                        s_compact_hash = h;
                        s_compact_cv = cv;
                        nucleo_extdisp_draw_internal(compact_cb);
                        s_compact_cv = nullptr;
                    }
                } else if (s_app_direct && def->on_draw && def->on_draw != def->on_draw_large) {
                    // (an app whose one painter serves both screens - ANIMA - draws its compact frame itself: calling it
                    // here too spent its dirty flags on the small panel and repainted the large one whole: flicker)
                    s_compact_def = def;
                    nucleo_extdisp_draw_internal(compact_direct_cb);
                    s_compact_def = nullptr;
                }
                d.startWrite();
                def->on_draw_large();
                d.endWrite();
                nucleo_extdisp_hud_redraw();       // the on-demand bar, if showing, stays on top of what was drawn
            } else if (s_dirty) {
                s_dirty = false;
                // Apps that freed the canvas (ANIMA) pin direct draw: don't lazily re-acquire the
                // 32 KB buffer here — that would reclaim the RAM the app gave to its index/worker.
                M5Canvas *cv = s_app_direct ? nullptr : nucleo_screen();
                if (cv) {
                    nucleo_app_set_gfx(cv);                     // route on_draw into the canvas
                    cv->fillSprite(BG);
                    nucleo_touch_clear();
                    if (def && def->on_draw) def->on_draw();
                    nucleo_touch_commit();
                    nucleo_app_set_gfx(nullptr);                // back to the real display

                    // Pending capture (Fn+P / 'C'): the canvas now holds exactly the CLEAN frame on
                    // screen (no overlay yet). Save it FIRST so the toast pill never leaks into the
                    // saved image, then arm a non-blocking confirm toast (no frozen preview).
                    if (s_shot_req) {                              // Fn+P -> real full-frame screenshot, always
                        s_shot_req = false;
                        char nm[32]; gameshots_name(nm, sizeof nm);
                        s_shot_toast_ok = gameshots_save_canvas(nm);
                        s_shot_toast_until = now + 1200;
                    }
                    if (s_cover_req) {                             // 'C' in a game -> refresh its carousel cover
                        s_cover_req = false;
                        s_shot_toast_ok = (def && def->id && def->id[0]) ? gameshots_canvas_cover(def->id) : false;
                        s_shot_toast_until = now + 1200;
                    }
                    // Keep each game's carousel cover fresh from LIVE gameplay — but capture ONCE per session
                    // (~8 s in, past the opening menu), NOT every few seconds. The old 6 s cadence did a
                    // synchronous SD write mid-fight, a periodic hitch that read as "it keeps taking
                    // screenshots". Statics reset on each game's Solo-boot relaunch, so covers still refresh.
                    if (def && def->category && !strcmp(def->category, "Games") && def->id && def->id[0]) {
                        static int64_t s_cover_at = 0; static bool s_cover_done = false;
                        if (!s_cover_done) {
                            if (s_cover_at == 0)          s_cover_at = now + 8000;   // arm once, let the menu pass
                            else if (now >= s_cover_at) { s_cover_done = true; gameshots_canvas_cover(def->id); }
                        }
                    }

                    // Non-blocking confirm toast: draw the pill OVER the live frame (after the save,
                    // so it isn't captured). The game keeps running underneath; this just overlays it.
                    bool toast = s_shot_toast_until && now < s_shot_toast_until;
                    if (toast) {
                        draw_shot_toast(cv, s_shot_toast_ok);
                        // draw_shot_toast leaves Font2 on the canvas; fillSprite does NOT reset GFX
                        // state, so the next game on_draw that print()s without setFont() would render
                        // oversized. Reset to the default font/size after the overlay.
                        cv->setFont(&fonts::Font0); cv->setTextSize(1);
                    }

                    // Idle-reblit guard: skip the SPI push when this frame is byte-identical to the last
                    // one we pushed (a static menu / paused / game-over screen whose poll keeps firing).
                    // Force it the frame the app regains the screen (was_fg false) or while the toast is
                    // overlaid (the pill must reach the panel even on an otherwise-static frame).
                    uint32_t h = fg_canvas_hash(cv);
                    bool force = !s_fg_was_fg || toast || s_fg_direct_last;
                    s_fg_direct_last = false;
                    if (force || h != s_fg_last_hash) {
                        s_fg_last_hash = h;
                        // Push only the bands that changed (fullscreen apps reclaim the hint rows). Unchanged
                        // regions are never re-sent, so the static parts of an animating screen can't tear.
                        blit_dirty_bands(cv, s_app_fullscreen ? H : (H - HINT), force);
                    }
                } else if (def && def->on_draw) {
                    // Canvas unavailable while a foreground app is LIVE. On a fragmented heap the
                    // lazy 400 ms retry can fail forever (nothing ever frees a 32 KB run), stranding
                    // the app on the flickering direct path for the rest of the session. Actively
                    // help it: about every 2 s, stand the ANIMA L1 index down (~24 KB, reloads
                    // lazily from SD on the next query — same lever enter_remote pulls) and retry.
                    if (!s_app_direct) {
                        static int64_t s_heal_at = 0;
                        if (now >= s_heal_at) {
                            s_heal_at = now + 2000;
                            nucleo_anima_l1_unload_if_idle();
                            if (nucleo_screen_acquire()) { s_dirty = true; continue; }   // healed: recomposite buffered
                        }
                    }
                    // Canvas unavailable (a background decoder holds the RAM): draw direct. App
                    // draws already clear their own region (app_ui_title/app_ui_list fillRect), so
                    // no extra clear here — that double-clear was visible flicker. Batch the whole
                    // repaint into ONE SPI transaction so the clear→text gap is as short as possible.
                    if (!s_fg_direct_last) { s_fg_direct_last = true; s_repaint_gen++; }   // buffered -> direct: re-sync
                    d.startWrite();
                    nucleo_touch_clear();
                    def->on_draw();
                    nucleo_touch_commit();
                    d.endWrite();
                    // Direct-draw screen (ANIMA, or any app that freed the canvas): the frame is on the
                    // PANEL, so grab it from there — works even in Solo boot (no httpd, no canvas), as a
                    // local SD write. Read it later over Wi-Fi via /api/fs once back at the launcher.
                    if (s_shot_req) {                              // Fn+P -> real full-frame screenshot from the panel
                        s_shot_req = false;
                        char nm[32]; gameshots_name(nm, sizeof nm);
                        bool ok = gameshots_save_panel(nm);
                        nucleo_notify_post("Screenshot", ok ? "Saved" : "Capture failed");
                    }
                    if (s_cover_req) {                             // Ctrl+P/'C' cover — canvas is freed here, so read the PANEL
                        s_cover_req = false;                       // (panel_cover un-swaps the readback bytes -> correct colours)
                        bool ok = (def && def->id && def->id[0]) ? gameshots_panel_cover(def->id) : false;
                        nucleo_notify_post("Screenshot", ok ? TR("Cover salvata", "Cover saved") : TR("Cover non disponibile", "Cover unavailable"));
                    }
                }
                // The hint bar sits below the app's clipped blit, so the app frame never
                // touches it. Repaint it only when the hint text/colors actually changed —
                // not on every animation frame (e.g. ANIMA's "pensa…" spinner) which made the
                // footer flicker by clearing+redrawing it ~50x/s.
                if (s_hint_dirty && !s_app_fullscreen) { s_hint_dirty = false; launcher_render_hint_bar(); }
            }
        }
        s_fg_was_fg = fg_taken;   // remember for next iteration's idle-reblit force decision
        {   // the second screen's screenshot (Fn+P on two screens) finished, or never got a frame to ride on
            const int cs = lg::capture_state();
            if (cs >= 2) nucleo_notify_post("Screenshot", cs == 2 ? TR("Secondo schermo salvato", "Second screen saved")
                                                                    : TR("Secondo schermo non catturabile", "Second screen not captured"));
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
