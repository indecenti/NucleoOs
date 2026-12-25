// app_ir.cpp — native on-device IR remote for NucleoOS (Wear-OS-style launcher app).
//
// Three views (TAB cycles): Remotes (browse the SD preset catalog, drill into a device, send a
// button), TV-B-Gone (sweep the catalog's power codes by region) and Favourites (the SAME ⭐ the
// web app saved to /sd/data/ir/userdata.json — so a favourite starred in the browser is one tap
// away on the device). The catalog lives on the SD card as a packed binary (/sd/system/ir/presets.bin,
// built from presets.json by tools/ir-pack.mjs) and is read one fixed-width record at a time with
// fseek/fread — a catalog of thousands of remotes costs only a few hundred bytes of RAM, honouring
// the rule that a backgrounded native app must cost nothing while the web UI is the active surface.
//
// Drawing goes straight through the `d` macro (app_gfx.h), tick-based and non-blocking: the
// TV-B-Gone sweep sends one code per on_tick() so the UI stays responsive.
#include "nucleo_app.h"
#include "nucleo_kbd.h"
#include "app_gfx.h"
#include "app_ui.h"   // shared Wear-OS focused-row list + type-to-jump
#include "app_large.h"   // two screens: catalog list + button grid on the panel, Cardputer as companion
#include "nucleo_touch.h"
#include "nucleo_theme.h"   // THEME_*: the chrome follows the live theme
#include "nucleo_i18n.h"    // TR5: every string follows the system language
#include <M5GFX.h>
#include "nucleo_ir.h"
#include "nucleo_ir_proto.h"
#include "nucleo_ir_pack.h"   // low-RAM seek-based reader for the packed catalog
#include "nucleo_board.h"     // NUCLEO_SD_MOUNT
#include "cJSON.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <sys/stat.h>
#include "esp_timer.h"

#define PRESETS_BIN NUCLEO_SD_MOUNT "/system/ir/presets.bin"  // built from presets.json by tools/ir-pack.mjs
#define UDATA_PATH  NUCLEO_SD_MOUNT "/data/ir/userdata.json"

// ---- palette (RGB565) ----
#define BG    THEME_BG
#define FG    THEME_FG
#define MUTED THEME_MUTED
#define LINE  THEME_LINE
#define INK   THEME_INK
#define ACC   THEME_ACC
static const unsigned short GRN = 0x8FF3, STAR = 0xFE60;   // status colours: sent / yes, a starred key
static const unsigned short PWR = 0xF9A6;   // the red of a power key: content, the same in every theme

// ---- model ----
// Remotes + TV-power codes are NOT loaded into RAM: they're read on demand from the packed SD
// catalog (presets.bin), one fixed-width record per list row / button press, so the catalog can
// hold thousands of devices for a few hundred bytes of working set (see nucleo_ir_pack.h). Only
// favourites — a short, user-curated list — are parsed into RAM, and that list is bounded.
#define MAX_FAV 24
#define RAW_DUR_MAX 400          // RAW scratch (µs entries) shared by catalog RAW buttons and RAW favourites
static uint16_t *s_rawdur;
// A RAW favourite (a captured or .ir-imported signal) keeps only its label and its index in the file's
// "favs" array: its µs list is read back from userdata.json when it is sent, so RAW costs no RAM here.
typedef struct { char label[30]; nir_proto_t proto; uint32_t addr, cmd; uint8_t idx; bool raw; } ir_fav_t;

static ir_pack_t        s_pack;     // open handle to presets.bin (valid while s_pack_ok)
static bool             s_pack_ok;
static ir_pack_remote_t s_curdev;   // the remote being browsed at level 2 (loaded on drill-in)
static ir_fav_t        *s_fav; static int s_nfav;

// Category index (v3 pack): remotes are packed SORTED by category, so each category is a contiguous
// [start,count] range — the REMOTES view browses category -> remotes -> buttons with plain seek math.
#define MAX_CAT 16
typedef struct { char name[IRPACK_CAT_LEN]; int start, count; } ir_cat_t;
static ir_cat_t *s_cats;  // MAX_CAT entries, APP_RAM (0 B when closed); open_pack() rebuilds it on enter
static int s_ncat;      // distinct categories found in the pack
static int s_catsel;    // chosen category (level 1/2)

// ---- UI state ----
static int  s_view;            // 0 = Remotes, 1 = TV-B-Gone, 2 = Favourites
static int  s_level;           // remotes: 0 = device list, 1 = button face
static int  s_sel;             // selection in the current list
static int  s_dev;             // chosen device index (level 1)
static int  s_region;          // 0=all 1=us 2=eu 3=asia
static char s_status[40];
static int  s_lg_scroll;       // the panel list's first visible row (two screens)
#define G_COLS 3                // two screens: the remote's keypad, 3 keys a row
#define G_RH   40               // key pitch (34 px key + 6 px gap)
static int  s_grid_top;        // the keypad's first visible key row
static int  s_grid_y = 90;     // the keypad's top on the panel (for the hit test; set by each draw)

static bool     s_sweep;        // TV-B-Gone sweep running
static uint32_t s_sweep_i;      // next tvpower index to consider
static int      s_sweep_done;   // codes actually sent this sweep
static int      s_sweep_total;  // region-matching codes (for the x/n readout)
static char     s_cur_brand[20]; // brand currently firing (big readout on the sweep screen)

static const char *const REGIONS[] = { "all", "us", "eu", "asia" };
#define NREGION 4
static int s_regcount[NREGION];   // tvpower codes per region (precomputed once on open)

enum { V_REM = 0, V_TVB, V_FIND, V_FAV };   // tab order (s_view)
#define NTABS 4
static const char *tab_name(int i) {
    switch (i) {
        case V_REM:  return TR5("Comandi", "Remotes", "Mandos", "Codes", "Geraete");
        case V_TVB:  return TR5("Spegni", "TV off", "Apagar", "Eteindre", "TV aus");
        case V_FIND: return TR5("Trova", "Find", "Buscar", "Trouver", "Suche");
        default:     return TR5("Preferiti", "Starred", "Favoritos", "Favoris", "Favoriten");
    }
}
static void redraw(void);   // the key line for the current view, then a repaint
// Words both screens say.
static const char *t_all_off(void)  { return TR5("Spengo tutto", "Turning off", "Apagando", "J'eteins tout", "Schalte aus"); }
static const char *t_is_off(void)   { return TR5("TV spenta?", "TV off?", "TV apagada?", "TV eteinte?", "TV aus?"); }
static const char *t_no_cat(void)   { return TR5("Catalogo assente", "No catalog", "Sin catalogo", "Pas de catalogue", "Kein Katalog"); }
static const char *t_no_cat2(void)  { return TR5("Manca /system/ir/presets.bin", "/system/ir/presets.bin is missing", "Falta /system/ir/presets.bin", "Manque /system/ir/presets.bin", "/system/ir/presets.bin fehlt"); }
static const char *t_no_fav(void)   { return TR5("Nessun preferito", "Nothing starred", "Sin favoritos", "Aucun favori", "Keine Favoriten"); }
static const char *t_no_fav2(void)  { return TR5("Metti la stella nell'app web IR", "Star a key in the web app IR", "Marca una tecla en la app web IR", "Ajoute l'etoile dans l'app web IR", "Stern in der Web-App IR setzen"); }

