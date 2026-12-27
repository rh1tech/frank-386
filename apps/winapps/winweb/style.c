/*
 * style.c - the style sheets of a page of WINWEB.EXE, and with them how each
 * element looks.
 *
 * A sheet becomes a list of rules: a selector, and declarations whose values
 * are numbers already. For an element those rules are looked at that have its
 * id, one of its classes or its name in front; what fits is applied in the
 * order that CSS wants. The result is two records, `style` for what goes down
 * to the elements in it and `box` for the element alone. Many elements look the
 * same: they have the number of the record.
 *
 * What the browser itself has to say about <h1> and the others is a style
 * sheet, too.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include "page.h"

/* ----------------------------------------------------------- the properties */

enum {
    K_WORD, K_LENGTH, K_COLOUR, K_NUMBER, K_STRING, K_THICK, K_SIDES, K_PAIR, K_BORDER, K_BACK,
    K_CLIP, K_FLEX, K_FLOW, K_FONT, K_FAMILY, K_SIZE, K_WEIGHT, K_GAP, K_TEMPLATE, K_AREA, K_LINE,
    K_LIST, K_OVER, K_PLACE, K_LINES, K_VALIGN, K_MOVE, K_XY, K_FIT, K_PAINT, K_RATIO
};

enum {
    P_NONE,
#define PROPERTY(id, text, kind, words) P_##id,
#include "properties.h"
#undef PROPERTY
    PROPERTIES,
    P_CUSTOM = 255              /* --name */
};

static const struct { const char *text, *words; uint8_t kind; } properties[PROPERTIES] = {
    { "", NULL, 0 },
#define PROPERTY(id, text, kind, words) { text, words, kind },
#include "properties.h"
#undef PROPERTY
};

enum { U_PX, U_PCT, U_EM, U_REM, U_VW, U_VH, U_VMIN, U_VMAX, U_NONE };

enum {
    V_WORD,                     /* v */
    V_LENGTH,                   /* v / 1000 of the unit */
    V_NUMBER,                   /* v / 1000 */
    V_COLOUR,                   /* v: 0xTTBBGGRR, T: how transparent */
    V_CURRENT,                  /* the colour of the text */
    V_AUTO,                     /* auto, none, normal */
    V_NAME,                     /* v: a string as a name */
    V_TEXT,                     /* t: with var() or calc() in it; read again for each element */
    V_CALC,                     /* t: a length */
    V_INHERIT, V_INITIAL,
    V_IMPORTANT = 64
};

typedef struct declaration {
    uint8_t property, kind;
    uint16_t unit;              /* P_CUSTOM: its name */
    union { int32_t v; const char *t; };
} declaration;

/* ------------------------------------------------------- the memory of a sheet */

struct piece { struct piece *next; uint32_t used, size; };
typedef struct piece piece;

static void *take(page *p, piece **from, uint32_t size)
{
    size = (size + 7) & ~7u;
    piece *m = *from;
    if (!m || m->size - m->used < size) {
        const uint32_t head = (sizeof(piece) + 7) & ~7u, room = LARGER(size + head, 4000u);
        m = (piece *)pool_get(p->mem, room);
        if (!m)
            return NULL;
        m->used = head;
        m->size = room;
        m->next = *from;
        *from = m;
    }
    void *at = (uint8_t *)m + m->used;
    m->used += size;
    memset(at, 0, size);
    return at;
}

static const char *take_text(page *p, piece **from, const char *t, uint32_t len)
{
    char *to = (char *)take(p, from, len + 1);
    if (to)
        memcpy(to, t, len);
    return to;
}

static void pieces_drop(page *p, piece **from)
{
    while (*from) {
        piece *m = *from;
        *from = m->next;
        pool_put(p->mem, m);
    }
}

/* ---------------------------------------------------------------- the rules */

enum {
    PART_NAME, PART_ID, PART_CLASS, PART_ATTRIBUTE, PART_NOT, PART_IS, PART_HAS, PART_NTH,
    PART_NTH_LAST, PART_STATE, PART_SCOPE, PART_END, PART_IN, PART_CHILD, PART_AFTER, PART_LATER
};

enum { S_ROOT, S_LINK_ANY, S_CHECKED, S_DISABLED, S_ENABLED, S_EMPTY, S_NEVER, S_DEFINED, S_ANY };

typedef struct part {
    uint8_t kind, op;           /* op: '=', '~', '|', '^', '$', '*' of an attribute, 0 it is there */
    name name;                  /* PART_NTH: 1, of its kind only */
    union {
        const char *value;
        struct { int16_t a, b; };
        selector *list;
    };
} part;

struct selector {
    selector *next;             /* after a comma */
    uint16_t weight;            /* (ids, classes, names), 5 bits each */
    uint8_t pseudo;             /* 1 ::before, 2 ::after, 3 another */
    part *parts;                /* from the last element to the first */
    piece *memory;              /* of the first one, if it is a script's */
};

typedef struct media { struct media *next; const struct media *outer; const char *text; bool on; } media;

typedef struct rule {
    struct rule *next, *same;   /* same: in the bucket */
    const selector *s;
    const declaration *d;
    const media *when;
    const sheet *sheet;
    uint32_t order;
    uint16_t count;
    name key;                   /* what its element must have */
} rule;

struct variables {
    const variables *next, *outer;
    uint32_t count;
    struct { name name; const char *text; } v[];
};

#define BUCKETS 512

struct rules {
    rule *bucket[BUCKETS], *others;
    uint32_t attributes[8];     /* those that selectors ask for, by hash */
    bool dirty;                 /* the buckets are not those of the sheets */
    bool brothers;              /* a selector looks at what is beside an element */
    bool has;                   /* or at what is in it */
    bool view;                  /* a length depends on the window */
    bool fills;                 /* there is a fill or a stroke: something in a drawing may have it */
    int view_w, view_h;
    sheet *browser;             /* that of the browser itself */
    variables *variables;
    piece *kept;                /* their memory */
    declaration *list;          /* being read */
    uint32_t used, room;
    piece *scratch;             /* what is only needed while one element is looked at */
    struct hit *hits;
    uint32_t hit_count, hit_room;
    struct own { name name; const char *text; } *own;   /* the element's --names */
    uint32_t own_count, own_room;
};

/* ------------------------------------------------------------------ letters */

static char low(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 0x20) : c; }

static bool in_name(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
           c == '_' || (uint8_t)c >= 0x80 || c == '\\';
}

/* The word is this one: in any case, up to where a name ends */
static bool word_is(const char *t, const char *what)
{
    while (*what && low(*t) == *what) {
        t++;
        what++;
    }
    return !*what && !in_name(*t);
}

static bool starts(const char *t, const char *what)
{
    while (*what && low(*t) == *what) {
        t++;
        what++;
    }
    return !*what;
}

/* Blanks and comments */
static const char *skip(const char *t)
{
    for (;;) {
        if (blank(*t)) {
            t++;
        } else if (t[0] == '/' && t[1] == '*') {
            for (t += 2; *t && !(t[0] == '*' && t[1] == '/'); t++) {}
            t += *t ? 2 : 0;
        } else {
            return t;
        }
    }
}

/* To the character after the string, the bracket or the letter at t */
static const char *beyond(const char *t)
{
    if (*t == '"' || *t == '\'') {
        const char quote = *t++;
        while (*t && *t != quote && *t != '\n')
            t += *t == '\\' && t[1] ? 2 : 1;
        return *t == quote ? t + 1 : t;
    }
    if (*t == '(' || *t == '[' || *t == '{') {
        const char end = *t == '(' ? ')' : *t == '[' ? ']' : '}';
        t++;
        while (*t && *t != end)
            t = beyond(t);
        return *t ? t + 1 : t;
    }
    if (t[0] == '/' && t[1] == '*')
        return skip(t);
    if (*t == '\\' && t[1])
        return t + 2;
    return *t ? t + 1 : t;
}

/* To the first of the characters that is in no string and no bracket */
static const char *to_one(const char *t, const char *set)
{
    while (*t && !strchr(set, *t))
        t = beyond(t);
    return t;
}

/* The word at t, up to a blank, a comma or a slash; where the next one begins */
static const char *next_word(const char *t, const char **word, uint32_t *len)
{
    t = skip(t);
    *word = t;
    if (*t == ',' || *t == '/')
        t++;
    else
        while (*t && !blank(*t) && *t != ',' && *t != '/')
            t = beyond(t);
    *len = (uint32_t)(t - *word);
    return skip(t);
}

/* ------------------------------------------------------------------ numbers */

/* In thousandths. NULL: there is none. */
static const char *read_number(const char *t, int32_t *v)
{
    bool minus = false, any = false;
    int64_t n = 0;
    int digits = 0;
    if (*t == '-' || *t == '+')
        minus = *t++ == '-';
    for (; *t >= '0' && *t <= '9'; t++, any = true)
        n = n < 2000000 ? n * 10 + (*t - '0') : n;
    n *= 1000;
    if (*t == '.' && t[1] >= '0' && t[1] <= '9') {
        int scale = 100;
        for (t++; *t >= '0' && *t <= '9'; t++, digits++) {
            n += (*t - '0') * scale;
            scale /= 10;
        }
        any = true;
    }
    if (!any)
        return NULL;
    if ((*t | 0x20) == 'e' && (t[1] == '-' || (t[1] >= '0' && t[1] <= '9'))) {
        const bool less = t[1] == '-';
        int power = 0;
        for (t += less ? 2 : 1; *t >= '0' && *t <= '9'; t++)
            power = power < 10 ? power * 10 + *t - '0' : power;
        for (; power > 0; power--)
            n = less ? n / 10 : SMALLER(n * 10, 2000000000);
    }
    n = SMALLER(n, 2000000000);
    *v = (int32_t)(minus ? -n : n);
    return t;
}

static const struct { char name[5]; uint8_t unit; int32_t scale; } units[] = {
    { "px", U_PX, 1000 }, { "em", U_EM, 1000 }, { "rem", U_REM, 1000 }, { "vw", U_VW, 1000 },
    { "vh", U_VH, 1000 }, { "pt", U_PX, 1333 }, { "ex", U_EM, 500 }, { "ch", U_EM, 500 },
    { "vmin", U_VMIN, 1000 }, { "vmax", U_VMAX, 1000 }, { "dvh", U_VH, 1000 }, { "svh", U_VH, 1000 },
    { "lvh", U_VH, 1000 }, { "dvw", U_VW, 1000 }, { "cqw", U_VW, 1000 }, { "cqi", U_VW, 1000 },
    { "vi", U_VW, 1000 }, { "vb", U_VH, 1000 }, { "in", U_PX, 96000 }, { "cm", U_PX, 37795 },
    { "mm", U_PX, 3780 }, { "pc", U_PX, 16000 }, { "q", U_PX, 945 }, { "lh", U_EM, 1200 },
    { "rlh", U_REM, 1200 }, { "deg", U_NONE, 1000 }, { "s", U_NONE, 1000 }, { "ms", U_NONE, 1000 }
};

/* A number with a unit. False: it is something else. */
static bool read_length(const char *t, int32_t *v, uint16_t *unit)
{
    t = read_number(t, v);
    if (!t)
        return false;
    if (*t == '%') {
        *unit = U_PCT;
        return true;
    }
    *unit = U_NONE;
    if (!in_name(*t))
        return true;
    for (unsigned i = 0; i < sizeof(units) / sizeof(units[0]); i++)
        if (word_is(t, units[i].name)) {
            *unit = units[i].unit;
            if (units[i].scale != 1000)
                *v = (int32_t)((int64_t)*v * units[i].scale / 1000);
            return true;
        }
    return false;
}

/* ------------------------------------------------------------------ colours */

static int hex(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : low(c) >= 'a' && low(c) <= 'f' ? low(c) - 'a' + 10 : -1;
}

static const struct { char name[21]; uint32_t rgb; } colours[] = {
    { "aliceblue", 0xF0F8FF }, { "antiquewhite", 0xFAEBD7 }, { "aqua", 0x00FFFF },
    { "aquamarine", 0x7FFFD4 }, { "azure", 0xF0FFFF }, { "beige", 0xF5F5DC }, { "bisque", 0xFFE4C4 },
    { "black", 0x000000 }, { "blanchedalmond", 0xFFEBCD }, { "blue", 0x0000FF },
    { "blueviolet", 0x8A2BE2 }, { "brown", 0xA52A2A }, { "burlywood", 0xDEB887 },
    { "buttonface", 0xC0C0C0 }, { "buttontext", 0x000000 }, { "cadetblue", 0x5F9EA0 },
    { "canvas", 0xFFFFFF }, { "canvastext", 0x000000 }, { "chartreuse", 0x7FFF00 },
    { "chocolate", 0xD2691E }, { "coral", 0xFF7F50 }, { "cornflowerblue", 0x6495ED },
    { "cornsilk", 0xFFF8DC }, { "crimson", 0xDC143C }, { "cyan", 0x00FFFF }, { "darkblue", 0x00008B },
    { "darkcyan", 0x008B8B }, { "darkgoldenrod", 0xB8860B }, { "darkgray", 0xA9A9A9 },
    { "darkgreen", 0x006400 }, { "darkgrey", 0xA9A9A9 }, { "darkkhaki", 0xBDB76B },
    { "darkmagenta", 0x8B008B }, { "darkolivegreen", 0x556B2F }, { "darkorange", 0xFF8C00 },
    { "darkorchid", 0x9932CC }, { "darkred", 0x8B0000 }, { "darksalmon", 0xE9967A },
    { "darkseagreen", 0x8FBC8F }, { "darkslateblue", 0x483D8B }, { "darkslategray", 0x2F4F4F },
    { "darkslategrey", 0x2F4F4F }, { "darkturquoise", 0x00CED1 }, { "darkviolet", 0x9400D3 },
    { "deeppink", 0xFF1493 }, { "deepskyblue", 0x00BFFF }, { "dimgray", 0x696969 },
    { "dimgrey", 0x696969 }, { "dodgerblue", 0x1E90FF }, { "field", 0xFFFFFF },
    { "fieldtext", 0x000000 }, { "firebrick", 0xB22222 }, { "floralwhite", 0xFFFAF0 },
    { "forestgreen", 0x228B22 }, { "fuchsia", 0xFF00FF }, { "gainsboro", 0xDCDCDC },
    { "ghostwhite", 0xF8F8FF }, { "gold", 0xFFD700 }, { "goldenrod", 0xDAA520 }, { "gray", 0x808080 },
    { "graytext", 0x808080 }, { "green", 0x008000 }, { "greenyellow", 0xADFF2F }, { "grey", 0x808080 },
    { "honeydew", 0xF0FFF0 }, { "hotpink", 0xFF69B4 }, { "indianred", 0xCD5C5C }, { "indigo", 0x4B0082 },
    { "ivory", 0xFFFFF0 }, { "khaki", 0xF0E68C }, { "lavender", 0xE6E6FA }, { "lavenderblush", 0xFFF0F5 },
    { "lawngreen", 0x7CFC00 }, { "lemonchiffon", 0xFFFACD }, { "lightblue", 0xADD8E6 },
    { "lightcoral", 0xF08080 }, { "lightcyan", 0xE0FFFF }, { "lightgoldenrodyellow", 0xFAFAD2 },
    { "lightgray", 0xD3D3D3 }, { "lightgreen", 0x90EE90 }, { "lightgrey", 0xD3D3D3 },
    { "lightpink", 0xFFB6C1 }, { "lightsalmon", 0xFFA07A }, { "lightseagreen", 0x20B2AA },
    { "lightskyblue", 0x87CEFA }, { "lightslategray", 0x778899 }, { "lightslategrey", 0x778899 },
    { "lightsteelblue", 0xB0C4DE }, { "lightyellow", 0xFFFFE0 }, { "lime", 0x00FF00 },
    { "limegreen", 0x32CD32 }, { "linen", 0xFAF0E6 }, { "linktext", 0x0000EE }, { "magenta", 0xFF00FF },
    { "maroon", 0x800000 }, { "mediumaquamarine", 0x66CDAA }, { "mediumblue", 0x0000CD },
    { "mediumorchid", 0xBA55D3 }, { "mediumpurple", 0x9370DB }, { "mediumseagreen", 0x3CB371 },
    { "mediumslateblue", 0x7B68EE }, { "mediumspringgreen", 0x00FA9A }, { "mediumturquoise", 0x48D1CC },
    { "mediumvioletred", 0xC71585 }, { "midnightblue", 0x191970 }, { "mintcream", 0xF5FFFA },
    { "mistyrose", 0xFFE4E1 }, { "moccasin", 0xFFE4B5 }, { "navajowhite", 0xFFDEAD }, { "navy", 0x000080 },
    { "oldlace", 0xFDF5E6 }, { "olive", 0x808000 }, { "olivedrab", 0x6B8E23 }, { "orange", 0xFFA500 },
    { "orangered", 0xFF4500 }, { "orchid", 0xDA70D6 }, { "palegoldenrod", 0xEEE8AA },
    { "palegreen", 0x98FB98 }, { "paleturquoise", 0xAFEEEE }, { "palevioletred", 0xDB7093 },
    { "papayawhip", 0xFFEFD5 }, { "peachpuff", 0xFFDAB9 }, { "peru", 0xCD853F }, { "pink", 0xFFC0CB },
    { "plum", 0xDDA0DD }, { "powderblue", 0xB0E0E6 }, { "purple", 0x800080 },
    { "rebeccapurple", 0x663399 }, { "red", 0xFF0000 }, { "rosybrown", 0xBC8F8F },
    { "royalblue", 0x4169E1 }, { "saddlebrown", 0x8B4513 }, { "salmon", 0xFA8072 },
    { "sandybrown", 0xF4A460 }, { "seagreen", 0x2E8B57 }, { "seashell", 0xFFF5EE }, { "sienna", 0xA0522D },
    { "silver", 0xC0C0C0 }, { "skyblue", 0x87CEEB }, { "slateblue", 0x6A5ACD }, { "slategray", 0x708090 },
    { "slategrey", 0x708090 }, { "snow", 0xFFFAFA }, { "springgreen", 0x00FF7F }, { "steelblue", 0x4682B4 },
    { "tan", 0xD2B48C }, { "teal", 0x008080 }, { "thistle", 0xD8BFD8 }, { "tomato", 0xFF6347 },
    { "turquoise", 0x40E0D0 }, { "violet", 0xEE82EE }, { "wheat", 0xF5DEB3 }, { "white", 0xFFFFFF },
    { "whitesmoke", 0xF5F5F5 }, { "windowtext", 0x000000 }, { "yellow", 0xFFFF00 },
    { "yellowgreen", 0x9ACD32 }
};

static int clamp(int v, int high) { return v < 0 ? 0 : SMALLER(v, high); }

/* h in 1/1000 of a degree, s and l in 1/1000 of a per cent */
static COLORREF from_hsl(int h, int s, int l)
{
    int c[3];
    h = (h % 360000 + 360000) % 360000 / 100;           /* 0..3599 */
    s = clamp(s / 100, 1000);
    l = clamp(l / 100, 1000);
    const int q = l < 500 ? l * (1000 + s) / 1000 : l + s - l * s / 1000, p = 2 * l - q;
    for (int i = 0; i < 3; i++) {
        const int t = (h + (1 - i) * 1200 + 3600) % 3600;
        const int v = t < 600 ? p + (q - p) * t / 600 : t < 1800 ? q :
                      t < 2400 ? p + (q - p) * (2400 - t) / 600 : p;
        c[i] = clamp(v * 255 / 1000, 255);
    }
    return RGB(c[0], c[1], c[2]);
}

/* A power of x, 0..1, near enough: to get from light to what the display takes */
static float to_srgb(float x)
{
    if (x <= 0.0031308f)
        return x <= 0 ? 0 : 12.92f * x;
    float r = x < 1 ? x : 1;            /* its square root, by Newton */
    for (int i = 0; i < 12; i++)
        r = 0.5f * (r + x / r);
    float q = r;
    for (int i = 0; i < 12; i++)
        q = 0.5f * (q + r / q);
    /* x^(1/2.4) lies between x^(1/2) and x^(1/4), at a third in their powers */
    float c = r;                        /* cube root of r * r * q */
    const float want = r * r * q;
    for (int i = 0; i < 12; i++)
        c = (2 * c + want / (c * c)) / 3;
    return 1.055f * c - 0.055f;
}

/* l: 0..1; a, b: their usual range */
static COLORREF from_oklab(float l, float a, float b)
{
    float m[3] = { l + 0.3963377774f * a + 0.2158037573f * b, l - 0.1055613458f * a - 0.0638541728f * b,
                   l - 0.0894841775f * a - 1.2914855480f * b };
    int c[3];
    for (int i = 0; i < 3; i++)
        m[i] = m[i] * m[i] * m[i];
    const float light[3] = { 4.0767416621f * m[0] - 3.3077115913f * m[1] + 0.2309699292f * m[2],
                             -1.2684380046f * m[0] + 2.6097574011f * m[1] - 0.3413193965f * m[2],
                             -0.0041960863f * m[0] - 0.7034186147f * m[1] + 1.7076147010f * m[2] };
    for (int i = 0; i < 3; i++)
        c[i] = clamp((int)(to_srgb(light[i]) * 255 + 0.5f), 255);
    return RGB(c[0], c[1], c[2]);
}

/* The sine of 1/1000 degrees */
static float sine(int32_t angle)
{
    angle = (angle % 360000 + 360000) % 360000;
    const float sign = angle >= 180000 ? -1.0f : 1.0f;
    angle %= 180000;
    const float x = (float)(angle > 90000 ? 180000 - angle : angle) * 1.7453292e-5f, y = x * x;
    return sign * x * (1 - y / 6 * (1 - y / 20 * (1 - y / 42)));
}

/* A function with numbers: rgb(), hsl(), oklch() ... */
static bool colour_function(const char *t, uint32_t *to)
{
    int32_t v[4] = { 0, 0, 0, 1000 };
    bool percent[4] = { false, false, false, false };
    int n = 0;
    const char *at = t + until(t, "(") + 1;
    while (*at && *at != ')' && n < 4) {
        while (blank(*at) || *at == ',' || *at == '/')
            at++;
        const char *end = read_number(at, &v[n]);
        if (end) {
            percent[n] = *end == '%';
            if (starts(end, "turn"))
                v[n] *= 360;
            at = end;
        } else if (!starts(at, "none")) {
            break;
        }
        n++;
        while (*at && *at != ')' && *at != ',' && *at != '/' && !blank(*at))
            at++;
        while (blank(*at))
            at++;
    }
    if (n < 3)
        return false;
    COLORREF c;
    if (starts(t, "rgb")) {
        for (int i = 0; i < 3; i++)
            v[i] = clamp(percent[i] ? (int)((int64_t)v[i] * 255 / 100000) : v[i] / 1000, 255);
        c = RGB(v[0], v[1], v[2]);
    } else if (starts(t, "hsl")) {
        c = from_hsl(v[0], v[1], v[2]);
    } else if (starts(t, "oklch") || starts(t, "oklab")) {
        const float l = (float)v[0] / (percent[0] ? 100000.0f : 1000.0f);
        float a = (float)v[1] / 1000.0f, b = (float)v[2] / 1000.0f;
        if (percent[1])
            a = a * 0.004f;
        if (low(t[4]) == 'h') {
            const float chroma = a;
            a = chroma * sine(v[2] + 90000);
            b = chroma * sine(v[2]);
        } else if (percent[2]) {
            b = b * 0.004f;
        }
        c = from_oklab(l, a, b);
    } else {
        return false;
    }
    const int alpha = n > 3 ? clamp((int)((int64_t)v[3] * 255 / (percent[3] ? 100000 : 1000)), 255) : 255;
    *to = alpha ? (uint32_t)(255 - alpha) << 24 | c : NO_COLOUR;
    return true;
}

