/*
 * JavaScript for programs: slot 127 of the API table, see apps/api/dos_js.h.
 *
 * QuickJS (src/quickjs) is compiled here in one piece, with what it wants of
 * an operating system taken away or put in its place. It is cold code in the
 * upper block of the flash and has no memory of its own: 16 bytes besides what
 * the programs give it.
 *
 * It is as it comes but for three things, marked `murm386` in quickjs.c and
 * cutils.h. A function does not keep a copy of its text, as one in another
 * would keep it again: String(f) gives "[native code]". Compiled code is not
 * tied to the context it has been compiled in: each function made of it has its
 * context, so several pages (frames) can run one copy of a script. And when the
 * memory ends while a script is compiled, the engine stops there: as it comes,
 * it goes on and writes to places in the code that it could not make, which are
 * in somebody else's block. On the one heap that all programs of WINN share,
 * that was the end of malloc() for all of them.
 */
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

/* ---- What the engine finds instead of the system ------------------------ */

static int js_gettimeofday(struct timeval *tv);
static int js_getentropy(void *to, size_t len);

/* No threads, no atomics, nothing to print to; local time is universal time */
#define __DJGPP 1
#define gettimeofday(tv, zone) js_gettimeofday(tv)
#define localtime_r(t, to) ((void)(t), (void)memset((to), 0, sizeof(*(to))))
#define gmtime_r(t, to) ((void)(t), (void)memset((to), 0, sizeof(*(to))))
#define mktime(from) ((void)(from), (time_t)0)
#define difftime(a, b) ((double)((a) - (b)))
#define printf(...) ((void)0)
#define fprintf(...) ((void)0)
#define fputc(c, file) ((void)0)
#define fputs(text, file) ((void)0)
#ifndef NDEBUG
#define NDEBUG
#endif
#ifndef PRId64                          /* not every newlib has it */
#define PRId64 "lld"
#endif

#include "quickjs/cutils.h"
#define js__random_bytes js_getentropy

#include "quickjs/dtoa.c"
#include "quickjs/libunicode.c"
#include "quickjs/libregexp.c"
#include "quickjs/quickjs.c"

/* ---- The table ---------------------------------------------------------- */

#include "../apps/api/dos_js.h"

static const void *const functions[] = {
#define JS_FN(name) (const void *)name,
#include "../apps/api/dos_js_list.h"
#undef JS_FN
};

#define STRINGIFY_(x) #x                /* quickjs.c has let them go */
#define STRINGIFY(x) STRINGIFY_(x)

_Static_assert(sizeof(functions) / sizeof(functions[0]) == DOS_JS_FUNCTIONS, "dos_js_list.h");

static const dos_js_api api = {
    .version = DOS_JS_API_VERSION,
    .count = DOS_JS_FUNCTIONS,
    .engine = "QuickJS-ng " QJS_VERSION_STRING,
    .function = functions
};

const dos_js_api *dos_api_js(void) { return &api; }

#ifndef JS_API_HOST                     /* else apps/win/host/host_js.c has them */
/* ---- The clock and chance ----------------------------------------------- */

/* Last: the names of the registers are macros, the engine uses some of them */
#include "pc.h"
#include "286/cpu.h"
#include "hardware/structs/rosc.h"

extern CPU *cpu;
extern void DosGetTime(CPU *cpu);
extern unsigned char DosGetDate(CPU *cpu);

/* Days from 1970 to a date */
static int32_t js_days(int32_t year, uint32_t month, uint32_t day)
{
    year -= month <= 2;
    const int32_t era = year / 400;
    const uint32_t of_era = (uint32_t)(year - era * 400),
                   of_year = (153u * (month + (month > 2 ? -3u : 9u)) + 2u) / 5u + day - 1u;
    return era * 146097 + (int32_t)(of_era * 365u + of_era / 4u - of_era / 100u + of_year) - 719468;
}

/* The clock of DOS. Its functions answer in the registers of the PC. */
static int js_gettimeofday(struct timeval *tv)
{
    const uint16_t ax = CPU_AX, cx = CPU_CX, dx = CPU_DX;
    uint16_t year, date, minute, second;
    do {
        DosGetDate(cpu);
        year = CPU_CX;
        date = CPU_DX;
        DosGetTime(cpu);
        minute = CPU_CX;
        second = CPU_DX;
        DosGetDate(cpu);
    } while (CPU_DX != date);           /* it was midnight just now */
    CPU_AX = ax;
    CPU_CX = cx;
    CPU_DX = dx;
    tv->tv_sec = (time_t)js_days(year, date >> 8, date & 255u) * 86400 + (minute >> 8) * 3600 +
                 (minute & 255u) * 60 + (second >> 8);
    tv->tv_usec = (suseconds_t)(second & 255u) * 10000;
    return 0;
}

/* The seed of Math.random() and of the hash tables */
static int js_getentropy(void *to, size_t len)
{
    uint8_t *p = to;
    uint32_t v = get_uticks() | 1u;
    while (len--) {
        for (unsigned i = 0; i < 8; ++i)
            v = (v >> 1) ^ ((v ^ rosc_hw->randombit) & 1u ? 0xEDB88320u : 0u);
        *p++ = (uint8_t)v;
    }
    return 0;
}
#endif
