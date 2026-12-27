/*
 * page.h - a page of WINWEB.EXE from the inside, for
 *
 *   page.c     its tree: the HTML that comes, and what scripts do to it
 *   style.c    the style sheets, and with them how each element looks
 *   layout.c   its places on the screen
 *   script.c   what JavaScript sees of it
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#ifndef PAGE_H
#define PAGE_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "winweb.h"
#include "pool.h"

#define NO_COLOUR   0xFFFFFFFFu
#define MAX_DEPTH   170         /* of the tree */

#define LARGER(a, b)    ((a) > (b) ? (a) : (b))
#define SMALLER(a, b)   ((a) < (b) ? (a) : (b))

/* ---- names: of elements, attributes, classes and ids; a number each ---- */

typedef uint16_t name;          /* 0: none */

/* Those that the program knows, in the order of names.h: N_a, N_abbr ... */
enum {
    N_NONE,
#define NAME(id, text) N_##id,
#include "names.h"
#undef NAME
    N_KNOWN
};

typedef struct name_table {
    const char **text;
    uint16_t *next;             /* in the same bucket */
    uint32_t count, room;
    uint16_t bucket[1024];
} name_table;

/* ---- how it looks ---- */

enum { ALIGN_NONE, ALIGN_LEFT, ALIGN_CENTER, ALIGN_RIGHT };

/* The font: its size, 0..15, and these */
enum { FONT_BOLD = 16, FONT_ITALIC = 32, FONT_FIXED = 64, FONTS = 128 };

enum {
    S_UNDERLINE = 1, S_STRIKE = 2, S_HIDDEN = 4, S_BLOCKS = 8, S_SUB = 16, S_SUP = 32,
    /* S_BLOCKS: `align` counts for the blocks in it, too: <center> */
    S_POINTER = 64, S_COLLAPSE = 128    /* the borders of a table's cells are one */
};

/* A picture is behind it; a click goes through it */
enum { ON_PICTURE = 1, ON_NOTHING = 2 };

enum { SPACE_NORMAL, SPACE_NOWRAP, SPACE_PRE, SPACE_PRE_WRAP, SPACE_PRE_LINE };
enum { CASE_NONE, CASE_UPPER, CASE_LOWER, CASE_TITLE };
enum {
    LIST_DISC, LIST_CIRCLE, LIST_SQUARE, LIST_NONE, LIST_DECIMAL, LIST_LOWER_ALPHA,
    LIST_UPPER_ALPHA, LIST_LOWER_ROMAN, LIST_UPPER_ROMAN
};

typedef struct variables variables;     /* the custom properties, style.c */

/* What an element hands down to those in it */
typedef struct style {
    const variables *own;
    COLORREF colour;
    COLORREF back;              /* what is behind it, for pictures */
    int16_t em;                 /* the size of the font in pixels of CSS */
    int16_t line;               /* the height of a line: pixels, 0 as it comes, < 0: 1/100 em */
    int16_t indent;             /* of the first line */
    int16_t spacing;            /* between the cells of a table */
    uint8_t font, align, flags, space, letters, list;
    uint8_t seen;               /* opacity: 0 nothing of it, 255 all */
    uint8_t on;                 /* ON_* */
    int8_t apart;               /* letter-spacing: pixels */
} style;

/* px + pct / 100 per cent of what is around it; px AUTO: as it comes, or none */
typedef struct length { int16_t px, pct; } length;
#define AUTO    (-32768)            /* and in pct one of FITS_*, for a width */
enum { FITS_NOT, FITS_FREE, FITS_LONGEST, FITS_SHORTEST };

enum { TOP, RIGHT, BOTTOM, LEFT };

