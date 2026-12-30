/* The commands JITMODE and JITMEM of the native shell: which interpreter or
 * translator runs the guest, who ran it since (FAST16_STATS builds), and the
 * memory for it. docs/JIT-commands.md */
#include "jit_shell.h"

#if !XLAT
int jitmode_command(const struct jit_shell *shell, const char *args)
{
    (void)args;
    shell->print(shell->context, "This firmware has no JIT.\n");
    return 2;
}
int jitmem_command(const struct jit_shell *shell, const char *args) { return jitmode_command(shell, args); }
#else

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "board_config.h"
#include "fdos/psram_alloc.h"
#include "fdos/psram_layout.h"
#include "fdos/xlat/xlat.h"
#include "hardware/clocks.h"
#include "hardware/structs/qmi.h"
#include "mem_cost.h"
#include "psram_init.h"
#if FAST16_STATS && defined(USB_HID_ENABLED)
#include "usbhost_guard.h"
#endif

static void __attribute__((format(printf, 2, 3))) say(const struct jit_shell *shell, const char *format, ...)
{
    char text[160];
    va_list list;
    va_start(list, format);
    vsnprintf(text, sizeof(text), format, list);
    va_end(list);
    shell->print(shell->context, text);
}

static const char *skip(const char *p)
{
    while (*p == ' ' || *p == '\t') ++p;
    return p;
}

/* A decimal number that ends the arguments or has a space behind it */
static bool number(const char **p, uint32_t *value)
{
    const char *at = *p;
    uint32_t v = 0;
    for (; *at >= '0' && *at <= '9'; ++at) {
        v = v * 10u + (uint32_t)(*at - '0');
        if (v > 65535u) return false;
    }
    if (at == *p || (*at && *at != ' ' && *at != '\t')) return false;
    *value = v;
    *p = skip(at);
    return true;
}

/* ---- JITMODE ---- */

static const char *const mode_text[XLAT_POLICIES] = {
#if FAST16_JIT
    "0: the older translator", "1: interpreter only", "2: interpreter with traces"
#else
    "0: always the translator", "1: interpreter only", "2: the translator where it is faster"
#endif
};

static unsigned cpu_mhz(void) { return (unsigned)((clock_get_hz(clk_sys) + 500000u) / 1000000u); }

/* The clocks as they are: the settings are a limit (qspi_tune()). */
static void say_clocks(const struct jit_shell *shell, const char *before)
{
    const unsigned mhz = cpu_mhz();
    const uint32_t flash = qmi_hw->m[0].timing & QMI_M0_TIMING_CLKDIV_BITS;
    const uint32_t psram = qmi_hw->m[1].timing & QMI_M1_TIMING_CLKDIV_BITS;
    say(shell, "%sCPU %u MHz, PSRAM %u, flash %u\n", before, mhz,
        psram_detected_size() ? mhz / (unsigned)(psram ? psram : 256u) : 0u, mhz / (unsigned)(flash ? flash : 256u));
#if FAST16_STATS
    say(shell, "flash reads with%s a command each, delay %u of 0-7; of 8704 words wrong at the start:",
        qmi_hw->m[0].rfmt & QMI_M0_RFMT_PREFIX_LEN_BITS ? "" : "out",
        (unsigned)((qmi_hw->m[0].timing & QMI_M0_TIMING_RXDELAY_BITS) >> QMI_M0_TIMING_RXDELAY_LSB));
    for (unsigned k = 0; k < 8u; ++k) say(shell, " %u", (unsigned)qspi_flash_wrong[k]);
    say(shell, "\n");
#ifdef USB_HID_ENABLED
    if (usbhost_guard_seen[0] || usbhost_guard_seen[1] || usbhost_guard_seen[2])
        say(shell, "USB, would have stopped us: wake signals %lu, wrong toggles %lu, quick connects %lu\n",
            (unsigned long)usbhost_guard_seen[0], (unsigned long)usbhost_guard_seen[1], (unsigned long)usbhost_guard_seen[2]);
    if (usbhost_guard_seen[3])
        say(shell, "USB devices that were silent and are heard again: %lu\n", (unsigned long)usbhost_guard_seen[3]);
#endif
#endif
}

