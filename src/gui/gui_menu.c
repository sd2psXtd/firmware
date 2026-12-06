#include "gui_menu.h"

#include <stdio.h>
#include <string.h>

#include "config.h"
#include "gui.h"
#include "input.h"
#include "oled.h"
#include "sd.h"
#include "settings.h"
#include "splash.h"
#include "ui_menu.h"
#include "version/version.h"

#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))

static lv_obj_t *scr_menu, *menu, *main_page;
static lv_obj_t *lbl_ps1_autoboot, *lbl_ps1_game_id, *lbl_ps1_controllercombo,
    *lbl_ps2_autoboot, *lbl_ps2_cardsize, *lbl_ps2_variant, *lbl_ps2_game_id,
    *contrast_lbl, *lbl_mode, *lbl_scrn_flip, *lbl_usb_mode, *lbl_tap_action, *lbl_devlink_bus;

/* Display timers ("Auto off", "Dim after"): delays in seconds, 0 = off. */
typedef struct {
    const char *title;
    const uint8_t *choices;
    size_t choice_count;
    uint8_t (*get)(void);
    void (*set)(uint8_t);
    lv_obj_t *summary_lbl;
} display_timer_t;

static const uint8_t auto_off_delays[] = {0, 5, 15, 30, 60, 120};
static const uint8_t dim_delays[] = {0, 10, 20, 60};
static display_timer_t auto_off_timer = {
    "Auto off", auto_off_delays, sizeof(auto_off_delays), settings_get_display_timeout, settings_set_display_timeout, NULL,
};
static display_timer_t dim_timer = {
    "Dim after", dim_delays, sizeof(dim_delays), settings_get_display_dim_timeout, settings_set_display_dim_timeout, NULL,
};
/* The timer whose option page is currently built. */
static display_timer_t *active_timer;

static const uint8_t cardsize_options[] = {1, 2, 4, 8, 16, 32, 64, 128};

static const struct {
    int variant;
    const char *label;
} variant_options[] = {
    {PS2_VARIANT_RETAIL, "Retail"},
    {PS2_VARIANT_PROTO, "Proto"},
    {PS2_VARIANT_COH, "Arcade"},
    {PS2_VARIANT_SC2, "Conquest"},
};

#ifdef DEBUG_USB_UART
static lv_obj_t *vcomh_lbl;
static const struct {
    uint8_t value;
    const char *summary;
    const char *label;
} vcomh_options[] = {
    {0x00, "00h", "0.65 x VCC"},
    {0x20, "20h", "0.77 x VCC"},
    {0x30, "30h", "0.83 x VCC"},
};
#endif

#define CONTRAST_OPTIONS 10U

/* Only one option submenu can own rows at a time. */
static lv_obj_t *option_page;
static lv_obj_t *option_labels[CONTRAST_OPTIONS];

typedef struct {
    lv_obj_t *page;
    void (*build)(lv_obj_t *page);
} option_menu_t;

static option_menu_t mode_menu, devlink_bus_menu, usb_mode_menu, variant_menu, auto_off_menu, dim_menu, contrast_menu, cardsize_menu;
#ifdef DEBUG_USB_UART
static option_menu_t vcomh_menu;
#endif

static void evt_menu_page(lv_event_t *event);
static void restore_mode_page(void);
static lv_obj_t *devlink_confirm_page;
static void link_option_page(lv_obj_t *row, option_menu_t *option, const char *title, void (*build)(lv_obj_t *));

