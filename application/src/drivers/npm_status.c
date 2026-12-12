/*
 * Copyright (c) 2026 AirSpot
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * nPM1100 CHG/ERR status pins. Polled on demand: P1 has no GPIOTE enabled
 * here, and callers (battery monitor, 0x20 replies) already run periodically.
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include <drivers/npm_status.h>

LOG_MODULE_REGISTER(npm_status, CONFIG_AIRSPOT_LOG_LEVEL);

#define NPM_CHG_NODE DT_NODELABEL(npm_chg_status)
#define NPM_ERR_NODE DT_NODELABEL(npm_err_status)

#if DT_NODE_EXISTS(NPM_CHG_NODE) && DT_NODE_EXISTS(NPM_ERR_NODE)
static const struct gpio_dt_spec chg_gpio = GPIO_DT_SPEC_GET(NPM_CHG_NODE, gpios);
static const struct gpio_dt_spec err_gpio = GPIO_DT_SPEC_GET(NPM_ERR_NODE, gpios);
static bool initialized;

int npm_status_init(void)
{
  if (!gpio_is_ready_dt(&chg_gpio) || !gpio_is_ready_dt(&err_gpio)) {
    LOG_ERR("nPM status GPIO not ready");
    return -ENODEV;
  }
  /* External 330k pull-ups (R33/R8): no internal pull. */
  int ret = gpio_pin_configure_dt(&chg_gpio, GPIO_INPUT);
  if (!ret) {
    ret = gpio_pin_configure_dt(&err_gpio, GPIO_INPUT);
  }
  if (ret) {
    LOG_ERR("nPM status GPIO configure failed: %d", ret);
    return ret;
  }
  initialized = true;
  uint8_t s = npm_status_get();
  LOG_INF("nPM charger: %s%s", (s & NPM_STATUS_CHARGING) ? "CHARGING" : "not charging",
          (s & NPM_STATUS_FAULT) ? ", FAULT" : "");
  return 0;
}

static int vote(const struct gpio_dt_spec *spec)
{
  int votes = 0;
  for (int i = 0; i < 3; i++) {
    int v = gpio_pin_get_dt(spec);
    if (v < 0) {
      return v;
    }
    votes += v;
    if (i < 2) {
      k_busy_wait(50);
    }
  }
  return votes >= 2;
}

uint8_t npm_status_get(void)
{
  if (!initialized) {
    return 0;
  }
  int chg = vote(&chg_gpio);
  int err = vote(&err_gpio);
  if (chg < 0 || err < 0) {
    return 0;
  }
  return NPM_STATUS_VALID | (chg ? NPM_STATUS_CHARGING : 0) |
         (err ? NPM_STATUS_FAULT : 0);
}
#else
int npm_status_init(void) { return -ENODEV; }
uint8_t npm_status_get(void) { return 0; }
#endif
