/*
 * svg.c - drawings (SVG) for WINWEB.EXE: from their text to pixels, with
 * smooth edges.
 *
 * There are shapes, paths, strokes, gradients, groups, <use>, symbols and the
 * simple rules of a <style>; there are no letters, filters, masks, patterns
 * and animations. What clips is left out: it is mostly the drawing's own frame.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "winweb.h"
#include "page.h"

#define SUB         4           /* lines to look at in a row of pixels */
#define DEEP        32          /* elements in each other */
#define FAR_OFF     8000.0f     /* pixels, more is cut off */
#define MOST_POINTS 200000
#define STOPS       64          /* the colours of a gradient, from one end to the other */

typedef struct span { const char *t; uint32_t n; } span;
typedef struct attr { span name, value; } attr;
typedef struct matrix { float a, b, c, d, e, f; } matrix;

enum { PAINT_NONE, PAINT_COLOUR, PAINT_CURRENT, PAINT_OTHER };
typedef struct paint {
    uint8_t kind;
    uint32_t colour;            /* 0xTTBBGGRR */
    span id;                    /* PAINT_OTHER: of a gradient */
} paint;

/* What an element hands down */
typedef struct state {
    matrix m;
    paint fill, stroke;
    float fill_alpha, stroke_alpha, alpha, width, miter;
    float view_w, view_h;       /* per cent are of these */
    uint32_t current;
    uint8_t even_odd, join, cap, hidden;
} state;

typedef struct point { float x, y; uint8_t kind; } point;
enum { POINT_FIRST, POINT_LINE, POINT_CLOSED };

typedef struct edge { int32_t x, dx, next; int32_t lines; int8_t way; } edge;
typedef struct known { span id; const char *tag; } known;
typedef struct css { span selector, body; } css;

typedef struct job {
    const char *text, *end;
    uint8_t *rgba;
    int w, h;
    attr a[48];                 /* of the element that is read */
    int count;
    span tag;
    known *ids;
    uint32_t id_count, id_room;
    css *rules;
    uint32_t rule_count, rule_room;
    point *points;
    uint32_t point_count, point_room;
    edge *edges;
    uint32_t edge_count, edge_room;
    int32_t *start;             /* the first edge that begins in each row of pixels, or -1 */
    int32_t *active;
    uint32_t active_room;
    int32_t *cover;             /* 2 * (w + 2): of this row; what changes from there on */
    int top, bottom;            /* the rows with edges */
    uint32_t work, uses;
    bool failed;
} job;

typedef struct colours_of {
    bool radial, reflect, repeat;
    matrix back;                /* from pixels to where the gradient is simple */
    uint32_t colour[STOPS];     /* 0xAABBGGRR */
} colours_of;

/* ------------------------------------------------------------ small things */

static float root(float v) { return v > 0 ? (float)sqrt((double)v) : 0; }
static float larger(float a, float b) { return a > b ? a : b; }
static float smaller(float a, float b) { return a < b ? a : b; }
/* (also what is no number at all) */
static float within(float v, float from, float to) { return v > from ? v < to ? v : to : from; }

static float angle_of(float y, float x)     /* atan2() */
{
    const float pi = 3.14159265f;
    if (x > 0)
        return (float)atan((double)(y / x));
    if (x < 0)
        return (float)atan((double)(y / x)) + (y < 0 ? -pi : pi);
    return y > 0 ? pi / 2 : y < 0 ? -pi / 2 : 0;
}

static bool grow(void **at, uint32_t *room, uint32_t need, uint32_t size)
{
    if (need <= *room)
        return true;
    uint32_t more = *room ? *room * 2 : 64;
    while (more < need)
        more *= 2;
    void *to = malloc(more * size);
    if (!to)
        return false;
    if (*at)
        memcpy(to, *at, *room * size);
    free(*at);
    *at = to;
    *room = more;
    return true;
}

static bool span_is(span s, const char *what)
{
    uint32_t i = 0;
    for (; i < s.n && what[i]; i++)
        if ((s.t[i] | 0x20) != (what[i] | 0x20))
            return false;
    return i == s.n && !what[i];
}

static bool span_same(span a, span b) { return a.n == b.n && a.n && !memcmp(a.t, b.t, a.n); }

static void span_trim(span *s)
{
    for (; s->n && blank(*s->t); s->n--)
        s->t++;
    while (s->n && blank(s->t[s->n - 1]))
        s->n--;
}

static matrix product(const matrix *m, const matrix *n)     /* n first, then m */
{
    const matrix r = {
        m->a * n->a + m->c * n->b, m->b * n->a + m->d * n->b,
        m->a * n->c + m->c * n->d, m->b * n->c + m->d * n->d,
        m->a * n->e + m->c * n->f + m->e, m->b * n->e + m->d * n->f + m->f
    };
    return r;
}

static bool inverse(matrix *m)
{
    const float det = m->a * m->d - m->b * m->c;
    if (!(det > 1e-12f || det < -1e-12f))
        return false;
    const matrix r = {
        m->d / det, -m->b / det, -m->c / det, m->a / det,
        (m->c * m->f - m->d * m->e) / det, (m->b * m->e - m->a * m->f) / det
    };
    *m = r;
    return true;
}

static float scale_of(const matrix *m)       /* pixels in a unit */
{
    const float det = m->a * m->d - m->b * m->c;
    return root(det < 0 ? -det : det);
}

/* A number, after blanks and a comma. False: there is none. */
static bool number(span *s, float *to)
{
    const char *t = s->t, *const end = s->t + s->n;
    while (t < end && (blank(*t) || *t == ','))
        t++;
    const char *const from = t;
    bool minus = false, any = false;
    if (t < end && (*t == '-' || *t == '+'))
        minus = *t++ == '-';
    float v = 0, part = 1;
    for (; t < end && *t >= '0' && *t <= '9'; t++, any = true)
        v = v * 10 + (float)(*t - '0');
    if (t < end && *t == '.')
        for (t++; t < end && *t >= '0' && *t <= '9'; t++, any = true)
            v += (float)(*t - '0') * (part /= 10);
    if (!any) {
        s->n = (uint32_t)(end - from);
        s->t = from;
        return false;
    }
    if (t + 1 < end && (*t == 'e' || *t == 'E') &&
        ((t[1] >= '0' && t[1] <= '9') || ((t[1] == '-' || t[1] == '+') && t + 2 < end && t[2] >= '0' && t[2] <= '9'))) {
        const bool down = t[1] == '-';
        int e = 0;
        for (t += t[1] == '-' || t[1] == '+' ? 2 : 1; t < end && *t >= '0' && *t <= '9'; t++)
            e = e < 40 ? e * 10 + *t - '0' : e;
        for (e = e > 40 ? 40 : e; e; e--)
            v = down ? v / 10 : v * 10;
    }
    *to = within(minus ? -v : v, -1e9f, 1e9f);
    s->n = (uint32_t)(end - t);
    s->t = t;
    return true;
}

/* With its unit; whole: what 100% are of */
static float size_of(span s, float whole, float none)
{
    float v;
    if (!number(&s, &v))
        return none;
    if (s.n && *s.t == '%')
        return v * whole / 100;
    if (s.n >= 2) {
        const span unit = { s.t, 2 };
        v *= span_is(unit, "pt") ? 4 / 3.0f : span_is(unit, "mm") ? 96 / 25.4f : span_is(unit, "cm") ? 96 / 2.54f :
             span_is(unit, "in") ? 96.0f : span_is(unit, "em") || span_is(unit, "re") ? 16.0f :
             span_is(unit, "ex") ? 8.0f : span_is(unit, "pc") ? 16.0f : 1.0f;
    }
    return v;
}

/* ----------------------------------------------------------------- the text */

