/*
 * script.c - JavaScript in WINWEB.EXE: what the scripts of a page see of it.
 *
 * The engine is the firmware's (dos_js.h). Here are the nodes of the tree as
 * objects, and the order in which the scripts run; prelude.js, which runs
 * first, has the rest of what a browser offers: window, events, timers,
 * requests.
 *
 * An object is made for a node when a script asks for it, and is the same one
 * then as long as it is there. Its parent has an object, too, and the two hold
 * each other: a tree out of the document lives while a script has any part of
 * it, and its nodes are freed when the garbage collector has found all of it
 * unused. All memory of the engine is the page's and goes with it.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include "page.h"
#include "dos_js.h"

extern const char prelude[];            /* prelude.S */

enum { READING, RUNNING, DEFERRED, ADDED, COMPLETE };   /* scripts.phase */

/* What waits until the tree is not being changed: later.what */
enum { CONNECTED, DISCONNECTED, ATTRIBUTE, SCRIPT };

typedef struct later {
    struct later *next;
    uint8_t what;
    name key;
    JSValue node, old, value;
} later;

typedef struct import {                 /* import() */
    struct import *next;
    JSValue token;
    char *base, *name;
} import;

typedef struct query { char *text; selector *s; } query;

struct scripts {
    page *p;
    JSRuntime *rt;
    JSContext *ctx;
    JSClassID node_class, form_class, list_class, style_class, names_class;
    JSValue tools;                      /* what prelude.js has returned */
    JSValue protos[N_KNOWN];            /* by the names of elements; 0: any other */
    JSValue of_text, of_comment, of_fragment, of_document, of_list, of_nodes, of_radios, of_style, of_drawing;
    JSValue document;
    uint8_t phase;
    int depth;                          /* how many calls into the engine are not over */
    bool stopped, interrupted, observed, customs, refused;
    int watched;                        /* WATCH_* */
    JSValue waiting;                    /* the <script> whose text is being loaded */
    bool waits;
    later *queue, **queue_end;
    later *added;                       /* scripts that scripts have put in */
    import *imports;
    JSValue import_map;
    int modules;                        /* without a file, how many so far */
    bool timed;
    uint32_t due;                       /* when the next timer is */
    JSValue *release;                   /* references that go when nothing runs */
    uint32_t releases, release_room;
    query queries[16];
    uint32_t next_query;
    uint32_t looked;                    /* when the messages were served last */
};

/* ------------------------------------------------------ the engine's memory */

/* What the scripts no longer need is only found from time to time. When there
 * is no more memory it has to be looked for at once, but not here: the engine
 * is in the middle of something. The spare block goes on with it until then. */
#define SPARE       (200u * 1024u)
#define FAILURES    60                  /* the scripts are given up then */

static struct {
    JSRuntime *rt;                      /* of the page that has scripts */
    pool *mem;
    void *spare;
    unsigned failures;
} engine;

/* True: it is worth another try */
static bool js_mem_wanted(pool *mem)
{
    if (mem != engine.mem || !engine.rt)
        return false;
    JS_SetGCThreshold(engine.rt, 0);
    if (!engine.spare) {
        engine.failures++;
        return false;
    }
    pool_put(mem, engine.spare);
    engine.spare = NULL;
    return true;
}

static void *js_mem_clear(void *pool_, size_t count, size_t size)
{
    void *at;
    if (size && count > 0x7FFFFFFFu / size)
        return NULL;
    do
        at = pool_clear((pool *)pool_, count * size);
    while (!at && js_mem_wanted((pool *)pool_));
    return at;
}

static void *js_mem_get(void *pool_, size_t size)
{
    void *at;
    do
        at = pool_get((pool *)pool_, size);
    while (!at && js_mem_wanted((pool *)pool_));
    return at;
}

static void js_mem_put(void *pool_, void *at) { pool_put((pool *)pool_, at); }

static void *js_mem_resize(void *pool_, void *at, size_t size)
{
    void *to;
    if (!size) {
        pool_put((pool *)pool_, at);
        return NULL;
    }
    do
        to = pool_resize((pool *)pool_, at, size);
    while (!to && js_mem_wanted((pool *)pool_));
    return to;
}

static size_t js_mem_size(const void *at) { return at ? pool_room(at) : 0; }

static const JSMallocFunctions memory = {
    js_mem_clear, js_mem_get, js_mem_put, js_mem_resize, js_mem_size
};

/* ------------------------------------------------------- nodes and their objects */

#define OBJECT(n) JS_MKPTR(JS_TAG_OBJECT, (n)->js)

static inline scripts *scripts_of(JSContext *ctx)
{
    return (scripts *)JS_GetRuntimeOpaque(JS_GetRuntime(ctx));
}

static node *node_of(const scripts *j, JSValueConst v)
{
    JSClassID id = 0;
    void *n = JS_GetAnyOpaque(v, &id);
    return n && (id == j->node_class || id == j->form_class) ? (node *)n : NULL;
}

static node *need_node(JSContext *ctx, JSValueConst v)
{
    node *n = node_of(scripts_of(ctx), v);
    if (!n)
        JS_ThrowTypeError(ctx, "not a Node");
    return n;
}

/* The parent and the node hold each other: both have an object now */
static void tie(scripts *j, node *n)
{
    JS_DupValue(j->ctx, OBJECT(n));
    JS_DupValue(j->ctx, OBJECT(n->parent));
}

static bool in_svg(const page *p, const node *n)
{
    for (; p->drawings && n; n = n->parent)
        if (is(n, N_svg))
            return true;
    return false;
}

static JSValueConst proto_of(const scripts *j, const node *n)
{
    switch (n->type) {
    case TEXT: return j->of_text;
    case COMMENT: return j->of_comment;
    case FRAGMENT: return j->of_fragment;
    case DOCUMENT: return j->of_document;
    default: break;
    }
    if (n->name != N_svg && in_svg(j->p, n))
        return j->of_drawing;
    return n->name < N_KNOWN && !JS_IsUndefined(j->protos[n->name]) ? j->protos[n->name] : j->protos[0];
}

static JSValue object_new(scripts *j, node *n)
{
    JSValue v = JS_NewObjectProtoClass(j->ctx, proto_of(j, n), is(n, N_form) ? j->form_class : j->node_class);
    if (JS_IsException(v))
        return v;
    JS_SetOpaque(v, n);
    n->js = JS_VALUE_GET_PTR(v);
    if (n->parent && n->parent->js)
        tie(j, n);
    for (node *c = n->first; c; c = c->next)
        if (c->js)
            tie(j, c);
    return v;
}

/* The object of a node, or null: a reference for the caller */
static JSValue wrap(scripts *j, node *n)
{
    if (!n)
        return JS_NULL;
    if (n->js)
        return JS_DupValue(j->ctx, OBJECT(n));
    JSValue v = object_new(j, n);
    for (node *m = n; !JS_IsException(v) && m->parent && !m->parent->js; m = m->parent) {
        JSValue up = object_new(j, m->parent);
        if (JS_IsException(up)) {
            JS_FreeValue(j->ctx, v);
            return up;
        }
        JS_FreeValue(j->ctx, up);       /* m has a reference */
    }
    return v;
}

static void object_gone(JSRuntime *rt, JSValueConst v)
{
    scripts *j = (scripts *)JS_GetRuntimeOpaque(rt);
    node *n = node_of(j, v);
    if (!n)
        return;
    n->js = NULL;
    if (n->parent && n->parent->js)
        JS_FreeValueRT(rt, OBJECT(n->parent));
    for (node *c = n->first; c; c = c->next)
        if (c->js)
            JS_FreeValueRT(rt, OBJECT(c));
    if (!n->parent && !(n->flags & (F_IN | F_DEAD))) {
        /* Others of its tree may not have been told yet: it is freed later */
        n->flags |= F_DEAD;
        n->next = j->p->dead;
        j->p->dead = n;
    }
}

static void object_mark(JSRuntime *rt, JSValueConst v, JS_MarkFunc *mark)
{
    const node *n = node_of((scripts *)JS_GetRuntimeOpaque(rt), v);
    if (!n)
        return;
    if (n->parent && n->parent->js)
        JS_MarkValue(rt, OBJECT(n->parent), mark);
    for (const node *c = n->first; c; c = c->next)
        if (c->js)
            JS_MarkValue(rt, OBJECT(c), mark);
}

/* The reference goes when no script runs: until then nothing is freed */
static void release(scripts *j, JSValue v)
{
    if (j->releases == j->release_room) {
        const uint32_t room = j->release_room * 2 + 32;
        JSValue *more = (JSValue *)pool_resize(j->p->mem, j->release, room * sizeof(JSValue));
        if (!more)
            return;                     /* it stays, then */
        j->release = more;
        j->release_room = room;
    }
    j->release[j->releases++] = v;
}

static void clean(scripts *j)
{
    page *p = j->p;
    while (j->releases)
        JS_FreeValue(j->ctx, j->release[--j->releases]);
    while (p->dead) {
        node *n = p->dead;
        p->dead = n->next;
        n->next = NULL;
        n->flags &= (uint8_t)~F_DEAD;
        node_drop(p, n);
    }
}

/* ------------------------------------------------------------ into the engine */

static int interrupt(JSContext *ctx, void *opaque)
{
    scripts *j = (scripts *)opaque;
    (void)ctx;
    if (engine.failures > FAILURES) {
        j->interrupted = true;
        return 1;
    }
    const uint32_t t = GetTickCount();
    if (t - j->looked < 40)
        return 0;
    j->looked = t;
    j->interrupted = host_goes_on() != 0;
    return j->interrupted;
}

static void settle(scripts *j);

/* An error that no script has caught */
static void failed(scripts *j, const char *from)
{
    JSValue e = JS_GetException(j->ctx);
    if (!j->interrupted) {
        JSValue f = JS_GetPropertyStr(j->ctx, j->tools, "report");
        JSValue args[2] = { e, JS_NewString(j->ctx, from ? from : host_url()) };
        JSValue r = JS_Call(j->ctx, f, JS_UNDEFINED, 2, (JSValueConst *)args);
        if (JS_IsException(r))
            JS_FreeValue(j->ctx, JS_GetException(j->ctx));
        JS_FreeValue(j->ctx, r);
        JS_FreeValue(j->ctx, args[1]);
        JS_FreeValue(j->ctx, f);
    }
    JS_FreeValue(j->ctx, e);
}

/* A function of prelude.js; it frees the arguments */
static JSValue call(scripts *j, const char *what, int count, JSValue *args)
{
    JSValue f = JS_GetPropertyStr(j->ctx, j->tools, what);
    JSValue r = JS_Call(j->ctx, f, JS_UNDEFINED, count, (JSValueConst *)args);
    JS_FreeValue(j->ctx, f);
    while (count)
        JS_FreeValue(j->ctx, args[--count]);
    return r;
}

/* The same. False: it has returned false, or there was an error. */
static bool tell(scripts *j, const char *what, int count, JSValue *args)
{
    JSValue r = call(j, what, count, args);
    if (JS_IsException(r)) {
        failed(j, NULL);
        return false;
    }
    const bool good = !JS_IsBool(r) || JS_VALUE_GET_BOOL(r);
    JS_FreeValue(j->ctx, r);
    return good;
}

/* From outside: false, no script is to run now */
static bool enter(scripts *j)
{
    if (!j || j->stopped || j->depth)
        return false;
    j->depth = 1;
    j->interrupted = false;
    j->looked = GetTickCount();
    return true;
}

static void jobs(scripts *j)
{
    JSContext *ctx;
    int r;
    settle(j);
    while (!j->interrupted && (r = JS_ExecutePendingJob(j->rt, &ctx)) != 0) {
        if (r < 0)
            failed(j, NULL);
        settle(j);
    }
}

static void leave(scripts *j)
{
    for (int turn = 0; turn < 10; turn++) {
        jobs(j);
        if (!j->refused || j->interrupted)
            break;
        j->refused = false;             /* promises that nobody has caught */
        tell(j, "unhandled", 0, NULL);
    }
    clean(j);
    if (!engine.spare) {
        JS_RunGC(j->rt);
        engine.spare = pool_get(j->p->mem, SPARE);
    }
    if (engine.failures > FAILURES) {
        j->stopped = true;
        host_log("There is no more memory: the scripts of this page have been stopped.");
    }
    j->depth = 0;
}

/* ------------------------------------------------------------ what page.c tells */

static void wait_for(scripts *j, uint8_t what, node *n, name key, JSValue old, JSValue value)
{
    later *l = (later *)pool_clear(j->p->mem, sizeof(later));
    if (!l) {
        JS_FreeValue(j->ctx, old);
        JS_FreeValue(j->ctx, value);
        return;
    }
    l->what = what;
    l->key = key;
    l->node = wrap(j, n);
    l->old = old;
    l->value = value;
    *j->queue_end = l;
    j->queue_end = &l->next;
}

/* Not into a <template>: what is in it is not of the document */
static node *step(const node *top, const node *n)
{
    return is(n, N_template) && n != top ? next_beyond(top, n) : next_node(top, n);
}

void js_inserted(page *p, node *n)
{
    scripts *j = p->js;
    for (node *m = n; m; m = step(n, m)) {
        if (is(m, N_script)) {
            extra *x = extra_of(p, m);
            if (x && x->ran == RAN_NOT)
                wait_for(j, SCRIPT, m, 0, JS_UNDEFINED, JS_UNDEFINED);
        } else if (m->flags & F_SPLIT && j->customs) {
            wait_for(j, CONNECTED, m, 0, JS_UNDEFINED, JS_UNDEFINED);
        }
    }
}

void js_removing(page *p, node *n)
{
    scripts *j = p->js;
    for (node *m = j->customs ? n : NULL; m; m = step(n, m))
        if (m->flags & F_SPLIT && m->js)
            wait_for(j, DISCONNECTED, m, 0, JS_UNDEFINED, JS_UNDEFINED);
}

void js_link(page *p, node *n)
{
    scripts *j = p->js;
    if (!n->js)
        return;
    if (n->parent->js) {
        tie(j, n);
        return;
    }
    JSValue v = wrap(j, n->parent);
    if (JS_IsException(v))
        JS_FreeValue(j->ctx, JS_GetException(j->ctx));
    JS_FreeValue(j->ctx, v);
}

void js_unlink(page *p, node *n)
{
    scripts *j = p->js;
    if (!n->js || !n->parent->js)
        return;
    release(j, OBJECT(n));
    release(j, OBJECT(n->parent));
}

/* It is being freed although it has an object: there was no memory for its
 * parent's. The object is empty from now on. */
void js_lost(page *p, node *n)
{
    (void)p;
    JS_SetOpaque(OBJECT(n), NULL);
    n->js = NULL;
}

static JSValue text_value(scripts *j, const char *t) { return t ? JS_NewString(j->ctx, t) : JS_NULL; }

static void mutated(scripts *j, const char *type, node *n, name what, const char *old, node *added,
                    node *removed, node *before, node *after)
{
    JSValue args[8] = {
        JS_NewString(j->ctx, type), wrap(j, n), what ? text_value(j, name_text(j->p, what)) : JS_NULL,
        text_value(j, old), wrap(j, added), wrap(j, removed), wrap(j, before), wrap(j, after)
    };
    tell(j, "mutated", 8, args);
}

/* Moving the mouse, scrolling and keys are only told if somebody listens */
static void watch(scripts *j, const char *type)
{
    const char *const what = !strncmp(type, "mouse", 5) ? type + 5 : !strncmp(type, "pointer", 7) ? type + 7 : "";
    if (!strcmp(what, "move") || !strcmp(what, "over") || !strcmp(what, "out") || !strcmp(what, "enter") ||
        !strcmp(what, "leave"))
        j->watched |= WATCH_MOVE;
    else if (!strcmp(type, "scroll"))
        j->watched |= WATCH_SCROLL;
    else if (!strncmp(type, "key", 3))
        j->watched |= WATCH_KEYS;
}

void js_attribute(page *p, node *n, name what, const char *old)
{
    scripts *j = p->js;
    const char *const t = name_text(p, what);
    if (t[0] == 'o' && t[1] == 'n')
        watch(j, t + 2);
    if (n->flags & F_NEW)               /* an object made for it now would take it away when it goes */
        return;
    if (what == N_src && n->name == N_img && !in_document(n) && attribute_get(n, N_src)) {
        JSValue v = wrap(j, n);
        tell(j, "image", 1, &v);
    }
    if (n->flags & F_SPLIT && n->js && j->customs)
        wait_for(j, ATTRIBUTE, n, what, text_value(j, old), text_value(j, attribute_get(n, what)));
    if (j->observed)
        mutated(j, "attributes", n, what, old, NULL, NULL, NULL, NULL);
}

void js_text(page *p, node *n)
{
    if (p->js->observed)
        mutated(p->js, "characterData", n, 0, NULL, NULL, NULL, NULL, NULL);
}

void js_children(page *p, node *parent, node *added, node *removed, node *next)
{
    if (p->js->observed)
        mutated(p->js, "childList", parent, 0, NULL, added, removed,
                added ? added->prev : next ? next->prev : parent->last, next);
}

/* --------------------------------------------------------------- for the methods */

#define METHOD(f) static JSValue f(JSContext *ctx, JSValueConst self, int argc, JSValueConst *argv)
#define GETTER(f) static JSValue f(JSContext *ctx, JSValueConst self)
#define SETTER(f) static JSValue f(JSContext *ctx, JSValueConst self, JSValueConst v)
/* Its scripts, the page and the node it is called for */
#define SELF(from) \
    scripts *const j = scripts_of(ctx); \
    page *const p = j->p; \
    node *const n = need_node(ctx, from); \
    (void)p; \
    if (!n) \
        return JS_EXCEPTION

