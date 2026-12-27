/*
 * page.c - a page of WINWEB.EXE: its tree.
 *
 * The reader of tags (dos_net.h) gives tags and characters; here they become
 * a tree of elements, with all their attributes, as scripts want to see it.
 * style.c says how each of them looks, layout.c gives them places.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include "page.h"

#define TAG_ROOM    32768u      /* for the attributes of one tag */

/* ---------------------------------------------------------------- the names */

static const char *const known_names[] = {
    "",
#define NAME(id, text) text,
#include "names.h"
#undef NAME
};

static unsigned name_hash(const char *t, uint32_t len)
{
    uint32_t h = len;
    while (len--)
        h = h * 31 + (uint8_t)*t++;
    return (h ^ h >> 10) & 1023;
}

name name_find(const page *p, const char *t, uint32_t len)
{
    for (uint32_t i = p->names.bucket[name_hash(t, len)]; i; i = p->names.next[i])
        if (!strncmp(p->names.text[i], t, len) && !p->names.text[i][len])
            return (name)i;
    return 0;
}

static name name_add(page *p, const char *t, unsigned at)
{
    name_table *n = &p->names;
    if (n->count == n->room) {
        const uint32_t room = n->room * 2;
        if (room > 65536)
            return 0;
        const char **text = (const char **)pool_resize(p->mem, n->text, room * sizeof(char *));
        if (text)
            n->text = text;
        uint16_t *next = (uint16_t *)pool_resize(p->mem, n->next, room * sizeof(uint16_t));
        if (next)
            n->next = next;
        if (!text || !next)
            return 0;
        n->room = room;
    }
    const uint32_t i = n->count++;
    n->text[i] = t;
    n->next[i] = n->bucket[at];
    n->bucket[at] = (uint16_t)i;
    return (name)i;
}

name name_get(page *p, const char *t, uint32_t len)
{
    const name n = len ? name_find(p, t, len) : 0;
    if (n || !len)
        return n;
    const char *own = keep(p, t, len);
    return own ? name_add(p, own, name_hash(t, len)) : 0;
}

static bool names_make(page *p)
{
    p->names.room = 512;
    p->names.text = (const char **)pool_get(p->mem, 512 * sizeof(char *));
    p->names.next = (uint16_t *)pool_get(p->mem, 512 * sizeof(uint16_t));
    if (!p->names.text || !p->names.next)
        return false;
    p->names.text[0] = "";
    p->names.count = 1;
    for (int i = 1; i < N_KNOWN; i++)
        name_add(p, known_names[i], name_hash(known_names[i], (uint32_t)strlen(known_names[i])));
    return true;
}

/* ---------------------------------------------------------------- the memory */

char *keep(page *p, const char *t, uint32_t len)
{
    char *to = (char *)pool_get(p->mem, len + 1);
    if (!to) {
        p->full = true;
        return NULL;
    }
    memcpy(to, t, len);
    to[len] = 0;
    return to;
}

extra *extra_of(page *p, node *n)
{
    if (!n->x) {
        n->x = (extra *)pool_clear(p->mem, sizeof(extra));
        if (!n->x)
            p->full = true;
    }
    return n->x;
}

/* The list of places may still lead to it: it goes when there is another list */
void bury(page *p, void *memory)
{
    if (!memory)
        return;
    if (p->graves == p->grave_room && p->count) {
        const uint32_t room = p->grave_room * 2 + 64;
        void **more = (void **)pool_resize(p->mem, p->grave, room * sizeof(void *));
        if (more) {
            p->grave = more;
            p->grave_room = room;
        } else {
            p->count = 0;               /* nothing is shown then */
            graves_clear(p);
        }
    }
    if (!p->count || p->graves == p->grave_room)
        pool_put(p->mem, memory);
    else
        p->grave[p->graves++] = memory;
}

void graves_clear(page *p)
{
    while (p->graves)
        pool_put(p->mem, p->grave[--p->graves]);
}

bool blank(char c) { return c == ' ' || (c >= 9 && c <= 13); }

/* ------------------------------------------------------------------ the tree */

node *next_node(const node *top, const node *n)
{
    return n->first ? n->first : next_beyond(top, n);
}

node *next_beyond(const node *top, const node *n)
{
    while (n && n != top && !n->next)
        n = n->parent;
    return n && n != top ? n->next : NULL;
}

bool in_document(const node *n) { return (n->flags & F_IN) != 0; }

node *node_new(page *p, uint8_t type, name name)
{
    node *n = (node *)pool_clear(p->mem, sizeof(node));
    if (!n) {
        p->full = true;
        return NULL;
    }
    n->type = type;
    n->name = name;
    n->page = p;
    n->flags = F_RESTYLE;
    if (type != ELEMENT)
        return n;
    if (strchr(name_text(p, name), '-'))
        n->flags |= F_SPLIT;
    switch (name) {
    case N_input: case N_textarea: case N_select: case N_button: case N_option: {
        extra *x = extra_of(p, n);
        field *f = x ? (field *)pool_clear(p->mem, sizeof(field)) : NULL;
        if (!f)
            break;
        x->f = f;
        f->n = n;
        field_update(p, n);
        break;
    }
    case N_img: case N_svg: {
        extra *x = extra_of(p, n);
        if (x)
            x->img = (image *)pool_clear(p->mem, sizeof(image));
        break;
    }
    default:
        break;
    }
    return n;
}

node *text_new(page *p, uint8_t type, const char *t, uint32_t len)
{
    node *n = node_new(p, type, 0);
    if (!n)
        return NULL;
    n->text = keep(p, t, len);
    if (!n->text) {
        pool_put(p->mem, n);
        return NULL;
    }
    n->len = len;
    return n;
}

void shown_drop(page *p, node *n)
{
    if (n->shown && n->shown != n->text) {
        if (n->flags & F_PLACED)
            bury(p, n->shown);
        else
            pool_put(p->mem, n->shown);
    }
    n->shown = NULL;
}

void field_clear(page *p, field *f)
{
    pool_put(p->mem, f->value);
    pool_put(p->mem, f->initial);
    while (f->options) {
        option *o = f->options;
        f->options = o->next;
        pool_put(p->mem, o->text);
        pool_put(p->mem, o);
    }
    f->value = f->initial = NULL;
}

/* ::before or ::after */
void pseudo_drop(page *p, node **at)
{
    node *n = *at;
    if (!n)
        return;
    *at = NULL;
    n->parent = NULL;
    n->flags &= (uint8_t)~F_IN;
    node_drop(p, n);
}

static void parser_leaves(page *p, const node *n);

/* One node, without those in it */
static void node_free(page *p, node *n)
{
    if (p->in)
        parser_leaves(p, n);
    if (p->focus == n)
        p->focus = NULL;
    if (p->edited == n)
        p->edited = NULL;
    if (n->type == ELEMENT) {
        for (int i = 0; i < n->attribute_count; i++)
            pool_put(p->mem, n->attributes[i].value);
        pool_put(p->mem, n->attributes);
        pool_put(p->mem, n->names);
        if (n->x) {
            if (n->x->img && n->name == N_svg)
                pool_put(p->mem, (char *)n->x->img->src);
            pool_put(p->mem, n->x->img);
            if (n->x->f)
                field_clear(p, n->x->f);
            pool_put(p->mem, n->x->f);
            pseudo_drop(p, &n->x->before);
            pseudo_drop(p, &n->x->after);
            pseudo_drop(p, &n->x->label);
            pool_put(p->mem, n->x);
        }
        n->x = NULL;
        n->attributes = NULL;
        n->names = NULL;
        n->attribute_count = n->name_count = 0;
    } else if (n->type == TEXT || n->type == COMMENT) {
        shown_drop(p, n);
        if (n->flags & F_PLACED)
            bury(p, n->text);
        else
            pool_put(p->mem, n->text);
        n->text = NULL;
        n->len = 0;
    }
    n->first = n->last = n->parent = NULL;
    if (n->js)
        js_lost(p, n);
    if (n->flags & F_PLACED)
        bury(p, n);
    else
        pool_put(p->mem, n);
}

void node_drop(page *p, node *n)
{
    if (n->parent || n->js || n->flags & (F_IN | F_DEAD))
        return;
    /* What scripts have of a tree hangs together, script.c: without the node at
     * its top they have none */
    for (node *at = n; at; ) {
        while (at->first)
            at = at->first;
        node *const up = at == n ? NULL : at->parent;
        if (up) {
            up->first = at->next;
            if (at->next)
                at->next->prev = NULL;
        }
        if (at == p->html || at == p->head || at == p->body)
            at->parent = at->next = at->prev = at->last = NULL;     /* the page has them always */
        else
            node_free(p, at);
        at = up;
    }
}

/* All that has been measured around it is wrong */
void touch(page *p, node *n)
{
    if (is(n, N_textarea) && n->x && n->x->f) {
        pool_put(p->mem, n->x->f->initial);
        n->x->f->initial = NULL;
    }
    for (; n; n = n->parent)
        if (n->type == ELEMENT && n->x)
            n->x->measured = 0;
    p->changed = true;
    p->changes++;
}

/* <iframe>, <frame>: it is in the document. Not in a <template>. */
static void frame_in(page *p, node *n)
{
    extra *const x = extra_of(p, n);
    for (const node *m = n; m; m = m->parent)
        if (is(m, N_template))
            return;
    if (x && !x->frame)
        x->frame = host_frame(p, n);
}

static void frame_out(node *n)
{
    if (n->x && n->x->frame)
        host_frame_gone(n->x->frame);
    if (n->x)
        n->x->frame = NULL;
}

