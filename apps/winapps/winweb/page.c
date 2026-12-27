/*
 * page.c - a page of WINWEB.EXE.
 *
 * The reader of tags (dos_net.h) gives tags and characters; here they become
 * a tree of elements. layout.c walks the tree and makes a list of places: a
 * piece of text, a picture, a field, a rectangle, each with its position on
 * the page. Drawing and the mouse need only that list. The tree stays, so the
 * page is laid out again when more of it has come, when a picture turns out
 * to have another size, and when the window has one.
 *
 * There are no style sheets and no scripts: of CSS only what stands in the
 * attribute `style` and is easy to do is taken.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include "page.h"

#define CHUNK       32768u
#define MAX_DEPTH   200         /* of the tree */

/* ---------------------------------------------------------------- the tags */

enum { BLOCK = 1, EMPTY = 2, INLINE = 4 };      /* EMPTY: it has no end */

static const struct { char name[11]; uint8_t tag, flags; } tags[] = {
    { "a", T_A, INLINE }, { "address", T_I, BLOCK }, { "area", T_OTHER, EMPTY },
    { "article", T_BLOCK, BLOCK }, { "aside", T_BLOCK, BLOCK }, { "audio", T_SKIP, 0 },
    { "b", T_B, INLINE }, { "base", T_BASE, EMPTY }, { "big", T_BIG, INLINE },
    { "blockquote", T_BLOCKQUOTE, BLOCK }, { "body", T_BODY, 0 }, { "br", T_BR, EMPTY },
    { "button", T_BUTTON, 0 }, { "canvas", T_SKIP, 0 }, { "caption", T_CAPTION, 0 },
    { "center", T_CENTER, BLOCK }, { "cite", T_I, INLINE }, { "code", T_TT, INLINE },
    { "col", T_OTHER, EMPTY }, { "dd", T_DD, BLOCK }, { "del", T_STRIKE, INLINE },
    { "details", T_BLOCK, BLOCK }, { "dfn", T_I, INLINE }, { "dir", T_LIST, BLOCK },
    { "div", T_BLOCK, BLOCK }, { "dl", T_DL, BLOCK }, { "dt", T_DT, BLOCK }, { "em", T_I, INLINE },
    { "embed", T_OTHER, EMPTY }, { "fieldset", T_BLOCK, BLOCK }, { "figcaption", T_BLOCK, BLOCK },
    { "figure", T_BLOCK, BLOCK }, { "font", T_FONT, INLINE }, { "footer", T_BLOCK, BLOCK },
    { "form", T_FORM, 0 }, { "frame", T_FRAME, EMPTY }, { "h1", T_H1, BLOCK },
    { "h2", T_H2, BLOCK }, { "h3", T_H3, BLOCK }, { "h4", T_H4, BLOCK }, { "h5", T_H5, BLOCK },
    { "h6", T_H6, BLOCK }, { "header", T_BLOCK, BLOCK }, { "hr", T_HR, EMPTY },
    { "i", T_I, INLINE }, { "iframe", T_FRAME, EMPTY }, { "img", T_IMG, EMPTY },
    { "input", T_INPUT, EMPTY }, { "kbd", T_TT, INLINE }, { "legend", T_BLOCK, BLOCK },
    { "li", T_LI, BLOCK }, { "link", T_OTHER, EMPTY }, { "main", T_BLOCK, BLOCK },
    { "menu", T_LIST, BLOCK }, { "meta", T_META, EMPTY }, { "nav", T_BLOCK, BLOCK },
    { "nobr", T_NOBR, INLINE }, { "object", T_OTHER, EMPTY }, { "ol", T_ORDERED, BLOCK },
    { "optgroup", T_OPTGROUP, 0 }, { "option", T_OPTION, 0 }, { "p", T_P, BLOCK },
    { "param", T_OTHER, EMPTY }, { "pre", T_PRE, BLOCK }, { "q", T_Q, INLINE },
    { "s", T_STRIKE, INLINE }, { "samp", T_TT, INLINE }, { "script", T_OTHER, EMPTY },
    { "section", T_BLOCK, BLOCK }, { "select", T_SELECT, 0 }, { "small", T_SMALL, INLINE },
    { "source", T_OTHER, EMPTY }, { "span", T_SPAN, INLINE }, { "strike", T_STRIKE, INLINE },
    { "strong", T_B, INLINE }, { "style", T_OTHER, EMPTY }, { "sub", T_SUB, INLINE },
    { "summary", T_BLOCK, BLOCK }, { "sup", T_SUP, INLINE }, { "svg", T_SKIP, 0 },
    { "table", T_TABLE, 0 }, { "tbody", T_SECTION, 0 }, { "td", T_CELL, 0 },
    { "template", T_SKIP, 0 }, { "textarea", T_TEXTAREA, 0 }, { "tfoot", T_SECTION, 0 },
    { "th", T_HEAD_CELL, 0 }, { "thead", T_SECTION, 0 }, { "title", T_TITLE, 0 },
    { "tr", T_ROW, 0 }, { "tt", T_TT, INLINE }, { "u", T_U, INLINE }, { "ul", T_LIST, BLOCK },
    { "var", T_I, INLINE }, { "video", T_SKIP, 0 }, { "xmp", T_PRE, BLOCK }
};

static const char *const wanted[] = {   /* attributes */
    "action", "align", "alt", "bgcolor", "border", "cellpadding", "cellspacing", "checked",
    "clear", "color", "cols", "colspan", "content", "face", "height", "hidden", "href", "hspace",
    "http-equiv", "id", "link", "maxlength", "method", "multiple", "name", "nowrap", "rows",
    "rowspan", "selected", "size", "src", "data-src", "start", "style", "text", "title", "type",
    "valign", "value", "vlink", "vspace", "width", NULL
};

/* -------------------------------------------------------------- the memory */

static void *take(page *p, uint32_t size)
{
    size = (size + 7) & ~7u;
    chunk *c = p->chunks;
    if (!c || c->size - c->used < size) {
        const uint32_t room = size + sizeof(chunk) > CHUNK / 4 ? size + (uint32_t)sizeof(chunk) : CHUNK;
        c = (chunk *)malloc(room);
        if (!c) {
            p->full = true;
            return NULL;
        }
        c->used = (sizeof(chunk) + 7) & ~7u;
        c->size = room;
        c->next = p->chunks;
        p->chunks = c;
        p->bytes += room;
        if (c->size - c->used < size) {         /* the size of an own chunk is rounded */
            p->full = true;
            return NULL;
        }
    }
    void *at = (uint8_t *)c + c->used;
    c->used += size;
    memset(at, 0, size);
    return at;
}

/* UTF-8 as it is */
static const char *keep(page *p, const char *text)
{
    const uint32_t n = text ? (uint32_t)strlen(text) : 0;
    char *to = text ? (char *)take(p, n + 1) : NULL;
    if (to)
        memcpy(to, text, n);
    return to;
}

