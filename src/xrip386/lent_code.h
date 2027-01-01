/*
 * Code that is copied to the display memory while a part of that is lent to
 * the traces (vga.h: VGA_LENDS; xlat_cache.c copies it): what fast32p calls so
 * often that its way from flash costs more than what it does, as each line of
 * it takes one of the guest's memory from the cache. The functions stay where
 * they are in flash, too, and are the same there.
 *
 * LENT_CODE for the definition. Those of the block call each other as ever.
 * Who calls one from elsewhere takes LENT(function)(...), or gets the one in
 * flash. A call out of the block must not be relative: AWAY(function)(...);
 * for fpu.c the compiler does that (-mlong-calls, CMakeLists.txt). With a
 * relative one left there is no copy (lend_code()). And one inside of it must
 * be relative, a switch as well, or it goes on in flash
 * (tools/lent_code/check.py tells of both).
 */
#ifndef LENT_CODE_H
#define LENT_CODE_H
#include <stdint.h>
#include "../vga.h"
#if FAST32
extern uint32_t lent_code;              /* how far from the functions in flash the copy is, or 0 */
void fast32p_lent(uint32_t by);         /* sets it, while fast32p is in the arena */
#endif
#if VGA_LENDS && (!defined(XLAT_HOST_TEST) || defined(LENT_CODE_TEST))
#define LENDS_CODE 1
extern uint8_t __start_lent_text[], __stop_lent_text[];         /* (memmap.ld.in) */
#define LENT_CODE __attribute__((noinline, noclone, used, section("lent_text")))
/* In a file all of which is lent (fpu.c): this one stays in flash. No LENT() for it. */
#define NOT_LENT __attribute__((noinline, noclone, section(".xrip_cold.not_lent")))
#define LENT(function) ((__typeof__(&(function)))((uintptr_t)(function) + lent_code))
#define AWAY(function) \
    ({ __typeof__(&(function)) away_ = (function); __asm__("" : "+r"(away_)); away_; })
#else
#define LENDS_CODE 0
#define NOT_LENT __attribute__((noinline))
#define LENT_CODE __attribute__((noinline))
#define LENT(function) (function)
#define AWAY(function) (function)
#endif
#endif
