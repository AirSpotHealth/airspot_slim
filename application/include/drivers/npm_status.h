/*
 * Copyright (c) 2026 AirSpot
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * nPM1100 charger status (Rev3A sheet 5).
 * - CHG (P1.08, TP31): open drain, low while the battery is being charged.
 * - ERR (P0.01, TP19): open drain, low on a charger fault.
 * Both have 330k pull-ups to +3V0. Unlike the Qi CHG pin, these report the
 * real battery-charging state, not just "Qi receiver output is on".
 */

#ifndef NPM_STATUS_H
#define NPM_STATUS_H

#include <stdint.h>
#include <zephyr/sys/util.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Bits of the charge-status byte sent in 0x20/0x46 frames (payload byte 2). */
#define NPM_STATUS_CHARGING BIT(0) /* nPM CHG asserted: battery charging */
#define NPM_STATUS_FAULT    BIT(1) /* nPM ERR asserted: charger fault */
#define NPM_STATUS_VALID    BIT(7) /* Pins read OK; byte is meaningful */

int npm_status_init(void);

/* Fresh read of CHG/ERR (majority of 3 samples). Returns NPM_STATUS_* bits;
 * 0 (VALID clear) if the pins are unavailable. Safe from any thread. */
uint8_t npm_status_get(void);

#ifdef __cplusplus
}
#endif

#endif /* NPM_STATUS_H */
