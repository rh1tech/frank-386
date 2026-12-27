/*
 * winweb.c - WINWEB.EXE, a graphical web browser: its windows, the network,
 * the pages visited.
 *
 *   WINWEB [address or file]
 *
 * One loop, run(), does all that takes long, one thing after another: a page,
 * then its pictures. While it waits for the network it serves the messages,
 * and what the user does then only leaves a wish (`wanted`) and stops the
 * work. So nothing else calls the network, and no page disappears under a
 * window procedure.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <stdlib.h>
#include <string.h>
#include "winweb.h"
#include "commdlg.h"

#define INI         "WINWEB.INI"
#define URL_SIZE    DOS_NET_URL_SIZE
#define HOME        "about:home"
#define SOURCE_OF   "view-source:"

#define MAX_VISITS  50
#define MAX_COOKIES 80
#define MAX_MARKS   40
#define COPIES_SIZE (1024u * 1024u)     /* pages to go back to without the network */
#define PICTURES_SIZE (2048u * 1024u)
#define MAX_PICTURE (4096u * 1024u)     /* a file */
#define MAX_REFRESHES 5                 /* one after another without the user */

#define TOOLS       32                  /* the height of the tool bar */
#define BUTTON      26
#define LINE        24                  /* what an arrow scrolls */

enum {
    IDM_OPEN = 100, IDM_SAVE, IDM_SOURCE, IDM_CONNECT, IDM_EXIT, IDM_COPY, IDM_FIND, IDM_FIND_NEXT,
    IDM_BACK, IDM_FORWARD, IDM_HOME, IDM_STOP, IDM_RELOAD, IDM_SMALL, IDM_MEDIUM, IDM_LARGE,
    IDM_PICTURES, IDM_SET_HOME, IDM_ADD_MARK, IDM_EDIT_MARKS, IDM_KEYS, IDM_ABOUT, IDM_ADDRESS,
    IDM_LINK_OPEN, IDM_LINK_SAVE, IDM_LINK_COPY, IDM_PICTURE_SHOW, IDM_PICTURE_SAVE,
    IDM_PICTURE_COPY, IDM_MARK = 200
};

enum { ID_ADDRESS = 1, ID_VIEW, ID_EDITOR, ID_CHOICES };

/* What a wish is for */
enum { NEW = -1, AGAIN = -2, SAVE = -3, CONNECT = -4 };     /* or the index of a visit */

const dos_net_api *net;
int (*work_goes_on)(void);

static HINSTANCE hinst;
static HWND hmain, hview, haddress, hfind;
static HWND heditor;                    /* over the field that has the focus */
static HWND hchoices;                   /* of a <select> */
static HMENU bar, marks_menu;
static HACCEL keys;
static HCURSOR hand, arrow, hourglass;
static HFONT small_font;
static int line_height;                 /* of the status line */
static UINT find_message;

static bool closing;                    /* the user wants to end the program */
static bool stop;                       /* what goes on now */
static bool working;
static bool pictures_on = true, pictures_stopped;
static int text_size = FONT_MEDIUM;

/* ----------------------------------------------------------------- strings */

static bool blank(char c) { return c == ' ' || (c >= 9 && c <= 13); }

static bool begins(const char *t, const char *with)
{
    for (; *with; t++, with++)
        if ((*t >= 'A' && *t <= 'Z' ? *t + 0x20 : *t) != *with)
            return false;
    return true;
}

static char *copy_text(const char *t)
{
    char *to = (char *)malloc(strlen(t) + 1);
    if (to)
        strcpy(to, t);
    return to;
}

/* As much as fits; the number of characters then */
static uint32_t append(char *to, uint32_t size, const char *t)
{
    uint32_t n = (uint32_t)strlen(to);
    while (*t && n + 1 < size)
        to[n++] = *t++;
    to[n] = 0;
    return n;
}

static void put(char *to, uint32_t size, const char *t)
{
    to[0] = 0;
    append(to, size, t);
}

/* Windows-1251 in UTF-8 */
static void to_utf8(char *to, uint32_t size, const char *t)
{
    char *at = to;
    for (; *t && at + 5 < to + size; t++)
        at = net->utf8_put(at, from_ansi(*t));
    *at = 0;
}

/* ---------------------------------------------------------- the status line */

static char status[160], hover[160];

static void status_rect(RECT *r)
{
    GetClientRect(hmain, r);
    r->top = r->bottom - line_height;
}

static void draw_status(void)
{
    RECT r;
    status_rect(&r);
    InvalidateRect(hmain, &r, FALSE);
    UpdateWindow(hmain);
}

static void say(const char *t)
{
    if (!strcmp(status, t))
        return;
    put(status, sizeof(status), t);
    if (!hover[0])
        draw_status();
}

static void say_hover(const char *t)
{
    if (!strncmp(hover, t, sizeof(hover) - 1))
        return;
    put(hover, sizeof(hover), t);
    draw_status();
}

/* ---------------------------------------------------------------- messages */

static void handle(MSG *m);

static void pump(void)
{
    MSG m;
    while (!closing && PeekMessage(&m, 0, 0, 0, PM_REMOVE)) {
        if (m.message == WM_QUIT) {
            closing = true;
            return;
        }
        handle(&m);
    }
}

static int goes_on(void)
{
    pump();
    return stop || closing;
}

/* ------------------------------------------------------------- the network */

static struct {
    bool open;
    char said[700];                     /* by the driver, since the last request */
    uint32_t next;                      /* when to show the progress again */
    bool transfers;
    int picture, pictures;
} line;

/* The last line of what the driver has said */
static void say_said(void)
{
    char t[200];
    const char *from = line.said;
    for (const char *c = from; *c; c++)
        if (*c == '\n' && c[1])
            from = c + 1;
    put(t, sizeof(t), from);
    t[until(t, "\r\n")] = 0;
    if (t[0])
        say(t);
}

static void net_print(void *context, const char *text)
{
    char ansi[200];
    uint32_t n = 0;
    (void)context;
    for (; *text && n + 5 < sizeof(ansi); text++)
        n += (uint32_t)to_ansi(net->to_unicode(DOS_NET_CP866, (uint8_t)*text), ansi + n);
    ansi[n] = 0;
    if (strlen(line.said) + strlen(ansi) + 1 < sizeof(line.said))
        append(line.said, sizeof(line.said), ansi);
    say_said();
}

static void say_progress(void)
{
    uint32_t received = 0, speed = 0;
    char t[100], more[60];
    net->progress(&received, &speed);
    if (!received)
        return;
    t[0] = 0;
    if (line.pictures)
        wsprintf(t, "Picture %d of %d: ", line.picture, line.pictures);
    if (received < 10240)
        wsprintf(more, "%lu bytes", (unsigned long)received);
    else
        wsprintf(more, "%lu KB", (unsigned long)(received / 1024));
    append(t, sizeof(t), more);
    if (speed) {
        wsprintf(more, ", %lu.%lu KB/s", (unsigned long)(speed / 1024),
                 (unsigned long)(speed % 1024 * 10 / 1024));
        append(t, sizeof(t), more);
    }
    say(t);
}

static int net_wait(void *context)
{
    (void)context;
    if (line.transfers && (int32_t)(GetTickCount() - line.next) >= 0) {
        line.next = GetTickCount() + 400;
        say_progress();
    }
    return goes_on();
}

static const dos_net_host host = { sizeof(dos_net_host), NULL, net_print, net_wait, NULL };

static bool connect_wifi(void)
{
    if (line.open) {
        net->close(&host);
        line.open = false;
    }
    line.said[0] = 0;
    say("Connecting to the Wi-Fi network...");
    if (!net->wifi(&host, "ON"))
        return true;
    if (!stop && !closing) {
        char t[sizeof(line.said) + 160];
        put(t, sizeof(t), line.said);
        append(t, sizeof(t), "\n\nThe command WIFI ON of the DOS shell, with the name of the "
                             "network and its password, stores them in the modem.");
        MessageBox(hmain, t, "WinWeb", MB_OK | MB_ICONEXCLAMATION);
    }
    return false;
}

/* The network is this program's until it ends: to take it takes seconds */
static int net_open(void)
{
    for (int turn = 0; ; turn++) {
        if (line.open)
            return DOS_NET_DONE;
        line.said[0] = 0;
        const int result = net->open(&host);
        line.open = result == DOS_NET_DONE;
        if (result != DOS_NET_OFFLINE || turn || stop || closing)
            return result;
        if (MessageBox(hmain, "There is no connection to a Wi-Fi network.\n\nConnect now?",
                       "WinWeb", MB_YESNO | MB_ICONQUESTION) != IDYES || !connect_wifi())
            return DOS_NET_CANCELLED;
    }
}

/* ----------------------------------------------------------------- cookies */

typedef struct cookie {
    struct cookie *next;
    char *host, *path, *pair;           /* pair: name=value */
    bool exact, secure;
} cookie;

static cookie *cookies;
static int cookie_count;

/* The host of an address, in lower case; where the path begins, or NULL */
static const char *host_of(const char *url, char *to, uint32_t size)
{
    const char *t = url + until(url, ":");
    uint32_t n = 0;
    to[0] = 0;
    if (strncmp(t, "://", 3))
        return NULL;
    for (t += 3; *t && *t != '/' && *t != ':' && *t != '?' && n + 1 < size; t++)
        to[n++] = *t >= 'A' && *t <= 'Z' ? (char)(*t + 0x20) : *t;
    to[n] = 0;
    return t + until(t, "/?");
}

/* a.b.com belongs to b.com */
static bool host_in(const char *name, const char *domain)
{
    const size_t n = strlen(name), d = strlen(domain);
    return n >= d && !strcmp(name + n - d, domain) && (n == d || name[n - d - 1] == '.');
}

static void cookie_free(cookie *c)
{
    free(c->host);
    free(c->path);
    free(c->pair);
    free(c);
    cookie_count--;
}

/* A copy of n characters without the blanks around them */
static char *piece(const char *t, uint32_t n)
{
    while (n && blank(*t)) {
        t++;
        n--;
    }
    while (n && blank(t[n - 1]))
        n--;
    char *to = (char *)malloc(n + 1);
    if (to) {
        memcpy(to, t, n);
        to[n] = 0;
    }
    return to;
}

static int net_field(void *context, const char *url, const char *text)
{
    char name[128];
    (void)context;
    if (!begins(text, "set-cookie:"))
        return 1;
    const char *const path = host_of(url, name, sizeof(name));
    if (!path || !name[0])
        return 1;
    cookie *c = (cookie *)calloc(1, sizeof(cookie));
    if (!c)
        return 1;
    cookie_count++;
    text += 11;
    c->pair = piece(text, until(text, ";"));
    c->exact = true;
    bool dead = false;
    for (text += until(text, ";"); *text == ';'; text += until(text, ";")) {
        for (text++; blank(*text); text++) {}
        const uint32_t n = until(text, ";");
        if (begins(text, "domain=")) {
            const uint32_t dot = text[7] == '.' ? 8 : 7;
            char *domain = n >= dot ? piece(text + dot, n - dot) : NULL;
            if (domain) {
                AnsiLower(domain);
                /* Not for all of .com */
                if (host_in(name, domain) && domain[until(domain, ".")]) {
                    free(c->host);
                    c->host = domain;
                    c->exact = false;
                } else {
                    free(domain);
                }
            }
        } else if (begins(text, "path=/")) {
            free(c->path);
            c->path = piece(text + 5, n - 5);
        } else if (begins(text, "secure")) {
            c->secure = true;
        } else if (begins(text, "max-age=")) {
            dead = text[8] == '0' || text[8] == '-';
        } else if (begins(text, "expires=") && n > 20) {
            /* Those of 1970 are to be forgotten. The clock may be wrong. */
            for (uint32_t i = 8; i + 4 < n; i++)
                dead = dead || !strncmp(text + i, "1970", 4) || !strncmp(text + i, "-70 ", 4);
        }
    }
    if (!c->host)
        c->host = copy_text(name);
    if (!c->path) {
        uint32_t last = 1;
        for (uint32_t i = 1; path[i] && path[i] != '?'; i++)
            if (path[i] == '/')
                last = i;
        c->path = *path == '/' ? piece(path, last) : copy_text("/");
    }
    if (!c->pair || !c->host || !c->path || !c->pair[0]) {
        cookie_free(c);
        return 1;
    }
    /* It replaces the one of the same name */
    const uint32_t n = until(c->pair, "=") + 1;
    for (cookie **at = &cookies; *at; ) {
        cookie *old = *at;
        if (!strncmp(old->pair, c->pair, n) && !strcmp(old->host, c->host) &&
            !strcmp(old->path, c->path)) {
            *at = old->next;
            cookie_free(old);
        } else {
            at = &old->next;
        }
    }
    if (dead) {
        cookie_free(c);
        return 1;
    }
    c->next = cookies;
    cookies = c;
    if (cookie_count > MAX_COOKIES) {
        cookie **at = &cookies;
        while ((*at)->next)
            at = &(*at)->next;
        cookie_free(*at);
        *at = NULL;
    }
    return 1;
}