static span attr_of(const job *j, const char *name)
{
    for (int i = 0; i < j->count; i++)
        if (span_is(j->a[i].name, name))
            return j->a[i].value;
    return (span){ NULL, 0 };
}

static span href_of(const job *j)
{
    span s = attr_of(j, "href");
    if (!s.t)
        s = attr_of(j, "xlink:href");
    span_trim(&s);
    return s;
}

/* From '<': the element's name and attributes. What comes after it; NULL, it
 * is not whole. */
static const char *tag_read(job *j, const char *t, bool *closed)
{
    const char *const end = j->end;
    j->count = 0;
    *closed = false;
    const char *from = ++t;
    while (t < end && !blank(*t) && *t != '>' && *t != '/')
        t++;
    j->tag = (span){ from, (uint32_t)(t - from) };
    if (j->tag.n > 4 && !memcmp(from, "svg:", 4)) {
        j->tag.t += 4;
        j->tag.n -= 4;
    }
    for (;;) {
        while (t < end && (blank(*t) || *t == '/')) {
            *closed = *t == '/';
            t++;
        }
        if (t >= end)
            return NULL;
        if (*t == '>')
            return t + 1;
        *closed = false;
        attr a = { { t, 0 }, { t, 0 } };
        while (t < end && !blank(*t) && *t != '=' && *t != '>' && *t != '/')
            t++;
        a.name.n = (uint32_t)(t - a.name.t);
        while (t < end && blank(*t))
            t++;
        if (t < end && *t == '=') {
            for (t++; t < end && blank(*t); )
                t++;
            if (t < end && (*t == '"' || *t == '\'')) {
                const char quote = *t++;
                a.value.t = t;
                while (t < end && *t != quote)
                    t++;
                a.value.n = (uint32_t)(t - a.value.t);
                t += t < end;
            } else {
                a.value.t = t;
                while (t < end && !blank(*t) && *t != '>')
                    t++;
                a.value.n = (uint32_t)(t - a.value.t);
            }
        } else if (!a.name.n) {
            t++;                        /* a stray character */
        }
        if (j->count < (int)(sizeof(j->a) / sizeof(j->a[0])) && a.name.n)
            j->a[j->count++] = a;
    }
}

static const char *past(const char *t, const char *end, const char *what)
{
    const size_t n = strlen(what);
    for (; t + n <= end; t++)
        if (*t == *what && !memcmp(t, what, n))
            return t + n;
    return end;
}

/* The next '<' of an element, or of its end; NULL: there is none */
static const char *next_tag(const char *t, const char *end)
{
    while (t < end) {
        if (*t != '<') {
            t++;
        } else if (end - t > 3 && !memcmp(t, "<!--", 4)) {
            t = past(t + 4, end, "-->");
        } else if (end - t > 8 && !memcmp(t, "<![CDATA[", 9)) {
            t = past(t + 9, end, "]]>");
        } else if (end - t > 1 && t[1] == '?') {
            t = past(t, end, "?>");
        } else if (end - t > 1 && t[1] == '!') {    /* <!DOCTYPE svg [ <!ENTITY ...> ]> */
            int in = 0;
            for (; t < end && (*t != '>' || in); t++)
                in += *t == '[' ? 1 : *t == ']' ? -1 : 0;
        } else {
            return t;
        }
    }
    return NULL;
}

/* Behind the end of the element that has just been read */
static const char *beyond_element(const char *t, const char *end)
{
    int deep = 1;
    while (deep && (t = next_tag(t, end)) != NULL) {
        const bool closes = t + 1 < end && t[1] == '/';
        char quote = 0;
        for (; t < end && (quote || *t != '>'); t++)
            quote = quote ? (*t == quote ? 0 : quote) : *t == '"' || *t == '\'' ? *t : 0;
        deep += closes ? -1 : t[-1] == '/' ? 0 : 1;
        t += t < end;
    }
    return t ? t : end;
}

static void rules_read(job *j, span s)
{
    const char *t = s.t, *const end = s.t + s.n;
    while (t < end) {
        css r;
        while (t < end && (blank(*t) || *t == '}'))
            t++;
        if (end - t > 8 && !memcmp(t, "<![CDATA[", 9)) {
            t += 9;
            continue;
        }
        if (end - t > 1 && t[0] == '/' && t[1] == '*') {
            t = past(t + 2, end, "*/");
            continue;
        }
        r.selector.t = t;
        while (t < end && *t != '{' && *t != ';')
            t++;
        r.selector.n = (uint32_t)(t - r.selector.t);
        if (t >= end || *t == ';' || *r.selector.t == '@') {
            t++;                        /* @media: as if it were not there */
            continue;
        }
        r.body.t = ++t;
        while (t < end && *t != '}')
            t++;
        r.body.n = (uint32_t)(t - r.body.t);
        if (!grow((void **)&j->rules, &j->rule_room, j->rule_count + 1, sizeof(css)))
            return;
        j->rules[j->rule_count++] = r;
    }
}

/* All the ids and the rules */
static void overview(job *j)
{
    bool closed;
    for (const char *t = j->text; (t = next_tag(t, j->end)) != NULL; ) {
        const char *const tag = t;
        if (!(t = tag_read(j, t, &closed)))
            return;
        const span id = attr_of(j, "id");
        if (id.n && grow((void **)&j->ids, &j->id_room, j->id_count + 1, sizeof(known)))
            j->ids[j->id_count++] = (known){ id, tag };
        if (span_is(j->tag, "style") && !closed) {
            const char *const from = t;
            t = past(t, j->end, "</");
            rules_read(j, (span){ from, (uint32_t)(t - from) });
        }
    }
}

static const char *by_id(const job *j, span id)
{
    for (uint32_t i = 0; i < j->id_count; i++)
        if (span_same(j->ids[i].id, id))
            return j->ids[i].tag;
    return NULL;
}

/* ".a", "path.a", "#a", "g .a" (only the last part counts) */
static bool rule_fits(const job *j, span s)
{
    const span classes = attr_of(j, "class"), id = attr_of(j, "id");
    uint32_t i = s.n;
    while (i && !blank(s.t[i - 1]) && s.t[i - 1] != '>')
        i--;
    s.t += i;
    s.n -= i;
    while (s.n) {
        const char kind = *s.t == '.' || *s.t == '#' ? *s.t : 0;
        const char *const from = s.t + (kind != 0);
        uint32_t n = 0;
        while (from + n < s.t + s.n && !strchr(".#:[", from[n]))
            n++;
        const span what = { from, n };
        if (!n)
            return false;
        if (!kind) {
            if (!span_is(what, "*") && !span_is(what, "svg") && !span_is(j->tag, "svg") &&
                !(what.n == j->tag.n && span_same(what, j->tag)))
                return false;
        } else if (kind == '#') {
            if (!span_same(what, id))
                return false;
        } else {
            bool has = false;
            for (uint32_t k = 0; k < classes.n && !has; ) {
                while (k < classes.n && blank(classes.t[k]))
                    k++;
                span one = { classes.t + k, 0 };
                for (; k < classes.n && !blank(classes.t[k]); k++)
                    one.n++;
                has = span_same(one, what);
            }
            if (!has)
                return false;
        }
        s.n -= (uint32_t)(from + n - s.t);
        s.t = from + n;
        if (s.n && (*s.t == ':' || *s.t == '['))
            return false;
    }
    return true;
}

/* --------------------------------------------------------------- how it looks */