static JSValue bad(JSContext *ctx, const char *name, const char *text)
{
    return JS_ThrowDOMException(ctx, name, "%s", text);
}

/* Lower case, as the names in HTML are; false: too long */
static bool low_name(char *to, uint32_t size, const char *t)
{
    uint32_t i = 0;
    for (; t[i] && i + 1 < size; i++)
        to[i] = t[i] >= 'A' && t[i] <= 'Z' ? (char)(t[i] + 0x20) : t[i];
    to[i] = 0;
    return !t[i];
}

/* The name a script has given, found or made */
static name name_arg(JSContext *ctx, JSValueConst v, bool make)
{
    char own[200];
    page *p = scripts_of(ctx)->p;
    const char *t = JS_ToCString(ctx, v);
    name what = 0;
    if (t && low_name(own, sizeof(own), t))
        what = make ? name_get(p, own, (uint32_t)strlen(own)) : name_find(p, own, (uint32_t)strlen(own));
    JS_FreeCString(ctx, t);
    return what;
}

static node *root_of(node *n)
{
    while (n->parent)
        n = n->parent;
    return n;
}

static bool holds(const node *n, const node *in)
{
    while (in && in != n)
        in = in->parent;
    return in != NULL;
}

static void empty(page *p, node *n)
{
    while (n->first) {
        node *c = n->first;
        node_remove(p, c);
        node_drop(p, c);
    }
}

/* Out of a fragment or elsewhere into the parent, before a node or at the end.
 * False: an exception. */
static bool put_in(JSContext *ctx, page *p, node *parent, node *n, node *before)
{
    if (parent->type != ELEMENT && parent->type != DOCUMENT && parent->type != FRAGMENT) {
        bad(ctx, "HierarchyRequestError", "this node cannot have others in it");
        return false;
    }
    if (n->type == DOCUMENT || holds(n, parent)) {
        bad(ctx, "HierarchyRequestError", "a node cannot be put into itself");
        return false;
    }
    if (parent->flags & F_IN) {         /* style.c and layout.c go down by recursion */
        int depth = 0, most = 0;
        for (const node *m = parent; m; m = m->parent)
            depth++;
        const int from = depth;
        for (const node *m = n; m; ) {
            most = LARGER(most, depth);
            if (m->first) {
                m = m->first;
                depth++;
                continue;
            }
            while (m != n && !m->next) {
                m = m->parent;
                depth--;
            }
            m = m == n ? NULL : m->next;
        }
        (void)from;
        if (most > MAX_DEPTH + 20) {
            bad(ctx, "HierarchyRequestError", "the tree is too deep");
            return false;
        }
    }
    node_insert(p, parent, n, before);
    return true;
}

/* ---------------------------------------------------------------- install(0): Node */

enum { G_PARENT, G_PARENT_ELEMENT, G_FIRST, G_LAST, G_NEXT, G_PREV, G_FIRST_E, G_LAST_E, G_NEXT_E, G_PREV_E };

static JSValue node_near(JSContext *ctx, JSValueConst self, int what)
{
    SELF(self);
    node *m = NULL;
    if (is(n, N_template) && what >= G_FIRST && what != G_NEXT && what != G_PREV && what < G_NEXT_E)
        return JS_NULL;                 /* it is in .content */
    switch (what) {
    case G_PARENT: m = n->parent; break;
    case G_PARENT_ELEMENT: m = n->parent && n->parent->type == ELEMENT ? n->parent : NULL; break;
    case G_FIRST: m = n->type == ELEMENT || n->type >= DOCUMENT ? n->first : NULL; break;
    case G_LAST: m = n->type == ELEMENT || n->type >= DOCUMENT ? n->last : NULL; break;
    case G_NEXT: m = n->next; break;
    case G_PREV: m = n->prev; break;
    case G_FIRST_E: for (m = n->first; m && m->type != ELEMENT; m = m->next) {} break;
    case G_LAST_E: for (m = n->last; m && m->type != ELEMENT; m = m->prev) {} break;
    case G_NEXT_E: for (m = n->next; m && m->type != ELEMENT; m = m->next) {} break;
    default: for (m = n->prev; m && m->type != ELEMENT; m = m->prev) {} break;
    }
    return wrap(j, m);
}

GETTER(node_type)
{
    SELF(self);
    return JS_NewInt32(ctx, n->type);
}

GETTER(node_connected)
{
    SELF(self);
    return JS_NewBool(ctx, in_document(n));
}

GETTER(node_text)
{
    uint32_t len;
    SELF(self);
    if (n->type == DOCUMENT)
        return JS_NULL;
    if (n->type == TEXT || n->type == COMMENT)
        return JS_NewStringLen(ctx, n->text, n->len);
    if (n->first && n->first == n->last && n->first->type == TEXT)
        return JS_NewStringLen(ctx, n->first->text, n->first->len);
    char *t = text_of(p, n, &len);
    if (!t)
        return JS_ThrowOutOfMemory(ctx);
    JSValue r = JS_NewStringLen(ctx, t, len);
    pool_put(p->mem, t);
    return r;
}

SETTER(node_set_text)
{
    size_t len;
    SELF(self);
    if (n->type == DOCUMENT)
        return JS_UNDEFINED;
    const char *t = JS_IsNull(v) ? NULL : JS_ToCStringLen(ctx, &len, v);
    if (JS_IsNull(v))
        len = 0;
    else if (!t)
        return JS_EXCEPTION;
    if (n->type == TEXT || n->type == COMMENT) {
        text_set(p, n, t ? t : "", (uint32_t)len);
    } else if (n->first && n->first == n->last && n->first->type == TEXT && !n->first->js && len) {
        text_set(p, n->first, t, (uint32_t)len);
    } else {
        empty(p, n);
        node *to = len ? text_new(p, TEXT, t, (uint32_t)len) : NULL;
        if (to)
            node_insert(p, n, to, NULL);
    }
    JS_FreeCString(ctx, t);
    settle(j);
    return JS_UNDEFINED;
}

METHOD(node_append)
{
    SELF(self);
    node *m = need_node(ctx, argv[0]);
    if (!m || !put_in(ctx, p, n, m, NULL))
        return JS_EXCEPTION;
    settle(j);
    return JS_DupValue(ctx, argv[0]);
}

METHOD(node_insert_before)
{
    SELF(self);
    node *m = need_node(ctx, argv[0]), *before = argc > 1 ? node_of(j, argv[1]) : NULL;
    if (!m)
        return JS_EXCEPTION;
    if (before && before->parent != n)
        return bad(ctx, "NotFoundError", "the node to insert before is elsewhere");
    if (!put_in(ctx, p, n, m, before))
        return JS_EXCEPTION;
    settle(j);
    return JS_DupValue(ctx, argv[0]);
}

METHOD(node_remove_child)
{
    SELF(self);
    node *m = need_node(ctx, argv[0]);
    if (!m)
        return JS_EXCEPTION;
    if (m->parent != n)
        return bad(ctx, "NotFoundError", "the node to remove is elsewhere");
    node_remove(p, m);
    settle(j);
    return JS_DupValue(ctx, argv[0]);
}

METHOD(node_replace_child)
{
    SELF(self);
    node *m = need_node(ctx, argv[0]), *old = m ? need_node(ctx, argv[1]) : NULL;
    if (!old)
        return JS_EXCEPTION;
    if (old->parent != n)
        return bad(ctx, "NotFoundError", "the node to replace is elsewhere");
    if (m == old)
        return JS_DupValue(ctx, argv[1]);
    node *next = old->next == m ? m->next : old->next;
    if (holds(m, n))
        return bad(ctx, "HierarchyRequestError", "a node cannot be put into itself");
    node_remove(p, old);
    if (!put_in(ctx, p, n, m, next))
        return JS_EXCEPTION;
    settle(j);
    return JS_DupValue(ctx, argv[1]);
}

METHOD(node_clone)
{
    SELF(self);
    const bool deep = argc && JS_ToBool(ctx, argv[0]) > 0;
    if (n->type == DOCUMENT)
        return bad(ctx, "NotSupportedError", "a document cannot be copied");
    node *c = n->type == FRAGMENT ? node_new(p, FRAGMENT, 0) : node_copy(p, n, deep);
    if (n->type == FRAGMENT && c && deep)
        for (const node *m = n->first; m; m = m->next) {
            node *part = node_copy(p, m, true);
            if (part)
                node_insert(p, c, part, NULL);
        }
    if (!c)
        return JS_ThrowOutOfMemory(ctx);
    /* Scripts that have run do not run again; fields have what is in them */
    for (node *a = n, *b = c; a && b; a = deep ? next_node(n, a) : NULL, b = deep ? next_node(c, b) : NULL) {
        if (a->type != ELEMENT || !a->x || !extra_of(p, b))
            continue;
        b->x->ran = a->x->ran == RAN_NOT ? RAN_NOT : RAN_DONE;
        if (a->x->f && b->x->f) {
            b->x->f->on = a->x->f->on;
            b->x->f->touched = a->x->f->touched;
            if (a->x->f->value)
                field_set(p, b->x->f, a->x->f->value);
        }
    }
    JSValue r = wrap(j, c);
    if (JS_IsException(r))
        node_drop(p, c);
    return r;
}

METHOD(node_contains)
{
    SELF(self);
    const node *m = node_of(j, argv[0]);
    return JS_NewBool(ctx, m && holds(n, m));
}

METHOD(node_compare)
{
    SELF(self);
    node *m = need_node(ctx, argv[0]);
    if (!m)
        return JS_EXCEPTION;
    if (m == n)
        return JS_NewInt32(ctx, 0);
    if (root_of(n) != root_of(m))
        return JS_NewInt32(ctx, 1 | 32 | (m < n ? 2 : 4));
    if (holds(n, m))
        return JS_NewInt32(ctx, 16 | 4);
    if (holds(m, n))
        return JS_NewInt32(ctx, 8 | 2);
    for (const node *at = n; at; at = next_node(NULL, at))
        if (at == m)
            return JS_NewInt32(ctx, 4);
    return JS_NewInt32(ctx, 2);
}

METHOD(node_has_children)
{
    SELF(self);
    return JS_NewBool(ctx, (n->type == ELEMENT || n->type >= DOCUMENT) && n->first);
}

METHOD(node_normalize)
{
    SELF(self);
    for (node *m = n; m; m = next_node(n, m)) {
        if (m->type != TEXT)
            continue;
        while (m->next && m->next->type == TEXT) {
            node *more = m->next;
            char *t = (char *)pool_get(p->mem, m->len + more->len + 1);
            if (!t)
                return JS_ThrowOutOfMemory(ctx);
            memcpy(t, m->text, m->len);
            memcpy(t + m->len, more->text, more->len);
            text_set(p, m, t, m->len + more->len);
            pool_put(p->mem, t);
            node_remove(p, more);
            node_drop(p, more);
        }
    }
    return JS_UNDEFINED;
}

/* ------------------------------------------------------------------------ lists */

/* LIST_FIXED: what querySelectorAll() has found. The others change with the tree. */
enum { LIST_NODES, LIST_CHILDREN, LIST_TAG, LIST_CLASS, LIST_OPTIONS, LIST_FIELDS, LIST_FIXED };

typedef struct list {
    JSValue of;                         /* the object of `top` */
    node *top;
    uint8_t kind;
    bool known;
    name what[4];
    uint32_t changes;                   /* `item` is right for this state of the page */
    node **item;
    JSValue *kept;                      /* LIST_FIXED: references, a node may leave the tree */
    uint32_t count, room;
} list;

static bool list_has(const list *l, const node *n)
{
    switch (l->kind) {
    case LIST_CHILDREN: return n->type == ELEMENT;
    case LIST_TAG: return n->type == ELEMENT && (!l->what[0] || n->name == l->what[0]);
    case LIST_CLASS:
        if (n->type != ELEMENT)
            return false;
        for (int i = 0; i < 4 && l->what[i]; i++)
            if (!has_class(n, l->what[i]))
                return false;
        return true;
    case LIST_OPTIONS: return is(n, N_option);
    case LIST_FIELDS:
        return n->type == ELEMENT && n->x && n->x->f && n->name != N_option &&
               n->x->f->type != FIELD_IMAGE;
    default: return true;
    }
}

static void list_read(page *p, list *l)
{
    if (l->kind == LIST_FIXED || (l->known && l->changes == p->changes))
        return;
    l->known = true;
    l->changes = p->changes;
    l->count = 0;
    if (l->kind != LIST_NODES && l->kind != LIST_CHILDREN && !l->what[0] && l->what[1])
        return;                         /* a name that nothing has */
    if (is(l->top, N_template))
        return;                         /* see .content */
    const bool near_ = l->kind == LIST_NODES || l->kind == LIST_CHILDREN;
    node *const top = l->kind == LIST_FIELDS ? root_of(l->top) : l->top;
    for (node *n = near_ ? top->first : step(top, top); n; n = near_ ? n->next : step(top, n)) {
        if (!list_has(l, n) || (l->kind == LIST_FIELDS && form_of(p, n) != l->top))
            continue;
        if (l->count == l->room) {
            const uint32_t room = l->room * 2 + 8;
            node **more = (node **)pool_resize(p->mem, l->item, room * sizeof(node *));
            if (!more)
                return;
            l->item = more;
            l->room = room;
        }
        l->item[l->count++] = n;
    }
}

static JSValue list_new(JSContext *ctx, JSValueConst of, node *top, int kind)
{
    scripts *j = scripts_of(ctx);
    list *l = (list *)pool_clear(j->p->mem, sizeof(list));
    if (!l)
        return JS_ThrowOutOfMemory(ctx);
    JSValue v = JS_NewObjectProtoClass(ctx, kind == LIST_NODES || kind == LIST_FIXED ? j->of_nodes : j->of_list,
                                       j->list_class);
    if (JS_IsException(v)) {
        pool_put(j->p->mem, l);
        return v;
    }
    l->of = JS_DupValue(ctx, of);
    l->top = top;
    l->kind = (uint8_t)kind;
    JS_SetOpaque(v, l);
    return v;
}

/* One more for a LIST_FIXED. False: no memory, there is an exception. */
static bool list_add(JSContext *ctx, JSValueConst v, node *n)
{
    scripts *j = scripts_of(ctx);
    list *l = (list *)JS_GetOpaque(v, j->list_class);
    if (l->count == l->room) {
        const uint32_t room = l->room * 2 + 8;
        JSValue *more = (JSValue *)pool_resize(j->p->mem, l->kept, room * sizeof(JSValue));
        if (!more) {
            JS_ThrowOutOfMemory(ctx);
            return false;
        }
        l->kept = more;
        l->room = room;
    }
    JSValue one = wrap(j, n);
    if (JS_IsException(one))
        return false;
    l->kept[l->count++] = one;
    return true;
}

static void list_gone(JSRuntime *rt, JSValueConst v)
{
    scripts *j = (scripts *)JS_GetRuntimeOpaque(rt);
    list *l = (list *)JS_GetOpaque(v, j->list_class);
    if (!l)
        return;
    JS_FreeValueRT(rt, l->of);
    for (uint32_t i = 0; l->kept && i < l->count; i++)
        JS_FreeValueRT(rt, l->kept[i]);
    pool_put(j->p->mem, l->kept);
    pool_put(j->p->mem, l->item);
    pool_put(j->p->mem, l);
}

static void list_mark(JSRuntime *rt, JSValueConst v, JS_MarkFunc *mark)
{
    const list *l = (const list *)JS_GetOpaque(v, ((scripts *)JS_GetRuntimeOpaque(rt))->list_class);
    if (l)
        JS_MarkValue(rt, l->of, mark);
    for (uint32_t i = 0; l && l->kept && i < l->count; i++)
        JS_MarkValue(rt, l->kept[i], mark);
}

/* Small numbers are atoms by themselves */
static bool atom_number(JSAtom a, uint32_t *i)
{
    *i = a & 0x7FFFFFFFu;
    return (a & 0x80000000u) != 0;
}

static const char *atom_text(JSContext *ctx, JSAtom a, JSValue *hold)
{
    *hold = JS_AtomToValue(ctx, a);
    return JS_IsString(*hold) ? JS_ToCString(ctx, *hold) : NULL;
}

static bool has_name(const node *n, const char *what)
{
    const char *t = n->type == ELEMENT ? attribute_get(n, N_name) : NULL;
    return (t && !strcmp(t, what)) || ((t = n->type == ELEMENT ? attribute_get(n, N_id) : NULL) != NULL && !strcmp(t, what));
}

static int answer(JSContext *ctx, JSPropertyDescriptor *desc, JSValue v)
{
    if (JS_IsException(v))
        return -1;
    if (!desc) {
        JS_FreeValue(ctx, v);
        return 1;
    }
    desc->flags = JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE | JS_PROP_ENUMERABLE;
    desc->value = v;
    desc->getter = desc->setter = JS_UNDEFINED;
    return 1;
}

/* Several fields of a form with one name, as radio buttons have */
static JSValue same_names(JSContext *ctx, node *form, const char *t)
{
    scripts *j = scripts_of(ctx);
    node *const top = root_of(form);
    JSValue all = list_new(ctx, JS_UNDEFINED, form, LIST_FIXED);
    if (JS_IsException(all))
        return all;
    JS_SetPrototype(ctx, all, j->of_radios);
    for (node *n = step(top, top); n; n = step(top, n))
        if (n->type == ELEMENT && n->x && n->x->f && n->name != N_option && form_of(j->p, n) == form &&
            has_name(n, t) && !list_add(ctx, all, n)) {
            JS_FreeValue(ctx, all);
            return JS_EXCEPTION;
        }
    return all;
}

