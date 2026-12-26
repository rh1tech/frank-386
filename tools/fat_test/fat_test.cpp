/* The FAT code of the firmware (src/fdos/fattab.cpp) on the host: walk_chain()
 * must arrive where next_cluster() does, one cluster at a time, on random
 * FAT16 and FAT32 with sound chains and spoilt ones. Built with the flags of
 * the firmware, run by main.c under qemu-user: see run.sh. */
#include <pico.h>
#include <pico/time.h>
#include <hardware/pio.h>
#include <ctype.h>
#define new fdos_new
#ifndef _Static_assert
#define _Static_assert static_assert
#define FDOS_UNDEF_STATIC_ASSERT 1
#endif
extern "C" {
#include "286/cpu.h"
#include "bios/bios.h"
#include "fdos.h"
#include "i8254.h"

#include "hdr/kconfig.h"
#include "hdr/portab.h"

#include "hdr/ddate.h"
#include "hdr/dtime.h"
#include "hdr/error.h"
#include "hdr/clock.h"
#include "hdr/device.h"
#include "hdr/sft.h"
#include "hdr/kbd.h"
#include "hdr/fcb.h"
#include "hdr/fat.h"
#include "hdr/pcb.h"
#include "hdr/dirmatch.h"
#include "hdr/fnode.h"
#include "hdr/mcb.h"
#include "hdr/lol.h"
#include "hdr/dcb.h"
#include "hdr/cds.h"
#include "hdr/tail.h"
#include "hdr/process.h"
#include "hdr/version.h"
#include "proto.h"
#include "globals.h"
#include "hdr/debug.h"
#include "hdr/buffer.h"
#include "hdr/file.h"
#include "config.h"
#include "hdr/network.h"
#include "init-mod.h"
#include "dyndata.h"
}
#ifdef FDOS_UNDEF_STATIC_ASSERT
#undef _Static_assert
#undef FDOS_UNDEF_STATIC_ASSERT
#endif
#undef new
#ifdef load
#undef load
#endif

extern "C" {
unsigned random_below(unsigned n);
extern unsigned lookups, messages, fat_entries[];
int fat_test(unsigned programs);
}
#include "guest_ref.hpp"
using namespace fdos_guest;

#define SECTORS 40u
#define BUFFERS 3u
#define DPB MK_FP(0x1000, 0)
#define BUFFER(k) MK_FP((uint16_t)(0x2000u + (k) * 0x40u), 0)
unsigned fat_entries[SECTORS * 256];
static bool fat32;
static ULONG start, active;
static unsigned turn;

/* DOS's buffers: a few, and any call can reuse one */
extern "C" dos_far_ptr getblk(ULONG blkno, COUNT dsk, BOOL overwrite)
{
    (void)dsk; (void)overwrite;
    ++lookups;
    const dos_far_ptr p = BUFFER(turn++ % BUFFERS);
    const buffer_ref b(p);
    const ULONG sector = blkno - start - active;
    b.fill_data(0, 0xA5, 512);
    if (sector >= SECTORS) return MK_FP(0, 0);          /* as an error of the disk */
    for (unsigned k = 0; k < (fat32 ? 128u : 256u); ++k)
        if (fat32) b.data32(k * 4u, fat_entries[sector * 128u + k]);
        else b.data16(k * 2u, (UWORD)fat_entries[sector * 256u + k]);
    return p;
}

static void describe(unsigned max)
{
    struct dpb *const d = (struct dpb *)(X86_RAM_BASE + ((uint32_t)FP_SEG(DPB) << 4));
    __builtin_memset(d, 0, sizeof(*d));
    d->dpb_secsize = 512;
    d->dpb_fats = 2;
    d->dpb_fatstrt = (UWORD)start;
    active = 0;
    if (fat32) {
        d->dpb_xsize = max;
        d->dpb_xfatsize = SECTORS;
        if (random_below(2)) {
            d->dpb_xflags = FAT_NO_MIRRORING | 1;
            active = SECTORS;
        }
    } else {
        d->dpb_size = (UWORD)max;
        d->dpb_fatsize = SECTORS;
    }
}

