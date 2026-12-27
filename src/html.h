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
#define HTML_NAME_SIZE 48u              /* the name of a tag or an attribute, with its 0 */

enum { RAW_HIDDEN = 1, RAW_TEXT };

struct html {
    dos_net_html_reader events;
    void *context;

    bool declared;                      /* the character set is known */
    uint8_t charset;
    uint32_t value, least;              /* UTF-8 character */
    uint8_t left, raw_len, raw_bytes[4];

    uint8_t state, after;               /* `after` an entity */
    char entity[12];
    uint8_t entity_len;
    bool closing;
    bool slash;                         /* <br/> */
    char name[HTML_NAME_SIZE];          /* of the tag */
    uint8_t name_len;
    uint8_t raw;                        /* RAW_*, up to </raw_name */
    char raw_name[17];
    uint8_t raw_match;
    uint16_t raw_upper;                 /* the letters of it that came in upper case */
    char quote;
    uint8_t dashes, held;               /* held: those that may belong to the comment */
    bool keep;                          /* the attribute is of interest */
    uint32_t used, attribute_at, value_at;

    char skip[HTML_NAME_SIZE];          /* nothing is reported until its end */
    uint32_t skip_depth;

    char *tag;
    uint32_t tag_size;
    char own[HTML_TAG_SIZE];            /* or more: html_open() */
};

void html_start(struct html *h, const dos_net_html_events *events, void *context, int charset);
/* size: of the memory at h. What is more than sizeof(struct html) makes room for
 * longer attributes. */
void html_open(struct html *h, uint32_t size, const dos_net_html_reader *events, void *context,
               int charset);
const char *html_attributes(const struct html *h, uint32_t *size);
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