static const char *net_fields(void *context, const char *url)
{
    static char *fields;
    char name[128];
    uint32_t used = 0;
    (void)context;
    const char *const path = host_of(url, name, sizeof(name));
    if (!path || (!fields && !(fields = (char *)malloc(2400))))
        return NULL;
    for (const cookie *c = cookies; c; c = c->next) {
        const uint32_t n = (uint32_t)strlen(c->pair);
        if (c->exact ? strcmp(name, c->host) != 0 : !host_in(name, c->host))
            continue;
        if ((c->secure && !begins(url, "https:")) ||
            (strcmp(c->path, "/") && strncmp(path, c->path, strlen(c->path))) || used + n + 16 > 2400)
            continue;
        strcpy(fields + used, used ? "; " : "Cookie: ");
        used += used ? 2 : 8;
        memcpy(fields + used, c->pair, n);
        used += n;
    }
    if (!used)
        return NULL;
    strcpy(fields + used, "\r\n");
    return fields;
}

/* ---------------------------------------------------------------- addresses */

/* %XX, up to ? or # */
static void unescape(char *to, uint32_t size, const char *t)
{
    uint32_t n = 0;
    for (; *t && *t != '#' && *t != '?' && n + 1 < size; t++) {
        char c = *t;
        if (c == '%' && t[1] && t[2]) {
            int v = 0;
            for (int i = 1; i <= 2; i++)
                v = v * 16 + (t[i] <= '9' ? t[i] - '0' : (t[i] | 0x20) - 'a' + 10);
            c = (char)v;
            t += 2;
        }
        if (c)
            to[n++] = c;
    }
    to[n] = 0;
}

/* "file:///C:/DIR/X.HTM" as C:\DIR\X.HTM */
static void file_path(const char *url, char *to, uint32_t size)
{
    for (url += 5; *url == '/' || *url == '\\'; url++) {}
    unescape(to, size, url);
    for (; *to; to++)
        if (*to == '/')
            *to = '\\';
}

static void file_url(char *to, const char *path)
{
    put(to, URL_SIZE, "file:///");
    append(to, URL_SIZE, path);
    for (char *c = to; *c; c++)
        if (*c == '\\')
            *c = '/';
}

/* A link in a local file. "/X" is the root of the drive. */
static bool file_join(char *to, const char *base, const char *link)
{
    put(to, URL_SIZE, base);
    to[until(to, "#?")] = 0;
    if (!*link || *link == '#')
        return true;
    if (link[0] == '/' && link[1] == '/')
        return false;
    uint32_t keep = (uint32_t)strlen(to);
    if (*link == '/' || *link == '\\')
        keep = 10;                      /* file:///C: */
    else
        while (keep > 10 && to[keep - 1] != '/')
            keep--;
    for (; *link && *link != '#' && *link != '?'; link += *link == '/' || *link == '\\') {
        const uint32_t n = until(link, "/\\#?");
        const char next = link[n];
        if (n == 2 && link[0] == '.' && link[1] == '.') {
            while (keep > 11 && to[--keep - 1] != '/') {}
        } else if (n && !(n == 1 && link[0] == '.')) {
            if (keep + n + 2 > URL_SIZE)
                return false;
            memcpy(to + keep, link, n);
            keep += n;
            if (next == '/' || next == '\\')
                to[keep++] = '/';
        } else if (!n && keep < 11) {
            to[keep++] = '/';
        }
        link += n;
    }
    to[keep] = 0;
    return true;
}

static bool has_scheme(const char *t)
{
    const uint32_t n = until(t, ":/?#");
    return n > 1 && t[n] == ':';
}

/* to: URL_SIZE. False: this is not for a browser to open. */
static bool resolve(char *to, const char *base, const char *link)
{
    while (blank(*link))
        link++;
    const char *const fragment = link + until(link, "#");
    if (begins(link, "about:") || begins(link, SOURCE_OF)) {
        put(to, URL_SIZE, link);
        return true;
    }
    if (begins(link, "file:")) {
        char path[260];
        file_path(link, path, sizeof(path));
        file_url(to, path);
    } else if (has_scheme(link) || begins(base, "http")) {
        if (!net->url_join(to, begins(base, "http") ? base : NULL, link))
            return false;
    } else if (begins(base, "file:")) {
        if (!file_join(to, base, link))
            return false;
    } else if (*link == '#') {
        put(to, URL_SIZE, base);
        to[until(to, "#")] = 0;
    } else {
        return false;
    }
    append(to, URL_SIZE, fragment);
    return true;
}

static bool same_document(const char *a, const char *b)
{
    const uint32_t n = until(a, "#");
    return n == until(b, "#") && !strncmp(a, b, n);
}

/* ------------------------------------------------- the pages visited, wishes */

typedef struct visit {
    char *url;                          /* with the fragment */
    char *body;                         /* of a form, or NULL */
    char title[80];
    int x, y;
    uint32_t id;                        /* of the document: that of its copy */
    uint32_t source_of;                 /* view-source: the document it is of */
} visit;

static visit *visits[MAX_VISITS];
static int visit_count, here = -1;      /* the index of the one on display */
static uint32_t ids;                    /* the last one given */

/* The data of a page: to go back to it, to save it, to see its source */
typedef struct copy {
    struct copy *next;
    uint8_t *data;
    uint32_t len, id, used;
    int charset;
    uint8_t kind;
} copy;

static copy *copies;
static const copy *held;                /* it is being read: it stays */

enum { KIND_HTML, KIND_TEXT, KIND_PICTURE };

static struct wish {
    char *url, *body;
    int how;
    bool guessed;                       /* https: the user has typed no scheme */
    bool automatic;                     /* <meta> has asked for it */
} wanted;

static page *now;
static uint32_t now_id;
static int view_w, view_h;              /* what the window shows; view_w: of the page */
static int at_x, at_y, unit = 1;        /* unit: pixels a step of the scroll bar */
static int refreshes;
static uint32_t work_count;             /* the time, in pages */

static picture *pictures;

static void visit_free(visit *v)
{
    if (!v)
        return;
    free(v->url);
    free(v->body);
    free(v);
}

static copy *copy_find(uint32_t id)
{
    for (copy *c = copies; c; c = c->next)
        if (c->id == id) {
            c->used = work_count;
            return c;
        }
    return NULL;
}

/* The one that was used the longest time ago; not that of the page on display */
static bool copy_drop(void)
{
    copy **oldest = NULL;
    for (copy **c = &copies; *c; c = &(*c)->next)
        if ((*c)->id != now_id && *c != held && (!oldest || (*c)->used < (*oldest)->used))
            oldest = c;
    if (!oldest)
        return false;
    copy *c = *oldest;
    *oldest = c->next;
    free(c->data);
    free(c);
    return true;
}

static void copy_add(uint8_t *data, uint32_t len, int charset, uint8_t kind)
{
    uint32_t sum = len;
    copy *c = (copy *)calloc(1, sizeof(copy));
    if (!c) {
        free(data);
        return;
    }
    c->data = data;
    c->len = len;
    c->charset = charset;
    c->kind = kind;
    c->id = now_id;
    c->used = work_count;
    c->next = copies;
    copies = c;
    for (const copy *o = c->next; o; o = o->next)
        sum += o->len;
    while (sum > COPIES_SIZE) {
        sum = 0;
        if (!copy_drop())
            break;
        for (const copy *o = copies; o; o = o->next)
            sum += o->len;
    }
}

static bool picture_drop(void)          /* one that no page on display has */
{
    picture **oldest = NULL;
    for (picture **p = &pictures; *p; p = &(*p)->next)
        if ((*p)->used != now_id && (!oldest || (*p)->used < (*oldest)->used))
            oldest = p;
    if (!oldest)
        return false;
    picture *p = *oldest;
    *oldest = p->next;
    free(p->bits);
    free(p->url);
    free(p);
    return true;
}

static void wish(const char *url, char *body, int how)
{
    free(wanted.url);
    free(wanted.body);
    memset(&wanted, 0, sizeof(wanted));
    wanted.url = copy_text(url);
    wanted.body = body;
    wanted.how = how;
    stop = true;
    refreshes = 0;
    KillTimer(hmain, 1);
}

/* The address of the page on display, and what its links are relative to */
static const char *here_url(void) { return here >= 0 ? visits[here]->url : ""; }

static const char *base_url(void)
{
    static char *base;
    const char *own = now ? page_base(now) : NULL;
    if (!own || !*own)
        return here_url();
    if (!base && !(base = (char *)malloc(URL_SIZE)))
        return here_url();
    return resolve(base, here_url(), own) ? base : here_url();
}

/* False: the address is not one for WinWeb */
static bool go(const char *link, char *body, int how)
{
    char *url = (char *)malloc(URL_SIZE);
    const bool good = url && resolve(url, base_url(), link);
    if (good)
        wish(url, body, how);
    else
        free(body);
    free(url);
    if (!good) {
        char t[160];
        put(t, sizeof(t), "WinWeb cannot open ");
        append(t, sizeof(t), link);
        say(t);
        MessageBeep(0);
    }
    return good;
}

static void go_back(int step)
{
    const int to = here + step;
    if (to >= 0 && to < visit_count)
        wish(visits[to]->url, NULL, to);
}

static void go_home(void)
{
    char *url = (char *)malloc(URL_SIZE);
    if (!url)
        return;
    GetPrivateProfileString("Settings", "Home", HOME, url, URL_SIZE, INI);
    wish(url[0] ? url : HOME, NULL, NEW);
    free(url);
}

/* What has been typed: an address, a file, or words to search for */
static void go_typed(const char *text)
{
    char *url = (char *)malloc(URL_SIZE), *utf8 = (char *)malloc(URL_SIZE);
    char path[260];
    while (blank(*text))
        text++;
    put(path, sizeof(path), text);
    for (uint32_t n = (uint32_t)strlen(path); n && blank(path[n - 1]); )
        path[--n] = 0;
    if (!url || !utf8 || !*path) {
        /* nothing to do */
    } else if ((path[1] == ':' && (path[2] == '\\' || path[2] == '/')) || path[0] == '\\') {
        OFSTRUCT of;
        file_url(url, OpenFile(path, &of, OF_PARSE) != HFILE_ERROR ? of.szPathName : path);
        wish(url, NULL, NEW);
    } else if (path[until(path, " ")] && !has_scheme(path)) {
        static const char digits[] = "0123456789ABCDEF";
        GetPrivateProfileString("Settings", "Search", "https://lite.duckduckgo.com/lite/?q=", url,
                                URL_SIZE, INI);
        to_utf8(utf8, URL_SIZE, path);
        uint32_t n = (uint32_t)strlen(url);
        for (const char *t = utf8; *t && n + 4 < URL_SIZE; t++) {
            if ((*t >= '0' && *t <= '9') || ((*t | 0x20) >= 'a' && (*t | 0x20) <= 'z')) {
                url[n++] = *t;
            } else {
                url[n++] = '%';
                url[n++] = digits[(uint8_t)*t >> 4];
                url[n++] = digits[*t & 15];
            }
        }
        url[n] = 0;
        wish(url, NULL, NEW);
    } else {
        to_utf8(utf8, URL_SIZE, text);
        for (uint32_t n = (uint32_t)strlen(utf8); n && blank(utf8[n - 1]); )
            utf8[--n] = 0;
        const bool scheme = has_scheme(utf8) && find_text(utf8, "://");
        if (scheme || begins(utf8, "about:") || begins(utf8, SOURCE_OF)) {
            go(utf8, NULL, NEW);
        } else if (net->url_join(url, NULL, utf8)) {
            append(url, URL_SIZE, utf8 + until(utf8, "#"));
            wish(url, NULL, NEW);
            wanted.guessed = true;
        } else {
            say("This is not an address like https://host/path");
            MessageBeep(0);
        }
    }
    free(url);
    free(utf8);
}

/* -------------------------------------------------------------- the display */

static void show_title(void)
{
    char t[140];
    put(t, 120, here >= 0 && visits[here]->title[0] ? visits[here]->title : here_url());
    if (strcmp(t, "WinWeb"))
        append(t, sizeof(t), " - WinWeb");
    SetWindowText(hmain, t);
}

static void show_address(void)
{
    if (GetFocus() != haddress)
        SetWindowText(haddress, here_url());
}

