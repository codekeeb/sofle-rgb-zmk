/*
 * SPDX-License-Identifier: MIT
 *
 * CODEKEEB: from a noisy battery voltage to a percentage that behaves:
 * it goes down slowly, and only goes back up after charging.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

struct battery_filter {
    bool valid;      /* soc holds something */
    bool rebase;     /* just unplugged: believe the next reading */
    uint8_t soc;
    uint8_t high;    /* readings in a row clearly above soc */
    int32_t avg_mv;
    int64_t last_ms; /* time of the last reading */
};

#define BATTERY_STALE_MS (15 * 60 * 1000)
#define BATTERY_SPACED_MS (4 * 60 * 1000)
#define BATTERY_MAX_DROP 5
#define BATTERY_RISE 8
#define BATTERY_RISE_COUNT 5

static inline uint8_t battery_filter_step(struct battery_filter *f, int32_t mv, int64_t now,
                                          uint8_t (*curve)(int16_t)) {
    int64_t gap = now - f->last_ms;

    if (!f->valid || f->rebase || f->avg_mv == 0 || gap > BATTERY_STALE_MS) {
        f->avg_mv = mv;
    } else {
        f->avg_mv += (mv - f->avg_mv) / (gap >= BATTERY_SPACED_MS ? 2 : 4);
    }
    f->last_ms = now;

    uint8_t soc = curve((int16_t)f->avg_mv);

    if (!f->valid || f->rebase) {
        f->soc = soc;
        f->high = 0;
    } else if (soc < f->soc) {
        f->soc = f->soc - soc > BATTERY_MAX_DROP ? f->soc - BATTERY_MAX_DROP : soc;
        f->high = 0;
    } else if (soc > f->soc + BATTERY_RISE) {
        /* A battery does not recover by itself: if it insists, it is the
         * earlier value that was wrong. */
        if (++f->high >= BATTERY_RISE_COUNT) {
            f->soc = soc;
            f->high = 0;
        }
    } else {
        f->high = 0;
    }

    f->valid = true;
    f->rebase = false;

    return f->soc;
}
