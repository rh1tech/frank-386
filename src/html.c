/*
 * A reader of HTML, for WEB and for programs (apps/api/dos_net.h).
 *
 *   bytes -- characters -- tags, attributes and text -- the caller's events
 *
 * It takes pieces of any size as they arrive and keeps nothing but the tag it
 * is in. What the tags mean, and that some of them were never closed, is up to
 * the caller. The only elements it knows are those whose text has no tags.
 */
#include <string.h>

#include "html.h"
#include "ff.h"

enum { UTF8 = DOS_NET_UTF8, CP1251 = DOS_NET_CP1251, CP866 = DOS_NET_CP866,
       KOI8 = DOS_NET_KOI8, LATIN1 = DOS_NET_LATIN1 };

enum { IN_TEXT, IN_ENTITY, IN_TAG_OPEN, IN_TAG_NAME, IN_SPACE, IN_NAME, IN_AFTER_NAME,
       IN_VALUE_START, IN_VALUE, IN_MARKUP, IN_COMMENT, IN_RAW, IN_RAW_END };

/* ---- Characters --------------------------------------------------------- */

char *html_utf8_put(char *to, uint32_t c)
{
    if (c < 0x80) {
        *to++ = (char)c;
    } else if (c < 0x800) {
        *to++ = (char)(0xC0u | c >> 6);
        *to++ = (char)(0x80u | (c & 63u));
    } else if (c < 0x10000) {
        *to++ = (char)(0xE0u | c >> 12);
        *to++ = (char)(0x80u | (c >> 6 & 63u));
        *to++ = (char)(0x80u | (c & 63u));
    } else {
        *to++ = (char)(0xF0u | c >> 18);
        *to++ = (char)(0x80u | (c >> 12 & 63u));
        *to++ = (char)(0x80u | (c >> 6 & 63u));
        *to++ = (char)(0x80u | (c & 63u));
    }
    return to;
}

/* One character of UTF-8 that this file has made, or a server; 0 at the end */
uint32_t html_utf8_get(const char **from)
{
    const uint8_t *p = (const uint8_t *)*from;
    uint32_t c = *p;
    if (!c)
        return 0;
    ++p;
    unsigned more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
    if (c >= 0x80)
        c = more ? c & (0x3Fu >> more) : '?';
    while (more-- && (*p & 0xC0u) == 0x80u)
        c = c << 6 | (*p++ & 63u);
    *from = (const char *)p;
    return c ? c : '?';
}

/* A byte of the 8-bit sets */
uint32_t html_to_unicode(int charset, uint8_t c)
{
    static const uint16_t ansi[2][32] = {
        /* Windows-1251 and Windows-1252 from 0x80 */
        { 0x402, 0x403, 0x201A, 0x453, 0x201E, 0x2026, 0x2020, 0x2021, 0x20AC, 0x2030, 0x409,
          0x2039, 0x40A, 0x40C, 0x40B, 0x40F, 0x452, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022,
          0x2013, 0x2014, 0x2122, 0x2122, 0x459, 0x203A, 0x45A, 0x45C, 0x45B, 0x45F },
        { 0x20AC, 0x81, 0x201A, 0x192, 0x201E, 0x2026, 0x2020, 0x2021, 0x2C6, 0x2030, 0x160,
          0x2039, 0x152, 0x8D, 0x17D, 0x8F, 0x90, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022,
          0x2013, 0x2014, 0x2DC, 0x2122, 0x161, 0x203A, 0x153, 0x9D, 0x17E, 0x178 }
    };
    static const uint16_t cyrillic[32] = {  /* Windows-1251 from 0xA0 */
        0xA0, 0x40E, 0x45E, 0x408, 0xA4, 0x490, 0xA6, 0xA7, 0x401, 0xA9, 0x404, 0xAB, 0xAC, 0xAD,
        0xAE, 0x407, 0xB0, 0xB1, 0x406, 0x456, 0x491, 0xB5, 0xB6, 0xB7, 0x451, 0x2116, 0x454,
        0xBB, 0x458, 0x405, 0x455, 0x457
    };
    static const uint8_t koi8[32] = {       /* the letters from 0xC0 */
        30, 0, 1, 22, 4, 5, 20, 3, 21, 8, 9, 10, 11, 12, 13, 14, 15, 31, 16, 17, 18, 19, 6, 2, 28,
        27, 7, 24, 29, 25, 23, 26
    };
    if (c < 0x80)
        return c;
    switch (charset) {
    case CP866:
        return ff_oem2uni(c, 866);
    case KOI8:
        return c >= 0xC0 ? (c < 0xE0 ? 0x430u : 0x410u) + koi8[c & 31u] :
               c == 0xA3 ? 0x451 : c == 0xB3 ? 0x401 : c == 0x9A ? 0xA0 : '?';
    case CP1251:
        return c >= 0xC0 ? 0x410u + (c - 0xC0u) : c >= 0xA0 ? cyrillic[c - 0xA0u] :
               ansi[0][c - 0x80u];
    default:
        return c < 0xA0 ? ansi[1][c - 0x80u] : c;
    }
}