/* create a navigatable UI menu container, so that the item (label) inside can be selected and clicked */
static lv_obj_t *ui_menu_cont_create_nav(lv_obj_t *parent) {
    lv_obj_t *cont = ui_menu_cont_create(parent);
    lv_obj_add_flag(cont, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_group_add_obj(lv_group_get_default(), cont);
    return cont;
}

static lv_obj_t *ui_menu_subpage_create(lv_obj_t *menu, const char *title) {
    lv_obj_t *page = ui_menu_page_create(menu, title);
    lv_obj_add_flag(page, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_set_scroll_dir(page, LV_DIR_VER);
    lv_group_add_obj(lv_group_get_default(), page);
    lv_obj_add_event_cb(page, evt_menu_page, LV_EVENT_ALL, page);
    return page;
}

static lv_obj_t *ui_label_create(lv_obj_t *parent, const char *text) {
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, text);
    return label;
}

static lv_obj_t *ui_label_create_grow(lv_obj_t *parent, const char *text) {
    lv_obj_t *label = ui_label_create(parent, text);
    lv_obj_set_flex_grow(label, 1);
    return label;
}

static void scrollable_label(lv_event_t *event) {
    if (event->code == LV_EVENT_FOCUSED)
        lv_label_set_long_mode(event->user_data, LV_LABEL_LONG_SCROLL);
    else
        lv_label_set_long_mode(event->user_data, LV_LABEL_LONG_CLIP);
}

static void ui_make_scrollable(lv_obj_t *cont, lv_obj_t *label) {
    lv_label_set_long_mode(label, LV_LABEL_LONG_CLIP);
    lv_obj_add_event_cb(cont, scrollable_label, LV_EVENT_FOCUSED, label);
    lv_obj_add_event_cb(cont, scrollable_label, LV_EVENT_DEFOCUSED, label);
}

static lv_obj_t *ui_label_create_grow_scroll(lv_obj_t *parent, const char *text) {
    lv_obj_t *label = ui_label_create_grow(parent, text);
    ui_make_scrollable(parent, label);
    return label;
}

/* A row with a title on the left and its value on the right; returns the value label.
 * The title clips (and scrolls while focused) so a long value never wraps the row. */
static lv_obj_t *create_value_row(lv_obj_t *page, const char *title, const char *value) {
    lv_obj_t *cont = ui_menu_cont_create_nav(page);
    ui_label_create_grow_scroll(cont, title);
    return ui_label_create(cont, value);
}

/* Read-only row whose value may be long: the title keeps its width and the value
 * clips, scrolling while focused. */
static void create_info_row(lv_obj_t *page, const char *title, const char *value) {
    lv_obj_t *cont = ui_menu_cont_create_nav(page);
    ui_label_create(cont, title);
    lv_obj_t *label = ui_label_create_grow(cont, value);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_RIGHT, 0);
    ui_make_scrollable(cont, label);
}

static const char *yes_no(bool value) {
    return value ? "Yes" : "No";
}

static const char *tap_action_summary(void) {
    return settings_get_tap_switches_card() ? "Card" : "Chan";
}

/* Make the cursor start on this row when its page is opened. */
static void focus_on_open(lv_obj_t *page, lv_obj_t *row) {
    ((ui_menu_page_t *)page)->selected_item = (uint8_t)lv_obj_get_index(row);
}

static lv_obj_t *create_option(lv_obj_t *page, const char *text, lv_event_cb_t callback, intptr_t value) {
    lv_obj_t *row = ui_menu_cont_create_nav(page);
    lv_obj_add_event_cb(row, callback, LV_EVENT_CLICKED, (void *)value);
    return ui_label_create_grow(row, text);
}

/* An option row marked with '>' when it is the current value, which also gets the cursor. */
static lv_obj_t *create_choice(lv_obj_t *page, const char *text, bool selected, lv_event_cb_t callback,
                               intptr_t value) {
    char label[20];
    snprintf(label, sizeof(label), "%c %s", selected ? '>' : ' ', text);
    lv_obj_t *lbl = create_option(page, label, callback, value);
    if (selected)
        focus_on_open(page, lv_obj_get_parent(lbl));
    return lbl;
}

static void update_timer_summary(const display_timer_t *timer) {
    uint8_t value = timer->get();
    char text[8];
    if (value == 0)
        lv_label_set_text(timer->summary_lbl, "Off");
    else {
        snprintf(text, sizeof(text), "%us", value);
        lv_label_set_text(timer->summary_lbl, text);
    }
}

static uint8_t contrast_value(size_t index) {
    return (uint8_t)(255U * (index + 1U) / CONTRAST_OPTIONS);
}

static void update_contrast_summary(void) {
    uint8_t value = settings_get_display_contrast();
    for (size_t i = 0; i < CONTRAST_OPTIONS; ++i) {
        if (contrast_value(i) == value) {
            char text[8];
            snprintf(text, sizeof(text), "%u%%", (unsigned)(i + 1U) * 10U);
            lv_label_set_text(contrast_lbl, text);
            break;
        }
    }
}

