// ui-host (apps.mjs only): seed the signed-store catalog on the sandbox SD BEFORE app_store opens, so the app
// gallery shows a populated store, and give it a device address so the "open on phone" QR has a URL. Referenced
// ONLY by apps/store.txt (@host) — never by run.mjs, whose store goldens seed per-scene via scenes.cpp, so this
// file cannot change them. A scene that wants the empty state drops an sd/.noseed marker.
#include <stdio.h>
#include <string.h>
#include "nucleo_store.h"

extern nst_status_t g_host_store_status;
extern nst_op_t     g_host_store_op;
extern st_state_t   g_host_store_st;

extern "C" {
void ui_host_scene(int n)                  // host:1 = installing an app, host:2 = the same a few files later
{
    g_host_store_status = NST_BUSY; g_host_store_op = NST_OP_INSTALL;
    g_host_store_st.phase = ST_PH_FILES;
    g_host_store_st.pct = n == 1 ? 37 : 52; g_host_store_st.files_done = n == 1 ? 3 : 5; g_host_store_st.files_total = 9;
    snprintf(g_host_store_st.cur, sizeof g_host_store_st.cur, "%s", n == 1 ? "www/index.html.gz" : "www/app.js");
}
void host_store_seed(bool with_catalog);   // in store_stubs.cpp

const char *nucleo_setup_ip(void) { return "192.168.1.42"; }   // fictional: never a real device address

__attribute__((constructor)) static void apps_store_seed(void)
{
    FILE *f = fopen("sd/.noseed", "rb");
    if (f) { fclose(f); return; }     // the "empty" scene: no catalog, show the first-run message
    host_store_seed(true);
}
}