// ---- Auto-Find: guided universal-remote identification (the flagship) -----------------------
// Walks the TV-power codes one UNIQUE code at a time, firing each and asking the operator "did it
// turn off?". A yes identifies the set and jumps straight into that brand's full remote. Dedups by
// (proto,addr,cmd) so the dozens of EU brands that share RC5 0/12 are asked only ONCE.
static bool        s_find;            // wizard running
static uint32_t    s_find_i;          // next tvpower index to probe
static int         s_find_done;       // unique codes tried
static int         s_find_total;      // unique region-matching codes (denominator)
static char        s_find_brand[24];  // current candidate brand (big readout)
static nir_proto_t s_find_proto; static uint32_t s_find_addr, s_find_cmd;
#define FIND_SEEN_MAX 96
static uint32_t   *s_find_seen; static int s_find_nseen;   // FIND_SEEN_MAX keys, APP_RAM

static uint32_t find_key(uint8_t proto, uint32_t addr, uint32_t cmd) {
    return ((uint32_t)proto << 24) | ((addr & 0xFF) << 8) | (cmd & 0xFF);
}
static bool find_seen(uint32_t key) {
    for (int i = 0; i < s_find_nseen; i++) if (s_find_seen[i] == key) return true;
    return false;
}
// Dedup key for a tv-power entry: a RAW row keys on its (large) pool offset, a protocol row on
// (proto,addr,cmd) — the two ranges never collide (offsets are small, proto keys carry proto<<24).
static uint32_t tvp_key(const ir_pack_tvp_t *t) {
    return (t->proto == IRPACK_PROTO_RAW) ? ir_pack_tvp_raw_off(t) : find_key(t->proto, t->addr, t->cmd);
}

// ---- load helpers ----
static char *slurp(const char *path, long cap) {
    FILE *f = fopen(path, "rb"); if (!f) return NULL;
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > cap) { fclose(f); return NULL; }
    char *buf = (char *)malloc(sz + 1); if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1, sz, f); fclose(f); buf[got] = 0; return buf;
}

// region filter: code 0 ("all") fires in every region; otherwise the selected region must match.
static bool region_hit(uint8_t code) { return s_region == 0 || code == 0 || code == (uint8_t)s_region; }

static void open_pack(void) {
    // O(1)-RAM: just read + validate the 32-byte header and keep the FILE open. Every row/button is
    // fetched on demand from the SD pack — the catalog never sits in the heap.
    s_pack_ok = ir_pack_open(&s_pack, PRESETS_BIN);
    for (int r = 0; r < NREGION; r++) s_regcount[r] = 0;
    if (!s_pack_ok) return;
    // One pass to count codes per region tab (so the region list shows a live badge without rescanning).
    for (uint32_t i = 0; i < s_pack.n_tvpower; i++) {
        ir_pack_tvp_t t;
        if (!ir_pack_tvpower(&s_pack, i, &t)) continue;
        s_regcount[0]++;                                    // "all"
        for (int r = 1; r < NREGION; r++) if (t.region == 0 || t.region == r) s_regcount[r]++;
    }
    // Build the category index. Remotes are packed sorted by category (ir-pack.mjs), so a run of the
    // same category is one contiguous [start,count] block; a v1/v2 pack (no category) lands in "all".
    s_ncat = 0;
    for (uint32_t i = 0; i < s_pack.n_remotes; i++) {
        ir_pack_remote_t r;
        if (!ir_pack_remote(&s_pack, i, &r)) continue;
        const char *c = r.category[0] ? r.category : "all";
        if (s_ncat > 0 && strcmp(s_cats[s_ncat - 1].name, c) == 0) { s_cats[s_ncat - 1].count++; continue; }
        if (s_ncat < MAX_CAT) { snprintf(s_cats[s_ncat].name, sizeof s_cats[s_ncat].name, "%s", c);
                                s_cats[s_ncat].start = (int)i; s_cats[s_ncat].count = 1; s_ncat++; }
        else s_cats[MAX_CAT - 1].count++;                   // overflow: lump the tail into the last bucket
    }
}

// What userdata.json looked like when the favourites were last read: the web app rewrites it whenever a
// star changes, so a change in size or mtime means "read it again" — the FAVS tab follows the browser live.
static off_t  s_ud_size = -1;
static time_t s_ud_mtime;
static int64_t s_ud_checked_us;
static bool udata_changed(void) {
    struct stat st;
    if (stat(UDATA_PATH, &st) != 0) return s_ud_size != -1;            // removed since last read
    return st.st_size != s_ud_size || st.st_mtime != s_ud_mtime;
}
static void load_favorites(void) {
    free(s_fav); s_fav = NULL; s_nfav = 0;
    struct stat st;
    if (stat(UDATA_PATH, &st) == 0) { s_ud_size = st.st_size; s_ud_mtime = st.st_mtime; } else s_ud_size = -1;
    s_ud_checked_us = esp_timer_get_time();
    char *buf = slurp(UDATA_PATH, 64 * 1024); if (!buf) return;
    cJSON *root = cJSON_Parse(buf); free(buf); if (!root) return;
    cJSON *favs = cJSON_GetObjectItem(root, "favs");
    if (cJSON_IsArray(favs)) {
        s_fav = (ir_fav_t *)calloc(MAX_FAV, sizeof(ir_fav_t));
        int idx = -1;
        if (s_fav) { cJSON *it; cJSON_ArrayForEach(it, favs) {
            idx++;
            if (s_nfav >= MAX_FAV || idx > 255) break;
            cJSON *lb = cJSON_GetObjectItem(it, "label"), *cd = cJSON_GetObjectItem(it, "code");
            if (!cJSON_IsObject(cd)) continue;
            ir_fav_t *F = &s_fav[s_nfav];
            snprintf(F->label, sizeof F->label, "%s", cJSON_IsString(lb) && lb->valuestring[0] ? lb->valuestring : "fav");
            F->idx = (uint8_t)idx;
            cJSON *raw = cJSON_GetObjectItem(cd, "raw");
            if (cJSON_IsArray(raw)) {                                     // RAW: sent from the file on demand
                int n = cJSON_GetArraySize(raw);
                if (n <= 0 || n > RAW_DUR_MAX) continue;                  // longer than the transmit buffer
                F->raw = true; F->proto = NIR_PROTO_RAW; s_nfav++;
                continue;
            }
            cJSON *pr = cJSON_GetObjectItem(cd, "protocol"), *ad = cJSON_GetObjectItem(cd, "address"), *cm = cJSON_GetObjectItem(cd, "command");
            if (!cJSON_IsString(pr) || !cJSON_IsNumber(cm)) continue;
            F->proto = nir_proto_from_name(pr->valuestring);
            F->addr  = cJSON_IsNumber(ad) ? (uint32_t)ad->valuedouble : 0;
            F->cmd   = (uint32_t)cm->valuedouble;
            if (F->proto < NIR_PROTO__COUNT && F->proto != NIR_PROTO_RAW) s_nfav++;
        } }
    }
    cJSON_Delete(root);
}
// Send a RAW favourite: re-read its entry (by index, checked against the label in case the list changed)
// straight into the shared RAW scratch buffer.
static bool send_raw_fav(const ir_fav_t *F) {
    if (!s_rawdur) return false;
    char *buf = slurp(UDATA_PATH, 64 * 1024); if (!buf) return false;
    cJSON *root = cJSON_Parse(buf); free(buf); if (!root) return false;
    bool ok = false;
    cJSON *it = cJSON_GetArrayItem(cJSON_GetObjectItem(root, "favs"), F->idx);
    cJSON *lb = cJSON_GetObjectItem(it, "label"), *cd = cJSON_GetObjectItem(it, "code");
    cJSON *raw = cJSON_GetObjectItem(cd, "raw"), *car = cJSON_GetObjectItem(cd, "carrier");
    const bool same = !cJSON_IsString(lb) || !lb->valuestring[0] || strncmp(lb->valuestring, F->label, sizeof F->label - 1) == 0;
    if (same && cJSON_IsArray(raw)) {
        int n = 0; cJSON *e;
        cJSON_ArrayForEach(e, raw) {
            if (n >= RAW_DUR_MAX) break;
            int v = cJSON_IsNumber(e) ? e->valueint : 0;
            s_rawdur[n++] = (uint16_t)(v < 0 ? 0 : (v > 0xFFFF ? 0xFFFF : v));
        }
        uint16_t hz = cJSON_IsNumber(car) ? (uint16_t)car->valueint : 38000;
        ok = n > 0 && nucleo_ir_send_raw(s_rawdur, n, hz, 0) == ESP_OK;
    }
    cJSON_Delete(root);
    return ok;
}