#ifdef DEBUG_USB_UART
static void update_vcomh_summary(void) {
    uint8_t value = settings_get_display_vcomh();
    for (size_t i = 0; i < ARRAY_SIZE(vcomh_options); ++i) {
        if (vcomh_options[i].value == value) {
            lv_label_set_text(vcomh_lbl, vcomh_options[i].summary);
            break;
        }
    }
}
#endif

static void cardsize_text(char *text, size_t size, uint8_t value) {
    snprintf(text, size, "%u MB%s", value, value <= 8 ? "" : "*");
}

static void update_cardsize_summary(void) {
    char text[10];
    cardsize_text(text, sizeof(text), settings_get_ps2_cardsize());
    lv_label_set_text(lbl_ps2_cardsize, text);
}

static const char *mode_summary(void) {
    switch (settings_get_mode(false)) {
        case MODE_DEVLINK: return "DevLink";
        case MODE_PS2: return "PS2";
        default: return "PS1";
    }
}

static const char *usb_mode_summary(void) {
    if (settings_get_mode(true) == MODE_DEVLINK)
        return "DevLink";
    return settings_get_mca_enabled() ? "PS3" : "Normal";
}

static const char *variant_summary(void) {
    int variant = settings_get_ps2_variant();
    for (size_t i = 0; i < ARRAY_SIZE(variant_options); ++i)
        if (variant_options[i].variant == variant)
            return variant_options[i].label;
    return "";
}

static void update_contrast_options(void) {
    uint8_t value = settings_get_display_contrast();
    for (size_t i = 0; i < CONTRAST_OPTIONS; ++i) {
        char text[8];
        snprintf(text, sizeof(text), "%c %u%%", contrast_value(i) == value ? '>' : ' ',
                 (unsigned)(i + 1U) * 10U);
        lv_label_set_text(option_labels[i], text);
    }
}

#ifdef DEBUG_USB_UART
static void update_vcomh_options(void) {
    uint8_t value = settings_get_display_vcomh();
    for (size_t i = 0; i < ARRAY_SIZE(vcomh_options); ++i) {
        char text[16];
        snprintf(text, sizeof(text), "%c %s", vcomh_options[i].value == value ? '>' : ' ',
                 vcomh_options[i].label);
        lv_label_set_text(option_labels[i], text);
    }
}
#endif

static void evt_menu_page(lv_event_t *event) {
    if (event->code == LV_EVENT_KEY) {
        lv_obj_t *page = event->user_data;
        uint32_t key = lv_indev_get_key(lv_indev_get_act());
        lv_obj_t *cur = lv_group_get_focused(lv_group_get_default());
        if (!cur || lv_obj_get_parent(cur) != page)
            return;
        uint32_t idx = lv_obj_get_index(cur);
        uint32_t count = lv_obj_get_child_cnt(page);
        if (key == INPUT_KEY_NEXT || key == INPUT_KEY_PREV) {
            lv_obj_t *row = key == INPUT_KEY_NEXT
                ? ui_menu_find_next_focusable(page, (idx + 1) % count)
                : ui_menu_find_prev_focusable(page, (idx + count - 1) % count);
            lv_group_focus_obj(row);
            if (key == INPUT_KEY_NEXT && lv_obj_get_index(row) <= idx)
                lv_obj_scroll_to_y(page, 0, LV_ANIM_OFF);
            lv_obj_scroll_to_view(row, LV_ANIM_OFF);
            lv_event_stop_bubbling(event);
        } else if (key == INPUT_KEY_ENTER) {
            lv_event_send(cur, LV_EVENT_CLICKED, NULL);
            lv_event_stop_bubbling(event);
        } else if (key == INPUT_KEY_BACK) {
            /* going back from the root page - let it handle in evt_scr_menu */
            if (ui_menu_get_cur_main_page(menu) == main_page)
                return;
            if (page == devlink_confirm_page)
                restore_mode_page();
            ui_menu_go_back(menu);
            lv_obj_scroll_to_y(page, 0, false);  // reset scroll on the way out
            lv_event_stop_bubbling(event);
        } else if (key == INPUT_KEY_MENU) {
            lv_obj_scroll_to_y(page, 0, false);  // reset scroll on the way out
        }
    }
}

static void evt_go_back(lv_event_t *event) {
    ui_menu_go_back(menu);
    lv_event_stop_bubbling(event);
}

