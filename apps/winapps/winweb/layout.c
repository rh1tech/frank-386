/*
 * layout.c - where the parts of a page go, for WINWEB.EXE; drawing them, and
 * what is under the mouse.
 *
 * A flow is a column that text and blocks run down: the page, a cell of a
 * table, something that floats. It is filled line by line; what floats at its
 * sides makes the lines shorter. Boxes with a flow, a table or a row of others
 * in them are laid out by box_place(), wherever they stand. Many need to know
 * first how narrow a box can be and how wide it would like to be: sizes_of().
 * The numbers stay in the tree, else boxes in boxes would be measured again
 * and again.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include "page.h"

#define MAX_COLUMNS 100
#define MAX_NEST    90          /* boxes in boxes; those in others are lines */
#define WIDEST      32000       /* pixels that a box may ask for */
#define NEST_STACK  1100        /* bytes of stack that one takes at most */
#define WIDE        1000000

/* --------------------------------------------------------------- the fonts */

typedef struct face {
    HFONT font;
    int height, ascent;
    int apart;                  /* more than its own between two letters; `width` has it, too */
    int16_t width[256];
} face;

static face *faces[FONTS];
static struct { face *f; uint8_t font; } spaced[6];     /* the last ones with `apart` */
static unsigned spaced_next;
static face plain_face;         /* if there is no memory for another */
static int text_size = FONT_MEDIUM;
static uint32_t generation = 1; /* of the fonts */
static HDC measuring;           /* while a page is laid out or drawn */
static int nest = MAX_NEST;     /* less if a script has taken much of the stack */

/* The sizes that there are, in pixels of CSS; the display has fewer of them */
static const uint8_t font_ems[16] = { 8, 10, 11, 12, 13, 14, 15, 16, 18, 20, 22, 24, 28, 32, 40, 48 };

int font_index(int em)
{
    int i = 0;
    while (i < 15 && 2 * em > font_ems[i] + font_ems[i + 1])
        i++;
    return i;
}

static void face_measure(face *f)
{
    TEXTMETRIC tm;
    int width[32];
    const HGDIOBJ old = SelectObject(measuring, f->font);
    memset(&tm, 0, sizeof(tm));
    GetTextMetrics(measuring, &tm);
    for (UINT i = 0; i < 256; i += 32) {
        memset(width, 0, sizeof(width));
        GetCharWidth(measuring, i, i + 31, width);
        for (int k = 0; k < 32; k++)
            f->width[i + k] = (int16_t)width[k];
    }
    SelectObject(measuring, old);
    f->height = tm.tmHeight;
    f->ascent = tm.tmAscent;
    f->apart = 0;
}

static const face *face_of(int font)
{
    static const uint8_t pixels[3][16] = {
        { 7, 8, 9, 10, 10, 11, 11, 12, 14, 15, 16, 17, 20, 22, 28, 33 },
        { 8, 9, 10, 11, 12, 12, 13, 14, 16, 17, 19, 20, 23, 26, 33, 38 },
        { 10, 12, 13, 14, 14, 15, 16, 17, 19, 21, 23, 25, 29, 32, 40, 46 }
    };
    if (faces[font])
        return faces[font];
    face *f = (face *)malloc(sizeof(face));
    if (f)
        f->font = CreateFont(-pixels[text_size][font & 15], 0, 0, 0,
                             font & FONT_BOLD ? FW_BOLD : FW_NORMAL, (font & FONT_ITALIC) != 0, 0, 0,
                             DEFAULT_CHARSET, 0, 0, 0,
                             font & FONT_FIXED ? FIXED_PITCH | FF_MODERN : VARIABLE_PITCH | FF_SWISS,
                             font & FONT_FIXED ? "Courier New" : "Arial");
    if (!f || !f->font) {
        free(f);
        if (!plain_face.font) {
            plain_face.font = (HFONT)GetStockObject(ANSI_VAR_FONT);
            face_measure(&plain_face);
        }
        return &plain_face;
    }
    face_measure(f);
    faces[font] = f;
    return f;
}

/* That of a style, with the space between its letters */
static const face *face_with(const style *s)
{
    const face *const plain = face_of(s->font);
    const unsigned count = sizeof(spaced) / sizeof(spaced[0]);
    if (!s->apart)
        return plain;
    for (unsigned i = 0; i < count; i++)
        if (spaced[i].f && spaced[i].font == s->font && spaced[i].f->apart == s->apart)
            return spaced[i].f;
    const unsigned to = spaced_next++ % count;
    if (!spaced[to].f)
        spaced[to].f = (face *)malloc(sizeof(face));
    face *f = spaced[to].f;
    if (!f)
        return plain;
    *f = *plain;
    f->apart = s->apart;
    spaced[to].font = s->font;
    for (int i = 0; i < 256; i++)
        f->width[i] = (int16_t)LARGER(1, f->width[i] + s->apart);
    return f;
}

void page_fonts_free(void)
{
    for (unsigned i = 0; i < sizeof(spaced) / sizeof(spaced[0]); i++) {
        free(spaced[i].f);
        spaced[i].f = NULL;
    }
    for (int i = 0; i < FONTS; i++)
        if (faces[i]) {
            DeleteObject(faces[i]->font);
            free(faces[i]);
            faces[i] = NULL;
        }
}

HFONT page_font(HDC dc, const page *p, const node *n, int *height)
{
    measuring = dc;
    const face *f = face_of(style_of(p, n)->font);
    measuring = 0;
    *height = f->height;
    return f->font;
}

void page_fonts(int size)
{
    page_fonts_free();
    text_size = size < 0 || size > FONT_LARGE ? FONT_MEDIUM : size;
    generation++;
}

static int text_width(const face *f, const char *t, uint32_t len)
{
    int w = 0;
    while (len--)
        w += f->width[(uint8_t)*t++];
    return w;
}

static const face *face_for(const page *p, const node *n) { return face_with(style_of(p, n)); }

/* The height of a line with it */
static int line_of(const style *s, const face *c)
{
    return !s->line ? c->height : s->line > 0 ? s->line : -s->line * s->em / 100;
}

/* ------------------------------------------------------------- the lengths */

static int share(int part, int whole) { return (int)((int64_t)part * whole / 10000); }

static int length_px(length l, int around, int none)
{
    return l.px == AUTO ? none : l.px + (l.pct ? share(l.pct, LARGER(around, 0)) : 0);
}

/* The border and the padding of a side */
static int edge(const box *b, int side, int around)
{
    return b->border[side] + LARGER(0, length_px(b->padding[side], around, 0));
}

/* The width or the height that it asks for, with its edges; -1: none */
static int asked(const box *b, length l, int around, int edges)
{
    if (l.px == AUTO || (l.pct && around < 0))
        return -1;
    const int v = LARGER(0, length_px(l, around, 0));
    return b->whole ? LARGER(v, edges) : v + edges;
}

static int limit(const box *b, length least, length most, int v, int around, int edges)
{
    const int a = asked(b, least, around, edges), c = asked(b, most, around, edges);
    if (c >= 0)
        v = SMALLER(v, c);
    return a >= 0 ? LARGER(v, a) : v;
}

static bool flex_like(int display)
{
    return display == D_FLEX || display == D_INLINE_FLEX || display == D_GRID || display == D_INLINE_GRID;
}

static bool is_image(const node *n) { return n->type == ELEMENT && n->x && n->x->img; }

/* It has no text of its own in it, but something to look at */
static bool is_replaced(const node *n)
{
    return is_image(n) || n->name == N_iframe || n->name == N_frame ||
           (n->x && n->x->f && n->name != N_button && n->name != N_option);
}

static bool is_frame(const node *n) { return n->type == ELEMENT && n->x && n->x->frame; }

/* What is in it, with ::before and ::after */
static node *child_first(const node *n)
{
    if (n->type != ELEMENT || !n->x)
        return n->first;
    return n->x->before ? n->x->before : n->first ? n->first : n->x->label ? n->x->label : n->x->after;
}

static node *child_next(const node *n, const node *c)
{
    const extra *x = n->type == ELEMENT ? n->x : NULL;
    if (x && c == x->before)
        return n->first ? n->first : x->label ? x->label : x->after;
    if (x && c == x->label)
        return x->after;
    if (x && c == x->after)
        return NULL;
    return c->next ? c->next : x ? x->label ? x->label : x->after : NULL;
}

static bool is_out(const box *b) { return b->position == POS_ABSOLUTE || b->position == POS_FIXED; }

static bool only_blanks(page *p, node *n)
{
    const char *t = shown_text(p, n);
    for (uint32_t i = 0; i < n->shown_len; i++)
        if (t[i] != ' ' && t[i] != '\n')
            return false;
    return true;
}

/* There is something of it to look at: a colour, a picture. That of a button
 * may be the browser's own. */
static bool shows(const page *p, const node *n)
{
    const box *b = box_of(p, n);
    const trim *t = trim_of(p, b);
    if (t->image || t->mask)
        return true;
    for (int i = 0; i < 2; i++) {
        const node *q = !n->x ? NULL : i ? n->x->after : n->x->before;
        if (q && shows(p, q))
            return true;
    }
    return n->name != N_a && n->name != N_button &&
           ((b->back != NO_COLOUR && b->back != style_of(p, n->parent)->back) || b->border[TOP] || b->border[BOTTOM] ||
            b->border[LEFT] || b->border[RIGHT]);
}

/* A link or a button in which there is nothing to see: what a program that
 * reads aloud would say */
static void label_of(page *p, node *n)
{
    const char *t = NULL;
    if ((n->name != N_a || !attribute_get(n, N_href)) && n->name != N_button)
        return;
    bool bare = !shows(p, n);
    for (node *c = n->first; c && bare; ) {
        const bool gone = c->type == ELEMENT && (box_of(p, c)->display == D_NONE || box_of(p, c)->clipped);
        if (c->type == TEXT ? !only_blanks(p, c) : c->type == ELEMENT && !gone && (is_replaced(c) || shows(p, c)))
            bare = false;
        if (gone && !t && c->name == N_svg)
            t = attribute_get(c, N_aria_label);
        c = gone ? next_beyond(n, c) : next_node(n, c);
    }
    if (bare && (n->x || extra_of(p, n)) && !n->x->before && !n->x->after) {
        const char *own = attribute_get(n, N_aria_label), *title = attribute_get(n, N_title);
        t = own && *own ? own : title && *title ? title : t;
        if (t && *t && n->x->label && !strcmp(n->x->label->text, t)) {
            n->x->label->style = n->style;
            return;
        }
        pseudo_drop(p, &n->x->label);
        if (t && *t && (n->x->label = text_new(p, TEXT, t, (uint32_t)strlen(t))) != NULL) {
            n->x->label->parent = n;
            n->x->label->flags = F_IN;
            n->x->label->style = n->style;
        }
        return;
    }
    if (n->x)
        pseudo_drop(p, &n->x->label);
}

/* ------------------------------------------------------ pictures and fields */

static const char *image_text(const node *n)
{
    const char *t = attribute_get(n, n->name == N_iframe || n->name == N_frame ? N_title : N_alt);
    if (t && *t)
        return t;
    t = attribute_get(n, N_name);
    return n->name == N_iframe || n->name == N_frame ? t && *t ? t : "Frame" : "";
}

/* The pages have UTF-8 in their attributes */
static uint32_t label_text(const char *t, char *to, uint32_t size)
{
    char out[4];
    uint32_t used = 0, c;
    while ((c = net->utf8_get(&t)) != 0) {
        const int m = c <= ' ' ? 1 : to_ansi(c, out);
        if (c <= ' ')
            out[0] = ' ';
        if (used + (uint32_t)m >= size)
            break;
        for (int i = 0; i < m; i++)
            to[used++] = out[i];
    }
    to[used] = 0;
    return used;
}

static int option_count(const field *f)
{
    int n = 0;
    for (const option *o = f->options; o; o = o->next)
        n++;
    return n;
}

static uint32_t blanks_at(const char *t)
{
    uint32_t n = 0;
    while (blank(t[n]) || t[n] == ',')
        n++;
    return n;
}

static float number_read(const char *t)
{
    float v = 0, part = 1;
    const bool minus = *t == '-';
    for (t += minus; *t >= '0' && *t <= '9'; t++)
        v = v * 10 + (float)(*t - '0');
    if (*t == '.')
        for (t++; *t >= '0' && *t <= '9'; t++)
            v += (float)(*t - '0') * (part /= 10);
    return minus ? -v : v;
}

/* The size that a picture has by itself, 0: none; width / height, 0: any */
static float natural(page *p, const node *n, int *w, int *h)
{
    const trim *t = trim_of(p, box_of(p, n));
    const picture *pic = n->x->img->pic && n->x->img->pic->state == PIC_GOOD ? n->x->img->pic : NULL;
    float ratio = 0;
    *w = *h = 0;
    if (n->name == N_svg) {
        const name view = name_find(p, "viewbox", 7), other = name_find(p, "viewBox", 7);
        const char *v = view ? attribute_get(n, view) : NULL;
        float size[2] = { 0, 0 };
        v = v || !other ? v : attribute_get(n, other);
        for (int i = 0; v && *v && i < 4; i++) {
            v += blanks_at(v);
            if (i > 1)
                size[i - 2] = number_read(v);
            v += until(v, " ,\t\r\n");
        }
        if (size[0] > 0 && size[1] > 0) {
            ratio = size[0] / size[1];
        } else {
            *w = 300;
            *h = 150;
        }
    } else if (pic) {
        *w = pic->w;
        *h = pic->h;
        ratio = pic->w && pic->h ? (float)pic->w / (float)pic->h : pic->ratio;
        if (!pic->w && !pic->h && ratio == 0) {
            *w = 300;
            *h = 150;
        }
    }
    return t->ratio ? (float)t->ratio / 1000 : ratio;
}

static int by_ratio(int v, float ratio) { return LARGER(1, (int)((float)v * ratio + 0.5f)); }

/* Of what is inside, as it comes. avail: for per cent, high: for those of the
 * height; < 0 not known. */
static void own_size(page *p, node *n, int avail, int high, int *w, int *h)
{
    const face *c = face_for(p, n);
    const box *b = box_of(p, n);
    char text[200];
    if (is_image(n)) {
        const int edges_w = b->whole ? edge(b, LEFT, avail) + edge(b, RIGHT, avail) : 0,
                  edges_h = b->whole ? edge(b, TOP, avail) + edge(b, BOTTOM, avail) : 0;
        const bool has_w = b->width.px != AUTO && (!b->width.pct || avail >= 0),
                   has_h = b->height.px != AUTO && (!b->height.pct || high >= 0);
        int own_w, own_h;
        const float ratio = natural(p, n, &own_w, &own_h);
        *w = has_w ? LARGER(0, length_px(b->width, avail, 0) - edges_w) : 0;
        *h = has_h ? LARGER(0, length_px(b->height, high, 0) - edges_h) : 0;
        if ((has_w && !*w) || (has_h && !*h)) {
            *w = *h = 0;
            return;
        }
        if (!has_w && !has_h) {
            *w = own_w ? own_w : own_h && ratio > 0 ? by_ratio(own_h, ratio) : ratio > 0 && avail > 0 ? avail : 0;
            *h = own_h && !trim_of(p, b)->ratio ? own_h : *w && ratio > 0 ? by_ratio(*w, 1 / ratio) : own_h;
        } else if (!has_h) {
            *h = ratio > 0 ? by_ratio(*w, 1 / ratio) : own_h;
        } else if (!has_w) {
            *w = ratio > 0 ? by_ratio(*h, ratio) : own_w;
        }
        if ((!*w || !*h) && n->name != N_svg) {
            const uint32_t len = label_text(image_text(n), text, sizeof(text));
            const int wide = len ? text_width(c, text, len) + 8 : 0;
            const bool bad = !n->x->img->src || (n->x->img->pic && n->x->img->pic->state == PIC_BAD);
            if (bad && !wide)           /* nobody misses it */
                return;
            *w = *w ? *w : wide ? wide : 20;
            *h = *h ? *h : c->height + 4;
            if (avail >= 0)
                *w = SMALLER(*w, avail);
        }
        /* It can be too large for the place: smaller, but not out of shape */
        int most = b->max_w.px == AUTO || (b->max_w.pct && avail < 0) ? avail : length_px(b->max_w, avail, 0);
        if (avail >= 0)
            most = SMALLER(most, avail);
        const int most_h = b->max_h.px == AUTO || b->max_h.pct ? -1 : b->max_h.px;
        const bool fits = trim_of(p, b)->object_fit != 0;       /* it keeps its shape in any size */
        if (most > 0 && *w > most) {
            *h = has_h && fits ? *h : LARGER(1, (int)((int64_t)*h * most / *w));
            *w = most;
        }
        if (most_h > 0 && *h > most_h) {
            *w = has_w && fits ? *w : LARGER(1, (int)((int64_t)*w * most_h / *h));
            *h = most_h;
        }
        return;
    }
    if (is_frame(n)) {
        *w = 300;
        *h = 150;
        return;
    }
    if (n->name == N_iframe || n->name == N_frame) {
        *w = text_width(c, text, label_text(image_text(n), text, sizeof(text))) + 20;
        *h = c->height;
        return;
    }
    field *f = n->x->f;
    int widest = 0;
    *h = c->height + 2;
    switch (f->type) {
    case FIELD_CHECK:
    case FIELD_RADIO:
        *w = *h = 13;
        break;
    case FIELD_SELECT:
        for (const option *o = field_options(p, f); o; o = o->next)
            widest = LARGER(widest, text_width(c, o->text, (uint32_t)strlen(o->text)));
        *w = SMALLER(LARGER(widest, 16) + 22, 420);
        if (f->rows > 1)
            *h = SMALLER((int)f->rows, LARGER(2, option_count(f))) * c->height + 2;
        break;
    case FIELD_AREA:
        *w = f->cols * c->width['n'] + 18;
        *h = f->rows * c->height + 2;
        break;
    case FIELD_TEXT:
    case FIELD_PASSWORD:
        *w = f->cols * c->width['n'] + 2;
        break;
    default: {
        const char *t = field_text(f);
        *w = text_width(c, t, (uint32_t)strlen(t)) + 2;
        *h = c->height;
        break;
    }
    }
}

/* ------------------------------------------------ how narrow and how wide */

typedef struct run {            /* of text and what is in it, measured */
    page *p;
    int min, max;
    int unit, line;             /* that cannot be broken; so far */
    int floats;
    int space;                  /* one comes, that wide */
    bool any, wraps;
    int depth;
} run;

static void sizes_of(page *p, node *n, int depth, int *min, int *max);

static void run_break(run *r)
{
    r->max = LARGER(r->max, r->line + r->floats);
    r->min = LARGER(r->min, r->unit);
    r->line = r->unit = r->space = 0;
    r->any = false;
}

static void run_word(run *r, int w, bool breaks)
{
    if (r->any && (r->space || breaks)) {
        r->line += r->space;
        if (r->wraps || breaks) {
            r->min = LARGER(r->min, r->unit);
            r->unit = 0;
        } else {
            r->unit += r->space;
        }
    }
    r->space = 0;
    r->any = true;
    r->line += w;
    r->unit += w;
}

static void run_text(run *r, node *n)
{
    const style *s = style_of(r->p, n);
    const face *c = face_with(s);
    const char *t = shown_text(r->p, n), *const end = t + n->shown_len;
    const bool keeps = s->space == SPACE_PRE || s->space == SPACE_PRE_WRAP;
    if (s->em < 2)
        return;
    while (t < end) {
        if (*t == '\n') {
            run_break(r);
            t++;
        } else if (*t == ' ') {
            if (keeps)
                r->any = true;
            if (r->any)
                r->space = keeps ? r->space + c->width[' '] : c->width[' '];
            r->wraps = s->space != SPACE_PRE && s->space != SPACE_NOWRAP;
            t++;
        } else {
            int w = 0;
            while (t < end && *t != ' ' && *t != '\n')
                w += c->width[(uint8_t)*t++];
            run_word(r, w, false);
        }
    }
}

static void run_node(run *r, node *n);
static void table_sizes(page *p, node *t, int depth, int *min, int *max);

/* Only cells or rows are in it, but it is no table: then what is in it is one */
static bool is_tabular(page *p, const node *n)
{
    bool any = false;
    for (node *c = n->first; c; c = c->next) {
        if (c->type == TEXT ? only_blanks(p, c) : c->type != ELEMENT)
            continue;
        const box *b = box_of(p, c);
        if (c->type == ELEMENT && (b->display == D_NONE || b->clipped || is_out(b)))
            continue;
        if (c->type == TEXT || b->floats || (b->display != D_CELL && b->display != D_ROW && b->display != D_ROWS))
            return false;
        any = true;
    }
    return any;
}

static void run_children(run *r, node *n)
{
    if (is_tabular(r->p, n)) {
        int min, max;
        run_break(r);
        table_sizes(r->p, n, r->depth, &min, &max);
        r->min = LARGER(r->min, min);
        r->max = LARGER(r->max, max + r->floats);
        return;
    }
    for (node *c = child_first(n); c; c = child_next(n, c))
        run_node(r, c);
}

static void run_node(run *r, node *n)
{
    page *p = r->p;
    if (r->depth > 2 * nest)
        return;
    if (n->type == TEXT) {
        run_text(r, n);
        return;
    }
    const box *b = box_of(p, n);
    if (n->type != ELEMENT || b->display == D_NONE || b->clipped || is_out(b))
        return;
    if (n->name == N_br) {
        run_break(r);
        return;
    }
    if (n->name == N_wbr) {
        r->min = LARGER(r->min, r->unit);
        r->unit = 0;
        return;
    }
    const int left = length_px(b->margin[LEFT], 0, 0), right = length_px(b->margin[RIGHT], 0, 0);
    if (r->depth >= nest || b->display == D_CONTENTS || (b->display == D_INLINE && !b->floats && !is_replaced(n))) {
        label_of(p, n);
        const int before = left + edge(b, LEFT, 0), after = right + edge(b, RIGHT, 0);
        r->line += before;
        r->unit += before;
        r->depth++;
        run_children(r, n);
        r->depth--;
        r->line += after;
        r->unit += after;
        return;
    }
    int min, max;
    sizes_of(p, n, r->depth + 1, &min, &max);
    min += left + right;
    max += left + right;
    if (b->floats) {
        r->min = LARGER(r->min, min);
        r->floats += max;
        r->max = LARGER(r->max, r->line + r->floats);
        return;
    }
    if (b->display == D_INLINE || b->display == D_INLINE_BLOCK || b->display == D_INLINE_FLEX ||
        b->display == D_INLINE_GRID || b->display == D_INLINE_TABLE || b->display == D_CELL) {
        const style *s = style_of(p, n->parent);
        const bool breaks = s->space != SPACE_NOWRAP && s->space != SPACE_PRE;
        run_word(r, max, breaks);
        r->unit += min - max;
        if (breaks) {
            r->min = LARGER(r->min, r->unit);
            r->unit = 0;
        }
        return;
    }
    run_break(r);
    r->floats = b->clear ? 0 : r->floats;
    r->min = LARGER(r->min, min);
    r->max = LARGER(r->max, max + r->floats);
}