static matrix transform_read(span s)
{
    matrix m = { 1, 0, 0, 1, 0, 0 };
    while (s.n) {
        while (s.n && (blank(*s.t) || *s.t == ',')) {
            s.t++;
            s.n--;
        }
        span name = { s.t, 0 };
        for (; s.n && *s.t != '('; s.n--, s.t++)
            name.n++;
        if (!s.n)
            break;
        span_trim(&name);
        s.t++;
        s.n--;
        float v[6] = { 0, 0, 0, 0, 0, 0 };
        int n = 0;
        while (n < 6 && number(&s, &v[n])) {
            n++;
            while (s.n && *s.t != ')' && *s.t != ',' && !blank(*s.t) && *s.t != '-' && *s.t != '.' &&
                   *s.t != '+' && !(*s.t >= '0' && *s.t <= '9')) {     /* px, deg */
                s.t++;
                s.n--;
            }
        }
        matrix k = { 1, 0, 0, 1, 0, 0 };
        if (span_is(name, "matrix") && n == 6) {
            k = (matrix){ v[0], v[1], v[2], v[3], v[4], v[5] };
        } else if (span_is(name, "translate") || span_is(name, "translatex")) {
            k.e = v[0];
            k.f = v[1];
        } else if (span_is(name, "translatey")) {
            k.f = v[0];
        } else if (span_is(name, "scale")) {
            k.a = v[0];
            k.d = n > 1 ? v[1] : v[0];
        } else if (span_is(name, "rotate")) {
            const double by = (double)(v[0] * 3.14159265f / 180);
            const float si = (float)sin(by), co = (float)cos(by);
            k = (matrix){ co, si, -si, co, v[1] - co * v[1] + si * v[2], v[2] - si * v[1] - co * v[2] };
        } else if (span_is(name, "skewx") || span_is(name, "skewy")) {
            const float by = (float)tan((double)(within(v[0], -89, 89) * 3.14159265f / 180));
            *(span_is(name, "skewx") ? &k.c : &k.b) = by;
        }
        m = product(&m, &k);
        while (s.n && *s.t != ')') {
            s.t++;
            s.n--;
        }
        if (s.n) {
            s.t++;
            s.n--;
        }
    }
    return m;
}

static void paint_read(paint *p, const state *up, span s, bool stroke)
{
    uint32_t c;
    if (span_is(s, "none") || span_is(s, "transparent")) {
        p->kind = PAINT_NONE;
    } else if (span_is(s, "currentcolor") || span_is(s, "context-fill") || span_is(s, "context-stroke")) {
        p->kind = PAINT_CURRENT;
    } else if (span_is(s, "inherit")) {
        *p = stroke ? up->stroke : up->fill;
    } else if (s.n > 5 && !memcmp(s.t, "url(", 4)) {
        p->kind = PAINT_OTHER;
        p->id = (span){ s.t + 4, 0 };
        while (p->id.t < s.t + s.n && *p->id.t++ != '#') {}
        while (p->id.t + p->id.n < s.t + s.n && !strchr("')\"&", p->id.t[p->id.n]))
            p->id.n++;
    } else if (s.n && colour_alpha(s.t, &c)) {
        p->kind = c == NO_COLOUR ? PAINT_NONE : PAINT_COLOUR;
        p->colour = c;
    }
}

static float part_of(span s, float none)        /* "0.5" or "50%" */
{
    return within(size_of(s, 1, none), 0, 1);
}

static void property_read(state *s, const state *up, span name, span value)
{
    uint32_t c;
    if (!name.n || !value.n)
        return;
    if (value.n > 10 && span_is((span){ value.t + value.n - 10, 10 }, "!important")) {
        value.n -= 10;
        span_trim(&value);
    }
    if (span_is(name, "fill"))
        paint_read(&s->fill, up, value, false);
    else if (span_is(name, "stroke"))
        paint_read(&s->stroke, up, value, true);
    else if (span_is(name, "fill-opacity"))
        s->fill_alpha = part_of(value, s->fill_alpha);
    else if (span_is(name, "stroke-opacity"))
        s->stroke_alpha = part_of(value, s->stroke_alpha);
    else if (span_is(name, "opacity"))
        s->alpha = up->alpha * part_of(value, 1);
    else if (span_is(name, "stroke-width"))
        s->width = size_of(value, (s->view_w + s->view_h) / 2, s->width);
    else if (span_is(name, "stroke-miterlimit"))
        s->miter = size_of(value, 1, s->miter);
    else if (span_is(name, "stroke-linejoin"))
        s->join = (uint8_t)(span_is(value, "round") ? 1 : span_is(value, "bevel") ? 2 : 0);
    else if (span_is(name, "stroke-linecap"))
        s->cap = (uint8_t)(span_is(value, "round") ? 1 : span_is(value, "square") ? 2 : 0);
    else if (span_is(name, "fill-rule"))
        s->even_odd = span_is(value, "evenodd");
    else if (span_is(name, "color") && colour_alpha(value.t, &c) && c != NO_COLOUR)
        s->current = c;
    else if (span_is(name, "display"))
        s->hidden = (uint8_t)((s->hidden & 1) | (span_is(value, "none") ? 2 : 0));
    else if (span_is(name, "visibility"))
        s->hidden = (uint8_t)((s->hidden & 2) | (span_is(value, "visible") ? 0 : 1));
    else if (span_is(name, "transform")) {
        const matrix m = transform_read(value);
        s->m = product(&up->m, &m);
    }
}

static void declarations_read(state *s, const state *up, span t)
{
    while (t.n) {
        span name = { t.t, 0 }, value;
        for (; t.n && *t.t != ':' && *t.t != ';'; t.t++, t.n--)
            name.n++;
        if (t.n && *t.t == ':') {
            t.t++;
            t.n--;
        }
        value = (span){ t.t, 0 };
        for (int in = 0; t.n && (*t.t != ';' || in > 0); t.t++, t.n--, value.n++)
            in += *t.t == '(' ? 1 : *t.t == ')' ? -1 : 0;
        if (t.n) {
            t.t++;
            t.n--;
        }
        span_trim(&name);
        span_trim(&value);
        property_read(s, up, name, value);
    }
}

static void look(const job *j, state *s, const state *up)
{
    for (int i = 0; i < j->count; i++) {
        span v = j->a[i].value;
        span_trim(&v);
        property_read(s, up, j->a[i].name, v);
    }
    for (uint32_t i = 0; i < j->rule_count; i++) {
        span list = j->rules[i].selector;
        while (list.n) {
            span one = { list.t, 0 };
            for (; list.n && *list.t != ','; list.t++, list.n--)
                one.n++;
            if (list.n) {
                list.t++;
                list.n--;
            }
            span_trim(&one);
            if (one.n && rule_fits(j, one)) {
                declarations_read(s, up, j->rules[i].body);
                break;
            }
        }
    }
    declarations_read(s, up, attr_of(j, "style"));
}

/* --------------------------------------------------------- shapes as points */

static void put_point(job *j, float x, float y, uint8_t kind)
{
    if (j->point_count >= MOST_POINTS ||
        !grow((void **)&j->points, &j->point_room, j->point_count + 1, sizeof(point))) {
        j->failed = true;
        return;
    }
    j->points[j->point_count++] = (point){ x, y, kind };
}

/* So many pieces that none is 1/20 of a pixel off. size: how far it bends, in pixels */
static int steps_for(float size)
{
    return (int)within(1.99f + root(size * 15), 2, 120);
}

/* A part of a circle: r pixels, by as an angle */
static int steps_around(float r, float by)
{
    return (int)within(1.99f + (by < 0 ? -by : by) * root(r * 2.5f), 2, 200);
}

static float far_apart(float x, float y)
{
    return (x < 0 ? -x : x) + (y < 0 ? -y : y);
}

static void put_curve(job *j, float x0, float y0, float x1, float y1, float x2, float y2, float x3, float y3,
                      float scale)
{
    const int n = steps_for(larger(far_apart(x0 - 2 * x1 + x2, y0 - 2 * y1 + y2),
                                   far_apart(x1 - 2 * x2 + x3, y1 - 2 * y2 + y3)) * scale);
    for (int i = 1; i < n; i++) {
        const float t = (float)i / (float)n, u = 1 - t;
        const float a = u * u * u, b = 3 * u * u * t, c = 3 * u * t * t, d = t * t * t;
        put_point(j, a * x0 + b * x1 + c * x2 + d * x3, a * y0 + b * y1 + c * y2 + d * y3, POINT_LINE);
    }
    put_point(j, x3, y3, POINT_LINE);
}

