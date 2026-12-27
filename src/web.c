/*
 * WEB: a text browser of the native shell.
 *
 *   netdrv.c: HTTP and HTTPS through the modem -- inflate.c: gzip -- html.c:
 *   characters and tags -- lines -- the page in PSRAM -- the text screen
 *
 * A page is laid out for 80 columns while it arrives and is kept in that form,
 * the HTML is not. A page is a chain of records: rows of text, and before the
 * row that has it the address of a link or the state of a form's field. Pages
 * that were visited before stay as long as there is room for them.
 *
 * There are no scripts, style sheets, pictures and cookies.
 *
 * Everything is in one block of PSRAM from the pool that XMS has, too, and only
 * while the command runs. Nothing here takes SRAM but the pointer to it.
 */
#include <string.h>

#include "web.h"
#include "html.h"
#include "inflate.h"
#include "misc.h"
#include "pc.h"
#include "mem.h"
#include "psram_init.h"
#include "ff.h"
#include "fdos/psram_alloc.h"
#include "fdos/psram_layout.h"

int snprintf(char *s, size_t n, const char *fmt, ...);

#define WEB_OWNER       0xfff9u         /* not a DOS segment; 0xfffa is JITMODE */
#define NONE            0xFFFFFFFFu
#define WIDTH           80u
#define HEIGHT_MAX      60u
#define VISITS          16u             /* Backspace goes back that far */
#define LEVELS          12u             /* lists in lists */
#define TABLE_CELLS     8192u
#define TABLE_COLUMNS   16u
#define TEXT_SIZE       1024u
#define SCRATCH_SIZE    16384u
#define POOL_MAX        (1024u * 1024u)
#define PAGES_MIN       (96u * 1024u)

enum { STYLE_TEXT = 0, STYLE_BOLD, STYLE_HEADING, STYLE_LINK, STYLE_CODE, STYLE_FIELD,
       STYLE_BAR, STYLE_SELECTED, STYLE_FOUND };

/* A character of CP866. In a table that is not laid out yet also an ITEM_*. */
struct cell {
    uint8_t ch, style;
    uint16_t object;                    /* the link or field that it belongs to, or 0 */
};
enum { ITEM_ROW = 1, ITEM_CELL, ITEM_SPACE, ITEM_BREAK };
#define HARD_SPACE 0xFFu                /* does not end a word */

/* ---- What a page consists of ---- */

enum { REC_ROW = 1, REC_LINK, REC_FIELD, REC_FORM, REC_ANCHOR, REC_BASE };
struct record {
    uint16_t size, before;              /* of this record and of the one before it */
    uint16_t id;
    uint8_t kind, count;                /* REC_ROW: spans; REC_FORM: 1 is POST */
};
/* REC_ROW: the spans, then the characters of them all. REC_FIELD: struct field.
 * The others: a string in UTF-8. */
struct span {
    uint8_t column, length, style, unused;
    uint16_t object;
};

enum { FIELD_HIDDEN, FIELD_TEXT, FIELD_PASSWORD, FIELD_CHECK, FIELD_RADIO, FIELD_SUBMIT,
       FIELD_SELECT };
struct field {
    uint16_t form;
    uint8_t type, width;                /* on the screen */
    uint16_t checked;
    uint16_t capacity;                  /* of the value, with its 0 */
    uint16_t chosen, options;
    /* The name, then the value, or for every option what is shown (CP866) and
     * the value */
};

struct visit {
    char address[DOS_NET_URL_SIZE];      /* "" is the start page */
    char title[WIDTH + 1u];             /* CP866 */
    uint32_t at, size;                  /* of the page in w->pages; 0: it is gone */
    uint32_t last;                      /* its last record */
    uint32_t base;                      /* REC_BASE, or NONE */
    uint32_t top;                       /* the first row on the screen */
    uint16_t selected;                  /* link or field, or 0 */
    uint16_t ids;                       /* links, fields and forms */
    uint8_t charset;
};

/* ---- HTML ---- */

enum { COLLECT_NOTHING, COLLECT_TITLE, COLLECT_OPTION, COLLECT_AREA, COLLECT_DROP };

struct level {
    uint8_t tag, indent, base;
    uint16_t number;
};

struct parser {
    bool plain;                         /* text/plain */
    bool cr;

    uint8_t collect;
    uint32_t collected;
    char text[TEXT_SIZE];               /* UTF-8 */

    uint8_t heading, bold, code, pre;
    bool table_head;
    uint16_t object;
    bool field, empty;                  /* `object` is a field; has no text so far */
    bool touching;                      /* a link has just ended */
    char label[64];
    struct level level[LEVELS];
    uint32_t levels;
    uint16_t form;
    /* <select>: in w->scratch; <option>, <textarea>: */
    uint32_t select_used, option_at;
    bool in_select, in_option;
    struct field area;
    char area_name[80];
};

/* ---- Lines ---- */

struct layout {
    struct cell line[WIDTH], word[WIDTH];
    uint32_t length, word_length;
    bool space;                         /* before the word */
    bool blank;                         /* an empty row before the next text */
    bool empty;                         /* so was the last row */
    uint8_t marker[8];                  /* of a list item: left of the next text */
    uint32_t rows, flow_rows;
    /* A row that is being made: not on the stack, which is small */
    struct span spans[WIDTH];
    uint8_t text[WIDTH];
};

struct part {                           /* a cell */
    uint32_t at, end;
    uint32_t column, columns;
};

struct table {
    bool open;                          /* its cells are being collected */
    bool in_row, in_cell;
    bool head;                          /* has <th> */
    bool measured, ruled;
    uint32_t columns, gap;
    uint8_t width[TABLE_COLUMNS], covered[TABLE_COLUMNS];
    uint32_t used;
    struct part part[TABLE_COLUMNS];    /* for one row at a time */
    struct cell line[WIDTH + 4u];
    struct cell cells[TABLE_CELLS];
};

static struct web {
    const struct netdrv_shell *shell;
    struct netdrv_shell net_shell;      /* what netdrv.c gets instead */

    /* The screen */
    uint32_t video;                     /* address of the page */
    uint32_t height, saved_height;
    bool mono, restore;
    uint16_t cursor, cursor_shape;
    uint8_t video_page;
    uint32_t row_at[HEIGHT_MAX], shown;
    char message[WIDTH + 1u];
    const struct hint *hints;           /* what the last line shows of keys, or NULL */
    uint32_t hints_at;
    uint16_t left;                      /* the text field that ESC has left: Tab goes on there */
    uint32_t caret;                     /* where a click was in a text field, or NONE */
    /* The mouse. x, y: of its last click */
    bool mouse, pointer;                /* there is one; it is shown */
    bool repeats;                       /* the click goes on while the button is down */
    uint8_t buttons;
    uint32_t mouse_x, mouse_y, next_mouse, next_repeat;
    char input[TEXT_SIZE];              /* CP866 */
    char find[64];
    uint32_t found, found_at, found_len;    /* row, column */
    unsigned pending;                   /* a key that stopped the loading */
    bool stopped;

    /* What is being loaded */
    bool loading, begun, page, full, save, replace, dirty, refused;
    bool packed;                        /* gzip */
    uint32_t next_draw, next_status;
    int file;
    char file_name[80];
    uint32_t file_size, file_total;
    char refresh[DOS_NET_URL_SIZE];
    uint32_t refresh_delay;
    char fragment[80];

    struct visit visit[VISITS];
    uint32_t visits, now;

    struct html html;
    struct parser parser;
    struct layout layout;
    struct table table;
    struct inflate inflate;
    char scratch[SCRATCH_SIZE];         /* a record that is being made, a form */
    char url[DOS_NET_URL_SIZE];
    struct netdrv_address target;       /* where to go */
    uint16_t saved[HEIGHT_MAX * WIDTH];

    uint32_t pages_size, pages_used;
    uint8_t pages[];
} *w;

static struct visit *here(void) { return &w->visit[w->now]; }

static uint32_t deadline(uint32_t ms) { return get_uticks() + ms * 1000u; }
static bool expired(uint32_t when) { return (int32_t)(get_uticks() - when) >= 0; }

/* ---- Characters --------------------------------------------------------- */

static unsigned to_screen(uint32_t c, uint8_t *to)
{
    static const struct { uint16_t c; char to[4]; } other[] = {
        { 0xA1, "!" }, { 0xA2, "c" }, { 0xA3, "L" }, { 0xA5, "Y" }, { 0xA6, "|" }, { 0xA7, "S" },
        { 0xA9, "(C)" }, { 0xAB, "\"" }, { 0xAC, "-" }, { 0xAE, "(R)" }, { 0xB1, "+-" },
        { 0xB2, "2" }, { 0xB3, "3" }, { 0xB4, "'" }, { 0xB5, "u" }, { 0xB6, "P" }, { 0xB9, "1" },
        { 0xBB, "\"" }, { 0xBC, "1/4" }, { 0xBD, "1/2" }, { 0xBE, "3/4" }, { 0xBF, "?" },
        { 0xC6, "AE" }, { 0xD7, "x" }, { 0xDE, "Th" }, { 0xDF, "ss" }, { 0xE6, "ae" },
        { 0xF7, ":" }, { 0xFE, "th" }, { 0x152, "OE" }, { 0x153, "oe" }, { 0x192, "f" },
        { 0x2BC, "'" }, { 0x2C6, "^" }, { 0x2DC, "~" }, { 0x406, "I" }, { 0x456, "i" },
        { 0x408, "J" }, { 0x458, "j" }, { 0x405, "S" }, { 0x455, "s" }, { 0x490, "\x83" },
        { 0x491, "\xA3" }, { 0x2010, "-" }, { 0x2011, "-" }, { 0x2012, "-" }, { 0x2013, "-" },
        { 0x2014, "-" }, { 0x2015, "-" }, { 0x2016, "||" }, { 0x2018, "'" }, { 0x2019, "'" },
        { 0x201A, "'" }, { 0x201B, "'" }, { 0x201C, "\"" }, { 0x201D, "\"" }, { 0x201E, "\"" },
        { 0x201F, "\"" }, { 0x2020, "+" }, { 0x2021, "++" }, { 0x2022, "\xF9" },
        { 0x2023, "\xF9" }, { 0x2026, "..." }, { 0x2032, "'" }, { 0x2033, "\"" }, { 0x2039, "<" },
        { 0x203A, ">" }, { 0x2044, "/" }, { 0x20AC, "EUR" }, { 0x20BD, "\xE0." },
        { 0x2122, "TM" }, { 0x2190, "<-" }, { 0x2191, "^" }, { 0x2192, "->" }, { 0x2193, "v" },
        { 0x2194, "<->" }, { 0x21D0, "<=" }, { 0x21D2, "=>" }, { 0x2212, "-" }, { 0x2215, "/" },
        { 0x2217, "*" }, { 0x2248, "~" }, { 0x2260, "!=" }, { 0x2264, "<=" }, { 0x2265, ">=" },
        { 0x25AA, "\xFE" }, { 0x25B2, "^" }, { 0x25B6, ">" }, { 0x25B8, ">" }, { 0x25BA, ">" },
        { 0x25BC, "v" }, { 0x25BE, "v" }, { 0x25C0, "<" }, { 0x25C4, "<" }, { 0x25CF, "\xF9" },
        { 0x2605, "*" }, { 0x2606, "*" }, { 0x2713, "\xFB" }, { 0x2714, "\xFB" }, { 0x2715, "x" },
        { 0x2716, "x" }, { 0x2717, "x" }
    };
    /* The letters from 0xC0 to 0x17F without their accents */
    static const char latin[] =
        "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTsaaaaaaaceeeeiiiidnooooo:ouuuuyty"
        "AaAaAaCcCcCcCcDdDdEeEeEeEeEeGgGgGgGgHhHhIiIiIiIiIiIiJjKkkLlLlLlL"
        "lLlNnNnNnnNnOoOoOoOoRrRrRrSsSsSsSsTtTtTtUuUuUuUuUuUuWwYyYZzZzZzs";
    if (c >= ' ' && c < 0x7F) {
        *to = (uint8_t)c;
        return 1;
    }
    if (c == 0xA0 || c == 0x202F || c == 0x2007) {
        *to = HARD_SPACE;
        return 1;
    }
    /* Marks that belong to the letter before them, invisible ones, pictures */
    if (c < 0xA0 || c == 0xAD || (c >= 0x300 && c < 0x370) || (c >= 0x200B && c <= 0x200F) ||
        (c >= 0x202A && c <= 0x202E) || (c >= 0x2060 && c <= 0x206F) ||
        (c >= 0xFE00 && c <= 0xFE0F) || (c >= 0xE000 && c <= 0xF8FF) || c >= 0x1F000)
        return 0;
    for (unsigned i = 0; i < sizeof(other) / sizeof(other[0]); ++i)
        if (other[i].c == c) {
            unsigned n = 0;
            for (; n < 4 && other[i].to[n]; ++n)
                to[n] = (uint8_t)other[i].to[n];
            return n;
        }
    const WCHAR oem = ff_uni2oem(c, 866);
    if (oem) {
        *to = (uint8_t)oem;
        return 1;
    }
    if (c >= 0x2600 && c < 0x2C00)
        return 0;
    *to = c >= 0xC0 && c < 0x180 ? (uint8_t)latin[c - 0xC0u] : '?';
    return 1;
}

/* UTF-8 for the screen, `size` with the 0 */
static unsigned show_utf8(char *to, unsigned size, const char *from)
{
    unsigned n = 0;
    uint32_t c;
    while ((c = html_utf8_get(&from)) != 0) {
        uint8_t ch[4];
        const unsigned count = to_screen(c < ' ' ? ' ' : c, ch);
        if (n + count >= size)
            break;
        for (unsigned i = 0; i < count; ++i)
            to[n++] = ch[i] == HARD_SPACE ? ' ' : (char)ch[i];
    }
    to[n] = 0;
    return n;
}

/* What was typed */
static void screen_to_utf8(char *to, uint32_t size, const char *from)
{
    char *const end = to + size;
    for (; *from && to + 4 < end; ++from)
        to = html_utf8_put(to, html_to_unicode(DOS_NET_CP866, (uint8_t)*from));
    *to = 0;
}