static void tools_changed(void)
{
    RECT r;
    GetClientRect(hmain, &r);
    r.bottom = TOOLS;
    r.right = 4 * BUTTON + 8;
    InvalidateRect(hmain, &r, FALSE);
}

static void work(bool on)
{
    if (working == on)
        return;
    working = on;
    tools_changed();
    UpdateWindow(hmain);
}

static int most_y(void) { return now && page_height(now) > view_h ? page_height(now) - view_h : 0; }
static int most_x(void) { return now && page_width(now) > view_w ? page_width(now) - view_w : 0; }

static void scroll_to(int x, int y)
{
    x = x > most_x() ? most_x() : x;
    y = y > most_y() ? most_y() : y;
    x = x < 0 ? 0 : x;
    y = y < 0 ? 0 : y;
    if (x == at_x && y == at_y)
        return;
    const int dx = at_x - x, dy = at_y - y;
    at_x = x;
    at_y = y;
    SetScrollPos(hview, SB_HORZ, x, TRUE);
    SetScrollPos(hview, SB_VERT, y / unit, TRUE);
    if (dx > -view_w && dx < view_w && dy > -view_h && dy < view_h) {
        ScrollWindow(hview, dx, dy, NULL, NULL);
    } else {
        if (heditor || hchoices)
            ScrollWindow(hview, dx, dy, NULL, NULL);    /* they move with the page */
        InvalidateRect(hview, NULL, FALSE);
    }
    UpdateWindow(hview);
}

static uint32_t shown_at, shown_for;    /* when the page was laid out, how long it took */

static void show(void)
{
    int below = 0;
    if (!now)
        return;
    const uint32_t start = GetTickCount();
    const char *const mark = at_y ? page_mark(now, at_y, &below) : NULL;
    HDC dc = GetDC(hview);
    page_layout(now, dc, view_w > 60 ? view_w : 60);
    ReleaseDC(hview, dc);
    const int marked = mark ? page_marked(now, mark) : -1;
    if (marked >= 0)
        at_y = marked - below;
    at_y = at_y > most_y() ? most_y() : at_y;
    at_y = at_y < 0 ? 0 : at_y;
    at_x = at_x > most_x() ? most_x() : at_x;
    unit = most_y() / 30000 + 1;
    SetScrollRange(hview, SB_VERT, 0, most_y() / unit, FALSE);
    SetScrollPos(hview, SB_VERT, at_y / unit, TRUE);
    SetScrollRange(hview, SB_HORZ, 0, most_x(), FALSE);
    SetScrollPos(hview, SB_HORZ, at_x, TRUE);
    if (heditor || hchoices) {
        target t;
        HWND h = heditor ? heditor : hchoices;
        RECT r;
        GetWindowRect(h, &r);
        if (page_focused(now, &t))
            MoveWindow(h, t.rect.left - at_x, (heditor ? t.rect.top : t.rect.bottom) - at_y,
                       r.right - r.left, r.bottom - r.top, TRUE);
    }
    InvalidateRect(hview, NULL, FALSE);
    shown_at = GetTickCount();
    shown_for = shown_at - start;
}

/* While more comes: not too often, a long page takes time */
static void show_some(void)
{
    visit *const v = here >= 0 ? visits[here] : NULL;
    if (now && page_changed(now) && GetTickCount() - shown_at > 700 + shown_for * 5) {
        if (v && !v->title[0] && page_title(now)[0]) {
            put(v->title, sizeof(v->title), page_title(now));
            show_title();
        }
        show();
    }
}

/* All of a place in sight, above the window Find */
static void reveal(const RECT *r)
{
    const int height = hfind ? view_h / 2 : view_h;
    int x = at_x, y = at_y;
    if (r->bottom > y + height - 8)
        y = r->bottom - height + height / 4;
    if (r->top < y + 4)
        y = r->top - height / 4;
    if (r->right > x + view_w)
        x = r->right - view_w + 8;
    if (r->left < x)
        x = r->left - 8;
    scroll_to(x, y);
}

static void redraw(const RECT *in_page)
{
    RECT r = *in_page;
    OffsetRect(&r, -at_x, -at_y);
    InflateRect(&r, 3, 3);
    InvalidateRect(hview, &r, FALSE);
}

/* -------------------------------------------------------- fields being edited */

static node *edited;                    /* the field that heditor or hchoices is for */
static bool choosing;                   /* by the arrow keys: the list stays open */

/* keep: what has been typed, or chosen */
static void editor_close(bool keep)
{
    field *f = edited ? node_field(edited) : NULL;
    HWND h = heditor ? heditor : hchoices;
    if (!h || !f)
        return;
    if (heditor && keep) {
        const int n = GetWindowTextLength(h) + 1;
        char *t = (char *)malloc((size_t)n);
        if (t) {
            GetWindowText(h, t, n);
            field_set(f, t);
            free(t);
        }
    } else if (hchoices && keep) {
        const int one = f->many ? 0 : (int)SendMessage(h, LB_GETCURSEL, 0, 0);
        int i = 0;
        for (option *o = f->options; o; o = o->next, i++)
            o->chosen = f->many ? SendMessage(h, LB_GETSEL, (WPARAM)i, 0) > 0 : i == one;
    }
    heditor = hchoices = 0;             /* its WM_COMMANDs from now on are of no interest */
    edited = NULL;
    const bool had_focus = GetFocus() == h;
    DestroyWindow(h);
    if (had_focus)
        SetFocus(hview);
    InvalidateRect(hview, NULL, FALSE);
}

static void editor_open(const target *t)
{
    field *f = node_field(t->field);
    RECT r = t->rect;
    HWND h;
    editor_close(true);
    OffsetRect(&r, -at_x, -at_y);
    int height;
    HDC dc = GetDC(hview);
    const HFONT font = page_font(dc, now, t->field, &height);
    ReleaseDC(hview, dc);
    if (f->type == FIELD_SELECT) {
        int count = 0, chosen = 0;
        for (const option *o = f->options; o; o = o->next, count++)
            if (o->chosen)
                chosen = count;
        int top = r.bottom;
        height = (count > 12 ? 12 : count ? count : 1) * (height + 1) + 2;
        if (f->rows > 1) {
            top = r.top;
            height = r.bottom - r.top;
        } else if (top + height > view_h && r.top > height) {
            top = r.top - height;
        }
        h = CreateWindow("LISTBOX", "", WS_CHILD | WS_BORDER | WS_VSCROLL | LBS_NOTIFY |
                         LBS_NOINTEGRALHEIGHT | (f->many ? LBS_MULTIPLESEL : 0), r.left, top,
                         r.right - r.left, height, hview, (HMENU)ID_CHOICES, hinst, NULL);
        if (!h)
            return;
        SendMessage(h, WM_SETFONT, (WPARAM)font, 0);
        for (const option *o = f->options; o; o = o->next)
            SendMessage(h, LB_ADDSTRING, 0, (LPARAM)(LPCSTR)o->text);
        int i = 0;
        for (const option *o = f->options; f->many && o; o = o->next, i++)
            if (o->chosen)
                SendMessage(h, LB_SETSEL, TRUE, i);
        if (!f->many)
            SendMessage(h, LB_SETCURSEL, (WPARAM)chosen, 0);
        hchoices = h;
    } else {
        const bool area = f->type == FIELD_AREA;
        h = CreateWindow("EDIT", "", WS_CHILD | WS_BORDER | ES_LEFT |
                         (area ? ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN | WS_VSCROLL :
                                 ES_AUTOHSCROLL) | (f->type == FIELD_PASSWORD ? ES_PASSWORD : 0),
                         r.left, r.top, r.right - r.left, r.bottom - r.top, hview,
                         (HMENU)ID_EDITOR, hinst, NULL);
        if (!h)
            return;
        SendMessage(h, WM_SETFONT, (WPARAM)font, 0);
        SendMessage(h, EM_LIMITTEXT, (WPARAM)(f->limit > 0 ? f->limit : area ? 30000 : 2000), 0);
        SetWindowText(h, field_text(f));
        SendMessage(h, EM_SETSEL, 0, MAKELPARAM(0, area ? 0 : -1));
        heditor = h;
    }
    edited = t->field;
    ShowWindow(h, SW_SHOW);
    SetFocus(h);
}

static void submit(form *f, const field *by)
{
    char *data = f ? form_data(now, f, by) : NULL;
    if (!data)
        return;
    if (f->post) {
        go(f->action, data, NEW);
        return;
    }
    char *url = (char *)malloc(URL_SIZE);
    const char *const action = *f->action ? f->action : here_url();
    const uint32_t n = until(action, "?#");
    if (url && n + strlen(data) + 2 < URL_SIZE) {
        memcpy(url, action, n);
        url[n] = 0;
        append(url, URL_SIZE, "?");
        append(url, URL_SIZE, data);
        go(url, NULL, NEW);
    } else {
        MessageBox(hmain, "There is too much in this form for an address.", "WinWeb",
                   MB_OK | MB_ICONEXCLAMATION);
    }
    free(url);
    free(data);
}

/* A click on it, or Enter */
static void activate(const target *t)
{
    field *f = t->field ? node_field(t->field) : NULL;
    page_focus_on(now, f ? t->field : t->link);
    if (!f) {
        if (t->link)
            go(link_address(t->link), NULL, NEW);
        return;
    }
    switch (f->type) {
    case FIELD_CHECK:
    case FIELD_RADIO:
        field_click(now, f);
        InvalidateRect(hview, NULL, FALSE);
        break;
    case FIELD_SUBMIT:
    case FIELD_IMAGE:
        submit(f->form, f);
        break;
    case FIELD_RESET:
        form_reset(now, f->form);
        InvalidateRect(hview, NULL, FALSE);
        break;
    case FIELD_OTHER:
        MessageBeep(0);
        break;
    default:
        editor_open(t);
        break;
    }
}

static void focus_next(int dir)
{
    target old, t;
    const bool had = page_focused(now, &old) != NULL;
    editor_close(true);
    if (!page_focus(now, dir, at_y, &t)) {
        page_focus_on(now, NULL);
        InvalidateRect(hview, NULL, FALSE);
        SetFocus(haddress);
        return;
    }
    if (had)
        InvalidateRect(hview, NULL, FALSE);
    reveal(&t.rect);
    InvalidateRect(hview, NULL, FALSE);
    if (t.field) {
        const uint8_t type = node_field(t.field)->type;
        if (type == FIELD_TEXT || type == FIELD_PASSWORD || type == FIELD_AREA)
            editor_open(&t);
    } else if (t.link) {
        char *url = (char *)malloc(URL_SIZE);
        if (url)
            say_hover(resolve(url, base_url(), link_address(t.link)) ? url : link_address(t.link));
        free(url);
    }
}

/* ---------------------------------------------------- what the network brings */

static struct {
    dos_net_inflate *z;
    bool packed;
    bool (*put)(const uint8_t *data, uint32_t len);
    uint8_t *data;                      /* collected */
    uint32_t len, room, limit;
    bool lost;                          /* there was no memory for all of it */
    HFILE file;
    /* A page */
    bool to_page, began, download, reload;
    uint8_t kind;
    int charset;
    uint32_t status;
    struct wish *of;
    visit *visit;                       /* of the history */
} in;

static bool collect(const uint8_t *data, uint32_t len)
{
    if (in.lost)
        return true;
    if (in.len + len > in.room) {
        uint32_t room = in.room + in.room / 2 + len + 8192;
        uint8_t *more = NULL;
        if (in.len + len <= in.limit)
            while (!(more = (uint8_t *)realloc(in.data, room)) && (copy_drop() || picture_drop())) {}
        if (!more) {
            free(in.data);
            in.data = NULL;
            in.len = in.room = 0;
            in.lost = true;
            return true;
        }
        in.data = more;
        in.room = room;
    }
    memcpy(in.data + in.len, data, len);
    in.len += len;
    return true;
}

static bool to_page(const uint8_t *data, uint32_t len)
{
    collect(data, len);
    if (in.kind != KIND_PICTURE && now) {
        page_data(now, data, len);
        show_some();
    }
    return true;
}

static bool to_file(const uint8_t *data, uint32_t len)
{
    return _lwrite(in.file, data, len) == len;
}

static int unpacked(void *context, const uint8_t *data, uint32_t len)
{
    (void)context;
    return in.put(data, len);
}

static bool packed_begin(void)
{
    if (!in.z && !(in.z = (dos_net_inflate *)malloc(net->inflate_size())))
        return false;
    net->inflate_start(in.z, DOS_NET_GZIP, unpacked, NULL);
    in.packed = true;
    return true;
}