/* It has come into the document, or left it, with all that is in it */
static void arrive(page *p, node *top, bool in)
{
    for (node *n = top; n; n = next_node(top, n)) {
        if (in)
            n->flags |= F_IN;
        else
            n->flags &= (uint8_t)~F_IN;
        if (n == top && n->type == TEXT && is(n->parent, N_style))
            element_sheets(p, n->parent);
        if (n->type != ELEMENT)
            continue;
        if (!in && p->focus == n)
            p->focus = NULL;
        if (!in && p->edited == n)
            p->edited = NULL;
        if (n->name == N_style || n->name == N_link)
            element_sheets(p, n);
        else if ((n->name == N_img || n->name == N_svg) && in)
            p->pictures_new = true;
        else if ((n->name == N_iframe || n->name == N_frame) && in)
            frame_in(p, n);
        else if (n->name == N_iframe || n->name == N_frame)
            frame_out(n);
        else if (n->name == N_base && in && !p->base_target && attribute_get(n, N_target))
            p->base_target = keep(p, attribute_get(n, N_target), (uint32_t)strlen(attribute_get(n, N_target)));
        if (n->name == N_base && in && !p->base && attribute_get(n, N_href))
            p->base = keep(p, attribute_get(n, N_href), (uint32_t)strlen(attribute_get(n, N_href)));
    }
    if (!in)
        memset(p->ids, 0, sizeof(p->ids));
}

static void link_in(page *p, node *parent, node *n, node *before)
{
    n->parent = parent;
    n->next = before;
    n->prev = before ? before->prev : parent->last;
    if (n->prev)
        n->prev->next = n;
    else
        parent->first = n;
    if (before)
        before->prev = n;
    else
        parent->last = n;
    if (p->js)
        js_link(p, n);
}

void node_insert(page *p, node *parent, node *n, node *before)
{
    if (n->type == FRAGMENT) {
        while (n->first)
            node_insert(p, parent, n->first, before);
        return;
    }
    if (n == before)
        before = n->next;
    if (n->parent)
        node_remove(p, n);
    link_in(p, parent, n, before);
    if (parent->flags & F_IN) {
        arrive(p, n, true);
        restyle(p, n);
        restyle_around(p, n);
    } else {
        n->flags |= F_RESTYLE;
    }
    touch(p, parent);
    if (p->drawings)
        drawing_stale(p, parent);
    if (p->js) {
        js_children(p, parent, n, NULL, before);
        if (parent->flags & F_IN)
            js_inserted(p, n);
    }
}

void node_remove(page *p, node *n)
{
    node *const parent = n->parent, *const next = n->next;
    const bool in = (n->flags & F_IN) != 0;
    if (!parent)
        return;
    if (p->js && in)
        js_removing(p, n);
    if (n->prev)
        n->prev->next = n->next;
    else
        parent->first = n->next;
    if (n->next)
        n->next->prev = n->prev;
    else
        parent->last = n->prev;
    n->next = n->prev = NULL;
    if (in) {
        arrive(p, n, false);
        restyle_around(p, parent->first ? parent->first : parent);
    }
    touch(p, parent);
    if (p->drawings)
        drawing_stale(p, parent);
    if (p->js) {
        js_children(p, parent, NULL, n, next);
        js_unlink(p, n);
    }
    n->parent = NULL;
}

node *node_copy(page *p, const node *from, bool deep)
{
    node *top = NULL, *to = NULL;
    for (const node *n = from; n; ) {
        node *c = n->type == TEXT || n->type == COMMENT ? text_new(p, n->type, n->text, n->len) :
                  node_new(p, n->type, n->name);
        if (!c)
            return top;
        c->flags |= F_NEW;
        if (n->type == ELEMENT)
            for (int i = 0; i < n->attribute_count; i++)
                attribute_set(p, c, n->attributes[i].name, n->attributes[i].value);
        c->flags &= (uint8_t)~F_NEW;
        if (!top)
            top = c;
        else
            link_in(p, to, c, NULL);
        if (!deep)
            break;
        if (n->first) {
            n = n->first;
            to = c;
            continue;
        }
        while (n != from && !n->next) {
            n = n->parent;
            to = to->parent;
        }
        n = n == from ? NULL : n->next;
    }
    return top;
}

/* Scripts have had `from`: now it is `to` that they have */
static void hand_over(node *from, node *to)
{
    if (from->js)
        js_hand_over(from, to);
}

node *node_bring(page *p, node *from)
{
    page *const old = from->page;
    node *top = NULL, *to = NULL;
    for (const node *n = from; n; ) {
        node *c = n->type == TEXT || n->type == COMMENT ? text_new(p, n->type, n->text, n->len) :
                  node_new(p, n->type, n->type == ELEMENT ? name_get(p, name_text(old, n->name),
                                                                     (uint32_t)strlen(name_text(old, n->name))) : 0);
        if (!c) {
            if (top)
                node_drop(p, top);
            return NULL;
        }
        c->flags |= F_NEW;
        for (int i = 0; n->type == ELEMENT && i < n->attribute_count; i++) {
            const char *what = name_text(old, n->attributes[i].name);
            attribute_set(p, c, name_get(p, what, (uint32_t)strlen(what)), n->attributes[i].value);
        }
        c->flags &= (uint8_t)~F_NEW;
        if (n->type == ELEMENT && n->x && extra_of(p, c)) {
            c->x->ran = n->x->ran;
            if (n->x->f && c->x->f) {
                c->x->f->on = n->x->f->on;
                c->x->f->touched = n->x->f->touched;
                if (n->x->f->value)
                    field_set(p, c->x->f, n->x->f->value);
            }
        }
        if (is(c, N_svg))
            p->drawings = true;
        if (!top)
            top = c;
        else
            link_in(p, to, c, NULL);
        if (n->first) {
            n = n->first;
            to = c;
            continue;
        }
        while (n != from && !n->next) {
            n = n->parent;
            to = to->parent;
        }
        n = n == from ? NULL : n->next;
    }
    for (node *a = from, *b = top; a && b; a = next_node(from, a), b = next_node(top, b))
        hand_over(a, b);
    node_drop(old, from);
    return top;
}

void text_set(page *p, node *n, const char *t, uint32_t len)
{
    char *to = keep(p, t, len);
    if (!to)
        return;
    shown_drop(p, n);
    if (n->flags & F_PLACED)
        bury(p, n->text);
    else
        pool_put(p->mem, n->text);
    n->text = to;
    n->len = len;
    if (n->type == TEXT && n->parent) {
        if (is(n->parent, N_style) && n->flags & F_IN)
            element_sheets(p, n->parent);
        touch(p, n->parent);
    }
    if (p->js)
        js_text(p, n);
}

/* ------------------------------------------------------------ the attributes */

const char *attribute_get(const node *n, name what)
{
    for (int i = 0; i < n->attribute_count; i++)
        if (n->attributes[i].name == what)
            return n->attributes[i].value;
    return NULL;
}

/* The id and the classes as numbers: the id first, or 0 */
static void names_update(page *p, node *n)
{
    name found[256];
    int count = 1;
    const char *id = attribute_get(n, N_id), *t = attribute_get(n, N_class);
    found[0] = id ? name_get(p, id, (uint32_t)strlen(id)) : 0;
    while (t && *t) {
        while (blank(*t))
            t++;
        uint32_t len = 0;
        while (t[len] && !blank(t[len]))
            len++;
        if (len && count < 255 && (found[count] = name_get(p, t, len)) != 0)
            count++;
        t += len;
    }
    if (count == 1 && !found[0])
        count = 0;
    if (count > n->name_count) {
        name *more = (name *)pool_get(p->mem, (size_t)count * sizeof(name));
        if (!more)
            return;
        pool_put(p->mem, n->names);
        n->names = more;
    }
    n->name_count = (uint8_t)count;
    if (count)
        memcpy(n->names, found, (size_t)count * sizeof(name));
}

bool has_class(const node *n, name what)
{
    for (int i = 1; i < n->name_count; i++)
        if (n->names[i] == what)
            return true;
    return false;
}

node *node_by_id(page *p, name id)
{
    node **const at = &p->ids[id & 63];
    if (!id)
        return NULL;
    if (*at && (*at)->flags & F_IN && (*at)->name_count && (*at)->names[0] == id)
        return *at;
    for (node *n = p->root; n; n = next_node(p->root, n))
        if (n->type == ELEMENT && n->name_count && n->names[0] == id) {
            *at = n;
            return n;
        }
    return NULL;
}

/* What the attribute means besides the style */
static void attribute_changed(page *p, node *n, name what)
{
    if (what == N_id || what == N_class) {
        names_update(p, n);
        p->changes++;                   /* getElementsByClassName() */
        if (what == N_id)
            memset(p->ids, 0, sizeof(p->ids));
    }
    if (n->x && n->x->f)
        field_update(p, n);
    if (n->x && n->x->img && (what == N_src || what == N_data_src || what == N_srcset)) {
        n->x->img->pic = NULL;
        p->pictures_new = true;
    }
    if (p->drawings)
        drawing_stale(p, n);
    if ((n->name == N_iframe || n->name == N_frame) && n->flags & F_IN && (what == N_src || what == N_srcdoc)) {
        if (n->x && n->x->frame)
            host_frame_changed(n->x->frame);
        else
            frame_in(p, n);
    }
    if (n->flags & F_IN) {
        if (n->name == N_link)
            element_sheets(p, n);
        if (style_cares(p, what)) {
            restyle(p, n);
            restyle_around(p, n);
            p->changed = true;
        }
    }
}