static int list_own(JSContext *ctx, JSPropertyDescriptor *desc, JSValueConst v, JSAtom prop)
{
    scripts *j = scripts_of(ctx);
    list *l = (list *)JS_GetOpaque(v, j->list_class);
    uint32_t i;
    JSValue hold;
    if (!l)
        return 0;
    if (atom_number(prop, &i)) {
        list_read(j->p, l);
        return i >= l->count ? 0 : answer(ctx, desc, l->kept ? JS_DupValue(ctx, l->kept[i]) : wrap(j, l->item[i]));
    }
    if (l->kind == LIST_NODES || l->kind == LIST_FIXED)
        return 0;
    const char *t = atom_text(ctx, prop, &hold);
    node *found = NULL;
    int more = 0;
    /* forms.search; not length, item ... */
    if (t && *t && strcmp(t, "length") && strcmp(t, "item") && strcmp(t, "namedItem")) {
        list_read(j->p, l);
        for (i = 0; i < l->count && !(found && l->kind != LIST_FIELDS); i++)
            if (has_name(l->item[i], t)) {
                more += found != NULL;
                found = found ? found : l->item[i];
            }
    }
    const int r = !found ? 0 : answer(ctx, desc, more ? same_names(ctx, l->top, t) : wrap(j, found));
    JS_FreeCString(ctx, t);
    JS_FreeValue(ctx, hold);
    return r;
}

static int list_names(JSContext *ctx, JSPropertyEnum **to, uint32_t *count, JSValueConst v)
{
    scripts *j = scripts_of(ctx);
    list *l = (list *)JS_GetOpaque(v, j->list_class);
    *to = NULL;
    *count = 0;
    if (!l)
        return 0;
    list_read(j->p, l);
    if (!l->count)
        return 0;
    JSPropertyEnum *all = (JSPropertyEnum *)js_malloc(ctx, l->count * sizeof(JSPropertyEnum));
    if (!all)
        return -1;
    for (uint32_t i = 0; i < l->count; i++) {
        all[i].is_enumerable = true;
        all[i].atom = JS_NewAtomUInt32(ctx, i);
    }
    *to = all;
    *count = l->count;
    return 0;
}

static JSClassExoticMethods list_exotic = { .get_own_property = list_own, .get_own_property_names = list_names };

GETTER(list_length)
{
    scripts *j = scripts_of(ctx);
    list *l = (list *)JS_GetOpaque(self, j->list_class);
    if (!l)
        return JS_NewInt32(ctx, 0);
    list_read(j->p, l);
    return JS_NewUint32(ctx, l->count);
}

/* form.user is the field of that name, or with that id */
static int form_own(JSContext *ctx, JSPropertyDescriptor *desc, JSValueConst v, JSAtom prop)
{
    scripts *j = scripts_of(ctx);
    node *form = node_of(j, v);
    uint32_t i;
    JSValue hold;
    if (!form || (atom_number(prop, &i) && i > 0xFFFF))
        return 0;
    const char *t = atom_text(ctx, prop, &hold);
    node *found = NULL, *second = NULL;
    const bool number = atom_number(prop, &i);
    if (number || (t && *t)) {
        node *const top = root_of(form);
        for (node *n = step(top, top); n && !second; n = step(top, n)) {
            if (n->type != ELEMENT || !n->x || !n->x->f || n->name == N_option || form_of(j->p, n) != form)
                continue;
            if (number ? !i-- : has_name(n, t)) {
                if (found)
                    second = n;
                else
                    found = n;
                if (number)
                    break;
            }
        }
    }
    int r = 0;
    if (second && t) {                  /* radio buttons: all of them */
        r = answer(ctx, desc, same_names(ctx, form, t));
    } else if (found) {
        r = answer(ctx, desc, wrap(j, found));
    }
    JS_FreeCString(ctx, t);
    JS_FreeValue(ctx, hold);
    return r;
}

static JSClassExoticMethods form_exotic = { .get_own_property = form_own };

/* window.id, document.name: a script may leave out getElementById() */
static int names_own(JSContext *ctx, JSPropertyDescriptor *desc, JSValueConst v, JSAtom prop)
{
    scripts *j = scripts_of(ctx);
    const bool of_document = JS_GetOpaque(v, j->names_class) != NULL;
    JSValue hold;
    uint32_t i;
    node *found = NULL;
    if (atom_number(prop, &i))
        return 0;
    const char *t = atom_text(ctx, prop, &hold);
    const name what = t ? name_find(j->p, t, (uint32_t)strlen(t)) : 0;
    if (!of_document && what)
        found = node_by_id(j->p, what);
    if (!found && t && *t && strlen(t) < 60)
        for (node *n = j->p->forms || of_document ? j->p->root : NULL; n && !found; n = step(j->p->root, n))
            if ((is(n, N_form) || is(n, N_img) || is(n, N_iframe) || is(n, N_embed) || is(n, N_object)) &&
                has_name(n, t))
                found = n;
    JS_FreeCString(ctx, t);
    JS_FreeValue(ctx, hold);
    return found ? answer(ctx, desc, wrap(j, found)) : 0;
}

static JSClassExoticMethods names_exotic = { .get_own_property = names_own };

static JSValue node_list(JSContext *ctx, JSValueConst self, int kind)
{
    SELF(self);
    return list_new(ctx, self, n, kind);
}

METHOD(by_tag)
{
    SELF(self);
    const char *t = JS_ToCString(ctx, argv[0]);
    if (!t)
        return JS_EXCEPTION;
    const bool any = !strcmp(t, "*");
    JS_FreeCString(ctx, t);
    JSValue r = list_new(ctx, self, n, LIST_TAG);
    list *l = JS_IsException(r) ? NULL : (list *)JS_GetOpaque(r, j->list_class);
    if (l && !any)
        l->what[0] = name_arg(ctx, argv[0], true);
    return r;
}

METHOD(by_class)
{
    SELF(self);
    const char *all = JS_ToCString(ctx, argv[0]), *t = all;
    if (!t)
        return JS_EXCEPTION;
    JSValue r = list_new(ctx, self, n, LIST_CLASS);
    list *l = JS_IsException(r) ? NULL : (list *)JS_GetOpaque(r, j->list_class);
    for (int i = 0; l && i < 4; i++) {
        while (blank(*t))
            t++;
        const uint32_t len = until(t, " \t\r\n\f");
        if (len)
            l->what[i] = name_get(p, t, len);
        t += len;
    }
    JS_FreeCString(ctx, all);
    return r;
}

/* ------------------------------------------------------------------- selectors */

static const selector *selector_of(JSContext *ctx, JSValueConst v)
{
    scripts *j = scripts_of(ctx);
    const char *t = JS_ToCString(ctx, v);
    if (!t)
        return NULL;
    for (int i = 0; i < 16; i++)
        if (j->queries[i].text && !strcmp(j->queries[i].text, t)) {
            JS_FreeCString(ctx, t);
            return j->queries[i].s;
        }
    selector *s = selector_read(j->p, t);
    if (!s) {
        JS_ThrowDOMException(ctx, "SyntaxError", "'%.100s' is not a selector", t);
    } else {
        query *q = &j->queries[j->next_query++ % 16];
        pool_put(j->p->mem, q->text);
        if (q->s)
            selector_drop(j->p, q->s);
        q->text = keep(j->p, t, (uint32_t)strlen(t));
        q->s = s;
    }
    JS_FreeCString(ctx, t);
    return s;
}

