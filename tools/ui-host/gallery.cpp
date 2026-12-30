// ui-host app gallery: ONE native app (app_<id>.cpp, the real source) rendered on the PC in its three looks —
// compact (the Cardputer alone), companion (the Cardputer while the app owns the external panel) and large
// (on_draw_large on the 320x240 panel, with its touch targets). Built per app by apps.mjs: everything the app
// links that the host does not provide is an auto-generated "return 0" stub, so any app renders without
// hand-written stubs; an app that needs real data gets it from its scene file (tools/ui-host/apps/<id>.txt).
//   gallery_<id>.exe <outdir> <shot> <variant: compact|companion|large> <lang> [key tokens...]
// Key tokens: U D L R ENTER BACK TAB DEL SPACE | c:<ch> | t:<text> | row:<n> (a tapped list row) | tap:<x>,<y> (a field tap) | touch:<x>,<y> (the target under it) | view:<n> (n drag steps on a view-scroll list) |
//             tick:<n> (n on_tick calls, 200 ms each) | adv
#include <M5GFX.h>
#include "host_state.h"
#include "nucleo_app.h"
#include "nucleo_kbd.h"
#include "nucleo_touch.h"
#include "nucleo_i18n.h"
#include "nucleo_theme.h"
#include "app_large.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

extern M5GFX d;
void host_display_begin(void);
M5Canvas *nucleo_screen(void);
void nucleo_screen_release(void);
void nucleo_app_set_gfx(LovyanGFX *g);
bool nucleo_app_is_buffered(void);
void launcher_render_hint_bar(void);
extern "C" void GALLERY_REG(void);

// ---- the framework surface a native app sees (nucleo_app.cpp) -----------------------------------------------
static nucleo_app_def_t s_apps[8];
static int s_app_n;
static const nucleo_app_def_t *s_app;

M5Canvas *nucleo_screen_wide(int w);                    // nucleo_ui.cpp
// The biggest block asked of the allocator while s_big_on (linked with --wrap=malloc).
static bool s_big_on; static size_t s_big;
extern "C" void *__real_malloc(size_t n);
extern "C" void *__wrap_malloc(size_t n) { if (s_big_on && n > s_big) s_big = n; return __real_malloc(n); }
// The kit composes a frame in the shared canvas it already has: it needs no memory of its own. A sprite's
// setColorDepth() used to ask for a throwaway copy of every strip, up to 75 KB, and fire the device's OOM hook.
static void frame_check(const char *shot)
{
    nucleo_screen(); nucleo_screen_wide(d.width());      // the canvas itself may be made now
    for (int exact = 0; exact < 2; exact++) {
        auto none = [](void *) {};
        s_big = 0; s_big_on = true;
        const bool a = lg::frame(none, nullptr, 0, 0, exact), b = lg::frame_rect(none, nullptr, 40, 60, 200, 150, exact);
        s_big_on = false;
        if (a && b && s_big > 1024) printf("gallery-check: %s: composing a frame%s asks the heap for %u B\n", shot, exact ? " (exact)" : "", (unsigned)s_big);
    }
}
static void (*s_tab)(void);
static bool (*s_back)(int);
static bool (*s_poll)(void);
static unsigned s_gen = 1;
static bool s_fullscreen;
extern "C" void nucleo_app_register(const nucleo_app_def_t *a) { if (s_app_n < 8) s_apps[s_app_n++] = *a; }
extern "C" void nucleo_app_set_dynamic(const nucleo_app_def_t *, int) {}
extern "C" int  nucleo_app_dynamic_room(void) { return 0; }
extern "C" const char *nucleo_app_active_id(void) { return s_app ? s_app->id : nullptr; }
extern "C" void nucleo_app_set_tab_handler(void (*fn)(void)) { s_tab = fn; }
extern "C" void nucleo_app_set_back_handler(bool (*fn)(int)) { s_back = fn; }
extern "C" void nucleo_app_set_poll_handler(bool (*fn)(void)) { s_poll = fn; }
static bool (*s_typing)(void);
extern "C" void nucleo_app_set_typing_handler(bool (*fn)(void)) { s_typing = fn; }
extern "C" void nucleo_app_set_ptt_handler(void (*)(bool)) {}
extern "C" void nucleo_app_set_direct_draw(bool) {}
extern "C" void nucleo_app_set_fullscreen(bool on) { s_fullscreen = on; }
extern "C" void nucleo_app_set_keep_awake(bool) {}
extern "C" void nucleo_app_display_hold(bool) {}
extern "C" unsigned int nucleo_app_repaint_gen(void) { return s_gen; }
extern "C" bool nucleo_app_launch_id(const char *) { return false; }
extern "C" bool nucleo_app_launch_file(const char *) { return false; }
extern "C" const char *nucleo_app_take_open_file(void) { return nullptr; }
extern "C" void nucleo_app_exit(void) {}
extern "C" void nucleo_app_request_draw(void) {}
extern "C" void nucleo_app_force_repaint(void) {}
extern "C" void nucleo_app_release_buffers(void) {}
extern "C" bool nucleo_app_two_screens(void) { return g_host.two_screens; }
extern "C" int  nucleo_app_content_top(void) { return 0; }
extern "C" int  nucleo_app_content_height(void)
{
    if (g_host.large && !nucleo_app_is_buffered() && d.width() > 240) return d.height();
    return s_fullscreen ? 135 : 135 - 14;
}
extern "C" const char *nucleo_app_native_id(const char *id) { return id; }