/* The number of columns of a grid; min: and its sizes, with count items, the
 * widest of them so wide.
 * By itself, as inner_sizes() calls itself and the tracks take 2 KB of stack. */
static int __attribute__((noinline)) grid_sizes(page *p, node *n, int gap, int count, int widest_min, int widest,
                                                int *min, int *max)
{
    track tracks[MAX_COLUMNS];
    const int columns = LARGER(1, grid_tracks(p, n, -1, gap, tracks, MAX_COLUMNS));
    int least = (columns - 1) * gap, most = least;
    for (int i = 0; i < columns; i++) {
        const bool fixed = columns > 1 && tracks[i].kind == TRACK_FIXED;
        least += fixed ? tracks[i].size : count > i ? SMALLER(widest_min, 200) : 0;
        most += fixed ? tracks[i].size : count > i ? widest : 0;
    }
    if (min) {
        *min = least;
        *max = most;
    }
    return columns;
}

/* What is in it, without its edges */
static void inner_sizes(page *p, node *n, int depth, int *min, int *max)
{
    const box *b = box_of(p, n);
    *min = *max = 0;
    if (depth >= nest)
        return;
    if (n->type == ELEMENT && (b->display == D_TABLE || b->display == D_INLINE_TABLE)) {
        table_sizes(p, n, depth, min, max);
        return;
    }
    if (n->type != ELEMENT || !flex_like(b->display)) {
        run r;
        memset(&r, 0, sizeof(r));
        r.p = p;
        r.depth = depth;
        if (n->type == TEXT) {
            run_text(&r, n);
        } else {
            label_of(p, n);
            run_children(&r, n);
        }
        run_break(&r);
        *min = r.min;
        *max = LARGER(r.max, r.min);
        return;
    }
    const bool grid = b->display == D_GRID || b->display == D_INLINE_GRID;
    const int gap = length_px(b->gap_x, 0, 0);
    const int columns = grid ? grid_sizes(p, n, gap, 0, 0, 0, NULL, NULL) : 0;
    const bool row = grid ? columns > 1 : !(b->flex & FLEX_COLUMN);
    int count = 0, widest = 0, widest_min = 0;
    for (node *c = child_first(n); c; c = child_next(n, c)) {
        const box *o = box_of(p, c);
        int a, z;
        if (c->type == TEXT ? only_blanks(p, c) : c->type != ELEMENT || o->display == D_NONE || o->clipped || is_out(o))
            continue;
        sizes_of(p, c, depth + 1, &a, &z);
        if (c->type == ELEMENT) {
            const int sides = length_px(o->margin[LEFT], 0, 0) + length_px(o->margin[RIGHT], 0, 0);
            a += sides;
            z += sides;
        }
        count++;
        widest = LARGER(widest, z);
        widest_min = LARGER(widest_min, a);
        *min += a;
        *max += z;
    }
    if (!row) {
        *min = widest_min;
        *max = widest;
        return;
    }
    if (grid) {
        grid_sizes(p, n, gap, count, widest_min, widest, min, max);
        return;
    }
    *max += LARGER(0, count - 1) * gap;
    *min = b->flex & FLEX_WRAP ? widest_min : *min + LARGER(0, count - 1) * gap;
}

/* With its edges, without its margins */
static void sizes_of(page *p, node *n, int depth, int *min, int *max)
{
    if (n->type != ELEMENT) {
        inner_sizes(p, n, depth, min, max);
        return;
    }
    const box *b = box_of(p, n);
    const int edges = edge(b, LEFT, 0) + edge(b, RIGHT, 0);
    if (n->x && n->x->measured == p->measures) {
        *min = n->x->min;
        *max = n->x->max;
        return;
    }
    const int w = b->width.pct ? -1 : asked(b, b->width, 0, edges);
    if (is_replaced(n)) {
        int h;
        own_size(p, n, -1, -1, max, &h);
        *max = w >= 0 && !is_image(n) ? w : *max + edges;
        *min = b->width.pct || b->max_w.pct ? SMALLER(*max, 16 + edges) : *max;
    } else if (w >= 0 && b->display != D_TABLE && b->display != D_INLINE_TABLE && b->display != D_CELL) {
        *min = *max = w;
    } else {
        inner_sizes(p, n, depth, min, max);
        *min += edges;
        *max += edges;
        if (w >= 0) {
            *min = b->display == D_CELL ? *min : LARGER(*min, w);
            *max = LARGER(*min, w);
        }
    }
    const length none = { AUTO, 0 };
    *min = limit(b, b->min_w.pct ? none : b->min_w, b->max_w.pct ? none : b->max_w, *min, 0, edges);
    *max = LARGER(*min, limit(b, b->min_w.pct ? none : b->min_w, b->max_w.pct ? none : b->max_w, *max, 0, edges));
    *min = SMALLER(*min, WIDEST);       /* grids in grids: twice as much with each */
    *max = SMALLER(*max, WIDEST);
    if (n->x || (n->first && n->first->next && extra_of(p, n))) {
        n->x->min = *min;
        n->x->max = *max;
        n->x->measured = p->measures;
    }
}

/* -------------------------------------------------------------- the places */

typedef struct entry { node *n; int x, y; } entry;      /* out of the flow; where it would be */

typedef struct work {           /* one layout */
    page *p;
    entry *queue;
    uint32_t queued, queue_room;
    int depth;
    int from, size, far;        /* what is laid out now, of all of it, in 1/10000 */
    int styled;                 /* the percents that were for the styles */
} work;

/* How far it is: what is in an element has a part of the element's part. Much is
 * laid out twice, to know its size: `far` does not go back. */
typedef struct part { int from, size; } part;

static part part_of(const work *k) { return (part){ k->from, k->size }; }

static void part_next(work *k, part all, int i, int count)
{
    if (all.size < 50 || !work_shows)
        return;
    k->from = all.from + all.size * i / count;
    k->size = all.size / count;
    if (k->from > k->far) {
        k->far = k->from;
        work_shows(k->styled + k->far * (100 - k->styled) / 10000);
    }
}

static void part_end(work *k, part all)
{
    k->from = all.from;
    k->size = all.size;
}

/* With the bands for all of them, so that what is there can be drawn */
static bool places_more(page *p, uint32_t room)
{
    band *bands = (band *)pool_resize(p->mem, p->bands, (room / BAND + 1) * sizeof(band));
    if (bands)
        p->bands = bands;
    place *more = bands ? (place *)pool_resize(p->mem, p->places, room * sizeof(place)) : NULL;
    if (!more)
        return false;
    p->places = more;
    p->places_room = room;
    return true;
}

static place *place_add(page *p, uint8_t kind, node *n, int x, int y, int w, int h)
{
    if (p->count == p->places_room) {
        const uint32_t room = p->places_room ? p->places_room * 2 : 256;
        if (!places_more(p, room) && !places_more(p, p->places_room + 64)) {
            p->full = true;
            return NULL;
        }
    }
    place *at = &p->places[p->count++];
    memset(at, 0, sizeof(*at));
    at->kind = kind;
    at->n = n;
    at->style = kind == P_BACK ? n->box : n->style;
    at->x = x;
    at->y = y;
    at->w = w;
    at->h = h;
    n->flags |= F_PLACED;
    return at;
}

static bool is_inside(const node *n, const node *top)
{
    while (n && n != top)
        n = n->parent;
    return n != NULL;
}

/* A box that has been laid out goes somewhere else, with all that is in it */
static void shift(work *k, node *top, uint32_t from, uint32_t end, int dx, int dy)
{
    page *p = k->p;
    uint16_t low = 0xFFFF, high = 0;
    if (!dx && !dy)
        return;
    for (uint32_t i = from; i < end; i++) {
        place *at = &p->places[i];
        at->x += dx;
        at->y += dy;
        if (at->clip) {
            low = SMALLER(low, at->clip);
            high = LARGER(high, at->clip);
        }
    }
    for (uint32_t i = low; i <= high; i++) {
        p->clips[i].left += dx;
        p->clips[i].right += dx;
        p->clips[i].top += dy;
        p->clips[i].bottom += dy;
    }
    for (node *n = top; n; n = next_node(top, n)) {
        n->px += dx;
        n->py += dy;
    }
    for (uint32_t i = k->queued; i-- && is_inside(k->queue[i].n, top); ) {
        k->queue[i].x += dx;
        k->queue[i].y += dy;
    }
}

/* Nothing of these places is seen outside of the rectangle */
static void clip_to(page *p, uint32_t from, const RECT *r)
{
    uint32_t low = 0;
    if (from >= p->count)
        return;
    for (uint32_t i = from; i < p->count; i++)
        if (p->places[i].clip && (!low || p->places[i].clip < low))
            low = p->places[i].clip;
    for (uint32_t i = low; low && i < p->clip_count; i++) {
        RECT *c = &p->clips[i];
        c->left = LARGER(c->left, r->left);
        c->top = LARGER(c->top, r->top);
        c->right = SMALLER(c->right, r->right);
        c->bottom = SMALLER(c->bottom, r->bottom);
    }
    uint16_t mine = 0;
    for (uint32_t i = from; i < p->count; i++) {
        place *at = &p->places[i];
        if (at->clip)
            continue;
        if (at->kind != P_BOX && (at->x >= r->right || at->y >= r->bottom || at->x + at->w <= r->left ||
                                  at->y + at->h <= r->top)) {
            at->kind = P_GONE;
            continue;
        }
        if (at->x >= r->left && at->y >= r->top && at->x + at->w <= r->right && at->y + at->h <= r->bottom)
            continue;
        if (!mine) {
            if (p->clip_count == p->clip_room) {
                const uint32_t room = p->clip_room ? p->clip_room * 2 : 32;
                RECT *more = room > 65535 ? NULL :
                             (RECT *)pool_resize(p->mem, p->clips, room * sizeof(RECT));
                if (!more)
                    return;
                p->clips = more;
                p->clip_room = room;
            }
            p->clip_count = LARGER(p->clip_count, 1u);
            mine = (uint16_t)p->clip_count++;
            p->clips[mine] = *r;
        }
        at->clip = mine;
    }
}

static void queue_add(work *k, node *n, int x, int y)
{
    if (k->queued == k->queue_room) {
        const uint32_t room = k->queue_room ? k->queue_room * 2 : 32;
        entry *more = (entry *)pool_resize(k->p->mem, k->queue, room * sizeof(entry));
        if (!more)
            return;
        k->queue = more;
        k->queue_room = room;
    }
    const entry e = { n, x, y };
    k->queue[k->queued++] = e;
}

/* The next one in a line: a box has its places after it */
static uint32_t beyond_place(const page *p, uint32_t i)
{
    return i + 1 + (p->places[i].kind == P_BOX ? p->places[i].len : 0);
}

/* ---------------------------------------------------------------- the flow */

typedef struct floating { int left, top, right, bottom; bool at_left; } floating;

typedef struct opened {         /* a block that is open */
    struct opened *outer;
    bool placed;                /* its top is known */
    int top;
} opened;

typedef struct flow {
    work *k;
    page *p;
    node *block;                /* whose lines these are */
    node *now;                  /* the inline element that is open, or the block */
    opened *open;
    int left, right;            /* the sides */
    int high;                   /* the height that the block has for sure, or -1 */
    int x, y;                   /* the end of the line so far, its top */
    int plus, minus;            /* the margins that wait: the largest, the least */
    uint32_t line;              /* its first place */
    int ascent, descent;
    int indent;                 /* of the next line */
    int lead;                   /* the edges before the next word */
    uint8_t align;
    bool started;               /* the line has something */
    bool space, wraps;          /* a space comes, space_w wide: the line may end there */
    bool backs;                 /* an inline element has a background */
    int space_w;
    /* The last such space that the line has: what follows may go on */
    bool can_break;
    uint32_t break_place, break_len;
    int break_x, break_w;
    /* What floats, all of it in this flow */
    floating *floats;
    int float_count, float_room;
    int float_top;              /* none may be higher than the one before */
    node *waiting[8];           /* it floats below this line */
    int waits;
    node *item;                 /* <li>: its mark is still to come */
    uint32_t mark;              /* that of this line, + 1 */
    int base, first_base;       /* of the last line and the first one, or -1 */
} flow;

static int box_place(work *k, node *n, int x, int y, int w, int h, int high, int *base);
static void place_float(flow *f, node *n);
static void children(flow *f, node *n);

/* Between what floats there */
static void sides(const flow *f, int y, int h, int *left, int *right)
{
    *left = f->left;
    *right = f->right;
    for (int i = 0; i < f->float_count; i++) {
        const floating *o = &f->floats[i];
        if (o->top >= y + LARGER(h, 1) || o->bottom <= y)
            continue;
        if (o->at_left)
            *left = LARGER(*left, o->right);
        else
            *right = SMALLER(*right, o->left);
    }
}

/* The next place below y where there may be more room; y: there is none */
static int below_float(const flow *f, int y)
{
    int next = WIDE * 1000;
    for (int i = 0; i < f->float_count; i++)
        if (f->floats[i].bottom > y)
            next = SMALLER(next, f->floats[i].bottom);
    return next == WIDE * 1000 ? y : next;
}

static void margin_add(flow *f, int size)
{
    f->plus = LARGER(f->plus, size);
    f->minus = SMALLER(f->minus, size);
}

/* The margins that wait count now: something comes */
static void commit(flow *f)
{
    f->y += f->plus + f->minus;
    f->plus = f->minus = 0;
    for (opened *o = f->open; o && !o->placed; o = o->outer) {
        o->placed = true;
        o->top = f->y;
    }
}

static void reaches(flow *f, int up, int down)
{
    f->ascent = LARGER(f->ascent, up);
    f->descent = LARGER(f->descent, down);
}

/* How far something reaches above the line it stands on, and below. A box
 * keeps that in its y until the line is complete. */
static void extent(const page *p, const place *at, int *up, int *down)
{
    if (at->kind != P_TEXT) {
        *up = at->y;
        *down = at->h - at->y;
        return;
    }
    const style *s = style_of(p, at->n);
    const face *c = face_with(s);
    const int line = line_of(s, c), raise = s->flags & S_SUP ? c->ascent / 3 : s->flags & S_SUB ? -c->ascent / 4 : 0;
    const int half = s->flags & (S_SUP | S_SUB) ? 0 : (line - c->height) / 2;
    *up = c->ascent + raise + half;
    *down = c->height - c->ascent - raise + (s->flags & (S_SUP | S_SUB) ? 0 : line - c->height - half);
}

/* The number of a list's item: the one before has got its own already */
static void item_number(page *p, node *n)
{
    const char *own = attribute_get(n, N_value);
    int number = 1;
    if (!extra_of(p, n))
        return;
    if (own && *own) {
        number = atoi(own);
    } else {
        const node *b = n->prev;
        while (b && !(b->type == ELEMENT && box_of(p, b)->display == D_ITEM))
            b = b->prev;
        const char *start = is(n->parent, N_ol) ? attribute_get(n->parent, N_start) : NULL;
        number = b && b->x && b->x->numbered == p->layouts ? b->x->number + 1 : start ? atoi(start) : 1;
    }
    n->x->number = number;
    n->x->numbered = p->layouts;
}

/* "12.", "iv." ...; its length */
static uint32_t marker_text(const page *p, const node *n, char *to, uint32_t size)
{
    static const struct { int16_t v; char text[3]; } roman[] = {
        { 1000, "m" }, { 900, "cm" }, { 500, "d" }, { 400, "cd" }, { 100, "c" }, { 90, "xc" }, { 50, "l" },
        { 40, "xl" }, { 10, "x" }, { 9, "ix" }, { 5, "v" }, { 4, "iv" }, { 1, "i" }
    };
    const int kind = style_of(p, n)->list;
    int v = n->x ? n->x->number : 1;
    uint32_t used = 0;
    if ((kind == LIST_LOWER_ROMAN || kind == LIST_UPPER_ROMAN) && v > 0 && v < 4000) {
        for (int i = 0; v; i++)
            for (; v >= roman[i].v; v -= roman[i].v)
                for (const char *t = roman[i].text; *t && used + 2 < size; t++)
                    to[used++] = *t;
    } else if ((kind == LIST_LOWER_ALPHA || kind == LIST_UPPER_ALPHA) && v > 0) {
        char back[8];
        int count = 0;
        for (; v && count < 8; v = (v - 1) / 26)
            back[count++] = (char)('a' + (v - 1) % 26);
        while (count)
            to[used++] = back[--count];
    } else {
        used = (uint32_t)snprintf(to, size, "%d", v);
    }
    to[used] = 0;
    if (kind == LIST_UPPER_ROMAN || kind == LIST_UPPER_ALPHA)
        AnsiUpperBuff(to, used);
    to[used++] = '.';
    to[used] = 0;
    return used;
}

/* The number or the bullet of a list's item; y of its line is still to come */
static void put_mark(flow *f)
{
    page *p = f->p;
    node *n = f->item;
    const style *s = style_of(p, n);
    const face *c = face_with(s);
    f->item = NULL;
    if (s->list == LIST_NONE || s->em < 2)
        return;
    if (s->list < LIST_NONE) {
        place *at = place_add(p, P_BULLET, n, f->left - 13, -c->ascent / 2 - 1, 5, 5);
        if (at)
            at->extra = s->list == LIST_SQUARE ? 2 : s->list == LIST_CIRCLE;
        return;
    }
    item_number(p, n);
    place_add(p, P_MARKER, n, f->left - 6 - 60, -c->ascent, 60, c->height);     /* at its right side */
}

static void start_line(flow *f)
{
    const face *c = face_for(f->p, f->block);
    const int line = line_of(style_of(f->p, f->block), c);
    int right;
    commit(f);
    f->started = true;
    f->can_break = false;
    f->space = false;
    f->ascent = f->descent = 0;
    sides(f, f->y, line, &f->x, &right);
    f->x += f->indent;
    f->indent = 0;
    f->mark = 0;
    if (f->item) {
        const uint32_t before = f->p->count;
        put_mark(f);
        f->mark = f->p->count > before ? f->p->count : 0;
    }
    f->line = f->p->count;
    if (style_of(f->p, f->block)->em > 1) {
        const int half = (line - c->height) / 2;
        reaches(f, c->ascent + half, line - c->ascent - half);
    }
}

static int line_right(const flow *f)
{
    int left, right;
    sides(f, f->y, LARGER(f->ascent + f->descent, 1), &left, &right);
    return right;
}

typedef struct fragment { node *n; int x, right, top, bottom, depth; } fragment;

/* The inline elements that have a part in this line: where they are, and what
 * is behind them */
static uint32_t line_elements(flow *f, uint32_t end)
{
    page *p = f->p;
    fragment all[16];
    int count = 0;
    for (uint32_t i = f->line; i < end; i = beyond_place(p, i)) {
        const place *at = &p->places[i];
        if (at->kind == P_BOX && at->extra)
            continue;
        node *n = at->kind == P_TEXT ? at->n->parent : at->n->parent;
        for (; n && n != f->block && n->type == ELEMENT; n = n->parent) {
            const box *b = box_of(p, n);
            if (b->display != D_INLINE)
                continue;
            const int top = at->y, bottom = at->y + at->h;
            const bool first = n->pw < 0;
            if (first) {
                n->px = at->x;
                n->py = top;
                n->pw = at->w;
                n->ph = at->h;
            } else {
                const int right = LARGER(n->px + n->pw, at->x + at->w), low = LARGER(n->py + n->ph, bottom);
                n->px = SMALLER(n->px, at->x);
                n->py = SMALLER(n->py, top);
                n->pw = right - n->px;
                n->ph = low - n->py;
            }
            bool edges = false;
            for (int s = 0; s < 4; s++)
                edges = edges || b->border[s];
            if (!f->backs || (b->back == NO_COLOUR && !edges))
                continue;
            int j = 0;
            while (j < count && all[j].n != n)
                j++;
            if (j == count) {
                if (count == 16)
                    continue;
                all[count].n = n;
                all[count].x = at->x - (first ? edge(b, LEFT, 0) : 0);
                all[count].right = at->x + at->w;
                all[count].top = top;
                all[count].bottom = bottom;
                all[count].depth = 0;
                for (const node *m = n; m; m = m->parent)
                    all[count].depth++;
                count++;
            } else {
                all[j].x = SMALLER(all[j].x, at->x);
                all[j].right = LARGER(all[j].right, at->x + at->w);
                all[j].top = SMALLER(all[j].top, top);
                all[j].bottom = LARGER(all[j].bottom, bottom);
            }
        }
    }
    /* The outer ones first */
    for (int depth = 1; count && depth < 1000; depth++) {
        int least = 1000;
        for (int j = 0; j < count; j++)
            if (all[j].depth >= depth)
                least = SMALLER(least, all[j].depth);
        if (least == 1000)
            break;
        depth = least;
        for (int j = 0; j < count; j++) {
            if (all[j].depth != depth)
                continue;
            node *n = all[j].n;
            const box *b = box_of(p, n);
            const bool ended = !is_inside(f->now, n) && !(end < p->count && is_inside(p->places[end].n, n));
            if (!place_add(p, P_BACK, n, 0, 0, 0, 0))
                return end;
            place back = p->places[p->count - 1];
            back.x = all[j].x;
            back.w = all[j].right + (ended ? edge(b, RIGHT, 0) : 0) - all[j].x;
            back.y = all[j].top - edge(b, TOP, 0);
            back.h = all[j].bottom + edge(b, BOTTOM, 0) - back.y;
            back.extra = 1;
            memmove(&p->places[f->line + 1], &p->places[f->line],
                    (p->count - 1 - f->line) * sizeof(place));
            p->places[f->line++] = back;
            end++;
        }
    }
    return end;
}

static void waiting_floats(flow *f)
{
    const int count = f->waits;
    node *all[8];
    memcpy(all, f->waiting, sizeof(all));
    f->waits = 0;
    for (int i = 0; i < count; i++)
        place_float(f, all[i]);
}

/* The places from f->line up to `end` are a line. How many places have come
 * before what follows them. */
static uint32_t finish_line(flow *f, uint32_t end)
{
    page *p = f->p;
    if (!f->started)
        return 0;
    f->started = f->space = f->can_break = false;
    const int rest = line_right(f) - f->x, base = f->y + f->ascent;
    const int move = rest <= 0 ? 0 : f->align == ALIGN_CENTER ? rest / 2 : f->align == ALIGN_RIGHT ? rest : 0;
    for (uint32_t i = f->line; i < end; ) {
        place *at = &p->places[i];
        const uint32_t next = beyond_place(p, i);
        int up, down;
        if (at->kind == P_BOX && at->extra) {   /* it floats: it is where it has to be */
            i = next;
            continue;
        }
        extent(p, at, &up, &down);
        at->x += move;
        if (at->kind == P_BOX) {
            at->y = base - up;
            shift(f->k, at->n, i + 1, next, move, base - up);
        } else {
            at->y = base - face_for(p, at->n)->ascent - (style_of(p, at->n)->flags & S_SUP ?
                    face_for(p, at->n)->ascent / 3 : style_of(p, at->n)->flags & S_SUB ?
                    -face_for(p, at->n)->ascent / 4 : 0);
        }
        i = next;
    }
    if (f->mark && f->mark <= p->count)
        p->places[f->mark - 1].y += base;
    f->mark = 0;
    const uint32_t now = line_elements(f, end);
    f->base = base;
    if (f->first_base < 0)
        f->first_base = base;
    f->y += f->ascent + f->descent;
    f->line = now;
    return now - end;
}

