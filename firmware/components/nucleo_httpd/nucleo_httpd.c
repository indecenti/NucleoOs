#include "nucleo_httpd.h"
#include "nucleo_storage.h"
#include "nucleo_i18n.h"       // OS-wide language signal (settings.json -> ui.language), /api/lang
#include "nucleo_log.h"
#include "nucleo_registry.h"
#include "nucleo_webfs.h"
#include "nucleo_ws.h"
#include "nucleo_fsapi.h"
#include "nucleo_recorder.h"
#include "nucleo_ir.h"
#include "nucleo_gpio.h"
#include "nucleo_setup.h"
#include "nucleo_auth.h"
#include "nucleo_voice.h"
#include "nucleo_board.h"
#include "nucleo_fsprotect.h"   // /api/anima/act: a browser-decided create path must not touch system files
#include "esp_cpu.h"                   // esp_cpu_get_sp: stack left at a call, for the inline memory tiers
#include "freertos/idf_additions.h"    // pxTaskGetStackStart
#include "nucleo_anima.h"
#include "nucleo_tts.h"
#include "nucleo_smtp.h"     // SMTP-over-TLS sender for /api/mail/send
#include "smtp_proto.h"      // smtp_addr_valid() — recipient validation (header/command-injection guard)
#include "nucleo_mailcfg.h"  // NVS account store for /api/mail/accounts
#include "nucleo_eventbus.h"
#include "nucleo_guest.h"   // M5Launcher guest mode: no self-OTA, report the host in /api/status
#include "nucleo_arb.h"     // heavy-work arbiter: serialize outbound TLS so two fetches can't both OOM
#include "nucleo_power.h"   // real battery level for /api/status
#include "nucleo_imu.h"     // coarse motion sense (Cardputer ADV; no-op on the original) for /api/status
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>   // strcasecmp/strncasecmp (SSRF host classification)
#include <ctype.h>
#include <sys/stat.h>
#include <dirent.h>    // DIR/opendir/readdir — /api/evilportal/templates lists SD portals
#include <time.h>
#include "esp_log.h"
#include "esp_http_server.h"
#include "lwip/sockets.h"     // close() — we own socket teardown once we set config.close_fn
#include "lwip/ip4_addr.h"     // ip4addr_aton: classify IPv4 literals exactly as the resolver parses them
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_ota_ops.h"
#include "fwsig.h"           // release signatures: /api/ota only accepts signed images
#include "esp_app_desc.h"      // esp_app_get_description(): real firmware version/build for /api/diag
#include "esp_system.h"
#include "esp_chip_info.h"     // esp_chip_info(): silicon model/revision/cores for /proc/uname
#include "esp_partition.h"     // esp_partition_find/next: real flash partition table for /proc/partitions
#include "esp_http_client.h"   // /api/proxy: server-side page fetch (the browser app is same-origin -> no CORS)
#include "esp_crt_bundle.h"    // built-in TLS trust store, for proxying HTTPS
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"      // binary semaphore: httpd handler waits on the transient ANIMA worker
#include "esp_freertos_hooks.h"   // per-core idle hook: the CPU-load probe rides the idle loop (free cycles)
#include "cJSON.h"

static const char *TAG = "httpd";

// ---------------------------------------------------------------------------
// CPU-load probe (per core). Mechanism: register an idle hook on each core that
// increments a counter and returns false ("call me as fast as possible"). The
// hook only runs in cycles the core would otherwise spin away in its idle loop,
// so it steals nothing from real work — it just turns idle slack into a count.
// A 500 ms timer converts the count delta into counts/ms and tracks the highest
// rate ever seen per core as that core's "fully idle" baseline; load% is then
// 100*(1 - rate/peak), lightly smoothed. Self-calibrating, no Kconfig, ~nothing.
// ---------------------------------------------------------------------------
#ifdef CONFIG_FREERTOS_NUMBER_OF_CORES
#define NUCLEO_CPU_CORES CONFIG_FREERTOS_NUMBER_OF_CORES
#else
#define NUCLEO_CPU_CORES portNUM_PROCESSORS
#endif

static volatile uint32_t s_idle_cnt[NUCLEO_CPU_CORES];   // bumped from each core's idle hook
static uint32_t          s_idle_prev[NUCLEO_CPU_CORES];  // last sample, timer-owned
static float             s_idle_peak[NUCLEO_CPU_CORES];  // max counts/ms = fully-idle baseline
static float             s_cpu_load[NUCLEO_CPU_CORES];   // 0..100, smoothed
static int64_t           s_cpu_prev_us;
static esp_timer_handle_t s_cpu_timer;

static bool idle_hook_cpu0(void) { s_idle_cnt[0]++; return false; }
#if NUCLEO_CPU_CORES > 1
static bool idle_hook_cpu1(void) { s_idle_cnt[1]++; return false; }
#endif

static void cpu_sample_cb(void *arg)
{
    int64_t now = esp_timer_get_time();
    float dt_ms = (now - s_cpu_prev_us) / 1000.0f;
    if (dt_ms <= 0.0f) return;
    s_cpu_prev_us = now;
    for (int c = 0; c < NUCLEO_CPU_CORES; c++) {
        uint32_t cur = s_idle_cnt[c];
        uint32_t d   = cur - s_idle_prev[c];   // wraps cleanly (unsigned)
        s_idle_prev[c] = cur;
        float rate = d / dt_ms;
        if (rate > s_idle_peak[c]) s_idle_peak[c] = rate;   // ratchet up to the true idle ceiling
        float load = s_idle_peak[c] > 0.0f ? 100.0f * (1.0f - rate / s_idle_peak[c]) : 0.0f;
        if (load < 0.0f) load = 0.0f; else if (load > 100.0f) load = 100.0f;
        s_cpu_load[c] = s_cpu_load[c] * 0.5f + load * 0.5f;   // one-pole smoothing
    }
}

static void cpu_probe_init(void)
{
    if (s_cpu_timer) return;   // once per boot, survives httpd stop/restart
    s_cpu_prev_us = esp_timer_get_time();
    esp_register_freertos_idle_hook_for_cpu(idle_hook_cpu0, 0);
#if NUCLEO_CPU_CORES > 1
    esp_register_freertos_idle_hook_for_cpu(idle_hook_cpu1, 1);
#endif
    const esp_timer_create_args_t a = { .callback = cpu_sample_cb, .name = "cpuload" };
    if (esp_timer_create(&a, &s_cpu_timer) == ESP_OK)
        esp_timer_start_periodic(s_cpu_timer, 500000);   // 500 ms cadence
}

// Public accessors so native on-device UI (the remote-session smartwatch monitor in
// nucleo_app) can show the same per-core load without duplicating the probe. Symbols
// resolve at final link; the native side declares them extern "C".
int nucleo_cpu_core_count(void) { return NUCLEO_CPU_CORES; }
int nucleo_cpu_load_pct(int core)
{
    if (core < 0 || core >= NUCLEO_CPU_CORES) return -1;
    int v = (int)(s_cpu_load[core] + 0.5f);
    return v < 0 ? 0 : (v > 100 ? 100 : v);
}

// GET /api/cpu -> per-core load snapshot for the System Monitor's CPU tab. Tiny + public,
// like /api/status: just the smoothed loads, an average, task count and clock.
static esp_err_t cpu_get(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);   // diagnostics -> paired only (System Monitor runs post-pairing)
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "uptime_s", esp_timer_get_time() / 1000000);
    cJSON_AddNumberToObject(root, "cores", NUCLEO_CPU_CORES);
    cJSON_AddNumberToObject(root, "freq_mhz", CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
    cJSON_AddNumberToObject(root, "tasks", uxTaskGetNumberOfTasks());
    cJSON *arr = cJSON_AddArrayToObject(root, "load");
    float sum = 0.0f;
    for (int c = 0; c < NUCLEO_CPU_CORES; c++) {
        float v = s_cpu_load[c];
        sum += v;
        cJSON_AddItemToArray(arr, cJSON_CreateNumber((double)((int)(v * 10 + 0.5f)) / 10.0));   // 1 decimal
    }
    cJSON_AddNumberToObject(root, "load_avg", (double)((int)(sum / NUCLEO_CPU_CORES * 10 + 0.5f)) / 10.0);

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_sendstr(req, out);
    cJSON_free(out);
    return ESP_OK;
}

// The single OS web server handle. Kept so nucleo_httpd_stop() can tear it down and free
// port 80 — the Evil Portal app (authorized captive-portal testing) needs to bind its own
// server there while running, then calls nucleo_httpd_start() again on exit to bring the OS
// web UI back. NULL while stopped.
static httpd_handle_t s_server = NULL;

// GET /api/status -> live OS snapshot (device, storage capacity, app count).
// SD-content state, for the web Updates tab (it has no other way to see the card). nucleo_sdcontent_*
// via extern (as sdc_diag/sdc_heap already are) to avoid a httpd->sdcontent REQUIRES edge. The status
// read touches the card (a few small stats), so cache it ~30 s: /api/status is polled every few seconds.
extern int  nucleo_sdcontent_status(void);          // nucleo_sdc_status_t (0 NO_SD..7 UNKNOWN); enum==int ABI
extern const char *nucleo_sdcontent_card_tag(void); // release the card's content is from ("" if unknown)
extern const char *nucleo_sdcontent_fw_tag(void);   // this firmware's x.y.z
extern bool nucleo_sdcontent_needed(void);          // card missing/partial/outdated for this firmware
extern bool nucleo_sdcontent_armed(void);           // a download is armed for the next boot
extern bool nucleo_ota_settled(void);   // main.c: a restart now keeps a freshly-OTA'd image (deferred confirm)
extern bool nucleo_ota_pending(void);   // main.c: the running image still waits for its confirm

static esp_err_t status_get(httpd_req_t *req)
{
    nucleo_storage_refresh();
    const nucleo_storage_info_t *st = nucleo_storage_info();

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "os", "NucleoOS");
    // Real running-image version, straight from the app descriptor (= PROJECT_VER, composed at build
    // time from firmware/version/* + git). Single source of truth — never a hand-edited literal.
    const esp_app_desc_t *app = esp_app_get_description();
    cJSON_AddStringToObject(root, "version", app ? app->version : "?");
    cJSON_AddStringToObject(root, "built", app ? app->date : "?");
    { extern bool nucleo_sdcontent_last_diag(char *, size_t);   // last SD-content install failure (persisted in NVS)
      char diag[80]; if (nucleo_sdcontent_last_diag(diag, sizeof diag)) cJSON_AddStringToObject(root, "sdc_diag", diag);
      extern bool nucleo_sdcontent_last_heap(char *, size_t);
      char hp[100]; if (nucleo_sdcontent_last_heap(hp, sizeof hp)) cJSON_AddStringToObject(root, "sdc_heap", hp); }
    // SD-content state for the web Updates tab (card version vs firmware, and whether an update is due),
    // cached ~30 s so frequent /api/status polls don't re-stat the card. The status enum is stable between
    // installs, so a stale-by-30s read is harmless; `armed` is read live (cheap NVS) so the tab reflects a
    // just-armed download at once.
    { static int64_t s_sdc_at; static int s_sdc_st = -1; static char s_sdc_card[24], s_sdc_fw[24];
      int64_t now = esp_timer_get_time();
      if (s_sdc_st < 0 || now - s_sdc_at > 30000000) {
          s_sdc_st = nucleo_sdcontent_status();
          snprintf(s_sdc_card, sizeof s_sdc_card, "%s", nucleo_sdcontent_card_tag());
          snprintf(s_sdc_fw, sizeof s_sdc_fw, "%s", nucleo_sdcontent_fw_tag());
          s_sdc_at = now;
      }
      cJSON *sd = cJSON_AddObjectToObject(root, "sdc");
      cJSON_AddNumberToObject(sd, "status", s_sdc_st);   // 0 no_sd,1 missing,2 partial,3 outdated,4 skipped,5 complete,6 manual,7 unknown
      cJSON_AddStringToObject(sd, "card", s_sdc_card);   // release on the card ("" if unknown)
      cJSON_AddStringToObject(sd, "fw", s_sdc_fw);       // this firmware's x.y.z
      cJSON_AddBoolToObject(sd, "needed", s_sdc_st >= 1 && s_sdc_st <= 3);   // missing|partial|outdated (= sdc_content_needed)
      cJSON_AddBoolToObject(sd, "armed", nucleo_sdcontent_armed()); }
    cJSON_AddNumberToObject(root, "uptime_s", esp_timer_get_time() / 1000000);
    // Which boot profile serves this request. "web" = the lean server-Solo a browser session hands off to:
    // httpd + auth only, the offline brain / voice / IR / recorder / calendar service are OFF to leave the
    // desktop the RAM — so clients can say that honestly instead of "the Cardputer is busy".
    { extern bool nucleo_app_solo_is_server(void);
      cJSON_AddStringToObject(root, "profile", nucleo_app_solo_is_server() ? "web" : "full"); }
    // Heap diagnostics. free_heap is "free right now"; the number that actually tells you
    // whether SRAM is tight is min_free_heap — the lowest the free pool has EVER dropped to
    // since boot (the true headroom watermark). largest_free_block vs free_heap reveals
    // fragmentation (a big gap = fragmented). MALLOC_CAP_INTERNAL is the scarce on-chip SRAM
    // (no PSRAM on this module), so it is the pool worth watching.
    cJSON_AddNumberToObject(root, "free_heap", heap_caps_get_free_size(MALLOC_CAP_DEFAULT));
    cJSON_AddNumberToObject(root, "min_free_heap", heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(root, "largest_free_block", heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));

    cJSON *storage = cJSON_AddObjectToObject(root, "storage");
    cJSON_AddBoolToObject(storage, "mounted", st->mounted);
    cJSON_AddStringToObject(storage, "fs", st->mounted ? st->fs_type : "?");
    cJSON_AddNumberToObject(storage, "total_bytes", st->total_bytes);
    cJSON_AddNumberToObject(storage, "free_bytes", st->free_bytes);
    cJSON_AddNumberToObject(storage, "error", st->mount_error);
    cJSON_AddStringToObject(storage, "error_name", esp_err_to_name(st->mount_error));

    cJSON *apps = cJSON_AddObjectToObject(root, "apps");
    cJSON_AddNumberToObject(apps, "installed", nucleo_registry_count());

    cJSON *net = cJSON_AddObjectToObject(root, "network");
    cJSON_AddStringToObject(net, "mode", nucleo_setup_mode());   // "sta" | "ap"
    // /api/status stays public for discovery, but the joined network's name is the user's data: only a
    // paired browser gets it (every reader of network.ssid is a post-pair app or the shell, sending the cookie).
    cJSON_AddStringToObject(net, "ssid", nucleo_auth_request_ok(req) ? nucleo_setup_ssid() : "");
    cJSON_AddStringToObject(net, "ip", nucleo_setup_ip());
    cJSON_AddBoolToObject(net, "time_synced", nucleo_setup_time_synced());
    cJSON_AddNumberToObject(net, "time", (double)time(NULL));     // epoch seconds (UTC)
    cJSON_AddStringToObject(net, "tz", nucleo_setup_tz_id());     // IANA zone the device shows local time in
    cJSON_AddNumberToObject(net, "tz_offset", nucleo_setup_tz_offset_min());   // minutes east of UTC, DST included

    // OTA snapshot so the Updates app can show the running slot + image state.
    cJSON *ota = cJSON_AddObjectToObject(root, "ota");
    const esp_partition_t *run = esp_ota_get_running_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    cJSON_AddStringToObject(ota, "running", run ? run->label : "?");
    cJSON_AddStringToObject(ota, "next", next ? next->label : "?");
    const char *sstr = "unknown";
    esp_ota_img_states_t ost;
    if (run && esp_ota_get_state_partition(run, &ost) == ESP_OK) {
        switch (ost) {
            case ESP_OTA_IMG_VALID:          sstr = "valid"; break;
            case ESP_OTA_IMG_PENDING_VERIFY: sstr = "pending"; break;
            case ESP_OTA_IMG_NEW:            sstr = "new"; break;
            case ESP_OTA_IMG_INVALID:        sstr = "invalid"; break;
            case ESP_OTA_IMG_ABORTED:        sstr = "aborted"; break;
            default:                         sstr = "undefined"; break;
        }
    }
    cJSON_AddStringToObject(ota, "state", sstr);
    // Hosted by M5Launcher: its bootloader + table, no A/B banks of ours -> no rollback, no self-OTA.
    bool hosted = nucleo_guest_hosted();
    cJSON_AddBoolToObject(ota, "rollback_enabled", !hosted);   // CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE (own bootloader only)
    cJSON_AddBoolToObject(ota, "self_update", nucleo_guest_self_ota_allowed());
    cJSON_AddStringToObject(ota, "host", hosted ? "m5launcher" : (nucleo_guest_layout_own() ? "standalone" : "other"));

    // Heavy-work arbiter: is a TLS/SD/heap job holding the single budget right now, and the
    // teardown heap-floor watermark. The shell shows a "busy" banner and leaves client-only apps
    // alone; a load test reads heap_free_min to confirm RAM never dipped below a safe floor.
    nucleo_arb_stat_t ab; nucleo_arb_snapshot(&ab);
    cJSON *arb = cJSON_AddObjectToObject(root, "arbiter");
    cJSON_AddBoolToObject(arb, "busy", ab.busy);
    cJSON_AddStringToObject(arb, "job", ab.job);
    cJSON_AddNumberToObject(arb, "held_ms", ab.held_ms);
    cJSON_AddNumberToObject(arb, "waiters", ab.waiters_fg + ab.waiters_bg);
    cJSON_AddNumberToObject(arb, "grants", ab.grants);
    cJSON_AddNumberToObject(arb, "denials", ab.denials);
    cJSON_AddNumberToObject(arb, "yields", ab.yields);
    cJSON_AddNumberToObject(arb, "heap_free_min", ab.heap_free_min);

    // Battery: real cell level off the ADC (nucleo_power). pct/mv are -1 when no reading is
    // available, so the web gauge can show "--" instead of a fabricated 100 %.
    cJSON *bat = cJSON_AddObjectToObject(root, "battery");
    cJSON_AddNumberToObject(bat, "pct", nucleo_power_battery_pct());
    cJSON_AddNumberToObject(bat, "mv", nucleo_power_battery_mv());

    // IMU (Cardputer ADV only): one accel read refreshes a coarse motion class so the OS / ANIMA know if
    // the device is at rest, in-hand, or moving. It's a blocking I2C transaction and /api/status is polled
    // by every tab/app, so cap it to ~4 Hz HERE (not inside nucleo_imu_sample, which the pedometer/dice
    // need at full loop rate); the cached class served between samples stays valid. No-op on the orig board.
    static uint32_t s_imu_last_ms = 0;   // httpd serves on one task, so a function-static is race-free here
    uint32_t imu_now = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    if (!s_imu_last_ms || (uint32_t)(imu_now - s_imu_last_ms) >= 250) { nucleo_imu_sample(); s_imu_last_ms = imu_now; }
    // External display on the ADV EXT header (nucleo_ui's extdisp; extern: no REQUIRES on nucleo_ui).
    {
        extern bool nucleo_extdisp_active(void); extern bool nucleo_extdisp_touch(void);
        extern const char *nucleo_extdisp_mode(void); extern const char *nucleo_extdisp_reason(void);
        cJSON *ext = cJSON_AddObjectToObject(root, "display_ext");
        cJSON_AddStringToObject(ext, "mode", nucleo_extdisp_mode());
        cJSON_AddBoolToObject(ext, "active", nucleo_extdisp_active());
        cJSON_AddBoolToObject(ext, "touch", nucleo_extdisp_touch());
        cJSON_AddStringToObject(ext, "reason", nucleo_extdisp_reason());
        extern const char *nucleo_extdisp_controller(void);
        extern void nucleo_extdisp_stats(unsigned *ext_tx, int *presses, int *last_x, int *last_y);
        unsigned tx; int presses, lx, ly;
        nucleo_extdisp_stats(&tx, &presses, &lx, &ly);
        cJSON_AddStringToObject(ext, "controller", nucleo_extdisp_controller());
        cJSON_AddNumberToObject(ext, "spi_tx", tx);
        cJSON_AddNumberToObject(ext, "touch_presses", presses);
        cJSON_AddNumberToObject(ext, "touch_x", lx);
        cJSON_AddNumberToObject(ext, "touch_y", ly);
    }

    cJSON *imu = cJSON_AddObjectToObject(root, "imu");
    bool imu_on = nucleo_imu_present();
    cJSON_AddBoolToObject(imu, "present", imu_on);
    if (imu_on) {
        cJSON_AddStringToObject(imu, "motion", nucleo_imu_motion_str());
        cJSON_AddStringToObject(imu, "orient", nucleo_imu_orient_str());
    }

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_sendstr(req, out);
    cJSON_free(out);
    return ESP_OK;
}

// Add one heap region's stats under `parent[key]`. On a no-PSRAM module the pool that matters
// is INTERNAL (scarce on-chip SRAM). `frag_pct` = 100*(1 - largest_free_block/total_free): how
// chopped-up the free pool is. A high value means we have bytes but no contiguous block — the
// exact failure mode behind "70 KB free yet a 32 KB alloc fails". `free_blocks` corroborates it.
static void add_heap_region(cJSON *parent, const char *key, uint32_t caps)
{
    multi_heap_info_t info;
    heap_caps_get_info(&info, caps);
    cJSON *r = cJSON_AddObjectToObject(parent, key);
    size_t total = info.total_free_bytes + info.total_allocated_bytes;
    cJSON_AddNumberToObject(r, "total_bytes", total);
    cJSON_AddNumberToObject(r, "free_bytes", info.total_free_bytes);
    cJSON_AddNumberToObject(r, "allocated_bytes", info.total_allocated_bytes);
    cJSON_AddNumberToObject(r, "largest_free_block", info.largest_free_block);
    cJSON_AddNumberToObject(r, "min_free_bytes", info.minimum_free_bytes);   // worst-case watermark since boot
    cJSON_AddNumberToObject(r, "free_blocks", info.free_blocks);
    cJSON_AddNumberToObject(r, "allocated_blocks", info.allocated_blocks);
    int frag = (info.total_free_bytes > 0)
        ? (int)(100 - (100ULL * info.largest_free_block) / info.total_free_bytes)
        : 0;
    cJSON_AddNumberToObject(r, "frag_pct", frag);
}

// GET /api/heap -> per-region heap diagnostics (fragmentation investigation). Read-only but
// paired-only: it fingerprints internal memory layout and isn't needed before pairing. INTERNAL is
// the scarce SRAM to watch on this no-PSRAM board; DMA is the subset usable for peripheral transfers;
// DEFAULT is what generic malloc() draws from.
static esp_err_t heap_get(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);   // memory-layout fingerprint -> paired only
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "uptime_s", esp_timer_get_time() / 1000000);
    add_heap_region(root, "internal", MALLOC_CAP_INTERNAL);
    add_heap_region(root, "dma",      MALLOC_CAP_DMA);
    add_heap_region(root, "default",  MALLOC_CAP_DEFAULT);
    // Min free bytes ever on THIS (httpd) task's stack — the cascade runs here, so after a knowledge
    // query this is the deepest L1 usage. Lets us size the stack with data (overflow -> panic) over WiFi.
    cJSON_AddNumberToObject(root, "httpd_stack_free_min", uxTaskGetStackHighWaterMark(NULL));

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, out);   // same-origin only: no CORS header (diagnostics aren't cross-origin readable)
    cJSON_free(out);
    return ESP_OK;
}

