#ifndef MURM386_DOS_NET_H
#define MURM386_DOS_NET_H
/* Native DOS API extension: the network through the USB modem (ZiModem on an
 * ESP32). HTTP and HTTPS, gzip and zlib, character sets, a reader of HTML:
 * what the commands WGET and WEB of the shell consist of.
 *
 *   const dos_net_api *net = dos_net();      NULL: the firmware has no such API
 *   if (net && net->open(&host) == DOS_NET_DONE) {
 *       net->request(&host, &request, &sink);        as often as needed
 *       net->close(&host);
 *   }
 *
 * A request returns when it is complete. Until then it calls the program back:
 * with the answer as it arrives, and with wait(), in which the program can
 * serve its user. None of these callbacks may use the network, nor leave by
 * exit() or longjmp(); everything else here is theirs to call. If a program
 * ends without close(), the shell does it. Core 0, thread context only. */
#include <stdint.h>
#include <stddef.h>
#include "dos_api_version.h"

#pragma pack(push, 8)

#define DOS_NET_API_VERSION 28u         /* 27: the first DOS_API_VERSION with it; 28: what is
                                         * marked so here. dos_net_has() tells. */
#define DOS_NET_URL_SIZE    2200u       /* the longest address, with its 0 */

enum {
    DOS_NET_DONE = 0,
    DOS_NET_FAILED,                     /* host.print has said why */
    DOS_NET_CANCELLED,                  /* by host.wait or by the sink */
    DOS_NET_OFFLINE,                    /* no connection: wifi() makes one */
    DOS_NET_BUSY                        /* another program has the network */
};

typedef struct dos_net_host {
    uint32_t size;                      /* sizeof(dos_net_host) */
    void *context;                      /* of the callbacks here and in the sink */
    /* A message for the user: code page 866, ends with a new line if it is
     * complete. May be NULL. */
    void (*print)(void *context, const char *text);
    /* Called again and again while the network is waited for, the devices of
     * the PC run meanwhile. Not 0: stop. May be NULL. */
    int (*wait)(void *context);
    const char *time_zone;              /* the variable TZ, for wifi("... /T"), or NULL */
} dos_net_host;

typedef struct dos_net_state {
    uint32_t size;                      /* sizeof(dos_net_state) */
    uint8_t modem;                      /* there may be a modem: wifi() is worth a try */
    uint8_t connected;
    uint8_t busy;                       /* somebody has called open() */
    uint8_t reserved;
    uint8_t ip[4], dns[4];
    uint32_t baud;
    char network[36];                   /* the name of the Wi-Fi network */
    char version[24];                   /* of the modem's firmware */
} dos_net_state;

typedef struct dos_net_answer {
    uint32_t status;                    /* 200, 404 ... */
    const char *type;                   /* the field Content-Type, or "" */
    const char *url;                    /* where it came from, after redirections */
    uint32_t length;                    /* if it is known: `limited` */
    uint8_t limited;
    uint8_t gzip;                       /* the data is compressed: inflate_start() */
    uint8_t reserved[2];
} dos_net_answer;

/* The answer. The callbacks return 0 to stop the request. */
typedef struct dos_net_sink {
    int (*begin)(void *context, const dos_net_answer *answer);
    int (*data)(void *context, const uint8_t *data, uint32_t len);
    /* A field of the head, "Name: value", of every answer, a redirection's as
     * well; before begin(). May be NULL. */
    int (*field)(void *context, const char *url, const char *line);
} dos_net_sink;

typedef struct dos_net_request {
    uint32_t size;                      /* sizeof(dos_net_request) */
    const char *url;                    /* http or https; without a scheme https */
    /* POST: the fields of a form, application/x-www-form-urlencoded. NULL: GET */
    const char *body;
    /* More fields for the head, "Cookie: a=b\r\n", or NULL. Called with the
     * address of this request, and again after a redirection. May be NULL. */
    const char *(*fields)(void *context, const char *url);
    /* What the server gets to know as Accept, or NULL */
    const char *accept;
    /* Since 28, all of them may be left out by the size: */
    const char *method;                 /* "PUT"; NULL: POST if there is a body, else GET */
    const char *type;                   /* of the body, NULL: that of a form */
    uint32_t length;                    /* of the body, 0: up to its 0 */
} dos_net_request;

/* Character sets */
enum { DOS_NET_UTF8 = 0, DOS_NET_CP1251, DOS_NET_CP866, DOS_NET_KOI8, DOS_NET_LATIN1 };

/* gzip (HTTP), zlib (PNG) or neither of them around the compressed data */
enum { DOS_NET_GZIP = 0, DOS_NET_ZLIB, DOS_NET_DEFLATE };

/* The program gives the memory: inflate_size and html_size bytes, aligned to 4 */
typedef struct inflate dos_net_inflate;
typedef struct html dos_net_html;

/* What the reader finds in HTML */
typedef struct dos_net_html_events {
    /* A character of the text, in Unicode. Spaces and new lines come as they
     * are. Nothing comes from scripts, style sheets and comments. */
    void (*text)(void *context, uint32_t c);
    /* <name ...> or </name>, in lower case. Until it returns, html_attribute()
     * finds the attributes, and html_skip() leaves out what is up to the end of
     * this element. */
    void (*tag)(void *context, const char *name, int closing);
    /* The attributes that are of interest, up to a NULL. NULL: all of them. */
    const char *const *attributes;
} dos_net_html_events;