static void free_all(void) {
    if (s_pack_ok) { ir_pack_close(&s_pack); s_pack_ok = false; }
    free(s_fav); s_fav = NULL; s_nfav = 0;
}

// ---- helpers ----
static int cur_count(void) {
    if (s_view == V_TVB || s_view == V_FIND) return NREGION;
    if (s_view == V_FAV) return s_nfav;
    if (!s_pack_ok) return 0;
    if (s_level == 0) return s_ncat;                        // category list
    if (s_level == 1) return (s_catsel >= 0 && s_catsel < s_ncat) ? s_cats[s_catsel].count : 0;  // remotes in cat
    return (int)s_curdev.nbtn;                              // button face
}
static void tx(int x, int y, const char *s, unsigned short fg, unsigned short bg, int sz) {
    d.setTextSize(sz); d.setTextColor(fg, bg); d.setCursor(x, y); d.print(s);
}
static void tx_center(int cx, int y, const char *s, unsigned short fg, unsigned short bg, int sz) {
    tx(cx - (int)strlen(s) * 3 * sz, y, s, fg, bg, sz);
}

// Emit one code: protocol-encoded, or — for a RAW record (proto 0) — the captured µs streamed from
// the pack (cmd_or_off is then the RAW-pool byte offset). This is what makes any protocol sendable.
// RAW scratch, APP_RAM: ir_emit is file-local and only runs from on_key/on_tick (foreground), and
// nucleo_ir_send_raw copies it into RMT symbols synchronously, so nothing reads it after close.
static void ir_emit(uint8_t proto, uint32_t addr, uint32_t cmd_or_off) {
    if (proto == IRPACK_PROTO_RAW) {
        uint16_t car = 0; uint16_t *dur = s_rawdur;
        int n = ir_pack_raw(&s_pack, cmd_or_off, &car, dur, RAW_DUR_MAX);
        if (n > 0) nucleo_ir_send_raw(dur, n, car, 0);
    } else {
        nucleo_ir_send_proto((nir_proto_t)proto, addr, cmd_or_off, 0);
    }
}

// ---- app_ui row providers (one shared scratch buffer; each label/right is consumed before the
// next call, so a single static is safe — and every row is read straight from the SD pack) -------
static char s_rowbuf[40];
static const char *remote_label(int i, void *) {
    ir_pack_remote_t r; s_rowbuf[0] = 0;
    if (ir_pack_remote(&s_pack, (uint32_t)i, &r)) snprintf(s_rowbuf, sizeof s_rowbuf, "%s", r.name);
    return s_rowbuf;
}
static const char *remote_right(int i, void *) {
    ir_pack_remote_t r;
    if (ir_pack_remote(&s_pack, (uint32_t)i, &r)) return nir_proto_name((nir_proto_t)r.proto);
    return "";
}
// Category list (level 0) + remotes within the chosen category (level 1, index offset into the pack).
static const char *cat_label(int i, void *) {
    s_rowbuf[0] = 0;
    if (i >= 0 && i < s_ncat) { int k = 0;
        for (const char *p = s_cats[i].name; *p && k < 30; p++) s_rowbuf[k++] = (char)toupper((unsigned char)*p);
        s_rowbuf[k] = 0; }
    return s_rowbuf;
}
static const char *cat_right(int i, void *) {
    static char rb[8]; rb[0] = 0;
    if (i >= 0 && i < s_ncat) snprintf(rb, sizeof rb, "%d", s_cats[i].count);
    return rb;
}
static int catrem_index(int i) { return (s_catsel >= 0 && s_catsel < s_ncat) ? s_cats[s_catsel].start + i : i; }
static const char *catrem_label(int i, void *u) { return remote_label(catrem_index(i), u); }
static const char *catrem_right(int i, void *u) { return remote_right(catrem_index(i), u); }
static const char *btn_label(int i, void *) {
    ir_pack_btn_t b; s_rowbuf[0] = 0;
    if (ir_pack_button(&s_pack, &s_curdev, (uint32_t)i, &b)) snprintf(s_rowbuf, sizeof s_rowbuf, "%s", b.key);
    return s_rowbuf;
}
static unsigned short btn_color(int i, void *) {
    ir_pack_btn_t b;
    if (ir_pack_button(&s_pack, &s_curdev, (uint32_t)i, &b) && !strcmp(b.key, "power")) return PWR;
    return ACC;
}
static const char *fav_label(int i, void *) {
    s_rowbuf[0] = 0;
    if (i >= 0 && i < s_nfav) snprintf(s_rowbuf, sizeof s_rowbuf, "%s", s_fav[i].label);
    return s_rowbuf;
}
static unsigned short fav_color(int, void *) { return STAR; }
static const char *region_label(int i, void *) {
    switch (i) {
        case 0:  return TR5("Tutte", "All", "Todas", "Toutes", "Alle");
        case 1:  return "USA";
        case 2:  return TR5("Europa", "Europe", "Europa", "Europe", "Europa");
        case 3:  return TR5("Asia", "Asia", "Asia", "Asie", "Asien");
        default: return "";
    }
}
static const char *region_right(int i, void *) {
    s_rowbuf[0] = 0;
    if (i >= 0 && i < NREGION) snprintf(s_rowbuf, sizeof s_rowbuf, "%d", s_regcount[i]);
    return s_rowbuf;
}
// pick the active list's label provider for type-to-jump (app_ui_list_key).
static app_ui_text_fn cur_label_fn(void) {
    if (s_view == V_TVB || s_view == V_FIND) return region_label;
    if (s_view == V_FAV) return fav_label;
    return s_level == 0 ? cat_label : s_level == 1 ? catrem_label : btn_label;
}