/* The character set in "text/html; charset=windows-1251" */
int html_charset_of(const char *text)
{
    static const struct { char name[8]; uint8_t charset; } known[] = {
        { "utf-8", UTF8 }, { "utf8", UTF8 }, { "1251", CP1251 }, { "866", CP866 },
        { "koi8", KOI8 }, { "8859-1", LATIN1 }, { "1252", LATIN1 }, { "ascii", LATIN1 }
    };
    for (unsigned i = 0; i < sizeof(known) / sizeof(known[0]); ++i)
        for (const char *t = text; *t; ++t) {
            uint32_t n = 0;
            while (known[i].name[n] &&
                   (t[n] >= 'A' && t[n] <= 'Z' ? t[n] + 0x20 : t[n]) == known[i].name[n])
                ++n;
            if (!known[i].name[n])
                return known[i].charset;
        }
    return -1;
}

static bool is_space(uint32_t c)
{
    return c == ' ' || (c >= 9 && c <= 13);
}

static bool is_alnum(uint32_t c)
{
    return (c >= '0' && c <= '9') || ((c | 0x20u) >= 'a' && (c | 0x20u) <= 'z');
}

static uint32_t hex_digit(char c)
{
    return c >= '0' && c <= '9' ? (uint32_t)(c - '0') :
           (c | 0x20) >= 'a' && (c | 0x20) <= 'f' ? (c | 0x20u) - 'a' + 10u : 16u;
}

/* ---- Tags --------------------------------------------------------------- */

/* The text of these has no tags. Of the last two it is reported. */
static uint8_t raw_kind(const char *name)
{
    return !strcmp(name, "script") || !strcmp(name, "style") ? RAW_HIDDEN :
           !strcmp(name, "textarea") || !strcmp(name, "title") ? RAW_TEXT : 0;
}

const char *html_attribute(const struct html *h, const char *name)
{
    if (*name == '/')
        return h->slash ? "" : NULL;
    for (uint32_t i = 0; i < h->used;) {
        const char *key = h->tag + i;
        const char *value = key + strlen(key) + 1;
        if (!strcmp(key, name))
            return value;
        i = (uint32_t)(value + strlen(value) + 1 - h->tag);
    }
    return NULL;
}

/* <meta charset=...>, or in the form of a field of the HTTP answer */
static void take_meta(struct html *h)
{
    const char *charset = html_attribute(h, "charset");
    const char *what = html_attribute(h, "http-equiv");
    if (!charset && what && (*what | 0x20) == 'c')
        charset = html_attribute(h, "content");
    const int known = charset ? html_charset_of(charset) : -1;
    if (known >= 0) {
        h->charset = (uint8_t)known;
        h->declared = true;
    }
}