// --- /proc virtual filesystem ----------------------------------------------------------------
// A read-only, Unix-flavoured view of live system state served as plain text: `cat /proc/uptime`
// the way you would on Linux. Nothing is stored — each read formats the answer on the stack from
// counters we already keep (heap, cpu probe, uptime, net), so the RAM cost is zero beyond one small
// local buffer. It restates data that also lives in /api/* (status, cpu, heap) but in the shape a
// shell expects, which is what makes the device feel like a real OS instead of a web gadget.
//
// Nodes: /proc (index), version, uname, bootreason, uptime, loadavg, meminfo, cpuinfo, stat, mounts, net.
static esp_err_t proc_get(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);   // restates status/cpu/heap internals (version, partitions, meminfo) -> paired only
    // Path after the "/proc" prefix: "" or "/" -> directory index, "/<name>" -> a node.
    const char *p = req->uri + 5;        // skip "/proc"
    while (*p == '/') p++;               // tolerate "/proc/" and "/proc//uptime"

    char buf[768];   // sized for the largest node (/proc/partitions: one line per flash partition)
    int n = 0;
    long up_s = (long)(esp_timer_get_time() / 1000000);

    // Aggregate cpu load once (the probe smooths per-core load in s_cpu_load[]).
    float load_sum = 0.0f;
    for (int c = 0; c < NUCLEO_CPU_CORES; c++) load_sum += s_cpu_load[c];
    float load_avg = load_sum / NUCLEO_CPU_CORES;

    if (*p == '\0') {
        // Directory listing, like `ls /proc`.
        n = snprintf(buf, sizeof buf,
            "version\nuname\nbootreason\nuptime\nloadavg\nmeminfo\ncpuinfo\nstat\nmounts\npartitions\nnet\n");
    } else if (!strcmp(p, "version")) {
        const esp_app_desc_t *d = esp_app_get_description();
        n = snprintf(buf, sizeof buf, "NucleoOS version %s (%s) SMP cores=%d\n",
                     d ? d->version : "?", CONFIG_IDF_TARGET, NUCLEO_CPU_CORES);
    } else if (!strcmp(p, "uname")) {
        // Real `uname -a`: the running image's true build identity, straight from the linked app
        // descriptor + silicon info — no fabricated strings. Format: sysname nodename release
        // #project date time idf <ver> machine rev<n> cores=<n>.
        const esp_app_desc_t *d = esp_app_get_description();
        esp_chip_info_t ci; esp_chip_info(&ci);
        n = snprintf(buf, sizeof buf,
            "NucleoOS cardputer %s #%s %s %s idf %s %s rev%d cores=%d\n",
            d->version, d->project_name, d->date, d->time, d->idf_ver,
            CONFIG_IDF_TARGET, ci.revision, ci.cores);
    } else if (!strcmp(p, "bootreason")) {
        // Why the last boot happened — every real OS surfaces this (dmesg "Boot reason", `last
        // reboot`). On this board it is the first thing to check after a crash: PANIC/TASK_WDT vs
        // a clean POWERON/SW tells you if the firmware faulted or the user just power-cycled.
        const char *rs;
        switch (esp_reset_reason()) {
            case ESP_RST_POWERON:   rs = "POWERON";   break;
            case ESP_RST_EXT:       rs = "EXT";       break;
            case ESP_RST_SW:        rs = "SW";        break;
            case ESP_RST_PANIC:     rs = "PANIC";     break;
            case ESP_RST_INT_WDT:   rs = "INT_WDT";   break;
            case ESP_RST_TASK_WDT:  rs = "TASK_WDT";  break;
            case ESP_RST_WDT:       rs = "WDT";       break;
            case ESP_RST_DEEPSLEEP: rs = "DEEPSLEEP"; break;
            case ESP_RST_BROWNOUT:  rs = "BROWNOUT";  break;
            case ESP_RST_SDIO:      rs = "SDIO";      break;
            default:                rs = "UNKNOWN";   break;
        }
        n = snprintf(buf, sizeof buf, "%s\n", rs);
    } else if (!strcmp(p, "uptime")) {
        // Linux format: "<uptime> <idle>" in seconds (with hundredths). idle ~= time all cores
        // were not running tasks, derived from the load probe.
        double idle = (up_s) * (double)NUCLEO_CPU_CORES * (1.0 - load_avg / 100.0);
        if (idle < 0) idle = 0;
        n = snprintf(buf, sizeof buf, "%ld.00 %.2f\n", up_s, idle);
    } else if (!strcmp(p, "loadavg")) {
        // We have no 1/5/15-min decay, so report the instantaneous smoothed load three times,
        // then "running/total tasks" and the last pid-ish marker (uptime) — Linux field shape.
        double l = load_avg / 100.0;
        n = snprintf(buf, sizeof buf, "%.2f %.2f %.2f %d/%u %ld\n",
                     l, l, l, NUCLEO_CPU_CORES,
                     (unsigned)uxTaskGetNumberOfTasks(), up_s);
    } else if (!strcmp(p, "meminfo")) {
        // INTERNAL is the scarce on-chip SRAM (no PSRAM). Sizes in kB like Linux. "MemAvailable"
        // maps to the largest contiguous block — the number that actually predicts whether a big
        // alloc succeeds on this fragmentation-prone heap.
        size_t total = heap_caps_get_total_size(MALLOC_CAP_INTERNAL);
        size_t freeb = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
        size_t minfree = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
        n = snprintf(buf, sizeof buf,
            "MemTotal:       %8u kB\n"
            "MemFree:        %8u kB\n"
            "MemAvailable:   %8u kB\n"
            "MemMinFree:     %8u kB\n",
            (unsigned)(total / 1024), (unsigned)(freeb / 1024),
            (unsigned)(largest / 1024), (unsigned)(minfree / 1024));
    } else if (!strcmp(p, "cpuinfo")) {
        int off = 0;
        for (int c = 0; c < NUCLEO_CPU_CORES && off < (int)sizeof buf - 1; c++) {
            off += snprintf(buf + off, sizeof buf - off,
                "processor\t: %d\n"
                "model name\t: %s\n"
                "cpu MHz\t\t: %d\n"
                "load pct\t: %d\n\n",
                c, CONFIG_IDF_TARGET, CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
                (int)(s_cpu_load[c] + 0.5f));
        }
        n = off;
    } else if (!strcmp(p, "stat")) {
        n = snprintf(buf, sizeof buf,
            "tasks %u\n"
            "cores %d\n"
            "btime %ld\n"
            "load_avg %d\n",
            (unsigned)uxTaskGetNumberOfTasks(), NUCLEO_CPU_CORES,
            (long)time(NULL) - up_s, (int)(load_avg + 0.5f));
    } else if (!strcmp(p, "mounts")) {
        nucleo_storage_refresh();
        const nucleo_storage_info_t *st = nucleo_storage_info();
        n = snprintf(buf, sizeof buf,
            "%s /data %s %s 0 0\n",
            st->mounted ? "sdcard" : "none", st->mounted ? st->fs_type : "-",
            st->mounted ? "rw" : "unmounted");
    } else if (!strcmp(p, "partitions")) {
        // The internal flash as a block device: every partition with its type, offset and size,
        // and a "*" on the one we are running from. This is the device's real `/proc/partitions` —
        // it makes the OTA slot layout (ota_0/ota_1), NVS and the data partitions visible to a shell.
        const esp_partition_t *run = esp_ota_get_running_partition();
        int off = snprintf(buf, sizeof buf, "label            type  sub   offset     size  run\n");
        esp_partition_iterator_t it = esp_partition_find(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, NULL);
        while (it && off < (int)sizeof buf - 64) {
            const esp_partition_t *pt = esp_partition_get(it);
            off += snprintf(buf + off, sizeof buf - off, "%-16s %-4s 0x%02x 0x%06lx %7lu  %s\n",
                            pt->label, pt->type == ESP_PARTITION_TYPE_APP ? "app" : "data",
                            (unsigned)pt->subtype, (unsigned long)pt->address, (unsigned long)pt->size,
                            (run && pt->address == run->address) ? "*" : "");
            it = esp_partition_next(it);   // releases the current iterator and advances (NULL at end)
        }
        if (it) esp_partition_iterator_release(it);   // only if we stopped early (buffer full)
        n = off;
    } else if (!strcmp(p, "net")) {
        n = snprintf(buf, sizeof buf,
            "mode: %s\nssid: %s\nip: %s\ntime_synced: %d\n",
            nucleo_setup_mode(), nucleo_setup_ssid(), nucleo_setup_ip(),
            nucleo_setup_time_synced() ? 1 : 0);
    } else {
        httpd_resp_set_status(req, "404 Not Found");
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_sendstr(req, "No such /proc node\n");
        return ESP_OK;
    }

    if (n < 0) n = 0;
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_send(req, buf, n < (int)sizeof buf ? n : (int)sizeof buf - 1);
    return ESP_OK;
}

// GET /api/wifi/scan -> run an active scan and return the visible APs as
// {"networks":[{"ssid","rssi","channel","auth"}]}. Drives the same nucleo_setup_scan() the native
// Wi-Fi app uses (blocking ~1-2 s, results de-duped + sorted by RSSI, serialized so the two callers
// can't scan in parallel). Same-origin diagnostic like /api/status -> no auth gate, no CORS header.
static esp_err_t wifi_scan_get(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);   // triggers a radio scan (heavy, and can deauth soft-AP clients) + leaks nearby APs -> paired only
    int n = nucleo_setup_scan();
    cJSON *root = cJSON_CreateObject();
    cJSON *arr  = cJSON_AddArrayToObject(root, "networks");
    for (int i = 0; i < n; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "ssid",    nucleo_setup_scan_ssid(i));
        cJSON_AddNumberToObject(o, "rssi",    nucleo_setup_scan_rssi(i));
        cJSON_AddNumberToObject(o, "channel", nucleo_setup_scan_channel(i));
        cJSON_AddStringToObject(o, "auth",    nucleo_setup_scan_auth_label(i));
        cJSON_AddItemToArray(arr, o);
    }
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, out ? out : "{\"networks\":[]}");
    cJSON_free(out);
    return ESP_OK;
}

// GET /api/wifi/known -> saved networks (the multi-network store), most-preferred ordering not
// guaranteed; the web manager sorts client-side. Reveals SSID + priority + whether a password is
// stored (never the password itself). has_pass is false for a saved net recovered from the
// password-free SD mirror, so the UI asks for it instead of offering "keep the stored one".
// {"networks":[{"ssid","priority","current","has_pass"}],"mode":"sta|ap","ssid":"..."}. Auth-gated:
// it is user configuration, and join/forget below mutate the radio.
static esp_err_t wifi_known_get(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);
    const char *cur = nucleo_setup_ssid();
    cJSON *root = cJSON_CreateObject();
    cJSON *arr  = cJSON_AddArrayToObject(root, "networks");
    int n = nucleo_setup_net_count();
    for (int i = 0; i < n; i++) {
        const char *ss = nucleo_setup_net_ssid(i);
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "ssid", ss);
        cJSON_AddNumberToObject(o, "priority", nucleo_setup_net_priority(i));
        cJSON_AddBoolToObject(o, "current", cur[0] && !strcmp(ss, cur));
        cJSON_AddBoolToObject(o, "has_pass", nucleo_setup_net_has_password(ss));
        cJSON_AddItemToArray(arr, o);
    }
    cJSON_AddStringToObject(root, "mode", nucleo_setup_mode());
    cJSON_AddStringToObject(root, "ssid", cur);
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, out ? out : "{\"networks\":[]}");
    cJSON_free(out);
    return ESP_OK;
}

// POST /api/wifi/join {"ssid":"..","pass":".."} -> join now and remember it (blocking up to ~12 s).
// Empty/absent pass = open network. Auth-gated (mutates the radio + stores credentials).
static esp_err_t wifi_join_post(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);
    int blen = req->content_len;
    if (blen <= 0 || blen > 256) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_FAIL; }
    char body[257] = {0};
    int got = 0, r;
    while (got < blen) {
        r = httpd_req_recv(req, body + got, blen - got);
        if (r <= 0) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "recv"); return ESP_FAIL; }
        got += r;
    }
    cJSON *root = cJSON_Parse(body);
    if (!root) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad json"); return ESP_FAIL; }
    cJSON *cs = cJSON_GetObjectItem(root, "ssid");
    cJSON *cp = cJSON_GetObjectItem(root, "pass");
    if (!cJSON_IsString(cs) || !cs->valuestring[0]) {
        cJSON_Delete(root); httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing ssid"); return ESP_FAIL;
    }
    bool ok = nucleo_setup_join(cs->valuestring, cJSON_IsString(cp) ? cp->valuestring : "");
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    if (ok) {
        cJSON *res = cJSON_CreateObject();
        cJSON_AddBoolToObject(res, "ok", true);
        cJSON_AddStringToObject(res, "ip", nucleo_setup_ip());
        char *o = cJSON_PrintUnformatted(res); cJSON_Delete(res);
        httpd_resp_sendstr(req, o ? o : "{\"ok\":true}"); cJSON_free(o);
    } else {
        httpd_resp_sendstr(req, "{\"ok\":false}");
    }
    return ESP_OK;
}

// POST /api/wifi/forget {"ssid":".."} -> forget one saved network (auto-reselects if it was current).
// {"all":true} forgets every saved network and drops to the hotspot. Auth-gated.
static esp_err_t wifi_forget_post(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);
    int blen = req->content_len;
    if (blen <= 0 || blen > 256) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_FAIL; }
    char body[257] = {0};
    int got = 0, r;
    while (got < blen) {
        r = httpd_req_recv(req, body + got, blen - got);
        if (r <= 0) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "recv"); return ESP_FAIL; }
        got += r;
    }
    cJSON *root = cJSON_Parse(body);
    if (!root) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad json"); return ESP_FAIL; }
    if (cJSON_IsTrue(cJSON_GetObjectItem(root, "all"))) {
        nucleo_setup_forget();
    } else {
        cJSON *cs = cJSON_GetObjectItem(root, "ssid");
        if (!cJSON_IsString(cs) || !cs->valuestring[0]) {
            cJSON_Delete(root); httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing ssid"); return ESP_FAIL;
        }
        nucleo_setup_forget_ssid(cs->valuestring);
    }
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

// POST /api/wifi/priority {"ssid":"..","priority":N} -> pin/unpin a saved network. Higher priority
// wins the auto-connect race (the supervisor picks the highest-priority in-range known net, then the
// strongest signal). The store clamps N to 0..9 (0 = normal). Auth-gated: it changes which known
// network the device auto-joins.
static esp_err_t wifi_priority_post(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);
    int blen = req->content_len;
    if (blen <= 0 || blen > 256) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_FAIL; }
    char body[257] = {0};
    int got = 0, r;
    while (got < blen) {
        r = httpd_req_recv(req, body + got, blen - got);
        if (r <= 0) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "recv"); return ESP_FAIL; }
        got += r;
    }
    cJSON *root = cJSON_Parse(body);
    if (!root) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad json"); return ESP_FAIL; }
    cJSON *cs = cJSON_GetObjectItem(root, "ssid");
    cJSON *cp = cJSON_GetObjectItem(root, "priority");
    if (!cJSON_IsString(cs) || !cs->valuestring[0] || !cJSON_IsNumber(cp)) {
        cJSON_Delete(root); httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing ssid/priority"); return ESP_FAIL;
    }
    nucleo_setup_net_set_priority(cs->valuestring, cp->valueint);   // store clamps to 0..9
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

// POST /api/wifi/reconnect -> rescan and (re)join the best in-range known network now (blocking, like
// /api/wifi/join). Drops to the hotspot if none is reachable. Auth-gated (mutates the radio). Lets the
// user apply a priority change or recover a dropped link on demand without waiting for the supervisor.
static esp_err_t wifi_reconnect_post(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);
    nucleo_setup_reconnect_best();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, nucleo_setup_ip()[0] ? "{\"ok\":true}" : "{\"ok\":false}");
    return ESP_OK;
}

// GET /api/logs -> recent console log (the nucleo_log RAM ring: ESP_LOGx incl. reset cause, panic,
// OOM), so the device can be debugged over HTTP even with no SD card and no serial. Plain text,
// oldest->newest. (This used to serve a stale /sd/dj_log.txt left by an old DJ build, which hid the
// real boot/crash log — restored here so reboots are diagnosable over Wi-Fi.)
static esp_err_t logs_get(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);   // the ring can hold SSIDs, ANIMA query text, file paths and pairing events ->
                             // a paired session only. (The on-device Log Viewer runs after pairing and carries the cookie.)
    httpd_resp_set_type(req, "text/plain");
    // No Access-Control-Allow-Origin: the log ring is diagnostics, not a public resource. The pairing
    // cookie now gates it outright; dropping the wildcard additionally stops a malicious website the
    // operator visits from reading the device's logs cross-origin.
    // Optional ?level=E|W|I|D|V (or error/warn/info/debug/verbose) -> dmesg-style severity filter.
    // Only the first letter matters, so "warn" and "W" are equivalent.
    char min_level = 0;
    size_t qlen = httpd_req_get_url_query_len(req);
    if (qlen > 0 && qlen < 96) {
        char q[96], v[16];
        if (httpd_req_get_url_query_str(req, q, sizeof q) == ESP_OK &&
            httpd_query_key_value(q, "level", v, sizeof v) == ESP_OK && v[0])
            min_level = v[0];
    }
    char buf[NUCLEO_LOG_RING_SZ + 1];                 // ~2 KB on the 30 KB httpd stack — safe
    size_t n = min_level ? nucleo_log_get_filtered(buf, sizeof buf, min_level)
                         : nucleo_log_get(buf, sizeof buf);
    httpd_resp_send(req, buf, n);
    return ESP_OK;
}

// ANIMA online master switches (the full set is forward-declared with the other web handlers further
// down; /api/diag sits above that block, so it needs the two it reads here).
bool nucleo_anima_online_enabled(void);
bool nucleo_anima_online_only_enabled(void);

// Compact token for the cause of the LAST reset — the first thing a health diagnosis needs (a panic /
// brownout / watchdog reads completely differently from a clean SW restart or a fresh power-on).
static const char *diag_reset_str(esp_reset_reason_t r)
{
    switch (r) {
        case ESP_RST_POWERON:   return "POWERON";    // cold start / battery reseat — benign
        case ESP_RST_SW:        return "SW";         // esp_restart() (our OTA/reboot path) — benign
        case ESP_RST_PANIC:     return "PANIC";      // crash (the bad one)
        case ESP_RST_INT_WDT:   return "INT_WDT";    // interrupt watchdog
        case ESP_RST_TASK_WDT:  return "TASK_WDT";   // task watchdog — a task hung
        case ESP_RST_WDT:       return "WDT";
        case ESP_RST_BROWNOUT:  return "BROWNOUT";   // voltage sag — battery marginal (see stability notes)
        case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
        case ESP_RST_EXT:       return "EXT";
        case ESP_RST_USB:       return "USB";
        case ESP_RST_JTAG:      return "JTAG";
        default:                return "UNKNOWN";
    }
}

// GET /api/diag -> ONE consolidated, on-demand health snapshot for the Log Viewer's "Diagnose" digest.
// Everything a remote AI (or a human) needs to judge Cardputer + ANIMA health in a single fetch:
// reset cause, real firmware build, heap/fragmentation watermarks, Wi-Fi link quality, the heavy-work
// arbiter, CPU load, the OOM watermark, and ANIMA's tier/abstain telemetry. Pull-based and read-only:
// it costs nothing at rest (no task, no SD write, no TLS) — the device only pays when the user asks.
// Paired-only: it discloses the joined SSID, IP, the configured ANIMA provider/model and full internals
// — reconnaissance for anyone on the LAN. The Log Viewer's "Diagnose" runs after pairing (carries the cookie).
static esp_err_t diag_get(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);   // SSID + provider + internals disclosure -> paired only
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "v", 1);
    cJSON_AddNumberToObject(root, "ts", (double)time(NULL));

    // ── sys: identity + why the last boot ended + OTA/SD posture ──────────────────────────────────
    cJSON *sys = cJSON_AddObjectToObject(root, "sys");
    const esp_app_desc_t *app = esp_app_get_description();
    cJSON_AddStringToObject(sys, "fw",     app ? app->version : "?");
    cJSON_AddStringToObject(sys, "proj",   app ? app->project_name : "?");
    cJSON_AddStringToObject(sys, "built",  app ? app->date : "?");
    cJSON_AddStringToObject(sys, "idf",    app ? app->idf_ver : "?");
    cJSON_AddNumberToObject(sys, "uptime_s", esp_timer_get_time() / 1000000);
    cJSON_AddStringToObject(sys, "reset",  diag_reset_str(esp_reset_reason()));
    const esp_partition_t *run = esp_ota_get_running_partition();
    cJSON_AddStringToObject(sys, "slot", run ? run->label : "?");
    esp_ota_img_states_t ost; const char *ostr = "unknown";
    if (run && esp_ota_get_state_partition(run, &ost) == ESP_OK)
        ostr = ost == ESP_OTA_IMG_VALID ? "valid" : ost == ESP_OTA_IMG_PENDING_VERIFY ? "pending" :
               ost == ESP_OTA_IMG_INVALID ? "invalid" : ost == ESP_OTA_IMG_ABORTED ? "aborted" : "new";
    cJSON_AddStringToObject(sys, "ota", ostr);
    nucleo_storage_refresh();
    const nucleo_storage_info_t *st = nucleo_storage_info();
    cJSON_AddBoolToObject(sys, "sd", st->mounted);
    cJSON_AddNumberToObject(sys, "sd_free",  st->free_bytes);
    cJSON_AddNumberToObject(sys, "sd_write_retries",  nucleo_storage_write_retries());
    cJSON_AddNumberToObject(sys, "sd_write_failures", nucleo_storage_write_failures());
    cJSON_AddNumberToObject(sys, "sd_total", st->total_bytes);

    // ── mem: the no-PSRAM SRAM that everything fights over. min = worst-ever watermark; frag = bytes
    //    present but not contiguous (the "70 KB free yet a 32 KB alloc fails" failure mode). ───────────
    cJSON *mem = cJSON_AddObjectToObject(root, "mem");
    size_t ifree = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t ilblk = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    cJSON_AddNumberToObject(mem, "free", ifree);
    cJSON_AddNumberToObject(mem, "min",  heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(mem, "lblk", ilblk);
    cJSON_AddNumberToObject(mem, "frag", ifree ? (int)(100 - (100ULL * ilblk) / ifree) : 0);
    cJSON_AddNumberToObject(mem, "dma_free", heap_caps_get_free_size(MALLOC_CAP_DMA));
    cJSON_AddNumberToObject(mem, "stack_httpd", uxTaskGetStackHighWaterMark(NULL));   // deepest L1/TLS usage on this task

    // ── net: link quality drives every online-ANIMA decision (a weak RSSI explains a flaky teacher) ──
    cJSON *net = cJSON_AddObjectToObject(root, "net");
    cJSON_AddStringToObject(net, "mode", nucleo_setup_mode());
    cJSON_AddStringToObject(net, "ssid", nucleo_setup_ssid());
    cJSON_AddStringToObject(net, "ip",   nucleo_setup_ip());
    cJSON_AddNumberToObject(net, "rssi", nucleo_setup_rssi());
    cJSON_AddBoolToObject(net,   "tsync", nucleo_setup_time_synced());
    cJSON_AddNumberToObject(net, "clients", nucleo_ws_client_count());
    cJSON_AddBoolToObject(net,   "ap_secure", nucleo_setup_ap_secure());   // AP actually WPA2 (not silently open)

    // ── persist: which of the 3 config tiers (/cfg LittleFS, NVS, SD mirror) took the last save. This is
    //    the "settings not saved across reboot" triage: tiers=0 means the write reached nowhere. ────────
    nucleo_persist_status_t ps; nucleo_setup_persist_status(&ps);
    cJSON *pj = cJSON_AddObjectToObject(root, "persist");
    cJSON_AddNumberToObject(pj, "tiers", ps.tiers_ok);   // -1 = no save yet this boot; 0 = NOTHING persisted
    cJSON_AddBoolToObject(pj, "cfg", ps.cfg_ok);
    cJSON_AddBoolToObject(pj, "nvs", ps.nvs_ok);
    cJSON_AddBoolToObject(pj, "sd",  ps.sd_ok);
    nucleo_auth_persist_t ap; nucleo_auth_persist_status(&ap);   // the pairing state's own two tiers
    cJSON *aj = cJSON_AddObjectToObject(pj, "auth");
    cJSON_AddBoolToObject(aj,   "cfg",      ap.cfg);
    cJSON_AddNumberToObject(aj, "nvs_kept", ap.nvs_kept);        // < sessions: NVS full, LRU sessions shed
    cJSON_AddNumberToObject(aj, "sessions", ap.sessions);
    cJSON_AddNumberToObject(pj, "nvs_free",  ap.nvs_free);       // NVS entries (32 B): shared with the Launcher on a guest
    cJSON_AddNumberToObject(pj, "nvs_used",  ap.nvs_used);

    // ── anima: the whole point of the "ANIMA health" ask — tier mix, abstain rate, which brain is live ─
    cJSON *an = cJSON_AddObjectToObject(root, "anima");
    cJSON_AddBoolToObject(an, "online_en",    nucleo_anima_online_enabled());
    cJSON_AddBoolToObject(an, "online_only",  nucleo_anima_online_only_enabled());   // online-only vs hybrid
    cJSON_AddBoolToObject(an, "online_avail", nucleo_anima_online_available());
    char prov[16] = "", model[40] = "";
    bool teacher = nucleo_anima_teacher_info(prov, sizeof prov, model, sizeof model);
    cJSON_AddBoolToObject(an,   "teacher",  teacher);
    cJSON_AddStringToObject(an, "provider", prov);
    cJSON_AddStringToObject(an, "model",    model);
    cJSON_AddNumberToObject(an, "l1_mode",    nucleo_anima_l1_get_mode());   // 0 AUTO · 1 ON · 2 OFF
    cJSON_AddBoolToObject(an,   "l1_serving", nucleo_anima_l1_serving());
    cJSON_AddNumberToObject(an, "l1_heap",    nucleo_anima_l1_heap_bytes());
    anima_diag_t ad; nucleo_anima_diag(&ad);
    cJSON_AddNumberToObject(an, "q",      ad.queries);
    cJSON_AddNumberToObject(an, "none",   ad.t_none);
    cJSON_AddNumberToObject(an, "cmd",    ad.t_command);
    cJSON_AddNumberToObject(an, "fact",   ad.t_fact);
    cJSON_AddNumberToObject(an, "stitch", ad.t_stitch);
    cJSON_AddNumberToObject(an, "remote", ad.t_remote);
    cJSON_AddNumberToObject(an, "last_conf", ad.last_conf);
    cJSON_AddStringToObject(an, "last", ad.last_intent);

    // ── arb: the single heavy-work token. denials climbing = the device is shedding load under pressure ─
    nucleo_arb_stat_t ab; nucleo_arb_snapshot(&ab);
    cJSON *arb = cJSON_AddObjectToObject(root, "arb");
    cJSON_AddBoolToObject(arb,   "busy",    ab.busy);
    cJSON_AddStringToObject(arb, "job",     ab.job);
    cJSON_AddNumberToObject(arb, "grants",  ab.grants);
    cJSON_AddNumberToObject(arb, "denials", ab.denials);
    cJSON_AddNumberToObject(arb, "yields",  ab.yields);
    cJSON_AddNumberToObject(arb, "hfmin",   ab.heap_free_min);

    // ── cpu: per-core load + task count (collo is RAM not CPU, but a pegged core still corroborates a hang) ─
    cJSON *cpu = cJSON_AddObjectToObject(root, "cpu");
    cJSON_AddNumberToObject(cpu, "cores", nucleo_cpu_core_count());
    cJSON_AddNumberToObject(cpu, "freq",  CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
    cJSON_AddNumberToObject(cpu, "tasks", uxTaskGetNumberOfTasks());
    cJSON *load = cJSON_AddArrayToObject(cpu, "load");
    for (int c = 0; c < nucleo_cpu_core_count(); c++)
        cJSON_AddItemToArray(load, cJSON_CreateNumber(nucleo_cpu_load_pct(c)));

    // ── oom: the smoking gun. A non-zero count means an allocation was rejected since boot. ──────────
    unsigned oc = 0, osz = 0, ocaps = 0; nucleo_log_oom(&oc, &osz, &ocaps);
    cJSON *oom = cJSON_AddObjectToObject(root, "oom");
    cJSON_AddNumberToObject(oom, "count",     oc);
    cJSON_AddNumberToObject(oom, "last_size", osz);
    cJSON_AddNumberToObject(oom, "last_caps", ocaps);

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, out ? out : "{}");
    cJSON_free(out);
    return ESP_OK;
}

