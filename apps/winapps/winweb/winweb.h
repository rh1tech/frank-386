/*
 * winweb.h - WINWEB.EXE, the graphical web browser: what its files share.
 *
 *   winweb.c   the windows, the network, the pages visited
 *   page.c     a page: from HTML to a tree of elements; forms
 *   style.c    the style sheets: how each element looks
 *   layout.c   from the tree to places on the screen; drawing, links, finding
 *   script.c   JavaScript: what a page's scripts see of it
 *   picture.c  GIF, PNG and JPEG
 *   svg.c      drawings
 *   cache.c    files of the network on the disk
 *   text.c     letters: Unicode and Windows-1251
 *   pool.c     the memory of a page
 *
 * HTTP, inflate and the reader of tags are the firmware's (dos_net.h), and so
 * is the engine for JavaScript (dos_js.h).
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#ifndef WINWEB_H
#define WINWEB_H
#include <stdint.h>
#include <stdbool.h>
#include "windows.h"
#include "dos_net.h"

extern const dos_net_api *net;

/* A long piece of work calls it now and then: the messages are served, and
 * not 0 says to give up */
extern int (*work_goes_on)(void);

/* How far a layout or a picture is, or NULL. Nothing may be served there. */
extern void (*work_shows)(int percent);

/* ----------------------------------------------------- files on the disk */

enum { CACHE_NONE, CACHE_OLD, CACHE_FRESH };    /* OLD: the server has to be asked whether it is still so */

/* False: there is no cache, the directory cannot be written. All of the others
 * do nothing then. */
bool cache_start(const char *dir, uint32_t kb);
void cache_stop(void);
void cache_save(void);                  /* what has changed, for the next time */
void cache_clear(void);
void cache_size(uint32_t *files, uint32_t *bytes);
/* What there is of an address. The next four are about it. */
int cache_find(const char *url);
const char *cache_question(void);       /* for the head of a request: the answer can be 304. Or NULL */
void cache_answer(dos_net_answer *a);   /* that of the server, then */
/* DOS_NET_CANCELLED: by data() or the user. FAILED: it was damaged, and is gone. */
int cache_read(int (*data)(void *context, const uint8_t *data, uint32_t len));
void cache_renew(void);                 /* the answer was 304 */
/* A request for this address begins, after cache_find(). What comes is kept if
 * the server allows it. cache_end() tells whether it has been. */
void cache_ask(const char *url);
void cache_field(const char *line);     /* of any answer: the time is in there */
void cache_begin(const dos_net_answer *a);
void cache_data(const uint8_t *data, uint32_t len);     /* as it comes */
bool cache_end(bool good);

/* -------------------------------------------------------------- pictures */

enum { PIC_WAITS, PIC_GOOD, PIC_BAD };
enum { FIT_NONE, FIT_COVER, FIT_CONTAIN };

typedef struct picture {
    struct picture *next;
    char *url;
    uint8_t state, fit;         /* fit: want_w x want_h is to be covered by it, or to have it in it */
    bool wanted;                /* by something that the page shows now */
    bool unfinished;            /* a drawing: picture_finish() has something to do */
    int w, h;                   /* its own size, 0 not known yet, or it has none */
    int want_w, want_h;         /* the page's, 0 none: larger pictures are made smaller */
    int most_w;                 /* the window has no room for more, 0 any */
    COLORREF under;             /* behind what is transparent */
    int bits_w, bits_h;
    uint8_t *bits;              /* 8 bits a pixel, from the last row to the first */
    uint8_t *mask;              /* 1 bit: what is behind it is seen there; or NULL */
    uint32_t used;              /* when a page has last had it */
    uint32_t hash;              /* of the url */
    /* A drawing (SVG) */
    const char *text;
    char *own_text;
    uint32_t text_len;
    uint32_t finished;          /* how often picture_finish() has done something */
    float ratio;                /* width / height, 0 any */
    struct picture *others;     /* as it is drawn in one size, or several of it in one */
    COLORREF colour;            /* of one of these */
} picture;

/* The colours of the display; again when it has another palette */
void colours_make(HDC dc);
HPALETTE colours_palette(void);         /* 0: the display has none */
int colours_miss(COLORREF c);
bool colours_own(const COLORREF *want, int n);
COLORREF colours_solid(COLORREF c);     /* for an area of one colour */
/* data: the whole file. False: it is damaged, of another kind or too large. */
bool picture_read(picture *p, const uint8_t *data, uint32_t len);
void picture_of_text(picture *p, const char *text);     /* a drawing that is in the page */
/* colour: of the text around it, for drawings, or with PICTURE_TINT: of all that
 * is in it; under: 0xTTBBGGRR: what is behind it, and how much that is seen through it */