static uint8_t lower_case(uint8_t c)    /* of CP866 */
{
    if ((c >= 'A' && c <= 'Z') || (c >= 0x80 && c <= 0x8F))
        return (uint8_t)(c + 0x20u);
    if (c >= 0x90 && c <= 0x9F)
        return (uint8_t)(c + 0x50u);
    return c >= 0xF0 && c <= 0xF7 ? c | 1u : c;
}

/* The font of the text mode has the Russian letters of CP866, but from 0xF0 on
 * the signs of CP437. So the letter Yo looks like Ye here, and the number sign
 * like N. Only on the screen: the text keeps what it has. */
static uint8_t glyph(uint8_t c)
{
    static const uint8_t letters[8] = { 0x85, 0xA5, 0x85, 0xA5, 'I', 'i', 0x93, 0xE3 };
    return c >= 0xF0 && c <= 0xF7 ? letters[c - 0xF0u] : c == 0xFC ? 'N' : c;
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

/* ---- The page in memory ------------------------------------------------- */

static uint8_t *page_at(const struct visit *v, uint32_t at)
{
    return w->pages + v->at + at;
}

static struct record *record(const struct visit *v, uint32_t at)
{
    return (struct record *)page_at(v, at);
}

/* Room for the page of the current visit, which is always the last one: the
 * oldest page goes. */
static bool forget_page(void)
{
    for (uint32_t i = 0; i < w->now; ++i) {
        struct visit *old = &w->visit[i];
        const uint32_t size = old->size;
        if (!size)
            continue;
        memmove(w->pages, w->pages + size, w->pages_used - size);
        w->pages_used -= size;
        old->size = 0;
        for (++i; i <= w->now; ++i)
            if (w->visit[i].size || i == w->now)
                w->visit[i].at -= size;
        return true;
    }
    return false;
}

/* A new record at the end of the page, or NONE. `tail` follows `data`. */
static uint32_t append(uint8_t kind, uint16_t id, uint8_t count, const void *data, uint32_t len,
                       const void *tail, uint32_t tail_len)
{
    struct visit *v = here();
    const uint32_t size = (uint32_t)(sizeof(struct record) + len + tail_len + 3u) & ~3u;
    if (w->full || size > 0xFFF0u)
        return NONE;
    while (w->pages_used + size > w->pages_size)
        if (!forget_page()) {
            w->full = true;
            return NONE;
        }
    const uint32_t at = v->size;
    struct record *r = record(v, at);
    r->size = (uint16_t)size;
    r->before = at ? record(v, v->last)->size : 0;
    r->id = id;
    r->kind = kind;
    r->count = count;
    if (len)
        memcpy(r + 1, data, len);
    if (tail_len)
        memcpy((uint8_t *)(r + 1) + len, tail, tail_len);
    v->last = at;
    v->size += size;
    w->pages_used += size;
    return at;
}

static uint32_t append_text(uint8_t kind, uint16_t id, uint8_t count, const char *text)
{
    return append(kind, id, count, text, (uint32_t)strlen(text) + 1u, NULL, 0);
}

static uint16_t new_id(void)
{
    struct visit *v = here();
    return v->ids == 0xFFFFu ? 0 : ++v->ids;
}

static uint32_t next_row(const struct visit *v, uint32_t at)
{
    while (at < v->size && (at += record(v, at)->size) < v->size)
        if (record(v, at)->kind == REC_ROW)
            return at;
    return NONE;
}

static uint32_t row_before(const struct visit *v, uint32_t at)
{
    while (at) {
        at -= record(v, at)->before;
        if (record(v, at)->kind == REC_ROW)
            return at;
    }
    return NONE;
}

static uint32_t first_row(const struct visit *v)
{
    return !v->size ? NONE : record(v, 0)->kind == REC_ROW ? 0 : next_row(v, 0);
}

/* A link, field or form. They are mostly right before the row in question. */
static uint32_t find_object(const struct visit *v, uint16_t id, uint32_t near)
{
    for (uint32_t at = near; at < v->size; at -= record(v, at)->before) {
        const struct record *r = record(v, at);
        if (r->id == id && r->kind != REC_ROW)
            return at;
        if (!at)
            break;
    }
    for (uint32_t at = near; at < v->size; at += record(v, at)->size)
        if (record(v, at)->id == id && record(v, at)->kind != REC_ROW)
            return at;
    return NONE;
}

static struct field *field_of(const struct visit *v, uint32_t at)
{
    return (struct field *)(record(v, at) + 1);
}

static char *field_name(struct field *f) { return (char *)(f + 1); }
static char *field_value(struct field *f) { return field_name(f) + strlen(field_name(f)) + 1; }

/* The label or the value of an option */
static char *field_option(struct field *f, unsigned number, bool value)
{
    char *p = field_value(f);
    for (number = 2 * number + value; number; --number)
        p += strlen(p) + 1;
    return p;
}

/* ---- Lines -------------------------------------------------------------- */

static uint32_t indent(void)
{
    const struct parser *p = &w->parser;
    const uint32_t n = p->levels < LEVELS ? p->levels : LEVELS;
    return n ? p->level[n - 1u].indent : 0;
}

static void emit_row(const struct cell *cells, uint32_t length)
{
    struct span *const spans = w->layout.spans;
    uint8_t *const text = w->layout.text;
    uint32_t count = 0;
    while (length && cells[length - 1u].style != STYLE_FIELD &&
           (cells[length - 1u].ch == ' ' || cells[length - 1u].ch == HARD_SPACE))
        --length;
    for (uint32_t i = 0; i < length; ++i) {
        struct span *s = &spans[count - (count != 0)];
        if (!count || s->style != cells[i].style || s->object != cells[i].object) {
            s = &spans[count++];
            *s = (struct span){ (uint8_t)i, 0, cells[i].style, 0, cells[i].object };
        }
        ++s->length;
        text[i] = cells[i].ch == HARD_SPACE ? ' ' : cells[i].ch;
    }
    if (!length && w->layout.empty && !w->parser.pre)
        return;                         /* one is enough */
    append(REC_ROW, 0, (uint8_t)count, spans, count * sizeof(struct span), text, length);
    w->layout.empty = !length;
    w->layout.rows++;
    w->dirty = true;
}

static void line_flush(void)
{
    struct layout *l = &w->layout;
    emit_row(l->line, l->length);
    l->length = 0;
    l->space = false;
}

static void line_begin(void)
{
    struct layout *l = &w->layout;
    if (l->blank && l->rows && !l->empty)
        emit_row(NULL, 0);
    l->blank = false;
    const uint32_t marker = (uint32_t)strlen((const char *)l->marker);
    uint32_t left = indent();
    if (left < marker)
        left = marker;
    for (uint32_t i = 0; i < left; ++i)
        l->line[i] = (struct cell){ i + marker < left ? ' ' : l->marker[i + marker - left],
                                    STYLE_TEXT, 0 };
    l->marker[0] = 0;
    l->length = left;
}

static void line_word(void)
{
    struct layout *l = &w->layout;
    if (!l->word_length)
        return;
    if (l->length && l->length + l->space + l->word_length > WIDTH)
        line_flush();
    if (!l->length) {
        line_begin();
    } else if (l->space) {
        /* A link that goes on is one piece */
        struct cell c = { ' ', STYLE_TEXT, 0 };
        if (l->word[0].object == l->line[l->length - 1u].object)
            c = (struct cell){ ' ', l->word[0].style, l->word[0].object };
        l->line[l->length++] = c;
    }
    uint32_t n = l->word_length;
    if (n > WIDTH - l->length)
        n = WIDTH - l->length;
    memcpy(l->line + l->length, l->word, n * sizeof(struct cell));
    l->length += n;
    l->word_length = 0;
    l->space = false;
}

static void line_put(struct cell c)
{
    struct layout *l = &w->layout;
    const uint32_t marker = (uint32_t)strlen((const char *)l->marker), left = indent();
    l->word[l->word_length++] = c;
    if (l->word_length >= WIDTH - (left < marker ? marker : left))
        line_word();
}

static void line_space(void)
{
    line_word();
    w->layout.space = w->layout.length != 0;
}

static void line_end(bool always)       /* or only if there is text in it */
{
    line_word();
    if (w->layout.length || always) {
        if (!w->layout.length)
            line_begin();
        line_flush();
    }
}

static void line_paragraph(void)
{
    line_end(false);
    w->layout.blank = true;
}

/* ---- Tables --------------------------------------------------------------
 *
 * The cells of a table are collected first, then they get columns. A table in
 * a cell shows that the outer one only arranges the page, so that one becomes
 * ordinary text, and so does a table that is too wide. */

static void flow_row(void)
{
    line_end(false);
    w->layout.flow_rows = w->layout.rows;
}

/* Short cells stay in one line */
static void flow_cell(void)
{
    struct layout *l = &w->layout;
    line_word();
    if (!l->length)
        return;
    if (l->rows != l->flow_rows) {
        line_end(false);
        return;
    }
    line_space();
    line_put((struct cell){ HARD_SPACE, STYLE_TEXT, 0 });
    line_space();
}

static void flow_items(uint32_t from, uint32_t to)
{
    const struct cell *items = w->table.cells;
    for (; from < to; ++from)
        switch (items[from].ch) {
        case ITEM_ROW:   flow_row(); break;
        case ITEM_CELL:  flow_cell(); break;
        case ITEM_SPACE: line_space(); break;
        case ITEM_BREAK: line_end(false); break;
        default:         line_put(items[from]);
        }
}

/* No table after all */
static void table_flow(void)
{
    struct table *t = &w->table;
    t->open = false;
    flow_items(0, t->used);
    t->used = 0;
}

/* The cells of the row at *at, which is an ITEM_ROW; 0 if there are too many.
 * *at goes behind it. covered: columns that a cell above reaches into. */
static uint32_t table_parts(uint32_t *at, uint32_t to, struct part *part, uint8_t *covered)
{
    const struct cell *items = w->table.cells;
    uint8_t below[TABLE_COLUMNS] = { 0 };
    uint32_t count = 0, column = 0, i = *at + 1u;
    while (i < to && items[i].ch != ITEM_ROW) {
        const uint32_t rows = items[i].object >> 8;
        uint32_t columns = items[i].object & 0xFFu;
        while (column < TABLE_COLUMNS && covered[column])
            ++column;
        if (column + columns > TABLE_COLUMNS) {
            if (column >= TABLE_COLUMNS)
                return 0;
            columns = TABLE_COLUMNS - column;
        }
        struct part *p = &part[count++];
        p->at = ++i;
        while (i < to && items[i].ch != ITEM_CELL && items[i].ch != ITEM_ROW)
            ++i;
        p->end = i;
        p->column = column;
        p->columns = columns;
        for (uint32_t c = 0; c < columns; ++c)
            below[column + c] = (uint8_t)(rows - 1u);
        column += columns;
    }
    for (uint32_t c = 0; c < TABLE_COLUMNS; ++c)
        covered[c] = covered[c] ? covered[c] - 1u : below[c];
    *at = i;
    return count ? count : 1u;
}

/* The longest line and the longest word of a cell */
static void measure(const struct part *part, uint32_t *line, uint32_t *word)
{
    const struct cell *items = w->table.cells;
    uint32_t length = 0, letters = 0;
    *line = *word = 0;
    for (uint32_t i = part->at; i < part->end; ++i) {
        const uint8_t ch = items[i].ch;
        letters = ch < ' ' ? 0 : letters + 1u;
        length = ch == ITEM_BREAK ? 0 : ch == ITEM_SPACE && !length ? 0 : length + 1u;
        if (letters > *word)
            *word = letters;
        if (letters && length > *line)
            *line = length;
    }
}

/* False: it does not fit */
static bool table_measure(uint32_t from, uint32_t to)
{
    struct table *t = &w->table;
    struct part *const part = t->part;
    uint8_t covered[TABLE_COLUMNS] = { 0 };
    uint32_t longest[TABLE_COLUMNS] = { 0 }, rows = 0, count, line, word;
    t->columns = 0;
    for (uint32_t at = from; at < to; ++rows) {
        const uint32_t was = at;
        if (!(count = table_parts(&at, to, part, covered)))
            return false;
        if (was + 1u == at)
            continue;                   /* no cells */
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t end = part[i].column + part[i].columns;
            if (end > t->columns)
                t->columns = end;
            measure(&part[i], &line, &word);
            if (part[i].columns == 1 && line > longest[part[i].column])
                longest[part[i].column] = line;
        }
    }
    const uint32_t gap = t->gap = t->head ? 3 : 2;
    /* Cells over several columns may need more than those have */
    memset(covered, 0, sizeof(covered));
    for (uint32_t at = from; at < to;) {
        const uint32_t was = at;
        count = table_parts(&at, to, part, covered);
        for (uint32_t i = 0; was + 1u != at && i < count; ++i) {
            if (part[i].columns == 1)
                continue;
            measure(&part[i], &line, &word);
            uint32_t have = 0;
            for (uint32_t c = 0; c < part[i].columns; ++c)
                if (longest[part[i].column + c])
                    have += longest[part[i].column + c] + (have ? gap : 0);
            if (line > WIDTH)
                line = WIDTH;
            /* A heading over the whole table may break instead */
            if (line > have && part[i].columns < t->columns)
                longest[part[i].column + part[i].columns - 1u] += line - have;
            else if (line && !have)
                longest[part[i].column] = line;
        }
    }
    uint32_t used = 0, sum = 0;
    for (uint32_t c = 0; c < t->columns; ++c) {
        used += longest[c] != 0;
        sum += longest[c];
    }
    if (used < 2)
        return false;
    uint32_t room = WIDTH - indent();
    if (room < used * (gap + 1u))
        return false;
    room -= (used - 1u) * gap;
    if (sum > room) {
        if (rows < 2 && !t->head)
            return false;
        /* Narrow columns get what they want, the others share the rest */
        bool wide[TABLE_COLUMNS] = { false };
        uint32_t left = used, share;
        for (uint32_t c = 0; c < t->columns; ++c)
            wide[c] = longest[c] != 0;
        for (bool again = true; again && left;) {
            again = false;
            share = room / left;
            for (uint32_t c = 0; c < t->columns; ++c)
                if (wide[c] && longest[c] <= share) {
                    wide[c] = false;
                    room -= longest[c];
                    --left;
                    again = true;
                    break;
                }
        }
        share = left ? room / left : 0;
        if (share < 8)
            return false;
        for (uint32_t c = 0; c < t->columns; ++c)
            if (wide[c])
                longest[c] = share;
    }
    for (uint32_t c = 0; c < t->columns; ++c)
        t->width[c] = (uint8_t)longest[c];
    memset(t->covered, 0, sizeof(t->covered));
    t->measured = true;
    t->ruled = !t->head;
    return true;
}