// POST /api/ota -> stream a new firmware .bin into the next OTA slot and reboot into it.
// Enables Wi-Fi firmware updates (no USB):  curl --data-binary @nucleoos.bin http://IP/api/ota
static esp_err_t ota_post(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);   // firmware flashing requires a paired session (same-origin: no CORS wildcard)
    // Installed by M5Launcher: the "next" OTA slot belongs to another installed app. Refuse BEFORE reading
    // the body; the update path there is Launcher's own OTA list (docs/m5launcher.md).
    if (!nucleo_guest_self_ota_allowed()) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, nucleo_guest_hosted()
            ? "{\"error\":\"hosted\",\"host\":\"m5launcher\",\"message\":\"Installed by M5Launcher: update NucleoOS from the Launcher (OTA)\"}"
            : "{\"error\":\"layout\",\"host\":\"other\",\"message\":\"Unrecognised partition layout: update NucleoOS over USB (web flasher)\"}");
        return ESP_FAIL;
    }
    // The running image is itself still waiting for its confirm (an update a few seconds ago): the bootloader
    // won't accept another one until then (esp_ota_begin -> ESP_ERR_OTA_ROLLBACK_INVALID_STATE). Say so up front.
    if (nucleo_ota_pending()) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_hdr(req, "Retry-After", "10");
        httpd_resp_sendstr(req, "{\"error\":\"pending\",\"retry_after_ms\":10000,\"message\":\"The previous update is still being confirmed: retry in a few seconds\"}");
        return ESP_FAIL;
    }
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part) { httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no OTA partition"); return ESP_FAIL; }

    // Single-flight heavy-op gate (OS-wide "one download at a time"): an OTA is the heaviest download —
    // never let it overlap an outbound TLS fetch (proxy/llm, which take the SAME arbiter token) or a
    // second OTA. Concurrent heavy ops are exactly what socket-starve / OOM this PSRAM-less chip. 503 if busy.
    uint32_t tk = nucleo_arb_acquire(ARB_FG, "ota", 0);
    if (!tk) { httpd_resp_set_status(req, "503 Service Unavailable"); httpd_resp_set_hdr(req, "Retry-After", "2");
               httpd_resp_sendstr(req, "{\"busy\":true,\"job\":\"download\"}"); return ESP_FAIL; }

    // Reclaim contiguous RAM for the duration of the transfer: drop the offline index (~24 KB, reloads
    // lazily later) and suspend the voice engine (~16 KB). LWIP then has the contiguous heap it needs to
    // receive the image without stalling on the tighter ADV heap (the "OTA times out on .104" fix). On
    // success we reboot into the new image (no restore needed); on any failure below we put voice back.
    //
    // ALSO bring the device into the server-listening posture BEFORE streaming the image: the run loop
    // launches Remote Control (frees the 32 KB canvas — the single biggest CONTIGUOUS block — plus the L1
    // index) when we raise this flag. We then BLOCK until the loop confirms the posture is live, so the
    // flash never starts RAM-starved (the definitive fix for "OTA only works after I open Remote Control by
    // hand"). All resolved at final link (no httpd->app dep cycle). Bounded wait: never wedge this task.
    extern void nucleo_app_request_remote_listen(bool on);
    extern bool nucleo_app_remote_listen_ready(void);
    extern bool nucleo_ui_is_remote(void);          // Remote Control foreground (inline handoff)
    extern bool nucleo_app_solo_is_server(void);     // Web Client server-Solo boot
    nucleo_app_request_remote_listen(true);
    nucleo_anima_l1_unload_if_idle();
    // Voice: nucleo_voice_suspend() is a plain flag, NOT reference-counted. If Remote Control (inline) or
    // server-Solo already owns the suspend for its whole session, the OTA must not restore it on bail — that
    // would un-suspend voice mid-session and (with voice.alwaysOn or a live PTT) spin the ~16 KB engine back
    // up on the tightest board. So the OTA only manages voice when IT is the owner (no listening posture yet).
    bool ota_owns_voice = !nucleo_ui_is_remote() && !nucleo_app_solo_is_server();
    if (ota_owns_voice) nucleo_voice_suspend(true);
    // Wait (≤4 s) for the UI task to enter Remote Control and free the canvas. The loop turns at ~40 ms, so
    // this normally clears in <200 ms; the ceiling only guards a busy UI task and never hangs the server.
    for (int w = 0; w < 200 && !nucleo_app_remote_listen_ready(); w++) vTaskDelay(pdMS_TO_TICKS(20));
    if (!nucleo_app_remote_listen_ready())
        ESP_LOGW(TAG, "OTA: listening posture not confirmed in 4s — proceeding anyway");
    #define OTA_BAIL() do { nucleo_app_request_remote_listen(false); if (ota_owns_voice) nucleo_voice_suspend(false); nucleo_arb_release(tk); } while (0)

    esp_ota_handle_t h = 0;
    esp_err_t err = esp_ota_begin(part, OTA_SIZE_UNKNOWN, &h);
    if (err != ESP_OK) { ESP_LOGE(TAG, "ota_begin: %s", esp_err_to_name(err)); OTA_BAIL(); httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ota_begin"); return ESP_FAIL; }

    // A weak Wi-Fi link can go quiet for longer than recv_wait_timeout (30 s): forgive those timeouts like the
    // file upload does (nucleo_fsapi) instead of throwing away a 3 MB transfer at 2.8 MB, but cap the silence
    // so a vanished client can't hold the OTA slot forever (~30 s * 10).
    const int MAX_IDLE = 10;
    char buf[1024]; int r, total = 0, idle = 0;
    // Release signature (docs/release-signing.md): the image must end in a block signed with a release key.
    // Hashed as it streams; the trailing block is held back and checked once the slot holds a valid image.
    static fwsig_stream_t sig;           // static: ~250 B kept off this handler's stack (httpd is one task)
    fwsig_stream_init(&sig);
    while ((r = httpd_req_recv(req, buf, sizeof(buf))) != 0) {
        if (r < 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT && ++idle <= MAX_IDLE) continue;
            break;
        }
        idle = 0;
        if (total == 0 && (unsigned char)buf[0] != 0xE9) {   // ESP image magic — reject junk uploads fast
            esp_ota_abort(h); OTA_BAIL();
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "not an ESP firmware image");
            return ESP_FAIL;
        }
        if (esp_ota_write(h, buf, r) != ESP_OK) { esp_ota_abort(h); fwsig_stream_free(&sig); OTA_BAIL(); httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ota_write"); return ESP_FAIL; }
        fwsig_stream_update(&sig, (const uint8_t *)buf, (size_t)r);
        total += r;
    }
    char sig_sha[65]; uint32_t sig_size = 0;
    bool sig_whole = fwsig_stream_final(&sig, sig_sha, &sig_size);
    fwsig_stream_free(&sig);
    if (r < 0) { esp_ota_abort(h); OTA_BAIL(); httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "upload interrupted"); return ESP_FAIL; }   // abort frees the OTA handle
    if (esp_ota_end(h) != ESP_OK) { OTA_BAIL(); httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "incomplete/invalid image"); return ESP_FAIL; }   // end frees it even on failure
    // Identity gate: esp_ota_end only proved it's a valid ESP app image — a foreign firmware or the merged
    // 0x0 install image (bootloader+parttable+app) also begins 0xE9 and would pass. Require it to BE NucleoOS
    // (its app descriptor's project_name) before we make it bootable, so a wrong file picked in the browser
    // can't replace the OS with something else. The 0x0 merged image's first app descriptor sits past the
    // bootloader, so its project_name here is not "nucleoos" and it is refused.
    { esp_app_desc_t desc;
      if (esp_ota_get_partition_description(part, &desc) != ESP_OK || strcmp(desc.project_name, "nucleoos") != 0) {
          ESP_LOGE(TAG, "OTA rejected: not a NucleoOS image (project_name=%.32s)",
                   esp_ota_get_partition_description(part, &desc) == ESP_OK ? desc.project_name : "?");
          OTA_BAIL(); httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "not a NucleoOS firmware image"); return ESP_FAIL;
      }
      // Authenticity gate: a paired session alone can no longer replace the OS with arbitrary code (a stolen
      // cookie, a hostile web app in a shell iframe). The signed version must be the one in the image.
      fwsig_rc_t sr = sig_whole ? fwsig_verify(sig.tail, FWSIG_DOMAIN_OTA, desc.version, sig_sha, sig_size) : FWSIG_E_MISSING;
      if (sr != FWSIG_OK) {
          ESP_LOGE(TAG, "OTA rejected: %s (version %.32s)", fwsig_rc_name(sr), desc.version);
          OTA_BAIL();
          httpd_resp_set_status(req, "403 Forbidden");
          httpd_resp_set_type(req, "application/json");
          char eb[120];
          snprintf(eb, sizeof eb, "{\"error\":\"signature\",\"detail\":\"%s\",\"message\":\"Firmware not signed by NucleoOS\"}", fwsig_rc_name(sr));
          httpd_resp_sendstr(req, eb);
          return ESP_FAIL;
      } }
    if (esp_ota_set_boot_partition(part) != ESP_OK) { OTA_BAIL(); httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "set_boot"); return ESP_FAIL; }
    #undef OTA_BAIL

    nucleo_arb_release(tk);              // success: release the gate before the reboot (token is RAM-only)
    ESP_LOGI(TAG, "OTA ok: %d bytes -> %s, rebooting", total, part->label);
    char out[96]; snprintf(out, sizeof(out), "{\"ok\":true,\"bytes\":%d,\"slot\":\"%s\",\"reboot\":true}", total, part->label);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, out);
    vTaskDelay(pdMS_TO_TICKS(800));     // let the response flush, then boot the new image
    esp_restart();
    return ESP_OK;
}

// POST /api/sdcontent/arm — the web Updates tab's "Update SD content" button. Body {"on":true} (default)
// arms the incremental SD-content download for the next boot and reboots into the lean install boot (the
// same path the first-boot wizard uses; it fetches only the changed files and verifies each against the
// manifest). {"on":false} disarms. Paired-only. Works on an M5Launcher guest too — unlike firmware OTA,
// the SD download only writes the card, and the reboot keeps NucleoOS selected.
extern bool nucleo_sdcontent_set_armed(bool on);
static esp_err_t sdcontent_arm_post(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);
    httpd_resp_set_type(req, "application/json");
    char body[64] = {0}; int total = 0, r;
    while ((r = httpd_req_recv(req, body + total, sizeof(body) - 1 - total)) > 0) {
        total += r; if (total >= (int)sizeof(body) - 1) break;
    }
    body[total > 0 ? total : 0] = '\0';
    bool on = true;
    cJSON *root = cJSON_Parse(body);
    if (root) { cJSON *o = cJSON_GetObjectItem(root, "on"); if (cJSON_IsBool(o)) on = cJSON_IsTrue(o); cJSON_Delete(root); }
    if (!on) {
        httpd_resp_sendstr(req, nucleo_sdcontent_set_armed(false) ? "{\"ok\":true,\"armed\":false}" : "{\"error\":\"nvs\"}");
        return ESP_OK;
    }
    // A freshly-OTA'd image still starting up (its app loop not yet running) would be rolled back by this restart:
    // the install boot ends in another restart with nothing confirmed. Wait until it has settled (seconds).
    if (!nucleo_ota_settled()) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_hdr(req, "Retry-After", "4");
        httpd_resp_sendstr(req, "{\"error\":\"starting\",\"retry_after_ms\":4000}");
        return ESP_OK;
    }
    // Write the flag FIRST and answer only what is true; then restart into the install boot.
    if (!nucleo_sdcontent_set_armed(true)) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_sendstr(req, "{\"error\":\"nvs\"}");
        return ESP_OK;
    }
    httpd_resp_sendstr(req, "{\"ok\":true,\"armed\":true,\"reboot\":true}");
    ESP_LOGW(TAG, "SD content download armed via /api/sdcontent/arm — rebooting into the install boot");
    vTaskDelay(pdMS_TO_TICKS(800));
    esp_restart();
    return ESP_OK;
}

// POST /api/reboot -> restart the device. Cheap reboot path (no 1.2 MB firmware re-flash) so an
// SD-only release can make the on-device ANIMA L1 reload a freshly-pushed index (it caches the
// AKB2 header + offsets at boot). Auth-gated like OTA.
static esp_err_t reboot_post(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);
    httpd_resp_set_type(req, "application/json");
    // A reboot this early after an update would roll the new firmware back — but never refuse forever: a boot
    // wedged after httpd (its app loop never runs) must stay restartable from the web, and rolling back is then
    // exactly the right self-heal. So the refusal ends after a minute of uptime.
    if (!nucleo_ota_settled() && esp_timer_get_time() < 60LL * 1000000) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_hdr(req, "Retry-After", "4");
        httpd_resp_sendstr(req, "{\"error\":\"starting\",\"retry_after_ms\":4000}");
        return ESP_OK;
    }
    httpd_resp_sendstr(req, "{\"ok\":true,\"reboot\":true}");
    ESP_LOGI(TAG, "reboot requested via /api/reboot");
    vTaskDelay(pdMS_TO_TICKS(800));     // let the response flush, then restart
    esp_restart();
    return ESP_OK;
}

// Minimal in-place URL-decode (%XX and '+') for query values.
static void url_decode(char *s)
{
    char *o = s;
    for (char *p = s; *p; p++) {
        if (*p == '+') { *o++ = ' '; }
        else if (*p == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
            char h[3] = { p[1], p[2], 0 }; *o++ = (char)strtol(h, NULL, 16); p += 2;
        } else { *o++ = *p; }
    }
    *o = 0;
}

// SSRF guard for the server-side fetchers (/api/proxy, /api/llm). They will dial ANY host the
// caller names, so without this a page could aim them at the device's own LAN — the router admin
// panel, a NAS, a metadata service — turning the box into a pivot. We reject targets that are
// loopback or RFC1918/link-local *IP literals*. This is the feasible on-device defense: it stops
// the trivial "http://192.168.1.1/" abuse while leaving real external browsing untouched. It does
// NOT defeat DNS-rebinding (a public name resolving to a private IP) — esp_http_client resolves
// internally and we can't cheaply inspect the result; documented as a known limit.
static bool host_part_blocked(const char *h)   // h = text right after "scheme://" (or "//")
{
    const char *at = NULL;
    for (const char *p = h; *p && *p != '/'; p++) { if (*p == '@') at = p; }   // strip userinfo
    if (at) h = at + 1;

    char host[100]; size_t i = 0;
    for (; h[i] && h[i] != '/' && h[i] != ':' && i < sizeof(host) - 1; i++) host[i] = h[i];
    host[i] = '\0';

    if (host[0] == '[') {                                  // IPv6 literal: block loopback/ULA/link-local
        const char *b = host + 1;
        if (!strncmp(b, "::1", 3) || !strncasecmp(b, "fe80", 4) ||
            !strncasecmp(b, "fc", 2) || !strncasecmp(b, "fd", 2)) return true;
        return false;
    }
    if (!strcasecmp(host, "localhost")) return true;

    // IPv4 literal -> classify the range. Parse with lwIP's own ip4addr_aton (what the connect path's
    // resolver uses), so single-number / hex / octal spellings ("3232235777", "0x7f.1", "0300.0250.1.1")
    // can't slip past a dotted-decimal-only check.
    ip4_addr_t ia;
    if (ip4addr_aton(host, &ia)) {
        unsigned a = ip4_addr1(&ia), b2 = ip4_addr2(&ia);
        if (a == 127 || a == 10 || a == 0) return true;                 // loopback / private / this-host
        if (a == 192 && b2 == 168) return true;                         // private
        if (a == 172 && b2 >= 16 && b2 <= 31) return true;             // private
        if (a == 169 && b2 == 254) return true;                        // link-local / cloud metadata
        if (a == 100 && b2 >= 64 && b2 <= 127) return true;            // CGNAT
    }
    return false;   // a hostname or a public IP: allowed
}
static bool url_target_blocked(const char *url)
{
    const char *h = strstr(url, "://");
    return h ? host_part_blocked(h + 3) : false;
}
// Redirect Location check: absolute and scheme-relative ("//host/..") targets are re-classified;
// a path-relative one stays on the (already allowed) current host.
static bool location_blocked(const char *loc)
{
    if (!loc) return false;
    if (strstr(loc, "://")) return url_target_blocked(loc);
    if (loc[0] == '/' && loc[1] == '/') return host_part_blocked(loc + 2);
    return false;
}

// ANIMA online-mode controls (defined in nucleo_anima*.c; forward-declared like app_anima.cpp).
void nucleo_anima_set_online(bool on);
bool nucleo_anima_online_enabled(void);
void nucleo_anima_set_online_only(bool on);
bool nucleo_anima_online_only_enabled(void);
bool nucleo_anima_online_available(void);                                  // STA up + master switch on
bool nucleo_anima_teacher_info(char *provider, int pcap, char *model, int mcap);  // active teacher (no key)
// Offline L1 brain serving policy (RAM optimization; defined in nucleo_anima_l1.c).
bool nucleo_anima_l1_serving(void);
int  nucleo_anima_l1_get_mode(void);
void nucleo_anima_l1_set_mode(int mode);
void nucleo_anima_l1_set_external_brain(bool on);

// Append an ANIMA-scheduled reminder to the OS calendar (/sd/system/config/calendar.json:
// { "events": { "YYYY-MM-DD": [ {"time","text"} ] } }). `spec` is the add_event tool's content-channel
// payload "off=<days>;time=<HH:MM|>;text=<...>"; the day offset is resolved against the RTC. Reads the
// existing JSON, appends, writes atomically (temp+rename), and fills a localized confirmation. The
// executor (here) does the side effect under the same pairing gate as create_file.
static bool anima_apply_event(const char *spec, bool en, char *reply, size_t rcap)
{
    if (!spec || !spec[0]) return false;
    int off = 0; char tm[8] = ""; const char *text = "";
    const char *p  = strstr(spec, "off=");   if (p)  off = atoi(p + 4);
    const char *pt = strstr(spec, ";time="); if (pt) { pt += 6; int i = 0; while (pt[i] && pt[i] != ';' && i < 7) { tm[i] = pt[i]; i++; } tm[i] = 0; }
    const char *px = strstr(spec, ";text="); if (px) text = px + 6;
    if (!text[0]) return false;

    time_t now = time(NULL); struct tm t; localtime_r(&now, &t);
    t.tm_mday += off; t.tm_hour = 12; t.tm_min = 0; t.tm_sec = 0;   // noon: avoid a DST edge in mktime
    mktime(&t);
    char date[16]; strftime(date, sizeof(date), "%Y-%m-%d", &t);

    const char *path = NUCLEO_SD_MOUNT "/system/config/calendar.json";
    cJSON *root = NULL;
    bool had_data = false;
    FILE *f = fopen(path, "rb");
    if (f) {
        fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
        had_data = n > 0;
        // 32 KB cap, sized to the device: the raw file + its cJSON tree (~2-3x) must coexist in a
        // ~40-76 KB-free heap. (The old 200 KB cap could never be parsed here anyway.)
        if (n > 0 && n < 32768) { char *b = malloc((size_t)n + 1); if (b) { size_t rd = fread(b, 1, (size_t)n, f); b[rd] = 0; root = cJSON_Parse(b); free(b); } }
        fclose(f);
    }
    // Fail-closed: if the calendar EXISTS but couldn't be loaded (oversized, OOM, corrupt JSON),
    // refuse the add. The old fallback rewrote the file with ONLY the new event — silently erasing
    // the whole calendar while still replying "Added".
    if (had_data && !root) return false;
    if (!root) root = cJSON_CreateObject();
    cJSON *events = cJSON_GetObjectItem(root, "events");
    if (!cJSON_IsObject(events)) { cJSON_DeleteItemFromObject(root, "events"); events = cJSON_AddObjectToObject(root, "events"); }
    cJSON *day = cJSON_GetObjectItem(events, date);
    if (!cJSON_IsArray(day)) { cJSON_DeleteItemFromObject(events, date); day = cJSON_AddArrayToObject(events, date); }
    cJSON *ev = cJSON_CreateObject();
    cJSON_AddStringToObject(ev, "time", tm);
    cJSON_AddStringToObject(ev, "text", text);
    cJSON_AddItemToArray(day, ev);

    char *outc = cJSON_PrintUnformatted(root); cJSON_Delete(root);
    bool ok = false;
    if (outc) {
        mkdir(NUCLEO_SD_MOUNT "/system", 0775); mkdir(NUCLEO_SD_MOUNT "/system/config", 0775);
        char tmp[160]; snprintf(tmp, sizeof(tmp), "%s.tmp", path);
        FILE *o = fopen(tmp, "wb");
        if (o) { fwrite(outc, 1, strlen(outc), o); fclose(o); remove(path); ok = (rename(tmp, path) == 0); if (!ok) remove(tmp); }
        cJSON_free(outc);
    }
    if (ok) {
        nucleo_event_publish("calendar.changed", "{\"by\":\"anima\"}");
        if (tm[0]) snprintf(reply, rcap, en ? "Added \"%s\" on %s at %s." : "Aggiunto \"%s\" il %s alle %s.", text, date, tm);
        else       snprintf(reply, rcap, en ? "Added \"%s\" on %s."       : "Aggiunto \"%s\" il %s.",       text, date);
    }
    return ok;
}

