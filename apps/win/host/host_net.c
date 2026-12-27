/*
 * host_net.c - the firmware's network API (apps/api/dos_net.h) for the host
 * tests of WINWEB: its reader of tags and its inflate as they are, the network
 * played by files (mkweb.py). http://name/dir/x.htm is
 * HOSTWIN/WEB/NAME/DIR/X.HTM, and
 *   http://name/        INDEX.HTM there
 *   X.TO                the file X is elsewhere: this one has the address
 *   X.GZ                the file X, sent compressed
 *   X.HDR               lines of the head of the answer, besides. With an ETag
 *                       there the answer to If-None-Match is 304
 *   http://echo/...     answers what it was asked
 *   http://log/...      prints the body it was sent
 *   X.STALL             after so many bytes nothing more comes
 *   http://dead/...     does not answer
 *   http://mute/...     neither says so
 * HOSTNET_OFFLINE=1: no Wi-Fi until wifi() is called. HOSTNET_DELAY=ms: so long
 * for each 255 bytes. HOSTNET_DATE=s: the servers' time is so much later.
 * HOSTNET_DEAD=text: the servers with this in their names do not answer.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include "net_mock/ff.h"
#include "../../../src/html.h"
#include "../../../src/inflate.h"

/* the printable part of code page 866 */
WORD_FF ff_oem2uni(WORD_FF c, WORD_FF code_page)
{
    (void)code_page;
    if (c < 0x80)
        return c;
    if (c < 0xB0)
        return (WORD_FF)(c - 0x80 + 0x410);
    if (c >= 0xE0 && c < 0xF0)
        return (WORD_FF)(c - 0xE0 + 0x440);
    return c == 0xF0 ? 0x401 : c == 0xF1 ? 0x451 : 0x2588;
}

static int is_open, online = -1;
static uint32_t received;

static void net_state(dos_net_state *s)
{
    memset(s, 0, sizeof(*s));
    s->modem = 1;
    s->connected = online != 0;
    s->busy = (uint8_t)is_open;
}

static int net_wifi(const dos_net_host *h, const char *arguments)
{
    h->print(h->context, "Connecting...\r\n");
    if (strcmp(arguments, "ON") || h->wait(h->context))
        return 1;
    online = 1;
    return 0;
}

static int net_ping(const dos_net_host *h, const char *arguments)
{
    (void)h;
    (void)arguments;
    return 1;
}

static int net_open(const dos_net_host *h)
{
    (void)h;
    if (online < 0)
        online = !getenv("HOSTNET_OFFLINE");
    if (!online)
        return DOS_NET_OFFLINE;
    is_open = 1;
    return DOS_NET_DONE;
}

static void net_close(const dos_net_host *h)
{
    (void)h;
    is_open = 0;
}

static int url_join(char *to, const char *base, const char *link)
{
    char scheme[8] = "https", path[2 * DOS_NET_URL_SIZE] = "";
    const char *rest = link;
    if (!strncasecmp(link, "http://", 7) || !strncasecmp(link, "https://", 8)) {
        strcpy(scheme, (link[4] | 0x20) == 's' ? "https" : "http");
        rest = strstr(link, "//") + 2;
    } else if (base && *base) {
        const size_t s = strcspn(base, ":"), host = s + 3 + strcspn(base + s + 3, "/");
        memcpy(scheme, base, s);
        scheme[s] = 0;
        if (link[0] == '/' && link[1] == '/') {
            rest = link + 2;
        } else {
            size_t keep;
            if (link[strcspn(link, ":/?#")] == ':')
                return 0;
            strcpy(path, base + s + 3);
            path[strcspn(path, "#")] = 0;
            if (*link == '/')
                keep = host - s - 3;
            else if (*link == '?')
                keep = strcspn(path, "?");
            else if (!*link || *link == '#')
                keep = strlen(path);
            else
                for (keep = strcspn(path, "?"); path[keep - 1] != '/'; keep--) {}
            snprintf(path + keep, sizeof(path) - keep, "%s", link);
            rest = path;
        }
    }
    char all[2 * DOS_NET_URL_SIZE + 16];
    snprintf(all, sizeof(all), "%s://%s", scheme, rest);
    all[strcspn(all, "#")] = 0;
    char *host = strstr(all, "//") + 2;
    if (strcspn(host, "/?: ") == 0 || strcspn(host, " ") < strcspn(host, "/?") ||
        strlen(all) + 2 > DOS_NET_URL_SIZE)
        return 0;
    char *p = host + strcspn(host, "/?");
    if (*p != '/') {
        memmove(p + 1, p, strlen(p) + 1);
        *p = '/';
    }
    char *up;
    while ((up = strstr(p, "/../")) != NULL) {
        char *from = up;
        while (from > p && *--from != '/') {}
        memmove(from, up + 3, strlen(up + 3) + 1);
    }
    while ((up = strstr(p, "/./")) != NULL)
        memmove(up, up + 2, strlen(up + 2) + 1);
    char *t = to;
    for (const uint8_t *c = (const uint8_t *)all; *c && t < to + DOS_NET_URL_SIZE - 4; c++)
        if (*c > ' ' && *c < 0x7F)
            *t++ = (char)*c;
        else
            t += sprintf(t, "%%%02X", *c);
    *t = 0;
    return 1;
}

