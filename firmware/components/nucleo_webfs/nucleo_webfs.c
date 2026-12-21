#include "nucleo_webfs.h"
#include "nucleo_board.h"
#include "nucleo_registry.h"
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <dirent.h>          // opendir: tell "SD not mounted" from "SD mounted but no web OS" for the rescue page        // stat/fstat: the size+mtime ETag (conditional GET -> 304)
#include "esp_log.h"
#include "esp_heap_caps.h"   // largest-free-block check for the large-file circuit breaker
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"   // vTaskDelay/pdMS_TO_TICKS — the bounded "wait for heap" before serving

static const char *TAG = "webfs";

// Flash-embedded rescue console (EMBED_TXTFILES "rescue.html" in CMakeLists). Served at the device
// root ONLY when the SD shell entry page can't be opened — a blank/corrupt/unprovisioned card would
// otherwise make http://<device>/ a dead 404 with no web way to recover. The page is fully
// self-contained (inline CSS+JS, no side assets) and drives the existing paired /api/fs and /api/ota
// endpoints; the API auth gate is what actually protects uploads/flash, so the page itself is public
// exactly like the normal shell HTML. Embedded gzipped (CMakeLists.txt), sent with Content-Encoding: gzip.
extern const char rescue_html_start[] asm("_binary_rescue_html_gz_start");
extern const char rescue_html_end[]   asm("_binary_rescue_html_gz_end");

// The embedded pages are gzip: every browser takes Content-Encoding: gzip.
static esp_err_t send_gz_page(httpd_req_t *req, const char *start, const char *end)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, start, (size_t)(end - start));
}

static esp_err_t serve_rescue(httpd_req_t *req)
{
    // Why the shell is missing, for the page to explain: "no-sd" = card absent or unreadable (e.g.
    // exFAT, which this FATFS build doesn't mount), "no-www" = card fine but the SD content was never
    // installed, "no-shell" = /www exists but the shell entry page doesn't (partial/corrupt copy).
    const char *why = "no-shell";
    struct stat st;
    if (stat(NUCLEO_SD_MOUNT "/www", &st) != 0) {
        DIR *d = opendir(NUCLEO_SD_MOUNT);
        if (d) { closedir(d); why = "no-www"; } else why = "no-sd";
    }
    httpd_resp_set_hdr(req, "X-Nucleo-Rescue", why);
    return send_gz_page(req, rescue_html_start, rescue_html_end);
}

// Web-OS handoff page (handoff.html, embedded gzipped): see nucleo_webfs_set_handoff_cb in the header.
extern const char handoff_html_start[] asm("_binary_handoff_html_gz_start");
extern const char handoff_html_end[]   asm("_binary_handoff_html_gz_end");
static bool (*s_handoff_wanted)(void);
// Tick the handoff page was queued (0 = none). httpd_resp_send returns once the bytes are in the TCP send
// buffer, NOT once the browser has them: rebooting on the very next app tick cut the page short (verified on
// Chrome — the splash painted, the script at the end never arrived, so the page neither translated nor
// reloaded). The reboot waits HANDOFF_FLUSH_MS for the transfer to finish.
#define HANDOFF_FLUSH_MS 1500
static volatile TickType_t s_handoff_at;
void nucleo_webfs_set_handoff_cb(bool (*wanted)(void)) { s_handoff_wanted = wanted; }
bool nucleo_webfs_take_handoff(void)
{
    TickType_t at = s_handoff_at;
    if (!at || (xTaskGetTickCount() - at) < pdMS_TO_TICKS(HANDOFF_FLUSH_MS)) return false;
    s_handoff_at = 0;
    return true;
}