static void end_line(flow *f)
{
    if (f->started)
        finish_line(f, f->p->count);
    f->space = false;
    if (f->waits)
        waiting_floats(f);
}

/* The line is too long with a word that consists of several places: all of it
 * goes to the next line */
static void carry(flow *f)
{
    page *p = f->p;
    uint32_t from = beyond_place(p, f->break_place);
    const int begins = f->break_x + f->break_w, ended = f->x;
    f->can_break = false;
    if (p->places[f->break_place].kind == P_TEXT && p->places[f->break_place].len > f->break_len) {
        const place b = p->places[f->break_place];
        const char *t = b.text + f->break_len;
        uint32_t len = b.len - f->break_len;
        while (len && *t == ' ') {
            t++;
            len--;
        }
        if (!place_add(p, P_TEXT, b.n, begins, 0, b.x + b.w - begins, b.h))
            return;
        place tail = p->places[p->count - 1], *at = &p->places[f->break_place];
        tail.text = t;
        tail.len = len;
        at->len = f->break_len;
        at->w = f->break_x - at->x;
        memmove(at + 2, at + 1, (p->count - 2 - f->break_place) * sizeof(place));
        at[1] = tail;
    }
    f->x = f->break_x;
    from += finish_line(f, from);
    /* A mark cannot come between: that of the item is in the first line */
    start_line(f);
    f->line = from;
    const int move = f->x - begins;
    for (uint32_t i = from; i < p->count; ) {
        place *at = &p->places[i];
        const uint32_t next = beyond_place(p, i);
        int up, down;
        if (!(at->kind == P_BOX && at->extra)) {
            extent(p, at, &up, &down);
            at->x += move;
            if (at->kind == P_BOX)
                shift(f->k, at->n, i + 1, next, move, 0);
            reaches(f, up, down);
        }
        i = next;
    }
    f->x = ended + move;
}

/* Room for something w wide in the line, or in the next one: its x */
static int room(flow *f, int w)
{
    const int lead = f->lead;
    f->lead = 0;
    w += lead;
    if (f->started && f->space) {
        f->space = false;
        if (!f->wraps) {
            f->x += f->space_w;
        } else if (f->x + f->space_w + w > line_right(f)) {
            end_line(f);
        } else {
            uint32_t last = f->line;
            f->can_break = f->p->count > f->line;
            while (f->can_break && beyond_place(f->p, last) < f->p->count)
                last = beyond_place(f->p, last);
            f->break_place = last;
            f->break_len = f->can_break ? f->p->places[last].len : 0;
            f->break_x = f->x;
            f->break_w = f->space_w;
            f->x += f->space_w;
        }
    }
    if (f->started && f->can_break && f->x + w > line_right(f))
        carry(f);
    if (!f->started) {
        start_line(f);
        /* Nothing fits beside what floats there: below it */
        while (f->x + w > line_right(f)) {
            const int next = below_float(f, f->y);
            int right;
            if (next == f->y)
                break;
            f->y = next;
            sides(f, f->y, 1, &f->x, &right);
        }
    }
    const int x = f->x + lead;
    f->x += w;
    return x;
}

static void put_word(flow *f, node *n, const face *c, const char *t, uint32_t len, int w)
{
    page *p = f->p;
    const bool spaced = f->started && f->space;
    const int gap = f->space_w, x = room(f, w);
    place *last = p->count > f->line ? &p->places[p->count - 1] : NULL;
    if (last && last->kind == P_TEXT && last->n == n && last->x + last->w + (spaced ? gap : 0) == x &&
        t - (last->text + last->len) == (spaced ? 1 : 0)) {
        last->len = (uint32_t)(t + len - last->text);
        last->w = x + w - last->x;
        return;
    }
    place *at = place_add(p, P_TEXT, n, x, 0, w, c->height);
    if (!at)
        return;
    int up, down;
    at->text = t;
    at->len = len;
    extent(p, at, &up, &down);
    reaches(f, up, down);
}

/* Longer than any line: in pieces */
static void put_long(flow *f, node *n, const face *c, const char *t, const char *end)
{
    if (f->space && f->started)
        end_line(f);
    while (t < end) {
        const char *m = t;
        int left, right, w = 0;
        sides(f, f->y + (f->started ? 0 : f->plus + f->minus), 1, &left, &right);
        const int free = right - (f->started ? f->x : left) - f->lead;
        while (m < end && (w + c->width[(uint8_t)*m] <= free || (m == t && !f->started)))
            w += c->width[(uint8_t)*m++];
        f->can_break = false;
        if (m > t)
            put_word(f, n, c, t, (uint32_t)(m - t), w);
        if (m < end)
            end_line(f);
        t = m;
    }
}

static void put_text(flow *f, node *n)
{
    const style *s = style_of(f->p, n);
    const face *c = face_with(s);
    const char *t = shown_text(f->p, n), *const end = t + n->shown_len;
    const bool keeps = s->space == SPACE_PRE || s->space == SPACE_PRE_WRAP,
               wraps = s->space != SPACE_PRE && s->space != SPACE_NOWRAP;
    if (s->em < 2)
        return;
    while (t < end) {
        const char *e = t;
        int w = 0;
        if (*t == '\n') {
            if (!f->started)
                start_line(f);
            end_line(f);
            t++;
            continue;
        }
        if (*t == ' ') {
            if (keeps) {                /* they are as good as letters, but a line may end here */
                while (e < end && *e == ' ')
                    e++;
                f->can_break = f->can_break && wraps;
                put_word(f, n, c, t, (uint32_t)(e - t), (int)(e - t) * c->width[' ']);
                if (wraps) {
                    f->space = true;
                    f->wraps = true;
                    f->space_w = 0;
                }
                t = e;
                continue;
            }
            if (f->started && !(f->space && f->space_w)) {
                f->space = true;
                f->wraps = wraps;
                f->space_w = c->width[' '];
            }
            t++;
            continue;
        }
        while (e < end && *e != ' ' && *e != '\n')
            w += c->width[(uint8_t)*e++];
        if (wraps && w > f->right - f->left)
            put_long(f, n, c, t, e);
        else
            put_word(f, n, c, t, (uint32_t)(e - t), w);
        t = e;
    }
}

/* ------------------------------------------------------------- the elements */

/* fit-content and the like: as wide as what is in it, though it is no float */
static bool is_fitted(const box *b) { return b->width.px == AUTO && b->width.pct; }

/* The width of a box that takes no more than it needs. around: for per cent;
 * free: what there is for it; high: the height around it, or -1. */
static int fit_width(work *k, node *n, int around, int free, int high)
{
    page *p = k->p;
    const box *b = box_of(p, n);
    const int edges = edge(b, LEFT, around) + edge(b, RIGHT, around);
    int w = asked(b, b->width, around, edges), min, max;
    if (is_replaced(n) && (w < 0 || is_image(n))) {
        int h;
        own_size(p, n, LARGER(0, (is_image(n) ? around : free) - edges), high, &w, &h);
        if (is_image(n) && !w)
            return 0;
        w += edges;
        return is_image(n) ? w : limit(b, b->min_w, b->max_w, w, around, edges);
    }
    if (w < 0 || b->display == D_TABLE || b->display == D_INLINE_TABLE) {
        sizes_of(p, n, k->depth, &min, &max);
        const int fits = b->width.px == AUTO ? b->width.pct : FITS_NOT;
        w = LARGER(w, w >= 0 || fits == FITS_SHORTEST ? min : fits == FITS_LONGEST ? max :
                   LARGER(min, SMALLER(free, max)));
    }
    return limit(b, b->min_w, b->max_w, w, around, edges);
}

/* A box in the line */
static void put_box(flow *f, node *n)
{
    page *p = f->p;
    const box *b = box_of(p, n);
    const style *s = style_of(p, n->parent);
    const int around = f->right - f->left, left = length_px(b->margin[LEFT], around, 0),
              right = length_px(b->margin[RIGHT], around, 0), top = length_px(b->margin[TOP], around, 0),
              bottom = length_px(b->margin[BOTTOM], around, 0);
    const bool breaks = s->space != SPACE_NOWRAP && s->space != SPACE_PRE;
    const int w = fit_width(f->k, n, around, around - left - right, f->high);
    int base;
    if (is_image(n) && !w)
        return;
    if (f->started && !f->space && breaks) {
        f->space = f->wraps = true;
        f->space_w = 0;
    }
    const int x = room(f, LARGER(0, left + w + right));
    const uint32_t at = p->count;
    if (!place_add(p, P_BOX, n, x, 0, LARGER(0, left + w + right), 0))
        return;
    const int h = box_place(f->k, n, x + left, top, w, -1, f->high, &base);
    place *own = &p->places[at];
    const face *c = face_with(s);
    own->len = p->count - at - 1;
    own->h = LARGER(0, top + h + bottom);
    own->y = b->valign == V_TOP ? c->ascent : b->valign == V_MIDDLE ? own->h / 2 + c->ascent / 3 :
             b->valign == V_BOTTOM ? own->h - (c->height - c->ascent) : base >= 0 ? top + base : own->h;
    reaches(f, own->y, own->h - own->y);
    if (breaks) {
        f->space = f->wraps = true;
        f->space_w = 0;
    }
}

static void clear_floats(flow *f, int which)
{
    int y = f->y + f->plus + f->minus;
    const int was = y;
    for (int i = 0; i < f->float_count; i++)
        if (which & (f->floats[i].at_left ? CLEAR_LEFT : CLEAR_RIGHT))
            y = LARGER(y, f->floats[i].bottom);
    if (y > was) {
        commit(f);
        f->y = y;
    }
}

/* At a side, below what is above; the lines beside it are shorter */
static void place_float(flow *f, node *n)
{
    page *p = f->p;
    const box *b = box_of(p, n);
    const int around = f->right - f->left;
    const int ml = length_px(b->margin[LEFT], around, 0), mr = length_px(b->margin[RIGHT], around, 0),
              mt = length_px(b->margin[TOP], around, 0), mb = length_px(b->margin[BOTTOM], around, 0);
    const bool at_left = b->floats == ALIGN_LEFT;
    const int w = fit_width(f->k, n, around, around - ml - mr, f->high), all = w + ml + mr;
    int y = f->started ? f->y : f->y + f->plus + f->minus, left, right;
    if (f->started && f->p->count > f->line && all > line_right(f) - f->x - (f->space ? f->space_w : 0)) {
        if (f->waits < 8)
            f->waiting[f->waits++] = n;
        return;
    }
    y = LARGER(y, f->float_top);
    for (int i = 0; i < f->float_count; i++)
        if (b->clear & (f->floats[i].at_left ? CLEAR_LEFT : CLEAR_RIGHT))
            y = LARGER(y, f->floats[i].bottom);
    for (;;) {
        sides(f, y, 1, &left, &right);
        const int next = below_float(f, y);
        if (all <= right - left + 1 || next == y)
            break;
        y = next;
    }
    const int x = at_left ? left : right - all;
    const uint32_t at = p->count;
    if (f->started) {
        if (!place_add(p, P_BOX, n, x, y, all, 0))
            return;
        p->places[at].extra = 1;
    }
    const int h = box_place(f->k, n, x + ml, y + mt, w, -1, f->high, NULL);
    if (f->started) {
        p->places[at].len = p->count - at - 1;
        if (at_left && y <= f->y) {     /* the line begins beside it */
            const int move = all;
            for (uint32_t i = f->line; i < at; ) {
                const uint32_t next = beyond_place(p, i);
                if (!(p->places[i].kind == P_BOX && p->places[i].extra)) {
                    p->places[i].x += move;
                    if (p->places[i].kind == P_BOX)
                        shift(f->k, p->places[i].n, i + 1, next, move, 0);
                }
                i = next;
            }
            f->x += move;
            f->break_x += move;
        }
    } else {
        f->line = p->count;
    }
    if (f->float_count == f->float_room) {
        const int size = f->float_room ? f->float_room * 2 : 8;
        floating *more = (floating *)pool_resize(p->mem, f->floats, (size_t)size * sizeof(floating));
        if (!more)
            return;
        f->floats = more;
        f->float_room = size;
    }
    floating *o = &f->floats[f->float_count++];
    o->left = x;
    o->top = y;
    o->right = x + all;
    o->bottom = y + mt + h + mb;
    o->at_left = at_left;
    f->float_top = y;
}

/* Those out of the flow that belong to this box: r is what they refer to */
static void place_absolutes(work *k, uint32_t from, const RECT *r, bool page_itself)
{
    page *p = k->p;
    uint32_t kept = from;
    const uint32_t end = k->queued;
    /* Those with a higher z-index come later, and over the others */
    for (uint32_t i = from + 1; i < end; i++)
        for (uint32_t j = i; j > from && box_of(p, k->queue[j - 1].n)->z > box_of(p, k->queue[j].n)->z; j--) {
            const entry e = k->queue[j];
            k->queue[j] = k->queue[j - 1];
            k->queue[j - 1] = e;
        }
    for (uint32_t i = from; i < end; i++) {
        const entry e = k->queue[i];
        const box *b = box_of(p, e.n);
        const bool fixed = b->position == POS_FIXED;
        RECT in = *r;
        if (fixed && !page_itself) {
            k->queue[kept++] = e;
            continue;
        }
        const bool low = fixed && b->inset[TOP].px == AUTO && b->inset[BOTTOM].px != AUTO;
        if (fixed) {                    /* what sticks to the lower side is at the end */
            in.bottom = low ? LARGER(p->height, p->view_h) : p->view_h;
            in.top = in.bottom - p->view_h;
        }
        const int cw = in.right - in.left, ch = in.bottom - in.top;
        const int ml = length_px(b->margin[LEFT], cw, 0), mr = length_px(b->margin[RIGHT], cw, 0),
                  mt = length_px(b->margin[TOP], cw, 0), mb = length_px(b->margin[BOTTOM], cw, 0);
        const bool has_l = b->inset[LEFT].px != AUTO, has_r = b->inset[RIGHT].px != AUTO,
                   has_t = b->inset[TOP].px != AUTO, has_b = b->inset[BOTTOM].px != AUTO;
        const int l = length_px(b->inset[LEFT], cw, 0), rr = length_px(b->inset[RIGHT], cw, 0),
                  t = length_px(b->inset[TOP], ch, 0), bb = length_px(b->inset[BOTTOM], ch, 0);
        const int edges = edge(b, LEFT, cw) + edge(b, RIGHT, cw), high = edge(b, TOP, cw) + edge(b, BOTTOM, cw);
        const int free = has_l || has_r ? cw - l - rr - ml - mr : in.right - e.x - ml - mr;
        int w = asked(b, b->width, cw, edges), x, y;
        if (w < 0 && has_l && has_r && !is_replaced(e.n) && b->display != D_TABLE)
            w = LARGER(limit(b, b->min_w, b->max_w, free, cw, edges), edges);
        else
            w = fit_width(k, e.n, cw, LARGER(free, 0), ch);
        if (has_l && has_r && (b->margin[LEFT].px == AUTO || b->margin[RIGHT].px == AUTO) && w < cw - l - rr)
            x = in.left + l + (b->margin[LEFT].px != AUTO ? ml : b->margin[RIGHT].px != AUTO ?
                               cw - l - rr - w - mr : (cw - l - rr - w) / 2);
        else
            x = has_l ? in.left + l + ml : has_r ? in.right - rr - mr - w : e.x + ml;
        int h = -1;
        if (has_t && has_b && b->height.px == AUTO && !is_replaced(e.n) && b->margin[TOP].px != AUTO)
            h = LARGER(ch - t - bb - mt - mb, high);
        y = has_t ? in.top + t + mt : has_b ? in.top : e.y + mt;
        const uint32_t first = p->count;
        const int tall = box_place(k, e.n, x, y, w, h, ch, NULL);
        if (!has_t && has_b)
            shift(k, e.n, first, p->count, 0, ch - bb - mb - tall);
        else if (has_t && has_b && b->margin[TOP].px == AUTO && b->margin[BOTTOM].px == AUTO)
            shift(k, e.n, first, p->count, 0, LARGER(0, (ch - t - bb - tall) / 2));
        /* Far outside: until a script brings it in */
        if (e.n->px >= p->view || e.n->px + e.n->pw <= 0 || e.n->py + e.n->ph <= 0)
            for (uint32_t j = first; j < p->count; j++)
                p->places[j].kind = P_GONE;
    }
    k->queued = kept;
}

/* It is somewhere else than its place, by `position: relative` or a transform */
static void move_away(work *k, node *n, uint32_t first, int around, int high)
{
    const box *b = box_of(k->p, n);
    int dx = length_px(b->move_x, n->pw, 0), dy = length_px(b->move_y, n->ph, 0);
    if (b->position == POS_RELATIVE) {
        dx += b->inset[LEFT].px != AUTO ? length_px(b->inset[LEFT], around, 0) :
              -length_px(b->inset[RIGHT], around, 0);
        dy += b->inset[TOP].px != AUTO ? length_px(b->inset[TOP], LARGER(high, 0), 0) :
              -length_px(b->inset[BOTTOM], LARGER(high, 0), 0);
    }
    shift(k, n, first, k->p->count, dx, dy);
}

static bool has_back(const page *p, const node *n, const box *b)
{
    const trim *t = trim_of(p, b);
    if (t->image || t->mask)
        return true;
    if (n == p->html || n == p->body)   /* the page has it already */
        return b->back != NO_COLOUR && b->back != page_back(p);
    return b->back != NO_COLOUR || b->border[TOP] || b->border[RIGHT] || b->border[BOTTOM] || b->border[LEFT] ||
           n->name == N_button || n->name == N_summary || style_of(p, n)->flags & S_POINTER;
}

/* That of the page itself is the window's */
static int overflow_of(const page *p, const node *n, const box *b)
{
    return n == p->html || n == p->body ? FLOW_VISIBLE : b->overflow;
}

/* <frameset>, and there are pages in its frames */
static bool is_frames(const node *n)
{
    if (!is(n, N_frameset))
        return false;
    for (const node *m = n->first; m; m = m->next)
        if ((is(m, N_frame) && is_frame(m)) || is_frames(m))
            return true;
    return false;
}

bool page_set(const page *p)
{
    const node *n = p->body->first;
    while (n && !is_frames(n))
        n = n->next;
    return n != NULL;
}

/* What is in it does not mix with what is around it */
static bool is_own(const page *p, const node *n, const box *b)
{
    return overflow_of(p, n, b) || flex_like(b->display) || b->display == D_TABLE || b->display == D_INLINE_TABLE ||
           b->display == D_ROOT || is_replaced(n) || n->name == N_button || n->name == N_fieldset ||
           is_frames(n);
}

static void put_item_mark(flow *f, int top, int base);

static void block(flow *f, node *n)
{
    page *p = f->p;
    const box *b = box_of(p, n);
    const style *s = style_of(p, n), *up = style_of(p, n->parent);
    end_line(f);
    f->lead = 0;
    const int around = f->right - f->left;
    int ml = length_px(b->margin[LEFT], around, 0);
    const int mr = length_px(b->margin[RIGHT], around, 0), l = edge(b, LEFT, around), r = edge(b, RIGHT, around);
    const bool own = is_own(p, n, b), table = b->display == D_TABLE,
               fits = table || is_replaced(n) || is_fitted(b);
    int w = asked(b, b->width, around, l + r);
    const uint32_t first = p->count;
    margin_add(f, length_px(b->margin[TOP], around, 0));
    if (b->clear)
        clear_floats(f, b->clear);
    int left = f->left, right = f->right;
    if (own && f->float_count) {        /* beside what floats, or below it */
        const int least = w >= 0 ? w + ml + mr : 60;
        for (;;) {
            const int y = f->y + f->plus + f->minus, next = below_float(f, y);
            sides(f, y, 1, &left, &right);
            if (right - left >= SMALLER(least, around) || next == y)
                break;
            commit(f);
            f->y = next;
        }
    }
    const int free = right - left;
    if (fits)
        w = fit_width(f->k, n, around, free - ml - mr, f->high);
    else if (w < 0)
        w = LARGER(free - ml - mr, l + r);
    if (!fits)
        w = LARGER(limit(b, b->min_w, b->max_w, w, around, l + r), l + r);
    const int rest = free - w - ml - mr;
    if (rest > 0) {
        const bool auto_l = b->margin[LEFT].px == AUTO, auto_r = b->margin[RIGHT].px == AUTO;
        ml += auto_l ? auto_r ? rest / 2 : rest : !auto_r && up->flags & S_BLOCKS ?
              up->align == ALIGN_CENTER ? rest / 2 : up->align == ALIGN_RIGHT ? rest : 0 : 0;
    }
    const int x = left + ml;
    if (own) {
        int base;
        commit(f);
        const int top = f->y, h = box_place(f->k, n, x, top, w, -1, f->high, &base);
        put_item_mark(f, top, base);
        f->y = top + h;
        if (base >= 0) {
            f->base = top + base;
            f->first_base = f->first_base < 0 ? f->base : f->first_base;
        }
        margin_add(f, length_px(b->margin[BOTTOM], around, 0));
        f->line = p->count;
        return;
    }
    opened o = { f->open, false, 0 };
    const flow was = *f;
    const uint32_t queue = f->k->queued;
    const int above = edge(b, TOP, around), below = edge(b, BOTTOM, around);
    const bool back = has_back(p, n, b) && place_add(p, P_BACK, n, x, 0, w, 0) != NULL;
    const int high = asked(b, b->height, f->high, above + below);
    f->open = &o;
    f->line = p->count;
    if (above) {
        commit(f);
        f->y += above;
    }
    f->left = x + l;
    f->right = LARGER(x + w - r, x + l + 1);
    f->block = f->now = n;
    f->align = s->align;
    f->indent = s->indent;
    f->high = high >= 0 ? high - above - below : -1;
    f->backs = false;
    if (b->display == D_ITEM)
        f->item = n;
    label_of(p, n);
    f->k->depth++;
    children(f, n);
    f->k->depth--;
    end_line(f);
    if (f->item == n) {                 /* an empty one */
        if (s->list != LIST_NONE) {
            start_line(f);
            finish_line(f, p->count);
        }
        f->item = NULL;
    }
    const int least = limit(b, b->min_h, b->max_h, 0, f->k->depth > 3 ? was.high : LARGER(was.high, 0), above + below);
    if (below || high > 0 || least > 0)
        commit(f);
    f->y += below;
    if (high >= 0 || least > 0 || b->max_h.px != AUTO) {
        const int h = high >= 0 ? high : o.placed ? f->y - o.top : 0,
                  now = limit(b, b->min_h, b->max_h, h, was.high, above + below);
        if (o.placed) {
            f->y = o.top + now;
            f->plus = f->minus = 0;
        }
    }
    n->px = x;
    n->py = o.placed ? o.top : f->y + f->plus + f->minus;
    n->pw = w;
    n->ph = o.placed ? f->y - o.top : 0;
    if (back) {
        p->places[first].y = n->py;
        p->places[first].h = n->ph;
    }
    if (b->position != POS_STATIC) {
        const RECT in = { x + b->border[LEFT], n->py + b->border[TOP], x + w - b->border[RIGHT],
                          n->py + n->ph - b->border[BOTTOM] };
        place_absolutes(f->k, queue, &in, false);
    }
    if (b->clipped)
        for (uint32_t i = first; i < p->count; i++)
            p->places[i].kind = P_GONE;
    if (b->position == POS_RELATIVE || b->move_x.px || b->move_x.pct || b->move_y.px || b->move_y.pct)
        move_away(f->k, n, first, around, was.high);
    f->open = o.outer;
    f->left = was.left;
    f->right = was.right;
    f->block = was.block;
    f->now = was.now;
    f->align = was.align;
    f->indent = 0;
    f->high = was.high;
    f->backs = was.backs;
    f->line = p->count;
    margin_add(f, length_px(b->margin[BOTTOM], around, 0));
}