#define PICTURE_TINT    0x01000000u
void picture_draw(HDC dc, picture *p, int x, int y, int w, int h, COLORREF colour, COLORREF under);
void picture_tile(HDC dc, picture *p, const RECT *area, int x, int y, int w, int h, bool across, bool down,
                  COLORREF colour, COLORREF under);
uint32_t picture_sum(const picture *p);  /* another one if it looks different */
/* Draws what took too long while the window was painted. False: there was nothing. */
bool picture_finish(picture *p);
uint32_t picture_bytes(const picture *p);
/* Colours that go over into each other; `area` is what they fill, only what is
 * in `clip` is drawn */
typedef struct gradient {
    bool radial;
    float x, y, dx, dy;         /* how far it is at the pixel (px, py): (px - x) * dx + (py - y) * dy, */
                                /* or, radial, the length of ((px - x) * dx, (py - y) * dy) */
    int count;
    struct { float at; uint32_t colour; } stop[12];     /* 0xTTBBGGRR */
} gradient;
void gradient_draw(HDC dc, const gradient *g, const RECT *area, const RECT *clip);
void veil_draw(HDC dc, uint32_t colour, const RECT *area, const RECT *clip);    /* 0xTTBBGGRR: one sees through it */
void picture_clear(picture *p);
void picture_free(picture *p);

/* A drawing: the text of an <svg> */
bool svg_is(const uint8_t *data, uint32_t len);
bool svg_size(const char *text, uint32_t len, int *w, int *h, float *ratio);
bool svg_draw(const char *text, uint32_t len, int w, int h, COLORREF current, uint8_t *rgba);

/* ---------------------------------------------------------------- a page */

enum { FONT_SMALL, FONT_MEDIUM, FONT_LARGE };

typedef struct page page;
typedef struct node node;

/* A page in a page: <iframe>, <frame>. winweb.c makes them when page.c asks for
 * one, and loads what is to be in them; layout.c says how large they are, and
 * draws them. */
typedef struct frame {
    struct frame *next;         /* of those of the same page */
    page *up;                   /* the page it is in */
    node *n;                    /* its element */
    page *p;                    /* what is in it, or NULL yet */
    int number;                 /* of its window, for scripts: that of the page itself is 1 */
    int box_w, box_h;           /* of the element, inside its border; 0: it is not shown */
    int laid_w, laid_h;         /* the same when its page was laid out */
    int x, y;                   /* scrolled by so much */
    bool right, below;          /* it has a scroll bar there */
    struct loading *own;        /* winweb.c's */
} frame;

enum { BAR = 13 };              /* the width of its scroll bars */

/* What is under the mouse */
typedef struct target {
    page *p;                    /* whose the rest is */
    frame *bars;                /* it is a scroll bar of this one */
    node *at;                   /* the innermost element there */
    node *link;                 /* <a>, or NULL */
    node *image;
    node *field;
    RECT rect;                  /* of the field, in the page */
} target;

enum {
    FIELD_TEXT, FIELD_PASSWORD, FIELD_AREA, FIELD_CHECK, FIELD_RADIO, FIELD_SELECT,
    FIELD_SUBMIT, FIELD_RESET, FIELD_IMAGE, FIELD_BUTTON, FIELD_HIDDEN, FIELD_OPTION
};

typedef struct option {
    struct option *next;
    char *text;
    struct field *f;            /* f->on: it is chosen */
} option;

typedef struct field {
    node *n;
    uint8_t type;
    bool on;                    /* check boxes, radio buttons, options */
    bool touched;               /* `on` is not what the attribute says */
    bool many;                  /* <select multiple> */
    uint16_t cols, rows;
    int limit;                  /* characters */
    char *value;                /* or NULL: as in the page */
    char *initial;
    option *options;
    uint32_t options_of;        /* the state of the page they are of */
} field;

