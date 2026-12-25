// Goniometro (digital angle finder) — Hardware section. Reads the BMI270 (Cardputer ADV) and shows the
// device's roll as a full-screen protractor dial + a plumb needle + big degrees. G (or SPACE) zeroes on
// a reference edge (relative corner measurement) and, pressed again, returns to absolute; F freezes a
// reading (R still forces absolute, for muscle memory). ADV-only
// (registered behind nucleo_ui_is_adv). The angle sign mirrors the IMU tilt mapping — flip ROLL_SIGN if
// a unit reads inverted after a flash. The level MATH is shared with the Livella (nucleo_imu_level).
// Built in, or (CONFIG_NUCLEO_STORE_GONIOMETER) only as the store's native module, built with NAP_MODULE.
#if __has_include("sdkconfig.h")       // the host harnesses compile this file without one
#include "sdkconfig.h"
#endif
#if !CONFIG_NUCLEO_STORE_GONIOMETER || defined(NAP_MODULE)
#include "nucleo_app.h"
#include "app_ui.h"
#include "launcher_theme.h"
#include "nucleo_i18n.h"       // TR(it,en): hint follows the system language
#include "nucleo_imu.h"
#include "nucleo_exclusive.h"
#include "esp_timer.h"
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "app_gfx.h"
#include "app_large.h"      // two screens: the protractor native on the panel, the Cardputer the companion
#include "nucleo_touch.h"

#define RAD2DEG   57.29578f
#define ROLL_SIGN (+1)
#define FLAT_MIN  8.0f          // below this tilt-from-flat the in-plane gravity is too small to trust

static float s_lx, s_ly, s_deg; // live in-plane gravity + tilt-from-flat
static float s_roll;            // smoothed displayed roll (deg)
static bool  s_seeded;
static bool  s_reliable;        // sticky "tilt big enough to trust" (hysteresis — see poll)
static float s_zero;            // zero reference (deg) for relative mode (0 in absolute mode)
static bool  s_rel;             // relative mode: readout = angle from the s_zero reference edge
static bool  s_frozen;          // reading locked
static float s_frozen_val;
static struct { int units; bool invert; } s_cfg = { 0, false };   // units: 0 = gradi, 1 = percento (pendenza)
static bool  s_settings;        // options overlay open (TAB)
static int   s_set_sel;

// ---- options (TAB) — rendered with the shared focused-list widget, like Files/Music ----
#define GSET_ROWS 3
static const char *gset_label(int i, void *)
{
    switch (i) {
        case 0: return TR5("Unita", "Units", "Unidades", "Unites", "Einheiten");
        case 1: return TR5("Inverti segno", "Flip sign", "Invertir sgn", "Inverser sgn", "Vorzeichen um");
        case 2: return TR5("Azzera calib.", "Reset zero", "Reaj. cero", "Reinit zero", "Null resets");
    }
    return "";
}
static const char *gset_right(int i, void *)
{
    switch (i) {
        case 0: return s_cfg.units == 1 ? "%" : TR5("gradi", "deg", "grad", "deg", "Grad");
        case 1: return s_cfg.invert ? TR5("si", "yes", "si", "oui", "ja") : "no";
        case 2: return TR5("INVIO", "ENTER", "INTRO", "ENTREE", "ENTER");
    }
    return "";
}
// An option row on the panel (lg::settings_list): the Settings look.
static void lg_gset_row(int i, lg::Setting *s, void *)
{
    static const unsigned char K[GSET_ROWS] = { lg::ROW_CYCLE, lg::ROW_TOGGLE, lg::ROW_NAV };
    s->label = gset_label(i, nullptr); s->value = gset_right(i, nullptr); s->kind = K[i]; s->on = s_cfg.invert;
}
static void gset_change(void)
{
    if (s_set_sel == 0)      s_cfg.units = (s_cfg.units + 1) % 2;
    else if (s_set_sel == 1) s_cfg.invert = !s_cfg.invert;
    else if (s_set_sel == 2) { s_zero = 0.f; s_rel = false; }   // azzera calibrazione
    nucleo_app_request_draw();
}
static void g_tab(void) { s_settings = !s_settings; s_set_sel = 0; nucleo_app_request_draw(); }
static bool g_back(int key)
{
    if (s_settings) {
        if (key == NK_LEFT) { gset_change(); return true; }   // LEFT also flips a toggle
        s_settings = false; nucleo_app_request_draw(); return true;   // BACK closes options (not the app)
    }
    return false;
}