struct place { CLUSTER cluster, offset; int result; };
/* map_cluster()'s loop for reads */
static place seek(CLUSTER first, CLUSTER relcluster, bool walk)
{
    place p = {first, 0, SUCCESS};
    if (walk && relcluster - p.offset > 1) {
        CLUSTER done;
        p.cluster = walk_chain(DPB, p.cluster, relcluster - p.offset - 1, &done);
        p.offset += done;
    }
    while (p.offset != relcluster) {
        const CLUSTER c = next_cluster(DPB, p.cluster);
        if (c <= 1 || c == LONG_LAST_CLUSTER) { p.result = DE_SEEK; break; }
        p.cluster = c;
        p.offset++;
    }
    return p;
}

int fat_test(unsigned programs)
{
    for (unsigned n = 0; n < programs; ++n) {
        fat32 = random_below(2);
        const unsigned count = SECTORS * (fat32 ? 128u : 256u);
        const unsigned max = fat32 ? 100u + random_below(count - 100u) : 4086u + random_below(count - 4086u);
        const bool spoilt = !random_below(3);
        start = 1 + random_below(100);
        describe(max);
        const ULONG high = fat32 ? (ULONG)random_below(16) << 28 : 0;      /* not part of the number */
        for (unsigned k = 0; k < count; ++k) fat_entries[k] = random_below(2) ? 0 : 2 + random_below(max - 1);
        unsigned c = 2 + random_below(max - 1), first = c, length = 0;
        const unsigned wanted = 1 + random_below(3000);
        static uint8_t used[SECTORS * 256];
        for (unsigned k = 0; k < sizeof(used); ++k) used[k] = 0;
        for (; length < wanted; ++length) {
            used[c] = 1;
            unsigned next = random_below(20) ? c + 1 : 2 + random_below(max - 1);
            if (next > max || used[next]) {
                unsigned tries = 50;
                do next = 2 + random_below(max - 1); while (used[next] && --tries);
                if (!tries) break;
            }
            fat_entries[c] = next | high;
            c = next;
        }
        fat_entries[c] = fat32 ? 0x0FFFFFF8u + random_below(8) : 0xFFF8u + random_below(8);
        if (spoilt) {
            unsigned at = first;
            for (unsigned k = random_below(length + 1); k--;) at = fat_entries[at] & (fat32 ? 0x0FFFFFFFu : 0xFFFFu);
            const unsigned bad[] = {0, 1, max + 1, fat32 ? 0x0FFFFFF7u : 0xFFF7u, fat32 ? 0x0FFFFFF0u : 0xFFF0u, max};
            fat_entries[at] = bad[random_below(6)];
        }
        for (unsigned k = 0; k < 4; ++k) {
            const CLUSTER relcluster = random_below(length + 3);
            lookups = 0;
            const place a = seek(first, relcluster, false);
            const unsigned slow = lookups;
            lookups = 0;
            const place b = seek(first, relcluster, true);
            if (a.result != b.result || (a.result == SUCCESS && (a.cluster != b.cluster || a.offset != b.offset))) return n + 1;
            /* (after an error only the place must be true: as many steps from the first) */
            if (b.cluster >= LONG_BAD) continue;
            CLUSTER at = first;
            unsigned sectors = 1;
            for (CLUSTER m = 0; m < b.offset; ++m) {
                const CLUSTER next = fat_entries[at] & (fat32 ? 0x0FFFFFFFu : 0xFFFFu);
                sectors += next / (fat32 ? 128u : 256u) != at / (fat32 ? 128u : 256u);
                at = next;
            }
            if (at != b.cluster) return n + 1;
            if (!spoilt && lookups > sectors + 5) return n + 1;     /* one for each sector on the way */
            if (lookups > slow + 1) return n + 1;         /* (the one where the walk ended) */
        }
    }
    return 0;
}