static void finish_tag(struct html *h)
{
    h->state = IN_TEXT;
    h->name[h->name_len] = 0;
    if (!h->declared && !h->closing && !strcmp(h->name, "meta"))
        take_meta(h);                   /* what the server says counts more */
    if (h->skip_depth) {
        if (!strcmp(h->name, h->skip))
            h->skip_depth += h->closing ? -1 : 1;
    } else {
        h->events.tag(h->context, h->name, h->closing);
    }
    h->raw = h->closing ? 0 : raw_kind(h->name);
    if (h->raw) {
        h->raw_name[0] = '/';
        strcpy(h->raw_name + 1, h->name);
        h->state = IN_RAW;
    }
    h->used = 0;
    h->slash = false;
}

static void take_text(struct html *h, uint32_t c)
{
    if (!h->skip_depth)
        h->events.text(h->context, c);
}

/* Of <script> and <style> */
static void take_raw(struct html *h, uint32_t c)
{
    if (h->raw == RAW_TEXT)
        take_text(h, c);
    else if (h->events.raw && !h->skip_depth)
        h->events.raw(h->context, c);
}

static void take_comment(struct html *h, uint32_t c)
{
    if (h->events.comment && !h->skip_depth)
        h->events.comment(h->context, c);
}

/* From the event of the element's start: until its end */
void html_skip(struct html *h)
{
    if (h->closing || h->skip_depth)
        return;
    strcpy(h->skip, h->name);
    h->skip_depth = 1;
}

/* The character that &name; stands for, or 0 */
static uint32_t entity_value(const char *name)
{
    static const struct { char name[8]; uint16_t c; } known[] = {
        { "amp", '&' }, { "lt", '<' }, { "gt", '>' }, { "quot", '"' }, { "apos", '\'' },
        { "nbsp", 0xA0 }, { "laquo", 0xAB }, { "raquo", 0xBB }, { "ldquo", 0x201C },
        { "rdquo", 0x201D }, { "bdquo", 0x201E }, { "lsquo", 0x2018 }, { "rsquo", 0x2019 },
        { "sbquo", 0x201A }, { "lsaquo", 0x2039 }, { "rsaquo", 0x203A }, { "mdash", 0x2014 },
        { "ndash", 0x2013 }, { "hellip", 0x2026 }, { "bull", 0x2022 }, { "middot", 0xB7 },
        { "copy", 0xA9 }, { "reg", 0xAE }, { "trade", 0x2122 }, { "times", 0xD7 },
        { "divide", 0xF7 }, { "deg", 0xB0 }, { "plusmn", 0xB1 }, { "sect", 0xA7 },
        { "para", 0xB6 }, { "euro", 0x20AC }, { "pound", 0xA3 }, { "yen", 0xA5 },
        { "cent", 0xA2 }, { "larr", 0x2190 }, { "uarr", 0x2191 }, { "rarr", 0x2192 },
        { "darr", 0x2193 }, { "harr", 0x2194 }, { "shy", 0xAD }, { "ensp", ' ' },
        { "emsp", ' ' }, { "thinsp", ' ' }, { "zwnj", 0x200C }, { "zwj", 0x200D },
        { "frac12", 0xBD }, { "frac14", 0xBC }, { "frac34", 0xBE }, { "sup2", 0xB2 },
        { "sup3", 0xB3 }, { "micro", 0xB5 }, { "iexcl", 0xA1 }, { "iquest", 0xBF },
        { "minus", 0x2212 }, { "asymp", 0x2248 }, { "ne", 0x2260 }, { "le", 0x2264 },
        { "ge", 0x2265 }, { "infin", 0x221E }, { "radic", 0x221A }, { "check", 0x2713 },
        { "star", 0x2606 }, { "vert", '|' }, { "lbrace", '{' }, { "rbrace", '}' },
        { "auml", 0xE4 }, { "ouml", 0xF6 }, { "uuml", 0xFC }, { "Auml", 0xC4 },
        { "Ouml", 0xD6 }, { "Uuml", 0xDC }, { "szlig", 0xDF }, { "eacute", 0xE9 },
        { "egrave", 0xE8 }, { "ecirc", 0xEA }, { "agrave", 0xE0 }, { "aacute", 0xE1 },
        { "acirc", 0xE2 }, { "aring", 0xE5 }, { "aelig", 0xE6 }, { "ccedil", 0xE7 },
        { "iacute", 0xED }, { "oacute", 0xF3 }, { "ocirc", 0xF4 }, { "oslash", 0xF8 },
        { "uacute", 0xFA }, { "ntilde", 0xF1 }, { "Eacute", 0xC9 }, { "newline", ' ' },
        { "tab", ' ' }
    };
    if (*name == '#') {
        const bool hex = (name[1] | 0x20) == 'x';
        uint32_t c = 0;
        for (name += 1 + hex; *name; ++name) {
            const uint32_t digit = hex_digit(*name);
            if (digit >= (hex ? 16u : 10u) || c > 0x10FFFF)
                return 0;
            c = c * (hex ? 16u : 10u) + digit;
        }
        return c >= 0x80 && c < 0xA0 ? html_to_unicode(LATIN1, (uint8_t)c) : c > 0x10FFFF ? '?' : c;
    }
    for (unsigned i = 0; i < sizeof(known) / sizeof(known[0]); ++i)
        if (!strncmp(known[i].name, name, 8) && strlen(name) <= 8)
            return known[i].c;
    return 0;
}

