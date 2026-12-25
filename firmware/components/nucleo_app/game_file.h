// game_file.h — a game's small settings / records file, always replaced as a whole. Written aside, checked, then
// swapped in: with a full card or a power cut the old file is still there (a plain fopen "wb" empties it first).
#pragma once
#include <stdio.h>

inline bool game_file_save(const char *path, const void *data, size_t n)
{
    char tmp[72]; snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    bool ok = fwrite(data, 1, n, f) == n;
    ok = fclose(f) == 0 && ok;                       // the last bytes reach the card here
    if (!ok) { remove(tmp); return false; }
    remove(path);                                    // FATFS does not rename over a file
    return rename(tmp, path) == 0;
}
// Open for reading; a file left aside by a power cut between the two steps above is put in its place first.
inline FILE *game_file_open(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (f) return f;
    char tmp[72]; snprintf(tmp, sizeof tmp, "%s.tmp", path);
    return rename(tmp, path) == 0 ? fopen(path, "rb") : nullptr;
}
