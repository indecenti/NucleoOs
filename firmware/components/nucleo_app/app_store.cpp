// app_store.cpp — System > Store: browse, install, update and remove apps from the signed NucleoOS Cardputer
// store (indecenti/nucleoos-cardputer-store). The work is nucleo_store (engine + HTTPS on its own task); this
// file is the UI. Upgrade rules it respects (docs/app-store.md): it only ever writes /sd/apps/<id>/, never
// touches an app it did not install, and an install that fails leaves the previous version in place.
//
// Two stores, chosen first and never mixed: "Native C" (apps that run on the Cardputer itself, loaded from the SD
// card: docs/native-apps.md) and "Web app" (apps the Cardputer serves to a phone or PC browser). Each is its own
// signed catalog; ESC from a store's sections comes back to the choice, 1 / 2 pick directly.
//
// Sections (TAB): New (newest first) / Games / Categories (a list of categories, OK opens one) / Mine
// (installed, updates first; the tab shows how many). OK opens an app's page: tile, name, author, version,
// size, category, description, permissions, the action (Install / Update), DEL removes. Type-ahead and
// 1-9 quick-select work in every list (app_ui_list).
// RAM: NX_NET_APP while open; the catalog stays on the SD card, only the rows the lists need are kept,
// in per-app RAM (zero when closed). During a download the 32 KB canvas is lent to the TLS handshake.
#include "nucleo_app.h"
#include "app_ui.h"
#include "launcher_theme.h"
#include "app_gfx.h"
#include "app_large.h"      // two screens: the store grid + install card on the panel, the Cardputer as companion
#include "nucleo_touch.h"
#include <M5GFX.h>
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <sys/stat.h>
#include <math.h>
extern "C" {
#include "nucleo_i18n.h"
#include "nucleo_board.h"
#include "nucleo_exclusive.h"
#include "nucleo_store.h"
#include "nucleo_guest.h"
extern const char *nucleo_setup_ip(void);
void nucleo_store_apps_sync(void);
void nucleo_native_forget(const char *id);     // native_apps.cpp: unload it if loaded, before its files change
}

static const unsigned short ACC = 0x4D1F;
static const unsigned short QR_WHITE = 0xFFFF;   // a QR quiet zone is white whatever the theme (scanners need it)
#define MAX_ROWS 96

enum { TAB_NEW, TAB_GAMES, TAB_CATS, TAB_MINE, NTABS };
enum { V_CHOOSE, V_LIST, V_CAT, V_APP, V_CONFIRM_REMOVE, V_QR };
enum { CH_NATIVE, CH_WEB, NCH };
static const char *const CH_ID[NCH] = { ST_CH_NATIVE, ST_CH_WEB };
enum { S_NEW, S_UPDATE, S_OK, S_SYSTEM, S_NEWER_OS, S_UNSUPPORTED };

// The store's categories (docs/format.md), with their colour and name in the five languages.
struct Cat { const char *id; unsigned short col; const char *n[5]; };
static const Cat CATS[] = {
    { "games",    0xFB4D, { "Giochi", "Games", "Juegos", "Jeux", "Spiele" } },
    { "tools",    0x4D1F, { "Strumenti", "Tools", "Herramientas", "Outils", "Werkzeuge" } },
    { "media",    0xC31F, { "Multimedia", "Media", "Multimedia", "Multimedia", "Medien" } },
    { "office",   0x2E8B, { "Produttivita'", "Office", "Oficina", "Bureau", "Buero" } },
    { "learn",    0xFDA0, { "Imparare", "Learning", "Aprender", "Apprendre", "Lernen" } },
    { "network",  0x05DF, { "Rete", "Network", "Red", "Reseau", "Netzwerk" } },
    { "security", 0xF96B, { "Sicurezza", "Security", "Seguridad", "Securite", "Sicherheit" } },
    { "system",   0x8C71, { "Sistema", "System", "Sistema", "Systeme", "System" } },
};
#define NCATS ((int)(sizeof CATS / sizeof CATS[0]))

struct Row {
    char id[ST_ID_MAX + 1];
    char name[ST_NAME_MAX + 1];
    uint32_t size, updated;
    uint32_t off, art;          // where its catalog line starts; its icon in the open art pack (0 = none)
    uint8_t state, cat;
};
struct Ram {
    Row rows[MAX_ROWS];
    int16_t vis[MAX_ROWS];      // the current list: indices into rows
    int16_t cat_count[NCATS];
    st_app_t app;               // the open app's full entry
    char queue[16][ST_ID_MAX + 1];   // "update all": the ids still to update
};
static Ram *M;
static const nucleo_app_ram_t APP_RAM[] = { { (void **)&M, sizeof(Ram) }, { nullptr, 0 } };

static int s_n, s_nvis, s_sel, s_tab, s_view, s_cat, s_cat_sel, s_updates, s_app_from, s_qn, s_qi, s_desc_off;
static int s_btn;         // app page: the focused button (0 = Install / Update / Open, 1 = Uninstall); LEFT/RIGHT move it
static int s_lg_scroll;   // first visible row on the panel list
static unsigned s_lg_key, s_lg_gen;   // the panel's last list layout (0 = something else) and repaint generation
static int s_lg_sel = -1;             // ...and the row selected in it
static int s_lg_cat = -1;             // ...or the category tile
static int s_ch, s_ch_sel; // the store being browsed (CH_*), and the highlighted card on the choice screen
static bool s_yes, s_busy_seen, s_refresh_pending, s_canvas_lent, s_direct_full;
static nst_status_t s_last_status;
static const char *s_note;            // one-line notice on the app page, cleared by the next key
static uint32_t s_cat_mtime;          // the open catalog's date (stat once in load(), never per frame)

// Quick browsing. Every list step used to read the SD card: the selected app's catalog line (open + parse) and up to
// four colour icons (seek + up to 8 KB each, box-filtered), on the bus the panel shares. Holding an arrow paid it
// per step. Now a step that follows the last one within QUICK_US draws from RAM only (an icon's category tile and
// initial, the card from the row), and once the keys stop poll() repaints what is on screen in full.
#define QUICK_US 260000
static int64_t s_nav_us = -QUICK_US;
static bool s_quick, s_settle;
static void nav_step(void)
{
    const int64_t now = esp_timer_get_time();
    s_quick = now - s_nav_us < QUICK_US;
    if (s_quick) s_settle = true;
    s_nav_us = now;
}

static int lang_idx(void) { return TR5("0", "1", "2", "3", "4")[0] - '0'; }

static int cat_index(const char *id)
{
    for (int i = 0; i < NCATS; i++) if (!strcmp(CATS[i].id, id)) return i;
    return NCATS - 1;
}

static const char *ch_name(int ch) { return ch == CH_NATIVE ? "Native C" : "Web app"; }
static const char *ch_sub(int ch)
{
    return ch == CH_NATIVE ? TR5("Girano sulla Cardputer", "Run on the Cardputer", "Funcionan en la Cardputer",
                                 "Tournent sur la Cardputer", "Laufen auf dem Cardputer")
                           : TR5("Si aprono nel browser", "Open in a browser", "Se abren en el navegador",
                                 "S'ouvrent dans le navigateur", "Oeffnen im Browser");
}
static bool native_ok(void) { return nucleo_store_native_abi() != 0; }

// st_installed opens a file on the card (two when the app is not there): once per app and frame it was most of a
// frame's time. One entry is enough: the app the page / the detail card shows. load() forgets it (after any op).
static char s_inst_id[ST_ID_MAX + 1];
static uint32_t s_inst_code;
static bool s_inst_sys;
static uint32_t installed(const char *id, bool *system)
{
    if (strcmp(s_inst_id, id)) { snprintf(s_inst_id, sizeof s_inst_id, "%s", id); s_inst_code = st_installed(NUCLEO_SD_MOUNT, id, &s_inst_sys); }
    if (system) *system = s_inst_sys;
    return s_inst_code;
}

static uint8_t state_of(const st_app_t &a)
{
    const char *ch = st_kind_channel(a.kind);
    if (!ch || strcmp(ch, CH_ID[s_ch])) return S_UNSUPPORTED;
    bool system = false;
    uint32_t have = installed(a.id, &system);
    if (system) return S_SYSTEM;
    if (have && have >= a.code) return S_OK;
    if (st_ver_cmp(nucleo_store_os_version(), a.min_os) < 0) return S_NEWER_OS;
    if (!strcmp(a.kind, "native") && a.abi > nucleo_store_native_abi()) return S_NEWER_OS;
    return have ? S_UPDATE : S_NEW;
}

// ── lists ─────────────────────────────────────────────────────────────────────
static const Row *g_sort;
static int by_name(const void *a, const void *b)
{
    return strcasecmp(g_sort[*(const int16_t *)a].name, g_sort[*(const int16_t *)b].name);
}
static int by_new(const void *a, const void *b)
{
    const Row &x = g_sort[*(const int16_t *)a], &y = g_sort[*(const int16_t *)b];
    if (x.updated != y.updated) return x.updated < y.updated ? 1 : -1;
    return strcasecmp(x.name, y.name);
}
static int by_mine(const void *a, const void *b)   // updates first, then by name
{
    const Row &x = g_sort[*(const int16_t *)a], &y = g_sort[*(const int16_t *)b];
    if ((x.state == S_UPDATE) != (y.state == S_UPDATE)) return x.state == S_UPDATE ? -1 : 1;
    return strcasecmp(x.name, y.name);
}

// The list the current section shows.
static void build_list(void)
{
    s_nvis = 0;
    for (int i = 0; i < s_n; i++) {
        const Row &r = M->rows[i];
        if (r.state == S_UNSUPPORTED) continue;
        bool in = s_view == V_CAT ? r.cat == s_cat
                : s_tab == TAB_NEW ? true
                : s_tab == TAB_GAMES ? !strcmp(CATS[r.cat].id, "games")
                : s_tab == TAB_MINE ? (r.state == S_OK || r.state == S_UPDATE)
                : false;
        if (in) M->vis[s_nvis++] = (int16_t)i;
    }
    g_sort = M->rows;
    qsort(M->vis, s_nvis, sizeof M->vis[0], s_view != V_CAT && s_tab == TAB_NEW ? by_new
                                              : s_view != V_CAT && s_tab == TAB_MINE ? by_mine : by_name);
    if (s_sel >= s_nvis) s_sel = s_nvis ? s_nvis - 1 : 0;
}

static void cpy(char *dst, size_t cap, const char *src)   // both live in M: no snprintf (restrict)
{
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memmove(dst, src, n);
    dst[n] = 0;
}

// The catalog lives on the SD card; only the rows the lists need are kept in RAM.
static void art_close(void);
static void load(void)
{
    s_n = 0; s_updates = 0;
    s_inst_id[0] = 0;
    s_lg_key = 0;                                    // the rows may have changed: the panel repaints them all
    art_close();                                     // re-indexed on the next frame: the rows may have changed
    memset(M->cat_count, 0, sizeof M->cat_count);
    FILE *f = st_catalog_open(NUCLEO_SD_MOUNT, CH_ID[s_ch]);
    if (f) {
        int li = lang_idx();
        for (long pos = ftell(f); s_n < MAX_ROWS && st_catalog_next(f, &M->app); pos = ftell(f)) {
            Row &r = M->rows[s_n];
            r.off = (uint32_t)pos;                   // a line skipped before it is skipped again when read from here
            r.art = 0;
            r.state = state_of(M->app);
            if (r.state == S_UNSUPPORTED) continue;          // a kind this firmware cannot install: not shown
            cpy(r.id, sizeof r.id, M->app.id);
            cpy(r.name, sizeof r.name, M->app.name[li]);
            r.size = M->app.size;
            r.updated = M->app.updated;
            r.cat = (uint8_t)cat_index(M->app.category);
            M->cat_count[r.cat]++;
            if (r.state == S_UPDATE) s_updates++;
            s_n++;
        }
        fclose(f);
    }
    struct stat cst;
    char cp[64]; snprintf(cp, sizeof cp, NUCLEO_SD_MOUNT "/apps/.store/%s/index.txt", CH_ID[s_ch]);
    s_cat_mtime = stat(cp, &cst) == 0 ? (uint32_t)cst.st_mtime : 0;
    M->app.id[0] = 0;
    build_list();
}

