#pragma once
#define GPIO_DRIVE_STRENGTH_12MA 0
static inline void gpio_set_drive_strength(int, int) {}
static inline void gpio_init(int) {}
static inline void gpio_set_dir(int, int) {}
static inline void gpio_put(int, int) {}