// Only a real browser page load counts. Sec-Fetch-Mode would say so, but browsers send Fetch Metadata only
// to secure origins — never to http://<device-ip> (verified on Chrome: the handoff never fired). What every
// browser DOES send on a page load, over plain HTTP too, is an Accept that asks for text/html; curl, the dev
// tools (push-ota, sd-net-sync) and fetch() calls from the shell send "*/*", so they read "/" untouched.
static bool is_browser_navigation(httpd_req_t *req)
{
    char v[16];
    if (httpd_req_get_hdr_value_str(req, "Sec-Fetch-Mode", v, sizeof v) == ESP_OK) return !strcmp(v, "navigate");
    size_t n = httpd_req_get_hdr_value_len(req, "Accept");
    if (n == 0 || n >= 256) return false;
    static char acc[256];   // static, not stack: httpd serves on ONE task and static_get's frame is already deep
    return httpd_req_get_hdr_value_str(req, "Accept", acc, sizeof acc) == ESP_OK && strstr(acc, "text/html") != NULL;
}

static esp_err_t serve_handoff(httpd_req_t *req)
{
    esp_err_t e = send_gz_page(req, handoff_html_start, handoff_html_end);
    if (!s_handoff_at) s_handoff_at = xTaskGetTickCount() | 1;   // the app task reboots HANDOFF_FLUSH_MS later (|1: never 0)
    return e;
}

// Circuit breaker for the static catch-all: refuse to START a large full-file stream when contiguous
// SRAM is already low. Streaming a multi-MB asset (e.g. an offline voice-model part) through the
// single-task web server while it's heap-starved is what tips it over — every other request
// (/api/status) then times out. Below the floor we answer 503 (the client backs off and retries),
// keeping the server alive to recover. Healthy heap + normal-size assets are never affected.
#define NUCLEO_WEBFS_LARGE_FILE     (512 * 1024)   // "large" = bigger than any normal UI asset
#define NUCLEO_WEBFS_LARGE_MIN_HEAP (32 * 1024)    // largest_free_block floor to allow a large stream

// When a browser pulls a UI asset (it is LOADING the web OS), free RAM for the server BEFORE serving if
// the largest contiguous block has dropped under this floor — so a connecting client ALWAYS has the heap
// the single-task server needs to push the shell + its assets on this PSRAM-less chip. Reactive + measured:
// fires only under the floor, frees only an IDLE offline index (it reloads from SD on the next ANIMA
// query), and is ungated by any key. Wired at boot to nucleo_anima_l1_unload_if_idle (see nucleo_httpd).
#define NUCLEO_WEBFS_SERVE_MIN_HEAP  (40 * 1024)   // largest_free_block we want before serving a UI asset
#define NUCLEO_WEBFS_HEAP_WAIT_STEPS 12            // ...and how patient to be getting there after a reclaim that
#define NUCLEO_WEBFS_HEAP_WAIT_MS    100           // freed memory (up to ~1.2 s, once — never on every asset)
static void (*s_reclaim_cb)(void);
void nucleo_webfs_set_reclaim_cb(void (*cb)(void)) { s_reclaim_cb = cb; }

// One-shot request: a LARGE asset (Vosk lib/model, WebLLM shard) needs serving but the contiguous
// block is below the threshold. The only block big enough to free is the launcher's 32 KB
// framebuffer, but the sprite can only be deleted from the app task (a deleteSprite from the
// httpd task would race its render) -> we raise a flag that the app loop consumes to trigger
// display_sleep() (frees the canvas, same path as the 10s idle blank). "Just-in-time RAM":
// it only fires while a heavy asset is genuinely being requested (e.g. offline Vosk from the SD).
static volatile bool s_heap_request;
bool nucleo_webfs_take_heap_request(void) { bool r = s_heap_request; s_heap_request = false; return r; }

