/*
 * text.c - characters for WINWEB.EXE: Windows has Windows-1251 here, the pages
 * have all of Unicode.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <string.h>
#include "winweb.h"

uint32_t from_ansi(char c)
{
    return (uint8_t)c < 0x80 ? (uint8_t)c : net->to_unicode(DOS_NET_CP1251, (uint8_t)c);
}

uint32_t text_hash(const char *t)
{
    uint32_t h = 2166136261u;
    while (*t)
        h = (h ^ (uint8_t)*t++) * 16777619u;
    return h;
}

/* What stands for a character that the set does not have */
static const char *instead(uint32_t c)
{
    /* Latin letters with accents, from C0h on, and 100h..17Fh */
    static const char latin[] = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty";
    static const char more[] = "AaAaAaCcCcCcCcDdDdEeEeEeEeEeGgGgGgGgHhHhIiIiIiIiIiJjJjKkkLlLlLlLlLl"
                               "NnNnNnnNnOoOoOoOoRrRrRrSsSsSsSsTtTtTtUuUuUuUuUuUuWwYyYZzZzZzs";
    static const struct { uint16_t c; char text[4]; } known[] = {
        { 0xA1, "!" }, { 0xA2, "c" }, { 0xA3, "L" }, { 0xA5, "Y" }, { 0xAA, "a" }, { 0xAF, "-" },
        { 0xB2, "2" }, { 0xB3, "3" }, { 0xB4, "'" }, { 0xB8, "," }, { 0xB9, "1" }, { 0xBA, "o" },
        { 0xBC, "1/4" }, { 0xBD, "1/2" }, { 0xBE, "3/4" }, { 0xBF, "?" }, { 0x2C6, "^" },
        { 0x2DC, "~" }, { 0x2010, "-" }, { 0x2011, "-" }, { 0x2012, "\x96" }, { 0x2015, "\x97" },
        { 0x2032, "'" }, { 0x2033, "\"" }, { 0x2043, "\x95" }, { 0x2044, "/" }, { 0x2190, "<-" },
        { 0x2191, "^" }, { 0x2192, "->" }, { 0x2193, "v" }, { 0x2194, "<->" }, { 0x21D2, "=>" },
        { 0x2212, "-" }, { 0x2215, "/" }, { 0x2217, "*" }, { 0x2219, "\xB7" }, { 0x221E, "oo" },
        { 0x2248, "~" }, { 0x2260, "<>" }, { 0x2264, "<=" }, { 0x2265, ">=" }, { 0x22C5, "\xB7" },
        { 0x2500, "-" }, { 0x2502, "|" }, { 0x25A0, "\x95" }, { 0x25AA, "\x95" }, { 0x25B2, "^" },
        { 0x25B6, ">" }, { 0x25BA, ">" }, { 0x25BC, "v" }, { 0x25C0, "<" }, { 0x25C4, "<" },
        { 0x25CB, "o" }, { 0x25CF, "\x95" }, { 0x2605, "*" }, { 0x2606, "*" }, { 0x2713, "v" },
        { 0x2714, "v" }, { 0x2715, "x" }, { 0x2716, "x" }, { 0x2717, "x" }, { 0x276F, ">" },
        { 0x2039, "\x8B" }, { 0x203A, "\x9B" }, { 0xFFFD, "?" }
    };
    static char one[2];
    if (c >= 0xC0 && c < 0x100)
        one[0] = latin[c - 0xC0];
    else if (c >= 0x100 && c < 0x100 + sizeof(more) - 1)
        one[0] = more[c - 0x100];
    else if (c >= 0x2000 && c <= 0x200A)
        one[0] = ' ';
    else {
        for (unsigned i = 0; i < sizeof(known) / sizeof(known[0]); i++)
            if (known[i].c == c)
                return known[i].text;
        one[0] = '?';
    }
    return one;
}

int to_ansi(uint32_t c, char out[4])
{
    if (c < 0x80) {
        out[0] = (char)c;
        return c != 0;
    }
    if (c == 0xAD || (c >= 0x200B && c <= 0x200F) || (c >= 0x202A && c <= 0x202E) ||
        (c >= 0x2060 && c <= 0x206F) || (c >= 0x300 && c < 0x370) || (c >= 0xFE00 && c <= 0xFE0F) ||
        c == 0xFEFF || (c >= 0x1F3FB && c <= 0x1F3FF) || (c >= 0xE000 && c < 0xF900))
        return 0;                       /* invisible, or an icon of a font */
    if (c >= 0x410 && c < 0x450) {
        out[0] = (char)(c - 0x410 + 0xC0);
        return 1;
    }
    for (int i = 0x80; i < 0x100; i++)
        if (net->to_unicode(DOS_NET_CP1251, (uint8_t)i) == c) {
            out[0] = (char)i;
            return 1;
        }
    const char *t = instead(c);
    const int n = (int)strlen(t);
    memcpy(out, t, (size_t)n);
    return n;
}

uint32_t to_utf8(char *to, uint32_t size, const char *t)
{
    char *at = to;
    for (; *t && at + 5 < to + size; t++)
        at = net->utf8_put(at, from_ansi(*t));
    *at = 0;
    return (uint32_t)(at - to);
}

static char lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 0x20) : c; }

bool same_text(const char *a, const char *b)
{
    while (*a && lower(*a) == lower(*b)) {
        a++;
        b++;
    }
    return lower(*a) == lower(*b);
}

const char *find_text(const char *text, const char *what)
{
    const size_t n = strlen(what);
    for (; *text; text++) {
        size_t i = 0;
        while (i < n && lower(text[i]) == lower(what[i]))
            i++;
        if (i == n)
            return text;
    }
    return NULL;
}

uint32_t until(const char *t, const char *set)
{
    uint32_t n = 0;
    while (t[n] && !strchr(set, t[n]))
        n++;
    return n;
}