static void inline_element(flow *f, node *n)
{
    page *p = f->p;
    const box *b = box_of(p, n);
    const int around = f->right - f->left;
    const bool plain = b->display == D_CONTENTS || f->k->depth >= nest;
    node *const outer = f->now;
    label_of(p, n);
    n->px = f->started ? f->x : f->left;        /* if nothing is in it */
    n->py = f->started ? f->y : f->y + f->plus + f->minus;
    n->pw = plain ? 0 : -1;
    n->ph = 0;
    if (!plain) {
        const int before = length_px(b->margin[LEFT], around, 0) + edge(b, LEFT, around);
        f->lead += before;
        f->backs = f->backs || b->back != NO_COLOUR || b->border[TOP] || b->border[BOTTOM] ||
                   b->border[LEFT] || b->border[RIGHT];
        f->now = n;
    }
    f->k->depth++;
    children(f, n);
    f->k->depth--;
    if (!plain) {
        const int after = length_px(b->margin[RIGHT], around, 0) + edge(b, RIGHT, around);
        if (f->started && !f->lead)
            f->x += after;
        else
            f->lead += after;
        f->now = outer;
        if (b->back == NO_COLOUR && !b->border[TOP] && !b->border[BOTTOM])
            return;
    }
}

static void child(flow *f, node *n)
{
    page *p = f->p;
    if (f->k->depth > 2 * nest)
        return;
    if (n->type == TEXT) {
        put_text(f, n);
        return;
    }
    if (n->type != ELEMENT)
        return;
    const box *b = box_of(p, n);
    if (b->display == D_NONE || b->clipped) {
        n->px = n->py = n->pw = n->ph = 0;
        return;
    }
    if (is_out(b)) {
        queue_add(f->k, n, f->started ? f->x : f->left, f->started && b->display != D_BLOCK ? f->y :
                  f->started ? f->y + f->ascent + f->descent : f->y + f->plus + f->minus);
        return;
    }
    if (n->name == N_br) {
        if (!f->started)
            start_line(f);
        end_line(f);
        n->px = f->left;
        n->py = f->y;
        if (b->clear)
            clear_floats(f, b->clear);
        return;
    }
    if (n->name == N_wbr) {
        if (f->started && !f->space) {
            f->space = f->wraps = true;
            f->space_w = 0;
        }
        return;
    }
    if (f->k->depth >= nest) {
        inline_element(f, n);
        return;
    }
    if (b->floats) {
        place_float(f, n);
        return;
    }
    switch (b->display) {
    case D_INLINE:
        if (!is_replaced(n)) {
            inline_element(f, n);
            break;
        }
        put_box(f, n);
        break;
    case D_INLINE_BLOCK: case D_INLINE_FLEX: case D_INLINE_GRID: case D_INLINE_TABLE:
    case D_CELL:                        /* with something else beside it */
        put_box(f, n);
        break;
    case D_CONTENTS:
        inline_element(f, n);
        break;
    case D_COLUMN:
        break;
    default:
        block(f, n);
        break;
    }
}

static int table_place(work *k, node *t, int x, int y, int w, int least, int *base);

/* The mark of a list item before a box of its own; base: where the box has its text */
static void put_item_mark(flow *f, int top, int base)
{
    page *p = f->p;
    const uint32_t before = p->count;
    if (!f->item)
        return;
    put_mark(f);
    if (p->count > before)
        p->places[before].y += top + (base >= 0 ? base : face_for(p, f->block)->ascent);
}

static void __attribute__((noinline)) cells(flow *f, node *n)
{
    int min, max, left, right, base;
    end_line(f);
    commit(f);
    table_sizes(f->p, n, f->k->depth, &min, &max);
    sides(f, f->y, 1, &left, &right);
    const int top = f->y;
    f->y += table_place(f->k, n, left, top, LARGER(min, SMALLER(max, right - left)), 0, &base);
    put_item_mark(f, top, base);
    if (base >= 0) {
        f->base = top + base;
        f->first_base = f->first_base < 0 ? f->base : f->first_base;
    }
    f->line = f->p->count;
}

static void children(flow *f, node *n)
{
    if (is_tabular(f->p, n)) {
        cells(f, n);
        return;
    }
    work *const k = f->k;
    const part all = part_of(k);
    int count = 0, i = 0;
    if (all.size >= 50 && work_shows)
        for (node *c = child_first(n); c; c = child_next(n, c))
            count += c->type == ELEMENT && box_of(k->p, c)->display != D_NONE;
    for (node *c = child_first(n); c; c = child_next(n, c)) {
        if (count && c->type == ELEMENT && box_of(k->p, c)->display != D_NONE)
            part_next(k, all, i++, count);
        child(f, c);
    }
    part_end(k, all);
}

/* A flow of its own for what is in n: how high it has become */
static int flow_place(work *k, node *n, int x, int y, int w, int high, int *base)
{
    flow f;
    memset(&f, 0, sizeof(f));
    f.k = k;
    f.p = k->p;
    f.block = f.now = n->type == TEXT ? n->parent : n;
    f.left = x;
    f.right = x + LARGER(w, 1);
    f.high = high;
    f.y = y;
    f.float_top = y;
    f.align = style_of(k->p, n)->align;
    f.indent = n->type == TEXT ? 0 : style_of(k->p, n)->indent;
    f.line = k->p->count;
    f.base = f.first_base = -1;
    if (n->type == TEXT) {
        put_text(&f, n);
    } else {
        if (box_of(k->p, n)->display == D_ITEM)
            f.item = n;
        children(&f, n);
    }
    end_line(&f);
    f.y += f.plus + f.minus;
    for (int i = 0; i < f.float_count; i++)
        f.y = LARGER(f.y, f.floats[i].bottom);
    pool_put(k->p->mem, f.floats);
    if (base)
        *base = f.base < 0 ? -1 : f.base - y;
    return LARGER(f.y - y, 0);
}

/* ------------------------------------------------------ rows of boxes: flex */

typedef struct item {
    node *n;
    int least, most, main, cross;       /* with their edges, without margins */
    int margin[4];
    uint8_t autos;                      /* a bit for each side: its margin takes what is left */
    int grow, shrink, order;
    int row, rows, col, cols;           /* in a grid */
    uint32_t first, last;               /* its places */
    int at, base;
    bool fixed;
} item;

typedef struct items { item *all; int count, room; } items;

static void items_find(work *k, node *n, items *to, int around, int x, int y)
{
    page *p = k->p;
    for (node *c = child_first(n); c; c = child_next(n, c)) {
        const box *b = box_of(p, c);
        if (c->type == TEXT ? only_blanks(p, c) || style_of(p, c)->em < 2 : c->type != ELEMENT)
            continue;
        if (c->type == ELEMENT) {
            if (b->display == D_NONE || b->clipped) {
                c->px = c->py = c->pw = c->ph = 0;
                continue;
            }
            if (is_out(b)) {
                queue_add(k, c, x, y);
                continue;
            }
            if (b->display == D_CONTENTS) {
                items_find(k, c, to, around, x, y);
                continue;
            }
        }
        if (to->count == to->room) {
            const int size = to->room ? to->room * 2 : 8;
            item *more = (item *)pool_resize(p->mem, to->all, (size_t)size * sizeof(item));
            if (!more)
                return;
            to->all = more;
            to->room = size;
        }
        item *i = &to->all[to->count++];
        memset(i, 0, sizeof(*i));
        i->n = c;
        i->shrink = 100;
        i->most = WIDE;
        if (c->type != ELEMENT)
            continue;
        for (int s = 0; s < 4; s++) {
            i->margin[s] = length_px(b->margin[s], around, 0);
            i->autos |= (uint8_t)((b->margin[s].px == AUTO) << s);
        }
        i->grow = b->grow;
        i->shrink = b->shrink;
        i->order = b->order;
        for (int j = to->count - 1; j && to->all[j - 1].order > to->all[j].order; j--) {
            const item one = to->all[j];
            to->all[j] = to->all[j - 1];
            to->all[j - 1] = one;
        }
    }
}

/* How it is put across the row */
static int put_across(const page *p, const item *i, int items_put)
{
    const int own = i->n->type == ELEMENT ? box_of(p, i->n)->self : PUT_AUTO;
    const int put = own ? own : items_put;
    return put == PUT_AUTO ? PUT_STRETCH : put;
}

static bool stretches(const page *p, const item *i, int items_put)
{
    return put_across(p, i, items_put) == PUT_STRETCH && !(i->autos & (1 << TOP | 1 << BOTTOM)) &&
           (i->n->type != ELEMENT || (box_of(p, i->n)->height.px == AUTO && !is_replaced(i->n)));
}

/* What is in it goes by its height */
static bool needs_height(const page *p, const item *i)
{
    return i->n->type == ELEMENT && (flex_like(box_of(p, i->n)->display) || i->n->name == N_button);
}

/* The height as it comes, at a width */
static int height_of(work *k, node *n, int w, int high)
{
    page *p = k->p;
    if (n->type == ELEMENT && n->x && n->x->laid == p->layouts && n->x->laid_w == w)
        return n->x->laid_h;
    const uint32_t count = p->count, queued = k->queued, clips = p->clip_count;
    const int h = box_place(k, n, 0, 0, w, -1, high, NULL);
    p->count = count;
    k->queued = queued;
    p->clip_count = clips;
    if (n->type == ELEMENT && extra_of(p, n)) {
        n->x->laid = p->layouts;
        n->x->laid_w = w;
        n->x->laid_h = h;
    }
    return h;
}

/* It has become as high as its row */
static void stretch(page *p, const item *i, int h)
{
    if (i->n->type != ELEMENT || h <= i->n->ph)
        return;
    i->n->ph = h;
    if (i->first < i->last && p->places[i->first].kind == P_BACK && p->places[i->first].n == i->n)
        p->places[i->first].h = h;
}

/* The space before the first one and between them */
static void put_along(int how, int rest, int count, int *before, int *between)
{
    *before = *between = 0;
    if (rest <= 0) {
        if (how == PUT_CENTER || how == PUT_END)
            *before = 0;                /* what does not fit is not to begin outside */
        return;
    }
    switch (how) {
    case PUT_CENTER: *before = rest / 2; break;
    case PUT_END: *before = rest; break;
    case PUT_BETWEEN: *between = count > 1 ? rest / (count - 1) : 0; break;
    case PUT_AROUND: *between = rest / count; *before = *between / 2; break;
    case PUT_EVENLY: *before = *between = rest / (count + 1); break;
    default: break;
    }
}

/* What is left goes to those that grow; what is too much is taken from those
 * that shrink */
static void share_out(item *all, int count, int rest)
{
    for (int turn = 0; turn < count + 1 && rest; turn++) {
        int64_t sum = 0;
        const int whole = rest;
        bool again = false;
        for (int i = 0; i < count; i++)
            if (!all[i].fixed)
                sum += rest > 0 ? all[i].grow : (int64_t)all[i].shrink * all[i].main / 16;
        if (sum <= 0)
            return;
        for (int i = 0; i < count; i++) {
            item *o = &all[i];
            if (o->fixed)
                continue;
            const int64_t own = whole > 0 ? o->grow : (int64_t)o->shrink * o->main / 16;
            const int part = whole > 0 && sum < 100 ? (int)(whole * own / 100) : (int)(whole * own / sum);
            int now = o->main + part;
            if (now > o->most || now < o->least) {
                now = now > o->most ? LARGER(o->most, SMALLER(o->main, o->least)) : SMALLER(o->least, o->main);
                o->fixed = true;
                again = true;
            }
            rest -= now - o->main;
            o->main = now;
        }
        if (!again) {
            if (rest > 0 && sum >= 100)         /* what rounding has left */
                for (int i = count - 1; i >= 0; i--)
                    if (!all[i].fixed && all[i].grow) {
                        all[i].main += rest;
                        break;
                    }
            return;
        }
    }
}

static int flex_column(work *k, node *n, items *of, int x, int y, int w, int high, int least, int *base)
{
    page *p = k->p;
    const box *b = box_of(p, n);
    const int gap = length_px(b->gap_y, LARGER(high, 0), 0);
    int sum = LARGER(0, of->count - 1) * gap, grow = 0, autos = 0;
    const int whole = high >= 0 ? high : least;
    for (int i = 0; i < of->count; i++) {
        item *o = &of->all[i];
        const bool text = o->n->type != ELEMENT;
        const box *c = box_of(p, o->n);
        const int put = put_across(p, o, b->items), free = w - o->margin[LEFT] - o->margin[RIGHT];
        if (text)
            o->cross = LARGER(free, 1);
        else if (put == PUT_STRETCH && !(o->autos & (1 << LEFT | 1 << RIGHT)) && c->width.px == AUTO &&
                 !c->width.pct && !is_replaced(o->n))
            o->cross = limit(c, c->min_w, c->max_w, LARGER(free, 0), w, edge(c, LEFT, w) + edge(c, RIGHT, w));
        else
            o->cross = fit_width(k, o->n, w, LARGER(free, 0), -1);
        o->main = -1;
        grow += o->grow;
        autos += ((o->autos >> TOP) & 1) + ((o->autos >> BOTTOM) & 1);
    }
    /* Where there is a height to share, their own must be known first */
    if (whole > 0 && (grow || autos || (b->justify > PUT_START && b->justify != PUT_STRETCH))) {
        for (int i = 0; i < of->count; i++) {
            item *o = &of->all[i];
            const box *c = box_of(p, o->n);
            const int edges = o->n->type == ELEMENT ? edge(c, TOP, w) + edge(c, BOTTOM, w) : 0,
                      basis = o->n->type == ELEMENT ? asked(c, c->basis, high, edges) : -1,
                      own = height_of(k, o->n, o->cross, high);
            o->main = basis >= 0 && high >= 0 ? LARGER(basis, c->overflow ? edges : own) : own;
            o->least = o->main;
            sum += o->main + o->margin[TOP] + o->margin[BOTTOM];
        }
        const int rest = whole - sum;
        if (rest > 0 && grow) {
            share_out(of->all, of->count, rest);
            autos = 0;
            sum = whole;
        }
    }
    int before = 0, between = 0;
    const int rest = LARGER(0, whole - sum), each = autos && whole > 0 ? rest / autos : 0;
    if (whole > 0 && !each)
        put_along(b->justify, rest, LARGER(of->count, 1), &before, &between);
    int at = y + before;
    const bool back = (b->flex & FLEX_REVERSE) != 0;
    const part all = part_of(k);
    for (int j = 0; j < of->count; j++) {
        part_next(k, all, j, of->count);
        item *o = &of->all[back ? of->count - 1 - j : j];
        const int put = put_across(p, o, b->items), free = w - o->margin[LEFT] - o->margin[RIGHT] - o->cross;
        int left = x + o->margin[LEFT], own;
        if (free > 0)
            left += o->autos & 1 << LEFT ? o->autos & 1 << RIGHT ? free / 2 : free :
                    o->autos & 1 << RIGHT ? 0 : put == PUT_CENTER ? free / 2 : put == PUT_END ? free : 0;
        at += o->margin[TOP] + (o->autos & 1 << TOP ? each : 0);
        const int h = box_place(k, o->n, left, at, o->cross, o->main > o->least ? o->main : -1, high, &own);
        if (base && *base < 0 && own >= 0)
            *base = at + own - y;
        at += LARGER(h, o->main) + o->margin[BOTTOM] + (o->autos & 1 << BOTTOM ? each : 0) + gap + between;
    }
    part_end(k, all);
    return of->count ? at - gap - between - y : 0;
}

/* A row of boxes at x, y; how high it has become */
static int row_place(work *k, item *all, int count, int y, int put, int high, int least, int *base)
{
    page *p = k->p;
    bool two = false;
    int tall = LARGER(high, 0);
    for (int i = 0; i < count; i++)
        two = two || (needs_height(p, &all[i]) && stretches(p, &all[i], put));
    two = two && high < 0 && (count > 1 || least > 0);
    if (two) {
        for (int i = 0; i < count; i++) {
            item *o = &all[i];
            tall = LARGER(tall, height_of(k, o->n, o->main, high) + o->margin[TOP] + o->margin[BOTTOM]);
        }
        tall = LARGER(tall, least);
    }
    const part own = part_of(k);
    for (int i = 0; i < count; i++) {
        item *o = &all[i];
        const bool full = stretches(p, o, put) && (two || high >= 0);
        part_next(k, own, i, count);
        o->first = p->count;
        o->cross = box_place(k, o->n, o->at, y + o->margin[TOP], o->main,
                             full ? LARGER(tall - o->margin[TOP] - o->margin[BOTTOM], 0) : -1, high, &o->base);
        o->last = p->count;
        if (high < 0)
            tall = LARGER(tall, o->cross + o->margin[TOP] + o->margin[BOTTOM]);
    }
    part_end(k, own);
    tall = high < 0 ? LARGER(tall, least) : tall;
    for (int i = 0; i < count; i++) {
        item *o = &all[i];
        const int how = put_across(p, o, put), free = tall - o->cross - o->margin[TOP] - o->margin[BOTTOM];
        if (stretches(p, o, put)) {
            stretch(p, o, tall - o->margin[TOP] - o->margin[BOTTOM]);
        } else if (free > 0) {
            const int down = o->autos & 1 << TOP ? o->autos & 1 << BOTTOM ? free / 2 : free :
                             o->autos & 1 << BOTTOM ? 0 : how == PUT_CENTER ? free / 2 : how == PUT_END ? free : 0;
            shift(k, o->n, o->first, o->last, 0, down);
            o->base += o->base >= 0 ? down : 0;
        }
        if (base && *base < 0 && o->base >= 0)
            *base = o->margin[TOP] + o->base;
    }
    return tall;
}

static int flex_place(work *k, node *n, int x, int y, int w, int high, int least, int *base)
{
    page *p = k->p;
    const box *b = box_of(p, n);
    const int gap = length_px(b->gap_x, w, 0), gap_y = length_px(b->gap_y, LARGER(high, 0), 0);
    items of = { NULL, 0, 0 };
    int at = y;
    if (base)
        *base = -1;
    items_find(k, n, &of, w, x, y);
    if (b->flex & FLEX_COLUMN) {
        const int h = flex_column(k, n, &of, x, y, w, high, least, base);
        pool_put(p->mem, of.all);
        return h;
    }
    for (int i = 0; i < of.count; i++) {
        item *o = &of.all[i];
        int min, max;
        sizes_of(p, o->n, k->depth, &min, &max);
        o->main = max;
        o->least = min;
        if (o->n->type != ELEMENT)
            continue;
        const box *c = box_of(p, o->n);
        const int edges = edge(c, LEFT, w) + edge(c, RIGHT, w), basis = asked(c, c->basis, w, edges),
                  own = asked(c, c->width, w, edges), low = asked(c, c->min_w, w, edges),
                  most = asked(c, c->max_w, w, edges);
        if (basis >= 0)
            o->main = basis;
        else if (is_replaced(o->n))
            o->main = fit_width(k, o->n, w, w, -1);
        else if (own >= 0)
            o->main = own;
        o->least = low >= 0 ? low : overflow_of(p, o->n, c) ? edges : own >= 0 ? SMALLER(min, own) :
                   SMALLER(min, o->main > max ? min : LARGER(min, 0));
        if (most >= 0) {
            o->most = LARGER(most, o->least);
            o->main = SMALLER(o->main, o->most);
            o->least = SMALLER(o->least, o->most);
        }
        o->main = LARGER(o->main, low >= 0 || basis >= 0 ? o->least : o->main);
    }
    if (b->flex & FLEX_REVERSE)
        for (int i = 0; i < of.count / 2; i++) {
            const item one = of.all[i];
            of.all[i] = of.all[of.count - 1 - i];
            of.all[of.count - 1 - i] = one;
        }
    for (int from = 0; from < of.count; ) {
        int end = from, sum = 0, autos = 0;
        while (end < of.count) {
            const item *o = &of.all[end];
            const int own = o->main + o->margin[LEFT] + o->margin[RIGHT] + (end > from ? gap : 0);
            if (b->flex & FLEX_WRAP && end > from && sum + own > w)
                break;
            sum += own;
            autos += (o->autos >> LEFT & 1) + (o->autos >> RIGHT & 1);
            end++;
        }
        share_out(&of.all[from], end - from, w - sum);
        int rest = w - (end - from - 1) * gap, before = 0, between = 0, each = 0;
        for (int i = from; i < end; i++)
            rest -= of.all[i].main + of.all[i].margin[LEFT] + of.all[i].margin[RIGHT];
        if (autos && rest > 0)
            each = rest / autos;
        else
            put_along(b->flex & FLEX_REVERSE && b->justify <= PUT_START ? PUT_END :
                      b->flex & FLEX_REVERSE && b->justify == PUT_END ? PUT_START : b->justify,
                      rest, end - from, &before, &between);
        int left = x + before;
        for (int i = from; i < end; i++) {
            item *o = &of.all[i];
            left += o->margin[LEFT] + (o->autos & 1 << LEFT ? each : 0);
            o->at = left;
            left += o->main + o->margin[RIGHT] + (o->autos & 1 << RIGHT ? each : 0) + gap + between;
        }
        const bool only = !from && end == of.count;
        at += row_place(k, &of.all[from], end - from, at, b->items, only ? high : -1, only ? least : 0, base);
        from = end;
        if (from < of.count)
            at += gap_y;
    }
    pool_put(p->mem, of.all);
    return at - y;
}

/* ------------------------------------------------------------------- grids */

/* The first place for an item from row, col on; `busy` grows by rows */
static bool grid_find(page *p, uint8_t **busy, int *rows, int columns, item *o, int *row, int *col)
{
    for (int y = o->row >= 0 ? o->row : *row; y < 2000; y++) {
        while (y + o->rows > *rows) {
            const int more = *rows * 2 + o->rows + 8;
            uint8_t *bigger = (uint8_t *)pool_resize(p->mem, *busy, (size_t)(more * columns));
            if (!bigger)
                return false;
            memset(bigger + *rows * columns, 0, (size_t)((more - *rows) * columns));
            *busy = bigger;
            *rows = more;
        }
        for (int x = o->col >= 0 ? o->col : y == *row && o->row < 0 ? *col : 0; x + o->cols <= columns; x++) {
            bool free = true;
            for (int i = 0; i < o->rows && free; i++)
                for (int j = 0; j < o->cols && free; j++)
                    free = !(*busy)[(y + i) * columns + x + j];
            if (free || (o->row >= 0 && o->col >= 0)) {
                for (int i = 0; i < o->rows; i++)
                    memset(*busy + (y + i) * columns + x, 1, (size_t)o->cols);
                if (o->row < 0) {
                    *row = y;
                    *col = x + o->cols;
                }
                o->row = y;
                o->col = x;
                return true;
            }
            if (o->col >= 0)
                break;
        }
        if (o->row >= 0)
            break;
    }
    o->row = LARGER(o->row, 0);
    o->col = 0;
    return true;
}