// ---- touch targets: recorded, so the large shot gets an overlay of what a tap would hit ---------------------
struct TRect { int x, y, w, h, key; char ch; bool scroll; };
static TRect s_t[NUCLEO_TOUCH_MAX + NUCLEO_TOUCH_SCROLL_MAX], s_tc[NUCLEO_TOUCH_MAX + NUCLEO_TOUCH_SCROLL_MAX];
static int s_tn, s_tcn, s_tsn;
static int s_toverflow;
static int s_tap_x = -1, s_tap_y = -1;
extern "C" bool nucleo_touch_last(int *x, int *y) { if (s_tap_x < 0) return false; if (x) *x = s_tap_x; if (y) *y = s_tap_y; return true; }
extern "C" void nucleo_touch_clear(void) { s_tn = 0; s_tsn = 0; }
extern "C" void nucleo_touch_add(int x, int y, int w, int h, int key, char ch)
{
    int n = s_tn - s_tsn;
    if (n >= NUCLEO_TOUCH_MAX) { s_toverflow++; return; }
    s_t[s_tn++] = { x, y, w, h, key, ch, false };
}
extern "C" void nucleo_touch_add_scroll(int x, int y, int w, int h, int, int, char, int, char)
{
    if (s_tsn >= NUCLEO_TOUCH_SCROLL_MAX) { s_toverflow++; return; }
    s_t[s_tn++] = { x, y, w, h, 0, 0, true }; s_tsn++;
}
extern "C" void nucleo_touch_add_pad(int x, int y, int w, int h, int step) { nucleo_touch_add_scroll(x, y, w, h, step, 0, 0, 0, 0); }
extern "C" void nucleo_touch_add_slider(int x, int y, int w, int h) { nucleo_touch_add(x, y, w, h, NK_CHAR, NUCLEO_TOUCH_FIELD); }
extern "C" void nucleo_touch_commit(void) { memcpy(s_tc, s_t, sizeof s_t); s_tcn = s_tn; }