bool attribute_set(page *p, node *n, name what, const char *value)
{
    const uint32_t len = (uint32_t)strlen(value);
    int i = 0;
    while (i < n->attribute_count && n->attributes[i].name != what)
        i++;
    if (i < n->attribute_count && !strcmp(n->attributes[i].value, value)) {
        if (p->js)
            js_attribute(p, n, what, value);
        return true;
    }
    if (i == n->attribute_room) {
        const int room = i ? SMALLER(i * 2, 255) : 3;
        attribute *more = i >= 255 ? NULL :
                          (attribute *)pool_resize(p->mem, n->attributes, (size_t)room * sizeof(attribute));
        if (!more)
            return false;
        n->attributes = more;
        n->attribute_room = (uint8_t)room;
    }
    char *to = keep(p, value, len), *old = NULL;
    if (!to)
        return false;
    if (i < n->attribute_count)
        old = n->attributes[i].value;
    else
        n->attribute_count++;
    n->attributes[i].name = what;
    n->attributes[i].value = to;
    attribute_changed(p, n, what);
    if (p->js)
        js_attribute(p, n, what, old);
    pool_put(p->mem, old);
    return true;
}

void attribute_remove(page *p, node *n, name what)
{
    for (int i = 0; i < n->attribute_count; i++)
        if (n->attributes[i].name == what) {
            char *old = n->attributes[i].value;
            n->attribute_count--;
            memmove(&n->attributes[i], &n->attributes[i + 1],
                    (size_t)(n->attribute_count - i) * sizeof(attribute));
            attribute_changed(p, n, what);
            if (p->js)
                js_attribute(p, n, what, old);
            pool_put(p->mem, old);
            return;
        }
}

/* ------------------------------------------------- from HTML to the elements */

enum { ENDLESS = 1, BLOCK = 2, HEAD = 4 };      /* ENDLESS: <br> has no end */

static const uint8_t kinds[N_KNOWN] = {
    [N_area] = ENDLESS, [N_base] = ENDLESS | HEAD, [N_basefont] = ENDLESS, [N_br] = ENDLESS, [N_col] = ENDLESS,
    [N_embed] = ENDLESS, [N_frame] = ENDLESS, [N_hr] = ENDLESS | BLOCK, [N_img] = ENDLESS, [N_input] = ENDLESS,
    [N_link] = ENDLESS | HEAD, [N_meta] = ENDLESS | HEAD, [N_param] = ENDLESS, [N_source] = ENDLESS,
    [N_track] = ENDLESS, [N_wbr] = ENDLESS,
    [N_script] = HEAD, [N_style] = HEAD, [N_title] = HEAD, [N_template] = HEAD, [N_noscript] = HEAD,
    [N_address] = BLOCK, [N_article] = BLOCK, [N_aside] = BLOCK, [N_blockquote] = BLOCK,
    [N_center] = BLOCK, [N_dd] = BLOCK, [N_details] = BLOCK, [N_dialog] = BLOCK, [N_dir] = BLOCK,
    [N_div] = BLOCK, [N_dl] = BLOCK, [N_dt] = BLOCK, [N_fieldset] = BLOCK, [N_figcaption] = BLOCK,
    [N_figure] = BLOCK, [N_footer] = BLOCK, [N_form] = BLOCK, [N_h1] = BLOCK, [N_h2] = BLOCK,
    [N_h3] = BLOCK, [N_h4] = BLOCK, [N_h5] = BLOCK, [N_h6] = BLOCK, [N_header] = BLOCK,
    [N_hgroup] = BLOCK, [N_li] = BLOCK, [N_main] = BLOCK, [N_menu] = BLOCK, [N_nav] = BLOCK,
    [N_ol] = BLOCK, [N_p] = BLOCK, [N_pre] = BLOCK, [N_search] = BLOCK, [N_section] = BLOCK,
    [N_summary] = BLOCK, [N_table] = BLOCK, [N_ul] = BLOCK, [N_xmp] = BLOCK
};

typedef struct parser {
    page *p;
    dos_net_html *html;
    node *root;                 /* of a piece of HTML, or NULL: this is the page */
    node *now;                  /* the open element */
    int depth;
    char *text;                 /* so far */
    uint32_t used, room;
    bool first;                 /* a new line here belongs to the tag: <pre> */
    bool raw;                   /* it is a script or a style sheet */
    bool in_comment;
    bool drawing;               /* the piece of HTML is for one */
    uint8_t doctype;            /* so much of "<!DOCTYPE" has been seen */
    uint32_t form;              /* the number of the open one */
} parser;

/* A script has thrown away what the rest of the page belongs into */
static void parser_leaves(page *p, const node *n)
{
    if (p->in->now != n)
        return;
    p->in->now = p->body;
    p->in->depth = 0;
    for (const node *up = p->body; up->parent; up = up->parent)
        p->in->depth++;
}

static bool in_table(const node *n)
{
    return n->type == ELEMENT && (n->name == N_table || n->name == N_tr || n->name == N_tbody ||
                                  n->name == N_thead || n->name == N_tfoot);
}

static bool is_section(const node *n) { return is(n, N_tbody) || is(n, N_thead) || is(n, N_tfoot); }
static bool is_cell(const node *n) { return is(n, N_td) || is(n, N_th); }

/* The element that is open around this one. What stands in a table without
 * being a part of it goes before the table: after its end the table goes on. */
static node *around(const node *n)
{
    return n->type == ELEMENT && n->next && is(n->next, N_table) && n->flags & F_ASIDE ? n->next :
           n->parent;
}

static void add_node(parser *r, node *n)
{
    node *parent = r->now, *before = NULL;
    if (in_table(parent) && !(n->type == ELEMENT && (in_table(n) || is_cell(n) || n->name == N_caption ||
        n->name == N_col || n->name == N_colgroup || n->name == N_form || n->name == N_script ||
        n->name == N_style || n->name == N_template)) && n->type != COMMENT) {
        node *t = parent;
        while (t && !is(t, N_table))
            t = t->parent;
        if (t && t->parent) {
            before = t;
            parent = t->parent;
            n->flags |= F_ASIDE;
        }
    }
    node_insert(r->p, parent, n, before);
}

static void end_text(parser *r)
{
    if (!r->used)
        return;
    const uint32_t len = r->used;
    bool empty = true;
    r->used = 0;
    for (uint32_t i = 0; i < len && empty; i++)
        empty = blank(r->text[i]);
    if (empty && (in_table(r->now) || r->now == r->p->head || r->now == r->p->html))
        return;
    node *n = text_new(r->p, TEXT, r->text, len);
    if (n)
        add_node(r, n);
}

static void put_char(parser *r, uint32_t c)
{
    if (r->used + 5 > r->room) {
        /* A script may have any length; a text is cut in pieces */
        const uint32_t room = r->room ? r->room * 2 : 1024;
        char *more = !r->raw && room > 32768 ? NULL : (char *)pool_resize(r->p->mem, r->text, room);
        if (more) {
            r->text = more;
            r->room = room;
        } else {
            r->p->full = r->p->full || r->raw;
            if (r->raw)
                return;
            end_text(r);
            if (!r->room)
                return;
        }
    }
    r->used = (uint32_t)(net->utf8_put(r->text + r->used, c) - r->text);
}

/* `to` is the open element then */
static void close_to(parser *r, node *to)
{
    end_text(r);
    while (r->now != to && around(r->now) && r->now != r->root) {
        r->now = around(r->now);
        r->depth--;
    }
}

/* Through what an end does not reach */
static bool is_border(const parser *r, const node *n)
{
    return n == r->root || n->type != ELEMENT || is_cell(n) || n->name == N_table ||
           n->name == N_body || n->name == N_caption || n->name == N_template;
}

static node *open_one(const parser *r, name a, name b, bool in_cell)
{
    for (node *n = r->now; n; n = around(n)) {
        if (n->type == ELEMENT && (n->name == a || n->name == b) && n != r->root)
            return n;
        if (is_border(r, n) && (in_cell || !is_cell(n)))
            break;
    }
    return NULL;
}

static bool close_one(parser *r, name a, name b, bool in_cell)
{
    node *n = open_one(r, a, b, in_cell);
    if (n)
        close_to(r, around(n));
    return n != NULL;
}

static void attributes_take(parser *r, node *n, bool only_new)
{
    page *p = r->p;
    uint32_t size, at = 0;
    const char *all = net->html_attributes(r->html, &size);
    while (at < size) {
        const char *key = all + at;
        const uint32_t len = (uint32_t)strlen(key);
        const char *value = key + len + 1;
        const name what = name_get(p, key, len);
        if (what && !(only_new && attribute_get(n, what)))
            attribute_set(p, n, what, value);
        at += len + (uint32_t)strlen(value) + 2;
    }
}

static bool in_drawing(const parser *r)
{
    if (r->drawing)
        return true;
    for (const node *n = r->p->drawings ? r->now : NULL; n; n = n->parent)
        if (is(n, N_svg))
            return true;
    return false;
}

static node *enter(parser *r, name tag, bool with_attributes)
{
    node *n = r->p->full ? NULL : node_new(r->p, ELEMENT, tag);
    if (!n)
        return NULL;
    if (with_attributes) {
        n->flags |= F_NEW;
        attributes_take(r, n, false);
        n->flags &= (uint8_t)~F_NEW;
    }
    if (tag == N_form && extra_of(r->p, n))
        r->form = ++r->p->forms;
    if (n->x)
        n->x->form = r->form;
    add_node(r, n);
    if (!(tag < N_KNOWN && kinds[tag] & ENDLESS) && r->depth < MAX_DEPTH) {
        r->now = n;
        r->depth++;
    }
    return n;
}

