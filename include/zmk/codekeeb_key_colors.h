/*
 * SPDX-License-Identifier: MIT
 *
 * CODEKEEB: a colour for each key of each layer, chosen in the web
 * configurator. See src/fx/key_colors.c.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/devicetree.h>

#define KEY_COLORS_KEYS DT_PROP_LEN(DT_INST(0, zmk_rgb_fx), key_pixels)
/* One byte per position, and one more for the LEDs under no key. */
#define KEY_COLORS_LEN (KEY_COLORS_KEYS + 1)
#define KEY_COLORS_LAYERS 8

struct rgb_fx_pixel;

/* Paints the layer's colours over the frame. False if it has none. */
bool codekeeb_key_colors_apply(uint8_t layer, struct rgb_fx_pixel *pixels, size_t num_pixels);

const uint8_t *codekeeb_key_colors_get(uint8_t layer);
int codekeeb_key_colors_set(uint8_t layer, const uint8_t *colors);

/* CRC-16 (CCITT) of a map, to check it after its trip to the other half. */
static inline uint16_t codekeeb_key_colors_crc(const uint8_t *colors) {
    uint16_t crc = 0xffff;

    for (size_t i = 0; i < KEY_COLORS_LEN; i++) {
        crc ^= (uint16_t)colors[i] << 8;
        for (int b = 0; b < 8; b++) {
            crc = (crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1;
        }
    }

    return crc;
}