// ---- driving the app -----------------------------------------------------------------------------------------
static void tick(int n) { while (n-- > 0) { g_host.now_us += 200000; if (s_app && s_app->on_tick) s_app->on_tick(); if (s_poll) s_poll(); } }
static void key(int k, char ch = 0)
{
    g_host.now_us += 400000;
    if (s_typing && s_typing()) { nucleo_key_t nk = { k, ch }; nucleo_kbd_legend_typed(&nk); k = nk.key; }   // as the run loop does
    if ((k == NK_BACK || k == NK_LEFT) && s_back && s_back(k)) return;
    if (k == NK_TAB && s_tab) { s_tab(); return; }
    if (s_app && s_app->on_key) s_app->on_key(k, ch);
    tick(1);
}
extern "C" void ui_host_scene(int n);
static void token(const char *t)
{
    static const struct { const char *n; int k; char ch; } K[] = {
        { "U", NK_UP, ';' }, { "D", NK_DOWN, '.' }, { "L", NK_LEFT, ',' }, { "R", NK_RIGHT, '/' },
        { "ENTER", NK_ENTER, '\n' }, { "BACK", NK_BACK, 0 }, { "TAB", NK_TAB, '\t' }, { "DEL", NK_DEL, 8 },
        { "SPACE", NK_CHAR, ' ' },
    };
    for (auto &e : K) if (!strcmp(t, e.n)) { key(e.k, e.ch); return; }
    if (!strncmp(t, "c:", 2)) { key(NK_CHAR, t[2]); return; }
    if (!strncmp(t, "t:", 2)) { for (const char *s = t + 2; *s; s++) key(NK_CHAR, *s == '_' ? ' ' : *s); return; }
    if (!strncmp(t, "row:", 4)) { key(NK_CHAR, (char)(NUCLEO_TOUCH_ROW + atoi(t + 4))); return; }
    if (!strncmp(t, "tap:", 4)) {                       // a tap on a field at x,y (panel pixels): NUCLEO_TOUCH_FIELD
        if (sscanf(t + 4, "%d,%d", &s_tap_x, &s_tap_y) != 2) { fprintf(stderr, "bad tap token '%s'\n", t); exit(3); }
        key(NK_CHAR, NUCLEO_TOUCH_FIELD); return;
    }
    if (!strncmp(t, "touch:", 6)) {                     // a finger at x,y: whichever committed target is under it
        int x, y;
        if (sscanf(t + 6, "%d,%d", &x, &y) != 2) { fprintf(stderr, "bad touch token '%s'\n", t); exit(3); }
        if (!g_host.large || !s_app || !s_app->on_draw_large) return;   // no panel in this look: nothing to touch
        d.startWrite(); s_app->on_draw_large(); d.endWrite();   // the panel as the finger sees it: its targets
        for (int i = 0; i < s_tcn; i++) {
            const TRect &r = s_tc[i];
            if (r.scroll || x < r.x || y < r.y || x >= r.x + r.w || y >= r.y + r.h) continue;
            s_tap_x = x; s_tap_y = y; key(r.key, r.ch); return;
        }
        fprintf(stderr, "touch %d,%d: no target there\n", x, y); exit(3);
    }
    if (!strncmp(t, "view:", 5)) {                      // a drag on a view-scroll list: n steps (+ = content up)
        int n = atoi(t + 5);
        if (g_host.large && s_app && s_app->on_draw_large) { d.startWrite(); s_app->on_draw_large(); d.endWrite(); }   // what is dragged
        for (int i = 0; i < (n < 0 ? -n : n); i++) key(NK_CHAR, n < 0 ? NUCLEO_TOUCH_VIEW_BACK : NUCLEO_TOUCH_VIEW_FWD);
        return;
    }
    if (!strncmp(t, "tick:", 5)) { tick(atoi(t + 5)); return; }
    // An app's own scene: a view no key sequence can reach on the PC (a running game). Apps without one get the
    // generated stub, which does nothing.
    if (!strncmp(t, "host:", 5)) { ui_host_scene(atoi(t + 5)); tick(1); return; }
    fprintf(stderr, "unknown key token '%s'\n", t);
    exit(3);
}