/* What it wants of its column; what can be scrolled takes any width */
static void grid_item_sizes(work *k, node *n, int w, int *min, int *max)
{
    page *p = k->p;
    const box *c = box_of(p, n);
    sizes_of(p, n, k->depth, min, max);
    if (n->type == ELEMENT && c->width.px == AUTO && overflow_of(p, n, c)) {
        const int edges = edge(c, LEFT, w) + edge(c, RIGHT, w);
        *min = SMALLER(*min, LARGER(asked(c, c->min_w, w, edges), edges));
    }
}

static int grid_place(work *k, node *n, int x, int y, int w, int high, int least, int *base)
{
    page *p = k->p;
    const box *b = box_of(p, n);
    const int gap = length_px(b->gap_x, w, 0), gap_y = length_px(b->gap_y, w, 0);
    track *t = (track *)pool_clear(p->mem, MAX_COLUMNS * sizeof(track));
    items of = { NULL, 0, 0 };
    uint8_t *busy = NULL;
    int rows = 0, row = 0, col = 0, last = 0;
    if (base)
        *base = -1;
    items_find(k, n, &of, w, x, y);
    if (!t || !of.count) {
        pool_put(p->mem, of.all);
        pool_put(p->mem, t);
        return 0;
    }
    int columns = grid_tracks(p, n, w, gap, t, MAX_COLUMNS);
    const int named = columns;
    if (b->flex & FLEX_COLUMN)
        columns = LARGER(columns, SMALLER(of.count, MAX_COLUMNS));
    for (int i = 0; i < of.count; i++) {
        item *o = &of.all[i];
        const box *c = box_of(p, o->n);
        o->row = o->col = -1;
        o->rows = o->cols = 1;
        if (o->n->type != ELEMENT)
            continue;
        if (!b->areas || (!grid_area(p, b->areas, c->row, &o->row, &o->rows, &o->col, &o->cols) &&
                          !grid_area(p, b->areas, c->column, &o->row, &o->rows, &o->col, &o->cols))) {
            grid_line(p, c->column, named, &o->col, &o->cols);
            grid_line(p, c->row, 0, &o->row, &o->rows);
        }
        o->cols = SMALLER(o->cols, MAX_COLUMNS);
        o->rows = SMALLER(o->rows, 200);
        o->col = SMALLER(o->col, MAX_COLUMNS - o->cols);
        columns = LARGER(columns, LARGER(o->col, 0) + o->cols);
    }
    columns = LARGER(columns, 1);
    for (int i = named; i < columns; i++)
        t[i].kind = TRACK_AUTO;
    for (int turn = 0; turn < 2; turn++)        /* those with a place of their own come first */
        for (int i = 0; i < of.count; i++) {
            item *o = &of.all[i];
            if ((o->row >= 0 && o->col >= 0) == !turn && !o->fixed) {
                if (!grid_find(p, &busy, &rows, columns, o, &row, &col)) {
                    o->row = LARGER(o->row, 0);         /* no memory: one over the other */
                    o->col = LARGER(o->col, 0);
                }
                o->fixed = true;
                last = LARGER(last, o->row + o->rows);
            }
        }
    pool_put(p->mem, busy);

    /* The columns */
    int rest = w - (columns - 1) * gap, shares = 0, autos = 0;
    for (int i = 0; i < of.count; i++) {
        item *o = &of.all[i];
        const int sides_w = o->margin[LEFT] + o->margin[RIGHT];
        int min, max;
        if (o->cols > 1 || t[o->col].kind == TRACK_FIXED)
            continue;
        grid_item_sizes(k, o->n, w, &min, &max);
        t[o->col].min = LARGER(t[o->col].min, min + sides_w);
        t[o->col].max = LARGER(t[o->col].max, max + sides_w);
    }
    for (int i = 0; i < of.count; i++) {        /* over several: what those lack */
        item *o = &of.all[i];
        const int end = SMALLER(o->col + o->cols, columns);
        int min, max, open = 0;
        for (int c = o->col; c < end && o->cols > 1; c++)
            open = t[c].kind == TRACK_SHARE ? -MAX_COLUMNS : open + (t[c].kind == TRACK_AUTO);
        if (open <= 0)
            continue;
        grid_item_sizes(k, o->n, w, &min, &max);
        min += o->margin[LEFT] + o->margin[RIGHT] - (o->cols - 1) * gap;
        max += o->margin[LEFT] + o->margin[RIGHT] - (o->cols - 1) * gap;
        for (int c = o->col; c < end; c++) {
            min -= t[c].kind == TRACK_FIXED ? t[c].size : t[c].min;
            max -= t[c].kind == TRACK_FIXED ? t[c].size : t[c].max;
        }
        for (int c = o->col; c < end; c++)
            if (t[c].kind == TRACK_AUTO) {
                const int a = LARGER(min, 0) / open, z = LARGER(max, 0) / open;
                t[c].min += a;
                t[c].max += z;
                min -= a;
                max -= z;
                open--;
            }
    }
    for (int i = 0; i < columns; i++) {
        track *o = &t[i];
        if (o->kind == TRACK_FIXED) {
            rest -= o->size;
            continue;
        }
        o->min = LARGER(o->min, o->least);
        o->max = LARGER(o->max, o->min);
        o->size = o->kind == TRACK_SHARE ? 0 : o->min;
        rest -= o->size;
        if (o->kind == TRACK_SHARE)
            shares += o->share;
        else
            autos++;
    }
    for (int i = 0; i < columns && rest > 0; i++)       /* as wide as they like, one after the other */
        if (t[i].kind == TRACK_AUTO) {
            const int more = SMALLER(rest, t[i].max - t[i].size);
            t[i].size += more;
            rest -= more;
        }
    if (shares) {
        /* Those that need more than their share take it from the others */
        for (bool again = true; again; ) {
            again = false;
            for (int i = 0; i < columns; i++) {
                const int part = shares ? (int)((int64_t)LARGER(rest, 0) * t[i].share / shares) : 0;
                const int need = SMALLER(t[i].min, w);
                if (t[i].kind == TRACK_SHARE && !t[i].size && need > part && t[i].least + 1) {
                    t[i].size = need;
                    rest -= need;
                    shares -= t[i].share;
                    again = true;
                    break;
                }
            }
        }
        for (int i = 0; i < columns; i++)
            if (t[i].kind == TRACK_SHARE && !t[i].size && shares) {
                t[i].size = (int)((int64_t)LARGER(rest, 0) * t[i].share / shares);
                rest -= t[i].size;
                shares -= t[i].share;
            }
        rest = 0;
    } else if (rest > 0 && autos && (b->justify == PUT_AUTO || b->justify == PUT_STRETCH)) {
        for (int i = 0; i < columns; i++)
            if (t[i].kind == TRACK_AUTO) {
                const int more = rest / autos--;
                t[i].size += more;
                rest -= more;
            }
    }
    int before, between;
    put_along(b->justify, rest, columns, &before, &between);
    x += before;

    int *tops = (int *)pool_clear(p->mem, (size_t)(last + 1) * sizeof(int));
    int at = y;
    const part all = part_of(k);
    for (int r = 0; tops && r < last; r++) {    /* row by row */
        int count = 0, tall = 0;
        part_next(k, all, r, last);
        tops[r] = at;
        for (int i = 0; i < of.count; i++) {
            item *o = &of.all[i];
            if (o->row != r)
                continue;
            int left = x, width = (o->cols - 1) * (gap + between);
            for (int c = 0; c < SMALLER(o->col + o->cols, columns); c++)
                if (c < o->col)
                    left += t[c].size + gap + between;
                else
                    width += t[c].size;
            const box *c = box_of(p, o->n);
            const int free = LARGER(width - o->margin[LEFT] - o->margin[RIGHT], 0);
            const int put = o->n->type == ELEMENT && c->self_x != PUT_AUTO ? c->self_x : b->items_x;
            o->main = free;
            if (o->n->type == ELEMENT && (c->width.px != AUTO || is_fitted(c) || o->autos & (1 << LEFT | 1 << RIGHT) ||
                                          is_replaced(o->n) || (put != PUT_AUTO && put != PUT_STRETCH)))
                o->main = fit_width(k, o->n, width, free, -1);
            else if (o->n->type == ELEMENT)
                o->main = limit(c, c->min_w, c->max_w, free, width, edge(c, LEFT, width) + edge(c, RIGHT, width));
            o->at = left + o->margin[LEFT];
            if (free > o->main)
                o->at += o->autos & 1 << LEFT ? o->autos & 1 << RIGHT ? (free - o->main) / 2 : free - o->main :
                         o->autos & 1 << RIGHT ? 0 : put == PUT_CENTER ? (free - o->main) / 2 :
                         put == PUT_END ? free - o->main : 0;
            const item one = *o;                /* those of the row next to each other */
            of.all[i] = of.all[count];
            of.all[count] = one;
            count++;
        }
        /* Those over several rows only make the last one longer */
        int single = 0;
        for (int i = 0; i < count; i++)
            if (of.all[i].rows == 1) {
                const item one = of.all[i];
                of.all[i] = of.all[single];
                of.all[single++] = one;
            }
        tall = row_place(k, of.all, single, at, b->items, last == 1 ? high : -1, last == 1 ? least : 0, base);
        const part row = part_of(k);
        for (int i = single; i < count; i++) {
            item *o = &of.all[i];
            part_next(k, row, i - single, count - single);
            o->first = p->count;
            o->cross = box_place(k, o->n, o->at, at + o->margin[TOP], o->main, -1, -1, &o->base) +
                       o->margin[TOP] + o->margin[BOTTOM];
            o->last = p->count;
        }
        for (int i = 0; i < of.count; i++) {
            const item *o = &of.all[i];
            if (o->rows > 1 && o->row + o->rows - 1 == r && o->row <= r && o->cross)
                tall = LARGER(tall, tops[o->row] + o->cross - at);
        }
        at += tall;
        for (int i = 0; i < of.count; i++) {
            const item *o = &of.all[i];
            if (o->rows > 1 && o->row + o->rows - 1 == r && o->cross && stretches(p, o, b->items))
                stretch(p, o, at - tops[o->row] - o->margin[TOP] - o->margin[BOTTOM]);
        }
        /* The rows that have been laid out are not looked for again */
        for (int i = 0; i < of.count; i++)
            if (of.all[i].row == r && of.all[i].rows == 1)
                of.all[i].row = -2;
        if (r + 1 < last)
            at += gap_y;
    }
    part_end(k, all);
    pool_put(p->mem, tops);
    pool_put(p->mem, of.all);
    pool_put(p->mem, t);
    return at - y;
}

/* ------------------------------------------------------------------ tables */

typedef struct column {
    node *open;                 /* a cell that goes on below, and in how many rows; */
    uint8_t rows;               /* these two are a list, not this column's own */
    int min, max, width;
    int fixed;                  /* pixels it asks for, or 0 */
    int percent;                /* 1/100 */
} column;

static bool is_cell(const page *p, const node *n)
{
    const box *b = box_of(p, n);
    return n->type == ELEMENT && b->display != D_NONE && !b->clipped && !is_out(b) && n->name != N_form &&
           b->display != D_COLUMN && b->display != D_CAPTION;
}

/* The rows of a table, one by one, those in its sections, too. A table that
 * has cells without rows is one row itself. */
static node *next_row(const page *p, node *t, node *row)
{
    node *parent = row ? row->parent : t, *n = row ? row->next : t->first;
    if (row == t)
        return NULL;
    for (;;) {
        while (n && !(n->type == ELEMENT && (box_of(p, n)->display == D_ROW || box_of(p, n)->display == D_ROWS)))
            n = n->next;
        if (!n) {
            if (parent == t) {
                if (row)
                    return NULL;
                for (n = t->first; n; n = n->next)
                    if (n->type == ELEMENT && box_of(p, n)->display == D_CELL)
                        return t;
                return NULL;
            }
            n = parent->next;
            parent = t;
        } else if (box_of(p, n)->display == D_ROW) {
            return n;
        } else {
            parent = n;
            n = n->first;
        }
    }
}

static node *next_cell(const page *p, node *row, node *cell)
{
    node *n = cell ? cell->next : row->first;
    while (n && !(is_cell(p, n) && n->x))
        n = n->next;
    return n;
}

static int span_of(const node *n, name what, int most)
{
    const char *t = attribute_get(n, what);
    const int v = t ? atoi(t) : 1;
    return v < 1 ? 1 : SMALLER(v, most);
}

/* Each cell gets its first column; how many there are */
static int table_grid(page *p, node *t)
{
    uint8_t busy[MAX_COLUMNS];          /* rows that a cell above still takes */
    int count = 0;
    memset(busy, 0, sizeof(busy));
    for (node *row = NULL; (row = next_row(p, t, row)) != NULL; ) {
        int col = 0;
        for (node *cell = row->first; cell; cell = cell->next) {
            if (!is_cell(p, cell) || !extra_of(p, cell))
                continue;
            extra *b = cell->x;
            while (col < MAX_COLUMNS - 1 && busy[col])
                col++;
            b->col = (uint8_t)col;
            b->cols = (uint8_t)span_of(cell, N_colspan, MAX_COLUMNS - col);
            b->rows = (uint8_t)span_of(cell, N_rowspan, 255);
            for (int i = 0; i < b->cols; i++)
                busy[col + i] = b->rows;
            col += b->cols;
            count = LARGER(count, col);
            if (col >= MAX_COLUMNS)
                col = MAX_COLUMNS - 1;
        }
        for (int i = 0; i < MAX_COLUMNS; i++)
            if (busy[i])
                busy[i]--;
    }
    return count;
}

/* Between the cells, and around them; less than 0: borders share a place */
static int spacing_of(page *p, node *t, int *outside)
{
    const style *s = style_of(p, t);
    *outside = s->flags & S_COLLAPSE ? 0 : s->spacing;
    if (!(s->flags & S_COLLAPSE))
        return s->spacing;
    node *row = next_row(p, t, NULL), *cell = row ? next_cell(p, row, NULL) : NULL;
    return cell ? -(int)box_of(p, cell)->border[LEFT] : 0;
}

/* What a cell over several columns needs beyond them */
static void spread(column *c, int n, int spacing, int min, int max)
{
    int sum_min = (n - 1) * spacing, sum_max = sum_min, open = 0;
    for (int i = 0; i < n; i++) {
        sum_min += c[i].min;
        sum_max += c[i].max;
        open += !c[i].fixed;
    }
    const bool all = !open;
    if (all)
        open = n;
    int more_min = LARGER(0, min - sum_min), more_max = LARGER(0, max - sum_max);
    for (int i = 0; i < n; i++) {
        if (c[i].fixed && !all)
            continue;
        const int a = more_min / open, b = more_max / open;
        c[i].min += a;
        c[i].max = LARGER(c[i].max + b, c[i].min);
        more_min -= a;
        more_max -= b;
        open--;
    }
}

/* The columns' widths at least and at most */
static void table_measure(page *p, node *t, column *c, int count, int depth, int *min, int *max)
{
    int widest = 1, outside, i = 0;
    const int spacing = spacing_of(p, t, &outside);
    for (node *g = t->first; g; g = next_node(t, g)) {  /* <col width=> */
        const box *b = box_of(p, g);
        if (g->type != ELEMENT || b->display != D_COLUMN || (g->name == N_colgroup && g->first)) {
            if (g->type == ELEMENT && (b->display == D_ROW || b->display == D_ROWS))
                break;
            continue;
        }
        for (int s = span_of(g, N_span, MAX_COLUMNS); s && i < count; s--, i++)
            if (b->width.px != AUTO) {
                c[i].fixed = b->width.pct ? 0 : b->width.px;
                c[i].percent = b->width.pct;
            }
    }
    for (node *row = NULL; (row = next_row(p, t, row)) != NULL; )
        for (node *cell = NULL; (cell = next_cell(p, row, cell)) != NULL; ) {
            const extra *m = cell->x;
            const box *b = box_of(p, cell);
            int a, z;
            sizes_of(p, cell, depth + 1, &a, &z);
            cell->x->min = a;
            cell->x->max = z;
            cell->x->measured = p->measures;
            widest = LARGER(widest, m->cols);
            if (m->cols > 1)
                continue;
            column *at = &c[m->col];
            at->min = LARGER(at->min, a);
            at->max = LARGER(at->max, z);
            if (b->width.px != AUTO && !b->width.pct)
                at->fixed = LARGER(at->fixed, asked(b, b->width, 0, edge(b, LEFT, 0) + edge(b, RIGHT, 0)));
            else if (b->width.pct)
                at->percent = LARGER(at->percent, b->width.pct);
        }
    for (i = 0; i < count; i++)
        if (c[i].fixed)
            c[i].max = LARGER(c[i].min, c[i].fixed);
    for (int span = 2; span <= widest; span++)
        for (node *row = NULL; (row = next_row(p, t, row)) != NULL; )
            for (node *cell = NULL; (cell = next_cell(p, row, cell)) != NULL; )
                if (cell->x->cols == span)
                    spread(&c[cell->x->col], span, spacing, cell->x->min, cell->x->max);
    *min = *max = 2 * outside + (count - 1) * spacing;
    int percent = 0, others = 0, want = 0;
    for (i = 0; i < count; i++) {
        *min += c[i].min;
        *max += c[i].max;
        percent += c[i].percent;
        if (c[i].percent)               /* so wide that this column has room in its part */
            want = LARGER(want, (int)SMALLER((int64_t)c[i].max * 10000 / c[i].percent, WIDEST));
        else
            others += c[i].max;
    }
    if (percent && others)
        want = percent >= 10000 ? WIDEST :
               LARGER(want, (int)SMALLER((int64_t)others * 10000 / (10000 - percent), WIDEST));
    *max = LARGER(*max, want + 2 * outside + (count - 1) * spacing);
}

static void table_sizes(page *p, node *t, int depth, int *min, int *max)
{
    const int count = table_grid(p, t);
    column *c = count ? (column *)pool_clear(p->mem, (size_t)count * sizeof(column)) : NULL;
    *min = *max = 0;
    if (c)
        table_measure(p, t, c, count, depth, min, max);
    pool_put(p->mem, c);
}

/* `rest` pixels for the columns, as far as they want them */
static int give(column *c, int count, int rest, int kind)
{
    int wish = 0;
    for (int i = 0; i < count; i++)
        if ((c[i].percent ? 0 : c[i].fixed ? 1 : 2) == kind)
            wish += c[i].max - c[i].width;
    if (wish <= 0 || rest <= 0)
        return rest;
    int left = SMALLER(rest, wish);
    const int all = left;
    for (int i = 0; i < count; i++)
        if ((c[i].percent ? 0 : c[i].fixed ? 1 : 2) == kind) {
            const int more = (int)((int64_t)(c[i].max - c[i].width) * all / wish);
            c[i].width += more;
            left -= more;
        }
    for (int i = 0; i < count && left; i++)     /* what rounding has left */
        if ((c[i].percent ? 0 : c[i].fixed ? 1 : 2) == kind && c[i].width < c[i].max) {
            c[i].width++;
            left--;
        }
    return rest - all;
}

static void table_widths(column *c, int count, int rest)
{
    const int all = rest;
    bool auto_ones = false;
    for (int i = 0; i < count; i++) {
        c[i].width = c[i].min;
        rest -= c[i].min;
        if (c[i].percent) {
            c[i].fixed = 0;
            c[i].max = LARGER(c[i].min, share(c[i].percent, all));
        }
        auto_ones = auto_ones || (!c[i].percent && !c[i].fixed);
    }
    for (int kind = 0; kind < 3; kind++)
        rest = give(c, count, rest, kind);
    /* Wider than all of them want */
    if (rest > 0) {
        int64_t sum = 0;
        int last = -1, more = 0;
        for (int i = 0; i < count; i++)
            if (!auto_ones || (!c[i].percent && !c[i].fixed)) {
                sum += c[i].max + 1;
                last = i;
            }
        for (int i = 0; i < count; i++)
            if (!auto_ones || (!c[i].percent && !c[i].fixed)) {
                const int m = i == last ? rest - more : (int)((int64_t)rest * (c[i].max + 1) / sum);
                c[i].width += m;
                more += m;
            }
    }
}

/* The cells that end with this row get their height and the place of what is
 * in them */
static void cell_finish(work *k, node *cell, int bottom)
{
    page *p = k->p;
    extra *b = cell->x;
    const int rest = bottom - b->bottom, valign = box_of(p, cell)->valign;
    uint32_t i = b->first_place;
    if (rest <= 0)
        return;
    if (i < b->last_place && p->places[i].kind == P_BACK && p->places[i].n == cell)
        p->places[i++].h = bottom - b->top;
    const int down = valign == V_BOTTOM ? rest : valign == V_MIDDLE ? rest / 2 : 0;
    shift(k, cell, i, b->last_place, 0, down);
    cell->py = b->top;
    cell->ph = bottom - b->top;
}

static int asked_height(const page *p, const node *n)
{
    const box *b = box_of(p, n);
    return b->height.pct ? 0 : LARGER(0, asked(b, b->height, 0, edge(b, TOP, 0) + edge(b, BOTTOM, 0)));
}

