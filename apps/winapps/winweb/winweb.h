/*
 * winweb.h - WINWEB.EXE, the graphical web browser: what its files share.
 *
 *   winweb.c   the windows, the network, the pages visited
 *   page.c     a page: from HTML to a tree of elements; forms
 *   layout.c   from the tree to places on the screen; drawing, links, finding
 *   picture.c  GIF, PNG and JPEG
 *   text.c     letters: Unicode and Windows-1251
 *
 * HTTP, inflate and the reader of tags are the firmware's (dos_net.h).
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

/* -------------------------------------------------------------- pictures */

enum { PIC_WAITS, PIC_GOOD, PIC_BAD };

typedef struct picture {
    struct picture *next;
    char *url;
    uint8_t state;
    int w, h;                   /* its own size, 0 not known yet */
    int want_w, want_h;         /* the page's, 0 none: larger pictures are made smaller */
    int most_w;                 /* the window has no room for more, 0 any */
    COLORREF under;             /* behind what is transparent */
    int bits_w, bits_h;
    uint8_t *bits;              /* 8 bits a pixel, from the last row to the first */
    uint32_t used;              /* when a page has last had it */
} picture;

/* The colours of the display; again when it has another palette */
void colours_make(HDC dc);
HPALETTE colours_palette(void);         /* 0: the display has none */
/* data: the whole file. False: it is damaged, of another kind or too large. */
bool picture_read(picture *p, const uint8_t *data, uint32_t len);
void picture_draw(HDC dc, const picture *p, int x, int y, int w, int h);
uint32_t picture_bytes(const picture *p);

/* ---------------------------------------------------------------- a page */

enum { FONT_SMALL, FONT_MEDIUM, FONT_LARGE };

typedef struct page page;
typedef struct node node;

/* What is under the mouse */
typedef struct target {
    node *link;                 /* <a>, or NULL */
    node *image;
    node *field;
    RECT rect;                  /* of the field, in the page */
} target;

enum {
    FIELD_TEXT, FIELD_PASSWORD, FIELD_AREA, FIELD_CHECK, FIELD_RADIO, FIELD_SELECT,
    FIELD_SUBMIT, FIELD_RESET, FIELD_IMAGE, FIELD_HIDDEN, FIELD_OTHER
};

typedef struct option {
    struct option *next;
    const char *text, *value;
    bool chosen, initial;
} option;

typedef struct field {
    struct field *next;         /* of the page */
    struct form *form;          /* or NULL */
    uint8_t type;
    bool on, initially_on;      /* check boxes and radio buttons */
    bool many;                  /* <select multiple> */
    uint16_t cols, rows;
    int limit;                  /* characters */
    const char *name;
    const char *initial;
    const char *label;          /* of a button */
    char *value;                /* malloc, or NULL: `initial` */
    option *options;
} field;

typedef struct form {
    const char *action;
    bool post;
} form;

void page_fonts(int size);              /* FONT_*: for the pages laid out from now on */
void page_fonts_free(void);
HFONT page_font(HDC dc, const page *p, const node *n, int *height);     /* that a node has */

/* charset: DOS_NET_*, -1 not known. html: else it is plain text. NULL: no memory. */
page *page_new(int charset, bool html);
void page_free(page *p);
void page_data(page *p, const void *data, uint32_t len);
void page_end(page *p);
bool page_changed(const page *p);       /* since it was laid out */
void page_layout(page *p, HDC dc, int width);

const char *page_title(const page *p);  /* or "" */
const char *page_base(const page *p);   /* <base>, or NULL */
const char *page_refresh(const page *p, int *seconds);
int page_charset(const page *p);
COLORREF page_back(const page *p);
int page_width(const page *p);          /* as laid out */
int page_height(const page *p);
bool page_full(const page *p);          /* there was not enough memory for all of it */

/* The text at y, and where it is after the page has been laid out again */
const char *page_mark(const page *p, int y, int *below);
int page_marked(const page *p, const char *mark);       /* its y, or -1 */

/* The part of it that `clip` shows, with the point x, y at the corner */
void page_draw(page *p, HDC dc, const RECT *clip, int x, int y);
bool page_at(page *p, int x, int y, target *t);
int page_anchor(page *p, const char *name);     /* its y, or -1 */
/* The next link or field after the focus (dir 1), or before it (-1). from: y
 * where to begin without a focus. False: there is none. */
bool page_focus(page *p, int dir, int from, target *t);
node *page_focused(const page *p, target *t);
void page_focus_on(page *p, node *n);    /* a link or a field; NULL: none */
/* The next place of a text after the last one found, or from y; its rectangle.
 * It is shown inverted. */
bool page_find(page *p, const char *text, bool same_case, bool again, int y, RECT *place);
char *page_text(page *p);               /* all of it, malloc */

const char *link_address(const node *link);
const char *image_address(const node *image);
field *node_field(node *n);
/* The pictures of the page, one by one; `picture` is what image_set() has given */
node *page_images(page *p, node *after);
picture *image_picture(const node *image);
void image_set(page *p, node *image, picture *pic);
void image_size(page *p, const node *image, int *w, int *h);    /* asked for, 0 none */
COLORREF image_under(page *p, const node *image);
void image_ready(page *p, const node *image);   /* its picture has come */
int image_y(const node *image);
bool image_place(page *p, const node *image, RECT *place);

const char *field_text(const field *f);
void field_set(field *f, const char *text);
void field_click(page *p, field *f);            /* a check box or a radio button */
void form_reset(page *p, const form *f);
/* The data of a form: malloc, or NULL. by: the button, or NULL. */
char *form_data(page *p, const form *f, const field *by);

/* ------------------------------------------------------------------ text */

/* A character in Windows-1251: up to 4 for those it does not have, 0 for the
 * invisible ones */
int to_ansi(uint32_t c, char out[4]);
uint32_t from_ansi(char c);
bool same_text(const char *a, const char *b);           /* case ignored */
uint32_t until(const char *t, const char *set);         /* characters before one of the set */
const char *find_text(const char *text, const char *what);      /* case ignored */
#endif
