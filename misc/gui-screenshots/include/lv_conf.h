/* Host build: the firmware LVGL config with a pool sized for 64-bit pointers,
 * and asserts that abort instead of spinning forever. */
#include "../../../ext/mce_common/gui/lv_conf.h"
#undef LV_MEM_SIZE
#define LV_MEM_SIZE (256 * 1024U)
#undef LV_ASSERT_HANDLER
#include <stdlib.h>
#define LV_ASSERT_HANDLER abort();