static void evt_screen_flip(lv_event_t *event) {
    bool current = settings_get_display_flipped();
    settings_set_display_flipped(!current);
    oled_flip(!current);
    input_flip();
    lv_label_set_text(lbl_scrn_flip, yes_no(!current));
    lv_event_stop_bubbling(event);
}

static void evt_tap_action(lv_event_t *event) {
    bool current = settings_get_tap_switches_card();
    settings_set_tap_switches_card(!current);
    lv_label_set_text(lbl_tap_action, tap_action_summary());
    lv_event_stop_bubbling(event);
}

static void evt_ps1_autoboot(lv_event_t *event) {
    bool current = settings_get_ps1_autoboot();
    settings_set_ps1_autoboot(!current);
    lv_label_set_text(lbl_ps1_autoboot, yes_no(!current));
    lv_event_stop_bubbling(event);
}

static void evt_ps1_gameid(lv_event_t *event) {
    bool current = settings_get_ps1_game_id();
    settings_set_ps1_game_id(!current);
    lv_label_set_text(lbl_ps1_game_id, yes_no(!current));
    lv_event_stop_bubbling(event);
}

static void evt_ps1_controllercombo(lv_event_t *event) {
    bool current = settings_get_ps1_controllercombo();
    settings_set_ps1_controllercombo(!current);
    lv_label_set_text(lbl_ps1_controllercombo, yes_no(!current));
    lv_event_stop_bubbling(event);
}

static void evt_ps2_autoboot(lv_event_t *event) {
    bool current = settings_get_ps2_autoboot();
    settings_set_ps2_autoboot(!current);
    lv_label_set_text(lbl_ps2_autoboot, yes_no(!current));
    lv_event_stop_bubbling(event);
}

static void evt_ps2_gameid(lv_event_t *event) {
    bool current = settings_get_ps2_game_id();
    settings_set_ps2_game_id(!current);
    lv_label_set_text(lbl_ps2_game_id, yes_no(!current));
    lv_event_stop_bubbling(event);
}

static void evt_set_ps2_cardsize(lv_event_t *event) {
    uint8_t cardsize = (uint8_t)(intptr_t)event->user_data;
    settings_set_ps2_cardsize(cardsize);

    update_cardsize_summary();
    ui_menu_go_back(menu);
}

/* A page that asks before running a one-off action and then shows its result. */
typedef struct {
    const char *(*prompt)(void); /* question shown when the page opens */
    const char *busy;            /* shown while the action runs */
    const char *(*run)(void);    /* performs the action, returns the result text */
    lv_obj_t *status, *back;
} action_page_t;

static void evt_action_open(lv_event_t *event) {
    action_page_t *action = lv_event_get_user_data(event);
    lv_label_set_text(action->status, action->prompt());
}

static void evt_action_run(lv_event_t *event) {
    action_page_t *action = lv_event_get_user_data(event);
    lv_label_set_text(action->status, action->busy);
    lv_refr_now(NULL);
    lv_label_set_text(action->status, action->run());
    lv_group_focus_obj(action->back);
}

static const char *civ_prompt(void) {
    return "Install civ.bin\nfrom SD card?";
}

static const char *splash_prompt(void) {
    return custom_boot_splash_available ? "Restore default\nsplash image?" : "Default splash\nalready in use";
}

static const char *splash_reset(void) {
    return splash_reset_default() ? "Default splash\nrestored" : "Already default";
}

static action_page_t civ_action = {civ_prompt, "Deploying...", gui_menu_deploy_civ};
static action_page_t splash_action = {splash_prompt, "Resetting...", splash_reset};

static void evt_switch_mode(lv_event_t *event) {
    uint8_t mode = (intptr_t)event->user_data;
    if (mode != settings_get_mode(false)) {
        gui_menu_select_mode(mode);
        lv_label_set_text(lbl_mode, mode_summary());
        gui_menu_refresh_usb();
    }
    ui_menu_go_back(menu);
}

static void evt_devlink_bus(lv_event_t *event) {
    settings_set_devlink_ps2((intptr_t)event->user_data != 0);
    lv_label_set_text(lbl_devlink_bus, settings_get_devlink_ps2() ? "PS2" : "PS1");
    gui_request_refresh();
    ui_menu_go_back(menu);
}

static void evt_switch_variant(lv_event_t *event) {
    int variant = (intptr_t)event->user_data;
    if (variant != settings_get_ps2_variant()) {
        gui_menu_select_variant(variant);
        lv_label_set_text(lbl_ps2_variant, variant_summary());
    }
    ui_menu_go_back(menu);
}

