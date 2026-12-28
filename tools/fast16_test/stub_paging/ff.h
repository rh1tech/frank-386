/* What src/ega128_paging.c uses of FatFs: paging_test.h has the file. */
#pragma once
typedef unsigned char BYTE;
typedef unsigned int DWORD, UINT, LBA_t;
typedef struct { unsigned short csize; LBA_t database; } FATFS;
typedef struct { struct { FATFS *fs; } obj; DWORD *cltbl; } FIL;
typedef enum { FR_OK = 0, FR_INVALID_PARAMETER } FRESULT;
#define FA_READ 1
#define FA_WRITE 2
#define FA_CREATE_ALWAYS 8
#define CREATE_LINKMAP (~0UL)
FRESULT f_open(FIL *f, const char *name, int how);
FRESULT f_expand(FIL *f, unsigned long size, int now);
FRESULT f_close(FIL *f);
FRESULT f_lseek(FIL *f, unsigned long to);
