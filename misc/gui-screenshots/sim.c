/* Renders sd2psx GUI screens on the host for the documentation.
 * gui.c is included directly so the harness can reach its static screens and state. */
#include "gui.c"

#include <stdlib.h>
#include "sim.h"

static const char *out_dir;

/* Run the GUI loop for the given time in 5 ms steps, like the firmware main loop. */
static void step(int ms) {
    for (int t = 0; t < ms; t += 5) {
        sim_clock_us += 5000;
        gui_task();
    }
}

static void key(int k) {
    sim_push_key(k);
    step(120);
}

static void keys(int k, int count) {
    while (count--)
        key(k);
}

static void shot(const char *name) {
    step(50);
    lv_obj_invalidate(lv_scr_act());
    lv_refr_now(NULL);
    char path[512];
    snprintf(path, sizeof(path), "%s/%s.pgm", out_dir, name);
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); exit(1); }
    fprintf(f, "P5\n128 64\n255\n");
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 128; ++x)
            fputc(sim_fb[y][x] ? 255 : 0, f);
    fclose(f);
    printf("%s\n", path);
}

/* Back to the main screen with the current fake state shown. */
static void main_screen(void) {
    ui_state = UI_STATE_MAIN;
    gui_request_refresh();
    step(100);
}

static void open_menu(void) {
    main_screen();
    key(INPUT_KEY_MENU);
}

static void defaults(void) {
    sim = (sim_state_t){
        .mode = MODE_PS2, .variant = PS2_VARIANT_RETAIL, .magicgate = 1,
        .card_size = 8u << 20, .card_idx = 1, .channel = 1, .card_state = PS2_CM_STATE_NORMAL,
        .folder = "Card1", .title = "",
        .cardsize_mb = 8, .contrast = 255, .display_timeout = 0, .dim_timeout = 20,
        .ps2_game_id = true, .ps1_game_id = true,
    };
    ps2_magicgate = sim.magicgate;
}

int main(int argc, char **argv) {
    out_dir = argc > 1 ? argv[1] : ".";
    defaults();
    gui_init();

#if WITH_MX4SIO
    step(GUI_SCREEN_IMAGE_TIMEOUT_US / 1000 + 100);
    open_menu();
    key(INPUT_KEY_ENTER);
    key(INPUT_KEY_NEXT); /* Boot Mode opens with the saved PS2 row focused. */
    shot("mx4sio-menu");
    key(INPUT_KEY_ENTER);
    shot("mx4sio-confirm");
    key(INPUT_KEY_ENTER);
    if (!settings_get_mx4sio()) {
        fputs("MX4SIO confirmation did not request the mode\n", stderr);
        return 1;
    }
    const uint32_t sectors = 64u * 1024u * 2048u;
    gui_mx4sio_status(sectors, 0, 0, 0);
    gui_mx4sio(true);
    shot("mx4sio-active");
    gui_mx4sio_status(sectors, 12u * 2048u, 0, 0);
    step(250);
    shot("mx4sio-reading");
    gui_mx4sio_status(sectors, 12u * 2048u, 4u * 2048u, 0);
    step(250);
    shot("mx4sio-writing");
    key(INPUT_KEY_MENU);
    shot("mx4sio-session-menu");
    return 0;
#endif

    /* Boot splash with the version, before the splash timeout. */
    step(500);
    shot("splash");
    step(GUI_SCREEN_IMAGE_TIMEOUT_US / 1000);

    /* Main screen variants. */
    sim.card_state = PS2_CM_STATE_GAMEID;
    sim.folder = "SLUS-20062";
    sim.title = "Example Game";
    main_screen();
    shot("main-ps2");

    sim.mca = true;
    sim.card_size = 16u << 20;
    sim.card_state = PS2_CM_STATE_NORMAL;
    sim.folder = "Card3";
    sim.card_idx = 3;
    sim.channel = 2;
    sim.title = "Saves";
    main_screen();
    shot("main-ps2-mca");
    sim.mca = false;

    ps2_magicgate = 0;
    sim.card_size = 8u << 20;
    sim.card_idx = 1;
    sim.channel = 1;
    sim.folder = "Card1";
    sim.title = "";
    main_screen();
    shot("main-ps2-nociv");
    ps2_magicgate = 1;

    sim.mode = MODE_PS1;
    sim.card_state = PS1_CM_STATE_NORMAL;
    sim.card_idx = 2;
    sim.folder = "Card2";
    main_screen();
    shot("main-ps1");
    sim.mode = MODE_PS2;

    /* Card loading. */
    ui_state = UI_STATE_SWITCHING;
    current_progress = 42;
    step(50);
    shot("card-loading");
    current_progress = 100;

    /* Menus: reached with the real key handling. */
    open_menu();
    shot("menu-main");
    keys(INPUT_KEY_NEXT, 6);
    shot("menu-main-scrolled");

    open_menu();
    key(INPUT_KEY_ENTER);
    shot("menu-boot-mode");

    open_menu();
    key(INPUT_KEY_NEXT);
    key(INPUT_KEY_ENTER);
    shot("menu-usb-mode");

    open_menu();
    keys(INPUT_KEY_NEXT, 3);
    key(INPUT_KEY_ENTER);
    shot("menu-ps1-settings");

    open_menu();
    keys(INPUT_KEY_NEXT, 4);
    key(INPUT_KEY_ENTER);
    shot("menu-ps2-settings");
    key(INPUT_KEY_ENTER);
    shot("menu-ps2-variant");
    key(INPUT_KEY_BACK);
    keys(INPUT_KEY_NEXT, 3);
    key(INPUT_KEY_ENTER);
    shot("menu-civ");
    key(INPUT_KEY_ENTER);
    shot("menu-civ-done");
    key(INPUT_KEY_BACK);
    key(INPUT_KEY_NEXT);
    key(INPUT_KEY_ENTER);
    shot("menu-ps2-size");

    open_menu();
    keys(INPUT_KEY_NEXT, 5);
    key(INPUT_KEY_ENTER);
    shot("menu-display");
    keys(INPUT_KEY_NEXT, 2);
    key(INPUT_KEY_ENTER);
    shot("menu-display-contrast");

    /* Reset Splash, with a custom splash installed. */
    custom_boot_splash_available = true;
    open_menu();
    keys(INPUT_KEY_NEXT, 5);
    key(INPUT_KEY_ENTER);
    keys(INPUT_KEY_NEXT, 2); /* Display reopens on Contrast, the row last opened */
    key(INPUT_KEY_ENTER);
    shot("menu-display-reset-splash");

    open_menu();
    keys(INPUT_KEY_NEXT, 6);
    key(INPUT_KEY_ENTER);
    shot("menu-info");

    /* USB mass storage screen. */
    main_screen();
    gui_usb_storage(true);
    shot("usb-storage");
    return 0;
}