/* Style sheets and scripts that have a file of their own */
typedef struct sheet {
    struct sheet *next;
    node *n;                    /* <style>, <link>; NULL: that of the browser */
    struct sheet *of;           /* the one that has it as @import */
    char *url;                  /* it is still to come; relative to `of` or the page */
    char *full;                 /* where it has come from */
    char *media;                /* when it counts, or NULL */
    uint8_t state;              /* SHEET_* */
    bool told;                  /* the scripts know that it has come */
    /* style.c's */
    struct piece *memory;
    struct rule *rules, *last_rule;
    struct media *all_media;
    uint32_t order;
} sheet;

enum { SHEET_WAITS, SHEET_READY, SHEET_FAILED };

void page_fonts(int size);              /* FONT_*: for the pages laid out from now on */
void page_fonts_free(void);
HFONT page_font(HDC dc, const page *p, const node *n, int *height);     /* that a node has */

/* charset: DOS_NET_*, -1 not known. html: else it is plain text. NULL: no memory. */
page *page_new(int charset, bool html, bool styles, bool scripts, frame *in);  /* in: or NULL */
frame *page_frame(const page *p);       /* the one it is in, or NULL */
page *page_top(page *p);                /* the page of the window */
page *page_next(page *top, page *p);    /* all of them: p, then those in its frames ... NULL */
page *node_page(const node *n);
frame *node_frame(const node *n);       /* <iframe>: the frame, or NULL: only a link */
frame *page_frames(const page *p);      /* those in it, by `next` */
void frame_link(frame *f);              /* it is one of those of f->up now */
void frame_unlink(frame *f);
const char *frame_says(const frame *f, const char *what);       /* an attribute, or NULL */
const char *node_target(const node *n); /* the name of the frame that a link or a form is for, or NULL */
/* For winweb.c: the view of a frame, which is its box less the bars */
void frame_view(const frame *f, int *w, int *h);
/* Where a page begins in the window's page: with it, what is at 0, 0 of p is there */
void page_origin(const page *p, int *x, int *y);
/* Lays the page of a frame out, in the box that the last layout has given it */
void frame_layout(frame *f, HDC dc);
bool frame_due(const frame *f);         /* it is time to do so */
/* The parts of a scroll bar: how long the bar is, where its thumb begins and how long that is */
void frame_bar(const frame *f, bool right, int *length, int *thumb, int *size);
void page_free(page *p);
void page_data(page *p, const void *data, uint32_t len);
void page_end(page *p);
bool page_changed(const page *p);       /* since it was laid out */
bool page_set(const page *p);           /* <frameset>: all of the window is for its frames */
void page_layout(page *p, HDC dc, int width, int height);       /* those of the window */

const char *page_title(page *p);        /* or "" */
const char *page_base(const page *p);   /* <base>, or NULL */
const char *page_refresh(const page *p, int *seconds);
int page_charset(const page *p);
COLORREF page_back(const page *p);
int page_width(const page *p);          /* as laid out */
int page_height(const page *p);
bool page_full(const page *p);          /* there was not enough memory for all of it */
bool page_blank(const page *p);         /* nothing of it can be seen */
uint32_t page_bytes(const page *p);

/* The text at y, and where it is after the page has been laid out again */
const char *page_mark(const page *p, int y, int *below);
int page_marked(const page *p, const char *mark);       /* its y, or -1 */

/* The part of it that `clip` shows, with the point x, y at the corner */
void page_draw(page *p, HDC dc, const RECT *clip, int x, int y);
/* A number for each part of a window of w x h, row by row, never 0: where it is
 * the same as before, page_draw() would draw the same. dc: to measure with. */
enum { TILE_W = 64, TILE_H = 32 };
void page_sums(page *p, HDC dc, int w, int h, int x, int y, uint32_t *sums);
bool page_at(page *p, int x, int y, target *t);
int page_anchor(page *p, const char *name);     /* its y, or -1 */
/* The next link or field after the focus (dir 1), or before it (-1). from: y
 * where to begin without a focus. False: there is none. */
bool page_focus(page *p, int dir, int from, target *t);
bool node_autofocus(const node *n);     /* the page wants it to have the focus at first */
node *page_focused(const page *p, target *t);
void page_focus_on(page *p, node *n);    /* a link or a field; NULL: none */
/* The field that the user is filling in: NULL then, if it goes */
void page_edit(page *p, node *n);
node *page_edited(const page *p);
/* The next place of a text after the last one found, or from y; its rectangle.
 * It is shown inverted. */