// Pre-gate for an ONLINE (TLS) ANIMA escalation: a mbedTLS handshake + a long X.509 chain verify
// needs both a big contiguous allocation (the rx record buffer) AND a large SUM of small
// allocations; attempting it near the cliff OOMs and takes the single-task web server down. The
// two bars (NUCLEO_TLS_MIN_BLOCK/_FREE) are defined ONCE in nucleo_anima.h, shared with the fetch
// guard in nucleo_anima_online.c. This only trips when RAM is too tight to plausibly succeed,
// converting a crash into a graceful answer.
// Enough heap to risk a server-side TLS handshake right now? (largest block AND total free)
static inline bool nucleo_tls_heap_ok(void)
{
    return heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) >= NUCLEO_TLS_MIN_BLOCK
        && heap_caps_get_free_size(MALLOC_CAP_INTERNAL) >= NUCLEO_TLS_MIN_FREE;
}

// GET /api/anima?q=...  -> ANIMA offline assistant (L0). Understands a typed Italian line
// and returns an action (launch an app / answer / live system value). See docs/anima.md.
// ---- off-thread runner for the heavy ANIMA cascade --------------------------
// The offline L0/L1/AKB5 cascade (and verify_claim) recurse deep enough to need a ~30 KB stack. Running
// them INLINE in this httpd task forced config.stack_size to 30 KB permanently — and on this PSRAM-less
// chip a 30 KB CONTIGUOUS block can't be carved at boot (largest free block ~31 KB), so httpd_start()
// failed and the device froze on the boot splash's last frame. Fix: the httpd task stays lean (18 KB —
// enough for the TLS handshakes proxy/llm still run in-task) and each heavy ANIMA call runs on a TRANSIENT
// 30 KB worker spawned per request and torn down right after, so the big stack exists only WHILE a query
// runs, then returns to the heap (~12 KB recovered at idle). The caller already holds the spine lock
// (nucleo_anima_try_lock), so at most ONE such worker is ever alive — never 2x30 KB at once.
typedef struct { void (*fn)(void *); void *ctx; SemaphoreHandle_t done; } anima_offthread_t;
static void anima_offthread_task(void *p)
{
    anima_offthread_t *j = (anima_offthread_t *)p;
    j->fn(j->ctx);
    xSemaphoreGive(j->done);
    vTaskDelete(NULL);
}
// Run fn(ctx) on a transient 30 KB-stack task and block until it finishes. Returns false only if the
// stack can't be allocated even after dropping the idle L1 index and retrying once (heap too tight right
// now) — the caller then answers a lean 503 instead of overflowing the small httpd stack. MUST be called
// holding the spine lock so this is the sole ANIMA worker alive.
#define ANIMA_WORKER_STACK 30720   // the full cascade (L1/AKB5/HDC + online TLS)
static bool anima_run_offthread(void (*fn)(void *), void *ctx)
{
    anima_offthread_t j = { fn, ctx, xSemaphoreCreateBinary() };
    if (!j.done) return false;
    BaseType_t ok = xTaskCreate(anima_offthread_task, "anima_web", ANIMA_WORKER_STACK, &j, tskIDLE_PRIORITY + 2, NULL);
    if (ok != pdPASS && nucleo_anima_l1_heap_bytes() > 0) {
        // Retry ONLY when dropping the L1 index would actually free a block worth retrying for. In the Web
        // Client server-Solo (web OS connected) L1 is already unloaded, so the reclaim frees nothing and the
        // retry was a futile second 30 KB allocation whose churn (unload + 120 ms settle + re-alloc) steadily
        // FRAGMENTED the heap under the web OS — the source of the OOM drift. Skip it there and fail fast to a
        // lean 503; the browser answers from its own brain instead.
        // The caller HOLDS the spine lock (a non-recursive atomic flag), so _unload_if_idle()'s try_lock
        // always failed here and the retry never had more room than the first attempt. No query can be
        // running while we hold it, so the index IS idle: drop it directly.
        nucleo_anima_l1_unload();                  // free the offline index + hot-row cache...
        vTaskDelay(pdMS_TO_TICKS(120));            // ...let the idle task coalesce the freed block, then retry once
        ok = xTaskCreate(anima_offthread_task, "anima_web", ANIMA_WORKER_STACK, &j, tskIDLE_PRIORITY + 2, NULL);
    }
    if (ok != pdPASS) {
        // NEVER silent: log why (heap can't carve 30 KB right now) so a stuck query is diagnosable over
        // WiFi (/api/logs). In practice this can't fire — L1's RAM footprint is tiny (~4 KB, streamed
        // index) so a 30 KB block is reliably free — but if it ever does, the caller answers a logged 503.
        ESP_LOGE(TAG, "anima worker spawn FAILED: free=%u largest=%u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        vSemaphoreDelete(j.done);
        return false;
    }
    xSemaphoreTake(j.done, portMAX_DELAY);         // the cascade is self-bounding (internal TLS/query timeouts)
    vSemaphoreDelete(j.done);
    return true;
}
// The personal-memory tiers (nucleo_anima_query_memory) need no worker at all. Measured, not guessed: 5.4 KB
// worst case on xtensa (tools/stack-depth.mjs: tool_teach -> learn_put -> l1_encode) plus the newlib/FATFS
// callees the call graph can't see. So they run right on this httpd task (18 KB), which on the ADV has
// ~11 KB left below anima_get's 4.8 KB frame — but only when the stack left AT THE CALL, read from the
// stack pointer, covers ANIMA_LITE_NEED; else the caller answers busy. No heap: on the ADV the largest
// free block inside a request is ~9.7 KB, too small for any worker (a 10 KB one never spawned there).
#define ANIMA_LITE_NEED 9216
static size_t anima_stack_left(void)
{
    uint8_t *base = pxTaskGetStackStart(NULL);           // lowest address: the stack grows down toward it
    uint8_t *sp = (uint8_t *)esp_cpu_get_sp();
    return (base && sp > base) ? (size_t)(sp - base) : 0;
}
// Give the WEB SERVER the RAM to LOAD the web OS: the static handler calls this (via nucleo_webfs_set_reclaim_cb)
// when a client pulls a UI asset under low heap — drop the idle offline index (~31 KB, reloads from SD on the
// next query) so the shell + assets always transfer on this single-task, PSRAM-less server. Ungated by any key.
static void httpd_webfs_reclaim(void) { (void)nucleo_anima_l1_unload_if_idle(); }
// Thunks: the worker calls these with a pointer to a caller-stack job struct, valid because the caller
// blocks inside anima_run_offthread until the worker signals done.
typedef struct { const char *q; const char *lang; anima_result_t out; } anima_query_job_t;
static void anima_query_thunk(void *p)
{
    anima_query_job_t *j = (anima_query_job_t *)p;
    j->out = nucleo_anima_query(j->q, j->lang);
}
typedef struct { const char *kind, *key, *asserted, *lang; char *ev; size_t evcap; anima_verify_t out; } anima_verify_job_t;
static void anima_verify_thunk(void *p)
{
    anima_verify_job_t *j = (anima_verify_job_t *)p;
    j->out = nucleo_anima_verify_claim(j->kind, j->key, j->asserted, j->lang, j->ev, j->evcap);
}

// /api/anima question size. The query used to go through fixed q[160]/query[208] stack buffers: past
// ~159 URL-encoded bytes (~120 Italian chars) httpd_query_key_value failed and the cascade silently
// answered "Non lo so" to an EMPTY query. Now one short-lived heap block sized to the ACTUAL query holds
// it (freed on every exit; no .bss, less stack), and an oversize one gets an explicit 413 JSON error.
// CONFIG_HTTPD_MAX_URI_LEN (512) bounds the URI first (httpd answers 414); ANIMA_QS_MAX caps the heap
// block should that ever be raised.
#define ANIMA_QS_MAX 1024   // encoded query string, bytes
#define ANIMA_Q_MAX  480    // decoded question, bytes (native input is 140)
static esp_err_t anima_busy_503(httpd_req_t *req)
{
    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_set_hdr(req, "Retry-After", "1");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"busy\":true,\"retry_after_ms\":250}");
    return ESP_OK;
}
// The device assistant is off for this question (memory-only in the Web Client server-Solo, or not
// initialized at all): not "busy, retry" — the caller answers it elsewhere (the browser brain).
static esp_err_t anima_not_ready_503(httpd_req_t *req)
{
    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, nucleo_anima_memory_only() ? "{\"error\":\"not_ready\",\"memory_only\":true}"
                                                       : "{\"error\":\"not_ready\"}");
    return ESP_OK;
}
static esp_err_t anima_too_long_413(httpd_req_t *req)
{
    httpd_resp_set_status(req, "413 Payload Too Large");
    httpd_resp_set_type(req, "application/json");
    char out[48];
    snprintf(out, sizeof(out), "{\"error\":\"too_long\",\"max\":%d}", ANIMA_Q_MAX);
    httpd_resp_sendstr(req, out);
    return ESP_OK;
}
// set_volume / set_brightness executors: the same public setters the native ANIMA executor calls.
// Forward-declared and resolved at final link, like nucleo_app_register_display below (a REQUIRES on
// nucleo_app would cycle; nucleo_audio comes in through nucleo_app).
extern int  nucleo_audio_volume(void);
extern void nucleo_audio_set_volume(int pct);
extern int  nucleo_app_brightness(void);
extern void nucleo_app_set_brightness(int pct);
extern void nucleo_app_persist_prefs(void);

// Carry out a side-effecting ANIMA tool on the device. ONE executor for both deciders: GET /api/anima (the
// device cascade decided) and POST /api/anima/act (the browser's copy of the same engine decided, when this
// heap can't carve the cascade's worker). Side-effecting tools require a paired session (queries stay
// public; only the write is gated). Returns -1 = not an executable tool, else 0/1 -> "done" in the JSON,
// so the web client can tell "carried out" from "proposed/refused" instead of guessing from the reply.
// reply[] is rewritten on refusal/failure and for volume/brightness (what actually applied); tool_path[]
// is set for a created file. Runs on the httpd task: shallow, no cascade.
static int anima_exec_tool(httpd_req_t *req, const char *intent, const char *arg, const char *content, bool en,
                           char *reply, size_t rcap, char *tool_path, size_t pcap)
{
    int tool_done = -1;
    if (strcmp(intent, "create_file") == 0 && arg[0]) {
        const char *bn = strrchr(arg, '/'); bn = bn ? bn + 1 : arg;
        if (!nucleo_auth_request_ok(req)) {
            snprintf(reply, rcap, en ? "Pairing required to create files (enter the PIN)."
                                              : "Per creare file devo essere associato (inserisci il PIN).");
            nucleo_anima_observe("create_file", false);   // blocked -> close the loop (no stale state)
            tool_done = 0;
        } else {
            char path[128]; snprintf(path, sizeof(path), NUCLEO_SD_MOUNT "%s", arg);  // /data/<Folder>/<name>
            char dir[128]; snprintf(dir, sizeof(dir), "%s", path);                       // ensure the folder exists
            char *slash = strrchr(dir, '/'); if (slash && slash != dir) { *slash = 0; mkdir(dir, 0775); }  // idempotent
            FILE *ex = fopen(path, "rb");
            if (ex) {                                  // never silently overwrite (data loss)
                fclose(ex);
                snprintf(reply, rcap, en ? "%s already exists — not overwritten."
                                                  : "%s esiste gia: non lo sovrascrivo.", bn);
                nucleo_anima_note_file(arg);         // it exists -> follow-up "aprilo" can open it
                nucleo_anima_observe("create_file", true);
                tool_done = 0;                         // nothing written
            } else {
                FILE *cf = fopen(path, "wb");
                if (cf) { const char *body = content;   // compose-then-act payload ("" -> empty file)
                          if (body && body[0]) fwrite(body, 1, strlen(body), cf);
                          fclose(cf); snprintf(tool_path, pcap, "%s", arg);
                          nucleo_anima_note_file(arg);     // remember only a real, created file
                          nucleo_anima_observe("create_file", true);
                          nucleo_event_publish("fs.changed", "{\"op\":\"create\",\"by\":\"anima\"}");  // File Commander refresh
                          tool_done = 1; }
                else    { snprintf(reply, rcap, en ? "Can't create %s." : "Non riesco a creare %s.", bn);
                          nucleo_anima_observe("create_file", false); tool_done = 0; }
            }
        }
    }
    // add_event -> append the reminder to the OS calendar (same pairing gate as create_file).
    else if (strcmp(intent, "add_event") == 0) {
        if (!nucleo_auth_request_ok(req)) {
            snprintf(reply, rcap, en ? "Pairing required to add events (enter the PIN)."
                                              : "Per aggiungere eventi devo essere associato (inserisci il PIN).");
            nucleo_anima_observe("add_event", false);
            tool_done = 0;
        } else if (anima_apply_event(content, en, reply, rcap)) {
            nucleo_anima_observe("add_event", true);
            tool_done = 1;
        } else {
            snprintf(reply, rcap, en ? "I couldn't add the event." : "Non sono riuscito ad aggiungere l'evento.");
            nucleo_anima_observe("add_event", false);
            tool_done = 0;
        }
    }
    // set_volume / set_brightness -> apply them here too, exactly like the native executor (app_anima.cpp).
    // The web used to get "Imposto il volume al 50%" back for a change that never happened. arg is "<pct>"
    // (absolute) or "+N"/"-N" (relative); same pairing gate as the other side-effecting tools.
    else if (strcmp(intent, "set_volume") == 0 || strcmp(intent, "set_brightness") == 0) {
        bool vol = strcmp(intent, "set_volume") == 0;
        if (!nucleo_auth_request_ok(req)) {
            snprintf(reply, rcap, en ? "Pairing required to change settings (enter the PIN)."
                                              : "Per cambiare le impostazioni devo essere associato (inserisci il PIN).");
            nucleo_anima_observe(intent, false);
            tool_done = 0;
        } else {
            int cur  = vol ? nucleo_audio_volume() : nucleo_app_brightness();
            int want = (arg[0] == '+' || arg[0] == '-') ? cur + atoi(arg) : atoi(arg);
            if (want < 0) want = 0;
            if (want > 100) want = 100;
            if (vol) nucleo_audio_set_volume(want); else nucleo_app_set_brightness(want);
            nucleo_app_persist_prefs();   // a deliberate "set volume/brightness" survives a reboot (as on the device)
            if (!vol) want = nucleo_app_brightness();   // the setter floors the backlight at 10%: report what applied
            snprintf(reply, rcap, en ? (vol ? "Volume %d%%." : "Brightness %d%%.")
                                              : (vol ? "Volume al %d%%." : "Luminosita al %d%%."), want);
            nucleo_anima_observe(intent, true);
            tool_done = 1;
        }
    }

    return tool_done;
}

static esp_err_t anima_get(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);   // an ANIMA turn spawns the 30 KB worker and can reach PAID cloud (teacher/weather/wiki);
                             // reject before any of that so an unpaired LAN client can't drain credits or the heap.
    const char *q = "";
    char lang[4]; snprintf(lang, sizeof lang, "%.2s", nucleo_i18n_lang());   // real OS code (it/en/es/fr/de)
    char *qbuf = NULL;   // [query string | decoded q] — freed on every return below
    int mode_ov = 0;   // per-request online mode from the web app: 0=none, 1=off, 2=on(hybrid), 3=only
    bool want_reset = false;
    char sidv[24] = "";  // client/conversation id: the web app and Copilot each send their own
    size_t qslen = httpd_req_get_url_query_len(req);
    if (qslen > ANIMA_QS_MAX) return anima_too_long_413(req);
    if (qslen > 0) {
        qbuf = malloc(2 * (qslen + 1));
        if (!qbuf) return anima_busy_503(req);
    }
    if (qbuf && httpd_req_get_url_query_str(req, qbuf, qslen + 1) == ESP_OK) {
        const char *query = qbuf;
        char *val = qbuf + qslen + 1;   // a value is a substring of the query, so qslen + 1 always fits
        if (httpd_query_key_value(query, "q", val, qslen + 1) == ESP_OK) {
            url_decode(val);
            if (strlen(val) > ANIMA_Q_MAX) { free(qbuf); return anima_too_long_413(req); }
            q = val;
        }
        char lv[8];
        // The web client sends its UI language; accept the full supported set (it/en/es/fr/de) so an
        // es/fr/de user gets an online answer in their own language. Unknown codes keep the OS default.
        if (httpd_query_key_value(query, "lang", lv, sizeof(lv)) == ESP_OK && lv[0] && lv[1]) {
            char a = (char)(lv[0] | 0x20), b = (char)(lv[1] | 0x20);
            static const char *ok[] = { "it", "en", "es", "fr", "de" };
            for (size_t i = 0; i < sizeof(ok) / sizeof(ok[0]); i++)
                if (a == ok[i][0] && b == ok[i][1]) { lang[0] = a; lang[1] = b; lang[2] = 0; break; }
        }
        char rv[4];
        if (httpd_query_key_value(query, "reset", rv, sizeof(rv)) == ESP_OK && rv[0] == '1')
            want_reset = true;              // "pulisci conversazione" -> forget device-side context (under the lock)
        if (httpd_query_key_value(query, "sid", sidv, sizeof(sidv)) != ESP_OK) sidv[0] = 0;
        char mv[8];
        if (httpd_query_key_value(query, "mode", mv, sizeof(mv)) == ESP_OK && mv[0]) {
            if (mv[0] == 'o' && mv[1] == 'f') mode_ov = 1;        // off  -> offline-only
            else if (!strcmp(mv, "only"))     mode_ov = 3;        // only -> online-only
            else                              mode_ov = 2;        // on   -> hybrid
        }
    }
    bool en = !(lang[0] == 'i' && lang[1] == 't');   // English floor for the handler's own text (es/fr/de -> English); the LLM reply uses the real code

    // Low-heap guard (see NUCLEO_TLS_MIN_BLOCK/_FREE): when SRAM is too tight for a safe
    // TLS handshake, force this turn OFFLINE so a doomed online attempt can't OOM the web server.
    // The online path UNLOADS the L1 index (~31 KB) right before the handshake, so judge feasibility
    // against the POST-reclaim heap (current largest block + what L1 would free) — not the tighter
    // heap with L1 still resident, which would otherwise veto EVERY online turn on this PSRAM-less
    // chip and silently answer "no internet". A genuinely low turn still falls back safely: the fetch
    // helper (online_tls_heap_too_low) re-checks the real contiguous block before mbedTLS allocates.
    size_t l1_reclaim = nucleo_anima_l1_heap_bytes();   // freed right before the handshake in the online path
#if NUCLEO_HEAPLOG
    // Snapshot + IN/OUT delta are gated as a unit: when heap logging is off this whole block (and the
    // heap_caps reads) vanishes — no cost, no set-but-unused warning on heap_in.
    size_t heap_in = heap_caps_get_free_size(MALLOC_CAP_DEFAULT);
    ESP_LOGI(TAG, "anima IN q='%.40s' mode=%d free=%u largest=%u l1=%u",
             q, mode_ov, (unsigned)heap_in,
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT),
             (unsigned)l1_reclaim);