static void evt_set_usb_mode(lv_event_t *event) {
    settings_set_usb_mode((intptr_t)event->user_data);
    gui_mca_mode_changed();
    ui_menu_go_back(menu);
    lv_event_stop_bubbling(event);
}

static void evt_usb_storage(lv_event_t *event) {
    (void)event;
    gui_menu_start_usb_storage();
}

void gui_menu_refresh_usb(void) {
    if (lbl_usb_mode)
        lv_label_set_text(lbl_usb_mode, usb_mode_summary());
}

static void evt_set_display_timer(lv_event_t *event) {
    if (!active_timer)
        return;
    active_timer->set((uint8_t)(intptr_t)event->user_data);
    update_timer_summary(active_timer);
    ui_menu_go_back(menu);
}

/* Contrast stays open after a choice so the levels can be compared on the panel. */
static void evt_set_display_contrast(lv_event_t *event) {
    uint8_t display_contrast = (uint8_t)(intptr_t)event->user_data;
    settings_set_display_contrast(display_contrast);
    oled_set_contrast(display_contrast);
    update_contrast_summary();
    update_contrast_options();
}

#ifdef DEBUG_USB_UART
static void evt_set_display_vcomh(lv_event_t *event) {
    uint8_t display_vcomh = (uint8_t)(intptr_t)event->user_data;
    settings_set_display_vcomh(display_vcomh);
    oled_set_vcomh(display_vcomh);
    update_vcomh_summary();
    update_vcomh_options();
}
#endif

static void build_mode(lv_obj_t *page) {
    int mode = settings_get_mode(false);
    create_choice(page, "PS1", mode == MODE_PS1, evt_switch_mode, MODE_PS1);
    create_choice(page, "PS2", mode == MODE_PS2, evt_switch_mode, MODE_PS2);
    if (mode == MODE_DEVLINK) {
        create_choice(page, "DevLink", true, evt_switch_mode, MODE_DEVLINK);
    } else {
        /* DevLink replaces card emulation, so it asks first (as the USB Gecko mode does on FlipperMCE). */
        lv_obj_t *cont = ui_menu_cont_create_nav(page);
        ui_label_create_grow_scroll(cont, "DevLink");
        ui_label_create(cont, ">");
        ui_menu_set_load_page_event(menu, cont, devlink_confirm_page);
    }
}

/* The mode page is freed once it is left; rebuild it before navigating back onto it. */
static void restore_mode_page(void) {
    if (option_page != mode_menu.page) {
        gui_menu_collect();
        option_page = mode_menu.page;
        build_mode(option_page);
        ((ui_menu_page_t *)option_page)->selected_item = 2; /* the DevLink row */
    }
}

static void evt_devlink_confirm_back(lv_event_t *event) {
    restore_mode_page();
    ui_menu_go_back(menu);
    lv_event_stop_bubbling(event);
}

static void evt_devlink_confirm_switch(lv_event_t *event) {
    gui_menu_select_mode(MODE_DEVLINK);
    lv_label_set_text(lbl_mode, mode_summary());
    gui_menu_refresh_usb();
    restore_mode_page();
    ui_menu_go_back(menu); /* to Mode */
    ui_menu_go_back(menu); /* to the main menu */
    lv_event_stop_bubbling(event);
}

static void create_devlink_confirm_page(void) {
    devlink_confirm_page = ui_menu_subpage_create(menu, "DevLink?");
    static const char *const lines[] = {"Homebrew upload", "over USB.", "Card emulation", "stops."};
    for (size_t i = 0; i < ARRAY_SIZE(lines); ++i) {
        lv_obj_t *cont = ui_menu_cont_create(devlink_confirm_page);
        ui_label_create(cont, lines[i]);
    }
    lv_obj_t *cont = ui_menu_cont_create_nav(devlink_confirm_page);
    ui_label_create(cont, "Switch");
    lv_obj_add_event_cb(cont, evt_devlink_confirm_switch, LV_EVENT_CLICKED, NULL);
    cont = ui_menu_cont_create_nav(devlink_confirm_page);
    ui_label_create(cont, "Back");
    lv_obj_add_event_cb(cont, evt_devlink_confirm_back, LV_EVENT_CLICKED, NULL);
}

