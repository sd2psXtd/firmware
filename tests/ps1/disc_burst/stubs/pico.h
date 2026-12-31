#pragma once
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#define __time_critical_func(name) name
#ifndef WITH_PSRAM
#define WITH_PSRAM 1
#endif