static float wrap180(float a) { while (a > 180.f) a -= 360.f; while (a < -180.f) a += 360.f; return a; }
static unsigned short scl_dim(unsigned short c);   // fwd decl (defined below)

// Update the displayed roll HERE (at the IMU rate) and gate the redraw to a visible change. Doing the
// EMA in poll (not draw) lets the gate compare what the user will actually see; a raw-delta test repainted
// the buffered frame ~50x/s and the needle/number shimmered (ANTI-FLICKER: only blit on a pixel/digit move).
static int s_qa = INT32_MIN, s_qx = INT32_MIN, s_qy = INT32_MIN, s_qf = -1;
static int64_t s_frame_us;                            // repaint cadence cap (app_ui_frame_due)
static bool poll(void)
{
    if (s_frozen || s_settings) return false;             // locked reading / options list: nothing live
    nucleo_imu_level(&s_lx, &s_ly, &s_deg);
    bool present = nucleo_imu_present();
    // Sticky "reliable" with hysteresis: near flat the in-plane gravity is too small to trust, but a bare
    // threshold chatters and flips the WHOLE readout (number<->"--", needle colour, caption) on/off — the
    // most visible flicker. Engage above FLAT_MIN, drop only 2 deg below it.
    s_reliable = present && (s_reliable ? s_deg > FLAT_MIN - 2.0f : s_deg > FLAT_MIN);
    float rollNow = atan2f(s_lx, s_ly) * RAD2DEG * ROLL_SIGN;
    if (!s_seeded) { s_roll = rollNow; s_seeded = true; }
    else if (s_reliable) s_roll = wrap180(s_roll + wrap180(rollNow - s_roll) * 0.20f);   // slower EMA: 0.5 tracked the sensor noise and the 0.1 deg digit never settled

    float shown = wrap180(s_roll - s_zero);
    if (s_cfg.invert) shown = -shown;
    // Schmitt-triggered quantizers (app_ui_step): plain rounding chattered between two steps on hand
    // tremor, so the frame recomposited ~50x/s and the needle + digits shimmered on the panel.
    float m = sqrtf(s_lx * s_lx + s_ly * s_ly);
    int qa = app_ui_step(s_qa, shown * 10.0f);                        // 0.1 deg — the readout's resolution
    int qx = app_ui_step(s_qx, m > 0.01f ? s_lx / m * 60.0f : 0.f);   // needle tip to ~1 px on the dial rim
    int qy = app_ui_step(s_qy, m > 0.01f ? s_ly / m * 60.0f : 0.f);
    int qf = s_reliable ? 1 : 0;
    if (qa == s_qa && qx == s_qx && qy == s_qy && qf == s_qf) return false;
    // Something visible moved — but cap the cadence. The values are NOT committed when the frame is
    // skipped, so the next due frame still shows the newest reading.
    if (!app_ui_frame_due(&s_frame_us, 20)) return false;
    s_qa = qa; s_qx = qx; s_qy = qy; s_qf = qf;
    return true;
}

// One tick on the dial at angle `a` (deg, 0 at screen-bottom, CW), length `len` inward from the rim.
static void tick(int cx, int cy, int R, float a, int len, unsigned short col)
{
    float rad = (a + 90.0f) * 0.0174533f;            // 0deg -> bottom (+90 rotates screen-right to bottom)
    float ca = cosf(rad), sa = sinf(rad);
    d.drawLine(cx + (int)(ca * (R - len)), cy + (int)(sa * (R - len)),
               cx + (int)(ca * (R - 1)),   cy + (int)(sa * (R - 1)), col);
}

// The committed display state (see draw): reliable reading, the angle shown, on a round angle.
static bool  s_ok, s_round;
static float s_shown;
static void gstate(void)
{
    // Render STRICTLY from the display state poll() committed (s_qa/s_qx/s_qy/s_qf). The old code
    // recomputed everything from the raw floats at draw time, so even a 0.1-deg commit repainted the
    // needle and re-evaluated every colour boundary (onRound, reliable) against UNquantized noise —
    // the green<->blue title and green<->yellow needle flipping per frame IS the strobe the user saw.
    // A pure function of committed state can only change when the committed state does.
    s_ok = (s_qf == 1) && nucleo_imu_present();
    s_shown = s_frozen ? s_frozen_val
                       : (s_qa == INT32_MIN ? 0.f : (float)s_qa / 10.0f);   // qa already has zero+invert applied
    float a = fabsf(s_shown);
    s_round = s_ok && (a < 0.4f || fabsf(a - 90.f) < 0.4f || fabsf(a - 45.f) < 0.4f || fabsf(a - 180.f) < 0.4f);
}
static const char *g_title(void) { return TR5("Goniometro", "Protractor", "Transportador", "Rapporteur", "Winkelmesser"); }
// The title's right text and accent (header on both screens).
static const char *g_right(unsigned short *acc)
{
    bool present = nucleo_imu_present();
    *acc = !present ? C_YELLOW : s_frozen ? C_GREEN : (s_round ? C_GREEN : C_BLUE);
    return !present ? "NO IMU" : s_frozen ? TR5("BLOCCATO", "LOCKED", "BLOQUEADO", "VERROU", "GESPERRT") : (s_rel ? "REL" : "LIVE");
}

