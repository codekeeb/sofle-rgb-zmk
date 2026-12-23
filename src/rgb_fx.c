/*
 * Copyright (c) 2024 Kuba Birecki
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT zmk_rgb_fx

#include <stdlib.h>
#include <string.h>
#include <math.h>

#include <zephyr/device.h>
#include <zephyr/drivers/led_strip.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <drivers/rgb_fx.h>
#include <drivers/ext_power.h>

#include <zmk/rgb_fx.h>
#include <zmk/event_manager.h>
#include <zmk/events/activity_state_changed.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define PHANDLE_TO_DEVICE(node_id, prop, idx) DEVICE_DT_GET(DT_PHANDLE_BY_IDX(node_id, prop, idx)),

#define PHANDLE_TO_PIXEL(node_id, prop, idx)                                                       \
    {                                                                                              \
        .position_x = DT_PHA_BY_IDX(node_id, prop, idx, position_x),                               \
        .position_y = DT_PHA_BY_IDX(node_id, prop, idx, position_y),                               \
    },

/**
 * LED Driver device pointers.
 */
static const struct device *drivers[] = {DT_INST_FOREACH_PROP_ELEM(0, drivers, PHANDLE_TO_DEVICE)};

/**
 * Size of the LED driver device pointers array.
 */
static const size_t drivers_size = DT_INST_PROP_LEN(0, drivers);

/**
 * Array containing the number of LEDs handled by each device.
 */
static const size_t pixels_per_driver[] = DT_INST_PROP(0, chain_lengths);

/**
 * Pointer to the root effect
 */
static const struct device *fx_root = DEVICE_DT_GET(DT_CHOSEN(zmk_rgb_fx));

/**
 * Pixel configuration.
 */
static struct rgb_fx_pixel pixels[] = {DT_INST_FOREACH_PROP_ELEM(0, pixels, PHANDLE_TO_PIXEL)};

/**
 * Size of the pixels array.
 */
static const size_t pixels_size = DT_INST_PROP_LEN(0, pixels);

/**
 * Buffer for RGB values ready to be sent to the drivers.
 */
static struct led_rgb px_buffer[DT_INST_PROP_LEN(0, pixels)];

/**
 * Counter for effect animation frames that have been requested but have yet to be executed.
 */
static uint32_t fx_timer_countdown = 0;

/* Global speed: scales the animation tick period. Step 2 = 1x.
 * All effects advance per-frame, so changing the frame rate
 * speeds them up/slows them down equally. */
static const uint16_t fx_speed_period_ms[] = {
    (1000 / CONFIG_ZMK_RGB_FX_FPS) * 4, /* 0: 0.25x */
    (1000 / CONFIG_ZMK_RGB_FX_FPS) * 2, /* 1: 0.5x  */
    (1000 / CONFIG_ZMK_RGB_FX_FPS),     /* 2: 1x    */
    (1000 / CONFIG_ZMK_RGB_FX_FPS) / 2, /* 3: 2x    */
    (1000 / CONFIG_ZMK_RGB_FX_FPS) / 4, /* 4: 4x    */
};

static uint8_t fx_speed_step = 2;

uint8_t zmk_rgb_fx_speed_get(void) { return fx_speed_step; }

void zmk_rgb_fx_speed_set(uint8_t step) {
    if (step >= ARRAY_SIZE(fx_speed_period_ms)) {
        step = 2;
    }

    fx_speed_step = step;
}

static uint8_t fx_rotation = 0;

uint8_t zmk_rgb_fx_rotation_get(void) { return fx_rotation; }

void zmk_rgb_fx_rotation_set(uint8_t quarter_turns) { fx_rotation = quarter_turns & 0x3; }

/**
 * Conditional implementation of zmk_rgb_fx_get_pixel_by_key_position
 * if key-pixels is set.
 */
/* Upstream had a typo here (key_position) that voided key-pixels. */
#if DT_INST_NODE_HAS_PROP(0, key_pixels)
static const uint8_t pixels_by_key_position[] = DT_INST_PROP(0, key_pixels);

size_t zmk_rgb_fx_get_pixel_by_key_position(size_t key_position) {
    return pixels_by_key_position[key_position];
}
#endif