static const char *type_of(const char *name)
{
    static const char *const types[][2] = {
        { ".htm", "text/html" }, { ".html", "text/html; charset=utf-8" }, { ".gif", "image/gif" },
        { ".png", "image/png" }, { ".jpg", "image/jpeg" }, { ".txt", "text/plain" },
        { ".koi", "text/html; charset=koi8-r" }, { ".zip", "application/zip" },
        { ".css", "text/css" }, { ".js", "text/javascript" }, { ".mjs", "text/javascript" },
        { ".json", "application/json" }, { ".jsn", "application/json" }
    };
    const char *dot = strrchr(name, '.');
    for (size_t i = 0; dot && i < sizeof(types) / sizeof(types[0]); i++)
        if (!strcasecmp(dot, types[i][0]))
            return types[i][1];
    return dot && !strchr(dot, '/') ? "application/octet-stream" : "text/html; charset=utf-8";
}

/* stall: after so many bytes nothing more comes */
static int send_all(const dos_net_host *h, const dos_net_sink *sink, const uint8_t *data, size_t size, size_t stall)
{
    const useconds_t pause = getenv("HOSTNET_DELAY") ? (useconds_t)atoi(getenv("HOSTNET_DELAY")) : 0;
    for (size_t at = 0; at < size; at += 255) {
        const size_t n = size - at < 255 ? size - at : 255;
        while (at >= stall)
            if (usleep(1000), h->wait(h->context))
                return DOS_NET_CANCELLED;
        if (pause)
            usleep(pause * 1000);
        if ((pause || !(at / 255 % 16)) && h->wait(h->context))
            return DOS_NET_CANCELLED;
        received += (uint32_t)n;
        if (!sink->data(h->context, data + at, (uint32_t)n))
            return DOS_NET_CANCELLED;
    }
    return DOS_NET_DONE;
}