// ── words ─────────────────────────────────────────────────────────────────────
static void kb(char *o, size_t n, uint32_t bytes)
{
    if (bytes < 1024 * 1024) snprintf(o, n, "%lu KB", (unsigned long)((bytes + 1023) / 1024));
    else snprintf(o, n, "%lu.%lu MB", (unsigned long)(bytes / 1048576), (unsigned long)(bytes % 1048576 * 10 / 1048576));
}

static const char *state_word(uint8_t s)
{
    switch (s) {
        case S_NEW:      return TR5("Installa", "Install", "Instalar", "Installer", "Installieren");
        case S_UPDATE:   return TR5("Aggiorna", "Update", "Actualizar", "Mettre a jour", "Aktualisieren");
        case S_OK:       return TR5("Installata", "Installed", "Instalada", "Installee", "Installiert");
        case S_SYSTEM:   return TR5("Di sistema", "Built-in", "Del sistema", "Integree", "Eingebaut");
        default:         return TR5("Serve OS nuovo", "Needs newer OS", "OS mas nuevo", "OS plus recent", "Neueres OS");
    }
}
// The same states, short enough for a list row's right column next to a long, focused name.
static const char *list_word(uint8_t s)
{
    switch (s) {
        case S_UPDATE:   return TR5("Aggiorna", "Update", "Actualiz.", "MAJ", "Update");
        case S_OK:       return TR5("Installata", "Installed", "Instalada", "Installee", "Vorhanden");
        case S_SYSTEM:   return TR5("Sistema", "Built-in", "Sistema", "Integree", "Eingebaut");
        case S_NEW:      return TR5("Nuova", "New", "Nueva", "Nouveau", "Neu");
        default:         return TR5("OS nuovo", "Newer OS", "OS nuevo", "OS recent", "Neues OS");
    }
}

static unsigned short state_col(uint8_t s)
{
    return s == S_UPDATE ? C_YELLOW : s == S_OK ? C_GREEN : s == S_NEW ? ACC : DIM;
}

// "today", "3 d", "2 wk", "5 mo" since `t` (the catalog's day-precision date).
static const char *ago(uint32_t t)
{
    static char b[16];
    time_t now = time(NULL);
    if (!t || now < 1700000000) return "";
    long days = ((long)now - (long)t) / 86400;
    if (days < 1) return TR5("oggi", "today", "hoy", "auj.", "heute");
    if (days < 14) snprintf(b, sizeof b, TR5("%ld g", "%ld d", "%ld d", "%ld j", "%ld T"), days);
    else if (days < 60) snprintf(b, sizeof b, TR5("%ld sett", "%ld wk", "%ld sem", "%ld sem", "%ld Wo"), days / 7);
    else snprintf(b, sizeof b, TR5("%ld mesi", "%ld mo", "%ld meses", "%ld mois", "%ld Mon"), days / 30);
    return b;
}

static const char *row_label(int i, void *) { return M->rows[M->vis[i]].name; }
static const char *cat_label(int i, void *) { return CATS[i].n[lang_idx()]; }

static void set_hint(void)
{
    if (nucleo_store_status() == NST_BUSY)
        nucleo_app_set_hint(TR5("attendi...", "please wait...", "espera...", "patientez...", "bitte warten..."));
    else if (s_view == V_CHOOSE)
        nucleo_app_set_hint(TR5("1 Native C   2 Web app   ok apri", "1 Native C   2 Web app   ok open", "1 Native C   2 Web app   ok",
                                "1 Native C   2 Web app   ok", "1 Native C   2 Web app   ok"));
    else if (s_view == V_APP) {
        // Only the keys that do something for THIS app.
        uint8_t stt = state_of(M->app);
        bool mine = installed(M->app.id, nullptr) != 0;
        if (stt == S_NEW)
            nucleo_app_set_hint(TR5("ok installa   esc indietro", "ok install   esc back", "ok instalar   esc atras", "ok installer   esc retour", "ok install.   esc zurueck"));
        else if (stt == S_UPDATE)
            nucleo_app_set_hint(TR5("<> scegli  ok conferma  esc indietro", "<> choose  ok press  esc back", "<> elegir  ok pulsar  esc atras", "<> choisir  ok valider  esc retour", "<> waehlen  ok druecken  esc zurueck"));
        else if (mine)
            nucleo_app_set_hint(TR5("<> scegli  ok conferma  esc indietro", "<> choose  ok press  esc back", "<> elegir  ok pulsar  esc atras", "<> choisir  ok valider  esc retour", "<> waehlen  ok druecken  esc zurueck"));
        else
            nucleo_app_set_hint(TR5("esc indietro", "esc back", "esc atras", "esc retour", "esc zurueck"));
    }
    else if (s_view == V_QR)
        nucleo_app_set_hint(TR5("un tasto qualsiasi: indietro", "any key: back", "cualquier tecla: atras", "une touche : retour", "beliebige Taste: zurueck"));
    else if (s_view == V_CAT)
        nucleo_app_set_hint(TR5("ok apri   esc categorie", "ok open   esc categories", "ok abrir   esc categorias",
                                "ok ouvrir   esc categories", "ok oeffnen   esc Kategorien"));
    else
        nucleo_app_set_hint(TR5("tab sezione  r aggiorna  esc store", "tab section  r refresh  esc stores", "tab seccion  r recargar  esc atras",
                                "tab section  r actualiser  esc retour", "tab Bereich  r neu laden  esc zurueck"));
}

static void go(int view)
{
    s_view = view;
    s_lg_scroll = 0;
    if (view == V_LIST || view == V_CAT) build_list();
    set_hint();
    nucleo_app_request_draw();
}

// An app's full catalog entry: straight at its line (load() noted where), else a scan of the whole catalog.
static bool find_app(const char *id, st_app_t *out)
{
    for (int i = 0; i < s_n; i++) {
        if (strcmp(M->rows[i].id, id)) continue;
        FILE *f = st_catalog_open(NUCLEO_SD_MOUNT, CH_ID[s_ch]);
        const bool ok = f && fseek(f, (long)M->rows[i].off, SEEK_SET) == 0 && st_catalog_next(f, out) && !strcmp(out->id, M->rows[i].id);
        if (f) fclose(f);
        if (ok) return true;
        break;
    }
    return st_find(NUCLEO_SD_MOUNT, CH_ID[s_ch], id, out);
}

static void open_app(void)
{
    if (!s_nvis) return;
    s_app_from = s_view;                         // ESC returns there (a list or a category)
    s_desc_off = 0;
    s_btn = 0;
    if (find_app(M->rows[M->vis[s_sel]].id, &M->app)) go(V_APP);
}

// ── network operations ────────────────────────────────────────────────────────
// The TLS handshake needs a ~22 KB CONTIGUOUS block, and even with NX_NET_APP the heap is too fragmented
// for it (measured on the device: 55 KB free, largest block 21.5 KB). The 32 KB screen canvas is one block:
// lend it for the duration of a network operation, as the SD-content installer and Sniffer do, and draw
// direct meanwhile. It comes back as soon as the operation ends.
static void canvas_lend(void)
{
    if (s_canvas_lent) return;
    nucleo_app_set_direct_draw(true);
    nucleo_screen_release();
    s_canvas_lent = true;
    s_direct_full = true;                        // the first direct frame repaints everything once
}
static void canvas_return(void)
{
    if (!s_canvas_lent) return;
    nucleo_app_set_direct_draw(false);
    for (int i = 0; i < 8 && !nucleo_screen_acquire(); i++) vTaskDelay(pdMS_TO_TICKS(20));
    s_canvas_lent = false;
    nucleo_app_force_repaint();
}

static void start(nst_op_t op, const char *id)
{
    if (op != NST_OP_REMOVE) canvas_lend();
    if (id && s_ch == CH_NATIVE && op != NST_OP_REFRESH) nucleo_native_forget(id);   // never swap files under a loaded module
    if (nucleo_store_start(op, CH_ID[s_ch], id)) { s_busy_seen = true; set_hint(); }
    else canvas_return();
    nucleo_app_request_draw();
}

// ── drawing ───────────────────────────────────────────────────────────────────
static void txt(const lgfx::IFont *f, int x, int y, const char *s, uint16_t c, textdatum_t dt = textdatum_t::top_left)
{
    d.setFont(f); d.setTextSize(1); d.setTextDatum(dt); d.setTextColor(c); d.drawString(s, x, y);
}

static void txt_fit(const lgfx::IFont *f, int x, int y, int w, const char *s, uint16_t c)
{
    char b[64]; snprintf(b, sizeof b, "%s", s);
    d.setFont(f);
    while (b[0] && d.textWidth(b) > w) b[strlen(b) - 1] = 0;
    txt(f, x, y, b, c);
}

// Word-wrapped text in Font2: skips the first `skip` lines, draws at most `maxl`; returns the y after it.
// *more (optional) = text remains below.
static int wrap(int x, int y, int w, const char *s, int maxl, uint16_t c, int skip = 0, bool *more = nullptr)
{
    d.setFont(&fonts::Font2);
    char ln[64];
    int lines = 0;
    while (*s && lines < maxl + skip) {
        int n = 0, cut = 0;
        while (s[n] && n < (int)sizeof ln - 1) {
            ln[n] = s[n]; ln[n + 1] = 0;
            if (d.textWidth(ln) > w) break;
            if (s[n] == ' ') cut = n;
            n++;
        }
        if (!s[n] || !cut) cut = n;
        ln[cut] = 0;
        if (lines >= skip) txt(&fonts::Font2, x, y + (lines - skip) * 16, ln, c);
        s += cut;
        while (*s == ' ') s++;
        lines++;
    }
    if (more) *more = *s != 0;
    return y + (lines - skip) * 16;
}

// ── icons ─────────────────────────────────────────────────────────────────────
// The store's colour icons (art.bin, fetched with the catalog: store_engine.h): raw RGB565 read from the SD card and
// box-filtered down to the size asked, corners rounded against `bg`. No image is held in RAM (~1.4 KB of stack per
// icon). The pack stays open while the store is (closed after every operation and by load(): a refresh may replace
// it), and its directory is read once into the rows (Row.art), so an icon is one seek and one sequential read, sent
// to the screen in bands of 8 rows: on the panel every pushImage is an SPI transaction of its own.
static FILE *s_art;
static int s_art_for = -1, s_art_px;   // the channel the open pack is for (-1 = none tried), its icons' size
static uint32_t s_art_ch[NCH];         // the stores' own icons ("@native", "@web") in that pack
static void art_close(void) { if (s_art) fclose(s_art); s_art = nullptr; s_art_for = -1; }
static void art_begin(int ch)
{
    if (s_art_for == ch) return;
    art_close();
    s_art_for = ch;
    s_art = st_art_open(NUCLEO_SD_MOUNT, CH_ID[ch]);
    if (!s_art) s_art = st_art_open(NUCLEO_SD_MOUNT, CH_ID[ch ^ 1]);   // the stores' own icons are in both packs
    s_art_ch[0] = s_art_ch[1] = 0;
    for (int i = 0; i < s_n; i++) M->rows[i].art = 0;
    uint8_t h[16], e[ST_ART_ENTRY];
    if (!s_art || fseek(s_art, 0, SEEK_SET) || fread(h, 1, sizeof h, s_art) != sizeof h) return;
    const int n = h[6] | h[7] << 8;
    s_art_px = h[5];
    for (int k = 0; k < n && fread(e, 1, sizeof e, s_art) == sizeof e; k++) {
        e[ST_ART_ENTRY - 5] = 0;                             // the id field, NUL-padded: always terminated
        const uint32_t o = (uint32_t)e[ST_ART_ENTRY - 4] | (uint32_t)e[ST_ART_ENTRY - 3] << 8 |
                           (uint32_t)e[ST_ART_ENTRY - 2] << 16 | (uint32_t)e[ST_ART_ENTRY - 1] << 24;
        if (o < 16u + (uint32_t)n * ST_ART_ENTRY) continue;
        const char *id = (const char *)e;
        if (!strcmp(id, "@native")) s_art_ch[CH_NATIVE] = o;
        else if (!strcmp(id, "@web")) s_art_ch[CH_WEB] = o;
        else for (int i = 0; i < s_n; i++) if (!strcmp(M->rows[i].id, id)) { M->rows[i].art = o; break; }
    }
}
static uint32_t art_off(const char *id)
{
    if (!strcmp(id, "@native")) return s_art_ch[CH_NATIVE];
    if (!strcmp(id, "@web")) return s_art_ch[CH_WEB];
    for (int i = 0; i < s_n; i++) if (!strcmp(M->rows[i].id, id)) return M->rows[i].art;
    return 0;
}