// The protractor dial centred on (cx, cy), radius R: ticks, the zero pip, the plumb needle.
static void dial(int cx, int cy, int R)
{
    // dial: rim + graduated ticks (major at 0/90/180/270, medium every 30, minor every 10)
    d.drawCircle(cx, cy, R, MUTED);
    d.drawCircle(cx, cy, R * 2 / 3, scl_dim(MUTED));
    for (int a = 0; a < 360; a += 10) {
        bool major = (a % 90 == 0), med = (a % 30 == 0);
        tick(cx, cy, R, (float)a, major ? 13 : med ? 9 : 5, major ? FG : DIM);
    }
    // zero marker on the rim (relative mode) — a green pip where the reference sits
    if (s_rel && !s_frozen) {
        float rad = (s_zero + 90.0f) * 0.0174533f;
        d.fillCircle(cx + (int)(cosf(rad) * R), cy + (int)(sinf(rad) * R), 3, C_GREEN);
    }

    // plumb needle: points to gravity-down (lx,ly) in screen coords (+y = down). Tapered pointer + a
    // counter-tail + a bob at the tip, so it reads as a real plumb hanging to the low side.
    unsigned short ncol = s_ok ? (s_round ? C_GREEN : C_YELLOW) : C_GREY;
    float ux = 0.f, uy = 1.f;                                 // committed needle direction (~1 px on the rim)
    if (s_qx != INT32_MIN) {
        float qm = sqrtf((float)s_qx * (float)s_qx + (float)s_qy * (float)s_qy);
        if (qm > 0.5f) { ux = (float)s_qx / qm; uy = (float)s_qy / qm; }
    }
    float px = -uy, py = ux;                                  // perpendicular (needle width)
    int tipx = cx + (int)(ux * (R - 6)), tipy = cy + (int)(uy * (R - 6));
    int bx1 = cx + (int)(px * 5),  by1 = cy + (int)(py * 5);
    int bx2 = cx - (int)(px * 5),  by2 = cy - (int)(py * 5);
    d.fillTriangle(tipx, tipy, bx1, by1, bx2, by2, ncol);    // pointer
    d.fillTriangle(cx - (int)(ux * R * 0.32f) + (int)(px * 3), cy - (int)(uy * R * 0.32f) + (int)(py * 3),
                   cx - (int)(ux * R * 0.32f) - (int)(px * 3), cy - (int)(uy * R * 0.32f) - (int)(py * 3),
                   cx, cy, scl_dim(ncol));                    // counter-tail (dim)
    d.fillCircle(tipx, tipy, 4, ncol);                       // plumb bob
    d.fillCircle(cx, cy, 3, FG);                             // hub
}

