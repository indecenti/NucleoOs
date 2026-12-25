// QR Code ("Codice QR") — generate a big, high-contrast, easily-scannable QR on the Cardputer.
//
// Inspired by Bruce's QR menu, evolved for real use:
//  - encoder is M5GFX's built-in MIT QR (Richard Moore) — already linked, zero vendoring;
//  - the QR is auto-sized to the LARGEST square the panel allows (full content height), drawn on a
//    full-white panel with a guaranteed quiet zone (margin=true) so a phone locks on instantly;
//  - backlight is pushed to 100% while shown — a bright screen is far easier for a camera to read;
//  - four smart sources instead of plain text: PAIR this device (open the web OS), share WI-FI,
//    free TEXT/URL typed live, and SAVED — the cross-surface library written by the web "Codice QR"
//    app (/data/QR/qrcodes.json): one engine, two bodies. The footer says what you're scanning.
#include "nucleo_app.h"
#include "app_gfx.h"
#include <M5GFX.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "launcher_theme.h"
#include "nucleo_board.h"   // NUCLEO_SD_MOUNT
#include "cJSON.h"          // read the web-created QR library off the SD
#include "nucleo_i18n.h"    // TR(it,en): captions follow the system language
#include "app_large.h"      // two screens: the code big on the panel, the Cardputer the companion
#include "nucleo_touch.h"

// Network/auth getters (resolved at final link; same extern hatch nucleo_app.cpp uses).
extern "C" const char *nucleo_setup_ip(void);
extern "C" const char *nucleo_setup_mode(void);
extern "C" const char *nucleo_setup_ssid(void);
extern "C" const char *nucleo_auth_pin(void);

enum { SRC_PAIR = 0, SRC_WIFI, SRC_TEXT, SRC_SAVED, N_SRC };

static int  s_src = SRC_PAIR;
static char s_text[160];          // free text (SRC_TEXT) / typed password (SRC_WIFI)
static int  s_len = 0;
static char s_payload[256];       // what actually gets encoded
static int  s_prev_bright = 100;
static char s_cap[128];          // what the code is (the hint bar, the panel's caption, the companion)

// SAVED: the library the web app writes to SD (read-only here; we re-encode each string on-device).
#define QR_SAVED_MAX  24
#define QR_SAVED_PATH NUCLEO_SD_MOUNT "/data/QR/qrcodes.json"
// Saved-QR scratch (~7 KB): allocated on app enter, freed on exit — never resident at boot
// (the QR app is rarely open). Heap-on-enter is the OS rule: no RAM for features not in use.
static char (*s_sv_label)[40]  = nullptr;
static char (*s_sv_data)[256]  = nullptr;
static int  s_sv_n = 0, s_sv_sel = 0;

static const char *keys(void);
static bool editing(void) { return s_src == SRC_TEXT || s_src == SRC_WIFI; }