static bool art_icon(const char *id, int x, int y, int sz, unsigned short bg)
{
    if (s_quick) return false;                              // quick browsing: the tile, no SD read
    int32_t kx, ky, kw, kh;                                 // outside the band being composed: nothing to read
    d.getClipRect(&kx, &ky, &kw, &kh);
    if (x >= kx + kw || x + sz <= kx || y >= ky + kh || y + sz <= ky) return true;
    const uint32_t off = s_art ? art_off(id) : 0;
    const int n = s_art_px;
    if (!off || n > 64 || sz > n || sz < n / 3 || sz > 64 || fseek(s_art, (long)off, SEEK_SET)) return false;
    enum { BAND = 8 };
    uint16_t src[4][64], out[BAND * 64];          // sz >= n / 3: up to 4 source rows per row
    const int rr = sz / 5;                                   // the rounded corners, cut in the background colour
    for (int b0 = 0; b0 < sz; b0 += BAND) {
        const int rows = sz - b0 < BAND ? sz - b0 : BAND;
        for (int k = 0; k < rows; k++) {
            const int r = b0 + k, r0 = r * n / sz, r1 = (r + 1) * n / sz;   // sz <= n: the source rows follow on
            for (int j = 0; j < r1 - r0; j++) if (fread(src[j], 2, n, s_art) != (size_t)n) return r > 0;
            uint16_t *line = out + k * sz;
            for (int c = 0; c < sz; c++) {
                int c0 = c * n / sz, c1 = (c + 1) * n / sz, R = 0, G = 0, B = 0, cnt = 0;
                if (c1 <= c0) c1 = c0 + 1;
                for (int j = 0; j < r1 - r0; j++)
                    for (int q = c0; q < c1; q++) { const uint16_t v = src[j][q]; R += v >> 11; G += v >> 5 & 63; B += v & 31; cnt++; }
                line[c] = (uint16_t)(R / cnt << 11 | G / cnt << 5 | B / cnt);
            }
            const int j = r < rr ? r : r >= sz - rr ? sz - 1 - r : -1;
            if (j >= 0) {
                const int dy = rr - j, cut = rr - (int)sqrtf((float)(rr * rr - dy * dy));
                for (int q = 0; q < cut; q++) line[q] = line[sz - 1 - q] = bg;
            }
        }
        d.pushImage(x, y + b0, sz, rows, (const lgfx::rgb565_t *)out);
    }
    return true;
}

// An app's icon: its colour icon from the pack, else its category colour with its initial.
static void app_icon(const char *id, const char *name, int cat, int x, int y, int sz, unsigned short bg)
{
    if (art_icon(id, x, y, sz, bg)) return;
    d.fillRoundRect(x, y, sz, sz, sz / 4, CATS[cat].col);
    char l[2] = { name && name[0] ? name[0] : '?', 0 };
    txt(sz >= 40 ? (const lgfx::IFont *)&fonts::FreeSansBold18pt7b : sz >= 26 ? (const lgfx::IFont *)&fonts::Font4 : &fonts::Font2,
        x + sz / 2, y + sz / 2 + 1, l, INK, textdatum_t::middle_center);
    d.setTextDatum(textdatum_t::top_left);
}

// What the store task is doing, in words (the compact card and the panel).
static const char *progress_what(const st_state_t *st)
{
    return nucleo_store_op() == NST_OP_REFRESH ? TR5("Aggiorno il catalogo", "Updating the catalog", "Actualizando catalogo", "Mise a jour du catalogue", "Katalog wird geladen")
         : nucleo_store_op() == NST_OP_REMOVE ? TR5("Rimuovo", "Removing", "Quitando", "Suppression", "Entferne")
         : st->phase == ST_PH_INSTALL ? TR5("Installo", "Installing", "Instalando", "Installation", "Installiere")
         : TR5("Scarico e verifico", "Downloading, verifying", "Descargando y verificando", "Telechargement, verification", "Lade und pruefe");
}

// The progress is polled every 150 ms, and while a download holds the canvas both screens are drawn in place: only what
// moved is sent. One of these per screen (the store task updates the state between the two).
struct ProgSeen { const char *what; unsigned gen; int pct; uint32_t line; };   // what = nullptr: not on that screen
static ProgSeen s_seen_glass, s_seen_panel;
static uint32_t prog_line(const st_state_t *st, int pct, int namew, char *s, size_t n)   // "3/12  file", and its hash
{
    if (st->files_total) snprintf(s, n, "%d/%d  %.*s", st->files_done, st->files_total, namew, st->cur);
    else snprintf(s, n, "%d%%", pct);
    uint32_t h = 2166136261u;
    for (const char *p = s; *p; p++) { h ^= (uint8_t)*p; h *= 16777619u; }
    return h;
}
// The bar from the percentage it shows (from < 0: not drawn yet) to pct: only the part between the two.
static void prog_bar(int x, int y, int w, int h, int from, int pct)
{
    if (pct == from) return;
    if (from >= 0 && pct > from) {
        const int a = w * from / 100 - h, b = w * pct / 100;     // - h: the old round end goes too
        d.setClipRect(x + (a > 0 ? a : 0), y, (b > h ? b : h) - (a > 0 ? a : 0), h);
    }
    lg::bar(x, y, w, h, pct, ACC);
    d.clearClipRect();
}

static void draw_progress(int top, int h)
{
    const st_state_t *st = nucleo_store_state();
    const char *what = progress_what(st);
    d.fillRoundRect(10, top + 20, 220, 78, 10, LINE);
    txt(&fonts::Font2, 120, top + 28, what, FG, textdatum_t::top_center);
    int pct = st->pct < 0 ? 0 : st->pct > 100 ? 100 : st->pct;
    d.fillRoundRect(22, top + 52, 196, 10, 5, BG);
    if (pct) d.fillRoundRect(22, top + 52, 196 * pct / 100 < 10 ? 10 : 196 * pct / 100, 10, 5, ACC);
    char s[48];
    if (st->files_total) snprintf(s, sizeof s, "%d/%d  %.22s", st->files_done, st->files_total, st->cur);
    else snprintf(s, sizeof s, "%d%%", pct);
    txt(&fonts::Font2, 120, top + 70, s, MUTED, textdatum_t::top_center);
}

static void empty_state(int y, const char *msg, uint16_t col)
{
    wrap(14, y + 16, 212, msg, 4, col);
}

// The first screen: which store. Two cards, the highlighted one on an accent; native is greyed out (with the
// remedy) where this firmware has no scratch region: under M5Launcher, a NucleoOS installed before 0.8.4 (the
// Launcher creates the `nucleo_nap` partition when it installs a newer image).
static const unsigned short CH_COL[NCH] = { 0xFB4D, 0x4D1F };
static void draw_choose(int top, int h)
{
    txt(&fonts::Font2, 6, top + 2, TR5("Quale store?", "Which store?", "Que tienda?", "Quelle boutique ?", "Welcher Store?"), MUTED);
    int ch_h = (h - 24) / 2;
    for (int c = 0; c < NCH; c++) {
        int y = top + 20 + c * (ch_h + 2);
        bool on = c == s_ch_sel, off = c == CH_NATIVE && !native_ok();
        unsigned short col = off ? DIM : CH_COL[c];
        const unsigned short bg = on ? col : BG;               // (lg::card() turns olive on the 8-bit canvas)
        d.fillRoundRect(4, y, 232, ch_h, 8, bg);
        if (!on) d.drawRoundRect(4, y, 232, ch_h, 8, col);
        const int isz = ch_h - 10;
        if (!art_icon(c == CH_NATIVE ? "@native" : "@web", 9, y + 5, isz, bg)) {
            char k[2] = { (char)('1' + c), 0 };
            txt(&fonts::Font4, 9 + isz / 2, y + ch_h / 2 + 1, k, on ? INK : col, textdatum_t::middle_center);
        }
        const int tx = 15 + isz;
        txt(&fonts::FreeSansBold9pt7b, tx, y + 6, ch_name(c), on ? INK : FG);
        const char *sub = !off ? ch_sub(c)
                        : nucleo_guest_hosted() ? TR5("Reinstalla da M5Launcher", "Reinstall from M5Launcher",
                                                      "Reinstala desde M5Launcher", "Reinstaller via M5Launcher",
                                                      "Neu installieren (M5Launcher)")
                        : TR5("Non in questa installazione", "Not on this setup", "No en esta instalacion",
                              "Pas sur cette installation", "Nicht in dieser Installation");
        txt_fit(&fonts::Font0, tx, y + ch_h - 14, 230 - tx, sub, on ? INK : MUTED);
    }
}

// Entering a store fetched its catalog every time: seconds of TLS with the keys locked, for a catalog that changes a
// few times a month. Now only when it is not fresh: fetched in the last hour of this boot, or (clock set) written in
// the last 6 hours, which the daily background check keeps true for the native one. r still fetches it at once.
static int64_t s_fetched_us[NCH] = { -1, -1 };
static bool catalog_fresh(int c)
{
    if (s_fetched_us[c] >= 0 && esp_timer_get_time() - s_fetched_us[c] < 3600LL * 1000000) return true;
    char p[64];
    snprintf(p, sizeof p, NUCLEO_SD_MOUNT "/apps/.store/%s/index.txt", CH_ID[c]);
    struct stat sb;
    const time_t now = time(NULL);
    return now > 1700000000 && stat(p, &sb) == 0 && sb.st_mtime <= now && now - sb.st_mtime < 6 * 3600;
}

static void enter_channel(int c)
{
    if (c == CH_NATIVE && !native_ok()) {
        s_note = nucleo_guest_hosted()
                     ? TR5("Reinstalla NucleoOS da M5Launcher (448 KB)", "Reinstall NucleoOS from M5Launcher (448 KB)",
                           "Reinstala NucleoOS desde M5Launcher (448 KB)", "Reinstallez NucleoOS via M5Launcher (448 Ko)",
                           "NucleoOS in M5Launcher neu installieren (448 KB)")
                     : TR5("Tabella partizioni senza spazio per app native", "No room for native apps in this partition table",
                           "Tabla de particiones sin espacio para apps nativas", "Table de partitions sans place pour apps natives",
                           "Partitionstabelle ohne Platz fuer native Apps");
        nucleo_app_request_draw();
        return;
    }
    s_note = nullptr;
    s_ch = c; s_ch_sel = c;
    s_tab = TAB_NEW; s_sel = 0; s_cat = 0; s_cat_sel = 0;
    load();
    go(V_LIST);
    if (nucleo_setup_ip() && nucleo_setup_ip()[0] && !catalog_fresh(c)) start(NST_OP_REFRESH, nullptr);   // THIS store's
}