// The BIG angle readout at nx, centred on cy, auto-fit to the screen width vw; k = caption text size.
// Unit: degrees or slope %. Absolute reads 0..180 (an angle finder). Relative keeps the SIGN: which way you
// turned from the reference edge is the point of zeroing (and what "Flip sign" acts on).
static void readout(int nx, int cy, int vw, int k)
{
    char ds[16];
    float val = fabsf(s_shown);
    if (s_cfg.units == 1) {                                             // slope % — tan explodes toward 90 deg
        val = (val > 84.0f) ? 999.9f : tanf(val / RAD2DEG) * 100.0f;    // cap at an honest gauge ceiling
        if (val > 999.9f) val = 999.9f;                                 // (the old code printed "inf")
    }
    if (s_rel && s_shown < 0.f) val = -val;
    if (s_ok) snprintf(ds, sizeof(ds), s_rel && val != 0.f ? "%+.1f" : "%.1f", (double)val);
    else      snprintf(ds, sizeof(ds), "--");
    int ts = 4 + (k - 1), tw = (int)strlen(ds) * 6 * ts;
    while (ts > 2 && nx + tw + (s_cfg.units == 1 ? 6 * ts + 3 : 18) > vw) { ts--; tw = (int)strlen(ds) * 6 * ts; }   // + the % sign / degree ring
    d.setTextSize(ts);
    d.setTextColor(s_ok ? (s_round ? C_GREEN : FG) : DIM, BG);
    d.setCursor(nx, cy - 4 * ts); d.print(ds);
    if (s_ok && s_cfg.units == 1) { d.setCursor(nx + tw + 3, cy - 4 * ts); d.print("%"); }   // % sign
    else if (s_ok) d.drawCircle(nx + tw + 4 + ts, cy - 4 * ts + 3, ts, s_round ? C_GREEN : FG);   // degree mark
    const char *cap = !s_ok ? TR5("inclina device", "tilt the device", "inclina equipo", "inclinez-le", "Geraet neigen")   // <= 15 chars: 90 px
                  : s_frozen ? TR5("bloccato", "locked", "bloqueado", "verrouille", "gesperrt")
                             : (s_rel ? TR5("relativo", "relative", "relativo", "relatif", "relativ") : TR5("assoluto", "absolute", "absoluto", "absolu", "absolut"));
    if (nx + (int)strlen(cap) * 6 * k > vw) k = 1;                     // the caption fits the screen
    d.setTextSize(k); d.setTextColor(MUTED, BG);
    d.setCursor(nx, cy + 4 * ts + 5); d.print(cap);
}

static const char *g_hint(void)
{
    // <= 39 chars (the bar's width): the old 55-char hint cut "TAB options" off, so the menu looked missing
    return TR5("g zero/ass  f blocca  tab menu  esc", "g zero/abs  f lock  tab menu  esc", "g cero/abs  f fijar  tab menu  esc",
               "g zero/abs  f figer  tab menu  esc", "g Null/abs  f Halt  tab Menue  esc");
}

// The panel (lg::frame, 320x240): header (chevron = back, menu = options), the dial big on the left (tap it =
// zero here / back to absolute), the reading on the right (tap it = lock). Options: rows, tap again = change.
static int s_lsc;                                    // options list scroll on the panel
static void lg_paint(void *)
{
    d.fillRect(0, 0, 320, 240, BG);
    unsigned short acc;
    const char *rgt = g_right(&acc);
    int y0 = lg::header(g_title(), rgt, acc, NK_BACK, NK_TAB);
    d.setFont(&fonts::Font0);                          // the views size the classic font themselves
    if (s_settings)  // (no IMU: the header says so and the reading shows "--")
        lg::settings_list(8, y0 + 4, 304, 240 - y0 - 4, 34, GSET_ROWS, s_set_sel, &s_lsc, lg_gset_row, nullptr, acc);
    else {
        dial(92, 136, 86);
        readout(196, 136, 320, 2);
        lg::field(0, y0, 320, 240 - y0);
    }
}
static void draw_large(void)
{
    gstate();
    nucleo_touch_clear();
    lg::frame(lg_paint, nullptr, 0, 0, true);   // exact theme colours (RGB565 strips)
    nucleo_touch_commit();
}

static void draw(void)
{
    int top = nucleo_app_content_top(), h = nucleo_app_content_height();
    d.fillRect(0, top, W, h, BG);
    gstate();
    unsigned short acc;
    const char *rgt = g_right(&acc);
    if (nucleo_app_two_screens()) {                   // the companion: the reading, the mode, the keys
        int y = lg::comp_head(g_title(), acc);
        readout(16, y + 44, W, 1);
        lg::comp_keys(g_hint());
        return;
    }
    bool present = nucleo_imu_present();
    // "!D" = frame going STRAIGHT to the panel (no 32 KB back-buffer) — see app_level.cpp.
    char rb[16];
    if (!nucleo_app_is_buffered()) { snprintf(rb, sizeof rb, "%s !D", rgt); rgt = rb; }
    int y0 = app_ui_title(g_title(), acc, rgt);

    if (!present) {
        lg::message(0, y0, W, top + h - y0, TR5("Sensore IMU", "IMU sensor", "Sensor IMU", "Capteur IMU", "IMU-Sensor"),
                    TR5("non rilevato", "not detected", "no detectado", "non detecte", "nicht erkannt"), C_YELLOW);
        return;
    }
    if (s_settings) {                                  // TAB options — shared list (no overlap, consistent)
        app_ui_list(y0, top + h - y0, GSET_ROWS, s_set_sel, gset_label, gset_right, nullptr, nullptr);
        return;
    }

    int bottom = top + h;
    int cy = (y0 + bottom) / 2;                               // dial LEFT, big number RIGHT (use the landscape)
    int R = (bottom - y0) / 2 - 3;
    if (R > 60) R = 60;
    if (R < 22) R = 22;
    dial(74, cy, R);
    readout(150, cy, W, 1);
}