#endif
    // NEVER downgrade an explicit ONLINE-ONLY request (mode_ov==3) to offline: that would silently
    // answer from the offline cascade in "solo online" mode — exactly what the user forbids. The online
    // path re-checks the real contiguous block right before mbedTLS (online_tls_heap_too_low) and the
    // online-only cascade returns an honest "no answer" instead of OOM-ing. Hybrid (2) and default (0)
    // still fall back to offline under pressure, which is their contract.
    if (mode_ov != 1 && mode_ov != 3 &&
        (heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) + l1_reclaim < NUCLEO_TLS_MIN_BLOCK ||
         heap_caps_get_free_size(MALLOC_CAP_INTERNAL)          + l1_reclaim < NUCLEO_TLS_MIN_FREE)) {
        mode_ov = 1;   // off -> offline-only for this turn
    }

    // Spine gate: serialize the cascade against the native ANIMA worker so only one owner touches the
    // shared L1/session state (fixes the concurrent use-after-free that rebooted the device). httpd must
    // NEVER block -> try-only; on contention return a lean 503 "busy, retry" (no new endpoint, ~30 B).
    if (!nucleo_anima_try_lock()) {
        free(qbuf);
        return anima_busy_503(req);
    }

    // ONE conversation per client. The device holds a single session (a slot per client would cost
    // ~2.5 KB .bss each), so the web app, Copilot and PTT shared one follow-up frame: "e newton?" from
    // Copilot chained off the ANIMA app's last question. A request whose sid differs from the last one
    // starts a fresh context instead. Done under the spine lock, like the explicit reset (which used to
    // memset the session unlocked, racing a voice query).
    static char s_last_sid[24];
    if (sidv[0]) {
        if (s_last_sid[0] && strcmp(s_last_sid, sidv) != 0) want_reset = true;
        snprintf(s_last_sid, sizeof s_last_sid, "%s", sidv);
    }
    if (want_reset) nucleo_anima_reset_session();

    // Memory-only ANIMA (Web Client server-Solo: the web OS owns the heap) or none at all (lean first-boot
    // setup): never spawn the 30 KB worker. Personal memory runs right here on the httpd stack; anything else
    // is a 503 "not_ready" the web clients answer from the browser brain. It used to be a 200 "I don't know",
    // which every client took for the device's real answer — My Facts lost every fact taught from the web OS.
    anima_query_job_t qj = { .q = q, .lang = lang };
    bool ran = false;
    if (!nucleo_anima_ready()) {
        bool mem = nucleo_anima_memory_only();
        size_t left = anima_stack_left();
        ran = mem && left >= ANIMA_LITE_NEED && nucleo_anima_query_memory(q, lang, &qj.out) != 0;
        if (!ran) {
            nucleo_anima_unlock();
            free(qbuf);
            if (mem && left < ANIMA_LITE_NEED) {
                ESP_LOGW(TAG, "anima memory: stack left %u B < %u", (unsigned)left, (unsigned)ANIMA_LITE_NEED);
                return anima_busy_503(req);
            }
            return anima_not_ready_503(req);
        }
        mode_ov = 0;                       // no online mode was applied: nothing to restore below
    }

    // Apply a per-request online mode (web ANIMA mode selector), saving/restoring the device-global
    // state so this never clobbers the native Settings toggle. Mirrors the sim's `mode` param.
    bool saved_online = nucleo_anima_online_enabled();
    bool saved_only   = nucleo_anima_online_only_enabled();
    if (mode_ov == 1)      { nucleo_anima_set_online(false); nucleo_anima_set_online_only(false); }
    else if (mode_ov == 2) { nucleo_anima_set_online(true);  nucleo_anima_set_online_only(false); }
    else if (mode_ov == 3) { nucleo_anima_set_online(true);  nucleo_anima_set_online_only(true); }

    // Run the cascade on a transient 30 KB worker (NOT in this lean httpd task — see anima_run_offthread).
    if (!ran) ran = anima_run_offthread(anima_query_thunk, &qj);
    if (!ran) {
        // The heap can't carve 30 KB right now (the ADV with the web OS on: largest block ~13 KB, so this
        // used to answer "busy" to EVERYTHING). The personal-memory tiers run right here instead (see
        // anima_stack_left), so "mi chiamo…"/"ricorda che…" still land in the device's own memory. Anything
        // else stays a lean 503 — the browser answers it with the same engine, and sends device actions to
        // /api/anima/act.
        size_t left = anima_stack_left();
        if (left >= ANIMA_LITE_NEED) {
            ran = nucleo_anima_query_memory(q, lang, &qj.out) != 0;
            ESP_LOGI(TAG, "anima lite: %s, stack left %u B, httpd min %u B", ran ? "memory" : "not memory",
                     (unsigned)left, (unsigned)(uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t)));
        } else {
            ESP_LOGW(TAG, "anima lite: skipped, stack left %u B < %u", (unsigned)left, (unsigned)ANIMA_LITE_NEED);
        }
    }
    if (!ran) {
        // Neither fits (or not a memory utterance) -> restore the mode override + spine and 503.
        if (mode_ov) {
            bool want_online = (mode_ov != 1), want_only = (mode_ov == 3);
            if (nucleo_anima_online_enabled() == want_online && nucleo_anima_online_only_enabled() == want_only) {
                nucleo_anima_set_online(saved_online); nucleo_anima_set_online_only(saved_only);
            }
        }
        nucleo_anima_unlock();
        free(qbuf);
        return anima_busy_503(req);
    }
    anima_result_t r = qj.out;

    if (mode_ov) {
        // Compare-and-restore: restore the saved mode ONLY if the globals still hold OUR override.
        // The native Settings tab writes these flags from the UI task without the spine lock — a
        // blind restore here silently cancelled a toggle the user made during a long online query.
        bool want_online = (mode_ov != 1), want_only = (mode_ov == 3);
        if (nucleo_anima_online_enabled() == want_online && nucleo_anima_online_only_enabled() == want_only) {
            nucleo_anima_set_online(saved_online); nucleo_anima_set_online_only(saved_only);
        }
    }
    nucleo_anima_unlock();                 // spine released; r is a local copy, the reply-building below touches no shared ANIMA state

    // Resolve a live SYSTEM value into the reply template's {value} placeholder (localized).
    char reply[1100];  // capabilities/agenda answers are long; a code snippet from the online model longer
    if (r.action == ANIMA_ACT_SYSTEM) {
        char value[640]; snprintf(value, sizeof(value), "%s", en ? "unavailable" : "non disponibile");
        if (!strcmp(r.arg, "time")) {
            time_t now = time(NULL); struct tm *tm = localtime(&now);
            if (tm && now > 1672531200) nucleo_tts_speak_time(value, (int)sizeof(value), tm->tm_hour, tm->tm_min, en ? "en" : "it");
            else snprintf(value, sizeof(value), "%s", en ? "I don't know the time: the clock isn't set" : "Non conosco l'ora: l'orologio non e' impostato");
        } else if (!strcmp(r.arg, "storage")) {
            nucleo_storage_refresh();
            const nucleo_storage_info_t *st = nucleo_storage_info();
            if (st->mounted)
                snprintf(value, sizeof(value), en ? "%.1f GB free of %.1f GB" : "%.1f GB liberi su %.1f GB",
                         st->free_bytes / 1e9, st->total_bytes / 1e9);
        } else if (!strcmp(r.arg, "date") || !strcmp(r.arg, "year") || !strcmp(r.arg, "season")) {
            // Computed-from-state: derive date/year/season from the (NTP-synced) RTC. Always exact.
            static const char *WD_IT[] = {"domenica","lunedi","martedi","mercoledi","giovedi","venerdi","sabato"};
            static const char *WD_EN[] = {"Sunday","Monday","Tuesday","Wednesday","Thursday","Friday","Saturday"};
            static const char *MO_IT[] = {"gennaio","febbraio","marzo","aprile","maggio","giugno","luglio","agosto","settembre","ottobre","novembre","dicembre"};
            static const char *MO_EN[] = {"January","February","March","April","May","June","July","August","September","October","November","December"};
            static const char *SE_IT[] = {"inverno","primavera","estate","autunno"};
            static const char *SE_EN[] = {"winter","spring","summer","autumn"};
            time_t now = time(NULL); struct tm *tm = localtime(&now);
            if (tm) {
                int y = tm->tm_year + 1900, mo = tm->tm_mon, wd = tm->tm_wday, d = tm->tm_mday;
                if (!strcmp(r.arg, "year")) {
                    snprintf(value, sizeof(value), "%d", y);
                } else if (!strcmp(r.arg, "season")) {
                    // Astronomical seasons (Northern hemisphere): they turn at the equinoxes/
                    // solstices ~the 20th-22nd, NOT the 1st — so 3 June is still SPRING, not summer.
                    int s = ((mo == 2 && d >= 20) || mo == 3 || mo == 4 || (mo == 5 && d <= 20)) ? 1   // spring
                          : ((mo == 5 && d >= 21) || mo == 6 || mo == 7 || (mo == 8 && d <= 22)) ? 2   // summer
                          : ((mo == 8 && d >= 23) || mo == 9 || mo == 10 || (mo == 11 && d <= 20)) ? 3 // autumn
                          : 0;                                                                          // winter
                    snprintf(value, sizeof(value), "%s", en ? SE_EN[s] : SE_IT[s]);
                } else {  // date
                    if (en) snprintf(value, sizeof(value), "Today is %s, %s %d %d", WD_EN[wd], MO_EN[mo], d, y);
                    else    snprintf(value, sizeof(value), "Oggi e %s %d %s %d", WD_IT[wd], d, MO_IT[mo], y);
                }
            }
        } else if (!strcmp(r.arg, "agenda")) {
            // Read today's appointments from the OS calendar (/system/config/calendar.json,
            // { events: { "YYYY-MM-DD": [ {time,text,id} ] } }) and filter by the RTC date.
            snprintf(value, sizeof(value), en ? "you have no events today" : "oggi non hai impegni");
            time_t now = time(NULL); struct tm *tm = localtime(&now);
            FILE *f = tm ? fopen(NUCLEO_SD_MOUNT "/system/config/calendar.json", "rb") : NULL;
            if (f) {
                fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
                char *buf = (sz > 0 && sz < 32768) ? malloc(sz + 1) : NULL;   // same cap as apply_event
                if (buf && fread(buf, 1, sz, f) == (size_t)sz) {
                    buf[sz] = 0;
                    char key[16];   // bound the args so the formatter proves it fits (real values unchanged)
                    snprintf(key, sizeof(key), "%04d-%02d-%02d", (tm->tm_year + 1900) % 10000, (tm->tm_mon + 1) % 100, tm->tm_mday % 100);
                    cJSON *root = cJSON_Parse(buf);
                    cJSON *evs = root ? cJSON_GetObjectItem(root, "events") : NULL;
                    cJSON *today = evs ? cJSON_GetObjectItem(evs, key) : NULL;
                    int cnt = (today && cJSON_IsArray(today)) ? cJSON_GetArraySize(today) : 0;
                    if (cnt > 0) {
                        char list[200] = ""; cJSON *ev;
                        cJSON_ArrayForEach(ev, today) {
                            const cJSON *t = cJSON_GetObjectItem(ev, "time"), *tx = cJSON_GetObjectItem(ev, "text");
                            const char *ts = cJSON_IsString(t) ? t->valuestring : "", *txs = cJSON_IsString(tx) ? tx->valuestring : "";
                            char one[96]; snprintf(one, sizeof(one), "%s%s%s", ts, ts[0] ? " " : "", txs);
                            if (list[0] && strlen(list) + strlen(one) + 3 < sizeof(list)) strncat(list, "; ", sizeof(list) - strlen(list) - 1);
                            if (strlen(list) + strlen(one) + 1 < sizeof(list)) strncat(list, one, sizeof(list) - strlen(list) - 1);
                        }
                        if (en) snprintf(value, sizeof(value), "you have %d today: %s", cnt, list);
                        else    snprintf(value, sizeof(value), "oggi hai %d %s: %s", cnt, cnt == 1 ? "impegno" : "impegni", list);
                    }
                    if (root) cJSON_Delete(root);
                }
                free(buf); fclose(f);
            }
        } else if (!strcmp(r.arg, "capabilities")) {
            // DYNAMIC "what can I do": the live app list (from the registry) + the pillars.
            const nucleo_app_t *apps = nucleo_registry_apps(); int n = nucleo_registry_count();
            char applist[80] = ""; int shown = 0;
            for (int i = 0; i < n && shown < 5; i++) {
                const char *nm = apps[i].name[0] ? apps[i].name : apps[i].id;
                if (applist[0] && strlen(applist) + strlen(nm) + 3 < sizeof(applist)) strncat(applist, ", ", sizeof(applist) - strlen(applist) - 1);
                if (strlen(applist) + strlen(nm) + 1 < sizeof(applist)) { strncat(applist, nm, sizeof(applist) - strlen(applist) - 1); shown++; }
            }
            if (en) snprintf(value, sizeof(value),
                "I can open your %d apps (%s...), tell time/date/season/space/battery, give a city's weather online, manage your calendar (add reminders, read today's), solve math/physics/geometry/vectors and Ohm's law, convert units, write spreadsheet formulas, create files, and answer about NucleoOS, C, electronics and general topics. I fix typos and, when a topic is both a fact and a skill, I ask which you mean.", n, applist);
            else snprintf(value, sizeof(value),
                "Posso aprire le tue %d app (%s...), darti ora/data/stagione/spazio/batteria, il meteo online di una citta, gestire il calendario (aggiungo promemoria e leggo gli impegni), risolvere matematica/fisica/geometria/vettori e la legge di Ohm, fare conversioni, scrivere formule per il foglio di calcolo, creare file, e rispondere su NucleoOS, C, elettronica e cultura generale. Correggo i refusi e, se un argomento e sia nozione sia skill, ti chiedo quale intendi.", n, applist);
        } else if (!strcmp(r.arg, "network")) {
            // Live Wi-Fi state (the same source as /api/status): mode + SSID + IP.
            const char *mode = nucleo_setup_mode(), *ssid = nucleo_setup_ssid(), *ip = nucleo_setup_ip();
            if (mode && !strcmp(mode, "ap"))
                snprintf(value, sizeof(value), en ? "I'm a Wi-Fi hotspot \"%s\", IP %s" : "Sono un hotspot Wi-Fi \"%s\", IP %s", ssid, ip);
            else if (ssid && ssid[0])
                snprintf(value, sizeof(value), en ? "connected to \"%s\", IP %s" : "connesso a \"%s\", IP %s", ssid, ip);
            else
                snprintf(value, sizeof(value), en ? "not connected" : "non connesso");
        } else if (!strcmp(r.arg, "ram")) {
            // Free heap right now (MALLOC_CAP_DEFAULT), in KB — the live RAM headroom.
            unsigned kb = (unsigned)(heap_caps_get_free_size(MALLOC_CAP_DEFAULT) / 1024);
            snprintf(value, sizeof(value), en ? "%u KB of RAM free" : "%u KB di RAM liberi", kb);
        } else if (!strcmp(r.arg, "version")) {
            const esp_app_desc_t *d = esp_app_get_description();
            snprintf(value, sizeof(value), "NucleoOS %s", d ? d->version : "?");
        } else if (!strcmp(r.arg, "uptime")) {
            long s = (long)(esp_timer_get_time() / 1000000);
            int dd = (int)(s / 86400), hh = (int)((s % 86400) / 3600), mm = (int)((s % 3600) / 60);
            if (dd)      snprintf(value, sizeof(value), en ? "%dd %dh" : "%dg %dh", dd, hh);
            else if (hh) snprintf(value, sizeof(value), "%dh %dm", hh, mm);
            else         snprintf(value, sizeof(value), "%dm", mm);
        }
        const char *ph = strstr(r.reply, "{value}");
        if (ph) snprintf(reply, sizeof(reply), "%.*s%s%s", (int)(ph - r.reply), r.reply, value, ph + 7);
        else    snprintf(reply, sizeof(reply), "%s", r.reply);
    } else {
        snprintf(reply, sizeof(reply), "%s", r.reply);
    }

    // Tool execution (function calling): the cascade decided, the device carries it out (anima_exec_tool).
    char tool_path[96] = "";
    int tool_done = r.action == ANIMA_ACT_TOOL
        ? anima_exec_tool(req, r.intent, r.arg, nucleo_anima_tool_content(), en, reply, sizeof(reply), tool_path, sizeof(tool_path))
        : -1;

    const char *tier = r.tier == ANIMA_TIER_COMMAND ? "command" :
                       r.tier == ANIMA_TIER_FACT ? "fact" :
                       r.tier == ANIMA_TIER_REMOTE ? "remote" : "none";   // REMOTE = weather/fx/grok/wiki; was mis-serialized as "none"
    const char *action = r.action == ANIMA_ACT_LAUNCH ? "launch" :
                         r.action == ANIMA_ACT_SYSTEM ? "system" :
                         r.action == ANIMA_ACT_ANSWER ? "answer" :
                         r.action == ANIMA_ACT_TOOL ? "tool" : "none";

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "query", q);
    cJSON_AddStringToObject(root, "tier", tier);
    cJSON_AddStringToObject(root, "action", action);
    cJSON_AddStringToObject(root, "arg", r.arg);
    // A long online answer (a multi-line code snippet) overruns the fixed reply[] — serve the full
    // heap-channel text verbatim when present (cJSON handles long strings; the web renders the fenced block).
    const char *long_reply = nucleo_anima_long_reply();
    cJSON_AddStringToObject(root, "reply", (long_reply && long_reply[0]) ? long_reply : reply);
    if (tool_path[0]) cJSON_AddStringToObject(root, "path", tool_path);
    if (tool_done >= 0) cJSON_AddBoolToObject(root, "done", tool_done);   // executed-tool outcome (absent otherwise)
    cJSON_AddStringToObject(root, "tool", r.action == ANIMA_ACT_TOOL ? r.intent : "");
    cJSON_AddNumberToObject(root, "confidence", r.confidence);
    // micro-thought: the structured decision behind the reply (observable plan).
    const char *domain = strcmp(r.intent, "clarify") == 0 ? "clarify" :   // before FACT: L1 clarify is tier FACT
                         strcmp(r.intent, "weather") == 0 ? "meteo" :
                         strcmp(r.intent, "fx") == 0 ? "cambio" :
                         strcmp(r.intent, "grok") == 0 ? "online" :
                         r.tier == ANIMA_TIER_REMOTE ? "online" :
                         r.tier == ANIMA_TIER_FACT ? "knowledge" :
                         strcmp(r.intent, "capabilities") == 0 ? "faq" :
                         strcmp(r.intent, "agenda") == 0 ? "agenda" :
                         (strcmp(r.intent,"calc")==0 || strcmp(r.intent,"percent")==0 ||
                          strcmp(r.intent,"convert")==0 || strcmp(r.intent,"ohm")==0) ? "calc" :
                         r.action == ANIMA_ACT_TOOL ? "tool" :
                         r.action == ANIMA_ACT_SYSTEM ? "system" :
                         r.action == ANIMA_ACT_LAUNCH ? "app" :
                         r.action == ANIMA_ACT_ANSWER ? "faq" : "none";
    cJSON_AddStringToObject(root, "domain", domain);
    cJSON_AddStringToObject(root, "intent", r.intent);
    cJSON_AddStringToObject(root, "lang", lang);
    cJSON_AddNumberToObject(root, "budget", r.budget);
    cJSON_AddBoolToObject(root, "memory", r.from_memory ? 1 : 0);
    cJSON_AddStringToObject(root, "state", r.state);            // FSM state (controller observability)
    cJSON_AddBoolToObject(root, "awaiting", r.awaiting ? 1 : 0); // 1 = reply is a question awaiting input
    cJSON_AddStringToObject(root, "corrected", r.corrected);    // typo-corrected query understood ("" if clean)
    cJSON_AddStringToObject(root, "trace", r.trace);            // visible reasoning step-log (" · " joined)

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, out);   // same-origin only: the assistant can't be driven cross-origin
    cJSON_free(out);

#if NUCLEO_HEAPLOG
    // Per-query accounting. delta = heap NOT given back this turn (a steady-state leak if > 0 over
    // many identical queries). stack = bytes of THIS task's stack still unused at its deepest point
    // (uxTaskGetStackHighWaterMark, words->bytes): the cascade + a TLS handshake run in this 16 KB
    // httpd task, and a small remaining margin here means the next reboot may be a stack overflow,
    // NOT a heap OOM — a distinction the free/largest numbers alone can't make.
    size_t heap_out = heap_caps_get_free_size(MALLOC_CAP_DEFAULT);
    ESP_LOGI(TAG, "anima OUT tier=%s delta=%d free=%u largest=%u min=%u stackleft=%u",
             tier, (int)((long)heap_in - (long)heap_out), (unsigned)heap_out,
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)(uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t)));
#endif
    free(qbuf);   // after the OUT snapshot, so the per-query delta stays a clean leak signal
    return ESP_OK;
}

// POST /api/anima/act {"tool","arg","content","reply","lang"} -> carry out a device action the BROWSER's
// engine decided. The web app runs the very same cascade in WASM (parity-certified), so when this heap can't
// carve the 30 KB worker (/api/anima answers busy) the decision is already made: only the device can make it
// HAPPEN. No cascade here: the same executor as /api/anima, on this task. Every field is client-supplied, so
// it is validated as strictly as the cascade would have produced it: one of the four device tools, a create
// path of the exact shape the engine emits (/data/<Documents|Music|Pictures|Videos>/<name>), a bounded
// payload, a numeric volume/brightness. Paired only, like every write.
static bool anima_act_path_ok(const char *arg)
{
    static const char *const dirs[] = { "Documents", "Music", "Pictures", "Videos", NULL };
    if (strncmp(arg, "/data/", 6) != 0 || strstr(arg, "..") || strchr(arg, '\\')) return false;
    const char *d = arg + 6, *sl = strchr(d, '/');
    if (!sl || !sl[1] || strchr(sl + 1, '/')) return false;          // exactly /data/<dir>/<name>
    bool known = false;
    for (int i = 0; dirs[i]; i++) if ((size_t)(sl - d) == strlen(dirs[i]) && !strncmp(d, dirs[i], (size_t)(sl - d))) known = true;
    if (!known) return false;
    for (const unsigned char *c = (const unsigned char *)sl + 1; *c; c++) if (*c < 0x20) return false;
    char abs[128]; snprintf(abs, sizeof abs, NUCLEO_SD_MOUNT "%s", arg);
    return !nucleo_fs_is_protected(abs);
}
static bool anima_act_pct_ok(const char *a)
{
    if (*a == '+' || *a == '-') a++;
    int n = 0; for (; *a; a++, n++) if (*a < '0' || *a > '9') return false;
    return n >= 1 && n <= 3;
}
static esp_err_t anima_act_post(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);
    int blen = req->content_len;
    if (blen <= 0 || blen > 1024) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body"); return ESP_FAIL; }
    char *buf = malloc(blen + 1);
    if (!buf) return anima_busy_503(req);
    int got = 0;
    while (got < blen) { int n = httpd_req_recv(req, buf + got, blen - got); if (n <= 0) break; got += n; }
    buf[got] = 0;
    cJSON *in = got == blen ? cJSON_Parse(buf) : NULL;
    free(buf);
    const cJSON *jt = in ? cJSON_GetObjectItem(in, "tool") : NULL, *ja = in ? cJSON_GetObjectItem(in, "arg") : NULL;
    const cJSON *jc = in ? cJSON_GetObjectItem(in, "content") : NULL, *jr = in ? cJSON_GetObjectItem(in, "reply") : NULL;
    const cJSON *jl = in ? cJSON_GetObjectItem(in, "lang") : NULL;
    const char *tool = cJSON_IsString(jt) ? jt->valuestring : "", *arg = cJSON_IsString(ja) ? ja->valuestring : "";
    const char *content = cJSON_IsString(jc) ? jc->valuestring : "";
    bool en = cJSON_IsString(jl) && jl->valuestring[0] == 'e';
    bool ok = strlen(arg) < 64 && strlen(content) < 200;           // the engine's own arg[64] / tool content caps
    if (ok && !strcmp(tool, "create_file"))      ok = anima_act_path_ok(arg);
    else if (ok && !strcmp(tool, "add_event"))   ok = content[0] != 0;
    else if (ok && (!strcmp(tool, "set_volume") || !strcmp(tool, "set_brightness"))) ok = anima_act_pct_ok(arg);
    else ok = false;
    if (!ok) { if (in) cJSON_Delete(in); httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "tool"); return ESP_FAIL; }
    // The executors also note the outcome in the ANIMA session (last file, observe): same spine as a query.
    if (!nucleo_anima_try_lock()) { cJSON_Delete(in); return anima_busy_503(req); }
    char reply[256];
    snprintf(reply, sizeof reply, "%s", cJSON_IsString(jr) && jr->valuestring[0] ? jr->valuestring : (en ? "Done." : "Fatto."));
    char tool_path[96] = "";
    int done = anima_exec_tool(req, tool, arg, content, en, reply, sizeof reply, tool_path, sizeof tool_path);
    nucleo_anima_unlock();
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "tier", "command");
    cJSON_AddStringToObject(root, "action", "tool");
    cJSON_AddStringToObject(root, "intent", tool);
    cJSON_AddStringToObject(root, "tool", tool);
    cJSON_AddStringToObject(root, "arg", arg);
    cJSON_AddStringToObject(root, "reply", reply);
    if (tool_path[0]) cJSON_AddStringToObject(root, "path", tool_path);
    cJSON_AddBoolToObject(root, "done", done == 1);
    cJSON_AddNumberToObject(root, "confidence", 95);
    cJSON_AddStringToObject(root, "domain", "tool");
    cJSON_AddStringToObject(root, "state", "tool");
    cJSON_AddStringToObject(root, "trace", "L0 tool | device");
    cJSON_Delete(in);
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!out) return anima_busy_503(req);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, out);
    cJSON_free(out);
    return ESP_OK;
}

// GET /api/anima/verify?kind=numeric|fact&key=...&asserted=...&lang=it
// CROSS-SUBSTRATE GROUNDED VERIFICATION (ANIMA Forge): judge ONE structured claim — extracted by the
// browser from a GENERATIVE (M4 local-LLM / M3 Grok) answer — against the device's own zero-hallucination
// brain. Read-only, no side effects, same-origin. Returns {checks:[{status,evidence}]} so the web client
// folds it into the verdict (confirmed/contradicted/unknown → pass/veto/warn). The CASCADE side
// (nucleo_anima_verify_claim) is host-gated by tools/anima-host/forge-verify-claim.test.mjs; this thin
// wrapper compiles only under ESP-IDF — confirm on the next flash to the .166.
static esp_err_t anima_verify_get(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);   // same worker/heavy-op exposure as anima_get -> paired only
    char kind[16] = { 0 }, key[160] = { 0 }, asserted[128] = { 0 }, lang[4]; strcpy(lang, nucleo_i18n_is_it() ? "it" : "en");
    char query[440];
    if (httpd_req_get_url_query_len(req) > 0 &&
        httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char v[200];
        if (httpd_query_key_value(query, "kind", v, sizeof v) == ESP_OK)     { url_decode(v); strncpy(kind, v, sizeof(kind) - 1); }
        if (httpd_query_key_value(query, "key", v, sizeof v) == ESP_OK)      { url_decode(v); strncpy(key, v, sizeof(key) - 1); }
        if (httpd_query_key_value(query, "asserted", v, sizeof v) == ESP_OK) { url_decode(v); strncpy(asserted, v, sizeof(asserted) - 1); }
        char lv[8];
        if (httpd_query_key_value(query, "lang", lv, sizeof lv) == ESP_OK && lv[0]) strcpy(lang, (lv[0] == 'i' || lv[0] == 'I') ? "it" : "en");
    }
    // Spine gate, same pattern as anima_get: verify_claim walks L1/HDC (shared index, the HDC global
    // scratch) — concurrent with a native query it double-frees g_simcnt/g_bcnt. Try-only, never block.
    if (!nucleo_anima_try_lock()) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_hdr(req, "Retry-After", "1");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"busy\":true,\"retry_after_ms\":250}");
        return ESP_OK;
    }
    char ev[256] = { 0 };
    // verify_claim walks L1/HDC (deep stack) — run it on the transient 30 KB worker, not this lean task.
    anima_verify_job_t vj = { .kind = kind, .key = key, .asserted = asserted, .lang = lang, .ev = ev, .evcap = sizeof ev };
    if (!anima_run_offthread(anima_verify_thunk, &vj)) {
        nucleo_anima_unlock();
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_hdr(req, "Retry-After", "1");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"busy\":true,\"retry_after_ms\":250}");
        return ESP_OK;
    }
    anima_verify_t vr = vj.out;
    nucleo_anima_unlock();
    const char *st = vr == ANIMA_VERIFY_CONFIRMED ? "confirmed" : vr == ANIMA_VERIFY_CONTRADICTED ? "contradicted" : "unknown";
    cJSON *root = cJSON_CreateObject();
    cJSON *arr = cJSON_AddArrayToObject(root, "checks");
    cJSON *c = cJSON_CreateObject();
    cJSON_AddStringToObject(c, "status", st);
    cJSON_AddStringToObject(c, "evidence", ev);
    cJSON_AddItemToArray(arr, c);
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, out);
    cJSON_free(out);
    return ESP_OK;
}

// Free the idle offline index if contiguous heap is tight, so a boot-time API burst (the desktop shell
// fires /api/apps + /api/associations + several /api/fs reads as it loads) has the RAM to respond FAST
// instead of 503-ing or queuing on the single-task server. Mirrors the webfs static-serve reclaim; the
// index reloads from SD on the next ANIMA query. No-op once already reclaimed; ungated by any key.
static void api_reclaim_if_low(void)
{
    if (heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) < (40 * 1024))
        (void)nucleo_anima_l1_unload_if_idle();
}

// GET /api/apps -> installed apps with display fields for the desktop shell.
//
// STREAMED one app at a time (chunked), never built as one big buffer. The old version serialized all
// ~46 apps into a single ~10-20 KB contiguous string via cJSON_PrintUnformatted; on this PSRAM-less
// chip, once Wi-Fi + httpd had fragmented the heap (largest free block ~7-15 KB) that alloc FAILED and
// the handler sent an EMPTY 200 -> the shell drew a desktop with NO apps ("le app sono sparite"). Here
// each app is serialized on its own (a ~200-byte object) and flushed as a chunk, so the peak allocation
// is one small app object regardless of how many are installed -> it works even at a few KB free.
// The web apps the web OS's Store installed from the browser (capability apps.install): one per folder of
// NUCLEO_STORE_APPS_DIR that holds the signed package (.package.sig) and its manifest, unless a system app
// (/apps/<id>, or a registry entry) has the same id. Marked "store": the shell opens them sandboxed, with no
// origin, and grants only the permissions their signed manifest declares. One app object at a time, like
// the registry's: the manifest is read into a small buffer and freed before the next one.
static bool store_id_ok(const char *s)
{
    size_t n = strlen(s);
    if (n < 2 || n > 32 || !islower((unsigned char)s[0])) return false;
    for (size_t i = 0; i < n; i++)
        if (!islower((unsigned char)s[i]) && !isdigit((unsigned char)s[i]) && s[i] != '-') return false;
    return true;
}

