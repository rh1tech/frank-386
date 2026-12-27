/*
 * cache.c - style sheets, scripts and pictures of the network on the disk, for
 * WINWEB.EXE: the modem is slow, and the memory is small.
 *
 * A file is 0000.DAT ... 0511.DAT in the directory of the cache: a head, the
 * address and what else the server has said, the data as they came (gzip stays
 * gzip). INDEX.DAT has a number for each address. It is only a hint, for each
 * file has its address itself, and CRCs: whatever happens to the power while
 * something is written, the wrong data are never taken for a file.
 *
 * How long one may be used without asking the server is what RFC 9111 says.
 * The time is that of the servers ("Date"): the clock of the PC may be wrong.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include "winweb.h"

#define SLOTS       512u
#define FILE_MAGIC  0x31435757u         /* WWC1 */
#define INDEX_MAGIC 0x31495757u         /* WWI1 */
#define CLUSTER     4096u               /* a guess: what a file takes at least */
#define BLOCK       4096u
#define TAG_SIZE    128u
#define DATE_SIZE   40u
#define TYPE_SIZE   72u
#define WORDS_SIZE  (DOS_NET_URL_SIZE + TYPE_SIZE + TAG_SIZE + DATE_SIZE)
#define SMALLEST    (256u * 1024u)      /* a cache of less is of no use */
#define NEARLY      600u                /* seconds that the clocks of servers may differ */
#define DAY         86400u

typedef struct slot {
    uint32_t hash;                      /* of the address */
    uint32_t size;                      /* on the disk, 0: it is free */
    uint32_t used;                      /* the higher, the later */
} slot;

typedef struct index_head { uint32_t magic, slots, turn; } index_head;

typedef struct file_head {
    uint32_t magic;                     /* 0: it is not complete */
    uint32_t words;                     /* the length of what follows: the address, the type, */
    uint32_t length, crc;               /* ETag, Last-Modified; and of the data */
    uint32_t got;                       /* when, in seconds since 1970; 0: the time was not known */
    uint32_t life;                      /* so many seconds from then on nobody has to ask */
    uint32_t gzip;
    uint32_t check;                     /* the CRC of all this and the words */
} file_head;

static slot *slots;                     /* NULL: there is no cache */
static uint8_t *block;                  /* what is read or written */
static char *words;                     /* of the file that has been found, or is written */
static char where[128];
static uint32_t limit, total, turn;     /* bytes; what is on the disk; the last slot.used */
static bool changed;                    /* the index is another one than on the disk */
static bool failed;                     /* no directory, or it cannot be written */

static struct { int slot; file_head head; const char *type, *tag, *modified; } found = { .slot = -1 };

/* The answer that comes, if it is one for the cache */
static struct {
    const char *url;                    /* NULL: it is not */
    bool moved, chunked, controlled, no_store, no_cache, expires;
    uint32_t until, modified, max_age;
    char tag[TAG_SIZE], changed[DATE_SIZE];
} came;

static struct {
    HFILE file;
    unsigned slot;
    uint32_t fill, expected;            /* bytes in block; of the data, if known, or 0xFFFFFFFF */
    file_head head;
} out = { .file = HFILE_ERROR };

/* ---- the time ---- */

static uint32_t clock_base, clock_at;
static uint32_t head_date, head_age;    /* of the answer that comes; another server had it so long */

static uint32_t time_now(void)          /* 0: no server has told it yet */
{
    return clock_base ? clock_base + (GetTickCount() - clock_at) / 1000 : 0;
}

static void time_told(void)
{
    if (!head_date)
        return;
    clock_base = head_date + head_age;
    clock_at = GetTickCount();
}

static uint32_t number(const char **t)
{
    uint32_t v = 0;
    while (**t == ' ' || **t == '-' || **t == ':')
        ++*t;
    for (; **t >= '0' && **t <= '9'; ++*t)
        v = v < 100000000u ? v * 10 + (uint32_t)(**t - '0') : v;
    return v;
}

