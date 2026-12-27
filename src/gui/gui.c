#include "gui.h"

#include <debug.h>
#include <game_db/game_db.h>
#include <ps1/mmce/ps1_mmce.h>
#include <ps2/card_emu/ps2_mc_data_interface.h>
#include <ps2/mmceman/ps2_mmceman.h>
#include <ps2/history_tracker/ps2_history_tracker.h>
#include <src/core/lv_disp.h>
#include <src/core/lv_obj.h>
#include <src/core/lv_obj_class.h>
#include <src/core/lv_obj_style.h>
#include <src/core/lv_obj_tree.h>
#include <src/hal/lv_hal_disp.h>
#include <src/misc/lv_anim.h>
#include <src/misc/lv_style.h>
#include <src/widgets/lv_label.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "card_config.h"
#include "config.h"
#include "debug.h"
#include "hardware/timer.h"
#include "input.h"
#include "keystore.h"
#include "oled.h"
#include "ps1/ps1_cardman.h"
#include "ps1/card_emu/ps1_mc_data_interface.h"
#include "ps2/ps2_cardman.h"
#include "splash.h"
#include "settings.h"
#include "sd.h"
#include "gui_menu.h"
#include "ui_theme_mono.h"
#include "version/version.h"

#if LOG_LEVEL_GUI == 0
    #define log(x...)
#else
    #define log(level, fmt, x...) LOG_PRINT(LOG_LEVEL_GUI, level, fmt, ##x)
#endif

static uint64_t time_screen;

/* Displays the line at the bottom for long pressing buttons */
static lv_obj_t *g_navbar, *g_progress_bar, *g_progress_text, *g_progress_pct, *g_write_indicator;

static lv_obj_t *scr_card_switch, *scr_main, *scr_splash, *scr_menu;
static lv_obj_t *main_status, *main_capacity;
static lv_obj_t *main_left_hint, *main_right_hint;
static lv_style_t style_inv, main_scroll_style;
static lv_anim_t main_scroll_animation;
static lv_obj_t *scr_main_idx_lbl, *scr_main_channel_lbl, *src_main_title_lbl;

static int have_oled;
static lv_obj_t *splash_image, *splash_version;
static bool usb_screen, wait_button_release;
static bool usb_nav_hidden;
#if WITH_MX4SIO
static bool mx4sio_active;
static lv_obj_t *scr_mx4sio, *scr_mx4sio_menu, *mx4sio_size_lbl, *mx4sio_read_lbl,
    *mx4sio_write_lbl, *mx4sio_message, *mx4sio_read_indicator, *mx4sio_write_indicator;
static uint32_t mx4sio_sectors, mx4sio_blocks_read, mx4sio_blocks_written, mx4sio_write_errors;
static bool mx4sio_force_update;
#endif
static enum {
    UI_STATE_SPLASH,
    UI_STATE_MAIN,
    UI_STATE_MENU,
    UI_STATE_SWITCHING,
    UI_STATE_GAME_IMG
} ui_state;
static int current_progress;
static int displayed_progress = -1;
static bool refresh_gui;
static bool installing_exploit;

#define COLOR_FG lv_color_white()
#define COLOR_BG lv_color_black()

#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#define PROGRESS_WIDTH (DISPLAY_WIDTH - 10)

/* Large numerals share the normal font for any non-numeric text. */
#define NUMBER(a, b, c, d, e, f, g) {a, a, b, b, c, c, d, d, e, e, f, f, g, g}
static const uint8_t number_glyphs[][14] = {
    NUMBER(0x3c, 0x66, 0x66, 0x66, 0x66, 0x66, 0x3c),
    NUMBER(0x18, 0x38, 0x18, 0x18, 0x18, 0x18, 0x3c),
    NUMBER(0x3c, 0x66, 0x06, 0x0c, 0x30, 0x60, 0x7e),
    NUMBER(0x3c, 0x66, 0x06, 0x1c, 0x06, 0x66, 0x3c),
    NUMBER(0x0c, 0x1c, 0x2c, 0x4c, 0x7e, 0x0c, 0x0c),
    NUMBER(0x7e, 0x60, 0x7c, 0x06, 0x06, 0x66, 0x3c),
    NUMBER(0x1c, 0x30, 0x60, 0x7c, 0x66, 0x66, 0x3c),
    NUMBER(0x7e, 0x06, 0x0c, 0x18, 0x30, 0x30, 0x30),
    NUMBER(0x3c, 0x66, 0x66, 0x3c, 0x66, 0x66, 0x3c),
    NUMBER(0x3c, 0x66, 0x66, 0x3e, 0x06, 0x0c, 0x38),
    NUMBER(0x62, 0x64, 0x08, 0x10, 0x20, 0x46, 0x86),
};
#undef NUMBER

static const uint8_t *number_bitmap(const lv_font_t *font, uint32_t c) {
    (void)font;
    if (c >= '0' && c <= '9')
        return number_glyphs[c - '0'];
    return c == '%' ? number_glyphs[10] : NULL;
}

static bool number_metrics(const lv_font_t *font, lv_font_glyph_dsc_t *dsc, uint32_t c, uint32_t next) {
    (void)next;
    if (!number_bitmap(font, c))
        return false;
    *dsc = (lv_font_glyph_dsc_t){.adv_w = 11, .box_w = 8, .box_h = 14, .bpp = 1};
    return true;
}

static const lv_font_t number_font = {
    .get_glyph_dsc = number_metrics,
    .get_glyph_bitmap = number_bitmap,
    .line_height = 16,
    .fallback = LV_FONT_DEFAULT,
};

/* Private-use characters for the OLED status icons. */
#define ICON_PS1      "\xee\x80\x80"
#define ICON_PS2      "\xee\x80\x81"
#define ICON_MCA      "\xee\x80\x82"
#define ICON_CARD_OK  "\xee\x80\x83"
#define ICON_CARD_ERR "\xee\x80\x84"
#if WITH_MX4SIO
#define ICON_SD       "\xee\x80\x85"
#endif
enum { MAIN_HEADER_HEIGHT = 14, STATUS_ICON_HEIGHT = 12 };

/* 1bpp glyph bitmaps, packed row-major without row padding, left pixel in bit 7. */
static const uint8_t icon_ps1[] = {
    /* ......###....... */
    /* ......#####..... */
    /* ......###.##.... */
    /* ......###.###... */
    /* ......###.###... */
    /* ......###.###... */
    /* ......###.##.... */
    /* ...##.###..###.. */
    /* .###..###.##..## */
    /* ##..#.###...###. */
    /* ..###.###.###... */
    /* .......##.#..... */
    0x03, 0x80, 0x03, 0xe0, 0x03, 0xb0, 0x03, 0xb8, 0x03, 0xb8, 0x03, 0xb8,
    0x03, 0xb0, 0x1b, 0x9c, 0x73, 0xb3, 0xcb, 0x8e, 0x3b, 0xb8, 0x01, 0xa0,
};

static const uint8_t icon_ps2[] = {
    /* ########....#####.######## */
    /* .......#....#............# */
    /* .......#....#............# */
    /* ########....#.....######## */
    /* #...........#.....#....... */
    /* #...........#.....#....... */
    /* #.......#####.....######## */
    0xff, 0x0f, 0xbf, 0xc0, 0x42, 0x00, 0x10, 0x10, 0x80, 0x07, 0xfc, 0x20,
    0xff, 0x80, 0x08, 0x20, 0x20, 0x02, 0x08, 0x08, 0x0f, 0x83, 0xfc,
};