static void dump(const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f) { fprintf(stderr, "cannot write %s\n", path); exit(2); }
    for (int y = 0; y < d.height(); y++)
        for (int x = 0; x < d.width(); x++) {
            uint16_t c = (uint16_t)d.readPixel(x, y);
            unsigned char px[3] = { (unsigned char)(((c >> 11) & 31) * 255 / 31), (unsigned char)(((c >> 5) & 63) * 255 / 63),
                                    (unsigned char)((c & 31) * 255 / 31) };
            fwrite(px, 1, 3, f);
        }
    fclose(f);
}

// ---- the companion's painter (lg::companion, what the run loop calls) --------------------------------------------
// The Cardputer's own glass while the app owns the panel. With no canvas (a fragmented heap) the frame must still get
// there, whole and equal to the canvas' one, and only what changed may be sent again.
static M5GFX *s_glass;
extern "C" bool nucleo_extdisp_draw_internal(void (*fn)(void *gfx)) { if (!s_glass) return false; fn((lgfx::LovyanGFX *)s_glass); return true; }
static const uint16_t STALE = 0xF81F;
static uint8_t s_ref[240 * 135];
static int q332(uint16_t c) { return ((c >> 13) << 5) | (((c >> 8) & 7) << 2) | ((c >> 3) & 3); }
// Off by more than one step of a channel: the kit lifts a dark tint for the 8-bit canvas (survive() in app_large.cpp) and
// the 16-bit strips show the tint itself, so a step apart is the same picture; a misplaced glyph or card is not.
static bool far332(int a, int b) { return abs((a >> 5) - (b >> 5)) > 1 || abs(((a >> 2) & 7) - ((b >> 2) & 7)) > 1 || abs((a & 3) - (b & 3)) > 1; }
static int glass_count(bool stale)                       // px still stale / px that differ from the canvas' frame
{
    int n = 0;
    for (int y = 0; y < 135; y++) for (int x = 0; x < 240; x++) {
        const uint16_t c = (uint16_t)s_glass->readPixel(x, y);
        n += stale ? c == STALE : far332(q332(c), s_ref[y * 240 + x]);
    }
    return n;
}
static void companion_check(const char *shot)
{
    static M5GFX glass;
    glass.setColorDepth(16); glass.createSprite(240, 135);
    s_glass = &glass;
    const int rows = g_host.canvas_rows;
    g_host.canvas_rows = 135;
    nucleo_screen_release();
    glass.fillScreen(STALE);
    lg::companion(s_app->on_draw, false, true);          // the reference: composed in the canvas
    for (int y = 0; y < 135; y++) for (int x = 0; x < 240; x++) s_ref[y * 240 + x] = (uint8_t)q332((uint16_t)glass.readPixel(x, y));
    static const size_t BLOCK[] = { 20000, 12000, 8000 };   // strips of 24, 16 and 8 rows
    g_host.canvas_ok = false;
    for (size_t b : BLOCK) {
        g_host.largest_block = b;
        glass.fillScreen(STALE);                         // what another screen left there
        lg::companion(s_app->on_draw, false, false);
        const int left = glass_count(true), off = glass_count(false);
        if (left > 240 || off > 240 * 135 / 50)          // antialiased edges round differently in 16 bits
            printf("gallery-check: %s: no canvas, %u B block: companion %d px stale, %d px differ from the canvas' frame\n", shot, (unsigned)b, left, off);
        glass.fillScreen(STALE);
        lg::companion(s_app->on_draw, false, false);
        if (glass_count(true) != 240 * 135) printf("gallery-check: %s: no canvas, %u B block: an unchanged companion was sent again\n", shot, (unsigned)b);
    }
    g_host.canvas_ok = true; g_host.largest_block = 0;   // the memory came back: the strips' frame is not the canvas' one
    glass.fillScreen(STALE);
    lg::companion(s_app->on_draw, false, false);
    if (glass_count(false)) printf("gallery-check: %s: companion stale after the canvas came back\n", shot);
    lg::companion([] { d.fillScreen(STALE); }, true, false);   // the app gives the canvas away for a while (a download)
    lg::companion(s_app->on_draw, false, false);         // ...and takes it back with the frame it had before
    if (glass_count(false)) printf("gallery-check: %s: companion stale after the app drew it directly\n", shot);
    if (!strcmp(s_app->id, "recorder")) {                // draws straight to the glass during an AI job: a spinner tick at a time
        lg::companion(s_app->on_draw, true, true);
        glass.fillScreen(STALE);
        lg::companion(s_app->on_draw, true, false);
        const int left = glass_count(true);
        if (left < 240 * 135 / 2) printf("gallery-check: %s: direct companion cleared and redrawn whole for a tick (%d px)\n", shot, 240 * 135 - left);
    }
    g_host.canvas_rows = rows;
    s_glass = nullptr;
}

