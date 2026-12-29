/* Host test: src/vga.c with a part of its memory lent (vga_lend()) and with
 * the short ways of vga_direct, and without both: the same random accesses
 * read the same and leave the same. What is lent is overwritten meanwhile.
 * Each fourth program has another adapter, with less memory.
 *   cc -O1 -w -DFAST32=1 -DFAST16_JIT=1 -DNO_PAGING -Itools/fast16_test/stub -Isrc -Idrivers/psram \
 *      tools/vga_lend_test.c src/video_profile.c -o vga-lend-test && ./vga-lend-test [programs] */
#define __scratch_x(x)
#define __not_in_flash(x)
#define __not_in_flash_func(x) x
#define __time_critical_func(x) x
#include "../src/vga.c"

uint32_t get_uticks() { return 0; }
void *dos_api_memcpy(void *d, const void *s, size_t n) { return memcpy(d, s, n); }
void *dos_api_memcpy_block(void *d, const void *s, size_t n) { return memcpy(d, s, n); }
void *nf_memset(void *p, int v, size_t n) { return memset(p, v, n); }
void frank_text_cell_written(uint32_t cell) { (void)cell; }
PCIDevice *pci_register_device(PCIBus *b, const char *n, int d, uint16_t v, uint16_t i, uint8_t r, uint16_t c) { return NULL; }
void pci_register_bar(PCIDevice *d, unsigned n, uint32_t size, int type, void *o, PCIBarSetFunc *f) { }
size_t psram_usable_size(void) { return 8u << 20; }

static uint32_t seed;
static uint32_t rnd(void) { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; }
static uint8_t memory[2][0x40010] __attribute__((aligned(4))), copy[VGA_LENT_BYTES + 16];
static uint32_t reads[2];
static unsigned lent_times, lent_more, small_times, far_accesses, direct_reads;