static const uint8_t icon_mca[] = {
    /* ########............#...#..##..##. */
    /* #########...........##.##.#...#..# */
    /* #########...........#.#.#.#...#### */
    /* #...#####.#.#.#.....#...#..##.#..# */
    /* #.#.#####.######.##...#...#....#.. */
    /* #...#####.######.###############.. */
    /* #########.#.#.#................... */
    /* #########......................... */
    /* ########.......................... */
    0xff, 0x00, 0x08, 0x99, 0xbf, 0xe0, 0x03, 0x68, 0x9f, 0xf8, 0x00, 0xaa,
    0x3e, 0x3e, 0xa8, 0x22, 0x69, 0xaf, 0xbf, 0x62, 0x21, 0x23, 0xef, 0xdf,
    0xff, 0xcf, 0xfa, 0xa0, 0x00, 0x03, 0xfe, 0x00, 0x00, 0x00, 0xff, 0x00,
    0x00, 0x00, 0x00,
};

static const uint8_t icon_card_ok[] = {
    /* ########## */
    /* ####..#### */
    /* ###....### */
    /* ########## */
    /* ########## */
    /* #........# */
    /* #.######.# */
    /* #.######.# */
    /* #.######.# */
    /* #........# */
    /* ########## */
    /* .########. */
    0xff, 0xfc, 0xfe, 0x1f, 0xff, 0xff, 0xe0, 0x1b, 0xf6, 0xfd, 0xbf, 0x60,
    0x1f, 0xfd, 0xfe,
};

static const uint8_t icon_card_err[] = {
    /* ########## */
    /* ########## */
    /* ####..#### */
    /* ####..#### */
    /* ####..#### */
    /* ####..#### */
    /* ####..#### */
    /* ########## */
    /* ####..#### */
    /* ####..#### */
    /* ########## */
    /* .########. */
    0xff, 0xff, 0xff, 0x3f, 0xcf, 0xf3, 0xfc, 0xff, 0x3f, 0xff, 0xf3, 0xfc,
    0xff, 0xfd, 0xfe,
};

#if WITH_MX4SIO
static const uint8_t icon_sd[] = {
    0xfe, 0x2a, 0xca, 0xba, 0xaf, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xfd, 0xfe,
};
#endif

/* Indexed by code point - 0xe000; gap is the blank space after the icon. */
static const struct {
    const uint8_t *bitmap;
    uint8_t width, height, gap;
} status_icons[] = {
    {icon_ps1, 16, 12, 1},
    {icon_ps2, 26, 7, 1},
    {icon_mca, 34, 9, 8},
    {icon_card_ok, 10, 12, 3},
    {icon_card_err, 10, 12, 3},
#if WITH_MX4SIO
    {icon_sd, 10, 12, 3},
#endif
};

static const uint8_t *status_bitmap(const lv_font_t *font, uint32_t c) {
    (void)font;
    if (c < 0xe000 || c >= 0xe000 + sizeof(status_icons) / sizeof(status_icons[0]))
        return NULL;
    return status_icons[c - 0xe000].bitmap;
}

static bool status_metrics(const lv_font_t *font, lv_font_glyph_dsc_t *dsc, uint32_t c, uint32_t next) {
    (void)next;
    if (c == ' ') {
        *dsc = (lv_font_glyph_dsc_t){.adv_w = 4};
        return true;
    }
    if (!status_bitmap(font, c))
        return false;
    const uint8_t width = status_icons[c - 0xe000].width;
    const uint8_t height = status_icons[c - 0xe000].height;
    /* Center vertically in the icon line, matching the unscii text rows. */
    const int top = (STATUS_ICON_HEIGHT - height) / 2;
    *dsc = (lv_font_glyph_dsc_t){
        .adv_w = width + status_icons[c - 0xe000].gap,
        .box_w = width,
        .box_h = height,
        .ofs_y = (int8_t)(font->line_height - font->base_line - top - height),
        .bpp = 1,
    };
    return true;
}

static const lv_font_t status_font = {
    .get_glyph_dsc = status_metrics,
    .get_glyph_bitmap = status_bitmap,
    .line_height = STATUS_ICON_HEIGHT,
    .base_line = 2,
    .fallback = LV_FONT_DEFAULT,
};

/* 3x5 pixel font for the boot splash version string. Lowercase letters render as
 * capitals; each glyph is 15 packed bits, top-left pixel in bit 7 of the first byte. */
static const struct {
    char c;
    uint8_t bitmap[2];
} tiny_glyphs[] = {
    {'0', {0xf6, 0xde}}, /* ### #.# #.# #.# ### */
    {'1', {0x59, 0x2e}}, /* .#. ##. .#. .#. ### */
    {'2', {0xe7, 0xce}}, /* ### ..# ### #.. ### */
    {'3', {0xe5, 0x9e}}, /* ### ..# .## ..# ### */
    {'4', {0xb7, 0x92}}, /* #.# #.# ### ..# ..# */
    {'5', {0xf3, 0x9e}}, /* ### #.. ### ..# ### */
    {'6', {0xf3, 0xde}}, /* ### #.. ### #.# ### */
    {'7', {0xe4, 0xa4}}, /* ### ..# ..# .#. .#. */
    {'8', {0xf7, 0xde}}, /* ### #.# ### #.# ### */
    {'9', {0xf7, 0x9e}}, /* ### #.# ### ..# ### */
    {'A', {0x57, 0xda}}, /* .#. #.# ### #.# #.# */
    {'B', {0xd7, 0x5c}}, /* ##. #.# ##. #.# ##. */
    {'C', {0x72, 0x46}}, /* .## #.. #.. #.. .## */
    {'D', {0xd6, 0xdc}}, /* ##. #.# #.# #.# ##. */
    {'E', {0xf3, 0x4e}}, /* ### #.. ##. #.. ### */
    {'F', {0xf3, 0x48}}, /* ### #.. ##. #.. #.. */
    {'G', {0x72, 0xd6}}, /* .## #.. #.# #.# .## */
    {'H', {0xb7, 0xda}}, /* #.# #.# ### #.# #.# */
    {'I', {0xe9, 0x2e}}, /* ### .#. .#. .#. ### */
    {'J', {0x24, 0xd4}}, /* ..# ..# ..# #.# .#. */
    {'K', {0xb7, 0x5a}}, /* #.# #.# ##. #.# #.# */
    {'L', {0x92, 0x4e}}, /* #.. #.. #.. #.. ### */
    {'M', {0xbf, 0xda}}, /* #.# ### ### #.# #.# */
    {'N', {0xd6, 0xda}}, /* ##. #.# #.# #.# #.# */
    {'O', {0x56, 0xd4}}, /* .#. #.# #.# #.# .#. */
    {'P', {0xd7, 0x48}}, /* ##. #.# ##. #.. #.. */
    {'Q', {0x56, 0xe6}}, /* .#. #.# #.# ##. .## */
    {'R', {0xd7, 0x5a}}, /* ##. #.# ##. #.# #.# */
    {'S', {0x71, 0x1c}}, /* .## #.. .#. ..# ##. */
    {'T', {0xe9, 0x24}}, /* ### .#. .#. .#. .#. */
    {'U', {0xb6, 0xde}}, /* #.# #.# #.# #.# ### */
    {'V', {0xb6, 0xd4}}, /* #.# #.# #.# #.# .#. */
    {'W', {0xb7, 0xfa}}, /* #.# #.# ### ### #.# */
    {'X', {0xb5, 0x5a}}, /* #.# #.# .#. #.# #.# */
    {'Y', {0xb5, 0x24}}, /* #.# #.# .#. .#. .#. */
    {'Z', {0xe5, 0x4e}}, /* ### ..# .#. #.. ### */
    {'.', {0x00, 0x04}}, /* ... ... ... ... .#. */
    {'-', {0x03, 0x80}}, /* ... ... ### ... ... */
    {'_', {0x00, 0x0e}}, /* ... ... ... ... ### */
    {'+', {0x0b, 0xa0}}, /* ... .#. ### .#. ... */
    {'/', {0x25, 0x48}}, /* ..# ..# .#. #.. #.. */
};