static int net_request(const dos_net_host *h, const dos_net_request *r, const dos_net_sink *sink)
{
    char url[DOS_NET_URL_SIZE], next[DOS_NET_URL_SIZE], name[4096], text[8192];
    if (!is_open) {
        fprintf(stderr, "host_net: request without open()\n");
        abort();
    }
    received = 0;
    if (!url_join(url, NULL, r->url))
        return DOS_NET_FAILED;
    for (int turn = 0; turn < 8; turn++) {
        const char *fields = r->fields ? r->fields(h->context, url) : NULL;
        const char *host = strstr(url, "//") + 2;
        fprintf(stderr, "host_net: %s %s%s%s", turn ? "GET" : r->method ? r->method : r->body ? "POST" : "GET", url,
                fields ? " " : "", fields ? fields : "\n");
        const char *dead = getenv("HOSTNET_DEAD");
        const char *is_dead = dead ? strstr(host, dead) : NULL;
        if (!strncmp(host, "dead/", 5) || (is_dead && is_dead < strchr(host, '/'))) {
            h->print(h->context, "The server does not ");
            h->print(h->context, "answer.\r\n");
            return h->wait(h->context) ? DOS_NET_CANCELLED : DOS_NET_FAILED;
        }
        if (!strncmp(host, "mute/", 5)) {           /* it takes the connection, and is silent */
            while (!h->wait(h->context))
                usleep(1000);
            return DOS_NET_CANCELLED;
        }
        if (!strncmp(host, "log/", 4)) {
            fprintf(stderr, "%s\n", r->body ? r->body : "");
            sink->field(h->context, url, "Access-Control-Allow-Origin: *");
            dos_net_answer a = { 200, "text/plain", url, 0, 0, 0, { 0, 0 } };
            return sink->begin(h->context, &a) ? DOS_NET_DONE : DOS_NET_CANCELLED;
        }
        if (!strncmp(host, "echo/", 5)) {
            sink->field(h->context, url, "Set-Cookie: seen=1; path=/");
            dos_net_answer a = { 200, "text/html; charset=utf-8", url, 0, 0, 0, { 0, 0 } };
            if (!sink->begin(h->context, &a))
                return DOS_NET_CANCELLED;
            sink->field(h->context, url, "Access-Control-Allow-Origin: *");
            const int length = !r->body ? 1 : r->length ? (int)r->length : (int)strlen(r->body);
            snprintf(text, sizeof(text), "<title>Echo</title><h1>Echo</h1><p>URL: %s<p>Body: %.*s<p>%s%s%s%s",
                     url, length, r->body ? r->body : "-", fields ? fields : "no cookies",
                     r->method ? r->method : "", r->type ? " " : "", r->type ? r->type : "");
            return send_all(h, sink, (const uint8_t *)text, strlen(text), SIZE_MAX);
        }
        snprintf(name, sizeof(name), "HOSTWIN/WEB/%s", host);
        name[strcspn(name, "?")] = 0;
        if (name[strlen(name) - 1] == '/')
            strcat(name, "INDEX.HTM");
        for (char *c = name; *c; c++)
            if (*c >= 'a' && *c <= 'z')
                *c -= 'a' - 'A';
        char other[4200];
        snprintf(other, sizeof(other), "%s.TO", name);
        FILE *f = fopen(other, "rb");
        if (f) {
            text[fread(text, 1, 1000, f)] = 0;
            fclose(f);
            text[strcspn(text, "\r\n")] = 0;
            if (!url_join(next, url, text))
                return DOS_NET_FAILED;
            strcpy(url, next);
            continue;
        }
        dos_net_answer a = { 200, type_of(name), url, 0, 0, 0, { 0, 0 } };
        const time_t then = time(NULL) + (getenv("HOSTNET_DATE") ? atoi(getenv("HOSTNET_DATE")) : 0);
        strftime(text, sizeof(text), "Date: %a, %d %b %Y %H:%M:%S GMT", gmtime(&then));
        sink->field(h->context, url, text);
        snprintf(other, sizeof(other), "%s.HDR", name);
        f = fopen(other, "rb");
        while (f && fgets(text, 1000, f)) {
            text[strcspn(text, "\r\n")] = 0;
            sink->field(h->context, url, text);
            const char *tag = fields ? strstr(fields, "If-None-Match: ") : NULL;
            if (tag && !strncasecmp(text, "ETag: ", 6) && !strncmp(tag + 15, text + 6, strlen(text + 6)))
                a.status = 304;
        }
        if (f)
            fclose(f);
        if (a.status == 304) {
            a.limited = 1;
            return sink->begin(h->context, &a) ? DOS_NET_DONE : DOS_NET_CANCELLED;
        }
        f = fopen(name, "rb");
        if (!f) {
            snprintf(other, sizeof(other), "%s.GZ", name);
            f = fopen(other, "rb");
            a.gzip = f != NULL;
        }
        if (!f) {
            a.status = 404;
            a.type = "text/html";
            if (!sink->begin(h->context, &a))
                return DOS_NET_CANCELLED;
            return send_all(h, sink, (const uint8_t *)"<h1>404</h1>No such page.", 25, SIZE_MAX);
        }
        fseek(f, 0, SEEK_END);
        a.length = (uint32_t)ftell(f);
        a.limited = 1;
        rewind(f);
        uint8_t *data = malloc(a.length + 1);
        const size_t size = fread(data, 1, a.length, f);
        fclose(f);
        snprintf(text, sizeof(text), "Content-Type: %s", a.type);
        sink->field(h->context, url, text);
        size_t stall = SIZE_MAX;
        snprintf(other, sizeof(other), "%s.STALL", name);
        if ((f = fopen(other, "rb")) != NULL) {
            text[fread(text, 1, 20, f)] = 0;
            fclose(f);
            stall = (size_t)atoi(text);
        }
        const int result = !sink->begin(h->context, &a) ? DOS_NET_CANCELLED : send_all(h, sink, data, size, stall);
        free(data);
        return result;
    }
    return DOS_NET_FAILED;
}

static void net_progress(uint32_t *bytes, uint32_t *speed)
{
    *bytes = received;
    *speed = 12345;
}

static void url_file_name(char *name, const char *url)
{
    const char *slash = strrchr(url, '/');
    snprintf(name, 13, "%s", slash && slash[1] ? slash + 1 : "INDEX.HTM");
}

/* Of the C library of the system: WINWEB tells it when memory is short */
size_t malloc_largest_block(void) { return 4u << 20; }

static uint32_t inflate_size(void) { return sizeof(struct inflate); }
static uint32_t html_size(void) { return sizeof(struct html); }

const dos_net_api *host_net_api(void)
{
    static const dos_net_api api = {
        DOS_NET_API_VERSION, sizeof(dos_net_api), net_state, net_wifi, net_ping, net_open, net_close,
        net_request, net_progress, url_join, url_file_name, inflate_size, inflate_start,
        inflate_feed, html_size, html_start, html_feed, html_end, html_attribute, html_skip,
        html_charset, html_charset_of, html_to_unicode, html_utf8_put, html_utf8_get,
        html_open, html_attributes
    };
    return &api;
}