static bool perm_ok(const char *s)
{
    size_t n = strlen(s);
    if (n < 1 || n > 32 || !islower((unsigned char)s[0])) return false;
    for (size_t i = 0; i < n; i++)
        if (!islower((unsigned char)s[i]) && !isdigit((unsigned char)s[i]) && !strchr("._-", s[i])) return false;
    return true;
}

static esp_err_t store_apps_stream(httpd_req_t *req, const nucleo_app_t *reg, int nreg, bool *first)
{
    DIR *d = opendir(NUCLEO_SD_MOUNT NUCLEO_STORE_APPS_DIR);
    if (!d) return ESP_OK;                               // nothing installed from the browser yet
    esp_err_t rc = ESP_OK;
    struct dirent *e;
    char p[128];
    struct stat st;
    while (rc == ESP_OK && (e = readdir(d)) != NULL) {
        const char *id = e->d_name;
        if (!store_id_ok(id)) continue;                  // also skips .tmp / .old
        bool taken = false;
        for (int i = 0; i < nreg && !taken; i++) taken = !strcmp(reg[i].id, id);
        snprintf(p, sizeof p, NUCLEO_SD_MOUNT "/apps/%.32s", id);
        if (taken || stat(p, &st) == 0) continue;        // a system app keeps its id
        snprintf(p, sizeof p, NUCLEO_SD_MOUNT NUCLEO_STORE_APPS_DIR "/%.32s/.package.sig", id);
        if (stat(p, &st) != 0) continue;                 // never verified by the Store: not an app
        snprintf(p, sizeof p, NUCLEO_SD_MOUNT NUCLEO_STORE_APPS_DIR "/%.32s/manifest.json", id);
        FILE *f = fopen(p, "rb");
        if (!f) continue;
        char *buf = malloc(4096);
        size_t len = buf ? fread(buf, 1, 4095, f) : 0;
        fclose(f);
        if (!buf) continue;
        buf[len] = 0;
        cJSON *m = cJSON_Parse(buf);
        free(buf);
        if (!m) continue;
        cJSON *a = cJSON_CreateObject();
        if (a) {
            const cJSON *nm = cJSON_GetObjectItemCaseSensitive(m, "name");
            const cJSON *ic = cJSON_GetObjectItemCaseSensitive(m, "icon");
            char route[48];
            snprintf(route, sizeof route, "/apps/%.32s/", id);
            cJSON_AddStringToObject(a, "id", id);
            cJSON_AddStringToObject(a, "name", cJSON_IsString(nm) && nm->valuestring[0] && strlen(nm->valuestring) < 48 ? nm->valuestring : id);
            cJSON_AddStringToObject(a, "route", route);
            cJSON_AddStringToObject(a, "icon", cJSON_IsString(ic) && strlen(ic->valuestring) < 96 ? ic->valuestring : "");
            cJSON_AddBoolToObject(a, "enabled", true);
            cJSON_AddBoolToObject(a, "store", true);
            cJSON *perms = cJSON_AddArrayToObject(a, "permissions");
            const cJSON *pl = cJSON_GetObjectItemCaseSensitive(m, "permissions"), *it;
            if (perms && cJSON_IsArray(pl))
                cJSON_ArrayForEach(it, pl)
                    if (cJSON_IsString(it) && perm_ok(it->valuestring)) cJSON_AddItemToArray(perms, cJSON_CreateString(it->valuestring));
        }
        cJSON_Delete(m);
        if (!a) continue;
        char *one = cJSON_PrintUnformatted(a);
        cJSON_Delete(a);
        if (!one) continue;
        if (!*first) rc = httpd_resp_send_chunk(req, ",", 1);
        if (rc == ESP_OK) rc = httpd_resp_send_chunk(req, one, strlen(one));
        cJSON_free(one);
        *first = false;
    }
    closedir(d);
    return rc;
}

static esp_err_t apps_get(httpd_req_t *req)
{
    api_reclaim_if_low();          // the shell awaits THIS to draw the desktop — never let it starve
    const nucleo_app_t *apps = nucleo_registry_apps();
    int n = nucleo_registry_count();

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    if (httpd_resp_send_chunk(req, "{\"apps\":[", 9) != ESP_OK) return ESP_FAIL;

    bool first = true;
    for (int i = 0; i < n; i++) {
        cJSON *a = cJSON_CreateObject();
        if (!a) continue;          // out of heap for even one object: skip it rather than abort the stream
        cJSON_AddStringToObject(a, "id", apps[i].id);
        cJSON_AddStringToObject(a, "name", apps[i].name);
        char route[40], icon[48];   // rebuilt from the compact registry entry (same strings as the manifest)
        cJSON_AddStringToObject(a, "route", nucleo_registry_route(&apps[i], route, sizeof route));
        cJSON_AddStringToObject(a, "icon", nucleo_registry_icon(&apps[i], icon, sizeof icon));
        cJSON_AddBoolToObject(a, "enabled", apps[i].enabled);
        char *one = cJSON_PrintUnformatted(a);   // small: a single app object (~150-250 bytes)
        cJSON_Delete(a);
        if (!one) continue;
        esp_err_t e = ESP_OK;
        if (!first) e = httpd_resp_send_chunk(req, ",", 1);   // never a zero-length chunk (that would end the response)
        if (e == ESP_OK) e = httpd_resp_send_chunk(req, one, strlen(one));
        cJSON_free(one);
        if (e != ESP_OK) return ESP_FAIL;                     // client gone
        first = false;
    }

    if (store_apps_stream(req, apps, n, &first) != ESP_OK) return ESP_FAIL;
    if (httpd_resp_send_chunk(req, "]}", 2) != ESP_OK) return ESP_FAIL;
    httpd_resp_send_chunk(req, NULL, 0);   // terminate the chunked response
    return ESP_OK;
}

// GET /api/associations -> serves the file-association map for the shell.
static esp_err_t assoc_get(httpd_req_t *req)
{
    FILE *f = fopen(NUCLEO_SD_MOUNT "/system/registry/file-associations.json", "rb");
    if (!f) { httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no associations"); return ESP_FAIL; }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    char buf[512]; size_t r;
    while ((r = fread(buf, 1, sizeof(buf), f)) > 0)
        if (httpd_resp_send_chunk(req, buf, r) != ESP_OK) { fclose(f); return ESP_FAIL; }
    fclose(f);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

// GET /api/proxy?url=<encoded> -> fetch the page server-side and stream it back. The Browser app
// is served BY this device, so a same-origin endpoint sidesteps the browser's CORS wall entirely
// (no third-party CORS proxy). esp_http_client + the built-in cert bundle handle HTTPS + redirects;
// the body is streamed in small chunks so we never buffer a whole page (RAM is scarce here).
// Redirects are followed by hand (disable_auto_redirect + HTTP_EVENT_REDIRECT) so every hop's Location
// goes through the SSRF guard: auto-follow let "evil.example -> 302 -> http://192.168.1.1/" through.
typedef struct { httpd_req_t *req; bool started; char ctype[80]; bool loc_blocked, blocked, skip_body; } proxy_ctx_t;

static esp_err_t proxy_evt(esp_http_client_event_t *e)
{
    proxy_ctx_t *c = (proxy_ctx_t *)e->user_data;
    if (e->event_id == HTTP_EVENT_ON_HEADER) {
        if (e->header_key && !strcasecmp(e->header_key, "Content-Type"))
            snprintf(c->ctype, sizeof c->ctype, "%s", e->header_value ? e->header_value : "");
        else if (e->header_key && !strcasecmp(e->header_key, "Location"))
            c->loc_blocked = location_blocked(e->header_value);
    } else if (e->event_id == HTTP_EVENT_REDIRECT) {
        // Same point where auto-redirect would call set_redirection; the 30x body is dropped either way.
        c->skip_body = true; c->ctype[0] = 0;
        if (c->loc_blocked) c->blocked = true;                 // stop here: perform() ends on this 30x
        else esp_http_client_set_redirection(e->client);       // follow (max_redirection_count still applies)
        c->loc_blocked = false;
    } else if (e->event_id == HTTP_EVENT_ON_FINISH) {
        c->skip_body = false;                                   // next response (after a hop) streams normally
    } else if (e->event_id == HTTP_EVENT_ON_DATA) {
        if (c->skip_body) return ESP_OK;
        if (!c->started) {                          // first byte: commit headers, then stream
            c->started = true;
            httpd_resp_set_type(c->req, c->ctype[0] ? c->ctype : "text/html; charset=utf-8");
        }
        if (e->data_len > 0 &&
            httpd_resp_send_chunk(c->req, (const char *)e->data, e->data_len) != ESP_OK)
            return ESP_FAIL;                        // client gone -> abort the fetch
    }
    return ESP_OK;
}

static esp_err_t proxy_get(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);   // require pairing: an open fetch-any-URL relay is an SSRF/anonymizing-proxy hole
    char query[1600], url[1100] = { 0 };
    if (httpd_req_get_url_query_len(req) == 0 ||
        httpd_req_get_url_query_str(req, query, sizeof query) != ESP_OK ||
        httpd_query_key_value(query, "url", url, sizeof url) != ESP_OK || !url[0]) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing url");
        return ESP_FAIL;
    }
    url_decode(url);
    if (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "url must be http(s)");
        return ESP_FAIL;
    }
    if (url_target_blocked(url)) {
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "target host not allowed");
        return ESP_FAIL;
    }

    // Server-side TLS on a PSRAM-less chip: free the L1 index (~31 KB; reloads on the next ANIMA query)
    // so the handshake has heap, then refuse gracefully if it's STILL too tight — never let mbedTLS
    // OOM-crash the web server (an unguarded fetch here took the device down once). The reclaim is
    // gated (_if_idle): freeing L1 under a running cascade on another task is a use-after-free.
    if (!nucleo_tls_heap_ok()) nucleo_anima_l1_unload_if_idle();
    if (!nucleo_tls_heap_ok()) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_hdr(req, "Retry-After", "3");
        httpd_resp_sendstr(req, "low memory for TLS fetch, retry");
        return ESP_OK;   // pre-stream: ESP_OK keeps the socket alive -> a clean retriable 503, not a reset
    }

    proxy_ctx_t ctx = { .req = req, .started = false, .ctype = { 0 } };
    esp_http_client_config_t cfg = {
        .url = url,
        .event_handler = proxy_evt,
        .user_data = &ctx,
        .crt_bundle_attach = esp_crt_bundle_attach,   // trust public CAs without per-site certs
        .timeout_ms = 15000,
        .buffer_size = 2048,
        .buffer_size_tx = 1536,                        // long request URLs need a bigger TX buffer
        .max_redirection_count = 5,                    // follow 30x (google.com -> www., etc.)
        .disable_auto_redirect = true,                 // ...by hand in proxy_evt, SSRF-checking each hop
        .user_agent = "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 "
                      "(KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36",
    };
    // Take the single heavy-work budget across the whole TLS window (init..cleanup). try-only
    // (timeout 0) so the single httpd task NEVER blocks: if another fetch/transcribe holds it,
    // tell the client to retry — same graceful 503 as the low-heap bail above.
    uint32_t tk = nucleo_arb_acquire(ARB_FG, "proxy", 0);
    if (!tk) { httpd_resp_set_status(req, "503 Service Unavailable");
               httpd_resp_set_hdr(req, "Retry-After", "1");
               httpd_resp_sendstr(req, "busy with another TLS fetch, retry"); return ESP_OK; }

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) { nucleo_arb_release(tk); httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "client init"); return ESP_FAIL; }

    esp_err_t err = esp_http_client_perform(client);   // follows redirects, streams via proxy_evt
    esp_http_client_cleanup(client);
    nucleo_arb_release(tk);                            // TLS torn down -> free the budget (samples heap floor)

    if (!ctx.started) {                                // nothing streamed (network/TLS error or empty body)
        if (ctx.blocked) { httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "redirect target not allowed"); return ESP_FAIL; }
        if (err != ESP_OK) { httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err)); return ESP_FAIL; }
        httpd_resp_set_type(req, "text/html; charset=utf-8");
    }
    httpd_resp_send_chunk(req, NULL, 0);               // terminate the chunked response
    return err == ESP_OK ? ESP_OK : ESP_FAIL;
}

// {GET,POST} /api/llm?url=<encoded https endpoint> -> forward to an OpenAI-compatible LLM API
// (Groq) server-side and stream the (SSE) response back. Same-origin, so the chat app dodges the
// browser CORS wall (like /api/proxy). The caller's Authorization: Bearer <key> header is relayed
// as-is — the key lives in the browser, we only pass it through. A POST with a body STREAMS the request
// straight through (no full-body buffer → context size is NOT heap-bounded); a GET reuses proxy_evt.
// GET /api/anima/caps — tell the web UI which cloud teacher is configured, WITHOUT revealing the key.
// {hasKey · online · enabled · provider?("anthropic"|"openai") · model?}. Lets the shell/app drive
// onboarding and pick the Cloud engine without ever reading the raw key off the SD. Public (read-only,
// no secret) — same exposure as /api/status.
static esp_err_t anima_caps_get(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);   // reveals the configured teacher provider/model + online posture -> config recon, paired only
    char provider[16] = "", model[64] = "";
    bool has_key = nucleo_anima_teacher_info(provider, sizeof provider, model, sizeof model);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "hasKey", has_key);
    cJSON_AddBoolToObject(root, "online", nucleo_anima_online_available());
    cJSON_AddBoolToObject(root, "enabled", nucleo_anima_online_enabled());
    if (has_key) { cJSON_AddStringToObject(root, "provider", provider); cJSON_AddStringToObject(root, "model", model); }
    // Offline L1 brain policy, so the UI can show "offline AI: stood down" and offer the re-enable toggle.
    { int l1m = nucleo_anima_l1_get_mode();
      cJSON_AddStringToObject(root, "l1Mode", l1m == 1 ? "on" : l1m == 2 ? "off" : "auto");
      cJSON_AddBoolToObject(root, "l1Serving", nucleo_anima_l1_serving()); }
    char *out = cJSON_PrintUnformatted(root); cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_sendstr(req, out ? out : "{}");
    if (out) cJSON_free(out);
    return ESP_OK;
}

// POST /api/anima/l1 — set the offline L1 brain policy from the ANIMA web app. A config write, so it
// needs a paired session (the device's own pages carry the cookie). Body: {"mode":"auto|on|off"?, "browserLLM":bool?}.
//   mode       — user override: "on" forces the offline brain on, "off" never serves, "auto" (default)
//                stands it down whenever a stronger brain is available.
//   browserLLM — true when a browser-hosted generative LLM is the active engine, so AUTO frees L1's RAM.
// Returns the resulting {l1Mode,l1Serving}. set_mode/set_external_brain free the index immediately if
// the policy turns L1 off, so the heap is reclaimed the instant the user goes online/local-LLM.
static esp_err_t anima_l1_post(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);   // changes the offline-brain policy (a config write) -> paired only, not "same-origin"
    // Spine gate: set_mode/set_external_brain can free the L1 index — doing that while the native
    // worker is mid-query is the same use-after-free anima_get guards against. Try-only, never block.
    if (!nucleo_anima_try_lock()) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_hdr(req, "Retry-After", "1");
        httpd_resp_sendstr(req, "{\"busy\":true,\"retry_after_ms\":600}");
        return ESP_OK;
    }
    int blen = req->content_len;
    if (blen > 0 && blen < 256) {
        char buf[256]; int got = 0, r;
        while (got < blen) { r = httpd_req_recv(req, buf + got, blen - got); if (r <= 0) break; got += r; }
        buf[got > 0 ? got : 0] = 0;
        cJSON *in = cJSON_Parse(buf);
        if (in) {
            cJSON *m = cJSON_GetObjectItem(in, "mode");
            if (cJSON_IsString(m))
                nucleo_anima_l1_set_mode(!strcmp(m->valuestring, "on") ? 1 : !strcmp(m->valuestring, "off") ? 2 : 0);
            cJSON *b = cJSON_GetObjectItem(in, "browserLLM");
            if (cJSON_IsBool(b)) nucleo_anima_l1_set_external_brain(cJSON_IsTrue(b));
            cJSON_Delete(in);
        }
    }
    nucleo_anima_unlock();
    int l1m = nucleo_anima_l1_get_mode();
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "l1Mode", l1m == 1 ? "on" : l1m == 2 ? "off" : "auto");
    cJSON_AddBoolToObject(root, "l1Serving", nucleo_anima_l1_serving());
    char *out = cJSON_PrintUnformatted(root); cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr(req, out ? out : "{}");
    if (out) cJSON_free(out);
    return ESP_OK;
}

// GET/POST /api/tts — on-device offline voice: "speak" toggle + reading SPEED.
// GET  -> {"enabled":bool,"available":bool,"speed":int%,"speed_min/max/step":int}.
// POST body {"enabled":bool}? sets the toggle; {"speed":int%}? sets the speed (clamped,
// persisted, invalidates the cache); {"say":"text","lang":"it|en"}? makes the device speak right away (test/web
// action — uses the speed already set in this POST). GET (status) is public; the POST is an action
// (speaks + persists the speed) so it requires a paired session.
static esp_err_t tts_handler(httpd_req_t *req)
{
    if (req->method == HTTP_POST) {
        NUCLEO_AUTH_GUARD(req);   // POST makes the device SPEAK arbitrary text + persists the speed -> paired only.
                                 // GET (read-only status) stays public. Mirrors lang_handler's POST-only gate.
        int blen = req->content_len;
        if (blen > 0 && blen < 1024) {
            char buf[1024]; int got = 0, r;
            while (got < blen) { r = httpd_req_recv(req, buf + got, blen - got); if (r <= 0) break; got += r; }
            buf[got > 0 ? got : 0] = 0;
            cJSON *in = cJSON_Parse(buf);
            if (in) {
                cJSON *e = cJSON_GetObjectItem(in, "enabled");
                if (cJSON_IsBool(e)) nucleo_tts_set_enabled(cJSON_IsTrue(e));
                cJSON *sp = cJSON_GetObjectItem(in, "speed");
                if (cJSON_IsNumber(sp)) nucleo_tts_set_speed(sp->valueint);   // BEFORE say -> the test uses the new speed
                cJSON *say = cJSON_GetObjectItem(in, "say");
                if (cJSON_IsString(say) && say->valuestring[0]) {
                    cJSON *l = cJSON_GetObjectItem(in, "lang");
                    nucleo_tts_say(say->valuestring, cJSON_IsString(l) ? l->valuestring : NULL);
                }
                cJSON_Delete(in);
            }
        }
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "enabled", nucleo_tts_enabled());
    cJSON_AddBoolToObject(root, "available", nucleo_tts_available());
    cJSON_AddNumberToObject(root, "speed", nucleo_tts_speed());
    cJSON_AddNumberToObject(root, "speed_min", TTS_SPEED_MIN);
    cJSON_AddNumberToObject(root, "speed_max", TTS_SPEED_MAX);
    cJSON_AddNumberToObject(root, "speed_step", TTS_SPEED_STEP);
    char *out = cJSON_PrintUnformatted(root); cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr(req, out ? out : "{}");
    if (out) cJSON_free(out);
    return ESP_OK;
}

// ---- /api/mail/* : configure SMTP accounts and send mail from the device ----
// Sending uses stored credentials, so every mail endpoint (except the static preset list)
// requires a paired session. Passwords are write-only: never echoed back to clients.
static char *mail_recv_body(httpd_req_t *req, int maxlen, int *outlen) {
    int blen = req->content_len;
    if (blen <= 0 || blen > maxlen) return NULL;
    char *buf = malloc(blen + 1);
    if (!buf) return NULL;
    int got = 0, r;
    while (got < blen) { r = httpd_req_recv(req, buf + got, blen - got); if (r <= 0) break; got += r; }
    buf[got] = 0;
    if (outlen) *outlen = got;
    return buf;
}
static const char *mail_jstr(cJSON *o, const char *k) {
    cJSON *v = cJSON_GetObjectItem(o, k);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}
static void mail_cpy(char *dst, size_t n, const char *src) {
    if (!src) { dst[0] = 0; return; }
    strncpy(dst, src, n - 1); dst[n - 1] = 0;
}

// GET /api/mail/presets -> {"presets":[{name,host,port,tls,hint}]}. Static, public.
static esp_err_t mail_presets_get(httpd_req_t *req) {
    cJSON *root = cJSON_CreateObject();
    cJSON *arr = cJSON_AddArrayToObject(root, "presets");
    for (int i = 0; i < nucleo_mailcfg_preset_count(); ++i) {
        const smtp_preset_t *p = nucleo_mailcfg_preset(i);
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", p->name);
        cJSON_AddStringToObject(o, "host", p->host);
        cJSON_AddNumberToObject(o, "port", p->port);
        cJSON_AddNumberToObject(o, "tls", p->tls);
        cJSON_AddStringToObject(o, "hint", p->hint);
        cJSON_AddItemToArray(arr, o);
    }
    char *out = cJSON_PrintUnformatted(root); cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, out ? out : "{}");
    if (out) cJSON_free(out);
    return ESP_OK;
}

// GET  /api/mail/accounts -> redacted list + default index.
// POST /api/mail/accounts -> save ({idx?,name,host,port,tls,user,pass?,from,from_name,default?})
//                            or delete ({idx, delete:true}). Empty pass keeps the stored one.
static esp_err_t mail_accounts_handler(httpd_req_t *req) {
    NUCLEO_AUTH_GUARD(req);
    if (req->method == HTTP_POST) {
        int len = 0;
        char *buf = mail_recv_body(req, 2048, &len);
        cJSON *in = buf ? cJSON_Parse(buf) : NULL;
        free(buf);
        if (!in) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad json"); return ESP_FAIL; }
        cJSON *jidx = cJSON_GetObjectItem(in, "idx");
        int idx = cJSON_IsNumber(jidx) ? jidx->valueint : -1;
        cJSON *del = cJSON_GetObjectItem(in, "delete");
        if (cJSON_IsTrue(del)) {
            nucleo_mailcfg_delete(idx);
            cJSON_Delete(in);
        } else {
            smtp_account_t a; memset(&a, 0, sizeof a);
            mail_cpy(a.name, sizeof a.name, mail_jstr(in, "name"));
            mail_cpy(a.host, sizeof a.host, mail_jstr(in, "host"));
            mail_cpy(a.user, sizeof a.user, mail_jstr(in, "user"));
            mail_cpy(a.pass, sizeof a.pass, mail_jstr(in, "pass"));       // empty -> keep existing
            mail_cpy(a.from, sizeof a.from, mail_jstr(in, "from"));
            mail_cpy(a.from_name, sizeof a.from_name, mail_jstr(in, "from_name"));
            cJSON *jport = cJSON_GetObjectItem(in, "port");
            a.port = cJSON_IsNumber(jport) ? jport->valueint : 465;
            cJSON *jtls = cJSON_GetObjectItem(in, "tls");
            a.tls = (cJSON_IsNumber(jtls) && jtls->valueint == 1) ? SMTP_TLS_STARTTLS : SMTP_TLS_IMPLICIT;
            if (a.from[0] == 0) mail_cpy(a.from, sizeof a.from, a.user);  // default From: = login
            int saved = nucleo_mailcfg_set(idx, &a);
            cJSON *mkdef = cJSON_GetObjectItem(in, "default");
            if (saved >= 0 && cJSON_IsTrue(mkdef)) nucleo_mailcfg_set_default(saved);
            cJSON_Delete(in);
            if (saved < 0) { httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "save failed (full?)"); return ESP_FAIL; }
        }
    }
    // GET (and POST result): return the redacted list.
    cJSON *root = cJSON_CreateObject();
    cJSON *arr = cJSON_AddArrayToObject(root, "accounts");
    int n = nucleo_mailcfg_count();
    for (int i = 0; i < n; ++i) {
        smtp_account_t a;
        if (!nucleo_mailcfg_get(i, &a)) continue;
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "idx", i);
        cJSON_AddStringToObject(o, "name", a.name);
        cJSON_AddStringToObject(o, "host", a.host);
        cJSON_AddNumberToObject(o, "port", a.port);
        cJSON_AddNumberToObject(o, "tls", a.tls);
        cJSON_AddStringToObject(o, "user", a.user);
        cJSON_AddStringToObject(o, "from", a.from);
        cJSON_AddStringToObject(o, "from_name", a.from_name);
        cJSON_AddBoolToObject(o, "has_pass", a.pass[0] != 0);   // never the value
        cJSON_AddItemToArray(arr, o);
    }
    cJSON_AddNumberToObject(root, "default", nucleo_mailcfg_default());
    char *out = cJSON_PrintUnformatted(root); cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr(req, out ? out : "{}");
    if (out) cJSON_free(out);
    return ESP_OK;
}