static int net_data(void *context, const uint8_t *data, uint32_t len)
{
    (void)context;
    if (in.packed)
        return net->inflate_feed(in.z, data, len) >= 0;
    return in.put(data, len);
}

/* `here` is the new one, or, without the memory for it, what it was */
static void visit_new(const char *url, char *body, uint32_t id)
{
    visit *v = (visit *)calloc(1, sizeof(visit));
    if (v)
        v->url = copy_text(url);
    if (!v || !v->url) {
        free(v);
        free(body);
        return;
    }
    v->body = body;
    v->id = id;
    while (visit_count > here + 1)
        visit_free(visits[--visit_count]);
    if (visit_count == MAX_VISITS) {
        visit_free(visits[0]);
        memmove(visits, visits + 1, (MAX_VISITS - 1) * sizeof(visits[0]));
        visit_count--;
    }
    here = visit_count;
    visits[visit_count++] = v;
}

static void place_keep(void)            /* of the page on display, for its visit */
{
    if (here < 0)
        return;
    visits[here]->x = at_x;
    visits[here]->y = at_y;
}

/* The page on display goes, another one is coming. url: where it is from. */
static bool page_begin(const char *url, uint8_t kind, int charset)
{
    page *p = page_new(charset, kind != KIND_TEXT);
    while (!p && (copy_drop() || picture_drop()))
        p = page_new(charset, kind != KIND_TEXT);
    if (!p)
        return false;
    editor_close(false);
    if (hover[0])
        say_hover("");
    page_free(now);
    now = p;
    in.kind = kind;
    in.charset = charset;
    in.began = true;
    const uint32_t old = now_id;
    now_id = in.of->how >= 0 ? visits[in.of->how]->id : ++ids;
    if (in.reload)                      /* its pictures, too */
        for (picture *q = pictures; q; q = q->next)
            if (q->used == old && q->url)
                q->url[0] = 0;
    work_count++;
    char *full = (char *)malloc(strlen(url) + strlen(in.of->url) + 1);
    if (full) {
        strcpy(full, url);
        full[until(full, "#")] = 0;
        strcat(full, in.of->url + until(in.of->url, "#"));
    }
    url = full ? full : url;
    if (in.of->how >= 0) {
        here = in.of->how;
    } else if (in.reload && here >= 0) {
        visits[here]->id = now_id;
    } else {
        const uint32_t source = here >= 0 ? visits[here]->id : 0;
        visit_new(url, in.of->body, now_id);
        in.of->body = NULL;
        if (here >= 0)
            visits[here]->source_of = source;
    }
    free(full);
    at_x = at_y = 0;
    pictures_stopped = false;
    show_title();
    show_address();
    tools_changed();
    show();
    shown_at = GetTickCount();
    return true;
}

static int net_begin(void *context, const dos_net_answer *answer)
{
    (void)context;
    const char *type = answer->type;
    while (blank(*type))
        type++;
    in.status = answer->status;
    if (in.to_page) {
        uint8_t kind = KIND_HTML;
        if (begins(type, "image/"))
            kind = begins(type + 6, "svg") ? KIND_TEXT : KIND_PICTURE;
        else if (begins(type, "text/html") || begins(type, "application/xhtml") || !*type)
            kind = KIND_HTML;
        else if (begins(type, "text/") || begins(type, "application/json") ||
                 begins(type, "application/xml") || begins(type, "application/javascript") ||
                 begins(type, "application/rss") || begins(type, "application/atom"))
            kind = KIND_TEXT;
        else
            in.download = true;
        if (in.download || !page_begin(answer->url, kind, net->charset_of(type)))
            return 0;
    }
    line.transfers = true;
    return !answer->gzip || packed_begin();
}

static const dos_net_sink sink = { net_begin, net_data, net_field };

static int fetch(const char *url, const char *body, const char *accept)
{
    dos_net_request r = { sizeof(r), url, body, net_fields, accept };
    in.packed = false;
    line.said[0] = 0;
    line.transfers = false;
    int result = net_open();
    if (result == DOS_NET_DONE) {
        result = net->request(&host, &r, &sink);
        if (result == DOS_NET_OFFLINE || result == DOS_NET_BUSY) {  /* open() again next time */
            net->close(&host);
            line.open = false;
        }
    }
    line.transfers = false;
    return result;
}

/* ----------------------------------------------------------------- pictures */

/* All of the page's: those that are here already are shown, the others wait */
static void pictures_want(void)
{
    char *url = (char *)malloc(URL_SIZE);
    if (!url || !now)
        return;
    for (node *n = NULL; (n = page_images(now, n)) != NULL; ) {
        picture *p;
        int w, h;
        if (!resolve(url, base_url(), image_address(n)))
            continue;
        url[until(url, "#")] = 0;
        image_size(now, n, &w, &h);
        for (p = pictures; p && strcmp(p->url, url); p = p->next) {}
        if (!p) {
            if (!pictures_on && !begins(url, "file:"))
                continue;
            p = (picture *)calloc(1, sizeof(picture));
            if (!p || !(p->url = copy_text(url))) {
                free(p);
                break;
            }
            p->want_w = w;
            p->want_h = h;
            p->most_w = view_w - 16;
            p->under = image_under(now, n);
            p->next = pictures;
            pictures = p;
        } else if (p->state == PIC_WAITS) {
            /* For several places: the largest of them; 0 is its own size */
            p->want_w = p->want_w && w ? (w > p->want_w ? w : p->want_w) : 0;
            p->want_h = p->want_h && h ? (h > p->want_h ? h : p->want_h) : 0;
        }
        p->used = now_id;
        image_set(now, n, p);
    }
    free(url);
}

static bool file_read(const char *url)
{
    char path[260];
    uint8_t block[1024];
    UINT n;
    file_path(url, path, sizeof(path));
    HFILE f = _lopen(path, OF_READ);
    if (f == HFILE_ERROR)
        return false;
    while ((n = _lread(f, block, sizeof(block))) != 0 && n != (UINT)HFILE_ERROR)
        if (!in.put(block, n) || goes_on())
            break;
    _lclose(f);
    return true;
}

static void in_clear(void)
{
    free(in.data);
    dos_net_inflate *z = in.z;
    memset(&in, 0, sizeof(in));
    in.z = z;
}

/* One picture that is still missing, those in sight first. False: none is. */
static bool picture_next(void)
{
    picture *p = NULL, *first = NULL;
    uint32_t seen = 0, waiting = 0;
    if (!now || pictures_stopped)
        return false;
    for (node *n = NULL; (n = page_images(now, n)) != NULL; ) {
        picture *q = image_picture(n);
        if (!q)
            continue;
        seen++;
        if (q->state != PIC_WAITS)
            continue;
        waiting++;
        if (!first)
            first = q;
        if (!p && image_y(n) >= at_y - 100 && image_y(n) < at_y + view_h)
            p = q;
    }
    p = p ? p : first;
    if (!p) {
        if (page_changed(now))
            show();
        return false;
    }
    stop = false;
    work(true);
    in_clear();
    in.put = collect;
    in.limit = MAX_PICTURE;
    line.pictures = (int)seen;
    line.picture = (int)(seen - waiting + 1);
    int result = DOS_NET_DONE;
    if (begins(p->url, "file:")) {
        if (!file_read(p->url))
            result = DOS_NET_FAILED;
    } else {
        say("Loading pictures...");
        result = fetch(p->url, NULL, "image/png,image/jpeg,image/gif");
    }
    line.pictures = 0;
    if (closing || (stop && wanted.how != SAVE && wanted.url))
        return true;
    if (stop && !wanted.url) {          /* by the user: no more pictures of this page */
        pictures_stopped = true;
        say("Stopped.");
        return true;
    }
    if (stop)
        return true;                    /* this one again, later */
    p->state = PIC_BAD;
    if (result == DOS_NET_DONE && in.data && (!in.status || in.status == 200)) {
        if (!picture_read(p, in.data, in.len) && stop) {
            p->state = PIC_WAITS;
            pictures_stopped = !wanted.url;
            return true;
        }
    } else if (result == DOS_NET_OFFLINE || result == DOS_NET_CANCELLED || result == DOS_NET_BUSY) {
        p->state = PIC_WAITS;
        pictures_stopped = true;        /* the others would fail, too */
    }
    in_clear();
    uint32_t sum = 0;
    for (const picture *q = pictures; q; q = q->next)
        sum += picture_bytes(q);
    while (sum > PICTURES_SIZE && picture_drop()) {
        sum = 0;
        for (const picture *q = pictures; q; q = q->next)
            sum += picture_bytes(q);
    }
    for (node *n = NULL; (n = page_images(now, n)) != NULL; )
        if (image_picture(n) == p) {
            RECT r;
            image_ready(now, n);
            if (image_place(now, n, &r))
                redraw(&r);
        }
    show_some();
    return true;
}

/* ---------------------------------------------------------- pages of our own */

static const char home_text[] =
    "<title>WinWeb</title><body bgcolor=#ffffff>"
    "<table width=100% cellpadding=6 cellspacing=0><tr bgcolor=#000080><td><font color=white size=5>"
    "<b>WinWeb</b></font><td align=right><font color=#c0c0c0>the web browser of murm386</font></table>"
    "<form action=https://lite.duckduckgo.com/lite/><p>Search the web: <input name=q size=36> "
    "<input type=submit value=Search></form>"
    "<ul><li><a href=https://lite.duckduckgo.com/lite/>DuckDuckGo Lite</a> - search"
    "<li><a href=http://frogfind.com/>FrogFind</a> - search, and pages made simple"
    "<li><a href=https://www.wikipedia.org/>Wikipedia</a>"
    "<li><a href=http://68k.news/>68k.news</a> - headlines"
    "<li><a href=https://github.com/DnCraptor/murm386>murm386</a> - this project</ul>"
    "<p>An address goes into the line above: <b>F6</b>. Words with a space between them are "
    "searched for. <b>C:\\DIR\\X.HTM</b> is a file."
    "<p><font size=2>There are no scripts and no style sheets here, so not every page looks as it "
    "should, or works. The modem encrypts HTTPS, but it does not check who the server is: this is "
    "no place for passwords. DOS programs have the network again after WinWeb ends.</font>";

static const char keys_text[] =
    "<title>Keys</title><h2>Keys</h2><table border=1 cellspacing=0 cellpadding=3>"
    "<tr><td>Arrows, PgUp, PgDn, Space, Home, End<td>Move in the page"
    "<tr><td>Tab, Shift+Tab<td>To the next link or field, or the one before"
    "<tr><td>Enter<td>Opens the link, fills in the field. Enter in a field sends the form"
    "<tr><td>Backspace, Alt+Left<td>Back"
    "<tr><td>Alt+Right<td>Forward again"
    "<tr><td>F6, Ctrl+L<td>Another address"
    "<tr><td>F5, Ctrl+R<td>Loads the page again"
    "<tr><td>ESC<td>Stops loading"
    "<tr><td>Ctrl+F, F3<td>Finds text in the page, and the next place with it"
    "<tr><td>Ctrl+D<td>A bookmark for this page"
    "<tr><td>Ctrl+O, Ctrl+S<td>Opens a file, saves the page as one"
    "<tr><td>Right mouse button<td>What can be done with a link or a picture</table>";

static void feed(const char *t) { page_data(now, t, (uint32_t)strlen(t)); }

/* As text of a page in Windows-1251 */
static void feed_text(const char *t)
{
    for (; *t; t++) {
        char c[2] = { *t, 0 };
        feed(*t == '<' ? "&lt;" : *t == '&' ? "&amp;" : *t == '\n' ? "<br>" : c);
    }
}

static void show_error(const char *what)
{
    in.reload = in.reload || in.began;
    if (!page_begin(in.of->url, KIND_HTML, DOS_NET_CP1251))
        return;
    feed("<title>No page</title><h2>The page could not be loaded</h2><p><b>");
    feed_text(in.of->url);
    feed("</b><p>");
    feed_text(what);
    feed("<p><a href=\"");
    feed_text(in.of->url);
    feed("\">Try again</a>");
}

/* ------------------------------------------------------------ loading a page */

static void page_finish(void)
{
    if (in.kind == KIND_PICTURE && in.began) {
        /* A page of one picture */
        picture *p = (picture *)calloc(1, sizeof(picture));
        char *url = copy_text(here_url());
        if (p && url && in.data) {
            url[until(url, "#")] = 0;
            p->url = url;
            p->used = now_id;
            p->most_w = view_w - 16;
            p->under = RGB(255, 255, 255);
            picture_read(p, in.data, in.len);
            p->next = pictures;
            pictures = p;
            feed("<title>Picture</title><img src=\"");
            feed(url);
            feed("\" alt=\"This picture cannot be shown.\">");
        } else {
            free(p);
            free(url);
        }
    }
    page_end(now);
    if (in.data && !copy_find(now_id)) {
        copy_add(in.data, in.len, in.charset, in.kind);
        in.data = NULL;
        in.len = in.room = 0;
    }
    visit *v = here >= 0 ? visits[here] : NULL;
    if (v && page_title(now)[0])
        put(v->title, sizeof(v->title), page_title(now));
    show_title();
    pictures_want();
    show();
}

