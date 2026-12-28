#include "ez_flash.h"

#include <string.h>
#include "hardware/flash.h"
#include "hardware/structs/qmi.h"
#include "hardware/sync.h"
#include "pico/bootrom.h"
#include "pico/flash.h"
#include "psram_init.h"

extern char __ez_flash_start[], __ez_flash_end[];

static ez_flash_span *spans;
static uintptr_t flash_end;

void ez_flash_set_jedec_capacity(uint8_t capacity)
{
    /* For the supported JEDEC NOR densities the last ID byte is log2(bytes). */
    if (capacity < 20 || capacity > 24)
        return;
    uintptr_t end = XIP_BASE + (1u << capacity);
    if (end > XIP_BASE + PICO_FLASH_SIZE_BYTES)
        end = XIP_BASE + PICO_FLASH_SIZE_BYTES;
    if (end > (uintptr_t)__ez_flash_end)
        end = (uintptr_t)__ez_flash_end;
    flash_end = end;
}

bool ez_flash_reserve(ez_flash_span *span, size_t bytes)
{
    uintptr_t start = (uintptr_t)__ez_flash_start;
    if (start >= flash_end || !bytes || bytes > flash_end - start)
        return false;
    bytes = (bytes + FLASH_SECTOR_SIZE - 1u) & ~(FLASH_SECTOR_SIZE - 1u);

    /* Every live or resident process owns whole erase sectors. */
    ez_flash_span **link = &spans;
    while (*link && bytes > (*link)->start - start) {
        start = (*link)->start + (*link)->size;
        link = &(*link)->next;
    }
    if (bytes > flash_end - start)
        return false;
    *span = (ez_flash_span){.next = *link, .start = start, .size = bytes};
    *link = span;
    return true;
}

void ez_flash_release(ez_flash_span *span)
{
    ez_flash_span **link = &spans;
    while (*link && *link != span)
        link = &(*link)->next;
    if (*link)
        *link = span->next;
}

struct flash_sector_write {
    uint32_t offset;
    const uint8_t *data;
    bool erase;
};

static void __no_inline_not_in_flash_func(write_sector)(void *arg)
{
    const struct flash_sector_write *op = arg;
    /* The ROM re-enters XIP with boot-time timings. Restore the running
       CS0 settings from SRAM before either core fetches Flash again. */
    uint32_t timing = qmi_hw->m[0].timing;
    uint32_t rfmt = qmi_hw->m[0].rfmt;
    uint32_t rcmd = qmi_hw->m[0].rcmd;
    if (op->erase) {
        flash_range_erase(op->offset, FLASH_SECTOR_SIZE);
        qspi_flash_reads(timing, rcmd, rfmt);
    }
    flash_range_program(op->offset, op->data, FLASH_SECTOR_SIZE);
    qspi_flash_reads(timing, rcmd, rfmt);
}

bool ez_flash_store_sector(const ez_flash_span *span, size_t offset,
                           const uint8_t *data)
{
    if ((offset & (FLASH_SECTOR_SIZE - 1u)) || offset >= span->size)
        return false;
    uintptr_t addr = span->start + offset;
    if (rom_flash_runtime_to_storage_addr(addr) != (intptr_t)addr)
        return false;
    const uint8_t *current = (const uint8_t *)addr;
    if (memcmp(current, data, FLASH_SECTOR_SIZE) == 0)
        return true;

    bool erase = false;
    for (size_t i = 0; i < FLASH_SECTOR_SIZE && !erase; ++i)
        erase = current[i] != 0xffu;

    struct flash_sector_write op = {addr - XIP_BASE, data, erase};
    return flash_safe_execute(write_sector, &op, 1000) == PICO_OK &&
           memcmp(current, data, FLASH_SECTOR_SIZE) == 0;
}