/* "#id" alone is asked for most */
static bool only_id(JSContext *ctx, JSValueConst v, node *top, node **found)
{
    scripts *j = scripts_of(ctx);
    const char *t = JS_ToCString(ctx, v);
    bool good = t && *t == '#' && t[1] && top->type == DOCUMENT && top == j->p->root;
    for (const char *c = t ? t + 1 : ""; good && *c; c++)
        good = (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '-' || *c == '_';
    if (good)
        *found = node_by_id(j->p, name_find(j->p, t + 1, (uint32_t)strlen(t + 1)));
    JS_FreeCString(ctx, t);
    return good;
}

METHOD(query_one)
{
    SELF(self);
    node *found;
    if (only_id(ctx, argv[0], n, &found))
        return wrap(j, found);
    const selector *s = selector_of(ctx, argv[0]);
    if (!s)
        return JS_EXCEPTION;
    for (node *m = step(n, n); m; m = step(n, m))
        if (m->type == ELEMENT && selector_fits(p, s, m, n))
            return wrap(j, m);
    return JS_NULL;
}

METHOD(query_all)
{
    SELF(self);
    const selector *s = selector_of(ctx, argv[0]);
    if (!s)
        return JS_EXCEPTION;
    JSValue all = list_new(ctx, JS_UNDEFINED, n, LIST_FIXED);
    if (JS_IsException(all))
        return all;
    for (node *m = step(n, n); m; m = step(n, m))
        if (m->type == ELEMENT && selector_fits(p, s, m, n) && !list_add(ctx, all, m)) {
            JS_FreeValue(ctx, all);
            return JS_EXCEPTION;
        }
    return all;
}

METHOD(element_matches)
{
    SELF(self);
    const selector *s = selector_of(ctx, argv[0]);
    return s ? JS_NewBool(ctx, selector_fits(p, s, n, n)) : JS_EXCEPTION;
}

METHOD(element_closest)
{
    SELF(self);
    const selector *s = selector_of(ctx, argv[0]);
    if (!s)
        return JS_EXCEPTION;
    for (node *m = n; m; m = m->parent)
        if (m->type == ELEMENT && selector_fits(p, s, m, n))
            return wrap(j, m);
    return JS_NULL;
}

/* ------------------------------------------------------------- install(2): Element */

static JSValue element_name(JSContext *ctx, JSValueConst self, int upper)
{
    char t[200];
    SELF(self);
    if (n->type != ELEMENT)
        return JS_UNDEFINED;
    snprintf(t, sizeof(t), "%s", name_text(p, n->name));
    for (char *c = t; upper && *c; c++)
        *c = *c >= 'a' && *c <= 'z' ? (char)(*c - 0x20) : *c;
    return JS_NewString(ctx, t);
}

/* The attribute `what` as a property: with "" if there is none */
static JSValue text_get(JSContext *ctx, JSValueConst self, int what)
{
    SELF(self);
    const char *t = n->type == ELEMENT ? attribute_get(n, (name)what) : NULL;
    return JS_NewString(ctx, t ? t : "");
}

static JSValue text_put(JSContext *ctx, JSValueConst self, JSValueConst v, int what)
{
    SELF(self);
    const char *t = JS_ToCString(ctx, v);
    if (!t)
        return JS_EXCEPTION;
    if (n->type == ELEMENT)
        attribute_set(p, n, (name)what, t);
    JS_FreeCString(ctx, t);
    settle(j);
    return JS_UNDEFINED;
}

static JSValue flag_get(JSContext *ctx, JSValueConst self, int what)
{
    SELF(self);
    return JS_NewBool(ctx, n->type == ELEMENT && attribute_get(n, (name)what));
}

static JSValue flag_put(JSContext *ctx, JSValueConst self, JSValueConst v, int what)
{
    SELF(self);
    if (n->type != ELEMENT)
        return JS_UNDEFINED;
    if (JS_ToBool(ctx, v) > 0) {
        if (!attribute_get(n, (name)what))
            attribute_set(p, n, (name)what, "");
    } else {
        attribute_remove(p, n, (name)what);
    }
    settle(j);
    return JS_UNDEFINED;
}

static JSValue number_of(JSContext *ctx, JSValueConst self, int what, int otherwise)
{
    SELF(self);
    const char *t = n->type == ELEMENT ? attribute_get(n, (name)what) : NULL;
    while (t && blank(*t))
        t++;
    int v = 0;
    if (!t || !((*t >= '0' && *t <= '9') || (*t == '-' && t[1] >= '0' && t[1] <= '9')))
        return JS_NewInt32(ctx, otherwise);
    const bool minus = *t == '-';
    for (t += minus; *t >= '0' && *t <= '9' && v < 100000000; t++)
        v = v * 10 + *t - '0';
    return JS_NewInt32(ctx, minus ? -v : v);
}

static JSValue number_get(JSContext *ctx, JSValueConst self, int what) { return number_of(ctx, self, what, 0); }
static JSValue number_get_1(JSContext *ctx, JSValueConst self, int what) { return number_of(ctx, self, what, 1); }
static JSValue number_get_none(JSContext *ctx, JSValueConst self, int what) { return number_of(ctx, self, what, -1); }

static JSValue url_get(JSContext *ctx, JSValueConst self, int what)
{
    SELF(self);
    const char *t = n->type == ELEMENT ? attribute_get(n, (name)what) : NULL;
    if (!t)
        return JS_NewString(ctx, "");
    char *full = host_join(t);
    JSValue r = JS_NewString(ctx, full ? full : t);
    free(full);
    return r;
}

METHOD(attribute_read)
{
    SELF(self);
    const name what = name_arg(ctx, argv[0], false);
    const char *t = what && n->type == ELEMENT ? attribute_get(n, what) : NULL;
    return t ? JS_NewString(ctx, t) : JS_NULL;
}

METHOD(attribute_write)
{
    SELF(self);
    const char *t = JS_ToCString(ctx, argv[1]);
    if (!t)
        return JS_EXCEPTION;
    const name what = name_arg(ctx, argv[0], true);
    if (what && n->type == ELEMENT)
        attribute_set(p, n, what, t);
    JS_FreeCString(ctx, t);
    if (!what)
        return bad(ctx, "InvalidCharacterError", "not a name for an attribute");
    settle(j);
    return JS_UNDEFINED;
}

METHOD(attribute_delete)
{
    SELF(self);
    const name what = name_arg(ctx, argv[0], false);
    if (what && n->type == ELEMENT)
        attribute_remove(p, n, what);
    settle(j);
    return JS_UNDEFINED;
}

METHOD(attribute_there)
{
    SELF(self);
    const name what = name_arg(ctx, argv[0], false);
    return JS_NewBool(ctx, what && n->type == ELEMENT && attribute_get(n, what));
}

METHOD(attribute_names)
{
    SELF(self);
    JSValue all = JS_NewArray(ctx);
    for (int i = 0; n->type == ELEMENT && i < n->attribute_count; i++)
        JS_SetPropertyUint32(ctx, all, (uint32_t)i, JS_NewString(ctx, name_text(p, n->attributes[i].name)));
    return all;
}

GETTER(child_count)
{
    int count = 0;
    SELF(self);
    for (const node *m = n->first; m; m = m->next)
        count += m->type == ELEMENT;
    return JS_NewInt32(ctx, count);
}

static JSValue html_of(JSContext *ctx, page *p, const node *n, bool outer)
{
    uint32_t len;
    char *t = html_write(p, n, outer, &len);
    if (!t)
        return JS_ThrowOutOfMemory(ctx);
    JSValue r = JS_NewStringLen(ctx, t, len);
    pool_put(p->mem, t);
    return r;
}

static JSValue html_get(JSContext *ctx, JSValueConst self, int outer)
{
    SELF(self);
    return html_of(ctx, p, n, outer != 0);
}

/* The scripts in it never run, unless `runs` */
static node *fragment_of(page *p, const char *t, uint32_t len, const node *context, uint8_t ran)
{
    node *f = html_read(p, t, len, context);
    for (node *m = f; m; m = next_node(f, m))
        if (is(m, N_script) && extra_of(p, m))
            m->x->ran = ran;
    return f;
}

static JSValue html_put(JSContext *ctx, JSValueConst self, JSValueConst v, int outer)
{
    size_t len;
    SELF(self);
    const char *t = JS_IsNull(v) ? NULL : JS_ToCStringLen(ctx, &len, v);
    if (!t && !JS_IsNull(v))
        return JS_EXCEPTION;
    node *const in = outer ? n->parent : n;
    if (!in || (outer && in->type == DOCUMENT)) {
        JS_FreeCString(ctx, t);
        return JS_UNDEFINED;
    }
    if (!outer && (is(n, N_style) || is(n, N_script) || is(n, N_title) || is(n, N_textarea))) {
        JS_FreeCString(ctx, t);
        return node_set_text(ctx, self, v);
    }
    node *f = t ? fragment_of(p, t, (uint32_t)len, in, RAN_DONE) : NULL;
    JS_FreeCString(ctx, t);
    if (outer) {
        node *next = n->next;
        node_remove(p, n);
        if (f)
            put_in(ctx, p, in, f, next);
    } else {
        empty(p, n);
        if (f && !put_in(ctx, p, n, f, NULL)) {
            node_drop(p, f);
            return JS_EXCEPTION;
        }
    }
    if (f)
        node_drop(p, f);
    settle(j);
    return JS_UNDEFINED;
}

/* ------------------------------------------------- fields: value, checked, form ... */

/* The text of a field; the window ends lines with "\r\n" */
static JSValue ansi_string(JSContext *ctx, const char *t)
{
    const uint32_t size = (uint32_t)strlen(t) * 3 + 8;
    char *to = (char *)pool_get(scripts_of(ctx)->p->mem, size);
    if (!to)
        return JS_ThrowOutOfMemory(ctx);
    const uint32_t all = to_utf8(to, size, t);
    uint32_t len = 0;
    for (uint32_t i = 0; i < all; i++)
        if (to[i] != '\r')
            to[len++] = to[i];
    JSValue r = JS_NewStringLen(ctx, to, len);
    pool_put(scripts_of(ctx)->p->mem, to);
    return r;
}

static bool types_text(const field *f) { return f->type == FIELD_TEXT || f->type == FIELD_PASSWORD || f->type == FIELD_AREA; }

static JSValue option_value(JSContext *ctx, node *n)
{
    uint32_t len;
    page *p = scripts_of(ctx)->p;
    const char *v = attribute_get(n, N_value);
    if (v)
        return JS_NewString(ctx, v);
    char *t = text_of(p, n, &len);
    if (!t)
        return JS_ThrowOutOfMemory(ctx);
    uint32_t from = 0;
    while (from < len && blank(t[from]))
        from++;
    while (len > from && blank(t[len - 1]))
        len--;
    JSValue r = JS_NewStringLen(ctx, t + from, len - from);
    pool_put(p->mem, t);
    return r;
}

enum { V_VALUE, V_CHECKED, V_FORM, V_INDEX, V_OPTIONS, V_FIELDS, V_TYPE, V_DEFAULT };

static JSValue field_get(JSContext *ctx, JSValueConst self, int what)
{
    SELF(self);
    if (n->type != ELEMENT || !n->x)
        return JS_UNDEFINED;
    field *f = n->x->f;
    switch (what) {
    case V_FORM:
        return wrap(j, form_of(p, n));
    case V_OPTIONS:
        return list_new(ctx, self, n, LIST_OPTIONS);
    case V_FIELDS:
        return list_new(ctx, self, n, LIST_FIELDS);
    case V_TYPE: {
        const char *t = attribute_get(n, N_type);
        char own[24];
        if (n->name == N_button)
            return JS_NewString(ctx, f && f->type == FIELD_RESET ? "reset" : f && f->type == FIELD_BUTTON ? "button" : "submit");
        return JS_NewString(ctx, t && *t && low_name(own, sizeof(own), t) ? own : "text");
    }
    case V_INDEX: {
        int i = 0;
        for (const option *o = f ? field_options(p, f) : NULL; o; o = o->next, i++)
            if (o->f->on)
                return JS_NewInt32(ctx, i);
        return JS_NewInt32(ctx, -1);
    }
    case V_CHECKED:
        if (f && n->name == N_option) {
            for (node *s = n->parent; s; s = s->parent)
                if (is(s, N_select) && s->x && s->x->f)
                    field_options(p, s->x->f);  /* one is chosen always */
        }
        return JS_NewBool(ctx, f && f->on);
    case V_DEFAULT: {
        uint32_t len;
        char *t = text_of(p, n, &len);
        JSValue r = t ? JS_NewStringLen(ctx, t, len) : JS_ThrowOutOfMemory(ctx);
        pool_put(p->mem, t);
        return r;
    }
    default:
        break;
    }
    if (!f)
        return JS_NewString(ctx, "");
    if (n->name == N_option)
        return option_value(ctx, n);
    if (n->name == N_select) {
        for (option *o = field_options(p, f); o; o = o->next)
            if (o->f->on)
                return option_value(ctx, o->f->n);
        return JS_NewString(ctx, "");
    }
    if (types_text(f) && f->value)
        return ansi_string(ctx, f->value);
    if (f->type == FIELD_AREA)
        return ansi_string(ctx, field_area(p, f));
    const char *v = attribute_get(n, N_value);
    return JS_NewString(ctx, v ? v : f->type == FIELD_CHECK || f->type == FIELD_RADIO ? "on" : "");
}

/* UTF-8 as the fields have their text: Windows-1251, one line or several */
static char *ansi_text(page *p, const char *t, bool lines)
{
    char out[4], *to = (char *)pool_get(p->mem, strlen(t) * 2 + 4);
    uint32_t used = 0, c;
    if (!to)
        return NULL;
    while ((c = net->utf8_get(&t)) != 0) {
        if (c == '\n' && lines)
            to[used++] = '\r';
        if ((c == '\n' && lines) || c == '\t') {
            to[used++] = (char)c;
            continue;
        }
        const int m = c == '\r' || c == '\n' ? 0 : to_ansi(c, out);
        for (int i = 0; i < m; i++)
            to[used++] = out[i];
    }
    to[used] = 0;
    return to;
}

static JSValue field_put(JSContext *ctx, JSValueConst self, JSValueConst v, int what)
{
    SELF(self);
    field *f = n->type == ELEMENT && n->x ? n->x->f : NULL;
    if (!f)
        return JS_UNDEFINED;
    if (what == V_INDEX) {
        int32_t i = -1;
        JS_ToInt32(ctx, &i, v);
        for (option *o = field_options(p, f); o; o = o->next, i--) {
            o->f->on = !i;
            o->f->touched = true;
        }
    } else if (what == V_CHECKED && n->name == N_option) {
        const bool on = JS_ToBool(ctx, v) > 0;
        node *s = n->parent;
        while (s && !is(s, N_select))
            s = s->parent;
        if (s && on && s->x && s->x->f && !s->x->f->many)
            for (option *o = field_options(p, s->x->f); o; o = o->next) {
                o->f->on = false;
                o->f->touched = true;
            }
        f->on = on;
        f->touched = true;
    } else if (what == V_CHECKED) {
        const bool on = JS_ToBool(ctx, v) > 0;
        if (on != f->on && (on || f->type == FIELD_CHECK)) {
            field_click(p, f);
            if (f->type == FIELD_RADIO)         /* the one that was on is off now */
                for (node *m = p->root; m; m = step(p->root, m))
                    if (m != n && is(m, N_input) && m->x && m->x->f && m->x->f->type == FIELD_RADIO)
                        host_field(m);
        } else if (on != f->on) {
            f->on = on;
            restyle_around(p, n);
        }
        f->touched = true;
    } else {
        const char *t = JS_IsNull(v) ? NULL : JS_ToCString(ctx, v);
        if (!t && !JS_IsNull(v))
            return JS_EXCEPTION;
        if (n->name == N_select) {
            for (option *o = field_options(p, f); o; o = o->next) {
                JSValue own = option_value(ctx, o->f->n);
                const char *as = JS_ToCString(ctx, own);
                o->f->on = t && as && !strcmp(as, t);
                o->f->touched = true;
                JS_FreeCString(ctx, as);
                JS_FreeValue(ctx, own);
            }
        } else if (types_text(f)) {
            char *to = ansi_text(p, t ? t : "", f->type == FIELD_AREA);
            if (to)
                field_set(p, f, to);
            pool_put(p->mem, to);
        } else {
            attribute_set(p, n, N_value, t ? t : "");
        }
        JS_FreeCString(ctx, t);
    }
    host_field(n);
    return JS_UNDEFINED;
}

/* ---------------------------------------------------------- the style of an element */

typedef struct looks { JSValue of; node *n; bool computed; } looks;

/* Properties that are not shown here, but a script may ask whether there are such */
static const char others[] =
    " align-content all animation animation-delay animation-direction animation-duration animation-fill-mode "
    "animation-iteration-count animation-name animation-timing-function appearance aspect-ratio backdrop-filter "
    "backface-visibility background-attachment background-position background-position-x background-position-y "
    "background-repeat background-size border-bottom-left-radius border-bottom-right-radius border-image "
    "border-radius border-top-left-radius border-top-right-radius box-shadow break-inside caption-side "
    "caret-color column-count column-width columns contain direction empty-cells fill filter font-feature-settings "
    "font-variant grid-auto-columns grid-auto-rows grid-column-end grid-row-end grid-template-rows hyphens "
    "image-rendering isolation justify-items justify-self letter-spacing list-style-image list-style-position "
    "mask mask-image mix-blend-mode object-fit object-position opacity outline outline-color outline-offset "
    "outline-style outline-width overflow-anchor overflow-wrap perspective pointer-events resize "
    "scroll-behavior scroll-margin-top scroll-snap-type stroke stroke-dasharray stroke-dashoffset stroke-width "
    "tab-size table-layout text-align-last text-overflow text-rendering text-shadow touch-action transform-origin "
    "transform-style transition transition-delay transition-duration transition-property "
    "transition-timing-function unicode-bidi user-select will-change word-break word-spacing word-wrap "
    "writing-mode zoom ";

static bool css_known(const char *t)
{
    const uint32_t len = (uint32_t)strlen(t);
    if ((t[0] == '-' && t[1] == '-') || style_knows(t, len))
        return true;
    if (*t == '-') {                    /* -webkit- ... */
        t++;
        t += until(t, "-");
        return *t && css_known(t + 1);
    }
    for (const char *c = others; (c = strchr(c, ' ')) != NULL && c[1]; c++)
        if (!strncmp(c + 1, t, len) && c[1 + len] == ' ')
            return true;
    return false;
}

/* backgroundColor, cssFloat, WebkitTransform as in CSS; false: no property */
static bool css_name(char *to, uint32_t size, const char *t)
{
    uint32_t used = 0;
    if (!strcmp(t, "cssFloat"))
        t = "float";
    if (!strncmp(t, "webkit", 6) || !strncmp(t, "moz", 3) || (!strncmp(t, "ms", 2) && t[2] >= 'A' && t[2] <= 'Z'))
        to[used++] = '-';
    for (; *t; t++) {
        if (used + 3 > size)
            return false;
        if (*t >= 'A' && *t <= 'Z') {
            to[used++] = '-';
            to[used++] = (char)(*t + 0x20);
        } else {
            to[used++] = *t;
        }
    }
    to[used] = 0;
    return used && css_known(to);
}

/* The next declaration in a style attribute: where its value is; NULL: no more */
static const char *declaration(const char **from, uint32_t *name_len, const char **value, uint32_t *value_len)
{
    const char *t = *from;
    while (blank(*t) || *t == ';')
        t++;
    if (!*t)
        return NULL;
    const char *const start = t;
    t += until(t, ":;");
    *name_len = (uint32_t)(t - start);
    while (*name_len && blank(start[*name_len - 1]))
        --*name_len;
    if (*t == ':')
        t++;
    while (blank(*t))
        t++;
    *value = t;
    char quote = 0;
    int depth = 0;
    for (; *t && (quote || depth || *t != ';'); t++) {
        if (quote) {
            quote = *t == quote ? 0 : quote;
        } else if (*t == '"' || *t == '\'') {
            quote = *t;
        } else {
            depth += *t == '(';
            depth -= *t == ')' && depth;
        }
    }
    *value_len = (uint32_t)(t - *value);
    while (*value_len && blank((*value)[*value_len - 1]))
        --*value_len;
    *from = t;
    return start;
}

static bool same_name(const char *a, uint32_t len, const char *b)
{
    for (uint32_t i = 0; i < len; i++)
        if ((a[i] >= 'A' && a[i] <= 'Z' && b[0] != '-' ? a[i] + 0x20 : a[i]) != b[i])
            return false;
    return !b[len];
}

static JSValue style_read(JSContext *ctx, const looks *l, const char *what, bool important)
{
    page *p = scripts_of(ctx)->p;
    if (l->computed) {
        static const char *const fixed[][2] = {
            { "opacity", "1" }, { "transform", "none" }, { "transition-duration", "0s" }, { "transition-delay", "0s" },
            { "animation-duration", "0s" }, { "animation-delay", "0s" }, { "animation-name", "none" },
            { "transition-property", "all" }, { "box-shadow", "none" }, { "filter", "none" }, { "zoom", "1" },
            { "pointer-events", "auto" }, { "direction", "ltr" }, { "background-image", "none" }
        };
        char t[200];
        if (l->n->flags & F_IN && l->n->type == ELEMENT) {
            if (!strcmp(what, "width") || !strcmp(what, "height") || !strcmp(what, "left") || !strcmp(what, "top"))
                host_layout();
            if (property_text(p, l->n, what, t, sizeof(t)))
                return JS_NewString(ctx, t);
        }
        for (unsigned i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++)
            if (!strcmp(what, fixed[i][0]))
                return JS_NewString(ctx, fixed[i][1]);
        return JS_NewString(ctx, "");
    }
    const char *t = attribute_get(l->n, N_style), *name, *value, *found = NULL;
    uint32_t len, value_len, found_len = 0;
    while (t && (name = declaration(&t, &len, &value, &value_len)) != NULL)
        if (same_name(name, len, what)) {
            found = value;
            found_len = value_len;
        }
    const char *mark = NULL;            /* !important is not of the value */
    for (uint32_t i = 0; i < found_len; i++)
        if (found[i] == '!')
            mark = found + i;
    if (important)
        return JS_NewString(ctx, mark ? "important" : "");
    if (mark) {
        found_len = (uint32_t)(mark - found);
        while (found_len && blank(found[found_len - 1]))
            found_len--;
    }
    return JS_NewStringLen(ctx, found ? found : "", found_len);
}

/* value "": it goes */
static void style_write(scripts *j, const looks *l, const char *what, const char *value, bool important)
{
    page *p = j->p;
    if (l->computed)
        return;
    while (blank(*value))
        value++;
    int n = (int)strlen(value);
    while (n && blank(value[n - 1]))
        n--;
    const char *own = attribute_get(l->n, N_style), *t = own ? own : "", *name, *old;
    uint32_t len, old_len, used = 0;
    if (*value && !style_takes(p, what, value))
        return;                         /* as if it had not been said */
    char *to = (char *)pool_get(p->mem, strlen(t) + strlen(t) / 2 + strlen(what) + strlen(value) + 32);
    if (!to)
        return;
    bool done = !*value;
    while ((name = declaration(&t, &len, &old, &old_len)) != NULL) {
        const bool this_one = same_name(name, len, what);
        if (this_one && done)
            continue;
        if (used)
            to[used++] = ' ';
        memcpy(to + used, name, len);
        used += len;
        to[used++] = ':';
        to[used++] = ' ';
        if (this_one) {
            used += (uint32_t)sprintf(to + used, "%.*s%s", n, value, important ? " !important" : "");
            done = true;
        } else {
            memcpy(to + used, old, old_len);
            used += old_len;
        }
        to[used++] = ';';
    }
    if (!done)
        used += (uint32_t)sprintf(to + used, "%s%s: %.*s%s;", used ? " " : "", what, n, value,
                                  important ? " !important" : "");
    to[used] = 0;
    if (used || own)
        attribute_set(p, l->n, N_style, to);
    pool_put(p->mem, to);
}

static looks *looks_of(JSContext *ctx, JSValueConst v)
{
    return (looks *)JS_GetOpaque(v, scripts_of(ctx)->style_class);
}

static void looks_gone(JSRuntime *rt, JSValueConst v)
{
    scripts *j = (scripts *)JS_GetRuntimeOpaque(rt);
    looks *l = (looks *)JS_GetOpaque(v, j->style_class);
    if (!l)
        return;
    JS_FreeValueRT(rt, l->of);
    pool_put(j->p->mem, l);
}

static void looks_mark(JSRuntime *rt, JSValueConst v, JS_MarkFunc *mark)
{
    const looks *l = (const looks *)JS_GetOpaque(v, ((scripts *)JS_GetRuntimeOpaque(rt))->style_class);
    if (l)
        JS_MarkValue(rt, l->of, mark);
}

/* $.style(element, computed) */
METHOD(looks_new_of)
{
    SELF(argv[0]);
    looks *l = (looks *)pool_clear(p->mem, sizeof(looks));
    if (!l)
        return JS_ThrowOutOfMemory(ctx);
    JSValue v = JS_NewObjectProtoClass(ctx, j->of_style, j->style_class);
    if (JS_IsException(v)) {
        pool_put(p->mem, l);
        return v;
    }
    l->of = JS_DupValue(ctx, argv[0]);
    l->n = n;
    l->computed = argc > 1 && JS_ToBool(ctx, argv[1]) > 0;
    JS_SetOpaque(v, l);
    return v;
}

static int looks_own(JSContext *ctx, JSPropertyDescriptor *desc, JSValueConst v, JSAtom prop)
{
    const looks *l = looks_of(ctx, v);
    char what[64];
    uint32_t i;
    JSValue hold;
    int r = 0;
    if (!l || atom_number(prop, &i))
        return 0;
    const char *t = atom_text(ctx, prop, &hold);
    if (t && css_name(what, sizeof(what), t))
        r = answer(ctx, desc, desc ? style_read(ctx, l, what, false) : JS_UNDEFINED);
    JS_FreeCString(ctx, t);
    JS_FreeValue(ctx, hold);
    return r;
}

static int looks_set(JSContext *ctx, JSValueConst v, JSAtom prop, JSValueConst value, JSValueConst receiver, int flags)
{
    const looks *l = looks_of(ctx, v);
    char what[64];
    uint32_t i;
    JSValue hold;
    int r = 1;
    (void)receiver;
    (void)flags;
    if (!l || atom_number(prop, &i))
        return 1;
    const char *t = atom_text(ctx, prop, &hold);
    const bool all = t && !strcmp(t, "cssText");
    if (all || (t && css_name(what, sizeof(what), t))) {
        const char *to = JS_IsNull(value) ? NULL : JS_ToCString(ctx, value);
        if (!to && !JS_IsNull(value))
            r = -1;
        else if (!all)
            style_write(scripts_of(ctx), l, what, to ? to : "", false);
        else if (!l->computed)
            attribute_set(scripts_of(ctx)->p, l->n, N_style, to ? to : "");
        JS_FreeCString(ctx, to);
        settle(scripts_of(ctx));
    } else {
        r = JS_DefinePropertyValue(ctx, v, prop, JS_DupValue(ctx, value), JS_PROP_C_W_E);
    }
    JS_FreeCString(ctx, t);
    JS_FreeValue(ctx, hold);
    return r;
}

static JSClassExoticMethods looks_exotic = { .get_own_property = looks_own, .set_property = looks_set };

/* install(6): getPropertyValue(), setProperty() ... */
static JSValue style_method(JSContext *ctx, JSValueConst self, int argc, JSValueConst *argv, int what)
{
    const looks *l = looks_of(ctx, self);
    char name_[64];
    if (!l)
        return JS_UNDEFINED;
    const char *t = JS_ToCString(ctx, argv[0]), *v = NULL;
    if (!t)
        return JS_EXCEPTION;
    if (t[0] == '-' && t[1] == '-')
        snprintf(name_, sizeof(name_), "%s", t);
    else
        low_name(name_, sizeof(name_), t);
    JS_FreeCString(ctx, t);
    JSValue r = JS_UNDEFINED;
    if (what < 2) {
        r = style_read(ctx, l, name_, what == 1);
    } else if (what == 2) {             /* setProperty */
        v = argc > 1 && !JS_IsNull(argv[1]) ? JS_ToCString(ctx, argv[1]) : NULL;
        const char *how = argc > 2 && JS_IsString(argv[2]) ? JS_ToCString(ctx, argv[2]) : NULL;
        style_write(scripts_of(ctx), l, name_, v ? v : "", how && *how);
        JS_FreeCString(ctx, how);
        JS_FreeCString(ctx, v);
    } else {                            /* removeProperty */
        r = style_read(ctx, l, name_, false);
        style_write(scripts_of(ctx), l, name_, "", false);
    }
    settle(scripts_of(ctx));
    return r;
}

GETTER(style_text)
{
    const looks *l = looks_of(ctx, self);
    const char *t = l && !l->computed ? attribute_get(l->n, N_style) : NULL;
    return JS_NewString(ctx, t ? t : "");
}

GETTER(style_length)
{
    const looks *l = looks_of(ctx, self);
    const char *t = l && !l->computed ? attribute_get(l->n, N_style) : NULL, *value;
    uint32_t len, value_len;
    int count = 0;
    while (t && declaration(&t, &len, &value, &value_len))
        count++;
    return JS_NewInt32(ctx, count);
}

METHOD(style_item)
{
    const looks *l = looks_of(ctx, self);
    const char *t = l && !l->computed ? attribute_get(l->n, N_style) : NULL, *value, *own;
    uint32_t len, value_len;
    int32_t i = 0;
    (void)argc;
    JS_ToInt32(ctx, &i, argv[0]);
    while (t && (own = declaration(&t, &len, &value, &value_len)) != NULL)
        if (!i--)
            return JS_NewStringLen(ctx, own, len);
    return JS_NewString(ctx, "");
}

/* -------------------------------------------------- $: what prelude.js has of here */

METHOD(m_install);
METHOD(m_reflect);

/* $.proto(element, prototype) */
METHOD(m_proto)
{
    scripts *j = scripts_of(ctx);
    const char *t = JS_ToCString(ctx, argv[0]);
    if (!t)
        return JS_EXCEPTION;
    JSValue *to = NULL;
    if (*t == '#')
        to = t[1] == 't' ? &j->of_text : t[1] == 'c' ? &j->of_comment : t[1] == 'f' ? &j->of_fragment :
             t[1] == 's' ? &j->of_drawing : &j->of_document;
    else {
        const name n = *t ? name_find(j->p, t, (uint32_t)strlen(t)) : 0;
        if (n < N_KNOWN && (n || !*t))
            to = &j->protos[n];
    }
    if (to) {
        JS_FreeValue(ctx, *to);
        *to = JS_DupValue(ctx, argv[1]);
    }
    JS_FreeCString(ctx, t);
    return JS_UNDEFINED;
}

/* The nodes that are new: the object, or an exception */
static JSValue made(JSContext *ctx, node *n)
{
    if (!n)
        return JS_ThrowOutOfMemory(ctx);
    JSValue v = wrap(scripts_of(ctx), n);
    if (JS_IsException(v))
        node_drop(scripts_of(ctx)->p, n);
    return v;
}

METHOD(m_element)
{
    const name what = name_arg(ctx, argv[0], true);
    const char *t = name_text(scripts_of(ctx)->p, what);
    if (!what || !((*t >= 'a' && *t <= 'z') || (uint8_t)*t >= 0x80 || *t == '_') || t[until(t, " <>/\"'=")])
        return bad(ctx, "InvalidCharacterError", "not a name for an element");
    if (what == N_svg)
        scripts_of(ctx)->p->drawings = true;
    return made(ctx, node_new(scripts_of(ctx)->p, ELEMENT, what));
}

static JSValue new_text(JSContext *ctx, JSValueConst v, int type)
{
    size_t len;
    const char *t = JS_ToCStringLen(ctx, &len, v);
    if (!t)
        return JS_EXCEPTION;
    node *n = text_new(scripts_of(ctx)->p, (uint8_t)type, t, (uint32_t)len);
    JS_FreeCString(ctx, t);
    return made(ctx, n);
}

METHOD(m_text) { return new_text(ctx, argv[0], TEXT); }
METHOD(m_comment) { return new_text(ctx, argv[0], COMMENT); }
METHOD(m_fragment) { return made(ctx, node_new(scripts_of(ctx)->p, FRAGMENT, 0)); }

METHOD(m_new_document)
{
    page *p = scripts_of(ctx)->p;
    node *d = node_new(p, DOCUMENT, 0), *html = node_new(p, ELEMENT, N_html), *head = node_new(p, ELEMENT, N_head),
         *body = node_new(p, ELEMENT, N_body);
    if (!d || !html || !head || !body)
        return JS_ThrowOutOfMemory(ctx);
    node_insert(p, d, html, NULL);
    node_insert(p, html, head, NULL);
    node_insert(p, html, body, NULL);
    return made(ctx, d);
}

/* $.parse(text, element or null, its scripts are to run) */
METHOD(m_parse)
{
    size_t len;
    scripts *j = scripts_of(ctx);
    const char *t = JS_ToCStringLen(ctx, &len, argv[0]);
    if (!t)
        return JS_EXCEPTION;
    const bool runs = argc > 2 && JS_ToBool(ctx, argv[2]) > 0;
    node *f = fragment_of(j->p, t, (uint32_t)len, argc > 1 ? node_of(j, argv[1]) : NULL,
                          !runs ? RAN_DONE : j->phase == RUNNING ? RAN_PAGE : RAN_NOT);
    JS_FreeCString(ctx, t);
    return made(ctx, f);
}

METHOD(m_html)
{
    SELF(argv[0]);
    return html_of(ctx, p, n, argc > 1 && JS_ToBool(ctx, argv[1]) > 0);
}

METHOD(m_part)
{
    SELF(argv[0]);
    int32_t body = 0;
    JS_ToInt32(ctx, &body, argv[1]);
    for (node *top = n->first; top; top = top->next)
        for (node *m = top->type == ELEMENT ? top->first : NULL; m; m = m->next)
            if (is(m, body ? N_body : N_head) || (body && is(m, N_frameset)))
                return wrap(j, m);
    return JS_NULL;
}

METHOD(m_by_id)
{
    SELF(argv[0]);
    const char *t = JS_ToCString(ctx, argv[1]);
    const name what = t ? name_find(p, t, (uint32_t)strlen(t)) : 0;
    JS_FreeCString(ctx, t);
    if (n == p->root)
        return wrap(j, node_by_id(p, what));
    for (node *m = n; what && m; m = next_node(n, m))
        if (m->type == ELEMENT && m->name_count && m->names[0] == what)
            return wrap(j, m);
    return JS_NULL;
}

/* $.names(of a document or null, the prototype behind it) */
METHOD(m_names)
{
    scripts *j = scripts_of(ctx);
    JSValue v = JS_NewObjectProtoClass(ctx, argv[1], j->names_class);
    if (!JS_IsException(v) && !JS_IsNull(argv[0]))
        JS_SetOpaque(v, j);
    return v;
}

METHOD(m_has_class)
{
    SELF(argv[0]);
    const char *t = JS_ToCString(ctx, argv[1]);
    const name what = t ? name_find(p, t, (uint32_t)strlen(t)) : 0;
    JS_FreeCString(ctx, t);
    return JS_NewBool(ctx, what && n->type == ELEMENT && has_class(n, what));
}

/* About the text as the screen has it: lines where blocks are */
METHOD(m_inner_text)
{
    SELF(argv[0]);
    if (!in_document(n))
        return node_text(ctx, argv[0]);
    char *to = NULL;
    uint32_t used = 0, room = 0;
    bool line = false, space = false;
    style_force(p, n);
    for (const node *m = n; m; ) {
        const uint8_t display = m->type == ELEMENT ? box_of(p, m)->display : D_INLINE;
        const uint32_t len = m->type == TEXT ? m->len : 0;
        if (used + len + 4 > room) {
            room = room * 2 + len + 256;
            char *more = (char *)pool_resize(p->mem, to, room);
            if (!more)
                break;
            to = more;
        }
        if (m->type == ELEMENT && (display == D_NONE || is(m, N_script) || is(m, N_style)) && m != n) {
            m = next_beyond(n, m);
            continue;
        }
        if (is(m, N_br)) {
            to[used++] = '\n';
            space = line = false;
        } else if (m != n && m->type == ELEMENT && display != D_INLINE && display != D_CONTENTS &&
                   display != D_INLINE_BLOCK && display != D_INLINE_FLEX) {
            line = used > 0;
        }
        const bool as_is = m->type == TEXT && m->parent && style_of(p, m->parent)->space >= SPACE_PRE;
        for (uint32_t i = 0; i < len; i++) {
            const char c = m->text[i];
            if (blank(c) && !as_is) {
                space = true;
                continue;
            }
            if (line && used && to[used - 1] != '\n')
                to[used++] = '\n';
            else if (space && used && to[used - 1] != '\n' && used + 1 < room)
                to[used++] = ' ';
            line = space = false;
            to[used++] = c;
            if (used + len - i + 4 > room) {
                room = room + room / 2 + 256;
                char *more = (char *)pool_resize(p->mem, to, room);
                if (!more)
                    break;
                to = more;
            }
        }
        const node *next = next_node(n, m);
        if (next && next->parent != m && next->parent != m->parent)
            line = line || used > 0;
        m = next;
    }
    JSValue r = JS_NewStringLen(ctx, to ? to : "", used);
    pool_put(p->mem, to);
    return r;
}

/* $.rect(element): where it is in the window, x, y, w, h */
METHOD(m_rect)
{
    SELF(argv[0]);
    int view[6];
    RECT r;
    host_layout();
    host_view(view);
    node_rect(p, n, &r);
    const bool there = r.right > r.left || r.bottom > r.top || r.top || r.left;
    const int of[4] = { there ? r.left - view[2] : 0, there ? r.top - view[3] : 0, r.right - r.left, r.bottom - r.top };
    JSValue all = JS_NewArray(ctx);
    for (uint32_t i = 0; i < 4; i++)
        JS_SetPropertyUint32(ctx, all, i, JS_NewInt32(ctx, of[i]));
    return all;
}

/* Of what offsetLeft counts from */
static node *offset_parent(page *p, node *n)
{
    for (node *m = n->parent; m && m->type == ELEMENT; m = m->parent)
        if (m == p->body || box_of(p, m)->position != POS_STATIC || is(m, N_td) || is(m, N_th) || is(m, N_table))
            return m;
    return NULL;
}

METHOD(m_offset_parent)
{
    SELF(argv[0]);
    if (!in_document(n))
        return JS_NULL;
    style_force(p, n);
    return n == p->body || box_of(p, n)->position == POS_FIXED ? JS_NULL : wrap(j, offset_parent(p, n));
}

/* clientWidth ... offsetTop: what as in prelude.js */
METHOD(m_size)
{
    SELF(argv[0]);
    int32_t what = 0;
    int view[6], v = 0;
    RECT r, up = { 0, 0, 0, 0 };
    JS_ToInt32(ctx, &what, argv[1]);
    if (n->type != ELEMENT || !in_document(n))
        return JS_NewInt32(ctx, 0);
    host_layout();
    host_view(view);
    node_rect(p, n, &r);
    const box *b = box_of(p, n);
    const bool whole = n == p->html;
    switch (what) {
    case 0: v = whole ? view[0] : r.right - r.left - b->border[LEFT] - b->border[RIGHT]; break;
    case 1: v = whole ? view[1] : r.bottom - r.top - b->border[TOP] - b->border[BOTTOM]; break;
    case 2: v = b->border[LEFT]; break;
    case 3: v = b->border[TOP]; break;
    case 4: v = whole || n == p->body ? LARGER(p->width, view[0]) : r.right - r.left - b->border[LEFT] - b->border[RIGHT]; break;
    case 5: v = whole || n == p->body ? LARGER(p->height, view[1]) : r.bottom - r.top - b->border[TOP] - b->border[BOTTOM]; break;
    case 6: v = r.right - r.left; break;
    case 7: v = r.bottom - r.top; break;
    default: {
        const node *m = offset_parent(p, n);
        if (m && m != p->body)
            node_rect(p, m, &up);
        v = what == 8 ? r.left - up.left : r.top - up.top;
        break;
    }
    }
    return JS_NewInt32(ctx, LARGER(v, what < 8 ? 0 : v));
}

METHOD(m_at_point)
{
    scripts *j = scripts_of(ctx);
    int view[6];
    int32_t x = 0, y = 0;
    target t;
    JS_ToInt32(ctx, &x, argv[0]);
    JS_ToInt32(ctx, &y, argv[1]);
    host_layout();
    host_view(view);
    if (x < 0 || y < 0 || x >= view[0] || y >= view[1])
        return JS_NULL;
    page_at(j->p, x + view[2], y + view[3], &t);
    return wrap(j, t.at ? t.at : j->p->body);
}

METHOD(m_view)
{
    int view[6];
    host_view(view);
    JSValue all = JS_NewArray(ctx);
    for (uint32_t i = 0; i < 6; i++)
        JS_SetPropertyUint32(ctx, all, i, JS_NewInt32(ctx, view[i]));
    return all;
}

METHOD(m_scroll)
{
    double x = 0, y = 0;
    JS_ToFloat64(ctx, &x, argv[0]);
    JS_ToFloat64(ctx, &y, argv[1]);
    host_layout();
    host_scroll((int)(x > -1e6 && x < 1e6 ? x : 0), (int)(y > -1e8 && y < 1e8 ? y : 0));
    return JS_UNDEFINED;
}

METHOD(m_reveal)
{
    SELF(argv[0]);
    RECT r;
    host_layout();
    node_rect(p, n, &r);
    int view[6];
    host_view(view);
    if (in_document(n) && (r.top < view[3] || r.bottom > view[3] + view[1]))
        host_scroll(view[2], r.top);
    return JS_UNDEFINED;
}

METHOD(m_focus)
{
    scripts *j = scripts_of(ctx);
    node *n = node_of(j, argv[0]);
    if (!n || (in_document(n) && n->type == ELEMENT))
        host_focus(n);
    return JS_UNDEFINED;
}

METHOD(m_focused) { return wrap(scripts_of(ctx), scripts_of(ctx)->p->focus); }

/* $.picture(img): width, height, whether it has come */
METHOD(m_picture)
{
    SELF(argv[0]);
    const picture *q = is(n, N_img) && n->x && n->x->img ? image_picture(n) : NULL;
    const bool here = q && q->state == PIC_GOOD;
    JSValue all = JS_NewArray(ctx);
    JS_SetPropertyUint32(ctx, all, 0, JS_NewInt32(ctx, here ? q->w : !in_document(n)));
    JS_SetPropertyUint32(ctx, all, 1, JS_NewInt32(ctx, here ? q->h : !in_document(n)));
    JS_SetPropertyUint32(ctx, all, 2, JS_NewBool(ctx, !in_document(n) || !q || q->state != PIC_WAITS));
    return all;
}

METHOD(m_active)
{
    SELF(argv[0]);
    return wrap(j, node_active(p, n));
}

METHOD(m_activate)
{
    SELF(argv[0]);
    if (in_document(n))
        host_activate(n);
    return JS_UNDEFINED;
}

/* The one that a click on this one switches off */
METHOD(m_radio)
{
    SELF(argv[0]);
    const char *own = attribute_get(n, N_name);
    const node *form = form_of(p, n);
    node *const top = root_of(n);
    for (node *m = own ? step(top, top) : NULL; m; m = step(top, m))
        if (is(m, N_input) && m->x && m->x->f && m->x->f->type == FIELD_RADIO && m->x->f->on &&
            has_name(m, own) && form_of(p, m) == form)
            return wrap(j, m);
    return JS_NULL;
}

METHOD(m_submit)
{
    SELF(argv[0]);
    if (is(n, N_form))
        host_submit(n, argc > 1 ? node_of(j, argv[1]) : NULL);
    return JS_UNDEFINED;
}

METHOD(m_reset)
{
    SELF(argv[0]);
    if (is(n, N_form))
        form_reset(p, n);
    return JS_UNDEFINED;
}

METHOD(m_form_data)
{
    SELF(argv[0]);
    node *by = argc > 1 ? node_of(j, argv[1]) : NULL;
    char *t = is(n, N_form) ? form_data(p, n, by ? node_field(by) : NULL, DOS_NET_UTF8) : NULL;
    JSValue r = JS_NewString(ctx, t ? t : "");
    free(t);
    return r;
}

METHOD(m_log)
{
    const char *t = JS_ToCString(ctx, argv[0]);
    if (t)
        host_log(t);
    JS_FreeCString(ctx, t);
    return t ? JS_UNDEFINED : JS_EXCEPTION;
}

METHOD(m_say)
{
    const char *t = JS_ToCString(ctx, argv[0]);
    if (t)
        host_say(t);
    JS_FreeCString(ctx, t);
    return JS_UNDEFINED;
}

/* $.dialog(0 alert, 1 confirm, 2 prompt; text, text to begin with) */
METHOD(m_dialog)
{
    int32_t kind = 0;
    JS_ToInt32(ctx, &kind, argv[0]);
    const char *t = JS_ToCString(ctx, argv[1]), *old = t ? JS_ToCString(ctx, argv[2]) : NULL;
    if (!old) {
        JS_FreeCString(ctx, t);
        return JS_EXCEPTION;
    }
    char *typed = NULL;
    const bool yes = host_dialog(kind, t, old, &typed);
    JS_FreeCString(ctx, old);
    JS_FreeCString(ctx, t);
    JSValue r = kind == 1 ? JS_NewBool(ctx, yes) : kind == 2 ? yes && typed ? JS_NewString(ctx, typed) : JS_NULL :
                JS_UNDEFINED;
    free(typed);
    return r;
}

METHOD(m_titled)
{
    host_titled();
    return JS_UNDEFINED;
}

METHOD(m_quirks) { return JS_NewBool(ctx, scripts_of(ctx)->p->quirks); }
METHOD(m_url) { return JS_NewString(ctx, host_url()); }
METHOD(m_base) { return JS_NewString(ctx, host_base()); }
METHOD(m_referrer) { return JS_NewString(ctx, host_referrer()); }
METHOD(m_agent) { return JS_NewString(ctx, host_agent()); }

METHOD(m_cookies)
{
    char *t = host_cookies();
    JSValue r = JS_NewString(ctx, t ? t : "");
    free(t);
    return r;
}

METHOD(m_cookie)
{
    const char *t = JS_ToCString(ctx, argv[0]);
    if (t)
        host_cookie(t);
    JS_FreeCString(ctx, t);
    return JS_UNDEFINED;
}

METHOD(m_go)
{
    const char *t = JS_ToCString(ctx, argv[0]);
    if (t)
        host_go(t, argc > 1 && JS_ToBool(ctx, argv[1]) > 0);
    JS_FreeCString(ctx, t);
    return JS_UNDEFINED;
}

METHOD(m_reload)
{
    host_reload();
    return JS_UNDEFINED;
}

METHOD(m_back)
{
    int32_t step_ = 0;
    JS_ToInt32(ctx, &step_, argv[0]);
    host_back(step_);
    return JS_UNDEFINED;
}

METHOD(m_visits) { return JS_NewInt32(ctx, host_visits()); }
METHOD(m_state) { return text_value(scripts_of(ctx), host_state()); }

METHOD(m_put_state)
{
    const char *url = JS_ToCString(ctx, argv[0]), *state = JS_IsNull(argv[1]) ? NULL : JS_ToCString(ctx, argv[1]);
    if (url)
        host_put_state(url, state, JS_ToBool(ctx, argv[2]) > 0);
    JS_FreeCString(ctx, state);
    JS_FreeCString(ctx, url);
    return JS_UNDEFINED;
}

METHOD(m_now) { return JS_NewFloat64(ctx, GetTickCount()); }

/* The next timer is in so many milliseconds, or before */
static void wake(scripts *j, double ms)
{
    const uint32_t at = GetTickCount() + (uint32_t)(ms > 1e9 ? 1e9 : ms > 0 ? ms : 0);
    if (!j->timed || (int32_t)(at - j->due) < 0)
        j->due = at;
    j->timed = true;
}

METHOD(m_wake)
{
    double ms = 0;
    JS_ToFloat64(ctx, &ms, argv[0]);
    wake(scripts_of(ctx), ms);
    return JS_UNDEFINED;
}

METHOD(m_watch)
{
    const char *t = JS_ToCString(ctx, argv[0]);
    if (t)
        watch(scripts_of(ctx), t);
    JS_FreeCString(ctx, t);
    return JS_UNDEFINED;
}

METHOD(m_observe)
{
    scripts_of(ctx)->observed = JS_ToBool(ctx, argv[0]) > 0;
    return JS_UNDEFINED;
}

METHOD(m_customs)
{
    scripts_of(ctx)->customs = true;
    return JS_UNDEFINED;
}

METHOD(m_supports)
{
    const char *t = JS_ToCString(ctx, argv[0]);
    const bool ok = t && style_supports(scripts_of(ctx)->p, t);
    JS_FreeCString(ctx, t);
    return JS_NewBool(ctx, ok);
}

METHOD(m_media)
{
    const char *t = JS_ToCString(ctx, argv[0]);
    const bool ok = t && media_fits(scripts_of(ctx)->p, t);
    JS_FreeCString(ctx, t);
    return JS_NewBool(ctx, ok);
}

/* $.sheet_text(style, text): the rules of the sheet, its text stays */
METHOD(m_sheet_text)
{
    size_t len;
    SELF(argv[0]);
    const char *t = JS_ToCStringLen(ctx, &len, argv[1]);
    if (t)
        sheet_rules(p, n, t, (uint32_t)len);
    JS_FreeCString(ctx, t);
    return JS_UNDEFINED;
}

METHOD(m_sheet_there)
{
    SELF(argv[0]);
    for (const sheet *s = p->sheets; s; s = s->next)
        if (s->n == n)
            return JS_TRUE;
    return JS_FALSE;
}

METHOD(m_encode)
{
    size_t len;
    const char *t = JS_ToCStringLen(ctx, &len, argv[0]);
    if (!t)
        return JS_EXCEPTION;
    JSValue r = JS_NewUint8ArrayCopy(ctx, (const uint8_t *)t, len);
    JS_FreeCString(ctx, t);
    return r;
}

/* $.decode(bytes, charset) */
METHOD(m_decode)
{
    size_t len;
    const uint8_t *from = JS_GetUint8Array(ctx, &len, argv[0]);
    if (!from) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        return JS_NewString(ctx, "");
    }
    char what[80] = "text/plain; charset=";
    const char *t = JS_ToCString(ctx, argv[1]);
    if (t)
        snprintf(what + 20, sizeof(what) - 20, "%s", t);
    JS_FreeCString(ctx, t);
    const int charset = net->charset_of(what);
    if (len >= 3 && from[0] == 0xEF && from[1] == 0xBB && from[2] == 0xBF) {
        from += 3;
        len -= 3;
    }
    if (charset <= DOS_NET_UTF8)
        return JS_NewStringLen(ctx, (const char *)from, len);
    pool *mem = scripts_of(ctx)->p->mem;
    char *to = (char *)pool_get(mem, len * 3 + 1), *at = to;
    if (!to)
        return JS_ThrowOutOfMemory(ctx);
    for (size_t i = 0; i < len; i++)
        at = net->utf8_put(at, from[i] < 0x80 ? from[i] : net->to_unicode(charset, from[i]));
    JSValue r = JS_NewStringLen(ctx, to, (size_t)(at - to));
    pool_put(mem, to);
    return r;
}

