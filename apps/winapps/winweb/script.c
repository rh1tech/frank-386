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
 * unused.
 *
 * The page of the window and those in its frames share one engine, whose memory
 * is that page's and goes with it. Each has a context of its own (`scripts`),
 * where its window and its document are; a script that several of them have is
 * compiled once. A method works on the page of its node, whoever calls it.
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
    scripts *next;                      /* those of all pages */
    page *p;                            /* when that has gone: the one of the window */
    JSContext *ctx;
    JSValue tools;                      /* what prelude.js has returned */
    JSValue protos[N_KNOWN];            /* by the names of elements; 0: any other */
    JSValue of_text, of_comment, of_fragment, of_document, of_list, of_nodes, of_radios, of_style, of_drawing;
    JSValue document;
    uint8_t phase;
    bool stopped, observed, customs, refused;
    bool gone;                          /* only functions of it are left somewhere */
    bool over;                          /* nor these */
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
    query queries[16];
    uint32_t next_query;
};

/* ------------------------------------------------------ the engine's memory */

/* What the scripts no longer need is only found from time to time. When there
 * is no more memory it has to be looked for at once, but not here: the engine
 * is in the middle of something. The spare block goes on with it until then. */
#define SPARE       (200u * 1024u)
#define FAILURES    60                  /* the scripts are given up then */

typedef struct code {                   /* a script that has been compiled */
    struct code *next;
    char *from;                         /* its address */
    uint32_t len, hash;
    JSValue f;
} code;

typedef struct mail {                   /* postMessage() */
    struct mail *next;
    int to, from, port;                 /* the numbers of windows; or, for a MessagePort, its own */
    char *origin, *wanted, *ports;
    uint8_t *data;
    size_t len;
} mail;