static void run(unsigned lending, uint32_t from)
{
    static const uint8_t small[] = { VIDEO_ADAPTER_MCGA, VIDEO_ADAPTER_EGA128, VIDEO_ADAPTER_VGA128, VIDEO_ADAPTER_MCGA, VIDEO_ADAPTER_HERCULES, VIDEO_ADAPTER_TGA };
    video_profile_set(from & 3u ? VIDEO_ADAPTER_VGA512 : small[from / 4u % sizeof(small)]);
    const uint32_t size = video_profile_vram_size();
    VGAState *const s = vga_init((char *)memory[lending], (int)size, NULL, 0, 0);
    uint32_t other = from * 7u + 1u, hash = 0;
    uint32_t lent = 0;                  /* so many bytes */
    seed = from * 2654435761u + 1u;
    for (unsigned n = 0; n < 60000; ++n) {
        if (!lending) vga_direct = (vga_direct_t){ 0 };     /* (each time: the registers make it anew) */
        if (lending) {
            other = other * 1103515245u + 12345u;
            if (!(other >> 16 & 63u)) {
                if (lent) {
                    for (uint32_t k = 0x40000u - lent; k < 0x40000u; ++k)
                        if (memory[1][k] != 0x5A) { printf("seed %u: %x written while it was lent\n", from, k); exit(1); }
                    far_accesses += vga_lent_accesses;
                    vga_take_back();
                    lent = 0;
                } else if (vga_lend(copy, &lent)) {
                    memset(memory[1] + 0x40000u - lent, 0x5A, lent);
                    lent_times++;
                    small_times += size != 0x40000u;
                    lent_more += lent > 0x40000u - VGA_LENT_FROM;
                }
            }
        }
        static const uint32_t edge[] = { 0, 0xC400, 0xC000, 0xFFFF, 0x3FFF, 0x4000, 0x18000, 0x1000 };
        const uint32_t r = rnd(), v = rnd();
        uint32_t a = r & 1 ? edge[(r >> 4) & 7u] + (r >> 8 & 15u) - 8u : r >> 8;
        a &= 0x1ffff;
        switch (rnd() % 18u) {
        case 16: {                  /* as f16_string(): STOS, MOVS from RAM */
            uint8_t b[300];
            const uint32_t length = v % sizeof(b) + 1u, pattern = rnd();
            const bool fill = r >> 7 & 1u;
            a &= 0xffff;
            if (length > 0x10000u - a) break;
            for (unsigned k = 0; k < sizeof(b); ++k) b[k] = fill ? (uint8_t)(pattern >> 8 * (k & 3u)) : (uint8_t)(v + k * 7u);
            for (uint32_t k = lending ? vga_planes_run(a, fill ? NULL : b, pattern, length) : 0; k < length; ++k) vga_mem_write(s, a + k, b[k]);
            break;
        }
        case 17: {                  /* and MOVSB */
            const uint32_t length = v % 300u + 1u, to = r & 0x20u ? a + (rnd() & 7u) : rnd() & 0xffffu;
            if (a + length > 0x10000u || to + length > 0x10000u) break;
            for (uint32_t k = lending ? vga_planes_move(to, a, length) : 0; k < length; ++k) vga_mem_write(s, to + k, vga_mem_read(s, a + k));
            break;
        }
        case 0: case 1: vga_mem_write(s, a, (uint8_t)v); break;
        case 2: vga_mem_write16(s, a, (uint16_t)v); break;
        case 3: case 4: vga_mem_write32(s, a, v); break;
        case 5: case 6: case 7:     /* as fast32 (f32j_vread8), too */
            if (a < 0x10000u && vga_direct.linear) hash = hash * 31u + *(uint8_t *)(vga_direct.linear + 0xA0000u + a);
            else if (a < VGA_LENT_FROM / 4u && vga_direct.reads) {
                *vga_direct.latch = *(uint32_t *)(vga_direct.reads + ((0xA0000u + a) << 2));
                hash = hash * 31u + (uint8_t)(*vga_direct.latch >> vga_direct.read_shift);
                direct_reads++;
            } else hash = hash * 31u + vga_mem_read(s, a);
            break;
        case 8: { uint8_t b[300]; for (unsigned k = 0; k < sizeof(b); ++k) b[k] = (uint8_t)(v + k * 7u); vga_mem_write_string(s, a, b, (int)(v % sizeof(b))); break; }
        case 9: case 10:            /* as fast32 */
            a &= 0xffff;
            if (vga_direct.base && (a << vga_direct.shift) < (vga_direct.shift ? VGA_LENT_FROM : size))
                vga_direct.base[a << vga_direct.shift] = (uint8_t)v;
            else vga_mem_write(s, a, (uint8_t)v);
            break;
        case 11: { uint8_t *p = vga_chain4_write_span(s, a, v & 63u); if (p) memset(p, (int)(v >> 8), v & 63u); break; }
        case 12: case 13: {
            static const uint8_t mode[] = { 0x0E, 0x06, 0x02, 0x0E };
            const unsigned k = r >> 4 & 7u;
            if (k < 3) { vga_ioport_write(s, 0x3c4, 2); vga_ioport_write(s, 0x3c5, v & 1 ? 1u << (v >> 1 & 3u) : v >> 3 & 1 ? 15 : v >> 4 & 15u); }
            else if (k == 3) { vga_ioport_write(s, 0x3c4, 4); vga_ioport_write(s, 0x3c5, mode[v & 3u]); }
            else if (k == 5) { vbe_write(s, 0, VBE_DISPI_INDEX_BANK); vbe_write(s, 1, v & 1 ? 3 : v >> 1 & 3u); }
            else if (k == 4) { vga_ioport_write(s, 0x3ce, 6); vga_ioport_write(s, 0x3cf, v & 7u ? 5 : v >> 4 & 15u); }
            else { vga_ioport_write(s, 0x3ce, v % 9u); vga_ioport_write(s, 0x3cf, v % 9u == 6u ? 5 : v % 9u == 8u && v & 0x60u ? 0xFF : v & 16u ? 0 : v >> 8 & 0xffu); }
            break;
        }
        case 14:                    /* no lending while such a mode is on; a clear may come before it is noticed */
            if (r >> 4 & 63u) break;
            vbe_write(s, 0, VBE_DISPI_INDEX_XRES); vbe_write(s, 1, v & 1 ? 800 : 640);
            vbe_write(s, 0, VBE_DISPI_INDEX_YRES); vbe_write(s, 1, v & 1 ? 600 : 400);
            vbe_write(s, 0, VBE_DISPI_INDEX_BPP); vbe_write(s, 1, v & 1 ? 4 : 8);
            vbe_write(s, 0, VBE_DISPI_INDEX_ENABLE); vbe_write(s, 1, v & 2 ? 0 : VBE_DISPI_ENABLED);
            vbe_write(s, 0, VBE_DISPI_INDEX_BANK); vbe_write(s, 1, v >> 4 & 3u);
            break;
        default:
            if (r >> 4 & 15u) break;
            vbe_write(s, 0, VBE_DISPI_INDEX_ENABLE); vbe_write(s, 1, 0);
            break;
        }
    }
    if (lent) vga_take_back();
    reads[lending] = hash * 31u + s->latch;
    free(s);
}

int main(int argc, char **argv)
{
    const unsigned programs = argc > 1 ? (unsigned)atoi(argv[1]) : 300u;
    for (unsigned k = 1; k <= programs; ++k) {
        memcpy(memory[1], memory[0], sizeof(memory[0]));   /* (a smaller adapter left other bytes behind its memory) */
        run(0, k);
        run(1, k);
        if (reads[0] != reads[1]) { printf("seed %u: other reads\n", k); return 1; }
        for (unsigned a = 0; a < video_profile_vram_size(); ++a)
            if (memory[0][a] != memory[1][a]) { printf("seed %u: [%05x] %02x, lent %02x\n", k, a, memory[0][a], memory[1][a]); return 1; }
    }
    printf("%u programs, the same; lent %u times (%u in mode 13h, %u with less memory), %u accesses to what was lent, %u reads of planes by one load\n", programs, lent_times, lent_more, small_times, far_accesses, direct_reads);
    return 0;
}
