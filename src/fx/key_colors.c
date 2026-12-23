/*
 * SPDX-License-Identifier: MIT
 *
 * CODEKEEB: a colour for each key of each layer. Both halves keep the
 * whole map and paint their own keys. While a layer has colours of its
 * own they replace the built-in tint of that layer (layer_color.c); keys
 * without one keep showing the effect.
 *
 * The colours follow the brightness of the effect and go off with it, but
 * not its hue: a red key stays red.
 *
 * The left half passes the map on with the `rgbkey` split behavior:
 *
 *   data    param1 = layer << 24 | chunk << 16 | b1 << 8 | b0
 *           param2 = b5..b2
 *   commit  param1 = layer << 24 | 0xff << 16 | CRC-16
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/byteorder.h>

#include <drivers/behavior.h>
#include <drivers/rgb_fx.h>

#include <zmk/behavior.h>
#include <zmk/codekeeb_key_colors.h>
#include <zmk/rgb_fx.h>
#include <zmk/rgb_fx_control_group.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define RGB_DEV DEVICE_DT_GET(DT_CHOSEN(zmk_rgb_fx))
#define SAVE_MS 3000

BUILD_ASSERT(KEY_COLORS_KEYS == 60 || KEY_COLORS_KEYS == 42, "which half is each key on?");

static uint8_t maps[KEY_COLORS_LAYERS][KEY_COLORS_LEN];
static bool used[KEY_COLORS_LAYERS];
static atomic_t unsaved;

/* key-pixels also gives a pixel for the keys of the OTHER half. */
static bool is_mine(size_t pos) {
    bool right;

#if KEY_COLORS_KEYS == 60 /* Sofle: 42 and 43 are the encoders */
    right = pos < 42 ? pos % 12 >= 6 : pos < 50 ? pos != 42 : pos >= 55;
#else /* Corne */
    right = pos < 36 ? pos % 12 >= 6 : pos >= 39;
#endif

    return right != IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL);
}

static struct zmk_color_rgb to_rgb(uint8_t color, float scale) {
    struct zmk_color_rgb rgb = {0};

    if (color == 1) {
        return rgb;
    }

    struct zmk_color_hsl hsl = {.h = 0, .s = 0, .l = 80};

    if (color >= 3) {
        hsl.h = ((uint32_t)(color - 3) * 360 / 252 + 360 - zmk_rgb_fx_hue_offset) % 360;
        hsl.s = 100;
        hsl.l = 50;
    }

    zmk_hsl_to_rgb(&hsl, &rgb);
    rgb.r *= scale;
    rgb.g *= scale;
    rgb.b *= scale;

    return rgb;
}

bool codekeeb_key_colors_apply(uint8_t layer, struct rgb_fx_pixel *pixels, size_t num_pixels) {
    if (layer >= KEY_COLORS_LAYERS || !used[layer]) {
        return false;
    }

    float scale = zmk_rgb_fx_control_scale(RGB_DEV);

    if (scale <= 0.0f) {
        return true; /* the lighting is off */
    }

    uint64_t keys = 0;

    for (size_t pos = 0; pos < KEY_COLORS_KEYS; pos++) {
        if (!is_mine(pos)) {
            continue;
        }

        size_t px = zmk_rgb_fx_get_pixel_by_key_position(pos);

        if (px >= num_pixels || px >= 64) {
            continue;
        }

        keys |= BIT64(px);
        if (maps[layer][pos] != 0) {
            pixels[px].value = to_rgb(maps[layer][pos], scale);
        }
    }

    uint8_t rest = maps[layer][KEY_COLORS_KEYS];

    for (size_t px = 0; rest != 0 && px < num_pixels && px < 64; px++) {
        if (!(keys & BIT64(px))) {
            pixels[px].value = to_rgb(rest, scale);
        }
    }

    return true;
}

const uint8_t *codekeeb_key_colors_get(uint8_t layer) {
    return layer < KEY_COLORS_LAYERS ? maps[layer] : NULL;
}