static void build_devlink_bus(lv_obj_t *page) {
    bool ps2 = settings_get_devlink_ps2();
    create_choice(page, "PS1", !ps2, evt_devlink_bus, false);
    create_choice(page, "PS2", ps2, evt_devlink_bus, true);
}

static void build_usb_mode(lv_obj_t *page) {
    if (settings_get_mode(true) != MODE_DEVLINK) {
        bool mca = settings_get_mca_enabled();
        create_choice(page, "Normal", !mca, evt_set_usb_mode, USB_MODE_UART);
        create_choice(page, "PS3", mca, evt_set_usb_mode, USB_MODE_MCA);
    }
    if (sd_is_initialized())
        create_choice(page, "Mass", false, evt_usb_storage, 0);
}

static void build_variant(lv_obj_t *page) {
    int variant = settings_get_ps2_variant();
    for (size_t i = 0; i < ARRAY_SIZE(variant_options); ++i)
        create_choice(page, variant_options[i].label, variant_options[i].variant == variant, evt_switch_variant,
                      variant_options[i].variant);
}

static void build_timer(lv_obj_t *page, display_timer_t *timer) {
    active_timer = timer;
    uint8_t value = timer->get();
    for (size_t i = 0; i < timer->choice_count; ++i) {
        uint8_t seconds = timer->choices[i];
        char text[8];
        if (seconds == 0)
            snprintf(text, sizeof(text), "Off");
        else
            snprintf(text, sizeof(text), "%us", seconds);
        create_choice(page, text, seconds == value, evt_set_display_timer, seconds);
    }
}

static void build_auto_off(lv_obj_t *page) { build_timer(page, &auto_off_timer); }
static void build_dim(lv_obj_t *page) { build_timer(page, &dim_timer); }

static void create_timer_row(lv_obj_t *display_page, display_timer_t *timer, option_menu_t *option,
                             void (*build)(lv_obj_t *)) {
    timer->summary_lbl = create_value_row(display_page, timer->title, NULL);
    link_option_page(lv_obj_get_parent(timer->summary_lbl), option, timer->title, build);
    update_timer_summary(timer);
}

static void build_contrast(lv_obj_t *page) {
    uint8_t value = settings_get_display_contrast();
    for (size_t i = 0; i < CONTRAST_OPTIONS; ++i) {
        option_labels[i] = create_option(page, NULL, evt_set_display_contrast, contrast_value(i));
        if (contrast_value(i) == value)
            focus_on_open(page, lv_obj_get_parent(option_labels[i]));
    }
    update_contrast_options();
}

#ifdef DEBUG_USB_UART
static void build_vcomh(lv_obj_t *page) {
    uint8_t value = settings_get_display_vcomh();
    for (size_t i = 0; i < ARRAY_SIZE(vcomh_options); ++i) {
        option_labels[i] = create_option(page, NULL, evt_set_display_vcomh, vcomh_options[i].value);
        if (vcomh_options[i].value == value)
            focus_on_open(page, lv_obj_get_parent(option_labels[i]));
    }
    update_vcomh_options();
}
#endif

static void build_cardsize(lv_obj_t *page) {
    uint8_t selected = settings_get_ps2_cardsize();
    for (size_t i = 0; i < ARRAY_SIZE(cardsize_options); ++i) {
        char text[10];
        cardsize_text(text, sizeof(text), cardsize_options[i]);
        create_choice(page, text, cardsize_options[i] == selected, evt_set_ps2_cardsize, cardsize_options[i]);
    }
}

static void clear_option_page(void) {
    lv_obj_clean(option_page);
    ((ui_menu_page_t *)option_page)->selected_item = 0;
    option_page = NULL;
    active_timer = NULL;
    memset(option_labels, 0, sizeof(option_labels));
}

void gui_menu_collect(void) {
    /* Back and menu-exit callbacks can still touch the outgoing page. */
    if (option_page && (lv_scr_act() != scr_menu || ui_menu_get_cur_main_page(menu) != option_page))
        clear_option_page();
}

static void prepare_option_page(lv_event_t *event) {
    const option_menu_t *option = lv_event_get_user_data(event);
    if (option_page == option->page)
        return;

    /* A second submenu can be opened in the same LVGL timer pass. */
    gui_menu_collect();
    option_page = option->page;
    option->build(option_page);
}