static bool to_body(parser *r)          /* the head has ended */
{
    if (!r->root && (r->now == r->p->head || r->now == r->p->html)) {
        end_text(r);
        r->now = r->p->body;
        r->depth = 2;
        return true;
    }
    return false;
}

static void refresh_read(page *p, const char *content)
{
    if (p->refresh)
        return;
    p->refresh_seconds = 0;
    while (blank(*content))
        content++;
    for (const char *t = content; *t >= '0' && *t <= '9' && p->refresh_seconds < 100000; t++)
        p->refresh_seconds = p->refresh_seconds * 10 + *t - '0';
    const char *url = content + until(content, ";,");
    while (*url == ';' || *url == ',' || blank(*url))
        url++;
    if (find_text(url, "url") != url)
        return;
    for (url += 3; blank(*url) || *url == '='; url++) {}
    const char quote = *url == '\'' || *url == '"' ? *url++ : 0;
    const char end[2] = { quote, 0 };
    p->refresh = keep(p, url, quote ? until(url, end) : (uint32_t)strlen(url));
}

static void start_tag(parser *r, name tag)
{
    page *p = r->p;
    const uint8_t kind = tag < N_KNOWN ? kinds[tag] : 0;
    if (tag != N_svg && in_drawing(r)) {        /* none of the rules counts there */
        const bool closed = net->html_attribute(r->html, "/") != NULL;
        end_text(r);
        node *n = enter(r, tag, true);
        if (n && closed && r->now == n)
            close_to(r, around(n));
        r->raw = n && !closed && (tag == N_style || tag == N_script);
        return;
    }
    switch (tag) {
    case N_html:
        attributes_take(r, p->html, true);
        return;
    case N_head:
        return;
    case N_body:
        if (!r->root) {
            to_body(r);
            attributes_take(r, p->body, true);
        }
        return;
    case N_frameset:
        to_body(r);
        if (host_frames(p) && !r->root) {       /* they take all of the window */
            attribute_set(p, p->body, N_leftmargin, "0");
            attribute_set(p, p->body, N_topmargin, "0");
        }
        break;
    case N_image:
        tag = N_img;
        break;
    case N_noscript:
        if (p->scripts_on) {
            net->html_skip(r->html);
            return;
        }
        break;
    default:
        break;
    }
    if (!(kind & HEAD))
        to_body(r);
    end_text(r);

    node *const select = open_one(r, N_select, N_select, true);
    if (select && tag != N_option && tag != N_optgroup && tag != N_hr && tag != N_script &&
        tag != N_template) {
        if (tag != N_select && tag != N_input && tag != N_textarea && tag != N_button)
            return;
        close_to(r, around(select));
        if (tag == N_select)
            return;
    }
    if (kind & BLOCK)
        close_one(r, N_p, N_p, true);
    switch (tag) {
    case N_a: case N_button: case N_option:
        close_one(r, tag, tag, true);
        break;
    case N_optgroup:
        close_one(r, N_option, N_option, true);
        close_one(r, N_optgroup, N_optgroup, true);
        break;
    case N_h1: case N_h2: case N_h3: case N_h4: case N_h5: case N_h6:
        if (r->now->type == ELEMENT && r->now->name >= N_h1 && r->now->name <= N_h6)
            close_to(r, around(r->now));
        break;
    case N_li:
        for (node *n = r->now; n && !is_border(r, n); n = around(n)) {
            if (is(n, N_li)) {
                close_to(r, around(n));
                break;
            }
            if (is(n, N_ul) || is(n, N_ol) || is(n, N_menu) || is(n, N_dir))
                break;
        }
        break;
    case N_dt: case N_dd:
        for (node *n = r->now; n && !is_border(r, n); n = around(n)) {
            if (is(n, N_dt) || is(n, N_dd)) {
                close_to(r, around(n));
                break;
            }
            if (is(n, N_dl))
                break;
        }
        break;
    case N_table:
        if (in_table(r->now))
            return;                     /* <table><tr><table>: the inner one's rows go on */
        break;
    case N_caption: case N_colgroup: case N_col: case N_tbody: case N_thead: case N_tfoot: {
        node *t = open_one(r, N_table, N_table, false);
        if (t)
            close_to(r, t);
        else if (!r->root)
            return;
        break;
    }
    case N_tr: {
        node *t = open_one(r, N_table, N_table, false), *s = NULL;
        for (node *n = r->now; t && n != t; n = around(n))
            if (is_section(n))
                s = n;
        if (!t && !r->root)
            return;
        if (t)
            close_to(r, s ? s : t);
        else
            close_one(r, N_tr, N_tr, false);
        if (t && !s)
            enter(r, N_tbody, false);
        break;
    }
    case N_td: case N_th: {
        node *t = open_one(r, N_table, N_table, false), *row = NULL, *s = NULL;
        for (node *n = r->now; t && n != t; n = around(n)) {
            if (is(n, N_tr))
                row = n;
            if (is_section(n))
                s = n;
        }
        if (!t && !r->root)
            return;
        if (t && row) {
            close_to(r, row);
        } else if (t) {
            close_to(r, s ? s : t);
            if (!s)
                enter(r, N_tbody, false);
            enter(r, N_tr, false);
        } else {
            close_one(r, N_td, N_th, false);
        }
        break;
    }
    case N_form:
        if (r->form)
            return;                     /* one in another there is not */
        break;
    default:
        break;
    }

    node *n = enter(r, tag, true);
    if (!n)
        return;
    switch (tag) {
    case N_meta: {
        const char *content = attribute_get(n, N_content), *what = attribute_get(n, N_http_equiv);
        if (!r->root && content && what && same_text(what, "refresh"))
            refresh_read(p, content);
        break;
    }
    case N_svg:
        p->drawings = true;
        if (net->html_attribute(r->html, "/"))
            close_to(r, around(n));
        break;
    case N_iframe: case N_object: case N_audio: case N_video: case N_applet:
    case N_noembed: case N_noframes:
        /* What is in them is for those who can do nothing with them */
        net->html_skip(r->html);
        r->now = around(n);
        r->depth--;
        break;
    case N_pre: case N_textarea:
        r->first = true;
        break;
    case N_script: case N_style:
        r->raw = true;
        break;
    default:
        break;
    }
}

static void end_tag(parser *r, name tag)
{
    end_text(r);
    switch (tag) {
    case N_script: case N_style: {
        node *const n = r->now;
        r->raw = false;
        if (r->room > 65536) {          /* so much is needed seldom */
            pool_put(r->p->mem, r->text);
            r->text = NULL;
            r->room = 0;
        }
        if (is(n, tag))
            close_to(r, around(n));
        return;
    }
    case N_head:
        to_body(r);
        return;
    case N_body: case N_html:
        return;
    case N_br:
        enter(r, N_br, false);
        return;
    case N_p:
        if (!close_one(r, N_p, N_p, true) && !in_table(r->now)) {
            to_body(r);
            enter(r, N_p, false);
            close_one(r, N_p, N_p, true);
        }
        return;
    case N_h1: case N_h2: case N_h3: case N_h4: case N_h5: case N_h6:
        for (node *n = r->now; n && !is_border(r, n); n = around(n))
            if (n->name >= N_h1 && n->name <= N_h6) {
                close_to(r, around(n));
                break;
            }
        return;
    case N_form:
        r->form = 0;
        close_one(r, N_form, N_form, true);
        return;
    case N_table: case N_tr: case N_tbody: case N_thead: case N_tfoot: case N_td: case N_th:
    case N_caption:
        for (node *n = r->now; n && n != r->root && n->type == ELEMENT; n = around(n)) {
            if (n->name == tag) {
                close_to(r, around(n));
                break;
            }
            if (n->name == N_table && tag != N_table)
                break;
        }
        return;
    default:
        if (!(tag < N_KNOWN && kinds[tag] & ENDLESS))
            close_one(r, tag, tag, true);
        return;
    }
}

static void on_tag(void *context, const char *tag, int closing)
{
    parser *r = (parser *)context;
    if (r->p->full)
        return;
    r->first = false;
    const name n = name_get(r->p, tag, (uint32_t)strlen(tag));
    if (!n)
        return;
    if (closing)
        end_tag(r, n);
    else
        start_tag(r, n);
}

static void on_text(void *context, uint32_t c)
{
    parser *r = (parser *)context;
    const bool first = r->first;
    r->first = first && c == '\r';
    if (r->p->full || (first && (c == '\n' || c == '\r')))
        return;
    if (c > ' ')
        to_body(r);
    put_char(r, c ? c : 0xFFFD);
}

static void on_raw(void *context, uint32_t c)
{
    parser *r = (parser *)context;
    if (!r->p->full)
        put_char(r, c ? c : 0xFFFD);
}

/* Scripts may look for them */
static void on_comment(void *context, uint32_t c)
{
    parser *r = (parser *)context;
    if (r->p->full || !r->p->scripts_on)
        return;
    if (!r->in_comment) {
        end_text(r);
        r->in_comment = true;
    }
    if (c) {
        put_char(r, c);
        return;
    }
    r->in_comment = false;
    const uint32_t len = r->used;
    r->used = 0;
    if (r->now == r->p->html)
        return;
    node *n = text_new(r->p, COMMENT, r->text ? r->text : "", len);
    if (n)
        add_node(r, n);
}

static const dos_net_html_reader events = {
    sizeof(dos_net_html_reader), on_text, on_tag, NULL, on_raw, on_comment
};
static const dos_net_html_reader text_events = {
    sizeof(dos_net_html_reader), on_text, NULL, NULL, NULL, NULL
};