/* UTF-8 in Windows-1251, spaces and new lines as one space */
static char *keep_ansi(page *p, const char *text, bool as_is)
{
    char out[4];
    uint32_t n = 0, c;
    if (!text)
        return NULL;
    for (const char *t = text; (c = net->utf8_get(&t)) != 0; )
        n += (uint32_t)to_ansi(c, out);
    char *to = (char *)take(p, n + 1), *at = to;
    if (!to)
        return NULL;
    for (const char *t = text; (c = net->utf8_get(&t)) != 0; ) {
        const int m = to_ansi(c, out);
        for (int i = 0; i < m; i++) {
            if (!as_is && (uint8_t)out[i] <= ' ') {
                if (at == to || at[-1] == ' ')
                    continue;
                out[i] = ' ';
            }
            *at++ = out[i];
        }
    }
    *at = 0;
    return to;
}

static uint16_t style_make(page *p, const style *s)
{
    for (int i = p->style_count - 1; i >= 0; i--)
        if (p->styles[i].colour == s->colour && p->styles[i].back == s->back &&
            p->styles[i].font == s->font && p->styles[i].align == s->align &&
            p->styles[i].flags == s->flags)
            return (uint16_t)i;
    if (p->style_count == p->style_room) {
        const int room = p->style_room ? p->style_room * 2 : 32;
        style *more = room > 4096 ? NULL :
                      (style *)realloc(p->styles, (uint32_t)room * sizeof(style));
        if (!more)
            return 0;
        p->styles = more;
        p->style_room = room;
    }
    p->styles[p->style_count] = *s;
    return (uint16_t)p->style_count++;
}

/* ---------------------------------------------------------- the attributes */

static const char *attribute(const page *p, const char *name)
{
    return net->html_attribute(p->html, name);
}

static bool space(char c) { return c == ' ' || (c >= 9 && c <= 13); }

static int number(const char *t, int otherwise)
{
    int v = 0, sign = 1;
    if (!t)
        return otherwise;
    while (space(*t))
        t++;
    if (*t == '-') {
        sign = -1;
        t++;
    }
    if (*t < '0' || *t > '9')
        return otherwise;
    while (*t >= '0' && *t <= '9' && v < 100000)
        v = v * 10 + *t++ - '0';
    return v * sign;
}

/* "120", "120px", "50%" */
static int16_t length(const char *t)
{
    int v = number(t, 0);
    if (v <= 0)
        return 0;
    while (space(*t))
        t++;
    while ((*t >= '0' && *t <= '9') || *t == '.')
        t++;
    if (*t == '%')
        return (int16_t)-SMALLER(v, 100);
    if (*t == 'e' || *t == 'r')
        v *= 16;
    return (int16_t)SMALLER(v, 8000);
}

static uint8_t byte_of(const char *t, int otherwise)
{
    const int v = number(t, otherwise);
    return (uint8_t)(v < 0 ? 0 : SMALLER(v, 255));
}

static int hex(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : (c | 0x20) >= 'a' && (c | 0x20) <= 'f' ?
           (c | 0x20) - 'a' + 10 : -1;
}

static COLORREF colour(const char *t)
{
    static const struct { char name[12]; uint32_t rgb; } known[] = {
        { "black", 0 }, { "silver", 0xC0C0C0 }, { "gray", 0x808080 }, { "grey", 0x808080 },
        { "white", 0xFFFFFF }, { "maroon", 0x800000 }, { "red", 0xFF0000 },
        { "purple", 0x800080 }, { "fuchsia", 0xFF00FF }, { "magenta", 0xFF00FF },
        { "green", 0x008000 }, { "lime", 0x00FF00 }, { "olive", 0x808000 },
        { "yellow", 0xFFFF00 }, { "navy", 0x000080 }, { "blue", 0x0000FF }, { "teal", 0x008080 },
        { "aqua", 0x00FFFF }, { "cyan", 0x00FFFF }, { "orange", 0xFFA500 },
        { "darkblue", 0x00008B }, { "darkred", 0x8B0000 }, { "darkgreen", 0x006400 },
        { "lightgrey", 0xD3D3D3 }, { "lightgray", 0xD3D3D3 }, { "darkgray", 0xA9A9A9 },
        { "darkgrey", 0xA9A9A9 }, { "lightblue", 0xADD8E6 }, { "lightyellow", 0xFFFFE0 },
        { "brown", 0xA52A2A }, { "pink", 0xFFC0CB }, { "gold", 0xFFD700 }, { "beige", 0xF5F5DC },
        { "whitesmoke", 0xF5F5F5 }, { "steelblue", 0x4682B4 }, { "royalblue", 0x4169E1 },
        { "crimson", 0xDC143C }, { "tomato", 0xFF6347 }, { "firebrick", 0xB22222 },
        { "midnightblue", 0x191970 }, { "slategray", 0x708090 }, { "ivory", 0xFFFFF0 }
    };
    uint32_t v = 0;
    int digits = 0;
    if (!t)
        return NO_COLOUR;
    while (space(*t))
        t++;
    for (unsigned i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
        int n = 0;
        while (known[i].name[n] && (t[n] | 0x20) == known[i].name[n])
            n++;
        if (!known[i].name[n] && (t[n] | 0x20) < 'a') {
            v = known[i].rgb;
            return RGB(v >> 16, v >> 8, v);
        }
    }
    if (!strncmp(t, "rgb", 3)) {
        int c[3] = { 0, 0, 0 };
        for (t += until(t, "("); *t && digits < 3; t += until(t + 1, ", /") + 1) {
            if (*t == ')')
                break;
            c[digits++] = number(t + 1, 0) & 255;
        }
        return digits == 3 ? RGB(c[0], c[1], c[2]) : NO_COLOUR;
    }
    if (*t == '#')
        t++;
    for (; hex(t[digits]) >= 0 && digits < 6; digits++)
        v = v << 4 | (uint32_t)hex(t[digits]);
    if (digits == 3)
        v = (v & 0xF00) * 0x1100 | (v & 0xF0) * 0x110 | (v & 0xF) * 0x11;
    else if (digits != 6)
        return NO_COLOUR;
    return RGB(v >> 16, v >> 8, v);
}

static uint8_t align_of(const char *t)
{
    static const struct { char name[8]; uint8_t align; } known[] = {
        { "left", ALIGN_LEFT }, { "right", ALIGN_RIGHT }, { "center", ALIGN_CENTER },
        { "middle", ALIGN_MIDDLE }, { "absmidd", ALIGN_MIDDLE }, { "top", ALIGN_TOP },
        { "texttop", ALIGN_TOP }, { "bottom", ALIGN_BOTTOM }, { "baselin", ALIGN_BOTTOM },
        { "justify", ALIGN_LEFT }, { "start", ALIGN_LEFT }, { "end", ALIGN_RIGHT }
    };
    while (t && space(*t))
        t++;
    for (unsigned i = 0; t && i < sizeof(known) / sizeof(known[0]); i++) {
        int n = 0;
        while (n < 7 && known[i].name[n] && (t[n] | 0x20) == known[i].name[n])
            n++;
        if (n == 7 || !known[i].name[n])
            return known[i].align;
    }
    return ALIGN_NONE;
}