// Compact: an app as a two-line row — its icon, the name, size + category (+ how new) under it, its state as a chip
// at the right; the selection on the accent. Scrolls to keep the selection in view.
static int s_cscroll;
static void compact_apps(int y, int h)
{
    const int rh = 33, rows = h / rh > 0 ? h / rh : 1, li = lang_idx();
    const bool bar = s_nvis > rows;
    if (s_sel < s_cscroll) s_cscroll = s_sel;
    if (s_sel >= s_cscroll + rows) s_cscroll = s_sel - rows + 1;
    if (s_cscroll > (bar ? s_nvis - rows : 0)) s_cscroll = bar ? s_nvis - rows : 0;
    const int rw = bar ? 230 : 236;
    for (int k = 0; k < rows && s_cscroll + k < s_nvis; k++) {
        const int i = s_cscroll + k, ry = y + k * rh;
        const Row &r = M->rows[M->vis[i]];
        const bool f = i == s_sel;
        const unsigned short bg = f ? ACC : BG;
        if (f) d.fillRoundRect(2, ry + 1, rw, rh - 2, 8, ACC);
        app_icon(r.id, r.name, r.cat, 6, ry + 4, rh - 8, bg);
        const char *w = list_word(r.state);
        d.setFont(&fonts::Font0);
        const int cw = d.textWidth(w) + 10, cx = 2 + rw - cw - 4;
        const unsigned short cc = f ? INK : state_col(r.state);
        d.drawRoundRect(cx, ry + 10, cw, 13, 6, cc);
        txt(&fonts::Font0, cx + cw / 2, ry + 13, w, cc, textdatum_t::top_center);
        txt_fit(&fonts::Font2, 36, ry + 2, cx - 40, r.name, f ? INK : FG);
        char sz[16], m[48];
        kb(sz, sizeof sz, r.size);
        const char *age = s_view != V_CAT && s_tab == TAB_NEW ? ago(r.updated) : "";
        snprintf(m, sizeof m, age[0] ? "%s  %s  %s" : "%s  %s", sz, CATS[r.cat].n[li], age);
        txt_fit(&fonts::Font0, 36, ry + 21, cx - 40, m, f ? INK : MUTED);
    }
    if (bar) {                                               // where the visible rows are in the whole list
        d.fillRoundRect(235, y + 2, 3, rows * rh - 4, 1, LINE);
        const int th = (rows * rh - 4) * rows / s_nvis, ty = y + 2 + (rows * rh - 4 - th) * s_cscroll / (s_nvis - rows);
        d.fillRoundRect(235, ty, 3, th < 6 ? 6 : th, 1, ACC);
    }
    d.setTextDatum(textdatum_t::top_left);
}

// Compact categories: all of them at once, a 2 x 4 grid of tiles (the panel's layout) - name and count in Font2,
// Font0 for a name too long for it; the selected tile filled in its colour. LEFT/RIGHT/UP/DOWN walk the grid.
static void compact_cats(int y, int h)
{
    const int li = lang_idx(), rows = (NCATS + 1) / 2, th = h / rows, tw = 116;
    for (int i = 0; i < NCATS; i++) {
        const int cx = 2 + (i % 2) * (tw + 4), cy = y + (i / 2) * th;
        const bool f = i == s_cat_sel;
        const unsigned short col = M->cat_count[i] ? CATS[i].col : DIM, bg = f ? col : lg::card();
        d.fillRoundRect(cx, cy + 1, tw, th - 2, 6, bg);
        if (!f) d.fillRoundRect(cx + 5, cy + th / 2 - 3, 6, 6, 2, col);
        char n[8]; snprintf(n, sizeof n, "%d", M->cat_count[i]);
        d.setFont(&fonts::Font2);
        const int avail = tw - 26 - d.textWidth(n);
        const lgfx::IFont *nf = d.textWidth(CATS[i].n[li]) <= avail ? (const lgfx::IFont *)&fonts::Font2 : &fonts::Font0;
        txt_fit(nf, cx + 15, cy + th / 2 - (nf == &fonts::Font2 ? 8 : 4), avail, CATS[i].n[li], f ? INK : FG);
        txt(&fonts::Font2, cx + tw - 6, cy + th / 2 - 8, n, f ? INK : MUTED, textdatum_t::top_right);
    }
    d.setTextDatum(textdatum_t::top_left);
}

static void draw_tabs_and_list(int top, int h)
{
    static const char *const T[5][NTABS] = {
        { "Novita'", "Giochi", "Categorie", "Mie" }, { "New", "Games", "Categories", "Mine" },
        { "Nuevas", "Juegos", "Categorias", "Mias" }, { "Neuf", "Jeux", "Categ.", "Mes apps" },
        { "Neu", "Spiele", "Kategorien", "Meine" } };
    const char *names[NTABS];
    static char mine[16];
    for (int i = 0; i < NTABS; i++) names[i] = T[lang_idx()][i];
    if (s_updates) { snprintf(mine, sizeof mine, "%s %d", T[lang_idx()][TAB_MINE], s_updates); names[TAB_MINE] = mine; }
    int y = app_ui_tabs(top, names, NTABS, s_tab, CH_COL[s_ch]), lh = h - (y - top);   // the store's own colour
    if (s_tab == TAB_CATS) { compact_cats(y, lh); return; }
    if (s_tab == TAB_MINE && s_updates) {               // one key updates them all
        char b[48];
        snprintf(b, sizeof b, TR5("%d da aggiornare  -  u: tutte", "%d to update  -  u: all", "%d por actualizar  -  u: todas",
                                  "%d MAJ  -  u : tout", "%d Updates  -  u: alle"), s_updates);
        d.fillRoundRect(4, y + 1, 232, 16, 6, C_YELLOW);
        txt_fit(&fonts::Font2, 10, y + 1, 222, b, INK);
        y += 19; lh -= 19;
        d.setFont(&fonts::Font0); d.setTextDatum(textdatum_t::top_left);
    }
    if (s_nvis) { compact_apps(y, lh); return; }
    if (!s_n)
        empty_state(y, nucleo_store_status() == NST_FAILED ? nucleo_store_error()
                       : TR5("Catalogo non ancora scaricato: serve il Wi-Fi (r per riprovare).",
                             "Catalog not downloaded yet: it needs Wi-Fi (r to retry).",
                             "Catalogo aun no descargado: necesita Wi-Fi (r para reintentar).",
                             "Catalogue pas encore telecharge : il faut le Wi-Fi (r pour reessayer).",
                             "Katalog noch nicht geladen: WLAN noetig (r fuer neu)."),
                    nucleo_store_status() == NST_FAILED ? C_RED : MUTED);
    else if (s_tab == TAB_MINE)
        empty_state(y, TR5("Nessuna app installata dallo store. Le trovi in Novita' e Categorie.",
                           "No apps installed from the store yet. Find them in New and Categories.",
                           "Aun no hay apps de la tienda. Buscalas en Nuevas y Categorias.",
                           "Aucune app de la boutique. Voyez Nouveau et Categories.",
                           "Noch keine Store-Apps. Siehe Neu und Kategorien."), MUTED);
    else empty_state(y, TR5("Niente qui, per ora.", "Nothing here yet.", "Nada aqui por ahora.", "Rien ici pour l'instant.", "Noch nichts hier."), MUTED);
}

static void draw_category(int top, int h)
{
    // Header: the category's colour bar and name, then its apps.
    d.fillRoundRect(4, top + 2, 232, 18, 6, CATS[s_cat].col);
    char t[40];
    snprintf(t, sizeof t, "%s  (%d)", CATS[s_cat].n[lang_idx()], s_nvis);
    txt(&fonts::Font2, 12, top + 3, t, INK);
    int y = top + 22;
    d.setFont(&fonts::Font0); d.setTextDatum(textdatum_t::top_left);
    if (s_nvis) compact_apps(y, h - 22);
    else empty_state(y, TR5("Nessuna app in questa categoria.", "No apps in this category.", "Sin apps en esta categoria.", "Aucune app ici.", "Keine Apps hier."), MUTED);
}

// The permissions as a person reads them: "net" says where the app connects (it is the one that matters most).
static void perms_text(const char *perms, char *out, size_t cap)
{
    out[0] = 0;
    size_t o = 0;
    for (const char *t = perms; *t && o + 1 < cap; ) {
        while (*t == ' ' || *t == ',') t++;
        const size_t n = strcspn(t, " ,");
        if (!n) break;
        char w[16]; snprintf(w, sizeof w, "%.*s", (int)(n < 15 ? n : 15), t);
        const char *shown = !strcmp(w, "net") ? TR5("rete verso i PC che scegli", "network, to the PCs you pick", "red, a los PC que elijas",
                                                     "reseau, vers les PC choisis", "Netz, zu den PCs deiner Wahl")
                           : !strcmp(w, "mic") ? TR5("microfono", "microphone", "microfono", "microphone", "Mikrofon") : w;
        o += (size_t)snprintf(out + o, cap - o, "%s%s", o ? ", " : "", shown);
        if (o >= cap) { out[cap - 1] = 0; break; }
        t += n;
    }
}

static void draw_app(int top, int h)
{
    const st_app_t &a = M->app;
    int li = lang_idx(), cat = cat_index(a.category);
    uint8_t stt = state_of(a);
    // Header: tile, name (bold, so a long one still fits), facts. Then three lines of description whatever else
    // the page shows: the uses line sits under them, the buttons at the bottom.
    app_icon(a.id, a.name[li], cat, 6, top + 4, 30, BG);
    txt_fit(&fonts::FreeSansBold9pt7b, 42, top + 2, 194, a.name[li], FG);
    char s[72], sz[16];
    kb(sz, sizeof sz, a.size);
    // Facts on one line: version, size, category.
    snprintf(s, sizeof s, "v%s  %s  %s", a.version, sz, CATS[cat].n[li]);
    txt_fit(&fonts::Font0, 42, top + 23, 194, s, MUTED);
    d.drawFastHLine(6, top + 34, 228, LINE);
    bool more = false;
    int y = wrap(6, top + 37, 222, a.desc[li], 3, FG, s_desc_off, &more);
    if (more || s_desc_off) {                            // there is more text: say which way it scrolls
        txt(&fonts::Font0, 234, top + 37, s_desc_off ? "^" : "", DIM, textdatum_t::top_right);
        if (more) txt(&fonts::Font0, 234, y - 9, "v", DIM, textdatum_t::top_right);
    }
    if (s_note) txt_fit(&fonts::Font0, 6, y + 2, 228, s_note, C_RED);
    else if (a.perms[0]) {
        char pt[96]; perms_text(a.perms, pt, sizeof pt);
        snprintf(s, sizeof s, "%s %s", TR5("Usa:", "Uses:", "Usa:", "Utilise :", "Nutzt:"), pt);
        txt_fit(&fonts::Font0, 6, y + 2, 228, s, C_YELLOW);
    }
    // The action, and what else can be done.
    int by = top + h - 22;
    bool system = false;
    bool mine = installed(a.id, &system) != 0;
    // Main action on OK: Install / Update, or Open once it is installed (a web app opens on a phone or PC).
    const char *act = stt == S_OK ? TR5("Apri", "Open", "Abrir", "Ouvrir", "Oeffnen") : state_word(stt);
    unsigned short col = stt == S_OK ? C_GREEN : state_col(stt);
    // The focused button is filled, the other outlined: LEFT / RIGHT move the focus, OK presses it.
    bool on_main = !mine || s_btn == 0;
    if (on_main) d.fillRoundRect(6, by, 110, 20, 8, col); else d.drawRoundRect(6, by, 110, 20, 8, col);
    txt(&fonts::Font2, 61, by + 10, act, on_main ? INK : col, textdatum_t::middle_center);
    if (mine) {                                          // uninstall: always there for the store's apps (also DEL)
        if (!on_main) d.fillRoundRect(122, by, 112, 20, 8, C_RED); else d.drawRoundRect(122, by, 112, 20, 8, C_RED);
        txt(&fonts::Font2, 178, by + 10, TR5("Disinstalla", "Uninstall", "Desinstalar", "Desinstaller", "Entfernen"),
            on_main ? C_RED : INK, textdatum_t::middle_center);
    } else if (a.author[0]) {                            // otherwise who made it
        snprintf(s, sizeof s, "%s %s", TR5("di", "by", "de", "par", "von"), a.author);
        d.setFont(&fonts::Font0);
        while (strlen(s) > 3 && d.textWidth(s) > 106) s[strlen(s) - 1] = 0;
        txt(&fonts::Font0, 234, by + 6, s, DIM, textdatum_t::top_right);
    }
}

// An installed web app opens in a browser: show its address as a QR code for the phone.
static void draw_qr(int top, int h)
{
    char url[96];
    snprintf(url, sizeof url, "http://%s/apps/%s/", nucleo_setup_ip() ? nucleo_setup_ip() : "", M->app.id);
    int q = h - 4;
    d.fillRect(2, top + 2, q, q, QR_WHITE);
    d.qrcode(url, 2, top + 2, q, 1, true);
    int x = q + 10, w = 240 - x - 4;
    txt_fit(&fonts::Font2, x, top + 6, w, M->app.name[lang_idx()], FG);
    wrap(x, top + 26, w, TR5("Inquadralo col telefono per aprire l'app nel browser.", "Scan it with your phone to open the app in the browser.",
                             "Escanealo con el movil para abrir la app.", "Scannez-le pour ouvrir l'app.", "Mit dem Handy scannen, um die App zu oeffnen."), 4, MUTED);
    // The address on two lines: host, then path (Font0 is 6 px wide; the column is ~100 px).
    char host[40];
    snprintf(host, sizeof host, "http://%s", nucleo_setup_ip() ? nucleo_setup_ip() : "");
    txt_fit(&fonts::Font0, x, top + h - 22, w, host, ACC);
    txt_fit(&fonts::Font0, x, top + h - 11, w, url + strlen(host), ACC);
}