enum {
    D_INLINE, D_NONE, D_BLOCK, D_INLINE_BLOCK, D_FLEX, D_INLINE_FLEX, D_GRID, D_INLINE_GRID,
    D_ITEM, D_TABLE, D_INLINE_TABLE, D_ROW, D_ROWS, D_CELL, D_CAPTION, D_COLUMN, D_CONTENTS,
    D_ROOT
};
enum { POS_STATIC, POS_RELATIVE, POS_ABSOLUTE, POS_FIXED, POS_STICKY };
enum { CLEAR_LEFT = 1, CLEAR_RIGHT = 2 };
enum { FLOW_VISIBLE, FLOW_HIDDEN, FLOW_SCROLL };
enum { V_BASELINE, V_TOP, V_MIDDLE, V_BOTTOM };
enum { BORDER_NONE, BORDER_SOLID, BORDER_OUT, BORDER_IN };
/* Of the items in a flex or a grid */
enum { PUT_AUTO, PUT_START, PUT_CENTER, PUT_END, PUT_STRETCH, PUT_BETWEEN, PUT_AROUND, PUT_EVENLY };
enum { FLEX_COLUMN = 1, FLEX_REVERSE = 2, FLEX_WRAP = 4 };

/* What belongs to the element alone */
typedef struct box {
    uint8_t display, position, floats, clear;   /* floats: ALIGN_LEFT, ALIGN_RIGHT */
    uint8_t overflow, valign, whole, border_kind;       /* whole: the width has the border in it */
    length width, height, min_w, max_w, min_h, max_h;
    length margin[4], padding[4], inset[4];
    uint8_t border[4];
    COLORREF border_colour[4];
    COLORREF back;              /* or NO_COLOUR */
    uint8_t flex, justify, items, self;
    uint8_t items_x, self_x;    /* of what is in a grid, across */
    uint8_t clipped;            /* clip: rect(0 0 0 0) */
    uint8_t dots, most_lines;   /* text-overflow: ellipsis; line-clamp, 0 all */
    uint16_t grow, shrink;      /* 1/100 */
    length basis, gap_x, gap_y;
    length move_x, move_y;      /* per cent: of its own size */
    int16_t order, z;
    name columns, areas;        /* of a grid, as written */
    name column, row;           /* of an item in it */
    uint16_t trim;              /* its number, 0: nothing of that */
} box;

/* What only few boxes have */
enum { BACK_AUTO, BACK_COVER, BACK_CONTAIN, BACK_SIZE };
#define PAINT_UNSET     0xFFFFFFFFu     /* and NO_COLOUR */
#define PAINT_NOTHING   0xFFFFFFFEu
#define PAINT_TEXT      0xFFFFFFFDu     /* the colour of the text */
typedef struct trim {
    name image;                 /* an address, or a gradient as written */
    name mask;                  /* an address: its shape in the colour `back` */
    length back_w, back_h, back_x, back_y;
    COLORREF veil;              /* 0xTTBBGGRR before the picture, 0 nothing */
    COLORREF fill, stroke;      /* of something in an <svg>: 0xTTBBGGRR or PAINT_* */
    int16_t stroke_width;       /* 1/100, < 0 not said */
    uint16_t ratio;             /* width / height * 1000, 0 any */
    uint8_t back_fit, repeat;   /* repeat: 1 across, 2 down */
    uint8_t object_fit;         /* FIT_* */
    uint8_t see;                /* how much one sees through `back`: 0 nothing */
    uint8_t radius[4];          /* of the corners from the top left by the clock: pixels up to
                                 * 200, or 200 + per cent */
    int16_t turn;               /* degrees, by the clock */
    uint8_t object_x, object_y; /* where the picture is in its place, per cent */
} trim;

/* ---- the tree ---- */

enum { ELEMENT = 1, TEXT = 3, COMMENT = 8, DOCUMENT = 9, FRAGMENT = 11 };

enum {
    F_RESTYLE = 1,              /* the styles of it and of what is in it are wrong */
    F_BELOW = 2,                /* of something in it */
    F_IN = 4,                   /* it is in the document */
    F_PLACED = 8,               /* the window may still show it: free it later */
    F_DEAD = 16,
    F_SPLIT = 32,               /* its name has a '-': scripts may define it */
    F_ASIDE = 64,               /* the parser has put it before a table */
    F_NEW = 128                 /* being made: scripts hear nothing of it yet */
};