// ---- the sweep: the brand firing now, how far it got ------------------------------------------
static void draw_sweep(int top, int h) {
    d.fillRect(0, top, 240, h, BG);
    tx_center(120, top + 6, t_all_off(), PWR, BG, 2);
    tx_center(120, top + 32, s_cur_brand[0] ? s_cur_brand : "...", FG, BG, 2);
    const int pct = s_sweep_total ? s_sweep_done * 100 / s_sweep_total : 0;
    d.fillRoundRect(20, top + 58, 200, 12, 6, LINE);
    if (pct > 5) d.fillRoundRect(20, top + 58, 200 * pct / 100, 12, 6, PWR);
    char c[24]; snprintf(c, sizeof c, "%d / %d", s_sweep_done, s_sweep_total);
    tx_center(120, top + 78, c, MUTED, BG, 2);
}

// ---- Auto-Find wizard logic ----
static void find_send_current(void) { ir_emit((uint8_t)s_find_proto, s_find_addr, s_find_cmd); }

// Advance to the next UNIQUE, region-matching power code. Returns false when the list is exhausted.
static bool find_advance(void) {
    while (s_find_i < s_pack.n_tvpower) {
        ir_pack_tvp_t t; uint32_t idx = s_find_i++;
        if (!ir_pack_tvpower(&s_pack, idx, &t) || !region_hit(t.region)) continue;
        uint32_t key = tvp_key(&t);
        if (find_seen(key)) continue;
        if (s_find_nseen < FIND_SEEN_MAX) s_find_seen[s_find_nseen++] = key;
        if (t.proto == IRPACK_PROTO_RAW) { s_find_proto = (nir_proto_t)0; s_find_addr = 0; s_find_cmd = ir_pack_tvp_raw_off(&t); }
        else                            { s_find_proto = (nir_proto_t)t.proto; s_find_addr = t.addr; s_find_cmd = t.cmd; }
        snprintf(s_find_brand, sizeof s_find_brand, "%s", t.brand);
        s_find_done++;
        return true;
    }
    return false;
}
static void start_find(void) {
    if (!s_pack_ok) { snprintf(s_status, sizeof s_status, "%s", t_no_cat()); return; }
    // First pass: count the unique region-matching codes (the denominator).
    s_find_nseen = 0; s_find_total = 0;
    for (uint32_t i = 0; i < s_pack.n_tvpower; i++) {
        ir_pack_tvp_t t;
        if (ir_pack_tvpower(&s_pack, i, &t) && region_hit(t.region)) {
            uint32_t k = tvp_key(&t);
            if (!find_seen(k)) { if (s_find_nseen < FIND_SEEN_MAX) s_find_seen[s_find_nseen++] = k; s_find_total++; }
        }
    }
    if (!s_find_total) { snprintf(s_status, sizeof s_status, "%s", TR5("Nessun codice", "No codes", "Sin codigos", "Aucun code", "Keine Codes")); return; }
    s_find_nseen = 0; s_find_i = 0; s_find_done = 0; s_find = true; s_status[0] = 0; s_find_brand[0] = 0;
    if (find_advance()) find_send_current();
}
static void find_no(void) {   // "didn't turn off" -> probe the next candidate
    if (find_advance()) find_send_current();
    else { s_find = false; snprintf(s_status, sizeof s_status, TR5("Non trovata (%d prove)", "Not found (%d tried)", "No encontrada (%d pruebas)", "Pas trouvee (%d essais)", "Nicht gefunden (%d Versuche)"), s_find_done); }
    redraw();
}
static void find_yes(void) {  // identified -> jump straight into that brand's full remote if we have it
    s_find = false;
    int match = -1;
    for (uint32_t i = 0; i < s_pack.n_remotes; i++) {
        ir_pack_remote_t r;
        if (ir_pack_remote(&s_pack, i, &r) && r.proto == (uint8_t)s_find_proto && r.addr == s_find_addr) { match = (int)i; break; }
    }
    if (match >= 0 && ir_pack_remote(&s_pack, (uint32_t)match, &s_curdev)) {
        s_dev = match; s_view = V_REM; s_level = 2; s_sel = 0;
        s_catsel = 0;                                       // resolve which category owns the matched remote
        for (int c = 0; c < s_ncat; c++) if (match >= s_cats[c].start && match < s_cats[c].start + s_cats[c].count) { s_catsel = c; break; }
        snprintf(s_status, sizeof s_status, TR5("Trovata: %s", "Found: %s", "Encontrada: %s", "Trouvee : %s", "Gefunden: %s"), s_find_brand);
    } else {
        snprintf(s_status, sizeof s_status, TR5("%s (solo on/off)", "%s (power only)", "%s (solo on/off)", "%s (on/off seul)", "%s (nur an/aus)"), s_find_brand);
    }
    redraw();
}
static void draw_find(int top, int h) {
    d.fillRect(0, top, 240, h, BG);
    char c[20]; snprintf(c, sizeof c, "%d / %d", s_find_done, s_find_total);
    tx_center(120, top + 6, c, MUTED, BG, 2);
    tx_center(120, top + 34, s_find_brand[0] ? s_find_brand : "...", FG, BG, 2);
    tx_center(120, top + 66, t_is_off(), PWR, BG, 2);
}

