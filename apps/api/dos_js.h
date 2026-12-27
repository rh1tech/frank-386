#ifndef MURM386_DOS_JS_H
#define MURM386_DOS_JS_H
/* Native DOS API extension: JavaScript. The firmware has the engine QuickJS
 * (src/quickjs, MIT License) in its flash, for any program to use: ES2023 with
 * modules, regular expressions, promises, BigInt.
 *
 * The program calls the functions of QuickJS by their names, as if it had been
 * linked with them; quickjs.h, which is included here, is their documentation.
 * Stubs (dos-api-js.S, one file more to compile) lead to the firmware:
 *
 *   if (!dos_js_start())  ...                 the firmware has no such API
 *   JSRuntime *rt = JS_NewRuntime2(&memory, NULL);
 *   JS_SetMaxStackSize(rt, 48 * 1024);
 *   JSContext *ctx = JS_NewContext(rt);
 *   JSValue v = JS_Eval(ctx, text, strlen(text), "main.js", JS_EVAL_TYPE_GLOBAL);
 *
 * What the engine has only here:
 *  - there is no JS_NewRuntime(): the memory is the program's, it gives its own
 *    functions for it. A context takes about 130 KB, and the engine asks for
 *    a great many small blocks: malloc() alone is slow for that.
 *  - text for JS_Eval() has to end with a 0 that len does not count.
 *  - it needs stack: 200 to 700 bytes for each JavaScript function called by
 *    another, and the compiler takes it as well. The program asks for so much
 *    by __native_ez_process_requirements; JS_SetMaxStackSize() makes an
 *    exception of what would be too much.
 *  - the clock is that of DOS, taken for UTC.
 *  - compiled code is not tied to a context: JS_IsCodeShareable().
 * Core 0, thread context only. */
#include <stdint.h>
#include <stddef.h>
#include "dos_api_version.h"
#include "../../src/quickjs/quickjs.h"

#define DOS_JS_API_VERSION 28u          /* the first DOS_API_VERSION with it */

enum {
#define JS_FN(name) DOS_JS_##name,
#include "dos_js_list.h"
#undef JS_FN
    DOS_JS_FUNCTIONS                    /* how many this header knows */
};

typedef struct dos_js_api {
    uint32_t version, count;
    const char *engine;                 /* "QuickJS-ng 0.18.0" */
    const void *const *function;        /* count of them, in the order of dos_js_list.h */
} dos_js_api;

#ifndef DOS_OS_API_SYS_TABLE_BASE
#define DOS_OS_API_SYS_TABLE_BASE ((void *)(0x10100000ul))
#endif

/* Slot 127. NULL if the firmware is older than API v28 (the table ends there)
 * or has been built without the engine. */
static inline const dos_js_api *dos_js(void)
{
#ifdef DOS_JS_HOST_API                  /* tests without the firmware */
    extern const dos_js_api *DOS_JS_HOST_API(void);
    return DOS_JS_HOST_API();
#else
    const unsigned long *table = (const unsigned long *)DOS_OS_API_SYS_TABLE_BASE;
    typedef const dos_js_api *(*get_fn)(void);
    if (!table[126])                    /* the end of an older table */
        return NULL;
    get_fn get = (get_fn)(uintptr_t)table[127];
    return get ? get() : NULL;
#endif
}

extern const void *const *dos_js_function;      /* for the stubs */

/* What has been added to the list later: ask before the first use whether this
 * firmware has it. dos_js_has(JS_IsCodeShareable) */
#define dos_js_has(name) (dos_js() && dos_js()->count > (uint32_t)DOS_JS_##name)

/* Before the first call. False: there is no engine. */
static inline int dos_js_start(void)
{
    const dos_js_api *js = dos_js();
    if (!js || js->count < (uint32_t)DOS_JS_JS_IsCodeShareable)
        return 0;
#ifndef DOS_JS_HOST_API
    dos_js_function = js->function;
#endif
    return 1;
}
#endif
