/* REP MOVS and REP STOS in one go, for the firmware with guest-RAM paging
 * (NO_PAGING=OFF): the interpreter alone runs the instruction again for every
 * element. RAM is copied and filled by blocks that are contiguous for the
 * host: pages of the cache, or QSPI PSRAM. Included by cpu386.c.inl. */
#pragma once

/* pc_audio_pump() reads guest RAM from an IRQ while a native program runs,
 * and may replace a page of the cache: no block then (fdos/task.c). */
extern volatile unsigned char arm_native_app_depth;

#define REP_BYTES 2048u     /* at most in one go: IRQs are looked for between */

static inline bool rep_in_ram(uint32_t address) { return address < phys_mem_size && !VGA_WINDOW(address); }

/* value for elements of size bytes, in every element of a dword */
static inline uint32_t rep_pattern(uint32_t value, uint32_t size)
{
    return size == 1u ? (uint8_t)value * 0x01010101u : size == 2u ? (uint16_t)value * 0x00010001u : value;
}

static void rep_fill(uint8_t *d, uint32_t v, uint32_t bytes)
{
    for (; bytes >= 4u; bytes -= 4u, d += 4) __builtin_memcpy(d, &v, 4);
    for (; bytes; --bytes, v >>= 8) *d++ = (uint8_t)v;
}

/* Elements are read and written in order: when the destination starts within
 * the source, they repeat what is between. Dwords do the same from 4 bytes on. */
static void rep_copy(uint8_t *d, const uint8_t *s, uint32_t bytes, uint32_t size)
{
    uint32_t v;
    if ((uintptr_t)d - (uintptr_t)s - 1u < 3u && size != 1u) {
        for (; bytes; bytes -= size, d += size, s += size) {
            if (size == 2u) {
                uint16_t w;
                __builtin_memcpy(&w, s, 2);
                __builtin_memcpy(d, &w, 2);
            } else {
                __builtin_memcpy(&v, s, 4);
                __builtin_memcpy(d, &v, 4);
            }
        }
        return;
    }
    if ((uintptr_t)d - (uintptr_t)s - 1u >= 3u)
        for (; bytes >= 4u; bytes -= 4u, d += 4, s += 4) {
            __builtin_memcpy(&v, s, 4);
            __builtin_memcpy(d, &v, 4);
        }
    for (; bytes; --bytes) *d++ = *s++;
}

/* RAM to RAM, or a fill of RAM: the bytes done, whole elements; 0: the next
 * element is not in one piece. */
static uint32_t rep_ram(uint32_t dst, uint32_t src, uint32_t bytes, uint32_t size, bool move, uint32_t value)
{
    uint32_t span;
    if (move) {
        (void)guest_span_ptr_read(src, &span);
        if (bytes > span) bytes = span;
    }
    uint8_t *const d = guest_span_ptr(dst, &span);
    if (bytes > span) bytes = span;
    bytes &= ~(size - 1u);
    if (!bytes) return 0;
    /* The page of dst may have taken the place of that of src. This puts src
     * into the slot after dst, if at all: d stays. */
    if (move) rep_copy(d, guest_span_ptr_read(src, &span), bytes, size);
    else rep_fill(d, rep_pattern(value, size), bytes);
    return bytes;
}

/* The same into linear video memory at A0000; 0: not in this mode. */
static uint32_t rep_video(uint32_t dst, uint32_t src, uint32_t bytes, uint32_t size, bool move, uint32_t value)
{
    if (dst - 0xA0000u >= 0x10000u) return 0;
    if (bytes > 0xB0000u - dst) bytes = 0xB0000u - dst;
    if (move) return pc_guest_video_copy(src, dst, bytes) & ~(size - 1u);
    uint32_t pattern[16];
    if (bytes > sizeof(pattern)) bytes = sizeof(pattern);
    rep_fill((uint8_t *)pattern, rep_pattern(value, size), sizeof(pattern));
    return pc_guest_video_write(0, (const uint8_t *)pattern, dst, bytes) & ~(size - 1u);
}

/* As many elements as budget allows. Returns the steps of the interpreter
 * that this was, as exec386() does, or 0: nothing done, one element the
 * usual way. That is with guest paging (each element may fault), too. */
static __attribute__((noinline)) uint32_t rep_string(uint8_t opcode, uint32_t size, uint32_t budget)
{
    const uint32_t mask = addrsize32 ? UINT32_MAX : 0xFFFFu;
    const uint32_t count = dwordregs[regcx] & mask;
    uint32_t n = count < budget ? count : budget;
    if (n > REP_BYTES / size) n = REP_BYTES / size;
    if (n < 2u || tf || (cr0 & CR0_PG)) return 0;

    const bool move = opcode < 0xA8u, down = df;
    const uint32_t value = dwordregs[regax];
    uint32_t si = dwordregs[regsi] & mask, di = dwordregs[regdi] & mask;
    bool blocks = !down && (fast_memory_size || !arm_native_app_depth);
    for (uint32_t left = n * size, bytes; left; left -= bytes) {
        const uint32_t src = useseg + si, dst = ES_BASE + di;
        bytes = 0;
        if (blocks) {
            bytes = left;
            if (bytes > mask - di) bytes = mask - di;
            if (move && bytes > mask - si) bytes = mask - si;
            if (rep_in_ram(dst) && (!move || rep_in_ram(src))) {
                bytes = rep_ram(dst, src, bytes, size, move, value);
            } else {
                bytes = rep_video(dst, src, bytes, size, move, value);
                blocks = bytes != 0;
            }
        }
        if (!bytes) {
            write_sized(dst, move ? read_sized(src, size) : value, size);
            bytes = size;
        }
        if (move) si = (down ? si - bytes : si + bytes) & mask;
        di = (down ? di - bytes : di + bytes) & mask;
    }
    if (addrsize32) {
        dwordregs[regsi] = si;
        dwordregs[regdi] = di;
        dwordregs[regcx] = count - n;
    } else {
        XRIP_SI = (uint16_t)si;
        XRIP_DI = (uint16_t)di;
        XRIP_CX = (uint16_t)(count - n);
    }
    if (n == count) return n + 1u;  /* with the step that finds the count 0 */
    xrip_ip = firstip;
    return n;
}