static void load_saved(void)
{
    s_sv_n = 0; s_sv_sel = 0;
    if (!s_sv_data || !s_sv_label) return;   // scratch not allocated (alloc failed / app not entered)
    FILE *f = fopen(QR_SAVED_PATH, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    if (n <= 0 || n > 16384) { fclose(f); return; }
    char *buf = (char *)malloc(n + 1);
    if (!buf) { fclose(f); return; }
    size_t got = fread(buf, 1, n, f); buf[got] = 0; fclose(f);
    cJSON *root = cJSON_Parse(buf); free(buf);
    if (!root) return;
    cJSON *items = cJSON_GetObjectItem(root, "items"), *it;
    cJSON_ArrayForEach(it, items) {
        if (s_sv_n >= QR_SAVED_MAX) break;
        cJSON *data = cJSON_GetObjectItem(it, "data"), *label = cJSON_GetObjectItem(it, "label");
        if (!cJSON_IsString(data) || !data->valuestring[0]) continue;
        snprintf(s_sv_data[s_sv_n], sizeof s_sv_data[0], "%s", data->valuestring);
        snprintf(s_sv_label[s_sv_n], sizeof s_sv_label[0], "%s",
                 (cJSON_IsString(label) && label->valuestring[0]) ? label->valuestring : data->valuestring);
        s_sv_n++;
    }
    cJSON_Delete(root);
}

// Build the encoded string + the footer caption for the current source.
static void rebuild(void)
{
    char *cap = s_cap;
    const char *ip   = nucleo_setup_ip();
    bool sta = !strcmp(nucleo_setup_mode(), "sta") && ip[0];

    if (s_src == SRC_PAIR) {
        snprintf(s_payload, sizeof s_payload, "http://%s", sta ? ip : "192.168.4.1");
        snprintf(cap, sizeof s_cap, TR("Apri %s  PIN %s", "Open %s  PIN %s"), sta ? ip : "192.168.4.1", nucleo_auth_pin());
    } else if (s_src == SRC_WIFI) {
        const char *ssid = nucleo_setup_ssid();
        snprintf(s_payload, sizeof s_payload, "WIFI:T:WPA;S:%s;P:%s;;", ssid[0] ? ssid : "?", s_text);
        snprintf(cap, sizeof s_cap, "Wi-Fi %s  pass: %s_", ssid[0] ? ssid : "?", s_text);
    } else if (s_src == SRC_SAVED) {
        if (s_sv_n == 0) { s_payload[0] = 0; snprintf(cap, sizeof s_cap, "%s", TR("Salvati: nessun QR dal web OS", "Saved: no QR from the web OS")); }
        else {
            if (s_sv_sel >= s_sv_n) s_sv_sel = 0;
            snprintf(s_payload, sizeof s_payload, "%s", s_sv_data[s_sv_sel]);
            snprintf(cap, sizeof s_cap, TR("Salvati %d/%d: %s", "Saved %d/%d: %s"), s_sv_sel + 1, s_sv_n, s_sv_label[s_sv_sel]);
        }
    } else {
        snprintf(s_payload, sizeof s_payload, "%s", s_text);
        snprintf(cap, sizeof s_cap, TR("Testo: %s_", "Text: %s_"), s_text);
    }
    nucleo_app_set_hint(keys());
    nucleo_app_request_draw();
}

static const char *src_name(int i)
{
    switch (i) {
        case SRC_PAIR: return TR("Abbina", "Pair");
        case SRC_WIFI: return "Wi-Fi";
        case SRC_TEXT: return TR("Testo", "Text");
        default:       return TR("Salvati", "Saved");
    }
}

// What to do when there is no code yet.
static const char *empty_1(void) { return s_src == SRC_SAVED ? TR5("Nessun QR salvato", "No saved QR", "Sin QR guardados", "Aucun QR", "Kein QR") : TR5("Scrivi un testo", "Type some text", "Escribe un texto", "Tape un texte", "Text eingeben"); }
static const char *empty_2(void) { return s_src == SRC_SAVED ? TR5("Creali nell'app web Codice QR", "Make them in the web app QR Code", "Crealos en la app web QR", "Cree-les dans l'app web QR", "In der Web-App QR anlegen") : TR5("o un indirizzo web: diventa un QR", "or a web address: it becomes a QR", "o una direccion web: sera un QR", "ou une adresse web : il devient un QR", "oder eine Webadresse: wird zum QR"); }
// The keys (<= 39 characters): the hint bar and the companion's key line.
static const char *keys(void)
{
    if (editing()) return TR5("</> fonte   scrivi   canc   esc esci", "</> source   type   del   esc back", "</> fuente   escribe   supr   esc sale", "</> source   tape   suppr   esc sort", "</> Quelle   tippen   entf   esc zur.");
    if (s_src == SRC_SAVED) return TR5("</> fonte   su/giu altro   esc esci", "</> source   up/dn next   esc back", "</> fuente   ar/ab otro   esc sale", "</> source   h/b autre   esc sort", "</> Quelle   auf/ab naechster   esc");
    return TR5("</> fonte   inquadra col telefono", "</> source   scan it with a phone", "</> fuente   escanea con el movil", "</> source   scanne au telephone", "</> Quelle   mit Handy scannen");
}

// The panel: the code as big as the panel allows on white (its caption under it), and beside it the
// four sources as cards (tap = show that one). Tapping a saved code shows the next one; the top card leaves.
// The library's own margin costs 8 modules of the square; the white around it is the quiet zone here (>= 2.5
// modules), so every module comes out a step bigger and the phone locks from farther away.
static void draw_large(void)
{
    nucleo_touch_clear();
    d.fillRect(0, 0, 240, 240, 0xFFFF);
    d.setTextColor(0x0000, 0xFFFF);
    if (s_payload[0]) d.qrcode(s_payload, 22, 10, 196, 1, false);
    else {
        lg::font(2); lg::wrap(empty_1(), 16, 70, 212, 26, 2);
        lg::font(1); d.setTextColor(0x4208, 0xFFFF); lg::wrap(empty_2(), 16, 128, 212, 20, 3);
        d.setTextColor(0x0000, 0xFFFF);
    }
    char t[64]; lg::font(0); lg::fit(t, sizeof t, s_cap, 228);
    d.drawCentreString(t, 120, 218, &fonts::Font2);
    if (s_src == SRC_SAVED) lg::field(0, 0, 240, 212);
    d.fillRect(240, 0, 80, 240, BG);
    lg::button(244, 4, 72, 34, "<", lg::card(), FG, NK_BACK, 0);
    for (int i = 0; i < N_SRC; i++)
        lg::button(244, 44 + i * 49, 72, 45, src_name(i), i == s_src ? C_GREEN : lg::card(), i == s_src ? INK : FG,
                   NK_CHAR, (char)(NUCLEO_TOUCH_ROW + i));
    nucleo_touch_commit();
}

// The Cardputer while the code is on the panel: which source, what the code says (and the text you type).
static void draw_companion(void)
{
    d.fillRect(0, 0, W, nucleo_app_content_height(), BG);
    int y = lg::comp_head(TR("CODICE QR", "QR CODE"), C_GREEN);
    lg::message(0, y, W, 90, src_name(s_src), s_cap, C_GREEN);
    lg::comp_keys(keys());
}

// s in lines of maxw px, broken at a space or, where there is none (an address), anywhere; a double space always breaks; when it has more than
// maxl lines the last ones show, so what you type stays in view.
static void lines(const char *s, int x, int y, int maxw, int lh, int maxl)
{
    const char *from[24]; int len[24], n = 0; char b[48];
    while (*s && n < 24) {
        int k = 0;
        while (s[k] && k < (int)sizeof b - 1 && !(s[k] == ' ' && s[k + 1] == ' ')) {
            memcpy(b, s, k + 1); b[k + 1] = 0;
            if (d.textWidth(b) > maxw) break;
            k++;
        }
        if (s[k] && s[k] != ' ') { int j = k; while (j > 0 && s[j] != ' ') j--; if (j) k = j; }   // a space before the edge: break there
        from[n] = s; len[n++] = k ? k : 1; s += k ? k : 1;
        while (*s == ' ') s++;
    }
    for (int i = n > maxl ? n - maxl : 0, r = 0; i < n; i++, r++) { snprintf(b, sizeof b, "%.*s", len[i], from[i]); d.drawString(b, x, y + r * lh); }
}

static void draw(void)
{
    if (nucleo_app_two_screens()) { draw_companion(); return; }
    int ch = nucleo_app_content_height();   // 121 -- the QR square's height budget
    d.fillRect(0, 0, W, ch, 0xFFFF);        // full-white panel (it is the quiet zone, see draw_large)
    d.setTextColor(0x0000, 0xFFFF);

    if (!s_payload[0]) {
        d.setTextSize(2); d.setCursor(16, 36); d.print(empty_1());
        d.setFont(&fonts::Font2); d.setTextSize(1); d.setTextColor(0x4208, 0xFFFF);
        d.setCursor(16, 62); d.print(empty_2()); d.setFont(&fonts::Font0);
        return;
    }
    d.qrcode(s_payload, 6, (ch - 108) / 2, 108, 1, false);
    // beside it: which code this is and what it says
    d.setFont(&fonts::FreeSansBold9pt7b); d.setTextSize(1); d.setTextDatum(top_left); d.drawString(src_name(s_src), 122, 8);
    d.setFont(&fonts::Font2); lines(s_cap, 122, 32, 112, 17, 5);
    d.setFont(&fonts::Font0);
}

static void set_src(int s)
{
    s_src = (s + N_SRC) % N_SRC;
    if (s_src == SRC_SAVED) load_saved();   // refresh from SD each time we land here
    rebuild();
}

static void on_key(int key, char ch)
{
    if (nucleo_touch_is_row(key, ch)) { set_src(ch - NUCLEO_TOUCH_ROW); return; }   // a source card on the panel
    if (nucleo_touch_is_field(key, ch)) key = NK_DOWN;                           // tap the saved code = the next one
    if (key == NK_RIGHT) { set_src(s_src + 1); return; }   // TAB never reaches on_key: it stays the Control Center
    if (s_src == SRC_SAVED) {
        if (key == NK_UP && s_sv_n)        { s_sv_sel = (s_sv_sel + s_sv_n - 1) % s_sv_n; rebuild(); }
        else if (key == NK_DOWN && s_sv_n) { s_sv_sel = (s_sv_sel + 1) % s_sv_n; rebuild(); }
        return;
    }
    if (editing()) {
        if (key == NK_DEL) { if (s_len > 0) s_text[--s_len] = 0; rebuild(); return; }
        if (ch >= ' ' && ch < 127 && s_len < (int)sizeof(s_text) - 1) { s_text[s_len++] = ch; s_text[s_len] = 0; rebuild(); return; }
    }
}

static bool on_back(int key)
{
    if (key == NK_LEFT) { set_src(s_src - 1); return true; }
    return false;   // Esc -> close
}

static void enter(void)
{
    nucleo_app_set_direct_draw(true);   // static screen: draw direct, free the 32 KB menu buffer
    s_src = SRC_PAIR; s_len = 0; s_text[0] = 0;
    s_prev_bright = nucleo_app_brightness();
    nucleo_app_set_brightness(100);             // bright screen = easy camera lock
    nucleo_app_set_keep_awake(true);           // a code waiting to be scanned never dims (the framework clears it on close)
    nucleo_app_set_back_handler(on_back);
    s_sv_label = (char (*)[40]) calloc(QR_SAVED_MAX, sizeof s_sv_label[0]);
    s_sv_data  = (char (*)[256])calloc(QR_SAVED_MAX, sizeof s_sv_data[0]);
    s_sv_n = 0; s_sv_sel = 0;
    rebuild();
}

static void on_exit(void)
{
    nucleo_app_set_brightness(s_prev_bright);
    free(s_sv_label); s_sv_label = nullptr;
    free(s_sv_data);  s_sv_data  = nullptr;
    s_sv_n = 0;
}

extern "C" void nucleo_register_qr(void)
{
    static const nucleo_app_def_t app = {
        "qr", "Codice QR", "Tools", "Genera un QR grande e inquadrabile",
        'Q', C_GREEN, enter, on_key, nullptr, draw, on_exit, 0, nullptr, draw_large
    };
    nucleo_app_register(&app);
}