static const uint8_t *tiny_bitmap(const lv_font_t *font, uint32_t c) {
    (void)font;
    if (c >= 'a' && c <= 'z')
        c -= 'a' - 'A';
    for (size_t i = 0; i < sizeof(tiny_glyphs) / sizeof(tiny_glyphs[0]); ++i)
        if ((uint32_t)tiny_glyphs[i].c == c)
            return tiny_glyphs[i].bitmap;
    return NULL;
}

static bool tiny_metrics(const lv_font_t *font, lv_font_glyph_dsc_t *dsc, uint32_t c, uint32_t next) {
    (void)next;
    if (c == ' ') {
        *dsc = (lv_font_glyph_dsc_t){.adv_w = 3};
        return true;
    }
    if (!tiny_bitmap(font, c))
        return false;
    *dsc = (lv_font_glyph_dsc_t){.adv_w = 4, .box_w = 3, .box_h = 5, .bpp = 1};
    return true;
}

static const lv_font_t tiny_font = {
    .get_glyph_dsc = tiny_metrics,
    .get_glyph_bitmap = tiny_bitmap,
    .line_height = 5,
};


static void ui_goto_screen(lv_obj_t *scr) {
    if (lv_scr_act() != scr) {
        UI_GOTO_SCREEN(scr);
        time_screen = time_us_64();
    }
}