static void put_arc(job *j, float x0, float y0, float rx, float ry, float turn, bool large, bool sweep,
                    float x1, float y1, float scale)
{
    const float pi = 3.14159265f;
    rx = rx < 0 ? -rx : rx;
    ry = ry < 0 ? -ry : ry;
    if (rx < 1e-6f || ry < 1e-6f || (x0 == x1 && y0 == y1)) {
        put_point(j, x1, y1, POINT_LINE);
        return;
    }
    const float si = (float)sin((double)(turn * pi / 180)), co = (float)cos((double)(turn * pi / 180));
    const float dx = (x0 - x1) / 2, dy = (y0 - y1) / 2;
    const float px = (co * dx + si * dy) / rx, py = (co * dy - si * dx) / ry;     /* on a circle of 1 */
    const float d2 = px * px + py * py;
    if (d2 > 1) {
        const float k = root(d2);
        rx *= k;
        ry *= k;
    }
    const float ux = d2 > 1 ? px / root(d2) : px, uy = d2 > 1 ? py / root(d2) : py;
    float h = root(1 / larger(ux * ux + uy * uy, 1e-9f) - 1);
    if (large == sweep)
        h = -h;
    const float cx = h * uy, cy = -h * ux;
    const float from = angle_of(uy - cy, ux - cx);
    float by = angle_of(-uy - cy, -ux - cx) - from;
    if (sweep && by < 0)
        by += 2 * pi;
    if (!sweep && by > 0)
        by -= 2 * pi;
    const float mx = (x0 + x1) / 2 + co * cx * rx - si * cy * ry, my = (y0 + y1) / 2 + si * cx * rx + co * cy * ry;
    const int n = steps_around(larger(rx, ry) * scale, by);
    for (int i = 1; i < n; i++) {
        const double a = (double)(from + by * (float)i / (float)n);
        const float ax = (float)cos(a) * rx, ay = (float)sin(a) * ry;
        put_point(j, mx + co * ax - si * ay, my + si * ax + co * ay, POINT_LINE);
    }
    put_point(j, x1, y1, POINT_LINE);
}

static void path_close(job *j, float x, float y)
{
    put_point(j, x, y, POINT_CLOSED);
}

static bool numbers(span *s, float *to, int n)
{
    for (int i = 0; i < n; i++)
        if (!number(s, &to[i]))
            return false;
    return true;
}

static bool flag(span *s, bool *to)             /* "a1 1 0 01.5.5": they need no blanks */
{
    while (s->n && (blank(*s->t) || *s->t == ',')) {
        s->t++;
        s->n--;
    }
    if (!s->n || (*s->t != '0' && *s->t != '1'))
        return false;
    *to = *s->t == '1';
    s->t++;
    s->n--;
    return true;
}

static void path_read(job *j, span s, float scale)
{
    float x = 0, y = 0, sx = 0, sy = 0, hx = 0, hy = 0, v[6];
    char command = 0, last = 0;
    bool open = false;                  /* there is a first point */
    while (!j->failed) {
        while (s.n && (blank(*s.t) || *s.t == ',')) {
            s.t++;
            s.n--;
        }
        if (!s.n)
            return;
        if ((*s.t | 0x20) >= 'a' && (*s.t | 0x20) <= 'z') {
            command = *s.t++;
            s.n--;
        } else if (!command || (command | 0x20) == 'z') {
            return;
        }
        const char c = (char)(command | 0x20);
        const bool relative = command == c;
        const float ox = relative ? x : 0, oy = relative ? y : 0;
        if (c != 'm' && !open) {
            if (last == 0)
                return;
            put_point(j, x, y, POINT_FIRST);
            open = true;
        }
        switch (c) {
        case 'm':
            if (!numbers(&s, v, 2))
                return;
            x = sx = ox + v[0];
            y = sy = oy + v[1];
            put_point(j, x, y, POINT_FIRST);
            open = true;
            command = relative ? 'l' : 'L';
            break;
        case 'z':
            path_close(j, sx, sy);
            x = sx;
            y = sy;
            open = false;
            break;
        case 'l':
            if (!numbers(&s, v, 2))
                return;
            x = ox + v[0];
            y = oy + v[1];
            put_point(j, x, y, POINT_LINE);
            break;
        case 'h': case 'v':
            if (!numbers(&s, v, 1))
                return;
            if (c == 'h')
                x = ox + v[0];
            else
                y = oy + v[0];
            put_point(j, x, y, POINT_LINE);
            break;
        case 'c': case 's': {
            const bool smooth = c == 's';
            if (!numbers(&s, v + (smooth ? 2 : 0), smooth ? 4 : 6))
                return;
            const float ax = smooth ? (last == 'c' || last == 's' ? 2 * x - hx : x) : ox + v[0],
                        ay = smooth ? (last == 'c' || last == 's' ? 2 * y - hy : y) : oy + v[1];
            hx = ox + v[2];
            hy = oy + v[3];
            put_curve(j, x, y, ax, ay, hx, hy, ox + v[4], oy + v[5], scale);
            x = ox + v[4];
            y = oy + v[5];
            break;
        }
        case 'q': case 't': {
            const bool smooth = c == 't';
            if (!numbers(&s, v + (smooth ? 2 : 0), smooth ? 2 : 4))
                return;
            hx = smooth ? (last == 'q' || last == 't' ? 2 * x - hx : x) : ox + v[0];
            hy = smooth ? (last == 'q' || last == 't' ? 2 * y - hy : y) : oy + v[1];
            const float nx = ox + v[2], ny = oy + v[3];
            put_curve(j, x, y, x + (hx - x) * 2 / 3, y + (hy - y) * 2 / 3, nx + (hx - nx) * 2 / 3,
                      ny + (hy - ny) * 2 / 3, nx, ny, scale);
            x = nx;
            y = ny;
            break;
        }
        case 'a': {
            bool large, sweep;
            if (!numbers(&s, v, 3) || !flag(&s, &large) || !flag(&s, &sweep) || !numbers(&s, v + 3, 2))
                return;
            put_arc(j, x, y, v[0], v[1], v[2], large, sweep, ox + v[3], oy + v[4], scale);
            x = ox + v[3];
            y = oy + v[4];
            break;
        }
        default:
            return;
        }
        last = c;
    }
}

static void ellipse(job *j, float cx, float cy, float rx, float ry, float scale)
{
    if (rx <= 0 || ry <= 0)
        return;
    put_point(j, cx + rx, cy, POINT_FIRST);
    put_arc(j, cx + rx, cy, rx, ry, 0, false, true, cx - rx, cy, scale);
    put_arc(j, cx - rx, cy, rx, ry, 0, false, true, cx + rx, cy, scale);
    path_close(j, cx + rx, cy);
}

