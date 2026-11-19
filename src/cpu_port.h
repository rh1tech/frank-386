/* The one platform header the i386 core needs (frank-react's src/cpu/cpu_port.h,
 * which the core shares with murm386): the SDK's <pico.h> for the
 * __not_in_flash placement, malloc for the TLB (SRAM here: the PSRAM is
 * all guest memory), and the RDTSC clock (platform_rp2350.c). */
#ifndef CPU_PORT_H
#define CPU_PORT_H
#include <pico.h>
#include <stddef.h>
#include <stdlib.h>
#define cpu_port_fast_malloc(n) malloc(n)
#endif
