/*
 * winweb.c - WINWEB.EXE, a graphical web browser: its windows, the network,
 * the pages visited.
 *
 *   WINWEB [address or file]
 *
 * One loop, run(), does all that takes long, one thing after another: a page,
 * its style sheets, its scripts, what they ask for, its pictures. While it
 * waits for the network it serves the messages, and what the user does then
 * only leaves a wish (`wanted`) and stops the work. So nothing else calls the
 * network, and no page disappears under a window procedure.
 *
 * Scripts run from that loop, too, or while it waits. The messages are served
 * while a script runs, but what it could get to know of them, keys and clicks,
 * is kept until it has ended: kept[], deliver().
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <stdlib.h>
#include <string.h>
#include "winweb.h"
#include "pool.h"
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
#define TEXTS_SIZE  (1536u * 1024u)     /* style sheets, scripts */
#define MAX_PICTURE (4096u * 1024u)     /* a file */
#define MAX_TEXT    (2048u * 1024u)
#define CACHE_KB    8192                /* on the disk, if WINWEB.INI has no other number */
#define MAX_REFRESHES 5                 /* one after another without the user */
#define MAX_FRAMES  16                  /* of the page and of those in its frames */
#define MAX_NESTED  3                   /* a page in a page in a page */
#define STORE_SIZE  (256u * 1024u)      /* localStorage, sessionStorage of all servers */
#define LOG_SIZE    8192                /* the messages of the page */
#define FIELDS_SIZE 6000                /* of the head of a request */
#ifndef WINAPP_STACK                    /* STACK in CMakeLists.txt */
#define WINAPP_STACK (256u * 1024u)
#endif
#define STACK_LEFT  (WINAPP_STACK / 16 * 5)     /* what is not for scripts: a layout may need it */

/* Seconds without a sign of the server until a request is given up */
#define ANSWER_TIME 30                  /* for the beginning of the answer */
#define DATA_TIME   20                  /* for more of it */
#define LONG_TIME   60                  /* a page, a file to save, the data of a script */
#define SILENT_TIME (5 * 60)            /* so long a server that is silent is not asked again */
#define MAX_SILENT  8
#define NAME_SIZE   44                  /* of a file, of a server, in the status line */

#define TOO_LARGE   "It is too large for the memory."

#define TOOLS       32                  /* the height of the tool bar */
#define BUTTON      26
#define TOOLS_W     (4 * BUTTON + 8)    /* its buttons */
#define LINE        24                  /* what an arrow scrolls */

enum {
    IDM_OPEN = 100, IDM_SAVE, IDM_SOURCE, IDM_CONNECT, IDM_EXIT, IDM_COPY, IDM_FIND, IDM_FIND_NEXT,
    IDM_BACK, IDM_FORWARD, IDM_HOME, IDM_STOP, IDM_RELOAD, IDM_SMALL, IDM_MEDIUM, IDM_LARGE,
    IDM_PICTURES, IDM_SET_HOME, IDM_ADD_MARK, IDM_EDIT_MARKS, IDM_KEYS, IDM_ABOUT, IDM_ADDRESS,
    IDM_LINK_OPEN, IDM_LINK_SAVE, IDM_LINK_COPY, IDM_PICTURE_SHOW, IDM_PICTURE_SAVE,
    IDM_PICTURE_COPY, IDM_STYLES, IDM_SCRIPTS, IDM_MESSAGES, IDM_KEEP, IDM_KEEP_CLEAR,
    IDM_FIELD, IDM_FRAMES, IDM_FRAME_OPEN, IDM_MARK = 200
};

enum { ID_ADDRESS = 1, ID_VIEW, ID_EDITOR, ID_CHOICES };

/* What a wish is for */
enum { NEW = -1, AGAIN = -2, SAVE = -3, CONNECT = -4 };     /* or the index of a visit */

const dos_net_api *net;
int (*work_goes_on)(void);
void (*work_shows)(int percent);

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
static bool pictures_on = true, styles_on = true, scripts_on = true, frames_on = true;
static int bare;                        /* the page on display has too little memory for 1: scripts
                                           and frames, 2: style sheets, too */
static bool memory_told;                /* that some was missing */
static bool no_page;                    /* the page on display says why there is none */
static bool partly;                     /* the rest of the page on display has not come */
#define NO_MEMORY   "There is not enough memory for this page."
static bool keeps_files = true;         /* on the disk, for the next time */
static bool clear_files;                /* the user wants them to go */
static bool rest_stopped;               /* nothing more that belongs to this page */
static int text_size = FONT_MEDIUM;
static uintptr_t stack_end;             /* the lowest address of it that may be used */

/* ----------------------------------------------------------------- strings */

static bool is_blank(char c) { return c == ' ' || (c >= 9 && c <= 13); }

static bool begins(const char *t, const char *with)      /* with: in lower case */
{
    for (; *with; t++, with++)
        if ((*t >= 'A' && *t <= 'Z' ? *t + 0x20 : *t) != *with)
            return false;
    return true;
}

static bool make_room(void);

/* From malloc(), with room made for it */
static void *take(size_t size)
{
    void *at;
    while (!(at = malloc(size)) && make_room()) {}
    if (!at)
        pool_short++;
    return at;
}