/* The points of the element that has been read. False: it is no shape. */
static bool shape_read(job *j, const state *s)
{
    const float w = s->view_w, h = s->view_h, scale = larger(scale_of(&s->m), 1e-4f);
    j->point_count = 0;
    if (span_is(j->tag, "path")) {
        path_read(j, attr_of(j, "d"), scale);
    } else if (span_is(j->tag, "rect")) {
        const float x = size_of(attr_of(j, "x"), w, 0), y = size_of(attr_of(j, "y"), h, 0),
                    rw = size_of(attr_of(j, "width"), w, 0), rh = size_of(attr_of(j, "height"), h, 0);
        float rx = size_of(attr_of(j, "rx"), w, -1), ry = size_of(attr_of(j, "ry"), h, -1);
        rx = rx < 0 ? ry : rx;
        ry = ry < 0 ? rx : ry;
        rx = smaller(rx, rw / 2);
        ry = smaller(ry, rh / 2);
        if (rw <= 0 || rh <= 0)
            return true;
        if (rx > 0 && ry > 0) {
            put_point(j, x + rx, y, POINT_FIRST);
            put_point(j, x + rw - rx, y, POINT_LINE);
            put_arc(j, x + rw - rx, y, rx, ry, 0, false, true, x + rw, y + ry, scale);
            put_point(j, x + rw, y + rh - ry, POINT_LINE);
            put_arc(j, x + rw, y + rh - ry, rx, ry, 0, false, true, x + rw - rx, y + rh, scale);
            put_point(j, x + rx, y + rh, POINT_LINE);
            put_arc(j, x + rx, y + rh, rx, ry, 0, false, true, x, y + rh - ry, scale);
            put_point(j, x, y + ry, POINT_LINE);
            put_arc(j, x, y + ry, rx, ry, 0, false, true, x + rx, y, scale);
            path_close(j, x + rx, y);
        } else {
            put_point(j, x, y, POINT_FIRST);
            put_point(j, x + rw, y, POINT_LINE);
            put_point(j, x + rw, y + rh, POINT_LINE);
            put_point(j, x, y + rh, POINT_LINE);
            path_close(j, x, y);
        }
    } else if (span_is(j->tag, "circle")) {
        const float r = size_of(attr_of(j, "r"), (w + h) / 2, 0);
        ellipse(j, size_of(attr_of(j, "cx"), w, 0), size_of(attr_of(j, "cy"), h, 0), r, r, scale);
    } else if (span_is(j->tag, "ellipse")) {
        const float rx = size_of(attr_of(j, "rx"), w, -1), ry = size_of(attr_of(j, "ry"), h, -1);
        ellipse(j, size_of(attr_of(j, "cx"), w, 0), size_of(attr_of(j, "cy"), h, 0), rx < 0 ? ry : rx,
                ry < 0 ? rx : ry, scale);
    } else if (span_is(j->tag, "line")) {
        put_point(j, size_of(attr_of(j, "x1"), w, 0), size_of(attr_of(j, "y1"), h, 0), POINT_FIRST);
        put_point(j, size_of(attr_of(j, "x2"), w, 0), size_of(attr_of(j, "y2"), h, 0), POINT_LINE);
    } else if (span_is(j->tag, "polyline") || span_is(j->tag, "polygon")) {
        span t = attr_of(j, "points");
        float v[2];
        while (numbers(&t, v, 2) && !j->failed)
            put_point(j, v[0], v[1], j->point_count ? POINT_LINE : POINT_FIRST);
        if (j->point_count && span_is(j->tag, "polygon"))
            path_close(j, j->points[0].x, j->points[0].y);
    } else {
        return false;
    }
    return true;
}

/* ----------------------------------------------------- from points to pixels */

static bool edges_open(job *j)
{
    j->edge_count = 0;
    j->top = j->h;
    j->bottom = -1;
    for (int y = 0; y < j->h; y++)
        j->start[y] = -1;
    return !j->failed;
}

static void put_edge(job *j, float x0, float y0, float x1, float y1)
{
    int8_t way = 1;
    x0 = within(x0, -FAR_OFF, FAR_OFF);
    x1 = within(x1, -FAR_OFF, FAR_OFF);
    y0 = within(y0, -FAR_OFF, FAR_OFF);
    y1 = within(y1, -FAR_OFF, FAR_OFF);
    if (y0 > y1) {
        const float x = x0, y = y0;
        x0 = x1;
        y0 = y1;
        x1 = x;
        y1 = y;
        way = -1;
    }
    /* The lines whose middle is between them */
    const float most = (float)(j->h * SUB);
    const int from = (int)within(y0 * SUB + 0.5f + FAR_OFF * SUB, FAR_OFF * SUB, FAR_OFF * SUB + most) - (int)(FAR_OFF * SUB),
              to = (int)within(y1 * SUB + 0.5f + FAR_OFF * SUB, FAR_OFF * SUB, FAR_OFF * SUB + most) - (int)(FAR_OFF * SUB);
    if (to <= from)
        return;
    if (j->edge_count >= 4 * MOST_POINTS ||
        !grow((void **)&j->edges, &j->edge_room, j->edge_count + 1, sizeof(edge))) {
        j->failed = true;
        return;
    }
    const float slope = (x1 - x0) / (y1 - y0);
    const int row = from / SUB;
    edge *e = &j->edges[j->edge_count];
    e->x = (int32_t)(within(x0 + (((float)from + 0.5f) / SUB - y0) * slope, -FAR_OFF, FAR_OFF) * 65536);
    e->dx = to - from > 1 ? (int32_t)(within(slope / SUB, -FAR_OFF, FAR_OFF) * 65536) : 0;
    e->lines = (int32_t)((uint32_t)from << 16 | (uint32_t)(to - from));
    e->way = way;
    e->next = j->start[row];
    j->start[row] = (int32_t)j->edge_count++;
    j->top = SMALLER(j->top, row);
    j->bottom = LARGER(j->bottom, (to - 1) / SUB);
}

static void put_line(job *j, const matrix *m, float x0, float y0, float x1, float y1)
{
    put_edge(j, m->a * x0 + m->c * y0 + m->e, m->b * x0 + m->d * y0 + m->f,
             m->a * x1 + m->c * y1 + m->e, m->b * x1 + m->d * y1 + m->f);
}

static void fill_edges(job *j, const matrix *m)
{
    for (uint32_t i = 0; i < j->point_count; ) {
        const uint32_t first = i;
        for (i++; i < j->point_count && j->points[i].kind != POINT_FIRST; i++)
            put_line(j, m, j->points[i - 1].x, j->points[i - 1].y, j->points[i].x, j->points[i].y);
        put_line(j, m, j->points[i - 1].x, j->points[i - 1].y, j->points[first].x, j->points[first].y);
    }
}

/* A piece of a stroke; all of them turn the same way, or they would undo each other */
static void put_piece(job *j, const matrix *m, const float (*p)[2], int n)
{
    float area = 0;
    for (int i = 0; i < n; i++) {
        const int k = i + 1 < n ? i + 1 : 0;
        area += p[i][0] * p[k][1] - p[k][0] * p[i][1];
    }
    for (int i = 0; i < n; i++) {
        const int k = i + 1 < n ? i + 1 : 0;
        if (area >= 0)
            put_line(j, m, p[i][0], p[i][1], p[k][0], p[k][1]);
        else
            put_line(j, m, p[k][0], p[k][1], p[i][0], p[i][1]);
    }
}

static void put_dot(job *j, const matrix *m, float x, float y, float r)
{
    float p[40][2];
    const int n = SMALLER(steps_around(r * scale_of(m), 6.2831853f), 40);
    for (int i = 0; i < n; i++) {
        const double a = (double)((float)i * 6.2831853f / (float)n);
        p[i][0] = x + r * (float)cos(a);
        p[i][1] = y + r * (float)sin(a);
    }
    put_piece(j, m, (const float (*)[2])p, n);
}

/* From a to b, half as wide as h; dx, dy: its direction, 1 long */
static void put_segment(job *j, const matrix *m, const point *a, const point *b, float dx, float dy, float h,
                        float before, float after)
{
    const float ax = a->x - dx * before, ay = a->y - dy * before, bx = b->x + dx * after, by = b->y + dy * after;
    const float p[4][2] = {
        { ax - dy * h, ay + dx * h }, { bx - dy * h, by + dx * h }, { bx + dy * h, by - dx * h },
        { ax + dy * h, ay - dx * h }
    };
    put_piece(j, m, p, 4);
}