/* 0xTTBBGGRR; NO_COLOUR is transparent. False: it is none. */
static bool read_colour(const char *t, uint32_t *to)
{
    if (*t == '#') {
        uint32_t v = 0;
        int n = 0;
        for (t++; hex(t[n]) >= 0 && n < 8; n++)
            v = v << 4 | (uint32_t)hex(t[n]);
        if (n == 3 || n == 4) {
            const uint32_t s = n == 4 ? v : v << 4 | 15;
            v = (s >> 12 & 15) * 0x11000000u | (s >> 8 & 15) * 0x110000u | (s >> 4 & 15) * 0x1100u |
                (s & 15) * 0x11u;
        } else if (n == 6) {
            v = v << 8 | 255;
        } else if (n != 8) {
            return false;
        }
        *to = v & 255 ? (255 - (v & 255)) << 24 | RGB(v >> 24, v >> 16, v >> 8) : NO_COLOUR;
        return true;
    }
    uint32_t n = 0;
    while (in_name(t[n]))
        n++;
    if (t[n] == '(')
        return colour_function(t, to);
    if (word_is(t, "transparent")) {
        *to = NO_COLOUR;
        return true;
    }
    int from = 0, end = (int)(sizeof(colours) / sizeof(colours[0]));
    while (from < end && n && n < 21) {
        const int at = (from + end) / 2;
        uint32_t i = 0;
        while (i < n && low(t[i]) == colours[at].name[i])
            i++;
        if (i == n && !colours[at].name[i]) {
            const uint32_t v = colours[at].rgb;
            *to = RGB(v >> 16, v >> 8, v);
            return true;
        }
        if (i < n && low(t[i]) > colours[at].name[i])
            from = at + 1;
        else
            end = at;
    }
    return false;
}

bool colour_alpha(const char *t, uint32_t *to) { return read_colour(t, to); }

/* An attribute's: "ff0000" is one, too */
COLORREF colour_read(const char *t)
{
    uint32_t v;
    char own[10] = "#";
    if (!t)
        return NO_COLOUR;
    while (blank(*t))
        t++;
    if (read_colour(t, &v))
        return v == NO_COLOUR ? v : v & 0xFFFFFFu;
    int n = 0;
    while (n < 6 && hex(t[n]) >= 0) {
        own[n + 1] = t[n];
        n++;
    }
    own[n + 1] = 0;
    return n && read_colour(own, &v) ? v & 0xFFFFFFu : NO_COLOUR;
}

/* What is seen of a colour in front of another one */
static COLORREF blend(uint32_t c, COLORREF behind)
{
    const uint32_t t = c >> 24;
    if (!t || c == NO_COLOUR)
        return c & 0xFFFFFFu;
    uint32_t to = 0;
    for (int i = 0; i < 24; i += 8)
        to |= (((c >> i & 255) * (255 - t) + (behind >> i & 255) * t + 127) / 255) << i;
    return to;
}

/* ------------------------------------------------------------------- values */

static void put(page *p, uint8_t property, uint8_t kind, uint16_t unit, int32_t v)
{
    rules *r = p->rules;
    if (r->used == r->room) {
        const uint32_t room = r->room ? r->room * 2 : 64;
        declaration *more = (declaration *)pool_resize(p->mem, r->list, room * sizeof(declaration));
        if (!more)
            return;
        r->list = more;
        r->room = room;
    }
    declaration *d = &r->list[r->used++];
    d->property = property;
    d->kind = kind;
    d->unit = unit;
    d->v = v;
}

static void put_words(page *p, piece **from, uint8_t property, uint8_t kind, const char *t, uint32_t len)
{
    const char *own = take_text(p, from, t, len);
    if (!own)
        return;
    put(p, property, kind, 0, 0);
    if (p->rules->used)
        p->rules->list[p->rules->used - 1].t = own;
}

/* The number that `words` has for the word at t, or -1 */
static int find_word(const char *words, const char *t)
{
    while (*words) {
        const char *w = words, *c = t;
        if (*w == '*')
            return w[2] - '0';
        while (*w != '=' && low(*c) == *w) {
            w++;
            c++;
        }
        if (*w == '=' && !in_name(*c)) {
            int v = 0;
            for (w++; *w >= '0' && *w <= '9'; w++)
                v = v * 10 + *w - '0';
            return v;
        }
        while (*words && *words != ' ')
            words++;
        while (*words == ' ')
            words++;
    }
    return -1;
}

static bool is_calc(const char *t)
{
    return starts(t, "calc(") || starts(t, "min(") || starts(t, "max(") || starts(t, "clamp(") ||
           starts(t, "env(") || starts(t, "-webkit-calc(");
}

/* Which words it takes instead of a length: a wrong one must not hide a right
 * declaration before it */
enum { SAYS_AUTO = 1, SAYS_NONE = 2, SAYS_NORMAL = 4, SAYS_CONTENT = 8, NO_MINUS = 16 };

static int words_of(int property)
{
    switch (property) {
    case P_width: case P_height: case P_min_width: case P_min_height: case P_flex_basis:
        return SAYS_AUTO | SAYS_CONTENT | NO_MINUS;
    case P_max_width: case P_max_height:
        return SAYS_NONE | SAYS_CONTENT | NO_MINUS;
    case P_background_width: case P_background_height:
        return SAYS_AUTO | NO_MINUS;
    case P_column_gap: case P_row_gap: case P_grid_column_gap: case P_grid_row_gap:
        return SAYS_NORMAL | NO_MINUS;
    case P_line_height:
        return SAYS_NORMAL | NO_MINUS;
    case P_letter_spacing:
        return SAYS_NORMAL;
    case P_padding_top: case P_padding_right: case P_padding_bottom: case P_padding_left: case P_padding_block_start:
    case P_padding_block_end: case P_padding_inline_start: case P_padding_inline_end: case P_border_spacing:
    case P_border_top_left_radius: case P_border_top_right_radius: case P_border_bottom_left_radius:
    case P_border_bottom_right_radius:
        return NO_MINUS;
    case P_text_indent: case P_background_position_x: case P_background_position_y: case P_object_position_x:
    case P_object_position_y:
        return 0;
    default:
        return SAYS_AUTO;               /* margins, left, top ... */
    }
}

static bool put_length(page *p, piece **from, int property, const char *t, uint32_t len)
{
    const int words = words_of(property);
    int32_t v;
    uint16_t unit;
    if (is_calc(t)) {
        put_words(p, from, (uint8_t)property, V_CALC, t, len);
        return true;
    }
    if (read_length(t, &v, &unit)) {
        if ((unit == U_NONE && v && property != P_line_height) || (v < 0 && words & NO_MINUS))
            return false;
        put(p, (uint8_t)property, unit == U_NONE && property == P_line_height ? V_NUMBER : V_LENGTH,
            unit == U_NONE ? U_PX : unit, v);
        return true;
    }
    if ((words & SAYS_AUTO && word_is(t, "auto")) || (words & SAYS_NONE && word_is(t, "none")) ||
        (words & SAYS_NORMAL && word_is(t, "normal")) ||
        (words & SAYS_CONTENT && (find_text(t, "-content") || word_is(t, "content") || starts(t, "stretch") ||
                                  starts(t, "-webkit-fill") || starts(t, "-moz-available")))) {
        put(p, (uint8_t)property, V_AUTO, 0, property != P_width ? 0 : starts(t, "max-c") ? FITS_LONGEST :
            starts(t, "min-c") ? FITS_SHORTEST : find_text(t, "fit-content") ? FITS_FREE : FITS_NOT);
        return true;
    }
    return false;
}

static bool put_thick(page *p, piece **from, int property, const char *t, uint32_t len)
{
    const int v = word_is(t, "thin") ? 1 : word_is(t, "medium") ? 3 : word_is(t, "thick") ? 5 : 0;
    if (v)
        put(p, (uint8_t)property, V_LENGTH, U_PX, v * 1000);
    return v || (!word_is(t, "auto") && !word_is(t, "none") && put_length(p, from, property, t, len));
}

/* The first colour in the text, for gradients and mixtures */
static bool colour_in(const char *t, uint32_t *to)
{
    bool any = false;
    while (*t) {
        if (blank(*t) || *t == ',' || *t == '(' || *t == ')') {
            t++;
            continue;
        }
        const char *word = t;
        if (*t == '#' || (in_name(*t) && !(*t >= '0' && *t <= '9') && *t != '-')) {
            uint32_t c;
            if (read_colour(t, &c)) {
                any = true;
                *to = c;
                if (c != NO_COLOUR)
                    return true;
            }
            t += *t == '#';
            while (in_name(*t))
                t++;
            if (*t == '(' && any && t > word)
                t = beyond(t);
        } else {
            t = beyond(t);
        }
    }
    return any;
}

static bool put_colour(page *p, int property, const char *t)
{
    uint32_t c;
    if (word_is(t, "currentcolor")) {
        put(p, (uint8_t)property, V_CURRENT, 0, 0);
        return true;
    }
    if (starts(t, "light-dark(") || starts(t, "color-mix(") || starts(t, "color(")) {
        if (!colour_in(t + until(t, "(") + 1, &c))
            return false;
    } else if (!read_colour(t, &c)) {
        return false;
    }
    put(p, (uint8_t)property, V_COLOUR, 0, (int32_t)c);
    return true;
}

static bool value_read(page *p, piece **from, int property, const char *t);

/* The four that a shorthand stands for: from the top, by the clock */
static void sides_of(int property, uint8_t to[4])
{
    static const struct { uint8_t of, side[4]; } known[] = {
        { P_margin, { P_margin_top, P_margin_right, P_margin_bottom, P_margin_left } },
        { P_padding, { P_padding_top, P_padding_right, P_padding_bottom, P_padding_left } },
        { P_inset, { P_top, P_right, P_bottom, P_left } },
        { P_border_color, { P_border_top_color, P_border_right_color, P_border_bottom_color,
                            P_border_left_color } },
        { P_border_style, { P_border_top_style, P_border_right_style, P_border_bottom_style,
                            P_border_left_style } },
        { P_border_width, { P_border_top_width, P_border_right_width, P_border_bottom_width,
                            P_border_left_width } },
        { P_border_radius, { P_border_top_left_radius, P_border_top_right_radius,       /* the corners */
                             P_border_bottom_right_radius, P_border_bottom_left_radius } }
    };
    for (unsigned i = 0; i < sizeof(known) / sizeof(known[0]); i++)
        if (known[i].of == property)
            memcpy(to, known[i].side, 4);
}

static bool put_border(page *p, piece **from, int property, const char *t)
{
    static const uint8_t sides[4][3] = {
        { P_border_top_width, P_border_top_style, P_border_top_color },
        { P_border_right_width, P_border_right_style, P_border_right_color },
        { P_border_bottom_width, P_border_bottom_style, P_border_bottom_color },
        { P_border_left_width, P_border_left_style, P_border_left_color }
    };
    const char *word, *width = NULL, *kind = NULL, *colour = NULL;
    uint32_t len, width_len = 0;
    int which = property == P_border_top || property == P_border_block_start ? 1 :
                property == P_border_right || property == P_border_inline_end ? 2 :
                property == P_border_bottom || property == P_border_block_end ? 4 :
                property == P_border_left || property == P_border_inline_start ? 8 :
                property == P_border_block ? 5 : property == P_border_inline ? 10 : 15;
    while (*(t = next_word(t, &word, &len)) || len) {
        if (find_word(properties[P_border_top_style].words, word) >= 0) {
            kind = word;
        } else if ((*word >= '0' && *word <= '9') || *word == '.' || is_calc(word) ||
                   word_is(word, "thin") || word_is(word, "medium") || word_is(word, "thick")) {
            width = word;
            width_len = len;
        } else {
            colour = word;
        }
    }
    for (int i = 0; i < 4; i++) {
        if (!(which & 1 << i))
            continue;
        if (!width || !put_thick(p, from, sides[i][0], width, width_len))
            put(p, sides[i][0], V_LENGTH, U_PX, 3000);
        put(p, sides[i][1], V_WORD, 0, kind ? find_word(properties[P_border_top_style].words, kind) : 0);
        if (!colour || !put_colour(p, sides[i][2], colour))
            put(p, sides[i][2], V_CURRENT, 0, 0);
    }
    return true;
}

static bool family_fixed(const char *t)
{
    static const char *const fixed[] = { "mono", "courier", "consol", "menlo" };
    for (unsigned i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++)
        if (find_text(t, fixed[i]))
            return true;
    return false;
}

static bool put_size(page *p, piece **from, const char *t, uint32_t len)
{
    static const struct { char name[10]; uint8_t unit; int32_t v; } known[] = {
        { "xx-small", U_REM, 563 }, { "x-small", U_REM, 625 }, { "small", U_REM, 813 },
        { "medium", U_REM, 1000 }, { "large", U_REM, 1125 }, { "x-large", U_REM, 1500 },
        { "xx-large", U_REM, 2000 }, { "xxx-large", U_REM, 3000 }, { "smaller", U_EM, 833 },
        { "larger", U_EM, 1200 }
    };
    for (unsigned i = 0; i < sizeof(known) / sizeof(known[0]); i++)
        if (word_is(t, known[i].name)) {
            /* The words are of the browser, not of the page: rem would be <html>'s */
            put(p, P_font_size, V_LENGTH, known[i].unit == U_REM ? U_PX : U_EM,
                known[i].unit == U_REM ? known[i].v * 16 : known[i].v);
            return true;
        }
    return !word_is(t, "auto") && !word_is(t, "none") && !word_is(t, "normal") &&
           put_length(p, from, P_font_size, t, len);
}

static int weight_of(const char *t)
{
    int32_t v;
    if (word_is(t, "bold") || word_is(t, "bolder"))
        return 1;
    if (word_is(t, "normal") || word_is(t, "lighter"))
        return 0;
    t = read_number(t, &v);
    return t && !in_name(*t) && *t != '%' && *t != '.' && v >= 1000 ? v >= 600000 : -1;     /* 12px is a size */
}

static bool put_font(page *p, piece **from, const char *t)
{
    const char *word;
    uint32_t len;
    int bold = 0, italic = 0;
    for (t = skip(t); *t; ) {
        const char *rest = next_word(t, &word, &len);
        if (word_is(word, "italic") || word_is(word, "oblique")) {
            italic = 1;
        } else if (weight_of(word) >= 0) {
            bold |= weight_of(word);
        } else if (word_is(word, "small-caps") || word_is(word, "condensed")) {
            /* like the others */
        } else if (put_size(p, from, word, len)) {
            put(p, P_font_weight, V_WORD, 0, bold);
            put(p, P_font_style, V_WORD, 0, italic);
            put(p, P_line_height, V_AUTO, 0, 0);
            if (*rest == '/') {
                rest = next_word(rest + 1, &word, &len);
                p->rules->used--;
                if (!put_length(p, from, P_line_height, word, len))
                    put(p, P_line_height, V_AUTO, 0, 0);
            }
            put(p, P_font_family, V_WORD, 0, family_fixed(rest));
            return true;
        } else {
            return false;               /* caption, menu ... */
        }
        t = rest;
    }
    return false;
}

static void put_name(page *p, int property, const char *t, uint32_t len)
{
    while (len && blank(t[len - 1]))
        len--;
    put(p, (uint8_t)property, V_NAME, 0, name_get(p, t, len));
}

static bool put_flex(page *p, piece **from, const char *t)
{
    int32_t grow = 1000, shrink = 1000, v;
    const char *word, *basis = NULL;
    uint32_t len, basis_len = 0;
    int n = 0;
    if (word_is(t, "none")) {
        grow = shrink = 0;
        basis = "auto";
    } else if (word_is(t, "auto")) {
        basis = "auto";
    } else {
        while (*(t = next_word(t, &word, &len)) || len) {
            const char *end = read_number(word, &v);
            if (end == word + len && n < 2) {
                if (n++)
                    shrink = v;
                else
                    grow = v;
            } else {
                basis = word;
                basis_len = len;
            }
        }
    }
    put(p, P_flex_grow, V_NUMBER, 0, grow);
    put(p, P_flex_shrink, V_NUMBER, 0, shrink);
    if (!basis || !put_length(p, from, P_flex_basis, basis, basis_len ? basis_len : 4))
        put(p, P_flex_basis, V_LENGTH, U_PX, 0);
    return true;
}

static bool put_words_of(page *p, int property, const char *t)
{
    static const char *const before[] = { "safe", "unsafe", "first", "last", "legacy" };
    for (unsigned i = 0; i < sizeof(before) / sizeof(before[0]); i++)
        if (word_is(t, before[i]))
            t = skip(t + strlen(before[i]));
    const int v = find_word(properties[property].words, t);
    if (v < 0)
        return false;
    put(p, (uint8_t)property, V_WORD, 0, v);
    return true;
}

static bool is_inherited(int property)
{
    switch (property) {
    case P_color: case P_font_size: case P_font_family: case P_font_style: case P_font_weight:
    case P_line_height: case P_text_align: case P_text_indent: case P_text_transform: case P_letter_spacing:
    case P_white_space: case P_visibility: case P_list_style_type: case P_border_spacing:
    case P_border_collapse: case P_cursor: case P_text_fill_color: case P_pointer_events: case P_fill:
    case P_stroke: case P_stroke_width:
        return true;
    default:
        return false;
    }
}

/* What a shorthand sets, for the values that all have */
static int longhands(int property, uint8_t to[12])
{
    static const uint8_t borders[] = {
        P_border_top_width, P_border_right_width, P_border_bottom_width, P_border_left_width,
        P_border_top_style, P_border_right_style, P_border_bottom_style, P_border_left_style,
        P_border_top_color, P_border_right_color, P_border_bottom_color, P_border_left_color
    };
    static const struct { uint8_t of, n, to[5]; } known[] = {
        { P_background, 2, { P_background_color, P_background_image } }, { P_mask, 1, { P_mask_image } },
        { P_background_position, 2, { P_background_position_x, P_background_position_y } },
        { P_object_position, 2, { P_object_position_x, P_object_position_y } },
        { P_background_size, 3, { P_background_size, P_background_width, P_background_height } },
        { P_flex, 3, { P_flex_grow, P_flex_shrink, P_flex_basis } },
        { P_flex_flow, 2, { P_flex_direction, P_flex_wrap } },
        { P_font, 5, { P_font_size, P_font_weight, P_font_style, P_line_height, P_font_family } },
        { P_gap, 2, { P_row_gap, P_column_gap } }, { P_list_style, 1, { P_list_style_type } },
        { P_grid_area, 2, { P_grid_row, P_grid_column } },
        { P_overflow, 1, { P_overflow_y } }, { P_text_decoration, 1, { P_text_decoration_line } }
    };
    if (properties[property].kind == K_BORDER) {
        memcpy(to, borders, 12);
        return 12;
    }
    if (properties[property].kind == K_SIDES) {
        sides_of(property, to);
        return 4;
    }
    for (unsigned i = 0; i < sizeof(known) / sizeof(known[0]); i++)
        if (known[i].of == property) {
            memcpy(to, known[i].to, known[i].n);
            return known[i].n;
        }
    to[0] = (uint8_t)property;
    return 1;
}

/* ---- pictures and gradients behind something ---- */

bool is_gradient(const char *t)
{
    t += starts(t, "-webkit-") ? 8 : starts(t, "-moz-") ? 5 : 0;
    t += starts(t, "repeating-") ? 10 : 0;
    return starts(t, "linear-gradient(") || starts(t, "radial-gradient(");
}

/* The address in url("..."), also in image-set(url(...) 1x, ...); 0: none. In
 * a sheet it counts from there. */
static name address_of(page *p, const char *t)
{
    const char *in = find_text(t, "url("), *end;
    const uint32_t all = (uint32_t)(beyond(t + until(t, "(")) - t);
    if (in && in < t + all)
        in += 4;
    else
        in = t + until(t, "(") + 1;
    in = skip(in);
    const char quote = *in == '"' || *in == '\'' ? *in++ : 0;
    for (end = in; *end && (quote ? *end != quote : *end != ')'); end++)
        end += *end == '\\' && end[1];
    while (!quote && end > in && blank(end[-1]))
        end--;
    if (end == in || *in == '#')
        return 0;
    char *own = (char *)pool_get(p->mem, (uint32_t)(end - in) + 1 + DOS_NET_URL_SIZE);
    if (!own)
        return 0;
    uint32_t n = 0;
    for (; in < end; in++) {
        if (*in == '\\' && in[1] && hex(in[1]) < 0)
            in++;                       /* the letter after it, as it is */
        if (*in != '\n' && *in != '\r')
            own[n++] = *in;
    }
    own[n] = 0;
    char *whole = own + n + 1;
    const bool away = p->css_from && starts(p->css_from, "http") && !starts(own, "data:") &&
                      net->url_join(whole, p->css_from, own);
    const char *const address = away ? whole : own;
    const name to = name_get(p, address, (uint32_t)strlen(address));
    pool_put(p->mem, own);
    return to;
}

/* Where along one side: a word, a length, or a length from a side */
static bool put_spot(page *p, piece **from, int property, const char *side, const char *by, uint32_t len)
{
    const int at = !side || word_is(side, "left") || word_is(side, "top") ? 0 : word_is(side, "center") ? 50 : 100;
    char text[60];
    if (!by) {
        put(p, (uint8_t)property, V_LENGTH, U_PCT, at * 1000);
        return true;
    }
    if (at != 100)
        return put_length(p, from, property, by, len);
    if (len > 30)
        return false;
    memcpy(text, "calc(100% - ", 12);
    memcpy(text + 12, by, len);
    text[12 + len] = ')';
    put_words(p, from, (uint8_t)property, V_CALC, text, len + 13);
    return true;
}

static bool put_position(page *p, piece **from, int x, int y, const char *const word[], const uint32_t len[], int n)
{
    const char *side[2] = { NULL, NULL }, *by[2] = { NULL, NULL };
    uint32_t by_len[2] = { 0, 0 };
    bool set[2] = { false, false };
    int last = -1, center = 0;
    for (int i = 0; i < n; i++) {
        const int which = word_is(word[i], "left") || word_is(word[i], "right") ? 0 :
                          word_is(word[i], "top") || word_is(word[i], "bottom") ? 1 : -1;
        if (which >= 0) {
            side[which] = word[i];
            set[which] = true;
            last = which;
        } else if (word_is(word[i], "center")) {
            center++;
            last = -1;
        } else {
            const int to = n > 2 && last >= 0 ? last : set[0] || i ? 1 : 0;
            by[to] = word[i];
            by_len[to] = len[i];
            set[to] = true;
            last = -1;
        }
    }
    for (int i = 0; i < 2; i++)
        if (!put_spot(p, from, i ? y : x, set[i] ? side[i] : "center", by[i], by_len[i]))
            return false;
    return true;
}

static bool put_fit(page *p, piece **from, const char *const word[], const uint32_t len[], int n)
{
    const int fit = !n ? BACK_AUTO : word_is(word[0], "cover") ? BACK_COVER : word_is(word[0], "contain") ?
                    BACK_CONTAIN : BACK_SIZE;
    put(p, P_background_size, V_WORD, 0, fit);
    if (fit != BACK_SIZE)
        return true;
    if (!put_length(p, from, P_background_width, word[0], len[0]))
        return false;
    if (n > 1)
        return put_length(p, from, P_background_height, word[1], len[1]);
    put(p, P_background_height, V_AUTO, 0, 0);
    return true;
}

typedef struct layer { const char *image, *spot[4], *size[2]; uint32_t spot_len[4], size_len[2]; int spots, sizes, repeat; } layer;

/* background, background-image, mask, mask-image. Of several layers the first
 * picture counts; a gradient before it is a veil of its first colour. */