static int table_place(work *k, node *t, int x, int y, int w, int least, int *base)
{
    page *p = k->p;
    const int count = table_grid(p, t), top_of_all = y;
    column *c = count ? (column *)pool_clear(p->mem, (size_t)count * sizeof(column)) : NULL;
    int outside, opened = 0, min, max, own;
    if (base)
        *base = -1;
    for (node *n = t->first; n; n = n->next) {
        if (n->type != ELEMENT)
            continue;
        const box *b = box_of(p, n);
        if (is_out(b) && b->display != D_NONE)
            queue_add(k, n, x, y);
        else if (b->display == D_CAPTION)
            y += box_place(k, n, x, y, w, -1, -1, NULL) + 2;
    }
    if (!c)
        return y - top_of_all;
    const int spacing = spacing_of(p, t, &outside), rows_top = y;
    table_measure(p, t, c, count, k->depth, &min, &max);
    table_widths(c, count, w - 2 * outside - (count - 1) * spacing);
    y += outside;
    /* A height that it asks for is shared by the rows that ask for none */
    int rows = 0, done = 0;
    for (node *row = NULL; (row = next_row(p, t, row)) != NULL; )
        rows++;
    const int extra_h = least > 0 && rows == 1 ? least - 2 * outside : 0;
    const part all = part_of(k);
    for (node *row = NULL; (row = next_row(p, t, row)) != NULL; ) {
        const int top = y;
        part_next(k, all, done++, rows);
        int bottom = top + LARGER(row == t ? 0 : asked_height(p, row), extra_h);
        const uint32_t row_place_at = p->count;
        const node *section = row != t && row->parent != t ? row->parent : NULL;
        const bool section_back = section && box_of(p, section)->back != NO_COLOUR;
        const bool back = row != t && (box_of(p, row)->back != NO_COLOUR || section_back ||
                                       box_of(p, row)->border[BOTTOM] || box_of(p, row)->border[TOP]) &&
                          place_add(p, P_BACK, box_of(p, row)->back != NO_COLOUR || !section_back ? row :
                                    (node *)section, x + outside, top, w - 2 * outside, 0) != NULL;
        for (node *cell = NULL; (cell = next_cell(p, row, cell)) != NULL; ) {
            extra *m = cell->x;
            int left = x + outside, width = (m->cols - 1) * spacing;
            for (int i = 0; i < count && i < m->col + m->cols; i++)
                if (i < m->col)
                    left += c[i].width + spacing;
                else
                    width += c[i].width;
            m->top = top;
            m->first_place = p->count;
            const int h = box_place(k, cell, left, top, LARGER(width, 1), -1, -1, &own);
            m = cell->x;
            m->last_place = p->count;
            m->bottom = top + h;
            if (base && *base < 0 && own >= 0)
                *base = top + own - top_of_all;
            const int asks = top + asked_height(p, cell);
            if (m->rows > 1 && opened < count) {
                c[opened].open = cell;
                c[opened++].rows = m->rows;
            } else {
                bottom = LARGER(bottom, LARGER(m->bottom, asks));
            }
        }
        /* Those from above that end here */
        const bool more = next_row(p, t, row) != NULL;
        for (int i = 0; i < opened; i++)
            if (c[i].rows == 1 || !more)
                bottom = LARGER(bottom, LARGER(c[i].open->x->bottom,
                                               c[i].open->x->top + asked_height(p, c[i].open)));
        for (node *cell = NULL; (cell = next_cell(p, row, cell)) != NULL; )
            if (cell->x->rows <= 1)
                cell_finish(k, cell, bottom);
        int kept = 0;
        for (int i = 0; i < opened; i++) {
            if (c[i].rows == 1 || !more) {
                cell_finish(k, c[i].open, bottom);
                continue;
            }
            c[kept].open = c[i].open;
            c[kept++].rows = (uint8_t)(c[i].rows - 1);
        }
        opened = kept;
        if (back)
            p->places[row_place_at].h = bottom - top;
        if (row != t) {
            row->px = x + outside;
            row->py = top;
            row->pw = w - 2 * outside;
            row->ph = bottom - top;
            if (section) {
                node *s = row->parent;
                if (!row->prev || s->py > top || s->py + s->ph < rows_top) {
                    s->px = row->px;
                    s->py = top;
                    s->pw = row->pw;
                }
                s->ph = bottom - s->py;
            }
        }
        y = bottom + (more ? spacing : outside);
    }
    part_end(k, all);
    pool_put(p->mem, c);
    return y - top_of_all;
}

/* ------------------------------------------------------------ any box at all */

/* n with its edges at x, y, w wide; h: as high, or -1: as it comes. high: the
 * height around it, for per cent. How high it has become; base: of its text. */
static void put_dots(page *p, place *at, int right)
{
    const face *c = face_for(p, at->n);
    const int dots = 3 * c->width['.'];
    int w = text_width(c, at->text, at->len);
    while (at->len && at->x + w + dots > right)
        w -= c->width[(uint8_t)at->text[--at->len]];
    while (at->len && at->text[at->len - 1] == ' ')
        w -= c->width[(uint8_t)at->text[--at->len]];
    at->w = w + dots;
    at->extra = 1;
}

/* text-overflow and line-clamp: what of the block's own text is not shown, and
 * "..." where it ends. The height of what remains. */
static int shorten(page *p, node *n, uint32_t from, int y, int right, int h)
{
    const box *b = box_of(p, n);
    int lines = 0, low = y;             /* where the line begins that comes next */
    place *last = NULL;
    for (uint32_t i = from; i < p->count; i = beyond_place(p, i)) {
        place *at = &p->places[i];
        if (at->kind != P_TEXT)
            continue;
        const node *up = at->n->parent;
        while (up && up != n && box_of(p, up)->display == D_INLINE)
            up = up->parent;
        const style *s = style_of(p, at->n);
        const face *c = face_with(s);
        const int half = (line_of(s, c) - c->height) / 2;
        if (at->y - half >= low) {
            if (b->most_lines && lines == b->most_lines) {
                if (last)
                    put_dots(p, last, right);
                return SMALLER(h, low - y);
            }
            lines++;
        }
        low = LARGER(low, at->y + c->height + half);
        if (up == n && b->dots && at->x + at->w > right && at->x < right)
            put_dots(p, at, right);
        last = at;
    }
    return h;
}

/* rows="100,*,20%": how many there are, and how high each one is */
enum { MOST_FRAMES = 16 };
static int frames_share(const char *t, int whole, int to[MOST_FRAMES])
{
    int stars[MOST_FRAMES] = { 0 }, count = 0, used = 0, all = 0;
    while (t && count < MOST_FRAMES) {
        while (blank(*t))
            t++;
        const float v = number_read(t);
        t += until(t, "%*,");
        to[count] = *t == '%' ? (int)((float)whole * v / 100) : *t == '*' ? 0 : (int)v;
        to[count] = LARGER(0, SMALLER(to[count], 4000));
        stars[count] = *t == '*' ? LARGER(1, SMALLER((int)v, 100)) : 0;
        used += to[count];
        all += stars[count++];
        t += until(t, ",");
        if (!*t++)
            break;
    }
    if (!count) {
        to[0] = whole;
        return 1;
    }
    const int rest = whole - used;
    int given = 0;
    for (int i = 0; i < count; i++) {
        if (all && rest > 0)
            to[i] += rest * stars[i] / all;
        else if (used > 0)              /* they do not fit: all of them smaller, or larger */
            to[i] = to[i] * whole / used;
        given += to[i];
    }
    for (int i = count; i-- && given < whole; )
        if (to[i] || !i) {
            to[i] += whole - given;
            break;
        }
    return count;
}

static int box_place(work *k, node *n, int x, int y, int w, int h, int high, int *base);

static void frames_place(work *k, node *n, int x, int y, int w, int h)
{
    int rows[MOST_FRAMES], cols[MOST_FRAMES], i = 0;
    const int down = frames_share(attribute_get(n, N_rows), h, rows),
              across = frames_share(attribute_get(n, N_cols), w, cols);
    int at_x = x;
    for (node *m = n->first; m; m = m->next) {
        if (!is(m, N_frame) && !is(m, N_frameset))
            continue;
        if (i >= down * across) {
            m->px = m->py = m->pw = m->ph = 0;
            continue;
        }
        const int col = i % across, row = i / across;
        box_place(k, m, at_x, y, cols[col], rows[row], rows[row], NULL);
        at_x += cols[col];
        if (++i % across == 0) {
            at_x = x;
            y += rows[row];
        }
    }
}

static int box_place(work *k, node *n, int x, int y, int w, int h, int high, int *base)
{
    page *p = k->p;
    int own = -1, c = 0;
    if (n->type != ELEMENT)
        return flow_place(k, n, x, y, w, high, base);
    const box *b = box_of(p, n);
    const uint32_t first = p->count, queue = k->queued;
    const int l = edge(b, LEFT, w), r = edge(b, RIGHT, w), t = edge(b, TOP, w), d = edge(b, BOTTOM, w);
    const int cx = x + l, cy = y + t, cw = LARGER(w - l - r, 0), overflow = overflow_of(p, n, b);
    int want = h >= 0 ? h : is_image(n) ? -1 : asked(b, b->height, high, t + d);
    const bool shaped = want < 0 && trim_of(p, b)->ratio && !is_replaced(n);      /* aspect-ratio */
    if (shaped)
        want = b->whole ? w * 1000 / trim_of(p, b)->ratio : cw * 1000 / trim_of(p, b)->ratio + t + d;
    const int least = h >= 0 ? 0 : LARGER(0, limit(b, b->min_h, b->max_h, 0, high, t + d) - t - d);
    const bool back = has_back(p, n, b) && place_add(p, P_BACK, n, x, y, w, 0) != NULL;
    const bool table = b->display == D_TABLE || b->display == D_INLINE_TABLE, field = !is_image(n) && is_replaced(n);
    label_of(p, n);
    k->depth++;
    if (k->depth > nest) {
        c = 0;
    } else if (is_image(n)) {
        int iw, own_w, own_h;
        const float ratio = natural(p, n, &own_w, &own_h);
        own_size(p, n, cw, high, &iw, &c);
        if (h >= 0)
            c = LARGER(0, h - t - d);
        else if (ratio > 0 && iw && iw < cw && b->height.px == AUTO)
            c = by_ratio(cw, 1 / ratio);
        if (cw && c)
            place_add(p, P_IMAGE, n, cx, cy, cw, c);
    } else if (field) {
        int fw;
        own_size(p, n, cw, high, &fw, &c);
    } else if (is_frames(n)) {
        c = want >= 0 ? want - t - d : p->view_h;
        frames_place(k, n, cx, cy, cw, c);
    } else if (table) {
        c = table_place(k, n, cx, cy, cw, want >= 0 ? want - t - d : least, &own);
    } else if (b->display == D_FLEX || b->display == D_INLINE_FLEX) {
        c = flex_place(k, n, cx, cy, cw, want >= 0 && overflow != FLOW_SCROLL ? want - t - d : -1,
                       want >= 0 ? want - t - d : least, &own);
    } else if (b->display == D_GRID || b->display == D_INLINE_GRID) {
        c = grid_place(k, n, cx, cy, cw, want >= 0 && overflow != FLOW_SCROLL ? want - t - d : -1,
                       want >= 0 ? want - t - d : least, &own);
    } else {
        c = flow_place(k, n, cx, cy, cw, want >= 0 ? want - t - d : -1, &own);
        if (overflow == FLOW_HIDDEN && (b->dots || b->most_lines))
            c = shorten(p, n, first + back, cy, cx + cw, c);
    }
    k->depth--;
    /* A cell is as high as its row; how high that is at least, table_place() knows */
    int total = shaped && overflow == FLOW_VISIBLE ? LARGER(want, c + t + d) :
                want >= 0 && b->display != D_CELL ? want : c + t + d;
    if (h < 0 && !is_image(n))
        total = limit(b, b->min_h, b->max_h, total, high, t + d);
    if (table || overflow == FLOW_SCROLL)
        total = LARGER(total, c + t + d);
    if (n->name == N_button && total > c + t + d) {     /* what is in it stands in the middle */
        const int down = (total - c - t - d) / 2;
        shift(k, n, first + back, p->count, 0, down);
        own += own >= 0 ? down : 0;
    }
    if (field && total > 0) {
        const int bl = b->border[LEFT], bt = b->border[TOP], fh = total - bt - b->border[BOTTOM];
        const face *f = face_for(p, n);
        if (is_frame(n))
            place_add(p, P_FRAME, n, cx, cy, cw, LARGER(0, total - t - d));
        else
            place_add(p, n->x && n->x->f ? P_FIELD : P_LABEL, n, x + bl, y + bt, w - bl - b->border[RIGHT], fh);
        own = is_frame(n) ? -1 : bt - t + (fh - f->height) / 2 + f->ascent;
        if (n->x && n->x->f && (n->x->f->type == FIELD_CHECK || n->x->f->type == FIELD_RADIO))
            own = total - 2 - t;
    }
    if (back)
        p->places[first].h = total;
    n->px = x;
    n->py = y;
    n->pw = w;
    n->ph = total;
    const RECT in = { x + b->border[LEFT], y + b->border[TOP], x + w - b->border[RIGHT],
                      y + total - b->border[BOTTOM] };
    if (b->position != POS_STATIC || b->move_x.px || b->move_x.pct || b->move_y.px || b->move_y.pct)
        place_absolutes(k, queue, &in, false);
    if (overflow == FLOW_HIDDEN)
        clip_to(p, first + back, &in);
    if (b->clipped)
        for (uint32_t i = first; i < p->count; i++)
            p->places[i].kind = P_GONE;
    if (b->position == POS_RELATIVE || b->move_x.px || b->move_x.pct || b->move_y.px || b->move_y.pct)
        move_away(k, n, first, w, high);
    if (base)
        *base = own < 0 ? -1 : own + t;
    if (h < 0 && n->x) {
        n->x->laid = p->layouts;
        n->x->laid_w = w;
        n->x->laid_h = total;
    }
    return total;
}

static void backs_find(page *p);

/* ---------------------------------------------------------------- the page */

/* Nothing of it can be seen */
bool page_blank(const page *p)
{
    for (uint32_t i = 0; i < p->count; i++)
        if (p->places[i].kind != P_BACK && p->places[i].kind != P_BOX && p->places[i].kind != P_GONE &&
            p->places[i].w > 0 && p->places[i].h > 0)
            return false;
    return true;
}

/* An image, whose place depends on the page, may have another now */
void page_layout(page *p, HDC dc, int width, int height)
{
    work k;
    flow f;
    measuring = dc;
    nest = SMALLER(MAX_NEST, LARGER(20, ((int)host_stack_left() - 16 * 1024) / NEST_STACK));
    if (p->view != width || p->view_h != height || p->fonts != generation) {
        p->view = width;
        p->view_h = height;
        p->fonts = generation;
        p->measures++;
    }
    style_page(p);
    memset(&k, 0, sizeof(k));
    k.p = p;
    k.size = 10000;
    k.styled = p->styled ? STYLE_PART : 0;
    p->styled = false;
    p->layouts++;
    p->count = 0;
    p->clip_count = 0;
    p->found_len = 0;
    graves_clear(p);
    memset(&f, 0, sizeof(f));
    f.k = &k;
    f.p = p;
    f.block = f.now = p->root;
    f.right = LARGER(width, 60);
    f.high = height;
    f.base = f.first_base = -1;
    children(&f, p->root);
    end_line(&f);
    p->height = f.y + f.plus + f.minus;
    pool_put(p->mem, f.floats);
    const RECT all = { 0, 0, f.right, height };
    p->root->pw = f.right;
    place_absolutes(&k, 0, &all, true);
    pool_put(p->mem, k.queue);

    backs_find(p);
    p->width = 0;
    for (uint32_t i = 0; p->count && i < p->count / BAND + 1; i++) {
        p->bands[i].top = WIDE * 1000;
        p->bands[i].bottom = 0;
    }
    for (uint32_t i = 0; i < p->count; i++) {
        place *at = &p->places[i];
        band *b = &p->bands[i / BAND];
        if (at->clip) {
            const RECT *c = &p->clips[at->clip];
            if (at->x >= c->right || at->y >= c->bottom || at->x + at->w <= c->left || at->y + at->h <= c->top)
                at->kind = P_GONE;
        }
        if (at->kind == P_GONE || at->kind == P_BOX || at->w <= 0 || at->h <= 0)
            continue;
        const int right = at->clip ? SMALLER(p->clips[at->clip].right, at->x + at->w) : at->x + at->w,
                  bottom = at->clip ? SMALLER(p->clips[at->clip].bottom, at->y + at->h) : at->y + at->h;
        b->top = SMALLER(b->top, at->y);
        b->bottom = LARGER(b->bottom, bottom);
        p->width = LARGER(p->width, right);
        p->height = LARGER(p->height, bottom);
    }
    p->width = p->width > width ? SMALLER(p->width, 6 * width) : width;
    p->changed = false;
    measuring = 0;
    for (frame *fr = p->frames; fr; fr = fr->next)
        fr->box_w = fr->box_h = 0;
    for (uint32_t i = 0; p->frames && i < p->count; i++)
        if (p->places[i].kind == P_FRAME && is_frame(p->places[i].n)) {
            p->places[i].n->x->frame->box_w = p->places[i].w;
            p->places[i].n->x->frame->box_h = p->places[i].h;
        }
}

/* ------------------------------------------------------- pages in the page */

void frame_view(const frame *f, int *w, int *h)
{
    *w = LARGER(0, f->box_w - (f->right ? BAR : 0));
    *h = LARGER(0, f->box_h - (f->below ? BAR : 0));
}

void page_origin(const page *p, int *x, int *y)
{
    *x = *y = 0;
    for (const frame *f; (f = p->frame) != NULL; p = f->up) {
        if (!f->n)
            return;
        const box *b = box_of(f->up, f->n);
        *x += f->n->px + edge(b, LEFT, f->n->pw) - f->x;
        *y += f->n->py + edge(b, TOP, f->n->pw) - f->y;
    }
}

/* scrolling="no" and overflow: hidden: it has no bars; "yes": always */
static int frame_bars(const frame *f)
{
    const page *p = f->p;
    const char *t = attribute_get(f->n, N_scrolling);
    if ((t && (same_text(t, "no") || same_text(t, "off"))) || box_of(p, p->html)->overflow == FLOW_HIDDEN ||
        box_of(p, p->body)->overflow == FLOW_HIDDEN)
        return -1;
    return t && same_text(t, "yes");
}

bool frame_due(const frame *f)
{
    const page *p = f->p;
    return p && f->n && f->box_w && f->box_h &&
           (p->changed || f->laid_w != f->box_w || f->laid_h != f->box_h || p->fonts != generation ||
            p->paper != style_of(f->up, f->n)->back);
}

void frame_layout(frame *f, HDC dc)
{
    page *const p = f->p;
    int w, h;
    if (!p || !f->n || !f->box_w || !f->box_h)
        return;
    const COLORREF back = style_of(f->up, f->n)->back;
    if (p->paper != back) {
        p->paper = back;
        p->root->flags |= F_RESTYLE;
    }
    f->laid_w = f->box_w;
    f->laid_h = f->box_h;
    for (int turn = 0; turn < 3; turn++) {
        frame_view(f, &w, &h);
        page_layout(p, dc, w, h);
        const int bars = frame_bars(f);
        const bool right = bars >= 0 && (bars || p->height > h || (turn && f->right)),
                   below = bars >= 0 && (p->width > w || (turn && f->below));
        if ((right == f->right && below == f->below) || turn == 2)
            break;
        f->right = right;
        f->below = below;
    }
    f->x = LARGER(0, SMALLER(f->x, p->width - w));
    f->y = LARGER(0, SMALLER(f->y, p->height - h));
}

void frame_bar(const frame *f, bool right, int *length, int *thumb, int *size)
{
    int w, h;
    frame_view(f, &w, &h);
    const int seen = right ? h : w, whole = LARGER(1, right ? f->p->height : f->p->width), at = right ? f->y : f->x;
    *length = seen;
    *size = SMALLER(seen, LARGER(BAR, (int)((int64_t)seen * seen / whole)));
    *thumb = whole > seen ? (int)((int64_t)(seen - *size) * at / (whole - seen)) : 0;
}

void node_rect(page *p, const node *n, RECT *r)
{
    const node *shown = n;
    memset(r, 0, sizeof(*r));
    if (n->type != ELEMENT || !in_document(n))
        return;
    for (; shown->parent; shown = shown->parent)
        if (shown->type == ELEMENT && box_of(p, shown)->display == D_NONE)
            return;
    r->left = n->px;
    r->top = n->py;
    r->right = n->px + LARGER(n->pw, 0);
    r->bottom = n->py + n->ph;
    /* An inline element that has only boxes in it */
    for (const node *c = n->pw < 0 ? next_node(n, n) : NULL; c; ) {
        const box *b = c->type == ELEMENT ? box_of(p, c) : NULL;
        const bool skips = b && (b->display == D_NONE || is_out(b)), counts = b && !skips && c->pw > 0;
        if (counts) {
            const RECT box = { c->px, c->py, c->px + c->pw, c->py + c->ph };
            if (r->right == r->left)
                *r = box;
            else
                UnionRect(r, r, &box);
        }
        c = counts || skips ? next_beyond(n, c) : next_node(n, c);
    }
}

/* ----------------------------------------------------------------- drawing */

/* Without a DC (0) nothing is drawn, but everything goes into this number: what
 * has the same number looks the same. So the window can leave it as it is. */
static uint32_t sum;

static void note(uint32_t v)
{
    sum = (sum ^ v) * 16777619u;
    sum ^= sum >> 15;
}

static void note_at(int x, int y, int w, int h)
{
    note((uint32_t)x << 16 ^ (uint32_t)y);
    note((uint32_t)w << 16 ^ (uint32_t)h);
}

static void note_text(const char *t, uint32_t len)
{
    for (uint32_t i = 0; i < len; i++)
        sum = (sum ^ (uint8_t)t[i]) * 16777619u;
    note(len);
}

static void fill(HDC dc, int x, int y, int w, int h, COLORREF c)
{
    const RECT r = { x, y, x + w, y + h };
    if (w <= 0 || h <= 0)
        return;
    if (!dc) {
        note_at(x, y, w, h);
        note(colours_solid(c));
        return;
    }
    SetBkColor(dc, colours_solid(c));
    ExtTextOut(dc, x, y, ETO_OPAQUE, &r, NULL, 0, NULL);
}

static void frame3d(HDC dc, int x, int y, int w, int h, COLORREF light, COLORREF dark)
{
    fill(dc, x, y, w, 1, light);
    fill(dc, x, y, 1, h, light);
    fill(dc, x, y + h - 1, w, 1, dark);
    fill(dc, x + w - 1, y, 1, h, dark);
}

#define DARK    RGB(128, 128, 128)
#define LIGHT   RGB(192, 192, 192)
#define BLACK   RGB(0, 0, 0)
#define WHITE   RGB(255, 255, 255)

/* What text_out() writes with */
static void pen(HDC dc, const face *f, COLORREF c)
{
    if (!dc) {
        note(c);
        note((uint32_t)f->font ^ (uint32_t)f->apart << 16 ^ generation << 24);
        return;
    }
    SetTextColor(dc, c);
    SelectObject(dc, f->font);
}

static void text_out(HDC dc, const face *f, int x, int y, const char *t, uint32_t len)
{
    if (!dc) {
        note((uint32_t)x << 16 ^ (uint32_t)y);
        note_text(t, len);
        return;
    }
    if (f->apart)
        SetTextCharacterExtra(dc, f->apart);
    TextOut(dc, x, y, t, (int)len);
    if (f->apart)
        SetTextCharacterExtra(dc, 0);
}

/* No longer than the width, and nothing outside of it */
static void put_label(HDC dc, const face *f, const char *t, int x, int y, int w, COLORREF c)
{
    uint32_t n = 0;
    int used = 0;
    while (t[n] && t[n] != '\r' && t[n] != '\n' && used + f->width[(uint8_t)t[n]] <= w)
        used += f->width[(uint8_t)t[n++]];
    pen(dc, f, c);
    text_out(dc, f, x, y, t, n);
}

