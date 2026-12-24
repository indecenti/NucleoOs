// emu_file — a save that is replaced only by a complete one, shared by the cores.
//
// Everything a core keeps on the card is written to "<file>.tmp" and takes the old file's place only once it is whole
// and closed: a full card or a battery that dies in the middle leaves the previous save as it was. FATFS cannot rename
// over an existing file, so the swap is remove + rename; what a cut between the two leaves is the .tmp alone, complete,
// and the reader puts it in place (emu_file_recover) after checking it is one.
#pragma once
#include <stdbool.h>
#include <stdio.h>
#include <sys/stat.h>

static inline void emu_file_tmp(char *out, size_t n, const char *path) { snprintf(out, n, "%s.tmp", path); }

// `tmp` is complete: put it in `path`'s place. False = the swap failed; the .tmp is kept, it may be the only copy.
static inline bool emu_file_swap(const char *tmp, const char *path)
{
    remove(path);
    return rename(tmp, path) == 0;
}

// `path` is missing and its .tmp is there, `size` bytes long (0 = any size): a swap cut in half. Finish it.
static inline void emu_file_recover(const char *path, long size)
{
    struct stat sb;
    if (stat(path, &sb) == 0) return;
    char tmp[330];
    emu_file_tmp(tmp, sizeof tmp, path);
    if (stat(tmp, &sb) == 0 && (size == 0 || (long)sb.st_size == size)) rename(tmp, path);
}