/* The value of a property in the attribute `style`, or NULL */
static const char *css(const char *t, const char *name)
{
    const uint32_t n = (uint32_t)strlen(name);
    while (t && *t) {
        while (space(*t) || *t == ';')
            t++;
        uint32_t i = 0;
        while (i < n && (t[i] | 0x20) == (name[i] | 0x20))
            i++;
        if (i == n) {
            while (space(t[i]))
                i++;
            if (t[i] == ':') {
                for (i++; space(t[i]); i++) {}
                return t + i;
            }
        }
        t += until(t, ";");
    }
    return NULL;
}

static bool starts(const char *t, const char *what)
{
    for (; t && *what; t++, what++)
        if ((*t | 0x20) != *what)
            return false;
    return t != NULL;
}

/* ------------------------------------------------------ building the tree */

void touch(page *p, node *n)
{
    for (; n; n = n->parent)
        if ((is_cell(n) || n->tag == T_TABLE) && n->u.b)
            n->u.b->measured = 0;
    p->changed = true;
}

static node *add(page *p, node *parent, uint8_t tag, uint16_t s)
{
    node *n = (node *)take(p, sizeof(node));
    if (!n)
        return NULL;
    n->tag = tag;
    n->style = s;
    n->parent = parent;
    if (parent->last)
        parent->last->next = n;
    else
        parent->first = n;
    parent->last = n;
    touch(p, parent);
    return n;
}

/* A table and its rows have only cells in them; what stands elsewhere there
 * goes before the table */
static bool table_part(const node *n)
{
    return n->tag == T_TABLE || n->tag == T_SECTION || n->tag == T_ROW;
}

static node *add_here(page *p, uint8_t tag, uint16_t s)
{
    node *t = p->now;
    if (!table_part(t))
        return add(p, t, tag, s);
    while (t->tag != T_TABLE && t->parent)
        t = t->parent;
    node *n = (node *)take(p, sizeof(node)), *parent = t->parent, *before = NULL;
    if (!n || !parent)
        return NULL;
    n->tag = tag;
    n->style = s;
    n->parent = parent;
    n->next = t;
    if (parent->first == t) {
        parent->first = n;
    } else {
        for (before = parent->first; before->next != t; )
            before = before->next;
        before->next = n;
    }
    touch(p, parent);
    return n;
}

/* The text so far becomes a node */
static void end_text(page *p)
{
    if (!p->used)
        return;
    const uint32_t len = p->used;
    p->used = 0;
    if (table_part(p->now) && len == 1 && p->text[0] == ' ')
        return;
    char *text = (char *)take(p, len + 1);
    if (!text)
        return;
    memcpy(text, p->text, len);
    node *n = add_here(p, T_TEXT, p->now->style);
    if (n) {
        n->u.text = text;
        n->len = len;
    }
}

static void put_text(page *p, char c)
{
    if (p->used == p->room) {
        const uint32_t room = p->room ? p->room * 2 : 1024;
        /* A text of any length: in pieces, if they were too large */
        char *more = room > 65536 ? NULL : (char *)realloc(p->text, room);
        if (more) {
            p->text = more;
            p->room = room;
        } else {
            end_text(p);
            if (!p->room)
                return;
        }
    }
    p->text[p->used++] = c;
}

static void leave(page *p, node *to)            /* `to` is the open element then */
{
    end_text(p);
    while (p->now != to && p->now->parent) {
        p->now = p->now->parent;
        p->depth--;
    }
}

/* The open element with one of these tags, not looking beyond `border` */
static node *open_node(const page *p, uint8_t a, uint8_t b, bool in_cell)
{
    for (node *n = p->now; n; n = n->parent) {
        if (n->tag == a || n->tag == b)
            return n;
        if (n->tag == T_TABLE || (in_cell && is_cell(n)))
            break;
    }
    return NULL;
}

static void close_tag(page *p, uint8_t a, uint8_t b, bool in_cell)
{
    node *n = open_node(p, a, b, in_cell);
    if (n && n->parent)
        leave(p, n->parent);
}

static node *enter(page *p, uint8_t tag, const style *s)
{
    node *n = NULL;
    end_text(p);
    if (p->depth < MAX_DEPTH) {
        if (table_part(p->now) && tag != T_SECTION && tag != T_ROW && tag != T_CELL &&
            tag != T_HEAD_CELL && tag != T_CAPTION)
            return NULL;                /* <tr><b><td>: nothing it could apply to */
        n = add(p, p->now, tag, style_make(p, s));
    }
    if (n) {
        p->now = n;
        p->depth++;
    }
    return n;
}

static box *box_of(page *p, const char *st)
{
    box *b = (box *)take(p, sizeof(box));
    if (!b)
        return NULL;
    const char *t;
    b->width = length(attribute(p, "width"));
    b->height = length(attribute(p, "height"));
    b->align = align_of(attribute(p, "align"));
    b->valign = align_of(attribute(p, "valign"));
    b->back = colour(attribute(p, "bgcolor"));
    if ((t = css(st, "width")) != NULL)
        b->width = length(t);
    if ((t = css(st, "height")) != NULL)
        b->height = length(t);
    if ((t = css(st, "background-color")) != NULL || (t = css(st, "background")) != NULL)
        b->back = colour(t);
    if ((t = css(st, "float")) != NULL)
        b->align = align_of(t);
    if ((t = css(st, "vertical-align")) != NULL)
        b->valign = align_of(t);
    b->hspace = byte_of(attribute(p, "hspace"), 0);
    b->vspace = byte_of(attribute(p, "vspace"), 0);
    return b;
}

static int font_step(int size, int step)
{
    size += step;
    return size < 0 ? 0 : size > 6 ? 6 : size;
}

static void set_size(style *s, int size) { s->font = (uint8_t)((s->font & ~7) | font_step(size, 0)); }

/* What the attribute `style` says about the text */
static void apply_css(style *s, const char *st)
{
    const char *t;
    if ((t = css(st, "color")) != NULL && colour(t) != NO_COLOUR)
        s->colour = colour(t);
    if ((t = css(st, "text-align")) != NULL && align_of(t))
        s->align = align_of(t);
    if ((t = css(st, "font-weight")) != NULL)
        s->font = (uint8_t)(starts(t, "bold") || number(t, 400) >= 600 ? s->font | FONT_BOLD :
                            s->font & ~FONT_BOLD);
    if (starts(css(st, "font-style"), "italic"))
        s->font |= FONT_ITALIC;
    if ((t = css(st, "text-decoration")) != NULL)
        s->flags = (uint8_t)(starts(t, "none") ? s->flags & ~S_UNDERLINE :
                             starts(t, "underline") ? s->flags | S_UNDERLINE :
                             starts(t, "line-through") ? s->flags | S_STRIKE : s->flags);
    if (starts(css(st, "white-space"), "nowrap"))
        s->flags |= S_NOWRAP;
    if (starts(css(st, "white-space"), "pre"))
        s->flags |= S_PRE;
    if (starts(css(st, "font-family"), "monospace") || starts(css(st, "font-family"), "courier"))
        s->font |= FONT_FIXED;
    if ((t = css(st, "font-size")) != NULL && *t >= '0' && *t <= '9') {
        int v = number(t, 0);
        while (*t >= '0' && *t <= '9')
            t++;
        if (*t == '%') {
            set_size(s, (s->font & 7) + (v >= 150 ? 2 : v >= 115 ? 1 : v <= 85 ? -1 : 0));
        } else if (*t == 'p') {
            v = t[1] == 't' ? v * 4 / 3 : v;      /* points */
            set_size(s, v <= 10 ? 0 : v <= 13 ? 1 : v <= 17 ? 2 : v <= 20 ? 3 : v <= 27 ? 4 :
                        v <= 38 ? 5 : 6);
        }
    }
}