// ===== two screens ==============================================================================================
// With the panel attached the panel IS the store, the Cardputer its companion:
//  - the choice: two big cards with the stores' icons;
//  - a store's sections (tabs) or a category: master-detail - the apps as a touch list at the left (icon, name,
//    state), the selected app's card at the right (icon, facts, name, description, its action as a big button), so
//    browsing, reading and installing need no page change; tap the card (or a selected row again) for the full page;
//  - Categories: a 2 x 4 grid of coloured tiles, one tap opens one;
//  - an app's page, the remove confirm, the open-on-phone QR and the progress: their own layouts.
// The Cardputer shows the selected app (name, state, facts, description) and the keys.
static const char *const LG_TABS[5][NTABS] = {
    { "Novita'", "Giochi", "Categorie", "Mie" }, { "New", "Games", "Categories", "Mine" },
    { "Nuevas", "Juegos", "Categorias", "Mias" }, { "Neuf", "Jeux", "Categ.", "Mes apps" },
    { "Neu", "Spiele", "Kategorien", "Meine" } };
enum { LG_ROW = 44, LG_LW = 150, ACT = 0x02 };               // ACT: the detail card's action button (never typed)

static const char *act_word(uint8_t stt) { return stt == S_OK ? TR5("Apri", "Open", "Abrir", "Ouvrir", "Oeffnen") : state_word(stt); }
static bool can_act(uint8_t stt) { return stt == S_NEW || stt == S_UPDATE || stt == S_OK; }

// The selected row's full catalog entry, for the detail card and the companion (M->app is free in the lists).
static const st_app_t *selected_app(void)
{
    if (!s_nvis) return nullptr;
    const char *id = M->rows[M->vis[s_sel]].id;
    if (strcmp(M->app.id, id) && !find_app(id, &M->app)) { M->app.id[0] = 0; return nullptr; }
    return &M->app;
}

static void lg_row(int i, int x, int y, int w, int h, bool focus, unsigned short bg, void *)
{
    const Row &r = M->rows[M->vis[i]];
    app_icon(r.id, r.name, r.cat, x + 6, y + 5, h - 10, bg);
    char t[40];
    lg::font(0); d.setTextColor(focus ? INK : FG, bg); lg::fit(t, sizeof t, r.name, w - h - 8); d.drawString(t, x + h + 2, y + 6);
    lg::font(4); d.setTextColor(focus ? INK : state_col(r.state), bg); d.drawString(list_word(r.state), x + h + 2, y + 27);
}

// The selected app's state: from its row while browsing quickly (no SD), else from its full catalog entry.
static uint8_t detail_state(void)
{
    if (!s_nvis) return S_UNSUPPORTED;
    const st_app_t *a = s_quick ? nullptr : selected_app();
    return a ? state_of(*a) : M->rows[M->vis[s_sel]].state;
}

// The selected app's card. touch = false when it is composed off-screen (frame_rect: x relative to the card), the
// caller then registers its targets in screen coordinates.
static void lg_detail(int x, int y, int w, int h, bool touch)
{
    lg::panel(x, y, w, h);
    if (!s_nvis) return;
    const Row &r = M->rows[M->vis[s_sel]];
    const st_app_t *a = s_quick ? nullptr : selected_app();
    const int li = lang_idx(), cat = a ? cat_index(a->category) : r.cat;
    const uint8_t stt = a ? state_of(*a) : r.state;
    const unsigned short cb = lg::card();
    d.fillRect(x + 12, y, 30, 3, CATS[cat].col);                  // a HUD tab in the category's colour
    app_icon(r.id, a ? a->name[li] : r.name, cat, x + 8, y + 8, 48, cb);
    char t[72], sz[16];
    kb(sz, sizeof sz, a ? a->size : r.size);
    lg::font(4); d.setTextColor(MUTED, cb);
    if (a) { snprintf(t, sizeof t, "v%s", a->version); d.drawString(t, x + 64, y + 10); }
    d.drawString(sz, x + 64, y + 22);
    d.setTextColor(CATS[cat].col, cb); lg::fit(t, sizeof t, CATS[cat].n[li], w - 70); d.drawString(t, x + 64, y + 34);
    const char *age = ago(a ? a->updated : r.updated);
    if (age[0]) { d.setTextColor(DIM, cb); d.drawString(age, x + 64, y + 46); }
    lg::font(1); d.setTextColor(FG, cb); lg::fit(t, sizeof t, a ? a->name[li] : r.name, w - 16); d.drawString(t, x + 8, y + 62);
    const int by = y + h - 42;                               // the action
    if (a) { lg::font(4); d.setTextColor(FG, cb); lg::wrap(a->desc[li], x + 8, y + 84, w - 16, 11, (by - y - 88) / 11); }
    else for (int k = 0; k < 3 && y + 92 + k * 11 < by - 4; k++)   // browsing: the description's place, as skeleton lines
        d.fillRoundRect(x + 8, y + 87 + k * 11, (w - 16) * (k == 2 ? 3 : 5) / 6, 5, 2, LINE);
    if (can_act(stt)) {
        const unsigned short bc = stt == S_OK ? C_GREEN : state_col(stt);
        if (touch) lg::button(x + 8, by, w - 16, 34, act_word(stt), bc, INK, NK_CHAR, ACT);
        else {                                               // lg::button's look, without its touch target
            d.fillRoundRect(x + 8, by, w - 16, 34, 10, bc);
            lg::font(1); char bt[48]; lg::fit(bt, sizeof bt, act_word(stt), w - 26);
            d.setTextDatum(middle_center); d.setTextColor(INK, bc); d.drawString(bt, x + w / 2, by + 18); d.setTextDatum(top_left);
        }
    }
    else { lg::font(0); d.setTextColor(state_col(stt), cb); d.setTextDatum(middle_center); d.drawString(state_word(stt), x + w / 2, by + 17); d.setTextDatum(top_left); }
    if (touch) nucleo_touch_add(x, y, w, by - y, NK_ENTER, 0);   // the rest of the card: the full page
}

// The apps of a section or a category: the list and the selected app's card. The card is composed off-screen and
// pushed once (it used to be cleared and redrawn on the panel at every step: a visible flash).
static int s_cd_y, s_cd_h;
static void detail_paint(void *) { lg_detail(0, s_cd_y, 320 - LG_LW - 8, s_cd_h, false); }
static void lg_apps(int y, int H)
{
    lg::list(0, y, LG_LW, H - y - 2, LG_ROW, s_nvis, s_sel, &s_lg_scroll, lg_row, nullptr, ACC);
    const int dx = LG_LW + 4, dy = y + 2, dw = 320 - LG_LW - 8, dh = H - y - 6;
    s_cd_y = dy; s_cd_h = dh;
    if (!lg::frame_rect(detail_paint, nullptr, dx, dy, dw, dh, true)) { lg_detail(dx, dy, dw, dh, true); return; }
    const int by = dy + dh - 42;
    if (s_nvis && can_act(detail_state())) nucleo_touch_add(dx + 8, by, dw - 16, 34, NK_CHAR, ACT);
    if (s_nvis) nucleo_touch_add(dx, dy, dw, by - dy, NK_ENTER, 0);
}

// was: the tile selected on the panel now (-1 = paint them all): only it and the new selection repaint.
static void lg_cats(int y, int H, int was)
{
    const int li = lang_idx(), rows = (NCATS + 1) / 2, cw = (320 - 12) / 2, ch = (H - y - 4) / rows;
    for (int i = 0; i < NCATS; i++) {
        const int cx = 4 + (i % 2) * (cw + 4), cy = y + 2 + (i / 2) * ch;
        if (was >= 0 && i != was && i != s_cat_sel) { nucleo_touch_add(cx, cy, cw, ch - 4, NK_CHAR, (char)(NUCLEO_TOUCH_ROW + i)); continue; }
        const bool f = i == s_cat_sel;
        const unsigned short col = M->cat_count[i] ? CATS[i].col : DIM, bg = f ? col : lg::card();
        d.fillRoundRect(cx, cy, cw, ch - 4, 10, bg);
        if (!f) d.fillRoundRect(cx + 8, cy + (ch - 4) / 2 - 7, 14, 14, 4, col);
        char t[32], n[8];
        snprintf(n, sizeof n, "%d", M->cat_count[i]);
        lg::font(1);
        const int avail = cw - 44 - d.textWidth(n);              // the bold face when the name fits, else Font2
        if (d.textWidth(CATS[i].n[li]) > avail) lg::font(0);
        d.setTextColor(f ? INK : FG, bg); lg::fit(t, sizeof t, CATS[i].n[li], avail); d.drawString(t, cx + 30, cy + (ch - 4) / 2 - 7);
        lg::font(1); d.setTextColor(f ? INK : MUTED, bg); d.setTextDatum(top_right); d.drawString(n, cx + cw - 10, cy + (ch - 4) / 2 - 7); d.setTextDatum(top_left);
        nucleo_touch_add(cx, cy, cw, ch - 4, NK_CHAR, (char)(NUCLEO_TOUCH_ROW + i));
    }
}

static void lg_progress(void)
{
    const int W = d.width(), H = d.height();
    const st_state_t *st = nucleo_store_state();
    const char *what = progress_what(st);
    ProgSeen &p = s_seen_panel;
    if (!p.what || p.gen != nucleo_app_repaint_gen()) { d.fillRect(0, 0, W, H, BG); p = { nullptr, nucleo_app_repaint_gen(), -1, 0 }; }
    if (what != p.what) {
        if (p.what) d.fillRect(0, H / 2 - 48, W, 40, BG);
        lg::font(2); d.setTextDatum(top_center); d.setTextColor(FG, BG); d.drawString(what, W / 2, H / 2 - 44); d.setTextDatum(top_left);
        p.what = what;
    }
    const int pct = st->pct < 0 ? 0 : st->pct > 100 ? 100 : st->pct;
    prog_bar(30, H / 2, W - 60, 16, p.pct, pct); p.pct = pct;
    char s[48]; const uint32_t line = prog_line(st, pct, 24, s, sizeof s);
    if (line != p.line) {
        p.line = line;
        lg::font(0); d.setTextDatum(top_center); d.setTextColor(MUTED, BG);
        const int tw = (int)d.textWidth(s), th = (int)d.fontHeight(), tx = W / 2 - tw / 2;   // the ends first, the text over its own box
        d.fillRect(0, H / 2 + 30, tx, th, BG); d.fillRect(tx + tw, H / 2 + 30, W - tx - tw, th, BG);
        d.drawString(s, W / 2, H / 2 + 30); d.setTextDatum(top_left);
    }
}