static parser *parser_new(page *p, const dos_net_html_reader *what, int charset, uint32_t room)
{
    parser *r = (parser *)pool_clear(p->mem, sizeof(parser));
    const uint32_t size = net->html_size() + room;
    if (!r)
        return NULL;
    r->p = p;
    r->html = (dos_net_html *)pool_get(p->mem, size);
    if (!r->html) {
        pool_put(p->mem, r);
        return NULL;
    }
    net->html_open(r->html, size, what, r, charset);
    return r;
}

static void parser_drop(parser *r)
{
    page *p = r->p;
    pool_put(p->mem, r->html);
    pool_put(p->mem, r->text);
    pool_put(p->mem, r);
}

node *html_read(page *p, const char *text, uint32_t len, const node *context)
{
    node *top = node_new(p, FRAGMENT, 0);
    parser *r = top ? parser_new(p, &events, DOS_NET_UTF8, len > 4000 ? TAG_ROOM : 0) : NULL;
    if (!r)
        return top;
    /* What can stand in it depends on the element it is for */
    r->root = top;
    r->now = top;
    if (context && context->type == ELEMENT && (in_table(context) || is(context, N_select)))
        top->name = context->name;
    for (const node *n = p->drawings ? context : NULL; n && !r->drawing; n = n->parent)
        r->drawing = is(n, N_svg);
    net->html_feed(r->html, text, len);
    net->html_end(r->html);
    end_text(r);
    parser_drop(r);
    return top;
}

/* ------------------------------------------------------- and back from them */

typedef struct writer { page *p; char *text; uint32_t used, room; bool failed; } writer;

static void write_text(writer *w, const char *t, uint32_t len)
{
    if (w->used + len + 1 > w->room && !w->failed) {
        const uint32_t room = w->used + w->used / 2 + len + 256;
        char *more = (char *)pool_resize(w->p->mem, w->text, room);
        if (more) {
            w->text = more;
            w->room = room;
        } else {
            w->failed = true;
        }
    }
    if (w->failed)
        return;
    memcpy(w->text + w->used, t, len);
    w->used += len;
    w->text[w->used] = 0;
}

static void write_escaped(writer *w, const char *t, uint32_t len, bool in_value)
{
    uint32_t from = 0;
    for (uint32_t i = 0; i < len; i++) {
        const char *as = t[i] == '&' ? "&amp;" : t[i] == '<' && !in_value ? "&lt;" :
                         t[i] == '>' && !in_value ? "&gt;" : t[i] == '"' && in_value ? "&quot;" :
                         (uint8_t)t[i] == 0xC2 && (uint8_t)t[i + 1] == 0xA0 ? "&nbsp;" : NULL;
        if (!as)
            continue;
        write_text(w, t + from, i - from);
        write_text(w, as, (uint32_t)strlen(as));
        i += (uint8_t)t[i] == 0xC2;
        from = i + 1;
    }
    write_text(w, t + from, len - from);
}

static void write_name(writer *w, name n)
{
    const char *t = name_text(w->p, n);
    write_text(w, t, (uint32_t)strlen(t));
}

char *html_write(page *p, const node *top, bool outer, uint32_t *len)
{
    writer w = { p, NULL, 0, 0, false };
    const node *n = outer ? top : top->first;
    write_text(&w, "", 0);
    while (n) {
        if (n->type == TEXT) {
            if (n->parent && (is(n->parent, N_script) || is(n->parent, N_style)))
                write_text(&w, n->text, n->len);
            else
                write_escaped(&w, n->text, n->len, false);
        } else if (n->type == COMMENT) {
            write_text(&w, "<!--", 4);
            write_text(&w, n->text, n->len);
            write_text(&w, "-->", 3);
        } else if (n->type == ELEMENT) {
            write_text(&w, "<", 1);
            write_name(&w, n->name);
            for (int i = 0; i < n->attribute_count; i++) {
                write_text(&w, " ", 1);
                write_name(&w, n->attributes[i].name);
                write_text(&w, "=\"", 2);
                write_escaped(&w, n->attributes[i].value, (uint32_t)strlen(n->attributes[i].value), true);
                write_text(&w, "\"", 1);
            }
            write_text(&w, ">", 1);
        }
        if (n->first) {
            n = n->first;
            continue;
        }
        for (;;) {
            if (n->type == ELEMENT && (n != top || outer) &&
                !(n->name < N_KNOWN && kinds[n->name] & ENDLESS)) {
                write_text(&w, "</", 2);
                write_name(&w, n->name);
                write_text(&w, ">", 1);
            }
            if (n == top) {
                n = NULL;
                break;
            }
            if (n->next) {
                n = n->next;
                break;
            }
            n = n->parent;
            if (n == top && !outer) {
                n = NULL;
                break;
            }
        }
    }
    if (w.failed) {
        pool_put(p->mem, w.text);
        return NULL;
    }
    *len = w.used;
    return w.text;
}

char *text_of(page *p, const node *top, uint32_t *len)
{
    writer w = { p, NULL, 0, 0, false };
    write_text(&w, "", 0);
    for (const node *n = top; n; n = next_node(top, n))
        if (n->type == TEXT || (n == top && n->type == COMMENT))
            write_text(&w, n->text, n->len);
    if (w.failed) {
        pool_put(p->mem, w.text);
        return NULL;
    }
    *len = w.used;
    return w.text;
}

/* As the screen has it: Windows-1251, spaces and new lines as one space. What
 * is in the page already as it has to be is not copied. */
const char *shown_text(page *p, node *n)
{
    const style *s = style_of(p, n);
    const bool as_is = s->space == SPACE_PRE || s->space == SPACE_PRE_WRAP,
               lines = as_is || s->space == SPACE_PRE_LINE;
    if (n->shown)
        return n->shown;
    bool same = s->letters == CASE_NONE;
    for (uint32_t i = 0; same && i < n->len; i++) {
        const uint8_t c = (uint8_t)n->text[i];
        same = c < 0x80 && (c > ' ' || (c == ' ' && (as_is || !i || n->text[i - 1] != ' ')) ||
                            (c == '\n' && lines));
    }
    if (same) {
        n->shown = n->text;
        n->shown_len = n->len;
        return n->shown;
    }
    char out[4], *to = NULL;
    uint32_t used = 0;
    for (int turn = 0; turn < 2; turn++) {      /* first how long, then the text */
        const char *t = n->text;
        const char *const end = t + n->len;
        uint32_t c, column = 0;
        char last = 0;
        used = 0;
        while (t < end && (c = net->utf8_get(&t)) != 0) {
            int m = 1;
            if (c <= ' ' || c == 0x3000) {
                out[0] = ' ';
                if (c == '\r') {
                    continue;
                } else if (c == '\n' && lines) {
                    out[0] = '\n';
                } else if (c == '\t' && as_is) {
                    m = 8 - (int)(column % 8);
                } else if (!as_is && (last == ' ' || last == '\n')) {
                    continue;
                }
            } else {
                m = to_ansi(c, out);
            }
            for (int i = 0; i < m; i++, used++) {
                last = c == '\t' ? ' ' : out[i];
                if (to)
                    to[used] = last;
            }
            column = last == '\n' ? 0 : column + (uint32_t)m;
        }
        if (!to && !(to = (char *)pool_get(p->mem, used + 1))) {
            p->full = true;
            n->shown_len = 0;
            return "";
        }
    }
    to[used] = 0;
    if (s->letters == CASE_UPPER) {
        AnsiUpperBuff(to, used);
    } else if (s->letters == CASE_LOWER) {
        AnsiLowerBuff(to, used);
    } else if (s->letters == CASE_TITLE) {
        for (uint32_t i = 0; i < used; i++)
            if (!i || to[i - 1] == ' ')
                AnsiUpperBuff(to + i, 1);
    }
    n->shown = to;
    n->shown_len = used;
    return to;
}

/* ---------------------------------------------------------------- the page */

page *page_new(int charset, bool html, bool styles, bool scripts, frame *in)
{
    pool *mem = pool_new(in ? 16 : 64);
    page *p = mem ? (page *)pool_clear(mem, sizeof(page)) : NULL;
    if (!p) {
        pool_drop(mem);
        return NULL;
    }
    p->mem = mem;
    p->frame = in;
    p->charset = charset;
    p->plain = !html;
    p->styles_on = styles;
    p->scripts_on = html && scripts;
    p->measures = 1;
    p->link = RGB(0, 0, 238);
    p->paper = RGB(255, 255, 255);
    if (!names_make(p) || !looks_new(p) || !(p->root = node_new(p, DOCUMENT, 0)))
        goto failed;
    p->root->flags |= F_IN;
    p->html = node_new(p, ELEMENT, N_html);
    p->head = node_new(p, ELEMENT, N_head);
    p->body = node_new(p, ELEMENT, N_body);
    if (!p->html || !p->head || !p->body)
        goto failed;
    node_insert(p, p->root, p->html, NULL);
    node_insert(p, p->html, p->head, NULL);
    node_insert(p, p->html, p->body, NULL);
    p->quirks = html;
    p->in = parser_new(p, html ? &events : &text_events, charset, html ? TAG_ROOM : 0);
    if (!p->in)
        goto failed;
    p->in->now = p->head;
    if (!html) {
        p->in->now = p->body;
        enter(p->in, N_pre, false);
    }
    return p;
failed:
    pool_drop(mem);
    return NULL;
}

void page_free(page *p)
{
    if (!p)
        return;
    js_page_gone(p);
    pool_drop(p->mem);                  /* it was in it itself */
}

frame *page_frame(const page *p) { return p->frame; }
page *node_page(const node *n) { return n->page; }
frame *node_frame(const node *n) { return n->type == ELEMENT && n->x ? n->x->frame : NULL; }