METHOD(m_data)
{
    uint32_t len = 0;
    const char *t = JS_ToCString(ctx, argv[0]);
    uint8_t *all = t ? host_data(t, &len) : NULL;
    JS_FreeCString(ctx, t);
    JSValue r = all ? JS_NewUint8ArrayCopy(ctx, all, len) : JS_NULL;
    free(all);
    return r;
}

/* $.request(number or 0: wait for it, method, url, head, body, its type, credentials) */
METHOD(m_request)
{
    scripts *j = scripts_of(ctx);
    request r;
    int32_t id = 0;
    size_t len = 0;
    memset(&r, 0, sizeof(r));
    JS_ToInt32(ctx, &id, argv[0]);
    const char *method = JS_ToCString(ctx, argv[1]), *url = JS_ToCString(ctx, argv[2]),
               *head = JS_ToCString(ctx, argv[3]), *type = JS_ToCString(ctx, argv[5]),
               *how = JS_ToCString(ctx, argv[6]), *text = NULL;
    r.id = id;
    r.method = method;
    r.url = url;
    r.head = head;
    r.type = type;
    r.credentials = !how || !strcmp(how, "omit") ? 0 : !strcmp(how, "include") ? 2 : 1;
    if (JS_IsString(argv[4])) {
        r.body = (const uint8_t *)(text = JS_ToCStringLen(ctx, &len, argv[4]));
    } else if (JS_IsObject(argv[4])) {
        r.body = JS_GetUint8Array(ctx, &len, argv[4]);
        if (!r.body)
            JS_FreeValue(ctx, JS_GetException(ctx));
    }
    r.length = (uint32_t)len;
    JSValue v = JS_UNDEFINED;
    if (method && url && head && type) {
        if (id) {
            host_request(&r);
        } else {
            reply a;
            memset(&a, 0, sizeof(a));
            host_request_now(&r, &a);
            v = JS_NewArray(ctx);
            JS_SetPropertyUint32(ctx, v, 0, JS_NewUint32(ctx, a.status));
            JS_SetPropertyUint32(ctx, v, 1, JS_NewString(ctx, a.url ? a.url : ""));
            JS_SetPropertyUint32(ctx, v, 2, JS_NewString(ctx, a.head ? a.head : ""));
            JS_SetPropertyUint32(ctx, v, 3, JS_NewUint8ArrayCopy(ctx, a.data ? a.data : (const uint8_t *)"", a.len));
            host_reply_done(&a);
        }
    }
    (void)j;
    JS_FreeCString(ctx, text);
    JS_FreeCString(ctx, how);
    JS_FreeCString(ctx, type);
    JS_FreeCString(ctx, head);
    JS_FreeCString(ctx, url);
    JS_FreeCString(ctx, method);
    return v;
}