/* Where to begin: at what the address names, or where the user has been */
static void page_place(int how)
{
    const char *const fragment = here_url() + until(here_url(), "#");
    if (here >= 0 && (how >= 0 || how == AGAIN)) {
        scroll_to(visits[here]->x, visits[here]->y);
    } else if (*fragment) {
        char name[128];
        unescape(name, sizeof(name), fragment + 1);
        const int y = page_anchor(now, name);
        if (y >= 0)
            scroll_to(0, y);
    }
}

static void copy_show(const copy *c, const char *url, uint8_t kind)
{
    held = c;
    if (!page_begin(url, kind, c->charset)) {
        held = NULL;
        return;
    }
    if (kind == KIND_PICTURE) {
        collect(c->data, c->len);
    } else {
        for (uint32_t at = 0; at < c->len; at += 4096) {
            page_data(now, c->data + at, c->len - at < 4096 ? c->len - at : 4096);
            if (goes_on())
                break;
            show_some();
        }
    }
    held = NULL;
}

static bool save_dialog(char *name, uint32_t size)
{
    OPENFILENAME o;
    memset(&o, 0, sizeof(o));
    o.lStructSize = sizeof(o);
    o.hwndOwner = hmain;
    o.hInstance = hinst;
    o.lpstrFilter = "All Files (*.*)\0*.*\0";
    o.nFilterIndex = 1;
    o.lpstrFile = name;
    o.nMaxFile = size;
    o.Flags = OFN_HIDEREADONLY | OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
    return GetSaveFileName(&o);
}

static void save(struct wish *w)
{
    char name[128] = "", t[200];
    net->url_file_name(name, w->url);
    if (!save_dialog(name, sizeof(name)))
        return;
    const copy *c = here >= 0 && !strcmp(w->url, here_url()) ? copy_find(now_id) : NULL;
    in_clear();
    in.file = _lcreat(name, 0);
    in.put = to_file;
    if (in.file == HFILE_ERROR) {
        wsprintf(t, "Cannot write the file %s.", (LPSTR)name);
        MessageBox(hmain, t, "WinWeb", MB_OK | MB_ICONEXCLAMATION);
        return;
    }
    stop = false;
    work(true);
    int result = DOS_NET_DONE;
    if (c)
        result = to_file(c->data, c->len) ? DOS_NET_DONE : DOS_NET_FAILED;
    else if (begins(w->url, "file:"))
        result = file_read(w->url) && !stop ? DOS_NET_DONE : DOS_NET_FAILED;
    else
        result = fetch(w->url, w->body, NULL);
    const LONG size = _llseek(in.file, 0, 1);
    _lclose(in.file);
    if (result == DOS_NET_DONE && in.status < 400) {
        wsprintf(t, "%s: %ld bytes saved.", (LPSTR)name, (long)size);
        say(t);
    } else {
        OFSTRUCT of;
        OpenFile(name, &of, OF_DELETE);
        if (in.status >= 400)
            wsprintf(t, "The server has no such file (HTTP %lu).", (unsigned long)in.status);
        else
            put(t, sizeof(t), stop ? "Stopped." : line.said[0] ? line.said : "The disk may be full.");
        say("The file has not been saved.");
        if (!stop && !closing)
            MessageBox(hmain, t, "WinWeb", MB_OK | MB_ICONEXCLAMATION);
    }
    in_clear();
}

static void refresh_later(void)
{
    int seconds;
    const char *url = page_refresh(now, &seconds);
    if (url && refreshes < MAX_REFRESHES && !stop)
        SetTimer(hmain, 1, (UINT)(seconds < 1 ? 100 : seconds > 60 ? 60000 : seconds * 1000), NULL);
}

static void load(void)                  /* what is wanted */
{
    struct wish w = wanted;
    memset(&wanted, 0, sizeof(wanted));
    stop = false;
    if (w.how == CONNECT) {
        if (connect_wifi())
            say("Connected.");
        pictures_stopped = false;
    } else if (!w.url || w.how >= visit_count) {
        /* there was no memory for it, or the page that came first has ended
         * the way forward */
    } else if (w.how == SAVE) {
        save(&w);
    } else {
        visit *const v = w.how >= 0 ? visits[w.how] : NULL;
        editor_close(true);
        place_keep();
        const bool known = v && v->id == now_id;
        if (now && (known || (w.how == NEW && !w.body && here >= 0 && w.url[until(w.url, "#")] &&
                              same_document(w.url, here_url())))) {
            /* Another place in the page that is there */
            if (known) {
                here = w.how;
            } else {
                const int from = here;
                visit_new(w.url, NULL, now_id);
                if (here != from || visit_count == MAX_VISITS)
                    put(visits[here]->title, sizeof(visits[here]->title), page_title(now));
            }
            show_address();
            show_title();
            tools_changed();
            page_place(w.how);
        } else {
            const char *body = v ? v->body : w.how == AGAIN && here >= 0 ? visits[here]->body : w.body;
            const copy *c = v ? copy_find(v->id) : NULL;
            int result = DOS_NET_DONE;
            work(true);
            in_clear();
            in.of = &w;
            in.to_page = true;
            in.put = to_page;
            in.limit = COPIES_SIZE;
            in.reload = w.how == AGAIN;
            const HCURSOR old = SetCursor(hourglass);
            if (begins(w.url, SOURCE_OF)) {
                const uint32_t id = v ? v->source_of : here >= 0 ? visits[here]->id : 0;
                c = copy_find(w.how == AGAIN && here >= 0 ? visits[here]->source_of : id);
                if (c)
                    copy_show(c, w.url, KIND_TEXT);
                else
                    show_error("The source of this page is no longer in memory.");
                free(in.data);
                in.data = NULL;
            } else if (c) {
                copy_show(c, w.url, c->kind);
                free(in.kind == KIND_PICTURE ? NULL : in.data);
                if (in.kind != KIND_PICTURE)
                    in.data = NULL;
            } else if (begins(w.url, "about:")) {
                if (page_begin(w.url, KIND_HTML, DOS_NET_UTF8))
                    feed(begins(w.url, "about:keys") ? keys_text : home_text);
            } else if (begins(w.url, "file:")) {
                char path[260];
                file_path(w.url, path, sizeof(path));
                const char *dot = path + strlen(path);
                while (dot > path && *dot != '.' && *dot != '\\')
                    dot--;
                const uint8_t kind = begins(dot, ".htm") || begins(dot, ".xht") ? KIND_HTML :
                                     begins(dot, ".gif") || begins(dot, ".png") || begins(dot, ".jpg") ||
                                     begins(dot, ".jpe") ? KIND_PICTURE : KIND_TEXT;
                HFILE f = _lopen(path, OF_READ);
                if (f != HFILE_ERROR)
                    _lclose(f);
                if (f == HFILE_ERROR)
                    show_error("There is no such file.");
                else if (page_begin(w.url, kind, -1))
                    file_read(w.url);
            } else {
                say("Connecting...");
                if (GetFocus() != haddress)
                    SetWindowText(haddress, w.url);
                result = fetch(w.url, body, "text/html,text/plain,image/png,image/jpeg,image/gif");
            }
            SetCursor(old);
            if (closing) {
                /* no more */
            } else if (in.download) {
                if (!wanted.url) {
                    wish(w.url, w.body, SAVE);
                    w.body = NULL;
                }
            } else if (!in.began && (stop || result == DOS_NET_CANCELLED)) {
                say("Stopped.");
                show_address();
            } else if (!in.began && w.guessed && result == DOS_NET_FAILED) {
                /* Not every server has HTTPS */
                char *url = (char *)malloc(URL_SIZE);
                if (url) {
                    put(url, URL_SIZE, "http");
                    append(url, URL_SIZE, w.url + 5);
                    wish(url, NULL, w.how);
                }
                free(url);
            } else {
                char t[80];
                if (!in.began) {
                    show_error(result == DOS_NET_BUSY ? "Another program has the network." :
                               line.said[0] ? line.said : "There is no answer.");
                } else if (in.began && in.status >= 400 && !in.len) {
                    wsprintf(t, "The server says: error %lu.", (unsigned long)in.status);
                    show_error(t);
                }
                if (in.began) {
                    page_finish();
                    page_place(w.how);
                    if (w.automatic)
                        refreshes++;
                    refresh_later();
                }
                if (!now || page_full(now))
                    say("There is not enough memory for all of this page.");
                else if (!stop && result == DOS_NET_FAILED && line.said[0])
                    say_said();
                else
                    say(stop ? "Stopped." : "Done.");
                /* What the user has stopped stays so */
                pictures_stopped = stop && !wanted.url;
            }
            in_clear();
        }
    }
    free(w.url);
    free(w.body);
}

static void hover_again(void);

static void run(void)
{
    MSG m;
    bool loaded = false, pictures_came = false;
    while (!closing) {
        if (wanted.url || wanted.how == CONNECT) {
            load();                     /* it says how that has ended */
            loaded = true;
            pictures_came = false;
        } else if (picture_next()) {
            pictures_came = true;
        } else {
            if (pictures_came && !pictures_stopped)
                say("Done.");
            if (loaded || pictures_came)
                hover_again();
            loaded = pictures_came = false;
            work(false);
            if (!GetMessage(&m, 0, 0, 0))
                break;
            handle(&m);
        }
    }
}

/* ---------------------------------------------------------------- commands */

static char find_what[80];
static FINDREPLACE fr;

static void find(bool again)
{
    RECT r;
    if (!now || !find_what[0])
        return;
    if (page_find(now, find_what, (fr.Flags & FR_MATCHCASE) != 0, again, at_y, &r))
        reveal(&r);
    else if (!again && page_find(now, find_what, (fr.Flags & FR_MATCHCASE) != 0, false, 0, &r))
        reveal(&r);
    else
        MessageBox(hfind ? hfind : hmain, again ? "There is no other place with this text." :
                   "The text is not on this page.", "WinWeb", MB_OK | MB_ICONINFORMATION);
    InvalidateRect(hview, NULL, FALSE);
}

static void to_clipboard(const char *t)
{
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, (DWORD)strlen(t) + 1);
    if (!g)
        return;
    strcpy((char *)GlobalLock(g), t);
    GlobalUnlock(g);
    if (!OpenClipboard(hmain)) {
        GlobalFree(g);
        return;
    }
    EmptyClipboard();
    SetClipboardData(CF_TEXT, g);
    CloseClipboard();
}

static void open_file(void)
{
    char name[128] = "";
    OPENFILENAME o;
    memset(&o, 0, sizeof(o));
    o.lStructSize = sizeof(o);
    o.hwndOwner = hmain;
    o.hInstance = hinst;
    o.lpstrFilter = "Web Pages (*.HTM)\0*.htm\0Pictures (*.GIF;*.PNG;*.JPG)\0*.gif;*.png;*.jpg\0"
                    "All Files (*.*)\0*.*\0";
    o.nFilterIndex = 1;
    o.lpstrFile = name;
    o.nMaxFile = sizeof(name);
    o.Flags = OFN_HIDEREADONLY | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (GetOpenFileName(&o))
        go_typed(name);
}

/* ---- bookmarks: WINWEB.INI, [Bookmarks], 1=title|address ---- */

static int mark_count;

static bool mark_get(int i, char *to, uint32_t size)
{
    char key[8];
    wsprintf(key, "%d", i + 1);
    return GetPrivateProfileString("Bookmarks", key, "", to, (int)size, INI) > 0;
}

static void mark_put(int i, const char *t)
{
    char key[8];
    wsprintf(key, "%d", i + 1);
    WritePrivateProfileString("Bookmarks", key, t, INI);
}

static void marks_show(void)
{
    char *t = (char *)malloc(URL_SIZE);
    for (int i = 0; i < mark_count; i++)
        DeleteMenu(marks_menu, (UINT)(IDM_MARK + i), MF_BYCOMMAND);
    mark_count = 0;
    while (t && mark_count < MAX_MARKS && mark_get(mark_count, t, URL_SIZE)) {
        t[until(t, "|")] = 0;
        if (strlen(t) > 48)
            t[48] = 0;
        AppendMenu(marks_menu, MF_STRING, (UINT)(IDM_MARK + mark_count), t);
        mark_count++;
    }
    free(t);
}