static void anchor_add(page *p, const char *name, node *n)
{
    anchor *a = name && *name && n ? (anchor *)take(p, sizeof(anchor)) : NULL;
    if (!a)
        return;
    a->name = keep(p, name);
    a->n = n;
    a->next = p->anchors;
    p->anchors = a;
}

static field *field_new(page *p, uint8_t type)
{
    field *f = (field *)take(p, sizeof(field));
    if (!f)
        return NULL;
    f->type = type;
    f->form = p->form;
    f->name = keep(p, attribute(p, "name"));
    f->initial = f->label = "";
    if (p->last_field)
        p->last_field->next = f;
    else
        p->fields = f;
    p->last_field = f;
    return f;
}

static void start_input(page *p)
{
    static const struct { char name[9]; uint8_t type; } known[] = {
        { "password", FIELD_PASSWORD }, { "checkbox", FIELD_CHECK }, { "radio", FIELD_RADIO },
        { "submit", FIELD_SUBMIT }, { "reset", FIELD_RESET }, { "button", FIELD_OTHER },
        { "file", FIELD_OTHER }, { "image", FIELD_IMAGE }, { "hidden", FIELD_HIDDEN },
        { "range", FIELD_HIDDEN }, { "color", FIELD_HIDDEN }
    };
    const char *type = attribute(p, "type"), *value = attribute(p, "value");
    uint8_t t = FIELD_TEXT;
    for (unsigned i = 0; type && i < sizeof(known) / sizeof(known[0]); i++)
        if (same_text(type, known[i].name))
            t = known[i].type;
    field *f = field_new(p, t);
    if (!f)
        return;
    f->cols = (uint16_t)number(attribute(p, "size"), 20);
    f->cols = f->cols < 1 ? 20 : SMALLER(f->cols, 80);
    f->limit = number(attribute(p, "maxlength"), 0);
    f->on = f->initially_on = attribute(p, "checked") != NULL;
    if (t == FIELD_OTHER && !value)
        value = type && (*type | 0x20) == 'f' ? "File" : "";
    if (!value)
        value = t == FIELD_SUBMIT ? "Submit" : t == FIELD_RESET ? "Reset" :
                t == FIELD_CHECK || t == FIELD_RADIO ? "on" : "";
    f->initial = t == FIELD_HIDDEN ? keep_ansi(p, value, true) : keep_ansi(p, value, false);
    if (!f->initial)
        f->initial = "";
    f->label = f->initial;
    if (t == FIELD_HIDDEN)
        return;
    if (t == FIELD_IMAGE && attribute(p, "src")) {
        node *n = add_here(p, T_IMG, p->now->style);
        image *m = n ? (image *)take(p, sizeof(image)) : NULL;
        box *b = m ? box_of(p, attribute(p, "style")) : NULL;
        if (!b) {
            if (n)
                n->tag = T_OTHER;
            return;
        }
        m->b = *b;
        m->src = keep(p, attribute(p, "src"));
        m->alt = keep_ansi(p, attribute(p, "alt") ? attribute(p, "alt") : value, false);
        m->f = f;
        n->u.img = m;
        return;
    }
    if (t == FIELD_IMAGE)
        f->type = FIELD_SUBMIT;
    node *n = add_here(p, T_INPUT, p->now->style);
    if (n)
        n->u.f = f;
}

static void start_image(page *p, const char *st)
{
    const char *src = attribute(p, "src"), *late = attribute(p, "data-src");
    if (late && (!src || starts(src, "data:")))
        src = late;                     /* a script would put it there */
    image *m = (image *)take(p, sizeof(image));
    box *b = m ? box_of(p, st) : NULL;
    if (!b || !src || !*src)
        return;
    m->b = *b;
    /* What only counts visitors */
    if (b->width == 1 && b->height == 1)
        return;
    const char *alt = attribute(p, "alt");
    m->src = keep(p, src);
    m->alt = keep_ansi(p, alt ? alt : attribute(p, "title"), false);
    m->b.border = byte_of(attribute(p, "border"), 0);
    node *n = add_here(p, T_IMG, p->now->style);
    if (n)
        n->u.img = m;
}

static void start_meta(page *p)
{
    const char *content = attribute(p, "content"), *what = attribute(p, "http-equiv");
    if (!content || !what || !same_text(what, "refresh") || p->refresh)
        return;
    p->refresh_seconds = number(content, 0);
    const char *url = content + until(content, ";,");
    while (*url == ';' || *url == ',' || space(*url))
        url++;
    if (!starts(url, "url"))
        return;
    for (url += 3; space(*url) || *url == '='; url++) {}
    const char quote = *url == '\'' || *url == '"' ? *url++ : 0;
    char *to = (char *)keep(p, url);
    if (to && quote)
        for (char *c = to; *c; c++)
            if (*c == quote)
                *c = 0;
    p->refresh = to;
}

/* The items know their numbers before they are laid out */
static void start_item(page *p, node *li)
{
    node *list = li->parent;
    if (!list || list->tag != T_ORDERED)
        return;
    int v = list->u.number + 1;
    v = number(attribute(p, "value"), v);
    list->u.number = v;
    char *to = (char *)take(p, 16);
    if (to)
        wsprintf(to, "%d.", v);
    li->u.marker = to;
}

static void start_table(page *p, node *n, const char *st)
{
    box *b = box_of(p, st);
    if (!b)
        return;
    const char *border = attribute(p, "border");
    b->border = byte_of(border, border ? 1 : 0);
    b->spacing = byte_of(attribute(p, "cellspacing"), 2);
    b->padding = byte_of(attribute(p, "cellpadding"), 1);
    n->u.b = b;
}