/* "Sun, 06 Nov 1994 08:49:37 GMT", or 0 */
static uint32_t date_of(const char *t)
{
    static const char names[] = "janfebmaraprmayjunjulaugsepoctnovdec";
    static const uint16_t before[] = { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };
    t += until(t, ",");
    if (!*t++)
        return 0;
    const uint32_t day = number(&t);
    uint32_t month = 0;
    while (*t == ' ' || *t == '-')
        t++;
    while (month < 12 && ((t[0] | 0x20) != names[month * 3] || (t[1] | 0x20) != names[month * 3 + 1] ||
                          (t[2] | 0x20) != names[month * 3 + 2]))
        month++;
    if (month == 12)
        return 0;
    t += 3;
    const uint32_t year = number(&t), hour = number(&t), minute = number(&t), second = number(&t);
    if (year < 1970 || year > 2100 || !day || day > 31 || hour > 23 || minute > 59 || second > 60)
        return 0;
    const uint32_t y = year - (month < 2);      /* the leap day of this year counts from March on */
    const uint32_t days = (year - 1970) * 365 + (y / 4 - y / 100 + y / 400) - (1969 / 4 - 1969 / 100 + 1969 / 400) +
                          before[month] + day - 1;
    return days * DAY + hour * 3600 + minute * 60 + second;
}

/* ---- the directory ---- */

static uint32_t crc32(uint32_t crc, const uint8_t *data, uint32_t len)
{
    static const uint32_t table[16] = {
        0x00000000, 0x1DB71064, 0x3B6E20C8, 0x26D930AC, 0x76DC4190, 0x6B6B51F4, 0x4DB26158, 0x5005713C,
        0xEDB88320, 0xF00F9344, 0xD6D6A3E8, 0xCB61B38C, 0x9B64C2B0, 0x86D3D2D4, 0xA00AE278, 0xBDBDF21C
    };
    while (len--) {
        crc ^= *data++;
        crc = crc >> 4 ^ table[crc & 15];
        crc = crc >> 4 ^ table[crc & 15];
    }
    return crc;
}

static uint32_t check_of(const file_head *h)
{
    return crc32(crc32(~0u, (const uint8_t *)h, offsetof(file_head, check)), (const uint8_t *)words, h->words);
}

static const char *name_of(unsigned i)  /* SLOTS: the index */
{
    static char name[sizeof(where) + 16];
    if (i < SLOTS)
        wsprintf(name, "%s\\%04u.DAT", (LPSTR)where, i);
    else
        wsprintf(name, "%s\\INDEX.DAT", (LPSTR)where);
    return name;
}

static void file_delete(unsigned i)
{
    OFSTRUCT of;
    OpenFile(name_of(i), &of, OF_DELETE);
}

static void slot_free(unsigned i)
{
    if (!slots[i].size)
        return;
    file_delete(i);
    total -= slots[i].size;
    slots[i].size = 0;
    changed = true;
}

/* A free one, or that which has not been used for the longest time */
static unsigned slot_oldest(bool or_free, unsigned but)
{
    unsigned oldest = SLOTS;
    for (unsigned i = 0; i < SLOTS; i++) {
        if (or_free && !slots[i].size)
            return i;
        if (slots[i].size && i != but && (oldest == SLOTS || slots[i].used < slots[oldest].used))
            oldest = i;
    }
    return oldest;
}

static void make_way(uint32_t bytes, unsigned but)
{
    unsigned i;
    while (total + bytes > limit && (i = slot_oldest(false, but)) != SLOTS)
        slot_free(i);
}

void cache_save(void)
{
    if (!slots || !changed)
        return;
    const index_head h = { INDEX_MAGIC, SLOTS, turn };
    HFILE f = _lopen(name_of(SLOTS), OF_READWRITE);
    if (f == HFILE_ERROR)
        f = _lcreat(name_of(SLOTS), 0);
    if (f == HFILE_ERROR)
        return;
    changed = _lwrite(f, &h, sizeof(h)) != sizeof(h) ||
              _lwrite(f, slots, SLOTS * sizeof(slot)) != SLOTS * sizeof(slot);
    _lclose(f);
}

/* The files that the index tells of. False: it is none. */
static bool index_read(void)
{
    index_head h;
    HFILE f = _lopen(name_of(SLOTS), OF_READ);
    if (f == HFILE_ERROR)
        return false;
    bool good = _lread(f, &h, sizeof(h)) == sizeof(h) && h.magic == INDEX_MAGIC && h.slots == SLOTS &&
                _lread(f, slots, SLOTS * sizeof(slot)) == SLOTS * sizeof(slot);
    _lclose(f);
    total = 0;
    for (unsigned i = 0; good && i < SLOTS; i++) {
        good = slots[i].size <= 0x7FFFFFFFu - total;
        total += good ? slots[i].size : 0;
    }
    turn = good ? h.turn : 0;
    return good;
}