static void put_joint(job *j, const state *s, const point *at, float dx, float dy, float ex, float ey, float h)
{
    const float cross = dx * ey - dy * ex, dot = dx * ex + dy * ey;
    if (cross < 1e-4f && cross > -1e-4f && dot > 0)
        return;
    if (s->join == 1 && dot < 0.98f) {  /* a curve needs no more than a corner */
        put_dot(j, &s->m, at->x, at->y, h);
        return;
    }
    const float side = cross < 0 ? h : -h;
    float p[4][2] = {
        { at->x, at->y }, { at->x - dy * side, at->y + dx * side }, { 0, 0 },
        { at->x - ey * side, at->y + ex * side }
    };
    /* How far the tip is: 1 / cos of half the angle between them */
    const float half = (1 + dot) / 2;
    if (s->join == 0 && half > 1e-4f && 1 / half <= s->miter * s->miter) {
        p[2][0] = at->x + (p[1][0] - at->x + p[3][0] - at->x) / (2 * half);
        p[2][1] = at->y + (p[1][1] - at->y + p[3][1] - at->y) / (2 * half);
        put_piece(j, &s->m, (const float (*)[2])p, 4);
    } else {
        p[2][0] = p[3][0];
        p[2][1] = p[3][1];
        put_piece(j, &s->m, (const float (*)[2])p, 3);
    }
}

static void stroke_edges(job *j, const state *s)
{
    const float h = s->width / 2;
    for (uint32_t i = 0; i < j->point_count && !j->failed; ) {
        const uint32_t first = i;
        for (i++; i < j->point_count && j->points[i].kind != POINT_FIRST; i++) {}
        const bool closed = j->points[i - 1].kind == POINT_CLOSED;
        float dx = 0, dy = 0, fx = 0, fy = 0;
        bool any = false;
        uint32_t last = first;          /* the point before */
        uint32_t end = first;           /* the last one that is somewhere else than the one before */
        for (uint32_t k = first + 1; k < i; k++)
            if (far_apart(j->points[k].x - j->points[k - 1].x, j->points[k].y - j->points[k - 1].y) > 1e-6f)
                end = k;
        for (uint32_t k = first + 1; k < i; k++) {
            const point *a = &j->points[last], *b = &j->points[k];
            const float x = b->x - a->x, y = b->y - a->y, len = root(x * x + y * y);
            if (len < 1e-6f)
                continue;
            const float ex = x / len, ey = y / len;
            if (any) {
                put_joint(j, s, a, dx, dy, ex, ey, h);
            } else {
                fx = ex;
                fy = ey;
            }
            const float more = !closed && s->cap == 2 ? h : 0;
            put_segment(j, &s->m, a, b, ex, ey, h, any ? 0 : more, k == end ? more : 0);
            any = true;
            dx = ex;
            dy = ey;
            last = k;
        }
        if (!any) {
            if (s->cap == 1)            /* a dot */
                put_dot(j, &s->m, j->points[first].x, j->points[first].y, h);
        } else if (closed) {
            put_joint(j, s, &j->points[last], dx, dy, fx, fy, h);
        } else if (s->cap == 1) {
            put_dot(j, &s->m, j->points[first].x, j->points[first].y, h);
            put_dot(j, &s->m, j->points[last].x, j->points[last].y, h);
        }
    }
}

/* c: 0xAABBGGRR */
static void put_pixel(uint8_t *to, uint32_t c, uint32_t cover)
{
    const uint32_t a = ((c >> 24) * cover + 127) / 255;
    if (!a)
        return;
    if (a == 255 || !to[3]) {
        to[0] = (uint8_t)c;
        to[1] = (uint8_t)(c >> 8);
        to[2] = (uint8_t)(c >> 16);
        to[3] = (uint8_t)a;
        return;
    }
    const uint32_t under = to[3] * (255 - a) / 255, all = a + under;
    for (int i = 0; i < 3; i++)
        to[i] = (uint8_t)(((c >> (8 * i) & 255) * a + to[i] * under + all / 2) / all);
    to[3] = (uint8_t)all;
}

static uint32_t gradient_at(const colours_of *g, float x, float y)
{
    float t = g->back.a * x + g->back.c * y + g->back.e;
    if (g->radial) {
        const float v = g->back.b * x + g->back.d * y + g->back.f;
        t = root(t * t + v * v);
    }
    if (g->repeat || g->reflect) {
        t = within(t, -1000, 1000) + 1000;
        const int whole = (int)t;
        t -= (float)whole;
        if (g->reflect && whole & 1)
            t = 1 - t;
    }
    return g->colour[(int)(within(t, 0, 1) * (STOPS - 1) + 0.5f)];
}

/* What the edges go around, in one colour or in those of a gradient */
static void edges_fill(job *j, bool even_odd, uint32_t colour, const colours_of *g)
{
    uint32_t active = 0;
    int32_t *const c = j->cover, *const change = j->cover + j->w + 2;
    if (j->failed || !grow((void **)&j->active, &j->active_room, j->edge_count, sizeof(int32_t)))
        return;
    int32_t *const list = j->active;
    for (int row = LARGER(j->top, 0); row <= j->bottom && row < j->h; row++) {
        if (work_goes_on && (j->work += active + 20) > 20000) {
            j->work = 0;
            if (work_goes_on()) {
                j->failed = true;
                return;
            }
        }
        int least = j->w, most = -1;
        for (int line = row * SUB; line < (row + 1) * SUB; line++) {
            for (int32_t i = line == row * SUB ? j->start[row] : -1; i >= 0; i = j->edges[i].next)
                list[active++] = i;
            uint32_t kept = 0;
            for (uint32_t i = 0; i < active; i++) {     /* in order from the left; most are already */
                const edge *e = &j->edges[list[i]];
                const int32_t one = list[i], from = e->lines >> 16, n = e->lines & 0xFFFF;
                if (line >= from + n)
                    continue;
                uint32_t at = kept++;
                for (; at && j->edges[list[at - 1]].x > e->x; at--)
                    list[at] = list[at - 1];
                list[at] = one;
            }
            active = kept;
            int inside = 0;
            int32_t x0 = 0;
            for (uint32_t i = 0; i < active; i++) {
                edge *e = &j->edges[list[i]];
                if (line < e->lines >> 16)
                    continue;           /* it begins further down in this row */
                const int32_t limit = j->w << 8;
                int32_t x = e->x >> 8;
                x = x < 0 ? 0 : x > limit ? limit : x;
                const bool was = even_odd ? inside & 1 : inside != 0;
                inside += e->way;
                const bool is = even_odd ? inside & 1 : inside != 0;
                if (is && !was) {
                    x0 = x;
                } else if (was && !is && x > x0) {
                    const int a = x0 >> 8, b = x >> 8;
                    least = SMALLER(least, a);
                    most = LARGER(most, b);
                    if (a == b) {
                        c[a] += x - x0;
                    } else {
                        c[a] += 256 - (x0 & 255);
                        c[b] += x & 255;
                        change[a + 1] += 256;
                        change[b] -= 256;
                    }
                }
                e->x += e->dx;
            }
        }
        int32_t sum = 0;
        uint8_t *to = j->rgba + ((uint32_t)row * j->w + least) * 4;
        for (int x = least; x <= most; x++, to += 4) {
            sum += change[x];
            const uint32_t cover = (uint32_t)(c[x] + sum) * 255 / (256 * SUB);
            c[x] = change[x] = 0;
            if (cover && x < j->w)
                put_pixel(to, g ? gradient_at(g, (float)x + 0.5f, (float)row + 0.5f) : colour, SMALLER(cover, 255u));
        }
    }
}

/* ------------------------------------------------------------------ gradients */

static uint32_t with_alpha(uint32_t c, float alpha)     /* 0xTTBBGGRR to 0xAABBGGRR */
{
    return (uint32_t)((float)(255 - (c >> 24)) * alpha + 0.5f) << 24 | (c & 0xFFFFFFu);
}

