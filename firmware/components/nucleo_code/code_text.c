// code_text.c: the model's text made readable on the device's ASCII fonts (code_md_plain, see code_rt.h). No engine
// here, so the ui-host gallery renders Code with the same text the device shows. Store-only, like the runtime.
#if defined(NAP_MODULE) || !defined(ESP_PLATFORM)
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
size_t code_md_plain(const char *in, char *out, size_t cap);

// One UTF-8 character at *pp made ASCII for the device's fonts, written at out[o]; returns the new o. Italian keeps
// its accents the way its keyboard types them ("e'", "perche'", "citta'"): "e" and "e'" are different words.
// Typography becomes its ASCII form (quotes, dashes, "...", "->", "-" for a bullet, "EUR"); anything else (emoji,
// symbols) is dropped whole.
static size_t fold_utf8(const char **pp, char *out, size_t o, size_t cap)
{
    const unsigned char *s = (const unsigned char *)*pp;
    const char *r = NULL; char one[3] = { 0, 0, 0 };
    size_t len = 1;
    if (s[0] == 0xC3 && s[1]) {
        const unsigned char c = s[1]; len = 2;
        static const char *grave = "AAAAAA" "ACEEEEIIII" "DNOOOOOxOUUUUYTs" "aaaaaa" "aceeeeiiii" "dnooooo/ouuuuyty";
        // c in 0x80..0xBF: the Latin-1 letters A-grave .. y-diaeresis in order
        const char base = grave[c - 0x80];
        const bool acc = c == 0x80 || c == 0x81 || c == 0x88 || c == 0x89 || c == 0x8C || c == 0x8D || c == 0x92 || c == 0x93 ||
                         c == 0x99 || c == 0x9A || c == 0xA0 || c == 0xA1 || c == 0xA8 || c == 0xA9 || c == 0xAC || c == 0xAD ||
                         c == 0xB2 || c == 0xB3 || c == 0xB9 || c == 0xBA;   // grave / acute: the Italian apostrophe
        one[0] = base; if (acc) one[1] = '\'';
        if (c == 0x9F) r = "ss";
        else r = one;
    } else if (s[0] == 0xC2 && s[1]) {
        len = 2;
        switch (s[1]) { case 0xA0: r = " "; break; case 0xB0: r = "o"; break; case 0xAB: r = "\""; break; case 0xBB: r = "\""; break;
                        case 0xB7: r = "-"; break; case 0xB2: r = "2"; break; case 0xB3: r = "3"; break; case 0xBD: r = "1/2"; break;
                        default: r = ""; }
    } else if (s[0] == 0xE2 && s[1] && s[2]) {
        len = 3;
        const unsigned b = (unsigned)s[1] << 8 | s[2];
        switch (b) {
        case 0x8098: case 0x8099: r = "'"; break;    case 0x809C: case 0x809D: r = "\""; break;
        case 0x8093: case 0x8094: r = "-"; break;    case 0x80A6: r = "..."; break;
        case 0x80A2: r = "-"; break;                 case 0x82AC: r = "EUR"; break;
        case 0x8692: r = "->"; break;                case 0x8690: r = "<-"; break;  case 0x8691: r = "^"; break; case 0x8693: r = "v"; break;
        case 0x8988: r = "~"; break;                 case 0x89A4: r = "<="; break;  case 0x89A5: r = ">="; break; case 0x8980: r = "!="; break;
        case 0x9C93: case 0x9C94: r = "ok"; break;   case 0x9C97: case 0x9C98: r = "x"; break;
        default: r = "";
        }
    } else {                                          // another codepoint (emoji, CJK...): skip it whole
        len = 1; while ((s[len] & 0xC0) == 0x80) len++;
        r = "";
    }
    for (const char *q = r; *q && o + 4 < cap; q++) out[o++] = *q;
    *pp += len;
    return o;
}

size_t code_md_plain(const char *in, char *out, size_t cap)
{
    size_t o = 0; bool fence = false, bol = true;
    if (!cap) return 0;
    for (const char *p = in; *p && o + 4 < cap; ) {
        if (bol && !strncmp(p, "```", 3)) {                     // a fence line: drop it, indent what it holds
            fence = !fence;
            while (*p && *p != '\n') p++;
            if (*p) p++;
            continue;
        }
        if (bol && fence) { out[o++] = ' '; out[o++] = ' '; }
        if (bol && !fence && *p == '#') { while (*p == '#') p++; while (*p == ' ') p++; bol = false; continue; }
        bol = false;
        if (!fence && ((p[0] == '*' && p[1] == '*') || (p[0] == '_' && p[1] == '_'))) { p += 2; continue; }
        if (!fence && *p == '`') { p++; continue; }
        if (!fence && *p == '[') {                                // [text](url) -> text
            const char *e = strchr(p, ']');
            if (e && e[1] == '(' && strchr(e, ')')) { for (const char *q = p + 1; q < e && o + 4 < cap; q++) out[o++] = *q; p = strchr(e, ')') + 1; continue; }
        }
        if (*p == '\n') bol = true;
        if ((unsigned char)*p >= 0x80) { o = fold_utf8(&p, out, o, cap); continue; }
        out[o++] = *p++;
    }
    out[o] = 0;
    return o;
}
#endif
