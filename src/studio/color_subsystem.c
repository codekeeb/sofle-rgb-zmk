/*
 * SPDX-License-Identifier: MIT
 *
 * CODEKEEB: a colour for each key of each layer, over ZMK Studio's RPC.
 * Applied here at once and passed on to the right half in small pieces
 * (src/fx/key_colors.c), always the latest map of each changed layer.
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>

LOG_MODULE_DECLARE(zmk_studio, CONFIG_ZMK_STUDIO_LOG_LEVEL);

#include <zmk/behavior.h>
#include <zmk/codekeeb_key_colors.h>
#include <zmk/split/central.h>
#include <zmk/studio/rpc.h>

/* src/studio/diag_subsystem.c and oled_subsystem.c */
bool codekeeb_peripheral_connected(void);
extern struct k_work_q codekeeb_relay_q;

#define COLOR_RESPONSE(type, ...) ZMK_RPC_RESPONSE(keymap, type, __VA_ARGS__)

#define CHUNK_BYTES 6
#define CHUNKS DIV_ROUND_UP(KEY_COLORS_LEN, CHUNK_BYTES)
#define PASSES 2 /* the link has no acknowledgement: everything goes twice */
#define PACE_MS 20

BUILD_ASSERT(KEY_COLORS_LEN <= sizeof(((zmk_keymap_KeyColors *)0)->colors.bytes));

static atomic_t pending; /* layers the other half does not have yet */

static void send_cb(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(send_work, send_cb);

static void relay(uint32_t param1, uint32_t param2) {
    struct zmk_behavior_binding binding = {
        .behavior_dev = "rgbkey",
        .param1 = param1,
        .param2 = param2,
    };
    struct zmk_behavior_binding_event event = {
        .position = 0,
        .timestamp = k_uptime_get(),
    };

    zmk_split_central_invoke_behavior(0, &binding, event, true);
}

static void send_cb(struct k_work *work) {
    /* A copy, so a change half way does not mix two maps. */
    static uint8_t map[CHUNKS * CHUNK_BYTES];
    static uint8_t layer;
    static uint32_t step;

    if (step == 0) {
        atomic_val_t layers = atomic_get(&pending);

        if (layers == 0) {
            return;
        }

        layer = find_lsb_set(layers) - 1;
        atomic_and(&pending, ~BIT(layer));
        memcpy(map, codekeeb_key_colors_get(layer), KEY_COLORS_LEN);
    }

    uint32_t at = step % (CHUNKS + 1);

    if (at < CHUNKS) {
        relay(((uint32_t)layer << 24) | (at << 16) | sys_get_le16(&map[at * CHUNK_BYTES]),
              sys_get_le32(&map[at * CHUNK_BYTES + 2]));
    } else {
        relay(((uint32_t)layer << 24) | (0xffU << 16) | codekeeb_key_colors_crc(map), 0);
    }

    step = (step + 1) % ((CHUNKS + 1) * PASSES);
    k_work_schedule_for_queue(&codekeeb_relay_q, &send_work, K_MSEC(PACE_MS));
}

static zmk_studio_Response set_key_colors(const zmk_studio_Request *req) {
    const zmk_keymap_SetKeyColorsRequest *r = &req->subsystem.keymap.request_type.set_key_colors;

    if (r->layer_id >= KEY_COLORS_LAYERS || r->colors.size != KEY_COLORS_LEN) {
        return COLOR_RESPONSE(set_key_colors,
                              zmk_keymap_SetKeyColorsResponse_SET_KEY_COLORS_RESP_INVALID);
    }
    if (!codekeeb_peripheral_connected()) {
        return COLOR_RESPONSE(set_key_colors,
                              zmk_keymap_SetKeyColorsResponse_SET_KEY_COLORS_RESP_NO_HALF);
    }

    codekeeb_key_colors_set((uint8_t)r->layer_id, r->colors.bytes);
    atomic_or(&pending, BIT(r->layer_id));
    k_work_schedule_for_queue(&codekeeb_relay_q, &send_work, K_NO_WAIT);

    return COLOR_RESPONSE(set_key_colors, zmk_keymap_SetKeyColorsResponse_SET_KEY_COLORS_RESP_OK);
}

static zmk_studio_Response get_key_colors(const zmk_studio_Request *req) {
    zmk_keymap_KeyColors state = zmk_keymap_KeyColors_init_zero;
    uint32_t layer = req->subsystem.keymap.request_type.get_key_colors;

    state.layer_id = layer;
    state.max_layers = KEY_COLORS_LAYERS;
    if (layer < KEY_COLORS_LAYERS) {
        memcpy(state.colors.bytes, codekeeb_key_colors_get((uint8_t)layer), KEY_COLORS_LEN);
        state.colors.size = KEY_COLORS_LEN;
    }

    return COLOR_RESPONSE(get_key_colors, state);
}

ZMK_RPC_SUBSYSTEM_HANDLER(keymap, set_key_colors, ZMK_STUDIO_RPC_HANDLER_SECURED);
ZMK_RPC_SUBSYSTEM_HANDLER(keymap, get_key_colors, ZMK_STUDIO_RPC_HANDLER_UNSECURED);