/* As much of a cell as fits in a line of it */
static uint32_t cell_line(uint32_t *at, uint32_t end, struct cell *to, uint32_t width)
{
    const struct cell *items = w->table.cells;
    uint32_t i = *at, n = 0;
    while (i < end) {
        uint32_t from = i;
        bool space = false;
        while (from < end && items[from].ch == ITEM_SPACE) {
            ++from;
            space = n != 0;
        }
        if (from == end || items[from].ch == ITEM_BREAK) {
            i = from + (from != end);
            if (n)
                break;
            continue;
        }
        uint32_t len = 0;
        while (from + len < end && items[from + len].ch >= ' ')
            ++len;
        if (n + space + len > width) {
            if (n)
                break;
            len = width;
        }
        if (space) {
            struct cell c = { ' ', STYLE_TEXT, 0 };
            if (items[from].object == to[n - 1u].object)
                c = (struct cell){ ' ', items[from].style, items[from].object };
            to[n++] = c;
        }
        memcpy(to + n, items + from, len * sizeof(struct cell));
        n += len;
        i = from + len;
    }
    *at = i;
    return n;
}

static void clear_line(struct cell *line, uint8_t ch)
{
    for (uint32_t i = 0; i < WIDTH; ++i)
        line[i] = (struct cell){ ch, STYLE_TEXT, 0 };
}

/* Rows for the items before `to`, the others stay */
static void table_layout(uint32_t to)
{
    struct table *t = &w->table;
    struct part *const part = t->part;
    struct cell *const line = t->line;
    uint32_t at = 0, x[TABLE_COLUMNS + 1u];
    while (at < to && t->cells[at].ch != ITEM_ROW)
        ++at;
    if (!t->measured && !table_measure(at, to)) {
        table_flow();
        return;
    }
    flow_items(0, at);                  /* the caption */
    line_end(false);
    line_word();
    if (w->layout.blank && w->layout.rows && !w->layout.empty)
        emit_row(NULL, 0);
    w->layout.blank = false;
    x[0] = indent();
    for (uint32_t c = 0; c < t->columns; ++c)
        x[c + 1u] = x[c] + t->width[c] + (t->width[c] ? t->gap : 0);
    while (at < to) {
        const uint32_t was = at;
        const uint32_t count = table_parts(&at, to, part, t->covered);
        if (was + 1u == at)
            continue;
        bool more = true;
        for (unsigned lines = 0; more && lines < 500; ++lines) {
            bool any = false;
            more = false;
            clear_line(line, ' ');
            for (uint32_t c = 1; t->head && c < t->columns; ++c)
                if (t->width[c] && x[c] > x[0])
                    line[x[c] - 2u].ch = 0xB3;
            for (uint32_t i = 0; i < count; ++i) {
                const uint32_t c = part[i].column;
                uint32_t last = c + part[i].columns;
                if (last > t->columns)
                    last = t->columns;
                if (c >= last || x[last] == x[c])
                    continue;
                for (uint32_t inner = c + 1u; inner < last; ++inner)
                    if (x[inner] > x[c])
                        line[x[inner] - 2u].ch = ' ';
                if (cell_line(&part[i].at, part[i].end, line + x[c], x[last] - x[c] - t->gap))
                    any = true;
                more |= part[i].at < part[i].end;
            }
            if (any)
                emit_row(line, WIDTH);
        }
        if (!t->ruled) {
            clear_line(line, 0xC4);
            for (uint32_t c = 1; c < t->columns; ++c)
                if (t->width[c] && x[c] > x[0])
                    line[x[c] - 2u].ch = 0xC5;
            for (uint32_t i = 0; i < x[0]; ++i)
                line[i].ch = ' ';
            emit_row(line, x[t->columns] - t->gap);
            t->ruled = true;
        }
    }
    t->used -= to;
    memmove(t->cells, t->cells + to, t->used * sizeof(struct cell));
}

static void table_open(void)
{
    struct table *t = &w->table;
    if (t->open)
        table_flow();
    line_paragraph();
    t->open = true;
    t->in_row = t->in_cell = t->head = t->measured = false;
    t->used = 0;
}

static void table_close(void)
{
    struct table *t = &w->table;
    if (t->open) {
        table_layout(t->used);
        t->open = false;
    }
    line_paragraph();
}

static void table_put(struct cell c)
{
    struct table *t = &w->table;
    /* The first rows of a long table do not wait for its end */
    if (t->used == TABLE_CELLS ||
        (c.ch == ITEM_ROW && t->used > (t->measured ? 0u : TABLE_CELLS / 2u))) {
        uint32_t row = t->used;
        if (c.ch != ITEM_ROW)
            while (--row && t->cells[row].ch != ITEM_ROW) {}
        if (row)
            table_layout(row);
        else
            table_flow();
        if (!t->open || t->used == TABLE_CELLS) {
            if (t->open)
                table_flow();
            if (c.ch == ITEM_ROW)
                flow_row();
            else if (c.ch == ITEM_CELL)
                flow_cell();
            else if (c.ch == ITEM_SPACE)
                line_space();
            else if (c.ch == ITEM_BREAK)
                line_end(false);
            else
                line_put(c);
            return;
        }
    }
    t->cells[t->used++] = c;
}

/* ---- What the tags do --------------------------------------------------- */

static uint8_t current_style(void)
{
    const struct parser *p = &w->parser;
    return p->object ? (p->field ? STYLE_FIELD : STYLE_LINK) : p->heading ? STYLE_HEADING :
           p->bold || p->table_head ? STYLE_BOLD : p->code || p->pre ? STYLE_CODE : STYLE_TEXT;
}

/* An item of a table that may be ordinary text again */
static void put_cell(struct cell c)
{
    if (w->table.open)
        table_put(c);
    else
        line_put(c);
}

static void put(uint8_t ch)
{
    const struct cell c = { ch, current_style(), w->parser.object };
    struct table *t = &w->table;
    w->parser.empty = w->parser.touching = false;
    if (!t->open) {
        line_put(c);
        return;
    }
    if (t->in_row && !t->in_cell) {
        table_put((struct cell){ ITEM_CELL, 0, 0x101 });
        t->in_cell = true;
    }
    put_cell(c);
}

static void put_text(const char *text)  /* CP866 */
{
    while (*text)
        put((uint8_t)*text++);
}

static void put_space(void)
{
    w->parser.touching = false;
    if (w->table.open) {
        if (w->table.used && w->table.cells[w->table.used - 1u].ch >= ' ')
            table_put((struct cell){ ITEM_SPACE, 0, 0 });
    } else {
        line_space();
    }
}

static void new_line(void)
{
    if (!w->table.open)
        line_end(false);
    else if (w->table.in_cell || !w->table.in_row)
        table_put((struct cell){ ITEM_BREAK, 0, 0 });
}

static void new_paragraph(void)
{
    if (w->table.open)
        new_line();
    else
        line_paragraph();
}

static void put_marker(const char *text)
{
    if (w->table.open) {
        put_text(text);
        w->parser.empty = true;
    } else {
        snprintf((char *)w->layout.marker, sizeof(w->layout.marker), "%s", text);
    }
}

static const char *attribute(const char *name) { return html_attribute(&w->html, name); }

static uint32_t number(const char *text, uint32_t otherwise)
{
    uint32_t n = 0;
    if (!text || *text < '0' || *text > '9')
        return otherwise;
    while (*text >= '0' && *text <= '9' && n < 100000)
        n = n * 10 + (uint32_t)(*text++ - '0');
    return n;
}

static bool contains(const char *text, const char *part)    /* `part` in lower case */
{
    for (; *text; ++text) {
        const char *a = text, *b = part;
        while (*b && (*a >= 'A' && *a <= 'Z' ? *a + 0x20 : *a) == *b) {
            ++a;
            ++b;
        }
        if (!*b)
            return true;
    }
    return false;
}

enum {
    TAG_NONE, TAG_BLOCK, TAG_PARAGRAPH, TAG_HEADING, TAG_BOLD, TAG_CODE, TAG_PRE, TAG_LIST,
    TAG_ORDERED, TAG_ITEM, TAG_QUOTE, TAG_DEFINITIONS, TAG_TERM, TAG_DEFINITION, TAG_BREAK,
    TAG_RULE, TAG_LINK, TAG_IMAGE, TAG_TABLE, TAG_ROW, TAG_CELL, TAG_HEAD_CELL, TAG_FORM,
    TAG_INPUT, TAG_BUTTON, TAG_SELECT, TAG_OPTION, TAG_AREA, TAG_TITLE, TAG_META, TAG_BASE,
    TAG_SKIP, TAG_RAW, TAG_FRAME, TAG_Q, TAG_CAPTION
};

/* May be hidden as a whole: its end is never left out */
#define HIDES 0x80u

static uint8_t tag_kind(const char *name)
{
    static const struct { char name[12]; uint8_t kind; } tags[] = {
        { "a", TAG_LINK }, { "address", TAG_BLOCK }, { "article", TAG_BLOCK },
        { "aside", TAG_BLOCK | HIDES }, { "audio", TAG_SKIP }, { "b", TAG_BOLD },
        { "base", TAG_BASE }, { "blockquote", TAG_QUOTE }, { "br", TAG_BREAK },
        { "button", TAG_BUTTON | HIDES }, { "canvas", TAG_SKIP }, { "caption", TAG_CAPTION },
        { "center", TAG_BLOCK }, { "code", TAG_CODE }, { "dd", TAG_DEFINITION },
        { "details", TAG_BLOCK }, { "dialog", TAG_SKIP }, { "div", TAG_BLOCK | HIDES },
        { "dl", TAG_DEFINITIONS }, { "dt", TAG_TERM }, { "em", TAG_BOLD },
        { "fieldset", TAG_BLOCK }, { "figcaption", TAG_BLOCK }, { "figure", TAG_BLOCK },
        { "footer", TAG_BLOCK | HIDES }, { "form", TAG_FORM | HIDES }, { "frame", TAG_FRAME },
        { "h1", TAG_HEADING }, { "h2", TAG_HEADING }, { "h3", TAG_HEADING },
        { "h4", TAG_HEADING }, { "h5", TAG_HEADING }, { "h6", TAG_HEADING },
        { "header", TAG_BLOCK | HIDES }, { "hr", TAG_RULE }, { "i", TAG_BOLD },
        { "iframe", TAG_SKIP }, { "img", TAG_IMAGE }, { "input", TAG_INPUT }, { "kbd", TAG_CODE },
        { "legend", TAG_BLOCK }, { "li", TAG_ITEM }, { "main", TAG_BLOCK },
        { "menu", TAG_LIST | HIDES }, { "meta", TAG_META }, { "nav", TAG_BLOCK | HIDES },
        { "object", TAG_SKIP }, { "ol", TAG_ORDERED | HIDES }, { "option", TAG_OPTION },
        { "p", TAG_PARAGRAPH }, { "pre", TAG_PRE }, { "q", TAG_Q }, { "samp", TAG_CODE },
        { "script", TAG_RAW }, { "section", TAG_BLOCK | HIDES }, { "select", TAG_SELECT },
        { "span", TAG_NONE | HIDES }, { "strong", TAG_BOLD }, { "style", TAG_RAW },
        { "summary", TAG_BLOCK }, { "svg", TAG_SKIP }, { "table", TAG_TABLE | HIDES },
        { "td", TAG_CELL }, { "template", TAG_SKIP }, { "textarea", TAG_AREA },
        { "th", TAG_HEAD_CELL }, { "title", TAG_TITLE }, { "tr", TAG_ROW }, { "tt", TAG_CODE },
        { "ul", TAG_LIST | HIDES }, { "video", TAG_SKIP }, { "xmp", TAG_PRE }
    };
    for (unsigned i = 0; i < sizeof(tags) / sizeof(tags[0]); ++i)
        if (!strcmp(tags[i].name, name))
            return tags[i].kind;
    return TAG_NONE;
}

static void push_level(uint8_t tag, uint32_t deeper)
{
    struct parser *p = &w->parser;
    const uint32_t left = indent();
    if (p->levels < LEVELS) {
        struct level *l = &p->level[p->levels];
        l->tag = tag;
        l->base = (uint8_t)left;
        l->indent = (uint8_t)(left + deeper > WIDTH / 2u ? WIDTH / 2u : left + deeper);
        l->number = 0;
    }
    ++p->levels;
}

static void pop_level(uint8_t tag)
{
    struct parser *p = &w->parser;
    if (p->levels > LEVELS) {
        --p->levels;
        return;
    }
    for (uint32_t i = p->levels; i--;)
        if (p->level[i].tag == tag) {
            p->levels = i;
            return;
        }
}

static struct level *top_level(void)
{
    struct parser *p = &w->parser;
    return p->levels && p->levels <= LEVELS ? &p->level[p->levels - 1u] : NULL;
}

static uint8_t plus(uint8_t depth) { return depth < 255 ? depth + 1u : depth; }
static uint8_t minus(uint8_t depth) { return depth ? depth - 1u : 0; }

/* Text goes to parser.text now */
static void collect(uint8_t what)
{
    w->parser.collect = what;
    w->parser.collected = 0;
}

static const char *collected(void)
{
    struct parser *p = &w->parser;
    while (p->collected && is_space((uint8_t)p->text[p->collected - 1u]))
        --p->collected;
    p->text[p->collected] = 0;
    p->collect = COLLECT_NOTHING;
    return p->text;
}