page *page_top(page *p)
{
    while (p->frame)
        p = p->frame->up;
    return p;
}

/* The first page in one of these frames and those after them */
static page *page_among(const frame *f)
{
    while (f && !f->p)
        f = f->next;
    return f ? f->p : NULL;
}

page *page_next(page *top, page *p)
{
    page *next = page_among(p->frames);
    for (; !next && p != top; p = p->frame->up)
        next = page_among(p->frame->next);
    return next;
}

/* The reader of tags does not tell of it. It stands before the first one. */
static void look_for_doctype(page *p, const char *t, uint32_t len)
{
    static const char what[] = "<!doctype";
    for (uint8_t at = p->in->doctype; len && p->quirks && at != 255; p->in->doctype = at, t++, len--) {
        const char c = *t >= 'A' && *t <= 'Z' ? *t + 0x20 : *t;
        if (c == what[at])
            p->quirks = what[++at] != 0;
        else if (at == 1 && c != '?')
            at = 255;
        else
            at = c == '<';
    }
}

void page_data(page *p, const void *data, uint32_t len)
{
    if (!p->in)
        return;
    look_for_doctype(p, (const char *)data, len);
    net->html_feed(p->in->html, data, len);
}

void page_end(page *p)
{
    parser *r = p->in;
    if (!r)
        return;
    net->html_end(r->html);
    end_text(r);
    p->charset = net->html_charset(r->html);
    p->in = NULL;
    parser_drop(r);
    p->changed = true;
}

bool page_changed(const page *p) { return p->changed; }
const char *page_base(const page *p) { return p->base; }

const char *node_target(const node *n)
{
    const char *t = n->type == ELEMENT ? attribute_get(n, N_target) : NULL;
    return t ? t : n->page->base_target;
}

frame *page_frames(const page *p) { return p->frames; }

void frame_link(frame *f)
{
    frame **at = &f->up->frames;
    while (*at)
        at = &(*at)->next;
    f->next = NULL;
    *at = f;
}

void frame_unlink(frame *f)
{
    for (frame **at = &f->up->frames; *at; at = &(*at)->next)
        if (*at == f) {
            *at = f->next;
            break;
        }
    f->next = NULL;
}

const char *frame_says(const frame *f, const char *what)
{
    const name of = f->n ? name_find(f->up, what, (uint32_t)strlen(what)) : 0;
    return of ? attribute_get(f->n, of) : NULL;
}

int page_charset(const page *p) { return p->in ? net->html_charset(p->in->html) : p->charset; }
int page_width(const page *p) { return p->width; }
int page_height(const page *p) { return p->height; }
bool page_full(const page *p) { return p->full; }
uint32_t page_bytes(const page *p) { return pool_bytes(p->mem); }

COLORREF page_back(const page *p) { return p->styles[p->root->style].back; }

const char *page_title(page *p)
{
    char out[4];
    int used = 0;
    uint32_t c;
    p->title[0] = 0;
    for (const node *n = p->root; n; n = next_node(p->root, n)) {
        if (!is(n, N_title) || is(n->parent, N_svg))
            continue;
        const char *t = n->first && n->first->type == TEXT ? n->first->text : "";
        while ((c = net->utf8_get(&t)) != 0) {
            const int m = c <= ' ' ? 1 : to_ansi(c, out);
            if (c <= ' ') {
                if (!used || p->title[used - 1] == ' ')
                    continue;
                out[0] = ' ';
            }
            for (int i = 0; i < m && used < (int)sizeof(p->title) - 1; i++)
                p->title[used++] = out[i];
        }
        while (used && p->title[used - 1] == ' ')
            used--;
        p->title[used] = 0;
        break;
    }
    return p->title;
}

const char *page_refresh(const page *p, int *seconds)
{
    *seconds = p->refresh_seconds;
    return p->refresh;
}

/* ------------------------------------------------------- links and pictures */

const char *link_address(const node *link)
{
    const char *t = attribute_get(link, is(link, N_iframe) || is(link, N_frame) ? N_src : N_href);
    return t ? t : "";
}

node *node_active(page *p, node *n)
{
    for (; n; n = n->parent) {
        if (n->type != ELEMENT)
            continue;
        if ((n->x && n->x->f && n->name != N_option) || n->name == N_summary)
            return n;
        if ((n->name == N_a || n->name == N_area) ? attribute_get(n, N_href) != NULL :
            (n->name == N_iframe || n->name == N_frame) && !node_frame(n) && *link_address(n))
            return n;
        if (n->name == N_label) {
            const char *of = attribute_get(n, N_for);
            node *m = of ? node_by_id(p, name_find(p, of, (uint32_t)strlen(of))) : n->first;
            while (m && !of && !(m->type == ELEMENT && m->x && m->x->f))
                m = next_node(n, m);
            if (m && m->type == ELEMENT && m->x && m->x->f)
                return m;
        }
    }
    return NULL;
}

bool node_toggle(page *p, node *n)
{
    if (!is(n, N_summary) || !is(n->parent, N_details))
        return false;
    if (attribute_get(n->parent, N_open))
        attribute_remove(p, n->parent, N_open);
    else
        attribute_set(p, n->parent, N_open, "");
    return true;
}

const char *image_address(const node *n) { return n->x->img->src ? n->x->img->src : ""; }
picture *image_picture(const node *n) { return n->x->img->pic; }
field *node_field(node *n) { return n->x ? n->x->f : NULL; }

/* ---- drawings in the page: <svg> ---- */

void drawing_stale(page *p, node *n)
{
    node *top = NULL;
    for (; n; n = n->parent)
        if (is(n, N_svg))
            top = n;
    if (!top || !top->x || !top->x->img || !top->x->img->src)
        return;
    pool_put(p->mem, (char *)top->x->img->src);
    top->x->img->src = NULL;
    p->pictures_new = true;
}

typedef struct drawing {
    writer w;
    const node *top;
    node *more[24];             /* what it uses from elsewhere in the page */
    int count;
    bool open, styled;
} drawing;

/* "#id": is it somewhere else in the page? */
static void drawing_uses(drawing *d, const char *id)
{
    page *p = d->w.p;
    const uint32_t len = until(id, "\"')& ");
    const name what = name_find(p, id, len);
    node *n = what ? node_by_id(p, what) : NULL;
    if (!len)
        return;
    d->open = d->open || !n;
    for (const node *m = n; m; m = m->parent)
        if (m == d->top)
            return;
    for (int i = 0; i < d->count; i++)
        if (d->more[i] == n)
            return;
    if (n && d->count < (int)(sizeof(d->more) / sizeof(d->more[0])))
        d->more[d->count++] = n;
}

static void drawing_paint(writer *w, const char *what, COLORREF c)
{
    static const char digits[] = "0123456789abcdef";
    write_text(w, what, (uint32_t)strlen(what));
    if (c == PAINT_NOTHING) {
        write_text(w, ":none;", 6);
    } else if (c == PAINT_TEXT) {
        write_text(w, ":currentColor;", 14);
    } else {
        char t[11] = ":#";
        const uint32_t v = (uint32_t)GetRValue(c) << 24 | GetGValue(c) << 16 | GetBValue(c) << 8 | (255 - (c >> 24));
        for (int i = 0; i < 8; i++)
            t[2 + i] = digits[v >> (28 - 4 * i) & 15];
        t[10] = ';';
        write_text(w, t, 11);
    }
}

/* What the styles of the page say about something in it; of n itself: also
 * what comes from around the drawing */
static void drawing_style(drawing *d, node *n)
{
    page *p = d->w.p;
    const char *own = attribute_get(n, N_style);
    if (style_fills(p) || (own && find_text(own, "var("))) {
        d->styled = true;
        style_force(p, n);
        const box *b = box_of(p, n);
        const trim *t = trim_of(p, b);
        COLORREF fill = t->fill, stroke = t->stroke;
        int width = t->stroke_width;
        for (const node *m = n->parent; n == d->top && m; m = m->parent) {
            const trim *up = m->type == ELEMENT ? trim_of(p, box_of(p, m)) : t;
            fill = fill == PAINT_UNSET ? up->fill : fill;
            stroke = stroke == PAINT_UNSET ? up->stroke : stroke;
            width = width < 0 ? up->stroke_width : width;
        }
        write_text(&d->w, " style=\"", 8);
        if (own)
            write_escaped(&d->w, own, (uint32_t)strlen(own), true);
        write_text(&d->w, ";", 1);
        if (fill != PAINT_UNSET)
            drawing_paint(&d->w, "fill", fill);
        if (stroke != PAINT_UNSET)
            drawing_paint(&d->w, "stroke", stroke);
        if (width >= 0) {
            char number[40];
            wsprintf(number, "stroke-width:%d.%02d;", width / 100, width % 100);
            write_text(&d->w, number, (uint32_t)strlen(number));
        }
        if (b->display == D_NONE && n != d->top)
            write_text(&d->w, "display:none;", 13);
        if (n != d->top && n->parent && style_of(p, n)->colour != style_of(p, n->parent)->colour)
            drawing_paint(&d->w, "color", style_of(p, n)->colour);
        write_text(&d->w, "\"", 1);
    } else if (own) {
        write_text(&d->w, " style=\"", 8);
        write_escaped(&d->w, own, (uint32_t)strlen(own), true);
        write_text(&d->w, "\"", 1);
    }
}