bool cache_start(const char *dir, uint32_t kb)
{
    if (slots || failed)
        return !failed;
    slots = (slot *)calloc(1, SLOTS * sizeof(slot) + BLOCK + WORDS_SIZE);
    if (!slots)                         /* there may be some later */
        return false;
    block = (uint8_t *)(slots + SLOTS);
    words = (char *)(block + BLOCK);
    lstrcpyn(where, dir, sizeof(where));
    limit = (kb > 65536 ? 65536 : kb) * 1024;
    limit = limit < SMALLEST ? SMALLEST : limit;
    const bool made = CreateDirectoryN(where);
    if (!index_read()) {
        memset(slots, 0, SLOTS * sizeof(slot));
        total = 0;
        for (unsigned i = 0; !made && i < SLOTS; i++)
            file_delete(i);
        changed = true;
        cache_save();
        if (changed) {
            failed = true;
            cache_stop();
            return false;
        }
    }
    make_way(0, SLOTS);
    return true;
}

void cache_stop(void)
{
    if (!slots)
        return;
    cache_end(false);
    if (!failed)
        cache_save();
    free(slots);
    slots = NULL;
    found.slot = -1;
}

void cache_clear(void)
{
    for (unsigned i = 0; slots && i < SLOTS; i++)
        slot_free(i);
    found.slot = -1;
    cache_save();
}

void cache_size(uint32_t *files, uint32_t *bytes)
{
    *files = 0;
    *bytes = slots ? total : 0;
    for (unsigned i = 0; slots && i < SLOTS; i++)
        *files += slots[i].size != 0;
}

/* ---- a file that is there ---- */

/* The file of a slot, after its head, if it is that of the address */
static HFILE file_open(unsigned i, const char *url)
{
    file_head *const h = &found.head;
    const char *parts[4];
    unsigned n = 0;
    HFILE f = _lopen(name_of(i), OF_READ);
    if (f == HFILE_ERROR)
        return f;
    if (_lread(f, h, sizeof(*h)) == sizeof(*h) && h->magic == FILE_MAGIC && h->words && h->words <= WORDS_SIZE &&
        _lread(f, words, h->words) == h->words && !words[h->words - 1] && h->check == check_of(h)) {
        for (uint32_t at = 0; at < h->words && n < 4; at += (uint32_t)strlen(words + at) + 1)
            parts[n++] = words + at;
        if (n == 4 && !strcmp(words, url)) {
            found.type = parts[1];
            found.tag = parts[2];
            found.modified = parts[3];
            return f;
        }
    }
    _lclose(f);
    return HFILE_ERROR;
}

int cache_find(const char *url)
{
    const uint32_t hash = text_hash(url);
    found.slot = -1;
    for (unsigned i = 0; slots && i < SLOTS && found.slot < 0; i++) {
        HFILE f = slots[i].size && slots[i].hash == hash ? file_open(i, url) : HFILE_ERROR;
        if (f == HFILE_ERROR)
            continue;
        _lclose(f);
        found.slot = (int)i;
        slots[i].used = ++turn;
        changed = true;
    }
    if (found.slot < 0)
        return CACHE_NONE;
    const uint32_t now = time_now(), got = found.head.got;
    return now && now + NEARLY >= got && (now < got || now - got < found.head.life) ? CACHE_FRESH : CACHE_OLD;
}

const char *cache_question(void)
{
    static char fields[TAG_SIZE + DATE_SIZE + 48];
    fields[0] = 0;
    if (found.slot < 0)
        return NULL;
    if (found.tag[0])
        wsprintf(fields, "If-None-Match: %s\r\n", (LPSTR)found.tag);
    if (found.modified[0])
        wsprintf(fields + strlen(fields), "If-Modified-Since: %s\r\n", (LPSTR)found.modified);
    return fields[0] ? fields : NULL;
}

void cache_answer(dos_net_answer *a)
{
    memset(a, 0, sizeof(*a));
    a->status = 200;
    a->type = found.type;
    a->url = words;
    a->length = found.head.length;
    a->limited = 1;
    a->gzip = found.head.gzip != 0;
}

