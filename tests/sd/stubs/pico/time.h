#pragma once
#include <stdint.h>
/* Time stands still: the simulated card never makes the driver wait. */
typedef uint64_t absolute_time_t;
static inline absolute_time_t get_absolute_time() { return 0; }
static inline uint64_t to_us_since_boot(absolute_time_t time) { return time; }
static inline uint32_t to_ms_since_boot(absolute_time_t time) { return time / 1000; }
static inline uint64_t time_us_64() { return 0; }
