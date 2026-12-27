/*
 * page.h - a page of WINWEB.EXE, for page.c (its tree) and layout.c (its
 * places on the screen).
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#ifndef PAGE_H
#define PAGE_H
#include <stdlib.h>
#include <string.h>
#include "winweb.h"

#define NO_COLOUR   0xFFFFFFFFu
#define MAX_COLUMNS 100

#define LARGER(a, b)    ((a) > (b) ? (a) : (b))
#define SMALLER(a, b)   ((a) < (b) ? (a) : (b))

/* The tags, those that look the same as one */
enum {
    T_TEXT, T_OTHER, T_A, T_B, T_BIG, T_BLOCK, T_BLOCKQUOTE, T_BODY, T_BR, T_BUTTON, T_CAPTION,
    T_CELL, T_CENTER, T_DD, T_DL, T_DT, T_FONT, T_FORM, T_FRAME, T_H1, T_H2, T_H3, T_H4,
    T_H5, T_H6, T_HEAD_CELL, T_HR, T_I, T_IMG, T_INPUT, T_LI, T_LIST, T_NOBR, T_OPTGROUP,
    T_OPTION, T_ORDERED, T_P, T_PRE, T_Q, T_ROW, T_SECTION, T_SELECT, T_SKIP, T_SMALL, T_STRIKE,
    T_SUB, T_SUP, T_TABLE, T_TEXTAREA, T_TITLE, T_U, T_META, T_BASE, T_SPAN, T_TT
};

/* ---- the tree ---- */

enum { ALIGN_NONE, ALIGN_LEFT, ALIGN_CENTER, ALIGN_RIGHT, ALIGN_TOP, ALIGN_MIDDLE, ALIGN_BOTTOM };

enum { FONT_BOLD = 8, FONT_ITALIC = 16, FONT_FIXED = 32, FONTS = 64 };

enum { S_UNDERLINE = 1, S_STRIKE = 2, S_PRE = 4, S_NOWRAP = 8, S_LINK = 16, S_SUB = 32, S_SUP = 64 };

typedef struct style {
    COLORREF colour, back;      /* back: behind it, for pictures */
    uint8_t font;               /* its size, 0..6, and FONT_* */
    uint8_t align, flags;
} style;

/* What the elements with a size have */
typedef struct box {
    int16_t width, height;      /* pixels; less than 0 per cent; 0 as it comes */
    uint8_t align, valign;
    uint8_t cols, rows;         /* a cell's */
    uint8_t col;                /* the first of them */
    uint8_t border, padding, spacing, hspace, vspace;
    COLORREF back;
    /* As measured, while `measured` is the page's `measures` */
    int min, max;
    uint32_t measured;
    /* The cell as laid out */
    int top, bottom;
    uint32_t first, last;       /* of its places */
} box;

typedef struct image {
    box b;
    const char *src, *alt;
    picture *pic;
    field *f;                   /* <input type=image> */
} image;

struct node {
    node *parent, *next, *first, *last;
    uint8_t tag, flags;
    uint16_t style;
    union {
        const char *text;       /* T_TEXT */
        const char *href;       /* T_A */
        box *b;                 /* T_CELL, T_TABLE, T_ROW, T_HR, blocks with a colour */
        image *img;             /* T_IMG */
        field *f;               /* T_INPUT, T_BUTTON */
        char *marker;           /* T_LI: "12." */
        int number;             /* T_ORDERED: the first */
    } u;
    uint32_t len;               /* T_TEXT; T_BR: ALIGN_* of `clear`; T_LI: its number, or 0 */
    int y;                      /* where it has been laid out */
};

typedef struct anchor { struct anchor *next; const char *name; node *n; } anchor;
typedef struct chunk { struct chunk *next; uint32_t used, size; } chunk;   /* of memory */

enum { P_TEXT, P_BACK, P_FRAME, P_RULE, P_IMAGE, P_FIELD, P_BULLET, P_MARKER };

typedef struct place {
    int x, y, w, h;
    uint8_t kind;
    uint8_t extra;              /* P_BULLET: its kind; P_FRAME: 1 a cell */
    uint16_t style;
    uint32_t len;               /* of the text; the colour of a background */
    const char *text;
    node *n;
} place;

#define BAND 64                 /* places that share the y they are at */
typedef struct band { int top, bottom; } band;

struct page {
    chunk *chunks;
    uint32_t bytes;
    bool full, plain;
    dos_net_html *html;

    /* While it is read */
    node *root, *now;
    int depth;
    bool space;                 /* the text so far ends with one */
    bool cr;                    /* in <pre>: CR LF is one, and so is <pre> LF */
    int column;                 /* in <pre> */
    char *text;                 /* of the text node that is still open */
    uint32_t used, room;
    form *form;
    form *forms_end;
    field *fields, *last_field;
    field *select, *area;
    option *option;
    bool in_title;

    style *styles;
    int style_count, style_room;
    anchor *anchors;
    char title[200];
    char *base, *refresh;
    int refresh_seconds;
    COLORREF back, colour, link;

    /* As laid out */
    bool changed;
    uint32_t measures;          /* one more: all that has been measured is wrong */
    uint32_t fonts;
    int width, height, view;
    place *places;
    uint32_t count, places_room;
    band *bands;
    node *focus;
    const char *found;          /* by page_find() */
    uint32_t found_len;         /* 0: nothing */
};

static inline const style *style_of(const page *p, const node *n) { return &p->styles[n->style]; }
static inline bool is_cell(const node *n) { return n->tag == T_CELL || n->tag == T_HEAD_CELL; }

/* What is in the open tables has another size now */
void touch(page *p, node *n);
#endif