int cache_read(int (*data)(void *context, const uint8_t *data, uint32_t len))
{
    uint32_t left = found.head.length, crc = ~0u;
    bool wanted = true;                 /* if not: is it because of damage? */
    int result = DOS_NET_DONE;
    if (found.slot < 0)
        return DOS_NET_FAILED;
    HFILE f = _lopen(name_of((unsigned)found.slot), OF_READ);
    if (f == HFILE_ERROR)
        return DOS_NET_FAILED;
    _llseek(f, (LONG)(sizeof(file_head) + found.head.words), 0);
    while (left && result == DOS_NET_DONE) {
        const UINT n = left < BLOCK ? left : BLOCK;
        if (_lread(f, block, n) != n) {
            result = DOS_NET_FAILED;
            break;
        }
        crc = crc32(crc, block, n);
        left -= n;
        wanted = wanted && data(NULL, block, n);
        if (work_goes_on())
            result = DOS_NET_CANCELLED;
    }
    _lclose(f);
    if (result == DOS_NET_DONE && ~crc != found.head.crc)
        result = DOS_NET_FAILED;
    if (result == DOS_NET_FAILED) {
        slot_free((unsigned)found.slot);
        found.slot = -1;
    }
    return result == DOS_NET_DONE && !wanted ? DOS_NET_CANCELLED : result;
}

/* ---- what the servers say ---- */

/* The value of "Name: value", or NULL. name: in lower case, with its colon. */
static const char *value_of(const char *line, const char *name)
{
    while (*name)
        if ((*line >= 'A' && *line <= 'Z' ? *line | 0x20 : *line) != *name)
            return NULL;
        else
            line++, name++;
    while (*line == ' ' || *line == '\t')
        line++;
    return line;
}

void cache_field(const char *line)
{
    const char *v;
    if ((v = value_of(line, "date:")) != NULL) {
        head_date = date_of(v);
        time_told();
    } else if ((v = value_of(line, "age:")) != NULL) {
        head_age = number(&v);
        time_told();
    } else if (!came.url) {
        return;
    } else if ((v = value_of(line, "cache-control:")) != NULL) {
        came.controlled = true;
        while (*v) {
            const char *age = value_of(v, "max-age=");
            came.no_store = came.no_store || value_of(v, "no-store") != NULL;
            came.no_cache = came.no_cache || value_of(v, "no-cache") != NULL;
            if (age) {
                came.max_age = number(&age);
                came.expires = true;
                came.until = 0;
            }
            v += until(v, ",");
            while (*v == ',' || *v == ' ')
                v++;
        }
    } else if ((v = value_of(line, "expires:")) != NULL) {
        came.controlled = true;
        if (!came.expires) {            /* max-age counts more */
            came.until = date_of(v);
            came.expires = true;
        }
    } else if ((v = value_of(line, "etag:")) != NULL) {
        if (strlen(v) < sizeof(came.tag))
            strcpy(came.tag, v);
    } else if ((v = value_of(line, "last-modified:")) != NULL) {
        if (strlen(v) < sizeof(came.changed))
            strcpy(came.changed, v);
        came.modified = date_of(v);
    } else if ((v = value_of(line, "vary:")) != NULL) {
        came.no_store = came.no_store || *v == '*' || find_text(v, "cookie");
    } else if ((v = value_of(line, "transfer-encoding:")) != NULL) {
        came.chunked = find_text(v, "chunked") != NULL;
    } else if (value_of(line, "location:")) {
        came.moved = true;              /* the file has another address */
    }
}

static uint32_t life(void)
{
    const uint32_t date = head_date ? head_date : time_now();
    uint32_t t = 0;
    if (came.no_cache)
        return 0;
    if (came.max_age)
        t = came.max_age;
    else if (came.expires)
        t = came.until > date ? came.until - date : 0;
    else if (came.modified && date > came.modified)     /* the server does not tell: a tenth of its age */
        t = (date - came.modified) / 10 < 7 * DAY ? (date - came.modified) / 10 : 7 * DAY;
    t = t > head_age ? t - head_age : 0;
    return t < 365 * DAY ? t : 365 * DAY;
}

/* ---- a file that comes ---- */

void cache_ask(const char *url)
{
    memset(&came, 0, sizeof(came));
    came.url = slots ? url : NULL;
    head_date = head_age = 0;
}