static void start_cell(page *p, uint8_t tag, style s, const char *st)
{
    if (!open_node(p, T_TABLE, T_TABLE, false))
        return;
    close_tag(p, T_CELL, T_HEAD_CELL, false);
    if (p->now->tag != T_ROW) {
        if (!table_part(p->now))
            return;
        enter(p, T_ROW, style_of(p, p->now));
    }
    const node *row = p->now;
    box *b = box_of(p, st);
    if (!b)
        return;
    b->cols = (uint8_t)LARGER(1, SMALLER(number(attribute(p, "colspan"), 1), MAX_COLUMNS));
    b->rows = (uint8_t)LARGER(1, SMALLER(number(attribute(p, "rowspan"), 1), 255));
    if (row->u.b) {
        if (b->back == NO_COLOUR)
            b->back = row->u.b->back;
        if (!b->valign)
            b->valign = row->u.b->valign;
        if (!b->align)
            b->align = row->u.b->align;
    }
    s.align = b->align && b->align <= ALIGN_RIGHT ? b->align :
              tag == T_HEAD_CELL ? ALIGN_CENTER : ALIGN_LEFT;
    if (tag == T_HEAD_CELL)
        s.font |= FONT_BOLD;
    if (attribute(p, "nowrap"))
        s.flags |= S_NOWRAP;
    if (b->back != NO_COLOUR)
        s.back = b->back;
    apply_css(&s, st);
    node *n = enter(p, tag, &s);
    if (n)
        n->u.b = b;
}

static void start_option(page *p)
{
    option *o = p->select ? (option *)take(p, sizeof(option)) : NULL;
    if (!o)
        return;
    o->value = keep_ansi(p, attribute(p, "value"), true);
    o->chosen = o->initial = attribute(p, "selected") != NULL;
    o->text = "";
    if (p->option)
        p->option->next = o;
    else
        p->select->options = o;
    p->option = o;
    p->used = 0;
}

static void end_option(page *p)
{
    if (!p->select || !p->option || *p->option->text)
        return;
    while (p->used && p->text[p->used - 1] == ' ')
        p->used--;
    char *to = (char *)take(p, p->used + 1);
    if (to) {
        if (p->used)
            memcpy(to, p->text, p->used);
        p->option->text = to;
    }
    p->used = 0;
}

static void end_select(page *p)
{
    if (!p->select)
        return;
    end_option(p);
    /* One is chosen always, if only one can be */
    if (!p->select->many && p->select->options) {
        option *last = NULL;
        for (option *o = p->select->options; o; o = o->next) {
            if (o->chosen)
                last = o;
            o->chosen = o->initial = false;
        }
        last = last ? last : p->select->options;
        last->chosen = last->initial = true;
    }
    touch(p, p->now);
    p->select = NULL;
    p->option = NULL;
    p->used = 0;
    p->space = true;
}

static void end_area(page *p)
{
    if (!p->area)
        return;
    char *to = (char *)take(p, p->used + 1);
    if (to) {
        if (p->used)
            memcpy(to, p->text, p->used);
        p->area->initial = to;
    }
    p->used = 0;
    p->area = NULL;
    p->space = true;
}

static void end_title(page *p)
{
    if (!p->in_title)
        return;
    p->in_title = false;
    if (!p->title[0] && p->used) {
        const uint32_t n = SMALLER(p->used, (uint32_t)sizeof(p->title) - 1);
        memcpy(p->title, p->text, n);
        p->title[n] = 0;
    }
    p->used = 0;
    p->space = true;
}