static bool put_back(page *p, piece **from, int property, const char *t)
{
    layer kept = { .repeat = -1 };
    const char *colour = NULL, *word;
    uint32_t len, veil = 0;
    bool url = false, wrong = false;
    while (*t) {
        layer l = { .repeat = -1 };
        bool slash = false, is_url = false;
        while (*(t = next_word(t, &word, &len)) || len) {
            if (*word == ',')
                break;
            if (*word == '/') {
                slash = true;
                continue;
            }
            const int repeat = find_word(properties[P_background_repeat].words, word);
            if (starts(word, "url(") || find_text(word, "image-set(") == word || starts(word, "-webkit-image-set(")) {
                l.image = word;
                is_url = true;
            } else if (find_text(word, "gradient(") && word[until(word, "( ,")] == '(' && until(word, "(") < 40) {
                l.image = word;
            } else if (repeat >= 0) {
                l.repeat = l.repeat < 0 ? repeat : (l.repeat & 1) | (repeat & 2);
            } else if (word_is(word, "cover") || word_is(word, "contain") ||
                       (slash && (word_is(word, "auto") || strchr("0123456789.+-", *word) || is_calc(word)))) {
                if (l.sizes < 2) {
                    l.size[l.sizes] = word;
                    l.size_len[l.sizes++] = len;
                }
            } else if (word_is(word, "left") || word_is(word, "right") || word_is(word, "top") ||
                       word_is(word, "bottom") || word_is(word, "center") || strchr("0123456789.+-", *word) ||
                       is_calc(word)) {
                if (l.spots < 4) {
                    l.spot[l.spots] = word;
                    l.spot_len[l.spots++] = len;
                }
            } else if (word_is(word, "none") || word_is(word, "fixed") || word_is(word, "scroll") ||
                       word_is(word, "local") || word_is(word, "text") || find_text(word, "-box")) {
                continue;
            } else {
                wrong = wrong || colour;
                colour = word;
            }
        }
        if (l.image && !url && (is_url || !kept.image)) {
            uint32_t c;
            if (is_url && kept.image && colour_in(kept.image + until(kept.image, "(") + 1, &c) &&
                c != NO_COLOUR && c >> 24)
                veil = c;
            kept = l;
            url = is_url;
        }
    }
    const bool mask = property == P_mask || property == P_mask_image;
    const uint32_t before = p->rules->used;
    uint32_t c;
    name image = 0;
    if (kept.image && url)
        image = address_of(p, kept.image);
    else if (kept.image && !mask && is_gradient(kept.image))
        image = name_get(p, kept.image, (uint32_t)(beyond(kept.image + until(kept.image, "(")) - kept.image));
    else if (kept.image && !mask && colour_in(kept.image + until(kept.image, "(") + 1, &c))
        put(p, P_background_color, V_COLOUR, 0, (int32_t)c);    /* of an unknown kind */
    if (property == P_background && p->rules->used == before) {
        if (!colour)
            put(p, P_background_color, V_COLOUR, 0, (int32_t)NO_COLOUR);
        else if (!put_colour(p, P_background_color, colour) || wrong)
            return false;
    } else if (colour && property != P_background) {
        return false;
    }
    put(p, (uint8_t)(mask ? P_mask_image : P_background_image), V_NAME, (uint16_t)(veil >> 24), image);
    if (veil && !mask)
        put(p, P_background_image, V_COLOUR, 0, (int32_t)veil);
    if (property == P_background && image) {
        put(p, P_background_repeat, V_WORD, 0, kept.repeat < 0 ? 3 : kept.repeat);
        if (kept.spots) {
            put_position(p, from, P_background_position_x, P_background_position_y, kept.spot, kept.spot_len,
                         kept.spots);
        } else {
            put_spot(p, from, P_background_position_x, NULL, NULL, 0);
            put_spot(p, from, P_background_position_y, NULL, NULL, 0);
        }
        put_fit(p, from, kept.size, kept.size_len, kept.sizes);
    }
    return true;
}

/* linear-gradient(), radial-gradient() */
bool gradient_read(const char *t, int w, int h, gradient *g)
{
    const char *const name_end = t + until(t, "("), *const end = beyond(name_end);
    const bool old = *t == '-';         /* "top" is where it begins */
    float turn = 180, size = 0, last = 0;
    float x = (float)w / 2, y = (float)h / 2, toward_x = 0, toward_y = 0;
    bool circle = false, closest = false, side = false;
    memset(g, 0, sizeof(*g));
    if (!*name_end || end <= name_end + 1)
        return false;
    g->radial = find_text(t, "radial") && find_text(t, "radial") < name_end;
    t = name_end + 1;
    for (bool first = true; t < end - 1; first = false) {
        const char *word, *next;
        uint32_t len, c;
        int32_t v;
        uint16_t unit;
        next = next_word(t, &word, &len);
        if (first && !starts(word, "light-dark(") && !read_colour(word, &c)) {
            bool at = false;
            int spot = 0;
            for (; len && *word != ',' && word < end - 1; next = next_word(next, &word, &len)) {
                if (word_is(word, "at")) {
                    at = true;
                } else if (word_is(word, "circle")) {
                    circle = true;
                } else if (starts(word, "closest")) {
                    closest = true;
                    side = find_text(word, "side") != NULL;
                } else if (starts(word, "farthest")) {
                    side = find_text(word, "side") && find_text(word, "side") < word + len;
                } else if (word_is(word, "left") || word_is(word, "right") || word_is(word, "top") ||
                           word_is(word, "bottom") || word_is(word, "center")) {
                    if (word_is(word, "left"))
                        x = 0, toward_x = -1;
                    else if (word_is(word, "right"))
                        x = (float)w, toward_x = 1;
                    else if (word_is(word, "top"))
                        y = 0, toward_y = -1;
                    else if (word_is(word, "bottom"))
                        y = (float)h, toward_y = 1;
                    spot++;
                } else if (read_length(word, &v, &unit)) {
                    const float n = (float)v / 1000;
                    const char *const letters = read_number(word, &v);
                    if (at || (g->radial && old)) {
                        const float all = (float)(spot ? h : w);
                        *(spot ? &y : &x) = unit == U_PCT ? n * all / 100 : n;
                        spot++;
                    } else if (g->radial) {
                        size = unit == U_PCT ? n * (float)w / 100 : n;
                    } else if (starts(letters, "turn")) {
                        turn = n * 360;
                    } else {
                        turn = starts(letters, "rad") ? n * 57.29578f : n;
                    }
                } else if (starts(word, "in") || word_is(word, "ellipse") || word_is(word, "to")) {
                    continue;
                } else {
                    const char *const letters = read_number(word, &v);
                    if (!letters)
                        return false;
                    turn = (float)v / 1000 * (starts(letters, "turn") ? 360 : starts(letters, "rad") ? 57.29578f : 1);
                }
            }
            t = next;
            continue;
        }
        /* A colour and one or two places */
        if (!read_colour(word, &c) && !colour_in(word, &c))
            return false;
        float at = -1;
        for (int places = 0; ; places++) {
            next = next_word(next, &word, &len);
            const bool more = len && *word != ',' && word < end - 1;
            if (more && read_length(word, &v, &unit)) {
                const float along = g->radial ? (float)w / 2 : (float)LARGER(w, h);
                at = unit == U_PCT ? (float)v / 100000 : (float)v / 1000 / (along > 1 ? along : 1);
            } else if (more) {
                return false;
            }
            if ((more || !places) && g->count < (int)(sizeof(g->stop) / sizeof(g->stop[0]))) {
                g->stop[g->count].at = at;
                g->stop[g->count++].colour = c;
            }
            if (!more)
                break;
            if (!places)
                g->count--;             /* the same once more, with its place */
            if (g->count < (int)(sizeof(g->stop) / sizeof(g->stop[0]))) {
                if (!places) {
                    g->stop[g->count].at = at;
                    g->stop[g->count++].colour = c;
                }
            }
        }
        t = next;
    }
    if (g->count < 1)
        return false;
    /* Those without a place stand in equal steps between the others */
    if (g->stop[0].at < 0)
        g->stop[0].at = 0;
    if (g->stop[g->count - 1].at < 0)
        g->stop[g->count - 1].at = 1;
    for (int i = 1; i < g->count; i++) {
        int k = i;
        while (g->stop[k].at < 0)
            k++;
        for (int n = i; n < k; n++)
            g->stop[n].at = g->stop[i - 1].at + (g->stop[k].at - g->stop[i - 1].at) * (float)(n - i + 1) / (float)(k - i + 1);
    }
    for (int i = 0; i < g->count; i++) {
        if (g->stop[i].at < last)
            g->stop[i].at = last;
        last = g->stop[i].at;
        if (g->stop[i].colour == NO_COLOUR)     /* the colour of the one beside it, and nothing of it */
            g->stop[i].colour = 0xFF000000u | (g->count > 1 ? g->stop[i ? i - 1 : 1].colour & 0xFFFFFFu : 0);
    }
    if (g->radial) {
        const float left = x, right = (float)w - x, up = y, down = (float)h - y;
        float rx = closest == (left < right) ? left : right, ry = closest == (up < down) ? up : down;
        if (size > 0) {
            rx = ry = size;
        } else if (circle) {
            rx = side ? (closest == (rx < ry) ? rx : ry) : (float)sqrt((double)(rx * rx + ry * ry));
            ry = rx;
        } else if (!side) {
            rx *= 1.4142136f;
            ry *= 1.4142136f;
        }
        g->x = x;
        g->y = y;
        g->dx = 1 / (rx > 0.5f ? rx : 0.5f);
        g->dy = 1 / (ry > 0.5f ? ry : 0.5f);
        return true;
    }
    if (toward_x != 0 || toward_y != 0) {
        if (toward_x != 0 && toward_y != 0) {   /* so that the other two corners have the same colour */
            toward_x *= (float)h;
            toward_y *= (float)w;
        }
        if (old) {
            toward_x = -toward_x;
            toward_y = -toward_y;
        }
    } else {
        const double a = (double)(turn * 0.017453293f);
        toward_x = (float)sin(a);
        toward_y = -(float)cos(a);
    }
    const float long_ = (float)sqrt((double)(toward_x * toward_x + toward_y * toward_y));
    toward_x /= long_;
    toward_y /= long_;
    float all = (toward_x < 0 ? -toward_x : toward_x) * (float)w + (toward_y < 0 ? -toward_y : toward_y) * (float)h;
    all = all < 1 ? 1 : all;
    g->x = (float)w / 2 - toward_x * all / 2;
    g->y = (float)h / 2 - toward_y * all / 2;
    g->dx = toward_x / all;
    g->dy = toward_y / all;
    return true;
}

/* A declaration, or several, at the end of the list. False: it is wrong. */
static bool value_read(page *p, piece **from, int property, const char *t)
{
    const char *word[4];
    uint32_t len[4], all;
    uint32_t c;
    int n = 0;
    t = skip(t);
    all = (uint32_t)strlen(t);
    while (all && blank(t[all - 1]))
        all--;
    if (!all)
        return false;
    if (find_text(t, "var(")) {
        put_words(p, from, (uint8_t)property, V_TEXT, t, all);
        return true;
    }
    if (word_is(t, "inherit") || word_is(t, "initial") || word_is(t, "unset") || word_is(t, "revert") ||
        word_is(t, "revert-layer")) {
        uint8_t to[12];
        const int many = longhands(property, to);
        if (word_is(t, "revert") || word_is(t, "revert-layer"))
            return false;
        for (int i = 0; i < many; i++)
            put(p, to[i], word_is(t, "inherit") || (word_is(t, "unset") && is_inherited(to[i])) ?
                V_INHERIT : V_INITIAL, 0, 0);
        return true;
    }
    for (const char *at = t; n < 4; n++) {
        at = next_word(at, &word[n], &len[n]);
        if (!len[n])
            break;
    }
    switch (properties[property].kind) {
    case K_WORD:
        return put_words_of(p, property, t);
    case K_LENGTH:
        return put_length(p, from, property, word[0], len[0]);
    case K_THICK:
        return put_thick(p, from, property, word[0], len[0]);
    case K_COLOUR:
        return put_colour(p, property, t);
    case K_NUMBER: {
        int32_t v;
        const char *const unit = read_number(t, &v);
        if (!unit)
            return false;
        if (property == P_stroke_width)
            p->rules->fills = true;
        put(p, (uint8_t)property, V_NUMBER, 0, property == P_opacity && *unit == '%' ? v / 100 : v);
        return true;
    }
    case K_XY: case K_FIT:
        for (int i = 0; i < n; i++)
            if (*word[i] == ',' || *word[i] == '/')
                n = i;
        if (!n)
            return false;
        if (properties[property].kind == K_FIT)
            return put_fit(p, from, word, len, n);
        if (property == P_background_position)
            return put_position(p, from, P_background_position_x, P_background_position_y, word, len, n);
        if (property == P_object_position)
            return put_position(p, from, P_object_position_x, P_object_position_y, word, len, n);
        return in_name(*t) && !(*t >= '0' && *t <= '9') && *t != '-' && !is_calc(t) ?
               put_spot(p, from, property, word[0], n > 1 ? word[1] : NULL, n > 1 ? len[1] : 0) :
               put_length(p, from, property, word[0], len[0]);
    case K_PAINT:
        p->rules->fills = true;
        if (word_is(t, "none"))
            c = PAINT_NOTHING;
        else if (word_is(t, "currentcolor") || word_is(t, "context-fill"))
            c = PAINT_TEXT;
        else if (!read_colour(t, &c))
            return false;
        put(p, (uint8_t)property, V_COLOUR, 0, (int32_t)(c == NO_COLOUR ? PAINT_NOTHING : c));
        return true;
    case K_RATIO: {
        int32_t a = 0, b = 1000;
        for (int i = 0; i < n; i++)
            if (read_number(word[i], &a)) {
                if (i + 2 < n && *word[i + 1] == '/' && !read_number(word[i + 2], &b))
                    return false;
                break;
            }
        put(p, (uint8_t)property, V_NUMBER, 0, a > 0 && b > 0 ? clamp((int)((int64_t)a * 1000 / b), 65535) : 0);
        return true;
    }
    case K_STRING:
        put_name(p, property, t, all);
        return true;
    case K_SIDES: {
        static const uint8_t which[4][4] = { { 0, 0, 0, 0 }, { 0, 1, 0, 1 }, { 0, 1, 2, 1 }, { 0, 1, 2, 3 } };
        uint8_t to[4];
        bool ok = true;
        sides_of(property, to);
        for (int i = 1; i < n; i++)     /* border-radius: a b / c d */
            if (*word[i] == '/')
                n = i;
        const uint32_t before = p->rules->used;
        for (int i = 0; i < 4; i++) {
            const int k = which[n - 1][i];
            ok = ok && (property == P_border_color ? put_colour(p, to[i], word[k]) :
                        property == P_border_style ? put_words_of(p, to[i], word[k]) :
                        property == P_border_width ? put_thick(p, from, to[i], word[k], len[k]) :
                        put_length(p, from, to[i], word[k], len[k]));
        }
        if (!ok)
            p->rules->used = before;
        return ok;
    }
    case K_PAIR: {
        const int k = n > 1 ? 1 : 0;
        const uint8_t a = property == P_margin_block ? P_margin_top : property == P_margin_inline ?
                          P_margin_left : property == P_padding_block ? P_padding_top : P_padding_left,
                      b = property == P_margin_block ? P_margin_bottom : property == P_margin_inline ?
                          P_margin_right : property == P_padding_block ? P_padding_bottom : P_padding_right;
        return put_length(p, from, a, word[0], len[0]) && put_length(p, from, b, word[k], len[k]);
    }
    case K_BORDER:
        return put_border(p, from, property, t);
    case K_BACK: {
        const uint32_t before = p->rules->used;
        const bool good = put_back(p, from, property, t);
        if (!good)
            p->rules->used = before;
        return good;
    }
    case K_CLIP: {
        bool nothing = false;
        if (starts(t, "rect(")) {
            int32_t v = 0;
            uint16_t unit;
            nothing = true;
            for (const char *at = t + 5; *at && *at != ')'; at++) {
                while (blank(*at) || *at == ',')
                    at++;
                if (word_is(at, "auto") || (read_length(at, &v, &unit) && (v > 2000 || v < -2000)))
                    nothing = false;
                at += until(at, " ,)");
                if (!*at || *at == ')')
                    break;
            }
        } else if (starts(t, "inset(")) {
            int32_t v = 0;
            uint16_t unit;
            nothing = read_length(skip(t + 6), &v, &unit) && unit == U_PCT && v >= 50000;
        } else if (starts(t, "circle(0") || starts(t, "polygon(0 0,0 0")) {
            nothing = true;
        }
        put(p, P_clip, V_WORD, 0, nothing);
        return true;
    }
    case K_FLEX:
        return put_flex(p, from, t);
    case K_FLOW:
        for (int i = 0; i < n; i++)
            if (!put_words_of(p, P_flex_direction, word[i]) && !put_words_of(p, P_flex_wrap, word[i]))
                return false;
        return true;
    case K_FONT:
        return put_font(p, from, t);
    case K_FAMILY:
        put(p, P_font_family, V_WORD, 0, family_fixed(t));
        return true;
    case K_SIZE:
        return put_size(p, from, word[0], len[0]);
    case K_WEIGHT:
        if (weight_of(t) < 0)
            return false;
        put(p, P_font_weight, V_WORD, 0, weight_of(t));
        return true;
    case K_GAP: {
        const int k = n > 1 ? 1 : 0;
        return put_length(p, from, P_row_gap, word[0], len[0]) &&
               put_length(p, from, P_column_gap, word[k], len[k]);
    }
    case K_TEMPLATE: {
        const char *columns = to_one(t, "/"), *areas = t + until(t, "\"'");
        put_name(p, P_grid_template_columns, *columns ? skip(columns + 1) : "",
                 *columns ? (uint32_t)strlen(skip(columns + 1)) : 0);
        put_name(p, P_grid_template_areas, areas, (uint32_t)(columns > areas ? columns - areas : 0));
        return true;
    }
    case K_AREA: {
        /* row / column / row's end / column's end, or a name for all */
        char text[2][80];
        const char *part[4] = { t, NULL, NULL, NULL };
        int many = 1;
        for (const char *at = t; many < 4 && *(at = to_one(at, "/")); )
            part[many++] = at = skip(at + 1);
        for (int i = 0; i < 2; i++) {
            const char *a = many > i ? part[i] : many == 1 ? t : "auto", *b = many > i + 2 ? part[i + 2] : NULL;
            snprintf(text[i], sizeof(text[i]), "%.*s%s%.*s", (int)SMALLER(until(a, "/"), 30u), a,
                     b ? "/" : "", b ? (int)SMALLER(until(b, "/"), 30u) : 0, b ? b : "");
            put_name(p, i ? P_grid_column : P_grid_row, text[i], (uint32_t)strlen(text[i]));
        }
        return true;
    }
    case K_LINE:
        return put_length(p, from, property, word[0], len[0]);
    case K_LIST:
        for (int i = 0; i < n; i++) {
            const int v = find_word(properties[P_list_style_type].words, word[i]);
            if (v >= 0) {
                put(p, P_list_style_type, V_WORD, 0, v);
                return true;
            }
        }
        return true;
    case K_OVER: {
        int v = 0;
        for (int i = 0; i < n; i++)
            v = word_is(word[i], "hidden") || word_is(word[i], "clip") ? LARGER(v, FLOW_HIDDEN) :
                word_is(word[i], "auto") || word_is(word[i], "scroll") ? FLOW_SCROLL : v;
        put(p, property == P_overflow_x ? P_overflow_x : P_overflow_y, V_WORD, 0, v);
        return true;
    }
    case K_PLACE: {
        const int k = n > 1 ? 1 : 0;
        if (property == P_place_content)
            return put_words_of(p, P_justify_content, word[k]);
        put_words_of(p, property == P_place_items ? P_justify_items : P_justify_self, word[k]);
        return put_words_of(p, property == P_place_items ? P_align_items : P_align_self, word[0]);
    }
    case K_LINES: {
        int v = 0;
        for (int i = 0; i < n; i++)
            v |= word_is(word[i], "underline") ? S_UNDERLINE : word_is(word[i], "line-through") ? S_STRIKE : 0;
        put(p, P_text_decoration_line, V_WORD, 0, v);
        return true;
    }
    case K_VALIGN: {
        static const char words[] = "baseline=0 top=1 text-top=1 middle=2 bottom=3 text-bottom=3 sub=4 super=5";
        const int v = find_word(words, t);
        int32_t up;
        uint16_t unit;
        if (v < 0 && !read_length(t, &up, &unit))
            return false;
        put(p, P_vertical_align, V_WORD, 0, v < 0 ? V_BASELINE : v);
        return true;
    }
    case K_MOVE:
        put_words(p, from, P_transform, V_CALC, t, all);
        return true;
    default:
        return false;
    }
}

static int property_find(const char *t, uint32_t len)
{
    if (*t == '-' && len > 3) {         /* -webkit-, -moz-, -ms-, -o- */
        const char *end = (const char *)memchr(t + 1, '-', len - 1);
        if (!end)
            return P_NONE;
        len -= (uint32_t)(end + 1 - t);
        t = end + 1;
    }
    int from = 1, end = PROPERTIES;
    while (from < end) {
        const int at = (from + end) / 2;
        const char *own = properties[at].text;
        uint32_t i = 0;
        while (i < len && low(t[i]) == own[i])
            i++;
        if (i == len && !own[i])
            return at;
        if (i < len && low(t[i]) > own[i])
            from = at + 1;
        else
            end = at;
    }
    return P_NONE;
}

/* "name: value" up to `end`, which can be written to */
static void declaration_read(page *p, piece **from, char *t, char *end)
{
    rules *r = p->rules;
    char *value = t;
    while (value < end && *value != ':')
        value++;
    if (value == end)
        return;
    uint32_t len = (uint32_t)(value - t);
    while (len && blank(t[len - 1]))
        len--;
    value++;
    bool important = false;
    while (end > value && blank(end[-1]))
        end--;
    if (end - value > 9 && starts(end - 9, "important")) {
        char *mark = end - 9;
        while (mark > value && blank(mark[-1]))
            mark--;
        if (mark > value && mark[-1] == '!') {
            important = true;
            end = mark - 1;
            while (end > value && blank(end[-1]))
                end--;
        }
    }
    const char was = *end;
    const uint32_t before = r->used;
    *end = 0;
    if (len > 2 && t[0] == '-' && t[1] == '-') {
        const char *v = skip(value);
        put_words(p, from, P_CUSTOM, V_TEXT, v, (uint32_t)strlen(v));
        if (r->used > before)
            r->list[before].unit = name_get(p, t, len);
    } else {
        const int property = property_find(t, len);
        if (property && !value_read(p, from, property, value))
            r->used = before;
    }
    *end = was;
    if (important)
        for (uint32_t i = before; i < r->used; i++)
            r->list[i].kind |= V_IMPORTANT;
}

/* ---------------------------------------------------------------- selectors */

/* A name with its escapes resolved. NULL: there is none. */
static const char *read_name(const char *t, char *to, uint32_t size)
{
    uint32_t n = 0;
    const char *const from = t;
    while (in_name(*t)) {
        if (*t == '\\') {
            t++;
            if (hex(*t) >= 0) {
                uint32_t c = 0;
                for (int i = 0; i < 6 && hex(*t) >= 0; i++)
                    c = c << 4 | (uint32_t)hex(*t++);
                if (blank(*t))
                    t++;
                if (n + 5 < size)
                    n = (uint32_t)(net->utf8_put(to + n, c ? c : 0xFFFD) - to);
                continue;
            }
            if (!*t)
                break;
        }
        if (n + 1 < size)
            to[n++] = *t;
        t++;
    }
    to[n] = 0;
    return t == from ? NULL : t;
}

#define MAX_PARTS 48

typedef struct reader { page *p; piece **memory; bool forgiving; int depth; } reader;

static selector *read_selectors(reader *r, const char **at, bool relative);

/* an+b */
static const char *read_nth(const char *t, part *to)
{
    int32_t v = 0;
    t = skip(t);
    to->a = 0;
    to->b = 0;
    if (word_is(t, "odd") || word_is(t, "even")) {
        to->a = 2;
        to->b = low(*t) == 'o';
        t += low(*t) == 'o' ? 3 : 4;
    } else {
        const char *end = read_number(t, &v);
        if (!end) {
            v = *t == '-' ? -1000 : 1000;
            end = t + (*t == '-' || *t == '+');
            if (low(*end) != 'n')
                return NULL;
        }
        t = end;
        if (low(*t) == 'n') {
            to->a = (int16_t)(v / 1000);
            t = skip(t + 1);
            if (*t == '+' || *t == '-') {
                const bool minus = *t == '-';
                t = read_number(skip(t + 1), &v);
                if (!t)
                    return NULL;
                to->b = (int16_t)(minus ? -(v / 1000) : v / 1000);
            }
        } else {
            to->b = (int16_t)(v / 1000);
        }
    }
    return to_one(t, ")");
}