/* The same for html_open(), with what a page with scripts needs besides */
typedef struct dos_net_html_reader {
    uint32_t size;                      /* sizeof(dos_net_html_reader) */
    void (*text)(void *context, uint32_t c);
    void (*tag)(void *context, const char *name, int closing);
    const char *const *attributes;
    void (*raw)(void *context, uint32_t c);     /* the text in <script> and <style>, or NULL */
    void (*comment)(void *context, uint32_t c); /* in a comment, 0 at its end; or NULL */
} dos_net_html_reader;

/* Append-only block. X(return type, name, parameters). */
#define DOS_NET_API_FIELDS(X) \
    /* The connection. wifi() and ping() take what the commands WIFI and PING \
     * take, and return their ERRORLEVEL. */ \
    X(void, state, (dos_net_state *state)) \
    X(int, wifi, (const dos_net_host *host, const char *arguments)) \
    X(int, ping, (const dos_net_host *host, const char *arguments)) \
    /* The modem leaves the packet driver for the requests: DOS programs have \
     * no network until close(). */ \
    X(int, open, (const dos_net_host *host)) \
    X(void, close, (const dos_net_host *host)) \
    X(int, request, (const dos_net_host *host, const dos_net_request *request, \
                    const dos_net_sink *sink)) \
    X(void, progress, (uint32_t *received, uint32_t *speed)) /* bytes, bytes/s */ \
    /* The address of `link`, relative to `base`, or an address by itself if \
     * that is NULL or "". to: DOS_NET_URL_SIZE bytes, neither of the two. \
     * 0: it is not http or https. */ \
    X(int, url_join, (char *to, const char *base, const char *link)) \
    X(void, url_file_name, (char *name, const char *url)) /* 8.3: 13 bytes */ \
    /* out returns 0 to stop. inflate_feed(): 1 complete, 0 more to come, -1 \
     * damaged or stopped. */ \
    X(uint32_t, inflate_size, (void)) \
    X(void, inflate_start, (dos_net_inflate *z, int format, \
                            int (*out)(void *context, const uint8_t *data, uint32_t len), \
                            void *context)) \
    X(int, inflate_feed, (dos_net_inflate *z, const uint8_t *data, uint32_t len)) \
    /* charset: DOS_NET_UTF8 ..., or -1 if it is not known: then <meta> tells, \
     * and what is not UTF-8 is Windows-1251 */ \
    X(uint32_t, html_size, (void)) \
    X(void, html_start, (dos_net_html *html, const dos_net_html_events *events, \
                         void *context, int charset)) \
    X(void, html_feed, (dos_net_html *html, const void *data, uint32_t len)) \
    X(void, html_end, (dos_net_html *html)) \
    X(const char *, html_attribute, (const dos_net_html *html, const char *name)) /* or NULL; \
                         * since 28 the name "/" is there if the tag ends in "/>" */ \
    X(void, html_skip, (dos_net_html *html)) \
    X(int, html_charset, (const dos_net_html *html)) \
    /* "text/html; charset=koi8-r", or -1 */ \
    X(int, charset_of, (const char *text)) \
    X(uint32_t, to_unicode, (int charset, uint8_t c)) \
    /* The end of what was written, up to 4 bytes without a 0; the next \
     * character, or 0 at the end */ \
    X(char *, utf8_put, (char *to, uint32_t c)) \
    X(uint32_t, utf8_get, (const char **from)) \
    /* Since 28. As html_start(); size: of the memory at `html`, html_size() at \
     * least. More of it is room for the attributes of one tag, 6 KB else. */ \
    X(void, html_open, (dos_net_html *html, uint32_t size, const dos_net_html_reader *events, \
                        void *context, int charset)) \
    /* All attributes of the tag: name, 0, value, 0, the next name ... */ \
    X(const char *, html_attributes, (const dos_net_html *html, uint32_t *size))

typedef struct dos_net_api {
    uint32_t version, size;
#define DOS_NET_FIELD(r,n,a) r (*n)a;
    DOS_NET_API_FIELDS(DOS_NET_FIELD)
#undef DOS_NET_FIELD
} dos_net_api;
#pragma pack(pop)

/* An older firmware has a shorter table: dos_net_has(net, html_open) */
#define dos_net_has(net, name) \
    ((net)->size >= offsetof(dos_net_api, name) + sizeof((net)->name))

#ifndef DOS_OS_API_SYS_TABLE_BASE
#define DOS_OS_API_SYS_TABLE_BASE ((void *)(0x10100000ul))
#endif
/* Slot 126. NULL if the firmware is older than API v27 (the table ends there)
 * or has been built without the modem. */
static inline const dos_net_api *dos_net(void)
{
#ifdef DOS_NET_HOST_API                 /* tests without the firmware */
    extern const dos_net_api *DOS_NET_HOST_API(void);
    return DOS_NET_HOST_API();
#else
    const unsigned long *table = (const unsigned long *)DOS_OS_API_SYS_TABLE_BASE;
    typedef const dos_net_api *(*get_fn)(void);
    get_fn get = (get_fn)(uintptr_t)table[126];
    return get ? get() : NULL;
#endif
}
#endif