static void out_drop(void)
{
    if (out.file == HFILE_ERROR)
        return;
    _lclose(out.file);
    out.file = HFILE_ERROR;
    file_delete(out.slot);
}

static bool out_write(const void *data, uint32_t len)
{
    if (_lwrite(out.file, data, len) == len)
        return true;
    /* The disk is full: with less it may do */
    out_drop();
    limit = total / 4 * 3 < SMALLEST ? 0 : total / 4 * 3;
    make_way(0, SLOTS);
    return false;
}

static char *word_put(char *to, const char *t, uint32_t size)
{
    lstrcpyn(to, t, (int)size);
    return to + strlen(to) + 1;
}

void cache_begin(const dos_net_answer *a)
{
    const uint32_t most = limit / 4, lives = life();
    if (!came.url)                      /* a page, a script's request: the head of the next one is another */
        head_date = head_age = 0;
    if (!came.url || !slots || !limit || a->status != 200 || came.moved || came.no_store ||
        (!a->limited && !came.chunked) ||       /* nobody would know if the end is missing */
        (a->limited && a->length > most) || (!lives && !came.tag[0] && !came.changed[0]))
        return;
    /* What there was of this address goes */
    out.slot = found.slot >= 0 ? (unsigned)found.slot : slot_oldest(true, SLOTS);
    found.slot = -1;
    slot_free(out.slot);
    make_way(a->limited ? a->length + CLUSTER : 8 * CLUSTER, SLOTS);
    memset(&out.head, 0, sizeof(out.head));
    out.head.got = time_now();
    out.head.life = lives;
    out.head.gzip = a->gzip;
    out.fill = 0;
    out.expected = a->limited ? a->length : 0xFFFFFFFFu;
    char *t = word_put(words, came.url, DOS_NET_URL_SIZE);
    t = word_put(t, a->type, TYPE_SIZE);
    t = word_put(t, came.tag, TAG_SIZE);
    t = word_put(t, came.changed, DATE_SIZE);
    out.head.words = (uint32_t)(t - words);
    out.head.crc = ~0u;
    out.file = _lcreat(name_of(out.slot), 0);
    if (out.file != HFILE_ERROR && out_write(&out.head, sizeof(out.head)))
        out_write(words, out.head.words);
}

void cache_data(const uint8_t *data, uint32_t len)
{
    while (len && out.file != HFILE_ERROR) {
        const uint32_t n = len < BLOCK - out.fill ? len : BLOCK - out.fill;
        memcpy(block + out.fill, data, n);
        out.head.crc = crc32(out.head.crc, data, n);
        out.head.length += n;
        out.fill += n;
        data += n;
        len -= n;
        if (out.head.length > limit / 4)
            out_drop();
        else if (out.fill == BLOCK && out_write(block, BLOCK))
            out.fill = 0;
    }
}

bool cache_end(bool good)
{
    const char *const url = came.url;
    came.url = NULL;
    if (out.file == HFILE_ERROR)
        return false;
    out.head.magic = FILE_MAGIC;
    out.head.crc = ~out.head.crc;
    if (!good || !url || (out.expected != 0xFFFFFFFFu && out.expected != out.head.length)) {
        out_drop();
        return false;
    }
    if (out.fill && !out_write(block, out.fill))
        return false;
    out.head.check = check_of(&out.head);
    _llseek(out.file, 0, 0);
    if (!out_write(&out.head, sizeof(out.head)))
        return false;
    _lclose(out.file);
    out.file = HFILE_ERROR;
    slot *const s = &slots[out.slot];
    s->hash = text_hash(url);
    s->size = (uint32_t)(sizeof(out.head) + out.head.words + out.head.length + CLUSTER - 1) / CLUSTER * CLUSTER;
    s->used = ++turn;
    total += s->size;
    changed = true;
    make_way(0, out.slot);
    cache_save();                       /* the page may take minutes, and the PC be switched off */
    return true;
}

void cache_renew(void)
{
    if (found.slot < 0)
        return;
    if (!came.modified)
        came.modified = date_of(found.modified);
    found.head.got = time_now();
    if (came.controlled)
        found.head.life = life();
    found.head.check = check_of(&found.head);
    HFILE f = _lopen(name_of((unsigned)found.slot), OF_READWRITE);
    if (f == HFILE_ERROR)
        return;
    _lwrite(f, &found.head, sizeof(found.head));
    _lclose(f);
}