// ---- drawing ----
static void draw_companion(void);
static void on_draw(void) {
    if (nucleo_app_two_screens()) { draw_companion(); return; }
    int top = nucleo_app_content_top(), H = nucleo_app_content_height();
    d.fillRect(0, top, 240, H, BG);
    const char *tabs[NTABS]; for (int i = 0; i < NTABS; i++) tabs[i] = tab_name(i);
    const int cy = app_ui_tabs(top, tabs, NTABS, s_view, ACC) + 2;
    int band = top + H - cy;                    // content band below the tabs; the keys are in the hint bar

    if (!s_pack_ok && (s_view != V_FAV || s_nfav == 0)) {
        tx_center(120, cy + 28, t_no_cat(), MUTED, BG, 2);
        tx_center(120, cy + 54, t_no_cat2(), MUTED, BG, 1);
        return;
    }
    if (s_view == V_TVB && s_sweep) { draw_sweep(cy, band); return; }
    if (s_view == V_FIND && s_find) { draw_find(cy, band); return; }
    if (s_status[0]) {                          // what the last key did, on its own line under the list
        band -= 20;
        d.fillRect(0, cy + band, 240, 20, LINE);
        d.setFont(&fonts::Font2); d.setTextSize(1); d.setTextColor(GRN, LINE);
        d.setCursor(10, cy + band + 2); d.print(s_status); d.setFont(&fonts::Font0);
    }

    if (s_view == V_REM) {                      // categories -> remotes -> buttons
        if (s_level == 0) { app_ui_list(cy, band, s_ncat, s_sel, cat_label, cat_right, nullptr, nullptr); return; }
        ir_pack_remote_t r; r.name[0] = 0; r.proto = 0;
        if (s_level == 2) ir_pack_remote(&s_pack, (uint32_t)s_dev, &r);
        char nm[19]; snprintf(nm, sizeof nm, "%s", s_level == 2 ? r.name : cat_label(s_catsel, nullptr));
        tx(10, cy, nm, ACC, BG, 2);
        if (s_level == 2) {
            const char *pn = nir_proto_name((nir_proto_t)r.proto);
            if (10 + ((int)strlen(nm) * 2 + (int)strlen(pn)) * 6 < 228) tx(234 - (int)strlen(pn) * 6, cy + 4, pn, MUTED, BG, 1);
            app_ui_list(cy + 20, band - 20, (int)s_curdev.nbtn, s_sel, btn_label, nullptr, btn_color, nullptr);
        } else app_ui_list(cy + 20, band - 20, cur_count(), s_sel, catrem_label, catrem_right, nullptr, nullptr);
    } else if (s_view == V_FAV) {
        if (s_nfav) { app_ui_list(cy, band, s_nfav, s_sel, fav_label, nullptr, fav_color, nullptr); return; }
        tx_center(120, cy + 28, t_no_fav(), MUTED, BG, 2);
        tx_center(120, cy + 54, t_no_fav2(), MUTED, BG, 1);
    } else app_ui_list(cy, band, NREGION, s_sel, region_label, region_right, nullptr, nullptr);   // TV off / Find: the region
}

// The keys of the current view (<= 39 characters): the hint bar and the companion's key line.
static const char *keys(void) {
    if (s_view == V_TVB && s_sweep) return TR5("invio ferma", "enter stop", "intro para", "entree arrete", "enter stoppt");
    if (s_view == V_FIND && s_find) return TR5("invio si'   > no   esc ferma", "enter yes   > no   esc stop", "intro si   > no   esc para", "entree oui   > non   esc arrete", "enter ja   > nein   esc stopp");
    if ((s_view == V_REM && s_level == 2) || s_view == V_FAV)
        return TR5("su/giu scegli   invio manda   esc esci", "up/dn pick   enter send   esc back", "ar/ab elige   intro envia   esc sale", "h/b choix   entree envoie   esc sort", "auf/ab Wahl   enter sendet   esc zur.");
    if (s_view == V_REM) return TR5("scrivi cerca   invio apri   tab scheda", "type to find   enter open   tab next", "escribe busca   intro abre   tab ficha", "tape cherche   entree ouvre   tab suite", "tippen sucht   enter auf   tab weiter");
    return TR5("su/giu scegli  invio avvia  tab scheda", "up/dn pick   enter start   tab next", "ar/ab elige   intro inicia   tab ficha", "h/b choix   entree lance   tab suite", "auf/ab Wahl   enter Start   tab weiter");
}
static void redraw(void) { nucleo_app_set_hint(keys()); nucleo_app_request_draw(); }

// ---- actions ----
static void start_sweep(void) {
    if (!s_pack_ok) { snprintf(s_status, sizeof s_status, "%s", t_no_cat()); return; }
    s_sweep_total = 0;
    for (uint32_t i = 0; i < s_pack.n_tvpower; i++) {
        ir_pack_tvp_t t;
        if (ir_pack_tvpower(&s_pack, i, &t) && region_hit(t.region)) s_sweep_total++;
    }
    if (!s_sweep_total) { snprintf(s_status, sizeof s_status, "%s", TR5("Nessun codice", "No codes", "Sin codigos", "Aucun code", "Keine Codes")); return; }
    s_sweep_i = 0; s_sweep_done = 0; s_sweep = true; s_status[0] = 0;
}
static void send_now(nir_proto_t proto, uint32_t addr, uint32_t cmd, const char *label) {
    ir_emit((uint8_t)proto, addr, cmd);   // raw-aware (RAW button: cmd is the pool offset)
    snprintf(s_status, sizeof s_status, TR5("Inviato: %s", "Sent: %s", "Enviado: %s", "Envoye : %s", "Gesendet: %s"), label);
    redraw();
}
static void activate(void) {
    if (s_view == V_TVB) {
        if (s_sweep) { s_sweep = false; s_status[0] = 0; } else { s_region = s_sel; start_sweep(); }
        redraw(); return;
    }
    if (s_view == V_FIND) {                       // region list -> start the guided wizard
        if (!s_find) { s_region = s_sel; start_find(); }
        redraw(); return;
    }
    if (s_view == V_FAV) {
        if (s_sel >= s_nfav) return;
        const ir_fav_t *F = &s_fav[s_sel];
        if (!F->raw) { send_now(F->proto, F->addr, F->cmd, F->label); return; }
        snprintf(s_status, sizeof s_status, send_raw_fav(F) ? TR5("Inviato: %s", "Sent: %s", "Enviado: %s", "Envoye : %s", "Gesendet: %s") : TR5("Non inviato: %s", "Not sent: %s", "No enviado: %s", "Non envoye : %s", "Nicht gesendet: %s"), F->label);
        redraw();
        return;
    }
    if (s_level == 0) {                          // pick a category
        if (s_pack_ok && s_sel < s_ncat) { s_catsel = s_sel; s_level = 1; s_sel = 0; redraw(); }
        return;
    }
    if (s_level == 1) {                          // pick a remote within the category
        int real = catrem_index(s_sel);
        if (s_pack_ok && real < (int)s_pack.n_remotes && ir_pack_remote(&s_pack, (uint32_t)real, &s_curdev)) {
            s_dev = real; s_level = 2; s_sel = 0; redraw();
        }
        return;
    }
    ir_pack_btn_t b;                             // level 2: send the focused button
    if (ir_pack_button(&s_pack, &s_curdev, s_sel, &b))
        send_now((nir_proto_t)s_curdev.proto, s_curdev.addr, b.cmd, b.key);
}