// A download holds the canvas: both screens draw the Store's progress in place, ~7 times a second. A step may send only
// what moved, nothing when nothing did, and must leave what a whole repaint would.
static void progress_check(const char *shot, bool companion)
{
    static M5GFX glass;
    if (companion) { glass.setColorDepth(16); glass.createSprite(240, 135); s_glass = &glass; }
    M5GFX &g = companion ? glass : d;
    auto draw = [&](bool force) {
        if (force) s_gen++;
        if (companion) lg::companion(s_app->on_draw, true, force);
        else { d.startWrite(); s_app->on_draw_large(); d.endWrite(); }
    };
    static uint16_t want[320 * 240];
    const int W = g.width(), H = g.height();
    auto sent = [&] { int n = 0; for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) n += (uint16_t)g.readPixel(x, y) != STALE; return n; };
    ui_host_scene(2); draw(true);
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) want[y * W + x] = (uint16_t)g.readPixel(x, y);
    ui_host_scene(1); draw(true);
    ui_host_scene(2); draw(false);
    int off = 0;
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) off += (uint16_t)g.readPixel(x, y) != want[y * W + x];
    if (off) printf("gallery-check: %s: a progress step leaves %d px unlike a whole repaint\n", shot, off);
    g.fillScreen(STALE); draw(false);
    if (sent()) printf("gallery-check: %s: an unchanged progress was sent again (%d px)\n", shot, sent());
    ui_host_scene(1); draw(true);
    g.fillScreen(STALE); ui_host_scene(2); draw(false);
    if (sent() > W * H / 8 || !sent()) printf("gallery-check: %s: a progress step sent %d of %d px\n", shot, sent(), W * H);
    s_glass = nullptr;
}