static void link_option_page(lv_obj_t *row, option_menu_t *option, const char *title, void (*build)(lv_obj_t *)) {
    option->page = ui_menu_subpage_create(menu, title);
    option->build = build;
    /* Build the rows before the navigation handler restores focus. */
    lv_obj_add_event_cb(row, prepare_option_page, LV_EVENT_CLICKED, option);
    ui_menu_set_load_page_event(menu, row, option->page);
}

static lv_obj_t *create_link_row(lv_obj_t *page, const char *title, lv_obj_t *target) {
    lv_obj_t *cont = ui_menu_cont_create_nav(page);
    ui_label_create_grow_scroll(cont, title);
    ui_label_create(cont, ">");
    ui_menu_set_load_page_event(menu, cont, target);
    return cont;
}

/* Adds a row to `page` that opens an action page with a prompt, `button` and Back. */
static void create_action_row(lv_obj_t *page, const char *title, const char *button, action_page_t *action) {
    lv_obj_t *action_page = ui_menu_subpage_create(menu, title);

    lv_obj_t *cont = ui_menu_cont_create(action_page);
    action->status = ui_label_create(cont, "");
    lv_obj_set_width(action->status, LV_PCT(100));
    lv_obj_set_style_text_align(action->status, LV_TEXT_ALIGN_CENTER, 0);

    cont = ui_menu_cont_create_nav(action_page);
    ui_label_create(cont, button);
    lv_obj_add_event_cb(cont, evt_action_run, LV_EVENT_CLICKED, action);

    action->back = ui_menu_cont_create_nav(action_page);
    ui_label_create(action->back, "Back");
    lv_obj_add_event_cb(action->back, evt_go_back, LV_EVENT_CLICKED, NULL);

    cont = create_link_row(page, title, action_page);
    lv_obj_add_event_cb(cont, evt_action_open, LV_EVENT_CLICKED, action);
}