static void lg_app(void)
{
    const int W = d.width(), H = d.height();
    const st_app_t &a = M->app;
    const int li = lang_idx(), cat = cat_index(a.category);
    const uint8_t stt = state_of(a);
    const int y = lg::header(a.name[li], nullptr, ACC, NK_BACK);
    d.fillRect(0, lg::HEAD, W, H - lg::HEAD, BG);
    app_icon(a.id, a.name[li], cat, 14, y + 8, 48, BG);
    lg::font(2); d.setTextColor(FG, BG); char nm[48]; lg::fit(nm, sizeof nm, a.name[li], W - 84); d.drawString(nm, 74, y + 10);
    char sz[16]; kb(sz, sizeof sz, a.size);
    char facts[80]; snprintf(facts, sizeof facts, "v%s  %s  %s", a.version, sz, CATS[cat].n[li]);
    lg::font(0); d.setTextColor(MUTED, BG); char ff[80]; lg::fit(ff, sizeof ff, facts, W - 84); d.drawString(ff, 74, y + 36);
    if (a.author[0]) { char au[48]; snprintf(au, sizeof au, "%s %s", TR5("di", "by", "de", "par", "von"), a.author); char af[48]; lg::fit(af, sizeof af, au, W - 84); d.setTextColor(DIM, BG); d.drawString(af, 74, y + 52); }
    int dy = y + 66;
    d.drawFastHLine(14, dy, W - 28, LINE); dy += 8;
    const int descBot = a.perms[0] ? H - 74 : H - 62;
    const int maxl = (descBot - dy) / 16; bool more = false;
    int ey = wrap(16, dy, W - 32, a.desc[li], maxl > 0 ? maxl : 1, FG, s_desc_off, &more);
    if (s_desc_off) { lg::font(0); d.setTextColor(DIM, BG); d.setTextDatum(top_right); d.drawString("^", W - 16, dy); d.setTextDatum(top_left); }
    if (more)       { lg::font(0); d.setTextColor(DIM, BG); d.setTextDatum(top_right); d.drawString("v", W - 16, ey - 12); d.setTextDatum(top_left); }
    nucleo_touch_add_scroll(14, dy, W - 28, descBot - dy, 16, NK_UP, 0, NK_DOWN, 0);
    if (a.perms[0]) { char pt[96]; perms_text(a.perms, pt, sizeof pt); char p[112]; snprintf(p, sizeof p, "%s %s", TR5("Usa:", "Uses:", "Usa:", "Utilise :", "Nutzt:"), pt); lg::font(0); d.setTextColor(C_YELLOW, BG); char pf[112]; lg::fit(pf, sizeof pf, p, W - 28); d.drawString(pf, 16, H - 70); }
    bool system = false;
    const bool mine = installed(a.id, &system) != 0;
    const char *act = stt == S_OK ? TR5("Apri", "Open", "Abrir", "Ouvrir", "Oeffnen") : state_word(stt);
    const unsigned short col = stt == S_OK ? C_GREEN : state_col(stt);
    if (mine) {
        const int bw = (W - 28 - 8) / 2;
        lg::button(14, H - 52, bw, 44, act, s_btn == 0 ? col : LINE, s_btn == 0 ? INK : FG, NK_ENTER, 0);
        lg::button(22 + bw, H - 52, bw, 44, TR5("Disinstalla", "Uninstall", "Desinstalar", "Desinstaller", "Entfernen"),
                   s_btn == 1 ? C_RED : LINE, s_btn == 1 ? INK : FG, NK_DEL, 0);
    } else {
        const int bw = W > 260 ? 220 : W - 40;
        lg::button((W - bw) / 2, H - 52, bw, 44, act, col, INK, NK_ENTER, 0);
    }
    if (s_view == V_CONFIRM_REMOVE) {
        const int cw = W - 56, chh = 118, cx = 28, cy = (H - chh) / 2;
        lg::panel(cx, cy, cw, chh, INK); d.drawRoundRect(cx, cy, cw, chh, 8, C_RED);
        lg::font(1); d.setTextColor(C_RED, INK); d.setTextDatum(top_center); d.drawString(TR5("Disinstallare?", "Uninstall?", "Desinstalar?", "Desinstaller ?", "Entfernen?"), cx + cw / 2, cy + 12);
        lg::font(0); d.setTextColor(FG, INK); char nmc[48]; lg::fit(nmc, sizeof nmc, a.name[li], cw - 24); d.drawString(nmc, cx + cw / 2, cy + 40); d.setTextDatum(top_left);
        const int bw = (cw - 36) / 2;
        lg::button(cx + 12, cy + chh - 50, bw, 40, "No", s_yes ? LINE : ACC, s_yes ? FG : INK, NK_CHAR, 'n');
        lg::button(cx + 24 + bw, cy + chh - 50, bw, 40, TR5("Disinstalla", "Uninstall", "Desinstalar", "Desinstaller", "Entfernen"), s_yes ? C_RED : LINE, s_yes ? INK : FG, NK_CHAR, 'y');
    }
}

static void lg_qr(void)
{
    const int W = d.width(), H = d.height();
    const int y = lg::header(M->app.name[lang_idx()], nullptr, ACC, NK_BACK);
    d.fillRect(0, y, W, H - y, BG);
    char url[96]; snprintf(url, sizeof url, "http://%s/apps/%s/", nucleo_setup_ip() ? nucleo_setup_ip() : "", M->app.id);
    int q = H - y - 20; if (q > 184) q = 184;
    d.fillRect(14, y + 10, q, q, QR_WHITE);
    d.qrcode(url, 14, y + 10, q, 1, true);
    const int tx = 14 + q + 16, tw = W - tx - 10;
    lg::font(1); d.setTextColor(FG, BG); char t[48]; lg::fit(t, sizeof t, M->app.name[lang_idx()], tw); d.drawString(t, tx, y + 14);
    lg::font(0); d.setTextColor(MUTED, BG);
    lg::wrap(TR5("Inquadralo col telefono per aprire l'app nel browser.", "Scan it with your phone to open the app in the browser.",
                 "Escanealo con el movil para abrir la app.", "Scannez-le pour ouvrir l'app.", "Mit dem Handy scannen, um die App zu oeffnen."), tx, y + 42, tw, 17, 5);
    lg::font(0); d.setTextColor(ACC, BG); char uf[48]; lg::fit(uf, sizeof uf, url, tw); d.drawString(uf, tx, H - 24);
    nucleo_touch_add(0, y, W, H - y, NK_BACK, 0);   // any tap steps back
}

static void lg_choose(void)
{
    const int W = d.width(), H = d.height();
    const int y = lg::header("Store", nullptr, ACC);
    d.fillRect(0, y, W, H - y, BG);
    lg::font(1); d.setTextColor(MUTED, BG);
    d.drawString(TR5("Quale store?", "Which store?", "Que tienda?", "Quelle boutique ?", "Welcher Store?"), 14, y + 6);
    const int ch = (H - y - 40) / 2;
    for (int c = 0; c < NCH; c++) {
        const int cy = y + 30 + c * (ch + 4);
        const bool off = c == CH_NATIVE && !native_ok(), on = c == s_ch_sel;
        const unsigned short col = off ? DIM : CH_COL[c], bg = on ? col : lg::card();
        d.fillRoundRect(10, cy, W - 20, ch, 12, bg);
        if (!on) d.drawRoundRect(10, cy, W - 20, ch, 12, col);
        const int isz = ch - 20 > 48 ? 48 : ch - 20;
        if (!art_icon(c == CH_NATIVE ? "@native" : "@web", 22, cy + (ch - isz) / 2, isz, bg)) {
            d.fillRoundRect(22, cy + (ch - isz) / 2, isz, isz, isz / 4, on ? INK : col);
            char k[2] = { (char)('1' + c), 0 };
            lg::font(3); d.setTextColor(on ? col : INK); d.setTextDatum(middle_center); d.drawString(k, 22 + isz / 2, cy + ch / 2); d.setTextDatum(top_left);
        }
        const int tx = 34 + isz;
        lg::font(2); d.setTextColor(on ? INK : FG, bg); d.drawString(ch_name(c), tx, cy + ch / 2 - 22);
        lg::font(0); d.setTextColor(on ? INK : MUTED, bg);
        char sub[64]; lg::fit(sub, sizeof sub, off ? TR5("Non disponibile in questa installazione", "Not available on this setup", "No disponible aqui",
                                                         "Indisponible ici", "Hier nicht verfuegbar") : ch_sub(c), W - tx - 20);
        d.drawString(sub, tx, cy + ch / 2 + 4);
        nucleo_touch_add(10, cy, W - 20, ch, NK_CHAR, (char)('1' + c));   // tap the card = open that store
    }
    if (s_note) { lg::font(0); d.setTextColor(C_RED, BG); char n[96]; lg::fit(n, sizeof n, s_note, W - 20); d.drawString(n, 10, H - 14); }
}

static const char *empty_msg(void)
{
    return nucleo_store_status() == NST_FAILED ? nucleo_store_error()
         : !s_n ? TR5("Catalogo non ancora scaricato: serve il Wi-Fi (r per riprovare).",
                      "Catalog not downloaded yet: it needs Wi-Fi (r to retry).",
                      "Catalogo aun no descargado: necesita Wi-Fi (r para reintentar).",
                      "Catalogue pas encore telecharge : il faut le Wi-Fi (r pour reessayer).",
                      "Katalog noch nicht geladen: WLAN noetig (r fuer neu).")
         : s_view == V_CAT ? TR5("Nessuna app in questa categoria.", "No apps in this category.", "Sin apps en esta categoria.", "Aucune app ici.", "Keine Apps hier.")
         : s_tab == TAB_MINE ? TR5("Nessuna app installata dallo store. Le trovi in Novita' e Categorie.",
                                   "No apps installed from the store yet. Find them in New and Categories.",
                                   "Aun no hay apps de la tienda. Buscalas en Nuevas y Categorias.",
                                   "Aucune app de la boutique. Voyez Nouveau et Categories.",
                                   "Noch keine Store-Apps. Siehe Neu und Kategorien.")
         : TR5("Niente qui, per ora.", "Nothing here yet.", "Nada aqui por ahora.", "Rien ici pour l'instant.", "Noch nichts hier.");
}

// The list views' layout on the panel, in one number (0 is never one).
static unsigned lg_list_key(void)
{
    const bool refreshing = nucleo_store_status() == NST_BUSY && nucleo_store_op() == NST_OP_REFRESH;
    return 1u | (unsigned)s_view << 1 | (unsigned)s_tab << 4 | (unsigned)s_cat << 7 | (unsigned)s_ch << 11 |
           (unsigned)(s_updates > 0) << 12 | (unsigned)refreshing << 13 | (unsigned)lang_idx() << 14 |
           (unsigned)(nucleo_store_status() == NST_FAILED) << 17 | (unsigned)s_nvis << 18;
}

static void draw_large_view(void)
{
    const int W = d.width(), H = d.height();
    const bool refreshing = nucleo_store_status() == NST_BUSY && nucleo_store_op() == NST_OP_REFRESH;
    if (nucleo_store_status() == NST_BUSY && !(refreshing && (s_view == V_LIST || s_view == V_CAT))) { s_lg_key = 0; lg_progress(); return; }
    s_seen_panel.what = nullptr;
    if (s_view == V_CHOOSE) { s_lg_key = 0; lg_choose(); return; }
    if (s_view == V_APP || s_view == V_CONFIRM_REMOVE) { s_lg_key = 0; lg_app(); return; }
    if (s_view == V_QR) { s_lg_key = 0; lg_qr(); return; }
    // The panel is written over SPI with no buffer: clearing it (~150 ms) and repainting every row on each key was
    // most of the wait. While the layout is the same, the clear is skipped (every part paints its own box) and the
    // list repaints only the rows the selection left and reached; a changed layout or overlay paints it all.
    const unsigned key = lg_list_key();
    const bool same = key == s_lg_key && nucleo_app_repaint_gen() == s_lg_gen;
    s_lg_key = key; s_lg_gen = nucleo_app_repaint_gen();
    const char *busy_txt = refreshing ? TR5("aggiorno...", "updating...", "actualizando...", "mise a jour...", "lade...") : nullptr;
    // Unchanged bands (header, tabs, the update-all button) are drawn into a 1-pixel clip: nothing is sent to the
    // panel, and their touch targets still register.
    if (same) d.setClipRect(0, 0, 1, 1);
    int y;
    if (s_view == V_CAT) {
        char cnt[12]; snprintf(cnt, sizeof cnt, "%d", s_nvis);
        y = lg::header(CATS[s_cat].n[lang_idx()], busy_txt ? busy_txt : cnt, CATS[s_cat].col, NK_BACK);
    } else {
        const int y0 = lg::header(ch_name(s_ch), busy_txt, CH_COL[s_ch], NK_BACK);
        const int li = lang_idx();
        const char *names[NTABS]; static char mine[20];
        for (int i = 0; i < NTABS; i++) names[i] = LG_TABS[li][i];
        if (s_updates) { snprintf(mine, sizeof mine, "%s %d", LG_TABS[li][TAB_MINE], s_updates); names[TAB_MINE] = mine; }
        y = lg::tabs(y0, names, NTABS, s_tab, CH_COL[s_ch], nullptr);
    }
    if (s_view == V_LIST && s_tab == TAB_MINE && s_updates) {
        char b[40]; snprintf(b, sizeof b, TR5("Aggiorna tutte (%d)", "Update all (%d)", "Actualizar todas (%d)", "Tout mettre a jour (%d)", "Alle aktualisieren (%d)"), s_updates);
        if (!same) d.fillRect(0, y, W, 36, BG);
        lg::button(6, y + 3, W - 12, 30, b, C_YELLOW, INK, NK_CHAR, 'u');
        y += 36;
    }
    if (same) d.clearClipRect();
    else d.fillRect(0, y, W, H - y, BG);
    if (s_view == V_LIST && s_tab == TAB_CATS) {
        lg_cats(y, H, same ? s_lg_cat : -1);
        s_lg_cat = s_cat_sel;
        return;
    }
    if (s_nvis) {
        lg::list_only(same ? s_lg_sel : -1, s_sel);
        s_lg_sel = s_sel;
        lg_apps(y, H);
    }
    else lg::message(0, y, W, H - y, empty_msg(), nullptr, nucleo_store_status() == NST_FAILED ? C_RED : MUTED);
}