/* :what, ::what. NULL: it is not known. */
static const char *read_pseudo(reader *r, const char *t, part *to, selector *s, int weight[3], int *more)
{
    static const struct { char name[16]; uint8_t state; } states[] = {
        { "root", S_ROOT }, { "link", S_LINK_ANY }, { "any-link", S_LINK_ANY },
        { "checked", S_CHECKED }, { "disabled", S_DISABLED }, { "enabled", S_ENABLED },
        { "empty", S_EMPTY }, { "defined", S_DEFINED }, { "visited", S_NEVER }, { "hover", S_NEVER },
        { "focus", S_NEVER }, { "active", S_NEVER }, { "target", S_NEVER }, { "focus-within", S_NEVER },
        { "focus-visible", S_NEVER }, { "read-only", S_NEVER }, { "read-write", S_NEVER },
        { "required", S_NEVER }, { "optional", S_NEVER }, { "valid", S_NEVER }, { "invalid", S_NEVER },
        { "indeterminate", S_NEVER }, { "default", S_NEVER }, { "in-range", S_NEVER },
        { "out-of-range", S_NEVER }, { "autofill", S_NEVER }, { "fullscreen", S_NEVER },
        { "modal", S_NEVER }, { "open", S_NEVER }, { "popover-open", S_NEVER }, { "host", S_NEVER },
        { "user-invalid", S_NEVER }, { "user-valid", S_NEVER }, { "target-within", S_NEVER }
    };
    static const struct { char name[17]; uint8_t kind, a, b, own; } places[] = {
        { "first-child", PART_NTH, 0, 1, 0 }, { "last-child", PART_NTH_LAST, 0, 1, 0 },
        { "only-child", PART_NTH, 0, 1, 2 }, { "first-of-type", PART_NTH, 0, 1, 1 },
        { "last-of-type", PART_NTH_LAST, 0, 1, 1 }, { "only-of-type", PART_NTH, 0, 1, 3 },
        { "nth-child", PART_NTH, 9, 0, 0 }, { "nth-last-child", PART_NTH_LAST, 9, 0, 0 },
        { "nth-of-type", PART_NTH, 9, 0, 1 }, { "nth-last-of-type", PART_NTH_LAST, 9, 0, 1 }
    };
    char name[64];
    const bool two = t[1] == ':';
    t = read_name(t + 1 + two, name, sizeof(name));
    if (!t)
        return NULL;
    for (char *c = name; *c; c++)
        *c = low(*c);
    if (two || !strcmp(name, "before") || !strcmp(name, "after") || !strcmp(name, "first-line") ||
        !strcmp(name, "first-letter")) {
        s->pseudo = !strcmp(name, "before") ? 1 : !strcmp(name, "after") ? 2 : 3;
        weight[2]++;
        return *t == '(' ? beyond(t) : t;
    }
    for (unsigned i = 0; i < sizeof(states) / sizeof(states[0]); i++)
        if (!strcmp(name, states[i].name)) {
            to->kind = PART_STATE;
            to->op = states[i].state;
            weight[1]++;
            *more = 1;
            return *t == '(' ? beyond(t) : t;
        }
    if (!strcmp(name, "scope")) {
        to->kind = PART_SCOPE;
        weight[1]++;
        *more = 1;
        return t;
    }
    for (unsigned i = 0; i < sizeof(places) / sizeof(places[0]); i++)
        if (!strcmp(name, places[i].name)) {
            to->kind = places[i].kind;
            to->name = places[i].own & 1;
            to->a = places[i].a;
            to->b = places[i].b;
            weight[1]++;
            *more = 1;
            if (places[i].own & 2) {
                to[1] = to[0];
                to[1].kind = PART_NTH_LAST;
                *more = 2;
            }
            if (places[i].a) {
                t = *t == '(' ? read_nth(t + 1, to) : NULL;
                return t && *t ? t + 1 : NULL;
            }
            return t;
        }
    const bool not = !strcmp(name, "not"), where = !strcmp(name, "where"), has = !strcmp(name, "has");
    if (*t == '(' && r->depth < 6 && (not || where || has || !strcmp(name, "is") ||
        !strcmp(name, "matches") || !strcmp(name, "any") || !strcmp(name, "-webkit-any"))) {
        const bool before = r->forgiving;
        t++;
        r->depth++;
        r->forgiving = !not && !has;
        to->kind = not ? PART_NOT : has ? PART_HAS : PART_IS;
        r->p->rules->has |= has;
        to->list = read_selectors(r, &t, has);
        r->forgiving = before;
        r->depth--;
        if (*t != ')' || (!to->list && (not || has)))
            return NULL;
        uint16_t most = 0;
        for (const selector *l = to->list; l && !where; l = l->next)
            most = LARGER(most, l->weight);
        weight[0] += most >> 10;
        weight[1] += most >> 5 & 31;
        weight[2] += most & 31;
        *more = 1;
        return t + 1;
    }
    if (*t == '(' && (!strcmp(name, "lang") || !strcmp(name, "dir") || !strcmp(name, "host") ||
                      !strcmp(name, "state") || !strcmp(name, "host-context"))) {
        to->kind = PART_STATE;
        to->op = S_NEVER;
        *more = 1;
        return beyond(t);
    }
    if (!strncmp(name, "-webkit-", 8) || !strncmp(name, "-moz-", 5) || !strncmp(name, "-ms-", 4)) {
        to->kind = PART_STATE;
        to->op = S_NEVER;
        *more = 1;
        return *t == '(' ? beyond(t) : t;
    }
    return NULL;
}

/* One, up to a comma or the end. NULL: it is wrong. */
static selector *read_selector(reader *r, const char **at, bool relative)
{
    page *p = r->p;
    part all[MAX_PARTS + 4], *to;
    uint8_t begins[MAX_PARTS + 4];              /* of each compound; before it the combinator */
    int n = 0, compounds = 0, weight[3] = { 0, 0, 0 };
    const char *t = skip(*at);
    char text[256];
    selector *s = (selector *)take(p, r->memory, sizeof(selector));
    if (!s)
        return NULL;
    memset(all, 0, sizeof(all));
    if (relative) {                             /* :has(> x) is :scope > x */
        begins[compounds++] = 0;
        all[n++].kind = PART_SCOPE;
        if (!strchr("+>~", *t) || !*t)
            all[n++].kind = PART_IN;
        else
            all[n++].kind = *t == '>' ? PART_CHILD : *t == '+' ? PART_AFTER : PART_LATER;
        if (*t && strchr("+>~", *t))
            t = skip(t + 1);
    }
    for (;;) {
        const int first = n;
        begins[compounds++] = (uint8_t)n;
        const uint8_t pseudo = s->pseudo;
        for (;;) {                              /* a compound */
            if (n >= MAX_PARTS || compounds >= MAX_PARTS)
                return NULL;
            to = &all[n];
            if (*t == '*') {
                t++;
                if (*t == '|')
                    t++;
                to->kind = PART_STATE;
                to->op = S_ANY;
                n++;
            } else if (*t == '#' || *t == '.') {
                const bool id = *t == '#';
                t = read_name(t + 1, text, sizeof(text));
                if (!t)
                    return NULL;
                to->kind = id ? PART_ID : PART_CLASS;
                to->name = name_get(p, text, (uint32_t)strlen(text));
                weight[id ? 0 : 1]++;
                n++;
            } else if (*t == '[') {
                t = read_name(skip(t + 1), text, sizeof(text));
                if (!t)
                    return NULL;
                for (char *c = text; *c; c++)
                    *c = low(*c);
                to->kind = PART_ATTRIBUTE;
                to->name = name_get(p, text, (uint32_t)strlen(text));
                p->rules->attributes[to->name >> 5 & 7] |= 1u << (to->name & 31);
                t = skip(t);
                if (*t != ']') {
                    if (*t != '=' && t[1] != '=')
                        return NULL;
                    to->op = (uint8_t)*t;
                    t = skip(t + (*t == '=' ? 1 : 2));
                    if (*t == '"' || *t == '\'') {
                        const char *end = beyond(t);
                        const uint32_t len = (uint32_t)(end - t) - 2;
                        if (end - t < 2 || end[-1] != *t)
                            return NULL;
                        char *own = (char *)take(p, r->memory, len + 1);
                        if (!own)
                            return NULL;
                        uint32_t k = 0;
                        for (const char *c = t + 1; c < end - 1; c++) {
                            if (*c == '\\' && c + 1 < end - 1)
                                c++;
                            own[k++] = *c;
                        }
                        to->value = own;
                        t = skip(end);
                    } else {
                        t = read_name(t, text, sizeof(text));
                        if (!t)
                            return NULL;
                        to->value = take_text(p, r->memory, text, (uint32_t)strlen(text));
                        t = skip(t);
                    }
                    if (!to->value)
                        return NULL;
                    if (low(*t) == 'i' || low(*t) == 's') {
                        to->op |= low(*t) == 'i' ? 0x80 : 0;
                        t = skip(t + 1);
                    }
                    if (to->name == N_type)
                        to->op |= 0x80;
                }
                if (*t != ']')
                    return NULL;
                t++;
                weight[1]++;
                n++;
            } else if (*t == ':') {
                int more = 0;
                t = read_pseudo(r, t, to, s, weight, &more);
                if (!t)
                    return NULL;
                n += more;
            } else if (in_name(*t) && n == first) {
                t = read_name(t, text, sizeof(text));
                for (char *c = text; *c; c++)
                    *c = low(*c);
                if (!t)
                    return NULL;
                if (*t == '|') {                /* svg|a */
                    t++;
                    continue;
                }
                to->kind = PART_NAME;
                to->name = name_get(p, text, (uint32_t)strlen(text));
                weight[2]++;
                n++;
            } else {
                break;
            }
        }
        if (n == first) {
            if (s->pseudo == pseudo)
                return NULL;                    /* nothing at all */
            all[n].kind = PART_STATE;
            all[n++].op = S_ANY;
        }
        const bool gap = blank(*t) || (*t == '/' && t[1] == '*');
        t = skip(t);
        if (!*t || *t == ',' || *t == ')' || *t == '{')
            break;
        to = &all[n++];
        if (*t == '>' || *t == '+' || *t == '~') {
            to->kind = *t == '>' ? PART_CHILD : *t == '+' ? PART_AFTER : PART_LATER;
            while (*t == '>')                   /* >>>: old, it was for the inside */
                t++;
            t = skip(t + (*t == '+' || *t == '~'));
        } else if (gap) {
            to->kind = PART_IN;
        } else {
            return NULL;
        }
        if (to->kind == PART_AFTER || to->kind == PART_LATER)
            p->rules->brothers = true;
    }
    /* The last element in front: that is where the looking begins */
    s->parts = (part *)take(p, r->memory, (uint32_t)(n + 1) * sizeof(part));
    if (!s->parts)
        return NULL;
    to = s->parts;
    for (int c = compounds - 1; c >= 0; c--) {
        const int from = begins[c], end = c + 1 < compounds ? begins[c + 1] - 1 : n;
        memcpy(to, &all[from], (size_t)(end - from) * sizeof(part));
        to += end - from;
        if (c)
            *to++ = all[from - 1];
    }
    to->kind = PART_END;
    for (int i = 0; i < n; i++)
        if (all[i].kind == PART_NTH || all[i].kind == PART_NTH_LAST ||
            (all[i].kind == PART_STATE && all[i].op == S_EMPTY))
            p->rules->brothers = true;
    s->weight = (uint16_t)(SMALLER(weight[0], 31) << 10 | SMALLER(weight[1], 31) << 5 | SMALLER(weight[2], 31));
    *at = t;
    return s;
}

static selector *read_selectors(reader *r, const char **at, bool relative)
{
    selector *first = NULL, **to = &first;
    const char *t = *at;
    for (;;) {
        const char *from = t;
        selector *s = read_selector(r, &t, relative);
        if (s) {
            *to = s;
            to = &s->next;
        } else if (r->forgiving) {
            t = to_one(from, ",)");
        } else {
            return NULL;
        }
        if (*t != ',')
            break;
        t++;
    }
    *at = t;
    return first;
}

selector *selector_read(page *p, const char *text)
{
    piece *memory = NULL;
    const bool brothers = p->rules->brothers, has = p->rules->has;
    reader r = { p, &memory, false, 0 };
    selector *s = read_selectors(&r, &text, false);
    p->rules->brothers = brothers;
    p->rules->has = has;
    if (!s || *text) {
        pieces_drop(p, &memory);
        return NULL;
    }
    s->memory = memory;
    return s;
}

void selector_drop(page *p, selector *s)
{
    piece *memory = s->memory;                  /* it is in it itself */
    pieces_drop(p, &memory);
}

/* ------------------------------------------------- what a selector fits */

static node *beside(const node *n, bool before)
{
    do
        n = before ? n->prev : n->next;
    while (n && n->type != ELEMENT);
    return (node *)n;
}

static bool value_fits(const char *v, const part *s)
{
    const char *want = s->value;
    const size_t n = strlen(want), len = strlen(v);
    const bool any_case = (s->op & 0x80) != 0;
    size_t from = 0, end = len;
    const int op = s->op & 0x7F;
    if (op == '=')
        return any_case ? same_text(v, want) : !strcmp(v, want);
    if (!n || (len < n))
        return false;
    if (op == '^' || op == '|')
        end = n;
    else if (op == '$')
        from = len - n;
    for (; from + n <= end; from++) {
        size_t i = 0;
        while (i < n && (v[from + i] == want[i] || (any_case && low(v[from + i]) == low(want[i]))))
            i++;
        if (i < n)
            continue;
        if (op == '|')
            return !v[n] || v[n] == '-';
        if (op != '~' || ((!from || blank(v[from - 1])) && (!v[from + n] || blank(v[from + n]))))
            return true;
    }
    return false;
}

static bool state_fits(page *p, int state, const node *n)
{
    switch (state) {
    case S_ANY: case S_DEFINED:
        return true;
    case S_ROOT:
        return n == p->html;
    case S_LINK_ANY:
        return (n->name == N_a || n->name == N_area) && attribute_get(n, N_href);
    case S_CHECKED:
        return n->x && n->x->f && n->x->f->on;
    case S_DISABLED:
        return n->x && n->x->f && field_off(n->x->f);
    case S_ENABLED:
        return n->x && n->x->f && !field_off(n->x->f);
    case S_EMPTY:
        for (const node *c = n->first; c; c = c->next)
            if (c->type == ELEMENT || (c->type == TEXT && c->len))
                return false;
        return true;
    default:
        return false;
    }
}

static bool fits(page *p, const part *s, const node *n, const node *scope)
{
    for (;; s++) {
        if (s->kind == PART_SCOPE) {
            if (n != (scope ? scope : p->html) && !(n->type != ELEMENT && n == scope))
                return false;
            continue;
        }
        if (s->kind == PART_END)
            return true;
        if (n->type != ELEMENT && s->kind < PART_END)
            return false;
        switch (s->kind) {
        case PART_NAME:
            if (n->name != s->name)
                return false;
            break;
        case PART_ID:
            if (!n->name_count || n->names[0] != s->name)
                return false;
            break;
        case PART_CLASS:
            if (!has_class(n, s->name))
                return false;
            break;
        case PART_ATTRIBUTE: {
            const char *v = attribute_get(n, s->name);
            if (!v || (s->op && !value_fits(v, s)))
                return false;
            break;
        }
        case PART_NOT:
            if (selector_fits(p, s->list, n, scope))
                return false;
            break;
        case PART_IS:
            if (!s->list || !selector_fits(p, s->list, n, scope))
                return false;
            break;
        case PART_HAS: {
            const selector *l = s->list;
            bool found = false;
            for (; l && !found; l = l->next) {
                const part *last = l->parts;
                while (last[1].kind != PART_END)
                    last++;
                /* x > :scope or x + :scope, read from its end */
                if (last > l->parts && (last[-1].kind == PART_AFTER || last[-1].kind == PART_LATER)) {
                    for (const node *b = n->next; b && !found; b = b->next)
                        for (const node *c = b; c && !found; c = next_node(b, c))
                            found = c->type == ELEMENT && fits(p, l->parts, c, n);
                } else {
                    for (const node *c = n->first; c && !found; c = next_node(n, c))
                        found = c->type == ELEMENT && fits(p, l->parts, c, n);
                }
            }
            if (!found)
                return false;
            break;
        }
        case PART_NTH:
        case PART_NTH_LAST: {
            int at = 1;
            for (const node *b = beside(n, s->kind == PART_NTH); b; b = beside(b, s->kind == PART_NTH))
                at += !s->name || b->name == n->name;
            at -= s->b;
            if (s->a ? at % s->a || at / s->a < 0 : at)
                return false;
            break;
        }
        case PART_STATE:
            if (!state_fits(p, s->op, n))
                return false;
            break;
        case PART_IN:
            for (n = n->parent; n; n = n->parent)
                if (fits(p, s + 1, n, scope))
                    return true;
            return false;
        case PART_CHILD:
            n = n->parent;
            if (!n)
                return false;
            break;
        case PART_AFTER:
            n = beside(n, true);
            if (!n)
                return false;
            break;
        case PART_LATER:
            for (n = beside(n, true); n; n = beside(n, true))
                if (fits(p, s + 1, n, scope))
                    return true;
            return false;
        default:
            return false;
        }
    }
}

bool selector_fits(page *p, const selector *s, const node *n, const node *scope)
{
    for (; s; s = s->next)
        if (!s->pseudo && fits(p, s->parts, n, scope))
            return true;
    return false;
}

/* ----------------------------------------------------------- @media and such */

/* One thing in brackets: 1 yes, 0 no */
typedef bool (*leaf)(page *p, const char *t);

/* `a and (b or not (c))`, up to a comma or the end. What is in brackets and
 * begins with others goes the same way. */
static bool condition(page *p, const char **at, leaf ask, int depth)
{
    char text[200];
    const char *t = skip(*at);
    bool all = true, any = false, turn = false, now, first = true, or = false;
    while (*t && *t != ',' && *t != ')') {
        if (*t == '(') {
            const char *in = skip(t + 1), *end = beyond(t);
            if ((*in == '(' || word_is(in, "not")) && depth < 8) {
                now = condition(p, &in, ask, depth + 1);
            } else {
                const uint32_t n = SMALLER((uint32_t)(end - in) - (end > in), sizeof(text) - 1);
                memcpy(text, in, n);
                text[n] = 0;
                now = ask(p, text);
            }
            t = end;
        } else if (word_is(t, "not")) {
            turn = !turn;
            t = skip(t + 3);
            if (*t != '(' && depth < 8) {   /* not screen and (...): all of it */
                const bool v = condition(p, &t, ask, depth + 1);
                *at = t;
                return !v;
            }
            continue;
        } else if (word_is(t, "and") || word_is(t, "only")) {
            t = skip(t + (low(*t) == 'a' ? 3 : 4));
            continue;
        } else if (word_is(t, "or")) {
            or = true;
            t = skip(t + 2);
            continue;
        } else if (in_name(*t)) {       /* a kind of media, or selector(...) */
            now = word_is(t, "all") || word_is(t, "screen") || starts(t, "selector(");
            while (in_name(*t))
                t++;
            if (*t == '(')
                t = beyond(t);
        } else {
            now = false;
            t = beyond(t);
        }
        now = now != turn;
        turn = false;
        all = all && now;
        any = any || now;
        first = false;
        t = skip(t);
    }
    *at = t;
    return first || (or ? any : all);
}

/* Compares, op: '<', '>' or '=' and, with or_equal, both */
static bool compare(int64_t a, int op, bool or_equal, int64_t b)
{
    return op == '<' ? a < b || (or_equal && a == b) : op == '>' ? a > b || (or_equal && a == b) : a == b;
}

static bool feature_value(page *p, const char *t, int64_t *v)
{
    int32_t n;
    uint16_t unit;
    int64_t under;
    if (!read_length(t, &n, &unit))
        return false;
    *v = unit == U_EM || unit == U_REM ? (int64_t)n * 16 : unit == U_VW ? (int64_t)n * p->view / 100 : n;
    while (*t && *t != '/' && *t != '<' && *t != '>')
        t++;
    if (*t == '/' && feature_value(p, skip(t + 1), &under) && under)    /* 16/9 */
        *v = *v * 1000 / under;
    return true;
}

static bool feature(page *p, const char *t)
{
    static const struct { char name[24], value[16]; } known[] = {
        { "orientation", "" }, { "prefers-color-scheme", "light" }, { "prefers-reduced-motion", "reduce" },
        { "hover", "hover" }, { "any-hover", "hover" }, { "pointer", "fine" }, { "any-pointer", "fine" },
        { "display-mode", "browser" }, { "forced-colors", "none" }, { "color", "" },
        { "prefers-contrast", "no-preference" }, { "update", "fast" }, { "overflow-block", "scroll" }
    };
    const int64_t width = (int64_t)p->view * 1000, height = (int64_t)p->view_h * 1000;
    const char *colon = t + until(t, ":<>=");
    int64_t v;
    t = skip(t);
    if (*colon == '<' || *colon == '>' || *colon == '=') {
        /* width >= 600px, 400px <= width < 700px */
        const bool number = !in_name(*t) || (*t >= '0' && *t <= '9');
        const char *rest = colon;
        bool ok = true;
        const char *what = number ? skip(colon + (colon[1] == '=' ? 2 : 1)) : t;
        const int64_t own = starts(what, "width") || starts(what, "inline-size") ? width :
                            starts(what, "height") ? height :
                            starts(what, "aspect-ratio") && height ? width * 1000 / height : -1;
        if (own < 0)
            return false;
        if (number) {
            if (!feature_value(p, t, &v))
                return false;
            ok = compare(v, *colon, colon[1] == '=', own);
            rest = what + until(what, "<>=");
        }
        if (*rest) {
            if (!feature_value(p, skip(rest + (rest[1] == '=' ? 2 : 1)), &v))
                return false;
            ok = ok && compare(own, *rest, rest[1] == '=', v);
        }
        return ok;
    }
    const char *value = *colon ? skip(colon + 1) : NULL;
    int op = '=';
    if (starts(t, "-webkit-"))
        t += 8;
    if (starts(t, "min-") || starts(t, "max-")) {
        op = low(t[1]) == 'i' ? '>' : '<';
        t += 4;
    }
    const int64_t own = word_is(t, "width") || word_is(t, "device-width") ? width :
                        word_is(t, "height") || word_is(t, "device-height") ? height :
                        word_is(t, "aspect-ratio") && height ? width * 1000 / height :
                        word_is(t, "resolution") || word_is(t, "device-pixel-ratio") ? 1000 : -1;
    if (own >= 0) {
        if (!value)
            return true;
        if (own == 1000 && starts(t, "resolution")) {
            int32_t n;
            const char *unit = read_number(value, &n);
            if (!unit)
                return false;
            return compare(starts(unit, "dpi") ? 96000 : 1000, op, true, n);
        }
        return feature_value(p, value, &v) && compare(own, op, true, v);
    }
    if (word_is(t, "orientation"))
        return !value || word_is(value, width > height ? "landscape" : "portrait");
    if (word_is(t, "scripting"))
        return word_is(value ? value : "enabled", p->scripts_on ? "enabled" : "none");
    for (unsigned i = 0; i < sizeof(known) / sizeof(known[0]); i++)
        if (word_is(t, known[i].name))
            return !value || !known[i].value[0] || word_is(value, known[i].value);
    return false;
}

static int property_find(const char *t, uint32_t len);

static bool supported(page *p, const char *t)
{
    const uint32_t len = until(t, ":");
    if (!t[len])
        return false;
    if (t[0] == '-' && t[1] == '-')
        return true;
    const int property = property_find(t, len);
    const uint32_t before = p->rules->used;
    const bool ok = property && value_read(p, &p->rules->scratch, property, t + len + 1);
    p->rules->used = before;
    return ok;
}

bool style_knows(const char *t, uint32_t len) { return property_find(t, len) != P_NONE; }

/* A value for the property that a script gives. It may be one that is not used
 * here: a script may want to read it again. */
bool style_takes(page *p, const char *what, const char *value)
{
    const int property = property_find(what, (uint32_t)strlen(what));
    if (!property || (what[0] == '-' && what[1] == '-') || find_text(value, "var("))
        return true;
    const uint32_t before = p->rules->used;
    const bool ok = value_read(p, &p->rules->scratch, property, value);
    p->rules->used = before;
    return ok;
}

/* CSS.supports() */
bool style_supports(page *p, const char *text)
{
    const char *t = skip(text);
    if (*t != '(' && !word_is(t, "not") && !word_is(t, "selector"))
        return supported(p, t);
    char *own = keep(p, t, (uint32_t)strlen(t));
    t = own;
    const bool ok = own && condition(p, &t, supported, 0);
    pool_put(p->mem, own);
    return ok;
}

bool media_fits(page *p, const char *t)
{
    t = skip(t);
    if (!*t)
        return true;
    for (;;) {
        if (condition(p, &t, feature, 0))
            return true;
        t = to_one(t, ",");
        if (!*t)
            return false;
        t++;
    }
}