/* A record for a field. The value is what field.capacity has room for. */
static uint16_t add_field(struct field *f, const char *name, const char *value)
{
    char *p = w->scratch;
    const uint32_t name_len = (uint32_t)strnlen(name ? name : "", 200);
    uint32_t len = (uint32_t)strlen(value);
    if (len >= f->capacity)
        len = f->capacity - 1u;
    f->form = w->parser.form;
    memcpy(p, f, sizeof(*f));
    p += sizeof(*f);
    memcpy(p, name ? name : "", name_len);
    p += name_len;
    *p++ = 0;
    memset(p, 0, f->capacity);
    memcpy(p, value, len);
    p += f->capacity;
    const uint16_t id = new_id();
    append(REC_FIELD, id, 0, w->scratch, (uint32_t)(p - w->scratch), NULL, 0);
    return id;
}

/* The cells of a field. What is in them comes from its record, see draw_row(). */
static void put_field(uint16_t id, const char *text, uint32_t width)
{
    struct parser *p = &w->parser;
    const uint16_t link = p->object;
    const bool was = p->field;
    p->object = id;
    p->field = true;
    if (!text)
        while (width--)
            put(HARD_SPACE);
    else
        for (; *text; ++text)
            put(*text == ' ' ? HARD_SPACE : (uint8_t)*text);
    p->object = link;
    p->field = was;
}

static void start_input(void)
{
    const char *type = attribute("type"), *name = attribute("name"), *value = attribute("value");
    struct field f = { 0 };
    char text[48];
    if (!type)
        type = "";
    f.capacity = 1;
    if (value)
        f.capacity += (uint16_t)strlen(value);
    if (contains(type, "hidden")) {
        add_field(&f, name, value ? value : "");
    } else if (contains(type, "submit") || contains(type, "image")) {
        const char *shown = value && *value ? value : attribute("alt");
        f.type = FIELD_SUBMIT;
        const uint16_t id = add_field(&f, name, value ? value : "");
        text[0] = '[';
        text[1] = ' ';
        const unsigned n = show_utf8(text + 2, sizeof(text) - 4u,
                                     shown && *shown ? shown : "Submit");
        memcpy(text + 2 + n, " ]", 3);
        put_field(id, text, 0);
    } else if (contains(type, "checkbox") || contains(type, "radio")) {
        f.type = contains(type, "radio") ? FIELD_RADIO : FIELD_CHECK;
        f.checked = attribute("checked") != NULL;
        if (!value)
            f.capacity = 3;
        put_field(add_field(&f, name, value ? value : "on"),
                  f.type == FIELD_RADIO ? "( )" : "[ ]", 0);
    } else if (!contains(type, "button") && !contains(type, "reset") && !contains(type, "file")) {
        f.type = contains(type, "password") ? FIELD_PASSWORD : FIELD_TEXT;
        const uint32_t width = number(attribute("size"), 20);
        f.width = (uint8_t)(width < 4 ? 4 : width > 50 ? 50 : width);
        if (f.capacity < 256)
            f.capacity = 256;
        put_field(add_field(&f, name, value ? value : ""), NULL, f.width);
    }
}

/* <select>: the options are collected in w->scratch */
static void end_option(void)
{
    struct parser *p = &w->parser;
    if (!p->in_option)
        return;
    p->in_option = false;
    struct field *f = (struct field *)w->scratch;
    const char *text = collected();
    const char *value = w->scratch + p->option_at;      /* from the attribute */
    const uint32_t value_len = p->select_used - p->option_at;
    char shown[40];
    const uint32_t len = show_utf8(shown, sizeof(shown), text) + 1u;
    if (len > f->width)
        f->width = (uint8_t)len;
    if (p->option_at + len + value_len + strlen(text) + 2u > SCRATCH_SIZE)
        return;
    if (value_len) {
        memmove(w->scratch + p->option_at + len, value, value_len);
    } else {
        strcpy(w->scratch + p->option_at + len, text);
        p->select_used += (uint32_t)strlen(text) + 1u;
    }
    memcpy(w->scratch + p->option_at, shown, len);
    p->select_used += len;
    f->options++;
}

static void end_select(void)
{
    struct parser *p = &w->parser;
    if (!p->in_select)
        return;
    end_option();
    p->in_select = false;
    p->collect = COLLECT_NOTHING;
    struct field *f = (struct field *)w->scratch;
    if (!f->options)
        return;
    f->capacity = (uint16_t)(p->select_used - sizeof(*f));
    const uint16_t id = new_id();
    const uint32_t width = f->width + 1u;
    append(REC_FIELD, id, 0, w->scratch, p->select_used, NULL, 0);
    put_field(id, NULL, width);
}

static void start_select(void)
{
    struct parser *p = &w->parser;
    end_select();
    struct field *f = (struct field *)w->scratch;
    memset(f, 0, sizeof(*f));
    f->type = FIELD_SELECT;
    f->form = p->form;
    const char *name = attribute("name");
    snprintf(field_name(f), 200, "%s", name ? name : "");
    p->select_used = (uint32_t)(field_value(f) - w->scratch);
    p->in_select = true;
    collect(COLLECT_DROP);
}

static void start_option(void)
{
    struct parser *p = &w->parser;
    if (!p->in_select)
        return;
    end_option();
    struct field *f = (struct field *)w->scratch;
    const char *value = attribute("value");
    collect(COLLECT_OPTION);
    if (p->select_used + 2u * TEXT_SIZE + (value ? strlen(value) : 0) > SCRATCH_SIZE) {
        collect(COLLECT_DROP);          /* no room for more */
        return;
    }
    p->in_option = true;
    p->option_at = p->select_used;
    if (value) {
        strcpy(w->scratch + p->option_at, value);
        p->select_used += (uint32_t)strlen(value) + 1u;
    }
    if (attribute("selected"))
        f->chosen = f->options;
}

static void end_area(void)
{
    struct parser *p = &w->parser;
    if (p->collect != COLLECT_AREA)
        return;
    p->text[p->collected] = 0;
    p->collect = COLLECT_NOTHING;
    p->area.capacity = TEXT_SIZE;
    put_field(add_field(&p->area, p->area_name, p->text), NULL, p->area.width);
}

static void end_link(void)
{
    struct parser *p = &w->parser;
    if (p->object && !p->field && p->empty && p->label[0]) {
        /* Only a picture, but it leads somewhere */
        put_text("[");
        put_text(p->label);
        put_text("]");
    }
    if (p->object)
        p->touching = !p->empty;
    p->object = 0;
    p->field = false;
}

static void add_link(const char *href)
{
    struct parser *p = &w->parser;
    while (is_space((uint8_t)*href))
        ++href;
    uint32_t len = (uint32_t)strlen(href);
    while (len && is_space((uint8_t)href[len - 1u]))
        --len;
    const uint16_t id = new_id();
    if (!id || append(REC_LINK, id, 0, href, len, "", 1) == NONE)
        return;
    if (p->touching)
        put_space();                    /* two links are not one word */
    p->object = id;
    p->field = false;
    p->empty = true;
}

static void start_link(void)
{
    struct parser *p = &w->parser;
    end_link();
    const char *href = attribute("href");
    if (!href || contains(href, "javascript:"))
        return;
    add_link(href);
    /* A name, if the link has no text: the last part of the address */
    const char *label = *href == '#' ? "" : attribute("aria-label");
    if (*href != '#' && (!label || !*label))
        label = attribute("title");
    if (*href != '#' && (!label || !*label)) {
        const char *const end = href + strcspn(href, "?#"), *from = end;
        while (from > href && from[-1] != '/')
            --from;
        snprintf(w->url, sizeof(p->label), "%.*s", (int)(end - from), from);
        label = *w->url ? w->url : "link";
    }
    show_utf8(p->label, sizeof(p->label), label);
}

static void start_cell(bool head)
{
    struct table *t = &w->table;
    end_link();
    w->parser.table_head = head;
    if (!t->open) {
        flow_cell();
        return;
    }
    uint32_t columns = number(attribute("colspan"), 1), rows = number(attribute("rowspan"), 1);
    if (!columns || columns > TABLE_COLUMNS)
        columns = columns ? TABLE_COLUMNS : 1;
    if (!rows || rows > 200)
        rows = rows ? 200 : 1;
    t->head |= head;
    if (!t->in_row)
        table_put((struct cell){ ITEM_ROW, 0, 0 });     /* <tr> was left out */
    if (t->open)
        table_put((struct cell){ ITEM_CELL, 0, (uint16_t)(rows << 8 | columns) });
    t->in_row = t->in_cell = true;
}

static void start_row(void)
{
    end_link();
    w->parser.table_head = false;
    w->table.in_row = true;
    w->table.in_cell = false;
    if (w->table.open)
        table_put((struct cell){ ITEM_ROW, 0, 0 });
    else
        flow_row();
}

static void start_meta(void)
{
    const char *content = attribute("content"), *what = attribute("http-equiv");
    if (!content || !what || !contains(what, "refresh") || w->refresh[0])
        return;
    w->refresh_delay = number(content, 0);
    const char *url = content + strcspn(content, ";,");
    while (*url && (is_space((uint8_t)*url) || *url == ';' || *url == ','))
        ++url;
    if ((url[0] | 0x20) != 'u' || (url[1] | 0x20) != 'r' || (url[2] | 0x20) != 'l')
        return;
    url += 3;
    while (is_space((uint8_t)*url) || *url == '=')
        ++url;
    const char quote = *url == '\'' || *url == '"' ? *url++ : 0;
    snprintf(w->refresh, sizeof(w->refresh), "%s", url);
    if (quote)
        w->refresh[strcspn(w->refresh, quote == '"' ? "\"" : "'")] = 0;
    if (w->refresh_delay > 3 && w->refresh[0]) {
        put_text("This page goes on");
        put_space();
        add_link(w->refresh);
        put_text("here");
        end_link();
        new_paragraph();
    }
}

static void start_tag(uint8_t kind)
{
    struct parser *p = &w->parser;
    const bool in_table = w->table.open;
    struct level *level = top_level();
    const char *text;
    char marker[8];
    if (p->in_select && kind != TAG_OPTION && kind != TAG_SELECT && kind != TAG_RAW)
        return;
    text = attribute("id");
    if (!text && kind == TAG_LINK)
        text = attribute("name");
    if (text && *text && strlen(text) < sizeof(w->fragment))
        append_text(REC_ANCHOR, 0, 0, text);
    switch (kind) {
    case TAG_BLOCK:
        new_line();
        break;
    case TAG_CAPTION:
    case TAG_PARAGRAPH:
        new_paragraph();
        break;
    case TAG_HEADING:
        new_paragraph();
        p->heading = 1;
        break;
    case TAG_BOLD:
        p->bold = plus(p->bold);
        break;
    case TAG_CODE:
        p->code = plus(p->code);
        break;
    case TAG_PRE:
        new_paragraph();
        p->pre = plus(p->pre);
        p->cr = true;                   /* a new line right after it does not count */
        break;
    case TAG_LIST:
    case TAG_ORDERED:
        if (p->levels || in_table)
            new_line();
        else
            new_paragraph();
        push_level(kind, kind == TAG_LIST ? 3 : 4);
        if (p->levels <= LEVELS)
            top_level()->number = (uint16_t)(number(attribute("start"), 1) - 1u);
        break;
    case TAG_ITEM:
        new_line();
        if (level && level->tag == TAG_ORDERED) {
            level->number = (uint16_t)number(attribute("value"), level->number + 1u);
            snprintf(marker, sizeof(marker), "%u. ", level->number);
            put_marker(marker);
        } else {
            put_marker("\xF9 ");
        }
        break;
    case TAG_QUOTE:
        new_paragraph();
        push_level(kind, 4);
        break;
    case TAG_DEFINITIONS:
        new_paragraph();
        push_level(kind, 0);
        break;
    case TAG_TERM:
    case TAG_DEFINITION:
        new_line();
        if (level && level->tag == TAG_DEFINITIONS)
            level->indent = (uint8_t)(level->base + (kind == TAG_TERM ? 0 : 4));
        break;
    case TAG_BREAK:
        if (!in_table)
            line_end(true);
        else
            new_line();
        break;
    case TAG_RULE:
        new_line();
        if (!in_table)
            for (uint32_t i = indent(); i < WIDTH; ++i)
                put(0xC4);
        new_line();
        break;
    case TAG_LINK:
        start_link();
        break;
    case TAG_IMAGE:
        text = attribute("alt");
        if (text && *text) {
            show_utf8(w->url, 256, text);
            put('[');
            for (const char *c = w->url; *c; ++c)
                if (is_space((uint8_t)*c))
                    put_space();
                else
                    put((uint8_t)*c);
            put(']');
        }
        break;
    case TAG_TABLE:
        end_link();
        table_open();
        break;
    case TAG_ROW:
        start_row();
        break;
    case TAG_CELL:
    case TAG_HEAD_CELL:
        start_cell(kind == TAG_HEAD_CELL);
        break;
    case TAG_FORM:
        if (!in_table)
            new_line();
        p->form = new_id();
        text = attribute("action");
        append_text(REC_FORM, p->form, attribute("method") && contains(attribute("method"), "post"),
                    text ? text : "");
        break;
    case TAG_INPUT:
        start_input();
        break;
    case TAG_BUTTON:
        end_link();
        text = attribute("type");
        /* The others are for scripts */
        if (p->form && (!text || contains(text, "submit"))) {
            struct field f = { 0 };
            f.type = FIELD_SUBMIT;
            text = attribute("value");
            f.capacity = (uint16_t)(text ? strlen(text) + 1u : 1u);
            p->object = add_field(&f, attribute("name"), text ? text : "");
            p->field = true;
            put('[');
            put(HARD_SPACE);
        }
        break;
    case TAG_SELECT:
        start_select();
        break;
    case TAG_OPTION:
        start_option();
        break;
    case TAG_AREA:
        memset(&p->area, 0, sizeof(p->area));
        p->area.type = FIELD_TEXT;
        p->area.width = 50;
        text = attribute("name");
        snprintf(p->area_name, sizeof(p->area_name), "%s", text ? text : "");
        collect(COLLECT_AREA);
        break;
    case TAG_TITLE:
        collect(COLLECT_TITLE);
        break;
    case TAG_META:
        start_meta();
        break;
    case TAG_BASE:
        text = attribute("href");
        if (text && *text && here()->base == NONE)
            here()->base = append_text(REC_BASE, 0, 0, text);
        break;
    case TAG_FRAME:
        text = attribute("src");
        if (text) {
            new_line();
            add_link(text);
            put_text("[Frame:");
            put_space();
            const char *name = attribute("name");
            show_utf8(p->label, sizeof(p->label), name && *name ? name : text);
            put_text(p->label);
            put(']');
            end_link();
            new_line();
        }
        break;
    case TAG_Q:
        put('"');
        break;
    default:
        break;
    }
}