#if defined(CONFIG_ZMK_RGB_FX_PIXEL_DISTANCE) && (CONFIG_ZMK_RGB_FX_PIXEL_DISTANCE == 1)

/**
 * Lookup table for distance between any two pixels.
 *
 * The values are stored as a triangular matrix which cuts the space requirement roughly in half.
 */
static uint8_t
    pixel_distance[((DT_INST_PROP_LEN(0, pixels) + 1) * DT_INST_PROP_LEN(0, pixels)) / 2];

uint8_t zmk_rgb_fx_get_pixel_distance(size_t pixel_idx, size_t other_pixel_idx) {
    if (pixel_idx < other_pixel_idx) {
        return zmk_rgb_fx_get_pixel_distance(other_pixel_idx, pixel_idx);
    }

    return pixel_distance[(((pixel_idx + 1) * pixel_idx) >> 1) + other_pixel_idx];
}

#endif

/* CODEKEEB: who may write to the strip. A frame that finds it taken is not
 * waited for (that would hold up the keys): it stays in px_buffer and
 * whoever has the strip sends it at the end. */
static K_SEM_DEFINE(strip_sem, 1, 1);
static atomic_t strip_dirty;

static void strip_write(struct led_rgb *buffer) {
    size_t pixels_updated = 0;

    for (size_t i = 0; i < drivers_size; ++i) {
        int rc = led_strip_update_rgb(drivers[i], &buffer[pixels_updated], pixels_per_driver[i]);

        if (rc != 0) {
            LOG_ERR("led_strip_update_rgb failed: %d", rc);
        }

        pixels_updated += pixels_per_driver[i];
    }
}

static void strip_show(void) {
    atomic_set(&strip_dirty, 1);

    while (atomic_get(&strip_dirty) && k_sem_take(&strip_sem, K_NO_WAIT) == 0) {
        atomic_clear(&strip_dirty);
        strip_write(px_buffer);
        k_sem_give(&strip_sem);
    }
}

bool zmk_rgb_fx_is_lit(void) {
    uint32_t sum = 0;

    for (size_t i = 0; i < pixels_size; ++i) {
        sum += px_buffer[i].r + px_buffer[i].g + px_buffer[i].b;
    }

    /* Two channels at full, some 20 mA: less than that does not show. */
    return sum > 2 * 255;
}

void zmk_rgb_fx_dark_begin(void) {
    static struct led_rgb dark[DT_INST_PROP_LEN(0, pixels)];

    k_sem_take(&strip_sem, K_FOREVER);
    memset(dark, 0, sizeof(dark));
    strip_write(dark);
}

void zmk_rgb_fx_dark_end(void) {
    k_sem_give(&strip_sem);
    strip_show();
}

static void zmk_rgb_fx_tick(struct k_work *work) {
    static uint32_t tick_count = 0;

    rgb_fx_render_frame(fx_root, &pixels[0], pixels_size);

    /* Per-layer tint (lower/raise), overwrites the whole frame. */
    zmk_rgb_fx_layer_color_apply(&pixels[0], pixels_size);

    for (size_t i = 0; i < pixels_size; ++i) {
        zmk_rgb_to_led_rgb(&pixels[i].value, &px_buffer[i]);

        // Reset values for the next cycle
        pixels[i].value.r = 0;
        pixels[i].value.g = 0;
        pixels[i].value.b = 0;
    }

#ifdef CONFIG_ZMK_USB_LOGGING
    /* DEBUG: for the first 3 seconds, solid red bypassing the effect
     * pipeline entirely. */
    if (tick_count < 90) {
        for (size_t i = 0; i < pixels_size; ++i) {
            px_buffer[i].r = 60;
            px_buffer[i].g = 0;
            px_buffer[i].b = 0;
        }
    }
#endif

    strip_show();

    if (tick_count < 5 || tick_count % 300 == 0) {
        int ext = -1;
#if DT_HAS_COMPAT_STATUS_OKAY(zmk_ext_power_generic)
        const struct device *ext_power = DEVICE_DT_GET(DT_INST(0, zmk_ext_power_generic));
        if (device_is_ready(ext_power)) {
            ext = ext_power_get(ext_power);
        }
#endif
        LOG_INF("fx tick %u: px0=(%d,%d,%d) px14=(%d,%d,%d) ext_power=%d", tick_count,
                px_buffer[0].r, px_buffer[0].g, px_buffer[0].b, px_buffer[14].r, px_buffer[14].g,
                px_buffer[14].b, ext);
#ifdef CONFIG_SOC_NRF52840
        /* DEPURACION: registros reales del SPIM3 (base 0x4002F000).
         * PSEL: bit31=1 means "disconnected"; low bits = pin number. */
        LOG_INF("SPIM3 ENABLE=%08x PSEL.SCK=%08x PSEL.MOSI=%08x FREQ=%08x ready=%d",
                *(volatile uint32_t *)0x4002F500, *(volatile uint32_t *)0x4002F508,
                *(volatile uint32_t *)0x4002F50C, *(volatile uint32_t *)0x4002F524,
                (int)device_is_ready(drivers[0]));
#endif
    }
    tick_count++;
}