static void start_tag(page *p, uint8_t tag, uint8_t flags)
{
    const char *st = attribute(p, "style"), *t;
    if (p->select && tag != T_OPTION && tag != T_OPTGROUP && tag != T_SELECT)
        return;
    if (tag == T_SKIP ||
        ((flags & (BLOCK | INLINE) || tag == T_TABLE || tag == T_FORM) &&
         (attribute(p, "hidden") || starts(css(st, "display"), "none")))) {
        net->html_skip(p->html);
        return;
    }
    if (flags & BLOCK || tag == T_TABLE || tag == T_HR)
        close_tag(p, T_P, T_P, true);
    style s = *style_of(p, p->now);
    switch (tag) {
    case T_TITLE:
        end_text(p);
        p->in_title = true;
        p->space = true;
        return;
    case T_META:
        start_meta(p);
        return;
    case T_BASE:
        if (!p->base)
            p->base = (char *)keep(p, attribute(p, "href"));
        return;
    case T_OTHER:
        return;
    case T_BODY: {
        COLORREF c;
        if ((c = colour(attribute(p, "bgcolor"))) != NO_COLOUR ||
            ((t = css(st, "background-color")) != NULL && (c = colour(t)) != NO_COLOUR) ||
            ((t = css(st, "background")) != NULL && (c = colour(t)) != NO_COLOUR))
            p->back = c;
        if ((c = colour(attribute(p, "text"))) != NO_COLOUR)
            p->colour = c;
        if ((c = colour(attribute(p, "link"))) != NO_COLOUR)
            p->link = c;
        style body = p->styles[p->root->style];
        body.colour = p->colour;
        body.back = p->back;
        apply_css(&body, st);
        if (p->now == p->root) {
            end_text(p);
            p->root->style = style_make(p, &body);
        }
        anchor_add(p, attribute(p, "id"), p->root);
        p->changed = true;
        return;
    }
    case T_BR: {
        end_text(p);
        node *n = add_here(p, T_BR, p->now->style);
        if (n && (t = attribute(p, "clear")) != NULL)
            n->len = ALIGN_LEFT;
        p->space = true;
        return;
    }
    case T_HR: {
        end_text(p);
        node *n = add_here(p, T_HR, p->now->style);
        if (n) {
            box *b = box_of(p, st);
            if (b) {
                const int size = number(attribute(p, "size"), 2);
                b->height = (int16_t)LARGER(1, SMALLER(size, 100));
                b->border = attribute(p, "color") != NULL;
                if (b->border)
                    b->back = colour(attribute(p, "color"));
            }
            n->u.b = b;
            if (!b)
                n->tag = T_OTHER;
        }
        p->space = true;
        return;
    }
    case T_IMG:
        end_text(p);
        start_image(p, st);
        p->space = false;
        return;
    case T_FRAME:
        if ((t = attribute(p, "src")) != NULL && *t && strcmp(t, "about:blank")) {
            s.flags |= S_LINK | S_UNDERLINE;
            s.colour = p->link;
            node *n = enter(p, T_A, &s);
            if (!n)
                return;
            n->u.href = keep(p, t);
            for (const char *c = "[Frame: "; *c; c++)
                put_text(p, *c);
            const char *name = attribute(p, "name");
            name = keep_ansi(p, name && *name ? name : t, false);
            for (int i = 0; name && name[i] && i < 60; i++)
                put_text(p, name[i]);
            put_text(p, ']');
            leave(p, n->parent);
            add_here(p, T_BR, p->now->style);
            p->space = true;
        }
        return;
    case T_FORM: {
        form *f = (form *)take(p, sizeof(form));
        if (!f)
            return;
        end_text(p);
        t = attribute(p, "action");
        f->action = keep(p, t ? t : "");
        f->post = starts(attribute(p, "method"), "post");
        p->form = f;
        if (!table_part(p->now) && !open_node(p, T_P, T_P, true))
            add_here(p, T_BLOCK, p->now->style);    /* it begins a line */
        return;
    }
    case T_INPUT:
        end_text(p);
        start_input(p);
        p->space = false;
        return;
    case T_SELECT: {
        end_text(p);
        if (p->select)
            end_select(p);
        field *f = field_new(p, FIELD_SELECT);
        if (!f)
            return;
        f->many = attribute(p, "multiple") != NULL;
        f->rows = (uint16_t)LARGER(1, SMALLER(number(attribute(p, "size"), f->many ? 4 : 1), 30));
        node *n = add_here(p, T_INPUT, p->now->style);
        if (n)
            n->u.f = f;
        p->select = f;
        p->option = NULL;
        p->space = true;
        return;
    }
    case T_OPTGROUP:
        end_option(p);
        return;
    case T_OPTION:
        end_option(p);
        start_option(p);
        p->space = true;
        return;
    case T_TEXTAREA: {
        end_text(p);
        field *f = field_new(p, FIELD_AREA);
        if (!f)
            return;
        f->cols = (uint16_t)LARGER(5, SMALLER(number(attribute(p, "cols"), 40), 80));
        f->rows = (uint16_t)LARGER(1, SMALLER(number(attribute(p, "rows"), 4), 30));
        node *n = add_here(p, T_INPUT, p->now->style);
        if (n)
            n->u.f = f;
        p->area = f;
        p->cr = true;
        return;
    }
    case T_BUTTON: {
        const char *type = attribute(p, "type"), *value = attribute(p, "value");
        close_tag(p, T_BUTTON, T_BUTTON, true);
        end_text(p);
        field *f = field_new(p, !type || starts(type, "submit") ? FIELD_SUBMIT :
                             starts(type, "reset") ? FIELD_RESET : FIELD_OTHER);
        if (!f)
            return;
        f->initial = value ? keep_ansi(p, value, true) : "";
        node *n = enter(p, T_BUTTON, &s);
        if (n)
            n->u.f = f;
        return;
    }
    case T_TABLE: {
        if (p->now->tag == T_ROW || p->now->tag == T_SECTION || p->now->tag == T_TABLE)
            return;                     /* <table><tr><table>: the inner one's rows go on */
        s.flags &= (uint8_t)~(S_NOWRAP | S_PRE);
        const COLORREF back = colour(attribute(p, "bgcolor"));
        if (back != NO_COLOUR)
            s.back = back;
        apply_css(&s, st);
        node *n = enter(p, T_TABLE, &s);
        if (n) {
            start_table(p, n, st);
            if (!n->u.b)
                n->tag = T_BLOCK;
            anchor_add(p, attribute(p, "id"), n);
        }
        p->space = true;
        return;
    }
    case T_SECTION:
    case T_CAPTION:
        if (!open_node(p, T_TABLE, T_TABLE, false))
            return;
        leave(p, open_node(p, T_TABLE, T_TABLE, false));
        s = *style_of(p, p->now);
        s.align = ALIGN_CENTER;
        enter(p, tag, &s);
        return;
    case T_ROW: {
        node *table = open_node(p, T_TABLE, T_TABLE, false);
        if (!table)
            return;
        node *section = open_node(p, T_SECTION, T_SECTION, false);
        leave(p, section ? section : table);
        s = *style_of(p, p->now);
        apply_css(&s, st);
        node *n = enter(p, T_ROW, &s);
        if (n) {
            n->u.b = box_of(p, st);
            anchor_add(p, attribute(p, "id"), n);
        }
        return;
    }
    case T_CELL:
    case T_HEAD_CELL: {
        node *table = open_node(p, T_TABLE, T_TABLE, false);
        if (!table)
            return;
        s = *style_of(p, table);
        const node *row = open_node(p, T_ROW, T_ROW, false);
        if (row)
            s.colour = style_of(p, row)->colour;
        start_cell(p, tag, s, st);
        anchor_add(p, attribute(p, "id"), p->now);
        p->space = true;
        return;
    }
    default:
        break;
    }

    /* The others are open until their end */
    switch (tag) {
    case T_A:
        close_tag(p, T_A, T_A, true);
        s = *style_of(p, p->now);
        t = attribute(p, "href");
        if (t) {
            s.colour = p->link;
            s.flags |= S_LINK | S_UNDERLINE;
        }
        break;
    case T_B:
        s.font |= FONT_BOLD;
        break;
    case T_I:
        s.font |= FONT_ITALIC;
        break;
    case T_TT:
        s.font |= FONT_FIXED;
        break;
    case T_U:
        s.flags |= S_UNDERLINE;
        break;
    case T_STRIKE:
        s.flags |= S_STRIKE;
        break;
    case T_NOBR:
        s.flags |= S_NOWRAP;
        break;
    case T_BIG:
        set_size(&s, (s.font & 7) + 1);
        break;
    case T_SMALL:
        set_size(&s, (s.font & 7) - 1);
        break;
    case T_SUB:
    case T_SUP:
        s.flags |= tag == T_SUB ? S_SUB : S_SUP;
        set_size(&s, (s.font & 7) - 1);
        break;
    case T_FONT:
        if ((t = attribute(p, "size")) != NULL) {
            while (space(*t))
                t++;
            if (*t == '+' || *t == '-')
                set_size(&s, 2 + (*t == '+' ? number(t + 1, 0) : -number(t + 1, 0)));
            else
                set_size(&s, number(t, 3) - 1);
        }
        if (colour(attribute(p, "color")) != NO_COLOUR)
            s.colour = colour(attribute(p, "color"));
        if (starts(attribute(p, "face"), "courier"))
            s.font |= FONT_FIXED;
        break;
    case T_H1: case T_H2: case T_H3: case T_H4: case T_H5: case T_H6: {
        static const uint8_t size[6] = { 5, 4, 3, 2, 1, 0 };
        close_tag(p, T_H1, T_H2, true);
        s = *style_of(p, p->now);
        s.font |= FONT_BOLD;
        set_size(&s, size[tag - T_H1]);
        break;
    }
    case T_PRE:
        s.font |= FONT_FIXED;
        s.flags |= S_PRE;
        break;
    case T_CENTER:
        s.align = ALIGN_CENTER;
        break;
    case T_LI: {
        node *item = open_node(p, T_LI, T_LI, true), *list = p->now;
        while (list && list->tag != T_LIST && list->tag != T_ORDERED && !table_part(list) &&
               list != item)
            list = list->parent;
        if (item && list == item)       /* of the same list */
            leave(p, item->parent);
        s = *style_of(p, p->now);
        break;
    }
    case T_DT:
    case T_DD: {
        node *item = open_node(p, T_DT, T_DD, true), *list = p->now;
        while (list && list->tag != T_DL && list != item)
            list = list->parent;
        if (item && list == item)
            leave(p, item->parent);
        s = *style_of(p, p->now);
        break;
    }
    default:
        break;
    }
    if (flags & BLOCK && (t = attribute(p, "align")) != NULL && align_of(t) &&
        align_of(t) <= ALIGN_MIDDLE)
        s.align = align_of(t) == ALIGN_MIDDLE ? ALIGN_CENTER : align_of(t);
    COLORREF back = NO_COLOUR;
    if (st) {
        apply_css(&s, st);
        if ((t = css(st, "background-color")) != NULL || (t = css(st, "background")) != NULL)
            back = colour(t);
        if (back != NO_COLOUR)
            s.back = back;
    }
    if (tag == T_Q)
        put_text(p, '"');
    node *n = enter(p, tag, &s);
    if (!n)
        return;
    if (tag == T_A) {
        n->u.href = keep(p, attribute(p, "href"));
        anchor_add(p, attribute(p, "name"), n);
    } else if (tag == T_ORDERED) {
        n->u.number = number(attribute(p, "start"), 1) - 1;
    } else if (tag == T_LI) {
        start_item(p, n);
    } else if (back != NO_COLOUR && (tag == T_BLOCK || tag == T_P || (tag >= T_H1 && tag <= T_H6))) {
        n->u.b = (box *)take(p, sizeof(box));
        if (n->u.b)
            n->u.b->back = back;
    }
    anchor_add(p, attribute(p, "id"), n);
    if (flags & BLOCK)
        p->space = true;
    if (tag == T_PRE) {
        p->cr = true;
        p->column = 0;
    }
}

