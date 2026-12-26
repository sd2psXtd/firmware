#pragma once
#include <pthread.h>
typedef struct {
    int spin_lock;
    pthread_mutex_t mutex;
} critical_section_t;
static inline void critical_section_init_with_lock_num(critical_section_t *section, unsigned lock) {
    section->spin_lock = (int)lock + 1;
    pthread_mutex_init(&section->mutex, 0);
}
static inline unsigned next_striped_spin_lock_num(void) { return 0U; }
static inline void critical_section_enter_blocking(critical_section_t *section) { pthread_mutex_lock(&section->mutex); }
static inline void critical_section_exit(critical_section_t *section) { pthread_mutex_unlock(&section->mutex); }