METHOD(m_cancel)
{
    int32_t id = 0;
    JS_ToInt32(ctx, &id, argv[0]);
    host_cancel(id);
    return JS_UNDEFINED;
}

METHOD(m_stored)
{
    int32_t kind = 0;
    const char *key, *value;
    uint32_t count = 0;
    JS_ToInt32(ctx, &kind, argv[0]);
    JSValue all = JS_NewArray(ctx);
    for (const void *at = NULL; (at = host_stored(kind, at, &key, &value)) != NULL; ) {
        JSValue pair = JS_NewArray(ctx);
        JS_SetPropertyUint32(ctx, pair, 0, JS_NewString(ctx, key));
        JS_SetPropertyUint32(ctx, pair, 1, JS_NewString(ctx, value));
        JS_SetPropertyUint32(ctx, all, count++, pair);
    }
    return all;
}

METHOD(m_store)
{
    int32_t kind = 0;
    JS_ToInt32(ctx, &kind, argv[0]);
    const char *key = JS_ToCString(ctx, argv[1]), *value = JS_IsNull(argv[2]) ? NULL : JS_ToCString(ctx, argv[2]);
    const bool ok = key && host_store(kind, key, value);
    JS_FreeCString(ctx, value);
    JS_FreeCString(ctx, key);
    return JS_NewBool(ctx, ok);
}

/* $.content(template): what is in it, taken out of it */
METHOD(m_content)
{
    SELF(argv[0]);
    node *f = node_new(p, FRAGMENT, 0);
    while (f && n->first)
        node_insert(p, f, n->first, NULL);
    return made(ctx, f);
}

static const JSCFunctionListEntry tools[] = {
    JS_CFUNC_DEF("install", 2, m_install), JS_CFUNC_DEF("reflect", 2, m_reflect), JS_CFUNC_DEF("proto", 2, m_proto),
    JS_CFUNC_DEF("element", 1, m_element), JS_CFUNC_DEF("text", 1, m_text), JS_CFUNC_DEF("comment", 1, m_comment),
    JS_CFUNC_DEF("fragment", 0, m_fragment), JS_CFUNC_DEF("new_document", 0, m_new_document),
    JS_CFUNC_DEF("parse", 3, m_parse), JS_CFUNC_DEF("html", 2, m_html), JS_CFUNC_DEF("part", 2, m_part),
    JS_CFUNC_DEF("by_id", 2, m_by_id), JS_CFUNC_DEF("names", 2, m_names), JS_CFUNC_DEF("has_class", 2, m_has_class),
    JS_CFUNC_DEF("style", 2, looks_new_of), JS_CFUNC_DEF("inner_text", 1, m_inner_text),
    JS_CFUNC_DEF("rect", 1, m_rect), JS_CFUNC_DEF("size", 2, m_size), JS_CFUNC_DEF("offset_parent", 1, m_offset_parent),
    JS_CFUNC_DEF("at_point", 2, m_at_point), JS_CFUNC_DEF("view", 0, m_view), JS_CFUNC_DEF("scroll", 2, m_scroll),
    JS_CFUNC_DEF("reveal", 1, m_reveal), JS_CFUNC_DEF("focus", 1, m_focus), JS_CFUNC_DEF("focused", 0, m_focused),
    JS_CFUNC_DEF("picture", 1, m_picture), JS_CFUNC_DEF("active", 1, m_active), JS_CFUNC_DEF("activate", 1, m_activate),
    JS_CFUNC_DEF("radio", 1, m_radio), JS_CFUNC_DEF("submit", 2, m_submit), JS_CFUNC_DEF("reset", 1, m_reset),
    JS_CFUNC_DEF("form_data", 2, m_form_data), JS_CFUNC_DEF("log", 1, m_log), JS_CFUNC_DEF("say", 1, m_say),
    JS_CFUNC_DEF("dialog", 3, m_dialog), JS_CFUNC_DEF("titled", 0, m_titled), JS_CFUNC_DEF("quirks", 0, m_quirks),
    JS_CFUNC_DEF("url", 0, m_url), JS_CFUNC_DEF("base", 0, m_base), JS_CFUNC_DEF("referrer", 0, m_referrer),
    JS_CFUNC_DEF("agent", 0, m_agent), JS_CFUNC_DEF("cookies", 0, m_cookies), JS_CFUNC_DEF("cookie", 1, m_cookie),
    JS_CFUNC_DEF("go", 2, m_go), JS_CFUNC_DEF("reload", 0, m_reload), JS_CFUNC_DEF("back", 1, m_back),
    JS_CFUNC_DEF("visits", 0, m_visits), JS_CFUNC_DEF("state", 0, m_state), JS_CFUNC_DEF("put_state", 3, m_put_state),
    JS_CFUNC_DEF("now", 0, m_now), JS_CFUNC_DEF("wake", 1, m_wake), JS_CFUNC_DEF("watch", 1, m_watch),
    JS_CFUNC_DEF("observe", 1, m_observe), JS_CFUNC_DEF("customs", 1, m_customs),
    JS_CFUNC_DEF("supports", 1, m_supports), JS_CFUNC_DEF("media", 1, m_media),
    JS_CFUNC_DEF("sheet_text", 2, m_sheet_text), JS_CFUNC_DEF("sheet_there", 1, m_sheet_there),
    JS_CFUNC_DEF("encode", 1, m_encode), JS_CFUNC_DEF("decode", 2, m_decode), JS_CFUNC_DEF("data", 1, m_data),
    JS_CFUNC_DEF("request", 7, m_request), JS_CFUNC_DEF("cancel", 1, m_cancel), JS_CFUNC_DEF("stored", 1, m_stored),
    JS_CFUNC_DEF("store", 3, m_store), JS_CFUNC_DEF("content", 1, m_content)
};

/* What of the prototypes is here: $.install(kind, prototype) */
static const JSCFunctionListEntry of_node[] = {
    JS_CGETSET_MAGIC_DEF("parentNode", node_near, NULL, G_PARENT),
    JS_CGETSET_MAGIC_DEF("parentElement", node_near, NULL, G_PARENT_ELEMENT),
    JS_CGETSET_MAGIC_DEF("firstChild", node_near, NULL, G_FIRST),
    JS_CGETSET_MAGIC_DEF("lastChild", node_near, NULL, G_LAST),
    JS_CGETSET_MAGIC_DEF("nextSibling", node_near, NULL, G_NEXT),
    JS_CGETSET_MAGIC_DEF("previousSibling", node_near, NULL, G_PREV),
    JS_CGETSET_MAGIC_DEF("childNodes", node_list, NULL, LIST_NODES),
    JS_CGETSET_DEF("nodeType", node_type, NULL), JS_CGETSET_DEF("isConnected", node_connected, NULL),
    JS_CGETSET_DEF("textContent", node_text, node_set_text),
    JS_CFUNC_DEF("appendChild", 1, node_append), JS_CFUNC_DEF("insertBefore", 2, node_insert_before),
    JS_CFUNC_DEF("removeChild", 1, node_remove_child), JS_CFUNC_DEF("replaceChild", 2, node_replace_child),
    JS_CFUNC_DEF("cloneNode", 0, node_clone), JS_CFUNC_DEF("contains", 1, node_contains),
    JS_CFUNC_DEF("compareDocumentPosition", 1, node_compare), JS_CFUNC_DEF("hasChildNodes", 0, node_has_children),
    JS_CFUNC_DEF("normalize", 0, node_normalize)
};
static const JSCFunctionListEntry of_data[] = { JS_CGETSET_DEF("data", node_text, node_set_text) };
/* Documents and fragments have these, too */
static const JSCFunctionListEntry of_parent[] = {
    JS_CGETSET_MAGIC_DEF("firstElementChild", node_near, NULL, G_FIRST_E),
    JS_CGETSET_MAGIC_DEF("lastElementChild", node_near, NULL, G_LAST_E),
    JS_CGETSET_MAGIC_DEF("children", node_list, NULL, LIST_CHILDREN),
    JS_CGETSET_DEF("childElementCount", child_count, NULL),
    JS_CFUNC_DEF("querySelector", 1, query_one), JS_CFUNC_DEF("querySelectorAll", 1, query_all),
    JS_CFUNC_DEF("getElementsByTagName", 1, by_tag), JS_CFUNC_DEF("getElementsByClassName", 1, by_class)
};
static const JSCFunctionListEntry of_element[] = {
    JS_CGETSET_MAGIC_DEF("nextElementSibling", node_near, NULL, G_NEXT_E),
    JS_CGETSET_MAGIC_DEF("previousElementSibling", node_near, NULL, G_PREV_E),
    JS_CGETSET_MAGIC_DEF("tagName", element_name, NULL, 1), JS_CGETSET_MAGIC_DEF("localName", element_name, NULL, 0),
    JS_CGETSET_MAGIC_DEF("id", text_get, text_put, N_id), JS_CGETSET_MAGIC_DEF("className", text_get, text_put, N_class),
    JS_CGETSET_MAGIC_DEF("innerHTML", html_get, html_put, 0), JS_CGETSET_MAGIC_DEF("outerHTML", html_get, html_put, 1),
    JS_CFUNC_DEF("getAttribute", 1, attribute_read), JS_CFUNC_DEF("setAttribute", 2, attribute_write),
    JS_CFUNC_DEF("removeAttribute", 1, attribute_delete), JS_CFUNC_DEF("hasAttribute", 1, attribute_there),
    JS_CFUNC_DEF("getAttributeNames", 0, attribute_names),
    JS_CFUNC_DEF("matches", 1, element_matches), JS_CFUNC_DEF("webkitMatchesSelector", 1, element_matches),
    JS_CFUNC_DEF("closest", 1, element_closest)
};
static const JSCFunctionListEntry of_lists[] = { JS_CGETSET_DEF("length", list_length, NULL) };
static const JSCFunctionListEntry of_looks[] = {
    JS_CFUNC_MAGIC_DEF("getPropertyValue", 1, style_method, 0), JS_CFUNC_MAGIC_DEF("getPropertyPriority", 1, style_method, 1),
    JS_CFUNC_MAGIC_DEF("setProperty", 2, style_method, 2), JS_CFUNC_MAGIC_DEF("removeProperty", 1, style_method, 3),
    JS_CFUNC_DEF("item", 1, style_item), JS_CGETSET_DEF("cssText", style_text, NULL),
    JS_CGETSET_DEF("length", style_length, NULL)
};

