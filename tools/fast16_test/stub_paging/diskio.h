/* What src/ega128_paging.c uses of the card */
#pragma once
typedef enum { RES_OK = 0, RES_ERROR } DRESULT;
#define CTRL_SYNC 0
DRESULT disk_read(BYTE drive, BYTE *to, LBA_t at, UINT count);
DRESULT disk_write(BYTE drive, const BYTE *from, LBA_t at, UINT count);
DRESULT disk_ioctl(BYTE drive, BYTE command, void *data);