static void end_tag(uint8_t kind)
{
    struct parser *p = &w->parser;
    if (p->in_select && kind != TAG_OPTION && kind != TAG_SELECT)
        return;
    switch (kind) {
    case TAG_BLOCK:
    case TAG_ITEM:
        new_line();
        break;
    case TAG_CAPTION:
    case TAG_PARAGRAPH:
        new_paragraph();
        break;
    case TAG_HEADING:
        p->heading = 0;
        new_paragraph();
        break;
    case TAG_BOLD:
        p->bold = minus(p->bold);
        break;
    case TAG_CODE:
        p->code = minus(p->code);
        break;
    case TAG_PRE:
        new_paragraph();
        p->pre = minus(p->pre);
        break;
    case TAG_LIST:
    case TAG_ORDERED:
    case TAG_QUOTE:
    case TAG_DEFINITIONS:
        new_line();
        pop_level(kind);
        w->layout.marker[0] = 0;
        if (!p->levels)
            new_paragraph();
        break;
    case TAG_LINK:
        end_link();
        break;
    case TAG_TABLE:
        end_link();
        p->table_head = false;
        table_close();
        break;
    case TAG_CELL:
    case TAG_HEAD_CELL:
        end_link();
        p->table_head = false;
        break;
    case TAG_FORM:
        if (!w->table.open)
            new_line();
        p->form = 0;
        break;
    case TAG_BUTTON:
        if (p->field) {
            put(HARD_SPACE);
            put(']');
            p->object = 0;
            p->field = false;
            put_space();
        }
        break;
    case TAG_SELECT:
        end_select();
        break;
    case TAG_OPTION:
        end_option();
        if (p->in_select)
            collect(COLLECT_DROP);
        break;
    case TAG_AREA:
        end_area();
        break;
    case TAG_TITLE:
        if (p->collect == COLLECT_TITLE) {
            const char *title = collected();
            if (!here()->title[0])
                show_utf8(here()->title, sizeof(here()->title), title);
            w->dirty = true;
        }
        break;
    case TAG_Q:
        put('"');
        break;
    default:
        break;
    }
}

/* ---- Text and tags ------------------------------------------------------ */

static void collect_char(uint32_t c)
{
    struct parser *p = &w->parser;
    if (p->collect != COLLECT_AREA && is_space(c)) {
        c = ' ';
        if (!p->collected || p->text[p->collected - 1u] == ' ')
            return;
    }
    if (p->collect != COLLECT_DROP && p->collected + 5u < sizeof(p->text))
        p->collected = (uint32_t)(html_utf8_put(p->text + p->collected, c) - p->text);
}

static void on_text(void *context, uint32_t c)
{
    struct parser *p = &w->parser;
    (void)context;
    if (p->collect) {
        collect_char(c);
        return;
    }
    if (p->pre) {
        /* CR LF is one new line; p->cr also stands for <pre> */
        const bool ignored = p->cr && c == '\n';
        p->cr = c == '\r';
        if (ignored)
            return;
        if (c == '\n' || c == '\r') {
            if (w->table.open)
                new_line();
            else
                line_end(true);
        } else if (c == '\t') {
            const struct layout *l = &w->layout;
            const uint32_t column = l->length + l->word_length - (l->length ? indent() : 0);
            for (uint32_t i = 8u - column % 8u; i; --i)
                put(HARD_SPACE);
        } else if (c == ' ') {
            put(HARD_SPACE);
        }
    }
    if (is_space(c)) {
        if (!p->pre)
            put_space();
        return;
    }
    uint8_t ch[4];
    const unsigned n = to_screen(c, ch);
    for (unsigned i = 0; i < n; ++i)
        put(ch[i]);
}

static void on_tag(void *context, const char *name, int closing)
{
    const uint8_t kind = tag_kind(name);
    (void)context;
    if (closing) {
        end_tag(kind & ~HIDES);
        return;
    }
    const char *style = attribute("style");
    if (kind == TAG_SKIP ||
        (kind & HIDES && (attribute("hidden") ||
                          (style && (contains(style, "display:none") ||
                                     contains(style, "display: none"))))))
        html_skip(&w->html);
    else
        start_tag(kind & ~HIDES);
}

static const char *const wanted[] = {   /* attributes */
    "href", "id", "name", "alt", "title", "aria-label", "type", "value", "size", "checked",
    "selected", "action", "method", "content", "http-equiv", "colspan", "rowspan", "hidden",
    "style", "src", "start", NULL
};
static const dos_net_html_events page_events = { on_text, on_tag, wanted };
static const dos_net_html_events text_events = { on_text, NULL, NULL };

/* ---- The screen --------------------------------------------------------- */

/* ASCII or CP866; the others have 0x100 and their scan code */
enum { KEY_F1 = 0x13B, KEY_F2, KEY_F3, KEY_F4, KEY_F5, KEY_F6, KEY_F7, KEY_F8, KEY_F9, KEY_F10,
       KEY_HOME = 0x147, KEY_UP, KEY_PAGE_UP, KEY_LEFT = 0x14B, KEY_RIGHT = 0x14D,
       KEY_END = 0x14F, KEY_DOWN, KEY_PAGE_DOWN, KEY_DELETE = 0x153, KEY_BACK_TAB = 0x10F,
       KEY_ALT_LEFT = 0x19B, KEY_ALT_RIGHT = 0x19D, KEY_CLICK = 0x200,
       KEY_ESC = 27, KEY_ENTER = 13, KEY_TAB = 9, KEY_BACKSPACE = 8 };

static uint8_t colour(uint8_t style, bool selected)
{
    static const uint8_t colours[] = { 0x07, 0x0F, 0x0E, 0x0B, 0x03, 0x17, 0x70, 0x30, 0x60 };
    static const uint8_t mono[] = { 0x07, 0x0F, 0x0F, 0x01, 0x07, 0x70, 0x70, 0x70, 0x70 };
    if (selected)
        return !w->mono ? colours[STYLE_SELECTED] : style == STYLE_FIELD ? 0x0F : 0x70;
    return (w->mono ? mono : colours)[style];
}

/* INT 33h; r: AX to DX. The pointer is a cell of the screen that the driver
 * has changed: it goes before anything is drawn, read_key() shows it again. */
static void mouse(uint16_t r[4], unsigned ax, unsigned bx)
{
    r[0] = (uint16_t)ax;
    r[1] = (uint16_t)bx;
    r[2] = r[3] = 0;
    w->shell->mouse(w->shell->context, r);
}

static void show_pointer(bool show)
{
    uint16_t r[4];
    if (!w->mouse || w->pointer == show)
        return;
    w->pointer = show;
    mouse(r, show ? 1 : 2, 0);
}

static void screen_put(uint32_t x, uint32_t y, uint8_t ch, uint8_t attribute)
{
    if (w->pointer)
        show_pointer(false);
    pstore16(w->video + 2u * (y * WIDTH + x), (uint16_t)(attribute << 8 | glyph(ch)));
}

/* Text of CP866, then spaces up to `width` */
static void screen_text(uint32_t x, uint32_t y, uint32_t width, const char *text, uint8_t attribute)
{
    while (width--) {
        screen_put(x++, y, *text ? (uint8_t)*text : ' ', attribute);
        text += *text != 0;
    }
}

static void video(unsigned ax, unsigned bx, unsigned cx, unsigned dx)
{
    w->shell->video(w->shell->context, (uint16_t)ax, (uint16_t)bx, (uint16_t)cx, (uint16_t)dx);
}

static void show_cursor(uint32_t x, uint32_t y)
{
    video(0x0200, (unsigned)w->video_page << 8, 0, y << 8 | x);
    video(0x0100, 0, w->cursor_shape, 0);
}

static void hide_cursor(void)
{
    video(0x0100, 0, 0x2000, 0);
}

/* What a field shows at a column of it, or 0 for what is in the row */
static uint8_t field_cell(struct field *f, uint32_t column, uint32_t width)
{
    char text[WIDTH];
    switch (f->type) {
    case FIELD_TEXT:
    case FIELD_PASSWORD:
        if (column >= show_utf8(text, sizeof(text), field_value(f)))
            return ' ';
        return f->type == FIELD_PASSWORD ? '*' : (uint8_t)text[column];
    case FIELD_CHECK:
        return column == 1 ? (f->checked ? 'x' : ' ') : 0;
    case FIELD_RADIO:
        return column == 1 ? (f->checked ? 0xF9 : ' ') : 0;
    case FIELD_SELECT: {
        const char *label = field_option(f, f->chosen, false);
        return column + 1u == width ? 0x19 : column < strlen(label) ? (uint8_t)label[column] : ' ';
    }
    default:
        return 0;
    }
}

static void draw_row(uint32_t y, uint32_t at)
{
    const struct visit *v = here();
    uint32_t x = 0;
    if (at != NONE) {
        const struct record *r = record(v, at);
        const struct span *s = (const struct span *)(r + 1);
        const uint8_t *text = (const uint8_t *)(s + r->count);
        for (unsigned i = 0; i < r->count; ++i, ++s) {
            const uint8_t normal = colour(s->style, s->object && s->object == v->selected);
            struct field *f = NULL;
            if (s->style == STYLE_FIELD && s->object) {
                const uint32_t field = find_object(v, s->object, at);
                if (field != NONE)
                    f = field_of(v, field);
            }
            for (uint32_t c = 0; c < s->length; ++c, ++x) {
                uint8_t ch = f ? field_cell(f, c, s->length) : 0;
                if (!ch)
                    ch = text[x];
                screen_put(x, y, ch, at == w->found && x - w->found_at < w->found_len ?
                           colour(STYLE_FOUND, false) : normal);
            }
        }
    }
    screen_text(x, y, WIDTH - x, "", colour(STYLE_TEXT, false));
}

/* What a click can stand for in the first and the last line: a key */
struct button {
    uint8_t x, width;
    uint16_t key;
};

/* Those of the first line */
static unsigned title_buttons(struct button b[4])
{
    const struct visit *v = here();
    unsigned n = 0;
    uint8_t x = 1;
    if (w->now) {
        b[n++] = (struct button){ x, 7, KEY_BACKSPACE };
        x += 8;
    }
    if (w->now + 1u < w->visits)
        b[n++] = (struct button){ x, 5, KEY_F8 };
    if (w->shown && (v->top != first_row(v) || next_row(v, w->row_at[w->shown - 1u]) != NONE)) {
        b[n++] = (struct button){ WIDTH - 7u, 3, KEY_PAGE_UP };
        b[n++] = (struct button){ WIDTH - 4u, 3, KEY_PAGE_DOWN };
    }
    return n;
}

static void draw_title(void)
{
    const struct visit *v = here();
    struct button b[4];
    uint32_t from = 1, to = WIDTH - 1u;
    char right[16] = "";
    const uint32_t last = w->shown ? w->row_at[w->shown - 1u] : 0;
    if (v->size && next_row(v, last) != NONE)
        snprintf(right, sizeof(right), " %u%%", (unsigned)(last * 100ull / v->size));
    else if (v->size && v->top != first_row(v))
        snprintf(right, sizeof(right), " End");
    for (unsigned i = 0, n = title_buttons(b); i < n; ++i) {
        const bool scrolls = b[i].key == KEY_PAGE_UP || b[i].key == KEY_PAGE_DOWN;
        screen_text(b[i].x, 0, b[i].width, b[i].key == KEY_BACKSPACE ? "[\x11" "Bksp]" :
                    b[i].key == KEY_F8 ? "[\x10" "F8]" : b[i].key == KEY_PAGE_UP ? "[\x1E]" : "[\x1F]",
                    colour(STYLE_BAR, false));
        if (!scrolls)
            from = b[i].x + b[i].width + 1u;
        else if (b[i].x < to)
            to = b[i].x;
    }
    const uint32_t n = (uint32_t)strlen(right);
    screen_put(0, 0, ' ', colour(STYLE_BAR, false));
    screen_put(from - 1u, 0, ' ', colour(STYLE_BAR, false));
    screen_text(from, 0, to - n - from, v->title[0] ? v->title : v->address,
                colour(STYLE_BAR, false));
    screen_text(to - n, 0, n, right, colour(STYLE_BAR, false));
    screen_put(WIDTH - 1u, 0, ' ', colour(STYLE_BAR, false));
}

/* The keys that the last line shows: alone, and beside what Enter does */
struct hint {
    uint16_t key;
    const char *text;
};

static const struct hint page_hints[] = {
    { KEY_F1, "F1 Help  " }, { KEY_F6, "F6 Address  " }, { KEY_F7, "F7 Find  " },
    { KEY_LEFT, "\x1B" }, { KEY_RIGHT, "\x1A Links  " }, { KEY_ENTER, "Enter Open  " },
    { KEY_BACKSPACE, "Backspace Back  " }, { KEY_F10, "F10 Exit" }, { 0, NULL }
};
static const struct hint field_hints[] = {
    { KEY_ENTER, "Enter Send  " }, { KEY_TAB, "Tab Next  " }, { KEY_BACK_TAB, "Shift+Tab Previous  " },
    { KEY_ESC, "ESC Leave  " }, { KEY_F6, "F6 Address  " }, { KEY_ALT_LEFT, "Alt+\x1B Back" },
    { 0, NULL }
};

static const struct hint more_hints[] = {
    { KEY_LEFT, "\x1B" }, { KEY_RIGHT, "\x1A Links  " }, { KEY_F6, "F6 Address  " },
    { KEY_F1, "F1 Help" }, { 0, NULL }
};

static bool is_text(const struct field *f)
{
    return f->type == FIELD_TEXT || f->type == FIELD_PASSWORD;
}

