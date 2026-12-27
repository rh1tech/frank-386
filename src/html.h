/* A reader of HTML that comes in pieces. The events are in apps/api/dos_net.h */
#ifndef HTML_H
#define HTML_H

#include <stdbool.h>
#include <stdint.h>
#include "../apps/api/dos_net.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HTML_TAG_SIZE 6144u             /* the attributes of a tag */

enum { RAW_HIDDEN = 1, RAW_TEXT };

struct html {
    const dos_net_html_events *events;
    void *context;

    bool declared;                      /* the character set is known */
    uint8_t charset;
    uint32_t value, least;              /* UTF-8 character */
    uint8_t left, raw_len, raw_bytes[4];

    uint8_t state, after;               /* `after` an entity */
    char entity[12];
    uint8_t entity_len;
    bool closing;
    char name[16];                      /* of the tag */
    uint8_t name_len;
    uint8_t raw;                        /* RAW_*, up to </raw_name */
    char raw_name[17];
    uint8_t raw_match;
    char quote;
    uint8_t dashes;
    bool keep;                          /* the attribute is of interest */
    uint32_t used, attribute_at, value_at;

    char skip[16];                      /* nothing is reported until its end */
    uint32_t skip_depth;

    char tag[HTML_TAG_SIZE];
};

void html_start(struct html *h, const dos_net_html_events *events, void *context, int charset);
void html_feed(struct html *h, const void *data, uint32_t len);
void html_end(struct html *h);
const char *html_attribute(const struct html *h, const char *name);
void html_skip(struct html *h);
int html_charset(const struct html *h);

int html_charset_of(const char *text);
uint32_t html_to_unicode(int charset, uint8_t c);
char *html_utf8_put(char *to, uint32_t c);
uint32_t html_utf8_get(const char **from);

#ifdef __cplusplus
}
#endif

#endif