// ---- input ----
static void ir_tab(void);   // defined below (RIGHT also pages tabs)
static void on_key(int k, char ch) {
    // While a sweep runs, only Enter stops it (Esc routes to ir_back).
    if (s_view == V_TVB && s_sweep) { if (k == NK_ENTER) { s_sweep = false; s_status[0] = 0; redraw(); } return; }
    // Auto-Find wizard: Enter = "yes it turned off" (identify), RIGHT = "no, next candidate".
    if (s_view == V_FIND && s_find) { if (k == NK_ENTER) find_yes(); else if (k == NK_RIGHT) find_no(); return; }

    // The panel: a key of the keypad sends at once; a tab goes straight to it; a list row is picked, tapped
    // again it is opened / sent.
    int px, py;
    if (lg::tap(k, ch, &px, &py)) {
        const int i = (s_grid_top + (py - s_grid_y) / G_RH) * G_COLS + px * G_COLS / 320;
        if (s_view == V_REM && s_level == 2 && py >= s_grid_y && i < (int)s_curdev.nbtn) { s_sel = i; activate(); }
        return;
    }
    if (k == NK_CHAR && ch >= 1 && ch <= NTABS) { s_view = ch - 2; ir_tab(); return; }   // ir_tab steps to ch - 1
    if (nucleo_touch_is_row(k, ch)) {
        const int t = lg::row_tap(k, ch, s_lg_scroll, cur_count(), &s_sel);
        if (t == 2) activate();
        else if (t == 1) { s_status[0] = 0; redraw(); }
        return;
    }

    if (k == NK_RIGHT) { ir_tab(); return; }       // RIGHT pages tabs forward (LEFT == back handler)
    if (k == NK_ENTER) { activate(); return; }

    // Remote face: 0-9 hardware keys instantly fire the matching digit button (smartwatch quick-select).
    if (s_view == V_REM && s_level == 2 && k == NK_CHAR && ch >= '0' && ch <= '9') {
        char want[2] = { ch, 0 }; ir_pack_btn_t b;
        for (uint32_t j = 0; j < s_curdev.nbtn; j++)
            if (ir_pack_button(&s_pack, &s_curdev, j, &b) && !strcmp(b.key, want)) {
                s_sel = (int)j; send_now((nir_proto_t)s_curdev.proto, s_curdev.addr, b.cmd, b.key); return;
            }
        return;   // a digit with no matching button: do nothing (don't fall through to search)
    }

    // Everything else -> the shared list navigator (wrap-around UP/DOWN + type-to-jump search).
    int n = cur_count();
    if (app_ui_list_key(k, ch, &s_sel, n, cur_label_fn(), nullptr)) { s_status[0] = 0; redraw(); }
}
static bool ir_back(int key) {
    (void)key;
    if (s_sweep) { s_sweep = false; s_status[0] = 0; redraw(); return true; }
    if (s_find)  { s_find = false; s_status[0] = 0; redraw(); return true; }
    if (s_view == V_REM && s_level == 2) {                 // button face -> back to the category's remote list
        s_level = 1;
        s_sel = (s_catsel >= 0 && s_catsel < s_ncat) ? (s_dev - s_cats[s_catsel].start) : 0;
        if (s_sel < 0) s_sel = 0;
        redraw();
        return true;
    }
    if (s_view == V_REM && s_level == 1) { s_level = 0; s_sel = s_catsel; redraw(); return true; }
    return false;   // Esc at the top level -> framework closes the app
}
static void ir_tab(void) {
    s_view = (s_view + 1) % NTABS; s_level = 0; s_sel = 0; s_status[0] = 0;
    s_sweep = false; s_find = false;   // leaving a tab cancels any live sweep/wizard
    if (s_view == V_FAV && udata_changed()) load_favorites();   // starred in the browser meanwhile
    redraw();
}

// ---- lifecycle ----
static void on_tick(void) {
    // FAVS follows the web app live: a cheap stat() of userdata.json every 2 s while the tab is shown.
    if (s_view == V_FAV && esp_timer_get_time() - s_ud_checked_us > 2000000) {
        s_ud_checked_us = esp_timer_get_time();
        if (udata_changed()) {
            load_favorites();
            if (s_sel >= s_nfav) s_sel = s_nfav ? s_nfav - 1 : 0;
            redraw();
        }
    }
    if (!s_sweep) return;
    if (nucleo_ir_busy()) return;
    // Stream the next region-matching power code straight from the SD pack (no array in RAM).
    ir_pack_tvp_t t; bool found = false;
    while (s_sweep_i < s_pack.n_tvpower) {
        if (ir_pack_tvpower(&s_pack, s_sweep_i, &t) && region_hit(t.region)) { found = true; break; }
        s_sweep_i++;
    }
    if (!found) { s_sweep = false; snprintf(s_status, sizeof s_status, TR5("Fatto: %d codici", "Done: %d codes", "Listo: %d codigos", "Fini : %d codes", "Fertig: %d Codes"), s_sweep_done); redraw(); return; }
    ir_emit(t.proto, t.addr, t.proto == IRPACK_PROTO_RAW ? ir_pack_tvp_raw_off(&t) : t.cmd);
    s_sweep_done++;
    snprintf(s_cur_brand, sizeof s_cur_brand, "%s", t.brand);   // big readout on the sweep screen
    s_sweep_i++;
    redraw();
}
static void enter(void) {
    s_view = 0; s_level = 0; s_sel = 0; s_dev = 0; s_catsel = 0; s_region = 0; s_sweep = false; s_find = false;
    s_status[0] = 0; s_cur_brand[0] = 0; s_find_brand[0] = 0;
    s_ncat = 0; s_find_nseen = 0;   // s_cats / s_find_seen come back zeroed (APP_RAM)
    // No heavy load anymore: the catalog is read record-by-record from presets.bin, so there's no
    // multi-KB slurp to make room for — the shared canvas can stay put.
    open_pack();
    load_favorites();
    nucleo_app_set_back_handler(ir_back);
    nucleo_app_set_tab_handler(ir_tab);
    redraw();
}
static void on_exit(void) { s_sweep = false; free_all(); s_ud_size = -1; }

static const nucleo_app_ram_t APP_RAM[] = {
    { (void **)&s_rawdur,    sizeof(uint16_t) * RAW_DUR_MAX },
    { (void **)&s_find_seen, sizeof(uint32_t) * FIND_SEEN_MAX },
    { (void **)&s_cats,      sizeof(ir_cat_t) * MAX_CAT },
    { nullptr, 0 } };