static void drawing_write(drawing *d, node *n, int depth)
{
    static const char *const silent[] = { "title", "desc", "metadata", "script", "style", "text", "foreignobject" };
    static const char *const needless[] = { "class", "style", "role", "focusable", "tabindex", "version", "title",
                                            "xmlns", "enable-background" };
    page *p = d->w.p;
    const char *const own = name_text(p, n->name);
    for (unsigned i = 0; i < sizeof(silent) / sizeof(silent[0]); i++)
        if (same_text(own, silent[i]))
            return;
    if (depth > 40 || d->w.used > 400000)
        return;
    write_text(&d->w, "<", 1);
    write_name(&d->w, n->name);
    bool view = false;
    for (int i = 0; i < n->attribute_count; i++)
        view = view || same_text(name_text(p, n->attributes[i].name), "viewbox");
    for (int i = 0; i < n->attribute_count; i++) {
        const char *what = name_text(p, n->attributes[i].name), *v = n->attributes[i].value;
        bool skip = !strncmp(what, "aria-", 5) || !strncmp(what, "data-", 5) || !strncmp(what, "on", 2) ||
                    !strncmp(what, "xmlns:", 6) ||
                    (n == d->top && view && (same_text(what, "width") || same_text(what, "height")));
        for (unsigned k = 0; k < sizeof(needless) / sizeof(needless[0]) && !skip; k++)
            skip = same_text(what, needless[k]);
        if (skip)
            continue;
        write_text(&d->w, " ", 1);
        write_text(&d->w, what, (uint32_t)strlen(what));
        write_text(&d->w, "=\"", 2);
        write_escaped(&d->w, v, (uint32_t)strlen(v), true);
        write_text(&d->w, "\"", 1);
        if (*v == '#' && (same_text(what, "href") || same_text(what, "xlink:href")))
            drawing_uses(d, v + 1);
        else if (!strncmp(v, "url(", 4))
            drawing_uses(d, v + until(v, "#") + (strchr(v, '#') != NULL));
    }
    drawing_style(d, n);
    write_text(&d->w, ">", 1);
    for (node *c = n->first; c; c = c->next)
        if (c->type == ELEMENT)
            drawing_write(d, c, depth + 1);
    if (n == d->top && d->count) {
        write_text(&d->w, "<defs>", 6);
        for (int i = 0; i < d->count; i++)      /* these may use others */
            drawing_write(d, d->more[i], depth + 1);
        write_text(&d->w, "</defs>", 7);
    }
    write_text(&d->w, "</", 2);
    write_name(&d->w, n->name);
    write_text(&d->w, ">", 1);
}

/* "svg:" and its text, made when it is asked for */
static const char *drawing_source(page *p, node *n)
{
    image *i = n->x->img;
    if (i->src && i->open && i->made != p->changes)
        drawing_stale(p, n);
    if (i->src)
        return i->src;
    drawing *d = (drawing *)pool_clear(p->mem, sizeof(drawing));
    if (!d)
        return NULL;
    d->w.p = p;
    d->top = n;
    write_text(&d->w, "svg:", 4);
    drawing_write(d, n, 0);
    if (d->w.failed) {
        pool_put(p->mem, d->w.text);
        d->w.text = NULL;
    }
    i->src = d->w.text;
    i->open = d->open;
    i->styled = d->styled;
    i->made = p->changes;
    pool_put(p->mem, d);
    return i->src;
}

/* data: is a small picture that stands there until a script has put another */
static const char *image_source(page *p, const node *n)
{
    const char *src = attribute_get(n, N_src), *late = attribute_get(n, N_data_src);
    if (late && *late && !p->scripts_on && (!src || !*src || !strncmp(src, "data:", 5)))
        src = late;
    if (src && *src)
        return src;
    const char *set = attribute_get(n, N_srcset);
    if (!set)
        set = attribute_get(n, N_data_srcset);
    if (!set)
        return late && *late ? late : NULL;
    while (blank(*set))
        set++;
    uint32_t len = 0;
    while (set[len] && !blank(set[len]))
        len++;
    const char *had = n->x->img->src;
    if (had && had != src && len && !strncmp(had, set, len) && !had[len])
        return had;
    return len ? keep(p, set, len) : NULL;
}

node *page_images(page *p, node *after)
{
    if (!after)
        style_page(p);                  /* what is not shown needs none */
    for (node *n = after ? after : p->root; n; ) {
        const bool closed = n->type == ELEMENT && (n->name == N_svg || box_of(p, n)->display == D_NONE);
        n = closed ? next_beyond(p->root, n) : next_node(p->root, n);
        if (!n)
            break;
        if (n->type != ELEMENT || !n->x || !n->x->img || box_of(p, n)->display == D_NONE)
            continue;
        if (n->name == N_svg)
            drawing_source(p, n);
        else
            n->x->img->src = image_source(p, n);
        if (n->x->img->src)
            return n;
    }
    return NULL;
}

bool page_images_new(page *p)
{
    const bool new = p->pictures_new;
    p->pictures_new = false;
    return new;
}

void image_set(page *p, node *n, picture *pic)
{
    if (n->x->img->pic == pic)
        return;
    n->x->img->pic = pic;
    n->x->img->told = n->name == N_svg;
    if (n->name != N_svg && pic->state != PIC_WAITS)
        image_ready(p, n);
}

bool image_tell(node *n)
{
    image *i = n->x->img;
    if (!i->pic || i->pic->state == PIC_WAITS || i->told)
        return false;
    return i->told = true;
}

/* Only a picture whose size was not known moves something */
void image_ready(page *p, const node *n)
{
    const box *b = box_of(p, n);
    if (b->width.px <= 0 || b->width.pct || b->height.px <= 0 || b->height.pct)
        touch(p, (node *)n);
}

int image_y(const node *n) { return n->py; }

/* What it asks for by itself, in pixels; layout.c does the rest */
void image_size(page *p, const node *n, int *w, int *h, int *fit)
{
    const box *b = box_of(p, n);
    *fit = trim_of(p, b)->object_fit;
    *w = b->width.px > 0 && !b->width.pct ? b->width.px : 0;
    *h = b->height.px > 0 && !b->height.pct ? b->height.px : 0;
}

COLORREF image_under(page *p, const node *n) { return style_of(p, n)->back; }

/* ------------------------------------------------------------------- fields */

/* UTF-8 in Windows-1251; spaces and new lines as one space, or as they are */
static char *ansi_of(page *p, const char *t, bool as_is)
{
    char out[4];
    uint32_t used = 0, c;
    char *to = (char *)pool_get(p->mem, strlen(t) + 4);
    for (; to && (c = net->utf8_get(&t)) != 0; ) {
        int m = c < ' ' && as_is ? 1 : to_ansi(c, out);
        if (c < ' ' && as_is) {
            if (c == '\r')
                continue;
            out[0] = (char)c;
        } else if (c <= ' ') {
            if (!as_is && (!used || to[used - 1] == ' '))
                continue;
            out[0] = ' ';
            m = 1;
        }
        if (used + (uint32_t)m + 1 > pool_room(to)) {
            char *more = (char *)pool_resize(p->mem, to, used * 2 + 16);
            if (!more)
                break;
            to = more;
        }
        for (int i = 0; i < m; i++)
            to[used++] = out[i];
    }
    if (to)
        to[used] = 0;
    return to;
}

static int number(const char *t, int otherwise)
{
    int v = 0;
    while (t && blank(*t))
        t++;
    if (!t || *t < '0' || *t > '9')
        return otherwise;
    while (*t >= '0' && *t <= '9' && v < 100000)
        v = v * 10 + *t++ - '0';
    return v;
}

void field_update(page *p, node *n)
{
    static const struct { char name[9]; uint8_t type; } known[] = {
        { "password", FIELD_PASSWORD }, { "checkbox", FIELD_CHECK }, { "radio", FIELD_RADIO },
        { "submit", FIELD_SUBMIT }, { "reset", FIELD_RESET }, { "button", FIELD_BUTTON },
        { "file", FIELD_BUTTON }, { "image", FIELD_IMAGE }, { "hidden", FIELD_HIDDEN },
        { "range", FIELD_HIDDEN }, { "color", FIELD_HIDDEN }
    };
    field *f = n->x->f;
    const char *type = attribute_get(n, N_type), *value = attribute_get(n, N_value);
    pool_put(p->mem, f->initial);
    f->initial = NULL;
    switch (n->name) {
    case N_input:
        f->type = FIELD_TEXT;
        for (unsigned i = 0; type && i < sizeof(known) / sizeof(known[0]); i++)
            if (same_text(type, known[i].name))
                f->type = known[i].type;
        f->cols = (uint16_t)number(attribute_get(n, N_size), 20);
        f->cols = f->cols < 1 ? 20 : SMALLER(f->cols, 80);
        f->limit = number(attribute_get(n, N_maxlength), 0);
        if (f->type == FIELD_IMAGE && !n->x->img)
            n->x->img = (image *)pool_clear(p->mem, sizeof(image));
        if (!value)
            value = f->type == FIELD_SUBMIT ? "Submit" : f->type == FIELD_RESET ? "Reset" :
                    f->type == FIELD_BUTTON && type && (*type | 0x20) == 'f' ? "File" : "";
        f->initial = ansi_of(p, value, false);
        break;
    case N_textarea:
        f->type = FIELD_AREA;
        f->cols = (uint16_t)LARGER(5, SMALLER(number(attribute_get(n, N_cols), 20), 120));
        f->rows = (uint16_t)LARGER(1, SMALLER(number(attribute_get(n, N_rows), 2), 30));
        break;
    case N_select:
        f->type = FIELD_SELECT;
        f->many = attribute_get(n, N_multiple) != NULL;
        f->rows = (uint16_t)LARGER(1, SMALLER(number(attribute_get(n, N_size), f->many ? 4 : 1), 30));
        break;
    case N_option:
        f->type = FIELD_OPTION;
        break;
    default:
        f->type = !type || same_text(type, "submit") ? FIELD_SUBMIT :
                  same_text(type, "reset") ? FIELD_RESET : FIELD_BUTTON;
        break;
    }
    if (!f->touched)
        f->on = attribute_get(n, f->type == FIELD_OPTION ? N_selected : N_checked) != NULL;
}