/* The key that a place in the first or the last line stands for, or 0 */
static unsigned key_at(uint32_t x, uint32_t y)
{
    struct button b[4];
    if (!y)
        for (unsigned i = 0, n = title_buttons(b); i < n; ++i)
            if (x - b[i].x < b[i].width)
                return b[i].key;
    if (y == w->height - 1u) {
        uint32_t from = w->hints_at;
        for (const struct hint *h = w->hints; h && h->text; from += (uint32_t)strlen(h++->text)) {
            uint32_t n = (uint32_t)strlen(h->text);
            while (h->text[n - 1u] == ' ')
                --n;
            if (x - from < n)
                return h->key;
        }
    }
    return 0;
}

/* The last line: a message, how the loading goes on, or where a link leads */
static void draw_status(void)
{
    const struct visit *v = here();
    char text[WIDTH + 1u];
    uint32_t received, speed;
    text[0] = 0;
    w->hints = page_hints;
    w->hints_at = 1;
    if (w->message[0]) {
        snprintf(text, sizeof(text), "%s", w->message);
    } else if (w->loading && w->begun) {
        netdrv_http_progress(&received, &speed);
        char total[24] = "";
        if (w->file_total)
            snprintf(total, sizeof(total), " of %u", (unsigned)(w->file_total / 1024u));
        snprintf(text, sizeof(text), "%.40s%s%u%s KB, %u KB/s  ESC stops",
                 w->page ? "" : w->file_name, w->page ? "" : ": ",
                 (unsigned)(received / 1024u), total, (unsigned)(speed / 1024u));
    } else if (v->selected && w->shown) {
        const uint32_t at = find_object(v, v->selected, w->row_at[w->shown - 1u]);
        if (at != NONE && record(v, at)->kind == REC_LINK) {
            strcpy(text, "Enter: ");
            show_utf8(text + 7, sizeof(text) - 7u, (const char *)(record(v, at) + 1));
        } else if (at != NONE && is_text(field_of(v, at))) {
            w->hints = field_hints;
        } else if (at != NONE) {
            snprintf(text, sizeof(text), field_of(v, at)->type == FIELD_SELECT ?
                     "Enter: choose with Up and Down" : field_of(v, at)->type == FIELD_SUBMIT ?
                     "Enter: send the form" : "Enter: change");
        }
        if (text[0]) {
            uint32_t n = 0;
            for (const struct hint *h = more_hints; h->text; ++h)
                n += (uint32_t)strlen(h->text);
            w->hints = more_hints;
            w->hints_at = WIDTH - 1u - n;
        }
    }
    const uint32_t len = (uint32_t)strlen(text);
    if (len && (w->hints != more_hints || len + 3u > w->hints_at))
        w->hints = NULL;
    if (w->hints) {
        memset(text + len, ' ', w->hints_at - 1u - len);
        text[w->hints_at - 1u] = 0;
        for (const struct hint *h = w->hints; h->text; ++h)
            strcat(text, h->text);
    }
    screen_put(0, w->height - 1u, ' ', colour(STYLE_BAR, false));
    screen_text(1, w->height - 1u, WIDTH - 1u, text, colour(STYLE_BAR, false));
}

static uint32_t page_rows(void) { return w->height - 2u; }

static void draw(void)
{
    struct visit *v = here();
    if (v->top == NONE)
        v->top = first_row(v);
    w->shown = 0;
    uint32_t at = v->top;
    for (uint32_t y = 0; y < page_rows(); ++y) {
        if (at != NONE)
            w->row_at[w->shown++] = at;
        draw_row(y + 1u, at);
        if (at != NONE)
            at = next_row(v, at);
    }
    draw_title();
    draw_status();
    w->dirty = false;
}

/* While the page grows: only what is new on the screen */
static void draw_more(void)
{
    struct visit *v = here();
    if (v->top == NONE) {
        draw();
        return;
    }
    while (w->shown < page_rows()) {
        const uint32_t at = next_row(v, w->row_at[w->shown - 1u]);
        if (at == NONE)
            break;
        w->row_at[w->shown++] = at;
        draw_row(w->shown, at);
    }
    draw_title();
    w->dirty = false;
}

static void say(const char *text)
{
    snprintf(w->message, sizeof(w->message), "%s", text);
    w->message[strcspn(w->message, "\n")] = 0;
    draw_status();
}

/* ---- Keys --------------------------------------------------------------- */

/* KEY_CLICK for the left button, the way back for the right one, or 0 */
static unsigned read_mouse(void)
{
    uint16_t r[4];
    if (!w->mouse || !expired(w->next_mouse))
        return 0;
    w->next_mouse = deadline(10);
    show_pointer(true);
    mouse(r, 5, 0);                     /* how often the left one was pressed, and where */
    const uint8_t was = w->buttons;
    w->buttons = (uint8_t)r[0];
    if (r[1]) {
        w->mouse_x = r[2] >> 3;
        w->mouse_y = r[3] >> 3;
        w->repeats = false;
        w->next_repeat = deadline(400);
        return KEY_CLICK;
    }
    if (w->repeats && (w->buttons & 1u) && expired(w->next_repeat)) {
        w->next_repeat = deadline(250);
        return KEY_CLICK;
    }
    return w->buttons & ~was & 2u ? KEY_ALT_LEFT : 0;
}

static unsigned read_key(void)
{
    const uint16_t key = w->shell->key(w->shell->context);
    const uint8_t ch = (uint8_t)key, scan = (uint8_t)(key >> 8);
    if (!key)
        return read_mouse();
    /* The grey keys have E0h; so has a letter, but no such scan code */
    return !ch || (ch == 0xE0 && scan >= 0x47) ? 0x100u | scan : ch;
}

static unsigned wait_key(void)
{
    unsigned key = w->pending;          /* the one that stopped the loading */
    w->pending = 0;
    while (!key)
        key = read_key();
    return key;
}

/* A line of text to edit, at x, y. Returns the key that ended it: one that
 * does nothing here. caret: where to begin and, afterwards, where it was;
 * NONE: at the end, and the first letter replaces it all. */
static unsigned edit(char *text, uint32_t size, uint32_t x, uint32_t y, uint32_t width, bool secret,
                     uint32_t *caret)
{
    uint32_t len = (uint32_t)strlen(text), at = *caret < len ? *caret : len, from = 0;
    bool untouched = *caret == NONE;
    const uint8_t attribute = colour(STYLE_FIELD, false);
    for (;;) {
        if (at < from)
            from = at;
        if (at >= from + width)
            from = at + 1u - width;
        for (uint32_t i = 0; i < width; ++i)
            screen_put(x + i, y, from + i >= len ? ' ' : secret ? '*' : (uint8_t)text[from + i],
                       untouched && len ? colour(STYLE_SELECTED, false) : attribute);
        show_cursor(x + at - from, y);
        const unsigned key = wait_key();
        switch (key) {
        case KEY_CLICK:
            if (w->mouse_y == y && w->mouse_x - x < width) {
                at = from + w->mouse_x - x;
                at = at < len ? at : len;
                break;
            }
            /* fall through */
        case KEY_ENTER:
        case KEY_ESC:
        case KEY_TAB:
            hide_cursor();
            *caret = at;
            return key;
        case KEY_LEFT:  at -= at != 0; break;
        case KEY_RIGHT: at += at != len; break;
        case KEY_HOME:  at = 0; break;
        case KEY_END:   at = len; break;
        case 0x19:                      /* Ctrl+Y */
            at = len = 0;
            text[0] = 0;
            break;
        case KEY_BACKSPACE:
        case KEY_DELETE:
            if (key == KEY_BACKSPACE ? !at : at == len)
                break;
            at -= key == KEY_BACKSPACE;
            memmove(text + at, text + at + 1, len - at);
            --len;
            break;
        default:
            if (key > 0xFF) {
                hide_cursor();
                *caret = untouched ? NONE : at;
                return key;
            }
            if (key < ' ' || key == 0x7F)
                break;
            if (untouched) {
                at = len = 0;
                text[0] = 0;
            }
            if (len + 1u < size) {
                memmove(text + at + 1, text + at, len - at + 1u);
                text[at++] = (char)key;
                ++len;
            }
        }
        untouched = false;
    }
}

/* A question in the last line, with the text in w->input. False: ESC. */
static bool ask(const char *question, uint32_t size)
{
    const uint32_t n = (uint32_t)strlen(question) + 1u;
    screen_text(0, w->height - 1u, WIDTH, "", colour(STYLE_BAR, false));
    screen_text(1, w->height - 1u, n, question, colour(STYLE_BAR, false));
    unsigned key;
    uint32_t caret = NONE;
    do
        key = edit(w->input, size, n, w->height - 1u, WIDTH - n - 1u, false, &caret);
    while (key != KEY_ENTER && key != KEY_ESC && key != KEY_CLICK && key != KEY_ALT_LEFT);
    w->message[0] = 0;
    draw_status();
    return key == KEY_ENTER;
}

/* ---- Moving in the page ------------------------------------------------- */

static bool scroll(int rows)
{
    struct visit *v = here();
    const uint32_t was = v->top;
    if (!w->shown)
        return false;
    uint32_t bottom = w->row_at[w->shown - 1u];
    for (; rows > 0 && w->shown == page_rows() && (bottom = next_row(v, bottom)) != NONE; --rows)
        v->top = next_row(v, v->top);
    for (uint32_t at; rows < 0 && (at = row_before(v, v->top)) != NONE; ++rows)
        v->top = at;
    if (v->top == was)
        return false;
    draw();
    return true;
}

static bool row_has(const struct visit *v, uint32_t at, uint16_t object)
{
    const struct record *r = record(v, at);
    const struct span *s = (const struct span *)(r + 1);
    for (unsigned i = 0; i < r->count; ++i)
        if (s[i].object == object)
            return true;
    return false;
}

static bool on_screen(uint16_t object)
{
    for (uint32_t y = 0; object && y < w->shown; ++y)
        if (row_has(here(), w->row_at[y], object))
            return true;
    return false;
}

/* The link or field after the selected one, or before it, on the screen */
static uint16_t neighbour(bool back)
{
    const struct visit *v = here();
    const uint16_t selected = on_screen(v->selected) ? v->selected :
                              on_screen(w->left) ? w->left : 0;
    uint16_t before = 0;
    bool passed = !selected;
    for (uint32_t y = 0; y < w->shown; ++y) {
        const struct record *r = record(v, w->row_at[y]);
        const struct span *s = (const struct span *)(r + 1);
        for (unsigned i = 0; i < r->count; ++i) {
            if (!s[i].object)
                continue;
            if (s[i].object == selected) {
                if (back)
                    return before;
                passed = true;
            } else if (passed && !back) {
                return s[i].object;
            } else {
                before = s[i].object;
            }
        }
    }
    return back ? before : 0;
}

static void select_next(bool back)
{
    struct visit *v = here();
    uint16_t object = neighbour(back);
    if (!object) {
        /* No further than a screen: nothing should be missed */
        const uint16_t was = v->selected;
        if (!scroll(back ? -(int)(page_rows() - 1u) : (int)(page_rows() - 1u)))
            return;
        v->selected = on_screen(was) ? was : 0;
        object = neighbour(back);
        if (!object && !v->selected) {
            draw();
            return;
        }
    }
    if (object)
        v->selected = object;
    draw();
}

/* What the last click was on: a link or field, or 0; with its first column */
static uint16_t clicked(uint32_t *column)
{
    if (!w->mouse_y || w->mouse_y > w->shown)
        return 0;
    const struct record *r = record(here(), w->row_at[w->mouse_y - 1u]);
    const struct span *s = (const struct span *)(r + 1);
    for (unsigned i = 0; i < r->count; ++i)
        if (w->mouse_x - s[i].column < s[i].length) {
            *column = s[i].column;
            return s[i].object;
        }
    return 0;
}

/* A click on one of the keys that the first and the last line show is that key */
static unsigned translate(unsigned key)
{
    if (key != KEY_CLICK)
        return key;
    const unsigned stands_for = key_at(w->mouse_x, w->mouse_y);
    w->repeats = stands_for == KEY_PAGE_UP || stands_for == KEY_PAGE_DOWN;
    return stands_for ? stands_for : key;
}

/* True: the key moves in the page, also while it is loaded */
static bool move_key(unsigned key)
{
    struct visit *v = here();
    const int page = (int)page_rows() - 1;
    switch (key) {
    case KEY_DOWN:      scroll(1); break;
    case KEY_UP:        scroll(-1); break;
    case ' ':
    case KEY_PAGE_DOWN: scroll(page); break;
    case KEY_PAGE_UP:   scroll(-page); break;
    case KEY_HOME:      scroll(-0x7FFFFFFF); break;
    case KEY_END:       scroll(0x7FFFFFFF); break;
    case KEY_RIGHT:
    case KEY_TAB:       select_next(false); return true;
    case KEY_LEFT:
    case KEY_BACK_TAB:  select_next(true); return true;
    default:            return false;
    }
    if (v->selected && !on_screen(v->selected)) {
        v->selected = 0;
        draw_status();
    }
    return true;
}

/* To the next row that has w->find */
static void find_next(bool again)
{
    struct visit *v = here();
    const uint32_t len = (uint32_t)strlen(w->find);
    uint32_t at = again && w->found < v->size ? next_row(v, w->found) : v->top;
    if (!len)
        return;
    for (; at != NONE; at = next_row(v, at)) {
        const struct record *r = record(v, at);
        const uint8_t *text = (const uint8_t *)(r + 1) + r->count * sizeof(struct span);
        const uint8_t *const end = (const uint8_t *)r + r->size;
        uint32_t columns = 0;
        for (unsigned i = 0; i < r->count; ++i)
            columns += ((const struct span *)(r + 1))[i].length;
        for (uint32_t x = 0; x + len <= columns && text + x + len <= end; ++x) {
            uint32_t n = 0;
            while (n < len &&
                   lower_case(glyph(text[x + n])) == lower_case(glyph((uint8_t)w->find[n])))
                ++n;
            if (n < len)
                continue;
            w->found = at;
            w->found_at = x;
            w->found_len = len;
            v->selected = 0;
            /* A few rows above it, too */
            v->top = at;
            for (unsigned i = 0; i < 3 && row_before(v, v->top) != NONE; ++i)
                v->top = row_before(v, v->top);
            draw();
            return;
        }
    }
    say("Not found from here on.");
}