static void value_char(struct html *h, uint32_t c)
{
    if (h->keep && h->used + 6u < h->tag_size &&
        (h->tag != h->own || h->tag_size > HTML_TAG_SIZE || h->used - h->value_at < DOS_NET_URL_SIZE))
        h->used = (uint32_t)(html_utf8_put(h->tag + h->used, c) - h->tag);
}

/* The name of an attribute is complete */
static void end_name(struct html *h)
{
    const char *const *wanted = h->events.attributes;
    h->tag[h->used++] = 0;
    h->value_at = h->used;
    h->keep = !wanted || (h->name_len == 4 && !memcmp(h->name, "meta", 4));
    for (; wanted && *wanted && !h->keep; ++wanted)
        h->keep = !strcmp(h->tag + h->attribute_at, *wanted);
}

static void end_value(struct html *h)
{
    if (h->keep)
        h->tag[h->used++] = 0;
    else
        h->used = h->attribute_at;
}

static void take_char(struct html *h, uint32_t c)
{
    if (!c || c == 0xFEFF)
        return;
    if (!h->events.tag) {               /* plain text */
        take_text(h, c);
        return;
    }
    switch (h->state) {
    case IN_TEXT:
        if (c == '<') {
            h->state = IN_TAG_OPEN;
        } else if (c == '&') {
            h->state = IN_ENTITY;
            h->after = IN_TEXT;
            h->entity_len = 0;
        } else {
            take_text(h, c);
        }
        return;
    case IN_ENTITY: {
        if ((is_alnum(c) || (c == '#' && !h->entity_len)) &&
            h->entity_len < sizeof(h->entity) - 1u) {
            h->entity[h->entity_len++] = (char)c;
            return;
        }
        h->entity[h->entity_len] = 0;
        void (*const to)(struct html *, uint32_t) = h->after == IN_VALUE ? value_char : take_text;
        const uint32_t value = c == ';' || h->after != IN_VALUE ? entity_value(h->entity) : 0;
        h->state = h->after;
        if (value) {
            to(h, value);
        } else {
            to(h, '&');
            for (const char *t = h->entity; *t; ++t)
                to(h, (uint8_t)*t);
        }
        if (c != ';' || !value)
            take_char(h, c);
        return;
    }
    case IN_TAG_OPEN:
        h->name_len = 0;
        h->used = 0;
        h->closing = c == '/';
        if (c == '/') {
            h->state = IN_TAG_NAME;
        } else if (c == '!' || c == '?') {
            h->state = IN_MARKUP;
            h->dashes = c == '?' ? 3 : 0;
        } else if ((c | 0x20u) >= 'a' && (c | 0x20u) <= 'z') {
            h->state = IN_TAG_NAME;
            take_char(h, c);
        } else {
            h->state = IN_TEXT;
            take_text(h, '<');
            take_char(h, c);
        }
        return;
    case IN_TAG_NAME:
        if (c == '>') {
            finish_tag(h);
        } else if (is_space(c) || c == '/') {
            h->state = IN_SPACE;
            h->slash = c == '/';
        } else if (h->name_len < sizeof(h->name) - 1u) {
            h->name[h->name_len++] = (char)(c >= 'A' && c <= 'Z' ? c + 0x20u : c < 0x80 ? c : '?');
        }
        return;
    case IN_SPACE:
        if (c == '>') {
            finish_tag(h);
        } else if (c == '/') {
            h->slash = true;
        } else if (!is_space(c)) {
            h->slash = false;
            if (h->used + HTML_NAME_SIZE + 8u > h->tag_size)
                return;                 /* no room for more */
            h->attribute_at = h->used;
            h->state = IN_NAME;
            take_char(h, c);
        }
        return;
    case IN_NAME:
        if (c != '=' && c != '>' && c != '/' && !is_space(c)) {
            if (h->used - h->attribute_at < HTML_NAME_SIZE - 1u)
                h->tag[h->used++] = (char)(c >= 'A' && c <= 'Z' ? c + 0x20u : c < 0x80 ? c : '?');
            return;
        }
        end_name(h);
        h->state = IN_AFTER_NAME;
        /* fall through */
    case IN_AFTER_NAME:
        if (is_space(c))
            return;
        if (c == '=') {
            h->state = IN_VALUE_START;
            return;
        }
        end_value(h);
        h->state = IN_SPACE;
        take_char(h, c);
        return;
    case IN_VALUE_START:
        if (is_space(c))
            return;
        h->state = IN_VALUE;
        h->quote = c == '"' || c == '\'' ? (char)c : 0;
        if (!h->quote)
            take_char(h, c);
        return;
    case IN_VALUE:
        if (h->quote ? c == (uint8_t)h->quote : is_space(c) || c == '>') {
            end_value(h);
            h->state = IN_SPACE;
            if (c == '>')
                finish_tag(h);
        } else if (c == '&') {
            h->state = IN_ENTITY;
            h->after = IN_VALUE;
            h->entity_len = 0;
        } else {
            value_char(h, c);
        }
        return;
    case IN_MARKUP:                     /* <!DOCTYPE, <?xml, or <!-- */
        if (c == '-' && h->dashes < 2) {
            if (++h->dashes == 2) {
                h->state = IN_COMMENT;
                h->held = 0;
            }
        } else if (c == '>') {
            h->state = IN_TEXT;
        } else {
            h->dashes = 3;
        }
        return;
    case IN_COMMENT:
        if (c == '>' && h->dashes >= 2) {
            h->state = IN_TEXT;
            take_comment(h, 0);
        } else if (c == '-') {
            h->dashes += h->dashes < 2;
            if (h->held < 2)
                h->held++;
            else
                take_comment(h, '-');
        } else {
            for (h->dashes = 0; h->held; h->held--)
                take_comment(h, '-');
            take_comment(h, c);
        }
        return;
    case IN_RAW:
        if (c == '<') {
            h->state = IN_RAW_END;
            h->raw_match = 0;
            h->raw_upper = 0;
        } else if (c == '&' && h->raw == RAW_TEXT) {
            h->state = IN_ENTITY;
            h->after = IN_RAW;
            h->entity_len = 0;
        } else {
            take_raw(h, c);
        }
        return;
    default:                            /* IN_RAW_END */
        if ((c < 0x80 ? c | (c >= 'A' ? 0x20u : 0u) : 0u) == (uint8_t)h->raw_name[h->raw_match]) {
            h->raw_upper |= (uint16_t)((c >= 'A' && c <= 'Z') << h->raw_match);
            if (h->raw_name[++h->raw_match])
                return;
            /* The rest of the name and of the tag follows */
            h->name_len = (uint8_t)(h->raw_match - 1u);
            memcpy(h->name, h->raw_name + 1, h->name_len);
            h->closing = true;
            h->used = 0;
            h->state = IN_TAG_NAME;
            return;
        }
        h->state = IN_RAW;
        take_raw(h, '<');
        for (uint32_t i = 0; i < h->raw_match; ++i)
            take_raw(h, (uint8_t)h->raw_name[i] & (h->raw_upper >> i & 1u ? 0xDFu : 0xFFu));
        take_char(h, c);
        return;
    }
}