#if FAST16_STATS
/* In the order of test[] and cpu_test[] in src/mem_cost.c */
static const char *const cost_text[] = {
    "read, cached", "read, random", "read, random, wait", "read, in a row", "read, in a row, wait",
    "write, random", "write, random, wait", "write, in a row", "write, backwards", "write 8 bytes, random",
    "past: read, random", "past: write, random", "past: write, random, wait", "past: write, in a row",
    "past: write, backwards", "past: write bytes", "drop a line", "drop, past: random, wait",
    "drop, past: in a row", "flash, random", "flash, in a row", "CS off: read, random", "CS off: in a row, wait",
    "past: in a row, wait 24", "past: in a row, wait",
    "past: WRONG words (0 = ok)",
    "16-bit instruction", "32-bit instruction", "32-bit, not aligned",
    "SRAM read, 32-bit ins.", "SRAM read, both 16-bit", "SRAM write, 32-bit ins.",
    "cached read, 32-bit ins.", "cached read, used", "cached write, 32-bit ins.",
    "jump, 32-bit", "jump, not aligned", "jump not taken", "table jump", "flags out and in",
    "interrupts, % of the time", "read after 2 others"
};
#define COST_BYTES 0x10000u
#define COST_OWNER 0xfffau      /* no DOS segment, as the others of the JIT and the traces of audio */

static int say_costs(const struct jit_shell *shell)
{
    fdos_psram_span *const span = psram_detected_size() ? fdos_native_span_reserve(COST_OWNER, COST_BYTES) : NULL;
    if (!span) {
        say(shell, "JITMODE /M needs 64 KB of free PSRAM\n");
        return 1;
    }
    say_clocks(shell, "");
    say(shell, "clocks of an access to PSRAM; past: past the cache; wait: 96 clocks between\n");
    for (unsigned k = 0; k < sizeof(cost_text) / sizeof(cost_text[0]); ++k) {
        uint32_t tenths = 0;
        if (!mem_cost(k, (uint8_t *)(uintptr_t)(PSRAM_BASE_ADDR + FDOS_XMS_EMB_BASE_PHYS + span->base), &tenths)) break;
        say(shell, "%2u %-26s%5lu.%lu%s", k, cost_text[k], (unsigned long)(tenths / 10u),
            (unsigned long)(tenths % 10u), k & 1u ? "\n" : "   ");
    }
    fdos_native_span_set_size(span, 0);
    return 0;
}

static uint32_t counted_of(unsigned idx, unsigned *code)
{
    uint32_t value = 0;
    return fast16_stats_number(idx, &value, code) ? value : 0;
}
static uint32_t counted(unsigned idx)
{
    unsigned code;
    return counted_of(idx, &code);
}
#define S1(ms) (unsigned long)((ms) / 1000u), (unsigned long)((ms) / 100u % 10u)    /* for %lu.%lu s */

/* Time, share, instructions, clocks of each: 38 characters */
static void cell(char to[48], const char *name, uint32_t ms, uint32_t kinsn, uint32_t all)
{
    const uint32_t share = all ? (uint32_t)((uint64_t)ms * 1000u / all) : 0;
    int n = snprintf(to, 48, "%-8s%4lu.%lu s%3lu.%lu%%", name, S1(ms), (unsigned long)(share / 10u), (unsigned long)(share % 10u));
    if (kinsn && ms)
        snprintf(to + n, 48u - (unsigned)n, "%5lu.%luM%5luclk", S1(kinsn), (unsigned long)((uint64_t)ms * cpu_mhz() / kinsn));
}