static char *copy_text(const char *t)
{
    char *to = (char *)take(strlen(t) + 1);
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

/* ---------------------------------------------------------- the status line */

static char status[160], hover[160];
static uint32_t hover_at;               /* since when it is there */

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

/* A link under the mouse hides it only for a while: something is going on */
static void say(const char *t)
{
    if (!strcmp(status, t))
        return;
    put(status, sizeof(status), t);
    if (hover[0] && GetTickCount() - hover_at > 3000)
        hover[0] = 0;
    if (!hover[0])
        draw_status();
}

/* Straight into the window: it works while a page is being laid out, too, when
 * nothing may be painted of it */
static void status_text(HDC dc, const char *t)
{
    RECT r;
    status_rect(&r);
    const HGDIOBJ old = SelectObject(dc, small_font);
    r.top++;
    SetBkColor(dc, GetSysColor(COLOR_BTNFACE));
    SetTextColor(dc, GetSysColor(COLOR_BTNTEXT));
    ExtTextOut(dc, 6, r.top + 2, ETO_OPAQUE | ETO_CLIPPED, &r, t, (UINT)strlen(t), NULL);
    SelectObject(dc, old);
}

/* What takes long without the network: how far it is, once it has lasted a while */
static struct {
    char what[60];
    uint32_t start, next;
    bool shown;
} job;

static void job_shows(int percent)
{
    char t[80];
    const uint32_t at = GetTickCount();
    if (at - job.start < 400 || (int32_t)(at - job.next) < 0 || IsIconic(hmain))
        return;
    job.next = at + 250;
    job.shown = true;
    wsprintf(t, "%s %d%%...", (LPSTR)job.what, percent > 100 ? 100 : percent);
    HDC dc = GetDC(hmain);
    status_text(dc, t);
    ReleaseDC(hmain, dc);
}

static void job_begin(const char *what)
{
    put(job.what, sizeof(job.what), what);
    job.start = job.next = GetTickCount();
    job.shown = false;
    work_shows = job_shows;
}

static void job_end(void)
{
    RECT r;
    work_shows = NULL;
    if (job.shown) {
        job.shown = false;
        status_rect(&r);
        InvalidateRect(hmain, &r, FALSE);
    }
}

static void say_hover(const char *t)
{
    if (!strncmp(hover, t, sizeof(hover) - 1))
        return;
    put(hover, sizeof(hover), t);
    hover_at = GetTickCount();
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
    char of[40];                        /* what the next file is: "picture 2 of 7" */
    /* The request that is under way */
    bool busy;
    bool asking;                        /* the driver has it */
    bool transfers, answered;           /* the answer has begun; answered: also when it has ended */
    bool part;                          /* of the page: the page can do without it */
    bool modem_busy;                    /* it has not let go of the last connection at once */
    bool cut;                           /* it is given up here; line.said tells why */
    bool head_only;
    char file[NAME_SIZE], site[NAME_SIZE];
    uint32_t next;                      /* when to look at it again */
    uint32_t moved;                     /* when something has come, or the server was asked */
    uint32_t received, length;          /* length: 0, it is not known */
    char referer[200];                  /* for a frame: the page around it, or "" */
    bool with_timers;                   /* those of the page may run meanwhile */
    bool dropped;                       /* the script does not want it any more */
    bool foreign;                       /* another server than the page's: no cookies */
    const char *lines;                  /* a script's: more for the head */
    char *head;                         /* of the answer: "Name: value\n" ... */
    uint32_t head_len, head_room;
    bool heads;                         /* they are wanted */
    int asked;                          /* a script's request that is under way, its number */
    const page *asked_by;               /* NULL: what comes is not for a script */
} line;

/* The last line of what the driver has said */
static void last_said(char *t, uint32_t size)
{
    const char *from = line.said;
    for (const char *c = from; *c; c++)
        if (*c == '\n' && c[1])
            from = c + 1;
    put(t, size, from);
    t[until(t, "\r\n")] = 0;
}

static void say_said(void)
{
    char t[200];
    last_said(t, sizeof(t));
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
    if (line.asking && !line.transfers && find_text(ansi, "still busy"))
        line.modem_busy = true;
    if (strlen(line.said) + strlen(ansi) + 1 < sizeof(line.said))
        append(line.said, sizeof(line.said), ansi);
    say_said();
}

static void put_utf8(char *to, uint32_t size, const char *t);
static int digit(char c);

/* As much of it as the status line has room for: without the middle */
static void name_put(char *to, const char *t)
{
    const uint32_t n = (uint32_t)strlen(t), end = 15;
    put(to, NAME_SIZE, t);
    if (n >= NAME_SIZE) {
        to[NAME_SIZE - end - 4] = 0;
        append(to, NAME_SIZE, "...");
        append(to, NAME_SIZE, t + n - end);
    }
}

/* The file and the server of an address, for the status line. A relative one has
 * only the file. */
static void line_names(const char *url)
{
    char t[200], name[200];
    uint32_t n = 0;
    const char *host = find_text(url, "://");
    host = host ? host + 3 : url;
    const char *const path = host == url ? url : host + until(host, "/?#");
    const uint32_t end = until(path, "?#");
    uint32_t from = end ? end - 1 : 0;  /* a '/' at the end is of the name */
    while (from && path[from - 1] != '/')
        from--;
    for (uint32_t i = from; i < end && n + 1 < sizeof(t); i++) {
        t[n] = path[i];
        if (path[i] == '%' && digit(path[i + 1]) >= 2 && digit(path[i + 2]) >= 0) {
            t[n] = (char)(digit(path[i + 1]) * 16 + digit(path[i + 2]));
            i += 2;
        }
        n++;
    }
    t[n] = 0;
    put_utf8(name, sizeof(name), t);
    name_put(line.file, name[0] && strcmp(name, "/") ? name : line.part ? "/" : "the page");
    n = (uint32_t)(path - host);
    put(t, n + 1 < sizeof(t) ? n + 1 : sizeof(t), host);
    name_put(line.site, t);
}

static void append_size(char *to, uint32_t size, uint32_t n)
{
    char t[20];
    wsprintf(t, n < 10240 ? "%lu bytes" : "%lu KB", (unsigned long)(n < 10240 ? n : n / 1024));
    append(to, size, t);
}

static void say_progress(void)
{
    uint32_t received, speed;
    char t[sizeof(status)], more[60];
    const uint32_t waited = (GetTickCount() - line.moved) / 1000;
    if (!line.transfers) {
        wsprintf(t, "Asking for %s: %s [waiting %lus%s]", (LPSTR)line.file, (LPSTR)line.site, (unsigned long)waited,
                 (LPSTR)(line.modem_busy ? ", the modem was busy" : ""));
        say(t);
        return;
    }
    net->progress(&received, &speed);
    wsprintf(t, "Loading %s: ", (LPSTR)line.file);
    if (line.length) {
        const uint32_t percent = (uint32_t)((uint64_t)received * 100 / line.length);
        wsprintf(more, "%lu%% of ", (unsigned long)(percent > 100 ? 100 : percent));
        append(t, sizeof(t), more);
    }
    append_size(t, sizeof(t), line.length ? line.length : received);
    if (waited > 2) {
        wsprintf(more, " [waiting %lus]", (unsigned long)waited);
        append(t, sizeof(t), more);
    } else if (speed) {
        wsprintf(more, ", %lu.%lu KB/s", (unsigned long)(speed / 1024), (unsigned long)(speed % 1024 * 10 / 1024));
        append(t, sizeof(t), more);
    }
    if (line.of[0]) {
        append(t, sizeof(t), " - ");
        append(t, sizeof(t), line.of);
    }
    say(t);
}

/* The request ends here, but the line is all right: the next one can come */
static void cut(const char *why)
{
    line.cut = true;
    put(line.said, sizeof(line.said), why);
}

/* Too long without a sign of life? The driver itself waits up to a minute for
 * the connection, and half of one for more data. */
static bool gives_up(void)
{
    uint32_t received = 0, speed, limit;
    char t[NAME_SIZE + 60];
    if (line.transfers) {
        net->progress(&received, &speed);
        if (received != line.received) {
            line.received = received;
            line.moved = GetTickCount();
        }
        limit = line.part ? DATA_TIME : LONG_TIME;
    } else {
        limit = (line.part ? ANSWER_TIME : LONG_TIME) + (line.modem_busy ? LONG_TIME : 0);
    }
    if (GetTickCount() - line.moved < limit * 1000)
        return false;
    if (line.transfers)
        wsprintf(t, "%s has sent nothing more for %lu seconds.", (LPSTR)line.site, (unsigned long)limit);
    else
        wsprintf(t, "%s has not answered in %lu seconds.", (LPSTR)line.site, (unsigned long)limit);
    cut(t);
    return true;
}

static void serve(bool timers);
static bool leaves(void);
static void scripts_forget(void);

static int net_wait(void *context)
{
    (void)context;
    const uint32_t start = GetTickCount();
    if (line.asking && (int32_t)(start - line.next) >= 0) {
        line.next = start + 400;
        if (gives_up())
            return 1;
        say_progress();
    }
    if (goes_on())
        return 1;
    serve(line.with_timers);
    const uint32_t end = GetTickCount();
    if (end - start > 200) {            /* a script, a dialog: nobody has listened to the server */
        line.moved += end - start;
        if ((int32_t)(line.moved - end) > 0)
            line.moved = end;
    }
    return stop || closing || line.dropped || leaves();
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
    bool hidden;                        /* HttpOnly: not for scripts */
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
    while (n && is_blank(*t)) {
        t++;
        n--;
    }
    while (n && is_blank(t[n - 1]))
        n--;
    char *to = (char *)malloc(n + 1);
    if (to) {
        memcpy(to, t, n);
        to[n] = 0;
    }
    return to;
}

/* b.com of a.b.com, b.co.uk of a.b.co.uk */
static const char *site_of(const char *name)
{
    const char *part[3] = { name, name, name };         /* where the last ones begin */
    for (const char *t = name; *t; t++)
        if (*t == '.' && t[1]) {
            part[0] = part[1];
            part[1] = part[2];
            part[2] = t + 1;
        }
    if (*part[2] >= '0' && *part[2] <= '9')             /* 192.168.1.1 */
        return name;
    return strlen(part[2]) == 2 && part[2] - part[1] <= 4 ? part[0] : part[1];
}

static bool same_site(const char *a, const char *b)
{
    char one[128], two[128];
    host_of(a, one, sizeof(one));
    host_of(b, two, sizeof(two));
    return !strcmp(site_of(one), site_of(two));
}

/* What stands after "Set-Cookie:", or document.cookie= of a script */
static void cookie_take(const char *url, const char *text, bool script)
{
    char name[128];
    const char *const path = host_of(url, name, sizeof(name));
    if (!path || !name[0])
        return;
    cookie *c = (cookie *)calloc(1, sizeof(cookie));
    if (!c)
        return;
    cookie_count++;
    c->pair = piece(text, until(text, ";"));
    c->exact = true;
    bool dead = false;
    for (text += until(text, ";"); *text == ';'; text += until(text, ";")) {
        for (text++; is_blank(*text); text++) {}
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
        } else if (begins(text, "httponly")) {
            c->hidden = true;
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
    if (!c->pair || !c->host || !c->path || !c->pair[0] || (script && c->hidden)) {
        cookie_free(c);
        return;
    }
    /* It replaces the one of the same name */
    const uint32_t n = until(c->pair, "=") + 1;
    for (cookie **at = &cookies; *at; ) {
        cookie *old = *at;
        if (!strncmp(old->pair, c->pair, n) && !strcmp(old->host, c->host) &&
            !strcmp(old->path, c->path)) {
            if (script && old->hidden) {
                cookie_free(c);
                return;
            }
            *at = old->next;
            cookie_free(old);
        } else {
            at = &old->next;
        }
    }
    if (dead) {
        cookie_free(c);
        return;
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
}

/* "a=b; c=d" of an address: how long */
static uint32_t cookies_of(const char *url, char *to, uint32_t size, bool script)
{
    char name[128];
    uint32_t used = 0;
    const char *const path = host_of(url, name, sizeof(name));
    to[0] = 0;
    for (const cookie *c = path ? cookies : NULL; c; c = c->next) {
        const uint32_t n = (uint32_t)strlen(c->pair);
        if (c->exact ? strcmp(name, c->host) != 0 : !host_in(name, c->host))
            continue;
        if ((c->secure && !begins(url, "https:")) || (script && c->hidden) ||
            (strcmp(c->path, "/") && strncmp(path, c->path, strlen(c->path))) || used + n + 3 > size)
            continue;
        if (used) {
            strcpy(to + used, "; ");
            used += 2;
        }
        strcpy(to + used, c->pair);
        used += n;
    }
    return used;
}

static int net_field(void *context, const char *url, const char *text)
{
    const uint32_t n = (uint32_t)strlen(text);
    static char from[128];              /* a redirection has a head of its own */
    (void)context;
    cache_field(text);
    if (line.heads) {
        if (strncmp(from, url, sizeof(from) - 1)) {
            put(from, sizeof(from), url);
            line.head_len = 0;
        }
        if (line.head_len + n + 2 > line.head_room) {
            char *more = (char *)realloc(line.head, line.head_len + n + 1024);
            if (!more)
                return 1;
            line.head = more;
            line.head_room = line.head_len + n + 1024;
        }
        memcpy(line.head + line.head_len, text, n);
        line.head_len += n;
        line.head[line.head_len++] = '\n';
        line.head[line.head_len] = 0;
    }
    if (!line.foreign && begins(text, "set-cookie:"))
        cookie_take(url, text + 11, false);
    return 1;
}

static const char *net_fields(void *context, const char *url)
{
    static char *fields;
    uint32_t used = 0;
    (void)context;
    line_names(url);                    /* a redirection may lead elsewhere */
    if (!fields && !(fields = (char *)malloc(FIELDS_SIZE)))
        return line.lines;
    if (line.lines && strlen(line.lines) < FIELDS_SIZE - 20) {
        strcpy(fields, line.lines);
        used = (uint32_t)strlen(fields);
    }
    if (line.referer[0] && used + strlen(line.referer) + 20 < FIELDS_SIZE)
        used += (uint32_t)wsprintf(fields + used, "Referer: %s\r\n", (LPSTR)line.referer);
    if (!line.foreign) {
        strcpy(fields + used, "Cookie: ");
        const uint32_t n = cookies_of(url, fields + used + 8, FIELDS_SIZE - used - 12, false);
        used += n ? n + 8 : 0;
        strcpy(fields + used, n ? "\r\n" : "");
        used += n ? 2 : 0;
    }
    return used ? fields : NULL;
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
    while (is_blank(*link))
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
    char *state;                        /* history.pushState(), or NULL */
    char *frames;                       /* where those in it have gone to: frames_note() */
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
    bool partly;
} copy;

static copy *copies;
static const copy *held;                /* it is being read: it stays */

enum { KIND_HTML, KIND_TEXT, KIND_PICTURE };

static struct wish {
    char *url, *body;
    int how;
    bool guessed;                       /* https: the user has typed no scheme */
    bool automatic;                     /* <meta> has asked for it */
    bool instead;                       /* of the page on display, in the history */
    uint8_t bare;                       /* there was not enough memory for all of it: see below */
} wanted;

static page *now;
static uint32_t now_id;
static int view_w, view_h;              /* what the window shows; view_w: of the page */
static int at_x, at_y, unit = 1;        /* unit: pixels a step of the scroll bar */
static int refreshes;
static uint32_t work_count;             /* the time, in pages */
static bool again;                      /* the page on display once more, from its copy */

static picture *pictures;
static bool by_script;                  /* what is done now is not the user's wish */

/* What there is to know of the page in a frame. That of the window has one, too,
 * for the second half; the rest of it is in visits[]. */
struct loading {
    char *url;                          /* of the page that is in it, or NULL yet */
    char *home;                         /* what the element asks for */
    char *name;
    char *referrer;
    char *state;                        /* history.replaceState(), or NULL */
    char *wanted, *body;                /* the page that is to come, NULL: none */
    char origin[160];                   /* "https://host": whose scripts may see it; "null": nobody else's */
    bool foreign;                       /* of another site than the page of the window: no cookies */
    bool told;                          /* the page around it has got "load" */
    bool scripts, alone;                /* <iframe sandbox>: whether it may have them; an origin of its own */
    frame *next_gone;

    char *script;                       /* js_next() has asked for it, a relative address */
    char *went_from;                    /* the scripts are to hear that the address was this one */
    bool scrolled, resized;             /* the same */
};
static struct loading whole;            /* that of the page of the window */

static page *focused;                   /* where the keyboard is: `now`, or a page in it */
static page *editing;                   /* the one that heditor or hchoices is over */
static frame *gone, **gone_end = &gone; /* without an element; until no script runs */
static const frame *coming;             /* its page is on the way now */
static int frame_numbers = 1;

static void visit_free(visit *v)
{
    if (!v)
        return;
    free(v->url);
    free(v->body);
    free(v->state);
    free(v->frames);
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
    c->partly = partly;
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
    picture_free(p);
    return true;
}

/* Style sheets and scripts: many pages of a server have the same ones */
typedef struct text {
    struct text *next;
    char *url;                          /* that was asked for */
    char *from;                         /* where it has come from in the end */
    char *data;                         /* UTF-8, with a 0 at the end */
    uint32_t len, used;
    bool kept;                          /* on the disk */
    bool done;                          /* the page has read it */
} text;

static text *texts;

static void text_free(text *t)
{
    free(t->url);
    free(t->from);
    free(t->data);
    free(t);
}

/* OLD: only one that the page on display has not had; READ: or has read */
enum { ANY, OLD, READ };
static bool text_drop(int which)
{
    text **oldest = NULL;
    for (text **t = &texts; *t; t = &(*t)->next)
        if ((which == ANY || (*t)->used != work_count || (which == READ && (*t)->done)) &&
            (!oldest || (*t)->used <= (*oldest)->used))
            oldest = t;
    if (!oldest)
        return false;
    text *t = *oldest;
    *oldest = t->next;
    text_free(t);
    return true;
}

static text *text_find(const char *url)
{
    for (text *t = texts; t; t = t->next)
        if (!strcmp(t->url, url)) {
            t->used = work_count;
            t->done = false;
            return t;
        }
    return NULL;
}

/* The directory for what is kept on the disk. False: there is none. */
static bool files_start(void)
{
    char dir[128];
    GetPrivateProfileString("Settings", "CacheDir", "", dir, sizeof(dir) - 12, INI);
    if (!dir[0]) {
        GetWindowsDirectory(dir, sizeof(dir) - 12);
        if (dir[0] && dir[strlen(dir) - 1] != '\\')
            strcat(dir, "\\");
        strcat(dir, "WEBCACHE");
    }
    return cache_start(dir, GetPrivateProfileInt("Settings", "CacheKB", CACHE_KB, INI));
}

/* The page is there: what the disk has need not take memory as well */
static void texts_rest(void)
{
    for (text **t = &texts; keeps_files && *t; ) {
        text *const one = *t;
        if (one->kept) {
            *t = one->next;
            text_free(one);
        } else {
            t = &one->next;
        }
    }
}

/* Something goes that is only kept in case it is wanted again. False: there is
 * nothing more. */
static bool make_room(void)
{
    return text_drop(OLD) || copy_drop() || picture_drop() || text_drop(READ) || js_drop();
}

static bool leaves(void) { return (wanted.url || wanted.how == CONNECT) && !js_busy(); }

static void wish(const char *url, char *body, int how)
{
    /* A script goes on if it is its own wish, and if the page stays */
    const bool goes = js_busy() && (by_script || how == SAVE || how == CONNECT);
    free(wanted.url);
    free(wanted.body);
    memset(&wanted, 0, sizeof(wanted));
    wanted.url = copy_text(url);
    wanted.body = body;
    wanted.how = how;
    stop = stop || !goes;
    refreshes = 0;
    KillTimer(hmain, 1);
}

/* The address of the page on display, and what its links are relative to */
static const char *here_url(void) { return here >= 0 ? visits[here]->url : ""; }

static struct loading *own_of(const page *p) { return page_frame(p) ? page_frame(p)->own : &whole; }

static const char *url_of(const page *p)
{
    const char *const t = page_frame(p) ? page_frame(p)->own->url : here_url();
    return t ? t : "about:blank";
}

static const char *base_of(const page *p)
{
    static char *base;
    const char *url = url_of(p), *own = page_base(p);
    for (const page *q = p; begins(url, "about:") && page_frame(q); url = url_of(q)) {
        q = page_frame(q)->up;          /* it is written there what is in the frame */
        own = own && *own ? own : page_base(q);
    }
    if (!own || !*own || (!base && !(base = (char *)take(URL_SIZE))))
        return url;
    return resolve(base, url, own) ? base : url;
}

static const char *base_url(void) { return now ? base_of(now) : here_url(); }

static frame *frame_named(const page *p, const char *name);
static void frame_wish(frame *f, const char *url, char *body, bool by_user);

/* A link or a form of the page p, or of none; `where`: the name of the frame it
 * is for. False: the address is not one for WinWeb. */
static bool go(const page *p, const char *link, char *body, const char *where)
{
    char *url = (char *)take(URL_SIZE);
    const bool good = url && resolve(url, p ? base_of(p) : base_url(), link);
    frame *const f = p ? frame_named(p, where) : NULL;
    if (good && f)
        frame_wish(f, url, body, !by_script);
    else if (good)
        wish(url, body, NEW);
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
    char *url = (char *)take(URL_SIZE);
    if (!url)
        return;
    GetPrivateProfileString("Settings", "Home", HOME, url, URL_SIZE, INI);
    wish(url[0] ? url : HOME, NULL, NEW);
    free(url);
}

/* What has been typed: an address, a file, or words to search for */
static void go_typed(const char *text)
{
    char *url = (char *)take(URL_SIZE), *utf8 = (char *)take(URL_SIZE);
    char path[260];
    while (is_blank(*text))
        text++;
    put(path, sizeof(path), text);
    for (uint32_t n = (uint32_t)strlen(path); n && is_blank(path[n - 1]); )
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
        for (uint32_t n = (uint32_t)strlen(utf8); n && is_blank(utf8[n - 1]); )
            utf8[--n] = 0;
        const bool scheme = has_scheme(utf8) && find_text(utf8, "://");
        if (scheme || begins(utf8, "about:") || begins(utf8, SOURCE_OF)) {
            go(NULL, utf8, NULL, NULL);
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
    char t[140], old[140];
    put(t, 120, here >= 0 && visits[here]->title[0] ? visits[here]->title : here_url());
    if (strcmp(t, "WinWeb"))
        append(t, sizeof(t), " - WinWeb");
    GetWindowText(hmain, old, sizeof(old));
    if (strcmp(t, old))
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
    r.right = TOOLS_W;
    InvalidateRect(hmain, &r, FALSE);
}

static void work(bool on)
{
    if (working == on)
        return;
    working = on;
    tools_changed();
    draw_status();
}

static int most_y(void) { return now && page_height(now) > view_h ? page_height(now) - view_h : 0; }
static int most_x(void) { return now && page_width(now) > view_w ? page_width(now) - view_w : 0; }

/* What is in the window, as page_sums() gives it; 0: not known */
static struct {
    uint32_t *sum;
    int across, down;
} tiles;

static uint32_t *tiles_now(int *across, int *down)
{
    RECT r;
    GetClientRect(hview, &r);
    *across = (r.right + TILE_W - 1) / TILE_W;
    *down = (r.bottom + TILE_H - 1) / TILE_H;
    uint32_t *const sum = now && *across && *down ?
        (uint32_t *)malloc((size_t)(*across * *down) * sizeof(*sum)) : NULL;
    if (sum) {
        HDC dc = GetDC(hview);
        page_sums(now, dc, r.right, r.bottom, at_x, at_y, sum);
        ReleaseDC(hview, dc);
    }
    return sum;
}

static void tiles_forget(void)
{
    free(tiles.sum);
    tiles.sum = NULL;
}

/* The page may look different now: that is drawn again, and nothing else */
static void view_changed(void)
{
    int across, down;
    uint32_t *const sum = tiles_now(&across, &down), *const was = tiles.sum;
    if (sum && was && across == tiles.across && down == tiles.down) {
        for (int y = 0; y < down; y++)
            for (int x = 0, from; x < across; x++) {
                for (from = x; x < across && sum[y * across + x] != was[y * across + x]; x++) {}
                const RECT r = { from * TILE_W, y * TILE_H, x * TILE_W, (y + 1) * TILE_H };
                if (x > from)
                    InvalidateRect(hview, &r, FALSE);
            }
    } else {
        InvalidateRect(hview, NULL, FALSE);
    }
    free(was);
    tiles.sum = sum;
    tiles.across = across;
    tiles.down = down;
}

static char *messages;                  /* of the page's scripts, what has not been loaded; Windows-1251 */
static int absent;                      /* files of the page that have not come */

static void scroll_to(int x, int y)
{
    x = x > most_x() ? most_x() : x;
    y = y > most_y() ? most_y() : y;
    x = x < 0 ? 0 : x;
    y = y < 0 ? 0 : y;
    if (x == at_x && y == at_y)
        return;
    whole.scrolled = true;
    const bool known = now && !page_changed(now);
    if (known)
        view_changed();                 /* what is not drawn yet moves along */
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
    tiles_forget();
    if (known)
        tiles.sum = tiles_now(&tiles.across, &tiles.down);
    UpdateWindow(hview);
}

/* The field that is being filled in is somewhere else now */
static void editor_close(bool keep);
static void editor_move(void)
{
    const HWND h = heditor ? heditor : hchoices;
    target t;
    RECT r;
    int x, y;
    if (!h || !editing)
        return;
    GetWindowRect(h, &r);
    page_origin(editing, &x, &y);
    if (!page_focused(editing, &t))
        return;
    MoveWindow(h, t.rect.left + x - at_x, (heditor ? t.rect.top : t.rect.bottom) + y - at_y, r.right - r.left,
               r.bottom - r.top, TRUE);
}

/* The pages in the frames that have changed, or their frames have */
static bool frames_show(HDC dc)
{
    bool any = false;
    for (page *p = now; p; p = page_next(now, p)) {
        frame *const f = page_frame(p);
        if (!f || !frame_due(f) || (page_sheet(p) && !rest_stopped))
            continue;
        any = true;
        if (dc) {
            if (f->laid_w && (f->laid_w != f->box_w || f->laid_h != f->box_h))
                f->own->resized = true;
            frame_layout(f, dc);
        }
    }
    return any;
}

static uint32_t shown_at, shown_for;    /* when the page was laid out, how long it took */
static int window_w;

/* Always with room for the scroll bar, but for a page that is nothing but frames */
static void view_measure(void)
{
    const int w = window_w - (now && page_set(now) ? 0 : GetSystemMetrics(SM_CXVSCROLL));
    whole.resized = whole.resized || w != view_w;
    view_w = w;
}

static void show(void)
{
    int below = 0;
    if (!now)
        return;
    const uint32_t start = GetTickCount();
    const char *const mark = at_y ? page_mark(now, at_y, &below) : NULL;
    HDC dc = GetDC(hview);
    job_begin("DOM rendering");
    view_measure();
    page_layout(now, dc, view_w > 60 ? view_w : 60, view_h);
    frames_show(dc);
    job_end();
    ReleaseDC(hview, dc);
    COLORREF own[16];
    if (colours_own(own, page_colours(now, own, 16)))
        tiles_forget();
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
    editor_move();
    view_changed();
    shown_at = GetTickCount();
    shown_for = shown_at - start;
}

/* The same if there is only something new in the frames */
static void show_due(void)
{
    if (!now)
        return;
    if (page_changed(now)) {
        show();
    } else if (frames_show(0)) {
        const uint32_t start = GetTickCount();
        HDC dc = GetDC(hview);
        frames_show(dc);
        ReleaseDC(hview, dc);
        editor_move();
        view_changed();
        shown_at = GetTickCount();
        shown_for = shown_at - start;
    }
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

/* False: it cannot go further there */
static bool frame_scroll(frame *f, int x, int y)
{
    int w, h;
    frame_view(f, &w, &h);
    if (!f->p || !f->box_h)
        return false;
    x = x > page_width(f->p) - w ? page_width(f->p) - w : x;
    y = y > page_height(f->p) - h ? page_height(f->p) - h : y;
    x = x < 0 ? 0 : x;
    y = y < 0 ? 0 : y;
    if (x == f->x && y == f->y)
        return false;
    f->x = x;
    f->y = y;
    f->own->scrolled = true;
    editor_move();
    view_changed();
    return true;
}

/* The same for a place of the page p, in all the frames around it */
static void reveal_in(page *p, RECT r)
{
    for (frame *f; (f = page_frame(p)) != NULL; p = f->up) {
        int w, h, x, y, up_x, up_y;
        frame_view(f, &w, &h);
        x = r.right > f->x + w ? r.right - w + 8 : f->x;
        x = r.left < x ? r.left - 8 : x;
        y = r.bottom > f->y + h ? r.bottom - h + h / 4 : f->y;
        y = r.top < y ? r.top - h / 4 : y;
        frame_scroll(f, x, y);
        page_origin(p, &x, &y);
        page_origin(f->up, &up_x, &up_y);
        OffsetRect(&r, x - up_x, y - up_y);
    }
    reveal(&r);
}

/* A place of the page p, as it is in the window */
static void in_window(const page *p, RECT *r)
{
    int x, y;
    page_origin(p, &x, &y);
    OffsetRect(r, x - at_x, y - at_y);
}

/* A point of the window, for the scripts of the page p */
static void in_frame(const page *p, int *x, int *y)
{
    const frame *const f = page_frame(p);
    int from_x, from_y;
    if (!f)
        return;
    page_origin(p, &from_x, &from_y);
    *x += at_x - from_x - f->x;
    *y += at_y - from_y - f->y;
}

/* By the keyboard: the page that has it, or if that is at its end, the one around it */
static void scroll_by(int dx, int dy, bool pages)
{
    for (page *p = focused; p && page_frame(p); p = page_frame(p)->up) {
        frame *const f = page_frame(p);
        int w, h;
        frame_view(f, &w, &h);
        const int far = h > 2 * LINE ? h - LINE : h;
        if (frame_scroll(f, f->x + dx, f->y + (pages ? dy * far : dy)))
            return;
    }
    scroll_to(at_x + dx, at_y + (pages ? dy * (view_h - LINE) : dy));
}

/* -------------------------------------------------------- fields being edited */

static bool choosing;                   /* by the arrow keys: the list stays open */
static bool typed;                      /* the page has not got it yet */
static bool came;                       /* an event: the page has to show its effect now */
static bool telling;                    /* deliver() is at work: scripts may hear of it */
static char *typed_from;                /* what was in the field when it was opened */

/* The field gets what is in the window over it. True: that is something new. */
static bool editor_sync(void)
{
    node *const n = editing && heditor ? page_edited(editing) : NULL;
    field *f = n ? node_field(n) : NULL;
    const int size = f ? GetWindowTextLength(heditor) + 1 : 0;
    char *t = f ? (char *)malloc((size_t)size) : NULL;
    typed = false;
    if (!t)
        return false;
    GetWindowText(heditor, t, size);
    const bool other = strcmp(t, field_area(editing, f)) != 0;
    if (other)
        field_set(editing, f, t);
    free(t);
    return other;
}

/* keep: what has been typed, or chosen */
static void editor_close(bool keep)
{
    page *const p = editing;
    node *const n = p ? page_edited(p) : NULL;
    field *f = n ? node_field(n) : NULL;        /* NULL: a script has taken it away */
    HWND h = heditor ? heditor : hchoices;
    if (!h)
        return;
    bool changed = false, chosen = false;
    if (!f) {
        /* only the window goes */
    } else if (heditor && keep) {
        editor_sync();
        changed = typed_from && strcmp(typed_from, field_area(p, f));
    } else if (heditor) {               /* a script may have got what was typed */
        if (typed_from && strcmp(typed_from, field_area(p, f)))
            field_set(p, f, typed_from);
    } else if (hchoices && keep) {
        const int one = f->many ? 0 : (int)SendMessage(h, LB_GETCURSEL, 0, 0);
        int count = 0;
        for (const option *o = field_options(p, f); o; o = o->next)
            count++;
        for (int i = 0; i < count; i++) {
            const bool on = f->many ? SendMessage(h, LB_GETSEL, (WPARAM)i, 0) > 0 : i == one;
            const option *o = field_options(p, f);
            for (int k = i; o && k; k--)
                o = o->next;
            chosen = chosen || (o && o->f->on != on);
            if (f->many || on)
                field_choose(p, f, i, on);
        }
    }
    free(typed_from);
    typed_from = NULL;
    typed = false;
    heditor = hchoices = 0;             /* its WM_COMMANDs from now on are of no interest */
    editing = NULL;
    if (p)
        page_edit(p, NULL);
    const bool had_focus = GetFocus() == h;
    DestroyWindow(h);
    if (had_focus)
        SetFocus(hview);
    view_changed();
    if (telling && (changed || chosen))
        js_tell(p, "change", n, chosen ? n : NULL);   /* a list: "input" as well */
}

static void editor_open(node *n)
{
    page *const p = node_page(n);
    field *f = node_field(n);
    RECT r;
    HWND h;
    editor_close(true);
    if (field_off(f) || !node_place(p, n, &r))
        return;
    in_window(p, &r);
    int height;
    HDC dc = GetDC(hview);
    const HFONT font = page_font(dc, p, n, &height);
    ReleaseDC(hview, dc);
    if (f->type == FIELD_SELECT) {
        int count = 0, chosen = 0;
        for (const option *o = field_options(p, f); o; o = o->next, count++)
            if (o->f->on)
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
        for (const option *o = field_options(p, f); o; o = o->next)
            SendMessage(h, LB_ADDSTRING, 0, (LPARAM)(LPCSTR)o->text);
        int i = 0;
        for (const option *o = field_options(p, f); f->many && o; o = o->next, i++)
            if (o->f->on)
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
        SetWindowText(h, field_area(p, f));
        SendMessage(h, EM_SETSEL, 0, MAKELPARAM(0, area ? 0 : -1));
        typed_from = copy_text(field_area(p, f));
        heditor = h;
    }
    page_edit(p, n);
    editing = p;
    ShowWindow(h, SW_SHOW);
    SetFocus(h);
}

static void submit(node *form, const field *by)
{
    page *const p = form ? node_page(form) : NULL;
    char *data = form ? form_data(p, form, by, page_charset(p)) : NULL;
    const char *action = form ? form_action(form) : NULL;
    if (!data)
        return;
    if (form_posts(form)) {
        go(p, *action ? action : url_of(p), data, node_target(form));
        return;
    }
    char *url = (char *)take(URL_SIZE);
    if (!*action)
        action = url_of(p);
    const uint32_t n = until(action, "?#");
    if (url && n + strlen(data) + 2 < URL_SIZE) {
        memcpy(url, action, n);
        url[n] = 0;
        append(url, URL_SIZE, "?");
        append(url, URL_SIZE, data);
        go(p, url, NULL, node_target(form));
    } else {
        MessageBox(hmain, "There is too much in this form for an address.", "WinWeb",
                   MB_OK | MB_ICONEXCLAMATION);
    }
    free(url);
    free(data);
}

/* The keyboard goes to an element of a page: no other one has it then. NULL: to none of p. */
static void focus_on(page *p, node *n)
{
    for (page *q = now; q; q = page_next(now, q))
        if (q != p)
            page_focus_on(q, NULL);
    page_focus_on(p, n);
    focused = p;
    for (const frame *f; (f = page_frame(p)) != NULL; p = f->up)
        page_focus_on(f->up, f->n);
}

/* What a link, a field, a button do by themselves: n is node_active()'s */
static void activate(node *n)
{
    page *const p = node_page(n);
    field *f = node_field(n);
    focus_on(p, n);
    if (!f) {
        if (node_toggle(p, n))
            show_due();
        else if (*link_address(n) && !node_frame(n))
            go(p, link_address(n), NULL, node_target(n));
        return;
    }
    if (field_off(f))
        return;
    switch (f->type) {
    case FIELD_CHECK:
    case FIELD_RADIO:
        field_click(p, f);
        view_changed();
        break;
    case FIELD_SUBMIT:
    case FIELD_IMAGE:
        submit(field_form(p, n), f);
        break;
    case FIELD_RESET:
        form_reset(p, field_form(p, n));
        view_changed();
        break;
    case FIELD_BUTTON:
        break;
    default:
        editor_open(n);
        break;
    }
}

static int with_keys;                   /* WITH_*: those that were down then */

/* A click on it at a point of the window, or Enter */
static void click(node *at, int x, int y, int times)
{
    page *const p = at ? node_page(at) : now;
    if (at && telling && js_runs(p)) {  /* the scripts first, host_activate() does the rest */
        in_frame(p, &x, &y);
        js_click(p, at, x, y, with_keys, times);
        return;
    }
    node *const n = at ? node_active(p, at) : NULL;
    if (n)
        activate(n);
}

static bool takes_text(const field *f)
{
    return f && (f->type == FIELD_TEXT || f->type == FIELD_PASSWORD || f->type == FIELD_AREA);
}

/* What page_focus() has found: it comes in sight, and a text field takes
 * letters at once */
static void focus_show(const target *t)
{
    reveal_in(t->p, t->rect);
    view_changed();
    if (t->field) {
        if (takes_text(node_field(t->field)))
            editor_open(t->field);
        if (telling)
            js_tell(t->p, "focus", t->field, NULL);
    } else if (t->link) {
        char *url = (char *)take(URL_SIZE);
        if (url)
            say_hover(resolve(url, base_of(t->p), link_address(t->link)) ? url : link_address(t->link));
        free(url);
    }
}

static node *focus_now(void)            /* the element that has the keyboard, or NULL */
{
    target t;
    return editing && page_edited(editing) ? page_edited(editing) : focused ? page_focused(focused, &t) : NULL;
}

static void focus_leave(void)
{
    target t;
    editor_close(true);
    node *const last = focused ? page_focused(focused, &t) : NULL;
    if (last && telling)
        js_tell(focused, "blur", last, NULL);
}

/* The next element for the keyboard, into the frames and out of them again */
static bool focus_walk(int dir, int from, target *t)
{
    for (;;) {
        if (page_focus(focused, dir, from, t)) {
            frame *const f = t->at ? node_frame(t->at) : NULL;
            if (!f)
                return true;
            int w, h;
            focus_on(f->p, NULL);
            from = 0;
            frame_view(f, &w, &h);
            if (page_focus(f->p, dir, 0, t)) {
                page_focus_on(f->p, NULL);      /* once more, it may be a frame itself */
                continue;
            }
            if (page_height(f->p) > h || page_width(f->p) > w)
                return true;            /* t: the frame; the arrow keys move what is in it */
        }
        frame *const f = page_frame(focused);
        if (!f)
            return false;
        focus_on(f->up, f->n);
        from = 0;
    }
}

/* The next link or field, or the one before. False: there is no more. */
static bool focus_next(int dir)
{
    static int ended = -1;              /* where the page was after the last one: around it goes */
    target t;
    if (!now)
        return false;
    focus_leave();
    const bool there = focus_walk(dir, page_frame(focused) || at_y == ended ? 0 : at_y, &t);
    ended = -1;
    if (there) {
        focus_show(&t);
    } else {
        ended = at_y;
        focus_on(now, NULL);
        view_changed();
    }
    return there;
}

/* The next text field of the page, after the last one the first; `first`: only
 * one that the page wants to have the focus */
static void focus_text(bool first)
{
    target t;
    if (!now)
        return;
    bool around = !first && focused && (page_frame(focused) || page_focused(focused, &t));
    if (!first)
        focus_leave();
    if (!around)
        focus_on(now, NULL);
    for (;;) {
        while (focus_walk(1, 0, &t))
            if (t.field && takes_text(node_field(t.field)) && (!first || node_autofocus(t.field))) {
                focus_show(&t);
                return;
            }
        focus_on(now, NULL);
        if (!around)
            break;
        around = false;
    }
    view_changed();
    if (!first)
        say("There is no text field on this page.");
}

/* ---------------------------------------------------- what the network brings */

static struct {
    dos_net_inflate *z;
    bool packed, unpacked;              /* unpacked: to its end */
    bool (*put)(const uint8_t *data, uint32_t len);
    uint8_t *data;                      /* collected */
    uint32_t len, room, limit;
    bool lost;                          /* there was no memory for all of it */
    bool kept;                          /* the disk has it */
    HFILE file;
    /* A page */
    bool to_page, began, download, reload;
    bool framed;                        /* it is for a frame, which reads it when all of it is here */
    uint8_t kind;
    int charset;
    uint32_t status;
    char *from;                         /* the address after redirections */
    struct wish *of;
    visit *visit;                       /* of the history */
} in;

/* A page goes on without its copy, of a file all is needed */
static bool collect(const uint8_t *data, uint32_t len)
{
    const bool needed = !in.to_page || in.kind == KIND_PICTURE;
    if (in.lost)
        return !needed;
    if (in.len + len > in.room) {
        uint32_t room = in.room + in.room / 2 + len + 8192;
        uint8_t *more = NULL;
        if (in.len + len <= in.limit)
            while (!(more = (uint8_t *)realloc(in.data, room)) && make_room()) {}
        if (!more) {
            free(in.data);
            in.data = NULL;
            in.len = in.room = 0;
            in.lost = true;
            if (needed)
                cut(TOO_LARGE);
            return !needed;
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
    const bool good = collect(data, len);
    if (in.kind != KIND_PICTURE && now) {
        page_data(now, data, len);
        show_some();
    }
    return good;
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
    if (!in.z && !(in.z = (dos_net_inflate *)take(net->inflate_size()))) {
        cut(NO_MEMORY);
        return false;
    }
    net->inflate_start(in.z, DOS_NET_GZIP, unpacked, NULL);
    in.packed = true;
    in.unpacked = false;
    return true;
}

static int net_data(void *context, const uint8_t *data, uint32_t len)
{
    (void)context;
    cache_data(data, len);
    if (!in.packed)
        return in.put(data, len);
    const int state = net->inflate_feed(in.z, data, len);
    in.unpacked = state > 0;
    if (state >= 0)
        return 1;
    if (!line.cut && !stop && !closing)
        cut("The packed file is damaged.");
    return 0;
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

/* ---- where the frames of a visit are: "0.2\n", what the element asks for, "\n",
 * what is in it, "\n", only of those where that is not the same ---- */

static void frame_path(const frame *f, char *to, uint32_t size)
{
    int i = 0;
    if (page_frame(f->up))
        frame_path(page_frame(f->up), to, size);
    for (const frame *m = page_frames(f->up); m && m != f; m = m->next)
        i++;
    wsprintf(to + strlen(to), "%d.", i % 100);
}

static void frames_note(void)
{
    char *all = NULL;
    uint32_t used = 0;
    if (here < 0)
        return;
    for (page *p = now; p; p = page_next(now, p)) {
        const frame *const f = page_frame(p);
        char path[40] = "";
        if (!f || !f->own->url || !f->own->home || !strcmp(f->own->url, f->own->home) ||
            begins(f->own->url, "about:"))
            continue;
        frame_path(f, path, sizeof(path));
        const uint32_t more = (uint32_t)(strlen(path) + strlen(f->own->home) + strlen(f->own->url)) + 4;
        char *const to = (char *)realloc(all, used + more);
        if (!to)
            break;
        all = to;
        used += (uint32_t)wsprintf(all + used, "%s\n", (LPSTR)path);
        strcpy(all + used, f->own->home);
        strcat(all + used, "\n");
        strcat(all + used, f->own->url);
        strcat(all + used, "\n");
        used += (uint32_t)strlen(all + used);
    }
    free(visits[here]->frames);
    visits[here]->frames = all ? all : copy_text("");
}

/* What was in it in this visit: malloc, or NULL, what the element asks for */
static char *frame_noted(const frame *f)
{
    const char *t = here >= 0 ? visits[here]->frames : NULL;
    const char *const home = f->own->home ? f->own->home : "";
    char path[40] = "";
    frame_path(f, path, sizeof(path));
    while (t && *t) {
        const char *part[4] = { t };
        for (int i = 1; i < 4; i++)
            part[i] = part[i - 1] + until(part[i - 1], "\n") + 1;
        if (!strncmp(path, t, strlen(path)) && !strncmp(home, part[1], strlen(home)) && part[1][strlen(home)] == '\n') {
            char *to = copy_text(part[2]);
            if (to)
                to[until(to, "\n")] = 0;
            return to;
        }
        t = part[3];
    }
    return NULL;
}

static void place_keep(void)            /* of the page on display, for its visit */
{
    if (here < 0)
        return;
    visits[here]->x = at_x;
    visits[here]->y = at_y;
    frames_note();
}

static void forget_silent(void);
static uint32_t last_bytes;             /* the memory of the last page, for about:scripts */
static int from_disk, from_modem;       /* its files */
static bool leaving;                    /* the scripts can only put something by now */

static void leaves_tell(page *top)      /* it goes, and those in its frames */
{
    leaving = true;
    for (page *p = top; p && !js_busy(); p = page_next(top, p))
        if (js_runs(p))
            js_tell(p, "leave", NULL, NULL);
    leaving = false;
}

static void asks_forget(const page *p);
static void frame_free(frame *f);
static const page *found_in;            /* where find() has been */
static target menu_target;              /* what the right button was over */

/* With what is in its frames. No script runs now. */
static void page_drop(page *p)
{
    if (!p)
        return;
    if (editing == p)
        editor_close(false);
    for (frame *f; (f = page_frames(p)) != NULL; frame_free(f))
        frame_unlink(f);
    if (focused == p)
        focused = p == now ? NULL : now;
    if (menu_target.p == p)
        memset(&menu_target, 0, sizeof(menu_target));
    found_in = found_in == p ? NULL : found_in;
    asks_forget(p);
    page_free(p);
}

static void frame_free(frame *f)
{
    struct loading *const o = f->own;
    page *const p = f->p;
    page_drop(p);
    free(o->url);
    free(o->home);
    free(o->name);
    free(o->referrer);
    free(o->state);
    free(o->wanted);
    free(o->body);
    free(o->script);
    free(o->went_from);
    free(o);
    free(f);
}

/* Those that scripts have taken away */
static void frames_sweep(void)
{
    while (gone) {
        frame *const f = gone;
        gone = f->own->next_gone;
        if (!gone)
            gone_end = &gone;
        frame_free(f);
    }
}

/* The page on display goes, another one is coming. url: where it is from. */
static bool page_begin(const char *url, uint8_t kind, int charset)
{
    leaves_tell(now);
    if (now && !begins(url, "about:"))
        last_bytes = 0;
    else if (now && !begins(here_url(), "about:"))
        last_bytes = page_bytes(now);
    editor_close(false);
    if (hover[0])
        say_hover("");
    scripts_forget();
    if (!begins(url, "about:")) {
        from_disk = from_modem = 0;
        if (messages)
            messages[0] = 0;
    }
    absent = 0;
    bare = in.of->bare;
    no_page = partly = false;
    if (in.reload)
        forget_silent();
    /* It goes before there is a new one: with its scripts it can have nearly all
     * of the memory. Its pictures may go then, too. */
    const uint32_t old = now_id;
    tiles_forget();
    frames_sweep();
    page_drop(now);
    now = focused = NULL;
    now_id = 0;
    pool_short = 0;
    memory_told = false;
    while (!(now = page_new(charset, kind != KIND_TEXT, styles_on && bare < 2, scripts_on && !bare && kind == KIND_HTML, NULL)) &&
           make_room()) {}
    focused = now;
    if (!now) {
        put(line.said, sizeof(line.said), NO_MEMORY);
        view_changed();
        return false;
    }
    in.kind = kind;
    in.charset = charset;
    in.began = true;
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
    } else if (in.of->instead && here >= 0) {
        visit *const v = visits[here];
        char *to = copy_text(url);
        if (to) {
            free(v->url);
            v->url = to;
        }
        free(v->body);
        free(v->state);
        free(v->frames);
        v->body = v->state = v->frames = NULL;
        v->title[0] = 0;
        v->id = now_id;
    } else {
        const uint32_t source = here >= 0 ? visits[here]->id : 0;
        visit_new(url, in.of->body, now_id);
        in.of->body = NULL;
        if (here >= 0)
            visits[here]->source_of = source;
    }
    free(full);
    at_x = at_y = 0;
    rest_stopped = false;
    show_title();
    show_address();
    tools_changed();
    show();
    shown_at = GetTickCount();
    return true;
}

static void too_large(void)
{
    char t[80];
    wsprintf(t, "With %lu KB it is too large for the memory.", (unsigned long)(line.length / 1024));
    cut(t);
}

static int net_begin(void *context, const dos_net_answer *answer)
{
    (void)context;
    const char *type = answer->type;
    while (is_blank(*type))
        type++;
    in.status = answer->status;
    if (in.to_page || in.framed) {
        uint8_t kind = KIND_HTML;
        if (begins(type, "image/"))
            kind = KIND_PICTURE;
        else if (begins(type, "text/html") || begins(type, "application/xhtml") || !*type)
            kind = KIND_HTML;
        else if (begins(type, "text/") || begins(type, "application/json") ||
                 begins(type, "application/xml") || begins(type, "application/javascript") ||
                 begins(type, "application/rss") || begins(type, "application/atom"))
            kind = KIND_TEXT;
        else
            in.download = true;
        if (kind == KIND_PICTURE && !in.download) {
            in.limit = MAX_PICTURE;
            if (answer->limited && answer->length > in.limit) {
                line.length = answer->length;
                too_large();
                return 0;
            }
        }
        if (in.download) {
            if (in.framed)
                cut("It is a file to be saved.");
            return 0;
        }
        in.kind = kind;
        if (in.to_page && !page_begin(answer->url, kind, net->charset_of(type))) {
            cut(NO_MEMORY);
            return 0;
        }
    }
    if (!in.to_page) {
        free(in.from);
        in.from = copy_text(answer->url);
        in.charset = net->charset_of(type);
    }
    line.transfers = line.answered = true;
    line.moved = GetTickCount();
    line.received = 0;
    line.length = answer->limited && !line.head_only ? answer->length : 0;
    if (line.part && answer->status >= 400 && (!line.length || line.length > 8192)) {
        cut("The server does not have it.");    /* a page that says so is not needed */
        return 0;
    }
    /* All of it must fit, better now than after minutes */
    if (line.length && in.put == collect) {
        uint8_t *room = NULL;
        while (line.length <= in.limit && !(room = (uint8_t *)malloc(line.length + 1)) && make_room()) {}
        if (!room) {
            too_large();
            return 0;
        }
        free(in.data);
        in.data = room;
        in.room = line.length + 1;      /* see in_text() */
    }
    if (answer->gzip && !packed_begin())
        return 0;
    cache_begin(answer);
    return 1;
}

static const dos_net_sink sink = { net_begin, net_data, net_field };

/* Servers that have not answered: a page can have dozens of files there, and
 * each would take its time again */
static struct { char name[64]; uint32_t at; int failures; } silent[MAX_SILENT];

static void forget_silent(void) { memset(silent, 0, sizeof(silent)); }

static int silent_find(const char *url)
{
    char name[sizeof(silent[0].name)];
    host_of(url, name, sizeof(name));
    for (int i = 0; name[0] && i < MAX_SILENT; i++)
        if (!strcmp(silent[i].name, name))
            return i;
    return -1;
}

/* Twice in a row: once can be the line */
static bool is_silent(const char *url)
{
    const int i = silent_find(url);
    return i >= 0 && silent[i].failures > 1 && GetTickCount() - silent[i].at < SILENT_TIME * 1000u;
}

static void silent_note(const char *url, bool answers)
{
    int i = silent_find(url);
    if (answers) {
        if (i >= 0)
            silent[i].name[0] = 0;
        return;
    }
    if (i < 0) {
        i = 0;
        for (int k = 1; k < MAX_SILENT && silent[i].name[0]; k++)
            if (!silent[k].name[0] || (int32_t)(silent[k].at - silent[i].at) < 0)
                i = k;
        host_of(url, silent[i].name, sizeof(silent[i].name));
        silent[i].failures = 0;
    }
    silent[i].failures++;
    silent[i].at = GetTickCount();
}

/* A file of the page has not come: for the messages, and for "Done." */
static void missed(const char *url)
{
    char *t = (char *)malloc(700);
    if (t && !stop && !closing && !leaves()) {
        absent++;
        put(t, 500, "Not loaded: ");
        append(t, 500, url);
        append(t, 700, " - ");
        if (in.status >= 400)
            wsprintf(t + strlen(t), "error %lu", (unsigned long)in.status);
        else
            last_said(t + strlen(t), 150);
        host_log(t);
    }
    free(t);
}

/* Has something of the page been left out? */
static bool memory_short(void)
{
    if (now && !pool_short && !page_full(now))
        return false;
    if (now && !memory_told) {
        char t[160];
        memory_told = true;
        wsprintf(t, "There was not enough memory: the page has %lu KB, the largest free piece is %lu KB.",
                 (unsigned long)(page_bytes(now) >> 10), (unsigned long)(malloc_largest_block() >> 10));
        host_log(t);
    }
    return true;
}

static bool said_blank;                 /* that there is nothing to see */
static uint8_t unsaid;                  /* 1: how it has ended, nothing is left to do then;
                                           2: that the scripts run, too */

static void say_done(void)
{
    said_blank = false;
    char t[120] = "Done.";
    const bool small = memory_short();
    if (!now || (small && page_blank(now)))
        put(t, sizeof(t), NO_MEMORY);
    else if (no_page)
        put(t, sizeof(t), "The page could not be loaded.");
    else if (bare)
        wsprintf(t, "Done, without scripts%s: there is not enough memory for them.",
                 (LPSTR)(bare > 1 ? " and style sheets" : ""));
    else if (small)
        put(t, sizeof(t), "Done, but there was not enough memory for all of this page: View, Page Messages.");
    else if (partly)
        put(t, sizeof(t), "Not all of this page has come: F5 loads it again.");
    else if (absent)
        wsprintf(t, "Done, but %d file%s missing: View, Page Messages.", absent,
                 (LPSTR)(absent > 1 ? "s are" : " is"));
    else if ((said_blank = page_blank(now) && begins(here_url(), "http")))
        put(t, sizeof(t), "Done, but there is nothing to see on this page: View, Page Messages.");
    say(t);
}

static int fetch_as(const dos_net_request *r)
{
    in.packed = false;
    line.said[0] = 0;
    line.transfers = line.dropped = line.asking = line.modem_busy = line.cut = line.answered = false;
    line.head_only = r->method && !strcmp(r->method, "HEAD");
    line.head_len = 0;
    line.busy = true;
    int result = net_open();
    if (result == DOS_NET_DONE) {
        line_names(r->url);
        line.asking = true;
        line.moved = GetTickCount();
        line.next = line.moved + 400;
        say_progress();
        result = net->request(&host, r, &sink);
        result = result == DOS_NET_CANCELLED && line.cut ? DOS_NET_FAILED : result;
        if (result == DOS_NET_OFFLINE || result == DOS_NET_BUSY) {  /* open() again next time */
            net->close(&host);
            line.open = false;
        }
    }
    line.transfers = line.busy = line.asking = line.part = false;
    line.referer[0] = 0;
    line.lines = NULL;
    line.of[0] = 0;
    return result;
}

/* A file of the page from the network, and to the disk */
static int part_fetch(const dos_net_request *r)
{
    line.part = true;
    if (keeps_files)
        cache_ask(r->url);
    const int result = fetch_as(r);
    in.kept = cache_end(result == DOS_NET_DONE && !in.lost);
    if (line.answered || result == DOS_NET_FAILED)
        silent_note(r->url, line.answered);
    return result;
}

/* The same from the disk, after cache_find(). False: it was damaged. */
static bool kept_read(const char *url, int *result)
{
    dos_net_answer a;
    cache_answer(&a);
    in.packed = in.lost = false;
    in.len = 0;
    line.said[0] = 0;
    line.dropped = line.asking = line.cut = line.head_only = false;
    line.busy = line.part = true;       /* a script must not want another one now */
    line_names(url);
    *result = net_begin(NULL, &a) ? cache_read(net_data) : DOS_NET_CANCELLED;
    line.transfers = line.answered = line.busy = line.part = false;
    if (*result == DOS_NET_FAILED) {
        in.len = 0;                     /* what has come of it is not to be used */
        in.lost = false;
        return false;
    }
    *result = *result == DOS_NET_CANCELLED && line.cut ? DOS_NET_FAILED : *result;
    line.of[0] = 0;
    in.kept = true;
    from_disk += *result == DOS_NET_DONE;
    return true;
}

/* Something that belongs to the page has no cookies if it is of another site */
static int fetch(const char *url, const char *body, const char *accept)
{
    const dos_net_request r = { sizeof(r), url, body, net_fields, accept, NULL, NULL, 0 };
    line.foreign = !in.to_page && in.put == collect && !same_site(url, here_url());
    line.with_timers = !in.to_page;
    line.heads = false;
    if (in.to_page || in.put != collect || body)
        return fetch_as(&r);
    /* One that is old is still better than none */
    int result, has = keeps_files ? cache_find(url) : CACHE_NONE;
    if (has == CACHE_FRESH && kept_read(url, &result))
        return result;
    if (is_silent(url)) {
        if (has == CACHE_OLD && kept_read(url, &result))
            return result;
        cut("The server does not answer.");
        line.of[0] = 0;
        return DOS_NET_FAILED;
    }
    for (;;) {
        line.lines = has == CACHE_OLD ? cache_question() : NULL;
        result = part_fetch(&r);
        const bool same = result == DOS_NET_DONE && in.status == 304;
        if (has != CACHE_OLD || (!same && (result != DOS_NET_FAILED || line.answered)))
            break;
        char *const why = same ? NULL : copy_text(line.said);
        int old;
        if (same)
            cache_renew();
        const bool read = kept_read(url, &old);
        if (!read && why)
            put(line.said, sizeof(line.said), why);
        free(why);
        if (read)
            return old;
        if (!same)
            break;
        has = CACHE_NONE;               /* it was damaged: once more, all of it */
    }
    from_modem += result == DOS_NET_DONE;
    return result;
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
    free(in.from);
    dos_net_inflate *z = in.z;
    memset(&in, 0, sizeof(in));
    in.z = z;
}

static int digit(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : (c | 0x20) >= 'a' && (c | 0x20) <= 'f' ? (c | 0x20) - 'a' + 10 : -1;
}

/* data:image/gif;base64,...: malloc, or NULL */
static uint8_t *data_decode(const char *url, uint32_t *len)
{
    uint32_t n = 0, bits = 0;
    int have = 0;
    const char *t = url + until(url, ",");
    const char *const mark = find_text(url, ";base64");
    const bool coded = mark && mark < t;
    if (!*t++)
        return NULL;
    uint8_t *to = (uint8_t *)malloc(strlen(t) + 1);
    while (!to && make_room())
        to = (uint8_t *)malloc(strlen(t) + 1);
    for (; to && *t; t++) {
        char c = *t;
        if (c == '%' && digit(t[1]) >= 0 && digit(t[2]) >= 0) {
            c = (char)(digit(t[1]) * 16 + digit(t[2]));
            t += 2;
        }
        if (coded) {
            const char l = c | 0x20;
            const int v = l >= 'a' && l <= 'z' && c != '[' && c != '@' ? (c & 0x20 ? c - 'a' + 26 : c - 'A') :
                          c >= '0' && c <= '9' ? c - '0' + 52 : c == '+' || c == '-' ? 62 :
                          c == '/' || c == '_' ? 63 : -1;
            if (v < 0)
                continue;
            bits = bits << 6 | (uint32_t)v;
            have += 6;
            if (have < 8)
                continue;
            have -= 8;
            c = (char)(bits >> have);
        }
        to[n++] = (uint8_t)c;
    }
    *len = n;
    return to;
}

static bool data_read(const char *url)
{
    uint32_t len;
    uint8_t *all = data_decode(url, &len);
    const bool good = all && in.put(all, len);
    in.charset = net->charset_of(url);
    free(all);
    return good;
}

/* ------------------------------------------------- style sheets and scripts */

static void pictures_want(void);
static void pictures_tell(void);

/* What has been collected, as UTF-8 with a 0 at the end. It is no copy if that is
 * what it was: of a large script there is no room for two. */
static char *in_text(uint32_t *len)
{
    const uint32_t n = in.len;
    const bool marked = n >= 3 && in.data[0] == 0xEF && in.data[1] == 0xBB && in.data[2] == 0xBF;
    const int charset = marked ? DOS_NET_UTF8 : in.charset >= 0 ? in.charset : now ? page_charset(now) : DOS_NET_UTF8;
    uint32_t used = 0;
    char *to;
    if (charset != DOS_NET_UTF8) {
        for (uint32_t i = 0; i < n; i++)
            used += in.data[i] < 0x80 ? 0 : 2;
        while (!(to = (char *)malloc(n + used + 1)) && make_room()) {}
        if (!to)
            return NULL;
        char *at = to;
        for (uint32_t i = 0; i < n; i++)
            if (in.data[i] < 0x80)
                *at++ = (char)in.data[i];
            else
                at = net->utf8_put(at, net->to_unicode(charset, in.data[i]));
        *len = (uint32_t)(at - to);
    } else {
        while (!(to = (char *)realloc(in.data, n + 1)) && make_room()) {}
        if (!to)
            return NULL;
        in.data = NULL;
        in.len = in.room = 0;
        *len = marked ? n - 3 : n;
        if (marked)
            memmove(to, to + 3, *len);
    }
    to[*len] = 0;
    return to;
}

/* Those that only count the visitors and show advertisements: no page needs
 * their scripts, and each of them would take many seconds */
static bool only_watches(const char *url)
{
    static const char *const known[] = {
        "google-analytics.com", "googletagmanager.com", "doubleclick.net", "googlesyndication.com",
        "googleadservices.com", "googletagservices.com", "connect.facebook.net", "mc.yandex.ru", "an.yandex.ru",
        "top-fwz1.mail.ru", "counter.yadro.ru", "scorecardresearch.com", "hotjar.com", "clarity.ms",
        "js-agent.newrelic.com", "nr-data.net", "amazon-adsystem.com", "adnxs.com", "criteo.com", "criteo.net",
        "taboola.com", "outbrain.com", "quantserve.com", "chartbeat.com", "mixpanel.com"
    };
    char name[128];
    host_of(url, name, sizeof(name));
    for (unsigned i = 0; i < sizeof(known) / sizeof(known[0]); i++)
        if (host_in(name, known[i]))
            return true;
    return false;
}

/* A style sheet or a script: from memory, a file or the network. NULL: it has
 * not come. result: DOS_NET_*. */
static text *text_load(const char *link, const char *base, const char *accept, int *result)
{
    char *url = NULL;
    text *t;
    *result = DOS_NET_FAILED;
    if (begins(link, "data:")) {
        url = copy_text(link);
    } else {
        url = (char *)take(URL_SIZE);
        if (url && !resolve(url, base, link)) {
            free(url);
            return NULL;
        }
        if (url)
            url[until(url, "#")] = 0;
    }
    if (!url)
        return NULL;
    *result = DOS_NET_DONE;
    if ((t = text_find(url)) != NULL) {
        free(url);
        return t;
    }
    if (line.busy || only_watches(url)) {       /* busy: a script wants it while something else comes */
        *result = DOS_NET_FAILED;
        free(url);
        return NULL;
    }
    in_clear();
    in.put = collect;
    in.limit = MAX_TEXT;
    in.charset = -1;
    if (begins(url, "data:"))
        *result = data_read(url) ? DOS_NET_DONE : DOS_NET_FAILED;
    else if (begins(url, "file:"))      /* a page of the network has no business there */
        *result = begins(base, "file:") && file_read(url) ? DOS_NET_DONE : DOS_NET_FAILED;
    else
        *result = fetch(url, NULL, accept);
    if (*result != DOS_NET_DONE || in.lost || stop || closing || in.status >= 400 ||
        !(t = (text *)calloc(1, sizeof(text)))) {
        *result = *result == DOS_NET_DONE ? DOS_NET_FAILED : *result;
        if (*result == DOS_NET_FAILED && begins(url, "http"))
            missed(url);
        free(url);
        in_clear();
        return NULL;
    }
    t->url = url;
    t->from = in.from ? in.from : copy_text(url);
    in.from = NULL;
    t->kept = in.kept;
    t->data = in_text(&t->len);
    t->used = work_count;
    in_clear();
    if (!t->data || !t->from) {
        pool_short++;                   /* "Done." alone would not be true */
        text_free(t);
        *result = DOS_NET_FAILED;
        return NULL;
    }
    uint32_t sum = t->len;
    for (const text *o = texts; o; o = o->next)
        sum += o->len;
    while (sum > TEXTS_SIZE && text_drop(OLD)) {
        sum = t->len;
        for (const text *o = texts; o; o = o->next)
            sum += o->len;
    }
    t->next = texts;
    texts = t;
    return t;
}

/* After a request for something that belongs to the page. False: that is all
 * for now, the user has stopped it or wants another page. */
static bool step_ended(int result)
{
    if (closing || leaves())
        return false;
    if (stop || result == DOS_NET_OFFLINE || result == DOS_NET_CANCELLED || result == DOS_NET_BUSY) {
        rest_stopped = true;            /* the others would fail, too */
        say(stop ? "Stopped." : "There is no connection.");
        return false;
    }
    return true;
}

/* Scripts get "load" for each, those that have come before the scripts, too */
static void sheets_tell(page *p)
{
    bool good;
    for (node *n; js_runs(p) && !leaves() && (n = sheet_tell(p, &good)) != NULL; )
        js_event(p, n, good ? "load" : "error");
}

/* The next style sheet that a page is still missing. False: none is. */
static bool sheet_next(page *p)
{
    sheet *const s = rest_stopped ? NULL : page_sheet(p);
    int result;
    if (!s)
        return false;
    char *link = copy_text(s->url), *base = copy_text(s->of && s->of->full ? s->of->full : base_of(p));
    stop = false;
    work(true);
    if (link && base) {
        int i, count;
        page_sheets(p, &i, &count);
        wsprintf(line.of, "style sheet %d of %d", i + 1, count);
        text *t = text_load(link, base, "text/css,*/*;q=0.1", &result);
        line.of[0] = 0;
        if (t)
            say("Reading style sheets...");
        if (!step_ended(result)) {
            /* the others would fail, too */
        } else if (page_sheet(p) == s && !strcmp(s->url, link)) {
            sheet_ready(p, s, t ? t->data : NULL, t ? t->len : 0, t ? t->from : NULL);
            if (!page_sheet(p)) {
                pictures_want();
                show_due();
            } else if (p == now) {
                show_some();
            }
            sheets_tell(p);
        }
        if (t)
            t->done = true;
    } else {
        sheet_ready(p, s, NULL, 0, NULL);       /* no memory: without it */
    }
    free(link);
    free(base);
    return true;
}

/* ----------------------------------------------------------------- pictures */

/* That of an address in the page, which can be new: then it waits, or is a
 * drawing with its text. NULL: there is none. url: room for a whole address. */
static picture *picture_for(const page *of, const char *address, char *url, int w, int h, int fit, COLORREF under)
{
    const bool drawn = begins(address, "svg:");
    picture *p, *spare = NULL;
    if (!drawn && !begins(address, "data:")) {
        if (!*address || !resolve(url, base_of(of), address) || (begins(url, "file:") && !begins(here_url(), "file:")))
            return NULL;
        url[until(url, "#")] = 0;
        address = url;
    }
    const uint32_t hash = text_hash(address);
    for (p = pictures; p && !(p->url && p->hash == hash && !strcmp(p->url, address)); p = p->next)
        spare = p->url ? spare : p;
    if (!p) {
        if (!pictures_on && !drawn && !begins(address, "file:"))
            return NULL;
        p = spare ? spare : (picture *)calloc(1, sizeof(picture));
        if (!p)
            return NULL;
        p->url = copy_text(address);
        if (!spare) {
            p->next = pictures;
            pictures = p;
        }
        p->used = now_id;               /* there may be an element with it that is not shown */
        if (!p->url)
            return NULL;
        p->hash = hash;
        p->state = PIC_WAITS;
        p->want_w = w;
        p->want_h = h;
        p->fit = (uint8_t)fit;
        p->most_w = view_w - 16;
        p->under = under;
        if (drawn)
            picture_of_text(p, p->url + 4);
    } else if (p->state == PIC_WAITS) {
        /* For several places: the largest of them; 0 is its own size */
        p->want_w = p->want_w && w ? (w > p->want_w ? w : p->want_w) : 0;
        p->want_h = p->want_h && h ? (h > p->want_h ? h : p->want_h) : 0;
        p->fit = p->fit == fit ? p->fit : FIT_COVER;
    }
    p->used = now_id;
    p->wanted = true;
    return p;
}

/* All of the page's: those that are here already are shown, the others wait */
static void pictures_want(void)
{
    char *url = (char *)take(URL_SIZE);
    int w, h, fit;
    if (!url || !now) {
        free(url);
        return;
    }
    for (picture *p = pictures; p; p = p->next)
        p->wanted = false;
    job_begin("DOM rendering");         /* the styles; the layout comes next */
    for (page *of = now; of; of = page_next(now, of))
        page_images(of, NULL);
    job_end();
    for (page *of = now; of; of = page_next(now, of)) {
        for (node *n = NULL; (n = page_images(of, n)) != NULL; ) {
            image_size(of, n, &w, &h, &fit);
            picture *p = picture_for(of, image_address(n), url, w, h, fit, image_under(of, n));
            if (p)
                image_set(of, n, p);
        }
        for (int i = 0; i < page_backs(of); i++) {
            COLORREF under;
            const char *address = back_address(of, i, &w, &h, &fit, &under);
            if (address)
                back_set(of, i, picture_for(of, address, url, w, h, fit, under));
        }
    }
    /* Drawings that the page has had: scripts can change them all the time. An
     * element that is not shown may still point there. */
    for (picture *p = pictures; p; p = p->next)
        if (!p->wanted && p->used == now_id && p->url && begins(p->url, "svg:")) {
            picture *const next = p->next;
            picture_clear(p);
            free(p->url);
            memset(p, 0, sizeof(*p));
            p->state = PIC_BAD;
            p->used = now_id;
            p->next = next;
        }
    free(url);
}

/* Scripts get "load" for each */
static void pictures_tell(void)
{
    for (page *p = now; p; p = page_next(now, p)) {
        if (!js_runs(p))
            continue;
        /* A script may change the tree: from the beginning again */
        for (node *n = NULL; !leaves() && (n = page_images(p, n)) != NULL; )
            if (image_tell(n)) {
                js_event(p, n, image_picture(n)->state == PIC_GOOD ? "load" : "error");
                n = NULL;
            }
    }
}

/* It has come, or looks different now */
static void picture_shown(const picture *what, bool new)
{
    for (page *p = now; p && new; p = page_next(now, p))
        for (node *n = NULL; (n = page_images(p, n)) != NULL; )
            if (image_picture(n) == what)
                image_ready(p, n);
    view_changed();
}

/* For picture_next(): one of the page's, at y */
typedef struct missing { picture *in_sight, *first, *unfinished; uint32_t seen, waiting; } missing;

static void picture_look(missing *m, picture *q, int y)
{
    if (!q)
        return;
    m->unfinished = q->unfinished ? q : m->unfinished;
    m->seen += q->state != PIC_GOOD || !q->text;
    if (q->state != PIC_WAITS)
        return;
    m->waiting++;
    m->first = m->first ? m->first : q;
    if (!m->in_sight && y >= at_y - 100 && y < at_y + view_h)
        m->in_sight = q;
}

/* One picture that is still missing, those in sight first. False: none is. */
static bool picture_next(void)
{
    missing m = { NULL, NULL, NULL, 0, 0 };
    bool new = false;
    if (!now)
        return false;
    for (page *p = now; p; p = page_next(now, p))
        new |= page_images_new(p);
    if (new) {
        pictures_want();
        pictures_tell();
    }
    for (page *p = now; p; p = page_next(now, p)) {
        int x, from, y;
        page_origin(p, &x, &from);
        for (node *n = NULL; (n = page_images(p, n)) != NULL; )
            picture_look(&m, image_picture(n), image_y(n) + from);
        for (int i = 0; i < page_backs(p); i++) {
            picture *const q = back_picture(p, i, &y);
            picture_look(&m, q, y + from);
        }
    }
    if (m.unfinished) {                 /* a large drawing in sight */
        stop = false;
        work(true);
        say("Drawing...");
        if (picture_finish(m.unfinished) && !closing && !leaves())
            picture_shown(m.unfinished, false);
        return true;
    }
    picture *const p = m.in_sight ? m.in_sight : m.first;
    if (!p || rest_stopped)
        return false;
    stop = false;
    work(true);
    in_clear();
    in.put = collect;
    in.limit = MAX_PICTURE;
    int result = DOS_NET_DONE;
    if (begins(p->url, "file:") || begins(p->url, "data:")) {
        if (!(p->url[0] == 'f' ? file_read(p->url) : data_read(p->url)))
            result = DOS_NET_FAILED;
    } else {
        wsprintf(line.of, "picture %lu of %lu", (unsigned long)(m.seen - m.waiting + 1), (unsigned long)m.seen);
        result = fetch(p->url, NULL, "image/png,image/jpeg,image/gif,image/svg+xml");
    }
    if (closing || leaves())
        return true;                    /* the same one again after SAVE */
    if (stop && !wanted.url) {          /* by the user: no more pictures of this page */
        rest_stopped = true;
        say("Stopped.");
        return true;
    }
    if (stop)
        return true;                    /* this one again, later */
    p->state = PIC_BAD;
    if (result == DOS_NET_DONE && in.data && (!in.status || in.status == 200)) {
        job_begin("Drawing the picture");
        const bool good = picture_read(p, in.data, in.len);
        job_end();
        if (!good && stop) {
            p->state = PIC_WAITS;
            rest_stopped = !wanted.url;
            return true;
        }
    } else if (result == DOS_NET_OFFLINE || result == DOS_NET_CANCELLED || result == DOS_NET_BUSY) {
        p->state = PIC_WAITS;
        rest_stopped = true;        /* the others would fail, too */
    } else if (begins(p->url, "http")) {
        missed(p->url);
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
    picture_shown(p, true);
    show_some();
    pictures_tell();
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
    "<p>An address goes into the line above, where the cursor is; from a page <b>F6</b> or <b>Alt+D</b> "
    "goes there, and <b>Tab</b> to the links and fields of the page. Words with a space between them are "
    "searched for. <b>C:\\DIR\\X.HTM</b> is a file."
    "<p><font size=2>Pages come faster without their scripts and style sheets: the <b>View</b> menu. "
    "There are only a few megabytes for a page; the scripts of a large one may stop. The modem encrypts HTTPS, but it does not check who the server is: this is "
    "no place for passwords. DOS programs have the network again after WinWeb ends.</font>";

static const char keys_text[] =
    "<title>Keys</title><h2>Keys</h2><table border=1 cellspacing=0 cellpadding=3>"
    "<tr><td>Arrows, PgUp, PgDn, Space, Home, End<td>Move in the page"
    "<tr><td>F6, Alt+D, Ctrl+L<td>Another address: the line above the page. ESC goes back to the page"
    "<tr><td>Tab<td>To the next link or field; after the last one to the address"
    "<tr><td>Shift+Tab<td>To the link or field before"
    "<tr><td>F4<td>To the next text field: a search, a name"
    "<tr><td>Letters<td>Go into the text field that has the cursor. ESC leaves it"
    "<tr><td>Enter<td>Opens the link, presses the button; in a text field sends the form"
    "<tr><td>Backspace, Alt+Left<td>Back (in a text field only Alt+Left)"
    "<tr><td>Alt+Right<td>Forward again"
    "<tr><td>Alt+Home<td>The home page"
    "<tr><td>F5, Ctrl+R<td>Loads the page again"
    "<tr><td>ESC<td>Stops loading, and the scripts"
    "<tr><td>Ctrl+F, F3<td>Finds text in the page, and the next place with it"
    "<tr><td>Ctrl+D<td>A bookmark for this page"
    "<tr><td>Ctrl+O, Ctrl+S<td>Opens a file, saves the page as one"
    "<tr><td>Menu key, Shift+F10, right mouse button<td>What can be done with a link, a picture or a text"
    "<tr><td>F10, Alt<td>The menus<tr><td>F1<td>This page</table>";

static page *fed;                       /* where feed() puts it */
static void feed(const char *t) { page_data(fed, t, (uint32_t)strlen(t)); }

/* As text of a page in Windows-1251 */
static void feed_text(const char *t)
{
    for (; *t; t++) {
        char c[2] = { *t, 0 };
        feed(*t == '<' ? "&lt;" : *t == '&' ? "&amp;" : *t == '\n' ? "<br>" : c);
    }
}

static void feed_own(const char *url)
{
    fed = now;
    if (begins(url, "about:scripts")) {
        feed("<title>Page Messages</title><h2>What the last page's scripts have said, and what of it has not been "
             "loaded</h2><pre>");
        feed_text(messages && messages[0] ? messages : "Nothing.");
        char t[160];
        uint32_t files, bytes;
        wsprintf(t, "</pre><p>The page took %lu KB of memory. Of its files %d came from the disk and %d through the "
                 "modem.", (unsigned long)(last_bytes / 1024), from_disk, from_modem);
        feed(t);
        cache_size(&files, &bytes);
        wsprintf(t, "<p>On the disk are %lu files with %lu KB for the next time.", (unsigned long)files,
                 (unsigned long)(bytes / 1024));
        feed(t);
    } else {
        feed(begins(url, "about:keys") ? keys_text : home_text);
    }
}

static void show_error(const char *what)
{
    in.reload = in.reload || in.began;
    if (!page_begin(in.of->url, KIND_HTML, DOS_NET_CP1251))
        return;
    no_page = true;
    fed = now;
    feed("<title>No page</title><h2>The page could not be loaded</h2><p><b>");
    feed_text(in.of->url);
    feed("</b><p>");
    feed_text(what);
    feed("<p><a href=\"");
    feed_text(in.of->url);
    feed("\">Try again</a>");
}

/* ------------------------------------------------------------ loading a page */

/* A page of one picture, which is in in.data */
static void feed_picture(page *to, const char *from)
{
    picture *p = (picture *)calloc(1, sizeof(picture));
    char *url = copy_text(from);
    fed = to;
    if (p && url && in.data) {
        url[until(url, "#")] = 0;
        p->url = url;
        p->hash = text_hash(url);
        p->used = now_id;
        p->most_w = view_w - 16;
        p->under = RGB(255, 255, 255);
        job_begin("Drawing the picture");
        picture_read(p, in.data, in.len);
        job_end();
        p->next = pictures;
        pictures = p;
        feed("<title>Picture</title><img src=\"");
        feed(url);
        feed("\" alt=\"This picture cannot be shown.\">");
    } else {
        feed("<p>" TOO_LARGE);
        free(p);
        free(url);
    }
}

static void page_finish(void)
{
    if (in.kind == KIND_PICTURE && in.began)
        feed_picture(now, here_url());
    page_end(now);
    if (in.data && in.len <= COPIES_SIZE && !copy_find(now_id)) {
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

/* Another place in the page that is there */
static void frames_go_back(void);
static void place_go(const char *url, int how, bool instead)
{
    char *const old = copy_text(here_url());
    bool other = true;
    if (how >= 0) {
        other = strcmp(visits[how]->url, here_url()) || visits[how]->state || visits[here]->state;
        here = how;
        frames_go_back();
    } else if (instead) {
        visit *const v = visits[here];
        char *to = copy_text(url);
        if (to) {
            free(v->url);
            v->url = to;
        }
        free(v->state);
        v->state = NULL;
    } else {
        const int from = here;
        visit_new(url, NULL, now_id);
        if (here != from || visit_count == MAX_VISITS)
            put(visits[here]->title, sizeof(visits[here]->title), page_title(now));
    }
    show_address();
    show_title();
    tools_changed();
    page_place(how);
    if (whole.went_from || !js_runs(now) || !other) {
        free(old);
        return;
    }
    whole.went_from = old;
}

static void copy_show(const copy *c, const char *url, uint8_t kind)
{
    held = c;
    if (!page_begin(url, kind, c->charset)) {
        held = NULL;
        return;
    }
    partly = c->partly;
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

/* ------------------------------------------------------------ pages in a page */

/* "https://host:81" of an address */
static void origin_of(const char *url, char *to, uint32_t size)
{
    const uint32_t scheme = until(url, ":");
    put(to, size, url);
    if (strncmp(url + scheme, "://", 3)) {
        put(to, size, "null");
        return;
    }
    const uint32_t end = scheme + 3 + until(url + scheme + 3, "/?#");
    if (end < size)
        to[end] = 0;
    AnsiLower(to);
}

const char *host_origin(const page *p)
{
    if (!page_frame(p))
        origin_of(here_url(), whole.origin, sizeof(whole.origin));
    return own_of(p)->origin;
}

bool host_same(const page *a, const page *b)
{
    char one[160];
    put(one, sizeof(one), host_origin(a));
    return a == b || (strcmp(one, "null") && !strcmp(one, host_origin(b)));
}

/* Video players: they need much more than there is here */
static bool only_plays(const char *url)
{
    static const char *const known[] = {
        "youtube.com/embed", "youtube-nocookie.com/embed", "player.vimeo.com", "dailymotion.com/embed",
        "rutube.ru/play/embed", "vk.com/video_ext", "vkvideo.ru/video_ext", "ok.ru/videoembed", "player.twitch.tv"
    };
    const char *const from = url + until(url, "/");
    for (unsigned i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
        const char *const at = find_text(from, known[i]);
        if (at && (at[-1] == '/' || at[-1] == '.') && at < from + 2 + until(from + 2, "/") + 1)
            return true;
    }
    return false;
}

bool host_frames(page *p)
{
    int depth = 0, count = 0;
    for (const page *q = p; page_frame(q); q = page_frame(q)->up)
        depth++;
    for (page *q = now; q; q = page_next(now, q))
        for (const frame *f = page_frames(q); f; f = f->next)
            count++;
    return frames_on && !bare && depth < MAX_NESTED && count < MAX_FRAMES;
}

static void frame_wants(frame *f, const char *url, char *body)
{
    struct loading *const o = f->own;
    free(o->wanted);
    free(o->body);
    o->wanted = copy_text(url);
    o->body = body;
    o->told = false;
    if (coming == f)
        line.dropped = true;            /* what comes now is not wanted any more */
}

/* What the element asks for, or what has been in it in this visit */
static void frame_start(frame *f, bool first)
{
    struct loading *const o = f->own;
    const char *const src = frame_says(f, "src");
    char *url = (char *)take(URL_SIZE);
    if (!url)
        return;
    if (frame_says(f, "srcdoc"))
        put(url, URL_SIZE, "about:srcdoc");
    else if (!src || !*src || !resolve(url, base_of(f->up), src) ||
             (begins(url, "file:") && !begins(url_of(f->up), "file:")) || begins(url, SOURCE_OF))
        put(url, URL_SIZE, src && begins(src, "data:") ? "data:" : "about:blank");
    for (const page *q = f->up; q; q = page_frame(q) ? page_frame(q)->up : NULL)
        if (!begins(url, "about:") && same_document(url, url_of(q)))
            put(url, URL_SIZE, "about:blank");          /* it would have itself in it again and again */
    free(o->home);
    o->home = copy_text(url);
    char *const noted = first ? frame_noted(f) : NULL;
    frame_wants(f, noted ? noted : url, NULL);
    free(noted);
    free(url);
}

frame *host_frame(page *p, node *n)
{
    if (!host_frames(p))
        return NULL;
    char *url = (char *)take(URL_SIZE);
    const bool good = url && (!resolve(url, base_of(p), link_address(n)) || (!only_watches(url) && !only_plays(url)));
    free(url);
    frame *f = good ? (frame *)calloc(1, sizeof(frame)) : NULL;
    struct loading *o = f ? (struct loading *)calloc(1, sizeof(struct loading)) : NULL;
    if (!o) {
        free(f);
        return NULL;
    }
    f->own = o;
    f->up = p;
    f->n = n;
    f->number = ++frame_numbers;
    frame_link(f);
    o->name = copy_text(frame_says(f, "name") ? frame_says(f, "name") : "");
    frame_start(f, true);
    return f;
}

void host_frame_changed(frame *f) { frame_start(f, false); }

void host_frame_gone(frame *f)
{
    frame_unlink(f);
    f->n = NULL;
    *gone_end = f;
    gone_end = &f->own->next_gone;
    if (coming == f)
        line.dropped = true;
}

const char *host_name(const frame *f) { return f && f->own->name ? f->own->name : ""; }

/* target=: the frame, or NULL: the window */
static frame *frame_named(const page *p, const char *name)
{
    frame *const own = page_frame(p);
    if (!name || !*name || same_text(name, "_self"))
        return own;
    if (same_text(name, "_parent"))
        return own ? page_frame(own->up) : NULL;
    for (page *q = now; q && name[0] != '_'; q = page_next(now, q))
        for (frame *f = page_frames(q); f; f = f->next)
            if (!strcmp(host_name(f), name))
                return f;
    return NULL;
}

/* A visit of its own: Back leads to what is in the frame now */
static void frame_visit(void)
{
    const int from = here;
    char *const url = copy_text(here_url());
    place_keep();
    if (url)
        visit_new(url, NULL, now_id);
    free(url);
    if (here != from || visit_count == MAX_VISITS)
        put(visits[here]->title, sizeof(visits[here]->title), page_title(now));
    tools_changed();
}

static void frame_place(frame *f)       /* what its address names */
{
    const char *const url = f->own->url ? f->own->url : "";
    const char *const fragment = url + until(url, "#");
    char name[128];
    if (!*fragment || !f->p)
        return;
    unescape(name, sizeof(name), fragment + 1);
    const int y = page_anchor(f->p, name);
    if (y >= 0)
        frame_scroll(f, 0, y);
}

static void frame_wish(frame *f, const char *url, char *body, bool by_user)
{
    struct loading *const o = f->own;
    if (by_user && here >= 0)
        frame_visit();
    if (!body && f->p && o->url && url[until(url, "#")] && same_document(url, o->url)) {
        if (strcmp(url, o->url)) {
            free(o->went_from);
            o->went_from = o->url;
            o->url = copy_text(url);
        }
        frame_place(f);
        return;
    }
    frame_wants(f, url, body);
    rest_stopped = false;
}

/* The user has gone to another visit of the same page */
static void frames_go_back(void)
{
    if (here < 0 || !visits[here]->frames)
        return;
    for (page *p = now; p; p = page_next(now, p)) {
        frame *const f = page_frame(p);
        char *const noted = f ? frame_noted(f) : NULL;
        const char *const to = noted ? noted : f ? f->own->home : NULL;
        if (to && f->own->url && strcmp(to, f->own->url) && !begins(to, "about:"))
            frame_wish(f, to, NULL, false);
        free(noted);
    }
}

/* Whether it has a word in <iframe sandbox="allow-scripts ..."> */
static bool sandbox_has(const char *t, const char *word)
{
    const uint32_t n = (uint32_t)strlen(word);
    for (; t && *t; t += until(t, " "), t += *t == ' ')
        if (begins(t, word) && (!t[n] || t[n] == ' '))
            return true;
    return false;
}

/* A new page in it. url: whole. kind: KIND_*. NULL: no memory. */
static page *frame_page(frame *f, const char *url, int kind, int charset)
{
    struct loading *const o = f->own, *const up = own_of(f->up);
    const char *const rules = frame_says(f, "sandbox");
    page *const old = f->p;
    if (old) {
        leaves_tell(old);
        f->p = NULL;
        page_drop(old);
    }
    free(o->script);
    free(o->went_from);
    free(o->state);
    o->script = o->went_from = o->state = NULL;
    o->scrolled = o->resized = false;
    f->x = f->y = 0;
    f->right = f->below = false;
    char *const to = copy_text(url);
    free(o->url);
    o->url = to;
    o->scripts = (!page_frame(f->up) || up->scripts) && (!rules || sandbox_has(rules, "allow-scripts"));
    o->alone = rules && !sandbox_has(rules, "allow-same-origin");
    if (o->alone || begins(url, "data:"))
        put(o->origin, sizeof(o->origin), "null");
    else if (begins(url, "about:"))
        put(o->origin, sizeof(o->origin), host_origin(f->up));
    else
        origin_of(url, o->origin, sizeof(o->origin));
    o->foreign = (page_frame(f->up) && up->foreign) || (begins(url, "http") && !same_site(url, here_url()));
    while (!(f->p = page_new(charset, kind != KIND_TEXT, styles_on, scripts_on && o->scripts && kind == KIND_HTML, f)) &&
           make_room()) {}
    return f->p;
}

page *host_frame_blank(frame *f)
{
    struct loading *const o = f->own;
    char one[160];
    if (!o->wanted)
        return NULL;
    origin_of(o->wanted, one, sizeof(one));
    if (begins(o->wanted, "about:blank")) {
        free(o->wanted);
        o->wanted = NULL;
    } else if (!begins(o->wanted, "about:") && strcmp(one, host_origin(f->up))) {
        return NULL;                    /* a page from elsewhere is to come */
    }
    if (frame_page(f, "about:blank", KIND_HTML, DOS_NET_UTF8))
        page_end(f->p);
    return f->p;
}

bool host_scripts(const page *p) { return scripts_on && !bare && (!page_frame(p) || page_frame(p)->own->scripts); }

/* Whether it is to be loaded: nobody sees some of them, but scripts may need these.
 * What another server shows further down (advertisements, most often) waits until it
 * is nearly in sight: a page with scripts takes about 350 KB. */
static bool frame_is_next(const frame *f)
{
    const char *const t = frame_says(f, "loading"), *const url = f->own->wanted;
    if (!url || !f->n)
        return false;
    if ((t && same_text(t, "lazy")) ||
        (f->box_w && f->box_h && begins(url, "http") && !same_site(url, here_url()))) {
        RECT r;
        if (!f->box_h || !node_place(f->up, f->n, &r))
            return false;
        in_window(f->up, &r);
        return r.top < 2 * view_h && r.bottom > -view_h;
    }
    return scripts_on || (f->box_w && f->box_h);
}

bool host_waits(const page *p)
{
    for (const frame *f = page_frames(p); f && !rest_stopped; f = f->next)
        if (f->own->wanted ? frame_is_next(f) : f->p && !f->own->told)
            return true;
    return false;
}

static void frame_fails(frame *f, const char *url, const char *why)
{
    if (!frame_page(f, url, KIND_HTML, DOS_NET_CP1251))
        return;
    fed = f->p;
    feed("<p><font size=2>This part of the page could not be loaded: ");
    feed_text(why);
    feed("<p><a href=\"");
    feed_text(url);
    feed("\">Try again</a>");
}

/* The page that is wanted for a frame. False: not now. */
static bool frame_load(frame *f)
{
    struct loading *const o = f->own;
    char *const url = o->wanted, *const body = o->body;
    const char *const doc = begins(url, "about:srcdoc") ? frame_says(f, "srcdoc") : NULL;
    int result = DOS_NET_DONE;
    o->wanted = o->body = NULL;
    stop = false;
    if (doc) {
        if (frame_page(f, url, KIND_HTML, DOS_NET_UTF8))
            page_data(f->p, doc, (uint32_t)strlen(doc));
    } else if (begins(url, "about:")) {
        frame_page(f, "about:blank", KIND_HTML, DOS_NET_UTF8);
    } else {
        work(true);
        in_clear();
        in.put = collect;
        in.framed = true;
        in.kind = KIND_HTML;
        in.charset = -1;
        in.limit = COPIES_SIZE;
        coming = f;
        line.dropped = false;
        if (begins(url, "data:")) {
            const char *const src = frame_says(f, "src");
            in.kind = src && begins(src, "data:image/") ? KIND_PICTURE :
                      src && begins(src, "data:text/html") ? KIND_HTML : KIND_TEXT;
            result = src && data_read(src) ? DOS_NET_DONE : DOS_NET_FAILED;
        } else if (begins(url, "file:")) {
            const char *const dot = url + strlen(url) - (strlen(url) > 4 ? 4 : 0);
            in.kind = begins(dot, ".gif") || begins(dot, ".png") || begins(dot, ".jpg") ? KIND_PICTURE :
                      begins(dot, ".txt") ? KIND_TEXT : KIND_HTML;
            result = file_read(url) ? DOS_NET_DONE : DOS_NET_FAILED;
        } else {
            char origin[160];
            origin_of(url, origin, sizeof(origin));
            put(line.referer, sizeof(line.referer), begins(host_origin(f->up), "http") ? host_origin(f->up) : "");
            if (line.referer[0])
                append(line.referer, sizeof(line.referer), "/");
            put(line.of, sizeof(line.of), "a frame");
            free(o->referrer);
            o->referrer = copy_text(line.referer);
            line.lines = NULL;
            result = fetch(url, body, "text/html,text/plain,image/png,image/jpeg,image/gif");
            line.of[0] = 0;
        }
        coming = NULL;
        if (!f->n || o->wanted) {       /* a script has taken it away, or wants another page there */
            /* nothing more */
        } else if (closing || leaves()) {
            o->wanted = url;            /* the same one again after SAVE */
            o->body = body;
            in_clear();
            return true;
        } else if (stop || result == DOS_NET_CANCELLED) {
            rest_stopped = true;
            say("Stopped.");
        } else if (result != DOS_NET_DONE || in.lost || (in.status >= 400 && !in.len)) {
            char t[160];
            wsprintf(t, "error %lu", (unsigned long)in.status);
            if (in.status < 400)
                last_said(t, sizeof(t));
            if (begins(url, "http"))
                missed(url);
            frame_fails(f, url, t[0] ? t : "There is no answer.");
        } else {
            uint8_t *const data = in.data;
            const uint32_t len = in.len;
            char *full = (char *)take(URL_SIZE);
            if (full) {
                put(full, URL_SIZE, in.from ? in.from : url);
                full[until(full, "#")] = 0;
                append(full, URL_SIZE, url + until(url, "#"));
            }
            if (!frame_page(f, full ? full : url, in.kind, in.charset)) {
                /* it stays empty */
            } else if (in.kind == KIND_PICTURE) {
                feed_picture(f->p, f->own->url ? f->own->url : url);
            } else {
                for (uint32_t at = 0; at < len; at += 4096) {
                    page_data(f->p, data + at, len - at < 4096 ? len - at : 4096);
                    if (goes_on())
                        break;
                }
            }
            free(full);
        }
        in_clear();
    }
    if (f->p && !o->wanted && f->n) {
        page_end(f->p);
        if (!page_sheet(f->p))
            pictures_want();
        show_due();
        frame_place(f);
        if (page_full(f->p))
            host_log("There is not enough memory for all of the page in a frame.");
    } else if (f->n && !f->p && !o->wanted && !rest_stopped) {
        host_log("There is not enough memory for the page in a frame.");
        o->told = true;
    }
    free(url);
    free(body);
    return true;
}

/* The next one that waits. False: none does. */
static bool frame_next(void)
{
    bool any = false;
    for (page *p = now; p && !any; p = page_next(now, p))
        for (const frame *f = page_frames(p); f && !any; f = f->next)
            any = f->own->wanted != NULL;
    if (!any || rest_stopped)
        return false;
    show_due();                         /* where they are */
    for (page *p = now; p && !rest_stopped; p = page_next(now, p))
        for (frame *f = page_frames(p); f; f = f->next)
            if (frame_is_next(f))
                return frame_load(f);
    return false;
}

/* "load" for the element when all of its page is there: false, for none */
static bool frames_tell(void)
{
    for (page *p = now; p; p = page_next(now, p)) {
        frame *const f = page_frame(p);
        if (!f || f->own->told || f->own->wanted || (page_sheet(p) && !rest_stopped) || host_waits(p) ||
            (!js_complete(p) && !rest_stopped))
            continue;
        f->own->told = true;
        if (js_runs(f->up))
            js_event(f->up, f->n, "load");
        return true;
    }
    return false;
}

static void load(void)                  /* what is wanted */
{
    struct wish w = wanted;
    memset(&wanted, 0, sizeof(wanted));
    stop = false;
    if (w.how == CONNECT) {
        if (connect_wifi())
            say("Connected.");
        rest_stopped = false;
    } else if (!w.url || w.how >= visit_count) {
        /* there was no memory for it, or the page that came first has ended
         * the way forward */
    } else if (w.how == SAVE) {
        save(&w);
    } else {
        visit *const v = w.how >= 0 ? visits[w.how] : NULL;
        editor_close(true);
        place_keep();
        const bool known = v && v->id == now_id && !again;
        again = false;
        if (now && (known || (w.how == NEW && !w.body && here >= 0 && w.url[until(w.url, "#")] &&
                              same_document(w.url, here_url())))) {
            place_go(w.url, w.how, w.instead);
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
                    feed_own(w.url);
            } else if (begins(w.url, "file:")) {
                char path[260];
                file_path(w.url, path, sizeof(path));
                const char *dot = path + strlen(path);
                while (dot > path && *dot != '.' && *dot != '\\')
                    dot--;
                const uint8_t kind = begins(dot, ".htm") || begins(dot, ".xht") ? KIND_HTML :
                                     begins(dot, ".gif") || begins(dot, ".png") || begins(dot, ".jpg") ||
                                     begins(dot, ".jpe") || begins(dot, ".svg") ? KIND_PICTURE : KIND_TEXT;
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
                char *url = (char *)take(URL_SIZE);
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
                    partly = partly || (!no_page && (result != DOS_NET_DONE || (in.packed && !in.unpacked)));
                    page_finish();
                    page_place(w.how);
                    if (w.automatic)
                        refreshes++;
                    refresh_later();
                }
                if (!stop && result == DOS_NET_FAILED && line.said[0])
                    say_said();
                else if (stop)
                    say("Stopped.");
                else
                    unsaid = 2;         /* its scripts, pictures ... come first */
                /* What the user has stopped stays so */
                rest_stopped = stop && !wanted.url;
            }
            in_clear();
        }
    }
    free(w.url);
    free(w.body);
}

static void page_again(void);

/* There is so little memory that nothing can be seen, or some of the text has
 * not come: the page is read again without its scripts, then without its style
 * sheets, too. */
static bool plainer(bool ended)
{
    if (!now || here < 0 || !pool_short || bare > 1 || visits[here]->id != now_id || wanted.url ||
        !(page_blank(now) || (ended && page_full(now))))
        return false;
    if (!copy_find(now_id) && visits[here]->body)       /* it would be sent once more */
        return false;
    const uint8_t less = !bare && (scripts_on || frames_on) ? 1 : 2;
    if (less == 2 && !styles_on)
        return false;
    memory_short();
    page_again();
    wanted.bare = less;
    return wanted.url != NULL;
}

/* ----------------------------------------- what script.c wants of the window */

/* UTF-8 as the window has it */
static void put_utf8(char *to, uint32_t size, const char *t)
{
    uint32_t n = 0, c;
    while (n + 5 < size && (c = net->utf8_get(&t)) != 0) {
        if (c == '\n')
            to[n++] = '\n';
        else
            n += (uint32_t)to_ansi(c, to + n);
    }
    to[n] = 0;
}

int host_goes_on(void)
{
    static uint32_t since, last;        /* it is called all the time while one runs */
    const uint32_t t = GetTickCount();
    if (t - last > 500)
        since = t;
    last = t;
    if (t - since > 1500) {
        work(true);
        unsaid = 1;
        char told[60];
        wsprintf(told, "A script is running [%lus]. ESC stops it.", (unsigned long)((t - since) / 1000));
        say(told);
    }
    return goes_on();
}

uint32_t host_stack_left(void)
{
    const uintptr_t at = (uintptr_t)__builtin_frame_address(0);
    return at > stack_end ? (uint32_t)(at - stack_end) : 0;
}

uint32_t host_stack(void) { return host_stack_left() > 2 * STACK_LEFT ? host_stack_left() - STACK_LEFT : STACK_LEFT; }

/* ---- the console ---- */

void host_log(const char *text)
{
    char *t = (char *)malloc(1024);
    if (!messages && (messages = (char *)malloc(LOG_SIZE)) != NULL)
        messages[0] = 0;
    if (t && messages) {
        put_utf8(t, 1000, text);
        append(t, 1024, "\n");
        const uint32_t n = (uint32_t)strlen(t), had = (uint32_t)strlen(messages);
        if (had + n + 1 > LOG_SIZE) {   /* the oldest ones go */
            uint32_t from = had + n + 1 - LOG_SIZE;
            from += until(messages + from, "\n") + 1;
            memmove(messages, messages + (from > had ? had : from), had - (from > had ? had : from) + 1);
        }
        append(messages, LOG_SIZE, t);
    }
    free(t);
}

void host_say(const char *text)
{
    char t[160];
    put_utf8(t, sizeof(t), text);
    say(t);
}

/* ---- alert(), confirm(), prompt() ---- */

enum { IDC_TYPED = 310 };
static char *prompt_text;               /* URL_SIZE; what is typed */

static BOOL CALLBACK PromptProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    (void)lp;
    if (msg == WM_INITDIALOG) {
        SetDlgItemText(dlg, IDC_TYPED, prompt_text);
        SendDlgItemMessage(dlg, IDC_TYPED, EM_SETSEL, 0, MAKELPARAM(0, -1));
        SetFocus(GetDlgItem(dlg, IDC_TYPED));
        return FALSE;
    }
    if (msg != WM_COMMAND || (wp != IDOK && wp != IDCANCEL))
        return FALSE;
    if (wp == IDOK)
        GetDlgItemText(dlg, IDC_TYPED, prompt_text, URL_SIZE);
    EndDialog(dlg, (int)wp);
    return TRUE;
}

static int dialogs;                     /* how many this page has shown */

bool host_dialog(int kind, const char *text, const char *old, char **typed_text)
{
    char *t = (char *)take(URL_SIZE);
    bool yes = false;
    if (!t || dialogs < 0 || leaving) {
        free(t);
        return false;
    }
    put_utf8(t, 1200, text);
    dialogs++;
    if (kind == 2) {
        static const DLGTEMPLATE_N tpl = {
            WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME, 4, 30, 30, 220, 84,
            NULL, NULL, "WinWeb", 0, NULL,
        };
        const DLGITEM_N items[] = {
            { 6, 6, 208, 36, -1, SS_LEFT | WS_VISIBLE, "STATIC", t },
            { 6, 46, 208, 12, IDC_TYPED, ES_LEFT | ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP | WS_VISIBLE,
              "EDIT", "" },
            { 110, 64, 50, 14, IDOK, BS_DEFPUSHBUTTON | WS_TABSTOP | WS_VISIBLE, "BUTTON", "OK" },
            { 164, 64, 50, 14, IDCANCEL, BS_PUSHBUTTON | WS_TABSTOP | WS_VISIBLE, "BUTTON", "Cancel" },
            { 0, 0, 0, 0, -1, 0, "STATIC", "" },
        };
        prompt_text = (char *)take(URL_SIZE);
        if (prompt_text) {
            put_utf8(prompt_text, URL_SIZE, old);
            yes = DialogBoxIndirectN(hinst, &tpl, items, hmain, PromptProc) == IDOK;
            if (yes && (*typed_text = (char *)malloc(strlen(prompt_text) * 3 + 8)) != NULL)
                to_utf8(*typed_text, (uint32_t)strlen(prompt_text) * 3 + 8, prompt_text);
        }
        free(prompt_text);
        prompt_text = NULL;
    } else {
        const bool many = dialogs > 4 && !kind;
        if (many)
            append(t, URL_SIZE, "\n\n(Cancel: this page may not show such messages any more.)");
        yes = MessageBox(hmain, t, "WinWeb", kind == 1 ? MB_OKCANCEL | MB_ICONQUESTION :
                         many ? MB_OKCANCEL | MB_ICONINFORMATION : MB_OK | MB_ICONINFORMATION) == IDOK;
        if (many && !yes)
            dialogs = -1;
    }
    free(t);
    return yes;
}

/* ---- where the page is ---- */

const char *host_url(const page *p) { return url_of(p); }
const char *host_base(const page *p) { return base_of(p); }
const char *host_referrer(const page *p) { return own_of(p)->referrer ? own_of(p)->referrer : ""; }
int host_visits(void) { return visit_count; }
const char *host_state(const page *p)
{
    return page_frame(p) ? page_frame(p)->own->state : here >= 0 ? visits[here]->state : NULL;
}


const char *host_agent(void)
{
    return "Mozilla/5.0 (Windows NT 3.1; murm386) WinWeb/2.0";
}

char *host_join_to(const char *base, const char *url)
{
    char *to = (char *)malloc(begins(url, "data:") ? strlen(url) + 1 : URL_SIZE);
    if (to && begins(url, "data:")) {
        strcpy(to, url);
    } else if (to && !resolve(to, base, url)) {
        free(to);
        to = NULL;
    }
    return to;
}

char *host_join(const page *p, const char *url) { return host_join_to(base_of(p), url); }

/* The address whose cookies its scripts see, or NULL */
static const char *cookies_at(const page *p)
{
    if (page_frame(p) && (page_frame(p)->own->foreign || !strcmp(host_origin(p), "null")))
        return NULL;
    for (; page_frame(p) && begins(url_of(p), "about:"); p = page_frame(p)->up) {}
    return url_of(p);
}

char *host_cookies(const page *p)
{
    char *to = (char *)malloc(FIELDS_SIZE);
    if (to)
        to[0] = 0;
    if (to && cookies_at(p))
        cookies_of(cookies_at(p), to, FIELDS_SIZE, true);
    return to;
}

void host_cookie(const page *p, const char *text)
{
    if (cookies_at(p))
        cookie_take(cookies_at(p), text, true);
}

void host_titled(page *p)
{
    if (here < 0 || p != now)
        return;
    put(visits[here]->title, sizeof(visits[here]->title), page_title(now));
    show_title();
}

static int script_wishes;               /* one after another without the user */

/* False: scripts have sent the user from page to page often enough */
static bool may_go(void)
{
    if (leaving)
        return false;
    if (script_wishes < 8) {
        script_wishes++;
        return true;
    }
    say("A script keeps going to other pages: stopped.");
    return false;
}

void host_go(page *p, const char *url, bool replace)
{
    if (leaving)
        return;
    if (page_frame(p)) {
        host_frame_go(page_frame(p), url, replace, p);
        return;
    }
    if (url[until(url, "#")] && same_document(url, here_url())) {
        /* It does not take back the wish for another page */
        if (!wanted.url && strcmp(url, here_url())) {
            place_keep();
            place_go(url, NEW, replace);
        }
        return;
    }
    if (!may_go())
        return;
    by_script = true;
    if (go(now, url, NULL, NULL))
        wanted.instead = replace;
    by_script = false;
}

void host_frame_go(frame *f, const char *url, bool replace, const page *by)
{
    if (f) {
        if (!leaving && f->n && may_go())
            frame_wish(f, url, NULL, false);
        return;
    }
    /* An advertisement in a frame must not take the user elsewhere */
    if (page_frame(by) && !telling && !host_same(by, now)) {
        host_log("A page in a frame wanted to replace the whole page:");
        host_log(url);
        return;
    }
    host_go(now, url, replace);
}

void host_reload(page *p)
{
    if (page_frame(p)) {
        host_frame_go(page_frame(p), url_of(p), true, p);
        return;
    }
    if (here < 0 || !may_go())
        return;
    by_script = true;
    wish(here_url(), visits[here]->body ? copy_text(visits[here]->body) : NULL, AGAIN);
    by_script = false;
}

void host_back(int steps)
{
    by_script = true;
    if (may_go())
        go_back(steps);
    by_script = false;
}

void host_put_state(page *p, const char *url, const char *state, bool push)
{
    if (here < 0 || leaving)
        return;
    if (page_frame(p)) {                /* Back does not know of it */
        struct loading *const o = page_frame(p)->own;
        char *const to = copy_text(url);
        if (to) {
            free(o->url);
            o->url = to;
        }
        free(o->state);
        o->state = state ? copy_text(state) : NULL;
        return;
    }
    if (push) {
        char title[80];
        const int from = here;
        put(title, sizeof(title), visits[here]->title);
        place_keep();
        visit_new(url, NULL, now_id);
        if (here == from && visit_count != MAX_VISITS)
            return;
        put(visits[here]->title, sizeof(title), title);
    } else {
        char *to = copy_text(url);
        if (!to)
            return;
        free(visits[here]->url);
        visits[here]->url = to;
    }
    free(visits[here]->state);
    visits[here]->state = state ? copy_text(state) : NULL;
    show_address();
    tools_changed();
}

/* ---- the window ---- */

void host_layout(page *p)
{
    (void)p;                            /* its size is that of its frame, in the page around it */
    if (now && host_stack_left() > STACK_LEFT / 2)
        show_due();
}

void host_view(const page *p, int to[6])
{
    const frame *const f = page_frame(p);
    to[0] = view_w;
    to[1] = view_h;
    if (f)
        frame_view(f, &to[0], &to[1]);
    to[2] = f ? f->x : at_x;
    to[3] = f ? f->y : at_y;
    to[4] = GetSystemMetrics(SM_CXSCREEN);
    to[5] = GetSystemMetrics(SM_CYSCREEN);
}

void host_scroll(page *p, int x, int y)
{
    if (page_frame(p))
        frame_scroll(page_frame(p), x, y);
    else
        scroll_to(x, y);
}

void host_focus(page *p, node *n)
{
    RECT r;
    if (n && editing == p && n == page_edited(p))
        return;
    if (!n && focused != p)
        return;                         /* it is in another page */
    host_layout(p);
    if (n && takes_text(node_field(n)) && GetFocus() != haddress && node_place(p, n, &r)) {
        reveal_in(p, r);
        editor_open(n);
    } else if (heditor || hchoices) {
        editor_close(true);
    }
    focus_on(p, n);
    view_changed();
}

void host_activate(node *n)
{
    host_layout(node_page(n));
    activate(n);
}

void host_submit(node *form, node *by)
{
    by_script = !telling;
    if (telling || may_go())
        submit(form, by ? node_field(by) : NULL);
    by_script = false;
}

/* The window over it has another text now, too */
void host_field(node *n)
{
    page *const p = node_page(n);
    if (heditor && editing == p && n == page_edited(p)) {
        const int size = GetWindowTextLength(heditor) + 1;
        char *t = (char *)malloc((size_t)size);
        if (t)
            GetWindowText(heditor, t, size);
        if (t && strcmp(t, field_area(p, node_field(n)))) {
            SetWindowText(heditor, field_area(p, node_field(n)));
            SendMessage(heditor, EM_SETSEL, 0, MAKELPARAM(0x7FFF, 0x7FFF));
        }
        free(t);
        typed = false;
    } else {
        view_changed();
    }
}

/* ---- localStorage and sessionStorage: until WinWeb ends ---- */

typedef struct stored {
    struct stored *next;
    int kind;
    char *of, *key, *value;             /* of: "https://host" */
} stored;

static stored *all_stored;
static uint32_t stored_bytes;

/* False: nobody else could have it again */
static bool stores(const page *p, char *of, uint32_t size)
{
    put(of, size, host_origin(p));
    return strcmp(of, "null") != 0 || !page_frame(p);
}

const void *host_stored(const page *p, int kind, const void *after, const char **key, const char **value)
{
    char of[160];
    if (!stores(p, of, sizeof(of)))
        return NULL;
    for (const stored *s = after ? ((const stored *)after)->next : all_stored; s; s = s->next)
        if (s->kind == kind && !strcmp(s->of, of)) {
            *key = s->key;
            *value = s->value;
            return s;
        }
    return NULL;
}

static void stored_free(stored *s)
{
    if (s->key && s->value)
        stored_bytes -= (uint32_t)(strlen(s->key) + strlen(s->value) + sizeof(stored));
    free(s->of);
    free(s->key);
    free(s->value);
    free(s);
}

bool host_store(const page *p, int kind, const char *key, const char *value)
{
    char of[160];
    if (!stores(p, of, sizeof(of)))
        return false;
    for (stored **at = &all_stored; *at; at = &(*at)->next) {
        stored *s = *at;
        if (s->kind != kind || strcmp(s->of, of) || strcmp(s->key, key))
            continue;
        if (value && stored_bytes - strlen(s->value) + strlen(value) > STORE_SIZE)
            return false;
        *at = s->next;
        stored_free(s);
        break;
    }
    if (!value)
        return true;
    const uint32_t bytes = (uint32_t)(strlen(key) + strlen(value) + sizeof(stored));
    stored *s = stored_bytes + bytes <= STORE_SIZE ? (stored *)calloc(1, sizeof(stored)) : NULL;
    if (!s)
        return false;
    s->kind = kind;
    s->of = copy_text(of);
    s->key = copy_text(key);
    s->value = copy_text(value);
    if (!s->of || !s->key || !s->value) {
        free(s->value);
        s->value = NULL;
        stored_free(s);
        return false;
    }
    stored_bytes += bytes;
    s->next = all_stored;
    all_stored = s;
    return true;
}

/* ---- files, requests ---- */

const char *host_text(const page *p, const char *url, uint32_t *len, const char **from)
{
    int result;
    const text *t = text_load(url, url_of(p), "*/*", &result);
    if (!t)
        return NULL;
    *len = t->len;
    *from = t->from;
    return t->data;
}

uint8_t *host_data(const char *url, uint32_t *len) { return data_decode(url, len); }

typedef struct ask {                    /* one that waits for its turn */
    struct ask *next;
    page *of;                           /* whose scripts want it */
    request r;
} ask;

static ask *asks;

static void ask_free(ask *a)
{
    free((void *)a->r.method);
    free((void *)a->r.url);
    free((void *)a->r.head);
    free((void *)a->r.type);
    free((void *)a->r.body);
    free(a);
}

static void ask_drop(ask *a)            /* for want of memory: 0, it has failed */
{
    ask **at = &asks;
    while (*at)
        at = &(*at)->next;
    *at = a;
}

static void asks_forget(const page *p)
{
    for (ask **at = &asks, *a; (a = *at) != NULL; )
        if (a->of == p) {
            *at = a->next;
            ask_free(a);
        } else {
            at = &a->next;
        }
    if (line.busy && line.asked_by == p)
        line.dropped = true;
}

void host_request(page *p, const request *r)
{
    ask *a = (ask *)calloc(1, sizeof(ask));
    if (!a)
        return;
    a->of = p;
    a->r = *r;
    a->r.method = copy_text(r->method);
    a->r.url = copy_text(r->url);
    a->r.head = copy_text(r->head);
    a->r.type = copy_text(r->type);
    uint8_t *body = r->body ? (uint8_t *)malloc(r->length + 1) : NULL;
    if (body) {
        memcpy(body, r->body, r->length);
        body[r->length] = 0;
    }
    a->r.body = body;
    ask_drop(a);
}

void host_cancel(page *p, int id)
{
    if (line.busy && line.asked == id && line.asked_by == p)
        line.dropped = true;
    for (ask **at = &asks; *at; at = &(*at)->next)
        if ((*at)->r.id == id && (*at)->of == p) {
            ask *a = *at;
            *at = a->next;
            ask_free(a);
            return;
        }
}

void host_reply_done(reply *a)
{
    free(a->url);
    free(a->head);
    free(a->data);
    memset(a, 0, sizeof(*a));
}

/* The value of a field in "Name: value\n" ..., or NULL */
static const char *head_value(const char *head, const char *name)
{
    const uint32_t n = (uint32_t)strlen(name);
    for (const char *t = head; t && *t; t += until(t, "\n"), t += *t == '\n')
        if (begins(t, name) && t[n] == ':') {
            for (t += n + 1; *t == ' '; t++) {}
            return t;
        }
    return NULL;
}

/* Another server has to say that this page may read what it answers */
static bool allowed(const char *head, const char *origin, bool credentials)
{
    const char *t = head_value(head, "access-control-allow-origin");
    const uint32_t n = (uint32_t)strlen(origin);
    return t && ((*t == '*' && !credentials) || (!strncmp(t, origin, n) && (t[n] < '.')));
}

/* Something that a form or a picture could not ask for, too */
static bool unusual(const request *r)
{
    if (strcmp(r->method, "GET") && strcmp(r->method, "HEAD") && strcmp(r->method, "POST"))
        return true;
    if (r->body && r->type[0] && !begins(r->type, "text/plain") && !begins(r->type, "multipart/form-data") &&
        !begins(r->type, "application/x-www-form-urlencoded"))
        return true;
    for (const char *t = r->head; *t; t += until(t, "\n"), t += *t == '\n')
        if (!begins(t, "accept") && !begins(t, "content-language"))
            return true;
    return false;
}

/* The names in r->head, for the question before the request */
static void head_names(const request *r, char *to, uint32_t size)
{
    to[0] = 0;
    if (r->body && r->type[0])
        append(to, size, "content-type");
    for (const char *t = r->head; *t; t += until(t, "\n"), t += *t == '\n') {
        char name[80];
        put(name, sizeof(name), t);
        name[until(name, ":\r\n")] = 0;
        if (to[0])
            append(to, size, ",");
        append(to, size, name);
    }
}

static int ask_now(const page *p, const request *r, reply *to)
{
    char origin[160], its[160];
    dos_net_request q = { sizeof(q), r->url, (const char *)r->body, net_fields, NULL, r->method,
                          r->type[0] ? r->type : "text/plain", r->length };
    char *lines = (char *)malloc(FIELDS_SIZE);
    put(origin, sizeof(origin), host_origin(p));
    origin_of(r->url, its, sizeof(its));
    const bool cross = strcmp(origin, its) != 0;
    int result = DOS_NET_FAILED;
    memset(to, 0, sizeof(*to));
    if (!lines || line.busy || !begins(r->url, "http") || only_watches(r->url)) {
        free(lines);
        return DOS_NET_DONE;            /* the line is all right, but there is no answer */
    }
    bool good = true;
    line.with_timers = r->id != 0;
    line.asked = r->id;
    line.asked_by = p;
    if (cross && unusual(r)) {
        char *names = (char *)malloc(1000);
        dos_net_request before = { sizeof(before), r->url, NULL, net_fields, "*/*", "OPTIONS", NULL, 0 };
        if (names) {
            head_names(r, names, 1000);
            wsprintf(lines, "Origin: %s\r\nAccess-Control-Request-Method: %s\r\n", (LPSTR)origin, (LPSTR)r->method);
            if (names[0]) {
                append(lines, FIELDS_SIZE, "Access-Control-Request-Headers: ");
                append(lines, FIELDS_SIZE, names);
                append(lines, FIELDS_SIZE, "\r\n");
            }
        }
        free(names);
        in_clear();
        in.put = collect;
        in.limit = MAX_TEXT;
        line.lines = lines;
        line.foreign = line.heads = true;
        result = fetch_as(&before);
        good = result == DOS_NET_DONE && in.status < 300 && allowed(line.head, origin, r->credentials == 2);
    }
    if (good && !line.dropped) {
        put(lines, FIELDS_SIZE, r->head);
        if (!head_value(lines, "accept"))
            append(lines, FIELDS_SIZE, "Accept: */*\r\n");
        if (cross || (strcmp(r->method, "GET") && strcmp(r->method, "HEAD"))) {
            append(lines, FIELDS_SIZE, "Origin: ");
            append(lines, FIELDS_SIZE, origin);
            append(lines, FIELDS_SIZE, "\r\n");
        }
        if (begins(origin, "http")) {
            append(lines, FIELDS_SIZE, "Referer: ");
            append(lines, FIELDS_SIZE, origin);
            append(lines, FIELDS_SIZE, "/\r\n");
        }
        in_clear();
        in.put = collect;
        in.limit = MAX_TEXT;
        line.lines = lines;
        line.foreign = !r->credentials || (r->credentials == 1 && cross) || (page_frame(p) && own_of(p)->foreign);
        line.heads = true;
        result = fetch_as(&q);
        good = result == DOS_NET_DONE && !in.lost && in.status &&
               (!cross || allowed(line.head, origin, r->credentials == 2));
        if (cross && result == DOS_NET_DONE && !good) {
            put(lines, 400, "The server does not let this page read ");
            append(lines, 400, r->url);
            host_log(lines);
        }
    } else if (cross) {
        good = false;
    }
    if (good) {
        to->status = in.status;
        to->url = in.from;
        to->head = line.head;
        to->data = in.data;
        to->len = in.len;
        in.from = NULL;
        in.data = NULL;
        line.head = NULL;
        line.head_room = 0;
    }
    in_clear();
    free(lines);
    /* This page may go while the next one is on its way, which is not to be dropped then */
    line.asked_by = NULL;
    return result;
}

void host_request_now(page *p, const request *r, reply *to) { ask_now(p, r, to); }

/* The next request of the scripts. False: there is none. */
static bool request_next(void)
{
    ask *const a = asks;
    reply to;
    if (!a || !now || rest_stopped)
        return false;
    asks = a->next;
    a->next = NULL;
    stop = false;
    work(true);
    memset(&to, 0, sizeof(to));
    const int result = a->r.method && a->r.url && a->r.head && a->r.type ? ask_now(a->of, &a->r, &to) : DOS_NET_DONE;
    if (!line.dropped && !step_ended(result) && !rest_stopped && wanted.how == SAVE) {
        a->next = asks;                 /* once more, after that */
        asks = a;
    } else {
        if (!line.dropped && !leaves() && !closing)
            js_answer(a->of, a->r.id, &to);
        ask_free(a);
    }
    host_reply_done(&to);
    return true;
}

/* ---- the scripts of the page ---- */

/* The next step of a page's scripts. False: nothing is to be done. */
static bool script_next(page *p)
{
    struct loading *const o = own_of(p);
    const char *url;
    int result = DOS_NET_DONE;
    if (rest_stopped)
        return false;
    stop = false;
    if (unsaid > 1 && !js_complete(p)) {
        unsaid = 1;
        say("Running the scripts of the page...");
    }
    if (!o->script) {
        if (!js_next(p, &url))
            return false;
        sheets_tell(p);
        o->script = url ? copy_text(url) : NULL;
        if (url && !o->script)
            js_loaded(p, NULL, 0, NULL);
    }
    if (o->script) {
        work(true);
        int i, count = js_files(p, &i);
        wsprintf(line.of, "script %d of %d", i, count);
        text *t = text_load(o->script, base_of(p), "*/*", &result);
        line.of[0] = 0;
        if (!step_ended(result) && !t)
            return true;                /* the page goes, or it waits for the line */
        if (t && !begins(o->script, "data:")) {
            char told[NAME_SIZE + 20] = "Running ";
            line_names(o->script);
            append(told, sizeof(told), line.file);
            append(told, sizeof(told), "...");
            say(told);
        }
        free(o->script);
        o->script = NULL;
        js_loaded(p, t ? t->data : NULL, t ? t->len : 0, t ? t->from : NULL);
        if (t)
            t->done = true;
    }
    return true;
}

static bool any_runs(void)
{
    page *p = now;
    while (p && !js_runs(p))
        p = page_next(now, p);
    return p != NULL;
}

static bool any_watches(int what)
{
    page *p = now;
    while (p && !js_watches(p, what))
        p = page_next(now, p);
    return p != NULL;
}

/* ---- keys and clicks, for the scripts first ---- */

typedef struct kept { MSG m; int with; } kept;
static kept kept_ones[24];
static int kept_count;

static bool field_key(HWND h, int vk);

static bool scrolls(int vk)             /* and nothing else, if no script wants it */
{
    return vk == VK_UP || vk == VK_DOWN || vk == VK_LEFT || vk == VK_RIGHT || vk == VK_PRIOR ||
           vk == VK_NEXT || vk == VK_HOME || vk == VK_END;
}

/* Whether scripts may get to know of the message */
static bool for_scripts(const MSG *m)
{
    const int vk = (int)m->wParam;
    if (!any_runs() || !m->hwnd || (m->hwnd != hview && m->hwnd != heditor && m->hwnd != hchoices))
        return false;
    switch (m->message) {
    case WM_KEYDOWN:
        if (vk == VK_ESCAPE && (js_busy() || (working && m->hwnd == hview)))
            return false;
        return any_watches(WATCH_KEYS) || (m->hwnd == hview ? !scrolls(vk) :
               vk == VK_RETURN || vk == VK_TAB || vk == VK_ESCAPE);
    case WM_KEYUP:
        return any_watches(WATCH_KEYS);
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
    case WM_LBUTTONUP:
    case WM_USER:
        return m->hwnd == hview;
    case WM_MOUSEMOVE:
        return m->hwnd == hview && any_watches(WATCH_MOVE);
    default:
        return false;
    }
}

static void keep_message(const MSG *m)
{
    kept *last = kept_count ? &kept_ones[kept_count - 1] : NULL;
    if (m->message != WM_MOUSEMOVE)
        script_wishes = 0;              /* the user is there */
    if (!last || m->message != WM_MOUSEMOVE || last->m.message != WM_MOUSEMOVE) {
        if (kept_count == (int)(sizeof(kept_ones) / sizeof(kept_ones[0])))
            return;                     /* as a full keyboard buffer */
        last = &kept_ones[kept_count++];
    }
    last->m = *m;
    last->with = (GetKeyState(VK_CONTROL) < 0 ? WITH_CTRL : 0) | (GetKeyState(VK_SHIFT) < 0 ? WITH_SHIFT : 0) |
                 (GetKeyState(VK_MENU) < 0 ? WITH_ALT : 0);
}

/* The character of a key as far as scripts want to know it: of an English keyboard */
static uint32_t key_character(int vk, int with)
{
    static const char plain[] = ";=,-./`", upper[] = ":+<_>?~", more[] = "[\\]'", more_upper[] = "{|}\"",
                      digits[] = ")!@#$%^&*(";
    const bool shift = (with & WITH_SHIFT) != 0;
    if (vk >= 'A' && vk <= 'Z')
        return (uint32_t)(shift != ((GetKeyState(VK_CAPITAL) & 1) != 0) ? vk : vk + 0x20);
    if (vk >= '0' && vk <= '9')
        return (uint32_t)(shift ? digits[vk - '0'] : vk);
    if (vk >= 0x60 && vk <= 0x69)       /* the numeric pad */
        return (uint32_t)(vk - 0x60 + '0');
    if (vk >= 0xBA && vk <= 0xC0)
        return (uint8_t)(shift ? upper : plain)[vk - 0xBA];
    if (vk >= 0xDB && vk <= 0xDE)
        return (uint8_t)(shift ? more_upper : more)[vk - 0xDB];
    return vk == VK_SPACE ? ' ' : 0;
}

/* What has been typed since the last time */
static void typed_tell(void)
{
    page *const p = editing;
    node *const n = typed && heditor && p ? page_edited(p) : NULL;
    if (typed && editor_sync() && n && js_runs(p))
        js_tell(p, "input", n, NULL);
}

static void mouse_tell(const target *t, const char *type, int x, int y)
{
    if (!t->at || t->bars || !js_runs(t->p))
        return;
    in_frame(t->p, &x, &y);
    js_mouse(t->p, t->at, type, x, y, 0);
}

static bool key_tell(const char *type, int vk, int with, bool again_)
{
    page *const p = focused ? focused : now;
    return !js_runs(p) || !js_watches(p, WATCH_KEYS) ||
           js_key(p, focus_now(), type, vk, key_character(vk, with), with, again_);
}

static void deliver(const kept *k)
{
    MSG m = k->m, c;
    target t;
    const HWND h = m.hwnd;
    const int x = (int16_t)LOWORD(m.lParam), y = (int16_t)HIWORD(m.lParam), vk = (int)m.wParam;
    if (h != hview && h != heditor && h != hchoices)
        return;                         /* the field is not there any more */
    with_keys = k->with;
    memset(&t, 0, sizeof(t));
    if (m.message >= WM_MOUSEFIRST && m.message <= WM_MOUSELAST && !page_at(now, x + at_x, y + at_y, &t))
        t.at = NULL;
    switch (m.message) {
    case WM_KEYDOWN:
        typed_tell();
        if (!key_tell("keydown", vk, k->with, (m.lParam & 0x40000000) != 0))
            return;
        if ((h != hview && h != heditor && h != hchoices) || (h != hview && field_key(h, vk)))
            return;
        TranslateMessage(&m);
        DispatchMessage(&m);
        while (h == heditor && PeekMessage(&c, h, WM_CHAR, WM_CHAR, PM_REMOVE))
            DispatchMessage(&c);
        typed_tell();
        return;
    case WM_KEYUP:
        DispatchMessage(&m);
        key_tell("keyup", vk, k->with, false);
        return;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK: {
        mouse_tell(&t, "mousedown", x, y);
        page *const p = focused;
        node *const had = focus_now();
        DispatchMessage(&m);            /* it closes the editor */
        if (!page_at(now, x + at_x, y + at_y, &t))
            t.at = NULL;
        if (had && p && page_focused(p, &t) == had) {
            target there;
            const bool on = page_at(now, x + at_x, y + at_y, &there);
            if (!on || there.p != p || node_active(p, there.at) != had) {
                page_focus_on(p, NULL);
                js_tell(p, "blur", had, NULL);
            }
        }
        return;
    }
    case WM_LBUTTONUP:
        mouse_tell(&t, "mouseup", x, y);
        break;
    case WM_MOUSEMOVE:
        mouse_tell(&t, "mousemove", x, y);
        if (GetCapture() == hview)      /* a scroll bar of a frame */
            DispatchMessage(&m);
        return;
    default:
        break;
    }
    DispatchMessage(&m);
}

/* All that has been kept, and with `timers` those that are due */
static void serve(bool timers)
{
    static uint32_t last;               /* the timers must not hold up the network */
    if (!now || js_busy() || telling)
        return;
    telling = true;
    while (kept_count && any_runs() && !closing && !leaves()) {
        const kept k = kept_ones[0];
        memmove(kept_ones, kept_ones + 1, (size_t)--kept_count * sizeof(kept));
        deliver(&k);
        came = true;
    }
    if (!leaves())
        typed_tell();
    for (page *p = now; p && !leaves(); p = page_next(now, p)) {
        struct loading *const o = own_of(p);
        char *const from = o->went_from;
        const bool moved = o->scrolled, size = o->resized;
        o->went_from = NULL;
        o->scrolled = o->resized = false;
        if (from && js_runs(p))
            js_went(p, host_state(p), from, url_of(p));
        free(from);
        if (moved && js_runs(p) && !leaves() && js_watches(p, WATCH_SCROLL))
            js_moved(p, false);
        if (size && js_runs(p) && !leaves())
            js_moved(p, true);
    }
    telling = false;
    if (!timers || GetTickCount() - last <= 60)
        return;
    for (page *p = now; p && !leaves() && !closing; p = page_next(now, p))
        if (js_runs(p) && js_wait(p) == 0) {
            js_tick(p);
            last = GetTickCount();
        }
}

/* The page on display goes: so does what was meant for it */
static void scripts_forget(void)
{
    kept_count = 0;
    typed = false;
    dialogs = 0;
    free(whole.went_from);
    free(whole.script);
    memset(&whole, 0, sizeof(whole));
    while (asks) {
        ask *a = asks;
        asks = a->next;
        ask_free(a);
    }
}

/* ---- the loop ---- */

/* One step of what is still to be done for the page and those in it. False: nothing is. */
static bool step_next(void)
{
    for (page *p = now; p; p = page_next(now, p))
        if (sheet_next(p) || script_next(p))
            return true;
    return request_next() || (now && !js_busy() && js_mail()) || frame_next() || frames_tell() || picture_next();
}

static void hover_again(void);

/* How long until the page should be laid out again: a long one takes time */
static int until_show(void)
{
    const uint32_t since = GetTickCount() - shown_at, pause = came ? 0 : 100 + shown_for * 2;
    return !now || (!page_changed(now) && !frames_show(0)) ? -1 : since >= pause ? 0 : (int)(pause - since);
}

static void run(void)
{
    MSG m;
    bool loaded = false, came_more = false;
    int how = NEW, placed = 0;
    while (!closing) {
        if (wanted.url || wanted.how == CONNECT) {
            how = wanted.how;
            load();                     /* it says how that has ended */
            placed = at_y;
            loaded = true;
            came_more = false;
            continue;
        }
        stop = false;
        if (clear_files) {              /* nothing is read or written there now */
            clear_files = false;
            files_start();              /* they may be there from before */
            cache_clear();
            while (text_drop(ANY)) {}
            say("The files on the disk are deleted.");
        }
        frames_sweep();
        serve(true);
        if (leaves() || closing)
            continue;
        if (until_show() == 0 && !page_sheet(now)) {
            show_due();
            came = false;
            if (said_blank && now && !page_blank(now))
                say_done();             /* a script has made something */
        }
        if (step_next()) {
            came_more = true;
            continue;
        }
        if (loaded || came_more)
            show_due();
        if (!rest_stopped && plainer(loaded || came_more))
            continue;
        if ((came_more || unsaid) && !rest_stopped)
            say_done();
        unsaid = 0;
        if (loaded && now && at_y == placed && how != SAVE && how != CONNECT) {
            show_due();
            page_place(how);            /* it may be elsewhere now */
            target t;
            if (how == NEW && !at_y && GetFocus() == hview && !page_focused(now, &t))
                focus_text(true);
        }
        if (loaded || came_more) {
            texts_rest();
            cache_save();
            hover_again();
        }
        loaded = came_more = false;
        work(false);
        int pause = -1;
        for (page *p = now; p; p = page_next(now, p)) {
            const int due = js_wait(p);
            pause = due >= 0 && (pause < 0 || due < pause) ? due : pause;
        }
        const int next = until_show();
        pause = pause < 0 || (next >= 0 && next < pause) ? next : pause;
        if (pause == 0) {
            pump();
            continue;
        }
        if (pause > 0)                  /* WM_TIMER only ends GetMessage() */
            SetTimer(hmain, 2, (UINT)(pause > 60000 ? 60000 : pause), NULL);
        if (!GetMessage(&m, 0, 0, 0))
            break;
        KillTimer(hmain, 2);
        handle(&m);
        pump();
    }
}

/* ---------------------------------------------------------------- commands */

static char find_what[80];
static FINDREPLACE fr;

/* From the page in which the last place was on, through all of them. False: there is no more. */
static bool find_from(page *p, bool on, int y)
{
    RECT r;
    for (; p; p = page_next(now, p), on = false, y = 0) {
        if (page_find(p, find_what, (fr.Flags & FR_MATCHCASE) != 0, on, y, &r)) {
            found_in = p;
            reveal_in(p, r);
            return true;
        }
    }
    return false;
}

static void find(bool again)
{
    if (!now || !find_what[0])
        return;
    page *p = now;
    while (p && p != found_in)          /* it may have gone */
        p = page_next(now, p);
    if (!(again && p ? find_from(p, true, 0) : find_from(now, false, at_y)) && !(!again && find_from(now, false, 0)))
        MessageBox(hfind ? hfind : hmain, again ? "There is no other place with this text." :
                   "The text is not on this page.", "WinWeb", MB_OK | MB_ICONINFORMATION);
    view_changed();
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
    char *t = (char *)take(URL_SIZE);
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
    char *t = here >= 0 ? (char *)take(URL_SIZE) : NULL;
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
    char *t = (char *)take(URL_SIZE);
    if (t && mark_get(i, t, URL_SIZE) && t[until(t, "|")])
        go(NULL, t + until(t, "|") + 1, NULL, NULL);
    free(t);
}

static void mark_remove(int i)
{
    char *t = (char *)take(URL_SIZE);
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
    char *t = (char *)take(URL_SIZE);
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

/* The page on display with other settings: without the network, if possible */
static void page_again(void)
{
    if (here < 0)
        return;
    wish(here_url(), NULL, copy_find(visits[here]->id) || begins(here_url(), "about:") ? here : AGAIN);
    again = true;
}

static void link_wish(const page *p, const char *address, int how)
{
    char *url = (char *)take(URL_SIZE);
    if (url && p && resolve(url, base_of(p), address)) {
        if (how == IDM_LINK_COPY)
            to_clipboard(url);
        else
            wish(url, NULL, how);
    }
    free(url);
}

static void command(int id)
{
    if (GetFocus() == haddress && (id == IDM_BACK || id == IDM_FORWARD || id == IDM_HOME ||
                                   id == IDM_RELOAD || id == IDM_KEYS || id == IDM_FIELD || id >= IDM_MARK))
        SetFocus(hview);                /* it is about the page, and the address may be another one then */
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
            char *url = (char *)take(URL_SIZE);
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
        for (page *p = now; p && (working || js_busy()); p = page_next(now, p))
            js_stop(p);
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
            rest_stopped = false;
            pictures_want();
        } else {
            rest_stopped = true;
            stop = stop || (line.busy && begins(line.of, "picture"));
        }
        break;
    case IDM_STYLES:
        styles_on = !styles_on;
        set_number("Styles", styles_on);
        page_again();
        break;
    case IDM_SCRIPTS:
        scripts_on = !scripts_on;
        set_number("Scripts", scripts_on);
        page_again();
        break;
    case IDM_FRAMES:
        frames_on = !frames_on;
        set_number("Frames", frames_on);
        page_again();
        break;
    case IDM_KEEP:
        keeps_files = !keeps_files;
        set_number("Cache", keeps_files);
        if (keeps_files && !files_start())
            MessageBox(hmain, "WinWeb cannot write to the directory for these files: CacheDir in WINWEB.INI, or "
                              "WEBCACHE in the Windows directory.", "WinWeb", MB_OK | MB_ICONEXCLAMATION);
        break;
    case IDM_KEEP_CLEAR:
        clear_files = true;
        break;
    case IDM_MESSAGES:
        wish("about:scripts", NULL, NEW);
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
                          "HTML with tables and forms, CSS, JavaScript; GIF, PNG and JPEG.\n"
                          "HTTP and HTTPS through the modem.",
                   "About WinWeb", MB_OK | MB_ICONINFORMATION);
        break;
    case IDM_ADDRESS:
        SetFocus(haddress);
        SendMessage(haddress, EM_SETSEL, 0, MAKELPARAM(0, -1));
        break;
    case IDM_FIELD:
        focus_text(false);
        break;
    case IDM_LINK_OPEN:
        if (menu_target.link)
            go(menu_target.p, link_address(menu_target.link), NULL, node_target(menu_target.link));
        break;
    case IDM_FRAME_OPEN:
        if (menu_target.p && page_frame(menu_target.p))
            wish(url_of(menu_target.p), NULL, NEW);
        break;
    case IDM_LINK_SAVE:
        if (menu_target.link)
            link_wish(menu_target.p, link_address(menu_target.link), SAVE);
        break;
    case IDM_LINK_COPY:
        if (menu_target.link)
            link_wish(menu_target.p, link_address(menu_target.link), IDM_LINK_COPY);
        break;
    case IDM_PICTURE_SHOW:
        if (menu_target.image)
            go(menu_target.p, image_address(menu_target.image), NULL, "_top");
        break;
    case IDM_PICTURE_SAVE:
        if (menu_target.image)
            link_wish(menu_target.p, image_address(menu_target.image), SAVE);
        break;
    case IDM_PICTURE_COPY:
        if (menu_target.image)
            link_wish(menu_target.p, image_address(menu_target.image), IDM_LINK_COPY);
        break;
    default:
        break;
    }
}

/* ----------------------------------------------------- the window of the page */

/* Part of the page, r, into a DC that has x, y of the page at 0, 0 */
static void view_draw(HDC dc, const RECT *r, int x, int y)
{
    SetBkColor(dc, now ? colours_solid(page_back(now)) : RGB(255, 255, 255));
    ExtTextOut(dc, 0, 0, ETO_OPAQUE, r, NULL, 0, NULL);
    if (now)
        page_draw(now, dc, r, x, y);
}

/* Not straight into the window, where one would see it come: the background
 * first, then what is on it */
static void view_paint(HWND h)
{
    enum { ROWS = 2 * TILE_H };
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    const HPALETTE palette = colours_palette();
    HPALETTE old = 0;
    if (palette) {
        old = SelectPalette(dc, palette, FALSE);
        RealizePalette(dc);
    }
    const RECT *const all = &ps.rcPaint;
    const int left = all->left & ~7, width = all->right - left;
    HDC mem = all->right > all->left && all->bottom > all->top ? CreateCompatibleDC(dc) : 0;
    HBITMAP rows = mem ? CreateCompatibleBitmap(dc, width, ROWS) : 0;
    if (rows) {
        const HGDIOBJ was = SelectObject(mem, rows);
        if (palette)
            SelectPalette(mem, palette, FALSE);
        for (int top = all->top / ROWS * ROWS; top < all->bottom; top += ROWS) {
            const RECT r = { all->left, top, all->right, top + ROWS }, in = { 0, 0, width, ROWS };
            if (!RectVisible(dc, &r))
                continue;
            view_draw(mem, &in, at_x + left, at_y + top);
            BitBlt(dc, left, top, width, ROWS, mem, 0, 0, SRCCOPY);
        }
        SelectObject(mem, was);
        DeleteObject(rows);
    } else {
        view_draw(dc, all, at_x, at_y);
    }
    if (mem)
        DeleteDC(mem);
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
    if (menu_target.p && page_frame(menu_target.p) && !begins(url_of(menu_target.p), "about:")) {
        AppendMenu(m, MF_STRING, IDM_FRAME_OPEN, "Open &Frame in the Window");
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

/* The Menu key: for the link or field that has the focus */
static void view_menu(void)
{
    target t;
    int x = 8, y = 8;
    editor_close(true);
    if (focused && page_focused(focused, &t)) {
        in_window(focused, &t.rect);
        const int left = t.rect.left + 4, middle = (t.rect.top + t.rect.bottom) / 2;
        if (left >= 0 && left < view_w && middle >= 0 && middle < view_h) {
            x = left;
            y = middle;
        }
    }
    view_menu_at(x, y);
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
        char *url = (char *)take(URL_SIZE);
        SetCursor(hand);
        if (url)
            say_hover(resolve(url, base_of(t.p), link_address(t.link)) ? url : link_address(t.link));
        free(url);
        return;
    }
    SetCursor((t.field && node_field(t.field)->type >= FIELD_SUBMIT) || (t.at && node_hand(t.p, t.at)) ? hand : arrow);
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
    node *n;
    switch (vk) {
    case VK_UP:
        scroll_by(0, -LINE, false);
        break;
    case VK_DOWN:
        scroll_by(0, LINE, false);
        break;
    case VK_LEFT:
        scroll_by(-LINE, 0, false);
        break;
    case VK_RIGHT:
        scroll_by(LINE, 0, false);
        break;
    case VK_PRIOR:
        scroll_by(0, -1, true);
        break;
    case VK_NEXT:
        scroll_by(0, 1, true);
        break;
    case VK_SPACE:
        if (focused && (n = page_focused(focused, &t)) != NULL && node_field(n)) {
            click(n, 0, 0, 0);
            break;
        }
        scroll_by(0, shift ? -1 : 1, true);
        break;
    case VK_HOME:
        scroll_to(0, 0);
        break;
    case VK_END:
        scroll_to(at_x, most_y());
        break;
    case VK_TAB:                        /* the address is before the first and after the last */
        if (!focus_next(shift ? -1 : 1))
            command(IDM_ADDRESS);
        break;
    case VK_RETURN:
        if (focused && (n = page_focused(focused, &t)) != NULL)
            click(n, 0, 0, 0);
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

/* Where a point of the window is on a scroll bar of the frame */
static int on_bar(const frame *f, bool right, int x, int y)
{
    int from_x, from_y;
    page_origin(f->p, &from_x, &from_y);
    return right ? y + at_y - from_y - f->y : x + at_x - from_x - f->x;
}

/* On the thumb: where in it. Else -1, and it goes on by a page. */
static int bar_press(frame *f, int x, int y, bool *right)
{
    int w, h, length, thumb, size;
    frame_view(f, &w, &h);
    *right = f->right && on_bar(f, false, x, y) >= w;
    const int at = on_bar(f, *right, x, y);
    frame_bar(f, *right, &length, &thumb, &size);
    if (at >= length)
        return -1;                      /* the corner */
    if (at >= thumb && at < thumb + size)
        return at - thumb;
    const int step_ = (at < thumb ? -1 : 1) * (*right ? h : w) * 7 / 8;
    frame_scroll(f, f->x + (*right ? 0 : step_), f->y + (*right ? step_ : 0));
    return -1;
}

static void bar_drag(frame *f, bool right, int x, int y, int grabbed)
{
    int w, h, length, thumb, size;
    frame_view(f, &w, &h);
    frame_bar(f, right, &length, &thumb, &size);
    if (length <= size)
        return;
    const int64_t far = right ? page_height(f->p) - h : page_width(f->p) - w;
    const int to = (int)((on_bar(f, right, x, y) - grabbed) * far / (length - size));
    frame_scroll(f, right ? f->x : to, right ? to : f->y);
}

static LRESULT CALLBACK ViewProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    static const node *pressed;         /* only compared, the page may have gone meanwhile */
    static int presses;                 /* 2: a double click */
    static bool dragged, right;         /* a scroll bar of the frame of `dragged_in` */
    static const page *dragged_in;
    static int grabbed;                 /* where in its thumb */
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
        if (dragged) {
            page *p = now;
            while (p && p != dragged_in)
                p = page_next(now, p);
            if (p && page_frame(p))
                bar_drag(page_frame(p), right, x, y, grabbed);
            return 0;
        }
        view_hover(x, y);
        return 0;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
        editor_close(true);
        SetFocus(h);
        pressed = NULL;
        presses = msg == WM_LBUTTONDBLCLK ? 2 : 1;
        if (!now)
            return 0;
        if (!page_at(now, x + at_x, y + at_y, &t)) {
            if (focused && focused != now) {        /* the arrow keys are for the page again */
                focus_on(now, NULL);
                view_changed();
            }
            return 0;
        }
        if (t.bars) {
            grabbed = bar_press(t.bars, x, y, &right);
            if (grabbed >= 0) {
                dragged = true;
                dragged_in = t.bars->p;
                SetCapture(h);
            }
            return 0;
        }
        if (focused != t.p) {
            focus_on(t.p, NULL);
            view_changed();
        }
        pressed = node_active(t.p, t.at) ? node_active(t.p, t.at) : t.at;
        return 0;
    case WM_LBUTTONUP:
        if (dragged) {
            dragged = false;
            ReleaseCapture();
            return 0;
        }
        if (pressed && now && page_at(now, x + at_x, y + at_y, &t) && !t.bars && t.at &&
            (node_active(t.p, t.at) ? node_active(t.p, t.at) : t.at) == pressed)
            click(t.at, x, y, presses);
        pressed = NULL;
        return 0;
    case WM_RBUTTONUP:
        editor_close(true);
        view_menu_at(x, y);
        return 0;
    case WM_CONTEXTMENU:                /* only from the keyboard */
        view_menu();
        return 0;
    case WM_COMMAND:
        if ((heditor && (HWND)LOWORD(lp) == heditor && HIWORD(lp) == EN_KILLFOCUS) ||
            (hchoices && (HWND)LOWORD(lp) == hchoices && HIWORD(lp) == LBN_KILLFOCUS))
            PostMessage(h, WM_USER, wp, lp);            /* it is still busy */
        else if (hchoices && (HWND)LOWORD(lp) == hchoices && HIWORD(lp) == LBN_SELCHANGE &&
                 editing && page_edited(editing) && !node_field(page_edited(editing))->many && !choosing)
            PostMessage(h, WM_USER, wp, lp);
        else if (heditor && (HWND)LOWORD(lp) == heditor && HIWORD(lp) == EN_CHANGE)
            typed = true;
        return 0;
    case WM_USER:                       /* not one that has been opened since */
        if (HIWORD(lp) == LBN_SELCHANGE || (GetFocus() != heditor && GetFocus() != hchoices))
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
            char *t = (char *)take(URL_SIZE);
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
            focus_next(GetKeyState(VK_SHIFT) < 0 ? -1 : 1);
        } else {
            return false;
        }
        return true;
    }
    page *const p = editing;
    if (!p || !page_edited(p) || (h != heditor && h != hchoices))
        return false;
    field *const f = node_field(page_edited(p));
    if (vk == VK_TAB) {
        if (!focus_next(GetKeyState(VK_SHIFT) < 0 ? -1 : 1))
            command(IDM_ADDRESS);
    } else if (vk == VK_ESCAPE) {
        editor_close(false);
    } else if (vk == VK_RETURN && f->type != FIELD_AREA) {
        node *const n = f->n, *const form = field_form(p, n);
        const bool sends = f->type != FIELD_SELECT;
        editor_close(true);
        if (sends && form && form_button(p, form))
            click(form_button(p, form), 0, 0, 0);
        else if (sends && form && telling && js_runs(p))
            js_tell(p, "submit", form, NULL);
        else if (sends && form)
            submit(form, NULL);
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
    const bool scripts = for_scripts(m);
    if (!scripts && m->message == WM_KEYDOWN && field_key(m->hwnd, (int)m->wParam))
        return;
    if (TranslateAccelerator(hmain, keys, m))
        return;
    if (scripts) {
        keep_message(m);                /* serve() */
        return;
    }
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

static void buttons_draw(HDC dc)
{
    box(dc, 0, 0, TOOLS_W, TOOLS - 1, COLOR_BTNFACE);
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
}

static void status_draw(HDC dc)
{
    RECT r;
    status_rect(&r);
    box(dc, 0, r.top, r.right, 1, COLOR_WINDOWFRAME);
    const char *const t = hover[0] ? hover : status;
    status_text(dc, t);
    if (!working) {                     /* there is time to learn the keys */
        static const char hint[] = "F6: address   Tab: links and fields   F1: keys";
        const HGDIOBJ old = SelectObject(dc, small_font);
        const int wide = LOWORD(GetTextExtent(dc, hint, sizeof(hint) - 1));
        if (LOWORD(GetTextExtent(dc, t, (int)strlen(t))) + wide + 40 < r.right)
            TextOut(dc, r.right - wide - 6, r.top + 3, hint, sizeof(hint) - 1);
        SelectObject(dc, old);
    }
}

/* These change often: not one thing after the other in the window */
static void draw_whole(HDC dc, const RECT *r, void (*draw)(HDC dc))
{
    if (!RectVisible(dc, r))
        return;
    const int w = r->right - r->left, h = r->bottom - r->top;
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP all = mem ? CreateCompatibleBitmap(dc, w, h) : 0;
    if (all) {
        const HGDIOBJ was = SelectObject(mem, all);
        SetViewportOrg(mem, -r->left, -r->top);
        draw(mem);
        BitBlt(dc, r->left, r->top, w, h, mem, r->left, r->top, SRCCOPY);
        SelectObject(mem, was);
        DeleteObject(all);
    } else {
        draw(dc);
    }
    if (mem)
        DeleteDC(mem);
}

static void main_paint(HWND h)
{
    const RECT buttons = { 0, 0, TOOLS_W, TOOLS - 1 };
    PAINTSTRUCT ps;
    RECT r;
    HDC dc = BeginPaint(h, &ps);
    draw_whole(dc, &buttons, buttons_draw);
    status_rect(&r);
    draw_whole(dc, &r, status_draw);
    box(dc, TOOLS_W, 0, r.right - TOOLS_W, TOOLS - 1, COLOR_BTNFACE);
    box(dc, 0, TOOLS - 1, r.right, 1, COLOR_WINDOWFRAME);
    EndPaint(h, &ps);
}

static void main_size(int w, int h)
{
    const int left = 4 + 4 * BUTTON + 6, height = h - TOOLS - line_height;
    const int high = view_h;
    MoveWindow(haddress, left, 4, w - left - 4 > 0 ? w - left - 4 : 0, TOOLS - 9, TRUE);
    MoveWindow(hview, 0, TOOLS, w, height > 0 ? height : 0, TRUE);
    InvalidateRect(hmain, NULL, FALSE);
    if (w && (w != window_w || (high != view_h && now && page_set(now)))) {
        window_w = w;
        whole.resized = true;
        view_measure();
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
        CheckMenuItem(m, IDM_STYLES, styles_on ? MF_CHECKED : MF_UNCHECKED);
        CheckMenuItem(m, IDM_SCRIPTS, scripts_on ? MF_CHECKED : MF_UNCHECKED);
        CheckMenuItem(m, IDM_FRAMES, frames_on ? MF_CHECKED : MF_UNCHECKED);
        CheckMenuItem(m, IDM_KEEP, keeps_files ? MF_CHECKED : MF_UNCHECKED);
        for (int i = 0; i < 3; i++)
            CheckMenuItem(m, (UINT)(IDM_SMALL + i), i == text_size ? MF_CHECKED : MF_UNCHECKED);
        return 0;
    }
    case WM_TIMER:
        if (wp != 1)
            return 0;
        KillTimer(h, 1);
        if (now && !working) {
            int seconds;
            const char *url = page_refresh(now, &seconds);
            const int count = refreshes;
            if (url && go(now, url, NULL, NULL)) {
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
    AppendMenu(m, MF_STRING, IDM_STYLES, "Use St&yle Sheets");
    AppendMenu(m, MF_STRING, IDM_SCRIPTS, "Run S&cripts");
    AppendMenu(m, MF_STRING, IDM_FRAMES, "Show &Frames");
    AppendMenu(m, MF_STRING, IDM_KEEP, "&Keep Files on Disk");
    AppendMenu(m, MF_STRING, IDM_KEEP_CLEAR, "&Delete Kept Files");
    AppendMenu(m, MF_SEPARATOR, 0, NULL);
    AppendMenu(m, MF_STRING, IDM_SOURCE, "S&ource");
    AppendMenu(m, MF_STRING, IDM_MESSAGES, "Page Messa&ges");
    m = popup(bar, "&Go");
    AppendMenu(m, MF_STRING, IDM_BACK, "&Back\tAlt+Left");
    AppendMenu(m, MF_STRING, IDM_FORWARD, "&Forward\tAlt+Right");
    AppendMenu(m, MF_STRING, IDM_HOME, "&Home Page\tAlt+Home");
    AppendMenu(m, MF_STRING, IDM_ADDRESS, "&Address\tF6");
    AppendMenu(m, MF_STRING, IDM_FIELD, "Text F&ield\tF4");
    AppendMenu(m, MF_SEPARATOR, 0, NULL);
    AppendMenu(m, MF_STRING, IDM_SET_HOME, "&Use This Page as Home Page");
    marks_menu = popup(bar, "&Bookmarks");
    AppendMenu(marks_menu, MF_STRING, IDM_ADD_MARK, "&Add This Page\tCtrl+D");
    AppendMenu(marks_menu, MF_STRING, IDM_EDIT_MARKS, "&Edit...");
    AppendMenu(marks_menu, MF_SEPARATOR, 0, NULL);
    m = popup(bar, "&Help");
    AppendMenu(m, MF_STRING, IDM_KEYS, "&Keys\tF1");
    AppendMenu(m, MF_SEPARATOR, 0, NULL);
    AppendMenu(m, MF_STRING, IDM_ABOUT, "&About WinWeb...");
}

int PASCAL WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show_how)
{
    static const ACCEL_N accelerators[] = {
        { FVIRTKEY, VK_F1, IDM_KEYS }, { FVIRTKEY, VK_F4, IDM_FIELD },
        { FVIRTKEY | FALT, 'D', IDM_ADDRESS }, { FVIRTKEY | FALT, VK_HOME, IDM_HOME },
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
    stack_end = (uintptr_t)__builtin_frame_address(0) - WINAPP_STACK + 4096;
    net = dos_net();                    /* its reader of tags is needed for files, too */
    if (!net) {
        MessageBox(0, "The firmware of murm386 is too old for WinWeb, or has been built without "
                      "the modem: it has no network functions.", "WinWeb", MB_OK | MB_ICONSTOP);
        return 1;
    }
    work_goes_on = goes_on;
    pool_wants = make_room;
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
    styles_on = GetPrivateProfileInt("Settings", "Styles", 1, INI) != 0;
    scripts_on = GetPrivateProfileInt("Settings", "Scripts", 1, INI) != 0;
    frames_on = GetPrivateProfileInt("Settings", "Frames", 1, INI) != 0;
    keeps_files = GetPrivateProfileInt("Settings", "Cache", 1, INI) != 0;
    if (keeps_files)
        files_start();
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
        SetFocus(haddress);             /* where one goes from here is not known yet */
    }
    if (!wanted.url)
        go_home();
    run();

    ShowWindow(hmain, SW_HIDE);
    if (line.open)
        net->close(&host);
    editor_close(false);
    DestroyWindow(hmain);
    frames_sweep();
    page_drop(now);
    now = NULL;
    now_id = 0;
    while (make_room() || text_drop(ANY)) {}
    while (visit_count)
        visit_free(visits[--visit_count]);
    while (cookies) {
        cookie *c = cookies;
        cookies = c->next;
        cookie_free(c);
    }
    while (all_stored) {
        stored *o = all_stored;
        all_stored = o->next;
        stored_free(o);
    }
    cache_stop();
    scripts_forget();
    free(messages);
    in_clear();
    free(in.z);
    free(line.head);
    page_fonts_free();
    if (colours_palette())
        DeleteObject(colours_palette());
    DestroyAcceleratorTableN(keys);
    return 0;
}
