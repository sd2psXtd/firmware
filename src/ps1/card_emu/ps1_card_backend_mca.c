#include "settings.h"
#include "ps1_card_backend_mca.h"
#include "usb/mca_protocol.h"

static void no_op(void) {}

static uint8_t card_type(void) { return 1; }

/* PS1 cards are accessed through raw AA42 transactions only. */
static const mca_card_t ps1_mca_card = {
    .type = card_type,
    .page_allowed = NULL,
};

static void startup(void) { mca_protocol_attach_card(&ps1_mca_card); }
static void shutdown(void) { mca_protocol_attach_card(NULL); }

static void finish(void) {
    mca_bridge_finish(&mca_bridge, true);
    ps1_card_active = false;
}

static uint8_t receive_first(uint8_t *byte) {
    finish();
    while (!atomic_load_explicit(&ps1_mc_exit_request, memory_order_relaxed)) {
        if (mca_bridge_begin(&mca_bridge)) {
            ps1_card_active = true;
            mca_bridge_respond(&mca_bridge, 0xff);
            ps1_mc_reset = 0;
            return mca_bridge_receive(&mca_bridge, byte) ? PS1_RECEIVE_OK : PS1_RECEIVE_RESET;
        }
    }
    return PS1_RECEIVE_EXIT;
}

static uint8_t receive(uint8_t *byte) {
    if (atomic_load_explicit(&ps1_mc_exit_request, memory_order_relaxed))
        return PS1_RECEIVE_EXIT;
    return mca_bridge_receive(&mca_bridge, byte) ? PS1_RECEIVE_OK : PS1_RECEIVE_RESET;
}

static void respond(uint8_t byte) {
    mca_bridge_respond(&mca_bridge, byte);
}

/* No /ACK line here: the adapter's host clocks the bytes, so there is no ACK
   delay to shorten. */
static void mmce_fast_ack(void) {}

static bool idle(void) {
    return settings_get_mode(true) == MODE_PS1 &&
        settings_get_mca_enabled() && mca_protocol_idle();
}

ps1_memory_card_backend_t ps1_card_backend_mca = {
    .idle = idle,
    .switch_delay = mca_protocol_switch_delay,
    .init = no_op,
    .deinit = no_op,
    .reset = no_op,
    .startup = startup,
    .shutdown = shutdown,
    .recv_cntrl = receive,
    .recv_mc = receive,
    .receive_first = receive_first,
    .respond = respond,
    .finish = finish,
    .mmce_fast_ack = mmce_fast_ack,
};