/* All of it has to fit below what the program wrote last. */
static void say_stats(const struct jit_shell *shell)
{
    const uint32_t all = counted(0), fast = counted(1), jit = counted(3), xrip = counted(5), record = counted(13), fast32 = counted(51);
    const uint32_t sum = fast + fast32 + jit + xrip + record;
    const struct { const char *name; uint32_t ms, kinsn; bool shown; } left[] = {
        { "fast16", fast, counted(2), true },
        { "fast32", fast32, counted(52), fast32 != 0 },            /* protected mode */
        { "JIT", jit, counted(4), jit != 0 },
        { "XRIP", xrip, counted(6), true },
        { "traces", record, 0, FAST16_JIT },                    /* making them */
        { "the rest", all > sum ? all - sum : 0, 0, true },
    }, right[] = {                                              /* parts of the ones on the left */
        { "own stk", counted(64), counted(65), true },                /* fast32, the stack segment is not flat */
        { "16-bit P", counted(66), counted(67), true },               /* XRIP, protected mode */
        { "I/O", counted(68), 0, true },
        { "DOS+BIOS", counted(70), 0, true },
        { "OPL", counted(72), 0, true },
        { "devices", counted(77), 0, true },
    };
    char name[13];
    for (unsigned k = 0; k < 3u; ++k) {
        const uint32_t four = counted(74u + k);
        memcpy(name + 4u * k, &four, 4);
    }
    name[12] = 0;
    say(shell, "%s%s: %lu.%lu s, %lu IRQs\n", name[0] ? "the last program, " : "since the start", name,
        S1(all), (unsigned long)counted(10));
    unsigned l = 0;
    for (unsigned r = 0; r < 6u; ++r) {
        char a[48] = "", b[48];
        while (l < 6u && !left[l].shown) ++l;
        if (l < 6u) {
            cell(a, left[l].name, left[l].ms, left[l].kinsn, all);
            ++l;
        }
        cell(b, right[r].name, right[r].ms, right[r].kinsn, all);
        say(shell, r == 5u ? "%-38s| %s poll %lu ms\n" : "%-38s| %s\n", a, b, (unsigned long)counted(79));
    }
    say(shell, "ports %lu, services %lu; INT", (unsigned long)counted(69), (unsigned long)counted(78));   /* ms/calls */
    for (unsigned k = 0; k < 3u; ++k) {
        unsigned vector;
        const uint32_t ms = counted_of(80u + k, &vector);
        if (!ms) break;
        say(shell, " %02X %lu/%lu", vector, (unsigned long)ms, (unsigned long)counted(88u + k));
    }
    say(shell, "\n");
    if (counted(105)) {                     /* the functions of INT 21h; what of it is the card */
        say(shell, "INT 21 AH");
        for (unsigned k = 0; k < 4u; ++k) {
            unsigned function;
            const uint32_t ms = counted_of(105u + k, &function);
            if (!ms) break;
            say(shell, " %02X %lu/%lu", function, (unsigned long)ms, (unsigned long)counted(109u + k));
        }
        say(shell, "\n");
    }
    if (counted(102))
        say(shell, "SD card: %lu sectors read by %lu commands in %lu ms\n", (unsigned long)counted(102), (unsigned long)counted(103),
            (unsigned long)counted(104));
    if (counted(99))                       /* clocks that somebody waited, and accesses */
        say(shell, "fast32: PSRAM+flash %lu.%lu s, SRAM %lu.%lu+%lu.%lu s; %lu M, %lu+%lu M\n", S1(counted(96)), S1(counted(97)),
            S1(counted(98)), (unsigned long)counted(99), (unsigned long)counted(100), (unsigned long)counted(101));
    if (counted(55))
        say(shell, counted(113) ? "PSRAM and flash: %lu M accesses, %lu M not in the cache; page traps %lu\n" :
                                  "PSRAM and flash: %lu M accesses, %lu M not in the cache; no page traps\n",
            (unsigned long)(counted(55) / 1000u), (unsigned long)(counted(56) / 1000u), (unsigned long)counted(114));
#if FAST16_JIT
    say(shell, "traces: %lu made, %lu now, %lu made room, %lu overwritten; VRAM %lu s, %lu times\n", (unsigned long)counted(14),
        (unsigned long)counted(15), (unsigned long)counted(48), (unsigned long)counted(49), (unsigned long)(counted(53) / 1000u),
        (unsigned long)counted(54));
    if (counted(73))
        say(shell, "helpers of fast32 copied to VRAM: %lu times\n", (unsigned long)counted(73));
#endif
    if (counted(59)) {                     /* memory that is mostly written: Quake's screen */
        say(shell, "past the cache: %lu KB, %lu s; chosen %lu, spoilt %lu, ends moved %lu, touched %lu;", (unsigned long)counted(57) * 4ul,
            (unsigned long)(counted(58) / 1000u), (unsigned long)counted(59), (unsigned long)counted(61),
            (unsigned long)counted(131), (unsigned long)(counted(60) >> 16));
        for (unsigned k = 62; k < 64u; ++k)
            if (counted(k))
                say(shell, " %lX000-%lXFFF", (unsigned long)(counted(k) >> 16), (unsigned long)((counted(k) & 0xFFFFu) - 1u));
        say(shell, "\n");
        for (unsigned k = 115; k < 131u && counted(k + 2u); k += 4u)     /* the last touches: when, what, by whom, from where */
            say(shell, "%s %lu.%lu s %lX %lX/%lX%s", k & 4u ? ";" : "touched:", (unsigned long)(counted(k) / 1000u), (unsigned long)(counted(k) / 100u % 10u),
                (unsigned long)counted(k + 1u), (unsigned long)counted(k + 2u), (unsigned long)counted(k + 3u),
                k & 4u || k + 4u >= 131u || !counted(k + 6u) ? "\n" : "");
    }
    if (counted(8))
        say(shell, "compiling %lu ms, %lu regions now, %lu dropped; JIT entries %lu, misses %lu\n", (unsigned long)counted(7),
            (unsigned long)counted(11), (unsigned long)counted(12), (unsigned long)counted(8), (unsigned long)counted(9));
    say(shell, "XRIP:");                /* the opcodes that are left to it */
    for (unsigned k = 0; k < 14u; ++k) {
        unsigned opcode;
        const uint32_t times = counted_of(16u + k, &opcode);
        if (!times) break;
        say(shell, "%s%02X %lu", k == 7u ? "\n      " : " ", opcode, (unsigned long)times);
    }
    say(shell, "\n");
}
#endif

