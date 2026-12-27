/* src/html.c on the host: the one function of FatFs that it uses */
#ifndef HOST_FF_H
#define HOST_FF_H
#include <stdint.h>
typedef uint16_t WORD_FF;
WORD_FF ff_oem2uni(WORD_FF c, WORD_FF code_page);
#endif