typedef struct attribute { name name; char *value; } attribute;

typedef struct image {
    const char *src;            /* or NULL */
    picture *pic;
    bool told;                  /* the scripts know that it has come */
    bool styled;                /* the styles of the page are in it */
    bool open;                  /* a drawing: something it uses was not there */
    uint32_t made;              /* p->changes when `src` was made */
} image;

/* A picture that is the background of something */
typedef struct backdrop {
    name image;
    uint8_t fit;
    bool here;                  /* on the page as it is laid out now */
    int w, h, y;                /* the size it is to have, 0 its own; the first place with it */
    COLORREF under;
    picture *pic;
} backdrop;

/* A <script>. It is RAN_PAGE if it runs in its turn, by where it stands. */
enum { RAN_NOT, RAN_PAGE, RAN_ADDED, RAN_DONE };

/* What only few elements have */
typedef struct extra {
    image *img;                 /* <img>, <input type=image> */
    field *f;                   /* what can be filled in, <option> */
    node *before, *after;       /* ::before and ::after */
    node *label;                /* the text for a link that has only a drawing in it */
    /* As measured, while `measured` is the page's `measures` */
    int min, max;
    uint32_t measured;
    /* A cell of a table */
    uint8_t col, cols, rows;
    int top, bottom;
    uint32_t first_place, last_place;
    /* The height it had when it was that wide, in the layout `laid` */
    int laid_w, laid_h;
    uint32_t laid;
    int number;                 /* of an item in a list, in the layout `numbered` */
    uint32_t numbered;
    uint32_t form;              /* the number of the open one when it was read */
    uint8_t ran;                /* a <script>: RAN_* */
    frame *frame;               /* <iframe>, <frame>: the page in it; NULL: only a link to that */
} extra;

struct node {
    node *parent, *prev, *next, *first, *last;
    void *js;                   /* what scripts have of it, script.c */
    page *page;                 /* whose it is */
    node *js_next, *js_prev;    /* of those of the page with an object */
    uint8_t type, flags;
    name name;                  /* ELEMENT */
    uint16_t style, box;
    union {
        struct {
            char *text;         /* UTF-8 */
            uint32_t len;
            char *shown;        /* Windows-1251, as it stands on the screen; may be `text` */
            uint32_t shown_len;
        };
        struct {
            attribute *attributes;
            name *names;        /* the id and the classes */
            extra *x;
            uint8_t attribute_count, attribute_room, name_count;
        };
    };
    int px, py, pw, ph;         /* where it has been laid out */
};

/* ---- on the screen ---- */

enum { P_TEXT, P_BACK, P_IMAGE, P_FIELD, P_LABEL, P_BULLET, P_MARKER, P_BOX, P_FRAME, P_GONE };

typedef struct place {
    int x, y, w, h;
    uint8_t kind;
    uint8_t extra;              /* P_BULLET: its kind */
    uint16_t style;             /* P_BACK: the number of the box */
    uint16_t clip;              /* 0: all of it is shown; else page.clips has what */
    uint32_t len;               /* of the text; P_BOX: the places that belong to it */
    const char *text;
    node *n;
} place;

#define BAND 64                 /* places that share the y they are at */
typedef struct band { int top, bottom; } band;

typedef struct rules rules;             /* style.c */
typedef struct scripts scripts;         /* script.c */

struct page {
    pool *mem;
    name_table names;
    bool full, plain;
    bool quirks;                        /* it has no <!DOCTYPE> */
    bool drawings;                      /* there has been an <svg> */
    bool scripts_on, styles_on;
    int charset;
    struct parser *in;                  /* of what comes from the network */
    node *root, *html, *head, *body;
    int title_len;
    char title[200];
    char *base_target;                  /* <base target=>: of all its links, or NULL */
    char *base, *refresh;
    int refresh_seconds;