/* The box around it is drawn already */
static void draw_field(page *p, HDC dc, const place *at, int x, int y)
{
    field *f = at->n->x ? at->n->x->f : NULL;
    const style *s = &p->styles[at->style];
    const face *c = face_with(s);
    const int w = at->w, h = at->h, line = y + (h - c->height) / 2;
    if (!f)
        return;
    switch (f->type) {
    case FIELD_CHECK:
        fill(dc, x, y, w, h, WHITE);
        frame3d(dc, x, y, w, h, BLACK, BLACK);
        for (int i = 0; f->on && i < 7; i++) {
            fill(dc, x + 3 + i, y + 3 + i, 1, 1, BLACK);
            fill(dc, x + 9 - i, y + 3 + i, 1, 1, BLACK);
        }
        break;
    case FIELD_RADIO: {
        static const uint8_t from[13] = { 4, 2, 1, 1, 0, 0, 0, 0, 0, 1, 1, 2, 4 };
        for (int i = 0; i < 13; i++) {
            fill(dc, x + from[i], y + i, 13 - 2 * from[i], 1, BLACK);
            if (i && i < 12) {
                const int in = LARGER(LARGER(from[i - 1], from[i + 1]), from[i] + 1);
                fill(dc, x + in, y + i, 13 - 2 * in, 1, WHITE);
            }
        }
        if (f->on) {
            fill(dc, x + 4, y + 5, 5, 3, BLACK);
            fill(dc, x + 5, y + 4, 3, 5, BLACK);
        }
        break;
    }
    case FIELD_SELECT:
        if (f->rows > 1) {
            int i = 0;
            for (const option *o = field_options(p, f); o && (i + 1) * c->height <= h; o = o->next, i++) {
                if (o->f->on)
                    fill(dc, x, y + 1 + i * c->height, w, c->height, RGB(0, 0, 128));
                put_label(dc, c, o->text, x + 3, y + 1 + i * c->height, w - 6, o->f->on ? WHITE : s->colour);
            }
            break;
        }
        for (const option *o = field_options(p, f); o; o = o->next)
            if (o->f->on) {
                put_label(dc, c, o->text, x + 3, line, w - 22, s->colour);
                break;
            }
        fill(dc, x + w - 17, y, 17, h, LIGHT);
        frame3d(dc, x + w - 17, y, 17, h, WHITE, DARK);
        for (int i = 0; i < 4; i++)
            fill(dc, x + w - 12 + i, y + h / 2 - 2 + i, 7 - 2 * i, 1, BLACK);
        break;
    case FIELD_TEXT:
    case FIELD_PASSWORD:
    case FIELD_AREA: {
        const char *t = field_area(p, f);
        const bool empty = !*t;
        char hint[100];
        if (empty && attribute_get(at->n, N_placeholder)) {
            label_text(attribute_get(at->n, N_placeholder), hint, sizeof(hint));
            t = hint;
        }
        const COLORREF colour = empty ? DARK : s->colour;
        if (f->type == FIELD_PASSWORD && !empty) {
            for (int i = 0; t[i] && i < 24; i++)
                put_label(dc, c, "*", x + 4 + i * c->width['*'], line, w - 6 - i * c->width['*'], colour);
        } else if (f->type != FIELD_AREA) {
            put_label(dc, c, t, x + 4, line, w - 6, colour);
        } else {
            for (int i = 0; *t && (i + 1) * c->height <= h; i++) {
                put_label(dc, c, t, x + 4, y + 1 + i * c->height, w - 6, colour);
                t += until(t, "\n");
                t += *t == '\n';
            }
        }
        break;
    }
    default: {
        const char *t = field_text(f);
        const int wide = text_width(c, t, (uint32_t)strlen(t));
        put_label(dc, c, t, x + LARGER((w - wide) / 2, 1), line, w - 1, field_off(f) ? DARK : s->colour);
        break;
    }
    }
}

/* What there is instead of a frame with another page in it */
static void draw_link(const page *p, HDC dc, const place *at, int x, int y)
{
    char text[200];
    const face *c = face_with(&p->styles[at->style]);
    const uint32_t len = label_text(image_text(at->n), text, sizeof(text));
    const int line = y + (at->h - c->height) / 2;
    if (!len)
        return;
    put_label(dc, c, text, x + 6, line, at->w - 8, p->link);
    fill(dc, x + 6, line + c->ascent + 1, SMALLER(text_width(c, text, len), at->w - 8), 1, p->link);
}

static COLORREF shade(COLORREF c, bool light)
{
    COLORREF to = 0;
    for (int i = 0; i < 24; i += 8) {
        const uint32_t v = c >> i & 255;
        to |= (light ? v + (255 - v) * 3 / 4 : v / 2) << i;
    }
    return to;
}

/* part of 255 of `to`, the rest is `from` */
static COLORREF mixed(COLORREF from, COLORREF to, int part)
{
    COLORREF c = 0;
    for (int i = 0; i < 24; i += 8) {
        const int a = (int)(from >> i & 255), b = (int)(to >> i & 255);
        c |= (COLORREF)(a + ((b - a) * part + (b < a ? -127 : 127)) / 255) << i;
    }
    return c;
}

/* The colour of its text, with its opacity */
static COLORREF ink(const style *s) { return s->seen > 250 ? s->colour : mixed(s->back, s->colour, s->seen); }

/* ---- rounded corners ---- */

typedef struct corners { int x[4], y[4]; bool any; } corners;       /* the radii; from the top left by the clock */

static void corners_of(const trim *t, int w, int h, corners *c)
{
    c->any = false;
    for (int i = 0; i < 4; i++) {
        const int r = t->radius[i];
        c->x[i] = r > 200 ? w * (r - 200) / 100 : SMALLER(r, w / 2);
        c->y[i] = r > 200 ? h * (r - 200) / 100 : SMALLER(r, h / 2);
        if (r <= 200)
            c->x[i] = c->y[i] = SMALLER(c->x[i], c->y[i]);
        if (c->x[i] < 1 || c->y[i] < 1)
            c->x[i] = c->y[i] = 0;
        c->any = c->any || c->x[i];
    }
}

/* How far from the side the shape begins at the height v (of the row's upper
 * edge), in 1/16 of a pixel */
static int inset(const corners *c, int h, int v, bool right)
{
    const int above = right ? 1 : 0, below = right ? 2 : 3;
    const int i = v < c->y[above] ? above : v > h - c->y[below] ? below : -1;
    if (i < 0)
        return 0;
    const float u = (float)(i == above ? c->y[i] - v : v - h + c->y[i]) / (float)c->y[i];
    return (int)((float)c->x[i] * 16 * (1 - (float)sqrt((double)(1 - u * u))) + 0.5f);
}

/* One side of a row: the pixels of the edge, and the first one that is all
 * inside. from, to: 1/16; turn: 1 from the left, -1 from the right. */
static int smooth_edge(HDC dc, int x, int y, int turn, int from, int to, COLORREF c, COLORREF under, bool mix)
{
    const int low = SMALLER(from, to), high = LARGER(from, to);
    int i = low >> 4;
    for (; i * 16 < high; i++) {
        const int part = high - low < 16 ? 255 * (16 - ((low + high) / 2 - i * 16)) / 16 :
                         255 * (i * 16 + 8 - low) / (high - low);
        if (part > (mix ? 12 : 127))
            fill(dc, x + (turn > 0 ? i : -i - 1), y, 1, 1, mix && part < 243 ? mixed(under, c, SMALLER(part, 255)) : c);
    }
    return i;
}

/* The shape in one colour; thick: only its edge, so wide; 0 all of it */
static void round_fill(HDC dc, int x, int y, int w, int h, const corners *c, int thick, COLORREF colour,
                       COLORREF under, bool mix)
{
    const int top = LARGER(LARGER(c->y[0], c->y[1]), thick), low = LARGER(LARGER(c->y[2], c->y[3]), thick);
    corners in = *c;
    if (!dc) {
        note_at(x, y, w, h);
        for (int i = 0; i < 4; i++)
            note((uint32_t)c->x[i] << 16 ^ (uint32_t)c->y[i]);
        note((uint32_t)thick);
        note(colour);
        note(mix ? under : ~under);
        return;
    }
    for (int i = 0; i < 4; i++) {
        in.x[i] = LARGER(0, c->x[i] - thick);
        in.y[i] = LARGER(0, c->y[i] - thick);
        if (!in.x[i] || !in.y[i])
            in.x[i] = in.y[i] = 0;
    }
    for (int row = 0; row < h; row++) {
        if (row == top && row < h - low) {      /* the straight part at once */
            const int n = h - low - row;
            fill(dc, x, y + row, thick ? thick : w, n, colour);
            if (thick)
                fill(dc, x + w - thick, y + row, thick, n, colour);
            row += n - 1;
            continue;
        }
        const int l = smooth_edge(dc, x, y + row, 1, inset(c, h, row, false), inset(c, h, row + 1, false), colour,
                                  under, mix);
        const int r = smooth_edge(dc, x + w, y + row, -1, inset(c, h, row, true), inset(c, h, row + 1, true), colour,
                                  under, mix);
        if (!thick || row < thick || row >= h - thick) {
            fill(dc, x + l, y + row, w - l - r, 1, colour);
            continue;
        }
        const int v = row - thick, il = thick + LARGER(inset(&in, h - 2 * thick, v, false),
                                                       inset(&in, h - 2 * thick, v + 1, false)) / 16,
                  ir = thick + LARGER(inset(&in, h - 2 * thick, v, true), inset(&in, h - 2 * thick, v + 1, true)) / 16;
        if (il + ir >= w) {
            fill(dc, x + l, y + row, w - l - r, 1, colour);
        } else {
            fill(dc, x + l, y + row, LARGER(il, l + 1) - l, 1, colour);
            fill(dc, x + w - LARGER(ir, r + 1), y + row, LARGER(ir, r + 1) - r, 1, colour);
        }
    }
}

/* What is outside of the shape, over a picture */
static void round_cut(HDC dc, int x, int y, int w, int h, const corners *c, COLORREF under)
{
    if (!dc) {
        round_fill(dc, x, y, w, h, c, 0, under, under, false);
        return;
    }
    for (int row = 0; row < h; row++) {
        if (row == LARGER(c->y[0], c->y[1]))
            row = LARGER(row, h - LARGER(c->y[2], c->y[3]));
        if (row >= h)
            break;
        const int l = (inset(c, h, row, false) + inset(c, h, row + 1, false) + 16) / 32,
                  r = (inset(c, h, row, true) + inset(c, h, row + 1, true) + 16) / 32;
        fill(dc, x, y + row, l, 1, under);
        fill(dc, x + w - r, y + row, r, 1, under);
    }
}

/* ---- pictures, or their numbers ---- */

static void paint_veil(HDC dc, uint32_t colour, const RECT *area, const RECT *clip)
{
    if (dc) {
        veil_draw(dc, colour, area, clip);
        return;
    }
    note_at(area->left, area->top, area->right, area->bottom);
    note(colour);
}

static void paint_picture(HDC dc, picture *q, int x, int y, int w, int h, COLORREF colour, COLORREF under)
{
    if (dc) {
        picture_draw(dc, q, x, y, w, h, colour, under);
        return;
    }
    note_at(x, y, w, h);
    note(picture_sum(q));
    note(under);
    if (q->text)
        note(colour);
}

/* ---- pictures behind something ---- */

static backdrop *back_find(page *p, name image)
{
    for (uint32_t i = 0; i < p->back_count; i++)
        if (p->backs[i].image == image)
            return &p->backs[i];
    return NULL;
}

/* The size of the picture in a box of w x h */
static void back_size(const trim *t, const picture *q, int w, int h, int *to_w, int *to_h)
{
    float ratio = q->w && q->h ? (float)q->w / (float)q->h : q->ratio;
    int a = q->w, b = q->h, fit = t->back_fit;
    if (!a && !b) {
        a = w;
        b = h;
        fit = fit == BACK_AUTO && ratio > 0 ? BACK_CONTAIN : fit;
    } else if (!a || !b) {
        a = a ? a : ratio > 0 ? by_ratio(b, ratio) : w;
        b = b ? b : ratio > 0 ? by_ratio(a, 1 / ratio) : h;
    }
    ratio = ratio > 0 ? ratio : (float)a / (float)b;
    if (fit == BACK_COVER || fit == BACK_CONTAIN) {
        const bool wide = (float)h * ratio > (float)w;      /* as high as the box, it is wider */
        a = wide == (fit == BACK_COVER) ? by_ratio(h, ratio) : w;
        b = wide == (fit == BACK_COVER) ? h : by_ratio(w, 1 / ratio);
    } else if (fit == BACK_SIZE) {
        const int x = length_px(t->back_w, w, -1), y = length_px(t->back_h, h, -1);
        a = x >= 0 ? x : y >= 0 ? by_ratio(y, ratio) : a;
        b = y >= 0 ? y : x >= 0 ? by_ratio(x, 1 / ratio) : b;
    }
    *to_w = a;
    *to_h = b;
}

static void draw_back(page *p, HDC dc, const node *n, const trim *t, const RECT *area, const RECT *clip)
{
    const style *s = style_of(p, n);
    const int w = area->right - area->left, h = area->bottom - area->top;
    const char *const text = name_text(p, t->image);
    RECT seen;
    gradient g;
    int tw, th;
    if (!IntersectRect(&seen, area, clip))
        return;
    if (!t->mask && is_gradient(text)) {
        if (!dc) {
            note_at(area->left, area->top, w, h);
            note_text(text, (uint32_t)strlen(text));
        } else if (gradient_read(text, w, h, &g)) {
            gradient_draw(dc, &g, area, &seen);
        }
        return;
    }
    const backdrop *b = back_find(p, t->mask ? t->mask : t->image);
    picture *const q = b ? b->pic : NULL;
    if (!q || q->state != PIC_GOOD || (t->mask && !q->text))
        return;
    back_size(t, q, w, h, &tw, &th);
    if (tw <= 0 || th <= 0)
        return;
    const COLORREF back = n->parent ? style_of(p, n->parent)->back : s->back;
    if (t->mask) {                      /* in the middle, whatever it says */
        const int fit = SMALLER(tw, w);
        th = LARGER(1, (int)((int64_t)th * fit / tw));
        paint_picture(dc, q, area->left + (w - fit) / 2, area->top + (h - th) / 2, fit, th,
                     box_of(p, n)->back | PICTURE_TINT, back);
        return;
    }
    const int x = area->left + length_px(t->back_x, 0, 0) + share(t->back_x.pct, w - tw),
              y = area->top + length_px(t->back_y, 0, 0) + share(t->back_y.pct, h - th);
    if (dc) {
        const int saved = SaveDC(dc);
        IntersectClipRect(dc, area->left, area->top, area->right, area->bottom);
        if (t->repeat)
            picture_tile(dc, q, &seen, x, y, tw, th, t->repeat & 1, t->repeat & 2, s->colour, back);
        else
            picture_draw(dc, q, x, y, tw, th, s->colour, back);
        RestoreDC(dc, saved);
    } else {
        note_at(area->left, area->top, w, h);
        note(t->repeat);
        paint_picture(dc, q, x, y, tw, th, s->colour, back);
    }
    if (t->veil)
        paint_veil(dc, t->veil, area, &seen);
}

static void turned_fill(HDC dc, const RECT *all, int turn, int x, int y, int w, int h, COLORREF c)
{
    const float a = (float)turn * 0.0174532925f, s = (float)sin((double)a), k = (float)cos((double)a);
    const float mx = (float)(all->left + all->right) / 2, my = (float)(all->top + all->bottom) / 2;
    POINT at[4];
    if (w <= 0 || h <= 0)
        return;
    if (!dc) {
        note((uint32_t)turn);
        note_at(all->left, all->top, all->right, all->bottom);
        fill(dc, x, y, w, h, c);
        return;
    }
    for (int i = 0; i < 4; i++) {
        const float dx = (float)(x + (i == 1 || i == 2 ? w : 0)) - mx, dy = (float)(y + (i > 1 ? h : 0)) - my;
        const float to_x = mx + dx * k - dy * s, to_y = my + dx * s + dy * k;
        at[i].x = (int)(to_x + (to_x < 0 ? -0.5f : 0.5f));
        at[i].y = (int)(to_y + (to_y < 0 ? -0.5f : 0.5f));
    }
    const HBRUSH brush = CreateSolidBrush(colours_solid(c));
    const HGDIOBJ pen_was = SelectObject(dc, GetStockObject(NULL_PEN)), brush_was = SelectObject(dc, brush);
    Polygon(dc, at, 4);
    SelectObject(dc, brush_was);
    SelectObject(dc, pen_was);
    DeleteObject(brush);
}

/* Lines and corners that are turned: crosses and arrows are made of them */
static void draw_turned(HDC dc, const box *b, const RECT *r, int turn)
{
    const int w = r->right - r->left, h = r->bottom - r->top;
    if (b->back != NO_COLOUR)
        turned_fill(dc, r, turn, r->left, r->top, w, h, b->back);
    turned_fill(dc, r, turn, r->left, r->top, w, b->border[TOP], b->border_colour[TOP]);
    turned_fill(dc, r, turn, r->left, r->bottom - b->border[BOTTOM], w, b->border[BOTTOM], b->border_colour[BOTTOM]);
    turned_fill(dc, r, turn, r->left, r->top, b->border[LEFT], h, b->border_colour[LEFT]);
    turned_fill(dc, r, turn, r->right - b->border[RIGHT], r->top, b->border[RIGHT], h, b->border_colour[RIGHT]);
}

static void draw_box(page *p, HDC dc, const place *at, int x, int y, const RECT *clip)
{
    if (at->style >= p->box_count)
        return;
    const box *b = &p->boxes[at->style];
    const trim *t = trim_of(p, b);
    const int w = at->w, h = at->h, top = SMALLER((int)b->border[TOP], h),
              low = SMALLER((int)b->border[BOTTOM], h - top);
    const bool raised = b->border_kind >= BORDER_OUT;
    const style *up = at->n->parent ? style_of(p, at->n->parent) : style_of(p, at->n);
    const bool known = !(up->on & ON_PICTURE);  /* the colour behind it is */
    const RECT area = { x, y, x + w, y + h };
    corners round;
    if (t->turn && !t->image && !t->mask && ((w <= 64 && h <= 64) || !at->n->first)) {
        draw_turned(dc, b, &area, t->turn);
        return;
    }
    corners_of(t, w, h, &round);
    COLORREF c[4];
    bool even = b->border[TOP] > 0 && !raised;          /* the border is the same all around */
    for (int i = 0; i < 4; i++) {
        c[i] = raised ? shade(b->border_colour[i], (i == TOP || i == LEFT) == (b->border_kind == BORDER_OUT)) :
               b->border_colour[i];
        even = even && b->border[i] == b->border[TOP] && c[i] == c[TOP];
    }
    const int thick = round.any && even && top + low < h ? top : 0;
    if (b->back != NO_COLOUR && !t->mask) {
        if (t->see) {
            RECT seen;
            if (IntersectRect(&seen, &area, clip))
                paint_veil(dc, (uint32_t)t->see << 24 | b->back, &area, &seen);
        } else if (!round.any) {
            fill(dc, x, y, w, h, b->back);
        } else if (thick) {
            corners in;
            round_fill(dc, x, y, w, h, &round, 0, c[TOP], up->back, known);
            for (int i = 0; i < 4; i++) {
                in.x[i] = LARGER(0, round.x[i] - thick);
                in.y[i] = LARGER(0, round.y[i] - thick);
            }
            round_fill(dc, x + thick, y + thick, w - 2 * thick, h - 2 * thick, &in, 0, b->back, c[TOP], true);
        } else {
            round_fill(dc, x, y, w, h, &round, 0, b->back, up->back, known);
        }
    }
    if (t->image || t->mask) {
        const bool whole = at->n == p->html || at->n == p->body;
        const RECT in = { x + (whole ? 0 : b->border[LEFT]), y + (whole ? 0 : top),
                          x + w - (whole ? 0 : b->border[RIGHT]), y + h - (whole ? 0 : low) };
        draw_back(p, dc, at->n, t, &in, clip);
        if (round.any && known && !t->mask)
            round_cut(dc, x, y, w, h, &round, up->back);
    }
    if (thick) {
        if (b->back == NO_COLOUR || t->see || t->image)
            round_fill(dc, x, y, w, h, &round, thick, c[TOP], up->back, known);
        return;
    }
    fill(dc, x, y, w, top, c[TOP]);
    fill(dc, x, y + h - low, w, low, c[BOTTOM]);
    for (int i = 0; i < b->border[LEFT] && i < w; i++) {        /* they meet at an angle */
        const int a = b->border[LEFT] ? SMALLER(i, top) : 0, d = SMALLER(i, low);
        fill(dc, x + i, y + a, 1, h - a - d, c[LEFT]);
    }
    for (int i = 0; i < b->border[RIGHT] && i < w; i++) {
        const int a = SMALLER(i, top), d = SMALLER(i, low);
        fill(dc, x + w - 1 - i, y + a, 1, h - a - d, c[RIGHT]);
    }
}

static void draw_image(page *p, HDC dc, const place *at, int x, int y)
{
    const image *m = at->n->x ? at->n->x->img : NULL;
    const style *s = &p->styles[at->style];
    const trim *t = trim_of(p, box_of(p, at->n));
    char text[200];
    if (!m)
        return;
    if (m->pic && m->pic->state == PIC_GOOD) {
        int w = at->w, h = at->h, saved = 0;
        corners round;
        if (t->object_fit && at->n->name != N_svg) {
            int own_w, own_h;
            natural(p, at->n, &own_w, &own_h);
            const float ratio = own_w && own_h ? (float)own_w / (float)own_h : m->pic->ratio;
            if (ratio > 0) {
                const bool wide = (float)h * ratio > (float)w;
                w = wide == (t->object_fit == FIT_COVER) ? by_ratio(at->h, ratio) : at->w;
                h = wide == (t->object_fit == FIT_COVER) ? at->h : by_ratio(at->w, 1 / ratio);
                if (dc) {
                    saved = SaveDC(dc);
                    IntersectClipRect(dc, x, y, x + at->w, y + at->h);
                } else {
                    note_at(x, y, at->w, at->h);
                }
            }
        }
        paint_picture(dc, m->pic, x + (at->w - w) * t->object_x / 100, y + (at->h - h) * t->object_y / 100, w, h,
                     s->colour,
                     s->back | (s->on & ON_PICTURE ? 0 : (uint32_t)(255 - s->seen) << 24));
        if (saved)
            RestoreDC(dc, saved);
        corners_of(t, at->w, at->h, &round);
        if (round.any && !(s->on & ON_PICTURE))
            round_cut(dc, x, y, at->w, at->h, &round, at->n->parent ? style_of(p, at->n->parent)->back : s->back);
        return;
    }
    if (at->w < 6 || at->h < 6 || at->n->name == N_svg)
        return;
    frame3d(dc, x, y, at->w, at->h, LIGHT, LIGHT);
    const face *c = face_with(s);
    if (label_text(image_text(at->n), text, sizeof(text)) && at->h >= c->height)
        put_label(dc, c, text, x + 4, y + (at->h > c->height + 8 ? 4 : (at->h - c->height) / 2),
                  at->w - 6, ink(s));
}

