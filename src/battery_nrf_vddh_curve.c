/*
 * SPDX-License-Identifier: MIT
 *
 * Battery sensor via the nRF52840 VDDH pin (VDDHDIV5), like the ZMK
 * zmk,battery-nrf-vddh driver, but converting mV -> % with a real LiPo
 * discharge curve (table + linear interpolation) instead of ZMK's
 * 4.20 V -> 3.45 V line, which underreports charge for most of the
 * battery's life. A LiPo's % depends only on voltage: the
 * mAh capacity does not matter.
 *
 * That curve is for a battery at rest, so:
 *  - the LEDs, which pull the voltage down, go dark for the few
 *    milliseconds a reading takes, at most once every five minutes;
 *  - with USB plugged in the pin does not see the battery at all: the
 *    last level is kept, and the screen shows the charging bolt;
 *  - the level is averaged and only rises after charging
 *    (battery_filter.h).
 */

#define DT_DRV_COMPAT codekeeb_battery_nrf_vddh_curve

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>

#include <soc.h>
#include <stdlib.h>
#include <string.h>

#include <zmk/battery.h>
#include <zmk/codekeeb_battery.h>
#include <zmk/event_manager.h>
#include <zmk/events/battery_state_changed.h>
#if IS_ENABLED(CONFIG_ZMK_RGB_FX)
#include <zmk/rgb_fx.h>
#endif

#include "battery_filter.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define VDDHDIV (5)

static const struct device *adc = DEVICE_DT_GET(DT_NODELABEL(adc));

struct vddh_curve_value {
    int16_t adc_raw;
    uint16_t millivolts;
    uint8_t state_of_charge;
};

struct vddh_curve_data {
    struct adc_channel_cfg acc;
    struct adc_sequence as;
    struct vddh_curve_value value;
    struct battery_filter filter;
    bool usb;
    int64_t usb_since;
};

/* With the LEDs on, how often they go dark for a reading. */
#define LIT_INTERVAL_MS (5 * 60 * 1000)
/* The voltage needs a moment to settle after unplugging. */
#define SETTLE_MS (20 * 1000)
/* After this long on USB it is taken as full; the first reading on
 * battery corrects it. */
#define FULL_MS (6 * 60 * 60 * 1000)

/* Survives a power-off, so switching on does not change the number. */
#define SAVED_NONE 255
#define SAVED_STEP 5
#define SAVED_TRUST 10
static uint8_t saved_soc = SAVED_NONE;
static bool saved_used;

bool codekeeb_battery_charging(void) {
    return (NRF_POWER->USBREGSTATUS & POWER_USBREGSTATUS_VBUSDETECT_Msk) != 0;
}

#if IS_ENABLED(CONFIG_SETTINGS)
static int battery_settings_set(const char *name, size_t len, settings_read_cb read_cb,
                                void *cb_arg) {
    if (strcmp(name, "soc") != 0 || len != sizeof(saved_soc)) {
        return -ENOENT;
    }

    int rc = read_cb(cb_arg, &saved_soc, sizeof(saved_soc));

    return rc < 0 ? rc : 0;
}

static bool settings_ready;

