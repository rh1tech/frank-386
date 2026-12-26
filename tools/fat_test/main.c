/* See fat_test.cpp */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
int fat_test(unsigned programs);
unsigned lookups, messages;
static uint32_t seed;
unsigned random_below(unsigned n) { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed % n; }
/* What fattab.cpp calls */
void put_string(const char *s) { (void)s; ++messages; }
void put_unsigned(unsigned n, int base, int width) { (void)n; (void)base; (void)width; }
void put_console(int c) { (void)c; }
int dos_printf(const char *f, ...) { (void)f; ++messages; return 0; }
void *dos_api_memcpy(void *d, const void *s, size_t n) { return __builtin_memcpy(d, s, n); }
void *nf_memset(void *d, int v, size_t n) { return __builtin_memset(d, v, n); }
uint8_t xlat_code_map[65536];
void xlat_record_write(uint32_t a, uint32_t n) { (void)a; (void)n; }
int main(int argc, char **argv)
{
    const unsigned programs = argc > 1 ? strtoul(argv[1], NULL, 0) : 20000;
    seed = (argc > 2 ? strtoul(argv[2], NULL, 0) : 1) * 2654435761u | 1u;
    if (mmap((void *)0x11000000, 0x200000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != (void *)0x11000000) return 2;
    const int wrong = fat_test(programs);
    if (wrong) printf("fat: program %d differs\n", wrong);
    else printf("fat: %u programs, %u messages: OK\n", programs, messages);
    return wrong != 0;
}
