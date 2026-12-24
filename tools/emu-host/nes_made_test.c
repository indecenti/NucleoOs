/* nes_made_test — the NES core on cartridges made here, byte by byte: no ROM needed.
 *
 * Each cartridge is a few 6502 instructions that switch banks the way the mapper's documentation says and store what
 * they read in the battery RAM at $6000; nucleo_nes_save writes it out and the test reads the answer in the .sav.
 * What it holds: the battery save survives a power cut and a failed swap; MMC1's 8 KB CHR and 32 KB PRG modes and
 * MMC3's PRG registers select the banks the hardware selects; a cartridge whose header makes no sense is refused or
 * played, never a crash.
 *
 *   nes_made_test <work-dir>
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "nucleo_nes.h"
#include "save_model.h"
#ifdef _WIN32
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#else
#define MKDIR(p) mkdir(p, 0775)
#endif

const uint8_t *nucleo_rom_map(const char *p, uint32_t *s, void (*f)(uint32_t, uint32_t, void *), void *u)
{ (void)p; (void)f; (void)u; if (s) *s = 0; return NULL; }
void nucleo_rom_unmap(void) {}
void (*emu_rom_progress)(uint32_t, uint32_t, void *);
size_t nucleo_host_model_free(void)    { return 90000; }
size_t nucleo_host_model_largest(void) { return 32768; }
void *nucleo_hm_malloc(size_t n) { return malloc(n); }
void *nucleo_hm_calloc(size_t n, size_t m) { return calloc(n, m); }
void nucleo_hm_free(void *p) { free(p); }
esp_err_t nucleo_audio_pcm_open(int r, int c) { (void)r; (void)c; return ESP_OK; }
esp_err_t nucleo_audio_pcm_open_ex(int r, int c, int q) { (void)r; (void)c; (void)q; return ESP_OK; }
esp_err_t nucleo_audio_pcm_write(const int16_t *p, size_t n) { (void)p; (void)n; return ESP_OK; }
void nucleo_audio_pcm_close(void) {}
bool nucleo_cowork_run(void (*fn)(void *), void *arg) { fn(arg); return true; }
void nucleo_cowork_wait(void) {}
void nucleo_cowork_stop(void) {}
static void on_line(const uint16_t *px, int line, void *u) { (void)px; (void)line; (void)u; }

static int s_fail;
static void check(bool ok, const char *what) { printf("  %s  %s\n", ok ? "ok  " : "FAIL", what); if (!ok) s_fail++; }

/* ── a cartridge ─────────────────────────────────────────────────────────────────────────────────── */
static uint8_t s_rom[16 + 512 * 1024];
static uint8_t s_prog[512]; static int s_n;
static void op(int n, int a, int b, int c) { s_prog[s_n++] = (uint8_t)a; if (n > 1) s_prog[s_n++] = (uint8_t)b; if (n > 2) s_prog[s_n++] = (uint8_t)c; }
static void sta(int v, int addr) { op(2, 0xA9, v, 0); op(3, 0x8D, addr & 255, addr >> 8); }                /* LDA #v, STA addr */
static void copy(int from, int to) { op(3, 0xAD, from & 255, from >> 8); op(3, 0x8D, to & 255, to >> 8); }
static void mmc1(int reg, int v) { for (int i = 0; i < 5; i++) sta(v >> i & 1, reg); }
static void vram_peek(int addr, int to) { sta(addr >> 8, 0x2006); sta(addr & 255, 0x2006); copy(0x2007, to); copy(0x2007, to); }   /* the 2nd read is the byte */
static void spin(void) { s_prog[s_n] = 0x4C; int at = 0xE100 + s_n; s_prog[s_n + 1] = at & 255; s_prog[s_n + 2] = (uint8_t)(at >> 8); s_n += 3; }

/* Every 8 KB PRG bank starts with its number, every 1 KB CHR bank too; the program sits in all the odd 8 KB banks at
 * $E100, whichever of them is mapped there. */