/* --------------------------------------------------------------- the sheets */

static sheet *sheet_new(page *p, node *n, sheet *before)
{
    sheet *s = (sheet *)pool_clear(p->mem, sizeof(sheet)), **at = &p->sheets;
    if (!s)
        return NULL;
    s->n = n;
    while (*at && *at != before)
        at = &(*at)->next;
    s->next = *at;
    *at = s;
    return s;
}

static void sheet_free(page *p, sheet *s)
{
    pieces_drop(p, &s->memory);
    pool_put(p->mem, s->url);
    pool_put(p->mem, s->full);
    pool_put(p->mem, s->media);
    pool_put(p->mem, s);
}

static void sheet_drop(page *p, sheet *s);

/* Those that it has as @import */
static void sheet_drop_parts(page *p, const sheet *s)
{
    for (sheet **at = &p->sheets; *at; )
        if ((*at)->of == s) {
            sheet_drop(p, *at);
            at = &p->sheets;
        } else {
            at = &(*at)->next;
        }
}

/* It goes, with those that it has as @import */
static void sheet_drop(page *p, sheet *s)
{
    sheet_drop_parts(p, s);
    for (sheet **at = &p->sheets; *at; at = &(*at)->next)
        if (*at == s) {
            *at = s->next;
            break;
        }
    sheet_free(p, s);
}

static bool is_never(const selector *s)
{
    for (const part *a = s->parts; a->kind != PART_END; a++)
        if (a->kind == PART_STATE && a->op == S_NEVER)
            return true;
    return s->pseudo == 3;
}

/* What the element must have: the id, a class, or its name; 0: it can be any */
static name key_of(const selector *s)
{
    name key = 0;
    int best = 0;
    for (const part *a = s->parts; a->kind < PART_END; a++) {
        const int now = a->kind == PART_ID ? 3 : a->kind == PART_CLASS ? 2 : a->kind == PART_NAME ? 1 : 0;
        if (now > best) {
            best = now;
            key = a->name;
        }
    }
    return key;
}

/* The declarations from `from` on in the list are those of the selectors */
static void rule_add(page *p, sheet *s, const selector *list, uint32_t from, const media *when)
{
    rules *r = p->rules;
    const uint32_t count = SMALLER(r->used - from, 65535u);
    const declaration *own = NULL;
    r->used = from;
    if (!count)
        return;
    for (; list; list = list->next) {
        if (is_never(list))
            continue;
        if (!own) {
            declaration *d = (declaration *)take(p, &s->memory, count * sizeof(declaration));
            if (!d)
                return;
            memcpy(d, r->list + from, count * sizeof(declaration));
            own = d;
        }
        rule *u = (rule *)take(p, &s->memory, sizeof(rule));
        if (!u)
            return;
        u->s = list;
        u->d = own;
        u->count = (uint16_t)count;
        u->when = when;
        u->sheet = s;
        u->key = key_of(list);
        if (s->last_rule)
            s->last_rule->next = u;
        else
            s->rules = u;
        s->last_rule = u;
    }
}

typedef struct outer {          /* the rule that is around another one */
    const selector *list;
    const char *text;
    int depth;
} outer;

static void read_rules(page *p, sheet *s, char **at, const media *when, const outer *of);

static void read_import(page *p, sheet *s, const char *t)
{
    const char *end;
    if (s->of && s->of->of && s->of->of->of)
        return;                         /* one in another in another ... */
    t = skip(t);
    if (starts(t, "url(")) {
        t = skip(t + 4);
        end = *t == '"' || *t == '\'' ? beyond(t) - 1 : t + until(t, " )");
    } else {
        end = beyond(t) - 1;
    }
    t += *t == '"' || *t == '\'';
    sheet *i = end > t ? sheet_new(p, s->n, s) : NULL;
    if (!i)
        return;
    i->of = s;
    i->url = keep(p, t, (uint32_t)(end - t));
    while (*end && !blank(*end) && *end != ';')
        end++;
    end = skip(end);
    while (starts(end, "layer") || starts(end, "supports(")) {
        while (in_name(*end))
            end++;
        end = skip(*end == '(' ? beyond(end) : end);
    }
    if (*end)
        i->media = keep(p, end, (uint32_t)strlen(end));
}

static void at_rule(page *p, sheet *s, char **at, const media *when, const outer *of)
{
    char *t = *at + 1, *const stop = (char *)to_one(t, "{;}");
    const char was = *stop;
    const bool is_media = word_is(t, "media"), container = word_is(t, "container");
    if (was != '{') {
        if (word_is(t, "import")) {
            *stop = 0;
            read_import(p, s, t + 6);
            *stop = was;
        }
        *at = stop + (was == ';');
        return;
    }
    *at = stop + 1;
    if (is_media || container) {
        *stop = 0;
        const char *what = t + (is_media ? 5 : until(t, "("));
        media *m = (media *)take(p, &s->memory, sizeof(media));
        const char *text = m ? take_text(p, &s->memory, what, (uint32_t)strlen(what)) : NULL;
        if (text) {
            m->outer = when;
            m->text = text;
            m->next = s->all_media;
            s->all_media = m;
            read_rules(p, s, at, m, of);
            return;
        }
    } else if (word_is(t, "supports")) {
        const char *what = t + 8;
        *stop = 0;
        const bool ok = condition(p, &what, supported, 0);
        *stop = was;
        if (ok) {
            read_rules(p, s, at, when, of);
            return;
        }
    } else if (word_is(t, "layer")) {
        read_rules(p, s, at, when, of);
        return;
    }
    *stop = was;
    *at = (char *)beyond(stop);
}

/* `& > b` in `a`: `:is(a) > b`; `b` in it: `:is(a) b` */
static const char *inner_text(page *p, piece **from, const char *of, const char *t)
{
    const uint32_t len = (uint32_t)strlen(of), own = (uint32_t)strlen(t);
    uint32_t many = 1, n = 0;
    for (const char *c = t; *c; c++)
        many += *c == '&' || *c == ',';
    char *to = own < 4000 && len < 4000 && many < 50 ?
               (char *)take(p, from, own + many * (len + 6) + 1) : NULL;
    if (!to)
        return NULL;
    while (*t) {
        const char *end = to_one(t, ",");
        bool mark = memchr(t, '&', (size_t)(end - t)) == NULL;
        while (t < end || mark) {
            if (!mark && *t != '&') {
                to[n++] = *t++;
                continue;
            }
            memcpy(to + n, ":is(", 4);
            memcpy(to + n + 4, of, len);
            n += len + 4;
            to[n++] = ')';
            if (mark)
                to[n++] = ' ';
            else
                t++;
            mark = false;
        }
        if (*t)
            to[n++] = *t++;
    }
    to[n] = 0;
    return to;
}

/* Up to the '}' that ends them. of: the rule they stand in, else NULL. */
static void read_rules(page *p, sheet *s, char **at, const media *when, const outer *of)
{
    rules *r = p->rules;
    uint32_t from = r->used;
    char *t = *at;
    for (;;) {
        t = (char *)skip(t);
        if (*t == ';' || *t == ',') {
            t++;
            continue;
        }
        if (!*t)
            break;
        if (*t == '}') {
            t++;
            break;
        }
        if (!strncmp(t, "<!--", 4) || !strncmp(t, "-->", 3)) {
            t += *t == '<' ? 4 : 3;
            continue;
        }
        if (*t == '@') {
            if (of && r->used > from)
                rule_add(p, s, of->list, from, when);
            from = r->used;
            at_rule(p, s, &t, when, of);
            continue;
        }
        char *stop = (char *)to_one(t, !of ? "{" : t[0] == '-' && t[1] == '-' ? ";}" : "{;}");
        if (*stop != '{') {
            if (of)
                declaration_read(p, &s->memory, t, stop);
            t = stop + (*stop == ';');
            if (!of)
                break;
            continue;
        }
        if (of && r->used > from)
            rule_add(p, s, of->list, from, when);
        from = r->used;
        *stop = 0;
        outer now = { NULL, t, of ? of->depth + 1 : 0 };
        if (of)
            now.text = of->depth < 8 ? inner_text(p, &s->memory, of->text, t) : NULL;
        if (now.text) {
            reader all = { p, &s->memory, false, 0 };
            const char *c = now.text;
            now.list = read_selectors(&all, &c, false);
            if (*skip(c))
                now.list = NULL;
        }
        if (now.list) {
            t = stop + 1;
            read_rules(p, s, &t, when, &now);   /* now.text stays: it is before it */
        } else {
            *stop = '{';
            t = (char *)beyond(stop);
        }
    }
    if (of && r->used > from)
        rule_add(p, s, of->list, from, when);
    r->used = from;
    *at = t;
}

/* The text is written to */
static void sheet_read(page *p, sheet *s, char *text)
{
    char *t = text;
    if (!strncmp(t, "\xEF\xBB\xBF", 3))
        t += 3;
    while (*t)                          /* a '}' too many ends nothing */
        read_rules(p, s, &t, NULL, NULL);
    s->state = SHEET_READY;
}

void sheet_changed(page *p)
{
    p->rules->dirty = true;
    restyle(p, p->root);
}

static bool sheet_is_link(const node *n)
{
    const char *rel = attribute_get(n, N_rel);
    return is(n, N_link) && rel && find_text(rel, "stylesheet") && !find_text(rel, "alternate") &&
           attribute_get(n, N_href) && *attribute_get(n, N_href) && !attribute_get(n, N_disabled);
}

void element_sheets(page *p, node *n)
{
    sheet *old = p->sheets, *before = NULL;
    const char *type = attribute_get(n, N_type), *media = attribute_get(n, N_media);
    while (old && (old->n != n || old->of))
        old = old->next;
    if (old) {
        /* An attribute that says nothing new */
        const char *href = attribute_get(n, N_href);
        if (n->name == N_link && in_document(n) && sheet_is_link(n) && old->url && !strcmp(href, old->url)) {
            pool_put(p->mem, old->media);
            old->media = media ? keep(p, media, (uint32_t)strlen(media)) : NULL;
            sheet_changed(p);
            return;
        }
        sheet_drop(p, old);
        sheet_changed(p);
    }
    if (!in_document(n) || !p->styles_on || (n->name == N_link && !sheet_is_link(n)) ||
        (type && *type && !find_text(type, "css")))
        return;
    for (node *m = next_beyond(p->root, n); m && !before; m = next_node(p->root, m))
        if (is(m, N_style) || is(m, N_link))
            for (before = p->sheets; before && before->n != m; before = before->next) {}
    sheet *s = sheet_new(p, n, before);
    if (!s)
        return;
    if (media)
        s->media = keep(p, media, (uint32_t)strlen(media));
    if (n->name == N_link) {
        s->url = keep(p, attribute_get(n, N_href), (uint32_t)strlen(attribute_get(n, N_href)));
        return;
    }
    uint32_t len;
    char *text = text_of(p, n, &len);
    if (text)
        sheet_read(p, s, text);
    pool_put(p->mem, text);
    s->state = SHEET_READY;
    sheet_changed(p);
}

sheet *page_sheet(page *p)
{
    for (sheet *s = p->sheets; s; s = s->next)
        if (s->state == SHEET_WAITS && s->url &&
            (!s->media || media_fits(p, s->media) ||
             (p->scripts_on && s->n && attribute_get(s->n, N_onload))))     /* which sets another medium */
            return s;
    return NULL;
}

void page_sheets(page *p, int *here, int *count)
{
    *here = *count = 0;
    for (const sheet *s = p->sheets; s; s = s->next)
        if (s->url && (s->state != SHEET_WAITS || !s->media || media_fits(p, s->media))) {
            ++*count;
            *here += s->state != SHEET_WAITS;
        }
}

node *sheet_tell(page *p, bool *good)
{
    for (sheet *s = p->sheets; s; s = s->next)
        if (s->n && !s->of && !s->told && s->state != SHEET_WAITS && s->n->name == N_link) {
            s->told = true;
            *good = s->state == SHEET_READY;
            return s->n;
        }
    return NULL;
}

void sheet_ready(page *p, sheet *s, const char *text, uint32_t len, const char *from)
{
    sheet *there = p->sheets;
    while (there && there != s)
        there = there->next;
    if (!there)                         /* a script has taken it away */
        return;
    s->state = SHEET_FAILED;
    s->full = from ? keep(p, from, (uint32_t)strlen(from)) : NULL;
    char *own = text ? keep(p, text, len) : NULL;
    if (!own)
        return;
    p->css_from = s->full;
    sheet_read(p, s, own);
    p->css_from = NULL;
    pool_put(p->mem, own);
    sheet_changed(p);
}

/* CSSStyleSheet.insertRule() and the like: others for <style>, whose text stays */
void sheet_rules(page *p, node *n, const char *text, uint32_t len)
{
    sheet *s = p->sheets;
    while (s && (s->n != n || s->of))
        s = s->next;
    if (!s && in_document(n) && p->styles_on) {
        element_sheets(p, n);           /* it was not CSS, or there was no memory */
        for (s = p->sheets; s && (s->n != n || s->of); s = s->next) {}
    }
    char *own = s ? keep(p, text, len) : NULL;
    if (!own)
        return;
    sheet_drop_parts(p, s);
    pieces_drop(p, &s->memory);
    s->memory = NULL;
    s->rules = s->last_rule = NULL;
    s->all_media = NULL;
    s->order = 0;
    sheet_read(p, s, own);
    pool_put(p->mem, own);
    sheet_changed(p);
}

/* ----------------------------------------------- the rules for an element */

/* The browser's own */
static const char browser_text[] =
    "html,body,address,article,aside,blockquote,center,dd,details,dialog,dir,div,dl,dt,fieldset,"
    "figcaption,figure,footer,form,h1,h2,h3,h4,h5,h6,header,hgroup,hr,legend,main,menu,nav,ol,optgroup,"
    "p,pre,search,section,summary,ul,frameset,plaintext,xmp{display:block}"
    "head,script,style,title,meta,link,base,template,param,source,track,datalist,area,map>area,"
    "noembed,noframes,rp,option,optgroup,canvas,audio,video,object,embed{display:none}svg{overflow:hidden}"
    "body{margin:8px}"
    "p,dl{margin:1em 0}ul,ol,menu,dir{margin:1em 0;padding-left:32px}ul ul,ul ol,ol ul,ol ol{margin:0}"
    "blockquote,figure{margin:1em 32px}dd{margin-left:32px}pre,xmp,plaintext,listing{margin:1em 0;"
    "white-space:pre;font-family:monospace}li{display:list-item}"
    "ul,menu,dir{list-style-type:disc}ul ul,ol ul{list-style-type:circle}ul ul ul,ol ul ul,ul ol ul,"
    "ol ol ul{list-style-type:square}ol{list-style-type:decimal}"
    "h1,h2,h3,h4,h5,h6{font-weight:bold}h1{font-size:2em;margin:.67em 0}h2{font-size:1.5em;margin:.83em 0}"
    "h3{font-size:1.17em;margin:1em 0}h4{margin:1.33em 0}h5{font-size:.83em;margin:1.67em 0}"
    "h6{font-size:.67em;margin:2.33em 0}"
    "b,strong,th,summary{font-weight:bold}i,em,cite,var,dfn,address{font-style:italic}"
    "tt,code,kbd,samp{font-family:monospace}u,ins{text-decoration:underline}"
    "s,strike,del{text-decoration:line-through}small{font-size:smaller}big{font-size:larger}"
    "sub{vertical-align:sub;font-size:smaller}sup{vertical-align:super;font-size:smaller}"
    "nobr{white-space:nowrap}mark{background:#ff0;color:#000}center{text-align:-webkit-center}"
    "a:link{color:#0000ee;text-decoration:underline;cursor:pointer}"
    "q::before{content:open-quote}q::after{content:close-quote}"
    "hr{border:1px inset;margin:.5em 0;color:gray}fieldset{border:1px solid silver;padding:6px 10px;margin:0 2px}"
    "legend{width:fit-content;padding:0 2px}"
    "table{display:table;border-spacing:2px;text-indent:0;box-sizing:border-box}caption{display:table-caption;"
    "text-align:center}tr{display:table-row;vertical-align:inherit}thead,tbody,tfoot{display:table-row-group;"
    "vertical-align:middle}col,colgroup{display:table-column}td,th{display:table-cell;padding:1px;"
    "vertical-align:inherit}th{text-align:center}"
    "input,select,textarea,button{display:inline-block;color:#000;font-size:15px;font-weight:normal;"
    "font-style:normal;line-height:normal;text-align:left;text-transform:none;white-space:normal;"
    "text-indent:0;margin:1px;border:1px solid gray;background:#fff;padding:1px 3px;cursor:auto}"
    "input[type=checkbox],input[type=radio]{border:0;padding:0;background:none;margin:2px 3px}"
    "button,input[type=submit],input[type=reset],input[type=button],input[type=file]{border:2px outset #c0c0c0;"
    "background:#c0c0c0;padding:1px 6px;text-align:center;box-sizing:border-box}"
    "input[type=hidden],input[type=color],input[type=range]{display:none}textarea{vertical-align:bottom}"
    "input[type=image]{cursor:pointer;margin:0;border:0;padding:0;background:none}"
    "iframe{display:inline-block;border:1px solid silver;padding:2px 4px}frame{display:block;margin:4px 0}"
    "progress,meter{display:inline-block}label{cursor:default}summary{cursor:pointer}"
    "details:not([open])>:not(summary){display:none}dialog:not([open]),[hidden]{display:none}"
    "dialog{position:absolute;left:0;right:0;width:fit-content;margin:auto;padding:1em;border:2px solid;"
    "background:#fff}";

typedef struct hit { const rule *r; uint64_t key; } hit;

static bool all_fit(const media *m)
{
    for (; m; m = m->outer)
        if (!m->on)
            return false;
    return true;
}

/* The rules of all the sheets by what their elements must have */
static void rules_build(page *p)
{
    rules *r = p->rules;
    uint32_t order = 0;
    memset(r->bucket, 0, sizeof(r->bucket));
    r->others = NULL;
    r->variables = NULL;
    pieces_drop(p, &r->kept);
    r->dirty = false;
    r->view = false;
    r->view_w = p->view;
    r->view_h = p->view_h;
    for (sheet *s = r->browser; s; s = s == r->browser ? p->sheets : s->next) {
        for (media *m = s->all_media; m; m = m->next)
            m->on = media_fits(p, m->text);
        if (s->state != SHEET_READY || (s->media && !media_fits(p, s->media)))
            continue;
        for (rule *u = s->rules; u; u = u->next) {
            u->order = ++order;
            if (!all_fit(u->when))
                continue;
            rule **to = u->key ? &r->bucket[u->key & (BUCKETS - 1)] : &r->others;
            u->same = *to;
            *to = u;
        }
    }
    p->root->flags |= F_RESTYLE;
}

/* Does another size of the window change something? */
static bool view_matters(page *p)
{
    if (p->rules->view)
        return true;
    for (sheet *s = p->sheets; s; s = s->next) {
        if (s->media && s->state == SHEET_READY)
            return true;
        for (media *m = s->all_media; m; m = m->next)
            if (m->on != media_fits(p, m->text))
                return true;
    }
    return false;
}

static void hits_of(page *p, node *n, const rule *u, name key)
{
    rules *r = p->rules;
    for (; u; u = u->same) {
        if (u->key != key || !fits(p, u->s->parts, n, NULL))
            continue;
        if (r->hit_count == r->hit_room) {
            const uint32_t room = r->hit_room ? r->hit_room * 2 : 64;
            hit *more = (hit *)pool_resize(p->mem, r->hits, room * sizeof(hit));
            if (!more)
                return;
            r->hits = more;
            r->hit_room = room;
        }
        const uint64_t k = (uint64_t)(u->sheet != r->browser) << 48 | (uint64_t)u->s->weight << 32 | u->order;
        uint32_t i = r->hit_count++;
        while (i && r->hits[i - 1].key > k) {
            r->hits[i] = r->hits[i - 1];
            i--;
        }
        r->hits[i].r = u;
        r->hits[i].key = k;
    }
}

static void hits_find(page *p, node *n)
{
    rules *r = p->rules;
    r->hit_count = 0;
    hits_of(p, n, r->others, 0);
    hits_of(p, n, r->bucket[n->name & (BUCKETS - 1)], n->name);
    for (int i = 0; i < n->name_count; i++) {
        const name k = n->names[i];
        bool before = !k || k == n->name;
        for (int j = 0; j < i && !before; j++)
            before = n->names[j] == k;
        if (!before)
            hits_of(p, n, r->bucket[k & (BUCKETS - 1)], k);
    }
}

/* ------------------------------------------------------------- the variables */

typedef struct look {
    page *p;
    node *n;
    const style *up;
    const box *up_box;
    style s;
    box b;
    uint8_t kinds[4];           /* of the border */
    uint32_t border[4];
    uint32_t colour, back, fill;
    bool has_fill, text_only;   /* background-clip: text */
    bool moving;                /* it has an animation */
    int opacity;                /* 0..255 */
    trim t;
    name content;
} look;

#define CURRENT     0xFFFFFFFEu         /* the colour of the text */

static const char *variable(const look *k, name what)
{
    const rules *r = k->p->rules;
    for (uint32_t i = r->own_count; i--; )
        if (r->own[i].name == what)
            return r->own[i].text;
    /* Those of the element itself since variables_make(), before it what is around it */
    for (const variables *v = k->s.own; v; v = v->outer)
        for (uint32_t from = 0, end = v->count; from < end; ) {
            const uint32_t at = (from + end) / 2;
            if (v->v[at].name == what)
                return v->v[at].text;
            if (v->v[at].name < what)
                from = at + 1;
            else
                end = at;
        }
    return NULL;
}

typedef struct text { char *t; uint32_t used, room; } text;

static bool text_put(page *p, text *to, const char *t, uint32_t len)
{
    if (to->used + len + 1 > to->room) {
        const uint32_t room = to->used + len + 256;
        char *more = room > 40000 ? NULL : (char *)take(p, &p->rules->scratch, room);
        if (!more)
            return false;
        if (to->used)
            memcpy(more, to->t, to->used);
        to->t = more;
        to->room = room;
    }
    memcpy(to->t + to->used, t, len);
    to->used += len;
    to->t[to->used] = 0;
    return true;
}

/* With each var() replaced. False: one of them has no value. */
static bool expand(look *k, const char *t, const char *end, text *to, int depth)
{
    page *p = k->p;
    if (depth > 12)
        return false;
    while (t < end) {
        const char *v = t;
        while (v < end && !(*v == 'v' && end - v > 4 && !strncmp(v, "var(", 4) && (v == t || !in_name(v[-1]))))
            v++;
        if (!text_put(p, to, t, (uint32_t)(v - t)))
            return false;
        if (v >= end)
            return true;
        const char *what = skip(v + 4), *close = beyond(v + 3) - 1;
        if (close > end)
            close = end;
        uint32_t len = 0;
        while (what + len < close && in_name(what[len]))
            len++;
        const char *own = variable(k, name_find(p, what, len)), *other = skip(what + len);
        const uint32_t before = to->used;
        if (!own || !expand(k, own, own + strlen(own), to, depth + 1)) {
            to->used = before;
            if (*other != ',' || other >= close || !expand(k, other + 1, close, to, depth + 1))
                return false;
        }
        t = close + 1;
    }
    return true;
}

static void variable_add(look *k, name what, const char *t)
{
    rules *r = k->p->rules;
    for (uint32_t i = 0; i < r->own_count; i++)
        if (r->own[i].name == what) {
            r->own[i].text = t;
            return;
        }
    if (r->own_count == r->own_room) {
        const uint32_t room = r->own_room ? r->own_room * 2 : 64;
        struct own *more = (struct own *)pool_resize(k->p->mem, r->own, room * sizeof(struct own));
        if (!more)
            return;
        r->own = more;
        r->own_room = room;
    }
    r->own[r->own_count].name = what;
    r->own[r->own_count++].text = t;
}

/* The element's own as a list by name; the list that is there already, if it
 * says the same */