    /* The looks, a number each */
    style *styles;
    uint32_t style_count, style_room;
    box *boxes;
    uint32_t box_count, box_room;
    trim *trims;
    uint32_t trim_count, trim_room;
    uint16_t *style_hash, *box_hash, *trim_hash;
    rules *rules;
    sheet *sheets, *last_sheet;
    const char *css_from;               /* the address of the sheet that is read, or NULL */
    COLORREF link, visited;             /* <body link=> */
    COLORREF paper;                     /* behind all of it: of a frame, what is behind that */

    /* As laid out */
    bool changed;
    bool styled;                /* all of it, since the last layout */
    uint32_t measures;                  /* one more: all that has been measured is wrong */
    uint32_t layouts;
    uint32_t fonts;
    int width, height, view, view_h;
    place *places;
    uint32_t count, places_room;
    band *bands;
    RECT *clips;                        /* the first one is not used */
    uint32_t clip_count, clip_room;
    uint32_t drawn;                     /* the layout that `places` are of */
    node *focus, *edited;
    const char *found;                  /* by page_find() */
    uint32_t found_len;                 /* 0: nothing */
    void **grave;                       /* memory that places may still have */
    uint32_t graves, grave_room;
    node *dead;                         /* detached nodes that no script has any more, by `next` */

    scripts *js;
    uint32_t changes;                   /* of the tree, how many so far */
    uint32_t forms;
    node *ids[64];                      /* found before */
    bool pictures_new;                  /* page_images() has others to give */
    backdrop *backs;                    /* the first back_count are of the last layout */
    uint32_t back_count, back_room;
    frame *frame;                       /* the one it is in, NULL: the window */
    frame *frames;                      /* those in it, by `next` */
    node *objects;                      /* the nodes that scripts have, by `js_next` */
};

static inline const style *style_of(const page *p, const node *n) { return &p->styles[n->style]; }
static inline const box *box_of(const page *p, const node *n) { return &p->boxes[n->box]; }
static inline const trim *trim_of(const page *p, const box *b) { return &p->trims[b->trim]; }
static inline bool is(const node *n, name what) { return n->type == ELEMENT && n->name == what; }
static inline const char *name_text(const page *p, name n) { return p->names.text[n]; }

/* ---- page.c ---- */

name name_get(page *p, const char *text, uint32_t len);         /* made, if there is none */
name name_find(const page *p, const char *text, uint32_t len);  /* 0: nothing has it */
char *keep(page *p, const char *text, uint32_t len);
extra *extra_of(page *p, node *n);
bool blank(char c);
bool in_document(const node *n);

node *node_new(page *p, uint8_t type, name name);
node *text_new(page *p, uint8_t type, const char *text, uint32_t len);
void node_insert(page *p, node *parent, node *n, node *before); /* of a fragment: what is in it */
void node_remove(page *p, node *n);     /* it stays, but it is nowhere */
void pseudo_drop(page *p, node **at);   /* extra's before, after */
void node_drop(page *p, node *n);       /* it is nowhere, and goes, unless scripts have it */
node *node_copy(page *p, const node *n, bool deep);
/* A tree of another page, which is nowhere, as one of this page; what scripts
 * have of its nodes goes along. NULL: no memory, it is as it was. */