// Public: ask the app task to free the 32 KB launcher canvas and wait briefly for it — the same path a
// heavy webfs transfer uses. Called by /api/transcribe so the cloud Whisper/teacher TLS clears the heap
// gate on a tight unit (its httpd-task context can't free httpd, and the held canvas alone starves it to
// ~20 KB free). Returns the largest contiguous block after the wait. No-op cost if already free.
size_t nucleo_webfs_reclaim_canvas(void)
{
    if (heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) < NUCLEO_WEBFS_LARGE_MIN_HEAP) {
        s_heap_request = true;
        for (int i = 0; i < NUCLEO_WEBFS_HEAP_WAIT_STEPS &&
             heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) < NUCLEO_WEBFS_LARGE_MIN_HEAP; i++)
            vTaskDelay(pdMS_TO_TICKS(NUCLEO_WEBFS_HEAP_WAIT_MS));
    }
    return heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
}

// Text formats carry an explicit charset=utf-8: the OS UI is Italian (accented chars) and
// .js/.json have no in-band charset declaration, so without this the browser falls back to
// locale-dependent sniffing and can mangle "è/à/ù". Binary types need no charset.
static const char *content_type(const char *path)
{
    const char *e = strrchr(path, '.');
    if (!e) return "application/octet-stream";
    if (!strcmp(e, ".html")) return "text/html; charset=utf-8";
    if (!strcmp(e, ".css")) return "text/css; charset=utf-8";
    if (!strcmp(e, ".js") || !strcmp(e, ".mjs")) return "text/javascript; charset=utf-8";
    if (!strcmp(e, ".json")) return "application/json; charset=utf-8";
    if (!strcmp(e, ".webmanifest")) return "application/manifest+json; charset=utf-8";
    if (!strcmp(e, ".svg")) return "image/svg+xml; charset=utf-8";
    if (!strcmp(e, ".png")) return "image/png";
    if (!strcmp(e, ".jpg") || !strcmp(e, ".jpeg")) return "image/jpeg";
    if (!strcmp(e, ".webp")) return "image/webp";
    if (!strcmp(e, ".avif")) return "image/avif";
    if (!strcmp(e, ".wav")) return "audio/wav";
    if (!strcmp(e, ".ogg") || !strcmp(e, ".opus")) return "audio/ogg";
    if (!strcmp(e, ".mp3")) return "audio/mpeg";
    if (!strcmp(e, ".glb")) return "model/gltf-binary";
    if (!strcmp(e, ".wasm")) return "application/wasm";   // WebAssembly streaming compile needs this MIME (wllama/WebLLM libs)
    return "application/octet-stream";                     // .bin / .gguf model weights, etc.
}

// Long-cache the immutable visual assets (wallpaper, icons) so the shell doesn't re-fetch them
// on every load; everything else (HTML/JS/CSS — the parts that change on a release) stays
// revalidated so an OTA/SD update is picked up without a hard refresh. The service worker still
// owns app-level versioning; this is only the HTTP layer being honest about what is static.
static bool is_immutable_asset(const char *type)
{
    return strncmp(type, "image/", 6) == 0 || strncmp(type, "audio/", 6) == 0;
}

// Translate a request URI to an absolute SD path (no path traversal allowed).
static void map_uri(const char *uri, char *out, size_t n)
{
    char clean[200];
    size_t i = 0;
    for (; uri[i] && uri[i] != '?' && i < sizeof(clean) - 1; i++) clean[i] = uri[i];
    clean[i] = '\0';
    if (strstr(clean, "..")) { out[0] = '\0'; return; }

    if (strncmp(clean, "/apps/", 6) == 0) {
        const char *p = clean + 6;
        const char *slash = strchr(p, '/');
        char id[33];                      // a store app id is up to 32 characters (store_id_ok)
        const char *rest;
        if (slash) {
            size_t l = (size_t)(slash - p);
            if (l >= sizeof(id)) l = sizeof(id) - 1;
            memcpy(id, p, l); id[l] = '\0';
            rest = (slash[1] == '\0') ? "index.html" : slash + 1;
        } else {
            strncpy(id, p, sizeof(id) - 1); id[sizeof(id) - 1] = '\0';
            rest = "index.html";
        }
        snprintf(out, n, NUCLEO_SD_MOUNT "/apps/%s/www/%s", id, rest);
        // A web app the web OS's Store installed from the browser (capability apps.install) lives in its own
        // folder, /data/store-apps/<id>/, outside the protected /apps tree so it can be updated and removed.
        // An app of the registry always wins (a folder alone does not: cards still hold /apps/scoreboard, which was
        // shipped but never registered); a folder without the signed package is never served.
        if (!nucleo_registry_has(id)) {
            struct stat st;
            char probe[96];
            snprintf(probe, sizeof probe, NUCLEO_SD_MOUNT NUCLEO_STORE_APPS_DIR "/%s/.package.sig", id);
            if (stat(probe, &st) == 0) snprintf(out, n, NUCLEO_SD_MOUNT NUCLEO_STORE_APPS_DIR "/%s/www/%s", id, rest);
        }
    } else {
        const char *rest = (strcmp(clean, "/") == 0) ? "/index.html" : clean;
        snprintf(out, n, NUCLEO_SD_MOUNT "/www/shell%s", rest);
    }
    size_t L = strlen(out);
    if (L && out[L - 1] == '/') strncat(out, "index.html", n - L - 1);
}