int jitmode_command(const struct jit_shell *shell, const char *args)
{
    args = skip(args);
#if FAST16_STATS
    if ((args[0] == '/' || args[0] == '-') && (args[1] | 0x20) == 'm' && !*skip(args + 2))
        return say_costs(shell);
#endif
    const bool set = *args != 0;
    if (set) {
        uint32_t mode;
        if (!number(&args, &mode) || *args || mode >= XLAT_POLICIES) {
            say(shell, "JITMODE [0|1|2|/M]: JITMODE /? explains them\n");
            return 1;
        }
        xlat_set_policy((uint8_t)mode);
    }
    xlat_arena_info_t info;
    xlat_get_arenas(&info);
    say(shell, "mode %s%s; ", mode_text[xlat_policy],
        !info.arena && xlat_policy != XLAT_POLICY_NEVER ? "; off now (JITMEM 0): interpreter only" : "");
    say_clocks(shell, "");
#if FAST16_STATS
    if (set) {
        fast16_stats_reset(true);
        say(shell, "counters start now\n");
    } else {
        say_stats(shell);
    }
#else
    if (!set) say(shell, "no counters: the firmware is built without them (cmake -DFAST16_STATS=ON)\n");
#endif
    return 0;
}

/* ---- JITMEM ---- */

static void say_memory(const struct jit_shell *shell)
{
    xlat_arena_info_t info;
    xlat_get_arenas(&info);
    if (!info.arena)
        say(shell, "JIT is off (JITMEM 0): interpreter only, in any JITMODE\n");
    else if (FAST16_JIT && xlat_policy == XLAT_POLICY_NEVER)
        say(shell, "JITMODE 1: interpreter only, needs no JIT memory\n");
    else if (FAST16_JIT && xlat_policy == XLAT_POLICY_FASTER)
        say(shell, "JITMODE 2: traces, a fixed size (JITMEM sizes are for JITMODE 0)\n");
    else
        say(shell, "JIT memory, KiB: arena %lu, PM32 %lu\nallocated now:   arena %lu, PM32 %lu\n",
            (unsigned long)(info.arena >> 10), (unsigned long)(info.pm32 >> 10),
            (unsigned long)(info.arena_now >> 10), (unsigned long)(info.pm32_now >> 10));
    say(shell, "allocated now, KiB: %lu, taken from XMS: %lu\n", (unsigned long)(xlat_block_size(true) >> 10),
        (unsigned long)(xlat_block_size(false) >> 10));
    say(shell, "largest free block of the native PSRAM pool: %lu\n", (unsigned long)(fdos_native_span_largest() >> 10));
    if (info.pending)
        say(shell, "release deferred to the end of the current native call\n");
}

int jitmem_command(const struct jit_shell *shell, const char *args)
{
    xlat_arena_info_t info;
    uint32_t arena, pm32;
    xlat_get_arenas(&info);
    args = skip(args);
    const size_t word = strcspn(args, " \t");
    if (*args) {
        const bool last = !*skip(args + word);
        if (last && word == 3u && !strncasecmp(args, "OFF", 3)) {
            arena = 0;
            pm32 = info.pm32 >> 10;
        } else if (last && word == 7u && !strncasecmp(args, "DEFAULT", 7)) {
            xlat_default_arenas(&arena, &pm32);
            arena >>= 10;
            pm32 >>= 10;
        } else {
            pm32 = info.pm32 >> 10;             /* one number: the cap of PM32 stays */
            if (!number(&args, &arena) || (*args && !number(&args, &pm32)) || *args) {
                say(shell, "JITMEM [arena [pm32]] | OFF | DEFAULT: JITMEM /? explains them\n");
                return 1;
            }
        }
        if (!xlat_set_arenas(arena << 10, pm32 << 10)) {
            say(shell, "Out of range: arena 0 or 64..8192, pm32 0..1024 (KiB)\n");
            return 1;
        }
    }
    say_memory(shell);
    return 0;
}
#endif