// dim a colour ~45% for the needle's counter-tail (local helper; fx3d::scl is for the 3D path).
static unsigned short scl_dim(unsigned short c)
{
    int r = ((c >> 11) & 31) * 45 / 100, g = ((c >> 5) & 63) * 45 / 100, b = (c & 31) * 45 / 100;
    return (unsigned short)((r << 11) | (g << 5) | b);
}

static void on_key(int key, char ch)
{
    int tx;
    if (s_settings) {
        switch (lg::row_tap(key, ch, s_lsc, GSET_ROWS, &s_set_sel)) {   // an option row on the panel
            case 1: nucleo_app_request_draw(); return;
            case 2: gset_change(); return;
        }
        if (key == NK_UP)        { s_set_sel = (s_set_sel + GSET_ROWS - 1) % GSET_ROWS; nucleo_app_request_draw(); }
        else if (key == NK_DOWN) { s_set_sel = (s_set_sel + 1) % GSET_ROWS; nucleo_app_request_draw(); }
        else if (key == NK_RIGHT || key == NK_ENTER) gset_change();
        return;
    }
    // G (central, so the press doesn't nudge the edge you're measuring) toggles zero-here <-> absolute;
    // SPACE does the same (old muscle memory) and R still forces absolute.
    if (lg::tap(key, ch, &tx, nullptr)) ch = tx >= 186 ? 'f' : 'g';    // the panel: tap the reading = lock, the dial = zero
    if (ch == 'g' || ch == 'G' || ch == ' ') {
        if (s_rel) { s_zero = 0.f; s_rel = false; } else { s_zero = s_roll; s_rel = true; }
        s_frozen = false; nucleo_app_request_draw();
    }
    else if (ch == 'r' || ch == 'R') { s_zero = 0.f; s_rel = false; s_frozen = false; nucleo_app_request_draw(); }
    else if (ch == 'f' || ch == 'F') {                                                          // freeze toggle
        s_frozen = !s_frozen;
        if (s_frozen) { s_frozen_val = wrap180(s_roll - s_zero); if (s_cfg.invert) s_frozen_val = -s_frozen_val; }
        nucleo_app_request_draw();
    }
}

static void enter(void)
{
    s_zero = 0.f; s_rel = false; s_frozen = false; s_seeded = false; s_settings = false;
    s_qa = s_qx = s_qy = INT32_MIN; s_qf = -1; s_frame_us = 0;   // force the first live frame after a (re)open
    nucleo_imu_level(&s_lx, &s_ly, &s_deg);
    s_reliable = nucleo_imu_present() && s_deg > FLAT_MIN;
    nucleo_app_set_hint(g_hint());
    nucleo_app_set_tab_handler(g_tab);
    nucleo_app_set_back_handler(g_back);
    nucleo_app_set_poll_handler(poll);
    nucleo_app_request_draw();
}

extern "C" void nucleo_register_goniometer(void)
{
    static const nucleo_app_def_t app = {
        "goniometer", "Goniometro", "Measure", "Misura angoli e pendenze (BMI270)",
        'A', C_BLUE, enter, on_key, nullptr, draw, nullptr,
        // SOLO BOOT (the gbemu-proven combo). Inline, the app depends on the 32 KB shared canvas —
        // one contiguous block the ADV's fragmented runtime heap often CANNOT rebuild once anything
        // (voice PTT, a web client, a decoder) has released it: the lazy re-acquire then fails
        // forever and the instrument drops to direct draw, where a continuously-repainting app
        // flickers no matter how well its redraws are gated. A fresh boot with the radio down is the
        // only state on this PSRAM-less chip where the buffered path is GUARANTEED. Esc reboots back;
        // the launcher return-cursor makes it seamless.
        NX_NET_APP | NX_SOLO | NX_WIFI, nullptr, draw_large
    };
    nucleo_app_register(&app);
}
#endif  // !CONFIG_NUCLEO_STORE_GONIOMETER || NAP_MODULE
