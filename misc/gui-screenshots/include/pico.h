#pragma once
/* Host stand-in for the Pico SDK base header. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define __not_in_flash_func(f) f
#define __time_critical_func(f) f