static void take_byte(struct html *h, uint8_t c)
{
    if (h->charset != UTF8) {
        take_char(h, html_to_unicode(h->charset, c));
        return;
    }
    if (h->left) {
        if ((c & 0xC0u) == 0x80u) {
            h->raw_bytes[h->raw_len++] = c;
            h->value = h->value << 6 | (c & 63u);
            if (!--h->left)
                take_char(h, h->value >= h->least && h->value < 0x110000 ? h->value : '?');
            return;
        }
    } else if (c < 0x80) {
        take_char(h, c);
        return;
    } else if (c >= 0xC2 && c < 0xF5) {
        h->raw_bytes[0] = c;
        h->raw_len = 1;
        h->left = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : 1;
        h->value = c & (0x3Fu >> h->left);
        h->least = h->left == 3 ? 0x10000 : h->left == 2 ? 0x800 : 0x80;
        return;
    }
    /* This is not UTF-8 */
    const unsigned held = h->left ? h->raw_len : 0;
    h->left = 0;
    if (!h->declared) {
        h->charset = CP1251;
        for (unsigned i = 0; i < held; ++i)
            take_char(h, html_to_unicode(CP1251, h->raw_bytes[i]));
        take_char(h, html_to_unicode(CP1251, c));
        return;
    }
    take_char(h, '?');
    if (held)
        take_byte(h, c);
}