static uint32_t between(uint32_t a, uint32_t b, float t)
{
    uint32_t r = 0;
    for (int i = 0; i < 32; i += 8) {
        const float from = (float)(a >> i & 255), to = (float)(b >> i & 255);
        r |= (uint32_t)(from + (to - from) * t + 0.5f) << i;
    }
    return r;
}

static bool colours_read(job *j, const state *s, span id, float alpha, colours_of *g)
{
    span x[7] = { { NULL, 0 } }, units = { NULL, 0 }, turn = { NULL, 0 }, spread = { NULL, 0 };
    static const char *const names[7] = { "x1", "y1", "x2", "y2", "cx", "cy", "r" };
    int stops = 0;
    float last = 0;
    uint32_t colour = 0;
    bool radial = false, closed;
    attr saved_a[48];
    const int saved = j->count;
    const span saved_tag = j->tag;
    memcpy(saved_a, j->a, sizeof(saved_a));
    for (int hops = 0; hops < 5 && id.n; hops++) {      /* one may take what it lacks from another */
        const char *t = by_id(j, id);
        id.n = 0;
        if (!t || !(t = tag_read(j, t, &closed)))
            break;
        if (!hops)
            radial = span_is(j->tag, "radialgradient");
        if (!span_is(j->tag, "radialgradient") && !span_is(j->tag, "lineargradient"))
            break;
        for (int i = 0; i < 7; i++)
            x[i] = x[i].t ? x[i] : attr_of(j, names[i]);
        units = units.t ? units : attr_of(j, "gradientunits");
        turn = turn.t ? turn : attr_of(j, "gradienttransform");
        spread = spread.t ? spread : attr_of(j, "spreadmethod");
        id = href_of(j);
        if (id.n && *id.t == '#') {
            id.t++;
            id.n--;
        }
        while (!stops && !closed && (t = next_tag(t, j->end)) != NULL && t[1] != '/' &&
               (t = tag_read(j, t, &closed)) != NULL) {
            /* The stops */
            for (; span_is(j->tag, "stop"); ) {
                static const matrix same = { 1, 0, 0, 1, 0, 0 };
                state look_of = { .m = same, .current = s->current, .fill_alpha = 1 };
                attr *const style = j->a;
                float at = part_of(attr_of(j, "offset"), 0);
                span c = attr_of(j, "stop-color"), a = attr_of(j, "stop-opacity");
                /* In a style="", or a rule, under the same names */
                for (int k = 0; k < j->count; k++)
                    if (span_is(style[k].name, "stop-color"))
                        style[k].name = (span){ "fill", 4 };
                    else if (span_is(style[k].name, "stop-opacity"))
                        style[k].name = (span){ "fill-opacity", 12 };
                look_of.fill.kind = PAINT_COLOUR;
                span lists[33];
                int n = 0;
                lists[n++] = attr_of(j, "style");
                for (uint32_t r = 0; r < j->rule_count && n < 33; r++)
                    if (rule_fits(j, j->rules[r].selector))
                        lists[n++] = j->rules[r].body;
                while (n--) {
                    const char *const end = lists[n].t + lists[n].n;
                    for (const char *p = lists[n].t; p && p < end; p++) {
                        if (end - p > 11 && !memcmp(p, "stop-color:", 11))
                            c = (span){ p + 11, 0 };
                        else if (end - p > 13 && !memcmp(p, "stop-opacity:", 13))
                            a = (span){ p + 13, 0 };
                        else
                            continue;
                        span *const which = p[5] == 'c' ? &c : &a;
                        while (which->t + which->n < end && which->t[which->n] != ';')
                            which->n++;
                    }
                }
                span_trim(&c);
                span_trim(&a);
                paint_read(&look_of.fill, &look_of, c, false);
                const uint32_t now = look_of.fill.kind == PAINT_NONE ? 0 :
                    with_alpha(look_of.fill.kind == PAINT_CURRENT ? s->current : look_of.fill.colour,
                               part_of(a, 1) * alpha);
                at = larger(at, last);
                const int from = (int)(last * (STOPS - 1) + 0.5f), to = (int)(at * (STOPS - 1) + 0.5f);
                for (int i = stops ? from : 0; i <= to; i++)
                    g->colour[i] = stops && to > from ? between(colour, now, (float)(i - from) / (float)(to - from)) : now;
                colour = now;
                last = at;
                stops++;
                if (!closed)
                    t = beyond_element(t, j->end);
                if (!(t = next_tag(t, j->end)) || t[1] == '/' || !(t = tag_read(j, t, &closed)))
                    break;
            }
            if (!t)
                break;
            if (stops)
                break;
            if (!closed)
                t = beyond_element(t, j->end);
        }
    }
    memcpy(j->a, saved_a, sizeof(saved_a));
    j->count = saved;
    j->tag = saved_tag;
    if (!stops)
        return false;
    for (int i = (int)(last * (STOPS - 1) + 0.5f); i < STOPS; i++)
        g->colour[i] = colour;
    /* Where it is */
    const bool box = !span_is(units, "userspaceonuse");
    const float w = box ? 1 : s->view_w, h = box ? 1 : s->view_h;
    matrix m = s->m;
    if (box && j->point_count) {
        float left = j->points[0].x, right = left, top = j->points[0].y, bottom = top;
        for (uint32_t i = 1; i < j->point_count; i++) {
            left = smaller(left, j->points[i].x);
            right = larger(right, j->points[i].x);
            top = smaller(top, j->points[i].y);
            bottom = larger(bottom, j->points[i].y);
        }
        const matrix k = { larger(right - left, 1e-3f), 0, 0, larger(bottom - top, 1e-3f), left, top };
        m = product(&m, &k);
    }
    if (turn.t) {
        const matrix k = transform_read(turn);
        m = product(&m, &k);
    }
    matrix k;
    if (radial) {
        const float cx = size_of(x[4], w, w / 2), cy = size_of(x[5], h, h / 2), r = size_of(x[6], (w + h) / 2, (w + h) / 4);
        k = (matrix){ larger(r, 1e-6f), 0, 0, larger(r, 1e-6f), cx, cy };
    } else {
        const float x1 = size_of(x[0], w, 0), y1 = size_of(x[1], h, 0), x2 = size_of(x[2], w, w), y2 = size_of(x[3], h, 0);
        k = (matrix){ x2 - x1, y2 - y1, y1 - y2, x2 - x1, x1, y1 };
    }
    m = product(&m, &k);
    if (!inverse(&m)) {
        for (int i = 0; i < STOPS; i++)
            g->colour[i] = colour;
        m = (matrix){ 0, 0, 0, 0, 0, 0 };
    }
    g->back = m;
    g->radial = radial;
    g->reflect = span_is(spread, "reflect");
    g->repeat = span_is(spread, "repeat");
    return true;
}

static void shape_paint(job *j, const state *s, bool stroke)
{
    const paint *p = stroke ? &s->stroke : &s->fill;
    const float alpha = s->alpha * (stroke ? s->stroke_alpha : s->fill_alpha);
    if (p->kind == PAINT_NONE || alpha <= 0 || !j->point_count || (stroke && s->width <= 0))
        return;
    colours_of *g = NULL;
    if (p->kind == PAINT_OTHER) {
        g = (colours_of *)malloc(sizeof(colours_of));
        if (!g || !colours_read(j, s, p->id, alpha, g)) {
            free(g);
            return;
        }
    }
    if (edges_open(j)) {
        if (stroke)
            stroke_edges(j, s);
        else
            fill_edges(j, &s->m);
        edges_fill(j, !stroke && s->even_odd,
                   with_alpha(p->kind == PAINT_CURRENT ? s->current : p->colour, alpha), g);
    }
    free(g);
}

/* --------------------------------------------------------------- the elements */