/* The part of an address after #, without %XX */
static void set_fragment(const char *link)
{
    uint32_t n = 0;
    link += strcspn(link, "#");
    link += *link == '#';
    for (; *link && n + 1u < sizeof(w->fragment); ++link) {
        if (*link == '%' && hex_digit(link[1]) < 16 && hex_digit(link[2]) < 16) {
            w->fragment[n++] = (char)(hex_digit(link[1]) << 4 | hex_digit(link[2]));
            link += 2;
        } else {
            w->fragment[n++] = *link;
        }
    }
    w->fragment[n] = 0;
}

static bool go_to_fragment(void)
{
    struct visit *v = here();
    for (uint32_t at = 0; w->fragment[0] && at < v->size; at += record(v, at)->size)
        if (record(v, at)->kind == REC_ANCHOR &&
            !strcmp((const char *)(record(v, at) + 1), w->fragment)) {
            const uint32_t row = next_row(v, at);
            v->top = row == NONE ? row_before(v, at) : row;
            v->selected = 0;
            return v->top != NONE;
        }
    return false;
}

/* ---- Loading ------------------------------------------------------------ */

static void start_page(int charset, bool plain)         /* -1: not known */
{
    struct visit *v;
    if (w->visits && !w->replace)
        ++w->now;
    if (w->now == VISITS) {
        /* The oldest visit goes, with its page */
        const uint32_t size = w->visit[0].size;
        memmove(w->pages, w->pages + size, w->pages_used - size);
        w->pages_used -= size;
        memmove(&w->visit[0], &w->visit[1], (VISITS - 1u) * sizeof(struct visit));
        --w->now;
        for (uint32_t i = 0; i < w->now; ++i)
            if (w->visit[i].size)
                w->visit[i].at -= size;
    }
    /* A page that is loaded again does not end the way forward */
    if (!w->replace || w->visits <= w->now)
        w->visits = w->now + 1u;
    for (uint32_t i = w->now + 1u; i < w->visits; ++i)
        w->visit[i].size = 0;
    /* The new page is the last one in the memory */
    w->pages_used = 0;
    for (uint32_t i = 0; i < w->now; ++i)
        if (w->visit[i].size)
            w->pages_used = w->visit[i].at + w->visit[i].size;
    v = here();
    memset(v, 0, sizeof(*v));
    w->left = 0;
    w->caret = NONE;
    v->at = w->pages_used;
    v->base = v->top = NONE;
    w->found = NONE;
    w->full = false;
    memset(&w->parser, 0, sizeof(w->parser));
    w->parser.pre = plain;
    html_start(&w->html, plain ? &text_events : &page_events, NULL, charset);
    memset(&w->layout, 0, sizeof(w->layout));
    w->layout.empty = true;
    w->table.open = false;
    w->table.used = 0;
    w->refresh[0] = 0;
    w->page = true;
}

/* The answer is complete, or there is no more of it */
static void end_page(void)
{
    struct parser *p = &w->parser;
    html_end(&w->html);
    if (p->in_select)
        end_select();
    if (p->collect == COLLECT_AREA)
        end_area();
    end_link();
    if (w->table.open)
        table_close();
    line_end(false);
    w->layout.empty = false;
    if (!w->layout.rows)
        emit_row(NULL, 0);
    here()->charset = (uint8_t)html_charset(&w->html);
}

/* What came, without gzip */
static int take_data(void *context, const uint8_t *data, uint32_t len)
{
    (void)context;
    if (!w->page) {
        if (w->shell->write(w->shell->context, w->file, data, len) != (int)len) {
            say("The file cannot be written. Is the disk full?");
            w->refused = true;
            return false;
        }
        w->file_size += len;
        return true;
    }
    while (len-- && !w->full)
        html_feed(&w->html, data++, 1);
    return !w->full;
}

static int on_data(void *context, const uint8_t *data, uint32_t len)
{
    bool result = true;
    if (w->packed) {
        const int state = inflate_feed(&w->inflate, data, len);
        if (state < 0 && !w->full && !w->refused) {
            say("The data is damaged.");
            w->refused = true;
        }
        result = state >= 0;
    } else {
        result = take_data(context, data, len);
    }
    if (w->page && w->dirty && (w->shown < page_rows() || here()->top == NONE) &&
        expired(w->next_draw)) {
        w->next_draw = deadline(200);
        draw_more();
    }
    return result;
}

/* Nothing for the screen: a file on the disk */
static bool start_file(const dos_net_answer *answer)
{
    char *const question = w->url;
    netdrv_file_name(w->input, answer->url);
    strcpy(question, "Save as:");
    if (answer->limited)
        snprintf(question, 40, "Save %u KB as:", (unsigned)((answer->length + 1023u) / 1024u));
    w->page = false;
    w->refused = true;
    for (;;) {
        if (!ask(question, sizeof(w->file_name)) || !w->input[0]) {
            say("Not saved.");
            return false;
        }
        const int file = w->shell->open(w->shell->context, w->input, false);
        if (file < 0)
            break;
        w->shell->close(w->shell->context, file);
        say("This file exists. Replace it? Y/N");
        const unsigned key = wait_key();
        w->message[0] = 0;
        if ((key | 0x20) == 'y')
            break;
    }
    strcpy(w->file_name, w->input);
    w->file = w->shell->open(w->shell->context, w->file_name, true);
    if (w->file < 0) {
        say("The file cannot be created.");
        return false;
    }
    w->refused = false;
    w->file_size = 0;
    return true;
}

static int on_begin(void *context, const dos_net_answer *answer)
{
    (void)context;
    const char *type = answer->type;
    const char *charset = type + strcspn(type, ";");
    const bool html = !*type || contains(type, "html");
    w->begun = true;
    w->message[0] = 0;
    w->packed = answer->gzip;
    w->file_total = answer->limited ? answer->length : 0;
    if (answer->gzip)
        inflate_start(&w->inflate, DOS_NET_GZIP, take_data, NULL);
    if (w->save || !(html || contains(type, "text/") || contains(type, "xml") ||
                     contains(type, "json") || contains(type, "javascript"))) {
        if (contains(type, "gzip"))
            w->packed = false;          /* the file is meant to be so */
        return start_file(answer);
    }
    start_page(html_charset_of(charset), !html);
    strcpy(here()->address, answer->url);
    here()->top = NONE;
    w->shown = 0;
    draw();
    return true;
}

/* netdrv.c waits for the modem or the server */
static bool on_wait(void *context)
{
    (void)context;
    if (w->pending)
        return true;
    uint32_t column;
    const unsigned pressed = read_key(), key = translate(pressed);
    if (expired(w->next_status)) {
        w->next_status = deadline(500);
        if (w->begun)
            draw_status();
    }
    if (!key)
        return false;
    if (key == KEY_ESC || key == 3) {
        w->pending = KEY_ESC;
        return true;
    }
    if (w->begun)
        w->message[0] = 0;
    if (w->visits && move_key(key))
        return false;
    if ((key != KEY_F10 && (!w->begun || !w->page)) || (key == KEY_CLICK && !clicked(&column)))
        return false;                   /* only ESC stops that */
    w->pending = pressed;
    return true;
}

static void on_print(void *context, const char *text)
{
    (void)context;
    say(text);
}

/* From w->target. False: there was no answer. */
static bool load(const char *body, bool replace, bool save)
{
    static const dos_net_sink sink = { on_begin, on_data, NULL };
    dos_net_request request = { .size = sizeof(request), .url = w->target.url, .body = body };
    int result;
    for (unsigned i = 0;; ++i) {
        w->loading = true;
        w->begun = w->page = w->refused = w->full = false;
        w->save = save;
        w->replace = replace;
        w->file = -1;
        w->pending = 0;
        w->refresh[0] = 0;
        w->next_draw = get_uticks();
        w->next_status = deadline(500);
        snprintf(w->message, sizeof(w->message), "Connecting to %.40s... ESC stops.",
                 w->target.host);
        draw_status();
        result = netdrv_http_get(&w->net_shell, &request, &sink);
        w->loading = false;
        if (w->page) {
            end_page();
            if (w->full)
                say("This is all that fits in the memory, the page is longer.");
        }
        if (w->file >= 0) {
            w->shell->close(w->shell->context, w->file);
            if (result == DOS_NET_DONE)
                snprintf(w->message, sizeof(w->message), "%.40s is complete: %u bytes.",
                         w->file_name, (unsigned)w->file_size);
            else
                w->shell->remove(w->shell->context, w->file_name);
        }
        /* The page only sends us to another one */
        if (!w->page || result != DOS_NET_DONE || !w->refresh[0] || w->refresh_delay > 3 ||
            i == 8 || !netdrv_url_join(&w->target, here()->address, w->refresh))
            break;
        request.body = NULL;
        replace = true;
    }
    w->stopped = w->pending != 0;
    if (w->pending == KEY_ESC) {
        w->pending = 0;
        say(w->file >= 0 ? "Stopped, the file is deleted." : "Stopped.");
    }
    if (w->page && (here()->top == NONE || here()->top == first_row(here())))
        go_to_fragment();
    w->fragment[0] = 0;
    return w->begun;
}

/* ---- Where to go -------------------------------------------------------- */

static const char start_text[] =
    "<title>WEB</title><h1>WEB</h1>"
    "<p>A text browser: no pictures, scripts and logins. The modem encrypts HTTPS, but it does "
    "not check who the server is. DOS programs have the network again after WEB ends."
    "<form><p><input name=q size=50> <input type=submit value=Go><br>"
    "An address, or words to search the web for</form>"
    "<ul><li><a href=https://lite.duckduckgo.com/lite/>DuckDuckGo Lite</a> - search"
    "<li><a href=http://frogfind.com/>FrogFind</a> - search, and pages made simple"
    "<li><a href=https://www.wikipedia.org/>Wikipedia</a>"
    "<li><a href=http://68k.news/>68k.news</a> - headlines"
    "<li><a href=https://github.com/DnCraptor/murm386>murm386</a> - this project</ul>"
    "<table><tr><th>Key<th>What it does"
    "<tr><td>Up, Down, PgUp, PgDn, Space, Home, End<td>Move in the page"
    "<tr><td>Tab or Right<td>To the next link or field"
    "<tr><td>Shift+Tab or Left<td>To the link or field before"
    "<tr><td>Enter<td>Opens the link, uses the field or button"
    "<tr><td>Letters<td>Go into the text field with the cursor. Enter sends the form, Tab or Down "
    "goes on, Shift+Tab or Up goes back, ESC leaves the field"
    "<tr><td>Backspace, Alt+Left<td>The page before (in a text field only Alt+Left)"
    "<tr><td>F8, Alt+Right<td>Forward again"
    "<tr><td>F6 or G<td>Another address, or words to search for"
    "<tr><td>F7 or /, F3 or N<td>Finds text in the page, and the next place with it"
    "<tr><td>F2 or D<td>Saves what the link leads to, or this page, as a file"
    "<tr><td>F5 or R<td>Loads the page again"
    "<tr><td>ESC<td>Stops loading; twice: ends WEB"
    "<tr><td>F10 or Q<td>Ends WEB"
    "<tr><td>Mouse<td>Click a link, a field, and what the first and the last line show. The right "
    "button is the way back</table>";

static void show_start(bool replace)
{
    w->replace = replace;
    start_page(DOS_NET_UTF8, false);
    take_data(NULL, (const uint8_t *)start_text, sizeof(start_text) - 1u);
    end_page();
}

/* The address of a link on this page, to w->target */
static bool aim(const char *link)
{
    const struct visit *v = here();
    if (!w->visits || !v->address[0])
        return netdrv_url_join(&w->target, NULL, link);
    return netdrv_url_join(&w->target, v->address, v->base == NONE || !v->size ? "" :
                           (const char *)(record(v, v->base) + 1)) &&
           netdrv_url_join(&w->target, w->target.url, link);
}

static void open_link(const char *link, bool save)
{
    struct visit *v = here();
    snprintf(w->url, sizeof(w->url), "%s", link);       /* its page may go */
    if (!aim(w->url)) {
        say("WEB cannot open an address like this.");
        return;
    }
    set_fragment(w->url);
    if (w->fragment[0] && !save) {
        if (*w->url == '#' || !strcmp(w->target.url, v->address)) {
            /* On the same page */
            if (go_to_fragment())
                draw();
            else
                say("The page does not have this place.");
            w->fragment[0] = 0;
            return;
        }
    }
    load(NULL, false, save);
}

/* The record of the selected link or field, or NONE */
static uint32_t selected_at(void)
{
    const struct visit *v = here();
    return v->selected && w->shown ? find_object(v, v->selected, w->row_at[w->shown - 1u]) : NONE;
}

/* The selected text field takes no more letters */
static void leave_field(void)
{
    struct visit *v = here();
    const uint32_t at = v->selected && v->size ? find_object(v, v->selected, 0) : NONE;
    w->left = 0;
    if (at != NONE && record(v, at)->kind == REC_FIELD && is_text(field_of(v, at))) {
        w->left = v->selected;
        v->selected = 0;
    }
}

/* The current page again; it may have left the memory */
static void load_again(void)
{
    w->message[0] = 0;
    if (!here()->address[0])
        show_start(true);
    else if (netdrv_url_join(&w->target, NULL, here()->address))
        load(NULL, true, false);
}

static void go_to_visit(uint32_t number)
{
    const uint32_t was = w->now;
    w->now = number;
    w->found = NONE;
    leave_field();                      /* it would take the next Backspace */
    if (here()->size)
        return;
    load_again();
    if (!w->visit[number].size)
        w->now = was;                   /* no answer: stay here */
}

