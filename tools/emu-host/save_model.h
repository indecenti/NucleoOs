/* save_model.h — the card that fills up or loses power while a core saves, for the emulators' host tests.
 *
 * heap_model.h (force-included into the core) routes the core's fwrite here: with nucleo_hd_left >= 0 only that many
 * more bytes fit, as on a full card. The two checks below are what "a save is replaced only by a complete one"
 * (nucleo_emu/include/emu_file.h) means: a save that fails leaves the old one loadable, and a swap cut between its
 * remove and its rename is finished by the next read.
 */
#pragma once
#include <stdio.h>
#include <string.h>

static long nucleo_hd_left = -1;                       /* bytes left on the card; -1 = plenty */
size_t nucleo_hd_fwrite(const void *p, size_t sz, size_t n, FILE *f)
{
    if (nucleo_hd_left >= 0) {
        if ((long)(sz * n) > nucleo_hd_left) return 0;
        nucleo_hd_left -= (long)(sz * n);
    }
    return fwrite(p, sz, n, f);
}
static int nucleo_hd_no_rename;                        /* 1 = the card refuses the swap's rename */
int nucleo_hd_rename(const char *from, const char *to) { return nucleo_hd_no_rename ? -1 : rename(from, to); }

/* Where the cores keep a game's saves: "<x>/data/Saves/<sys>/<name><ext>" for "<x>/data/ROMs/<sys>/<name>.<e>",
 * "<dir>/saves/<name><ext>" for a ROM anywhere else. */
static void save_file(char *out, size_t n, const char *rom, const char *ext)
{
    char r[600]; snprintf(r, sizeof r, "%s", rom);
    for (char *c = r; *c; c++) if (*c == '\\') *c = '/';
    char *file = strrchr(r, '/'); file = file ? file + 1 : r;
    char *dot = strrchr(file, '.'); if (dot) *dot = 0;
    char *roms = strstr(r, "/ROMs/");
    if (roms) snprintf(out, n, "%.*s/Saves/%s%s", (int)(roms - r), r, roms + 6, ext);
    else snprintf(out, n, "%.*ssaves/%s%s", (int)(file - r), r, file, ext);
}

/* Slot 0 already holds a good state. Returns 0 if it survives; leaves it in place. */
__attribute__((unused))
static int state_survives(const char *rom, esp_err_t (*save)(int), esp_err_t (*load)(int), bool (*exists)(int))
{
    char p[700], tmp[710];
    save_file(p, sizeof p, rom, ".st0");
    snprintf(tmp, sizeof tmp, "%s.tmp", p);
    nucleo_hd_left = 6000;                             /* the card fills up in the middle of the console */
    esp_err_t e = save(0);
    nucleo_hd_left = -1;
    if (e == ESP_OK) { printf("    FAIL: a state cut short by a full card was reported saved\n"); return 1; }
    if (!exists(0) || load(0) != ESP_OK) { printf("    FAIL: a full card while saving destroyed the slot's old state\n"); return 1; }
    remove(tmp);
    if (rename(p, tmp) != 0) { printf("    FAIL: no state file at %s\n", p); return 1; }
    if (!exists(0) || load(0) != ESP_OK) { printf("    FAIL: a power cut between remove and rename lost the state\n"); return 1; }
    printf("    state: the old one survives a full card and a cut swap\n");
    return 0;
}