void gui_menu_create(lv_obj_t *screen) {
    /* Menu screen accessible by pressing the menu button at main */
    scr_menu = screen;

    menu = ui_menu_create(scr_menu);
    lv_obj_add_flag(menu, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_set_size(menu, lv_disp_get_hor_res(NULL), lv_disp_get_ver_res(NULL) - 2);
    /* Page titles live in the menu's fixed header so they stay visible while a page scrolls.
     * Header plus five 10px rows fill the 62px menu exactly, so no row shows partially. */
    lv_obj_set_style_pad_bottom(ui_menu_get_main_header(menu), 3, 0);

    lv_obj_t *cont;

    /* display config */
    lv_obj_t *display_page = ui_menu_subpage_create(menu, "Display");
    {
        create_timer_row(display_page, &auto_off_timer, &auto_off_menu, build_auto_off);
        create_timer_row(display_page, &dim_timer, &dim_menu, build_dim);

        contrast_lbl = create_value_row(display_page, "Contrast", NULL);
        link_option_page(lv_obj_get_parent(contrast_lbl), &contrast_menu, "Contrast", build_contrast);
        update_contrast_summary();

#ifdef DEBUG_USB_UART
        vcomh_lbl = create_value_row(display_page, "VCOMH", NULL);
        link_option_page(lv_obj_get_parent(vcomh_lbl), &vcomh_menu, "VCOMH", build_vcomh);
        update_vcomh_summary();
#endif

        lbl_scrn_flip = create_value_row(display_page, "Flip", yes_no(settings_get_display_flipped()));
        lv_obj_add_event_cb(lv_obj_get_parent(lbl_scrn_flip), evt_screen_flip, LV_EVENT_CLICKED, NULL);

        create_action_row(display_page, "Reset Splash", "Reset", &splash_action);
    }

    /* ps1 */
    lv_obj_t *ps1_page = ui_menu_subpage_create(menu, "PS1 Settings");
    {
        lbl_ps1_autoboot = create_value_row(ps1_page, "Autoboot", yes_no(settings_get_ps1_autoboot()));
        lv_obj_add_event_cb(lv_obj_get_parent(lbl_ps1_autoboot), evt_ps1_autoboot, LV_EVENT_CLICKED, NULL);

        lbl_ps1_game_id = create_value_row(ps1_page, "Game ID", yes_no(settings_get_ps1_game_id()));
        lv_obj_add_event_cb(lv_obj_get_parent(lbl_ps1_game_id), evt_ps1_gameid, LV_EVENT_CLICKED, NULL);

        lbl_ps1_controllercombo = create_value_row(ps1_page, "Combos", yes_no(settings_get_ps1_controllercombo()));
        lv_obj_add_event_cb(lv_obj_get_parent(lbl_ps1_controllercombo), evt_ps1_controllercombo, LV_EVENT_CLICKED,
                            NULL);
    }

    /* ps2 */
    lv_obj_t *ps2_page = ui_menu_subpage_create(menu, "PS2 Settings");
    {
        lbl_ps2_variant = create_value_row(ps2_page, "Variant", variant_summary());
        link_option_page(lv_obj_get_parent(lbl_ps2_variant), &variant_menu, "Variant", build_variant);

        lbl_ps2_autoboot = create_value_row(ps2_page, "Autoboot", yes_no(settings_get_ps2_autoboot()));
        lv_obj_add_event_cb(lv_obj_get_parent(lbl_ps2_autoboot), evt_ps2_autoboot, LV_EVENT_CLICKED, NULL);

        lbl_ps2_game_id = create_value_row(ps2_page, "Game ID", yes_no(settings_get_ps2_game_id()));
        lv_obj_add_event_cb(lv_obj_get_parent(lbl_ps2_game_id), evt_ps2_gameid, LV_EVENT_CLICKED, NULL);

        create_action_row(ps2_page, "Read CIV.bin", "Deploy", &civ_action);

        lbl_ps2_cardsize = create_value_row(ps2_page, "Size", NULL);
        link_option_page(lv_obj_get_parent(lbl_ps2_cardsize), &cardsize_menu, "Default Size", build_cardsize);
        update_cardsize_summary();
    }

    /* Info submenu */
    lv_obj_t *info_page = ui_menu_subpage_create(menu, "Info");
    {
        sd_cid_t cid = sd_get_CID();
        char text[32];

        create_info_row(info_page, "Version", sd2psx_version);
        create_info_row(info_page, "Commit", sd2psx_commit);
#ifdef DEBUG_USB_UART
        create_info_row(info_page, "Debug", "Yes");
#else
        create_info_row(info_page, "Debug", "No");
#endif
        snprintf(text, sizeof(text), "%04X", cid.mid);
        create_info_row(info_page, "SD MID", text);

        snprintf(text, sizeof(text), "%02X%02X", cid.oid[0], cid.oid[1]);
        create_info_row(info_page, "SD OID", text);

        snprintf(text, sizeof(text), "%02d/%04d",
            cid.mdt_month, 2000 + ((cid.mdt_year_high << 4) | cid.mdt_year_low));
        create_info_row(info_page, "SD Date", text);
    }

    /* Main menu */
    main_page = ui_menu_subpage_create(menu, "Main Menu");
    create_devlink_confirm_page();
    {
        lbl_mode = create_value_row(main_page, "Boot Mode", mode_summary());
        link_option_page(lv_obj_get_parent(lbl_mode), &mode_menu, "Mode", build_mode);

        lbl_devlink_bus = create_value_row(main_page, "DevLink Bus", settings_get_devlink_ps2() ? "PS2" : "PS1");
        link_option_page(lv_obj_get_parent(lbl_devlink_bus), &devlink_bus_menu, "DevLink Bus", build_devlink_bus);

        lbl_usb_mode = create_value_row(main_page, "USB Mode", usb_mode_summary());
        link_option_page(lv_obj_get_parent(lbl_usb_mode), &usb_mode_menu, "USB Mode", build_usb_mode);

        lbl_tap_action = create_value_row(main_page, "Tap action", tap_action_summary());
        lv_obj_add_event_cb(lv_obj_get_parent(lbl_tap_action), evt_tap_action, LV_EVENT_CLICKED, NULL);

        create_link_row(main_page, "PS1 Settings", ps1_page);
        create_link_row(main_page, "PS2 Settings", ps2_page);
        create_link_row(main_page, "Display", display_page);
        create_link_row(main_page, "Info", info_page);
    }

    ui_menu_set_page(menu, main_page);
}


void gui_menu_reset(void) {
    ui_menu_set_page(menu, NULL);
    ui_menu_set_page(menu, main_page);
    lv_group_focus_obj(lv_obj_get_child(main_page, 0));
}