// ===== two screens =============================================================================================
// The panel is the catalog: category -> remote on the left, and once a remote is open its buttons as a touch grid
// (tap a button to send it). TV-B-Gone and Auto-Find show their live card natively, with big action buttons. The
// Cardputer is the companion: the active tab, what is selected, the live sweep readout and the keys.
// The remote itself: its keys as a 3-column keypad (power in red), one field hit-tested by position, scrolled by a
// drag (the scroll area walks the selection one key per third of a row, so a row-height drag = one row).
static void lg_button_grid(int y0, int W, int H) {
    ir_pack_remote_t r; r.name[0] = 0; ir_pack_remote(&s_pack, (uint32_t)s_dev, &r);
    lg::font(1); d.setTextColor(ACC, BG); d.drawString(r.name, 12, y0 + 4);
    lg::font(0); d.setTextDatum(top_right); d.setTextColor(MUTED, BG);
    d.drawString(nir_proto_name((nir_proto_t)r.proto), W - 10, y0 + 6); d.setTextDatum(top_left);
    const int n = (int)s_curdev.nbtn, gy = s_grid_y = y0 + 26, vis = (H - gy) / G_RH, cw = (W - 16) / G_COLS;
    const int row = s_sel / G_COLS;
    if (row < s_grid_top) s_grid_top = row;
    if (row >= s_grid_top + vis) s_grid_top = row - vis + 1;
    for (int i = s_grid_top * G_COLS; i < n && i < (s_grid_top + vis) * G_COLS; i++) {
        ir_pack_btn_t b; if (!ir_pack_button(&s_pack, &s_curdev, (uint32_t)i, &b)) continue;
        const int x = 8 + (i % G_COLS) * cw, y = gy + (i / G_COLS - s_grid_top) * G_RH;
        const bool power = !strcmp(b.key, "power"), focus = i == s_sel;
        const unsigned short fill = power ? PWR : (focus ? ACC : lg::card());
        d.fillRoundRect(x + 3, y, cw - 6, G_RH - 6, 10, fill);
        if (focus) d.drawRoundRect(x + 1, y - 2, cw - 2, G_RH - 2, 12, FG);
        lg::font(1); d.setTextDatum(middle_center); d.setTextColor((power || focus) ? INK : FG, fill);
        char t[16]; lg::fit(t, sizeof t, b.key, cw - 14);
        d.drawString(t, x + cw / 2, y + (G_RH - 6) / 2 + 1); d.setTextDatum(top_left);
    }
    if (n > vis * G_COLS) {                           // a slim knob: there are more keys below / above
        const int rows = (n + G_COLS - 1) / G_COLS, track = vis * G_RH - 6;
        d.fillRect(W - 4, gy, 2, track, LINE);
        d.fillRect(W - 4, gy + track * s_grid_top / rows, 2, track * vis / rows, ACC);
    }
    lg::field(0, gy, W, vis * G_RH);
    nucleo_touch_add_scroll(0, gy, W, vis * G_RH, G_RH / G_COLS, NK_UP, 0, NK_DOWN, 0);
}
static void lg_remote_card(int x, int y, int w, int h) {
    lg::panel(x, y, w, h); const unsigned short cb = lg::card();
    const int real = catrem_index(s_sel);
    ir_pack_remote_t r; r.name[0] = 0;
    if (real >= 0 && real < (int)s_pack.n_remotes) ir_pack_remote(&s_pack, (uint32_t)real, &r);
    lg::font(1); d.setTextColor(ACC, cb); lg::wrap(r.name, x + 12, y + 12, w - 24, 20, 2);
    lg::kv(x + 12, y + 58, w - 24, TR5("Protocollo", "Protocol", "Protocolo", "Protocole", "Protokoll"), nir_proto_name((nir_proto_t)r.proto), FG, cb);
    char nb[16]; snprintf(nb, sizeof nb, "%u", r.nbtn);
    lg::kv(x + 12, y + 82, w - 24, TR5("Tasti", "Keys", "Teclas", "Touches", "Tasten"), nb, FG, cb);
    lg::button(x + 10, y + h - 46, w - 20, 36, TR5("Apri", "Open", "Abrir", "Ouvrir", "Oeffnen"), ACC, INK, NK_ENTER, 0);
}
static void lg_sweep_card(int y, int W, int H) {
    d.fillRect(0, y, W, H - y, BG);
    lg::font(2); d.setTextDatum(top_center); d.setTextColor(PWR, BG); d.drawString(t_all_off(), W / 2, y + 6);
    lg::font(3); d.setTextColor(FG, BG); d.drawString(s_cur_brand[0] ? s_cur_brand : "...", W / 2, y + 34);
    const int pct = s_sweep_total ? s_sweep_done * 100 / s_sweep_total : 0;
    d.setTextDatum(top_left); lg::bar(30, y + 74, W - 60, 12, pct, PWR);
    char c[24]; snprintf(c, sizeof c, "%d / %d", s_sweep_done, s_sweep_total);
    lg::font(1); d.setTextDatum(top_center); d.setTextColor(MUTED, BG); d.drawString(c, W / 2, y + 92);
    d.setTextDatum(top_left);
    lg::button((W - 160) / 2, H - 54, 160, 42, TR5("Ferma", "Stop", "Parar", "Arreter", "Stopp"), LINE, FG, NK_ENTER, 0);
}
static void lg_find_card(int y, int W, int H) {
    d.fillRect(0, y, W, H - y, BG);
    d.setTextDatum(top_center);
    lg::font(3); d.setTextColor(FG, BG); d.drawString(s_find_brand[0] ? s_find_brand : "...", W / 2, y + 30);
    char c[20]; snprintf(c, sizeof c, "%d / %d", s_find_done, s_find_total);
    lg::font(1); d.setTextColor(MUTED, BG); d.drawString(c, W / 2, y + 6);
    lg::font(2); d.setTextColor(PWR, BG); d.drawString(t_is_off(), W / 2, y + 78);
    d.setTextDatum(top_left);
    const int bw = (W - 48) / 2;
    lg::button(16, H - 54, bw, 42, TR5("Si'", "Yes", "Si", "Oui", "Ja"), GRN, INK, NK_ENTER, 0);
    lg::button(32 + bw, H - 54, bw, 42, TR5("No", "No", "No", "Non", "Nein"), LINE, FG, NK_RIGHT, '/');
}

