/* The same as i386_host.c with the emulator's other CPU, XRIP, and its fast
 * interpreters fast16 and fast32: what the firmware runs the programs on.
 * They are ARM code: the whole test is, under qemu-arm (`make xrip`).
 *
 * XRIP_STATS=1: at the end, where the guest's instructions ran. */
#include <stdlib.h>
#include <string.h>
#define CHECK_RAM_BOARDER_ENABLED 1
#include "../../../../src/xrip386/cpu.c"
#include "dos_guest_ptr.h"

void *g_pc;
unsigned long phys_mem_size = X86RUN_EXT_BASE + X86RUN_EXT;
vga_direct_t vga_direct;
void panic(const char *format, ...) { fprintf(stderr, "panic: %s\n", format); exit(2); }
void *nf_memset(void *p, int v, size_t n) { return memset(p, v, n); }
uint32_t pc_guest_video_copy(uint32_t s, uint32_t d, uint32_t n) { (void)s; (void)d; (void)n; return 0; }
uint32_t pc_guest_video_write(uint32_t s, const uint8_t *data, uint32_t d, uint32_t n) { (void)s; (void)data; (void)d; (void)n; return 0; }
bool rp2350_bios_handler(CPU *c, uint8_t id) { (void)c; (void)id; return false; }
#ifdef XRIP_TRACES              /* as JITMODE 2 of the firmware (tools/fast16_test has the same) */
#include <sys/mman.h>
#include "vga_lend.h"
timer_hw_t stub_timer;
int config_mips_limit_milli;
bool bios_xlat_can_dispatch(CPU *c, uint8_t id) { (void)c; (void)id; return false; }
bool pc_xlat_safe_out(void *o, uint16_t port, bool word) { (void)o; (void)port; (void)word; return false; }
static void *pages(void *at, size_t size)
{
    void *p = mmap(at, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | (at ? MAP_FIXED : 0), -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
void *xlat_test_calloc(size_t size) { return pages(NULL, size); }
void *xlat_test_near(size_t size)
{
    static uint32_t at = 0x00c00000;
    void *const p = pages((void *)at, size);
    at += (uint32_t)(size + 4095u) & ~4095u;
    return p;
}
static __attribute__((constructor)) void xrip_traces_on(void) { xlat_policy = XLAT_POLICY_FASTER; }
void xrip_host_wrote(uint32_t linear, uint32_t bytes)   /* dos_jit_note_write() */
{
    xlat_note_host_write(linear, bytes);
    jit32_note_write(linear, bytes);
}
#endif

#define IOMEM(bits, type) \
    type iomem_read##bits(void *o, uint32_t a) { type v; (void)o; memcpy(&v, X86RUN_RAM + (a & 0xfffff), sizeof(v)); return v; } \
    void iomem_write##bits(void *o, uint32_t a, type v) { (void)o; memcpy(X86RUN_RAM + (a & 0xfffff), &v, sizeof(v)); }
IOMEM(8, uint8_t) IOMEM(16, uint16_t) IOMEM(32, uint32_t)

static void xrip_stats(void)
{
    if (getenv("XRIP_STATS"))
        fprintf(stderr, "guest instructions: %lu, in the fast interpreters %lu (%lu%%)\n", retired, fast16_retired,
                retired ? (unsigned long)(100.0 * fast16_retired / retired) : 0);
#ifdef XRIP_TRACES
    if (getenv("XRIP_STATS"))
        fprintf(stderr, "traces: %u and %u (32 bits); killed %u, %u; evicted %u, %u; from the start %u, %u\n", jit16_stats.traces, jit32_stats.traces,
                jit16_stats.killed, jit32_stats.killed, jit16_stats.evicted, jit32_stats.evicted, jit16_stats.flushes, jit32_stats.flushes);
#endif
}
static __attribute__((constructor)) void xrip_stats_at_end(void) { atexit(xrip_stats); }