/* From the box of the drawing to the room there is for it */
static void view_set(const job *j, state *s, float x, float y, float w, float h)
{
    span box = attr_of(j, "viewbox"), how = attr_of(j, "preserveaspectratio");
    float v[4];
    matrix m = { 1, 0, 0, 1, x, y };
    s->view_w = w;
    s->view_h = h;
    if (numbers(&box, v, 4) && v[2] > 0 && v[3] > 0) {
        float kx = w / v[2], ky = h / v[3];
        span_trim(&how);
        if (!(how.n >= 4 && !memcmp(how.t, "none", 4))) {
            const bool slice = how.n > 5 && span_is((span){ how.t + how.n - 5, 5 }, "slice");
            const float k = slice ? larger(kx, ky) : smaller(kx, ky);
            const char *const at = how.n >= 8 ? how.t : "xMidYMid";
            const float px = at[2] == 'i' && at[3] == 'n' ? 0 : at[2] == 'a' ? 1 : 0.5f,
                        py = at[6] == 'i' && at[7] == 'n' ? 0 : at[6] == 'a' ? 1 : 0.5f;
            kx = ky = k;
            x += (w - v[2] * k) * px;
            y += (h - v[3] * k) * py;
        }
        m = (matrix){ kx, 0, 0, ky, x - v[0] * kx, y - v[1] * ky };
        s->view_w = v[2];
        s->view_h = v[3];
    }
    s->m = product(&s->m, &m);
}

/* One element with all that is in it, from its '<'. What comes after it, or
 * NULL. used: it stands in the place of a <use>. */
static const char *element(job *j, const char *t, const state *up, int deep, const attr *used)
{
    static const char *const silent[] = {
        "defs", "clippath", "mask", "symbol", "marker", "pattern", "lineargradient", "radialgradient",
        "filter", "title", "desc", "metadata", "style", "script", "foreignobject", "text", "image",
        "animate", "animatetransform", "set", "font", "sodipodi:namedview"
    };
    bool closed;
    if (!(t = tag_read(j, t, &closed)))
        return NULL;
    bool quiet = deep >= DEEP;
    for (unsigned i = 0; i < sizeof(silent) / sizeof(silent[0]) && !quiet; i++)
        quiet = span_is(j->tag, silent[i]);
    if (quiet && used && span_is(j->tag, "symbol"))
        quiet = false;
    state s = *up;
    if (!quiet) {
        look(j, &s, up);
        quiet = (s.hidden & 2) != 0;
    }
    if (quiet)
        return closed ? t : beyond_element(t, j->end);
    if (span_is(j->tag, "svg") || span_is(j->tag, "symbol")) {
        float w = size_of(attr_of(j, "width"), up->view_w, up->view_w),
              h = size_of(attr_of(j, "height"), up->view_h, up->view_h);
        if (used) {
            w = size_of(used[0].value, up->view_w, w);
            h = size_of(used[1].value, up->view_h, h);
        }
        if (deep)
            view_set(j, &s, size_of(attr_of(j, "x"), up->view_w, 0), size_of(attr_of(j, "y"), up->view_h, 0), w, h);
        else
            view_set(j, &s, 0, 0, up->view_w, up->view_h);
    } else if (span_is(j->tag, "use")) {
        const float x = size_of(attr_of(j, "x"), s.view_w, 0), y = size_of(attr_of(j, "y"), s.view_h, 0);
        const attr size[2] = { { { "width", 5 }, attr_of(j, "width") }, { { "height", 6 }, attr_of(j, "height") } };
        const matrix m = { 1, 0, 0, 1, x, y };
        span id = href_of(j);
        if (id.n && *id.t == '#') {
            id.t++;
            id.n--;
            const char *const there = by_id(j, id);
            s.m = product(&s.m, &m);
            /* One that is in itself ends where it is too deep */
            if (there && j->uses++ < 5000)
                element(j, there, &s, deep + 4, size);
        }
        return closed ? t : beyond_element(t, j->end);
    } else if (shape_read(j, &s)) {
        if (!(s.hidden & 1)) {
            shape_paint(j, &s, false);
            shape_paint(j, &s, true);
        }
        return closed ? t : beyond_element(t, j->end);
    }
    /* A group, a link, something unknown */
    while (!closed && !j->failed && (t = next_tag(t, j->end)) != NULL) {
        if (t[1] == '/')
            return past(t, j->end, ">");
        if (!(t = element(j, t, &s, deep + 1, NULL)))
            break;
    }
    return t;
}

/* The <svg> of the file */
static const char *first_svg(job *j)
{
    bool closed;
    for (const char *t = j->text; (t = next_tag(t, j->end)) != NULL; ) {
        const char *const at = t;
        if (!(t = tag_read(j, t, &closed)))
            return NULL;
        if (span_is(j->tag, "svg"))
            return at;
    }
    return NULL;
}

bool svg_is(const uint8_t *data, uint32_t len)
{
    job *j = (job *)calloc(1, sizeof(job));
    if (!j)
        return false;
    j->text = (const char *)data;
    j->end = j->text + (len < 4000 ? len : 4000);
    const char *t = next_tag(j->text, j->end);
    const bool good = t && t - j->text < 3000 && j->end - t > 4 &&
                      (!memcmp(t + 1, "svg", 3) || (j->end - t > 8 && !memcmp(t + 1, "svg:svg", 7)));
    free(j);
    return good;
}

/* What it says itself: 0 if it does not; ratio: width / height, or 0 */
bool svg_size(const char *text, uint32_t len, int *w, int *h, float *ratio)
{
    job *j = (job *)calloc(1, sizeof(job));
    *w = *h = 0;
    *ratio = 0;
    if (!j)
        return false;
    j->text = text;
    j->end = text + len;
    const bool good = first_svg(j) != NULL;
    if (good) {
        const span sw = attr_of(j, "width"), sh = attr_of(j, "height");
        span box = attr_of(j, "viewbox");
        float v[4];
        if (sw.n && sw.t[sw.n - 1] != '%')
            *w = (int)(within(size_of(sw, 0, 0), 0, 16000) + 0.5f);
        if (sh.n && sh.t[sh.n - 1] != '%')
            *h = (int)(within(size_of(sh, 0, 0), 0, 16000) + 0.5f);
        if (numbers(&box, v, 4) && v[2] > 0 && v[3] > 0)
            *ratio = v[2] / v[3];
        else if (*w && *h)
            *ratio = (float)*w / (float)*h;
    }
    free(j);
    return good;
}

/* rgba: w * h * 4 bytes, all 0. current: the colour of the text around it.
 * False: there was not enough memory, or the user has stopped it. */
bool svg_draw(const char *text, uint32_t len, int w, int h, COLORREF current, uint8_t *rgba)
{
    job *j = (job *)calloc(1, sizeof(job));
    bool good = false;
    if (!j)
        return false;
    j->text = text;
    j->end = text + len;
    j->rgba = rgba;
    j->w = w;
    j->h = h;
    j->start = (int32_t *)malloc((uint32_t)h * sizeof(int32_t));
    j->cover = (int32_t *)calloc(2 * ((uint32_t)w + 2), sizeof(int32_t));
    if (j->start && j->cover) {
        overview(j);
        const char *const t = first_svg(j);
        state s = {
            .m = { 1, 0, 0, 1, 0, 0 }, .fill = { .kind = PAINT_COLOUR }, .fill_alpha = 1, .stroke_alpha = 1,
            .alpha = 1, .width = 1, .miter = 4, .current = current & 0xFFFFFFu,
            .view_w = (float)w, .view_h = (float)h
        };
        if (t)
            element(j, t, &s, 0, NULL);
        good = t && !j->failed;
    }
    free(j->ids);
    free(j->rules);
    free(j->points);
    free(j->edges);
    free(j->active);
    free(j->start);
    free(j->cover);
    free(j);
    return good;
}