static void variables_make(look *k)
{
    page *p = k->p;
    rules *r = p->rules;
    const uint32_t count = r->own_count;
    uint32_t left = 0;
    if (!count)
        return;
    /* What they refer to counts here, not where they are used */
    const char **ready = (const char **)take(p, &r->scratch, count * sizeof(char *));
    if (!ready)
        return;
    for (uint32_t i = 0; i < count; i++) {
        const char *t = r->own[i].text;
        ready[i] = t;
        if (find_text(t, "var(")) {
            text to = { NULL, 0, 0 };
            ready[i] = expand(k, t, t + strlen(t), &to, 0) ? to.t : NULL;
        }
    }
    r->own_count = 0;                   /* variable() looks outside then */
    for (uint32_t i = 0; i < count; i++) {
        const char *outside = variable(k, r->own[i].name);
        if (!ready[i] || (outside && !strcmp(outside, ready[i])))
            continue;
        const struct own one = { r->own[i].name, ready[i] };
        uint32_t at = left++;
        while (at && r->own[at - 1].name > one.name) {
            r->own[at] = r->own[at - 1];
            at--;
        }
        r->own[at] = one;
    }
    if (!left)
        return;
    for (const variables *v = r->variables; v; v = v->next) {
        uint32_t i = 0;
        if (v->outer != k->up->own || v->count != left)
            continue;
        while (i < left && v->v[i].name == r->own[i].name && !strcmp(v->v[i].text, r->own[i].text))
            i++;
        if (i == left) {
            k->s.own = v;
            return;
        }
    }
    variables *v = (variables *)take(p, &r->kept, (uint32_t)(sizeof(variables) + left * sizeof(v->v[0])));
    if (!v)
        return;
    v->outer = k->up->own;
    for (uint32_t i = 0; i < left; i++) {
        v->v[i].name = r->own[i].name;
        v->v[i].text = take_text(p, &r->kept, r->own[i].text, (uint32_t)strlen(r->own[i].text));
        if (!v->v[i].text)
            return;
    }
    v->count = left;
    v->next = r->variables;
    r->variables = v;
    k->s.own = v;
}

/* ------------------------------------------------------------ what they mean */

static int16_t fit16(int64_t v) { return (int16_t)(v < -32767 ? -32767 : v > 32767 ? 32767 : v); }

/* In thousandths of a pixel */
static int64_t in_pixels(look *k, int32_t v, uint16_t unit, int em)
{
    page *p = k->p;
    switch (unit) {
    case U_EM:
        return (int64_t)v * em;
    case U_REM:
        return (int64_t)v * (k->n == p->html ? k->s.em : p->styles[p->html->style].em);
    case U_VW: case U_VH: case U_VMIN: case U_VMAX: {
        const int a = p->view, b = p->view_h;
        p->rules->view = true;
        return (int64_t)v * (unit == U_VW ? a : unit == U_VH ? b : unit == U_VMIN ? SMALLER(a, b) :
                             LARGER(a, b)) / 100;
    }
    default:
        return v;
    }
}

static int rounded(int64_t v) { return (int)((v + (v < 0 ? -500 : 500)) / 1000); }

typedef struct sum { int64_t px, pct; bool plain; } sum;        /* thousandths; plain: no unit */

static const char *calc_sum(look *k, const char *t, sum *to, int em, int depth);

static bool sum_less(const look *k, const sum *a, const sum *b)
{
    const int view = k->p->view;        /* near enough for what is around it */
    return a->px + a->pct * view / 100 < b->px + b->pct * view / 100;
}

static const char *calc_one(look *k, const char *t, sum *to, int em, int depth)
{
    int32_t v;
    uint16_t unit;
    const sum none = { 0, 0, true };
    *to = none;
    t = skip(t);
    if (depth > 12)
        return NULL;
    if (*t == '-' && t[1] == '(') {
        t = calc_one(k, t + 1, to, em, depth + 1);
        to->px = -to->px;
        to->pct = -to->pct;
        return t;
    }
    if (*t == '(' || starts(t, "calc(") || starts(t, "-webkit-calc(")) {
        t = calc_sum(k, t + until(t, "(") + 1, to, em, depth + 1);
        t = t ? skip(t) : NULL;
        return t && *t == ')' ? t + 1 : NULL;
    }
    if (starts(t, "min(") || starts(t, "max(") || starts(t, "clamp(")) {
        const bool clamps = low(*t) == 'c', least = low(t[1]) == 'i';
        sum all[3];
        int n = 0;
        t += until(t, "(") + 1;
        for (;;) {
            sum one;
            t = calc_sum(k, t, &one, em, depth + 1);
            if (!t)
                return NULL;
            t = skip(t);
            if (clamps && n < 3)
                all[n] = one;
            else if (!n || (least ? sum_less(k, &one, to) : sum_less(k, to, &one)))
                *to = one;
            n++;
            if (*t != ',')
                break;
            t++;
        }
        if (clamps) {
            if (n != 3)
                return NULL;
            *to = sum_less(k, &all[2], &all[1]) ? all[2] : all[1];
            if (sum_less(k, to, &all[0]))
                *to = all[0];
        }
        return *t == ')' ? t + 1 : NULL;
    }
    if (starts(t, "env("))
        return beyond(t + 3);
    if (!read_length(t, &v, &unit))
        return NULL;
    if (unit == U_PCT) {
        to->pct = v;
        to->plain = false;
    } else {
        to->px = in_pixels(k, v, unit, em);
        to->plain = unit == U_NONE;
    }
    t = read_number(t, &v);
    while (in_name(*t) || *t == '%')
        t++;
    return t;
}

static const char *calc_product(look *k, const char *t, sum *to, int em, int depth)
{
    t = calc_one(k, t, to, em, depth);
    while (t) {
        sum b;
        t = skip(t);
        const char op = *t;
        if (op != '*' && op != '/')
            break;
        t = calc_one(k, t + 1, &b, em, depth);
        if (!t)
            return NULL;
        if (op == '/') {
            if (!b.px)
                return NULL;
            to->px = to->px * 1000 / b.px;
            to->pct = to->pct * 1000 / b.px;
        } else {
            const sum a = to->plain ? *to : b, c = to->plain ? b : *to;
            to->px = c.px * a.px / 1000;
            to->pct = c.pct * a.px / 1000;
            to->plain = c.plain;
        }
    }
    return t;
}

static const char *calc_sum(look *k, const char *t, sum *to, int em, int depth)
{
    t = calc_product(k, t, to, em, depth);
    while (t) {
        sum b;
        t = skip(t);
        const char op = *t;
        if (op != '+' && op != '-')
            break;
        t = calc_product(k, t + 1, &b, em, depth);
        if (!t)
            return NULL;
        to->px += op == '+' ? b.px : -b.px;
        to->pct += op == '+' ? b.pct : -b.pct;
        to->plain = to->plain && b.plain;
    }
    return t;
}

static length length_of(look *k, const declaration *d)
{
    length to = { AUTO, 0 };
    const int kind = d->kind & ~V_IMPORTANT;
    if (kind == V_LENGTH && d->unit == U_PCT) {
        to.px = 0;
        to.pct = fit16(d->v / 10);
    } else if (kind == V_AUTO) {
        to.pct = (int16_t)d->v;
    } else if (kind == V_LENGTH) {
        to.px = fit16(rounded(in_pixels(k, d->v, d->unit, k->s.em)));
    } else if (kind == V_CALC) {
        sum s;
        if (calc_sum(k, d->t, &s, k->s.em, 0)) {
            to.px = fit16(rounded(s.px));
            to.pct = fit16(s.pct / 10);
        }
    }
    return to;
}

static length no_less(length v)         /* it cannot be negative */
{
    if (v.px != AUTO && v.px < 0 && !v.pct)
        v.px = 0;
    return v;
}

/* px, without per cent; AUTO: 0 */
static int plain_length(look *k, const declaration *d)
{
    const length v = length_of(k, d);
    return v.px == AUTO ? 0 : v.px + v.pct * 16 / 10000;
}

/* translate(), and scale(0), for which there is nothing to see */
static void move_read(look *k, const char *t)
{
    const length none = { 0, 0 };
    k->b.move_x = k->b.move_y = none;
    k->t.turn = 0;
    while (*(t = skip(t))) {
        const char *in = t + until(t, "("), *end = beyond(in);
        int32_t v;
        if (*in && starts(t, "rotate") && (low(t[6]) == 'z' || t[6] == '(')) {
            const char *const unit = read_number(skip(in + 1), &v);
            const float turn = !unit ? 0 : (float)v / 1000 * (starts(unit, "turn") ? 360 : starts(unit, "rad") ?
                               57.29578f : starts(unit, "grad") ? 0.9f : 1);
            k->t.turn = (int16_t)((k->t.turn + (int)(turn < 0 ? turn - 0.5f : turn + 0.5f)) % 360);
            t = end;
            continue;
        }
        sum a = { 0, 0, true }, b = a;
        const char *next = *in ? calc_sum(k, in + 1, &a, k->s.em, 0) : NULL;
        const bool second = next && *(next = skip(next)) == ',' && calc_sum(k, next + 1, &b, k->s.em, 0);
        const length x = { fit16(rounded(a.px)), fit16(a.pct / 10) },
                     y = { fit16(rounded(b.px)), fit16(b.pct / 10) };
        if (next && starts(t, "translate")) {
            if (low(t[9]) == 'y')
                k->b.move_y = x;
            else if (low(t[9]) != 'z')
                k->b.move_x = x;
            if (second && low(t[9]) != 'y')
                k->b.move_y = y;
            if (k->t.turn) {            /* it goes the other way, too */
                const double a = k->t.turn * 0.0174532925;
                const float dx = (float)k->b.move_x.px, dy = (float)k->b.move_y.px;
                k->b.move_x.px = fit16(rounded(dx * (float)cos(a) - dy * (float)sin(a)));
                k->b.move_y.px = fit16(rounded(dx * (float)sin(a) + dy * (float)cos(a)));
            }
        } else if (next && starts(t, "scale") && !a.px) {
            k->b.clipped = 1;
        }
        t = end;
    }
}

static const style first_style = { NULL, RGB(0, 0, 0), RGB(255, 255, 255), 16, 0, 0, 0, 0, 0, 0, 0, 0, 0, 255, 0, 0 };
#define NOTHING { AUTO, 0 }
#define ZERO    { 0, 0 }
static const box first_box = {
    D_INLINE, 0, 0, 0, 0, 0, 0, 0, NOTHING, NOTHING, NOTHING, NOTHING, NOTHING, NOTHING,
    { ZERO, ZERO, ZERO, ZERO }, { ZERO, ZERO, ZERO, ZERO }, { NOTHING, NOTHING, NOTHING, NOTHING },
    { 0, 0, 0, 0 }, { 0, 0, 0, 0 }, NO_COLOUR, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 100, NOTHING, ZERO, ZERO, ZERO, ZERO,
    0, 0, 0, 0, 0, 0, 0
};
static const trim first_trim = {
    0, 0, ZERO, ZERO, ZERO, ZERO, 0, PAINT_UNSET, PAINT_UNSET, -1, 0, BACK_AUTO, 3, FIT_NONE, 0, { 0, 0, 0, 0 },
    0, 50, 50
};

/* The properties that others depend on */
static bool early(int property)
{
    return property == P_font_size || property == P_color || property == P_font || property == P_font_family;
}

static uint32_t colour_of(const declaration *d, uint32_t current)
{
    return (d->kind & ~V_IMPORTANT) == V_COLOUR ? (uint32_t)d->v : current;
}

/* Per cent, 0..100; pixels: at one side or the other */
static uint8_t part_of(look *k, const declaration *d)
{
    const length v = length_of(k, d);
    return (uint8_t)(v.px == AUTO ? 50 : v.pct > 0 ? SMALLER(v.pct / 100, 100) : 0);
}

/* Of a corner: pixels, 200 or less, or 200 + per cent of the box */
static uint8_t radius_of(look *k, const declaration *d)
{
    const length v = length_of(k, d);
    if (v.px == AUTO)
        return 0;
    return (uint8_t)(v.pct > 0 ? 200 + SMALLER(v.pct / 100, 50) : clamp(v.px, 200));
}

static void set_from(look *k, int property, const style *s, const box *b);

static void apply_one(look *k, const declaration *d)
{
    style *s = &k->s;
    box *b = &k->b;
    const int kind = d->kind & ~V_IMPORTANT;
    const int v = d->v;
    if (kind == V_INHERIT || kind == V_INITIAL) {
        set_from(k, d->property, kind == V_INHERIT ? k->up : &first_style,
                 kind == V_INHERIT ? k->up_box : &first_box);
        return;
    }
#define SET_FLAG(flag, on) (s->flags = (uint8_t)((s->flags & ~(flag)) | ((on) ? (flag) : 0)))
    switch (d->property) {
    /* what goes down */
    case P_font_size: {
        int64_t em = 0;
        if (kind == V_CALC) {
            sum all;
            if (!calc_sum(k, d->t, &all, k->up->em, 0))
                return;
            em = all.px + all.pct * k->up->em / 100;
        } else {
            em = d->unit == U_PCT ? (int64_t)d->v * k->up->em / 100 : in_pixels(k, d->v, d->unit, k->up->em);
        }
        s->em = (int16_t)clamp(rounded(em), 1000);
        break;
    }
    case P_font_family:
        s->font = (uint8_t)((s->font & ~FONT_FIXED) | (v ? FONT_FIXED : 0));
        break;
    case P_font_style:
        s->font = (uint8_t)((s->font & ~FONT_ITALIC) | (v ? FONT_ITALIC : 0));
        break;
    case P_font_weight:
        s->font = (uint8_t)((s->font & ~FONT_BOLD) | (v ? FONT_BOLD : 0));
        break;
    case P_color:
        k->colour = colour_of(d, k->up->colour);
        break;
    case P_text_fill_color:
        k->fill = colour_of(d, CURRENT);
        k->has_fill = kind == V_COLOUR;
        break;
    case P_letter_spacing: {
        /* Less than 3/4 of a pixel is not seen */
        const int64_t apart = kind == V_LENGTH && d->unit != U_PCT ? in_pixels(k, v, d->unit, s->em) : 0;
        s->apart = (int8_t)(apart < 0 ? -SMALLER((250 - apart) / 1000, 20) : SMALLER((250 + apart) / 1000, 100));
        break;
    }
    case P_line_height:
        if (kind == V_AUTO)
            s->line = 0;
        else if (kind == V_NUMBER)
            s->line = (int16_t)-SMALLER(v / 10, 30000);
        else if (kind == V_LENGTH && d->unit == U_PCT)
            s->line = fit16((int64_t)v * s->em / 100000);
        else if (kind == V_CALC) {
            sum all;
            if (calc_sum(k, d->t, &all, s->em, 0) && all.px >= 0 && all.pct >= 0)
                s->line = all.plain ? (int16_t)-SMALLER(all.px / 10, 30000) :
                          fit16(rounded(all.px + all.pct * s->em / 100));
        } else
            s->line = (int16_t)LARGER(plain_length(k, d), 0);
        break;
    case P_text_align:
        s->align = (uint8_t)(v & 3);
        SET_FLAG(S_BLOCKS, v & 4);
        break;
    case P_text_indent:
        s->indent = fit16(plain_length(k, d));
        break;
    case P_text_transform:
        s->letters = (uint8_t)v;
        break;
    case P_white_space:
        s->space = (uint8_t)v;
        break;
    case P_visibility:
        SET_FLAG(S_HIDDEN, v);
        break;
    case P_cursor:
        SET_FLAG(S_POINTER, v);
        break;
    case P_text_decoration_line:
        s->flags = (uint8_t)((s->flags & ~(S_UNDERLINE | S_STRIKE)) | v);
        break;
    case P_list_style_type:
        s->list = (uint8_t)v;
        break;
    case P_border_spacing:
        s->spacing = fit16(plain_length(k, d));
        break;
    case P_border_collapse:
        SET_FLAG(S_COLLAPSE, v);
        break;
    /* what is only here */
    case P_vertical_align:
        b->valign = (uint8_t)(v > V_BOTTOM ? V_BASELINE : v);
        s->flags = (uint8_t)((s->flags & ~(S_SUB | S_SUP)) | (v == 4 ? S_SUB : v == 5 ? S_SUP : 0));
        break;
    case P_display: b->display = (uint8_t)v; break;
    case P_position: b->position = (uint8_t)v; break;
    case P_float: b->floats = (uint8_t)v; break;
    case P_clear: b->clear = (uint8_t)v; break;
    case P_overflow_y: b->overflow = (uint8_t)v; break;
    case P_overflow_x: if (v && !b->overflow) b->overflow = FLOW_SCROLL; break;
    case P_box_sizing: b->whole = (uint8_t)v; break;
    case P_clip: b->clipped = (uint8_t)v; break;
    case P_width: b->width = no_less(length_of(k, d)); break;
    case P_height: b->height = no_less(length_of(k, d)); break;
    case P_min_width: b->min_w = no_less(length_of(k, d)); break;
    case P_max_width: b->max_w = no_less(length_of(k, d)); break;
    case P_min_height: b->min_h = no_less(length_of(k, d)); break;
    case P_max_height: b->max_h = no_less(length_of(k, d)); break;
    case P_margin_top: case P_margin_block_start: b->margin[TOP] = length_of(k, d); break;
    case P_margin_right: case P_margin_inline_end: b->margin[RIGHT] = length_of(k, d); break;
    case P_margin_bottom: case P_margin_block_end: b->margin[BOTTOM] = length_of(k, d); break;
    case P_margin_left: case P_margin_inline_start: b->margin[LEFT] = length_of(k, d); break;
    case P_padding_top: case P_padding_block_start: b->padding[TOP] = no_less(length_of(k, d)); break;
    case P_padding_right: case P_padding_inline_end: b->padding[RIGHT] = no_less(length_of(k, d)); break;
    case P_padding_bottom: case P_padding_block_end: b->padding[BOTTOM] = no_less(length_of(k, d)); break;
    case P_padding_left: case P_padding_inline_start: b->padding[LEFT] = no_less(length_of(k, d)); break;
    case P_top: b->inset[TOP] = length_of(k, d); break;
    case P_right: case P_inset_inline_end: b->inset[RIGHT] = length_of(k, d); break;
    case P_bottom: b->inset[BOTTOM] = length_of(k, d); break;
    case P_left: case P_inset_inline_start: b->inset[LEFT] = length_of(k, d); break;
    case P_border_top_width: case P_border_right_width: case P_border_bottom_width:
    case P_border_left_width: {
        const int side = d->property == P_border_top_width ? TOP : d->property == P_border_right_width ? RIGHT :
                         d->property == P_border_bottom_width ? BOTTOM : LEFT;
        const int w = plain_length(k, d);
        b->border[side] = (uint8_t)(w <= 0 ? (kind == V_LENGTH && d->v > 0) : SMALLER(w, 255));
        break;
    }
    case P_border_top_style: k->kinds[TOP] = (uint8_t)v; break;
    case P_border_right_style: k->kinds[RIGHT] = (uint8_t)v; break;
    case P_border_bottom_style: k->kinds[BOTTOM] = (uint8_t)v; break;
    case P_border_left_style: k->kinds[LEFT] = (uint8_t)v; break;
    case P_border_top_color: k->border[TOP] = colour_of(d, CURRENT); break;
    case P_border_right_color: k->border[RIGHT] = colour_of(d, CURRENT); break;
    case P_border_bottom_color: k->border[BOTTOM] = colour_of(d, CURRENT); break;
    case P_border_left_color: k->border[LEFT] = colour_of(d, CURRENT); break;
    case P_background_color: k->back = colour_of(d, CURRENT); break;
    case P_background_clip: k->text_only = v != 0; break;
    case P_flex_direction: b->flex = (uint8_t)((b->flex & FLEX_WRAP) | (v == 1 ? FLEX_COLUMN : v == 2 ?
                                     FLEX_REVERSE : v == 3 ? FLEX_COLUMN | FLEX_REVERSE : 0)); break;
    case P_flex_wrap: b->flex = (uint8_t)((b->flex & ~FLEX_WRAP) | v); break;
    case P_grid_auto_flow: b->flex = (uint8_t)v; break;
    case P_flex_grow: b->grow = (uint16_t)clamp(v / 10, 60000); break;
    case P_flex_shrink: b->shrink = (uint16_t)clamp(v / 10, 60000); break;
    case P_flex_basis: b->basis = length_of(k, d); break;
    case P_justify_content: b->justify = (uint8_t)v; break;
    case P_justify_items: b->items_x = (uint8_t)v; break;
    case P_text_overflow: b->dots = (uint8_t)v; break;
    case P_line_clamp: b->most_lines = (uint8_t)(kind == V_NUMBER ? LARGER(0, SMALLER(v / 1000, 200)) : 0); break;
    case P_justify_self: b->self_x = (uint8_t)v; break;
    case P_align_items: b->items = (uint8_t)v; break;
    case P_align_self: b->self = (uint8_t)v; break;
    case P_column_gap: case P_grid_column_gap: b->gap_x = no_less(length_of(k, d)); break;
    case P_row_gap: case P_grid_row_gap: b->gap_y = no_less(length_of(k, d)); break;
    case P_order: b->order = fit16(v / 1000); break;
    case P_z_index: b->z = kind == V_NUMBER ? fit16(v / 1000) : 0; break;
    case P_grid_template_columns: b->columns = (name)v; break;
    case P_grid_template_areas: b->areas = (name)v; break;
    case P_grid_column: case P_grid_column_start: b->column = (name)v; break;
    case P_grid_row: case P_grid_row_start: b->row = (name)v; break;
    case P_content: k->content = (name)v; break;
    case P_transform: move_read(k, d->t); break;
    case P_opacity: k->opacity = clamp(v * 255 / 1000, 255); break;
    case P_animation: case P_animation_name: k->moving = v != 0; break;
    case P_pointer_events: s->on = (uint8_t)((s->on & ~ON_NOTHING) | (v ? ON_NOTHING : 0)); break;
    case P_background_image:
        if (kind == V_COLOUR) {
            k->t.veil = (COLORREF)v;
        } else {
            k->t.image = (name)v;
            k->t.veil = 0;
        }
        break;
    case P_mask_image: k->t.mask = (name)v; break;
    case P_background_size: k->t.back_fit = (uint8_t)v; break;
    case P_background_width: k->t.back_w = no_less(length_of(k, d)); break;
    case P_background_height: k->t.back_h = no_less(length_of(k, d)); break;
    case P_background_position_x: k->t.back_x = length_of(k, d); break;
    case P_background_position_y: k->t.back_y = length_of(k, d); break;
    case P_background_repeat: k->t.repeat = (uint8_t)v; break;
    case P_border_top_left_radius: k->t.radius[0] = radius_of(k, d); break;
    case P_border_top_right_radius: k->t.radius[1] = radius_of(k, d); break;
    case P_border_bottom_right_radius: k->t.radius[2] = radius_of(k, d); break;
    case P_border_bottom_left_radius: k->t.radius[3] = radius_of(k, d); break;
    case P_object_fit: k->t.object_fit = (uint8_t)v; break;
    case P_object_position_x: k->t.object_x = part_of(k, d); break;
    case P_object_position_y: k->t.object_y = part_of(k, d); break;
    case P_aspect_ratio: k->t.ratio = (uint16_t)v; break;
    case P_fill: k->t.fill = (COLORREF)v; break;
    case P_stroke: k->t.stroke = (COLORREF)v; break;
    case P_stroke_width: k->t.stroke_width = (int16_t)clamp(v / 10, 32000); break;
    default: break;
    }
#undef SET_FLAG
}