/* The properties that stand for attributes: name, or name=attribute; after it
 * '?' it is there or not, '#' a number (0 without it, '1' or '-' 1 or -1),
 * '@' an address. The first word is the class. */
static const char *const reflected[] = {
    "HTMLElement title lang dir hidden? accessKey=accesskey draggable? spellcheck? inert? autofocus? nonce slot role "
        "ariaLabel=aria-label ariaHidden=aria-hidden ariaExpanded=aria-expanded ariaSelected=aria-selected "
        "ariaChecked=aria-checked ariaDisabled=aria-disabled ariaCurrent=aria-current ariaLive=aria-live",
    "HTMLAnchorElement href@ target rel download ping hreflang type name referrerPolicy=referrerpolicy",
    "HTMLAreaElement href@ target rel alt coords shape",
    "HTMLBaseElement href@ target",
    "HTMLBodyElement bgColor=bgcolor text link vLink=vlink aLink=alink background",
    "HTMLButtonElement name value disabled? formAction=formaction@ formMethod=formmethod formNoValidate=formnovalidate?",
    "HTMLDetailsElement open? name", "HTMLDialogElement open?",
    "HTMLEmbedElement src@ type width height",
    "HTMLFieldSetElement disabled? name",
    "HTMLFontElement color face size",
    "HTMLFormElement action@ target name encoding=enctype autocomplete rel noValidate=novalidate? "
        "acceptCharset=accept-charset",
    "HTMLHeadingElement align", "HTMLHRElement align color noShade=noshade? size width",
    "HTMLHtmlElement version",
    "HTMLIFrameElement src@ name width height srcdoc allow allowFullscreen=allowfullscreen? loading sandbox scrolling "
        "frameBorder=frameborder referrerPolicy=referrerpolicy align",
    "HTMLImageElement src@ alt srcset sizes useMap=usemap isMap=ismap? loading decoding crossOrigin=crossorigin name "
        "align border hspace# vspace# fetchPriority=fetchpriority referrerPolicy=referrerpolicy lowsrc longDesc=longdesc",
    "HTMLInputElement name placeholder min max step pattern maxLength=maxlength- minLength=minlength- size# "
        "required? readOnly=readonly? disabled? multiple? autocomplete accept alt src@ defaultValue=value "
        "defaultChecked=checked? formAction=formaction@ inputMode=inputmode",
    "HTMLLabelElement htmlFor=for",
    "HTMLLIElement value# type", "HTMLUListElement type compact?", "HTMLOListElement start1 type reversed? compact?",
    "HTMLLinkElement href@ rel media type as crossOrigin=crossorigin integrity disabled? sizes hreflang "
        "referrerPolicy=referrerpolicy fetchPriority=fetchpriority",
    "HTMLMediaElement src@ controls? autoplay? loop? muted? defaultMuted=muted? poster@ preload width# height# "
        "crossOrigin=crossorigin playsInline=playsinline?",
    "HTMLMetaElement name content httpEquiv=http-equiv media charset",
    "HTMLObjectElement data@ type width height name",
    "HTMLOptGroupElement label disabled?", "HTMLOptionElement disabled? defaultSelected=selected?",
    "HTMLOutputElement name", "HTMLParagraphElement align", "HTMLDivElement align",
    "HTMLQuoteElement cite@",
    "HTMLScriptElement src@ type charset crossOrigin=crossorigin noModule=nomodule? defer? integrity "
        "referrerPolicy=referrerpolicy fetchPriority=fetchpriority",
    "HTMLSelectElement name disabled? required? multiple? size# autocomplete",
    "HTMLSlotElement name", "HTMLSourceElement src@ srcset media sizes type",
    "HTMLStyleElement media type",
    "HTMLTableElement border cellPadding=cellpadding cellSpacing=cellspacing width align bgColor=bgcolor summary",
    "HTMLTableCellElement colSpan=colspan1 rowSpan=rowspan1 width height align vAlign=valign bgColor=bgcolor "
        "noWrap=nowrap? headers scope abbr",
    "HTMLTableColElement span1 width align", "HTMLTableRowElement align vAlign=valign bgColor=bgcolor",
    "HTMLTableSectionElement align vAlign=valign",
    "HTMLTextAreaElement name rows# cols# placeholder disabled? readOnly=readonly? required? wrap maxLength=maxlength- "
        "autocomplete",
    "HTMLTimeElement dateTime=datetime"
};

#define FIELD(name, kind) JS_CGETSET_MAGIC_DEF(name, field_get, field_put, kind)
#define FIELD_READ(name, kind) JS_CGETSET_MAGIC_DEF(name, field_get, NULL, kind)
#define TYPE JS_CGETSET_MAGIC_DEF("type", type_get, text_put, N_type)
static JSValue type_get(JSContext *ctx, JSValueConst self, int what)
{
    (void)what;
    return field_get(ctx, self, V_TYPE);
}
static JSValue method_get(JSContext *ctx, JSValueConst self, int what)
{
    SELF(self);
    (void)what;
    return JS_NewString(ctx, n->type == ELEMENT && form_posts(n) ? "post" : "get");
}
static JSValue area_default(JSContext *ctx, JSValueConst self, JSValueConst v, int what)
{
    (void)what;
    return node_set_text(ctx, self, v);
}

static const struct { const char *of; JSCFunctionListEntry has[6]; int count; } fields[] = {
    { "HTMLInputElement", { FIELD("value", V_VALUE), FIELD("checked", V_CHECKED), FIELD_READ("form", V_FORM), TYPE }, 4 },
    { "HTMLTextAreaElement", { FIELD("value", V_VALUE), FIELD_READ("form", V_FORM),
                               JS_CGETSET_MAGIC_DEF("defaultValue", field_get, area_default, V_DEFAULT) }, 3 },
    { "HTMLButtonElement", { FIELD_READ("form", V_FORM), TYPE }, 2 },
    { "HTMLSelectElement", { FIELD("value", V_VALUE), FIELD("selectedIndex", V_INDEX), FIELD_READ("options", V_OPTIONS),
                             FIELD_READ("form", V_FORM) }, 4 },
    { "HTMLOptionElement", { FIELD("value", V_VALUE), FIELD("selected", V_CHECKED), FIELD_READ("form", V_FORM) }, 3 },
    { "HTMLFormElement", { FIELD_READ("elements", V_FIELDS),
                           JS_CGETSET_MAGIC_DEF("method", method_get, text_put, N_method) }, 2 }
};

METHOD(m_install)
{
    scripts *j = scripts_of(ctx);
    int32_t what = 0;
    (void)argc;
    JS_ToInt32(ctx, &what, argv[0]);
#define INSTALL(list) JS_SetPropertyFunctionList(ctx, argv[1], list, (int)(sizeof(list) / sizeof(list[0])))
    switch (what) {
    case 0: INSTALL(of_node); break;
    case 1: INSTALL(of_data); break;
    case 2: INSTALL(of_parent); INSTALL(of_element); break;
    case 4:
        INSTALL(of_lists);
        /* NodeList, HTMLCollection, RadioNodeList */
        *(JS_IsUndefined(j->of_nodes) ? &j->of_nodes : JS_IsUndefined(j->of_list) ? &j->of_list : &j->of_radios) =
            JS_DupValue(ctx, argv[1]);
        break;
    case 5: INSTALL(of_parent); break;
    case 6:
        INSTALL(of_looks);
        j->of_style = JS_DupValue(ctx, argv[1]);
        break;
    default: break;
    }
#undef INSTALL
    return JS_UNDEFINED;
}