/* The next node in the order of the text */
static node *next_node(const page *p, node *n)
{
    if (n->first)
        return n->first;
    while (n && !n->next)
        n = n == p->root ? NULL : n->parent;
    return n ? n->next : NULL;
}

/* What is written on it: the text in <button>, or of the picture there */
static void button_label(page *p, node *button)
{
    char to[60];
    uint32_t used = 0;
    bool apart = false;
    const char *title = NULL;
    for (node *n = button; (n = next_node(p, n)) != NULL; ) {
        const node *in = n;
        while (in && in != button)
            in = in->parent;
        if (!in)
            break;
        const char *t = n->tag == T_TEXT ? n->u.text : n->tag == T_IMG && n->u.img && n->u.img->alt ?
                        n->u.img->alt : "";
        if (n->tag == T_BR || n->tag == T_BLOCK || n->tag == T_P || n->tag == T_IMG)
            apart = true;
        if (*t && apart && used && used < sizeof(to) - 1 && to[used - 1] != ' ')
            to[used++] = ' ';
        apart = apart && !*t;
        for (; *t && used < sizeof(to) - 1; t++)
            if (*t != ' ' || (used && to[used - 1] != ' '))
                to[used++] = *t;
    }
    while (used && to[used - 1] == ' ')
        used--;
    to[used] = 0;
    title = used ? to : *button->u.f->initial ? button->u.f->initial : "...";
    char *label = (char *)take(p, (uint32_t)strlen(title) + 1);
    if (label) {
        strcpy(label, title);
        button->u.f->label = label;
    }
    touch(p, button);
}

static void end_tag(page *p, uint8_t tag, uint8_t flags)
{
    if (tag == T_TITLE) {
        end_title(p);
        return;
    }
    if (tag == T_TEXTAREA) {
        end_area(p);
        return;
    }
    if (p->select) {
        if (tag == T_SELECT)
            end_select(p);
        else if (tag == T_OPTION)
            end_option(p);
        return;
    }
    switch (tag) {
    case T_FORM:
        end_text(p);
        if (p->form && !table_part(p->now) && !open_node(p, T_P, T_P, true))
            add_here(p, T_BLOCK, p->now->style);
        p->form = NULL;
        p->space = true;
        return;
    case T_TABLE: {
        node *n = open_node(p, T_TABLE, T_TABLE, false);
        if (n)
            leave(p, n->parent);
        p->space = true;
        return;
    }
    case T_CELL: case T_HEAD_CELL:
        close_tag(p, T_CELL, T_HEAD_CELL, false);
        p->space = true;
        return;
    case T_ROW: case T_SECTION: case T_CAPTION:
        close_tag(p, tag, tag, false);
        return;
    case T_Q:
        put_text(p, '"');
        break;
    case T_BR:                          /* </br> */
        end_text(p);
        add_here(p, T_BR, p->now->style);
        p->space = true;
        return;
    case T_BUTTON: {
        node *n = open_node(p, T_BUTTON, T_BUTTON, true);
        end_text(p);
        if (n && n->u.f)
            button_label(p, n);
        break;
    }
    default:
        break;
    }
    if (flags & EMPTY || tag == T_BODY)
        return;
    node *n = open_node(p, tag, tag, true);
    if (tag >= T_H1 && tag <= T_H6 && !n)       /* <h2>...</h3> */
        for (uint8_t h = T_H1; h <= T_H6 && !n; h++)
            n = open_node(p, h, h, true);
    if (n && n->parent)
        leave(p, n->parent);
    if (flags & BLOCK)
        p->space = true;
}

static void on_tag(void *context, const char *name, int closing)
{
    page *p = (page *)context;
    int low = 0, high = (int)(sizeof(tags) / sizeof(tags[0])) - 1;
    if (p->full)
        return;
    while (low <= high) {
        const int at = (low + high) / 2, d = strcmp(name, tags[at].name);
        if (!d) {
            if (closing)
                end_tag(p, tags[at].tag, tags[at].flags);
            else
                start_tag(p, tags[at].tag, tags[at].flags);
            return;
        }
        if (d < 0)
            high = at - 1;
        else
            low = at + 1;
    }
}

static void on_text(void *context, uint32_t c)
{
    page *p = (page *)context;
    char out[4];
    if (p->full)
        return;
    const bool pre = !p->select && !p->in_title &&
                     (p->area || style_of(p, p->now)->flags & S_PRE);
    if (pre) {
        const bool ignored = p->cr && c == '\n';
        p->cr = c == '\r';
        if (ignored)
            return;
        if (c == '\r' || c == '\n') {
            if (p->area)
                put_text(p, '\r');
            put_text(p, '\n');
            p->column = 0;
            return;
        }
        if (c == '\t') {
            do
                put_text(p, ' ');
            while (++p->column % 8);
            return;
        }
        p->column++;
    } else if (c == ' ' || (c >= 9 && c <= 13)) {
        if (!p->space)
            put_text(p, ' ');
        p->space = true;
        return;
    }
    const int n = to_ansi(c, out);
    for (int i = 0; i < n; i++)
        put_text(p, out[i]);
    if (n)
        p->space = false;
}

static const dos_net_html_events events = { on_text, on_tag, wanted };
static const dos_net_html_events text_events = { on_text, NULL, NULL };

page *page_new(int charset, bool html)
{
    page *p = (page *)calloc(1, sizeof(page));
    style s = { 0 };
    if (!p)
        return NULL;
    p->html = (dos_net_html *)malloc(net->html_size());
    p->back = RGB(255, 255, 255);
    p->link = RGB(0, 0, 238);
    p->measures = 1;
    p->space = true;
    p->plain = !html;
    s.back = p->back;
    s.font = html ? 2 : 2 | FONT_FIXED;
    s.flags = html ? 0 : S_PRE;
    style_make(p, &s);
    p->root = (node *)take(p, sizeof(node));
    if (!p->html || !p->root || !p->styles) {
        page_free(p);
        return NULL;
    }
    p->root->tag = T_BODY;
    p->now = p->root;
    net->html_start(p->html, html ? &events : &text_events, p, charset);
    return p;
}