/* The value that another element has, or that of none at all */
static void set_from(look *k, int property, const style *s, const box *b)
{
    style *to = &k->s;
    box *own = &k->b;
    const trim *const t = b == &first_box ? &first_trim : trim_of(k->p, b);
#define FLAGS(which) (to->flags = (uint8_t)((to->flags & ~(which)) | (s->flags & (which))))
#define FONT(which) (to->font = (uint8_t)((to->font & ~(which)) | (s->font & (which))))
    switch (property) {
    case P_font_size: to->em = s->em; break;
    case P_font_family: FONT(FONT_FIXED); break;
    case P_font_style: FONT(FONT_ITALIC); break;
    case P_font_weight: FONT(FONT_BOLD); break;
    case P_color: k->colour = s->colour; break;
    case P_text_fill_color: k->has_fill = false; break;
    case P_line_height: to->line = s->line; break;
    case P_letter_spacing: to->apart = s->apart; break;
    case P_text_align: to->align = s->align; FLAGS(S_BLOCKS); break;
    case P_text_indent: to->indent = s->indent; break;
    case P_text_transform: to->letters = s->letters; break;
    case P_white_space: to->space = s->space; break;
    case P_visibility: FLAGS(S_HIDDEN); break;
    case P_cursor: FLAGS(S_POINTER); break;
    case P_text_decoration_line: FLAGS(S_UNDERLINE | S_STRIKE); break;
    case P_list_style_type: to->list = s->list; break;
    case P_border_spacing: to->spacing = s->spacing; break;
    case P_border_collapse: FLAGS(S_COLLAPSE); break;
    case P_vertical_align: own->valign = b->valign; FLAGS(S_SUB | S_SUP); break;
    case P_display: own->display = b->display; break;
    case P_position: own->position = b->position; break;
    case P_float: own->floats = b->floats; break;
    case P_clear: own->clear = b->clear; break;
    case P_overflow_x: case P_overflow_y: own->overflow = b->overflow; break;
    case P_box_sizing: own->whole = b->whole; break;
    case P_clip: own->clipped = b->clipped; break;
    case P_width: own->width = b->width; break;
    case P_height: own->height = b->height; break;
    case P_min_width: own->min_w = b->min_w; break;
    case P_max_width: own->max_w = b->max_w; break;
    case P_min_height: own->min_h = b->min_h; break;
    case P_max_height: own->max_h = b->max_h; break;
    case P_margin_top: case P_margin_right: case P_margin_bottom: case P_margin_left: {
        const int i = property == P_margin_top ? TOP : property == P_margin_right ? RIGHT :
                      property == P_margin_bottom ? BOTTOM : LEFT;
        own->margin[i] = b->margin[i];
        break;
    }
    case P_padding_top: case P_padding_right: case P_padding_bottom: case P_padding_left: {
        const int i = property == P_padding_top ? TOP : property == P_padding_right ? RIGHT :
                      property == P_padding_bottom ? BOTTOM : LEFT;
        own->padding[i] = b->padding[i];
        break;
    }
    case P_top: own->inset[TOP] = b->inset[TOP]; break;
    case P_right: own->inset[RIGHT] = b->inset[RIGHT]; break;
    case P_bottom: own->inset[BOTTOM] = b->inset[BOTTOM]; break;
    case P_left: own->inset[LEFT] = b->inset[LEFT]; break;
    case P_border_top_width: case P_border_right_width: case P_border_bottom_width: case P_border_left_width: {
        const int i = property == P_border_top_width ? TOP : property == P_border_right_width ? RIGHT :
                      property == P_border_bottom_width ? BOTTOM : LEFT;
        own->border[i] = b == &first_box ? 3 : b->border[i];
        break;
    }
    case P_border_top_style: k->kinds[TOP] = b->border_kind; break;
    case P_border_right_style: k->kinds[RIGHT] = b->border_kind; break;
    case P_border_bottom_style: k->kinds[BOTTOM] = b->border_kind; break;
    case P_border_left_style: k->kinds[LEFT] = b->border_kind; break;
    case P_border_top_color: k->border[TOP] = b == &first_box ? CURRENT : b->border_colour[TOP]; break;
    case P_border_right_color: k->border[RIGHT] = b == &first_box ? CURRENT : b->border_colour[RIGHT]; break;
    case P_border_bottom_color: k->border[BOTTOM] = b == &first_box ? CURRENT : b->border_colour[BOTTOM]; break;
    case P_border_left_color: k->border[LEFT] = b == &first_box ? CURRENT : b->border_colour[LEFT]; break;
    case P_background_color: k->back = b->back; break;
    case P_background_clip: k->text_only = false; break;
    case P_background_image: k->t.image = t->image; k->t.veil = t->veil; break;
    case P_mask_image: k->t.mask = t->mask; break;
    case P_background_size: k->t.back_fit = t->back_fit; break;
    case P_background_width: k->t.back_w = t->back_w; break;
    case P_background_height: k->t.back_h = t->back_h; break;
    case P_background_position_x: k->t.back_x = t->back_x; break;
    case P_background_position_y: k->t.back_y = t->back_y; break;
    case P_background_repeat: k->t.repeat = t->repeat; break;
    case P_border_top_left_radius: k->t.radius[0] = t->radius[0]; break;
    case P_border_top_right_radius: k->t.radius[1] = t->radius[1]; break;
    case P_border_bottom_right_radius: k->t.radius[2] = t->radius[2]; break;
    case P_border_bottom_left_radius: k->t.radius[3] = t->radius[3]; break;
    case P_object_fit: k->t.object_fit = t->object_fit; break;
    case P_object_position_x: k->t.object_x = t->object_x; break;
    case P_object_position_y: k->t.object_y = t->object_y; break;
    case P_aspect_ratio: k->t.ratio = t->ratio; break;
    case P_fill: k->t.fill = t->fill; break;
    case P_stroke: k->t.stroke = t->stroke; break;
    case P_stroke_width: k->t.stroke_width = t->stroke_width; break;
    case P_opacity: k->opacity = 255; break;
    case P_animation: case P_animation_name: k->moving = false; break;
    case P_pointer_events: to->on = (uint8_t)((to->on & ~ON_NOTHING) | (s->on & ON_NOTHING)); break;
    case P_flex_direction: own->flex = (uint8_t)((own->flex & FLEX_WRAP) | (b->flex & ~FLEX_WRAP)); break;
    case P_flex_wrap: own->flex = (uint8_t)((own->flex & ~FLEX_WRAP) | (b->flex & FLEX_WRAP)); break;
    case P_flex_grow: own->grow = b->grow; break;
    case P_flex_shrink: own->shrink = b->shrink; break;
    case P_flex_basis: own->basis = b->basis; break;
    case P_justify_content: own->justify = b->justify; break;
    case P_justify_items: own->items_x = b->items_x; break;
    case P_text_overflow: own->dots = b->dots; break;
    case P_line_clamp: own->most_lines = b->most_lines; break;
    case P_justify_self: own->self_x = b->self_x; break;
    case P_align_items: own->items = b->items; break;
    case P_align_self: own->self = b->self; break;
    case P_column_gap: own->gap_x = b->gap_x; break;
    case P_row_gap: own->gap_y = b->gap_y; break;
    case P_order: own->order = b->order; break;
    case P_z_index: own->z = b->z; break;
    case P_transform: own->move_x = b->move_x; own->move_y = b->move_y; k->t.turn = t->turn; break;
    case P_grid_template_columns: own->columns = b->columns; break;
    case P_grid_template_areas: own->areas = b->areas; break;
    case P_grid_column: own->column = b->column; break;
    case P_grid_row: own->row = b->row; break;
    case P_content: k->content = 0; break;
    default: break;
    }
#undef FLAGS
#undef FONT
}

static void apply_all(look *k, const declaration *d, uint32_t count, int pass, bool important)
{
    page *p = k->p;
    rules *r = p->rules;
    for (; count; count--, d++) {
        if (((d->kind & V_IMPORTANT) != 0) != important)
            continue;
        if (d->property == P_CUSTOM) {
            if (!pass)
                variable_add(k, d->unit, d->t);
            continue;
        }
        if (!pass || (early(d->property) != (pass == 1) && d->property != P_font))
            continue;
        if ((d->kind & ~V_IMPORTANT) != V_TEXT) {
            apply_one(k, d);
            continue;
        }
        /* With var(): only here it is known what it says */
        text to = { NULL, 0, 0 };
        const uint32_t before = r->used;
        if (expand(k, d->t, d->t + strlen(d->t), &to, 0) && to.t && !find_text(to.t, "var(") &&
            value_read(p, &r->scratch, d->property, to.t))
            for (uint32_t i = before; i < r->used; i++) {
                const declaration one = r->list[i];
                if (early(one.property) == (pass == 1))
                    apply_one(k, &one);
            }
        r->used = before;
    }
}

/* ------------------------------------------- the attributes that are looks */

/* "50%" or "120" */
static length attribute_length(const char *t)
{
    length to = { AUTO, 0 };
    int32_t v;
    t = t ? read_number(skip(t), &v) : NULL;
    if (t && v >= 0) {
        to.px = *t == '%' ? 0 : fit16(v / 1000);
        to.pct = *t == '%' ? fit16(v / 10) : 0;
    }
    return to;
}

static int attribute_pixels(const char *t, int none)
{
    const length v = attribute_length(t);
    return v.px == AUTO || v.pct ? none : v.px;
}

static const node *table_of(const node *n)
{
    while (n && !is(n, N_table))
        n = n->parent;
    return n;
}

static void border_all(look *k, int w, uint8_t kind)
{
    for (int i = 0; i < 4; i++) {
        k->b.border[i] = (uint8_t)SMALLER(w, 255);
        k->kinds[i] = kind;
    }
}

static void hints(look *k, bool first)
{
    static const char aligns[] = "left=1 right=3 center=2 middle=2 justify=1";
    node *n = k->n;
    box *b = &k->b;
    style *s = &k->s;
    const char *t;
    if (first) {
        if (n->name == N_font) {
            static const uint8_t sizes[8] = { 10, 10, 13, 16, 18, 24, 32, 48 };
            if ((t = attribute_get(n, N_size)) != NULL) {
                int32_t v;
                t = skip(t);
                const bool more = *t == '+' || *t == '-';
                if (read_number(t, &v))
                    s->em = sizes[clamp(v / 1000 + (more ? 3 : 0), 7)];
            }
            if ((t = attribute_get(n, N_face)) != NULL && family_fixed(t))
                s->font |= FONT_FIXED;
            if (colour_read(attribute_get(n, N_color)) != NO_COLOUR)
                k->colour = colour_read(attribute_get(n, N_color));
        } else if (n->name == N_body) {
            if (colour_read(attribute_get(n, N_text)) != NO_COLOUR)
                k->colour = colour_read(attribute_get(n, N_text));
            if (colour_read(attribute_get(n, N_link)) != NO_COLOUR)
                k->p->link = colour_read(attribute_get(n, N_link));
        } else if (n->name == N_a && attribute_get(n, N_href)) {
            k->colour = k->p->link;
        } else if (n->name == N_hr && colour_read(attribute_get(n, N_color)) != NO_COLOUR) {
            k->colour = colour_read(attribute_get(n, N_color));
        }
        return;
    }
    if (node_frame(n)) {                /* a page is in it, it is not only a link */
        const bool in_set = n->name == N_frame;
        const char *line = attribute_get(n, N_frameborder);
        for (const node *m = n->parent; in_set && !line && m; m = m->parent)
            line = attribute_get(m, N_frameborder);
        b->width = in_set ? b->width : attribute_length(attribute_get(n, N_width));
        b->height = in_set ? b->height : attribute_length(attribute_get(n, N_height));
        for (int i = 0; i < 4; i++) {
            b->padding[i].px = b->margin[i].px = 0;
            k->border[i] = RGB(192, 192, 192);
        }
        border_all(k, line && (*(line = skip(line)) == '0' || *line == 'n' || *line == 'N') ? 0 : in_set ? 1 : 2,
                   in_set ? BORDER_SOLID : BORDER_IN);
    }
    /* <iframe marginwidth=0>: for the page in it */
    const node *const around = n->name == N_body && n == k->p->body && page_frame(k->p) ? page_frame(k->p)->n : NULL;
    if (n->attribute_count || (around && around->attribute_count)) {
        if ((t = attribute_get(n, N_background)) != NULL && *t &&
            (n->name == N_body || n->name == N_table || n->name == N_td || n->name == N_th || n->name == N_tr))
            k->t.image = name_get(k->p, t, (uint32_t)strlen(t));
        const char *align = attribute_get(n, N_align);
        const int a = align ? find_word(aligns, skip(align)) : -1;
        switch (n->name) {
        case N_img: case N_input: case N_iframe:
            if (n->name == N_img) {
                b->width = attribute_length(attribute_get(n, N_width));
                b->height = attribute_length(attribute_get(n, N_height));
            }
            if (align) {
                if (a == 1 || a == 3)
                    b->floats = (uint8_t)a;
                b->valign = find_text(align, "top") ? V_TOP : find_text(align, "mid") ||
                            find_text(align, "center") ? V_MIDDLE : V_BASELINE;
            }
            if ((t = attribute_get(n, N_border)) != NULL && attribute_pixels(t, 0))
                border_all(k, attribute_pixels(t, 0), 1);
            if ((t = attribute_get(n, N_hspace)) != NULL)
                b->margin[LEFT].px = b->margin[RIGHT].px = (int16_t)attribute_pixels(t, 0);
            if ((t = attribute_get(n, N_vspace)) != NULL)
                b->margin[TOP].px = b->margin[BOTTOM].px = (int16_t)attribute_pixels(t, 0);
            break;
        case N_table:
            b->width = attribute_length(attribute_get(n, N_width));
            b->height = attribute_length(attribute_get(n, N_height));
            if (a == 1 || a == 3) {
                b->floats = (uint8_t)a;
            } else if (a == 2) {
                b->margin[LEFT].px = b->margin[RIGHT].px = AUTO;
            }
            if ((t = attribute_get(n, N_border)) != NULL && attribute_pixels(t, 1))
                border_all(k, attribute_pixels(t, 1), BORDER_OUT);
            if ((t = attribute_get(n, N_cellspacing)) != NULL)
                s->spacing = (int16_t)attribute_pixels(t, 2);
            break;
        case N_svg: case N_canvas: case N_video:
            b->width = attribute_length(attribute_get(n, N_width));
            b->height = attribute_length(attribute_get(n, N_height));
            break;
        case N_td: case N_th:
            b->width = attribute_length(attribute_get(n, N_width));
            b->height = attribute_length(attribute_get(n, N_height));
            if (attribute_get(n, N_nowrap))
                s->space = SPACE_NOWRAP;
            break;
        case N_tr: case N_col:
            b->width = attribute_length(attribute_get(n, N_width));
            b->height = attribute_length(attribute_get(n, N_height));
            break;
        case N_hr:
            b->width = attribute_length(attribute_get(n, N_width));
            b->margin[LEFT].px = a == 1 ? 0 : AUTO;
            b->margin[RIGHT].px = a == 3 ? 0 : AUTO;
            if ((t = attribute_get(n, N_size)) != NULL) {
                const int size = attribute_pixels(t, 2);
                b->height.px = (int16_t)LARGER(size - 2, 0);
                if (size < 2)
                    b->border[BOTTOM] = 0;
            }
            if (attribute_get(n, N_noshade) || attribute_get(n, N_color)) {
                border_all(k, 1, 1);
                k->back = CURRENT;
            }
            break;
        case N_br:
            if ((t = attribute_get(n, N_clear)) != NULL)
                b->clear = find_text(t, "left") ? CLEAR_LEFT : find_text(t, "right") ? CLEAR_RIGHT :
                           CLEAR_LEFT | CLEAR_RIGHT;
            break;
        case N_ol: case N_ul: case N_li:
            if ((t = attribute_get(n, N_type)) != NULL)
                s->list = *t == '1' ? LIST_DECIMAL : *t == 'a' ? LIST_LOWER_ALPHA : *t == 'A' ? LIST_UPPER_ALPHA :
                          *t == 'i' ? LIST_LOWER_ROMAN : *t == 'I' ? LIST_UPPER_ROMAN :
                          same_text(t, "square") ? LIST_SQUARE : same_text(t, "circle") ? LIST_CIRCLE :
                          same_text(t, "none") ? LIST_NONE : same_text(t, "disc") ? LIST_DISC : s->list;
            break;
        case N_body:
            if ((t = attribute_get(n, N_marginwidth)) != NULL || (t = attribute_get(n, N_leftmargin)) != NULL ||
                (t = around ? attribute_get(around, N_marginwidth) : NULL) != NULL)
                b->margin[LEFT].px = b->margin[RIGHT].px = (int16_t)attribute_pixels(t, 8);
            if ((t = attribute_get(n, N_marginheight)) != NULL || (t = attribute_get(n, N_topmargin)) != NULL ||
                (t = around ? attribute_get(around, N_marginheight) : NULL) != NULL)
                b->margin[TOP].px = b->margin[BOTTOM].px = (int16_t)attribute_pixels(t, 8);
            break;
        default:
            break;
        }
        if (a > 0 && n->name != N_img && n->name != N_input && n->name != N_table && n->name != N_hr &&
            n->name != N_iframe && n->name != N_caption) {
            s->align = (uint8_t)a;
            s->flags |= S_BLOCKS;
        }
        if (colour_read(attribute_get(n, N_bgcolor)) != NO_COLOUR)
            k->back = colour_read(attribute_get(n, N_bgcolor));
        if ((t = attribute_get(n, N_valign)) != NULL)
            b->valign = find_text(t, "top") ? V_TOP : find_text(t, "bottom") ? V_BOTTOM :
                        find_text(t, "base") ? V_BASELINE : V_MIDDLE;
    }
    if (n->name == N_td || n->name == N_th) {
        const node *of = table_of(n);
        if (of && (t = attribute_get(of, N_cellpadding)) != NULL)
            for (int i = 0; i < 4; i++)
                b->padding[i].px = (int16_t)attribute_pixels(t, 1);
        if (of && (t = attribute_get(of, N_border)) != NULL && attribute_pixels(t, 1))
            border_all(k, 1, BORDER_IN);
    }
}

/* --------------------------------------------------------- one element's look */

static uint32_t hash_of(const void *data, uint32_t size)
{
    const uint32_t *t = (const uint32_t *)data;
    uint32_t h = size;
    for (size /= 4; size; size--)
        h = (h ^ *t++) * 0x9E3779B1u, h ^= h >> 15;
    return h;
}

/* The number of the record that says the same, or that of a new one. `hash` is
 * a list of numbers + 1, twice as long as the records there is room for. */
static uint16_t record(page *p, void **all, uint32_t *count, uint32_t *room, uint16_t **hash,
                       const void *what, uint32_t size)
{
    if (*count == *room) {
        const uint32_t more = *room ? *room * 2 : 128;
        void *bigger = more > 32768 ? NULL : pool_resize(p->mem, *all, more * size);
        if (!bigger)
            return 0;
        *all = bigger;
        uint16_t *list = (uint16_t *)pool_clear(p->mem, more * 2 * sizeof(uint16_t));
        if (!list)
            return 0;
        pool_put(p->mem, *hash);
        *hash = list;
        *room = more;
        for (uint32_t i = 0; i < *count; i++) {
            uint32_t at = hash_of((uint8_t *)*all + i * size, size) & (more * 2 - 1);
            while (list[at])
                at = (at + 1) & (more * 2 - 1);
            list[at] = (uint16_t)(i + 1);
        }
    }
    uint32_t at = hash_of(what, size) & (*room * 2 - 1);
    while ((*hash)[at]) {
        const uint32_t i = (*hash)[at] - 1u;
        if (!memcmp((uint8_t *)*all + i * size, what, size))
            return (uint16_t)i;
        at = (at + 1) & (*room * 2 - 1);
    }
    memcpy((uint8_t *)*all + *count * size, what, size);
    (*hash)[at] = (uint16_t)(*count + 1);
    return (uint16_t)(*count)++;
}

static uint16_t style_number(page *p, const style *s)
{
    return record(p, (void **)&p->styles, &p->style_count, &p->style_room, &p->style_hash, s, sizeof(style));
}

static uint16_t box_number(page *p, const box *b)
{
    return record(p, (void **)&p->boxes, &p->box_count, &p->box_room, &p->box_hash, b, sizeof(box));
}

static uint16_t trim_number(page *p, const trim *t)
{
    return record(p, (void **)&p->trims, &p->trim_count, &p->trim_room, &p->trim_hash, t, sizeof(trim));
}

/* Nothing looks like anything: the numbers 0 are those of an empty page */
static void looks_reset(page *p)
{
    p->style_count = p->box_count = p->trim_count = 0;
    if (p->trim_hash)
        memset(p->trim_hash, 0, p->trim_room * 2 * sizeof(uint16_t));
    trim_number(p, &first_trim);
    if (p->style_hash)
        memset(p->style_hash, 0, p->style_room * 2 * sizeof(uint16_t));
    if (p->box_hash)
        memset(p->box_hash, 0, p->box_room * 2 * sizeof(uint16_t));
    style first = first_style;
    first.back = p->paper;
    style_number(p, &first);
    box_number(p, &first_box);
    p->measures++;
}

static void scratch_clear(page *p)
{
    piece **at = &p->rules->scratch;
    if (!*at)
        return;
    pieces_drop(p, &(*at)->next);
    if ((*at)->size > 20000)
        pieces_drop(p, at);
    else
        (*at)->used = (sizeof(piece) + 7) & ~7u;
}

static uint8_t as_block(uint8_t display)
{
    switch (display) {
    case D_INLINE: case D_INLINE_BLOCK: case D_ROW: case D_ROWS: case D_CELL: case D_CAPTION: case D_COLUMN:
        return D_BLOCK;
    case D_INLINE_FLEX: return D_FLEX;
    case D_INLINE_GRID: return D_GRID;
    case D_INLINE_TABLE: return D_TABLE;
    default: return display;
    }
}

/* What belongs together, when all has been said */
static void look_end(look *k)
{
    style *s = &k->s;
    box *b = &k->b;
    const COLORREF behind = k->up->back;
    if (k->text_only && k->back != NO_COLOUR) {     /* the text is what shows the background */
        if (!k->has_fill)
            k->colour = k->back;
        else if (k->fill == NO_COLOUR)
            k->fill = k->back;
        k->back = NO_COLOUR;
    }
    if (k->has_fill && k->fill != CURRENT)
        k->colour = k->fill;
    const COLORREF text = blend(k->colour, 0xFFFFFF);
    if (k->back == CURRENT)
        k->back = text;
    if (k->t.image && k->text_only)
        k->t.image = 0;
    if (!k->moving)                     /* it would not end where it does */
        s->seen = (uint8_t)(s->seen * k->opacity / 255);
    b->back = k->back == NO_COLOUR ? NO_COLOUR : blend(k->back, behind);
    s->back = b->back == NO_COLOUR ? behind : b->back;
    if (b->back != NO_COLOUR) {
        /* What is behind is a picture, or not known: that is seen through it */
        const int through = 255 - (int)(255 - (k->back >> 24)) * k->opacity / 255;
        if (through > 8 && (s->on & ON_PICTURE || b->position == POS_ABSOLUTE || b->position == POS_FIXED)) {
            k->t.see = (uint8_t)through;
            b->back = k->back & 0xFFFFFFu;
        } else {
            s->on &= (uint8_t)~ON_PICTURE;
        }
    }
    if (k->t.image) {
        uint32_t c;
        const char *const t = name_text(k->p, k->t.image);
        if (!is_gradient(t))
            s->on |= ON_PICTURE;
        else if (colour_in(t + until(t, "(") + 1, &c) && c != NO_COLOUR)
            s->back = blend(c, s->back);
    }
    s->colour = k->colour == NO_COLOUR ? s->back : blend(k->colour, s->back);
    b->border_kind = 0;
    for (int i = 0; i < 4; i++) {
        const uint32_t c = k->border[i];
        if (!k->kinds[i])
            b->border[i] = 0;
        b->border_kind = LARGER(b->border_kind, b->border[i] ? k->kinds[i] : 0);
        b->border_colour[i] = !b->border[i] ? 0 : c == CURRENT ? s->colour :
                              c == NO_COLOUR ? s->back : blend(c, behind);
    }
    s->font = (uint8_t)((s->font & ~15) | font_index(s->em));
    if (b->position == POS_ABSOLUTE || b->position == POS_FIXED)
        b->floats = 0;
    if (b->display != D_NONE && b->display != D_CONTENTS) {
        const uint8_t up = k->up_box->display;
        const bool item = up == D_FLEX || up == D_INLINE_FLEX || up == D_GRID || up == D_INLINE_GRID;
        if (item)
            b->floats = 0;
        if (b->floats || b->position == POS_ABSOLUTE || b->position == POS_FIXED || item ||
            k->n == k->p->html)
            b->display = as_block(b->display);
    }
    if (b->display == D_TABLE && s->flags & S_BLOCKS) {
        s->align = ALIGN_NONE;
        s->flags &= (uint8_t)~S_BLOCKS;
    }
    b->trim = memcmp(&k->t, &first_trim, sizeof(trim)) ? trim_number(k->p, &k->t) : 0;
}