static struct {
    JSRuntime *rt;                      /* NULL: no page has scripts */
    page *top;                          /* that of the window */
    pool *mem;                          /* its */
    void *spare;
    unsigned failures;
    JSClassID node_class, form_class, list_class, style_class, names_class, window_class, holder_class;
    scripts *all, *ghosts;              /* ghosts: of pages that have gone */
    int depth;                          /* how many calls into the engine are not over */
    bool interrupted;
    uint32_t looked;                    /* when the messages were served last */
    JSValue *release;                   /* references that go when nothing runs */
    uint32_t releases, release_room;
    bool shares, has_prelude;           /* compiled code can be used by several contexts */
    JSValue prelude;
    code *codes;
    mail *mails;
    int numbers;                        /* given to ports so far */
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
    pool_short--;                       /* there is some after all */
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

/* In the memory of the engine */
static char *own_text(const char *t)
{
    const size_t size = strlen(t) + 1;
    char *to = (char *)pool_get(engine.mem, size);
    return to ? (char *)memcpy(to, t, size) : NULL;
}

/* ------------------------------------------------------- nodes and their objects */

#define OBJECT(n) JS_MKPTR(JS_TAG_OBJECT, (n)->js)

static inline scripts *scripts_of(JSContext *ctx) { return (scripts *)JS_GetContextOpaque(ctx); }

static node *node_of(JSValueConst v)
{
    JSClassID id = 0;
    void *n = JS_GetAnyOpaque(v, &id);
    return n && (id == engine.node_class || id == engine.form_class) ? (node *)n : NULL;
}

static node *need_node(JSContext *ctx, JSValueConst v)
{
    node *n = node_of(v);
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

/* It has no object any more */
static void object_off(node *n)
{
    n->js = NULL;
    if (n->js_next)
        n->js_next->js_prev = n->js_prev;
    if (n->js_prev)
        n->js_prev->js_next = n->js_next;
    else
        n->page->objects = n->js_next;
    n->js_next = n->js_prev = NULL;
}

static JSValue object_new(scripts *j, node *n)
{
    JSValue v = JS_NewObjectProtoClass(j->ctx, proto_of(j, n), is(n, N_form) ? engine.form_class : engine.node_class);
    if (JS_IsException(v))
        return v;
    JS_SetOpaque(v, n);
    n->js = JS_VALUE_GET_PTR(v);
    n->js_next = n->page->objects;
    if (n->js_next)
        n->js_next->js_prev = n;
    n->page->objects = n;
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
    if (n->page != j->p && n->page->js)
        j = n->page->js;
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
    node *n = node_of(v);
    if (!n)
        return;
    object_off(n);
    if (n->parent && n->parent->js)
        JS_FreeValueRT(rt, OBJECT(n->parent));
    for (node *c = n->first; c; c = c->next)
        if (c->js)
            JS_FreeValueRT(rt, OBJECT(c));
    if (!n->parent && !(n->flags & (F_IN | F_DEAD))) {
        /* Others of its tree may not have been told yet: it is freed later */
        n->flags |= F_DEAD;
        n->next = n->page->dead;
        n->page->dead = n;
    }
}

static void object_mark(JSRuntime *rt, JSValueConst v, JS_MarkFunc *mark)
{
    const node *n = node_of(v);
    if (!n)
        return;
    if (n->parent && n->parent->js)
        JS_MarkValue(rt, OBJECT(n->parent), mark);
    for (const node *c = n->first; c; c = c->next)
        if (c->js)
            JS_MarkValue(rt, OBJECT(c), mark);
}

/* The reference goes when no script runs: until then nothing is freed */
static void release(JSValue v)
{
    if (engine.releases == engine.release_room) {
        const uint32_t room = engine.release_room * 2 + 32;
        JSValue *more = (JSValue *)pool_resize(engine.mem, engine.release, room * sizeof(JSValue));
        if (!more)
            return;                     /* it stays, then */
        engine.release = more;
        engine.release_room = room;
    }
    engine.release[engine.releases++] = v;
}

static void dead_drop(page *p)
{
    while (p->dead) {
        node *n = p->dead;
        p->dead = n->next;
        n->next = NULL;
        n->flags &= (uint8_t)~F_DEAD;
        node_drop(p, n);
    }
}

static void clean(void)
{
    while (engine.releases)
        JS_FreeValueRT(engine.rt, engine.release[--engine.releases]);
    for (const scripts *j = engine.all; j; j = j->next)
        dead_drop(j->p);
    for (scripts **at = &engine.ghosts, *j; (j = *at) != NULL; )
        if (j->over) {
            *at = j->next;
            pool_put(engine.mem, j);
        } else {
            at = &j->next;
        }
}

/* ------------------------------------------------------------ into the engine */

static int interrupt(JSContext *ctx, void *opaque)
{
    (void)ctx;
    (void)opaque;
    if (engine.failures > FAILURES) {
        engine.interrupted = true;
        return 1;
    }
    const uint32_t t = GetTickCount();
    if (t - engine.looked < 40)
        return 0;
    engine.looked = t;
    engine.interrupted = host_goes_on() != 0;
    return engine.interrupted;
}

static void settle(scripts *j);
static void codes_drop(void);
static void realm_drop(scripts *j);

/* An error that no script has caught */
static void failed(scripts *j, const char *from)
{
    JSValue e = JS_GetException(j->ctx);
    if (!engine.interrupted && !j->gone) {
        JSValue f = JS_GetPropertyStr(j->ctx, j->tools, "report");
        JSValue args[2] = { e, JS_NewString(j->ctx, from ? from : host_url(j->p)) };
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
    if (!j || j->stopped || engine.depth)
        return false;
    engine.depth = 1;
    engine.interrupted = false;
    engine.looked = GetTickCount();
    return true;
}

static void settle_all(void)
{
    for (scripts *j = engine.all; j; j = j->next)
        if (j->queue)
            settle(j);
}

static void jobs(void)
{
    JSContext *ctx;
    int r;
    settle_all();
    while (!engine.interrupted && (r = JS_ExecutePendingJob(engine.rt, &ctx)) != 0) {
        if (r < 0)
            failed(scripts_of(ctx), NULL);
        settle_all();
    }
}

/* Not enough memory: the scripts in the frames go first, then those of the page */
static void give_up(void)
{
    bool any = false;
    for (scripts *j = engine.all, *next; j; j = next) {
        next = j->next;
        if (j->p->frame) {
            j->p->scripts_on = false;
            realm_drop(j);
            any = true;
        }
    }
    if (any)
        engine.failures = 0;
    else if (engine.all)
        engine.all->stopped = true;
    host_log(any ? "There is no more memory: the scripts in the frames have been stopped." :
                   "There is no more memory: the scripts of this page have been stopped.");
}

static void leave(void)
{
    for (int turn = 0; turn < 10; turn++) {
        bool again = false;
        jobs();
        for (scripts *j = engine.all; j && !engine.interrupted; j = j->next)
            if (j->refused) {           /* promises that nobody has caught */
                j->refused = false;
                again = true;
                tell(j, "unhandled", 0, NULL);
            }
        if (!again || engine.interrupted)
            break;
    }
    clean();
    if (!engine.spare) {
        JS_RunGC(engine.rt);
        codes_drop();
        engine.spare = pool_get(engine.mem, SPARE);
    }
    if (engine.failures > FAILURES)
        give_up();
    engine.depth = 0;
}

/* ------------------------------------------------------------ what page.c tells */

static void wait_for(scripts *j, uint8_t what, node *n, name key, JSValue old, JSValue value)
{
    later *l = (later *)pool_clear(engine.mem, sizeof(later));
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
    (void)p;
    if (!n->js || !n->parent->js)
        return;
    release(OBJECT(n));
    release(OBJECT(n->parent));
}

/* It is being freed although it has an object: there was no memory for its
 * parent's. The object is empty from now on. */
void js_lost(page *p, node *n)
{
    (void)p;
    JS_SetOpaque(OBJECT(n), NULL);
    object_off(n);
}

/* `to` is what `from` has been, in another page */
void js_hand_over(node *from, node *to)
{
    JSValue v = OBJECT(from);
    object_off(from);
    JS_SetOpaque(v, to);
    to->js = JS_VALUE_GET_PTR(v);
    to->js_next = to->page->objects;
    if (to->js_next)
        to->js_next->js_prev = to;
    to->page->objects = to;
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
    node *const n = need_node(ctx, from); \
    if (!n) \
        return JS_EXCEPTION; \
    page *const p = n->page; \
    scripts *const j = p->js; \
    (void)p; \
    (void)j

/* A node that is to go into a tree of this page: one of another page comes into it */
static node *own_node(JSContext *ctx, page *p, JSValueConst v)
{
    node *n = need_node(ctx, v);
    if (!n || n->page == p || n->type == DOCUMENT)
        return n;
    page *const old = n->page;
    node_remove(old, n);
    n = node_bring(p, n);
    if (!n)
        JS_ThrowOutOfMemory(ctx);
    return n;
}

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
static name name_arg(JSContext *ctx, page *p, JSValueConst v, bool make)
{
    char own[200];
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
    node *m = own_node(ctx, p, argv[0]);
    if (!m || !put_in(ctx, p, n, m, NULL))
        return JS_EXCEPTION;
    settle(j);
    return JS_DupValue(ctx, argv[0]);
}

METHOD(node_insert_before)
{
    SELF(self);
    node *m = own_node(ctx, p, argv[0]), *before = argc > 1 ? node_of(argv[1]) : NULL;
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
    node *m = own_node(ctx, p, argv[0]), *old = m ? need_node(ctx, argv[1]) : NULL;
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
    const node *m = node_of(argv[0]);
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
    JSValue of;                         /* the object of `top`; a frame's page can go, or `top` into another */
    node *top;                          /* or NULL then */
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

static void list_read(list *l)
{
    node *const now = l->kind == LIST_FIXED ? l->top : node_of(l->of);
    if (now != l->top) {
        l->top = now;
        l->known = false;
        l->count = 0;
    }
    if (!now)
        return;
    page *const p = now->page;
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
            node **more = (node **)pool_resize(engine.mem, l->item, room * sizeof(node *));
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
    list *l = (list *)pool_clear(engine.mem, sizeof(list));
    if (!l)
        return JS_ThrowOutOfMemory(ctx);
    JSValue v = JS_NewObjectProtoClass(ctx, kind == LIST_NODES || kind == LIST_FIXED ? j->of_nodes : j->of_list,
                                       engine.list_class);
    if (JS_IsException(v)) {
        pool_put(engine.mem, l);
        return v;
    }
    l->of = JS_DupValue(ctx, of);
    l->top = kind == LIST_FIXED ? NULL : top;
    l->kind = (uint8_t)kind;
    JS_SetOpaque(v, l);
    return v;
}

/* One more for a LIST_FIXED. False: no memory, there is an exception. */
static bool list_add(JSContext *ctx, JSValueConst v, node *n)
{
    scripts *j = scripts_of(ctx);
    list *l = (list *)JS_GetOpaque(v, engine.list_class);
    if (l->count == l->room) {
        const uint32_t room = l->room * 2 + 8;
        JSValue *more = (JSValue *)pool_resize(engine.mem, l->kept, room * sizeof(JSValue));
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
    list *l = (list *)JS_GetOpaque(v, engine.list_class);
    if (!l)
        return;
    JS_FreeValueRT(rt, l->of);
    for (uint32_t i = 0; l->kept && i < l->count; i++)
        JS_FreeValueRT(rt, l->kept[i]);
    pool_put(engine.mem, l->kept);
    pool_put(engine.mem, l->item);
    pool_put(engine.mem, l);
}

static void list_mark(JSRuntime *rt, JSValueConst v, JS_MarkFunc *mark)
{
    const list *l = (const list *)JS_GetOpaque(v, engine.list_class);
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
        if (n->type == ELEMENT && n->x && n->x->f && n->name != N_option && form_of(form->page, n) == form &&
            has_name(n, t) && !list_add(ctx, all, n)) {
            JS_FreeValue(ctx, all);
            return JS_EXCEPTION;
        }
    return all;
}

static int list_own(JSContext *ctx, JSPropertyDescriptor *desc, JSValueConst v, JSAtom prop)
{
    scripts *j = scripts_of(ctx);
    list *l = (list *)JS_GetOpaque(v, engine.list_class);
    uint32_t i;
    JSValue hold;
    if (!l)
        return 0;
    if (atom_number(prop, &i)) {
        list_read(l);
        return i >= l->count ? 0 : answer(ctx, desc, l->kept ? JS_DupValue(ctx, l->kept[i]) : wrap(j, l->item[i]));
    }
    if (l->kind == LIST_NODES || l->kind == LIST_FIXED)
        return 0;
    const char *t = atom_text(ctx, prop, &hold);
    node *found = NULL;
    int more = 0;
    /* forms.search; not length, item ... */
    if (t && *t && strcmp(t, "length") && strcmp(t, "item") && strcmp(t, "namedItem")) {
        list_read(l);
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
    list *l = (list *)JS_GetOpaque(v, engine.list_class);
    *to = NULL;
    *count = 0;
    if (!l)
        return 0;
    list_read(l);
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
    list *l = (list *)JS_GetOpaque(self, engine.list_class);
    if (!l)
        return JS_NewInt32(ctx, 0);
    list_read(l);
    return JS_NewUint32(ctx, l->count);
}

/* form.user is the field of that name, or with that id */
static int form_own(JSContext *ctx, JSPropertyDescriptor *desc, JSValueConst v, JSAtom prop)
{
    node *form = node_of(v);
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
            if (n->type != ELEMENT || !n->x || !n->x->f || n->name == N_option || form_of(form->page, n) != form)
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
        r = answer(ctx, desc, wrap(form->page->js, found));
    }
    JS_FreeCString(ctx, t);
    JS_FreeValue(ctx, hold);
    return r;
}

static JSClassExoticMethods form_exotic = { .get_own_property = form_own };

/* window.id, document.name: a script may leave out getElementById() */
static int names_own(JSContext *ctx, JSPropertyDescriptor *desc, JSValueConst v, JSAtom prop)
{
    JSClassID id = 0;
    scripts *j = (scripts *)JS_GetAnyOpaque(v, &id);
    const bool of_document = id == engine.names_class;
    JSValue hold;
    uint32_t i;
    node *found = NULL;
    if (!j || j->gone)
        return 0;
    const bool number = atom_number(prop, &i);
    if (number && (of_document || !j->p->frames))
        return 0;
    const char *t = atom_text(ctx, prop, &hold);
    for (const frame *f = of_document || JS_IsUndefined(j->tools) ? NULL : j->p->frames; f; f = f->next)
        if (number ? !i-- : t && *t && !strcmp(t, host_name(f))) {      /* its window, not the element */
            JSValue of = JS_NewInt32(ctx, f->number);
            JS_FreeCString(ctx, t);
            JS_FreeValue(ctx, hold);
            return answer(ctx, desc, call(j, "window_of", 1, &of));
        }
    if (number) {
        JS_FreeCString(ctx, t);
        JS_FreeValue(ctx, hold);
        return 0;
    }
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
    list *l = JS_IsException(r) ? NULL : (list *)JS_GetOpaque(r, engine.list_class);
    if (l && !any)
        l->what[0] = name_arg(ctx, p, argv[0], true);
    return r;
}

METHOD(by_class)
{
    SELF(self);
    const char *all = JS_ToCString(ctx, argv[0]), *t = all;
    if (!t)
        return JS_EXCEPTION;
    JSValue r = list_new(ctx, self, n, LIST_CLASS);
    list *l = JS_IsException(r) ? NULL : (list *)JS_GetOpaque(r, engine.list_class);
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

static const selector *selector_of(JSContext *ctx, scripts *j, JSValueConst v)
{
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
    page *const p = top->page;
    const char *t = JS_ToCString(ctx, v);
    bool good = t && *t == '#' && t[1] && top->type == DOCUMENT && top == p->root;
    for (const char *c = t ? t + 1 : ""; good && *c; c++)
        good = (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '-' || *c == '_';
    if (good)
        *found = node_by_id(p, name_find(p, t + 1, (uint32_t)strlen(t + 1)));
    JS_FreeCString(ctx, t);
    return good;
}

METHOD(query_one)
{
    SELF(self);
    node *found;
    if (only_id(ctx, argv[0], n, &found))
        return wrap(j, found);
    const selector *s = selector_of(ctx, j, argv[0]);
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
    const selector *s = selector_of(ctx, j, argv[0]);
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
    const selector *s = selector_of(ctx, j, argv[0]);
    return s ? JS_NewBool(ctx, selector_fits(p, s, n, n)) : JS_EXCEPTION;
}

METHOD(element_closest)
{
    SELF(self);
    const selector *s = selector_of(ctx, j, argv[0]);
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
    char *full = host_join(p, t);
    JSValue r = JS_NewString(ctx, full ? full : t);
    free(full);
    return r;
}

METHOD(attribute_read)
{
    SELF(self);
    const name what = name_arg(ctx, p, argv[0], false);
    const char *t = what && n->type == ELEMENT ? attribute_get(n, what) : NULL;
    return t ? JS_NewString(ctx, t) : JS_NULL;
}

METHOD(attribute_write)
{
    SELF(self);
    const char *t = JS_ToCString(ctx, argv[1]);
    if (!t)
        return JS_EXCEPTION;
    const name what = name_arg(ctx, p, argv[0], true);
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
    const name what = name_arg(ctx, p, argv[0], false);
    if (what && n->type == ELEMENT)
        attribute_remove(p, n, what);
    settle(j);
    return JS_UNDEFINED;
}

METHOD(attribute_there)
{
    SELF(self);
    const name what = name_arg(ctx, p, argv[0], false);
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
    char *to = (char *)pool_get(engine.mem, size);
    if (!to)
        return JS_ThrowOutOfMemory(ctx);
    const uint32_t all = to_utf8(to, size, t);
    uint32_t len = 0;
    for (uint32_t i = 0; i < all; i++)
        if (to[i] != '\r')
            to[len++] = to[i];
    JSValue r = JS_NewStringLen(ctx, to, len);
    pool_put(engine.mem, to);
    return r;
}

static bool types_text(const field *f) { return f->type == FIELD_TEXT || f->type == FIELD_PASSWORD || f->type == FIELD_AREA; }

static JSValue option_value(JSContext *ctx, node *n)
{
    uint32_t len;
    page *p = n->page;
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
    " align-content all animation-delay animation-direction animation-duration animation-fill-mode "
    "animation-iteration-count animation-timing-function appearance backdrop-filter backface-visibility "
    "background-attachment border-image box-shadow break-inside caption-side caret-color column-count "
    "column-width columns contain direction empty-cells filter font-feature-settings font-variant "
    "grid-auto-columns grid-auto-rows grid-column-end grid-row-end grid-template-rows hyphens "
    "image-rendering isolation list-style-image "
    "list-style-position mix-blend-mode outline outline-color outline-offset outline-style "
    "outline-width overflow-anchor overflow-wrap perspective resize scroll-behavior scroll-margin-top "
    "scroll-snap-type stroke-dasharray stroke-dashoffset tab-size table-layout text-align-last "
    "text-rendering text-shadow touch-action transform-origin transform-style transition transition-delay "
    "transition-duration transition-property transition-timing-function unicode-bidi user-select will-change "
    "word-break word-spacing word-wrap writing-mode zoom ";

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
    page *p = l->n->page;
    if (l->computed) {
        static const char *const fixed[][2] = {
            { "transform", "none" }, { "transition-duration", "0s" }, { "transition-delay", "0s" },
            { "animation-duration", "0s" }, { "animation-delay", "0s" },
            { "transition-property", "all" }, { "box-shadow", "none" }, { "filter", "none" }, { "zoom", "1" },
            { "direction", "ltr" }
        };
        char t[200];
        if (l->n->flags & F_IN && l->n->type == ELEMENT) {
            if (!strcmp(what, "width") || !strcmp(what, "height") || !strcmp(what, "left") || !strcmp(what, "top"))
                host_layout(p);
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
static void style_write(const looks *l, const char *what, const char *value, bool important)
{
    page *p = l->n->page;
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
    looks *l = (looks *)JS_GetOpaque(v, engine.style_class);
    (void)ctx;
    if (l)                              /* a frame's page can go, or the node into another one */
        l->n = node_of(l->of);
    return l && l->n ? l : NULL;
}

static void looks_gone(JSRuntime *rt, JSValueConst v)
{
    looks *l = (looks *)JS_GetOpaque(v, engine.style_class);
    if (!l)
        return;
    JS_FreeValueRT(rt, l->of);
    pool_put(engine.mem, l);
}

static void looks_mark(JSRuntime *rt, JSValueConst v, JS_MarkFunc *mark)
{
    const looks *l = (const looks *)JS_GetOpaque(v, engine.style_class);
    if (l)
        JS_MarkValue(rt, l->of, mark);
}

/* $.style(element, computed) */
METHOD(looks_new_of)
{
    SELF(argv[0]);
    looks *l = (looks *)pool_clear(engine.mem, sizeof(looks));
    if (!l)
        return JS_ThrowOutOfMemory(ctx);
    JSValue v = JS_NewObjectProtoClass(ctx, j->of_style, engine.style_class);
    if (JS_IsException(v)) {
        pool_put(engine.mem, l);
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
            style_write(l, what, to ? to : "", false);
        else if (!l->computed)
            attribute_set(l->n->page, l->n, N_style, to ? to : "");
        JS_FreeCString(ctx, to);
        settle(l->n->page->js);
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
        style_write(l, name_, v ? v : "", how && *how);
        JS_FreeCString(ctx, how);
        JS_FreeCString(ctx, v);
    } else {                            /* removeProperty */
        r = style_read(ctx, l, name_, false);
        style_write(l, name_, "", false);
    }
    settle(l->n->page->js);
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
    page *const p = scripts_of(ctx)->p;
    const name what = name_arg(ctx, p, argv[0], true);
    const char *t = name_text(p, what);
    if (!what || !((*t >= 'a' && *t <= 'z') || (uint8_t)*t >= 0x80 || *t == '_') || t[until(t, " <>/\"'=")])
        return bad(ctx, "InvalidCharacterError", "not a name for an element");
    if (what == N_svg)
        p->drawings = true;
    return made(ctx, node_new(p, ELEMENT, what));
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
    node *f = fragment_of(j->p, t, (uint32_t)len, argc > 1 ? node_of(argv[1]) : NULL,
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
    JSValue v = JS_NewObjectProtoClass(ctx, argv[1], JS_IsNull(argv[0]) ? engine.window_class : engine.names_class);
    if (!JS_IsException(v))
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
    host_layout(p);
    host_view(p, view);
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
    host_layout(p);
    host_view(p, view);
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
    host_layout(j->p);
    host_view(j->p, view);
    if (x < 0 || y < 0 || x >= view[0] || y >= view[1])
        return JS_NULL;
    page_at(j->p, x + view[2], y + view[3], &t);
    return wrap(j, t.at ? t.at : j->p->body);
}

METHOD(m_view)
{
    int view[6];
    host_view(scripts_of(ctx)->p, view);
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
    host_layout(scripts_of(ctx)->p);
    host_scroll(scripts_of(ctx)->p, (int)(x > -1e6 && x < 1e6 ? x : 0), (int)(y > -1e8 && y < 1e8 ? y : 0));
    return JS_UNDEFINED;
}

METHOD(m_reveal)
{
    SELF(argv[0]);
    RECT r;
    host_layout(p);
    node_rect(p, n, &r);
    int view[6];
    host_view(p, view);
    if (in_document(n) && (r.top < view[3] || r.bottom > view[3] + view[1]))
        host_scroll(p, view[2], r.top);
    return JS_UNDEFINED;
}

METHOD(m_focus)
{
    node *n = node_of(argv[0]);
    if (!n || (in_document(n) && n->type == ELEMENT))
        host_focus(n ? n->page : scripts_of(ctx)->p, n);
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
        host_submit(n, argc > 1 ? node_of(argv[1]) : NULL);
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
    node *by = argc > 1 ? node_of(argv[1]) : NULL;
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
    host_titled(scripts_of(ctx)->p);
    return JS_UNDEFINED;
}

METHOD(m_quirks) { return JS_NewBool(ctx, scripts_of(ctx)->p->quirks); }
METHOD(m_url) { return JS_NewString(ctx, host_url(scripts_of(ctx)->p)); }
METHOD(m_base) { return JS_NewString(ctx, host_base(scripts_of(ctx)->p)); }
METHOD(m_referrer) { return JS_NewString(ctx, host_referrer(scripts_of(ctx)->p)); }
METHOD(m_agent) { return JS_NewString(ctx, host_agent()); }

METHOD(m_cookies)
{
    char *t = host_cookies(scripts_of(ctx)->p);
    JSValue r = JS_NewString(ctx, t ? t : "");
    free(t);
    return r;
}

METHOD(m_cookie)
{
    const char *t = JS_ToCString(ctx, argv[0]);
    if (t)
        host_cookie(scripts_of(ctx)->p, t);
    JS_FreeCString(ctx, t);
    return JS_UNDEFINED;
}

METHOD(m_go)
{
    const char *t = JS_ToCString(ctx, argv[0]);
    if (t)
        host_go(scripts_of(ctx)->p, t, argc > 1 && JS_ToBool(ctx, argv[1]) > 0);
    JS_FreeCString(ctx, t);
    return JS_UNDEFINED;
}

METHOD(m_reload)
{
    host_reload(scripts_of(ctx)->p);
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
METHOD(m_state) { return text_value(scripts_of(ctx), host_state(scripts_of(ctx)->p)); }

METHOD(m_put_state)
{
    const char *url = JS_ToCString(ctx, argv[0]), *state = JS_IsNull(argv[1]) ? NULL : JS_ToCString(ctx, argv[1]);
    if (url)
        host_put_state(scripts_of(ctx)->p, url, state, JS_ToBool(ctx, argv[2]) > 0);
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
    pool *mem = engine.mem;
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
            host_request(scripts_of(ctx)->p, &r);
        } else {
            reply a;
            memset(&a, 0, sizeof(a));
            host_request_now(scripts_of(ctx)->p, &r, &a);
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
    host_cancel(scripts_of(ctx)->p, id);
    return JS_UNDEFINED;
}

METHOD(m_stored)
{
    int32_t kind = 0;
    const char *key, *value;
    uint32_t count = 0;
    JS_ToInt32(ctx, &kind, argv[0]);
    JSValue all = JS_NewArray(ctx);
    for (const void *at = NULL; (at = host_stored(scripts_of(ctx)->p, kind, at, &key, &value)) != NULL; ) {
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
    const bool ok = key && host_store(scripts_of(ctx)->p, kind, key, value);
    JS_FreeCString(ctx, value);
    JS_FreeCString(ctx, key);
    return JS_NewBool(ctx, ok);
}

/* ---- windows: each has a number, that of the page itself is 1 ---- */

static int window_number(const page *p) { return p->frame ? p->frame->number : 1; }

static frame *frame_numbered(page *top, int number)
{
    for (page *p = top; p; p = page_next(top, p))
        for (frame *f = p->frames; f; f = f->next)
            if (f->number == number)
                return f;
    return NULL;
}

/* False: there is no such window (any more). *f: NULL if it is that of the page itself. */
static bool window_find(JSContext *ctx, JSValueConst v, frame **f)
{
    int32_t number = 0;
    JS_ToInt32(ctx, &number, v);
    *f = number == 1 ? NULL : frame_numbered(page_top(scripts_of(ctx)->p), number);
    return number == 1 || *f;
}

/* $.frame_of(element): the number of its window, 0 none */
METHOD(m_frame_of)
{
    SELF(argv[0]);
    const frame *f = node_frame(n);
    return JS_NewInt32(ctx, f ? f->number : 0);
}

static bool start(page *p);

/* $.window(number): the window itself, or null: a page from elsewhere is in it */
METHOD(m_window)
{
    page *const own = scripts_of(ctx)->p;
    frame *f;
    if (!window_find(ctx, argv[0], &f))
        return JS_UNDEFINED;
    page *p = f ? f->p ? f->p : host_frame_blank(f) : page_top(own);
    if (!p || !host_same(own, p))
        return JS_NULL;
    if (!p->js) {
        p->scripts_on = host_scripts(p);        /* its own ones go on then */
        if (!start(p))
            return JS_NULL;
    }
    if (p->js->stopped)
        return JS_NULL;
    return JS_GetGlobalObject(p->js->ctx);
}

/* $.about(number, what): -4 how many frames are in it, -3 its name, -2 whether it is
 * there, -1 the number of the window it is in, n that of the frame n in it, 0 none */
METHOD(m_about)
{
    page *const own = scripts_of(ctx)->p;
    frame *f;
    int32_t what = 0;
    JS_ToInt32(ctx, &what, argv[1]);
    const bool there = window_find(ctx, argv[0], &f);
    if (what == -2)
        return JS_NewBool(ctx, there);
    if (what == -3)
        return JS_NewString(ctx, there ? host_name(f) : "");
    if (!there)
        return JS_NewInt32(ctx, 0);
    if (what == -1)
        return JS_NewInt32(ctx, f ? window_number(f->up) : 1);
    const page *p = f ? f->p : page_top(own);
    int count = 0;
    for (const frame *m = p ? p->frames : NULL; m; m = m->next)
        if (count++ == what)
            return JS_NewInt32(ctx, m->number);
    return JS_NewInt32(ctx, what == -4 ? count : 0);
}

/* $.called(name): the number of the frame of this page with the name, 0 none */
METHOD(m_called)
{
    const page *p = scripts_of(ctx)->p;
    const char *t = JS_ToCString(ctx, argv[0]);
    int number = 0;
    for (const frame *f = t && *t ? p->frames : NULL; f && !number; f = f->next)
        if (!strcmp(host_name(f), t))
            number = f->number;
    JS_FreeCString(ctx, t);
    return JS_NewInt32(ctx, number);
}

/* What is to be read by the page of a message, when nothing else runs */
static JSValue mail_add(JSContext *ctx, int to, int port, JSValueConst data, const char *wanted, JSValueConst ports)
{
    page *const own = scripts_of(ctx)->p;
    mail *m = (mail *)pool_clear(engine.mem, sizeof(mail)), **at = &engine.mails;
    size_t len = 0;
    uint8_t *t = m ? JS_WriteObject(ctx, &len, data, JS_WRITE_OBJ_REFERENCE) : NULL;
    const char *given = t ? JS_ToCString(ctx, ports) : NULL;
    if (!given) {
        js_free(ctx, t);
        pool_put(engine.mem, m);
        return m ? JS_EXCEPTION : JS_ThrowOutOfMemory(ctx);
    }
    m->to = to;
    m->port = port;
    m->from = window_number(own);
    m->data = t;
    m->len = len;
    m->origin = own_text(host_origin(own));
    m->wanted = own_text(wanted);
    m->ports = own_text(given);
    JS_FreeCString(ctx, given);
    while (*at)
        at = &(*at)->next;
    *at = m;
    return JS_UNDEFINED;
}

static void mail_drop(mail *m)
{
    pool_put(engine.mem, m->origin);
    pool_put(engine.mem, m->wanted);
    pool_put(engine.mem, m->ports);
    js_free_rt(engine.rt, m->data);     /* the engine has a memory of its own in ours */
    pool_put(engine.mem, m);
}

/* $.post(number, data, the origin it is for or "*", ports: "own,other own,other") */
METHOD(m_post)
{
    int32_t to = 0;
    JS_ToInt32(ctx, &to, argv[0]);
    const char *t = JS_ToCString(ctx, argv[2]);
    JSValue r = t ? mail_add(ctx, to, 0, argv[1], !strcmp(t, "/") ? host_origin(scripts_of(ctx)->p) : t, argv[3]) :
                JS_EXCEPTION;
    JS_FreeCString(ctx, t);
    return r;
}

/* $.port_post(the number of the port that is to have it, data, ports) */
METHOD(m_port_post)
{
    int32_t port = 0;
    JS_ToInt32(ctx, &port, argv[0]);
    return mail_add(ctx, 0, port, argv[1], "*", argv[2]);
}

METHOD(m_next_number) { return JS_NewInt32(ctx, ++engine.numbers); }

/* $.send(number, address, instead of the page there): another page for a window */
METHOD(m_send)
{
    frame *f;
    if (!window_find(ctx, argv[0], &f))
        return JS_UNDEFINED;
    const char *t = JS_ToCString(ctx, argv[1]);
    char *full = t ? host_join(scripts_of(ctx)->p, t) : NULL;
    if (full)
        host_frame_go(f, full, JS_ToBool(ctx, argv[2]) > 0, scripts_of(ctx)->p);
    free(full);
    JS_FreeCString(ctx, t);
    return JS_UNDEFINED;
}

/* window.frameElement */
METHOD(m_holder)
{
    page *const own = scripts_of(ctx)->p;
    const frame *f = own->frame;
    return f && f->n && host_same(own, f->up) && f->up->js ? wrap(f->up->js, f->n) : JS_NULL;
}

METHOD(m_origin) { return JS_NewString(ctx, host_origin(scripts_of(ctx)->p)); }

/* $.content(template): what is in it, taken out of it */
METHOD(m_content)
{
    SELF(argv[0]);
    node *f = node_new(p, FRAGMENT, 0);
    while (f && n->first)
        node_insert(p, f, n->first, NULL);
    return made(ctx, f);
}

#define TOOLS(T) \
    T("install", 2, m_install) T("reflect", 2, m_reflect) T("proto", 2, m_proto) T("element", 1, m_element) \
    T("text", 1, m_text) T("comment", 1, m_comment) T("fragment", 0, m_fragment) \
    T("new_document", 0, m_new_document) T("parse", 3, m_parse) T("html", 2, m_html) T("part", 2, m_part) \
    T("by_id", 2, m_by_id) T("names", 2, m_names) T("has_class", 2, m_has_class) T("style", 2, looks_new_of) \
    T("inner_text", 1, m_inner_text) T("rect", 1, m_rect) T("size", 2, m_size) \
    T("offset_parent", 1, m_offset_parent) T("at_point", 2, m_at_point) T("view", 0, m_view) \
    T("scroll", 2, m_scroll) T("reveal", 1, m_reveal) T("focus", 1, m_focus) T("focused", 0, m_focused) \
    T("picture", 1, m_picture) T("active", 1, m_active) T("activate", 1, m_activate) T("radio", 1, m_radio) \
    T("submit", 2, m_submit) T("reset", 1, m_reset) T("form_data", 2, m_form_data) T("log", 1, m_log) \
    T("say", 1, m_say) T("dialog", 3, m_dialog) T("titled", 0, m_titled) T("quirks", 0, m_quirks) \
    T("url", 0, m_url) T("base", 0, m_base) T("referrer", 0, m_referrer) T("agent", 0, m_agent) \
    T("cookies", 0, m_cookies) T("cookie", 1, m_cookie) T("go", 2, m_go) T("reload", 0, m_reload) \
    T("back", 1, m_back) T("visits", 0, m_visits) T("state", 0, m_state) T("put_state", 3, m_put_state) \
    T("now", 0, m_now) T("wake", 1, m_wake) T("watch", 1, m_watch) T("observe", 1, m_observe) \
    T("customs", 1, m_customs) T("supports", 1, m_supports) T("media", 1, m_media) \
    T("sheet_text", 2, m_sheet_text) T("sheet_there", 1, m_sheet_there) T("encode", 1, m_encode) \
    T("decode", 2, m_decode) T("data", 1, m_data) T("request", 7, m_request) T("cancel", 1, m_cancel) \
    T("stored", 1, m_stored) T("store", 3, m_store) T("content", 1, m_content) T("frame_of", 1, m_frame_of) \
    T("window", 1, m_window) T("about", 2, m_about) T("called", 1, m_called) T("post", 4, m_post) \
    T("port_post", 3, m_port_post) T("next_number", 0, m_next_number) T("send", 3, m_send) \
    T("holder", 0, m_holder) T("origin", 0, m_origin)

/* They are all called by way of tool(): functions of a frame that has gone may
 * be left somewhere, and there is nothing any more that they could work on */
#define TOOL_NUMBER(name, count, f) TOOL_##f,
#define TOOL_CALL(name, count, f) f,
#define TOOL_ENTRY(name, count, f) JS_CFUNC_MAGIC_DEF(name, count, tool, TOOL_##f),
enum { TOOLS(TOOL_NUMBER) TOOL_COUNT };
static JSCFunction *const tool_calls[] = { TOOLS(TOOL_CALL) };

static JSValue tool(JSContext *ctx, JSValueConst self, int argc, JSValueConst *argv, int which)
{
    if (scripts_of(ctx)->gone)
        return JS_ThrowTypeError(ctx, "the page of this function has gone");
    return tool_calls[which](ctx, self, argc, argv);
}

static const JSCFunctionListEntry tools[] = { TOOLS(TOOL_ENTRY) };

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
    scripts *j = scripts_of(ctx);
    char *full = NULL, *r;
    (void)opaque;
    if (j->gone) {
        full = NULL;
    } else if (*what == '.' || *what == '/' || what[until(what, ":")]) {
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
                char *joined = to ? host_join(j->p, to) : NULL;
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
    const char *t = host_text(scripts_of(ctx)->p, name, &len, &from);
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
    scripts *j = scripts_of(ctx);
    import *i = (import *)pool_clear(engine.mem, sizeof(import)), **at = &j->imports;
    (void)with;
    (void)opaque;
    if (i) {
        i->base = own_text(base);
        i->name = own_text(what);
    }
    if (!i || !i->base || !i->name || j->gone) {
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
    scripts *j = scripts_of(ctx);
    (void)opaque;
    if (JS_IsUndefined(j->tools))
        return;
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

/* Scripts from files are kept as compiled while there is memory: a frame often has
 * the same ones as the page, and they have functions of their own then, but the
 * code of these is only there once */
static void codes_drop(void)
{
    while (engine.codes) {
        code *c = engine.codes;
        engine.codes = c->next;
        JS_FreeValueRT(engine.rt, c->f);
        pool_put(engine.mem, c->from);
        pool_put(engine.mem, c);
    }
}

static JSValue run_shared(scripts *j, const char *text, uint32_t len, const char *from)
{
    const uint32_t hash = text_hash(text);
    for (const code *c = engine.codes; c; c = c->next)
        if (c->hash == hash && c->len == len && !strcmp(c->from, from))
            return JS_EvalFunction(j->ctx, JS_DupValue(j->ctx, c->f));
    JSValue f = JS_Eval(j->ctx, text, len, from, JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_COMPILE_ONLY);
    if (JS_IsException(f))
        return f;
    code *c = JS_IsCodeShareable(f) ? (code *)pool_clear(engine.mem, sizeof(code)) : NULL;
    if (c && (c->from = own_text(from)) != NULL) {
        c->hash = hash;
        c->len = len;
        c->f = JS_DupValue(j->ctx, f);
        c->next = engine.codes;
        engine.codes = c;
    } else {
        pool_put(engine.mem, c);
    }
    return JS_EvalFunction(j->ctx, f);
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
        char *name_ = (char *)malloc(strlen(host_url(j->p)) + 32);
        if (!name_)
            return;
        strcpy(name_, host_url(j->p));
        name_[until(name_, "#")] = 0;
        sprintf(name_ + strlen(name_), "#script-%d", ++j->modules);
        JSValue v = JS_Eval(ctx, text, len, name_, JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
        if (!JS_IsException(v)) {
            module_meta(ctx, (JSModuleDef *)JS_VALUE_GET_PTR(v), host_url(j->p));
            v = JS_EvalFunction(ctx, v);
        }
        ran(j, v, NULL);
        free(name_);
    } else {
        JSValue v = JS_DupValue(ctx, at);
        tell(j, "script", 1, &v);
        ran(j, from && engine.shares ? run_shared(j, text, len, from) :
               JS_Eval(ctx, text, len, from ? from : host_url(j->p), JS_EVAL_TYPE_GLOBAL), from);
        v = JS_NULL;
        if (!engine.interrupted)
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
        node *n = node_of(l->node);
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
            release(l->node);
        } else {
            release(l->node);
        }
        pool_put(engine.mem, l);
        if (engine.interrupted)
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

static JSClassID class_new(const char *what, JSClassFinalizer *gone, JSClassGCMark *mark, JSClassExoticMethods *exotic)
{
    JSClassID id = 0;
    const JSClassDef def = { what, gone, mark, NULL, exotic };
    JS_NewClassID(engine.rt, &id);
    JS_NewClass(engine.rt, id, &def);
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

static JSValue prelude_read(JSContext *ctx)
{
    if (compiled) {
        uint8_t *const t = compiled;
        compiled = NULL;                /* js_drop() may come while it is read */
        JSValue f = JS_ReadObject(ctx, t, compiled_len, JS_READ_OBJ_BYTECODE);
        compiled = t;
        return f;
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
    return f;
}

static JSValue prelude_run(JSContext *ctx)
{
    JSValue f = engine.has_prelude ? JS_DupValue(ctx, engine.prelude) : prelude_read(ctx);
    if (JS_IsException(f))
        return f;
    if (engine.shares && !engine.has_prelude && JS_IsCodeShareable(f)) {
        engine.prelude = JS_DupValue(ctx, f);
        engine.has_prelude = true;
    }
    return JS_EvalFunction(ctx, f);
}

/* A context has an object of this class for itself: it goes with it */
static void holder_gone(JSRuntime *rt, JSValueConst v)
{
    scripts *j = (scripts *)JS_GetOpaque(v, engine.holder_class);
    (void)rt;
    if (j)
        j->over = true;
}

static bool engine_start(page *top)
{
    if (engine.rt)
        return engine.mem == top->mem;
    memset(&engine, 0, sizeof(engine));
    engine.rt = JS_NewRuntime2(&memory, top->mem);
    if (!engine.rt)
        return false;
    engine.top = top;
    engine.mem = top->mem;
    engine.shares = dos_js_has(JS_IsCodeShareable);
    JS_SetMaxStackSize(engine.rt, host_stack());
    JS_SetGCThreshold(engine.rt, 768 * 1024);
    engine.node_class = class_new("Node", object_gone, object_mark, NULL);
    engine.form_class = class_new("Form", object_gone, object_mark, &form_exotic);
    engine.list_class = class_new("Nodes", list_gone, list_mark, &list_exotic);
    engine.style_class = class_new("Style", looks_gone, looks_mark, &looks_exotic);
    engine.names_class = class_new("Names", NULL, NULL, &names_exotic);
    engine.window_class = class_new("WindowProperties", NULL, NULL, &names_exotic);
    engine.holder_class = class_new("Holder", holder_gone, NULL, NULL);
    JS_SetInterruptHandler(engine.rt, interrupt, NULL);
    JS_SetModuleLoaderFunc(engine.rt, module_name, module_load, NULL);
    JS_SetDynamicImportFunc(engine.rt, module_import, NULL);
    JS_SetHostPromiseRejectionTracker(engine.rt, refused, NULL);
    return true;
}

static void later_drop(later *l)
{
    while (l) {
        later *const next = l->next;
        JS_FreeValueRT(engine.rt, l->node);
        JS_FreeValueRT(engine.rt, l->old);
        JS_FreeValueRT(engine.rt, l->value);
        pool_put(engine.mem, l);
        l = next;
    }
}

/* A page in a frame goes, or only its scripts do. Others may still have objects
 * and functions of it: the nodes are empty from now on, and tool() lets none of
 * these functions do anything. Nothing runs now. */
static void realm_drop(scripts *j)
{
    page *const p = j->p;
    for (scripts **at = &engine.all; *at; at = &(*at)->next)
        if (*at == j) {
            *at = j->next;
            break;
        }
    j->gone = j->stopped = true;
    for (node *n = p->objects; n; n = n->js_next)
        JS_SetOpaque(OBJECT(n), NULL);
    for (node *n = p->objects; n; n = n->js_next)
        if (n->parent && n->parent->js) {
            JS_FreeValueRT(engine.rt, OBJECT(n));
            JS_FreeValueRT(engine.rt, OBJECT(n->parent));
        }
    for (node *n = p->objects, *next; n; n = next) {
        next = n->js_next;
        n->js = NULL;
        n->js_next = n->js_prev = NULL;
        if (!n->parent && !(n->flags & (F_IN | F_DEAD)) && n != p->root) {
            n->flags |= F_DEAD;         /* only scripts have had it */
            n->next = p->dead;
            p->dead = n;
        }
    }
    p->objects = NULL;
    dead_drop(p);
    later_drop(j->queue);
    later_drop(j->added);
    j->queue = j->added = NULL;
    while (j->imports) {
        import *i = j->imports;
        j->imports = i->next;
        JS_FreeValueRT(engine.rt, i->token);
        pool_put(engine.mem, i->base);
        pool_put(engine.mem, i->name);
        pool_put(engine.mem, i);
    }
    JSValue *const values[] = {
        &j->of_text, &j->of_comment, &j->of_fragment, &j->of_document, &j->of_list, &j->of_nodes, &j->of_radios,
        &j->of_style, &j->of_drawing, &j->tools, &j->document, &j->waiting, &j->import_map
    };
    for (uint32_t i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
        JS_FreeValueRT(engine.rt, *values[i]);
        *values[i] = JS_UNDEFINED;
    }
    for (int i = 0; i < N_KNOWN; i++) {
        JS_FreeValueRT(engine.rt, j->protos[i]);
        j->protos[i] = JS_UNDEFINED;
    }
    p->js = NULL;
    j->p = engine.top;
    j->next = engine.ghosts;
    engine.ghosts = j;
    JSContext *const ctx = j->ctx;
    j->ctx = NULL;
    JS_FreeContext(ctx);
    JS_RunGC(engine.rt);
}

void js_page_gone(page *p)
{
    if (engine.rt && engine.mem == p->mem)      /* all of it goes with that memory */
        memset(&engine, 0, sizeof(engine));
    else if (p->js)
        realm_drop(p->js);
}

static bool start(page *p)
{
    if (!dos_js_start()) {
        host_log("This firmware is too old for scripts.");
        return false;
    }
    scripts *j = engine_start(page_top(p)) ? (scripts *)pool_clear(engine.mem, sizeof(scripts)) : NULL;
    if (!j)
        return false;
    j->p = p;
    j->queue_end = &j->queue;
    for (int i = 0; i < N_KNOWN; i++)
        j->protos[i] = JS_UNDEFINED;
    j->of_text = j->of_comment = j->of_fragment = j->of_document = j->of_list = j->of_nodes = j->of_radios =
        j->of_style = j->of_drawing = j->tools = j->document = j->waiting = j->import_map = JS_UNDEFINED;
    j->ctx = JS_NewContext(engine.rt);
    if (!j->ctx) {
        pool_put(engine.mem, j);
        return false;
    }
    JS_SetContextOpaque(j->ctx, j);
    JSValue holder = JS_NewObjectClass(j->ctx, engine.holder_class);
    if (!JS_IsException(holder)) {
        JS_SetOpaque(holder, j);
        JS_SetClassProto(j->ctx, engine.holder_class, holder);
    }
    p->js = j;
    j->phase = RUNNING;
    j->next = engine.all;               /* that of the window is the last one */
    engine.all = j;
    const bool within = !enter(j);      /* a script of another page wants it */

    JSContext *ctx = j->ctx;
    JSValue own = JS_NewObject(ctx), window_ = JS_GetGlobalObject(ctx);
    JS_SetPropertyFunctionList(ctx, own, tools, (int)(sizeof(tools) / sizeof(tools[0])));
    j->document = wrap(j, p->root);
    JS_SetPropertyStr(ctx, own, "document", JS_DupValue(ctx, j->document));
    JS_SetPropertyStr(ctx, own, "number", JS_NewInt32(ctx, window_number(p)));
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
        if (!within)
            engine.depth = 0;
        return false;
    }
    j->tools = f;
    for (node *n = p->root; n; n = next_node(p->root, n))
        for (int i = 0; n->type == ELEMENT && i < n->attribute_count; i++) {
            const char *t = name_text(p, n->attributes[i].name);
            if (t[0] == 'o' && t[1] == 'n')
                watch(j, t + 2);
        }
    if (!within)
        leave();
    return true;
}

/* ------------------------------------------------------------- what winweb.c calls */

bool js_runs(const page *p) { return p->js && !p->js->stopped; }
bool js_busy(void) { return engine.depth != 0; }
bool js_complete(const page *p) { return !js_runs(p) || p->js->phase == COMPLETE; }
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
        char *full = host_join(j->p, src);
        if (full)
            ran(j, JS_LoadModule(j->ctx, "", full, JS_UNDEFINED), NULL);
        free(full);
        jobs();
        event(j, at, "load", false);
        JS_FreeValue(j->ctx, at);
    } else {
        j->waiting = at;
        j->waits = true;
        *url = src;
    }
}

int js_files(const page *p, int *asked)
{
    int count = 0;
    *asked = 0;
    for (node *n = p->root; n; n = step(p->root, n))
        if (is(n, N_script) && n->x && attribute_get(n, N_src) && script_kind(n) == CLASSIC) {
            count++;
            *asked += n->x->ran == RAN_DONE;
        }
    return count;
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
        n = node_of(l->node);
        if (n)
            begin(j, l->node, n, url);
        pool_put(engine.mem, l);
    } else if (j->imports) {
        import *i = j->imports;
        j->imports = i->next;
        JSValue r = JS_LoadModule(j->ctx, i->base, i->name, JS_UNDEFINED);
        JSValue e = JS_IsException(r) ? JS_GetException(j->ctx) : JS_UNDEFINED;
        JS_FinishDynamicImport(j->ctx, i->token, r, e);
        pool_put(engine.mem, i->base);
        pool_put(engine.mem, i->name);
        pool_put(engine.mem, i);
    } else if (j->phase == ADDED && host_waits(p)) {
        did = false;
    } else if (j->phase == ADDED) {
        JSValue v = JS_NewString(j->ctx, "complete");
        j->phase = COMPLETE;
        tell(j, "state", 1, &v);
    } else {
        did = false;
    }
    leave();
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
    if (!engine.interrupted) {
        jobs();
        event(j, at, text ? "load" : "error", false);
    }
    JS_FreeValue(j->ctx, at);
    leave();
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
    leave();
    if (p->js != j || !enter(j))
        return;
    JSValue v = call(j, "next_timer", 0, NULL);
    double ms = -1;
    if (JS_IsException(v))
        JS_FreeValue(j->ctx, JS_GetException(j->ctx));
    else
        JS_ToFloat64(j->ctx, &ms, v);
    JS_FreeValue(j->ctx, v);
    if (ms >= 0)
        wake(j, ms);
    engine.depth = 0;
}

/* One message of postMessage(). False: there is none. */
bool js_mail(void)
{
    mail *m = engine.mails;
    if (!m || engine.depth)
        return false;
    engine.mails = m->next;
    page *const top = engine.top;
    frame *f = top && !m->port && m->to != 1 ? frame_numbered(top, m->to) : NULL;
    page *const to = f ? f->p : m->to == 1 ? top : NULL;
    scripts *j = to ? to->js : NULL;
    if (m->port) {
        for (j = engine.all; j; j = j->next) {
            JSValue v = JS_NewInt32(j->ctx, m->port);
            if (enter(j)) {
                const bool its = tell(j, "has_port", 1, &v);
                engine.depth = 0;
                if (its)
                    break;
            }
        }
    } else if (j && m->wanted && strcmp(m->wanted, "*") && strcmp(m->wanted, host_origin(to))) {
        host_log("A message was for another page than the one that is in the frame.");
        j = NULL;
    }
    if (enter(j)) {
        JSValue v = JS_ReadObject(j->ctx, m->data, m->len, JS_READ_OBJ_REFERENCE);
        if (JS_IsException(v)) {
            JS_FreeValue(j->ctx, JS_GetException(j->ctx));
        } else {
            JSValue args[5] = { v, JS_NewInt32(j->ctx, m->port), text_value(j, m->origin), JS_NewInt32(j->ctx, m->from),
                                text_value(j, m->ports) };
            tell(j, "message", 5, args);
        }
        leave();
    }
    mail_drop(m);
    return true;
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
    host_view(j->p, view);
    JSValue args[9] = { wrap(j, n), JS_NewInt32(j->ctx, x), JS_NewInt32(j->ctx, y), JS_NewInt32(j->ctx, x + view[2]),
                        JS_NewInt32(j->ctx, y + view[3]) };
    with_keys(j, args + 5, with);
    args[8] = JS_NewInt32(j->ctx, times);
    tell(j, "click", 9, args);
    leave();
}

bool js_mouse(page *p, node *n, const char *type, int x, int y, int button)
{
    scripts *j = p->js;
    int view[6];
    if (!enter(j))
        return true;
    host_view(j->p, view);
    JSValue args[7] = { wrap(j, n), JS_NewString(j->ctx, type), JS_NewInt32(j->ctx, x), JS_NewInt32(j->ctx, y),
                        JS_NewInt32(j->ctx, x + view[2]), JS_NewInt32(j->ctx, y + view[3]), JS_NewInt32(j->ctx, button) };
    const bool good = tell(j, "mouse", 7, args);
    leave();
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
    leave();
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
    leave();
}

void js_event(page *p, node *n, const char *type)
{
    scripts *j = p->js;
    if (!enter(j))
        return;
    JSValue v = wrap(j, n);
    event(j, v, type, false);
    JS_FreeValue(j->ctx, v);
    leave();
}

void js_moved(page *p, bool resized)
{
    scripts *j = p->js;
    if (!enter(j))
        return;
    JSValue v = JS_NewBool(j->ctx, resized);
    tell(j, "moved", 1, &v);
    leave();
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
    leave();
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
    leave();
}