static void draw_large(void)
{
    // A list with nothing new (the progress polls during a catalog refresh ask for a frame every 150 ms): the panel
    // already shows it, and its touch targets stand.
    if ((s_view == V_CAT || s_view == V_LIST) && s_lg_key && lg_list_key() == s_lg_key &&
        (s_view == V_LIST && s_tab == TAB_CATS ? s_lg_cat == s_cat_sel : s_lg_sel == s_sel) &&
        nucleo_app_repaint_gen() == s_lg_gen && (nucleo_store_status() != NST_BUSY || nucleo_store_op() == NST_OP_REFRESH)) return;
    nucleo_touch_clear();
    art_begin(s_view == V_CHOOSE ? s_ch_sel : s_ch);
    draw_large_view();
    d.setTextDatum(top_left);
    nucleo_touch_commit();
}

static void draw_companion(void)
{
    const int top = nucleo_app_content_top(), h = nucleo_app_content_height();
    const bool busy = nucleo_store_status() == NST_BUSY;
    ProgSeen &p = s_seen_glass;
    if (busy && p.what && !s_direct_full && !nucleo_app_is_buffered() && p.gen == nucleo_app_repaint_gen()) {
        const st_state_t *st = nucleo_store_state();
        const int y = top + 16, pct = st->pct < 0 ? 0 : st->pct > 100 ? 100 : st->pct;   // 16: comp_head's height
        prog_bar(8, y + 30, 224, 6, p.pct, pct); p.pct = pct;
        char s[44]; const uint32_t line = prog_line(st, pct, 18, s, sizeof s);
        if (line == p.line) return;
        p.line = line;
        d.setFont(&fonts::Font0); d.setTextColor(MUTED, BG);
        const int tw = (int)d.textWidth(s);
        d.fillRect(8 + tw, y + 44, 232 - tw, 8, BG);
        d.drawString(s, 8, y + 44);
        return;
    }
    p.what = nullptr;
    d.fillRect(0, top, 240, h, BG);
    const int y = lg::comp_head("STORE", ACC);
    if (busy) {
        const st_state_t *st = nucleo_store_state();
        d.setFont(&fonts::FreeSansBold9pt7b); d.setTextColor(FG, BG);
        d.drawString(nucleo_store_op() == NST_OP_REMOVE ? TR5("Rimuovo...", "Removing...", "Quitando...", "Suppression...", "Entferne...")
                   : nucleo_store_op() == NST_OP_REFRESH ? TR5("Catalogo...", "Catalog...", "Catalogo...", "Catalogue...", "Katalog...")
                   : TR5("Installo...", "Installing...", "Instalando...", "Installation...", "Installiere..."), 8, y + 4);
        const int pct = st->pct < 0 ? 0 : st->pct > 100 ? 100 : st->pct;
        prog_bar(8, y + 30, 224, 6, -1, pct);
        d.setFont(&fonts::Font0); d.setTextColor(MUTED, BG);
        char s[44]; const uint32_t line = prog_line(st, pct, 18, s, sizeof s);
        d.drawString(s, 8, y + 44);
        if (!nucleo_app_is_buffered()) { s_direct_full = false; p = { progress_what(st), nucleo_app_repaint_gen(), pct, line }; }   // on the glass: from now on in place
        lg::comp_keys(TR5("attendi...", "please wait...", "espera...", "patientez...", "bitte warten..."));
        return;
    }
    const int li = lang_idx();
    if (s_view == V_CHOOSE) {
        d.setFont(&fonts::FreeSansBold9pt7b); d.setTextColor(FG, BG);
        d.drawString(TR5("Quale store?", "Which store?", "Que tienda?", "Quelle boutique ?", "Welcher Store?"), 8, y + 4);
        d.setFont(&fonts::Font0);
        for (int c = 0; c < NCH; c++) {
            d.setTextColor(c == s_ch_sel ? CH_COL[c] : MUTED, BG);
            char b[48]; snprintf(b, sizeof b, "%d  %s - %.24s", c + 1, ch_name(c), ch_sub(c)); d.drawString(b, 8, y + 26 + c * 14);
        }
        lg::comp_keys(TR5("1/2 scegli  INVIO apri", "1/2 pick  ENTER open", "1/2 elegir  INTRO abrir", "1/2 choisir  ENTREE", "1/2 waehlen  ENTER"));
        return;
    }
    if (s_view == V_APP || s_view == V_CONFIRM_REMOVE) {
        const st_app_t &a = M->app; const uint8_t stt = state_of(a);
        d.setFont(&fonts::FreeSansBold9pt7b); d.setTextColor(FG, BG); char nm[40]; snprintf(nm, sizeof nm, "%.26s", a.name[li]); d.drawString(nm, 8, y + 4);
        char sz[16]; kb(sz, sizeof sz, a.size);
        d.setFont(&fonts::Font0); d.setTextColor(MUTED, BG); char f[40]; snprintf(f, sizeof f, "v%s  %s  %s", a.version, sz, CATS[cat_index(a.category)].n[li]); d.drawString(f, 8, y + 26);
        d.setFont(&fonts::FreeSansBold9pt7b); d.setTextColor(state_col(stt), BG); d.drawString(state_word(stt), 8, y + 42);
        bool system = false; const bool mine = installed(a.id, &system) != 0;
        lg::comp_keys(s_view == V_CONFIRM_REMOVE ? TR5("Y/N conferma", "Y/N confirm", "Y/N confirma", "Y/N confirme", "Y/N bestaet.")
                    : stt == S_OK ? TR5("INVIO apri  DEL disinstalla", "ENTER open  DEL uninstall", "INTRO abrir  DEL desinst.", "ENTREE ouvrir  DEL desinst.", "ENTER oeffnen  DEL entfernen")
                    : mine ? TR5("INVIO aggiorna  DEL disinstalla", "ENTER update  DEL uninstall", "INTRO actualiz  DEL desinst.", "ENTREE maj  DEL desinst.", "ENTER update  DEL entfernen")
                    : TR5("INVIO installa  ESC indietro", "ENTER install  ESC back", "INTRO instalar  ESC atras", "ENTREE installer  ESC retour", "ENTER install.  ESC zurueck"));
        return;
    }
    if (s_view == V_QR) {
        const st_app_t &a = M->app;
        d.setFont(&fonts::FreeSansBold9pt7b); d.setTextColor(FG, BG); char nm[40]; snprintf(nm, sizeof nm, "%.26s", a.name[li]); d.drawString(nm, 8, y + 4);
        d.setFont(&fonts::Font0); d.setTextColor(MUTED, BG);
        lg::wrap(TR5("Inquadra il QR sul pannello per aprirla nel browser.", "Scan the QR on the panel to open it in a browser.", "Escanea el QR del panel.", "Scannez le QR du panneau.", "QR am Panel scannen."), 8, y + 24, 224, 14, 3);
        lg::comp_keys(TR5("un tasto: indietro", "any key: back", "una tecla: atras", "une touche : retour", "Taste: zurueck"));
        return;
    }
    if (s_view == V_LIST && s_tab == TAB_CATS) {
        d.setFont(&fonts::FreeSansBold9pt7b); d.setTextColor(CATS[s_cat_sel].col, BG); d.drawString(CATS[s_cat_sel].n[li], 8, y + 4);
        d.setFont(&fonts::Font0); d.setTextColor(MUTED, BG);
        char c[32]; snprintf(c, sizeof c, TR5("%d app", "%d apps", "%d apps", "%d apps", "%d Apps"), M->cat_count[s_cat_sel]); d.drawString(c, 8, y + 26);
        lg::comp_keys(TR5("TAB sezione  INVIO apri", "TAB section  ENTER open", "TAB seccion  INTRO abrir", "TAB section  ENTREE", "TAB Bereich  ENTER"));
        return;
    }
    // A list (a section or a category). The panel already shows the selected app in full: here the store's state
    // instead - where the list is, what it holds, how fresh the catalog is - from RAM, so a step costs no SD read.
    static const char *const TN[5][NTABS] = {
        { "Novita'", "Giochi", "Categorie", "Mie" }, { "New", "Games", "Categories", "Mine" },
        { "Nuevas", "Juegos", "Categorias", "Mias" }, { "Neuf", "Jeux", "Categories", "Mes apps" },
        { "Neu", "Spiele", "Kategorien", "Meine" } };
    const bool incat = s_view == V_CAT;
    const unsigned short sc = incat ? CATS[s_cat].col : CH_COL[s_ch];
    d.fillRect(8, y + 3, 3, 16, sc);
    char t[48];
    snprintf(t, sizeof t, "%s  /  %s", ch_name(s_ch), incat ? CATS[s_cat].n[li] : TN[li][s_tab]);
    txt_fit(&fonts::FreeSansBold9pt7b, 16, y + 2, 160, t, FG);
    if (s_nvis) { snprintf(t, sizeof t, "%d/%d", s_sel + 1, s_nvis); txt(&fonts::Font2, 232, y + 3, t, sc, textdatum_t::top_right); }
    if (s_nvis > 1) {                                        // where the selection is in the list
        d.fillRoundRect(8, y + 26, 224, 4, 2, LINE);
        const int kw = 224 / s_nvis < 10 ? 10 : 224 / s_nvis;
        d.fillRoundRect(8 + (224 - kw) * s_sel / (s_nvis - 1), y + 26, kw, 4, 2, sc);
    }
    d.setFont(&fonts::Font0); d.setTextDatum(textdatum_t::top_left);
    snprintf(t, sizeof t, TR5("%d app nello store", "%d apps in the store", "%d apps en la tienda", "%d apps", "%d Apps im Store"), s_n);
    d.setTextColor(MUTED, BG); d.drawString(t, 8, y + 38);
    if (s_updates) {
        snprintf(t, sizeof t, TR5("%d da aggiornare (Mie, u)", "%d to update (Mine, u)", "%d por actualizar", "%d mises a jour", "%d Updates"), s_updates);
        d.setTextColor(C_YELLOW, BG); d.drawString(t, 8, y + 50);
    }
    if (s_cat_mtime) {
        snprintf(t, sizeof t, "%s %s", TR5("catalogo:", "catalog:", "catalogo:", "catalogue :", "Katalog:"), ago(s_cat_mtime));
        d.setTextColor(DIM, BG); d.drawString(t, 8, y + (s_updates ? 62 : 50));
    }
    lg::comp_keys(TR5("su/giu  INVIO pagina  TAB", "up/dn  ENTER page  TAB", "arr/abj  INTRO  TAB", "haut/bas  ENTREE  TAB", "auf/ab  ENTER  TAB"));
}

static void draw_compact(void);
static void on_draw(void)
{
    art_begin(s_view == V_CHOOSE ? s_ch_sel : s_ch);
    if (nucleo_app_two_screens()) draw_companion(); else draw_compact();
}