K_WORK_DEFINE(animation_work, zmk_rgb_fx_tick);

static void zmk_rgb_fx_tick_handler(struct k_timer *timer) {
    if (--fx_timer_countdown == 0) {
        k_timer_stop(timer);
    }

    k_work_submit(&animation_work);
}

K_TIMER_DEFINE(animation_tick, zmk_rgb_fx_tick_handler, NULL);

void zmk_rgb_fx_request_frames(uint32_t frames) {
    if (frames <= fx_timer_countdown) {
        return;
    }

    if (fx_timer_countdown == 0) {
        uint16_t period = fx_speed_period_ms[fx_speed_step];
        k_timer_start(&animation_tick, K_MSEC(period), K_MSEC(period));
    }

    fx_timer_countdown = frames;
}

/* Physically turn off the strip (black frame). */
static void zmk_rgb_fx_blank(void) {
    memset(px_buffer, 0, sizeof(px_buffer));

    strip_show();
}

static int zmk_rgb_fx_on_activity_state_changed(const zmk_event_t *event) {
    const struct zmk_activity_state_changed *activity_state_event;

    if ((activity_state_event = as_zmk_activity_state_changed(event)) == NULL) {
        // Event not supported.
        return -ENOTSUP;
    }

    switch (activity_state_event->state) {
    case ZMK_ACTIVITY_ACTIVE:
        rgb_fx_start(fx_root);
        zmk_rgb_fx_request_frames(1);
        return 0;
    /* Auto-off: on IDLE (CONFIG_ZMK_IDLE_TIMEOUT idle) the effects stop
     * and the strip turns off; ACTIVE revives them. */
    case ZMK_ACTIVITY_IDLE:
    case ZMK_ACTIVITY_SLEEP:
        rgb_fx_stop(fx_root);
        k_timer_stop(&animation_tick);
        fx_timer_countdown = 0;
        zmk_rgb_fx_blank();
        return 0;
    default:
        return 0;
    }
}

static int zmk_rgb_fx_init() {
/* Upstream left this block commented out (and under the old config name),
 * leaving the distance table zeroed: the ripple lit everything at once. */
#if defined(CONFIG_ZMK_RGB_FX_PIXEL_DISTANCE) && (CONFIG_ZMK_RGB_FX_PIXEL_DISTANCE == 1)
    // Prefill the pixel distance lookup table
    int k = 0;
    for (size_t i = 0; i < pixels_size; ++i) {
        for (size_t j = 0; j <= i; ++j) {
            // Distances are normalized to fit inside 0-255 range to fit inside uint8_t
            // for better space efficiency
            pixel_distance[k++] = sqrt(pow(pixels[i].position_x - pixels[j].position_x, 2) +
                                       pow(pixels[i].position_y - pixels[j].position_y, 2)) *
                                  255 / 360;
        }
    }
#endif

    LOG_INF("ZMK RGB FX Ready");

    rgb_fx_start(fx_root);

    return 0;
}

SYS_INIT(zmk_rgb_fx_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

ZMK_LISTENER(amk_rgb_fx, zmk_rgb_fx_on_activity_state_changed);
ZMK_SUBSCRIPTION(amk_rgb_fx, zmk_activity_state_changed);