// POST /api/mail/send {account?:idx, to, subject, body} -> {ok:bool, error?}.
static esp_err_t mail_send_post(httpd_req_t *req) {
    NUCLEO_AUTH_GUARD(req);
    int len = 0;
    char *buf = mail_recv_body(req, 16 * 1024, &len);
    cJSON *in = buf ? cJSON_Parse(buf) : NULL;
    if (!in) { free(buf); httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad json"); return ESP_FAIL; }

    cJSON *jacc = cJSON_GetObjectItem(in, "account");
    int idx = cJSON_IsNumber(jacc) ? jacc->valueint : nucleo_mailcfg_default();
    const char *to = mail_jstr(in, "to");
    const char *subject = mail_jstr(in, "subject");
    const char *body = mail_jstr(in, "body");

    smtp_account_t acc;
    char errmsg[96] = { 0 };
    esp_err_t e;
    // Reject SMTP header/command injection: a "to" with CR/LF/space/comma (smtp_addr_valid catches these)
    // could smuggle extra RCPT lines; a subject with CR/LF could inject arbitrary headers (hidden Bcc,
    // spoofed From). The recipient goes verbatim into "RCPT TO:" and the subject into the "Subject:" line.
    bool subj_bad = subject && (strchr(subject, '\r') || strchr(subject, '\n'));
    if (idx < 0 || !nucleo_mailcfg_get(idx, &acc)) {
        e = ESP_ERR_INVALID_ARG; strcpy(errmsg, "no account configured");
    } else if (!to || !to[0] || !body) {
        e = ESP_ERR_INVALID_ARG; strcpy(errmsg, "missing to/body");
    } else if (!smtp_addr_valid(to)) {
        e = ESP_ERR_INVALID_ARG; strcpy(errmsg, "invalid recipient address");
    } else if (subj_bad) {
        e = ESP_ERR_INVALID_ARG; strcpy(errmsg, "invalid subject (newline)");
    } else {
        smtp_msg_t msg = { .to = to, .subject = subject ? subject : "", .body = body };
        e = nucleo_smtp_send(&acc, &msg, errmsg, sizeof errmsg);
        nucleo_mailcfg_log_sent(to, subject, e == ESP_OK);
    }
    cJSON_Delete(in);
    free(buf);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", e == ESP_OK);
    if (e != ESP_OK) cJSON_AddStringToObject(root, "error", errmsg[0] ? errmsg : esp_err_to_name(e));
    char *out = cJSON_PrintUnformatted(root); cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (e != ESP_OK) httpd_resp_set_status(req, "502 Bad Gateway");
    httpd_resp_sendstr(req, out ? out : "{\"ok\":false}");
    if (out) cJSON_free(out);
    return ESP_OK;
}

static esp_err_t llm_proxy(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);   // require pairing: same open-relay/SSRF exposure as /api/proxy
    char query[1400], url[1100] = { 0 };
    if (httpd_req_get_url_query_len(req) == 0 ||
        httpd_req_get_url_query_str(req, query, sizeof query) != ESP_OK ||
        httpd_query_key_value(query, "url", url, sizeof url) != ESP_OK || !url[0]) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing url");
        return ESP_FAIL;
    }
    url_decode(url);
    if (strncmp(url, "https://", 8) != 0) {   // LLM APIs are TLS-only; refuse plaintext
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "https only");
        return ESP_FAIL;
    }
    if (url_target_blocked(url)) {
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "target host not allowed");
        return ESP_FAIL;
    }

    char auth[300] = { 0 };
    httpd_req_get_hdr_value_str(req, "Authorization", auth, sizeof auth);   // empty if absent
    // Anthropic (Claude) is NOT OpenAI-compatible: it authenticates with x-api-key + anthropic-version
    // instead of a Bearer token. Forward those (and the browser-direct opt-in) so the same proxy can
    // reach api.anthropic.com when a client routes a Claude call through here instead of calling it direct.
    char xkey[300] = { 0 }, aver[40] = { 0 }, adirect[8] = { 0 };
    httpd_req_get_hdr_value_str(req, "x-api-key", xkey, sizeof xkey);
    httpd_req_get_hdr_value_str(req, "anthropic-version", aver, sizeof aver);
    httpd_req_get_hdr_value_str(req, "anthropic-dangerous-direct-browser-access", adirect, sizeof adirect);

    // The request body (chat JSON) is STREAMED straight through to the upstream — never buffered whole — so a
    // large context costs NO heap (the old 32 KB malloc cap is gone). RAM stays flat regardless of context
    // size: only a ~1 KB scratch buffer moves at a time (mirrors nucleo_anima_transcribe's audio upload). The
    // 1 MB bound is a SANITY cap on a pathological upload that would hog the single httpd task — NOT a RAM limit.
    int blen = req->content_len;
    if (blen > (1 << 20)) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body too large"); return ESP_FAIL; }
    bool stream_req = (req->method == HTTP_POST && blen > 0);

    // Same TLS heap discipline as /api/proxy: reclaim the L1 index (only if no cascade is mid-query),
    // then refuse gracefully (never OOM) if the heap is still too tight for the handshake itself.
    if (!nucleo_tls_heap_ok()) nucleo_anima_l1_unload_if_idle();
    if (!nucleo_tls_heap_ok()) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_hdr(req, "Retry-After", "3");
        httpd_resp_sendstr(req, "low memory for TLS fetch, retry");
        return ESP_OK;   // pre-stream: ESP_OK keeps the socket alive -> a clean retriable 503, not a reset
    }

    proxy_ctx_t ctx = { .req = req, .started = false, .ctype = { 0 } };
    esp_http_client_config_t cfg = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 30000,                           // models can take a while; be generous
        .buffer_size = 2048,
        .buffer_size_tx = 2048,
        .method = (req->method == HTTP_POST) ? HTTP_METHOD_POST : HTTP_METHOD_GET,
        .disable_auto_redirect = true,                 // perform() path: proxy_evt follows + SSRF-checks each hop
    };
    if (!stream_req) { cfg.event_handler = proxy_evt; cfg.user_data = &ctx; }   // GET/empty POST: response streamed by proxy_evt

    // Heavy-work budget across the TLS window (see /api/proxy). try-only: never block the httpd task.
    uint32_t tk = nucleo_arb_acquire(ARB_FG, "llm", 0);
    if (!tk) { httpd_resp_set_status(req, "503 Service Unavailable");
               httpd_resp_set_hdr(req, "Retry-After", "1");
               httpd_resp_sendstr(req, "busy with another TLS fetch, retry"); return ESP_OK; }

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) { nucleo_arb_release(tk); httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "client init"); return ESP_FAIL; }
    esp_http_client_set_header(client, "Content-Type", "application/json");
    if (auth[0])    esp_http_client_set_header(client, "Authorization", auth);
    if (xkey[0])    esp_http_client_set_header(client, "x-api-key", xkey);
    if (aver[0])    esp_http_client_set_header(client, "anthropic-version", aver);
    if (adirect[0]) esp_http_client_set_header(client, "anthropic-dangerous-direct-browser-access", adirect);

    if (!stream_req) {
        // GET or bodyless POST: one-shot perform(); proxy_evt streams the response back chunk by chunk.
        esp_err_t err = esp_http_client_perform(client);
        esp_http_client_cleanup(client);
        nucleo_arb_release(tk);
        if (!ctx.started) {
            if (ctx.blocked) { httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "redirect target not allowed"); return ESP_FAIL; }
            if (err != ESP_OK) { httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err)); return ESP_FAIL; }
            httpd_resp_set_type(req, "application/json");
        }
        httpd_resp_send_chunk(req, NULL, 0);
        return err == ESP_OK ? ESP_OK : ESP_FAIL;
    }

    // POST with a body: STREAM the request through (open + write loop reading from the browser), then STREAM
    // the response back (read loop + send_chunk). The body never resides in RAM whole, so the usable context
    // is bounded by latency, not heap. Same shape as nucleo_anima_transcribe's chunked upload (proven).
    esp_err_t err = esp_http_client_open(client, blen);   // sends request headers incl. Content-Length: blen
    if (err != ESP_OK) { esp_http_client_cleanup(client); nucleo_arb_release(tk); httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err)); return ESP_FAIL; }
    {
        char buf[1024]; int remaining = blen, fail = 0;
        while (remaining > 0) {
            int want = remaining < (int)sizeof buf ? remaining : (int)sizeof buf;
            int rd = httpd_req_recv(req, buf, want);
            if (rd <= 0) { fail = 1; break; }                              // browser disconnected mid-upload
            if (esp_http_client_write(client, buf, rd) < 0) { fail = 1; break; }
            remaining -= rd;
        }
        if (fail) { esp_http_client_close(client); esp_http_client_cleanup(client); nucleo_arb_release(tk);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "relay write failed"); return ESP_FAIL; }
    }
    esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    char *ct = NULL; if (esp_http_client_get_header(client, "Content-Type", &ct) != ESP_OK) ct = NULL;
    char ctype[96]; snprintf(ctype, sizeof ctype, "%s", (ct && ct[0]) ? ct : "application/json");
    httpd_resp_set_type(req, ctype);
    char sline[40] = "200 OK";
    if (status != 200) {                                  // propagate the REAL code: the web UIs + the calibration tier-probe read r.status
        snprintf(sline, sizeof sline, "%d %s", status, status >= 500 ? "Upstream Error" : "Upstream");
        httpd_resp_set_status(req, sline);
    }
    {
        char rbuf[1024]; int n;
        while ((n = esp_http_client_read(client, rbuf, sizeof rbuf)) > 0) {
            if (httpd_resp_send_chunk(req, rbuf, n) != ESP_OK) break;       // browser gone -> stop relaying
        }
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    nucleo_arb_release(tk);                               // TLS torn down -> free the budget
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

// GET /api/transcribe?path=<sd audio>&lang=auto|it|en&summarize=1
// The OS-wide transcription service: streams the recording to cloud Whisper (auto language
// detect, or forced when lang != auto — the OS-language fallback), then summarizes with the
// cloud teacher. Writes <base>.txt + <base>.sum.txt next to the audio and returns the JSON.
// The native Recorder app calls the same nucleo_anima_transcribe/summarize C functions, so the
// transcript/summary sidecars are identical whether triggered from the web or the Cardputer.
static esp_err_t transcribe_get(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);                 // triggers paid cloud calls -> require a paired session
    char query[400], rawp[220] = {0}, lang[16] = "auto", sums[4] = "1";
    if (httpd_req_get_url_query_str(req, query, sizeof query) == ESP_OK) {
        httpd_query_key_value(query, "path", rawp, sizeof rawp);
        httpd_query_key_value(query, "lang", lang, sizeof lang);
        httpd_query_key_value(query, "summarize", sums, sizeof sums);
    }
    url_decode(rawp);
    size_t L = strlen(rawp);
    bool okpath = strncmp(rawp, "/data/Recordings/", 17) == 0 && !strstr(rawp, "..") &&
                  L > 4 && (!strcasecmp(rawp + L - 4, ".mp3") || !strcasecmp(rawp + L - 4, ".wav"));
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    if (!okpath) { httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"bad path\"}"); return ESP_OK; }
    if (!lang[0]) strcpy(lang, "auto");
    bool dosum = sums[0] != '0';

    char abs[256];     snprintf(abs, sizeof abs, NUCLEO_SD_MOUNT "%s", rawp);
    char absbase[256]; snprintf(absbase, sizeof absbase, "%.*s", (int)(strlen(abs) - 4), abs);  // strip 4-char ext

    char *text = malloc(4096); char detlang[16] = {0};
    if (!text) { httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"oom\"}"); return ESP_OK; }
    // Headroom for the cloud TLS: this runs on the httpd task (can't free httpd), so on a tight unit the
    // held L1 index (~24 KB) + launcher canvas (32 KB) starve it to ~20 KB free → the Whisper/teacher
    // handshake never clears the heap gate ("skip POST: free <34816"). Drop L1 (lazy-reloads) AND ask the
    // app task to hand back the 32 KB canvas, then proceed — together that frees ~50 KB for the handshake.
    extern bool   nucleo_anima_l1_unload_if_idle(void);
    extern size_t nucleo_webfs_reclaim_canvas(void);
    nucleo_anima_l1_unload_if_idle();
    size_t big = nucleo_webfs_reclaim_canvas();
    ESP_LOGI("transcribe", "pre-TLS reclaim: largest=%u free=%u", (unsigned)big,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    int tl = nucleo_anima_transcribe(abs, lang, text, 4096, detlang, sizeof detlang);

    cJSON *root = cJSON_CreateObject();
    if (tl < 0) {
        cJSON_AddBoolToObject(root, "ok", false);
        cJSON_AddStringToObject(root, "error", "transcription unavailable (needs online Whisper key)");
    } else {
        char p[270];
        snprintf(p, sizeof p, "%s.txt", absbase);
        size_t tlen = strlen(text);
        FILE *f = fopen(p, "w");
        bool saved = f && fwrite(text, 1, tlen, f) == tlen;
        if (f && fclose(f) != 0) saved = false;
        const char *uselang = detlang[0] ? detlang : (strcmp(lang, "auto") ? lang : "it");
        char *summary = NULL;
        if (dosum && (summary = malloc(2048))) {
            int sl = nucleo_anima_summarize(text, uselang, summary, 2048);
            if (sl > 0) { snprintf(p, sizeof p, "%s.sum.txt", absbase); f = fopen(p, "w"); if (f) { fwrite(summary, 1, strlen(summary), f); fclose(f); } }
            else summary[0] = 0;
        }
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddStringToObject(root, "text", text);
        cJSON_AddStringToObject(root, "language", uselang);
        cJSON_AddStringToObject(root, "summary", summary ? summary : "");
        free(summary);
        // Delete the original recording only once a non-empty transcript is safely on the SD:
        // a failed .txt write (full card, fopen error) used to lose BOTH the audio and the text.
        if (saved && tlen > 0) remove(abs);
        cJSON_AddBoolToObject(root, "audio_kept", !(saved && tlen > 0));
    }
    free(text);
    char *out = cJSON_PrintUnformatted(root); cJSON_Delete(root);
    httpd_resp_sendstr(req, out ? out : "{\"ok\":false}");
    free(out);
    return ESP_OK;
}

// POST /api/voice/learn -> arm the voice engine for learning mode. Body: {"word":"apri"}
static esp_err_t voice_learn_post(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);
    int blen = req->content_len;
    if (blen <= 0 || blen > 256) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_FAIL; }
    char body[257] = {0};
    int got = 0, r;
    while (got < blen) {
        r = httpd_req_recv(req, body + got, blen - got);
        if (r <= 0) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "recv"); return ESP_FAIL; }
        got += r;
    }
    cJSON *root = cJSON_Parse(body);
    if (!root) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad json"); return ESP_FAIL; }
    cJSON *cw = cJSON_GetObjectItem(root, "word");
    if (!cJSON_IsString(cw) || !cw->valuestring[0]) {
        cJSON_Delete(root); httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing word"); return ESP_FAIL;
    }
    esp_err_t err = nucleo_voice_arm_learning_mode(cw->valuestring);
    cJSON_Delete(root);
    
    httpd_resp_set_type(req, "application/json");
    if (err == ESP_OK) httpd_resp_sendstr(req, "{\"ok\":true}");
    else               httpd_resp_sendstr(req, "{\"ok\":false}");
    return ESP_OK;
}

// POST /api/voice/always -> "voice always-on" toggle. Body: {"on":true|false}.
// Live-applies (sticky pin → engine up/down now) AND persists voice.alwaysOn to
// settings.json, so it survives reboot without the caller having to save the file.
static esp_err_t voice_always_post(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);
    int blen = req->content_len;
    if (blen <= 0 || blen > 64) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_FAIL; }
    char body[65] = {0};
    int got = 0, r;
    while (got < blen) {
        r = httpd_req_recv(req, body + got, blen - got);
        if (r <= 0) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "recv"); return ESP_FAIL; }
        got += r;
    }
    cJSON *root = cJSON_Parse(body);
    if (!root) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad json"); return ESP_FAIL; }
    bool on = cJSON_IsTrue(cJSON_GetObjectItem(root, "on"));
    cJSON_Delete(root);
    nucleo_voice_set_always_on(on);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, on ? "{\"ok\":true,\"on\":true}" : "{\"ok\":true,\"on\":false}");
    return ESP_OK;
}

// Socket close hook: notify the WS layer so a dropped browser is detected the instant its
// socket closes (drives the launcher's "remote handoff" reclaim). Overriding close_fn means
// we are responsible for actually closing the fd.
static void on_sock_close(httpd_handle_t hd, int sockfd)
{
    (void)hd;
    nucleo_ws_notify_close(sockfd);
    close(sockfd);
}

// POST /api/time/set {"ts":1749500000, "tz":"Europe/Madrid"}
// Browser pushes its clock to the device when NTP hasn't synced yet (captive portal, no internet).
// Optional "tz" (Intl.DateTimeFormat().resolvedOptions().timeZone) is adopted only while the user has never
// chosen a zone — so a device bought abroad shows local time after the first paired browser visit.
static esp_err_t time_set_post(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);   // writes the device clock; a skewed clock breaks TLS cert validity + alarms/calendar -> paired only
    char body[128];
    int n = httpd_req_recv(req, body, sizeof(body) - 1);
    if (n <= 0) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no body"); return ESP_FAIL; }
    body[n] = '\0';
    cJSON *j = cJSON_Parse(body);
    if (!j) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad json"); return ESP_FAIL; }
    cJSON *ts = cJSON_GetObjectItemCaseSensitive(j, "ts");
    time_t t = cJSON_IsNumber(ts) ? (time_t)(long long)cJSON_GetNumberValue(ts) : 0;
    cJSON *tz = cJSON_GetObjectItemCaseSensitive(j, "tz");
    if (t > 0 && cJSON_IsString(tz)) nucleo_setup_set_tz(tz->valuestring, false);   // no-op once the user chose
    cJSON_Delete(j);
    if (t <= 0) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing ts"); return ESP_FAIL; }
    nucleo_setup_set_time(t);
    char buf[48];
    snprintf(buf, sizeof(buf), "{\"ok\":true,\"time\":%lu}", (unsigned long)time(NULL));
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_sendstr(req, buf);
    return ESP_OK;
}

// GET /api/time -> {"time","synced","tz","tz_user","tz_offset","zones":[{"id","label"}]}
// POST /api/time/zone {"tz":"America/Bogota"} -> the user's explicit choice (same as Settings ▸ Time zone).
// Unknown ids are refused (400) instead of guessed: a wrong rule would silently skew the clock.
static esp_err_t time_get(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);
    cJSON *r = cJSON_CreateObject();
    if (!r) { httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom"); return ESP_FAIL; }
    cJSON_AddNumberToObject(r, "time", (double)time(NULL));
    cJSON_AddBoolToObject(r, "synced", nucleo_setup_time_synced());
    cJSON_AddStringToObject(r, "tz", nucleo_setup_tz_id());
    cJSON_AddBoolToObject(r, "tz_user", nucleo_setup_tz_user_set());
    cJSON_AddNumberToObject(r, "tz_offset", nucleo_setup_tz_offset_min());
    cJSON *zs = cJSON_AddArrayToObject(r, "zones");
    for (int i = 0; zs && i < nucleo_setup_tz_count(); i++) {
        cJSON *z = cJSON_CreateObject();
        if (!z) break;
        cJSON_AddStringToObject(z, "id", nucleo_setup_tz_id_at(i));
        cJSON_AddStringToObject(z, "label", nucleo_setup_tz_label_at(i));
        cJSON_AddItemToArray(zs, z);
    }
    char *out = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    if (!out) { httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom"); return ESP_FAIL; }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, out);
    free(out);
    return ESP_OK;
}

static esp_err_t time_zone_post(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);
    char body[96];
    int n = httpd_req_recv(req, body, sizeof(body) - 1);
    if (n <= 0) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no body"); return ESP_FAIL; }
    body[n] = ' ';
    cJSON *j = cJSON_Parse(body);
    cJSON *tz = j ? cJSON_GetObjectItemCaseSensitive(j, "tz") : NULL;
    bool ok = cJSON_IsString(tz) && nucleo_setup_set_tz(tz->valuestring, true);
    cJSON_Delete(j);
    if (!ok) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "unknown tz"); return ESP_FAIL; }
    char buf[96];
    snprintf(buf, sizeof(buf), "{\"ok\":true,\"tz\":\"%s\",\"tz_offset\":%d}", nucleo_setup_tz_id(), nucleo_setup_tz_offset_min());
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, buf);
    return ESP_OK;
}

// ── Evil Portal templates: AI-generated or hand-crafted login clones kept on SD ─────────────────
// The main httpd runs ONLY when the portal is idle (the engine stops us during NX_SOLO), so this
// endpoint is for pre-arming the templates. The operator's browser calls their LAN LLM (Ollama,
// LM Studio, llama.cpp) with the SKILL prompt from .claude/skills/nucleo-evilportal-ai/, then POSTs
// the generated HTML here. RAM discipline: body streams to SD in a 1 KB stack buffer — never a
// full-body alloc. Hard cap 32 KB (matches engine's load_template clamp).
//   GET    /api/evilportal/templates                 -> {"items":[{"name":"xx","bytes":N}, ...]}
//   POST   /api/evilportal/templates?name=<name>     body = HTML; name = [A-Za-z0-9._-], no "/" or ".."
//   DELETE /api/evilportal/templates?name=<name>
// Writes/deletes are session-paired; the list is also paired (template names reveal targeting intent).
#define EP_TEMPLATES_DIR NUCLEO_SD_MOUNT "/evilportal/portals"
#define EP_TEMPLATE_MAX  32768                                 // mirrors load_template()'s cap

// Validate a template basename: no path traversal, printable, bounded. Returns false on reject.
static bool ep_valid_name(const char *s)
{
    if (!s || !s[0]) return false;
    size_t n = strlen(s);
    if (n < 1 || n > 48) return false;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')
               || c == '-' || c == '_' || c == '.';
        if (!ok) return false;
    }
    if (strstr(s, "..") || s[0] == '.') return false;          // reject .., leading dot (dotfiles)
    return true;
}

