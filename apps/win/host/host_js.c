/*
 * host_js.c - the firmware's JavaScript engine (apps/api/dos_js.h) for the
 * host tests of WINWEB: src/js_api.c as it is, with the clock of the host.
 * HOSTJS_TIME=seconds since 1970: it stands still, for snapshots.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#define JS_API_HOST
#include "../../../src/js_api.c"
#undef gettimeofday

static int js_gettimeofday(struct timeval *tv)
{
    const char *at = getenv("HOSTJS_TIME");
    if (!at)
        return gettimeofday(tv, NULL);
    tv->tv_sec = (time_t)atol(at);
    tv->tv_usec = 0;
    return 0;
}

static int js_getentropy(void *to, size_t len)
{
    static uint32_t v = 0x12345678u;    /* the same each time */
    for (uint8_t *p = to; len--; p++) {
        v = v * 1103515245u + 12345u;
        *p = (uint8_t)(v >> 16);
    }
    return 0;
}

const dos_js_api *host_js_api(void) { return dos_api_js(); }