static void refresh_used(uint8_t layer) {
    bool any = false;

    for (size_t i = 0; i < KEY_COLORS_LEN; i++) {
        any = any || maps[layer][i] != 0;
    }
    used[layer] = any;
}

#if IS_ENABLED(CONFIG_SETTINGS)
static void save_cb(struct k_work *work) {
    atomic_val_t layers = atomic_clear(&unsaved);

    for (uint8_t layer = 0; layer < KEY_COLORS_LAYERS; layer++) {
        char key[] = "ckcolor/0";

        if (!(layers & BIT(layer))) {
            continue;
        }

        key[sizeof(key) - 2] = '0' + layer;
        if (used[layer]) {
            settings_save_one(key, maps[layer], KEY_COLORS_LEN);
        } else {
            settings_delete(key);
        }
    }
}

static K_WORK_DELAYABLE_DEFINE(save_work, save_cb);

static int colors_settings_set(const char *name, size_t len, settings_read_cb read_cb,
                               void *cb_arg) {
    uint8_t layer = name[0] - '0';

    if (layer >= KEY_COLORS_LAYERS || name[1] != '\0') {
        return -ENOENT;
    }
    if (len != KEY_COLORS_LEN) {
        return -EINVAL;
    }

    int rc = read_cb(cb_arg, maps[layer], KEY_COLORS_LEN);

    refresh_used(layer);

    return rc < 0 ? rc : 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(ckcolor, "ckcolor", NULL, colors_settings_set, NULL, NULL);
#endif /* IS_ENABLED(CONFIG_SETTINGS) */

int codekeeb_key_colors_set(uint8_t layer, const uint8_t *colors) {
    if (layer >= KEY_COLORS_LAYERS) {
        return -EINVAL;
    }

    if (memcmp(maps[layer], colors, KEY_COLORS_LEN) == 0) {
        return 0;
    }

    memcpy(maps[layer], colors, KEY_COLORS_LEN);
    refresh_used(layer);
    zmk_rgb_fx_request_frames(1);

#if IS_ENABLED(CONFIG_SETTINGS)
    /* Painting sends many maps in a row: one write for all of them. */
    atomic_or(&unsaved, BIT(layer));
    k_work_reschedule(&save_work, K_MSEC(SAVE_MS));
#endif

    return 0;
}

/* ---- behavior rgbkey: the map arrives at the right half ---- */

#define DT_DRV_COMPAT zmk_behavior_rgb_fx_keys

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

#define CHUNK_BYTES 6

static uint8_t incoming[DIV_ROUND_UP(KEY_COLORS_LEN, CHUNK_BYTES) * CHUNK_BYTES];

static int on_keymap_binding_pressed(struct zmk_behavior_binding *binding,
                                     struct zmk_behavior_binding_event event) {
    uint8_t layer = binding->param1 >> 24;
    uint8_t chunk = binding->param1 >> 16;

    if (chunk == 0xff) {
        if (codekeeb_key_colors_crc(incoming) == (binding->param1 & 0xffff)) {
            codekeeb_key_colors_set(layer, incoming);
        } else {
            LOG_WRN("key colors: bad CRC");
        }
    } else if ((chunk + 1) * CHUNK_BYTES <= sizeof(incoming)) {
        sys_put_le16(binding->param1 & 0xffff, &incoming[chunk * CHUNK_BYTES]);
        sys_put_le32(binding->param2, &incoming[chunk * CHUNK_BYTES + 2]);
    }

    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_keymap_binding_released(struct zmk_behavior_binding *binding,
                                      struct zmk_behavior_binding_event event) {
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api behavior_rgb_fx_keys_driver_api = {
    .binding_pressed = on_keymap_binding_pressed,
    .binding_released = on_keymap_binding_released,
};

BEHAVIOR_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, POST_KERNEL,
                        CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &behavior_rgb_fx_keys_driver_api);

#endif /* DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) */