bool page_find(page *p, const char *text, bool same_case, bool again, int y, RECT *place);
char *page_text(page *p);               /* all of it, malloc */
bool node_place(page *p, const node *n, RECT *r);       /* false: it is not shown */
bool node_hand(const page *p, const node *n);           /* the page wants a hand on it */

/* What a click on n is for: a link, a field, a button, <summary>, or NULL */
node *node_active(page *p, node *n);
bool node_toggle(page *p, node *n);     /* <summary>: open, or closed again */

const char *link_address(const node *link);
const char *image_address(const node *image);
field *node_field(node *n);
/* The pictures of the page, one by one; `picture` is what image_set() has given */
node *page_images(page *p, node *after);
bool page_images_new(page *p);          /* since it was called the last time */
picture *image_picture(const node *image);
void image_set(page *p, node *image, picture *pic);
void image_size(page *p, const node *image, int *w, int *h, int *fit);    /* asked for, 0 none */
COLORREF image_under(page *p, const node *image);
/* Its colours that are missing most, the most important one first: how many */
int page_colours(const page *p, COLORREF *to, int most);
/* The pictures behind something, by their numbers; NULL: this one is not on the page now */
int page_backs(const page *p);
const char *back_address(const page *p, int i, int *w, int *h, int *fit, COLORREF *under);
picture *back_picture(const page *p, int i, int *y);
void back_set(page *p, int i, picture *pic);
/* The next place where it is. from: 0 at first */
void image_ready(page *p, const node *image);   /* its picture has come */
int image_y(const node *image);
bool image_tell(node *image);            /* true once: it has come, or it never will */

/* Those that are to come from the network: the first one, or NULL */
sheet *page_sheet(page *p);
void page_sheets(page *p, int *here, int *count);     /* those from files */
/* text: UTF-8 or as the server says; NULL: it has not come */
void sheet_ready(page *p, sheet *s, const char *text, uint32_t len, const char *from);
node *sheet_tell(page *p, bool *good);  /* the next <link> whose sheet has come since, or has not; or NULL */

const char *field_text(const field *f);
const char *field_area(page *p, field *f);      /* the same, for <textarea>, too */
void field_set(page *p, field *f, const char *text);
void field_click(page *p, field *f);            /* a check box or a radio button */
bool field_off(const field *f);                 /* disabled */
option *field_options(page *p, field *f);
void field_choose(page *p, field *f, int i, bool on);   /* the option i */
node *field_form(page *p, const node *n);       /* or NULL */
void form_reset(page *p, node *form);
/* The data of a form: malloc, or NULL. by: the button, or NULL. charset: DOS_NET_*. */
char *form_data(page *p, node *form, const field *by, int charset);
const char *form_action(const node *form);      /* "": the page itself */
bool form_posts(const node *form);
/* The button that Enter in a field presses, or NULL */
node *form_button(page *p, node *form);

/* --------------------------------------------------------------- JavaScript */

/* The next step of the page's scripts: false, nothing is to be done now. *url: a
 * script has to be loaded first, relative to the page; js_loaded() has it then. */
bool js_next(page *p, const char **url);
int js_files(const page *p, int *asked);    /* the scripts from files; asked: with the one of js_next() */
/* text: UTF-8; NULL: it has not come. from: its whole address. */
void js_loaded(page *p, const char *text, uint32_t len, const char *from);
bool js_runs(const page *p);            /* the page has scripts */
bool js_complete(const page *p);        /* and they have heard that all of it is there */
bool js_busy(void);                     /* a script is running now, of whichever page */
void js_stop(page *p);                  /* for good */
int js_wait(const page *p);             /* until the next timer: ms, or -1 */
void js_tick(page *p);                  /* the timers */
bool js_mail(void);                     /* delivers a message between pages; false: there is none */

/* What the user does. n: the element; x, y: in the window. False: a script has
 * said that nothing else is to come of it. */
enum { WITH_CTRL = 1, WITH_SHIFT = 2, WITH_ALT = 4 };
enum { WATCH_MOVE = 1, WATCH_SCROLL = 2, WATCH_KEYS = 4 };
bool js_watches(const page *p, int what);
void js_click(page *p, node *n, int x, int y, int with, int times);     /* host_activate() */
bool js_mouse(page *p, node *n, const char *type, int x, int y, int button);
bool js_key(page *p, node *n, const char *type, int key, uint32_t c, int with, bool again);
bool js_drop(void);                     /* what is kept for the next page: false, nothing */
void js_tell(page *p, const char *what, node *n, node *by);     /* "focus", "input", "leave" ... */
void js_event(page *p, node *n, const char *type);              /* "load", "error" */
void js_moved(page *p, bool resized);
void js_went(page *p, const char *state, const char *from, const char *to);     /* back */

