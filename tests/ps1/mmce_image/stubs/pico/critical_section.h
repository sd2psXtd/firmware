#pragma once
/* Host stand-in: the test runs Core 0 operations on one thread. */
typedef struct {
    int spin_lock;
} critical_section_t;
static inline void critical_section_init_with_lock_num(critical_section_t *section, unsigned lock) {
    section->spin_lock = (int)lock + 1;
}
static inline unsigned next_striped_spin_lock_num(void) { return 0U; }
static inline void critical_section_enter_blocking(critical_section_t *section) { (void)section; }
static inline void critical_section_exit(critical_section_t *section) { (void)section; }