static lv_obj_t *ui_scr_create(void) {
    lv_obj_t *obj = lv_obj_create(NULL);
    lv_obj_add_flag(obj, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_group_add_obj(lv_group_get_default(), obj);
    return obj;
}

static lv_obj_t *ui_label_create(lv_obj_t *parent, const char *text) {
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text_static(label, text ? text : "");
    return label;
}

static lv_obj_t *ui_label_create_at(lv_obj_t *parent, int x, int y, const char *text) {
    lv_obj_t *label = ui_label_create(parent, text);
    lv_obj_set_align(label, LV_ALIGN_TOP_LEFT);
    lv_obj_set_pos(label, (lv_coord_t)x, (lv_coord_t)y);
    return label;
}

static lv_obj_t *ui_band(lv_obj_t *parent, int y, const char *text) {
    lv_obj_t *label = ui_label_create_at(parent, 0, y, text);
    lv_obj_add_style(label, &style_inv, 0);
    lv_obj_set_size(label, DISPLAY_WIDTH, 12);
    lv_obj_set_style_pad_top(label, 2, 0);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    return label;
}

static lv_obj_t *ui_panel(lv_obj_t *parent, int x, int y, int width, int height) {
    lv_obj_t *panel = lv_obj_create(parent);
    lv_obj_remove_style_all(panel);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(panel, x, y);
    lv_obj_set_size(panel, width, height);
    lv_obj_set_style_border_width(panel, 1, 0);
    lv_obj_set_style_border_color(panel, COLOR_FG, 0);
    return panel;
}

static lv_obj_t *ui_panel_label(lv_obj_t *panel, int y, const char *text) {
    lv_obj_t *label = ui_label_create(panel, text);
    lv_obj_set_width(label, LV_PCT(100));
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(label, LV_ALIGN_TOP_MID, 0, y);
    return label;
}

static void update_bar(void) {
    int progress = LV_CLAMP(0, current_progress, 100);
    if (progress == displayed_progress)
        return;
    displayed_progress = progress;
    lv_obj_set_width(g_progress_bar, PROGRESS_WIDTH * progress / 100);
    lv_label_set_text_fmt(g_progress_pct, "%d%%", progress);
    lv_label_set_text(g_progress_text, ps2_cardman_get_progress_text());
}

static void flush_cb(lv_disp_drv_t *disp_drv, const lv_area_t *area, lv_color_t *color_p) {
    if (have_oled) {
        oled_write_pixels(area->x1, area->y1, lv_area_get_width(area), lv_area_get_height(area), (const uint8_t *)color_p);
        if (lv_disp_flush_is_last(disp_drv))
            oled_show();
    }
    lv_disp_flush_ready(disp_drv);
}

static void keypad_read(lv_indev_drv_t *drv, lv_indev_data_t *data) {
    (void)drv;
    int pressed;

    data->state = LV_INDEV_STATE_RELEASED;
    if (usb_screen || wait_button_release) {
        input_flush();
        if (!usb_screen && !input_is_any_down()) wait_button_release = false;
        return;
    }
    if (!oled_is_powered_on())
        return;

    data->state = LV_INDEV_STATE_RELEASED;

    pressed = input_get_pressed();
    if (pressed) {
        data->state = LV_INDEV_STATE_PRESSED;
        data->key = (lv_key_t)pressed;
    }
}

static void create_nav(void) {
    static lv_style_t style_line;
    lv_style_init(&style_line);
    lv_style_set_line_width(&style_line, 1);
    lv_style_set_line_color(&style_line, COLOR_FG);

    g_navbar = lv_line_create(lv_layer_top());
    lv_obj_add_style(g_navbar, &style_line, 0);
}

static void gui_tick(void) {
    static uint64_t prev_time;
    static uint32_t delay = 0;

    if (!prev_time)
        prev_time = time_us_64();
    uint64_t now_time = time_us_64();
    uint32_t diff_ms = (uint32_t)((now_time - prev_time) / 1000);

    if (diff_ms > delay) {
        prev_time = now_time;
        lv_tick_inc(diff_ms);
        delay = lv_timer_handler();
#if WITH_MX4SIO
        if (!mx4sio_active)
#endif
            gui_menu_collect();
    }
}

static void reload_card_cb(int progress, bool done) {
    current_progress = progress;
    if (done) {
        ps2_cardman_set_progress_cb(NULL);
        input_flush();
        refresh_gui = true;
        if (ui_state != UI_STATE_SPLASH)
            ui_state = UI_STATE_MAIN;
    } else if (time_us_64() > GUI_SCREEN_IMAGE_TIMEOUT_US){
        ui_state = UI_STATE_SWITCHING;
    }
}

static void evt_scr_main(lv_event_t *event) {
    if (event->code == LV_EVENT_SCREEN_LOADED && event->current_target == scr_main) {
        bool tap_card = settings_get_tap_switches_card();
        lv_label_set_text_static(main_left_hint, tap_card ? "<Card" : "< Ch");
        lv_label_set_text_static(main_right_hint, tap_card ? "Card>" : "Ch >");
    } else if (event->code == LV_EVENT_KEY) {
        uint32_t key = lv_indev_get_key(lv_indev_get_act());
        log(LOG_INFO, "main screen got key %d\n", (int)key);
        if (key == INPUT_KEY_MENU) {
            log(LOG_INFO, "activate menu!\n");
            lv_scr_load(scr_menu);
            gui_menu_reset();
            lv_event_stop_bubbling(event);
            ui_state = UI_STATE_MENU;
        }
        if (key == INPUT_KEY_PREV || key == INPUT_KEY_NEXT || key == INPUT_KEY_BACK || key == INPUT_KEY_ENTER) {
            if (ui_state == UI_STATE_GAME_IMG) {
                ui_state = UI_STATE_MAIN;
            } else {
                if (event->current_target == scr_main && settings_get_tap_switches_card()) {
                    switch (key) {
                        case INPUT_KEY_PREV: key = INPUT_KEY_BACK; break;
                        case INPUT_KEY_NEXT: key = INPUT_KEY_ENTER; break;
                        case INPUT_KEY_BACK: key = INPUT_KEY_PREV; break;
                        case INPUT_KEY_ENTER: key = INPUT_KEY_NEXT; break;
                    }
                }
                /* DevLink emulates no card: a switch queued here would only run
                   once card emulation starts again. */
                bool card_emulated = settings_get_usb_mode(true) != USB_MODE_DEVLINK;
                if (card_emulated && settings_get_mode(true) == MODE_PS1) {
                    switch (key) {
                        case INPUT_KEY_PREV: ps1_mmce_prev_ch(true); break;
                        case INPUT_KEY_NEXT: ps1_mmce_next_ch(true); break;
                        case INPUT_KEY_BACK: ps1_mmce_prev_idx(true); break;
                        case INPUT_KEY_ENTER: ps1_mmce_next_idx(true); break;
                    }
                } else if (card_emulated && settings_get_mode(true) == MODE_PS2) {
                    switch (key) {
                        case INPUT_KEY_PREV: ps2_mmceman_prev_ch(true); break;
                        case INPUT_KEY_NEXT: ps2_mmceman_next_ch(true); break;
                        case INPUT_KEY_BACK: ps2_mmceman_prev_idx(true); break;
                        case INPUT_KEY_ENTER: ps2_mmceman_next_idx(true); break;
                    }
                }
                ui_state = UI_STATE_MAIN;
            }

        }
        time_screen = time_us_64();
    }
}

static void evt_scr_menu(lv_event_t *event) {
    if (event->code == LV_EVENT_KEY) {
        uint32_t key = lv_indev_get_key(lv_indev_get_act());
        log(LOG_INFO, "menu screen got key %d\n", (int)key);
        if (key == INPUT_KEY_BACK || key == INPUT_KEY_MENU) {
            ui_state = UI_STATE_MAIN;
            lv_event_stop_bubbling(event);
        }
        time_screen = time_us_64();
    }
}

#if WITH_DEVLINK
/* DevLink Mode screen (devlink/mode.c reports its state every task pass) */
static lv_obj_t *scr_devlink, *devlink_port_lbl, *devlink_bus_icon, *devlink_out_lbl, *devlink_in_lbl,
    *devlink_in_caption, *devlink_text_lbl, *devlink_out_indicator, *devlink_in_indicator;
static bool devlink_running, devlink_port_open, devlink_linked, devlink_stalled, devlink_psram_lost;
static uint32_t devlink_to_host, devlink_to_console;

void gui_devlink_status(bool running, bool port_open, bool linked, bool stalled, bool psram_lost, uint32_t to_host,
                        uint32_t to_console) {
    devlink_to_host = to_host;
    devlink_to_console = to_console;
    if (devlink_running != running || devlink_port_open != port_open || devlink_linked != linked ||
        devlink_stalled != stalled || devlink_psram_lost != psram_lost) {
        devlink_running = running;
        devlink_port_open = port_open;
        devlink_linked = linked;
        devlink_stalled = stalled;
        devlink_psram_lost = psram_lost;
        gui_request_refresh();
    }
}
#endif

static void update_main_status(void) {
    if (!main_status)
        return;

    int mode = settings_get_mode(true);
    const char *console = ICON_PS1;
    if (mode == MODE_PS2) {
        switch (settings_get_ps2_variant()) {
            case PS2_VARIANT_PROTO: console = "PRO"; break;
            case PS2_VARIANT_COH: console = "COH"; break;
            case PS2_VARIANT_SC2: console = "SC2"; break;
            default: console = ICON_PS2; break;
        }
    }
    /* Right side: optional MCA badge followed by the console logo. */
    if (settings_get_mca_enabled())
        lv_label_set_text_fmt(main_status, ICON_MCA "%s", console);
    else
        lv_label_set_text_static(main_status, console);

    /* Left side: card state icon followed by the capacity or the error. */
    uint32_t size = mode == MODE_PS2 ? ps2_cardman_get_card_size() : 128u * 1024;
    if (mode == MODE_PS2 && !ps2_magicgate)
        lv_label_set_text_static(main_capacity, ICON_CARD_ERR "noCIV");
    else if (size >= PS2_CARD_SIZE_1G)
        lv_label_set_text_fmt(main_capacity, ICON_CARD_OK "%uGB", (unsigned)(size >> 30));
    else if (size >= PS2_CARD_SIZE_1M)
        lv_label_set_text_fmt(main_capacity, ICON_CARD_OK "%uMB", (unsigned)(size >> 20));
    else if (size)
        lv_label_set_text_fmt(main_capacity, ICON_CARD_OK "%uKB", (unsigned)(size >> 10));
    else
        lv_label_set_text_static(main_capacity, ICON_CARD_ERR "--");
}

void gui_menu_select_mode(uint8_t mode) {
    settings_set_mode(mode);
    gui_request_refresh();
    if (mode == MODE_PS2 && sd_is_initialized()) {
        keystore_init();
        update_main_status();
    }
}

void gui_menu_select_variant(int variant) {
    ps2_cardman_set_variant(variant);
    update_main_status();
    gui_request_refresh();
}

const char *gui_menu_deploy_civ(void) {
    int result = keystore_deploy();
    refresh_gui = true;
    return result == 0 ? "Success!" : keystore_error(result);
}

void gui_menu_start_usb_storage(void) {
    if (settings_get_usb_mode(true) == USB_MODE_MASS)
        return;
    settings_set_usb_mode(USB_MODE_MASS);
    gui_usb_storage(true);
}

void gui_mca_mode_changed(void) {
    update_main_status();
    gui_request_refresh();
}

static void create_main_screen(void) {
    scr_main = ui_scr_create();
    lv_obj_add_event_cb(scr_main, evt_scr_main, LV_EVENT_ALL, NULL);
    const int status_y = (MAIN_HEADER_HEIGHT - STATUS_ICON_HEIGHT) / 2;
    main_capacity = ui_label_create_at(scr_main, 3, status_y, "");
    main_status = ui_label_create(scr_main, "");
    lv_obj_set_style_text_font(main_status, &status_font, 0);
    lv_obj_set_style_text_font(main_capacity, &status_font, 0);
    lv_obj_align(main_status, LV_ALIGN_TOP_RIGHT, -2, status_y);
    update_main_status();

    /* Leave four blank rows above, between, and below the seven-pixel text. */
    const int panel_height = 28, heading_y = 3, value_y = 14;
    lv_obj_t *card = ui_panel(scr_main, 1, MAIN_HEADER_HEIGHT, 85, panel_height);
    lv_obj_t *channel = ui_panel(scr_main, 88, MAIN_HEADER_HEIGHT, 39, panel_height);
    ui_panel_label(card, heading_y, "Card");
    ui_panel_label(channel, heading_y, "Chan");

    lv_anim_init(&main_scroll_animation);
    lv_anim_set_delay(&main_scroll_animation, 1000);
    lv_style_init(&main_scroll_style);
    lv_style_set_anim(&main_scroll_style, &main_scroll_animation);

    scr_main_idx_lbl = ui_panel_label(card, value_y, "");
    lv_label_set_long_mode(scr_main_idx_lbl, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_add_style(scr_main_idx_lbl, &main_scroll_style, 0);

    scr_main_channel_lbl = ui_panel_label(channel, value_y, "");

    src_main_title_lbl = ui_label_create_at(scr_main, 2, 44, "");
    lv_label_set_long_mode(src_main_title_lbl, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_width(src_main_title_lbl, DISPLAY_WIDTH - 4);
    lv_obj_add_style(src_main_title_lbl, &main_scroll_style, 0);

    main_left_hint = ui_label_create_at(scr_main, 2, 54, "< Ch");
    ui_label_create_at(scr_main, 48, 54, "Menu");
    main_right_hint = ui_label_create(scr_main, "Ch >");
    lv_obj_align(main_right_hint, LV_ALIGN_TOP_RIGHT, -2, 54);

    g_write_indicator = lv_obj_create(scr_main);
    lv_obj_remove_style_all(g_write_indicator);
    lv_obj_set_pos(g_write_indicator, 79, 18);
    lv_obj_set_size(g_write_indicator, 4, 4);
    lv_obj_set_style_bg_color(g_write_indicator, COLOR_FG, 0);
    lv_obj_set_style_bg_opa(g_write_indicator, LV_OPA_COVER, 0);
    lv_obj_add_flag(g_write_indicator, LV_OBJ_FLAG_HIDDEN);
}

#if WITH_DEVLINK
/* DevLink screen: the menu button opens the menu (the main screen's card and
 * channel keys have no meaning here). */
static void evt_scr_devlink(lv_event_t *event) {
    if (event->code == LV_EVENT_KEY) {
        if (lv_indev_get_key(lv_indev_get_act()) == INPUT_KEY_MENU) {
            lv_scr_load(scr_menu);
            gui_menu_reset();
            lv_event_stop_bubbling(event);
            ui_state = UI_STATE_MENU;
        }
        time_screen = time_us_64();
    }
}

#endif

#if WITH_DEVLINK || WITH_MX4SIO
static lv_obj_t *ui_indicator(lv_obj_t *parent, lv_coord_t x, lv_coord_t y) {
    lv_obj_t *indicator = lv_obj_create(parent);
    lv_obj_remove_style_all(indicator);
    lv_obj_set_pos(indicator, x, y);
    lv_obj_set_size(indicator, 4, 4);
    lv_obj_set_style_bg_color(indicator, COLOR_FG, 0);
    lv_obj_set_style_bg_opa(indicator, LV_OPA_COVER, 0);
    lv_obj_add_flag(indicator, LV_OBJ_FLAG_HIDDEN);
    return indicator;
}

static void ui_set_visible(lv_obj_t *obj, bool visible) {
    if (visible == lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN)) {
        if (visible)
            lv_obj_clear_flag(obj, LV_OBJ_FLAG_HIDDEN);
        else
            lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
    }
}

#endif

#if WITH_DEVLINK
/* Same layout as the main screen: header (port state, console), two panels
 * with the bytes each way, a text line and the menu hint. */
static void create_devlink_screen(void) {
    scr_devlink = ui_scr_create();
    lv_obj_add_event_cb(scr_devlink, evt_scr_devlink, LV_EVENT_ALL, NULL);
    const int status_y = (MAIN_HEADER_HEIGHT - STATUS_ICON_HEIGHT) / 2;
    devlink_port_lbl = ui_label_create_at(scr_devlink, 3, status_y, "");
    lv_obj_set_style_text_font(devlink_port_lbl, &status_font, 0);
    devlink_bus_icon = ui_label_create(scr_devlink, "");
    lv_obj_set_style_text_font(devlink_bus_icon, &status_font, 0);
    lv_obj_align(devlink_bus_icon, LV_ALIGN_TOP_RIGHT, -2, status_y);

    const int panel_height = 28, heading_y = 3, value_y = 14;
    lv_obj_t *out = ui_panel(scr_devlink, 1, MAIN_HEADER_HEIGHT, 62, panel_height);
    lv_obj_t *in = ui_panel(scr_devlink, 65, MAIN_HEADER_HEIGHT, 62, panel_height);
    ui_panel_label(out, heading_y, "To PC");
    devlink_in_caption = ui_panel_label(in, heading_y, "To PS1");
    devlink_out_lbl = ui_panel_label(out, value_y, "");
    devlink_in_lbl = ui_panel_label(in, value_y, "");
    /* Top-left inside each panel, clear of the centred caption */
    devlink_out_indicator = ui_indicator(scr_devlink, 3, MAIN_HEADER_HEIGHT + 3);
    devlink_in_indicator = ui_indicator(scr_devlink, 67, MAIN_HEADER_HEIGHT + 3);

    devlink_text_lbl = ui_label_create_at(scr_devlink, 2, 44, "");
    ui_label_create_at(scr_devlink, 48, 54, "Menu");
}

/* Bytes as B, KB or MB (one decimal) */
static void ui_label_set_bytes(lv_obj_t *label, uint32_t bytes) {
    if (bytes < 1024u)
        lv_label_set_text_fmt(label, "%luB", (unsigned long)bytes);
    else if (bytes < 1024u * 1024u)
        lv_label_set_text_fmt(label, "%lu.%luKB", (unsigned long)(bytes / 1024u),
                              (unsigned long)(bytes % 1024u * 10u / 1024u));
    else
        lv_label_set_text_fmt(label, "%lu.%luMB", (unsigned long)(bytes >> 20),
                              (unsigned long)((bytes & 0xfffffu) * 10u >> 20));
}

/* Counters change constantly during an upload; a few updates a second are
 * enough and keep the display awake while data moves. */
static void update_devlink_screen(bool force) {
    static uint64_t last_update;
    static uint32_t shown_out, shown_in;
    const uint64_t now = time_us_64();
    if (!force && now - last_update < 250 * 1000)
        return;
    last_update = now;

    const uint32_t out = devlink_to_host, in = devlink_to_console;
    const bool sending = out != shown_out, receiving = in != shown_in;
    ui_set_visible(devlink_out_indicator, sending && !force);
    ui_set_visible(devlink_in_indicator, receiving && !force);
    if (!force && !sending && !receiving)
        return;
    if (!force)
        oled_update_last_action_time();
    shown_out = out;
    shown_in = in;

    const bool ps2 = settings_get_mode(false) == MODE_PS2;
    lv_label_set_text_static(devlink_port_lbl, devlink_stalled ? "Stalled" : devlink_linked ? "Linked" : devlink_port_open ? "Port open" : "Port closed");
    lv_label_set_text_static(devlink_bus_icon, ps2 ? ICON_PS2 : ICON_PS1);
    lv_label_set_text_static(devlink_in_caption, ps2 ? "To PS2" : "To PS1");
    ui_label_set_bytes(devlink_out_lbl, out);
    ui_label_set_bytes(devlink_in_lbl, in);
    lv_label_set_text_static(devlink_text_lbl, !devlink_running      ? "Bus error"
                                               : devlink_psram_lost ? "PSRAM error"
                                               : ps2                ? "DevLink PS2"
                                                                    : "DevLink PS1");
}
#endif

static void create_cardswitch_screen(void) {
    scr_card_switch = ui_scr_create();
    ui_band(scr_card_switch, 0, "Loading card");

    g_progress_pct = ui_label_create_at(scr_card_switch, 4, 15, "0%");
    lv_obj_set_style_text_font(g_progress_pct, &number_font, 0);

    ui_panel(scr_card_switch, 3, 36, DISPLAY_WIDTH - 6, 11);
    g_progress_bar = lv_obj_create(scr_card_switch);
    lv_obj_remove_style_all(g_progress_bar);
    lv_obj_set_pos(g_progress_bar, 5, 38);
    lv_obj_set_size(g_progress_bar, 0, 7);
    lv_obj_set_style_bg_color(g_progress_bar, COLOR_FG, 0);
    lv_obj_set_style_bg_opa(g_progress_bar, LV_OPA_COVER, 0);

    g_progress_text = ui_label_create_at(scr_card_switch, 4, 51, "");
}

/* Tiny text on a background box so it stays readable over any splash image. */
static void splash_tag_create(lv_obj_t *parent, const char *text, lv_align_t align) {
    lv_obj_t *label = ui_label_create(parent, text);
    lv_obj_set_style_text_font(label, &tiny_font, 0);
    lv_obj_set_style_text_color(label, COLOR_FG, 0);
    lv_obj_set_style_bg_color(label, COLOR_BG, 0);
    lv_obj_set_style_bg_opa(label, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_left(label, 1, 0);
    lv_obj_set_style_pad_ver(label, 1, 0);
    lv_obj_align(label, align, 0, -1);
}

static void create_splash(void) {
    // Create the splash screen object
    scr_splash = ui_scr_create();

    // Create an lv_img_dsc_t for the buffer
    static const lv_img_dsc_t splash_img_dsc = {
        .header.always_zero = 0,
        .header.w = 128,
        .header.h = 64,
        .data_size =  sizeof(splash_img),
        .header.cf = LV_IMG_CF_INDEXED_1BIT,
        .data = splash_img,
    };

    // Add the image to the splash screen
    splash_image = lv_img_create(scr_splash);
    lv_img_set_src(splash_image, &splash_img_dsc);
    lv_obj_center(splash_image);

    lv_obj_add_event_cb(scr_splash, evt_scr_main, LV_EVENT_ALL, NULL);

    /* Build info drawn over the boot splash only: the version in the bottom right
     * (nightly builds add the commit; left out on a custom splash image) and a "D"
     * in the bottom left for debug builds. */
    splash_version = lv_obj_create(scr_splash);
    lv_obj_remove_style_all(splash_version);
    lv_obj_set_size(splash_version, LV_PCT(100), LV_PCT(100));
    lv_obj_clear_flag(splash_version, LV_OBJ_FLAG_SCROLLABLE);

    static char version[48];
    if (strcmp(sd2psx_version, "nightly") == 0 || strcmp(sd2psx_version, "None") == 0)
        snprintf(version, sizeof(version), "%s %s", sd2psx_version, sd2psx_commit);
    else
        snprintf(version, sizeof(version), "%s", sd2psx_version);
    if (!custom_boot_splash_available)
        splash_tag_create(splash_version, version, LV_ALIGN_BOTTOM_RIGHT);
#ifdef DEBUG_USB_UART
    splash_tag_create(splash_version, "D", LV_ALIGN_BOTTOM_LEFT);
#endif
}

/* The splash screen is reused for game images and USB storage; drop the build info once
 * the boot splash is over. */
static void remove_splash_version(void) {
    if (splash_version) {
        lv_obj_del(splash_version);
        splash_version = NULL;
    }
}

void gui_usb_storage(bool enabled) {
    if (usb_screen == enabled)
        return;
    usb_screen = enabled;
    gui_menu_refresh_modes();
    input_flush();
    if (enabled) {
        remove_splash_version();
        usb_nav_hidden = lv_obj_has_flag(g_navbar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(g_navbar, LV_OBJ_FLAG_HIDDEN);
        splash_load_usb();
        lv_img_cache_invalidate_src(lv_img_get_src(splash_image));
        lv_obj_invalidate(splash_image);
        lv_scr_load(scr_splash);
        oled_update_last_action_time();
        lv_refr_now(NULL);
    } else {
        if (!usb_nav_hidden) lv_obj_clear_flag(g_navbar, LV_OBJ_FLAG_HIDDEN);
        wait_button_release = true;
        ui_state = UI_STATE_MAIN;
        refresh_gui = true;
        ui_goto_screen(scr_main);
    }
}

#if WITH_MX4SIO
static void evt_scr_mx4sio(lv_event_t *event) {
    if (event->code != LV_EVENT_KEY)
        return;
    uint32_t key = lv_event_get_key(event);
    if (key == INPUT_KEY_ENTER) {
        lv_label_set_text_static(mx4sio_message, "Returning...");
        settings_set_mx4sio(false);
        lv_event_stop_bubbling(event);
    } else if (key == INPUT_KEY_MENU || (event->current_target == scr_mx4sio_menu && key == INPUT_KEY_BACK)) {
        ui_goto_screen(event->current_target == scr_mx4sio ? scr_mx4sio_menu : scr_mx4sio);
        lv_event_stop_bubbling(event);
    }
    time_screen = time_us_64();
}

static void create_mx4sio_screen(void) {
    scr_mx4sio = ui_scr_create();
    lv_obj_add_event_cb(scr_mx4sio, evt_scr_mx4sio, LV_EVENT_ALL, NULL);
    const int status_y = (MAIN_HEADER_HEIGHT - STATUS_ICON_HEIGHT) / 2;
    mx4sio_size_lbl = ui_label_create_at(scr_mx4sio, 3, status_y, "");
    lv_obj_set_style_text_font(mx4sio_size_lbl, &status_font, 0);
    lv_obj_t *console = ui_label_create(scr_mx4sio, ICON_PS2);
    lv_obj_set_style_text_font(console, &status_font, 0);
    lv_obj_align(console, LV_ALIGN_TOP_RIGHT, -2, status_y);
    lv_obj_t *read = ui_panel(scr_mx4sio, 1, MAIN_HEADER_HEIGHT, 62, 28);
    lv_obj_t *write = ui_panel(scr_mx4sio, 65, MAIN_HEADER_HEIGHT, 62, 28);
    ui_panel_label(read, 3, "Read");
    ui_panel_label(write, 3, "Write");
    mx4sio_read_lbl = ui_panel_label(read, 14, "0");
    mx4sio_write_lbl = ui_panel_label(write, 14, "0");
    mx4sio_read_indicator = ui_indicator(scr_mx4sio, 3, MAIN_HEADER_HEIGHT + 3);
    mx4sio_write_indicator = ui_indicator(scr_mx4sio, 67, MAIN_HEADER_HEIGHT + 3);
    mx4sio_message = ui_label_create_at(scr_mx4sio, 2, 44, "MX4SIO Mode");
    lv_obj_set_width(mx4sio_message, DISPLAY_WIDTH - 4);
    lv_label_set_long_mode(mx4sio_message, LV_LABEL_LONG_SCROLL_CIRCULAR);
    ui_label_create_at(scr_mx4sio, 48, 54, "Menu");

    /* Raw SD owns the card: this menu deliberately has no card or filesystem actions. */
    scr_mx4sio_menu = ui_scr_create();
    lv_obj_add_event_cb(scr_mx4sio_menu, evt_scr_mx4sio, LV_EVENT_ALL, NULL);
    ui_band(scr_mx4sio_menu, 0, "MX4SIO Menu");
    ui_label_create_at(scr_mx4sio_menu, 2, 19, "Hold R to exit");
    ui_label_create_at(scr_mx4sio_menu, 2, 33, "Hold L: Back");
    ui_label_create_at(scr_mx4sio_menu, 48, 54, "Menu");
}

void gui_mx4sio_status(uint32_t sectors, uint32_t blocks_read, uint32_t blocks_written,
                       uint32_t write_errors) {
    mx4sio_sectors = sectors;
    mx4sio_blocks_read = blocks_read;
    mx4sio_blocks_written = blocks_written;
    mx4sio_write_errors = write_errors;
}

/* One sector is 512 bytes; divide first so large cards cannot overflow. */
static void ui_label_set_sectors(lv_obj_t *label, const char *prefix, uint32_t sectors) {
    if (sectors < 2u) {
        lv_label_set_text_fmt(label, "%s%luB", prefix, (unsigned long)sectors * 512u);
        return;
    }

    uint32_t scale = 2u;
    const char *unit = "KB";
    if (sectors >= 1024u * 2048u) {
        scale = 1024u * 2048u;
        unit = "GB";
    } else if (sectors >= 2048u) {
        scale = 2048u;
        unit = "MB";
    }
    const unsigned long whole = sectors / scale;
    if (whole >= 100)
        lv_label_set_text_fmt(label, "%s%lu%s", prefix, whole, unit);
    else
        lv_label_set_text_fmt(label, "%s%lu.%lu%s", prefix, whole,
                              (unsigned long)(sectors % scale * 10u / scale), unit);
}

static void update_mx4sio_screen(bool force) {
    static uint64_t last_update;
    static uint32_t shown_sectors, shown_read, shown_written, shown_write_errors;
    uint64_t now = time_us_64();
    if (!force && now - last_update < 250 * 1000)
        return;
    last_update = now;
    bool reading = mx4sio_blocks_read != shown_read;
    bool writing = mx4sio_blocks_written != shown_written;
    ui_set_visible(mx4sio_read_indicator, reading && !force);
    ui_set_visible(mx4sio_write_indicator, writing && !force);
    if (reading || writing)
        oled_update_last_action_time();
    if (!force && !reading && !writing && mx4sio_sectors == shown_sectors &&
        mx4sio_write_errors == shown_write_errors)
        return;
    ui_label_set_sectors(mx4sio_size_lbl, ICON_SD " ", mx4sio_sectors);
    ui_label_set_sectors(mx4sio_read_lbl, "", mx4sio_blocks_read);
    ui_label_set_sectors(mx4sio_write_lbl, "", mx4sio_blocks_written);
    if (mx4sio_write_errors)
        lv_label_set_text_fmt(mx4sio_message, "Write errors: %lu", (unsigned long)mx4sio_write_errors);
    else
        lv_label_set_text_static(mx4sio_message, "MX4SIO Mode");
    shown_sectors = mx4sio_sectors;
    shown_read = mx4sio_blocks_read;
    shown_written = mx4sio_blocks_written;
    shown_write_errors = mx4sio_write_errors;
}

void gui_mx4sio(bool active) {
    if (mx4sio_active == active)
        return;
    mx4sio_active = active;
    input_flush();
    wait_button_release = true;
    if (active) {
        remove_splash_version();
        mx4sio_force_update = true;
        ui_goto_screen(scr_mx4sio);
    } else {
        ui_state = UI_STATE_MAIN;
        refresh_gui = true;
        gui_menu_refresh_modes();
        ui_goto_screen(scr_main);
    }
    oled_update_last_action_time();
}
#endif

static void create_ui(void) {
    lv_style_init(&style_inv);
    lv_style_set_bg_opa(&style_inv, LV_OPA_COVER);
    lv_style_set_bg_color(&style_inv, COLOR_FG);
    lv_style_set_border_color(&style_inv, COLOR_BG);
    lv_style_set_line_color(&style_inv, COLOR_BG);
    lv_style_set_arc_color(&style_inv, COLOR_BG);
    lv_style_set_text_color(&style_inv, COLOR_BG);
    lv_style_set_outline_color(&style_inv, COLOR_BG);

    create_nav();
    create_main_screen();
#if WITH_MX4SIO
    create_mx4sio_screen();
#endif
#if WITH_DEVLINK
    create_devlink_screen();
#endif
    scr_menu = ui_scr_create();
    lv_obj_add_event_cb(scr_menu, evt_scr_menu, LV_EVENT_ALL, NULL);
    gui_menu_create(scr_menu);
    create_cardswitch_screen();
    create_splash();

    /* start at the main screen */
    ui_state = UI_STATE_SPLASH;
    ui_goto_screen(scr_splash);
}

static void update_activity(void) {
    static uint64_t last_update = 0U;
    static bool write_occured = false;
    static bool visible = false;
    uint64_t time = time_us_64();
    if (ps1_mc_data_interface_write_occured() || ps2_mc_data_interface_write_occured()) {
        write_occured = true;
        oled_update_last_action_time();
    }
    if ((time - last_update) > 200 * 1000) {
        if (write_occured) {
            if (!visible) {
                lv_obj_clear_flag(g_write_indicator, LV_OBJ_FLAG_HIDDEN);
                visible = true;
            }
            last_update = time;
        } else if (visible) {
            lv_obj_add_flag(g_write_indicator, LV_OBJ_FLAG_HIDDEN);
            last_update = time;
            visible = false;
        }
        write_occured = false;
    }
}

void gui_init(void) {
    if (!lv_is_initialized()) {
        have_oled = oled_init();
        if (settings_get_display_flipped())
            input_flip();

        lv_init();

        log(LOG_INFO, "lv_init done \n");

        static lv_disp_draw_buf_t disp_buf;
        /* Eight rows at a time. The OLED driver retains the complete 1-bit frame. */
        _Static_assert(sizeof(lv_color_t) == 1, "The OLED flush uses 8-bit LVGL pixels");
        static lv_color_t draw_buf[DISPLAY_WIDTH * 8];
        lv_disp_draw_buf_init(&disp_buf, draw_buf, NULL, ARRAY_SIZE(draw_buf));

        static lv_disp_drv_t disp_drv;
        lv_disp_drv_init(&disp_drv);
        disp_drv.draw_buf = &disp_buf;
        disp_drv.flush_cb = flush_cb;
        disp_drv.hor_res = DISPLAY_WIDTH;
        disp_drv.ver_res = DISPLAY_HEIGHT;

        lv_disp_t *disp;
        disp = lv_disp_drv_register(&disp_drv);

        static lv_indev_drv_t indev_drv;
        lv_indev_drv_init(&indev_drv);
        indev_drv.type = LV_INDEV_TYPE_KEYPAD;
        indev_drv.read_cb = keypad_read;

        lv_indev_t *indev = lv_indev_drv_register(&indev_drv);
        lv_group_t *g = lv_group_create();
        lv_group_set_default(g);
        lv_indev_set_group(indev, g);

        lv_theme_t *th = ui_theme_mono_init(disp, 1, LV_FONT_DEFAULT);
        lv_disp_set_theme(disp, th);

        /* Load the splash image first: the splash screen depends on whether it is custom. */
        splash_init();
        create_ui();

        refresh_gui = false;
        installing_exploit = false;
        ui_state = UI_STATE_SPLASH;
    } else {
        refresh_gui = true;
        gui_menu_refresh_modes();
    }
}

void gui_request_refresh(void) {
    refresh_gui = true;
    gui_menu_refresh_modes();
    oled_update_last_action_time();
}

void gui_do_ps1_card_switch(void) {
    log(LOG_INFO, "switching the card now!\n");

    if (ui_state != UI_STATE_SPLASH) {
        ui_state = UI_STATE_MAIN;
    }
    time_screen = time_us_64();
    oled_update_last_action_time();
}

void gui_do_ps2_card_switch(void) {
    current_progress = 0;
    displayed_progress = -1;

    oled_update_last_action_time();

    ps2_cardman_set_progress_cb(reload_card_cb);

    if (ui_state != UI_STATE_SPLASH) {
        ui_state = UI_STATE_SWITCHING;
    }
}

void gui_task(void) {
#if WITH_MX4SIO
    if (mx4sio_active) {
        update_mx4sio_screen(mx4sio_force_update);
        mx4sio_force_update = false;
        if (!wait_button_release)
            input_update_display(g_navbar);
        gui_tick();
        return;
    }
#endif
    if (usb_screen) {
        input_flush();
        oled_update_last_action_time();
        gui_tick();
        return;
    }
    if (ui_state != UI_STATE_SPLASH)
        remove_splash_version();
    if (!wait_button_release)
        input_update_display(g_navbar);
    update_activity();

    char card_name[127];
    const char *folder_name = NULL;

    if (time_us_64() > GUI_SCREEN_IMAGE_TIMEOUT_US) {
        switch (ui_state) {
            case UI_STATE_GAME_IMG:
                ui_goto_screen(scr_splash);
                break;
            case UI_STATE_SPLASH:
                // After initial splash time - move to main screen
                ui_state = UI_STATE_MAIN;
                __attribute__((fallthrough));
            case UI_STATE_MAIN:
#if WITH_DEVLINK
                ui_goto_screen(settings_get_usb_mode(true) == USB_MODE_DEVLINK ? scr_devlink : scr_main);
#else
                ui_goto_screen(scr_main);
#endif
                break;
            case UI_STATE_SWITCHING:
                ui_goto_screen(scr_card_switch);
                update_bar();
                oled_update_last_action_time();
                break;
            case UI_STATE_MENU:
                ui_goto_screen(scr_menu);
                break;
            default:
                break;
        }
    }

    if (ui_state == UI_STATE_MAIN) {
        int mode = settings_get_mode(true);
#if WITH_DEVLINK
        if (settings_get_usb_mode(true) == USB_MODE_DEVLINK) {
            update_devlink_screen(refresh_gui);
            refresh_gui = false;
        } else
#endif
        if (mode == MODE_PS1) {
            static int displayed_card_idx = -1;
            static int displayed_card_channel = -1;
            static ps1_cardman_state_t cardman_state = PS1_CM_STATE_NORMAL;
            static char card_idx_s[8];
            static char card_channel_s[8];


            if (displayed_card_idx != ps1_cardman_get_idx() || displayed_card_channel != ps1_cardman_get_channel() || cardman_state != ps1_cardman_get_state() ||
                refresh_gui) {
                update_main_status();
                displayed_card_idx = ps1_cardman_get_idx();
                displayed_card_channel = ps1_cardman_get_channel();
                folder_name = ps1_cardman_get_folder_name();
                cardman_state = ps1_cardman_get_state();
                memset(card_name, 0, sizeof(card_name));

                switch (cardman_state) {
                    case PS1_CM_STATE_BOOT: lv_label_set_text(scr_main_idx_lbl, "BOOT"); break;
                    case PS1_CM_STATE_NAMED:
                    case PS1_CM_STATE_GAMEID: lv_label_set_text(scr_main_idx_lbl, folder_name); break;
                    case PS1_CM_STATE_NORMAL:
                    default:
                        snprintf(card_idx_s, sizeof(card_idx_s), "%d", displayed_card_idx);
                        lv_label_set_text(scr_main_idx_lbl, card_idx_s);
                        break;
                }

                snprintf(card_channel_s, sizeof(card_channel_s), "%d", displayed_card_channel);
                lv_label_set_text(scr_main_channel_lbl, card_channel_s);

                card_config_read_channel_name(folder_name,
                                                cardman_state == PS1_CM_STATE_BOOT ? "BootCard" : folder_name,
                                                card_channel_s,
                                                card_name,
                                                sizeof(card_name));
                if (!card_name[0] && cardman_state == PS1_CM_STATE_GAMEID) {
                    game_db_get_current_name(card_name);
                }
                if (!card_name[0] && cardman_state == PS1_CM_STATE_NAMED) {
                    game_db_get_game_name(folder_name, card_name);
                }

                lv_label_set_text(src_main_title_lbl, card_name);
                splash_update_current(folder_name, cardman_state == PS1_CM_STATE_BOOT ? "BootCard" : folder_name, ps1_cardman_get_channel());
                // Make sure to go back to main screen here in case we were on the splash screen due to a game image being shown, otherwise the screen won't update until the next timeout
                time_screen = time_us_64();
            }

            refresh_gui = false;
        } else if (mode == MODE_PS2) {
            static int displayed_card_idx = -1;
            static int displayed_card_channel = -1;
            static ps2_cardman_state_t cardman_state = PS2_CM_STATE_NORMAL;
            static char card_idx_s[8];
            static char card_channel_s[8];


            if (displayed_card_idx != ps2_cardman_get_idx() || displayed_card_channel != ps2_cardman_get_channel() || cardman_state != ps2_cardman_get_state() ||
                refresh_gui) {
                displayed_card_idx = ps2_cardman_get_idx();
                displayed_card_channel = ps2_cardman_get_channel();
                folder_name = ps2_cardman_get_folder_name();
                cardman_state = ps2_cardman_get_state();
                update_main_status();
                memset(card_name, 0, sizeof(card_name));

                switch (cardman_state) {
                    case PS2_CM_STATE_BOOT: lv_label_set_text(scr_main_idx_lbl, "BOOT"); break;
                    case PS2_CM_STATE_NAMED:
                    case PS2_CM_STATE_GAMEID: lv_label_set_text(scr_main_idx_lbl, folder_name); break;
                    case PS2_CM_STATE_NORMAL:
                    default:
                        snprintf(card_idx_s, sizeof(card_idx_s), "%d", displayed_card_idx);
                        lv_label_set_text(scr_main_idx_lbl, card_idx_s);
                        break;
                }

                snprintf(card_channel_s, sizeof(card_channel_s), "%d", displayed_card_channel);
                lv_label_set_text(scr_main_channel_lbl, card_channel_s);

                card_config_read_channel_name(folder_name,
                                                cardman_state == PS2_CM_STATE_BOOT ? "BootCard" : folder_name,
                                                card_channel_s,
                                                card_name,
                                                sizeof(card_name));
                if (!card_name[0] && cardman_state == PS2_CM_STATE_GAMEID) {
                    game_db_get_current_name(card_name);
                }
                if (!card_name[0] && cardman_state == PS2_CM_STATE_NAMED) {
                    game_db_get_game_name(folder_name, card_name);
                }

                lv_label_set_text(src_main_title_lbl, card_name);
                splash_update_current(folder_name, cardman_state == PS2_CM_STATE_BOOT ? "BootCard" : folder_name, ps2_cardman_get_channel());

                refresh_gui = false;
            }
        }
    }
    if (splash_game_image_available
#if WITH_DEVLINK
        && settings_get_usb_mode(true) != USB_MODE_DEVLINK
#endif
        && (ui_state == UI_STATE_MAIN)
        && (time_us_64() - time_screen > GUI_SCREEN_IMAGE_TIMEOUT_US)) {
            ui_state = UI_STATE_GAME_IMG;
    }

    gui_tick();
}
