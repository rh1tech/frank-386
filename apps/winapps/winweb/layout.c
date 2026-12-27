/*
 * layout.c - where the parts of a page go, for WINWEB.EXE; drawing them, and
 * what is under the mouse.
 *
 * A flow is a column that text runs down: the page, or a cell of a table. It
 * is filled line by line; what floats at its sides makes the lines shorter. A
 * table needs to know first how narrow its cells can be and how wide they
 * would like to be: the same flow, only measured, without places. The numbers
 * stay in the tree, else tables in tables would be measured again and again.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include "page.h"

#define MARGIN      8           /* around the page */
#define INDENT      32          /* of lists */
#define MAX_TABLES  10          /* one in another; the cells of others are lines */
#define WIDE        1000000

/* --------------------------------------------------------------- the fonts */

typedef struct face {
    HFONT font;
    int height, ascent;
    int16_t width[256];
} face;

static face *faces[FONTS];
static face plain_face;         /* if there is no memory for another */
static int text_size = FONT_MEDIUM;
static uint32_t generation = 1; /* of the fonts */
static HDC measuring;           /* while a page is laid out or drawn */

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
}

static const face *face_of(int font)
{
    static const uint8_t pixels[3][7] = {
        { 9, 10, 12, 14, 17, 22, 30 }, { 10, 12, 14, 17, 20, 26, 36 }, { 12, 14, 17, 20, 25, 32, 44 }
    };
    if (faces[font])
        return faces[font];
    face *f = (face *)malloc(sizeof(face));
    if (f)
        f->font = CreateFont(-pixels[text_size][font & 7], 0, 0, 0,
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

void page_fonts_free(void)
{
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

/* -------------------------------------------------------------- the places */

static place *place_add(page *p, uint8_t kind, node *n, uint16_t s, int x, int y, int w, int h)
{
    if (p->count == p->places_room) {
        const uint32_t room = p->places_room ? p->places_room * 2 : 256;
        place *more = (place *)realloc(p->places, room * sizeof(place));
        if (!more) {
            p->full = true;
            return NULL;
        }
        p->places = more;
        p->places_room = room;
    }
    place *at = &p->places[p->count++];
    memset(at, 0, sizeof(*at));
    at->kind = kind;
    at->n = n;
    at->style = s;
    at->x = x;
    at->y = y;
    at->w = w;
    at->h = h;
    return at;
}

/* ---------------------------------------------------------------- the flow */

typedef struct flow {
    page *p;
    int left, right;            /* the sides */
    int x, y;                   /* the end of the line so far, its top */
    uint32_t line;              /* its first place */
    int ascent, descent;
    int margin;                 /* above the next line */
    uint8_t align;              /* of the line */
    uint8_t tables;             /* how many are around it */
    bool measure;
    bool top;                   /* nothing is above */
    bool started;               /* the line has something */
    bool space;                 /* a space comes, space_w wide: the line may end there */
    int space_w;
    /* The last such space that the line has: what follows may go on */
    bool can_break;
    uint32_t break_place, break_len;
    int break_x, break_w;
    /* What floats at the sides, and where it ends */
    int left_w, left_end, right_w, right_end;
    node *waiting[4];           /* it floats below this line */
    int waits;
    node *item;                 /* <li>: its mark is still to come */
    uint32_t mark;              /* that of this line, + 1 */
    /* Measured */
    int min, max, unit, floats;
} flow;

static void place_float(flow *f, node *n);
static void table_place(flow *f, node *n);

static int line_left(const flow *f) { return f->left + (f->y < f->left_end ? f->left_w : 0); }
static int line_right(const flow *f) { return f->right - (f->y < f->right_end ? f->right_w : 0); }

static const face *face_for(const page *p, uint16_t s) { return face_of(p->styles[s].font); }

/* How far something reaches above the line it stands on, and below */
static void extent(const page *p, const place *at, int *up, int *down)
{
    const style *s = &p->styles[at->style];
    if (at->kind == P_TEXT) {
        const face *f = face_of(s->font);
        const int shift = s->flags & S_SUP ? f->ascent / 3 : s->flags & S_SUB ? -f->ascent / 4 : 0;
        *up = f->ascent + shift;
        *down = f->height - f->ascent - shift;
    } else if (at->kind == P_FIELD) {
        *down = 6;
        *up = at->h - 6;
    } else {
        const uint8_t align = at->n->u.img->b.align;
        const face *f = face_of(s->font);
        *up = align == ALIGN_TOP ? f->ascent : align == ALIGN_MIDDLE ? at->h / 2 + 2 : at->h;
        *down = at->h - *up;
    }
}

/* The number or the bullet of a list's item */
static void put_mark(flow *f, int base)
{
    page *p = f->p;
    node *n = f->item;
    f->item = NULL;
    if (f->measure || !n)
        return;
    const face *c = face_for(p, n->style);
    place *at;
    if (n->u.marker) {
        const uint32_t len = (uint32_t)strlen(n->u.marker);
        const int w = text_width(c, n->u.marker, len);
        at = place_add(p, P_MARKER, n, n->style, f->left - 6 - w, base - c->ascent, w, c->height);
        if (at) {
            at->text = n->u.marker;
            at->len = len;
        }
    } else {
        int depth = 0;
        for (const node *l = n->parent; l; l = l->parent)
            depth += l->tag == T_LIST;
        at = place_add(p, P_BULLET, n, n->style, f->left - 13, base - c->ascent / 2 - 1, 5, 5);
        if (at)
            at->extra = (uint8_t)(depth > 3 ? 2 : depth ? depth - 1 : 0);
    }
}

static void start_line(flow *f, uint8_t align)
{
    if (!f->top)
        f->y += f->margin;
    f->margin = 0;
    f->top = false;
    f->started = true;
    f->can_break = false;
    f->space = false;
    f->ascent = f->descent = 0;
    f->align = align;
    f->x = line_left(f);
    f->mark = 0;
    if (f->item && !f->measure) {
        put_mark(f, 0);
        f->mark = f->p->count;
    }
    f->line = f->p->count;
}

/* The places from f->line up to `end` are a line */
static void finish_line(flow *f, uint32_t end)
{
    page *p = f->p;
    if (!f->started)
        return;
    f->started = f->space = f->can_break = false;
    if (f->measure) {
        f->max = LARGER(f->max, f->x);
        f->min = LARGER(f->min, f->left + f->unit);
        f->unit = 0;
    } else {
        const int rest = line_right(f) - f->x, base = f->y + f->ascent;
        const int shift = rest <= 0 ? 0 : f->align == ALIGN_CENTER ? rest / 2 :
                          f->align == ALIGN_RIGHT ? rest : 0;
        for (uint32_t i = f->line; i < end; i++) {
            int up, down;
            extent(p, &p->places[i], &up, &down);
            p->places[i].x += shift;
            p->places[i].y = base - up;
        }
        if (f->mark && f->mark <= p->count)
            p->places[f->mark - 1].y += base;
        f->y += f->ascent + f->descent;
        f->line = end;
    }
    for (int i = 0, n = f->waits; i < n; i++) {
        f->waits = 0;
        place_float(f, f->waiting[i]);
    }
}

static void end_line(flow *f) { finish_line(f, f->p->count); }

/* The line is too long with a word that consists of several places: all of it
 * goes to the next line */
static void carry(flow *f)
{
    page *p = f->p;
    uint32_t from = f->break_place + 1;
    const int begins = f->break_x + f->break_w, ended = f->x;
    const uint8_t align = f->align;
    f->can_break = false;
    if (p->places[f->break_place].kind == P_TEXT && p->places[f->break_place].len > f->break_len) {
        const place *b = &p->places[f->break_place];
        const char *t = b->text + f->break_len;
        uint32_t len = b->len - f->break_len;
        while (len && *t == ' ') {
            t++;
            len--;
        }
        if (!place_add(p, P_TEXT, b->n, b->style, begins, 0, b->x + b->w - begins, b->h))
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
    finish_line(f, from);
    start_line(f, align);
    f->line = from;
    const int shift = f->x - begins;
    for (uint32_t i = from; i < p->count; i++) {
        int up, down;
        extent(p, &p->places[i], &up, &down);
        p->places[i].x += shift;
        f->ascent = LARGER(f->ascent, up);
        f->descent = LARGER(f->descent, down);
    }
    f->x = ended + shift;
}

/* Room for something w wide in the line, or in the next one: its x */
static int room(flow *f, uint16_t s, int w)
{
    const style *st = &f->p->styles[s];
    if (f->started && f->space) {
        f->space = false;
        if (st->flags & S_NOWRAP) {
            f->x += f->space_w;
            f->unit += f->space_w;
        } else {
            f->min = LARGER(f->min, f->left + f->unit);
            f->unit = 0;
            if (f->x + f->space_w + w > line_right(f)) {
                end_line(f);
            } else {
                f->can_break = !f->measure && f->p->count > f->line;
                f->break_place = f->p->count - 1;
                f->break_len = f->can_break ? f->p->places[f->p->count - 1].len : 0;
                f->break_x = f->x;
                f->break_w = f->space_w;
                f->x += f->space_w;
            }
        }
    } else if (f->started && f->can_break && f->x + w > line_right(f)) {
        carry(f);
    }
    if (!f->started) {
        start_line(f, st->align);
        /* Nothing fits beside what floats there: below it */
        while (!f->measure && f->x + w > line_right(f) && (f->left_w || f->right_w) &&
               (f->y < f->left_end || f->y < f->right_end)) {
            const int a = f->y < f->left_end ? f->left_end : WIDE,
                      b = f->y < f->right_end ? f->right_end : WIDE;
            f->y = SMALLER(a, b);
            f->x = line_left(f);
        }
    }
    const int x = f->x;
    f->x += w;
    f->unit += w;
    return x;
}

static void reaches(flow *f, int up, int down)
{
    f->ascent = LARGER(f->ascent, up);
    f->descent = LARGER(f->descent, down);
}

static void put_word(flow *f, node *n, const face *c, const char *t, uint32_t len, int w)
{
    page *p = f->p;
    const bool spaced = f->started && f->space;
    const int gap = f->space_w, x = room(f, n->style, w);
    if (f->measure)
        return;
    place *last = p->count > f->line ? &p->places[p->count - 1] : NULL;
    if (last && last->kind == P_TEXT && last->n == n && last->x + last->w + (spaced ? gap : 0) == x &&
        t - (last->text + last->len) == (spaced ? 1 : 0)) {
        last->len = (uint32_t)(t + len - last->text);
        last->w = x + w - last->x;
        return;
    }
    place *at = place_add(p, P_TEXT, n, n->style, x, 0, w, c->height);
    if (!at)
        return;
    int up, down;
    at->text = t;
    at->len = len;
    extent(p, at, &up, &down);
    reaches(f, up, down);
}

static void put_text(flow *f, node *n)
{
    const face *c = face_for(f->p, n->style);
    const uint8_t flags = f->p->styles[n->style].flags;
    const char *t = n->u.text, *const end = t + n->len;
    if (flags & S_PRE) {
        while (t < end) {
            const char *e = t;
            while (e < end && *e != '\n')
                e++;
            f->space = false;
            f->can_break = false;
            if (e > t)
                put_word(f, n, c, t, (uint32_t)(e - t), text_width(c, t, (uint32_t)(e - t)));
            if (e < end) {
                if (!f->started) {
                    start_line(f, f->p->styles[n->style].align);
                    reaches(f, c->ascent, c->height - c->ascent);
                }
                end_line(f);
                e++;
            }
            t = e;
        }
        return;
    }
    while (t < end) {
        if (*t == ' ') {
            if (f->started) {
                f->space = true;
                f->space_w = c->width[' '];
            }
            t++;
            continue;
        }
        const char *e = t;
        int w = 0;
        while (e < end && *e != ' ')
            w += c->width[(uint8_t)*e++];
        if (!f->measure && w > f->right - f->left && !(flags & S_NOWRAP)) {
            /* Longer than any line: in pieces */
            if (f->space)
                end_line(f);
            while (t < e) {
                const char *m = t;
                const int free = (f->started ? line_right(f) - f->x : line_right(f) - line_left(f));
                for (w = 0; m < e && (w + c->width[(uint8_t)*m] <= free || (m == t && !f->started)); )
                    w += c->width[(uint8_t)*m++];
                f->can_break = false;
                if (m > t)
                    put_word(f, n, c, t, (uint32_t)(m - t), w);
                if (m < e)
                    end_line(f);
                t = m;
            }
            continue;
        }
        put_word(f, n, c, t, (uint32_t)(e - t), w);
        t = e;
    }
}

/* ------------------------------------------------------ pictures and fields */

static void image_box(const page *p, const node *n, int available, int *w, int *h)
{
    const image *m = n->u.img;
    const box *b = &m->b;
    const picture *pic = m->pic && m->pic->state == PIC_GOOD ? m->pic : NULL;
    *w = b->width > 0 ? b->width : b->width < 0 ? LARGER(1, available * -b->width / 100) : 0;
    *h = b->height > 0 ? b->height : 0;
    if (pic && !*w && !*h) {
        *w = pic->w;
        *h = pic->h;
    } else if (pic && !*h) {
        *h = LARGER(1, (int)((int64_t)*w * pic->h / pic->w));
    } else if (pic && !*w) {
        *w = LARGER(1, (int)((int64_t)*h * pic->w / pic->h));
    }
    if (!*w || !*h) {
        const face *c = face_for(p, n->style);
        const int text = m->alt && *m->alt ? text_width(c, m->alt, (uint32_t)strlen(m->alt)) + 8 : 0;
        *w = *w ? *w : text ? text : m->pic && m->pic->state == PIC_BAD ? 0 : 20;
        *h = *h ? *h : *w ? c->height + 4 : 0;
        *w = SMALLER(*w, available);
    } else if (*w > available && available > 0) {
        *h = LARGER(1, (int)((int64_t)*h * available / *w));
        *w = available;
    }
}

static int available_width(const flow *f)
{
    return f->measure ? f->p->view - 2 * MARGIN : f->right - f->left;
}

/* A line may end on both sides of these */
static int room_for_box(flow *f, uint16_t s, int w)
{
    if (f->started && !f->space) {
        f->space = true;
        f->space_w = 0;
    }
    const int x = room(f, s, w);
    f->space = true;
    f->space_w = 0;
    return x;
}

static void put_image(flow *f, node *n)
{
    const box *b = &n->u.img->b;
    int w, h;
    if (b->align == ALIGN_LEFT || b->align == ALIGN_RIGHT) {
        if (f->started && f->waits < 4)
            f->waiting[f->waits++] = n;
        else
            place_float(f, n);
        return;
    }
    image_box(f->p, n, available_width(f), &w, &h);
    if (!w)
        return;
    const int x = room_for_box(f, n->style, w + 2 * b->hspace);
    place *at = f->measure ? NULL : place_add(f->p, P_IMAGE, n, n->style, x + b->hspace, 0, w, h);
    if (at) {
        int up, down;
        extent(f->p, at, &up, &down);
        reaches(f, up + b->vspace, down + b->vspace);
    }
}

static void clear_floats(flow *f)
{
    f->y = LARGER(f->y, LARGER(f->left_end, f->right_end));
    f->left_w = f->right_w = 0;
}

/* At a side, below what is above; the lines beside it are shorter */
static void place_float(flow *f, node *n)
{
    page *p = f->p;
    int w, h;
    if (n->tag == T_TABLE) {
        table_place(f, n);
        return;
    }
    const box *b = &n->u.img->b;
    image_box(p, n, available_width(f), &w, &h);
    if (!w)
        return;
    const int space = w + LARGER(2 * b->hspace, 6);
    if (f->measure) {
        f->min = LARGER(f->min, f->left + w);
        f->floats += space;
        return;
    }
    if (f->y >= f->left_end)
        f->left_w = 0;
    if (f->y >= f->right_end)
        f->right_w = 0;
    if (line_right(f) - line_left(f) < w)
        clear_floats(f);
    const int y = f->y + (f->top ? 0 : f->margin);
    if (b->align == ALIGN_LEFT) {
        place_add(p, P_IMAGE, n, n->style, line_left(f) + b->hspace, y + b->vspace, w, h);
        f->left_w += space;
        f->left_end = LARGER(f->left_end, y + h + 2 * b->vspace + 2);
    } else {
        place_add(p, P_IMAGE, n, n->style, line_right(f) - w - b->hspace, y + b->vspace, w, h);
        f->right_w += space;
        f->right_end = LARGER(f->right_end, y + h + 2 * b->vspace + 2);
    }
    f->line = p->count;
}

static void field_size(const page *p, const node *n, int *w, int *h)
{
    const field *f = n->u.f;
    const face *c = face_for(p, n->style);
    int widest = 0;
    *h = c->height + 6;
    switch (f->type) {
    case FIELD_CHECK:
    case FIELD_RADIO:
        *w = *h = 13;
        break;
    case FIELD_SELECT:
        for (const option *o = f->options; o; o = o->next)
            widest = LARGER(widest, text_width(c, o->text, (uint32_t)strlen(o->text)));
        *w = SMALLER(LARGER(widest, 16) + 26, 420);
        if (f->rows > 1)
            *h = f->rows * c->height + 4;
        break;
    case FIELD_AREA:
        *w = f->cols * c->width['n'] + 24;
        *h = f->rows * c->height + 6;
        break;
    case FIELD_TEXT:
    case FIELD_PASSWORD:
        *w = f->cols * c->width['n'] + 8;
        break;
    default:
        *w = text_width(c, f->label, (uint32_t)strlen(f->label)) + 20;
        break;
    }
}

static void put_field(flow *f, node *n)
{
    int w, h;
    if (!n->u.f)
        return;
    field_size(f->p, n, &w, &h);
    if (w > available_width(f))
        w = LARGER(available_width(f), 24);
    const int x = room_for_box(f, n->style, w + 2);
    place *at = f->measure ? NULL : place_add(f->p, P_FIELD, n, n->style, x + 1, 0, w, h);
    if (at)
        reaches(f, h - 5, 7);
}

/* ------------------------------------------------------------- the elements */

static void gap(flow *f, int size)
{
    end_line(f);
    f->margin = LARGER(f->margin, size);
}

/* The space above and below */
static int margin_of(const flow *f, const node *n)
{
    const int em = face_for(f->p, n->style)->height;
    switch (n->tag) {
    case T_P: case T_PRE: case T_BLOCKQUOTE: case T_DL:
        return em * 3 / 4;
    case T_H1: case T_H2: case T_H3:
        return em * 2 / 3;
    case T_H4: case T_H5: case T_H6:
        return em;
    case T_LIST: case T_ORDERED:
        for (const node *l = n->parent; l; l = l->parent)
            if (l->tag == T_LIST || l->tag == T_ORDERED)
                return 0;
        return em * 3 / 4;
    default:
        return 0;
    }
}

static void indent(flow *f, const node *n, int sign)
{
    if (n->tag == T_LIST || n->tag == T_ORDERED || n->tag == T_DD || n->tag == T_BLOCKQUOTE)
        f->left += sign * INDENT;
    if (n->tag == T_BLOCKQUOTE)
        f->right -= sign * INDENT;
}

static bool is_block(const node *n)
{
    switch (n->tag) {
    case T_BLOCK: case T_BLOCKQUOTE: case T_CENTER: case T_DD: case T_DL: case T_DT: case T_LI:
    case T_LIST: case T_ORDERED: case T_P: case T_PRE: case T_H1: case T_H2: case T_H3: case T_H4:
    case T_H5: case T_H6: case T_ROW: case T_CELL: case T_HEAD_CELL: case T_CAPTION: case T_TABLE:
        return true;
    default:
        return false;
    }
}

static bool has_back(const node *n)
{
    return (n->tag == T_BLOCK || n->tag == T_P || (n->tag >= T_H1 && n->tag <= T_H6)) && n->u.b;
}

static void put_rule(flow *f, node *n)
{
    const box *b = n->u.b;
    gap(f, 6);
    f->y += f->margin;
    f->margin = 6;
    f->top = false;
    if (f->measure)
        return;
    const int left = line_left(f), all = line_right(f) - left;
    int w = b->width > 0 ? SMALLER(b->width, all) : b->width < 0 ? all * -b->width / 100 : all, x = left;
    if (w < 1)
        return;
    if (b->align == ALIGN_RIGHT)
        x += all - w;
    else if (b->align != ALIGN_LEFT)
        x += (all - w) / 2;
    place *at = place_add(f->p, P_RULE, n, n->style, x, f->y, w, b->height);
    if (at) {
        at->extra = b->border;
        at->len = b->back;
    }
    f->y += b->height;
    f->line = f->p->count;
}

/* False: what is in it is not looked at */
static bool enter(flow *f, node *n)
{
    const page *p = f->p;
    if (!f->measure)
        n->y = f->y;
    switch (n->tag) {
    case T_TEXT:
        put_text(f, n);
        return false;
    case T_IMG:
        if (n->u.img)
            put_image(f, n);
        return false;
    case T_INPUT:
    case T_BUTTON:
        put_field(f, n);
        return false;
    case T_HR:
        put_rule(f, n);
        return false;
    case T_BR:
        if (!f->started) {
            const face *c = face_for(p, n->style);
            start_line(f, ALIGN_LEFT);
            reaches(f, c->ascent, c->height - c->ascent);
        }
        end_line(f);
        if (n->len)
            clear_floats(f);
        return false;
    case T_TABLE:
        if (f->tables >= MAX_TABLES)
            break;
        if (f->started && (n->u.b->align == ALIGN_LEFT || n->u.b->align == ALIGN_RIGHT) &&
            f->waits < 4)
            f->waiting[f->waits++] = n;
        else
            table_place(f, n);
        return false;
    default:
        break;
    }
    if (!is_block(n))
        return true;
    gap(f, margin_of(f, n));
    if (has_back(n) && !f->measure) {
        if (!f->top)
            f->y += f->margin;
        f->margin = 0;
        n->u.b->first = f->p->count;
        place *at = place_add(f->p, P_BACK, n, n->style, line_left(f), f->y,
                              line_right(f) - line_left(f), 0);
        if (at)
            at->len = n->u.b->back;
        f->line = f->p->count;
    }
    indent(f, n, 1);
    if (n->tag == T_LI)
        f->item = n;
    return true;
}

static void leave(flow *f, node *n)
{
    if (!is_block(n))
        return;
    if (n->tag == T_LI && f->item == n && !f->measure) {
        const face *c = face_for(f->p, n->style);       /* an empty one */
        end_line(f);
        start_line(f, ALIGN_LEFT);
        reaches(f, c->ascent, c->height - c->ascent);
    }
    end_line(f);
    indent(f, n, -1);
    if (has_back(n) && !f->measure && n->u.b->first < f->p->count &&
        f->p->places[n->u.b->first].n == n)
        f->p->places[n->u.b->first].h = f->y - f->p->places[n->u.b->first].y;
    f->margin = LARGER(f->margin, margin_of(f, n));
}

/* All that is in `top`. Not recursive, but for tables: the stack is small. */
static void walk(flow *f, node *top)
{
    node *n = top->first;
    while (n) {
        if (enter(f, n)) {
            if (n->first) {
                n = n->first;
                continue;
            }
            leave(f, n);
        }
        while (!n->next) {
            n = n->parent;
            if (!n || n == top)
                return;
            leave(f, n);
        }
        n = n->next;
    }
}

static void flow_end(flow *f)
{
    end_line(f);
    if (f->item)
        put_mark(f, f->y);
    if (!f->measure)
        f->y = LARGER(f->y, LARGER(f->left_end, f->right_end));
    f->max += f->floats;
}

/* ------------------------------------------------------------------ tables */

typedef struct column {
    node *open;                 /* a cell that goes on below, and in how many rows; */
    uint8_t rows;               /* these two are a list, not this column's own */
    int min, max, width;
    int fixed;                  /* pixels it asks for, or 0 */
    int percent;
} column;

/* The rows of a table, one by one, those in its sections, too */
static node *next_row(node *t, node *row)
{
    node *parent = row ? row->parent : t, *n = row ? row->next : t->first;
    for (;;) {
        while (n && n->tag != T_ROW && n->tag != T_SECTION)
            n = n->next;
        if (!n) {
            if (parent == t)
                return NULL;
            n = parent->next;
            parent = t;
        } else if (n->tag == T_ROW) {
            return n;
        } else {
            parent = n;
            n = n->first;
        }
    }
}

static node *next_cell(node *row, node *cell)
{
    node *n = cell ? cell->next : row->first;
    while (n && !(is_cell(n) && n->u.b))
        n = n->next;
    return n;
}

/* Each cell gets its first column; how many there are */
static int table_grid(node *t)
{
    uint8_t busy[MAX_COLUMNS];          /* rows that a cell above still takes */
    int count = 0;
    memset(busy, 0, sizeof(busy));
    for (node *row = NULL; (row = next_row(t, row)) != NULL; ) {
        int col = 0;
        for (node *cell = NULL; (cell = next_cell(row, cell)) != NULL; ) {
            box *b = cell->u.b;
            while (col < MAX_COLUMNS - 1 && busy[col])
                col++;
            b->col = (uint8_t)col;
            if (b->cols > MAX_COLUMNS - col)
                b->cols = (uint8_t)(MAX_COLUMNS - col);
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

static void cell_measure(page *p, node *cell, int edge, int tables)
{
    box *b = cell->u.b;
    if (b->measured == p->measures)
        return;
    flow f;
    memset(&f, 0, sizeof(f));
    f.p = p;
    f.right = WIDE;
    f.top = f.measure = true;
    f.tables = (uint8_t)tables;
    walk(&f, cell);
    flow_end(&f);
    b->min = f.min + 2 * edge;
    b->max = LARGER(f.max, f.min) + 2 * edge;
    b->measured = p->measures;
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

/* The columns' widths at least and at most; those of the table are kept */
static void table_measure(page *p, node *t, column *c, int count, int tables)
{
    box *const b = t->u.b;
    const int edge = b->padding + (b->border ? 1 : 0);
    int widest = 1;
    for (node *row = NULL; (row = next_row(t, row)) != NULL; )
        for (node *cell = NULL; (cell = next_cell(row, cell)) != NULL; ) {
            const box *m = cell->u.b;
            cell_measure(p, cell, edge, tables);
            widest = LARGER(widest, m->cols);
            if (m->cols > 1)
                continue;
            column *at = &c[m->col];
            at->min = LARGER(at->min, m->min);
            at->max = LARGER(at->max, m->max);
            if (m->width > 0)
                at->fixed = LARGER(at->fixed, m->width + 2 * edge);
            else
                at->percent = LARGER(at->percent, -m->width);
        }
    for (int i = 0; i < count; i++)
        if (c[i].fixed)
            c[i].max = LARGER(c[i].min, c[i].fixed);
    for (int span = 2; span <= widest; span++)
        for (node *row = NULL; (row = next_row(t, row)) != NULL; )
            for (node *cell = NULL; (cell = next_cell(row, cell)) != NULL; ) {
                const box *m = cell->u.b;
                if (m->cols == span)
                    spread(&c[m->col], span, b->spacing, m->min,
                           m->width > 0 ? LARGER(m->min, m->width + 2 * edge) : m->max);
            }
    b->min = b->max = 2 * b->border + (count + 1) * b->spacing;
    for (int i = 0; i < count; i++) {
        b->min += c[i].min;
        b->max += c[i].max;
    }
    if (b->width > 0) {
        b->min = LARGER(b->min, b->width);
        b->max = b->min;
    }
    b->measured = p->measures;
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

static void table_widths(const box *b, column *c, int count, int width)
{
    int rest = width - 2 * b->border - (count + 1) * b->spacing;
    const int all = rest;
    bool auto_ones = false;
    for (int i = 0; i < count; i++) {
        c[i].width = c[i].min;
        rest -= c[i].min;
        if (c[i].percent) {
            c[i].fixed = 0;
            c[i].max = LARGER(c[i].min, all * c[i].percent / 100);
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
static void cell_finish(page *p, node *cell, int bottom)
{
    box *b = cell->u.b;
    const int rest = bottom - b->bottom;
    uint32_t i = b->first;
    for (; i < b->last && (p->places[i].kind == P_BACK || p->places[i].kind == P_FRAME) &&
           p->places[i].n == cell; i++)
        p->places[i].h = bottom - b->top;
    const int shift = b->valign == ALIGN_TOP ? 0 : b->valign == ALIGN_BOTTOM ? rest : rest / 2;
    if (shift > 0)
        for (; i < b->last; i++)
            p->places[i].y += shift;
}

static void table_rows(page *p, node *t, column *c, int count, int x, int *y, int tables)
{
    const box *b = t->u.b;
    const int edge = b->padding + (b->border ? 1 : 0);
    int opened = 0;
    *y += b->border + b->spacing;
    for (node *row = NULL; (row = next_row(t, row)) != NULL; ) {
        const int top = *y;
        int bottom = top + (row->u.b && row->u.b->height > 0 ? row->u.b->height : 0);
        row->y = top;
        for (node *cell = NULL; (cell = next_cell(row, cell)) != NULL; ) {
            box *m = cell->u.b;
            int left = x + b->border + b->spacing, width = (m->cols - 1) * b->spacing;
            for (int i = 0; i < count && i < m->col + m->cols; i++)
                if (i < m->col)
                    left += c[i].width + b->spacing;
                else
                    width += c[i].width;
            m->top = top;
            m->first = p->count;
            if (m->back != NO_COLOUR) {
                place *at = place_add(p, P_BACK, cell, cell->style, left, top, width, 0);
                if (at)
                    at->len = m->back;
            }
            if (b->border) {
                place *at = place_add(p, P_FRAME, cell, cell->style, left, top, width, 0);
                if (at)
                    at->extra = 1;
            }
            flow f;
            memset(&f, 0, sizeof(f));
            f.p = p;
            f.left = left + edge;
            f.right = LARGER(left + width - edge, f.left + 1);
            f.y = top + edge;
            f.top = true;
            f.tables = (uint8_t)tables;
            f.line = p->count;
            cell->y = top;
            walk(&f, cell);
            flow_end(&f);
            m->last = p->count;
            m->bottom = f.y + edge;
            const int needs = LARGER(m->bottom, m->height > 0 ? top + m->height : 0);
            if (m->rows > 1 && opened < count) {
                c[opened].open = cell;
                c[opened++].rows = m->rows;
            } else {
                bottom = LARGER(bottom, needs);
            }
        }
        /* Those from above that end here */
        const bool more = next_row(t, row) != NULL;
        for (int i = 0; i < opened; i++)
            if (c[i].rows == 1 || !more) {
                const box *m = c[i].open->u.b;
                bottom = LARGER(bottom, LARGER(m->bottom, m->height > 0 ? m->top + m->height : 0));
            }
        for (node *cell = NULL; (cell = next_cell(row, cell)) != NULL; )
            if (cell->u.b->rows <= 1)
                cell_finish(p, cell, bottom);
        int kept = 0;
        for (int i = 0; i < opened; i++) {
            if (c[i].rows == 1 || !more) {
                cell_finish(p, c[i].open, bottom);
                continue;
            }
            c[kept].open = c[i].open;
            c[kept++].rows = (uint8_t)(c[i].rows - 1);
        }
        opened = kept;
        *y = bottom + b->spacing;
    }
    *y += b->border;
}

static void table_place(flow *f, node *t)
{
    page *p = f->p;
    box *b = t->u.b;
    const bool floats = b->align == ALIGN_LEFT || b->align == ALIGN_RIGHT;
    const int tables = f->tables + 1;
    if (f->measure && b->measured == p->measures) {
        end_line(f);
        f->min = LARGER(f->min, f->left + b->min);
        f->max = LARGER(f->max, f->left + b->max);
        return;
    }
    const int count = table_grid(t);
    column *c = count ? (column *)calloc((size_t)count, sizeof(column)) : NULL;
    if (!floats)
        end_line(f);
    if (!c) {
        p->full = p->full || count;
        return;
    }
    table_measure(p, t, c, count, tables);
    if (f->measure) {
        f->min = LARGER(f->min, f->left + b->min);
        f->max = LARGER(f->max, f->left + b->max);
        f->margin = 0;
        f->top = false;
        free(c);
        return;
    }
    if (!f->top)
        f->y += f->margin;
    f->margin = 0;
    f->top = false;
    if (f->item)
        put_mark(f, f->y + face_for(p, t->style)->ascent);
    if (line_right(f) - line_left(f) < b->min)
        clear_floats(f);
    const int left = line_left(f), all = line_right(f) - left;
    bool percent = false;
    for (int i = 0; i < count; i++)
        percent = percent || c[i].percent;
    int width = b->width > 0 ? b->width : b->width < 0 ? all * -b->width / 100 :
                percent && !floats ? all : SMALLER(all, b->max);
    width = LARGER(width, b->min);
    table_widths(b, c, count, width);
    const uint8_t align = b->align ? b->align : t->parent ? p->styles[t->parent->style].align : 0;
    int x = left;
    if (width < all)
        x += align == ALIGN_CENTER || align == ALIGN_MIDDLE ? (all - width) / 2 :
             align == ALIGN_RIGHT ? all - width : 0;
    int y = f->y;
    for (node *n = t->first; n; n = n->next)
        if (n->tag == T_CAPTION) {
            flow g;
            memset(&g, 0, sizeof(g));
            g.p = p;
            g.left = x;
            g.right = x + width;
            g.y = y;
            g.top = true;
            g.tables = (uint8_t)tables;
            g.line = p->count;
            walk(&g, n);
            flow_end(&g);
            y = g.y + 2;
        }
    const uint32_t first = p->count;
    const int top = y;
    if (b->back != NO_COLOUR) {
        place *at = place_add(p, P_BACK, t, t->style, x, top, width, 0);
        if (at)
            at->len = b->back;
    }
    if (b->border) {
        place *at = place_add(p, P_FRAME, t, t->style, x, top, width, 0);
        if (at)
            at->len = b->border;
    }
    table_rows(p, t, c, count, x, &y, tables);
    for (uint32_t i = first; i < p->count && p->places[i].n == t; i++)
        p->places[i].h = y - top;
    free(c);
    f->line = p->count;
    if (floats) {
        if (b->align == ALIGN_LEFT) {
            f->left_w += width + 6;
            f->left_end = y;
        } else {
            f->right_w += width + 6;
            f->right_end = y;
        }
    } else {
        f->y = y;
    }
}

/* ---------------------------------------------------------------- the page */

void page_layout(page *p, HDC dc, int width)
{
    flow f;
    measuring = dc;
    if (p->view != width || p->fonts != generation) {
        p->view = width;
        p->fonts = generation;
        p->measures++;
    }
    p->count = 0;
    memset(&f, 0, sizeof(f));
    f.p = p;
    f.left = MARGIN;
    f.right = LARGER(width - MARGIN, MARGIN + 50);
    f.y = MARGIN;
    f.top = true;
    p->root->y = 0;
    walk(&f, p->root);
    flow_end(&f);
    p->height = f.y + MARGIN;
    p->width = 0;
    const uint32_t bands = p->count / BAND + 1;
    band *more = (band *)realloc(p->bands, bands * sizeof(band));
    if (more)
        p->bands = more;
    else
        p->count = 0;
    for (uint32_t i = 0; more && i < bands; i++) {
        more[i].top = WIDE * 1000;
        more[i].bottom = 0;
    }
    for (uint32_t i = 0; i < p->count; i++) {
        const place *at = &p->places[i];
        band *b = &p->bands[i / BAND];
        b->top = SMALLER(b->top, at->y);
        b->bottom = LARGER(b->bottom, at->y + at->h);
        p->width = LARGER(p->width, at->x + at->w);
        p->height = LARGER(p->height, at->y + at->h + MARGIN);
    }
    p->width = p->width > width - MARGIN ? p->width + MARGIN : width;
    p->changed = false;
    measuring = 0;
}

/* ----------------------------------------------------------------- drawing */

static void fill(HDC dc, int x, int y, int w, int h, COLORREF c)
{
    const RECT r = { x, y, x + w, y + h };
    if (w <= 0 || h <= 0)
        return;
    SetBkColor(dc, c);
    ExtTextOut(dc, x, y, ETO_OPAQUE, &r, NULL, 0, NULL);
}

static void frame(HDC dc, int x, int y, int w, int h, COLORREF light, COLORREF dark)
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

/* No longer than the width, and nothing outside of it */
static void put_label(HDC dc, const face *f, const char *t, int x, int y, int w, COLORREF c)
{
    uint32_t n = 0;
    int used = 0;
    while (t[n] && t[n] != '\r' && t[n] != '\n' && used + f->width[(uint8_t)t[n]] <= w)
        used += f->width[(uint8_t)t[n++]];
    SetTextColor(dc, c);
    SelectObject(dc, f->font);
    TextOut(dc, x, y, t, (int)n);
}

static void draw_field(const page *p, HDC dc, const place *at, int x, int y)
{
    const field *f = at->n->u.f;
    const face *c = face_for(p, at->style);
    const int w = at->w, h = at->h;
    switch (f->type) {
    case FIELD_CHECK:
        fill(dc, x, y, w, h, WHITE);
        frame(dc, x, y, w, h, BLACK, BLACK);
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
    case FIELD_SELECT: {
        fill(dc, x, y, w, h, WHITE);
        frame(dc, x, y, w, h, DARK, DARK);
        if (f->rows > 1) {
            int i = 0;
            for (const option *o = f->options; o && i < f->rows; o = o->next, i++) {
                if (o->chosen)
                    fill(dc, x + 1, y + 2 + i * c->height, w - 2, c->height, RGB(0, 0, 128));
                put_label(dc, c, o->text, x + 4, y + 2 + i * c->height, w - 8, o->chosen ? WHITE : BLACK);
            }
            break;
        }
        for (const option *o = f->options; o; o = o->next)
            if (o->chosen) {
                put_label(dc, c, o->text, x + 4, y + 3, w - 24, BLACK);
                break;
            }
        fill(dc, x + w - 18, y + 1, 17, h - 2, LIGHT);
        frame(dc, x + w - 18, y + 1, 17, h - 2, WHITE, DARK);
        for (int i = 0; i < 4; i++)
            fill(dc, x + w - 13 + i, y + h / 2 - 2 + i, 7 - 2 * i, 1, BLACK);
        break;
    }
    case FIELD_TEXT:
    case FIELD_PASSWORD:
    case FIELD_AREA: {
        const char *t = field_text(f);
        fill(dc, x, y, w, h, WHITE);
        frame(dc, x, y, w, h, DARK, DARK);
        if (f->type == FIELD_PASSWORD) {
            for (int i = 0; t[i] && i < 24; i++)
                put_label(dc, c, "*", x + 4 + i * c->width['*'], y + 3, w - 8 - i * c->width['*'], BLACK);
        } else if (f->type == FIELD_TEXT) {
            put_label(dc, c, t, x + 4, y + 3, w - 8, BLACK);
        } else {
            for (int i = 0; *t && i < f->rows; i++) {
                put_label(dc, c, t, x + 4, y + 3 + i * c->height, w - 8, BLACK);
                t += until(t, "\n");
                t += *t == '\n';
            }
        }
        break;
    }
    default:
        fill(dc, x, y, w, h, LIGHT);
        frame(dc, x, y, w, h, BLACK, BLACK);
        frame(dc, x + 1, y + 1, w - 2, h - 2, WHITE, DARK);
        put_label(dc, c, f->label, x + 10, y + 3, w - 12, f->type == FIELD_OTHER ? DARK : BLACK);
        break;
    }
}

static void draw_image(const page *p, HDC dc, const place *at, int x, int y)
{
    const image *m = at->n->u.img;
    const style *s = &p->styles[at->style];
    if (m->pic && m->pic->state == PIC_GOOD) {
        picture_draw(dc, m->pic, x, y, at->w, at->h);
        for (int i = 0; i < m->b.border && i < 4; i++)
            frame(dc, x - i - 1, y - i - 1, at->w + 2 * i + 2, at->h + 2 * i + 2, s->colour, s->colour);
        return;
    }
    if (at->w < 6 || at->h < 6)
        return;
    frame(dc, x, y, at->w, at->h, LIGHT, LIGHT);
    const face *c = face_of(s->font);
    if (m->alt && at->h >= c->height)
        put_label(dc, c, m->alt, x + 4, y + (at->h > c->height + 8 ? 4 : (at->h - c->height) / 2),
                  at->w - 6, s->colour);
}

static const node *link_of(const node *n)
{
    for (; n && !is_cell(n); n = n->parent)
        if (n->tag == T_A && n->u.href)
            return n;
    return NULL;
}

/* A link, or a field, if it is one */
static node *active_node(const place *at)
{
    if (at->kind == P_FIELD || (at->kind == P_IMAGE && at->n->u.img->f))
        return at->n->tag == T_IMG || at->n->u.f->type != FIELD_OTHER ? at->n : NULL;
    return at->kind == P_TEXT || at->kind == P_IMAGE ? (node *)link_of(at->n) : NULL;
}

static void draw_text(const page *p, HDC dc, const place *at, int x, int y)
{
    const style *s = &p->styles[at->style];
    const face *c = face_of(s->font);
    SetTextColor(dc, s->colour);
    SelectObject(dc, c->font);
    TextOut(dc, x, y, at->text, (int)at->len);
    if (s->flags & S_UNDERLINE)
        fill(dc, x, y + c->ascent + 1, at->w, c->height > 24 ? 2 : 1, s->colour);
    if (s->flags & S_STRIKE)
        fill(dc, x, y + c->ascent * 2 / 3, at->w, 1, s->colour);
    /* What the user has looked for */
    if (p->found_len && at->text < p->found + p->found_len && at->text + at->len > p->found) {
        const char *from = LARGER(at->text, p->found),
                   *to = SMALLER(at->text + at->len, p->found + p->found_len);
        const int fx = x + text_width(c, at->text, (uint32_t)(from - at->text)),
                  fw = text_width(c, from, (uint32_t)(to - from));
        fill(dc, fx, y, fw, c->height, RGB(0, 0, 128));
        SetTextColor(dc, WHITE);
        SelectObject(dc, c->font);
        TextOut(dc, fx, y, from, (int)(to - from));
    }
}

void page_draw(page *p, HDC dc, const RECT *clip, int from_x, int from_y)
{
    const int top = clip->top + from_y, bottom = clip->bottom + from_y,
              left = clip->left + from_x, right = clip->right + from_x;
    const HGDIOBJ old = SelectObject(dc, GetStockObject(ANSI_VAR_FONT));
    measuring = dc;
    SetBkMode(dc, TRANSPARENT);
    for (uint32_t i = 0; i < p->count; i++) {
        const place *at = &p->places[i];
        if (!(i % BAND) && (p->bands[i / BAND].top >= bottom || p->bands[i / BAND].bottom <= top - 4)) {
            i += BAND - 1;
            continue;
        }
        if (at->y >= bottom + 4 || at->y + at->h <= top - 4 || at->x >= right + 4 ||
            at->x + at->w <= left - 4)
            continue;
        const int x = at->x - from_x, y = at->y - from_y;
        switch (at->kind) {
        case P_TEXT:
            draw_text(p, dc, at, x, y);
            break;
        case P_MARKER:
            put_label(dc, face_for(p, at->style), at->text, x, y, at->w, p->styles[at->style].colour);
            break;
        case P_BACK:
            fill(dc, x, y, at->w, at->h, at->len);
            break;
        case P_FRAME:
            if (at->extra)
                frame(dc, x, y, at->w, at->h, DARK, LIGHT);
            else
                for (uint32_t k = 0; k < at->len && k < 10; k++)
                    frame(dc, x + (int)k, y + (int)k, at->w - 2 * (int)k, at->h - 2 * (int)k, LIGHT, DARK);
            break;
        case P_RULE:
            if (at->extra && at->len != NO_COLOUR)
                fill(dc, x, y, at->w, at->h, at->len);
            else if (at->h > 1)
                frame(dc, x, y, at->w, at->h, DARK, LIGHT);
            else
                fill(dc, x, y, at->w, 1, DARK);
            break;
        case P_BULLET: {
            const COLORREF c = p->styles[at->style].colour;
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
        if (p->focus && active_node(at) == p->focus) {
            const RECT r = { x - 1, y - 1, x + at->w + 1, y + at->h + 1 };
            SetTextColor(dc, BLACK);
            SetBkColor(dc, WHITE);
            DrawFocusRect(dc, &r);
        }
    }
    SelectObject(dc, old);
    measuring = 0;
}

/* ------------------------------------------------------ the mouse and focus */

static void target_of(const place *at, target *t)
{
    memset(t, 0, sizeof(*t));
    t->link = (node *)link_of(at->n);
    t->image = at->kind == P_IMAGE ? at->n : NULL;
    t->field = at->kind == P_FIELD || (t->image && t->image->u.img->f) ? at->n : NULL;
    t->rect.left = at->x;
    t->rect.top = at->y;
    t->rect.right = at->x + at->w;
    t->rect.bottom = at->y + at->h;
}

bool page_at(page *p, int x, int y, target *t)
{
    memset(t, 0, sizeof(*t));
    for (uint32_t i = p->count; i--; ) {
        const place *at = &p->places[i];
        if (y < at->y || y >= at->y + at->h || x < at->x || x >= at->x + at->w ||
            (at->kind != P_TEXT && at->kind != P_IMAGE && at->kind != P_FIELD))
            continue;
        target_of(at, t);
        return t->link || t->field || t->image;
    }
    return false;
}

bool page_focus(page *p, int dir, int from, target *t)
{
    int64_t i = dir > 0 ? 0 : (int64_t)p->count - 1;
    if (p->focus) {
        while (i >= 0 && i < p->count && active_node(&p->places[i]) != p->focus)
            i += dir;
        if (i < 0 || i >= p->count) {   /* it is no longer there */
            p->focus = NULL;
            i = dir > 0 ? 0 : (int64_t)p->count - 1;
        }
    }
    for (; i >= 0 && i < p->count; i += dir) {
        const place *at = &p->places[i];
        node *n = active_node(at);
        if (!n || n == p->focus || (!p->focus && dir > 0 && at->y < from))
            continue;
        if (dir < 0)                    /* the first place of it */
            while (i > 0 && active_node(&p->places[i - 1]) == n)
                at = &p->places[--i];
        p->focus = n;
        target_of(at, t);
        return true;
    }
    return false;
}

node *page_focused(const page *p, target *t)
{
    for (uint32_t i = 0; p->focus && i < p->count; i++)
        if (active_node(&p->places[i]) == p->focus) {
            target_of(&p->places[i], t);
            return p->focus;
        }
    return NULL;
}

bool image_place(page *p, const node *image, RECT *r)
{
    for (uint32_t i = 0; i < p->count; i++)
        if (p->places[i].kind == P_IMAGE && p->places[i].n == image) {
            target t;
            target_of(&p->places[i], &t);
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

void page_focus_on(page *p, node *n) { p->focus = n; }

int page_anchor(page *p, const char *name)
{
    for (const anchor *a = p->anchors; a; a = a->next)
        if (a->name && !strcmp(a->name, name))
            return a->n->y;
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
        if (at->kind != P_TEXT || (!after && at->y < y))
            continue;
        const char *t = at->text;
        const char *const end = at->n->u.text + at->n->len;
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
                target_of(at, &s);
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
        if (at->kind != P_TEXT && at->kind != P_MARKER)
            continue;
        if (to.used && at->y >= bottom - 2)
            text_put(&to, "\r\n", 2);
        else if (to.used && at->x > right + 1)
            text_put(&to, at->x > right + 12 ? "\t" : " ", 1);
        if (!text_put(&to, at->text, at->len))
            break;
        bottom = at->y + at->h;
        right = at->x + at->w;
    }
    return to.t;
}