void page_free(page *p)
{
    if (!p)
        return;
    for (field *f = p->fields; f; f = f->next)
        free(f->value);
    while (p->chunks) {
        chunk *c = p->chunks;
        p->chunks = c->next;
        free(c);
    }
    free(p->html);
    free(p->text);
    free(p->styles);
    free(p->places);
    free(p->bands);
    free(p);
}

void page_data(page *p, const void *data, uint32_t len)
{
    net->html_feed(p->html, data, len);
    p->changed = true;
}

void page_end(page *p)
{
    net->html_end(p->html);
    end_title(p);
    end_select(p);
    end_area(p);
    end_text(p);
    p->changed = true;
}

bool page_changed(const page *p) { return p->changed; }
const char *page_title(const page *p) { return p->title; }
const char *page_base(const page *p) { return p->base; }
int page_charset(const page *p) { return net->html_charset(p->html); }
COLORREF page_back(const page *p) { return p->back; }
int page_width(const page *p) { return p->width; }
int page_height(const page *p) { return p->height; }
bool page_full(const page *p) { return p->full; }

const char *page_refresh(const page *p, int *seconds)
{
    *seconds = p->refresh_seconds;
    return p->refresh;
}

/* ----------------------------------------------------------------- links */

const char *link_address(const node *link) { return link->u.href ? link->u.href : ""; }
const char *image_address(const node *n) { return n->u.img->src; }
picture *image_picture(const node *n) { return n->u.img->pic; }
field *node_field(node *n) { return n->tag == T_IMG ? n->u.img->f : n->u.f; }

node *page_images(page *p, node *after)
{
    node *n = after ? after : p->root;
    while ((n = next_node(p, n)) != NULL)
        if (n->tag == T_IMG && n->u.img && n->u.img->src)
            break;
    return n;
}

void image_set(page *p, node *n, picture *pic)
{
    n->u.img->pic = pic;
    if (pic->state != PIC_WAITS)
        image_ready(p, n);
}

/* Only a picture whose size was not known moves something */
void image_ready(page *p, const node *n)
{
    if (!n->u.img->b.width || !n->u.img->b.height)
        touch(p, n->parent);
}

int image_y(const node *n) { return n->y; }

/* What it asks for by itself, in pixels; layout.c does the rest */
void image_size(page *p, const node *n, int *w, int *h)
{
    const box *b = &n->u.img->b;
    (void)p;
    *w = b->width > 0 ? b->width : 0;
    *h = b->height > 0 ? b->height : 0;
}

COLORREF image_under(page *p, const node *n) { return style_of(p, n)->back; }

/* ----------------------------------------------------------------- forms */

const char *field_text(const field *f) { return f->value ? f->value : f->initial; }

void field_set(field *f, const char *text)
{
    char *to = (char *)malloc(strlen(text) + 1);
    if (!to)
        return;
    strcpy(to, text);
    free(f->value);
    f->value = to;
}

void field_click(page *p, field *f)
{
    if (f->type == FIELD_CHECK) {
        f->on = !f->on;
    } else if (f->type == FIELD_RADIO) {
        for (field *o = p->fields; o; o = o->next)
            if (o->type == FIELD_RADIO && o->form == f->form && o->name && f->name &&
                !strcmp(o->name, f->name))
                o->on = false;
        f->on = true;
    }
}

void form_reset(page *p, const form *form)
{
    for (field *f = p->fields; f; f = f->next) {
        if (f->form != form)
            continue;
        free(f->value);
        f->value = NULL;
        f->on = f->initially_on;
        for (option *o = f->options; o; o = o->next)
            o->chosen = o->initial;
    }
}

typedef struct data { char *text; uint32_t used, room; bool failed; } data;

static void data_put(data *d, char c)
{
    if (d->used + 1 >= d->room) {
        char *more = d->failed ? NULL : (char *)realloc(d->text, d->room + 1024);
        if (!more) {
            d->failed = true;
            return;
        }
        d->text = more;
        d->room += 1024;
    }
    d->text[d->used++] = c;
    d->text[d->used] = 0;
}

/* The bytes of a character in the page's set, those that need it as %XX */
static void data_character(data *d, uint32_t c, int charset)
{
    static const char digits[] = "0123456789ABCDEF";
    char bytes[8];
    int n = 1;
    if (charset == DOS_NET_UTF8 || c < 0x80) {
        n = (int)(net->utf8_put(bytes, c) - bytes);
    } else {
        int b = 0x80;
        while (b < 0x100 && net->to_unicode(charset, (uint8_t)b) != c)
            b++;
        bytes[0] = (char)(b < 0x100 ? b : '?');
    }
    for (int i = 0; i < n; i++) {
        const uint8_t v = (uint8_t)bytes[i];
        if ((v >= '0' && v <= '9') || (v >= 'A' && v <= 'Z') || (v >= 'a' && v <= 'z') ||
            v == '-' || v == '_' || v == '.' || v == '*') {
            data_put(d, (char)v);
        } else if (v == ' ') {
            data_put(d, '+');
        } else {
            data_put(d, '%');
            data_put(d, digits[v >> 4]);
            data_put(d, digits[v & 15]);
        }
    }
}

static void data_pair(data *d, const char *name, const char *suffix, const char *value, int charset)
{
    uint32_t c;
    if (d->used)
        data_put(d, '&');
    for (const char *t = name; (c = net->utf8_get(&t)) != 0; )
        data_character(d, c, charset);
    for (; *suffix; suffix++)
        data_put(d, *suffix);
    data_put(d, '=');
    for (; *value; value++)
        data_character(d, from_ansi(*value), charset);
}

char *form_data(page *p, const form *form, const field *by)
{
    data d = { NULL, 0, 0, false };
    const int charset = page_charset(p);
    for (field *f = p->fields; f; f = f->next) {
        if (f->form != form || (!f->name && f != by))
            continue;
        const char *name = f->name ? f->name : "";
        switch (f->type) {
        case FIELD_SUBMIT:
            if (f == by && *name)
                data_pair(&d, name, "", field_text(f), charset);
            break;
        case FIELD_IMAGE:
            if (f == by) {
                data_pair(&d, name, *name ? ".x" : "x", "1", charset);
                data_pair(&d, name, *name ? ".y" : "y", "1", charset);
            }
            break;
        case FIELD_CHECK:
        case FIELD_RADIO:
            if (f->on)
                data_pair(&d, name, "", f->initial, charset);
            break;
        case FIELD_SELECT:
            for (option *o = f->options; o; o = o->next)
                if (o->chosen)
                    data_pair(&d, name, "", o->value ? o->value : o->text, charset);
            break;
        case FIELD_RESET:
        case FIELD_OTHER:
            break;
        default:
            data_pair(&d, name, "", field_text(f), charset);
            break;
        }
    }
    if (!d.text)
        d.text = (char *)calloc(1, 1);
    if (d.failed) {
        free(d.text);
        d.text = NULL;
    }
    return d.text;
}
