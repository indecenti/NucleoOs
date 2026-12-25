// The shared canvas under memory pressure (npm run extdisp:test): the REAL nucleo_ui.cpp against a heap whose largest
// free block the test sets. A canvas that cannot fit is never asked of the allocator (each failure fires the device's
// OOM hook) nor logged at every retry, and it is back within half a second of the memory coming back.
#include <M5GFX.h>
#include <stdio.h>
#include <stdint.h>
#include "esp_log.h"

static size_t s_largest = 200000;
static int64_t s_now = 1000000;
static int s_oom, s_logs;                        // failed allocations, console lines
struct HeapCanvas : M5Canvas {
    using M5Canvas::M5Canvas;
    void *createSprite(int32_t w, int32_t h)
    {
        if ((size_t)w * h + 4 > s_largest) { s_oom++; return nullptr; }
        return M5Canvas::createSprite(w, h);
    }
};
#undef ESP_LOGW
#define ESP_LOGW(tag, ...) (s_logs++)
#define M5Canvas HeapCanvas
#include "../../firmware/components/nucleo_ui/nucleo_ui.cpp"
#undef M5Canvas

extern "C" {
int64_t esp_timer_get_time(void) { return s_now; }
size_t heap_caps_get_largest_free_block(unsigned) { return s_largest; }
nucleo_key_t nucleo_kbd_read(void) { nucleo_key_t k = {}; return k; }
void nucleo_kbd_init(void) {}
void vTaskDelay(TickType_t) {}
bool nucleo_extdisp_screen_size(int, int *, int *) { return false; }
bool nucleo_extdisp_screen_row(int, int, int, uint16_t *) { return false; }
}

static int s_fail;
#define CHECK(c, ...) do { if (!(c)) { s_fail++; printf("FAIL canvas: " __VA_ARGS__); printf("\n"); } } while (0)

static void run(int seconds)                     // the run loop asking for the canvas every 20 ms
{
    for (int i = 0; i < seconds * 50; i++) { s_now += 20000; nucleo_screen(); }
}

int main()
{
    CHECK(nucleo_screen() && nucleo_screen()->height() == 135, "a free heap gives the full canvas");

    nucleo_screen_release();
    s_largest = 23500; s_oom = s_logs = 0;       // what an ADV with Wi-Fi up measured
    run(30);
    CHECK(!nucleo_screen(), "no canvas in 23.5 KB");
    CHECK(s_oom == 0, "%d allocations that could not succeed in 30 s", s_oom);
    CHECK(s_logs == 1, "%d log lines for one shortage in 30 s", s_logs);
    run(180);
    CHECK(s_logs >= 3 && s_logs <= 5, "a long shortage is logged about once a minute (%d lines in 3.5 min)", s_logs);

    s_largest = 40000;                           // the memory is back
    int ms = 0;
    while (!nucleo_screen() && ms < 5000) { s_now += 20000; ms += 20; }
    CHECK(ms <= 500, "the canvas came back after %d ms", ms);

    nucleo_screen_release();
    s_largest = 23500; s_logs = 0;
    run(1);
    CHECK(s_logs == 1, "a new shortage is logged at once (%d lines)", s_logs);

    s_largest = 31744; s_oom = 0;                // the ADV at boot: fitted, without a failed try first
    CHECK(nucleo_screen_acquire() && nucleo_screen()->height() == 130, "31,744 B hold 130 rows");
    CHECK(s_oom == 0, "%d failed allocations before the fitted canvas", s_oom);

    nucleo_screen_release();
    s_largest = 32401;                           // two bytes short of the full height + the allocator's rounding
    CHECK(nucleo_screen_acquire() && nucleo_screen()->height() >= 119, "a block just short is fitted, not refused");

    printf(s_fail ? "canvas: %d failed\n" : "canvas: ok\n", s_fail);
    return s_fail ? 1 : 0;
}