static int battery_settings_commit(void) {
    settings_ready = true;
    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(ckbatt, "ckbatt", NULL, battery_settings_set,
                               battery_settings_commit, NULL);

/* Not from the battery thread: its stack is small for a flash write. */
static void save_soc_cb(struct k_work *work) {
    settings_save_one("ckbatt/soc", &saved_soc, sizeof(saved_soc));
}

static K_WORK_DEFINE(save_soc_work, save_soc_cb);

/* The first reading may come before the saved level is loaded. */
static void wait_for_settings(void) {
    for (int i = 0; i < 60 && !settings_ready; i++) {
        k_sleep(K_MSEC(50));
    }
    settings_ready = true;
}
#endif

/* Typical discharge curve of a 1S LiPo cell at rest. Between points it
 * interpolates linearly. Source: published discharge curves (Adafruit and
 * manufacturers); the 3.9-3.7 V region is flat and holds most of the
 * capacity, which ZMK's original line ignores. */
static const struct {
    uint16_t mv;
    uint8_t pct;
} lipo_curve[] = {
    {4200, 100}, {4150, 95}, {4110, 90}, {4080, 85}, {4020, 80},
    {3980, 75},  {3950, 70}, {3910, 65}, {3870, 60}, {3850, 55},
    {3840, 50},  {3820, 45}, {3800, 40}, {3790, 35}, {3770, 30},
    {3750, 25},  {3730, 20}, {3710, 15}, {3690, 10}, {3610, 5},
    {3270, 0},
};

static uint8_t lipo_mv_to_pct(int16_t bat_mv) {
    if (bat_mv >= lipo_curve[0].mv) {
        return 100;
    }
    if (bat_mv <= lipo_curve[ARRAY_SIZE(lipo_curve) - 1].mv) {
        return 0;
    }
    for (size_t i = 1; i < ARRAY_SIZE(lipo_curve); i++) {
        if (bat_mv >= lipo_curve[i].mv) {
            const int16_t mv_hi = lipo_curve[i - 1].mv;
            const int16_t mv_lo = lipo_curve[i].mv;
            const int16_t pct_hi = lipo_curve[i - 1].pct;
            const int16_t pct_lo = lipo_curve[i].pct;
            return pct_lo + ((bat_mv - mv_lo) * (pct_hi - pct_lo)) / (mv_hi - mv_lo);
        }
    }
    return 0;
}

static int vddh_read_mv(struct vddh_curve_data *drv_data, int32_t *mv_out) {
    struct adc_sequence *as = &drv_data->as;

    /* MEDIAN OF 3 SAMPLES: a single reading may coincide with a radio or
     * LED current spike. */
    int32_t samples[3];

    for (int i = 0; i < 3; i++) {
        int rc = adc_read(adc, as);
        as->calibrate = false;

        if (rc != 0) {
            LOG_ERR("Failed to read ADC: %d", rc);
            return rc;
        }

        int32_t val = drv_data->value.adc_raw;
        rc = adc_raw_to_millivolts(adc_ref_internal(adc), drv_data->acc.gain, as->resolution, &val);
        if (rc != 0) {
            LOG_ERR("Failed to convert raw ADC to mV: %d", rc);
            return rc;
        }

        samples[i] = val;

        if (i < 2) {
            k_sleep(K_MSEC(1));
        }
    }

    int32_t lo = MIN(samples[0], samples[1]);
    int32_t hi = MAX(samples[0], samples[1]);

    *mv_out = CLAMP(samples[2], lo, hi) * VDDHDIV;

    return 0;
}

static void remember(uint8_t soc) {
#if IS_ENABLED(CONFIG_SETTINGS)
    if (saved_soc == SAVED_NONE || abs((int)saved_soc - (int)soc) >= SAVED_STEP) {
        saved_soc = soc;
        k_work_submit(&save_soc_work);
    }
#endif
}

static int vddh_curve_sample_fetch(const struct device *dev, enum sensor_channel chan) {
    if (chan != SENSOR_CHAN_GAUGE_VOLTAGE && chan != SENSOR_CHAN_GAUGE_STATE_OF_CHARGE &&
        chan != SENSOR_CHAN_ALL) {
        LOG_DBG("Selected channel is not supported: %d.", chan);
        return -ENOTSUP;
    }

    struct vddh_curve_data *drv_data = dev->data;
    struct battery_filter *filter = &drv_data->filter;

#if IS_ENABLED(CONFIG_SETTINGS)
    wait_for_settings();
#endif

    int64_t now = k_uptime_get();
    bool usb = codekeeb_battery_charging();
    int32_t mv;
    int rc;

    if (usb != drv_data->usb) {
        drv_data->usb = usb;
        drv_data->usb_since = now;
        if (!usb) {
            filter->rebase = true;
        }
    }

    if (usb) {
        if (now - drv_data->usb_since >= FULL_MS) {
            drv_data->value.state_of_charge = 100;
        } else if (filter->valid) {
            drv_data->value.state_of_charge = filter->soc;
        } else if (saved_soc <= 100) {
            drv_data->value.state_of_charge = saved_soc;
        } else {
            /* Never been on battery: nothing better to say. */
            drv_data->value.state_of_charge = 100;
        }
        return 0;
    }

    /* Just unplugged, or the LEDs are on and it was measured not long ago. */
    if (filter->valid && filter->rebase && now - drv_data->usb_since < SETTLE_MS) {
        return 0;
    }

    bool lit = false;

#if IS_ENABLED(CONFIG_ZMK_RGB_FX)
    lit = zmk_rgb_fx_is_lit();
    if (lit && filter->valid && !filter->rebase && now - filter->last_ms < LIT_INTERVAL_MS) {
        return 0;
    }
    if (lit) {
        zmk_rgb_fx_dark_begin();
        k_sleep(K_MSEC(5));
    }
#endif

    rc = vddh_read_mv(drv_data, &mv);

#if IS_ENABLED(CONFIG_ZMK_RGB_FX)
    if (lit) {
        zmk_rgb_fx_dark_end();
    }
#endif

    if (rc != 0) {
        return rc;
    }

    bool fresh = !filter->valid || filter->rebase;
    uint8_t soc = battery_filter_step(filter, mv, now, lipo_mv_to_pct);

    /* First reading since it was switched on: a small difference with the
     * last one saved is noise, not charge. */
    if (!saved_used && saved_soc <= 100) {
        if (soc > saved_soc && soc - saved_soc <= SAVED_TRUST) {
            soc = saved_soc;
            filter->soc = soc;
        }
        saved_used = true;
    } else if (fresh) {
        saved_used = true;
    }

    drv_data->value.millivolts = mv;
    drv_data->value.state_of_charge = soc;
    remember(soc);

    LOG_DBG("battery %d mV => %d%%", mv, soc);

    return 0;
}

static int vddh_curve_channel_get(const struct device *dev, enum sensor_channel chan,
                                  struct sensor_value *val_out) {
    struct vddh_curve_data const *drv_data = dev->data;

    switch (chan) {
    case SENSOR_CHAN_GAUGE_VOLTAGE:
        val_out->val1 = drv_data->value.millivolts / 1000;
        val_out->val2 = (drv_data->value.millivolts % 1000) * 1000U;
        break;

    case SENSOR_CHAN_GAUGE_STATE_OF_CHARGE:
        val_out->val1 = drv_data->value.state_of_charge;
        val_out->val2 = 0;
        break;

    default:
        return -ENOTSUP;
    }

    return 0;
}

static const struct sensor_driver_api vddh_curve_api = {
    .sample_fetch = vddh_curve_sample_fetch,
    .channel_get = vddh_curve_channel_get,
};

static int vddh_curve_init(const struct device *dev) {
    struct vddh_curve_data *drv_data = dev->data;

    if (!device_is_ready(adc)) {
        LOG_ERR("ADC device is not ready %s", adc->name);
        return -ENODEV;
    }

    drv_data->as = (struct adc_sequence){
        .channels = BIT(0),
        .buffer = &drv_data->value.adc_raw,
        .buffer_size = sizeof(drv_data->value.adc_raw),
        .oversampling = 4,
        .calibrate = true,
    };

#ifdef CONFIG_ADC_NRFX_SAADC
    drv_data->acc = (struct adc_channel_cfg){
        .gain = ADC_GAIN_1_2,
        .reference = ADC_REF_INTERNAL,
        .acquisition_time = ADC_ACQ_TIME(ADC_ACQ_TIME_MICROSECONDS, 40),
        .input_positive = SAADC_CH_PSELN_PSELN_VDDHDIV5,
    };

    drv_data->as.resolution = 12;
#else
#error Unsupported ADC
#endif

    const int rc = adc_channel_setup(adc, &drv_data->acc);
    LOG_DBG("VDDHDIV5 setup returned %d", rc);

    return rc;
}

static struct vddh_curve_data vddh_curve_data;

uint16_t codekeeb_battery_mv(void) { return vddh_curve_data.value.millivolts; }

#if !IS_ENABLED(CONFIG_ZMK_USB)
/* The right half has no USB stack to tell it that the cable came or went,
 * and its screen only redraws on a battery event. */
#define VBUS_POLL_MS 3000

static void vbus_poll_cb(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(vbus_poll_work, vbus_poll_cb);

static void vbus_poll_cb(struct k_work *work) {
    static bool last;
    bool now = codekeeb_battery_charging();

    if (now != last) {
        last = now;
        raise_zmk_battery_state_changed(
            (struct zmk_battery_state_changed){.state_of_charge = zmk_battery_state_of_charge()});
    }

    k_work_schedule(&vbus_poll_work, K_MSEC(VBUS_POLL_MS));
}

static int vbus_poll_init(void) {
    k_work_schedule(&vbus_poll_work, K_MSEC(VBUS_POLL_MS));
    return 0;
}

SYS_INIT(vbus_poll_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
#endif

DEVICE_DT_INST_DEFINE(0, &vddh_curve_init, NULL, &vddh_curve_data, NULL, POST_KERNEL,
                      CONFIG_SENSOR_INIT_PRIORITY, &vddh_curve_api);