/* $.reflect(class, prototype) */
METHOD(m_reflect)
{
    page *p = scripts_of(ctx)->p;
    const char *of = JS_ToCString(ctx, argv[0]);
    (void)argc;
    if (!of)
        return JS_EXCEPTION;
    const uint32_t len = (uint32_t)strlen(of);
    for (unsigned i = 0; i < sizeof(reflected) / sizeof(reflected[0]); i++) {
        const char *t = reflected[i];
        if (strncmp(t, of, len) || t[len] != ' ')
            continue;
        for (t += len; *t; ) {
            char what[40];
            JSCFunctionType get, set;
            const uint32_t n = until(++t, " ");
            uint32_t end = n;
            const char kind = t[n - 1];
            if (kind == '?' || kind == '#' || kind == '1' || kind == '-' || kind == '@')
                end--;
            const uint32_t own = SMALLER(until(t, "="), end), from = own < end ? own + 1 : 0;
            memcpy(what, t, own);
            what[own] = 0;
            get.getter_magic = kind == '?' ? flag_get : kind == '#' ? number_get : kind == '1' ? number_get_1 :
                               kind == '-' ? number_get_none : kind == '@' ? url_get : text_get;
            set.setter_magic = kind == '?' ? flag_put : text_put;
            char lower[40];
            snprintf(lower, sizeof(lower), "%.*s", (int)(end - from), t + from);
            const int attribute = name_get(p, lower, end - from);
            JSAtom atom = JS_NewAtom(ctx, what);
            JS_DefinePropertyGetSet(ctx, argv[1], atom,
                                    JS_NewCFunction2(ctx, get.generic, what, 0, JS_CFUNC_getter_magic, attribute),
                                    JS_NewCFunction2(ctx, set.generic, what, 1, JS_CFUNC_setter_magic, attribute),
                                    JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
            JS_FreeAtom(ctx, atom);
            t += n;
        }
    }
    for (unsigned i = 0; i < sizeof(fields) / sizeof(fields[0]); i++)
        if (!strcmp(fields[i].of, of))
            JS_SetPropertyFunctionList(ctx, argv[1], fields[i].has, fields[i].count);
    JS_FreeCString(ctx, of);
    return JS_UNDEFINED;
}

/* --------------------------------------------------------------------- modules */

/* The address of a module: relative to the one that wants it, or as the page's
 * <script type=importmap> says */
static char *module_name(JSContext *ctx, const char *base, const char *what, void *opaque)
{
    scripts *j = (scripts *)opaque;
    char *full = NULL, *r;
    if (*what == '.' || *what == '/' || what[until(what, ":")]) {
        full = host_join_to(base, what);
    } else if (!JS_IsUndefined(j->import_map)) {
        /* "lib" by itself, "lib/part" by the longest beginning that ends with '/' */
        JSPropertyEnum *all = NULL;
        uint32_t count = 0, best = 0;
        JS_GetOwnPropertyNames(ctx, &all, &count, j->import_map, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY);
        for (uint32_t i = 0; i < count; i++) {
            const char *key = JS_AtomToCString(ctx, all[i].atom);
            const uint32_t len = key ? (uint32_t)strlen(key) : 0;
            const bool same = key && !strcmp(key, what);
            if (len && len > best && (same || (key[len - 1] == '/' && !strncmp(key, what, len)))) {
                JSValue v = JS_GetProperty(ctx, j->import_map, all[i].atom);
                const char *to = JS_ToCString(ctx, v);
                char *joined = to ? host_join(to) : NULL;
                if (joined) {
                    char *whole = (char *)malloc(strlen(joined) + strlen(what) + 1);
                    if (whole) {
                        strcpy(whole, joined);
                        strcat(whole, same ? "" : what + len);
                        free(full);
                        full = whole;
                        best = same ? 0xFFFFFFFFu : len;
                    }
                }
                free(joined);
                JS_FreeCString(ctx, to);
                JS_FreeValue(ctx, v);
            }
            JS_FreeCString(ctx, key);
        }
        JS_FreePropertyEnum(ctx, all, count);
    }
    if (!full) {
        JS_ThrowTypeError(ctx, "there is no module '%.200s'", what);
        return NULL;
    }
    r = js_strdup(ctx, full);
    free(full);
    return r;
}

static void module_meta(JSContext *ctx, JSModuleDef *m, const char *url)
{
    JSValue meta = JS_GetImportMeta(ctx, m);
    if (!JS_IsException(meta))
        JS_DefinePropertyValueStr(ctx, meta, "url", JS_NewString(ctx, url), JS_PROP_C_W_E);
    JS_FreeValue(ctx, meta);
}

static JSModuleDef *module_load(JSContext *ctx, const char *name, void *opaque)
{
    uint32_t len;
    const char *from;
    (void)opaque;
    const char *t = host_text(name, &len, &from);
    if (!t) {
        JS_ThrowTypeError(ctx, "the module %.300s has not come", name);
        return NULL;
    }
    JSValue v = JS_Eval(ctx, t, len, name, JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    if (JS_IsException(v))
        return NULL;
    JSModuleDef *m = (JSModuleDef *)JS_VALUE_GET_PTR(v);
    module_meta(ctx, m, name);
    JS_FreeValue(ctx, v);               /* the engine has it in its list */
    return m;
}

/* import(): not now, another request may be under way */
static void module_import(JSContext *ctx, const char *base, const char *what, JSValue token, JSValueConst with,
                          void *opaque)
{
    scripts *j = (scripts *)opaque;
    import *i = (import *)pool_clear(j->p->mem, sizeof(import)), **at = &j->imports;
    (void)with;
    if (i) {
        i->base = keep(j->p, base, (uint32_t)strlen(base));
        i->name = keep(j->p, what, (uint32_t)strlen(what));
    }
    if (!i || !i->base || !i->name) {
        JS_ThrowOutOfMemory(ctx);
        JS_FinishDynamicImport(ctx, token, JS_EXCEPTION, JS_GetException(ctx));
        return;
    }
    i->token = token;
    while (*at)
        at = &(*at)->next;
    *at = i;
}

static void refused(JSContext *ctx, JSValueConst promise, JSValueConst reason, bool handled, void *opaque)
{
    scripts *j = (scripts *)opaque;
    JSValue args[3] = { JS_DupValue(ctx, promise), JS_DupValue(ctx, reason), JS_NewBool(ctx, handled) };
    JSValue r = call(j, "rejected", 3, args);
    if (JS_IsException(r))
        JS_FreeValue(ctx, JS_GetException(ctx));
    JS_FreeValue(ctx, r);
    j->refused = true;
}

/* -------------------------------------------------------------- running scripts */

enum { CLASSIC, MODULE, IMPORT_MAP, NO_SCRIPT };

static int script_kind(const node *n)
{
    const char *t = attribute_get(n, N_type);
    if (!t || !*t)
        return attribute_get(n, N_nomodule) ? NO_SCRIPT : CLASSIC;
    while (blank(*t))
        t++;
    if (!find_text(t, "module") && !find_text(t, "importmap"))
        return (find_text(t, "javascript") || find_text(t, "ecmascript") || find_text(t, "jscript")) &&
               !attribute_get(n, N_nomodule) ? CLASSIC : NO_SCRIPT;
    return same_text(t, "module") ? MODULE : same_text(t, "importmap") ? IMPORT_MAP : NO_SCRIPT;
}

static void ran(scripts *j, JSValue r, const char *from)
{
    if (JS_IsException(r))
        failed(j, from);
    else
        JS_FreeValue(j->ctx, r);
}

/* A script with its text; `at`: its object. from: NULL, it stands in the page. */
static void run(scripts *j, JSValueConst at, int kind, const char *text, uint32_t len, const char *from)
{
    JSContext *ctx = j->ctx;
    if (kind == IMPORT_MAP) {
        JSValue v = JS_NewStringLen(ctx, text, len);
        JS_FreeValue(ctx, j->import_map);
        j->import_map = call(j, "imports", 1, &v);
        return;
    }
    if (kind == MODULE) {
        char *name_ = (char *)malloc(strlen(host_url()) + 32);
        if (!name_)
            return;
        strcpy(name_, host_url());
        name_[until(name_, "#")] = 0;
        sprintf(name_ + strlen(name_), "#script-%d", ++j->modules);
        JSValue v = JS_Eval(ctx, text, len, name_, JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
        if (!JS_IsException(v)) {
            module_meta(ctx, (JSModuleDef *)JS_VALUE_GET_PTR(v), host_url());
            v = JS_EvalFunction(ctx, v);
        }
        ran(j, v, NULL);
        free(name_);
    } else {
        JSValue v = JS_DupValue(ctx, at);
        tell(j, "script", 1, &v);
        ran(j, JS_Eval(ctx, text, len, from ? from : host_url(), JS_EVAL_TYPE_GLOBAL), from);
        v = JS_NULL;
        if (!j->interrupted)
            tell(j, "script", 1, &v);
    }
}

static void event(scripts *j, JSValueConst at, const char *type, bool bubbles)
{
    JSValue args[3] = { JS_DupValue(j->ctx, at), JS_NewString(j->ctx, type), JS_NewBool(j->ctx, bubbles) };
    tell(j, "event", 3, args);
}

/* One that stands in the page as text */
static void run_here(scripts *j, JSValueConst at, node *n)
{
    uint32_t len;
    const int kind = script_kind(n);
    n->x->ran = RAN_DONE;
    if (kind == NO_SCRIPT)
        return;
    char *t = text_of(j->p, n, &len);
    if (t && len)
        run(j, at, kind, t, len, NULL);
    pool_put(j->p->mem, t);
}

/* What the changes in the tree have brought: scripts that scripts have put in,
 * the elements they have defined themselves */
static void settle(scripts *j)
{
    while (j->queue) {
        later *l = j->queue;
        node *n = node_of(j, l->node);
        j->queue = l->next;
        if (!j->queue)
            j->queue_end = &j->queue;
        l->next = NULL;
        if (l->what != SCRIPT) {
            JSValue args[5] = { JS_NewInt32(j->ctx, l->what), l->node, JS_NewString(j->ctx, name_text(j->p, l->key)),
                                l->old, l->value };
            tell(j, "react", 5, args);
        } else if (n && n->x && n->x->ran == RAN_NOT && in_document(n) && attribute_get(n, N_src) &&
                   script_kind(n) != NO_SCRIPT) {
            later **at = &j->added;
            n->x->ran = RAN_ADDED;
            while (*at)
                at = &(*at)->next;
            *at = l;
            continue;
        } else if (n && n->x && n->x->ran == RAN_NOT && in_document(n) && n->first) {
            run_here(j, l->node, n);
            release(j, l->node);
        } else {
            release(j, l->node);
        }
        pool_put(j->p->mem, l);
        if (j->interrupted)
            break;
    }
}

/* ------------------------------------------------------------------- the start */

/* Whether the page wants the engine at all: it takes long to start, and memory */
static bool wants_scripts(page *p)
{
    bool wants = false;
    for (node *n = p->root; n; n = step(p->root, n)) {
        if (n->type != ELEMENT)
            continue;
        if (is(n, N_script) && extra_of(p, n)) {
            n->x->ran = RAN_PAGE;
            wants = wants || script_kind(n) <= MODULE;
        }
        for (int i = 0; i < n->attribute_count && !wants; i++) {
            const char *t = name_text(p, n->attributes[i].name);
            wants = (t[0] == 'o' && t[1] == 'n' && t[2]) ||
                    (n->attributes[i].name == N_href && find_text(n->attributes[i].value, "javascript:"));
        }
    }
    return wants;
}

static JSClassID class_new(scripts *j, const char *what, JSClassFinalizer *gone, JSClassGCMark *mark,
                           JSClassExoticMethods *exotic)
{
    JSClassID id = 0;
    const JSClassDef def = { what, gone, mark, NULL, exotic };
    JS_NewClassID(j->rt, &id);
    JS_NewClass(j->rt, id, &def);
    return id;
}

/* To compile prelude.js takes much longer than all else that a page needs to
 * start: what has come out of it is kept for the next one */
static uint8_t *compiled;
static size_t compiled_len;

bool js_drop(void)
{
    const bool was = compiled != NULL;
    free(compiled);
    compiled = NULL;
    return was;
}

static JSValue prelude_run(JSContext *ctx)
{
    if (compiled) {
        uint8_t *const t = compiled;
        compiled = NULL;                /* js_drop() may come while it is read */
        JSValue f = JS_ReadObject(ctx, t, compiled_len, JS_READ_OBJ_BYTECODE);
        compiled = t;
        return JS_IsException(f) ? f : JS_EvalFunction(ctx, f);
    }
    JSValue f = JS_Eval(ctx, prelude, strlen(prelude), "WinWeb", JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_COMPILE_ONLY);
    if (JS_IsException(f))
        return f;
    size_t len;
    uint8_t *t = JS_WriteObject(ctx, &len, f, JS_WRITE_OBJ_BYTECODE);
    if (!t) {
        JS_FreeValue(ctx, JS_GetException(ctx));
    } else if ((compiled = (uint8_t *)malloc(len)) != NULL) {
        memcpy(compiled, t, len);
        compiled_len = len;
    }
    js_free(ctx, t);
    return JS_EvalFunction(ctx, f);
}

static bool start(page *p)
{
    if (!dos_js_start()) {
        host_log("This firmware is too old for scripts.");
        return false;
    }
    scripts *j = (scripts *)pool_clear(p->mem, sizeof(scripts));
    if (!j)
        return false;
    j->p = p;
    j->queue_end = &j->queue;
    j->rt = JS_NewRuntime2(&memory, p->mem);
    if (!j->rt)
        return false;
    engine.rt = j->rt;
    engine.mem = p->mem;
    engine.spare = NULL;
    engine.failures = 0;
    JS_SetRuntimeOpaque(j->rt, j);
    JS_SetMaxStackSize(j->rt, host_stack());
    JS_SetGCThreshold(j->rt, 768 * 1024);
    j->ctx = JS_NewContext(j->rt);
    if (!j->ctx)
        return false;
    j->node_class = class_new(j, "Node", object_gone, object_mark, NULL);
    j->form_class = class_new(j, "Form", object_gone, object_mark, &form_exotic);
    j->list_class = class_new(j, "Nodes", list_gone, list_mark, &list_exotic);
    j->style_class = class_new(j, "Style", looks_gone, looks_mark, &looks_exotic);
    j->names_class = class_new(j, "Names", NULL, NULL, &names_exotic);
    for (int i = 0; i < N_KNOWN; i++)
        j->protos[i] = JS_UNDEFINED;
    j->of_text = j->of_comment = j->of_fragment = j->of_document = j->of_list = j->of_nodes = j->of_radios = j->of_style = j->of_drawing =
        j->tools = j->document = j->waiting = j->import_map = JS_UNDEFINED;
    p->js = j;
    j->phase = RUNNING;
    JS_SetInterruptHandler(j->rt, interrupt, j);
    JS_SetModuleLoaderFunc(j->rt, module_name, module_load, j);
    JS_SetDynamicImportFunc(j->rt, module_import, j);
    enter(j);

    JSContext *ctx = j->ctx;
    JSValue own = JS_NewObject(ctx), window_ = JS_GetGlobalObject(ctx);
    JS_SetPropertyFunctionList(ctx, own, tools, (int)(sizeof(tools) / sizeof(tools[0])));
    j->document = wrap(j, p->root);
    JS_SetPropertyStr(ctx, own, "document", JS_DupValue(ctx, j->document));
    JSValue f = prelude_run(ctx);
    if (!JS_IsException(f)) {
        JSValueConst args[2] = { own, window_ };
        JSValue r = JS_Call(ctx, f, JS_UNDEFINED, 2, args);
        JS_FreeValue(ctx, f);
        f = r;
    }
    JS_FreeValue(ctx, own);
    JS_FreeValue(ctx, window_);
    if (JS_IsException(f)) {
        JSValue e = JS_GetException(ctx);
        const char *t = JS_ToCString(ctx, e);
        host_log(t ? t : "The scripts cannot start.");
        JS_FreeCString(ctx, t);
        JS_FreeValue(ctx, e);
        j->stopped = true;
        j->depth = 0;
        return false;
    }
    j->tools = f;
    JS_SetHostPromiseRejectionTracker(j->rt, refused, j);
    for (node *n = p->root; n; n = next_node(p->root, n))
        for (int i = 0; n->type == ELEMENT && i < n->attribute_count; i++) {
            const char *t = name_text(p, n->attributes[i].name);
            if (t[0] == 'o' && t[1] == 'n')
                watch(j, t + 2);
        }
    leave(j);
    return true;
}

/* ------------------------------------------------------------- what winweb.c calls */

bool js_runs(const page *p) { return p->js && !p->js->stopped; }
bool js_busy(const page *p) { return p->js && p->js->depth; }
bool js_watches(const page *p, int what) { return js_runs(p) && p->js->watched & what; }
void js_stop(page *p) { if (p->js) p->js->stopped = true; }

/* The next one of the page that is of a phase */
static node *next_script(page *p, int phase)
{
    for (node *n = p->root; n; n = step(p->root, n)) {
        if (!is(n, N_script) || !n->x || n->x->ran != RAN_PAGE)
            continue;
        const int kind = script_kind(n);
        const bool file = attribute_get(n, N_src) != NULL, any = attribute_get(n, N_async) && (file || kind == MODULE);
        if (kind == NO_SCRIPT)
            n->x->ran = RAN_DONE;
        else if (phase == (any ? ADDED : kind == MODULE || (file && attribute_get(n, N_defer) && kind == CLASSIC) ?
                           DEFERRED : RUNNING))
            return n;
    }
    return NULL;
}

/* True: *url is to be loaded first, or it has run */
static void begin(scripts *j, JSValue at, node *n, const char **url)
{
    const char *src = attribute_get(n, N_src);
    n->x->ran = RAN_DONE;
    if (!src) {
        run_here(j, at, n);
        JS_FreeValue(j->ctx, at);
    } else if (script_kind(n) == MODULE) {
        char *full = host_join(src);
        if (full)
            ran(j, JS_LoadModule(j->ctx, "", full, JS_UNDEFINED), NULL);
        free(full);
        jobs(j);
        event(j, at, "load", false);
        JS_FreeValue(j->ctx, at);
    } else {
        j->waiting = at;
        j->waits = true;
        *url = src;
    }
}

bool js_next(page *p, const char **url)
{
    scripts *j = p->js;
    *url = NULL;
    if (!p->scripts_on || p->in || p->full)
        return false;
    if (!j) {
        if (!wants_scripts(p) || !start(p)) {
            if (p->js)
                host_say("There is not enough memory for the scripts of this page.");
            p->scripts_on = false;
        }
        return p->scripts_on;
    }
    if (j->waits || !enter(j))
        return false;
    bool did = true;
    node *n = j->phase <= ADDED || j->phase == COMPLETE ? next_script(p, j->phase == COMPLETE ? ADDED : j->phase) : NULL;
    if (n) {
        begin(j, wrap(j, n), n, url);
    } else if (j->phase == RUNNING) {
        JSValue v = JS_NewString(j->ctx, "interactive");
        j->phase = DEFERRED;
        tell(j, "state", 1, &v);
    } else if (j->phase == DEFERRED) {
        JSValue v = JS_NewString(j->ctx, "loaded");
        j->phase = ADDED;
        tell(j, "state", 1, &v);
    } else if (j->added) {
        later *l = j->added;
        j->added = l->next;
        n = node_of(j, l->node);
        if (n)
            begin(j, l->node, n, url);
        pool_put(p->mem, l);
    } else if (j->imports) {
        import *i = j->imports;
        j->imports = i->next;
        JSValue r = JS_LoadModule(j->ctx, i->base, i->name, JS_UNDEFINED);
        JSValue e = JS_IsException(r) ? JS_GetException(j->ctx) : JS_UNDEFINED;
        JS_FinishDynamicImport(j->ctx, i->token, r, e);
        pool_put(p->mem, i->base);
        pool_put(p->mem, i->name);
        pool_put(p->mem, i);
    } else if (j->phase == ADDED) {
        JSValue v = JS_NewString(j->ctx, "complete");
        j->phase = COMPLETE;
        tell(j, "state", 1, &v);
    } else {
        did = false;
    }
    leave(j);
    return did;
}

void js_loaded(page *p, const char *text, uint32_t len, const char *from)
{
    scripts *j = p->js;
    if (!j || !j->waits)
        return;
    JSValue at = j->waiting;
    j->waiting = JS_UNDEFINED;
    j->waits = false;
    if (!enter(j))
        return;
    if (text)
        run(j, at, CLASSIC, text, len, from);
    if (!j->interrupted) {
        jobs(j);
        event(j, at, text ? "load" : "error", false);
    }
    JS_FreeValue(j->ctx, at);
    leave(j);
}

int js_wait(const page *p)
{
    const scripts *j = p->js;
    if (!j || j->stopped || !j->timed || j->phase < DEFERRED)
        return -1;
    const int32_t left = (int32_t)(j->due - GetTickCount());
    return left > 0 ? left : 0;
}

void js_tick(page *p)
{
    scripts *j = p->js;
    if (!enter(j))
        return;
    j->timed = false;
    tell(j, "tick", 0, NULL);
    leave(j);
    j->depth = 1;
    JSValue v = call(j, "next_timer", 0, NULL);
    double ms = -1;
    if (JS_IsException(v))
        JS_FreeValue(j->ctx, JS_GetException(j->ctx));
    else
        JS_ToFloat64(j->ctx, &ms, v);
    JS_FreeValue(j->ctx, v);
    if (ms >= 0)
        wake(j, ms);
    j->depth = 0;
}

static void with_keys(scripts *j, JSValue *to, int with)
{
    to[0] = JS_NewBool(j->ctx, (with & WITH_CTRL) != 0);
    to[1] = JS_NewBool(j->ctx, (with & WITH_SHIFT) != 0);
    to[2] = JS_NewBool(j->ctx, (with & WITH_ALT) != 0);
}

/* x, y: in the window */
void js_click(page *p, node *n, int x, int y, int with, int times)
{
    scripts *j = p->js;
    int view[6];
    if (!enter(j))
        return;
    host_view(view);
    JSValue args[9] = { wrap(j, n), JS_NewInt32(j->ctx, x), JS_NewInt32(j->ctx, y), JS_NewInt32(j->ctx, x + view[2]),
                        JS_NewInt32(j->ctx, y + view[3]) };
    with_keys(j, args + 5, with);
    args[8] = JS_NewInt32(j->ctx, times);
    tell(j, "click", 9, args);
    leave(j);
}

bool js_mouse(page *p, node *n, const char *type, int x, int y, int button)
{
    scripts *j = p->js;
    int view[6];
    if (!enter(j))
        return true;
    host_view(view);
    JSValue args[7] = { wrap(j, n), JS_NewString(j->ctx, type), JS_NewInt32(j->ctx, x), JS_NewInt32(j->ctx, y),
                        JS_NewInt32(j->ctx, x + view[2]), JS_NewInt32(j->ctx, y + view[3]), JS_NewInt32(j->ctx, button) };
    const bool good = tell(j, "mouse", 7, args);
    leave(j);
    return good;
}

bool js_key(page *p, node *n, const char *type, int key, uint32_t c, int with, bool again)
{
    scripts *j = p->js;
    if (!enter(j))
        return true;
    JSValue args[8] = { wrap(j, n), JS_NewString(j->ctx, type), JS_NewInt32(j->ctx, key), JS_NewUint32(j->ctx, c) };
    with_keys(j, args + 4, with);
    args[7] = JS_NewBool(j->ctx, again);
    const bool good = tell(j, "key", 8, args);
    leave(j);
    return good;
}

/* what: "focus", "blur", "input", "change", "submit", "leave" of prelude.js */
void js_tell(page *p, const char *what, node *n, node *by)
{
    scripts *j = p->js;
    if (!enter(j))
        return;
    JSValue args[2] = { wrap(j, n), wrap(j, by) };
    tell(j, what, 2, args);
    leave(j);
}

void js_event(page *p, node *n, const char *type)
{
    scripts *j = p->js;
    if (!enter(j))
        return;
    JSValue v = wrap(j, n);
    event(j, v, type, false);
    JS_FreeValue(j->ctx, v);
    leave(j);
}

void js_moved(page *p, bool resized)
{
    scripts *j = p->js;
    if (!enter(j))
        return;
    JSValue v = JS_NewBool(j->ctx, resized);
    tell(j, "moved", 1, &v);
    leave(j);
}

/* The user has gone to another place in the page: state, from history.pushState() */
void js_went(page *p, const char *state, const char *from, const char *to)
{
    scripts *j = p->js;
    if (!enter(j))
        return;
    JSValue v = text_value(j, state);
    tell(j, "popstate", 1, &v);
    const uint32_t a = until(from, "#"), b = until(to, "#");
    if (strcmp(from + a, to + b)) {
        JSValue args[2] = { JS_NewString(j->ctx, from), JS_NewString(j->ctx, to) };
        tell(j, "hashchange", 2, args);
    }
    leave(j);
}

void js_answer(page *p, int id, const reply *a)
{
    scripts *j = p->js;
    if (!enter(j))
        return;
    JSValue args[5] = { JS_NewInt32(j->ctx, id), JS_NewUint32(j->ctx, a->status), JS_NewString(j->ctx, a->url ? a->url : ""),
                        JS_NewString(j->ctx, a->head ? a->head : ""),
                        JS_NewUint8ArrayCopy(j->ctx, a->data ? a->data : (const uint8_t *)"", a->len) };
    tell(j, "answer", 5, args);
    leave(j);
}
