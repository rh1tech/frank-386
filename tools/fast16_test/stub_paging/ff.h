/* What src/ega128_paging.c uses of FatFs: paging_test.h has the file. */
#pragma once
typedef struct { unsigned long at; } FIL;
typedef unsigned int UINT;
typedef enum { FR_OK = 0, FR_INVALID_PARAMETER } FRESULT;
#define FA_READ 1
#define FA_WRITE 2
#define FA_CREATE_ALWAYS 8
FRESULT f_open(FIL *f, const char *name, int how);
FRESULT f_expand(FIL *f, unsigned long size, int now);
FRESULT f_close(FIL *f);
FRESULT f_lseek(FIL *f, unsigned long to);
FRESULT f_read(FIL *f, void *to, UINT n, UINT *got);
FRESULT f_write(FIL *f, const void *from, UINT n, UINT *put);
FRESULT f_sync(FIL *f);