static void draw_compact(void)
{
    int top = nucleo_app_content_top(), h = nucleo_app_content_height();
    if (s_canvas_lent && !s_direct_full && nucleo_store_status() == NST_BUSY) {   // direct: only the card changes
        draw_progress(top, h);
        d.setFont(&fonts::Font0); d.setTextDatum(textdatum_t::top_left);
        return;
    }
    s_direct_full = false;
    d.fillRect(0, top, 240, h, BG);
    if (s_view == V_CHOOSE) {                         // the card itself says why native is unavailable
        draw_choose(top, h);
        d.setFont(&fonts::Font0); d.setTextDatum(textdatum_t::top_left);
        return;
    }
    if (s_view == V_QR) { draw_qr(top, h); d.setFont(&fonts::Font0); d.setTextDatum(textdatum_t::top_left); return; }
    if (s_view == V_APP || s_view == V_CONFIRM_REMOVE) draw_app(top, h);
    else if (s_view == V_CAT) draw_category(top, h);
    else draw_tabs_and_list(top, h);
    if (nucleo_store_status() == NST_BUSY) draw_progress(top, h);
    else if (s_view == V_CONFIRM_REMOVE)
        app_ui_confirm(TR5("Disinstallare?", "Uninstall?", "Desinstalar?", "Desinstaller ?", "Entfernen?"), M->app.name[lang_idx()], s_yes);
    else if (nucleo_store_status() == NST_FAILED && s_n) {
        // What failed, and how old the catalog on screen is.
        struct stat st;
        char ip[64]; snprintf(ip, sizeof ip, NUCLEO_SD_MOUNT "/apps/.store/%s/index.txt", CH_ID[s_ch]);
        const char *age = stat(ip, &st) == 0 ? ago((uint32_t)st.st_mtime) : "";
        d.fillRect(0, top + h - 27, 240, 27, BG);
        d.drawFastHLine(0, top + h - 27, 240, LINE);
        txt_fit(&fonts::Font2, 4, top + h - 26, 232, nucleo_store_error(), C_RED);
        char e[64];
        if (age[0]) snprintf(e, sizeof e, TR5("Ultimo catalogo: %s.  r = riprova", "Last catalog: %s.  r = retry",
                                              "Ultimo catalogo: %s.  r = reintentar", "Dernier catalogue : %s.  r", "Letzter Katalog: %s.  r = erneut"), age);
        else snprintf(e, sizeof e, "%s", TR5("r per riprovare", "r to retry", "r para reintentar", "r pour reessayer", "r = erneut"));
        txt_fit(&fonts::Font0, 4, top + h - 9, 232, e, MUTED);
    }
    d.setFont(&fonts::Font0); d.setTextDatum(textdatum_t::top_left);
}

// ── input ─────────────────────────────────────────────────────────────────────
// The store task runs on its own: watch it, and refresh the rows when it ends.
static bool poll(void)
{
    if (s_settle && esp_timer_get_time() - s_nav_us >= QUICK_US) {   // the keys stopped: what is on screen, in full
        s_settle = s_quick = false;
        s_lg_sel = -1;                                       // every visible panel row repaints (icons, not tiles)
        return true;
    }
    if (s_refresh_pending) { s_refresh_pending = false; start(NST_OP_REFRESH, nullptr); return true; }
    nst_status_t st = nucleo_store_status();
    if (st == NST_BUSY) {
        s_last_status = NST_BUSY;                        // so the DONE after it is always seen, even after a DONE
        static int64_t last;
        int64_t now = esp_timer_get_time();
        if (now - last < 150000) return false;
        last = now;
        return true;
    }
    if (st != s_last_status) {
        s_last_status = st;
        if (s_busy_seen && (st == NST_DONE || st == NST_FAILED)) {
            s_busy_seen = false;
            canvas_return();
            if (st == NST_DONE && nucleo_store_op() != NST_OP_REFRESH) nucleo_store_apps_sync();   // the launcher follows
            if (st == NST_DONE && nucleo_store_op() == NST_OP_REFRESH) s_fetched_us[s_ch] = esp_timer_get_time();
            if (s_qn && st == NST_DONE && s_qi < s_qn) {   // "update all": the next one
                start(NST_OP_INSTALL, M->queue[s_qi++]);
                return true;
            }
            s_qn = s_qi = 0;
            char keep[ST_ID_MAX + 1];
            snprintf(keep, sizeof keep, "%s", M->app.id);
            load();
            if (s_view == V_APP && keep[0] && !find_app(keep, &M->app)) s_view = V_LIST;
            set_hint();
        }
        return true;
    }
    return false;
}

// Open an installed app. A native app opens like any app of the system (the launcher loads it from the SD).
// A web app runs in a browser: its address, as a QR code and as text, for a phone or a PC on the same network.
// Without Wi-Fi there is no address to give: say so instead.
static void open_installed(void)
{
    if (!strcmp(M->app.kind, "native")) { nucleo_store_apps_sync(); nucleo_app_launch_id(M->app.id); return; }
    if (!strcmp(M->app.kind, "web") && nucleo_setup_ip() && nucleo_setup_ip()[0]) go(V_QR);
    else { s_note = TR5("Serve il Wi-Fi per aprirla", "Needs Wi-Fi to open", "Necesita Wi-Fi", "Il faut le Wi-Fi", "WLAN noetig"); nucleo_app_request_draw(); }
}

static void on_key(int key, char ch)
{
    if (nucleo_store_status() == NST_BUSY) {
        // A catalog refresh on the panel does not stop browsing: the lists stay live (selection, taps), actions wait.
        if (nucleo_store_op() != NST_OP_REFRESH || !nucleo_app_two_screens() || (s_view != V_LIST && s_view != V_CAT) ||
            (s_view == V_LIST && s_tab == TAB_CATS)) return;
        if (nucleo_touch_is_row(key, ch)) lg::row_tap(key, ch, s_lg_scroll, s_nvis, &s_sel);
        else if (key == NK_UP || key == NK_DOWN) { nav_step(); app_ui_list_key(key, ch, &s_sel, s_nvis, row_label, nullptr); }
        else return;
        nucleo_app_request_draw();
        return;
    }
    if (s_view == V_CHOOSE) {
        if (key == NK_CHAR && ch >= '1' && ch < '1' + NCH) { enter_channel(ch - '1'); return; }
        if (key == NK_UP || key == NK_DOWN) { s_ch_sel = (s_ch_sel + 1) % NCH; s_note = nullptr; }
        else if (key == NK_ENTER) { enter_channel(s_ch_sel); return; }
        nucleo_app_request_draw();
        return;
    }
    if (s_view == V_CONFIRM_REMOVE) {
        int r = app_ui_confirm_key(key, ch, &s_yes);
        if (r == 1) { s_view = V_APP; start(NST_OP_REMOVE, M->app.id); }
        else if (r == 0) s_view = V_APP;
        nucleo_app_request_draw();
        return;
    }
    if (s_view == V_QR) { go(V_APP); return; }
    if (s_view == V_APP) {
        s_note = nullptr;
        uint8_t stt = state_of(M->app);
        if (key == NK_UP && s_desc_off) { s_desc_off--; nucleo_app_request_draw(); return; }
        if (key == NK_DOWN && s_desc_off < 6) { s_desc_off++; nucleo_app_request_draw(); return; }
        if (key == NK_CHAR && (ch == 'q' || ch == 'Q') && stt == S_OK && !strcmp(M->app.kind, "web")
            && nucleo_setup_ip() && nucleo_setup_ip()[0]) { go(V_QR); return; }
        bool mine = installed(M->app.id, nullptr) != 0;
        if ((key == NK_LEFT || key == NK_RIGHT) && mine) { s_btn ^= 1; set_hint(); nucleo_app_request_draw(); return; }
        if (!mine) s_btn = 0;
        if ((key == NK_ENTER && s_btn == 1) || (key == NK_DEL && mine)) { s_yes = false; s_view = V_CONFIRM_REMOVE; }
        else if (key == NK_ENTER && (stt == S_NEW || stt == S_UPDATE)) start(NST_OP_INSTALL, M->app.id);
        else if (key == NK_ENTER && stt == S_OK) open_installed();
        nucleo_app_request_draw();
        return;
    }
    if (key == NK_CHAR && ch == ACT) {                    // the detail card's button on the panel: act on the selection
        if (!s_nvis) return;
        open_app();
        if (s_view != V_APP) return;
        const uint8_t stt = state_of(M->app);
        if (stt == S_NEW || stt == S_UPDATE) start(NST_OP_INSTALL, M->app.id);
        else if (stt == S_OK) open_installed();
        return;
    }
    if (nucleo_touch_is_row(key, ch)) {                   // a tapped list row / category tile on the panel
        if (s_view == V_LIST && s_tab == TAB_CATS) {      // a tile opens at once
            const int c = ch - NUCLEO_TOUCH_ROW;
            if (c < NCATS) { s_cat = s_cat_sel = c; s_sel = 0; go(V_CAT); }
            return;
        }
        if (lg::row_tap(key, ch, s_lg_scroll, s_nvis, &s_sel) == 2) open_app();
        else nucleo_app_request_draw();
        return;
    }
    if (key == NK_CHAR && (ch == 'r' || ch == 'R')) { start(NST_OP_REFRESH, nullptr); return; }
    if (key == NK_CHAR && (ch == 'u' || ch == 'U') && s_view == V_LIST && s_tab == TAB_MINE && s_updates) {
        s_qn = s_qi = 0;
        for (int i = 0; i < s_n && s_qn < 16; i++)
            if (M->rows[i].state == S_UPDATE) cpy(M->queue[s_qn++], sizeof M->queue[0], M->rows[i].id);
        if (s_qn) start(NST_OP_INSTALL, M->queue[s_qi++]);
        return;
    }
    if (s_view == V_LIST && s_tab == TAB_CATS) {
        if (key == NK_ENTER) { s_cat = s_cat_sel; s_sel = 0; go(V_CAT); return; }
        // The categories are a 2-column grid on both screens: LEFT / RIGHT step, UP / DOWN jump a row.
        if (key == NK_LEFT && s_cat_sel > 0) s_cat_sel--;
        else if (key == NK_RIGHT && s_cat_sel < NCATS - 1) s_cat_sel++;
        else if (key == NK_UP) s_cat_sel = s_cat_sel >= 2 ? s_cat_sel - 2 : s_cat_sel;
        else if (key == NK_DOWN) s_cat_sel = s_cat_sel + 2 < NCATS ? s_cat_sel + 2 : s_cat_sel;
        else app_ui_list_key(key, ch, &s_cat_sel, NCATS, cat_label, nullptr);
    } else if (key == NK_ENTER) { s_quick = s_settle = false; open_app(); }
    else { if (key == NK_UP || key == NK_DOWN) nav_step(); app_ui_list_key(key, ch, &s_sel, s_nvis, row_label, nullptr); }
    nucleo_app_request_draw();
}

static void on_tab(void)
{
    if (nucleo_store_status() == NST_BUSY || s_view == V_CHOOSE || s_view == V_APP || s_view == V_CONFIRM_REMOVE) return;
    s_tab = (s_tab + 1) % NTABS;
    s_sel = 0;
    go(V_LIST);
}

static bool on_back(int key)
{
    (void)key;
    if (nucleo_store_status() == NST_BUSY) return true;            // never leave mid-install
    if (s_view == V_CONFIRM_REMOVE || s_view == V_QR) { go(V_APP); return true; }
    if (s_view == V_APP) { go(s_app_from); return true; }
    if (s_view == V_CAT) { go(V_LIST); return true; }
    if (s_view == V_LIST) { s_note = nullptr; go(V_CHOOSE); return true; }   // the sections of a store -> the choice
    return false;
}

static void on_enter(void)
{
    // Always the choice first: native and web are two stores, never one mixed list.
    s_seen_glass.what = s_seen_panel.what = nullptr;
    s_view = V_CHOOSE; s_ch = s_ch_sel = native_ok() ? CH_NATIVE : CH_WEB;
    s_tab = TAB_NEW; s_sel = 0; s_cat = 0; s_cat_sel = 0; s_busy_seen = false; s_n = 0; s_nvis = 0; s_note = nullptr;
    s_last_status = nucleo_store_status();
    nucleo_app_set_tab_handler(on_tab);
    nucleo_app_set_back_handler(on_back);
    nucleo_app_set_poll_handler(poll);
    set_hint();
    nucleo_app_request_draw();
}

static void on_exit(void) { canvas_return(); art_close(); }

extern "C" void nucleo_register_store(void)
{
    static const nucleo_app_def_t app = {
        "store", "Store", "System", "Install apps from the signed NucleoOS store",
        'S', 0x4D1F, on_enter, on_key, nullptr, on_draw, on_exit, NX_NET_APP, APP_RAM, draw_large
    };
    nucleo_app_register(&app);
}