typedef struct request {                /* of a script */
    int id;
    const char *method, *url, *head, *type;     /* head: lines "Name: value" */
    const uint8_t *body;
    uint32_t length;
    int credentials;                    /* 0 none, 1 for the page's own site, 2 any */
} request;
typedef struct reply { uint32_t status; char *url, *head; uint8_t *data; uint32_t len; } reply;
void js_answer(page *p, int id, const reply *a);

/* winweb.c, for page.c: there is an element for a frame now. NULL: it is only a link. */
bool host_frames(page *p);              /* there can be frames in it */
frame *host_frame(page *p, node *n);
void host_frame_changed(frame *f);      /* another address */
void host_frame_gone(frame *f);         /* the element has gone; f is freed later */
/* The same for script.c */
page *host_frame_blank(frame *f);       /* nothing is in it yet: an empty page */
bool host_waits(const page *p);         /* its frames are still being loaded */
/* f: NULL, the window. by: whose script wants that */
void host_frame_go(frame *f, const char *url, bool replace, const page *by);
const char *host_name(const frame *f);  /* for target=, NULL: that of the window */
bool host_same(const page *a, const page *b);   /* scripts of one may see the other */
const char *host_origin(const page *p);
bool host_scripts(const page *p);       /* it may have scripts */

/* winweb.c, for script.c. Texts are UTF-8; char *: malloc. */
int host_goes_on(void);                 /* not 0: the user wants it to end */
uint32_t host_stack(void);              /* bytes that scripts may use of it */
uint32_t host_stack_left(void);         /* all that is left now */
void host_log(const char *text);        /* the console */
void host_say(const char *text);        /* the status line */
bool host_dialog(int kind, const char *text, const char *old, char **typed);    /* alert, confirm, prompt */
void host_titled(page *p);                /* the page has another title */
const char *host_url(const page *p);
const char *host_base(const page *p);
const char *host_referrer(const page *p);
const char *host_agent(void);
char *host_join(const page *p, const char *url);        /* the whole address */
char *host_join_to(const char *base, const char *url);
char *host_cookies(const page *p);
void host_cookie(const page *p, const char *text);
void host_go(page *p, const char *url, bool replace);
void host_reload(page *p);
void host_back(int steps);              /* < 0: back, > 0: forward */
int host_visits(void);
const char *host_state(const page *p);  /* history.state, or NULL */
void host_put_state(page *p, const char *url, const char *state, bool push);
void host_layout(page *p);              /* now, if something has changed */
void host_view(const page *p, int to[6]);       /* its window: w, h, scrolled by x, y; the screen: w, h */
void host_scroll(page *p, int x, int y);
void host_focus(page *p, node *n);      /* NULL: none */
void host_activate(node *n);            /* as if it had been clicked, without scripts */
void host_submit(node *form, node *by); /* the same */
void host_field(node *n);               /* a script has changed what is in it */
const char *host_text(const page *p, const char *url, uint32_t *len, const char **from);        /* a script's file */
uint8_t *host_data(const char *url, uint32_t *len);     /* of a data: address */
void host_request(page *p, const request *r);   /* js_answer() will have the reply */
void host_request_now(page *p, const request *r, reply *to);
void host_reply_done(reply *a);
void host_cancel(page *p, int id);
/* localStorage (0), sessionStorage (1): one after the other, NULL: no more */
const void *host_stored(const page *p, int kind, const void *after, const char **key, const char **value);
bool host_store(const page *p, int kind, const char *key, const char *value);   /* false: it is full */

/* ------------------------------------------------------------------ text */

/* A character in Windows-1251: up to 4 for those it does not have, 0 for the
 * invisible ones */
int to_ansi(uint32_t c, char out[4]);
uint32_t to_utf8(char *to, uint32_t size, const char *ansi);    /* its length */
uint32_t from_ansi(char c);
bool same_text(const char *a, const char *b);           /* case ignored */
uint32_t until(const char *t, const char *set);         /* characters before one of the set */
uint32_t text_hash(const char *t);
const char *find_text(const char *text, const char *what);      /* case ignored */
#endif