int main(int argc, char **argv)
{
    _putenv("TZ=UTC0"); _tzset();
    if (argc < 5) { fprintf(stderr, "usage: gallery <outdir> <shot> <compact|companion|large> <lang> [keys...]\n"); return 2; }
    const char *out = argv[1], *shot = argv[2], *variant = argv[3];
    for (int i = 5; i < argc; i++) if (!strcmp(argv[i], "adv")) g_host.adv = true;
    // rows:<n> - the back-buffer fitted to n rows (the ADV's 240x130 canvas): what a fullscreen app draws below it is lost
    for (int i = 5; i < argc; i++) if (!strncmp(argv[i], "rows:", 5)) g_host.canvas_rows = atoi(argv[i] + 5);
    g_host.large = !strcmp(variant, "large");
    g_host.two_screens = strcmp(variant, "compact") != 0;
    host_display_begin();
    nucleo_theme_init();
    nucleo_theme_set("classic");
    nucleo_i18n_set_lang(argv[4]);
    GALLERY_REG();
    if (!s_app_n) { fprintf(stderr, "the app registered nothing\n"); return 2; }
    s_app = &s_apps[0];
    const char *want = getenv("GALLERY_APP");
    for (int i = 0; want && i < s_app_n; i++) if (s_apps[i].id && !strcmp(s_apps[i].id, want)) s_app = &s_apps[i];
    if (g_host.two_screens && !s_app->on_draw_large) printf("gallery-note: %s has no on_draw_large (mirrored)\n", s_app->id);

    if (s_app->ram) for (const nucleo_app_ram_t *r = s_app->ram; r->ptr; r++) *r->ptr = calloc(1, r->bytes);
    if (s_app->on_enter) s_app->on_enter();
    tick(2);
    for (int i = 5; i < argc; i++) if (strcmp(argv[i], "adv") && strncmp(argv[i], "rows:", 5)) token(argv[i]);
    tick(6);                                            // let toasts / eases settle
    s_gen++;

    char p[512];
    d.fillScreen(THEME_BG);
    if (g_host.large && s_app->on_draw_large) {
        nucleo_touch_clear();
        d.startWrite(); s_app->on_draw_large(); d.endWrite();
    } else if (getenv("GALLERY_DIRECT")) {             // a launcher state composes its own frames on the screen
        nucleo_touch_clear();
        if (s_app->on_draw) s_app->on_draw();
        nucleo_touch_commit();
    } else {
        M5Canvas *cv = nucleo_screen();
        nucleo_app_set_gfx(cv);
        cv->fillSprite(THEME_BG);
        nucleo_touch_clear();
        if (s_app->on_draw) s_app->on_draw();
        nucleo_touch_commit();
        nucleo_app_set_gfx(nullptr);
        if (g_host.two_screens) {                       // the companion: the whole canvas, no footer (compact_cb)
            d.fillRect(0, 0, 240, 135, 0xF81F);          // a stale frame: whatever compact_cb leaves stays magenta
            cv->pushSprite(0, 0);
            const int ch = cv->height();
            if (ch < 135) d.fillRect(0, ch, 240, 135 - ch, (uint16_t)cv->readPixel(0, ch - 1));
            int stale = 0;
            for (int y = ch; y < 135; y++) for (int x = 0; x < 240; x++) if ((uint16_t)d.readPixel(x, y) == 0xF81F) stale++;   // below the canvas
            if (stale) printf("gallery-check: %s: %d px of the Cardputer never repainted (companion)\n", shot, stale);
        }
        else {
            if (!s_fullscreen) d.setClipRect(0, 0, 240, 135 - 14);
            cv->pushSprite(0, 0);
            d.clearClipRect();
            if (!s_fullscreen) launcher_render_hint_bar();
        }
    }
    snprintf(p, sizeof p, "%s/%s.%s.rgb", out, shot, variant); dump(p);
    if (!strcmp(variant, "companion") && s_app->on_draw_large && !getenv("GALLERY_DIRECT")) companion_check(shot);
    if (g_host.large) {                                  // the same frame with every touch target outlined
        if (s_toverflow) printf("gallery-check: %s: %d touch targets past the %d-target table\n", shot, s_toverflow, NUCLEO_TOUCH_MAX);
        for (int i = 0; i < s_tcn; i++) {
            const TRect &r = s_tc[i];
            if (r.scroll) { d.drawRect(r.x + 1, r.y + 1, r.w - 2, r.h - 2, 0x07FF); continue; }
            d.drawRect(r.x, r.y, r.w, r.h, 0xF81F);
            d.fillRect(r.x, r.y, 3, 3, 0xF81F);
        }
        snprintf(p, sizeof p, "%s/%s.touch.rgb", out, shot); dump(p);
        printf("gallery-touch: %s %d targets\n", shot, s_tcn);
    }
    if (g_host.two_screens && !strcmp(shot, "store.installing")) progress_check(shot, !g_host.large);
    if (g_host.large && s_app->on_draw_large) frame_check(shot);
    return 0;
}
