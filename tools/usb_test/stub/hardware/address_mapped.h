#pragma once
#include_next "hardware/address_mapped.h"
/* Memory does not act on each write to an alias (settle() in usb_test.c sees the last one) */
#define hw_set_bits(address, mask) (*(address) |= (mask))
#define hw_clear_bits(address, mask) (*(address) &= ~(mask))