static const char *make(const char *dir, const char *name, int mapper, int prg16, int chr8, int battery)
{
    static char path[600];
    memset(s_rom, 0, sizeof s_rom);
    memcpy(s_rom, "NES\x1A", 4);
    s_rom[4] = (uint8_t)prg16; s_rom[5] = (uint8_t)chr8;
    s_rom[6] = (uint8_t)((mapper & 15) << 4 | (battery ? 2 : 0) | 1); s_rom[7] = (uint8_t)(mapper & 0xF0);
    uint8_t *p = s_rom + 16;
    const int real16 = prg16 ? prg16 : 1;
    for (int b = 0; b < real16 * 2; b++, p += 8192) {
        p[0] = (uint8_t)b;
        if (b & 1) { memcpy(p + 0x100, s_prog, (size_t)s_n); p[0x1FFC] = 0x00; p[0x1FFD] = 0xE1; p[0x1FFA] = p[0x1FFE] = 0x00; p[0x1FFB] = p[0x1FFF] = 0xE1; }
    }
    for (int b = 0; b < chr8 * 8; b++, p += 1024) p[0] = (uint8_t)b;
    snprintf(path, sizeof path, "%s/%s.nes", dir, name);
    FILE *f = fopen(path, "wb");
    if (!f) { printf("cannot write %s\n", path); exit(2); }
    fwrite(s_rom, 1, (size_t)(p - s_rom), f);
    fclose(f);
    s_n = 0;
    char sav[700];
    save_file(sav, sizeof sav, path, ".sav"); remove(sav);
    save_file(sav, sizeof sav, path, ".sav.tmp"); remove(sav);
    return path;
}
static bool play(const char *rom, int frames)
{
    if (nucleo_nes_open(rom, on_line, NULL) != ESP_OK) return false;
    for (int i = 0; i < frames; i++) nucleo_nes_run_frame();
    nucleo_nes_save();
    nucleo_nes_close();
    return true;
}
static int sav_byte(const char *rom, int at)
{
    char p[700]; save_file(p, sizeof p, rom, ".sav");
    FILE *f = fopen(p, "rb");
    if (!f) return -1;
    fseek(f, at, SEEK_SET);
    int c = fgetc(f);
    fclose(f);
    return c;
}

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: nes_made_test <work-dir>\n"); return 2; }
    const char *dir = argv[1];
    setvbuf(stdout, NULL, _IONBF, 0);
    MKDIR(dir);
    char a[700], b[700];

    printf("battery save\n");
    op(3, 0xEE, 0x00, 0x60); spin();                                  /* INC $6000: one more every time it is switched on */
    const char *rom = make(dir, "battery", 1, 2, 0, 1);
    save_file(a, sizeof a, rom, ".sav"); save_file(b, sizeof b, rom, ".sav.tmp");
    play(rom, 3); play(rom, 3);
    check(sav_byte(rom, 0) == 2, "the battery RAM comes back at the next run");
    remove(b); rename(a, b);                                          /* the power went between the remove and the rename */
    play(rom, 3);
    check(sav_byte(rom, 0) == 3, "a power cut in the middle of the swap loses nothing");
    nucleo_hd_no_rename = 1; play(rom, 3); nucleo_hd_no_rename = 0;   /* the old file is gone, the new one kept its .tmp name */
    play(rom, 3);
    check(sav_byte(rom, 0) == 5, "a swap the card refuses loses nothing");
    nucleo_hd_left = 100; play(rom, 3); nucleo_hd_left = -1;
    check(sav_byte(rom, 0) == 5, "a full card keeps the previous save");

    printf("MMC1 (mapper 1)\n");
    mmc1(0x8000, 0x02);                                               /* control: 32 KB PRG, 8 KB CHR */
    mmc1(0xE000, 2);  copy(0x8000, 0x6000); copy(0xC000, 0x6001);     /* 32 KB from 16 KB bank 2 */
    mmc1(0xA000, 2);  vram_peek(0x0000, 0x6002); vram_peek(0x1000, 0x6003);   /* 8 KB from 4 KB bank 2 */
    mmc1(0x8000, 0x0E);                                               /* 16 KB at $8000, the last bank at $C000 */
    mmc1(0xE000, 10); copy(0x8000, 0x6004);                           /* bank 10 of 8: the address line is not there */
    spin();
    rom = make(dir, "mmc1", 1, 8, 4, 1);
    play(rom, 10);
    check(sav_byte(rom, 0) == 4 && sav_byte(rom, 1) == 6, "32 KB PRG mode: bank 2 is 16 KB banks 2 and 3");
    check(sav_byte(rom, 2) == 8 && sav_byte(rom, 3) == 12, "8 KB CHR mode: bank 2 is 4 KB banks 2 and 3");
    check(sav_byte(rom, 4) == 4, "a bank past the end of the PRG wraps");

    printf("MMC3 (mapper 4)\n");
    sta(6, 0x8000); sta(0x43, 0x8001); copy(0x8000, 0x6000);          /* R6 has six bits: $43 is bank 3 */
    sta(7, 0x8000); sta(0x15, 0x8001); copy(0xA000, 0x6001);          /* bank 21 of 16 */
    spin();
    rom = make(dir, "mmc3", 4, 8, 4, 1);
    play(rom, 10);
    check(sav_byte(rom, 0) == 3 && sav_byte(rom, 1) == 5, "a PRG bank past the end wraps");

    printf("headers that make no sense\n");
    sta(0x1E, 0x2001); sta(0, 0x8000); spin();                        /* rendering on, a bank switch */
    rom = make(dir, "uxrom-chr-rom", 2, 2, 1, 0);
    check(play(rom, 10), "UxROM with CHR ROM plays");
    sta(0x1E, 0x2001); sta(0, 0x8000); spin();
    rom = make(dir, "no-prg", 2, 0, 1, 0);
    check(!play(rom, 10), "a cartridge without PRG is refused");
    sta(0x1E, 0x2001); spin();
    rom = make(dir, "diskdude", 1, 2, 1, 0);
    { FILE *f = fopen(rom, "r+b"); fseek(f, 7, SEEK_SET); fwrite("DiskDude!", 1, 9, f); fclose(f); }
    int m = -1;
    check(nucleo_nes_probe(rom, &m) == ESP_OK && m == 1 && play(rom, 10), "an old dump signed \"DiskDude!\" plays");

    printf("%s\n", s_fail ? "nes-made: FAILED" : "nes-made: all passed");
    return s_fail ? 1 : 0;
}