node *node_bring(page *p, node *n);
void text_set(page *p, node *n, const char *text, uint32_t len);
const char *attribute_get(const node *n, name what);            /* NULL: it has none */
bool attribute_set(page *p, node *n, name what, const char *value);
void attribute_remove(page *p, node *n, name what);
bool has_class(const node *n, name what);
node *node_by_id(page *p, name id);
node *next_node(const node *top, const node *n);                /* in the order of the text */
node *next_beyond(const node *top, const node *n);              /* not what is in it */
/* The tree of a text: a FRAGMENT. context: the element it is for, or NULL. */
node *html_read(page *p, const char *text, uint32_t len, const node *context);
/* pool_get()'s, or NULL */
char *html_write(page *p, const node *n, bool outer, uint32_t *len);
char *text_of(page *p, const node *n, uint32_t *len);           /* all that is in it */
const char *shown_text(page *p, node *n);
void bury(page *p, void *memory);
void graves_clear(page *p);
void shown_drop(page *p, node *n);      /* its text looks different now */
void field_clear(page *p, field *f);
void field_update(page *p, node *n);    /* its attributes are others */
node *form_of(page *p, const node *n);

/* A drawing in the page: its text is another one now */
void drawing_stale(page *p, node *n);

/* A box has another size now */
void touch(page *p, node *n);

/* ---- style.c ---- */

bool looks_new(page *p);
#define STYLE_PART  60          /* the percents for it, if all of the page is styled before a layout */
void style_page(page *p);               /* where it is wrong */
void restyle(page *p, node *n);
void restyle_around(page *p, node *n);  /* its brothers may depend on it */
bool style_cares(page *p, name what);   /* the attribute may change how something looks */
void style_force(page *p, node *n);     /* now, although it may be in something hidden */
void sheet_changed(page *p);            /* one more, one less */
void element_sheets(page *p, node *n);  /* <style>, <link>: they are in, or out */
typedef struct selector selector;
selector *selector_read(page *p, const char *text);             /* pool's, or NULL: wrong */
void selector_drop(page *p, selector *s);
bool selector_fits(page *p, const selector *s, const node *n, const node *scope);
/* The value of a property as getComputedStyle() gives it: false, not known */
bool property_text(page *p, node *n, const char *what, char *to, uint32_t size);
bool media_fits(page *p, const char *text);
bool style_fills(const page *p);        /* they say something about what is in a drawing */
bool style_knows(const char *what, uint32_t len);               /* there is such a property here */
bool style_takes(page *p, const char *what, const char *value); /* and it may have this value */
bool style_supports(page *p, const char *text);                 /* as @supports asks */
void sheet_rules(page *p, node *n, const char *text, uint32_t len);     /* others for <style> */
/* The columns of a grid in something w wide; how many, 0: they are not named */
enum { TRACK_FIXED, TRACK_AUTO, TRACK_SHARE };
typedef struct track { uint8_t kind; int least, share, size, min, max; } track;
int grid_tracks(page *p, const node *n, int w, int gap, track *to, int room);
/* Where an item of it goes: false, anywhere. at: from 0; -1 anywhere */
void grid_line(page *p, name text, int count, int *at, int *span);
bool grid_area(page *p, name areas, name what, int *row, int *rows, int *col, int *cols);
COLORREF colour_read(const char *t);
bool colour_alpha(const char *t, uint32_t *to);                 /* 0xTTBBGGRR, NO_COLOUR */
bool is_gradient(const char *t);
/* w, h: what it fills. False: it is wrong. */
bool gradient_read(const char *t, int w, int h, gradient *g);

/* ---- layout.c ---- */

int font_index(int em);
void node_rect(page *p, const node *n, RECT *r);                /* all 0: it is not shown */

/* ---- script.c: page.c and style.c tell it ---- */

void js_inserted(page *p, node *n);     /* it is in the tree now, with what is in it */
void js_removing(page *p, node *n);     /* it goes out of it */
void js_link(page *p, node *n);         /* it has a parent now */
void js_unlink(page *p, node *n);       /* it has lost it */
void js_attribute(page *p, node *n, name what, const char *old);
void js_text(page *p, node *n);
void js_children(page *p, node *parent, node *added, node *removed, node *next);
void js_lost(page *p, node *n);         /* its memory goes */
void js_hand_over(node *from, node *to);        /* it is this one of another page now */
void js_page_gone(page *p);             /* that of all of the page */
#endif