/* The text in it, one line's or all as it is; pool_get()'s */
static char *inner_ansi(page *p, const node *n, bool as_is)
{
    uint32_t len;
    char *t = text_of(p, n, &len), *to = t ? ansi_of(p, t, as_is) : NULL;
    pool_put(p->mem, t);
    len = to ? (uint32_t)strlen(to) : 0;
    while (!as_is && len && to[len - 1] == ' ')
        to[--len] = 0;
    return to;
}

/* A <textarea>'s is in it: field_area() has to be before */
const char *field_text(const field *f)
{
    return f->value ? f->value : f->initial ? f->initial : "";
}

void field_set(page *p, field *f, const char *text)
{
    char *to = keep(p, text, (uint32_t)strlen(text));
    if (!to)
        return;
    pool_put(p->mem, f->value);
    f->value = to;
}

bool field_off(const field *f)
{
    if (attribute_get(f->n, N_disabled))
        return true;
    for (const node *n = f->n->parent; n; n = n->parent)
        if (is(n, N_fieldset) && attribute_get(n, N_disabled))
            return true;
    return false;
}

node *form_of(page *p, const node *n)
{
    const char *id = attribute_get(n, N_form);
    if (id) {
        node *f = node_by_id(p, name_find(p, id, (uint32_t)strlen(id)));
        return f && is(f, N_form) ? f : NULL;
    }
    for (const node *f = n->parent; f; f = f->parent)
        if (is(f, N_form))
            return (node *)f;
    /* <table><form><tr>: the form is not around it */
    for (node *f = n->x && n->x->form ? p->root : NULL; f; f = next_node(p->root, f))
        if (is(f, N_form) && f->x && f->x->form == n->x->form)
            return f;
    return NULL;
}

node *field_form(page *p, const node *n) { return form_of(p, n); }

void field_click(page *p, field *f)
{
    if (f->type == FIELD_CHECK) {
        f->on = !f->on;
    } else if (f->type == FIELD_RADIO) {
        const char *own = attribute_get(f->n, N_name), *other;
        const node *form = form_of(p, f->n);
        for (node *n = p->root; own && n; n = next_node(p->root, n))
            if (is(n, N_input) && n->x && n->x->f && n->x->f->type == FIELD_RADIO &&
                (other = attribute_get(n, N_name)) != NULL && !strcmp(own, other) &&
                form_of(p, n) == form) {
                n->x->f->on = false;
                n->x->f->touched = true;
            }
        f->on = true;
    }
    f->touched = true;
    if (f->type == FIELD_CHECK || f->type == FIELD_RADIO)
        restyle_around(p, f->n);        /* :checked */
}

/* The options of a <select>, as its tree has them now */
option *field_options(page *p, field *f)
{
    if (f->options_of == p->changes + 1)
        return f->options;
    option **at = &f->options, *old = f->options, *chosen = NULL, *possible = NULL;
    f->options = NULL;
    while (old) {
        option *o = old;
        old = o->next;
        pool_put(p->mem, o->text);
        pool_put(p->mem, o);
    }
    for (node *n = f->n->first; n; n = next_node(f->n, n)) {
        if (!is(n, N_option) || !n->x || !n->x->f)
            continue;
        option *o = (option *)pool_clear(p->mem, sizeof(option));
        if (!o)
            break;
        const char *label = attribute_get(n, N_label);
        o->f = n->x->f;
        o->text = label && *label ? ansi_of(p, label, false) : inner_ansi(p, n, false);
        if (!o->text)
            o->text = keep(p, "", 0);
        if (!o->text) {
            pool_put(p->mem, o);
            break;
        }
        *at = o;
        at = &o->next;
        if (!possible && !attribute_get(n, N_disabled))
            possible = o;
        if (o->f->on && !f->many) {     /* the last one counts */
            if (chosen)
                chosen->f->on = false;
            chosen = o;
        }
    }
    /* One is chosen always, if only one can be */
    if (!f->many && !chosen && f->rows < 2 && possible)
        possible->f->on = true;
    f->options_of = p->changes + 1;
    return f->options;
}

void field_choose(page *p, field *f, int i, bool on)
{
    int at = 0;
    for (option *o = field_options(p, f); o; o = o->next, at++) {
        if (at == i)
            o->f->on = on;
        else if (!f->many)
            o->f->on = false;
        else
            continue;
        o->f->touched = true;
    }
}

const char *field_area(page *p, field *f)
{
    if (f->type == FIELD_AREA && !f->value && !f->initial)
        f->initial = inner_ansi(p, f->n, true);
    return field_text(f);
}

/* ------------------------------------------------------------------- forms */

const char *form_action(const node *form)
{
    const char *t = attribute_get(form, N_action);
    return t ? t : "";
}

bool form_posts(const node *form)
{
    const char *t = attribute_get(form, N_method);
    return t && same_text(t, "post");
}

/* The next one that belongs to it */
static node *next_field(page *p, const node *form, node *n)
{
    for (n = next_node(p->root, n ? n : p->root); n; n = next_node(p->root, n))
        if (n->type == ELEMENT && n->x && n->x->f && n->x->f->type != FIELD_OPTION &&
            form_of(p, n) == form)
            return n;
    return NULL;
}

node *form_button(page *p, node *form)
{
    for (node *n = NULL; (n = next_field(p, form, n)) != NULL; )
        if (n->x->f->type == FIELD_SUBMIT || n->x->f->type == FIELD_IMAGE)
            return n;
    return NULL;
}

void form_reset(page *p, node *form)
{
    for (node *n = NULL; (n = next_field(p, form, n)) != NULL; ) {
        field *f = n->x->f;
        pool_put(p->mem, f->value);
        f->value = NULL;
        f->touched = false;
        field_update(p, n);
        for (option *o = f->type == FIELD_SELECT ? field_options(p, f) : NULL; o; o = o->next) {
            o->f->touched = false;
            o->f->on = attribute_get(o->f->n, N_selected) != NULL;
        }
        f->options_of = 0;
    }
    p->changed = true;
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

/* value: Windows-1251, or, with `utf8`, as the page has it */
static void data_pair(data *d, const char *name, const char *suffix, const char *value, bool utf8,
                      int charset)
{
    uint32_t c;
    if (d->used)
        data_put(d, '&');
    for (const char *t = name; (c = net->utf8_get(&t)) != 0; )
        data_character(d, c, charset);
    for (; *suffix; suffix++)
        data_put(d, *suffix);
    data_put(d, '=');
    if (utf8)
        while ((c = net->utf8_get(&value)) != 0)
            data_character(d, c, charset);
    else
        for (; *value; value++)
            if (*value == '\n') {
                data_character(d, '\r', charset);
                data_character(d, '\n', charset);
            } else if (*value != '\r') {
                data_character(d, from_ansi(*value), charset);
            }
}

char *form_data(page *p, node *form, const field *by, int charset)
{
    data d = { NULL, 0, 0, false };
    for (node *n = NULL; (n = next_field(p, form, n)) != NULL; ) {
        field *f = n->x->f;
        const char *name = attribute_get(n, N_name), *value = attribute_get(n, N_value);
        if ((!name && f != by) || field_off(f))
            continue;
        name = name ? name : "";
        switch (f->type) {
        case FIELD_SUBMIT:
            if (f == by && *name)
                data_pair(&d, name, "", value ? value : f->initial ? f->initial : "", true, charset);
            break;
        case FIELD_IMAGE:
            if (f == by) {
                data_pair(&d, name, *name ? ".x" : "x", "1", true, charset);
                data_pair(&d, name, *name ? ".y" : "y", "1", true, charset);
            }
            break;
        case FIELD_CHECK:
        case FIELD_RADIO:
            if (f->on)
                data_pair(&d, name, "", value ? value : "on", true, charset);
            break;
        case FIELD_SELECT:
            for (option *o = field_options(p, f); o; o = o->next)
                if (o->f->on && !field_off(o->f)) {
                    const char *v = attribute_get(o->f->n, N_value);
                    data_pair(&d, name, "", v ? v : o->text, v != NULL, charset);
                }
            break;
        case FIELD_RESET:
        case FIELD_BUTTON:
            break;
        case FIELD_HIDDEN:
            data_pair(&d, name, "", value ? value : "", true, charset);
            break;
        case FIELD_AREA:
            data_pair(&d, name, "", field_area(p, f), false, charset);
            break;
        default:
            if (f->value)
                data_pair(&d, name, "", f->value, false, charset);
            else
                data_pair(&d, name, "", value ? value : "", true, charset);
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

/* ------------------------------------------------- what the window works with */

void page_edit(page *p, node *n) { p->edited = n; }
node *page_edited(const page *p) { return p->edited; }
void page_focus_on(page *p, node *n) { p->focus = n; }

int page_anchor(page *p, const char *text)
{
    const name id = name_find(p, text, (uint32_t)strlen(text));
    node *n = node_by_id(p, id);
    const char *t;
    for (node *a = n ? NULL : p->root; a; a = next_node(p->root, a))
        if (is(a, N_a) && (t = attribute_get(a, N_name)) != NULL && !strcmp(t, text)) {
            n = a;
            break;
        }
    return n ? n->py : -1;
}