// Strong validator for one REPRESENTATION of a file: 'g' (the .gz sibling) or 'r' (raw) + size + mtime.
// FAT mtime has 2 s granularity; a same-size rewrite inside that window is the only miss, and the
// service worker's own versioning still covers releases.
static void make_etag(char *out, size_t n, bool gz, const struct stat *st)
{
    snprintf(out, n, "\"%c%lx-%lx\"", gz ? 'g' : 'r', (unsigned long)st->st_size, (unsigned long)st->st_mtime);
}

static esp_err_t static_get(httpd_req_t *req)
{
    char path[256];
    map_uri(req->uri, path, sizeof(path));
    if (!path[0]) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad path"); return ESP_FAIL; }

    // Web-OS handoff: a browser opening the desktop while the full native OS runs gets the small
    // "preparing web mode" page and the device reboots into server Solo — before the shell's asset storm.
    if (s_handoff_wanted) {
        char nav[16]; size_t ni = 0;
        for (const char *u = req->uri; *u && *u != '?' && ni < sizeof(nav) - 1; u++) nav[ni++] = *u;
        nav[ni] = '\0';
        if ((!strcmp(nav, "/") || !strcmp(nav, "/index.html")) && is_browser_navigation(req) && s_handoff_wanted()) {
            ESP_LOGW(TAG, "browser opened the web OS on the full-OS heap -> handoff page + server Solo");
            return serve_handoff(req);
        }
    }

    // CONDITIONAL GET first, from two stat()s — before any heap reclaim or file open. HTML/JS/CSS are
    // "no-cache" (revalidate every load) and on http://LAN-IP the service worker is inert, so without a
    // validator every launch re-downloaded the whole web OS from this single-task server. Now a repeat
    // load is a string compare and an empty 304 per asset. Range requests keep their own path below.
    // FUNCTION scope: httpd_resp_set_hdr() keeps header values by pointer until the response is sent.
    char etag[40]; etag[0] = 0;
    char range_probe[8];
    bool has_range = httpd_req_get_hdr_value_str(req, "Range", range_probe, sizeof(range_probe)) != ESP_ERR_NOT_FOUND;
    if (!has_range) {
        struct stat st;
        bool gz_ok = false;
        char ae[80];
        if (httpd_req_get_hdr_value_str(req, "Accept-Encoding", ae, sizeof(ae)) == ESP_OK && strstr(ae, "gzip")) {
            char gzp[260];
            int gl = snprintf(gzp, sizeof(gzp), "%s.gz", path);
            if (gl > 0 && gl < (int)sizeof(gzp) && stat(gzp, &st) == 0) gz_ok = true;
        }
        if (gz_ok || stat(path, &st) == 0) {
            make_etag(etag, sizeof etag, gz_ok, &st);
            char inm[48];
            if (httpd_req_get_hdr_value_str(req, "If-None-Match", inm, sizeof(inm)) == ESP_OK && strstr(inm, etag)) {
                const char *type = content_type(path);
                httpd_resp_set_status(req, "304 Not Modified");
                httpd_resp_set_hdr(req, "ETag", etag);
                httpd_resp_set_hdr(req, "Cache-Control", is_immutable_asset(type) ? "public, max-age=604800" : "no-cache");
                if (gz_ok) httpd_resp_set_hdr(req, "Vary", "Accept-Encoding");
                httpd_resp_send(req, NULL, 0);
                return ESP_OK;
            }
        }
    }

    // A client is loading the web OS: give the server the RAM to serve it before we start. If the largest
    // contiguous block is under the floor, reclaim the idle ANIMA index (~31 KB) and, if that handed memory
    // back but the block is still short, WAIT in short steps for it to settle. Bounded (the serve proceeds
    // best-effort either way), a no-op when heap is healthy, ungated by any key.
    // Wait ONLY after a real release: with nothing left to free, the heap simply is this fragmented in this
    // profile (the web profile idles at a ~31 KB largest block, under the 40 KB floor) and waiting cannot
    // change it. The old unconditional wait taxed EVERY asset 1.2 s on this single-task server — a cold shell
    // load (~50 requests) took 30+ s, and even a 404 answered after 1.3 s.
    if (s_reclaim_cb && heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) < NUCLEO_WEBFS_SERVE_MIN_HEAP) {
        size_t before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        s_reclaim_cb();                                              // drop the idle index (idempotent once freed)
        bool freed = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) > before;
        for (int i = 0; freed && i < NUCLEO_WEBFS_HEAP_WAIT_STEPS &&
             heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) < NUCLEO_WEBFS_SERVE_MIN_HEAP; i++)
            vTaskDelay(pdMS_TO_TICKS(NUCLEO_WEBFS_HEAP_WAIT_MS));
    }

    // A Range request (a media seek, or voice.js's 1-byte probe of vosk.js) is served RAW with 206 —
    // never the .gz sibling, since a byte range over gzip-encoded bytes is meaningless to the client.
    // Without this the webfs ignored Range and streamed the WHOLE file as 200; on a large asset
    // (vosk.js) that resets mid-transfer under low heap (the ERR_CONNECTION_RESET in the console).
    // Honoring Range keeps the read bounded (1 byte for the probe), so it stops competing for the
    // scarce RAM/socket time of the single-task web server.
    char range_hdr[64];
    bool want_range = httpd_req_get_hdr_value_str(req, "Range", range_hdr, sizeof(range_hdr)) == ESP_OK;

    // Prefer a pre-compressed "<path>.gz" sibling when the client accepts gzip (and isn't ranging).
    // Essential on this low-heap device: large uncompressed assets (e.g. 83KB shell.js) came back
    // empty under memory pressure because the WiFi/LWIP stack couldn't push the whole stream; gzip
    // shrinks shell.js to ~26KB and the rest well under, so they transfer reliably. Falls back to raw.
    bool gz = false;
    FILE *f = NULL;
    if (!want_range) {
        char ae[80];
        if (httpd_req_get_hdr_value_str(req, "Accept-Encoding", ae, sizeof(ae)) == ESP_OK && strstr(ae, "gzip")) {
            char gzp[260];
            int gl = snprintf(gzp, sizeof(gzp), "%s.gz", path);
            if (gl > 0 && gl < (int)sizeof(gzp)) { f = fopen(gzp, "rb"); if (f) gz = true; }
        }
    }
    if (!f) f = fopen(path, "rb");
    if (!f) {
        // Web OS rescue fallback: the shell entry page is missing (blank/corrupt/unprovisioned SD).
        // Serve the flash-embedded rescue console at the device root instead of a dead 404, so the
        // operator can re-upload the shell or re-flash over the web. ONLY the navigation entry
        // ("/" or "/index.html") triggers it — every other missing asset keeps the honest 404, so a
        // real missing-file bug is never masked and the rescue page's own (inline) load can't loop.
        char nav[16]; size_t ni = 0;
        for (const char *u = req->uri; *u && *u != '?' && ni < sizeof(nav) - 1; u++) nav[ni++] = *u;
        nav[ni] = '\0';
        if (strcmp(nav, "/") == 0 || strcmp(nav, "/index.html") == 0) {
            ESP_LOGW(TAG, "shell index missing -> serving embedded rescue console");
            return serve_rescue(req);
        }
        ESP_LOGD(TAG, "404 %s", path);
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
        return ESP_OK;   // the client got a complete 404 (benign probe: /favicon.ico, missing wllama variants).
                         // ESP_FAIL would make IDF log "uri handler execution failed" AND tear down the socket
                         // (bad on a 4-socket lru server) — ESP_OK keeps keep-alive and silences the noise.
    }

    // Large-file circuit breaker: a .gz sibling is always a small UI asset, but a RAW read of a large
    // file can collapse the single-task server under low contiguous heap. This now covers RANGED reads
    // too (ANIMA Forge must-fix #3): the WebLLM SD model pull streams a large shard via a Range-window
    // fetcher, and a ranged read-storm would otherwise BYPASS this breaker (the old `!want_range` gate).
    // Under the heap floor we 503+Retry-After so the client backs off — download.js reduces the window
    // and the scheduler pauses an SD pull — keeping the verifier/status endpoints alive. (ESP-IDF-only
    // path; the JS coexistence logic is host-gated, confirm this firmware half on the next flash.)
    if (!gz) {
        fseek(f, 0, SEEK_END); long fsz = ftell(f); fseek(f, 0, SEEK_SET);
        // Bytes we'll ACTUALLY transfer: a tiny ranged read (voice.js probes vosk.js with a 1-byte
        // Range to test its presence) is cheap regardless of the file's size —
        // it should never be gated or trigger a reclaim. Only a real bulk transfer can choke the server.
        long want_bytes = fsz;
        if (want_range) { long rs = 0, re = -1; int n = sscanf(range_hdr, "bytes=%ld-%ld", &rs, &re);
            if (n == 2 && re >= rs) want_bytes = re - rs + 1; else if (n >= 1 && rs <= fsz) want_bytes = fsz - rs; }
        if (fsz > NUCLEO_WEBFS_LARGE_FILE && want_bytes > 4096) {
            // Heavy asset. If the contiguous block is below the threshold, ask the app task to give back
            // the framebuffer's 32 KB and wait briefly for it to arrive — RAM freed ONLY when a
            // heavy asset is genuinely requested. Still short? 503 and the client backs off.
            if (heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) < NUCLEO_WEBFS_LARGE_MIN_HEAP) {
                s_heap_request = true;
                for (int i = 0; i < NUCLEO_WEBFS_HEAP_WAIT_STEPS &&
                     heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) < NUCLEO_WEBFS_LARGE_MIN_HEAP; i++)
                    vTaskDelay(pdMS_TO_TICKS(NUCLEO_WEBFS_HEAP_WAIT_MS));
            }
            if (heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) < NUCLEO_WEBFS_LARGE_MIN_HEAP) {
                ESP_LOGW(TAG, "503 low-heap, defer large file (%ld B%s): %s", fsz, want_range ? ", ranged" : "", path);
                fclose(f);
                httpd_resp_set_status(req, "503 Service Unavailable");
                httpd_resp_set_hdr(req, "Retry-After", "3");
                httpd_resp_set_type(req, "text/plain");
                httpd_resp_sendstr(req, "low memory, retry");
                return ESP_OK;
            }
        }
    }

    const char *type = content_type(path);   // type from the ORIGINAL extension, even when serving .gz
    httpd_resp_set_type(req, type);
    if (gz) {
        httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
        httpd_resp_set_hdr(req, "Vary", "Accept-Encoding");
    } else {
        httpd_resp_set_hdr(req, "Accept-Ranges", "bytes");   // raw file: byte ranges are meaningful
    }
    // We always send the exact Content-Type for a known extension, so forbid MIME sniffing —
    // a .json or user asset can never be reinterpreted as HTML/script by the browser.
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
    // Pages only (a frame / a navigation is always an HTML document): no other site may frame the desktop or
    // the pairing overlay (clickjacking), and links out don't tell external sites the device's LAN address.
    // Apps run in same-origin iframes of the shell, which SAMEORIGIN allows. Worst case stays at 7 headers,
    // under CONFIG_HTTPD_MAX_RESP_HEADERS (8).
    if (strncmp(type, "text/html", 9) == 0) {
        httpd_resp_set_hdr(req, "X-Frame-Options", "SAMEORIGIN");
        httpd_resp_set_hdr(req, "Referrer-Policy", "same-origin");
    }
    httpd_resp_set_hdr(req, "Cache-Control",
                       is_immutable_asset(type) ? "public, max-age=604800" : "no-cache");
    // The validator for THIS representation. The stat above chose gz vs raw the same way the open did;
    // if the .gz vanished in between we opened raw -> recompute, never send a mismatched tag.
    if (etag[0] && ((etag[1] == 'g') != gz)) {
        struct stat st;
        if (fstat(fileno(f), &st) == 0) make_etag(etag, sizeof etag, gz, &st); else etag[0] = 0;
    }
    if (etag[0] && !want_range) httpd_resp_set_hdr(req, "ETag", etag);

    long start = 0, end = 0;
    bool ranged = false;
    // FUNCTION scope: httpd_resp_set_hdr() keeps the value by pointer and the headers are only
    // serialised on the first send_chunk below, after buf[] is filled — a block-scoped buffer
    // would get its stack slot reused by buf[] and corrupt Content-Range (the 206 path). Same
    // footgun as nucleo_fsapi's read_get.
    char cr[64];
    if (want_range && !gz) {                                  // resolve the range against the raw file
        fseek(f, 0, SEEK_END); long total = ftell(f); fseek(f, 0, SEEK_SET);
        long rs = 0, re = -1;
        int parsed = sscanf(range_hdr, "bytes=%ld-%ld", &rs, &re);
        if (parsed >= 1 && rs >= 0 && rs < total) {
            start = rs;
            end = (parsed == 2 && re >= 0 && re < total) ? re : total - 1;
            if (end < start) end = total - 1;
            ranged = true;
            snprintf(cr, sizeof(cr), "bytes %ld-%ld/%ld", start, end, total);
            httpd_resp_set_hdr(req, "Content-Range", cr);
            httpd_resp_set_status(req, "206 Partial Content");
            fseek(f, start, SEEK_SET);
        } else if (parsed >= 1) {                             // start past EOF -> 416
            snprintf(cr, sizeof(cr), "bytes */%ld", total);
            httpd_resp_set_hdr(req, "Content-Range", cr);
            httpd_resp_set_status(req, "416 Range Not Satisfiable");
            fclose(f);
            httpd_resp_send_chunk(req, NULL, 0);
            return ESP_OK;
        }
    }

    long remaining = ranged ? (end - start + 1) : -1;        // -1 = stream to EOF
    char buf[1024];   // small fixed buffer: stream, never load whole file into RAM
    size_t r;
    while ((r = fread(buf, 1, (remaining >= 0 && remaining < (long)sizeof(buf)) ? (size_t)remaining : sizeof(buf), f)) > 0) {
        if (httpd_resp_send_chunk(req, buf, r) != ESP_OK) { fclose(f); return ESP_FAIL; }
        if (remaining >= 0) { remaining -= (long)r; if (remaining <= 0) break; }
    }
    fclose(f);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

esp_err_t nucleo_webfs_register(httpd_handle_t server)
{
    httpd_uri_t any = { .uri = "/*", .method = HTTP_GET, .handler = static_get };
    return httpd_register_uri_handler(server, &any);
}