/* What the last layout has with a picture behind it */
static void backs_find(page *p)
{
    for (uint32_t i = 0; i < p->back_count; i++)
        p->backs[i].here = false;
    for (uint32_t i = 0; i < p->count; i++) {
        place *at = &p->places[i];
        if (at->kind != P_BACK || at->style >= p->box_count)
            continue;
        const trim *t = trim_of(p, &p->boxes[at->style]);
        const name image = t->mask ? t->mask : t->image;
        if (image && (at->n == p->html || at->n == p->body)) {      /* it is behind all of the page */
            at->x = at->y = 0;
            at->w = LARGER(p->root->pw, p->view);
            at->h = LARGER(p->height, p->view_h);
        }
        if (!image || is_gradient(name_text(p, image)))
            continue;
        backdrop *b = back_find(p, image);
        if (!b) {
            if (p->back_count == p->back_room) {
                const uint32_t room = p->back_room ? p->back_room * 2 : 16;
                backdrop *more = (backdrop *)pool_resize(p->mem, p->backs, room * sizeof(backdrop));
                if (!more)
                    return;
                p->backs = more;
                p->back_room = room;
            }
            b = &p->backs[p->back_count++];
            memset(b, 0, sizeof(*b));
            b->image = image;
            p->pictures_new = true;
        }
        int w = 0, h = 0;
        if (t->back_fit == BACK_COVER || t->back_fit == BACK_CONTAIN) {
            w = at->w;
            h = at->h;
        } else if (t->back_fit == BACK_SIZE) {
            w = length_px(t->back_w, at->w, 0);
            h = length_px(t->back_h, at->h, 0);
        }
        const uint8_t fit = t->back_fit == BACK_COVER ? FIT_COVER :
                            t->back_fit == BACK_CONTAIN ? FIT_CONTAIN : FIT_NONE;
        if (!b->here) {
            b->here = true;
            b->under = at->n->parent && p->boxes[at->style].back == NO_COLOUR ? style_of(p, at->n->parent)->back :
                       p->boxes[at->style].back == NO_COLOUR ? page_back(p) : p->boxes[at->style].back;
            b->fit = fit;
            b->w = w;
            b->h = h;
            b->y = at->y;
        } else {                        /* for several places: the largest of them */
            const bool any = !b->w && !b->h;
            b->fit = b->fit == fit ? fit : FIT_COVER;
            b->w = any || (!w && !h) ? 0 : LARGER(b->w, w);
            b->h = any || (!w && !h) ? 0 : LARGER(b->h, h);
            b->y = SMALLER(b->y, at->y);
        }
    }
}

int page_backs(const page *p) { return (int)p->back_count; }

const char *back_address(const page *p, int i, int *w, int *h, int *fit, COLORREF *under)
{
    const backdrop *b = &p->backs[i];
    *under = b->under;
    *w = b->w;
    *h = b->h;
    *fit = b->fit;
    return b->here ? name_text(p, b->image) : NULL;
}

picture *back_picture(const page *p, int i, int *y)
{
    *y = p->backs[i].y;
    return p->backs[i].here ? p->backs[i].pic : NULL;
}

void back_set(page *p, int i, picture *pic) { p->backs[i].pic = pic; }

static node *link_of(const node *n)
{
    for (; n; n = n->parent)
        if ((is(n, N_a) || is(n, N_area)) ? attribute_get(n, N_href) != NULL :
            (is(n, N_iframe) || is(n, N_frame)) && !is_frame(n) && attribute_get(n, N_src))
            return (node *)n;
    return NULL;
}

/* A field, a button, a link: what the keyboard can go to */
static node *active_node(const place *at)
{
    if (at->kind == P_FIELD || (at->kind == P_IMAGE && at->n->x && at->n->x->f))
        return at->n;
    if (at->kind == P_FRAME)            /* the keyboard goes on in it, winweb.c */
        return is_frame(at->n) && at->n->x->frame->p ? at->n : NULL;
    if (at->kind != P_TEXT && at->kind != P_IMAGE && at->kind != P_LABEL && at->kind != P_BACK)
        return NULL;
    for (const node *n = at->n; n; n = n->parent)
        if (is(n, N_button) || is(n, N_summary))
            return (node *)n;
    return link_of(at->n);
}

static bool is_hidden(const page *p, const place *at)
{
    return at->kind == P_GONE || at->kind == P_BOX || style_of(p, at->n)->flags & S_HIDDEN ||
           (p->scripts_on && style_of(p, at->n)->seen < 12);
}

typedef struct wish { COLORREF colour; uint32_t weight; } wish;

static void wish_add(wish *w, int room, COLORREF c, int size)
{
    const int miss = colours_miss(c);
    int k = 0;
    if (miss < 3 || size <= 0)
        return;
    while (k < room && w[k].weight && w[k].colour != c)
        k++;
    if (k == room)
        return;
    w[k].colour = c;
    w[k].weight += (uint32_t)SMALLER(size, 1000000) / 64 * (uint32_t)miss / 4 + 1;
    w[k].weight = SMALLER(w[k].weight, 0x3FFFFFFFu);
}

enum { ROOM = 96 };             /* for wishes */

static void wishes_of(const page *p, wish *w)
{
    for (uint32_t i = 0; i < p->count; i++) {
        const place *at = &p->places[i];
        if (is_hidden(p, at))
            continue;
        if (at->kind == P_BACK && at->style < p->box_count) {
            const box *b = &p->boxes[at->style];
            if (b->back != NO_COLOUR && !trim_of(p, b)->mask)
                wish_add(w, ROOM, b->back, at->w * SMALLER(at->h, 1000));
            for (int k = 0; k < 4; k++)
                if (b->border[k])
                    wish_add(w, ROOM, b->border_colour[k], b->border[k] * (k == LEFT || k == RIGHT ? at->h : at->w));
        } else if (at->kind == P_TEXT && at->len) {
            wish_add(w, ROOM, ink(&p->styles[at->style]), at->w * at->h / 2);
        } else if (at->kind == P_FRAME && is_frame(at->n) && at->n->x->frame->p) {
            wish_add(w, ROOM, page_back(at->n->x->frame->p), at->w * at->h);
            wishes_of(at->n->x->frame->p, w);
        }
    }
}

int page_colours(const page *p, COLORREF *to, int most)
{
    wish *w = (wish *)calloc(ROOM, sizeof(wish));
    int n = 0;
    if (!w)
        return 0;
    wish_add(w, ROOM, page_back(p), 1000000);
    wishes_of(p, w);
    for (; n < most; n++) {
        wish *best = w;
        for (int k = 1; k < ROOM; k++)
            best = w[k].weight > best->weight ? &w[k] : best;
        if (!best->weight)
            break;
        to[n] = best->colour;
        best->weight = 0;
        best->colour = NO_COLOUR;
    }
    free(w);
    return n;
}

static void draw_text(const page *p, HDC dc, const place *at, int x, int y)
{
    const style *s = &p->styles[at->style];
    const face *c = face_with(s);
    const COLORREF colour = ink(s);
    pen(dc, c, colour);
    text_out(dc, c, x, y, at->text, at->len);
    if (at->extra)
        text_out(dc, c, x + text_width(c, at->text, at->len), y, "...", 3);
    if (s->flags & S_UNDERLINE)
        fill(dc, x, y + c->ascent + 1, at->w, c->height > 24 ? 2 : 1, colour);
    if (s->flags & S_STRIKE)
        fill(dc, x, y + c->ascent * 2 / 3, at->w, 1, colour);
    /* What the user has looked for */
    if (p->found_len && at->text < p->found + p->found_len && at->text + at->len > p->found) {
        const char *from = LARGER(at->text, p->found),
                   *to = SMALLER(at->text + at->len, p->found + p->found_len);
        const int fx = x + text_width(c, at->text, (uint32_t)(from - at->text)),
                  fw = text_width(c, from, (uint32_t)(to - from));
        fill(dc, fx, y, fw, c->height, RGB(0, 0, 128));
        pen(dc, c, WHITE);
        text_out(dc, c, fx, y, from, (uint32_t)(to - from));
    }
}

static void draw_bars(const frame *f, HDC dc, int x, int y)
{
    int w, h, length, thumb, size;
    frame_view(f, &w, &h);
    if (f->right) {
        frame_bar(f, true, &length, &thumb, &size);
        fill(dc, x + w, y, BAR, h, RGB(224, 224, 224));
        fill(dc, x + w, y + thumb, BAR, size, LIGHT);
        frame3d(dc, x + w, y + thumb, BAR, size, WHITE, DARK);
    }
    if (f->below) {
        frame_bar(f, false, &length, &thumb, &size);
        fill(dc, x, y + h, w, BAR, RGB(224, 224, 224));
        fill(dc, x + thumb, y + h, size, BAR, LIGHT);
        frame3d(dc, x + thumb, y + h, size, BAR, WHITE, DARK);
    }
    if (f->right && f->below)
        fill(dc, x + w, y + h, BAR, BAR, LIGHT);
}

static void draw_frame(HDC dc, const place *at, int x, int y, const RECT *clip)
{
    const frame *f = at->n->x ? at->n->x->frame : NULL;
    RECT view = { x, y, x, y }, seen;
    int w, h;
    if (!f || !f->p)
        return;
    frame_view(f, &w, &h);
    view.right += w;
    view.bottom += h;
    draw_bars(f, dc, x, y);
    if (!dc || !IntersectRect(&seen, &view, clip))      /* page_sums() goes into it by itself */
        return;
    const HDC was = measuring;
    const int saved = SaveDC(dc);
    IntersectClipRect(dc, seen.left, seen.top, seen.right, seen.bottom);
    fill(dc, seen.left, seen.top, seen.right - seen.left, seen.bottom - seen.top, page_back(f->p));
    page_draw(f->p, dc, &seen, f->x - x, f->y - y);
    RestoreDC(dc, saved);
    measuring = was;
}

static void draw_place(page *p, HDC dc, const place *at, int x, int y, const RECT *clip)
{
    switch (at->kind) {
    case P_FRAME:
        draw_frame(dc, at, x, y, clip);
        break;
    case P_TEXT:
        draw_text(p, dc, at, x, y);
        break;
    case P_MARKER: {
        char text[16];
        const face *c = face_with(&p->styles[at->style]);
        const int wide = text_width(c, text, marker_text(p, at->n, text, sizeof(text)));
        put_label(dc, c, text, x + at->w - wide, y, wide, ink(&p->styles[at->style]));
        break;
    }
    case P_BACK:
        draw_box(p, dc, at, x, y, clip);
        break;
    case P_LABEL:
        draw_link(p, dc, at, x, y);
        break;
    case P_BULLET: {
        const COLORREF c = ink(&p->styles[at->style]);
        if (at->extra == 2) {
            fill(dc, x, y, 5, 5, c);
            break;
        }
        fill(dc, x + 1, y, 3, 5, c);
        fill(dc, x, y + 1, 5, 3, c);
        if (at->extra)
            fill(dc, x + 1, y + 1, 3, 3, p->styles[at->style].back);
        break;
    }
    case P_IMAGE:
        draw_image(p, dc, at, x, y);
        break;
    case P_FIELD:
        draw_field(p, dc, at, x, y);
        break;
    default:
        break;
    }
    if (p->focus && at->kind != P_FRAME && active_node(at) == p->focus && (at->kind == P_BACK) == is(p->focus, N_button)) {
        const int in = at->kind == P_BACK ? -3 : 1;
        const RECT r = { x - in, y - in, x + at->w + in, y + at->h + in };
        if (dc) {
            SetTextColor(dc, BLACK);
            SetBkColor(dc, WHITE);
            DrawFocusRect(dc, &r);
        } else {
            note_at(r.left, r.top, r.right, r.bottom);
        }
    }
}

/* The next place, from i on, that `in` (of the page) has something of */
static uint32_t next_seen(page *p, uint32_t i, const RECT *in)
{
    for (; i < p->count; i++) {
        const place *at = &p->places[i];
        const band *b = &p->bands[i / BAND];
        if (!(i % BAND) && (b->top >= in->bottom || b->bottom <= in->top - 4)) {
            i += BAND - 1;
            continue;
        }
        if (at->y < in->bottom + 4 && at->y + at->h > in->top - 4 && at->x < in->right + 4 &&
            at->x + at->w > in->left - 4 && !is_hidden(p, at))
            return i;
    }
    return p->count;
}

void page_draw(page *p, HDC dc, const RECT *clip, int from_x, int from_y)
{
    const RECT in = { clip->left + from_x, clip->top + from_y, clip->right + from_x, clip->bottom + from_y };
    const HGDIOBJ old = SelectObject(dc, GetStockObject(ANSI_VAR_FONT));
    measuring = dc;
    SetBkMode(dc, TRANSPARENT);
    for (uint32_t i = 0; (i = next_seen(p, i, &in)) < p->count; i++) {
        const place *at = &p->places[i];
        int saved = 0;
        if (at->clip) {
            const RECT *c = &p->clips[at->clip];
            saved = SaveDC(dc);
            IntersectClipRect(dc, c->left - from_x, c->top - from_y, c->right - from_x, c->bottom - from_y);
        }
        draw_place(p, dc, at, at->x - from_x, at->y - from_y, clip);
        if (saved)
            RestoreDC(dc, saved);
    }
    SelectObject(dc, old);
    measuring = 0;
}

/* What `sum` is now goes into the numbers of all parts that r has something of */
static void sums_add(uint32_t *sums, int across, const RECT *r)
{
    for (int ty = r->top / TILE_H; ty * TILE_H < r->bottom; ty++)
        for (int tx = r->left / TILE_W; tx * TILE_W < r->right; tx++) {
            uint32_t *const to = &sums[ty * across + tx];
            *to = (*to ^ sum) * 16777619u;
            *to = *to ? *to : 1;
        }
}

/* view: what is seen of the page, in the window */
static void sums_of(page *p, const RECT *view, int from_x, int from_y, uint32_t *sums, int across)
{
    const RECT in = { view->left + from_x, view->top + from_y, view->right + from_x, view->bottom + from_y };
    for (uint32_t i = 0; (i = next_seen(p, i, &in)) < p->count; i++) {
        const place *at = &p->places[i];
        const int x = at->x - from_x, y = at->y - from_y;
        RECT r = { x - 4, y - 4, x + at->w + 4, y + at->h + 4 };
        sum = 2166136261u;
        if (at->clip) {
            RECT c = p->clips[at->clip];
            OffsetRect(&c, -from_x, -from_y);
            note_at(c.left, c.top, c.right, c.bottom);
            IntersectRect(&r, &r, &c);
        }
        if (!IntersectRect(&r, &r, view))
            continue;
        note(at->kind);
        draw_place(p, 0, at, x, y, view);
        sums_add(sums, across, &r);
        const frame *f = at->kind == P_FRAME && at->n->x ? at->n->x->frame : NULL;
        if (!f || !f->p)
            continue;
        int w, h;
        frame_view(f, &w, &h);
        RECT inner = { x, y, x + w, y + h };
        if (!IntersectRect(&inner, &inner, &r))
            continue;
        sum = 2166136261u;
        note_at(x, y, w, h);
        note(colours_solid(page_back(f->p)));
        sums_add(sums, across, &inner);
        sums_of(f->p, &inner, f->x - x, f->y - y, sums, across);
    }
}

void page_sums(page *p, HDC dc, int w, int h, int from_x, int from_y, uint32_t *sums)
{
    const RECT view = { 0, 0, w, h };
    const int across = (w + TILE_W - 1) / TILE_W, down = (h + TILE_H - 1) / TILE_H;
    for (int i = 0; i < across * down; i++)
        sums[i] = colours_solid(page_back(p)) + 1;
    measuring = dc;
    sums_of(p, &view, from_x, from_y, sums, across);
    measuring = 0;
}

/* ------------------------------------------------------ the mouse and focus */

static void target_of(const page *p, const place *at, target *t)
{
    memset(t, 0, sizeof(*t));
    t->p = at->n->page;
    t->at = at->n->type == TEXT ? at->n->parent : at->n;
    if (t->at && t->at->type == ELEMENT && !t->at->name)       /* ::before */
        t->at = t->at->parent;
    t->link = link_of(at->n);
    t->image = at->kind == P_IMAGE && at->n->name != N_svg ? at->n : NULL;
    t->field = at->kind == P_FIELD || (t->image && t->image->x && t->image->x->f) ? at->n : NULL;
    for (node *n = t->at; n && !t->field; n = n->parent)
        if (is(n, N_button) && n->x && n->x->f)
            t->field = n;
    t->rect.left = at->x;
    t->rect.top = at->y;
    t->rect.right = at->x + at->w;
    t->rect.bottom = at->y + at->h;
    if (at->clip) {
        const RECT *c = &p->clips[at->clip];
        t->rect.right = SMALLER(t->rect.right, c->right);
        t->rect.bottom = SMALLER(t->rect.bottom, c->bottom);
    }
}

bool page_at(page *p, int x, int y, target *t)
{
    memset(t, 0, sizeof(*t));
    t->p = p;
    for (uint32_t i = p->count; i--; ) {
        const place *at = &p->places[i];
        const RECT *c = at->clip ? &p->clips[at->clip] : NULL;
        if (y < at->y || y >= at->y + at->h || x < at->x || x >= at->x + at->w || is_hidden(p, at) ||
            style_of(p, at->n)->on & ON_NOTHING ||
            (c && (x < c->left || x >= c->right || y < c->top || y >= c->bottom)) || !at->n->parent)
            continue;
        frame *const f = at->kind == P_FRAME && is_frame(at->n) ? at->n->x->frame : NULL;
        if (f && f->p) {
            int w, h;
            frame_view(f, &w, &h);
            if (x - at->x < w && y - at->y < h) {
                page_at(f->p, x - at->x + f->x, y - at->y + f->y, t);
                return true;
            }
            target_of(p, at, t);
            t->bars = f;
            return true;
        }
        target_of(p, at, t);
        return t->at != NULL;
    }
    t->at = p->body;
    return false;
}

bool node_hand(const page *p, const node *n)
{
    return n && n->type == ELEMENT && style_of(p, n)->flags & S_POINTER;
}

/* Where a link or field begins. There can be others between its places: each
 * is gone to once, where it begins. */
static int64_t first_place(page *p, const node *n)
{
    for (uint32_t i = 0; i < p->count; i++)
        if (active_node(&p->places[i]) == n && !is_hidden(p, &p->places[i]))
            return i;
    return -1;
}

bool page_focus(page *p, int dir, int from, target *t)
{
    int64_t i = p->focus ? first_place(p, p->focus) : -1;
    if (i < 0) {                        /* none, or it is no longer there */
        p->focus = NULL;
        i = dir > 0 ? -1 : (int64_t)p->count;
    }
    const node *known = NULL;
    int64_t begins = -1;                /* the first place of `known` */
    for (i += dir; i >= 0 && i < p->count; i += dir) {
        const place *at = &p->places[i];
        node *n = is_hidden(p, at) ? NULL : active_node(at);
        if (!n || n == p->focus || (!p->focus && dir > 0 && at->y < from))
            continue;
        if (n != known) {
            known = n;
            begins = first_place(p, n);
        }
        if (begins != i)
            continue;
        p->focus = n;
        target_of(p, at, t);
        return true;
    }
    return false;
}

bool node_autofocus(const node *n) { return attribute_get(n, N_autofocus) != NULL; }

node *page_focused(const page *p, target *t)
{
    for (uint32_t i = 0; p->focus && i < p->count; i++)
        if (active_node(&p->places[i]) == p->focus) {
            target_of(p, &p->places[i], t);
            return p->focus;
        }
    return NULL;
}

bool node_place(page *p, const node *n, RECT *r)
{
    for (uint32_t i = 0; i < p->count; i++)
        if (p->places[i].n == n && p->places[i].kind != P_GONE && p->places[i].kind != P_BOX) {
            target t;
            target_of(p, &p->places[i], &t);
            *r = t.rect;
            return true;
        }
    return false;
}

const char *page_mark(const page *p, int y, int *below)
{
    for (uint32_t i = 0; i < p->count; i++)
        if (p->places[i].kind == P_TEXT && p->places[i].y >= y) {
            *below = p->places[i].y - y;
            return p->places[i].text;
        }
    return NULL;
}

int page_marked(const page *p, const char *mark)
{
    for (uint32_t i = 0; i < p->count; i++)
        if (p->places[i].kind == P_TEXT && mark >= p->places[i].text &&
            mark < p->places[i].text + p->places[i].len)
            return p->places[i].y;
    return -1;
}

/* ------------------------------------------------------------- finding text */

static bool same_letters(const char *a, const char *b, uint32_t n, bool same_case)
{
    for (uint32_t i = 0; i < n; i++) {
        char x = a[i], y = b[i];
        if (!same_case) {
            AnsiLowerBuff(&x, 1);
            AnsiLowerBuff(&y, 1);
        }
        if (x != y)
            return false;
    }
    return true;
}

bool page_find(page *p, const char *text, bool same_case, bool again, int y, RECT *place_found)
{
    const uint32_t len = (uint32_t)strlen(text);
    const char *after = again && p->found_len ? p->found : NULL;
    p->found_len = 0;
    if (!len)
        return false;
    for (uint32_t i = 0; i < p->count; i++) {
        const place *at = &p->places[i];
        if (at->kind != P_TEXT || is_hidden(p, at) || !at->n->shown || (!after && at->y < y))
            continue;
        const char *t = at->text;
        const char *const end = at->n->shown + at->n->shown_len;
        if (after) {
            if (after < at->text || after >= at->text + at->len)
                continue;
            t = after + 1;
            after = NULL;
            y = 0;
        }
        /* The text may go on in the next line: all of the element's text */
        for (; t < at->text + at->len && t + len <= end; t++)
            if (same_letters(t, text, len, same_case)) {
                target s;
                p->found = t;
                p->found_len = len;
                target_of(p, at, &s);
                *place_found = s.rect;
                return true;
            }
    }
    return false;
}

/* --------------------------------------------------------------- all text */

typedef struct text { char *t; uint32_t used, room; } text;

static bool text_put(text *to, const char *t, uint32_t n)
{
    if (to->used + n + 1 > to->room) {
        const uint32_t room = to->used + n + 4096;
        char *more = (char *)realloc(to->t, room);
        if (!more)
            return false;
        to->t = more;
        to->room = room;
    }
    memcpy(to->t + to->used, t, n);
    to->used += n;
    to->t[to->used] = 0;
    return true;
}

/* In the order of the places: lines as they are on the screen, a new one
 * where the next place is lower */
char *page_text(page *p)
{
    text to = { NULL, 0, 0 };
    int bottom = 0, right = 0;
    text_put(&to, "", 0);
    for (uint32_t i = 0; i < p->count; i++) {
        const place *at = &p->places[i];
        char marker[16];
        if (at->kind == P_FRAME && is_frame(at->n) && at->n->x->frame->p) {
            char *in = page_text(at->n->x->frame->p);
            if (in && *in && text_put(&to, to.used ? "\r\n" : "", to.used ? 2 : 0))
                text_put(&to, in, (uint32_t)strlen(in));
            free(in);
            continue;
        }
        if ((at->kind != P_TEXT && at->kind != P_MARKER) || is_hidden(p, at))
            continue;
        if (to.used && at->y >= bottom - 2)
            text_put(&to, "\r\n", 2);
        else if (to.used && at->x > right + 1)
            text_put(&to, at->x > right + 12 ? "\t" : " ", 1);
        if (at->kind == P_MARKER ? !text_put(&to, marker, marker_text(p, at->n, marker, sizeof(marker))) :
            !text_put(&to, at->text, at->len))
            break;
        bottom = at->y + at->h;
        right = at->x + at->w;
    }
    return to.t;
}