static void mark_add(void)
{
    char *t = here >= 0 ? (char *)malloc(URL_SIZE) : NULL;
    if (!t)
        return;
    if (mark_count >= MAX_MARKS) {
        MessageBox(hmain, "There are too many bookmarks. Remove some of them first.", "WinWeb",
                   MB_OK | MB_ICONEXCLAMATION);
    } else {
        put(t, 64, visits[here]->title[0] ? visits[here]->title : here_url());
        for (char *c = t; *c; c++)
            if (*c == '|' || *c == '&' || *c == '"' || (uint8_t)*c < ' ')
                *c = ' ';
        append(t, URL_SIZE, "|");
        append(t, URL_SIZE, here_url());
        mark_put(mark_count, t);
        marks_show();
        say("The page is among the bookmarks now.");
    }
    free(t);
}

static void mark_open(int i)
{
    char *t = (char *)malloc(URL_SIZE);
    if (t && mark_get(i, t, URL_SIZE) && t[until(t, "|")])
        go(t + until(t, "|") + 1, NULL, NEW);
    free(t);
}

static void mark_remove(int i)
{
    char *t = (char *)malloc(URL_SIZE);
    for (; t && i < mark_count; i++)
        mark_put(i, i + 1 < mark_count && mark_get(i + 1, t, URL_SIZE) ? t : NULL);
    free(t);
    marks_show();
}

enum { IDC_MARKS = 300, IDC_GO, IDC_REMOVE };

static BOOL CALLBACK MarksProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    const HWND list = GetDlgItem(dlg, IDC_MARKS);
    if (msg == WM_COMMAND) {
        const int i = (int)SendMessage(list, LB_GETCURSEL, 0, 0);
        switch (wp) {
        case IDC_MARKS:
            if (HIWORD(lp) != LBN_DBLCLK)
                return FALSE;
            /* fall through */
        case IDC_GO:
        case IDOK:
            if (i >= 0)
                mark_open(i);
            EndDialog(dlg, IDOK);
            return TRUE;
        case IDC_REMOVE:
            if (i >= 0)
                mark_remove(i);
            break;
        case IDCANCEL:
            EndDialog(dlg, IDCANCEL);
            return TRUE;
        default:
            return FALSE;
        }
    } else if (msg != WM_INITDIALOG) {
        return FALSE;
    }
    char *t = (char *)malloc(URL_SIZE);
    SendMessage(list, LB_RESETCONTENT, 0, 0);
    for (int i = 0; t && i < mark_count && mark_get(i, t, URL_SIZE); i++) {
        t[until(t, "|")] = 0;
        SendMessage(list, LB_ADDSTRING, 0, (LPARAM)(LPCSTR)t);
    }
    free(t);
    return TRUE;
}

static void marks_edit(void)
{
    static const DLGTEMPLATE_N tpl = {
        WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME, 4, 30, 20, 220, 120,
        NULL, NULL, "Bookmarks", 0, NULL,
    };
    static const DLGITEM_N items[] = {
        { 6, 6, 156, 108, IDC_MARKS, LBS_NOTIFY | WS_VSCROLL | WS_BORDER | WS_TABSTOP | WS_VISIBLE,
          "LISTBOX", "" },
        { 168, 6, 46, 14, IDC_GO, BS_DEFPUSHBUTTON | WS_TABSTOP | WS_VISIBLE, "BUTTON", "&Open" },
        { 168, 24, 46, 14, IDC_REMOVE, BS_PUSHBUTTON | WS_TABSTOP | WS_VISIBLE, "BUTTON", "&Remove" },
        { 168, 42, 46, 14, IDCANCEL, BS_PUSHBUTTON | WS_TABSTOP | WS_VISIBLE, "BUTTON", "Close" },
        { 0, 0, 0, 0, -1, 0, "STATIC", "" },
    };
    DialogBoxIndirectN(hinst, &tpl, items, hmain, MarksProc);
}

/* ---- the menu ---- */

static target menu_target;              /* what the right button was over */

static void set_number(const char *key, int v)
{
    char t[12];
    wsprintf(t, "%d", v);
    WritePrivateProfileString("Settings", key, t, INI);
}

static void set_text_size(int size)
{
    text_size = size;
    set_number("TextSize", size);
    editor_close(true);
    page_fonts(size);
    show();
}

static void link_wish(const char *address, int how)
{
    char *url = (char *)malloc(URL_SIZE);
    if (url && resolve(url, base_url(), address)) {
        if (how == IDM_LINK_COPY)
            to_clipboard(url);
        else
            wish(url, NULL, how);
    }
    free(url);
}

static void command(int id)
{
    if (id >= IDM_MARK && id < IDM_MARK + MAX_MARKS) {
        mark_open(id - IDM_MARK);
        return;
    }
    switch (id) {
    case IDM_OPEN:
        open_file();
        break;
    case IDM_SAVE:
        if (here >= 0)
            wish(here_url(), visits[here]->body ? copy_text(visits[here]->body) : NULL, SAVE);
        break;
    case IDM_SOURCE:
        if (here >= 0 && !begins(here_url(), SOURCE_OF)) {
            char *url = (char *)malloc(URL_SIZE);
            if (url) {
                put(url, URL_SIZE, SOURCE_OF);
                append(url, URL_SIZE, here_url());
                url[until(url, "#")] = 0;
                wish(url, NULL, NEW);
            }
            free(url);
        }
        break;
    case IDM_CONNECT:
        wish("", NULL, CONNECT);
        break;
    case IDM_EXIT:
        SendMessage(hmain, WM_CLOSE, 0, 0);
        break;
    case IDM_COPY:
        if (heditor || GetFocus() == haddress) {
            SendMessage(GetFocus(), WM_COPY, 0, 0);
        } else if (now) {
            char *t = page_text(now);
            if (t) {
                to_clipboard(t);
                say("The text of the page is in the Clipboard.");
            }
            free(t);
        }
        break;
    case IDM_FIND:
        if (hfind) {
            SetFocus(hfind);
            break;
        }
        fr.lStructSize = sizeof(fr);
        fr.hwndOwner = hmain;
        fr.hInstance = hinst;
        fr.Flags = (fr.Flags & FR_MATCHCASE) | FR_DOWN | FR_HIDEUPDOWN | FR_HIDEWHOLEWORD;
        fr.lpstrFindWhat = find_what;
        fr.wFindWhatLen = sizeof(find_what);
        hfind = FindText(&fr);
        if (hfind) {                    /* where it hides little */
            RECT r, own;
            GetWindowRect(hmain, &own);
            GetWindowRect(hfind, &r);
            SetWindowPos(hfind, 0, own.right - (r.right - r.left) - 8,
                         own.bottom - (r.bottom - r.top) - 8, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
        }
        break;
    case IDM_FIND_NEXT:
        if (find_what[0])
            find(true);
        else
            command(IDM_FIND);
        break;
    case IDM_BACK:
        go_back(-1);
        break;
    case IDM_FORWARD:
        go_back(1);
        break;
    case IDM_HOME:
        go_home();
        break;
    case IDM_STOP:
        KillTimer(hmain, 1);
        stop = true;
        break;
    case IDM_RELOAD:
        if (here >= 0 && (!visits[here]->body ||
                          MessageBox(hmain, "This page is the answer to a form. Send the form again?",
                                     "WinWeb", MB_YESNO | MB_ICONQUESTION) == IDYES))
            wish(here_url(), NULL, AGAIN);
        break;
    case IDM_SMALL:
    case IDM_MEDIUM:
    case IDM_LARGE:
        set_text_size(id - IDM_SMALL);
        break;
    case IDM_PICTURES:
        pictures_on = !pictures_on;
        set_number("Pictures", pictures_on);
        if (pictures_on) {
            pictures_stopped = false;
            pictures_want();
        } else {
            pictures_stopped = true;
            stop = stop || (working && line.pictures);
        }
        break;
    case IDM_SET_HOME:
        if (here >= 0)
            WritePrivateProfileString("Settings", "Home", here_url(), INI);
        break;
    case IDM_ADD_MARK:
        mark_add();
        break;
    case IDM_EDIT_MARKS:
        marks_edit();
        break;
    case IDM_KEYS:
        wish("about:keys", NULL, NEW);
        break;
    case IDM_ABOUT:
        MessageBox(hmain, "WinWeb\nNative Windows 3.x API for murm386.\n\n"
                          "HTML with tables and forms; GIF, PNG and JPEG.\n"
                          "HTTP and HTTPS through the modem.",
                   "About WinWeb", MB_OK | MB_ICONINFORMATION);
        break;
    case IDM_ADDRESS:
        SetFocus(haddress);
        SendMessage(haddress, EM_SETSEL, 0, MAKELPARAM(0, -1));
        break;
    case IDM_LINK_OPEN:
        if (menu_target.link)
            go(link_address(menu_target.link), NULL, NEW);
        break;
    case IDM_LINK_SAVE:
        if (menu_target.link)
            link_wish(link_address(menu_target.link), SAVE);
        break;
    case IDM_LINK_COPY:
        if (menu_target.link)
            link_wish(link_address(menu_target.link), IDM_LINK_COPY);
        break;
    case IDM_PICTURE_SHOW:
        if (menu_target.image)
            go(image_address(menu_target.image), NULL, NEW);
        break;
    case IDM_PICTURE_SAVE:
        if (menu_target.image)
            link_wish(image_address(menu_target.image), SAVE);
        break;
    case IDM_PICTURE_COPY:
        if (menu_target.image)
            link_wish(image_address(menu_target.image), IDM_LINK_COPY);
        break;
    default:
        break;
    }
}

/* ----------------------------------------------------- the window of the page */

static void view_paint(HWND h)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    const HPALETTE palette = colours_palette();
    HPALETTE old = 0;
    if (palette) {
        old = SelectPalette(dc, palette, FALSE);
        RealizePalette(dc);
    }
    SetBkColor(dc, now ? page_back(now) : RGB(255, 255, 255));
    ExtTextOut(dc, 0, 0, ETO_OPAQUE, &ps.rcPaint, NULL, 0, NULL);
    if (now)
        page_draw(now, dc, &ps.rcPaint, at_x, at_y);
    if (old)
        SelectPalette(dc, old, TRUE);
    EndPaint(h, &ps);
}

static void view_menu_at(int x, int y)
{
    POINT pt = { x, y };
    HMENU m = CreatePopupMenu();
    if (!now || !page_at(now, x + at_x, y + at_y, &menu_target))
        memset(&menu_target, 0, sizeof(menu_target));
    if (menu_target.link) {
        AppendMenu(m, MF_STRING, IDM_LINK_OPEN, "&Open Link");
        AppendMenu(m, MF_STRING, IDM_LINK_SAVE, "&Save Link As...");
        AppendMenu(m, MF_STRING, IDM_LINK_COPY, "&Copy Link Address");
        AppendMenu(m, MF_SEPARATOR, 0, NULL);
    }
    if (menu_target.image) {
        AppendMenu(m, MF_STRING, IDM_PICTURE_SHOW, "Show &Picture");
        AppendMenu(m, MF_STRING, IDM_PICTURE_SAVE, "Save P&icture As...");
        AppendMenu(m, MF_STRING, IDM_PICTURE_COPY, "Copy Pict&ure Address");
        AppendMenu(m, MF_SEPARATOR, 0, NULL);
    }
    AppendMenu(m, MF_STRING | (here > 0 ? 0 : MF_GRAYED), IDM_BACK, "&Back");
    AppendMenu(m, MF_STRING | (here + 1 < visit_count ? 0 : MF_GRAYED), IDM_FORWARD, "&Forward");
    AppendMenu(m, MF_STRING, IDM_RELOAD, "&Reload");
    AppendMenu(m, MF_SEPARATOR, 0, NULL);
    AppendMenu(m, MF_STRING, IDM_ADD_MARK, "&Add Bookmark");
    AppendMenu(m, MF_STRING, IDM_SOURCE, "&View Source");
    ClientToScreen(hview, &pt);
    TrackPopupMenu(m, TPM_LEFTALIGN | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hmain, NULL);
    DestroyMenu(m);
}

static void view_hover(int x, int y)
{
    target t;
    if (!now || !page_at(now, x + at_x, y + at_y, &t)) {
        SetCursor(arrow);
        say_hover("");
        return;
    }
    if (t.link) {
        char *url = (char *)malloc(URL_SIZE);
        SetCursor(hand);
        if (url)
            say_hover(resolve(url, base_url(), link_address(t.link)) ? url : link_address(t.link));
        free(url);
        return;
    }
    SetCursor(t.field && node_field(t.field)->type >= FIELD_SUBMIT ? hand : arrow);
    say_hover("");
}