/* ::before, ::after: a node like the others with a text in it */
static void pseudo_make(look *k, node **at)
{
    page *p = k->p;
    const char *t = name_text(p, k->content);
    char out[300];
    uint32_t n = 0;
    if (!k->content || word_is(t, "none") || word_is(t, "normal") || k->b.display == D_NONE) {
        pseudo_drop(p, at);
        return;
    }
    while (*(t = skip(t)) && *t != '/') {
        const char *end = beyond(t);
        if (*t == '"' || *t == '\'') {
            for (t++; t < end - 1 && n < sizeof(out) - 6; t++) {
                if (*t != '\\') {
                    out[n++] = *t;
                    continue;
                }
                uint32_t c = 0;
                int i = 0;
                for (; i < 6 && hex(t[1]) >= 0; i++)
                    c = c << 4 | (uint32_t)hex(*++t);
                if (!i)
                    c = (uint8_t)*++t;
                else if (blank(t[1]))
                    t++;
                n = (uint32_t)(net->utf8_put(out + n, c ? c : 0xFFFD) - out);
            }
        } else if (starts(t, "attr(")) {
            const char *what = skip(t + 5);
            uint32_t len = 0;
            while (in_name(what[len]))
                len++;
            const char *v = attribute_get(k->n, name_find(p, what, len));
            const uint32_t size = v ? SMALLER((uint32_t)strlen(v), (uint32_t)sizeof(out) - 6 - n) : 0;
            memcpy(out + n, v ? v : "", size);
            n += size;
            end = beyond(t + 4);
        } else if (word_is(t, "open-quote") || word_is(t, "close-quote")) {
            memcpy(out + n, low(*t) == 'o' ? "\xC2\xAB" : "\xC2\xBB", 2);
            n += 2;
            end = t + (low(*t) == 'o' ? 10 : 11);
        } else {
            while (in_name(*t))
                t++;
            end = *t == '(' ? beyond(t) : t == end ? t : LARGER(t, end);
        }
        t = end;
        if (n >= sizeof(out) - 6)
            break;
    }
    node *b = *at;
    if (!b) {
        b = node_new(p, ELEMENT, 0);
        if (!b)
            return;
        *at = b;
        b->parent = k->n;
        b->flags |= F_IN;
    }
    b->flags &= (uint8_t)~(F_RESTYLE | F_BELOW);
    b->style = style_number(p, &k->s);
    b->box = box_number(p, &k->b);
    if (!b->first || b->first->len != n || memcmp(b->first->text, out, n)) {
        node *old = b->first, *now = text_new(p, TEXT, out, n);
        b->first = b->last = NULL;
        if (old) {
            old->parent = NULL;
            old->flags &= (uint8_t)~F_IN;
            node_drop(p, old);
        }
        if (!now)
            return;
        now->parent = b;
        now->flags = F_IN;
        b->first = b->last = now;
    } else if (b->first) {
        shown_drop(p, b->first);
    }
    b->first->style = b->style;
}

static void look_begin(look *k, page *p, node *n, const style *up, const box *up_box)
{
    memset(k, 0, sizeof(*k));
    k->p = p;
    k->n = n;
    k->up = up;
    k->up_box = up_box;
    k->s = *up;
    k->b = first_box;
    k->colour = up->colour;
    k->back = NO_COLOUR;
    k->opacity = 255;
    k->t = first_trim;
    for (int i = 0; i < 4; i++) {
        k->border[i] = CURRENT;
        k->b.border[i] = 3;
    }
}

static void look_make(look *k, int pseudo, const declaration *own, uint32_t own_count)
{
    const rules *r = k->p->rules;
    k->p->rules->own_count = 0;
    for (int pass = 0; pass < 3; pass++) {
        for (int important = 0; important < 2; important++) {
            bool browser = true;
            for (uint32_t i = 0; i < r->hit_count; i++) {
                const rule *u = r->hits[i].r;
                if (u->s->pseudo != pseudo)
                    continue;
                if (browser && u->sheet != r->browser) {
                    browser = false;
                    if (pass && !important && !pseudo)
                        hints(k, pass == 1);
                }
                apply_all(k, u->d, u->count, pass, important != 0);
            }
            if (browser && pass && !important && !pseudo)
                hints(k, pass == 1);
            apply_all(k, own, own_count, pass, important != 0);
        }
        if (!pass)
            variables_make(k);
        k->p->rules->own_count = 0;
    }
    look_end(k);
}

static void style_node(page *p, node *n)
{
    rules *r = p->rules;
    const uint16_t style_was = n->style, box_was = n->box;
    node *up = n->parent;
    n->flags &= (uint8_t)~F_RESTYLE;
    if (n->type != ELEMENT) {
        const style *was = style_of(p, n);
        if (n->type == TEXT || n->type == COMMENT) {
            n->style = up ? up->style : 0;
            if (n->shown && (was->space != style_of(p, n)->space || was->letters != style_of(p, n)->letters ||
                             style_was >= p->style_count))
                shown_drop(p, n);
            n->box = 0;
            return;
        }
        n->style = n->box = 0;
    } else {
        look k;
        declaration *own = NULL;
        uint32_t own_count = 0;
        const box *up_box = box_of(p, up);
        while (up_box->display == D_CONTENTS && up->parent) {
            up = up->parent;
            up_box = box_of(p, up);
        }
        const style up_style = *style_of(p, n->parent);         /* the lists may move */
        const box up_copy = *up_box;
        const char *text = p->styles_on ? attribute_get(n, N_style) : NULL;
        scratch_clear(p);
        if (text) {
            const uint32_t before = r->used;
            char *t = (char *)take_text(p, &r->scratch, text, (uint32_t)strlen(text));
            while (t && *(t = (char *)skip(t))) {
                char *end = (char *)to_one(t, ";");
                declaration_read(p, &r->scratch, t, end);
                t = *end ? end + 1 : end;
            }
            own_count = r->used - before;
            own = (declaration *)take(p, &r->scratch, own_count * sizeof(declaration) + 1);
            if (own)
                memcpy(own, r->list + before, own_count * sizeof(declaration));
            else
                own_count = 0;
            r->used = before;
        }
        hits_find(p, n);
        look_begin(&k, p, n, &up_style, &up_copy);
        look_make(&k, 0, own, own_count);
        n->style = style_number(p, &k.s);
        n->box = box_number(p, &k.b);
        if (n == p->body || n == p->html) {
            /* The page is as they are; its records are of the document */
            node *top = p->root;
            style s = *style_of(p, top);
            if (k.b.back != NO_COLOUR && (n == p->html || box_of(p, p->html)->back == NO_COLOUR))
                s.back = k.b.back;
            top->style = style_number(p, &s);
        }
        const style own_style = k.s;
        const box own_box = k.b;
        for (int which = 1; which < 3; which++) {
            node **at = !n->x ? NULL : which == 1 ? &n->x->before : &n->x->after;
            bool any = false;
            for (uint32_t i = 0; i < r->hit_count && !any; i++)
                any = r->hits[i].r->s->pseudo == which;
            if (!any || own_box.display == D_NONE) {
                if (at && *at)
                    pseudo_drop(p, at);
                continue;
            }
            look_begin(&k, p, n, &own_style, &own_box);
            look_make(&k, which, NULL, 0);
            if (!at && (!k.content || !extra_of(p, n)))
                continue;
            pseudo_make(&k, which == 1 ? &n->x->before : &n->x->after);
        }
    }
    if (n->type == ELEMENT && n->x && n->x->img) {
        if (n->x->img->styled)
            drawing_stale(p, n);
        if (n->box != box_was)
            p->pictures_new = true;     /* it may not have been shown before */
    }
    if (n->style != style_was || n->box != box_was)
        for (node *m = n; m; m = m->parent)
            if (m->type == ELEMENT && m->x)
                m->x->measured = 0;
    for (node *c = n->first; c; c = c->next)
        c->flags |= F_RESTYLE;
    if (n->first)
        n->flags |= F_BELOW;
}

/* ---------------------------------------------------------------- the page */

void restyle(page *p, node *n)
{
    n->flags |= F_RESTYLE;
    for (node *m = n->parent; m && !(m->flags & F_BELOW); m = m->parent)
        m->flags |= F_BELOW;
    p->changed = true;
}

void restyle_around(page *p, node *n)
{
    if (p->rules->has)
        restyle(p, p->html);
    else if (p->rules->brothers && n->parent)
        restyle(p, n->parent);
}

bool style_fills(const page *p) { return p->rules->fills; }

bool style_cares(page *p, name what)
{
    switch (what) {
    case N_id: case N_class: case N_style: case N_align: case N_valign: case N_width: case N_height:
    case N_bgcolor: case N_color: case N_size: case N_face: case N_border: case N_cellpadding:
    case N_cellspacing: case N_nowrap: case N_hidden: case N_href: case N_type: case N_open:
    case N_hspace: case N_vspace: case N_clear: case N_text: case N_link: case N_disabled:
    case N_checked: case N_selected: case N_noshade: case N_background: case N_scrolling: case N_frameborder:
    case N_rows: case N_cols: case N_marginwidth: case N_marginheight: case N_leftmargin: case N_topmargin:
        return true;
    default:
        return (p->rules->attributes[what >> 5 & 7] & 1u << (what & 31)) != 0;
    }
}

bool looks_new(page *p)
{
    rules *r = p->rules = (rules *)pool_clear(p->mem, sizeof(rules));
    char *text = r ? keep(p, browser_text, sizeof(browser_text) - 1) : NULL;
    r = text ? r : NULL;
    if (!r || !(r->browser = (sheet *)pool_clear(p->mem, sizeof(sheet))))
        return false;
    sheet_read(p, r->browser, text);
    pool_put(p->mem, text);
    r->dirty = true;
    looks_reset(p);
    return p->style_count && p->box_count;
}

void style_page(page *p)
{
    rules *r = p->rules;
    if (r->dirty || ((r->view_w != p->view || r->view_h != p->view_h) && view_matters(p)))
        rules_build(p);
    r->view_w = p->view;
    r->view_h = p->view_h;
    if (p->style_count > 30000 || p->box_count > 30000 || p->trim_count > 30000)
        p->root->flags |= F_RESTYLE;
    if (p->root->flags & F_RESTYLE)
        looks_reset(p);
    int count = 0, done = 0;
    if ((p->root->flags | (p->html ? p->html->flags : 0)) & F_RESTYLE) {
        p->styled = true;
        for (const node *n = work_shows ? p->root : NULL; n; n = n->first ? n->first : next_beyond(p->root, n))
            count++;
    }
    for (node *n = p->root; n; ) {
        if (n->flags & F_RESTYLE)
            style_node(p, n);
        if (count && !(++done & 15))
            work_shows(done * STYLE_PART / count);
        /* What is in a drawing is asked for when its text is made: style_force() */
        const bool below = (n->flags & F_BELOW) && box_of(p, n)->display != D_NONE && !is(n, N_svg);
        if (n->flags & F_BELOW)
            n->flags &= (uint8_t)~F_BELOW;
        n = below && n->first ? n->first : next_beyond(p->root, n);
    }
    scratch_clear(p);
}

void style_force(page *p, node *n)
{
    if (!in_document(n))
        return;
    if (p->rules->dirty)
        rules_build(p);
    for (;;) {
        node *top = NULL;
        for (node *m = n; m; m = m->parent)
            if (m->flags & F_RESTYLE)
                top = m;
        if (!top)
            break;
        style_node(p, top);
    }
    scratch_clear(p);
}

/* ----------------------------------------------------- getComputedStyle() */

static void colour_text(COLORREF c, char *to, uint32_t size)
{
    if (c == NO_COLOUR)
        snprintf(to, size, "rgba(0, 0, 0, 0)");
    else
        snprintf(to, size, "rgb(%d, %d, %d)", (int)(c & 255), (int)(c >> 8 & 255), (int)(c >> 16 & 255));
}

/* The word for a number of the property, "" if there is none */
static void word_text(int property, int v, char *to, uint32_t size)
{
    const char *w = properties[property].words;
    while (*w) {
        const uint32_t len = until(w, "=");
        int n = 0;
        const char *t = w + len + 1;
        for (; *t >= '0' && *t <= '9'; t++)
            n = n * 10 + *t - '0';
        if (n == v && *w != '*') {
            snprintf(to, size, "%.*s", (int)len, w);
            return;
        }
        w = *t ? t + 1 : t;
    }
    snprintf(to, size, "%s", "");
}

static void length_text(length v, const char *none, int around, char *to, uint32_t size)
{
    if (v.px == AUTO)
        snprintf(to, size, "%s", none);
    else
        snprintf(to, size, "%dpx", v.px + (int)((int64_t)v.pct * around / 10000));
}

bool property_text(page *p, node *n, const char *what, char *to, uint32_t size)
{
    *to = 0;
    style_force(p, n);
    const style *s = style_of(p, n);
    const box *b = box_of(p, n);
    if (what[0] == '-' && what[1] == '-') {
        look k;
        memset(&k, 0, sizeof(k));
        k.p = p;
        k.s.own = s->own;
        const char *v = variable(&k, name_find(p, what, (uint32_t)strlen(what)));
        if (v)
            snprintf(to, size, "%s", v);
        return v != NULL;
    }
    const int around = n->parent ? n->parent->pw : p->view;
    switch (property_find(what, (uint32_t)strlen(what))) {
    case P_display: word_text(P_display, b->display, to, size); return true;
    case P_position: word_text(P_position, b->position, to, size); return true;
    case P_float: word_text(P_float, b->floats, to, size); return true;
    case P_clear: word_text(P_clear, b->clear, to, size); return true;
    case P_visibility: word_text(P_visibility, (s->flags & S_HIDDEN) != 0, to, size); return true;
    case P_text_align: word_text(P_text_align, s->align ? s->align : 1, to, size); return true;
    case P_text_transform: word_text(P_text_transform, s->letters, to, size); return true;
    case P_white_space: word_text(P_white_space, s->space, to, size); return true;
    case P_list_style_type: word_text(P_list_style_type, s->list, to, size); return true;
    case P_flex_direction: word_text(P_flex_direction, (b->flex & FLEX_COLUMN) + (b->flex & FLEX_REVERSE),
                                     to, size); return true;
    case P_flex_wrap: word_text(P_flex_wrap, b->flex & FLEX_WRAP, to, size); return true;
    case P_justify_content: word_text(P_justify_content, b->justify, to, size); return true;
    case P_align_items: word_text(P_align_items, b->items, to, size); return true;
    case P_box_sizing: word_text(P_box_sizing, b->whole, to, size); return true;
    case P_cursor: snprintf(to, size, "%s", s->flags & S_POINTER ? "pointer" : "auto"); return true;
    case P_font_style: word_text(P_font_style, (s->font & FONT_ITALIC) != 0, to, size); return true;
    case P_font_weight: snprintf(to, size, "%s", s->font & FONT_BOLD ? "700" : "400"); return true;
    case P_font_family: snprintf(to, size, "%s", s->font & FONT_FIXED ? "monospace" : "Arial"); return true;
    case P_font_size: snprintf(to, size, "%dpx", s->em); return true;
    case P_line_height:
        if (!s->line)
            snprintf(to, size, "normal");
        else
            snprintf(to, size, "%dpx", s->line > 0 ? s->line : -s->line * s->em / 100);
        return true;
    case P_overflow: case P_overflow_x: case P_overflow_y:
        snprintf(to, size, "%s", b->overflow == FLOW_HIDDEN ? "hidden" : b->overflow ? "auto" : "visible");
        return true;
    case P_color: colour_text(s->colour, to, size); return true;
    case P_background_color: colour_text(b->back, to, size); return true;
    case P_background_image: {
        const char *const t = name_text(p, trim_of(p, b)->image);
        if (!trim_of(p, b)->image)
            snprintf(to, size, "none");
        else
            snprintf(to, size, is_gradient(t) ? "%s" : "url(\"%s\")", t);
        return true;
    }
    case P_opacity: {                   /* its own, not what is left of it */
        const int up = n->parent ? style_of(p, n->parent)->seen : 255, v = up ? s->seen * 100 / up : 100;
        snprintf(to, size, v >= 100 ? "1" : v < 1 ? "0" : "0.%02d", v);
        return true;
    }
    case P_pointer_events: snprintf(to, size, "%s", s->on & ON_NOTHING ? "none" : "auto"); return true;
    case P_object_fit: word_text(P_object_fit, trim_of(p, b)->object_fit, to, size); return true;
    case P_animation_name: snprintf(to, size, "none"); return true;
    case P_border_top_color: colour_text(b->border_colour[TOP], to, size); return true;
    case P_width:
        if (b->display == D_INLINE || b->display == D_NONE)
            length_text(b->width, "auto", around, to, size);
        else
            snprintf(to, size, "%dpx", LARGER(0, n->pw - (b->whole ? 0 : b->border[LEFT] + b->border[RIGHT] +
                     LARGER(b->padding[LEFT].px, 0) + LARGER(b->padding[RIGHT].px, 0))));
        return true;
    case P_height:
        if (b->display == D_INLINE || b->display == D_NONE)
            length_text(b->height, "auto", around, to, size);
        else
            snprintf(to, size, "%dpx", LARGER(0, n->ph - (b->whole ? 0 : b->border[TOP] + b->border[BOTTOM] +
                     LARGER(b->padding[TOP].px, 0) + LARGER(b->padding[BOTTOM].px, 0))));
        return true;
    case P_min_width: length_text(b->min_w, "auto", around, to, size); return true;
    case P_max_width: length_text(b->max_w, "none", around, to, size); return true;
    case P_min_height: length_text(b->min_h, "auto", around, to, size); return true;
    case P_max_height: length_text(b->max_h, "none", around, to, size); return true;
    case P_margin_top: length_text(b->margin[TOP], "0px", around, to, size); return true;
    case P_margin_right: length_text(b->margin[RIGHT], "0px", around, to, size); return true;
    case P_margin_bottom: length_text(b->margin[BOTTOM], "0px", around, to, size); return true;
    case P_margin_left: length_text(b->margin[LEFT], "0px", around, to, size); return true;
    case P_padding_top: length_text(b->padding[TOP], "0px", around, to, size); return true;
    case P_padding_right: length_text(b->padding[RIGHT], "0px", around, to, size); return true;
    case P_padding_bottom: length_text(b->padding[BOTTOM], "0px", around, to, size); return true;
    case P_padding_left: length_text(b->padding[LEFT], "0px", around, to, size); return true;
    case P_border_top_width: snprintf(to, size, "%dpx", b->border[TOP]); return true;
    case P_border_right_width: snprintf(to, size, "%dpx", b->border[RIGHT]); return true;
    case P_border_bottom_width: snprintf(to, size, "%dpx", b->border[BOTTOM]); return true;
    case P_border_left_width: snprintf(to, size, "%dpx", b->border[LEFT]); return true;
    case P_top: length_text(b->inset[TOP], "auto", around, to, size); return true;
    case P_right: length_text(b->inset[RIGHT], "auto", around, to, size); return true;
    case P_bottom: length_text(b->inset[BOTTOM], "auto", around, to, size); return true;
    case P_left: length_text(b->inset[LEFT], "auto", around, to, size); return true;
    case P_z_index: snprintf(to, size, "%d", b->z); return true;
    case P_text_decoration: case P_text_decoration_line:
        snprintf(to, size, "%s", s->flags & S_UNDERLINE ? s->flags & S_STRIKE ? "underline line-through" : "underline" :
                 s->flags & S_STRIKE ? "line-through" : "none");
        return true;
    default: return false;
    }
}

/* -------------------------------------------------------- the lines of a grid */

static const char *read_track(look *k, const char *t, uint32_t len, int w, track *to)
{
    int32_t v;
    sum s;
    const char *end = read_number(t, &v);
    memset(to, 0, sizeof(*to));
    if (end && starts(end, "fr")) {
        to->kind = TRACK_SHARE;
        to->share = LARGER(v, 1);
    } else if (starts(t, "minmax(")) {
        const char *a = skip(t + 7), *b = to_one(a, ",");
        track least;
        if (!*b)
            return t;
        read_track(k, a, (uint32_t)(b - a), w, &least);
        read_track(k, skip(b + 1), 0, w, to);
        to->least = least.kind == TRACK_FIXED ? least.least : 0;
        if (to->kind == TRACK_FIXED)
            to->least = LARGER(to->size, to->least);
    } else if (calc_sum(k, t, &s, k->s.em, 0) && (*t < 'a' || is_calc(t))) {
        to->kind = TRACK_FIXED;
        to->least = to->size = rounded(s.px) + (int)(s.pct * LARGER(w, 0) / 100000);
        if (s.pct && w < 0)
            to->kind = TRACK_AUTO;
    } else {
        to->kind = TRACK_AUTO;
    }
    return t + len;
}

static int read_tracks(look *k, const char *t, const char *end, int w, int gap, track *to, int room)
{
    int n = 0;
    while ((t = skip(t)) < end && n < room) {
        if (*t == '[') {
            t = beyond(t);
            continue;
        }
        const char *next = t;
        while (next < end && *next && !blank(*next))
            next = beyond(next);
        if (starts(t, "repeat(")) {
            int32_t many = 0;
            const char *what = to_one(t + 7, ","), *close = next - 1;
            const char *count = skip(t + 7);
            if (!*what)
                break;
            what++;
            const int one = read_tracks(k, what, close, w, gap, to + n, room - n);
            if (!one)
                break;
            if (read_number(count, &many)) {
                many /= 1000;
            } else {                    /* auto-fill: as many as fit */
                int size = 0;
                for (int i = 0; i < one; i++)
                    size += LARGER(to[n + i].least, 1) + gap;
                many = w > 0 ? LARGER(1, (w + gap) / size) : 1;
            }
            const int first = n;
            n += one;
            for (int i = 1; i < many && n + one <= room; i++, n += one)
                memcpy(to + n, to + first, (size_t)one * sizeof(track));
        } else {
            read_track(k, t, (uint32_t)(next - t), w, to + n);
            n++;
        }
        t = next;
    }
    return n;
}

int grid_tracks(page *p, const node *n, int w, int gap, track *to, int room)
{
    look k;
    const char *t = name_text(p, box_of(p, n)->columns);
    if (!*t || word_is(t, "none") || word_is(t, "subgrid"))
        return 0;
    memset(&k, 0, sizeof(k));
    k.p = p;
    k.n = (node *)n;
    k.s = *style_of(p, n);
    k.up = &k.s;
    return read_tracks(&k, t, t + strlen(t), w, gap, to, room);
}

/* "2", "span 3", "1 / 3", "1 / -1", "2 / span 2" */
void grid_line(page *p, name text, int count, int *at, int *span)
{
    const char *t = skip(name_text(p, text));
    int32_t v[2] = { 0, 0 };
    bool spans[2] = { false, false };
    *at = -1;
    *span = 1;
    for (int i = 0; i < 2 && *t; i++) {
        if (word_is(t, "span")) {
            spans[i] = true;
            t = skip(t + 4);
        }
        if (read_number(t, &v[i]))
            v[i] /= 1000;
        if (v[i] < 0 && !spans[i])
            v[i] = LARGER(count + 2 + v[i], 1);
        t = to_one(t, "/");
        t = *t ? skip(t + 1) : t;
    }
    if (v[0] > 0 && !spans[0])
        *at = v[0] - 1;
    if (spans[0] || spans[1])
        *span = LARGER(1, spans[0] ? v[0] : v[1]);
    else if (v[1] > v[0] && v[0])
        *span = v[1] - v[0];
    if (spans[0] && v[1] > 0 && !spans[1])
        *at = LARGER(0, v[1] - 1 - *span);
}

bool grid_area(page *p, name areas, name what, int *row, int *rows, int *col, int *cols)
{
    const char *t = skip(name_text(p, areas)), *own = name_text(p, what);
    const uint32_t len = (uint32_t)strlen(own);
    int y = 0, top = -1, bottom = 0, left = 0, right = 0;
    if (!len || !in_name(*own) || (*own >= '0' && *own <= '9'))
        return false;
    for (; *t == '"' || *t == '\''; y++) {
        const char *end = beyond(t) - 1;
        int x = 0;
        for (t = skip(t + 1); t < end; x++) {
            uint32_t n = 0;
            while (t + n < end && !blank(t[n]))
                n++;
            if (n == len && !strncmp(t, own, n)) {
                if (top < 0) {
                    top = y;
                    left = x;
                }
                bottom = y;
                right = LARGER(right, x);
            }
            t = skip(t + n);
        }
        t = end + 1;
        t = t + until(t, "\"'");        /* the heights of the rows */
    }
    *row = top;
    *rows = bottom - top + 1;
    *col = left;
    *cols = right - left + 1;
    return top >= 0;
}
