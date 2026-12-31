#pragma once
#include <stdint.h>
#include <time.h>
static inline uint64_t time_us_64(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000U + (uint64_t)t.tv_nsec / 1000U;
}
static inline uint32_t time_us_32(void) { return (uint32_t)time_us_64(); }