static esp_err_t evilportal_templates_get(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    DIR *dp = opendir(EP_TEMPLATES_DIR);
    httpd_resp_send_chunk(req, "{\"items\":[", HTTPD_RESP_USE_STRLEN);
    if (dp) {
        struct dirent *e; bool first = true; char line[128];
        while ((e = readdir(dp))) {
            const char *dot = strrchr(e->d_name, '.');
            if (!dot || strcasecmp(dot, ".html") != 0) continue;
            size_t nlen = strlen(e->d_name);
            if (nlen > 48) continue;
            char path[320]; snprintf(path, sizeof path, "%s/%s", EP_TEMPLATES_DIR, e->d_name);
            struct stat st; long sz = 0;
            if (stat(path, &st) == 0) sz = (long)st.st_size;
            int n = snprintf(line, sizeof line, "%s{\"name\":\"%s\",\"bytes\":%ld}",
                             first ? "" : ",", e->d_name, sz);
            if (n > 0) httpd_resp_send_chunk(req, line, n);
            first = false;
        }
        closedir(dp);
    }
    httpd_resp_send_chunk(req, "]}", 2);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

// Extract ?name=<v> into out[]. Returns true on success. Minimal — no decode: ep_valid_name()
// rejects anything that would need one.
static bool ep_query_name(httpd_req_t *req, char *out, size_t outsz)
{
    char q[96]; int ql = httpd_req_get_url_query_len(req);
    if (ql <= 0 || ql >= (int)sizeof q) return false;
    if (httpd_req_get_url_query_str(req, q, sizeof q) != ESP_OK) return false;
    if (httpd_query_key_value(q, "name", out, outsz) != ESP_OK) return false;
    return ep_valid_name(out);
}

static esp_err_t evilportal_templates_post(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);
    httpd_resp_set_type(req, "application/json");
    char name[64] = "";
    if (!ep_query_name(req, name, sizeof name)) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_sendstr(req, "{\"error\":\"name\"}");
        return ESP_OK;
    }
    // Append .html if missing so the engine picker finds it.
    size_t nl = strlen(name);
    if (nl < 5 || strcasecmp(name + nl - 5, ".html") != 0) {
        if (nl + 5 >= sizeof name) { httpd_resp_set_status(req, "400 Bad Request"); httpd_resp_sendstr(req, "{\"error\":\"name_too_long\"}"); return ESP_OK; }
        strcat(name, ".html");
    }
    int clen = req->content_len;
    if (clen <= 32 || clen > EP_TEMPLATE_MAX) {
        httpd_resp_set_status(req, "413 Payload Too Large");
        httpd_resp_sendstr(req, "{\"error\":\"size\",\"min\":32,\"max\":32768}");
        return ESP_OK;
    }
    mkdir(NUCLEO_SD_MOUNT "/evilportal", 0775);
    mkdir(EP_TEMPLATES_DIR, 0775);
    char path[320]; snprintf(path, sizeof path, "%s/%s.part", EP_TEMPLATES_DIR, name);
    char fin[320];  snprintf(fin,  sizeof fin,  "%s/%s",      EP_TEMPLATES_DIR, name);
    FILE *f = fopen(path, "wb");
    if (!f) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_sendstr(req, "{\"error\":\"fs\"}");
        return ESP_OK;
    }
    // STREAM the body: a 1 KB stack buffer, never the whole template in heap. First chunk also
    // sniffs for an HTML-ish start so a text/javascript/binary body is refused early.
    char buf[1024];
    int got = 0, total = 0, r; bool html_ok = false;
    while (total < clen && (r = httpd_req_recv(req, buf, (int)sizeof buf)) > 0) {
        if (!html_ok) {
            // scan the first chunk for '<' as the first non-space byte -> looks like HTML
            for (int i = 0; i < r; i++) {
                char c = buf[i];
                if (c == ' ' || c == '\r' || c == '\n' || c == '\t') continue;
                html_ok = (c == '<');
                break;
            }
            if (!html_ok) {
                fclose(f); remove(path);
                httpd_resp_set_status(req, "415 Unsupported Media Type");
                httpd_resp_sendstr(req, "{\"error\":\"not_html\"}");
                return ESP_OK;
            }
        }
        if (fwrite(buf, 1, r, f) != (size_t)r) {
            fclose(f); remove(path);
            httpd_resp_set_status(req, "500 Internal Server Error");
            httpd_resp_sendstr(req, "{\"error\":\"write\"}");
            return ESP_OK;
        }
        total += r; got = r;
    }
    (void)got;
    fclose(f);
    if (total != clen) { remove(path); httpd_resp_set_status(req, "400 Bad Request"); httpd_resp_sendstr(req, "{\"error\":\"short\"}"); return ESP_OK; }
    // Atomic swap: rename only when the write finished cleanly.
    remove(fin);
    if (rename(path, fin) != 0) {
        remove(path);
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_sendstr(req, "{\"error\":\"rename\"}");
        return ESP_OK;
    }
    char reply[160]; snprintf(reply, sizeof reply, "{\"ok\":true,\"name\":\"%s\",\"bytes\":%d}", name, total);
    httpd_resp_sendstr(req, reply);
    return ESP_OK;
}

static esp_err_t evilportal_templates_delete(httpd_req_t *req)
{
    NUCLEO_AUTH_GUARD(req);
    httpd_resp_set_type(req, "application/json");
    char name[64] = "";
    if (!ep_query_name(req, name, sizeof name)) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_sendstr(req, "{\"error\":\"name\"}");
        return ESP_OK;
    }
    size_t nl = strlen(name);
    if (nl < 5 || strcasecmp(name + nl - 5, ".html") != 0) {
        if (nl + 5 >= sizeof name) { httpd_resp_set_status(req, "400 Bad Request"); httpd_resp_sendstr(req, "{\"error\":\"name_too_long\"}"); return ESP_OK; }
        strcat(name, ".html");
    }
    char fin[320]; snprintf(fin, sizeof fin, "%s/%s", EP_TEMPLATES_DIR, name);
    int rc = remove(fin);
    char reply[80]; snprintf(reply, sizeof reply, "{\"ok\":%s}", rc == 0 ? "true" : "false");
    if (rc != 0) httpd_resp_set_status(req, "404 Not Found");
    httpd_resp_sendstr(req, reply);
    return ESP_OK;
}

static esp_err_t evilportal_templates_handler(httpd_req_t *req)
{
    if (req->method == HTTP_GET)    return evilportal_templates_get(req);
    if (req->method == HTTP_POST)   return evilportal_templates_post(req);
    if (req->method == HTTP_DELETE) return evilportal_templates_delete(req);
    httpd_resp_set_status(req, "405 Method Not Allowed");
    httpd_resp_sendstr(req, "{\"error\":\"method\"}");
    return ESP_OK;
}

// ── system language ──────────────────────────────────────────────────────────────────────────────
// GET/POST /api/lang — the ONE OS-wide language signal (settings.json -> ui.language), obeyed by BOTH
// the native on-TFT UI (via nucleo_i18n) and the web shell. POST {"lang":"en"|"it"} persists it and,
// through nucleo_i18n, bumps the generation counter (native screens repaint live) and fires the hook
// below, which broadcasts "system.language" over the WebSocket so EVERY connected browser switches
// instantly — no reload. This closes the loop: set the language on the device or on the web and the
// whole system follows. GET just reports the current value + generation.
static void i18n_broadcast_cb(const char *code)
{
    char payload[32];
    snprintf(payload, sizeof payload, "{\"lang\":\"%s\"}", code ? code : "it");
    nucleo_event_publish("system.language", payload);
}

static esp_err_t lang_handler(httpd_req_t *req)
{
    if (req->method == HTTP_POST) {
        NUCLEO_AUTH_GUARD(req);                        // changing the system language is a config write -> paired only
        char body[48];
        int n = httpd_req_recv(req, body, sizeof(body) - 1);
        if (n > 0) {
            body[n] = '\0';
            cJSON *j = cJSON_Parse(body);
            if (j) {
                cJSON *lg = cJSON_GetObjectItemCaseSensitive(j, "lang");
                if (cJSON_IsString(lg) && lg->valuestring && lg->valuestring[0])
                    nucleo_i18n_set_lang(lg->valuestring);   // persist verbatim (it/en/es/fr/de) + gen++ + WS broadcast
                cJSON_Delete(j);
            }
        }
    }
    char buf[64];
    snprintf(buf, sizeof(buf), "{\"lang\":\"%s\",\"gen\":%lu}",
             nucleo_i18n_lang(), (unsigned long)nucleo_i18n_gen());
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr(req, buf);
    return ESP_OK;
}

esp_err_t nucleo_httpd_start(void)
{
    if (s_server) return ESP_OK;                     // already running (idempotent)
    httpd_handle_t server = NULL;
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    // 6->3->4: SEQUENCE the cold-load burst so the device never saturates its ~15 KB heap. The COLD shell
    // load (incognito / first visit, no SW yet) fired a burst of parallel asset GETs; with 6 sockets the
    // device served them all at once and OOM-reset the connections mid-serve ("web OS doesn't always load").
    // Capping concurrent serves makes extra requests queue (lru_purge recycles idle sockets) instead of
    // flooding. 3 fixed the cold load but was too tight for the PERSISTENT /ws: being mostly idle, the WS
    // was the oldest-idle socket lru_purge evicted whenever a 3rd request (status poll / crawl / query)
    // arrived — so on a weak-Wi-Fi link (slower serves hold sockets longer) the handoff socket flapped.
    // 4 reserves breathing room for the idle /ws (SW MAX_INFLIGHT=2 + status/crawl + the persistent WS)
    // while keeping the cold-load burst well below the flooding 6. Still strictly raises min_free vs 6.
    config.max_open_sockets = 4;
    config.uri_match_fn = httpd_uri_match_wildcard;  // enable the "/*" static catch-all
    // Sized to the ACTUAL route count, with headroom. We register 77 handlers: main(34) + auth(3) +
    // fs(6) + rec(4) + ir(5) + gpio(2) + link(11) + display(1) + screen(1) + costellazioni(2) + fido(5) +
    // ws(1) + webfs catch-all(1). NOTE: GET+POST on the SAME uri (tts, mail/accounts, lang, llm, anima…)
    // each cost TWO slots — that quiet doubling is what crept the total past the old 72 cap.
    // At 72 the last handlers silently failed (httpd_uri: "no slots left") — the casualties were the TAIL of
    // the list: /api/fido/*, /ws, and the webfs "/*" catch-all that serves the whole shell + app UIs from SD,
    // i.e. the web layer went dark (http://<dev>/ -> 404 "Nothing matches the given URI") while early routes
    // (/api/status etc.) still answered. RAM cost of the bump is tiny and one-time at httpd_start: hd_calls
    // is calloc(max, sizeof(ptr)) so the extra slots are +4 B each, plus ~24 B/handler for the ones that now
    // register. WHEN YOU ADD AN ENDPOINT: bump this past the new total, or it silently drops off the end again.
    config.max_uri_handlers = 96;   // 82 in use (2026-10-31, +2 /api/time, /api/time/zone) + 14 headroom
    config.close_fn = on_sock_close;                 // detect client disconnects immediately
    // The shell opens many parallel connections (assets + several /api/fs + /ws). lru_purge
    // recycles the oldest idle socket instead of refusing/resetting new ones — this (plus the
    // throttled /api/status FAT scan) stops the ERR_CONNECTION_RESET seen in the browser.
    config.lru_purge_enable = true;
    // 18 KB: sized to the deepest thing that STILL runs in this task — a TLS handshake whose X.509 chain
    // verify recurses (proxy/llm/online-fetch; Wikipedia's long chain overflowed the old 8 KB stack in a
    // silent ~60 s hang — 16 KB clears it, 18 KB is margin). The offline L0/L1/AKB5 cascade (and
    // verify_claim) NO LONGER run here: they need ~30 KB and used to force this task to 30 KB, which on this
    // PSRAM-less chip can't be carved contiguously at boot (largest free block ~31 KB) — httpd_start() then
    // failed and froze the device on the splash. anima_get/anima_verify now dispatch the cascade to a
    // transient 30 KB worker (anima_run_offthread); keeping httpd lean is what lets it boot. HWM in /api/heap.
    config.stack_size = 18432;
    // Large drag-and-drop uploads (up to 640 MB) can pause mid-stream while the SD card
    // flushes a block. A 5 s socket timeout would abort them; 30 s gives generous slack,
    // and the upload handler additionally forgives a bounded run of these timeouts.
    config.recv_wait_timeout = 30;
    config.send_wait_timeout = 30;
    // TCP keep-alive on every accepted socket. A client that vanishes without a FIN (Wi-Fi drops,
    // laptop sleeps, tab killed mid-flight) would otherwise pin its socket for a full 30 s recv
    // window each cycle. Probing reaps it in ~idle+interval*count ≈ 20 s, returning the socket to
    // a pool that is only LWIP_MAX_SOCKETS deep — this keeps connections available without raising
    // the socket cap (no extra RAM), and complements the on_sock_close hook + lru_purge fallback.
    config.keep_alive_enable = true;
    config.keep_alive_idle = 5;
    config.keep_alive_interval = 5;
    config.keep_alive_count = 3;
    esp_err_t err = httpd_start(&server, &config);
    if (err != ESP_OK) { ESP_LOGE(TAG, "start failed: %s", esp_err_to_name(err)); return err; }

    // Register specific API routes BEFORE the static catch-all so they win.
    httpd_uri_t status = { .uri = "/api/status", .method = HTTP_GET, .handler = status_get };
    httpd_uri_t apps = { .uri = "/api/apps", .method = HTTP_GET, .handler = apps_get };
    httpd_uri_t assoc = { .uri = "/api/associations", .method = HTTP_GET, .handler = assoc_get };
    httpd_uri_t logs = { .uri = "/api/logs", .method = HTTP_GET, .handler = logs_get };
    httpd_uri_t diag = { .uri = "/api/diag", .method = HTTP_GET, .handler = diag_get };   // consolidated health snapshot
    httpd_uri_t heap = { .uri = "/api/heap", .method = HTTP_GET, .handler = heap_get };
    httpd_uri_t cpu = { .uri = "/api/cpu", .method = HTTP_GET, .handler = cpu_get };
    httpd_uri_t proc      = { .uri = "/proc",   .method = HTTP_GET, .handler = proc_get };   // /proc index
    httpd_uri_t proc_node = { .uri = "/proc/*", .method = HTTP_GET, .handler = proc_get };   // /proc/<node>
    httpd_uri_t wifiscan = { .uri = "/api/wifi/scan", .method = HTTP_GET, .handler = wifi_scan_get };
    httpd_uri_t wifiknown  = { .uri = "/api/wifi/known",  .method = HTTP_GET,  .handler = wifi_known_get };   // saved networks
    httpd_uri_t wifijoin   = { .uri = "/api/wifi/join",   .method = HTTP_POST, .handler = wifi_join_post };   // join + remember
    httpd_uri_t wififorget = { .uri = "/api/wifi/forget", .method = HTTP_POST, .handler = wifi_forget_post }; // forget one/all
    httpd_uri_t wifiprio   = { .uri = "/api/wifi/priority",  .method = HTTP_POST, .handler = wifi_priority_post };  // pin/unpin a saved net
    httpd_uri_t wifirecon  = { .uri = "/api/wifi/reconnect", .method = HTTP_POST, .handler = wifi_reconnect_post }; // rejoin best known now
    httpd_uri_t ota = { .uri = "/api/ota", .method = HTTP_POST, .handler = ota_post };
    httpd_uri_t sdc_arm = { .uri = "/api/sdcontent/arm", .method = HTTP_POST, .handler = sdcontent_arm_post };
    httpd_uri_t reboot = { .uri = "/api/reboot", .method = HTTP_POST, .handler = reboot_post };
    httpd_uri_t anima = { .uri = "/api/anima", .method = HTTP_GET, .handler = anima_get };
    httpd_uri_t anima_verify = { .uri = "/api/anima/verify", .method = HTTP_GET, .handler = anima_verify_get };
    httpd_uri_t anima_caps = { .uri = "/api/anima/caps", .method = HTTP_GET, .handler = anima_caps_get };  // teacher provider/model (no key)
    httpd_uri_t anima_l1 = { .uri = "/api/anima/l1", .method = HTTP_POST, .handler = anima_l1_post };      // offline L1 brain policy
    httpd_uri_t anima_act = { .uri = "/api/anima/act", .method = HTTP_POST, .handler = anima_act_post };   // run a browser-decided device action
    httpd_uri_t tts_get  = { .uri = "/api/tts", .method = HTTP_GET,  .handler = tts_handler };             // voce on-device: stato
    httpd_uri_t tts_post = { .uri = "/api/tts", .method = HTTP_POST, .handler = tts_handler };             // voce on-device: set/test
    httpd_uri_t mail_presets = { .uri = "/api/mail/presets",  .method = HTTP_GET,  .handler = mail_presets_get };
    httpd_uri_t mail_acc_get = { .uri = "/api/mail/accounts", .method = HTTP_GET,  .handler = mail_accounts_handler };
    httpd_uri_t mail_acc_post= { .uri = "/api/mail/accounts", .method = HTTP_POST, .handler = mail_accounts_handler };
    httpd_uri_t mail_send    = { .uri = "/api/mail/send",     .method = HTTP_POST, .handler = mail_send_post };
    httpd_uri_t proxy = { .uri = "/api/proxy", .method = HTTP_GET, .handler = proxy_get };
    httpd_uri_t llm_get  = { .uri = "/api/llm", .method = HTTP_GET,  .handler = llm_proxy };  // model list
    httpd_uri_t llm_post = { .uri = "/api/llm", .method = HTTP_POST, .handler = llm_proxy };  // chat completions
    httpd_uri_t transcribe = { .uri = "/api/transcribe", .method = HTTP_GET, .handler = transcribe_get };  // Whisper STT + summary
    httpd_uri_t voice_learn = { .uri = "/api/voice/learn", .method = HTTP_POST, .handler = voice_learn_post };
    httpd_uri_t voice_always = { .uri = "/api/voice/always", .method = HTTP_POST, .handler = voice_always_post };
    httpd_uri_t lang_get  = { .uri = "/api/lang", .method = HTTP_GET,  .handler = lang_handler };   // read OS language
    httpd_uri_t lang_post = { .uri = "/api/lang", .method = HTTP_POST, .handler = lang_handler };   // set OS language (paired)
    // The web sets the language via POST /api/lang; nucleo_i18n then broadcasts the change back to
    // every browser. Register the broadcast hook now that the event bus + WS sink are up.
    nucleo_i18n_set_on_change(i18n_broadcast_cb);
    httpd_register_uri_handler(server, &status);
    httpd_register_uri_handler(server, &apps);
    httpd_register_uri_handler(server, &assoc);
    httpd_register_uri_handler(server, &logs);
    httpd_register_uri_handler(server, &diag);       // /api/diag (Log Viewer "Diagnose" digest)
    httpd_register_uri_handler(server, &heap);
    httpd_register_uri_handler(server, &cpu);
    httpd_register_uri_handler(server, &proc);        // /proc (Unix-style virtual FS index)
    httpd_register_uri_handler(server, &proc_node);   // /proc/<node> (uptime, meminfo, loadavg, ...)
    httpd_register_uri_handler(server, &wifiscan);   // /api/wifi/scan (web WiFi Scanner app)
    httpd_register_uri_handler(server, &wifiknown);  // /api/wifi/known  (saved networks)
    httpd_register_uri_handler(server, &wifijoin);   // /api/wifi/join   (join + remember)
    httpd_register_uri_handler(server, &wififorget); // /api/wifi/forget (forget one/all)
    httpd_register_uri_handler(server, &wifiprio);   // /api/wifi/priority  (pin/unpin a saved net)
    httpd_register_uri_handler(server, &wifirecon);  // /api/wifi/reconnect (rejoin best known now)
    httpd_register_uri_handler(server, &ota);
    httpd_register_uri_handler(server, &sdc_arm);     // /api/sdcontent/arm (web "Update SD content")
    httpd_register_uri_handler(server, &reboot);
    httpd_register_uri_handler(server, &anima);
    httpd_register_uri_handler(server, &anima_verify);   // ANIMA Forge cross-substrate grounded verify
    httpd_register_uri_handler(server, &anima_caps);     // /api/anima/caps (teacher provider/model, no key)
    httpd_register_uri_handler(server, &anima_l1);        // /api/anima/l1 (offline L1 brain policy)
    httpd_register_uri_handler(server, &anima_act);       // /api/anima/act (device action the browser engine decided)
    httpd_register_uri_handler(server, &tts_get);         // /api/tts (voce on-device)
    httpd_register_uri_handler(server, &tts_post);
    httpd_register_uri_handler(server, &mail_presets);   // /api/mail/presets (provider presets)
    httpd_register_uri_handler(server, &mail_acc_get);    // /api/mail/accounts (list, redacted)
    httpd_register_uri_handler(server, &mail_acc_post);   // /api/mail/accounts (save/delete)
    httpd_register_uri_handler(server, &mail_send);       // /api/mail/send (SMTP-over-TLS)
    httpd_register_uri_handler(server, &proxy);
    httpd_register_uri_handler(server, &llm_get);
    httpd_register_uri_handler(server, &llm_post);
    httpd_register_uri_handler(server, &transcribe);   // /api/transcribe (Whisper STT + summary)
    httpd_register_uri_handler(server, &voice_learn);
    httpd_register_uri_handler(server, &voice_always);   // /api/voice/always (persistent always-on toggle)
    httpd_register_uri_handler(server, &lang_get);        // /api/lang GET  (read OS language + generation)
    httpd_register_uri_handler(server, &lang_post);       // /api/lang POST (set OS language → native repaint + WS broadcast)

    // Evil Portal AI-generated templates: GET list, POST stream-upload, DELETE remove.
    // Streams to SD, RAM-safe. The operator's browser calls their LAN LLM (Ollama/qwen).
    static httpd_uri_t ep_tpl_get    = { .uri = "/api/evilportal/templates", .method = HTTP_GET,    .handler = evilportal_templates_handler };
    static httpd_uri_t ep_tpl_post   = { .uri = "/api/evilportal/templates", .method = HTTP_POST,   .handler = evilportal_templates_handler };
    static httpd_uri_t ep_tpl_delete = { .uri = "/api/evilportal/templates", .method = HTTP_DELETE, .handler = evilportal_templates_handler };
    httpd_register_uri_handler(server, &ep_tpl_get);
    httpd_register_uri_handler(server, &ep_tpl_post);
    httpd_register_uri_handler(server, &ep_tpl_delete);
    httpd_uri_t time_set = { .uri = "/api/time/set", .method = HTTP_POST, .handler = time_set_post };
    httpd_register_uri_handler(server, &time_set);        // /api/time/set (browser → device clock push)
    httpd_uri_t time_info = { .uri = "/api/time", .method = HTTP_GET, .handler = time_get };
    httpd_register_uri_handler(server, &time_info);       // /api/time (clock + zone + zone list)
    httpd_uri_t time_zone = { .uri = "/api/time/zone", .method = HTTP_POST, .handler = time_zone_post };
    httpd_register_uri_handler(server, &time_zone);       // /api/time/zone (user picks the zone)
    nucleo_auth_register(server);      // /api/pair, /api/auth/status (public; gate the rest)
    nucleo_fsapi_register(server);     // /api/fs/*
    nucleo_recorder_register(server);  // /api/rec/* (mic -> WAV on SD)
    nucleo_ir_register(server);        // /api/ir/* (send, tvbgone, db) — before webfs catch-all
    nucleo_gpio_register(server);      // /api/gpio (raw pin read/write, safe-pin allowlist)
    // /api/link/* (Vicino ESP-NOW transfer engine). Extern decl + final-link resolve (like the display
    // endpoint below): nucleo_link is pulled in by nucleo_app, so no REQUIRES/cycle is needed here.
    extern esp_err_t nucleo_link_api_register(httpd_handle_t);
    nucleo_link_api_register(server);
    // /api/display (off/on the panel) lives in nucleo_app, which owns the brightness state. We
    // only forward-declare it: a REQUIRES on nucleo_app would cycle; the symbol resolves at final
    // link (main pulls nucleo_app in). Same arrangement nucleo_app uses for nucleo_anima/auth.
    extern esp_err_t nucleo_app_register_display(httpd_handle_t);
    if (nucleo_app_register_display(server) != ESP_OK) ESP_LOGW(TAG, "display endpoint register failed");
    // /api/game/costellazioni/save (cross-play campaign save <-> save.bin) — same forward-decl/final-link
    // arrangement as the display endpoint (nucleo_app owns the Costellazioni Save struct).
    // Weak: absent when Constellations ships from the store instead of the firmware (CONFIG_NUCLEO_STORE_CONSTELLATIONS).
    extern esp_err_t nucleo_app_register_costellazioni_api(httpd_handle_t) __attribute__((weak));
    if (nucleo_app_register_costellazioni_api && nucleo_app_register_costellazioni_api(server) != ESP_OK)
        ESP_LOGW(TAG, "costellazioni save endpoint register failed");
    // /api/fido/* (passkey/PIN web console) — forward-decl/final-link, like the display endpoint.
    extern esp_err_t nucleo_fido_register_api(httpd_handle_t);
    if (nucleo_fido_register_api(server) != ESP_OK) ESP_LOGW(TAG, "fido web console endpoints register failed");
    nucleo_ws_register(server);        // /ws live deltas
    nucleo_webfs_register(server);  // serves shell + app UIs from SD (catch-all, last)
    nucleo_webfs_set_reclaim_cb(httpd_webfs_reclaim);  // client loading the web OS -> free heap for the server
    cpu_probe_init();   // start the per-core idle-hook load probe (once per boot)
    s_server = server;
    ESP_LOGI(TAG, "HTTP server up — free=%u min=%u largest=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DEFAULT),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));
    return ESP_OK;
}

// Stop the OS web server and release port 80. Idempotent. After this the device serves no
// web UI until nucleo_httpd_start() is called again. Used by the Evil Portal so its own
// captive server can own port 80; the OS UI is intentionally dark while the portal runs.
esp_err_t nucleo_httpd_stop(void)
{
    if (!s_server) return ESP_OK;
    // A live dictation stream worker holds an async copy of its request: stopping httpd under it is
    // a use-after-free in the worker. Wind it down first (bounded wait inside).
    nucleo_recorder_stream_abort();
    esp_err_t err = httpd_stop(s_server);            // frees all registered handlers + the task
    s_server = NULL;
    ESP_LOGI(TAG, "HTTP server stopped (port 80 released)");
    return err;
}