/* ---- For the caller ----------------------------------------------------- */

void html_open(struct html *h, uint32_t size, const dos_net_html_reader *events, void *context,
               int charset)
{
    memset(h, 0, sizeof(*h));
    /* A program may know fewer of the events, or more */
    memcpy(&h->events, events, events->size < sizeof(h->events) ? events->size : sizeof(h->events));
    h->context = context;
    h->declared = charset >= 0;
    h->charset = (uint8_t)(charset >= 0 ? charset : UTF8);
    h->tag = h->own;
    h->tag_size = HTML_TAG_SIZE + (size > sizeof(*h) ? size - (uint32_t)sizeof(*h) : 0);
}

void html_start(struct html *h, const dos_net_html_events *events, void *context, int charset)
{
    const dos_net_html_reader all = { sizeof(all), events->text, events->tag, events->attributes,
                                      NULL, NULL };
    html_open(h, sizeof(*h), &all, context, charset);
}

/* As they are kept: a name, 0, its value, 0, the next name ... */
const char *html_attributes(const struct html *h, uint32_t *size)
{
    *size = h->used;
    return h->tag;
}

void html_feed(struct html *h, const void *data, uint32_t len)
{
    const uint8_t *p = data;
    while (len--)
        take_byte(h, *p++);
}

void html_end(struct html *h)
{
    if (h->state == IN_ENTITY && h->after != IN_VALUE)
        take_char(h, ' ');
}

int html_charset(const struct html *h) { return h->charset; }
