/*
 * SPDX-License-Identifier: MIT
 *
 * CODEKEEB: diagnostics and firmware update over ZMK Studio's RPC.
 *
 * get_diag         what support needs to know, in one reply. Open even
 *                  when the keyboard is locked: it reveals nothing typed.
 * enter_bootloader reboots one half into its UF2 bootloader, so nobody
 *                  has to double tap the reset button.
 * get_key_state    which switches are pressed, by position, for the key
 *                  tester. Secured, because it says what is being typed.
 *
 * Same place as the lighting requests: ZMK's CMakeLists hardcodes its
 * .proto files, so these live in the existing `keymap` subsystem.
 */

#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/reboot.h>

LOG_MODULE_DECLARE(zmk_studio, CONFIG_ZMK_STUDIO_LOG_LEVEL);

#include <string.h>

#include <soc.h>

#include <dt-bindings/zmk/reset.h>

#include <zmk/battery.h>
#include <zmk/behavior.h>
#include <zmk/ble.h>
#include <zmk/codekeeb_battery.h>
#include <zmk/endpoints.h>
#include <zmk/event_manager.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/studio/rpc.h>

#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
#include <zmk/split/central.h>
#include <zmk/split/transport/central.h>
#endif

#define DIAG_RESPONSE(type, ...) ZMK_RPC_RESPONSE(keymap, type, __VA_ARGS__)

/* ---- why the keyboard last started ---- */

static uint32_t reset_reason;

/* RESETREAS bits pile up until they are written back, so they are read
 * and cleared on every boot; otherwise an old reset would be reported
 * forever. */
static int diag_read_reset_reason(void) {
    reset_reason = NRF_POWER->RESETREAS;
    NRF_POWER->RESETREAS = reset_reason;
    return 0;
}

SYS_INIT(diag_read_reset_reason, PRE_KERNEL_1, 0);

/* ---- get_diag ---- */

bool codekeeb_peripheral_connected(void) {
#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
    STRUCT_SECTION_FOREACH(zmk_split_transport_central, transport) {
        if (transport->api->get_status == NULL) {
            continue;
        }
        if (transport->api->get_status().connections ==
            ZMK_SPLIT_TRANSPORT_CONNECTIONS_STATUS_ALL_CONNECTED) {
            return true;
        }
    }
#endif
    return false;
}

static zmk_studio_Response get_diag(const zmk_studio_Request *req) {
    zmk_keymap_DeviceDiag diag = zmk_keymap_DeviceDiag_init_zero;

    strncpy(diag.model, CONFIG_CODEKEEB_MODEL, sizeof(diag.model) - 1);
    strncpy(diag.version, CONFIG_CODEKEEB_FW_VERSION, sizeof(diag.version) - 1);
    diag.uptime_s = (uint32_t)(k_uptime_get() / 1000);
    diag.battery = zmk_battery_state_of_charge();
    diag.reset_reason = reset_reason;
    diag.battery_mv = codekeeb_battery_mv();
    diag.charging = codekeeb_battery_charging();

    diag.peripheral_connected = codekeeb_peripheral_connected();
#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING)
    uint8_t level = 0;

    /* 0 is what ZMK keeps before the first reading, not a real level. */
    if (diag.peripheral_connected &&
        zmk_split_central_get_peripheral_battery_level(0, &level) == 0 && level > 0) {
        diag.peripheral_battery_known = true;
        diag.peripheral_battery = level;
    }
#endif

    diag.output = zmk_endpoints_selected().transport == ZMK_TRANSPORT_BLE ? 1 : 0;
    diag.bt_profile = zmk_ble_active_profile_index();
    diag.bt_profile_count = ZMK_BLE_PROFILE_COUNT;
    for (uint8_t i = 0; i < ZMK_BLE_PROFILE_COUNT; i++) {
        if (!zmk_ble_profile_is_open(i)) {
            diag.bt_paired_mask |= BIT(i);
        }
        if (zmk_ble_profile_is_connected(i)) {
            diag.bt_connected_mask |= BIT(i);
        }
    }

    return DIAG_RESPONSE(get_diag, diag);
}

/* ---- enter_bootloader ---- */

/* Late enough for the reply to reach the computer. */
#define BOOTLOADER_DELAY_MS 400

static void bootloader_cb(struct k_work *work) { sys_reboot(RST_UF2); }
static K_WORK_DELAYABLE_DEFINE(bootloader_work, bootloader_cb);

static zmk_studio_Response enter_bootloader(const zmk_studio_Request *req) {
    uint32_t half = req->subsystem.keymap.request_type.enter_bootloader;

    if (half == 0) {
        k_work_schedule(&bootloader_work, K_MSEC(BOOTLOADER_DELAY_MS));
        return DIAG_RESPONSE(enter_bootloader, true);
    }

#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
    if (half == 1 && codekeeb_peripheral_connected()) {
        /* "bootload" is the node name of ZMK's own &bootloader. */
        struct zmk_behavior_binding binding = {.behavior_dev = "bootload"};
        struct zmk_behavior_binding_event event = {
            .position = 0,
            .timestamp = k_uptime_get(),
        };

        return DIAG_RESPONSE(enter_bootloader,
                             zmk_split_central_invoke_behavior(0, &binding, event, true) == 0);
    }
#endif

    return DIAG_RESPONSE(enter_bootloader, false);
}

/* ---- get_key_state ---- */

static uint32_t keys_down[2];
static uint32_t keys_seen[2];

static int diag_position_listener(const zmk_event_t *eh) {
    const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);

    if (ev != NULL && ev->position < 64) {
        uint32_t bit = BIT(ev->position % 32);
        unsigned int key = irq_lock();

        if (ev->state) {
            keys_down[ev->position / 32] |= bit;
            keys_seen[ev->position / 32] |= bit;
        } else {
            keys_down[ev->position / 32] &= ~bit;
        }
        irq_unlock(key);
    }

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(codekeeb_diag, diag_position_listener);
ZMK_SUBSCRIPTION(codekeeb_diag, zmk_position_state_changed);

static zmk_studio_Response get_key_state(const zmk_studio_Request *req) {
    zmk_keymap_KeyState state = zmk_keymap_KeyState_init_zero;
    unsigned int key = irq_lock();

    state.down_lo = keys_down[0];
    state.down_hi = keys_down[1];
    state.seen_lo = keys_seen[0];
    state.seen_hi = keys_seen[1];
    keys_seen[0] = 0;
    keys_seen[1] = 0;
    irq_unlock(key);

    return DIAG_RESPONSE(get_key_state, state);
}

ZMK_RPC_SUBSYSTEM_HANDLER(keymap, get_diag, ZMK_STUDIO_RPC_HANDLER_UNSECURED);
ZMK_RPC_SUBSYSTEM_HANDLER(keymap, enter_bootloader, ZMK_STUDIO_RPC_HANDLER_SECURED);
ZMK_RPC_SUBSYSTEM_HANDLER(keymap, get_key_state, ZMK_STUDIO_RPC_HANDLER_SECURED);