/* The page under the mouse is another one */
static void hover_again(void)
{
    POINT pt;
    GetCursorPos(&pt);
    if (WindowFromPoint(pt) != hview)
        return;
    ScreenToClient(hview, &pt);
    view_hover(pt.x, pt.y);
}

static bool view_key(int vk)
{
    const bool shift = GetKeyState(VK_SHIFT) < 0;
    target t;
    switch (vk) {
    case VK_UP:
        scroll_to(at_x, at_y - LINE);
        break;
    case VK_DOWN:
        scroll_to(at_x, at_y + LINE);
        break;
    case VK_LEFT:
        scroll_to(at_x - LINE, at_y);
        break;
    case VK_RIGHT:
        scroll_to(at_x + LINE, at_y);
        break;
    case VK_PRIOR:
        scroll_to(at_x, at_y - view_h + LINE);
        break;
    case VK_NEXT:
        scroll_to(at_x, at_y + view_h - LINE);
        break;
    case VK_SPACE:
        if (now && page_focused(now, &t) && t.field) {
            activate(&t);
            break;
        }
        scroll_to(at_x, shift ? at_y - view_h + LINE : at_y + view_h - LINE);
        break;
    case VK_HOME:
        scroll_to(0, 0);
        break;
    case VK_END:
        scroll_to(at_x, most_y());
        break;
    case VK_TAB:
        if (now)
            focus_next(shift ? -1 : 1);
        break;
    case VK_RETURN:
        if (now && page_focused(now, &t))
            activate(&t);
        break;
    case VK_BACK:
        go_back(shift ? 1 : -1);
        break;
    case VK_ESCAPE:
        command(IDM_STOP);
        break;
    default:
        return false;
    }
    return true;
}

static LRESULT CALLBACK ViewProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    static target pressed;
    static bool is_pressed;
    const int x = (int16_t)LOWORD(lp), y = (int16_t)HIWORD(lp);
    target t;
    switch (msg) {
    case WM_ERASEBKGND:
        return TRUE;
    case WM_PAINT:
        view_paint(h);
        return 0;
    case WM_SIZE:
        view_h = y;
        return 0;
    case WM_VSCROLL:
        switch (wp) {
        case SB_LINEUP:         scroll_to(at_x, at_y - LINE); break;
        case SB_LINEDOWN:       scroll_to(at_x, at_y + LINE); break;
        case SB_PAGEUP:         scroll_to(at_x, at_y - view_h + LINE); break;
        case SB_PAGEDOWN:       scroll_to(at_x, at_y + view_h - LINE); break;
        case SB_THUMBTRACK:
        case SB_THUMBPOSITION:  scroll_to(at_x, (int16_t)LOWORD(lp) * unit); break;
        case SB_TOP:            scroll_to(at_x, 0); break;
        case SB_BOTTOM:         scroll_to(at_x, most_y()); break;
        default: break;
        }
        return 0;
    case WM_HSCROLL:
        switch (wp) {
        case SB_LINEUP:         scroll_to(at_x - LINE, at_y); break;
        case SB_LINEDOWN:       scroll_to(at_x + LINE, at_y); break;
        case SB_PAGEUP:         scroll_to(at_x - view_w + LINE, at_y); break;
        case SB_PAGEDOWN:       scroll_to(at_x + view_w - LINE, at_y); break;
        case SB_THUMBTRACK:
        case SB_THUMBPOSITION:  scroll_to((int16_t)LOWORD(lp), at_y); break;
        default: break;
        }
        return 0;
    case WM_KEYDOWN:
        if (view_key((int)wp))
            return 0;
        break;
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT && (HWND)wp == h)
            return TRUE;                /* WM_MOUSEMOVE sets it */
        break;
    case WM_MOUSEMOVE:
        view_hover(x, y);
        return 0;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
        editor_close(true);
        SetFocus(h);
        is_pressed = now && page_at(now, x + at_x, y + at_y, &pressed);
        return 0;
    case WM_LBUTTONUP:
        /* Both on the same one; `pressed` is only compared, the page may have
         * gone meanwhile */
        if (is_pressed && now && page_at(now, x + at_x, y + at_y, &t) && t.link == pressed.link &&
            t.field == pressed.field)
            activate(&t);
        is_pressed = false;
        return 0;
    case WM_RBUTTONUP:
        editor_close(true);
        view_menu_at(x, y);
        return 0;
    case WM_COMMAND:
        if ((heditor && (HWND)LOWORD(lp) == heditor && HIWORD(lp) == EN_KILLFOCUS) ||
            (hchoices && (HWND)LOWORD(lp) == hchoices && HIWORD(lp) == LBN_KILLFOCUS))
            PostMessage(h, WM_USER, wp, lp);            /* it is still busy */
        else if (hchoices && (HWND)LOWORD(lp) == hchoices && HIWORD(lp) == LBN_SELCHANGE &&
                 edited && !node_field(edited)->many && !choosing)
            PostMessage(h, WM_USER, wp, lp);
        return 0;
    case WM_USER:
        editor_close(true);
        return 0;
    default:
        break;
    }
    return DefWindowProc(h, msg, wp, lp);
}

/* ------------------------------------------------------------- keys elsewhere */

/* What the fields do not know themselves. True: it is done. */
static bool field_key(HWND h, int vk)
{
    if (h == haddress) {
        if (vk == VK_RETURN) {
            char *t = (char *)malloc(URL_SIZE);
            if (t) {
                GetWindowText(h, t, URL_SIZE);
                SetFocus(hview);
                go_typed(t);
            }
            free(t);
        } else if (vk == VK_ESCAPE) {
            SetFocus(hview);
            show_address();
            command(IDM_STOP);
        } else if (vk == VK_TAB) {
            SetFocus(hview);
        } else {
            return false;
        }
        return true;
    }
    if (!edited || (h != heditor && h != hchoices))
        return false;
    field *const f = node_field(edited);
    if (vk == VK_TAB) {
        focus_next(GetKeyState(VK_SHIFT) < 0 ? -1 : 1);
    } else if (vk == VK_ESCAPE) {
        editor_close(false);
    } else if (vk == VK_RETURN && f->type != FIELD_AREA) {
        editor_close(true);
        if (h != 0 && f->type != FIELD_SELECT)
            submit(f->form, NULL);
    } else {
        /* The arrows in a list do not choose yet */
        choosing = h == hchoices;
        return false;
    }
    return true;
}

static void handle(MSG *m)
{
    if (hfind && IsDialogMessage(hfind, m))
        return;
    choosing = false;
    if (m->message == WM_LBUTTONDOWN && m->hwnd == haddress && GetFocus() != haddress) {
        command(IDM_ADDRESS);           /* all of it: usually another one comes */
        return;
    }
    if (m->message == WM_KEYDOWN && field_key(m->hwnd, (int)m->wParam))
        return;
    if (TranslateAccelerator(hmain, keys, m))
        return;
    TranslateMessage(m);
    DispatchMessage(m);
}

/* ----------------------------------------------------------- the main window */

static void box(HDC dc, int x, int y, int w, int h, int colour)
{
    const RECT r = { x, y, x + w, y + h };
    SetBkColor(dc, GetSysColor(colour));
    ExtTextOut(dc, x, y, ETO_OPAQUE, &r, NULL, 0, NULL);
}

/* 16 x 16; '#' black, '.' white */
static const char *const signs[5][16] = {
    { "                ", "       #        ", "      ##        ", "     ###        ",
      "    ####        ", "   #############", "  ##############", " ###############",
      " ###############", "  ##############", "   #############", "    ####        ",
      "     ###        ", "      ##        ", "       #        ", "                " },
    { "                ", "        #       ", "        ##      ", "        ###     ",
      "        ####    ", "#############   ", "##############  ", "############### ",
      "############### ", "##############  ", "#############   ", "        ####    ",
      "        ###     ", "        ##      ", "        #       ", "                " },
    { "                ", "     #####   #  ", "   ##     ## #  ", "  #         ##  ",
      " #        ####  ", " #              ", " #              ", "                ",
      "                ", "              # ", "              # ", "  ####        # ",
      "  ##         #  ", "  # ##     ##   ", "  #   #####     ", "                " },
    { "                ", " ##          ## ", " ###        ### ", "  ###      ###  ",
      "   ###    ###   ", "    ###  ###    ", "     ######     ", "      ####      ",
      "      ####      ", "     ######     ", "    ###  ###    ", "   ###    ###   ",
      "  ###      ###  ", " ###        ### ", " ##          ## ", "                " },
    { "       ##       ", "      ####  ##  ", "     ##..## ##  ", "    ##....####  ",
      "   ##......###  ", "  ##........##  ", " ##..........## ", "##............##",
      "  #..........#  ", "  #..........#  ", "  #...####...#  ", "  #...#..#...#  ",
      "  #...#..#...#  ", "  #...#..#...#  ", "  ############  ", "                " }
};

static int button_down = -1;            /* the one that is pressed */
static bool button_in;                  /* with the mouse on it */

static int button_command(int i)
{
    static const int ids[4] = { IDM_BACK, IDM_FORWARD, IDM_RELOAD, IDM_HOME };
    return i == 2 && working ? IDM_STOP : ids[i];
}

static int button_at(int x, int y)
{
    return y >= 3 && y < 3 + BUTTON && x >= 4 && x < 4 + 4 * BUTTON ? (x - 4) / BUTTON : -1;
}

static bool button_works(int i)
{
    return i == 0 ? here > 0 : i == 1 ? here + 1 < visit_count : true;
}

static void main_paint(HWND h)
{
    PAINTSTRUCT ps;
    RECT r;
    HDC dc = BeginPaint(h, &ps);
    GetClientRect(h, &r);
    box(dc, 0, 0, r.right, TOOLS - 1, COLOR_BTNFACE);
    box(dc, 0, TOOLS - 1, r.right, 1, COLOR_WINDOWFRAME);
    for (int i = 0; i < 4; i++) {
        const int x = 4 + i * BUTTON, y = 3, down = i == button_down && button_in;
        const int w = BUTTON - 1;
        box(dc, x, y, w, 1, down ? COLOR_BTNSHADOW : COLOR_BTNHIGHLIGHT);
        box(dc, x, y, 1, w, down ? COLOR_BTNSHADOW : COLOR_BTNHIGHLIGHT);
        box(dc, x, y + w - 1, w, 1, down ? COLOR_BTNHIGHLIGHT : COLOR_BTNSHADOW);
        box(dc, x + w - 1, y, 1, w, down ? COLOR_BTNHIGHLIGHT : COLOR_BTNSHADOW);
        const char *const *sign = signs[i == 2 && working ? 3 : i == 3 ? 4 : i];
        const int colour = button_works(i) ? COLOR_BTNTEXT : COLOR_BTNSHADOW;
        for (int row = 0; row < 16; row++)
            for (int from = 0, to; from < 16; from = to) {
                for (to = from + 1; to < 16 && sign[row][to] == sign[row][from]; to++) {}
                if (sign[row][from] != ' ')
                    box(dc, x + 4 + from + down, y + 4 + row + down, to - from, 1,
                        sign[row][from] == '.' ? COLOR_BTNHIGHLIGHT : colour);
            }
    }
    const int top = r.bottom - line_height;
    const HGDIOBJ old = SelectObject(dc, small_font);
    const char *t = hover[0] ? hover : status;
    RECT text = { 0, top + 1, r.right, r.bottom };
    box(dc, 0, top, r.right, 1, COLOR_WINDOWFRAME);
    SetBkColor(dc, GetSysColor(COLOR_BTNFACE));
    SetTextColor(dc, GetSysColor(COLOR_BTNTEXT));
    ExtTextOut(dc, 6, top + 3, ETO_OPAQUE | ETO_CLIPPED, &text, t, (UINT)strlen(t), NULL);
    SelectObject(dc, old);
    EndPaint(h, &ps);
}

static void main_size(int w, int h)
{
    const int left = 4 + 4 * BUTTON + 6, height = h - TOOLS - line_height;
    const int width = w - GetSystemMetrics(SM_CXVSCROLL);
    MoveWindow(haddress, left, 4, w - left - 4 > 0 ? w - left - 4 : 0, TOOLS - 9, TRUE);
    MoveWindow(hview, 0, TOOLS, w, height > 0 ? height : 0, TRUE);
    InvalidateRect(hmain, NULL, FALSE);
    if (w && width != view_w) {         /* always with room for the scroll bar */
        view_w = width;
        show();
    }
}