static void ir_draw_large(void) {
    const int W = d.width(), H = d.height();
    nucleo_touch_clear();
    int y = lg::header(TR5("Telecomando IR", "IR Remote", "Mando IR", "Telecommande IR", "IR-Fernbedienung"), s_status[0] ? s_status : nullptr, ACC, NK_BACK, 0);
    const char *tabs[NTABS]; for (int i = 0; i < NTABS; i++) tabs[i] = tab_name(i);
    y = lg::tabs(y + 2, tabs, NTABS, s_view, ACC, "\x01\x02\x03\x04");
    d.fillRect(0, y, W, H - y, BG);
    if (!s_pack_ok && (s_view != V_FAV || s_nfav == 0)) {
        lg::message(0, y, W, H - y, t_no_cat(), t_no_cat2(), MUTED);
        nucleo_touch_commit(); return;
    }
    if (s_view == V_REM) {
        if (s_level == 2) { lg_button_grid(y, W, H); }
        else {
            const int lw = 150;
            const app_ui_text_fn lab = (s_level == 0) ? cat_label : catrem_label;
            const app_ui_text_fn rt  = (s_level == 0) ? cat_right : catrem_right;
            lg::text_list(0, y + 2, lw, H - y - 4, cur_count(), s_sel, &s_lg_scroll, lab, rt, nullptr, nullptr, ACC);
            const int px = lw + 6, pw = W - lw - 12, py = y + 6, ph = H - y - 12;
            if (s_level == 0) {
                lg::panel(px, py, pw, ph); const unsigned short cb = lg::card();
                lg::font(1); d.setTextColor(ACC, cb); d.drawString(TR5("Categoria", "Category", "Categoria", "Categorie", "Kategorie"), px + 12, py + 10);
                lg::font(2); d.setTextColor(FG, cb); lg::wrap(cat_label(s_sel, nullptr), px + 12, py + 34, pw - 24, 24, 2);
                char cnt[24]; snprintf(cnt, sizeof cnt, TR5("%s telecomandi", "%s remotes", "%s mandos", "%s telecommandes", "%s Geraete"), cat_right(s_sel, nullptr));
                lg::font(0); d.setTextColor(MUTED, cb); d.drawString(cnt, px + 12, py + ph - 40);
                lg::font(0); d.setTextColor(MUTED, cb); d.drawString(TR5("Ritocca per aprire", "Tap again to open", "Toca otra vez", "Retouche pour ouvrir", "Nochmal tippen"), px + 12, py + ph - 22);
            } else {
                lg_remote_card(px, py, pw, ph);
            }
        }
    } else if (s_view == V_TVB) {
        if (s_sweep) lg_sweep_card(y, W, H);
        else {
            const int lw = 130;
            lg::text_list(0, y + 2, lw, H - y - 4, NREGION, s_sel, &s_lg_scroll, region_label, region_right, nullptr, nullptr, ACC);
            const int px = lw + 6, pw = W - lw - 12, py = y + 6, ph = H - y - 12;
            lg::panel(px, py, pw, ph); const unsigned short cb = lg::card();
            lg::font(1); d.setTextColor(PWR, cb); d.drawString(TR5("Spegni le TV", "TV-B-Gone", "Apagar las TV", "Eteindre les TV", "TVs ausschalten"), px + 12, py + 10);
            lg::font(0); d.setTextColor(MUTED, cb); lg::wrap(TR5("Manda uno dopo l'altro i codici di spegnimento della zona.", "Sends the region's power-off codes one after another.", "Envia uno tras otro los codigos de apagado de la zona.", "Envoie l'un apres l'autre les codes d'arret de la zone.", "Sendet nacheinander die Ausschaltcodes der Region."), px + 12, py + 36, pw - 24, 17, 4);
            lg::button(px + 10, py + ph - 46, pw - 20, 36, TR5("Spegni", "Turn off", "Apagar", "Eteindre", "Ausschalten"), PWR, INK, NK_ENTER, 0);
        }
    } else if (s_view == V_FIND) {
        if (s_find) lg_find_card(y, W, H);
        else {
            const int lw = 130;
            lg::text_list(0, y + 2, lw, H - y - 4, NREGION, s_sel, &s_lg_scroll, region_label, region_right, nullptr, nullptr, ACC);
            const int px = lw + 6, pw = W - lw - 12, py = y + 6, ph = H - y - 12;
            lg::panel(px, py, pw, ph); const unsigned short cb = lg::card();
            lg::font(1); d.setTextColor(ACC, cb); d.drawString(TR5("Che TV e'?", "Which TV is it?", "Que TV es?", "Quelle TV ?", "Welcher TV?"), px + 12, py + 10);
            lg::font(0); d.setTextColor(MUTED, cb); lg::wrap(TR5("Prova un codice alla volta: quando la TV si spegne, hai il suo telecomando.", "Tries one code at a time: when the TV turns off, you have its remote.", "Prueba un codigo cada vez: si la TV se apaga, ya tienes su mando.", "Essaie un code a la fois : si la TV s'eteint, tu as sa telecommande.", "Probiert Code um Code: geht der TV aus, hast du seine Fernbedienung."), px + 12, py + 36, pw - 24, 17, 4);
            lg::button(px + 10, py + ph - 46, pw - 20, 36, TR5("Inizia", "Start", "Empezar", "Demarrer", "Start"), ACC, INK, NK_ENTER, 0);
        }
    } else {   // V_FAV
        if (s_nfav == 0) { lg::message(0, y, W, H - y, t_no_fav(), t_no_fav2(), MUTED); nucleo_touch_commit(); return; }
        const int lw = 160;
        lg::text_list(0, y + 2, lw, H - y - 4, s_nfav, s_sel, &s_lg_scroll, fav_label, nullptr, fav_color, nullptr, STAR);
        const int px = lw + 6, pw = W - lw - 12, py = y + 6, ph = H - y - 12;
        lg::panel(px, py, pw, ph); const unsigned short cb = lg::card();
        lg::font(1); d.setTextColor(STAR, cb); lg::wrap(s_sel < s_nfav ? s_fav[s_sel].label : "", px + 12, py + 12, pw - 24, 20, 3);
        lg::button(px + 10, py + ph - 46, pw - 20, 36, TR5("Manda", "Send", "Enviar", "Envoyer", "Senden"), STAR, INK, NK_ENTER, 0);
    }
    nucleo_touch_commit();
}

static void draw_companion(void) {
    const int top = nucleo_app_content_top(), h = nucleo_app_content_height();
    d.fillRect(0, top, 240, h, BG);
    const int y = lg::comp_head("IR", ACC);
    if (s_view == V_TVB && s_sweep) {
        d.setFont(&fonts::FreeSansBold9pt7b); d.setTextColor(PWR, BG); d.drawString(t_all_off(), 8, y + 4);
        char m[40]; snprintf(m, sizeof m, "%s  %d/%d", s_cur_brand[0] ? s_cur_brand : "...", s_sweep_done, s_sweep_total);
        d.setFont(&fonts::Font0); d.setTextColor(MUTED, BG); d.drawString(m, 8, y + 30);
        lg::comp_keys(keys());
        return;
    }
    if (s_view == V_FIND && s_find) {
        d.setFont(&fonts::FreeSansBold9pt7b); d.setTextColor(ACC, BG); d.drawString(s_find_brand[0] ? s_find_brand : "...", 8, y + 4);
        char m[40]; snprintf(m, sizeof m, "%d/%d   %s", s_find_done, s_find_total, t_is_off());
        d.setFont(&fonts::Font0); d.setTextColor(PWR, BG); d.drawString(m, 8, y + 30);
        lg::comp_keys(keys());
        return;
    }
    d.setFont(&fonts::FreeSansBold9pt7b); d.setTextColor(ACC, BG); d.drawString(tab_name(s_view), 8, y + 2);
    const char *sel = (s_pack_ok || s_view == V_FAV) ? cur_label_fn()(s_sel, nullptr) : "";
    d.setFont(&fonts::Font2); d.setTextColor(FG, BG);
    lg::wrap(sel, 8, y + 24, 224, 18, 2);
    if (s_status[0]) { d.setFont(&fonts::Font0); d.setTextColor(GRN, BG); d.drawString(s_status, 8, y + 64); }
    lg::comp_keys(keys());
}

extern "C" void nucleo_register_ir(void) {
    static const nucleo_app_def_t app = {
        "ir", "IR Remote", "Tools", "TV-B-Gone, brand remotes & favourites (SD catalog)",
        'I', ACC,
        enter, on_key, on_tick, on_draw, on_exit, 0, APP_RAM, ir_draw_large
    };
    nucleo_app_register(&app);
}