/* Adds text to a form's data */
static bool form_add(uint32_t *used, const char *text, uint8_t charset, bool plain)
{
    static const char digits[] = "0123456789ABCDEF";
    uint32_t c;
    while ((c = plain ? (uint8_t)*text++ : html_utf8_get(&text)) != 0) {
        char bytes[12];
        uint32_t n = 1;
        if (*used + 40u > SCRATCH_SIZE)
            return false;
        if (plain || is_alnum(c) || c == '-' || c == '_' || c == '.' || c == '*') {
            w->scratch[(*used)++] = (char)c;
            continue;
        }
        if (c == ' ') {
            w->scratch[(*used)++] = '+';
            continue;
        }
        if (charset == DOS_NET_UTF8 || c < 0x80) {
            n = (uint32_t)(html_utf8_put(bytes, c) - bytes);
        } else {
            unsigned b = 0x80;
            while (b < 0x100 && html_to_unicode(charset, (uint8_t)b) != c)
                ++b;
            if (b < 0x100)
                bytes[0] = (char)b;
            else
                n = (uint32_t)snprintf(bytes, sizeof(bytes), "&#%u;", (unsigned)c);
        }
        for (uint32_t i = 0; i < n; ++i) {
            w->scratch[(*used)++] = '%';
            w->scratch[(*used)++] = digits[(uint8_t)bytes[i] >> 4];
            w->scratch[(*used)++] = digits[(uint8_t)bytes[i] & 15u];
        }
    }
    w->scratch[*used] = 0;
    return true;
}

static void open_typed(char *text);

static void send_form(uint16_t form, uint16_t button)
{
    const struct visit *v = here();
    uint32_t used = 0, action = NONE;
    bool fits = true;
    if (!v->address[0]) {               /* the start page's: like F6 */
        for (uint32_t at = 0; at < v->size; at += record(v, at)->size)
            if (record(v, at)->kind == REC_FIELD && is_text(field_of(v, at))) {
                show_utf8(w->input, sizeof(w->input), field_value(field_of(v, at)));
                break;
            }
        open_typed(w->input);
        return;
    }
    w->scratch[0] = 0;
    for (uint32_t at = 0; at < v->size; at += record(v, at)->size) {
        const struct record *r = record(v, at);
        if (r->kind == REC_FORM && r->id == form)
            action = at;
        if (r->kind != REC_FIELD || field_of(v, at)->form != form)
            continue;
        struct field *f = field_of(v, at);
        if (!*field_name(f) || (f->type == FIELD_SUBMIT && r->id != button) ||
            ((f->type == FIELD_CHECK || f->type == FIELD_RADIO) && !f->checked))
            continue;
        fits = fits && (!used || form_add(&used, "&", 0, true)) &&
               form_add(&used, field_name(f), v->charset, false) &&
               form_add(&used, "=", 0, true) &&
               form_add(&used, f->type == FIELD_SELECT ? field_option(f, f->chosen, true) :
                        field_value(f), v->charset, false);
    }
    if (!form || action == NONE) {
        say("This field does not belong to a form.");
        return;
    }
    const char *to = (const char *)(record(v, action) + 1);
    const bool post = record(v, action)->count;
    if (!post) {
        const uint32_t n = (uint32_t)strcspn(to, "?#");
        if (n + used + 2u > sizeof(w->url)) {
            fits = false;
        } else {
            memcpy(w->url, to, n);
            w->url[n] = '?';
            memcpy(w->url + n + 1u, w->scratch, used + 1u);
        }
        /* An empty action is this page, without what is behind its ? */
        to = w->url;
    }
    if (!fits || !aim(to)) {
        say(fits ? "The form cannot be sent to this address." : "This is too much for a form.");
        return;
    }
    load(post ? w->scratch : NULL, false, false);
}

/* Where a field is on the screen */
static bool find_field(uint16_t id, uint32_t *x, uint32_t *y, uint32_t *width)
{
    for (*y = 0; *y < w->shown; ++*y) {
        const struct record *r = record(here(), w->row_at[*y]);
        const struct span *s = (const struct span *)(r + 1);
        for (unsigned i = 0; i < r->count; ++i)
            if (s[i].object == id) {
                *x = s[i].column;
                *width = s[i].length;
                ++*y;
                return true;
            }
    }
    return false;
}

static void use_field(uint16_t id, uint32_t at)
{
    struct visit *v = here();
    struct field *f = field_of(v, at);
    uint32_t x, y, width;
    unsigned key;
    if (!find_field(id, &x, &y, &width))
        return;
    switch (f->type) {
    case FIELD_CHECK:
        f->checked = !f->checked;
        break;
    case FIELD_RADIO:
        for (uint32_t i = 0; i < v->size; i += record(v, i)->size) {
            struct field *other = field_of(v, i);
            if (record(v, i)->kind == REC_FIELD && other->type == FIELD_RADIO &&
                other->form == f->form && !strcmp(field_name(other), field_name(f)))
                other->checked = other == f;
        }
        break;
    case FIELD_SUBMIT:
        send_form(f->form, id);
        return;
    case FIELD_SELECT: {
        const uint16_t was = f->chosen;
        say("Up, Down, a letter or a click chooses, Enter takes it, ESC does not");
        do {
            uint32_t column;
            key = wait_key();
            if (key == KEY_CLICK && clicked(&column) == id)
                f->chosen = (uint16_t)((f->chosen + 1u) % f->options);
            else if (key == KEY_DOWN)
                f->chosen += f->chosen + 1u < f->options;
            else if (key == KEY_UP)
                f->chosen -= f->chosen != 0;
            else if (key > 0xFF || key == KEY_TAB)
                w->pending = key;       /* takes it, and is not for the field */
            else if (key > ' ')
                for (unsigned i = 1; i <= f->options; ++i) {
                    const uint16_t next = (uint16_t)((f->chosen + i) % f->options);
                    if (lower_case((uint8_t)*field_option(f, next, false)) ==
                        lower_case((uint8_t)key)) {
                        f->chosen = next;
                        break;
                    }
                }
            draw_row(y, w->row_at[y - 1u]);
        } while (key != KEY_ENTER && key != KEY_ESC && !w->pending);
        if (key == KEY_ESC)
            f->chosen = was;
        w->message[0] = 0;
        break;
    }
    default:                            /* Enter in a text field */
        if (f->form)
            send_form(f->form, 0);
        else
            select_next(false);
        return;
    }
    draw();
}

/* The selected text field, if it is on the screen, takes the letters. The key
 * that is not for it; 0: there is no such field. */
static unsigned write_field(void)
{
    const uint32_t at = selected_at();
    uint32_t x, y, width;
    if (at == NONE || record(here(), at)->kind != REC_FIELD || !is_text(field_of(here(), at)) ||
        !find_field(here()->selected, &x, &y, &width))
        return 0;
    struct field *f = field_of(here(), at);
    show_utf8(w->input, sizeof(w->input), field_value(f));
    const uint32_t size = f->capacity < sizeof(w->input) ? f->capacity : sizeof(w->input);
    const unsigned key = edit(w->input, size, x, y, width, f->type == FIELD_PASSWORD, &w->caret);
    w->caret = NONE;
    screen_to_utf8(field_value(f), f->capacity, w->input);
    draw_row(y, w->row_at[y - 1u]);
    return key == KEY_DOWN ? KEY_TAB : key == KEY_UP ? KEY_BACK_TAB : key;
}

/* Enter */
static void use_selected(void)
{
    const struct visit *v = here();
    const uint32_t at = selected_at();
    if (at == NONE)
        return;
    if (record(v, at)->kind == REC_LINK)
        open_link((const char *)(record(v, at) + 1), false);
    else
        use_field(v->selected, at);
}

static void save_selected(void)
{
    const struct visit *v = here();
    const uint32_t at = selected_at();
    if (at != NONE && record(v, at)->kind == REC_LINK) {
        open_link((const char *)(record(v, at) + 1), true);
        return;
    }
    if (v->address[0])
        open_link("#", true);
    else
        say("Select a link first, with Tab.");
}

/* A click in the page: opens a link, does what Enter does with a field, and a
 * text field takes letters from that place on */
static void click(void)
{
    uint32_t column;
    const uint16_t object = clicked(&column);
    leave_field();
    if (!object)
        return;
    here()->selected = object;
    const uint32_t at = selected_at();
    if (at != NONE && record(here(), at)->kind == REC_FIELD && is_text(field_of(here(), at)))
        w->caret = w->mouse_x - column;
    else
        use_selected();
}

/* What was typed: an address, or something to search for. In CP866. */
static void open_typed(char *text)
{
    while (is_space((uint8_t)*text))
        ++text;
    uint32_t len = (uint32_t)strlen(text);
    while (len && is_space((uint8_t)text[len - 1u]))
        text[--len] = 0;
    if (!len)
        return;
    if (strchr(text, ' ') || !strpbrk(text, ".:/")) {
        uint32_t used = 0;
        screen_to_utf8(w->url, sizeof(w->url), text);
        form_add(&used, "https://lite.duckduckgo.com/lite/?q=", 0, true);
        form_add(&used, w->url, DOS_NET_UTF8, false);
        if (used < sizeof(w->url) && netdrv_url_join(&w->target, NULL, w->scratch))
            load(NULL, false, false);
        return;
    }
    screen_to_utf8(w->url, sizeof(w->url), text);
    if (!netdrv_url_join(&w->target, NULL, w->url)) {
        say("This is not an address like https://host/path.");
        return;
    }
    const bool scheme = strstr(w->url, "://") != NULL;
    set_fragment(w->url);
    if (load(NULL, false, false) || scheme || w->stopped)
        return;
    /* Not every server has HTTPS */
    snprintf(w->scratch, sizeof(w->scratch), "http://%s", w->url);
    if (netdrv_url_join(&w->target, NULL, w->scratch))
        load(NULL, false, false);
}

/* ---- The command -------------------------------------------------------- */

static bool browse(void)                /* one key; false: the end */
{
    const struct visit *v = here();
    draw();
    unsigned key = write_field();
    key = translate(key ? key : wait_key());
    w->message[0] = 0;
    if (move_key(key)) {
        draw_status();
        return true;
    }
    switch (key < 0x100 ? lower_case((uint8_t)key) : key) {
    case KEY_ENTER:
        use_selected();
        break;
    case KEY_CLICK:
        click();
        break;
    case KEY_BACKSPACE:
    case KEY_ALT_LEFT:
        if (w->now)
            go_to_visit(w->now - 1u);
        else
            say("This is the first page.");
        break;
    case KEY_F8:
    case KEY_ALT_RIGHT:
        if (w->now + 1u < w->visits)
            go_to_visit(w->now + 1u);
        break;
    case KEY_F1:
        if (v->address[0])
            show_start(false);
        break;
    case KEY_F2:
    case 'd':
        save_selected();
        break;
    case KEY_F3:
    case 'n':
        find_next(true);
        break;
    case KEY_F5:
    case 'r':
        load_again();
        break;
    case KEY_F6:
    case 'g':
        show_utf8(w->input, sizeof(w->input), v->address);
        if (ask("Address:", sizeof(w->input)))
            open_typed(w->input);
        break;
    case KEY_F7:
    case '/':
        strcpy(w->input, w->find);
        if (ask("Find:", sizeof(w->find))) {
            strcpy(w->find, w->input);
            find_next(false);
        }
        break;
    case KEY_ESC:
        if (v->selected) {              /* a text field takes no more letters then */
            leave_field();
            here()->selected = 0;
            break;
        }
        say("ESC again ends WEB.");
        if (wait_key() == KEY_ESC)
            return false;
        w->message[0] = 0;
        break;
    case KEY_F10:
    case 'q':
        return false;
    default:
        break;
    }
    return true;
}

static void open_screen(void)
{
    const uint8_t mode = pload8(0x449);
    w->mono = mode == 7 || pload16(0x463) == 0x3B4;
    w->restore = (mode == 2 || mode == 3 || mode == 7) && pload16(0x44A) == WIDTH;
    if (!w->restore)
        video(w->mono ? 7 : 3, 0, 0, 0);
    w->video_page = pload8(0x462);
    w->video = (w->mono ? 0xB0000u : 0xB8000u) + pload16(0x44E);
    w->height = pload8(0x484) + 1u;
    if (w->height < 25 || w->height > HEIGHT_MAX)
        w->height = 25;
    w->cursor = pload16(0x450u + 2u * w->video_page);
    w->cursor_shape = pload16(0x460);
    for (uint32_t i = 0; w->restore && i < w->height * WIDTH; ++i)
        w->saved[i] = pload16(w->video + 2u * i);
    hide_cursor();
    uint16_t r[4];
    mouse(r, 0, 0);                     /* is there one? */
    w->mouse = r[0] == 0xFFFFu;
}

static void close_screen(void)
{
    show_pointer(false);
    if (w->restore) {
        for (uint32_t i = 0; i < w->height * WIDTH; ++i)
            pstore16(w->video + 2u * i, w->saved[i]);
        show_cursor(w->cursor & 0xFFu, w->cursor >> 8);
    } else {
        video(w->mono ? 7 : 3, 0, 0, 0);
    }
}

int web_command(const struct netdrv_shell *shell, char *args)
{
    if (netdrv_http_begin(shell) != DOS_NET_DONE)
        return 1;
    uint32_t size = fdos_native_span_largest();
    if (size > POOL_MAX)
        size = POOL_MAX;
    fdos_psram_span *span = size < sizeof(struct web) + PAGES_MIN ? NULL :
                            fdos_native_span_reserve(WEB_OWNER, size);
    if (!span) {
        shell->print(shell->context, "Not enough XMS memory.\n");
        netdrv_http_end(shell);
        return 1;
    }
    w = (struct web *)((uintptr_t)PSRAM_BASE_ADDR + FDOS_XMS_EMB_BASE_PHYS + span->base);
    memset(w, 0, sizeof(*w));
    w->pages_size = size - (uint32_t)sizeof(*w);
    w->shell = shell;
    w->net_shell = *shell;
    w->net_shell.print = on_print;
    w->net_shell.wait = on_wait;
    w->file = -1;
    w->found = NONE;

    open_screen();
    show_start(true);
    draw();
    here()->selected = neighbour(false);        /* its field: it takes letters at once */
    snprintf(w->input, sizeof(w->input), "%s", args);
    open_typed(w->input);
    while (browse()) {}
    close_screen();
    fdos_native_span_release_owner(WEB_OWNER);
    w = NULL;
    netdrv_http_end(shell);
    return 0;
}