static LRESULT CALLBACK MainProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == find_message && find_message) {
        if (fr.Flags & FR_DIALOGTERM)
            hfind = 0;
        else if (fr.Flags & FR_FINDNEXT)
            find(true);
        return 0;
    }
    switch (msg) {
    case WM_ERASEBKGND:
        return TRUE;
    case WM_PAINT:
        main_paint(h);
        return 0;
    case WM_SIZE:
        if (hview && wp != SIZE_MINIMIZED)
            main_size(LOWORD(lp), HIWORD(lp));
        return 0;
    case WM_SETFOCUS:
        SetFocus(hview);
        return 0;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
        button_down = button_at((int16_t)LOWORD(lp), (int16_t)HIWORD(lp));
        if (button_down >= 0 && button_works(button_down)) {
            button_in = true;
            SetCapture(h);
            tools_changed();
        } else {
            button_down = -1;
        }
        return 0;
    case WM_MOUSEMOVE:
        if (button_down >= 0) {
            const bool on = button_at((int16_t)LOWORD(lp), (int16_t)HIWORD(lp)) == button_down;
            if (on != button_in) {
                button_in = on;
                tools_changed();
            }
        } else if (hover[0]) {
            say_hover("");
        }
        return 0;
    case WM_LBUTTONUP:
        if (button_down >= 0) {
            const int i = button_down;
            const bool on = button_in;
            button_down = -1;
            ReleaseCapture();
            tools_changed();
            if (on)
                command(button_command(i));
        }
        return 0;
    case WM_COMMAND:
        if (wp >= IDM_OPEN)
            command((int)wp);
        return 0;
    case WM_INITMENUPOPUP: {
        const HMENU m = (HMENU)wp;
        EnableMenuItem(m, IDM_BACK, here > 0 ? MF_ENABLED : MF_GRAYED);
        EnableMenuItem(m, IDM_FORWARD, here + 1 < visit_count ? MF_ENABLED : MF_GRAYED);
        EnableMenuItem(m, IDM_STOP, working ? MF_ENABLED : MF_GRAYED);
        CheckMenuItem(m, IDM_PICTURES, pictures_on ? MF_CHECKED : MF_UNCHECKED);
        for (int i = 0; i < 3; i++)
            CheckMenuItem(m, (UINT)(IDM_SMALL + i), i == text_size ? MF_CHECKED : MF_UNCHECKED);
        return 0;
    }
    case WM_TIMER:
        KillTimer(h, 1);
        if (now && !working) {
            int seconds;
            const char *url = page_refresh(now, &seconds);
            const int count = refreshes;
            if (url && go(url, NULL, NEW)) {
                wanted.automatic = true;
                refreshes = count;
            }
        }
        return 0;
    case WM_ACTIVATE:                   /* another program may have had its palette */
        if (wp && colours_palette())
            InvalidateRect(hview, NULL, FALSE);
        break;
    case WM_CLOSE:                      /* run() ends, WinMain does the rest */
        closing = true;
        PostMessage(h, WM_NULL, 0, 0);
        return 0;
    case WM_ENDSESSION:
        if (wp && line.open && !working) {
            net->close(&host);
            line.open = false;
        }
        return 0;
    default:
        break;
    }
    return DefWindowProc(h, msg, wp, lp);
}

/* ------------------------------------------------------------------ the start */

static HCURSOR hand_cursor(void)
{
    static const char *const rows[22] = {
        "     ##          ", "    #..#         ", "    #..#         ", "    #..#         ",
        "    #..#         ", "    #..###       ", "    #..#..###    ", "    #..#..#..##  ",
        "    #..#..#..#.# ", "### #..#..#..#..#", "#..##........#..#", "#...#...........#",
        " #..#...........#", "  #.#...........#", "  #.............#", "   #............#",
        "   #...........# ", "    #..........# ", "    #..........# ", "     #........#  ",
        "     #........#  ", "     ##########  "
    };
    uint8_t and_bits[128], xor_bits[128];
    memset(and_bits, 0xFF, sizeof(and_bits));
    memset(xor_bits, 0, sizeof(xor_bits));
    for (int y = 0; y < 22; y++)
        for (int x = 0; rows[y][x]; x++) {
            if (rows[y][x] != ' ')
                and_bits[y * 4 + x / 8] &= (uint8_t)~(0x80 >> (x & 7));
            if (rows[y][x] == '.')
                xor_bits[y * 4 + x / 8] |= (uint8_t)(0x80 >> (x & 7));
        }
    return CreateCursor(hinst, 5, 0, 32, 32, and_bits, xor_bits);
}

static HMENU popup(HMENU menu, const char *name)
{
    HMENU m = CreatePopupMenu();
    AppendMenu(menu, MF_POPUP, (UINT)m, name);
    return m;
}

static void menu_make(void)
{
    bar = CreateMenu();
    HMENU m = popup(bar, "&File");
    AppendMenu(m, MF_STRING, IDM_OPEN, "&Open File...\tCtrl+O");
    AppendMenu(m, MF_STRING, IDM_SAVE, "&Save As...\tCtrl+S");
    AppendMenu(m, MF_SEPARATOR, 0, NULL);
    AppendMenu(m, MF_STRING, IDM_CONNECT, "&Connect to Wi-Fi");
    AppendMenu(m, MF_SEPARATOR, 0, NULL);
    AppendMenu(m, MF_STRING, IDM_EXIT, "E&xit");
    m = popup(bar, "&Edit");
    AppendMenu(m, MF_STRING, IDM_COPY, "&Copy Text\tCtrl+C");
    AppendMenu(m, MF_SEPARATOR, 0, NULL);
    AppendMenu(m, MF_STRING, IDM_FIND, "&Find...\tCtrl+F");
    AppendMenu(m, MF_STRING, IDM_FIND_NEXT, "Find &Next\tF3");
    m = popup(bar, "&View");
    AppendMenu(m, MF_STRING, IDM_RELOAD, "&Reload\tF5");
    AppendMenu(m, MF_STRING, IDM_STOP, "&Stop\tEsc");
    AppendMenu(m, MF_SEPARATOR, 0, NULL);
    AppendMenu(m, MF_STRING, IDM_SMALL, "S&mall Text");
    AppendMenu(m, MF_STRING, IDM_MEDIUM, "M&edium Text");
    AppendMenu(m, MF_STRING, IDM_LARGE, "&Large Text");
    AppendMenu(m, MF_SEPARATOR, 0, NULL);
    AppendMenu(m, MF_STRING, IDM_PICTURES, "Load &Pictures");
    AppendMenu(m, MF_STRING, IDM_SOURCE, "S&ource");
    m = popup(bar, "&Go");
    AppendMenu(m, MF_STRING, IDM_BACK, "&Back\tAlt+Left");
    AppendMenu(m, MF_STRING, IDM_FORWARD, "&Forward\tAlt+Right");
    AppendMenu(m, MF_STRING, IDM_HOME, "&Home Page");
    AppendMenu(m, MF_STRING, IDM_ADDRESS, "&Address\tF6");
    AppendMenu(m, MF_SEPARATOR, 0, NULL);
    AppendMenu(m, MF_STRING, IDM_SET_HOME, "&Use This Page as Home Page");
    marks_menu = popup(bar, "&Bookmarks");
    AppendMenu(marks_menu, MF_STRING, IDM_ADD_MARK, "&Add This Page\tCtrl+D");
    AppendMenu(marks_menu, MF_STRING, IDM_EDIT_MARKS, "&Edit...");
    AppendMenu(marks_menu, MF_SEPARATOR, 0, NULL);
    m = popup(bar, "&Help");
    AppendMenu(m, MF_STRING, IDM_KEYS, "&Keys");
    AppendMenu(m, MF_SEPARATOR, 0, NULL);
    AppendMenu(m, MF_STRING, IDM_ABOUT, "&About WinWeb...");
}

int PASCAL WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show_how)
{
    static const ACCEL_N accelerators[] = {
        { FVIRTKEY, VK_F3, IDM_FIND_NEXT }, { FVIRTKEY, VK_F5, IDM_RELOAD },
        { FVIRTKEY, VK_F6, IDM_ADDRESS }, { FVIRTKEY | FCONTROL, 'O', IDM_OPEN },
        { FVIRTKEY | FCONTROL, 'S', IDM_SAVE }, { FVIRTKEY | FCONTROL, 'F', IDM_FIND },
        { FVIRTKEY | FCONTROL, 'D', IDM_ADD_MARK }, { FVIRTKEY | FCONTROL, 'L', IDM_ADDRESS },
        { FVIRTKEY | FCONTROL, 'R', IDM_RELOAD }, { FVIRTKEY | FCONTROL, 'C', IDM_COPY },
        { FVIRTKEY | FALT, VK_LEFT, IDM_BACK }, { FVIRTKEY | FALT, VK_RIGHT, IDM_FORWARD }
    };
    WNDCLASS wc;
    TEXTMETRIC tm;
    (void)prev;
    hinst = inst;
    net = dos_net();                    /* its reader of tags is needed for files, too */
    if (!net) {
        MessageBox(0, "The firmware of murm386 is too old for WinWeb, or has been built without "
                      "the modem: it has no network functions.", "WinWeb", MB_OK | MB_ICONSTOP);
        return 1;
    }
    work_goes_on = goes_on;
    find_message = RegisterWindowMessage(FINDMSGSTRING);
    arrow = LoadCursor(0, IDC_ARROW);
    hourglass = LoadCursor(0, IDC_WAIT);
    hand = hand_cursor();
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = MainProc;
    wc.hInstance = inst;
    wc.hIcon = LoadIcon(inst, MAKEINTRESOURCE(1));
    wc.hCursor = arrow;
    wc.lpszClassName = "WinWeb";
    RegisterClass(&wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = ViewProc;
    wc.hIcon = 0;
    wc.hCursor = 0;
    wc.lpszClassName = "WinWebView";
    RegisterClass(&wc);
    menu_make();
    keys = CreateAcceleratorTableN(accelerators, sizeof(accelerators) / sizeof(accelerators[0]));

    text_size = (int)GetPrivateProfileInt("Settings", "TextSize", FONT_MEDIUM, INI);
    text_size = text_size > FONT_LARGE ? FONT_MEDIUM : text_size;
    pictures_on = GetPrivateProfileInt("Settings", "Pictures", 1, INI) != 0;
    page_fonts(text_size);

    small_font = (HFONT)GetStockObject(ANSI_VAR_FONT);
    HDC dc = GetDC(0);
    const HGDIOBJ old = SelectObject(dc, small_font);
    GetTextMetrics(dc, &tm);
    SelectObject(dc, old);
    colours_make(dc);
    ReleaseDC(0, dc);
    line_height = tm.tmHeight + 6;

    const int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
    hmain = CreateWindow("WinWeb", "WinWeb", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, sw / 32, sh / 32,
                         sw * 15 / 16, sh * 7 / 8, 0, bar, inst, NULL);
    if (!hmain)
        return 1;
    haddress = CreateWindow("EDIT", "", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_LEFT | ES_AUTOHSCROLL,
                            0, 0, 0, 0, hmain, (HMENU)ID_ADDRESS, inst, NULL);
    SendMessage(haddress, EM_LIMITTEXT, URL_SIZE - 1, 0);
    hview = CreateWindow("WinWebView", "", WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_HSCROLL |
                         WS_CLIPCHILDREN, 0, 0, 0, 0, hmain, (HMENU)ID_VIEW, inst, NULL);
    SetScrollRange(hview, SB_VERT, 0, 0, FALSE);        /* no page yet */
    SetScrollRange(hview, SB_HORZ, 0, 0, FALSE);
    marks_show();
    ShowWindow(hmain, show_how);
    RECT r;
    GetClientRect(hmain, &r);
    main_size(r.right, r.bottom);
    UpdateWindow(hmain);
    SetFocus(hview);
    while (cmd && *cmd == ' ')
        cmd++;
    if (cmd && *cmd) {
        OFSTRUCT of;
        /* A file in this directory, too */
        if (!has_scheme(cmd) && OpenFile(cmd, &of, OF_EXIST) != HFILE_ERROR)
            go_typed(of.szPathName);
        else
            go_typed(cmd);
    } else {
        go_home();
    }
    if (!wanted.url)
        go_home();
    run();

    ShowWindow(hmain, SW_HIDE);
    if (line.open)
        net->close(&host);
    editor_close(false);
    DestroyWindow(hmain);
    page_free(now);
    now = NULL;
    now_id = 0;
    while (copy_drop() || picture_drop()) {}
    while (visit_count)
        visit_free(visits[--visit_count]);
    while (cookies) {
        cookie *c = cookies;
        cookies = c->next;
        cookie_free(c);
    }
    in_clear();
    free(in.z);
    page_fonts_free();
    if (colours_palette())
        DeleteObject(colours_palette());
    DestroyAcceleratorTableN(keys);
    return 0;
}
