/*
 * AirSpot Slim Firmware - Main Application
 *
 * Full-featured firmware with BLE NUS, sensor management, and data logging.
 *
 * Copyright (c) 2026 AirSpot
 * SPDX-License-Identifier: Apache-2.0
 */

#include <services/history_events.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/hwinfo.h>
#ifdef CONFIG_AIRSPOT_CHARGING_DIAGNOSTICS
#include <helpers/nrfx_reset_reason.h>
#endif
#include <zephyr/drivers/watchdog.h>
#include <services/ota_service.h>
#include <services/health_service.h>
#include <services/diagnostics.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/sys/poweroff.h>
#include <zephyr/dfu/mcuboot.h>

/* AirSpot includes */
#include <airspot/version.h>

/* Driver includes */
#include <drivers/battery.h>
#include <services/battery_monitor.h>
#include <drivers/button_driver.h>
#include <drivers/button_hold.h>
#include <drivers/led_driver.h>
#include <drivers/qi_charger.h>
#include <drivers/npm_status.h>
#include <drivers/spi_flash.h>

/* Service includes */
#include <services/ble_mode_service.h>
#include <services/ble_service.h>
#include <services/calibration_service.h>
#include <services/software_asc.h>
#include <services/data_log.h>
#include <services/factory_test.h>
#include <services/led_indicator.h>
#include <services/power_manager.h>
#include <services/protocol.h>
#include <services/sensor_manager.h>
#include <services/user_settings.h>

LOG_MODULE_REGISTER(main, CONFIG_AIRSPOT_LOG_LEVEL);

/* Board GPIO hogs initialize flash control pins before application startup.
 * Do not duplicate these pins here: P1.13 is Qi EN2 on Rev3A.
 */
BUILD_ASSERT(IS_ENABLED(CONFIG_GPIO_HOGS), "Flash WP/HOLD require GPIO hogs");
BUILD_ASSERT(DT_NODE_HAS_PROP(DT_NODELABEL(flash_wp), output_high),
             "Flash WP must be high before SPI access");
BUILD_ASSERT(DT_NODE_HAS_PROP(DT_NODELABEL(flash_hold), output_high),
             "Flash HOLD must be high before SPI access");

/* Measurement interval (milliseconds) */
#define MEASUREMENT_INTERVAL_MS 5000

/* Time increment interval (1 second) */
#define TIME_INCREMENT_INTERVAL_MS 1000

/* Timers */
static struct k_timer time_timer;

/* =============================================================================
 * Watchdog Timer - Auto-recovery from hard locks
 * =============================================================================
 */

/* WDT timeout in milliseconds
 * 5 seconds gives margin for long operations (flash erase ~100ms/sector)
 * while still providing quick recovery from actual hangs
 */
#define WDT_TIMEOUT_MS 5000

/* WDT device and channel */
static const struct device *wdt_dev;
static int wdt_channel_id = -1;
static k_tid_t watchdog_owner;

/**
 * @brief Initialize watchdog timer
 *
 * Sets up WDT with a WDT_TIMEOUT_MS (5-second) timeout. If firmware hangs and
 * doesn't call wdt_feed() within that window, the device automatically resets.
 *
 * @return 0 on success, negative errno on failure
 */
static int watchdog_init(void) {
  watchdog_owner = k_current_get();
  /* Get WDT device */
  wdt_dev = DEVICE_DT_GET_OR_NULL(DT_ALIAS(watchdog0));
  if (!wdt_dev) {
    /* Try alternate node name */
    wdt_dev = DEVICE_DT_GET_OR_NULL(DT_NODELABEL(wdt0));
  }
  if (!wdt_dev) {
    wdt_dev = DEVICE_DT_GET_OR_NULL(DT_NODELABEL(wdt));
  }

  if (!wdt_dev || !device_is_ready(wdt_dev)) {
    LOG_WRN("Watchdog device not found or not ready");
    return -ENODEV;
  }

  /* Configure WDT window */
  struct wdt_timeout_cfg wdt_config = {
      .window.min = 0,                /* No minimum wait */
      .window.max = WDT_TIMEOUT_MS,   /* 5 second timeout */
      .callback = NULL,               /* No callback, just reset */
      .flags = WDT_FLAG_RESET_SOC,    /* Reset entire SoC */
  };

  /* Install timeout configuration */
  wdt_channel_id = wdt_install_timeout(wdt_dev, &wdt_config);
  if (wdt_channel_id < 0) {
    LOG_ERR("Failed to install WDT timeout: %d", wdt_channel_id);
    return wdt_channel_id;
  }

  /* Start WDT - after this, must feed regularly! */
  int ret = wdt_setup(wdt_dev, WDT_OPT_PAUSE_HALTED_BY_DBG);
  if (ret < 0) {
    wdt_channel_id = -1;
    LOG_ERR("Failed to start WDT: %d", ret);
    return ret;
  }

  LOG_INF("Watchdog initialized: %d ms timeout", WDT_TIMEOUT_MS);
  return 0;
}

/**
 * @brief Feed the watchdog to prevent reset
 *
 * Must be called at least once every WDT_TIMEOUT_MS (5 seconds).
 * Called from main loop and during long operations.
 */
void watchdog_feed(void) {
  /* Check expiry BEFORE renewal, including keepalives from long operations.
   * A different worker can never renew the main thread's deadline. */
  uint32_t failed = health_failed();
  if (failed) { diagnostics_watchdog(failed); return; }
  if (k_current_get() == watchdog_owner) health_progress(HEALTH_MAIN, 5000);
  if (wdt_dev && wdt_channel_id >= 0) {
    wdt_feed(wdt_dev, wdt_channel_id);
  }
}

static bool battery_recovery_ready(bool charging, bool valid, uint16_t mv,
                                   int64_t *stable_since) {
  if (!charging || !valid || mv < BATTERY_RECOVER_MV) {
    *stable_since = -1;
    return false;
  }
  int64_t now = k_uptime_get();
  if (*stable_since < 0) *stable_since = now;
  return now - *stable_since >= BATTERY_RECOVER_STABLE_MS;
}

/**
 * @brief Enter low-power low-battery lockout (does not return until reboot).
 *
 * Tears down the high-drain subsystems (BLE, sensors, logging) and parks in a
 * slow poll loop that only watches the battery/charger and drives a red LED
 * indication. Once charged back above BATTERY_RECOVER_MV, performs a clean cold
 * reboot so every driver/service re-initializes from scratch.
 *
 * @param teardown true if BLE/sensors/timers are already running and must be
 *                 stopped first; false when called from the boot gate (nothing
 *                 has been started yet).
 */
static void enter_low_battery_lockout(bool teardown) {
  LOG_WRN("LOW BATTERY LOCKOUT — charge to %d mV to resume",
          BATTERY_RECOVER_MV);

  if (teardown) {
    int32_t mv = battery_read_voltage_mv();
    (void)history_event_record(mv > 0 ? (uint16_t)mv : 0, RECORD_TYPE_BATTERY_LOW);
    /* Tell the app we're entering lockout BEFORE dropping the link, so it can
     * show a "low battery — charging required" state instead of an error. */
    if (ble_service_is_connected()) {
      protocol_send_low_battery_lockout();
      k_msleep(50); /* let the notification flush before we tear down BLE */
    }
    ble_service_set_advertising_suppressed(true);
    sensor_manager_stop();
    history_events_flush();
    k_timer_stop(&time_timer);
    if (ble_service_is_connected()) {
      ble_service_disconnect();
    }
    ble_service_stop_advertising();
  }

  bool led_charging = false;
  bool led_first = true;
  int64_t recovery_since = -1;
#ifdef CONFIG_AIRSPOT_CHARGING_DIAGNOSTICS
  int64_t next_diagnostic = 0;
#endif

  while (1) {
    ota_service_poll();
    bool charging = qi_charger_is_charging();
    /* Force a fresh ADC sample; cached display voltage cannot authorize wake. */
    (void)battery_read_voltage_mv();
    uint16_t mv = 0;
    bool voltage_ok = battery_get_ota_voltage(&mv) == 0;
#ifdef CONFIG_AIRSPOT_CHARGING_DIAGNOSTICS
    if (led_first || charging != led_charging || k_uptime_get() >= next_diagnostic) {
      diagnostics_trace(DIAG_BATTERY_CONTEXT, (voltage_ok ? mv : 0U) |
          ((uint32_t)charging << 16) | (voltage_ok ? 0U : (1U << 17)) | (1U << 19));
      next_diagnostic = k_uptime_get() + 60000;
    }
#endif

    /* Update the LED only when the charge state flips, so we don't restart the
     * pattern every poll. On charger: slow red flash. Off charger: a brief red
     * fade then dark to conserve what little charge is left. */
    if (led_first || charging != led_charging) {
      if (charging) {
        led_indicator_show_charging_low_battery();
      } else {
        led_indicator_show_low_battery();
      }
      led_charging = charging;
      led_first = false;
    }

    LOG_INF("Lockout: %d mV, %s", mv, charging ? "charging" : "idle");

    /* Any charger loss, low reading or ADC failure restarts the dwell time. */
    if (battery_recovery_ready(charging, voltage_ok, mv, &recovery_since)) {
      LOG_INF("Battery recovered (%d mV) — cold reboot for clean start", mv);
      led_indicator_show_color(LED_COLOR_GREEN, 500);
      k_msleep(600);
#ifdef CONFIG_AIRSPOT_CHARGING_DIAGNOSTICS
      diagnostics_reboot_event(DIAG_REBOOT_INTENT, 1);
#endif
      sys_reboot(SYS_REBOOT_COLD); /* does not return */
    }

    watchdog_feed(); /* no-op until the WDT is initialized */
    /* The disconnected() callback re-schedules advertising ~100 ms after the
     * link drops, which can land after the teardown's stop — keep it off. */
    ble_service_stop_advertising();
    k_msleep(1000);
  }
}

/* Timer callbacks */
static void time_timer_handler(struct k_timer *timer) {
  ARG_UNUSED(timer);
  user_settings_inc_second();
}

/* Button tap/gesture detection.
 *
 * Single vs double vs 5-press are disambiguated by COUNTING short taps and
 * deferring the action until the burst settles: each completed short tap
 * (re)arms a decision timer, and when it fires (TAP_DECISION_WINDOW_MS after
 * the last tap) we act on the final count. This stops a 5-press reset from also
 * firing the single-tap status and double-tap CO2 readout on its way to 5 (the
 * old code acted on every press immediately). Taps are counted on RELEASE and
 * only when short, so a long power-off hold never counts as a tap. */
static int tap_count = 0; /* presses in the current burst */

/* Settle time after the last RELEASE before acting on a single/double tap. The
 * window is re-armed on each release, so it measures the pause BETWEEN taps
 * (release→next-press), not press→press — a press that lingers a little can't
 * fragment a deliberate multi-press burst. */
#define TAP_DECISION_WINDOW_MS  500
#define RAPID_PRESS_RESET_COUNT 5 /* presses for reset gesture (while charging) */

static void show_device_status(void) {
  /* Device-status colors (red = low battery, blue = currently connected to a
   * phone, white = not connected), sustained 5 s then off. Keyed off the LIVE
   * BLE link state, NOT the persistent "ever paired" flag — so blue means a
   * phone is connected right now, white means it isn't. */
  led_indicator_show_status(battery_is_low(), battery_is_critical(),
                            ble_service_is_connected());
}

/* Power-off gesture state. With System OFF enabled, teardown ends in GPIO
 * wake; the fallback keeps interrupt-driven button/Qi input available. */
static volatile bool soft_off_requested = false;
static volatile bool soft_off_active = false;
static volatile bool soft_on_requested = false;
static bool button_off_armed;

/* Normal gestures complete on release; longer holds remain available for recovery. */
#define SOFT_OFF_FADE_MS 1000
#define POWER_ON_HOLD_MS BUTTON_NORMAL_HOLD_MS

/* Qi charger callback — placing the device on the charger acts like a single
 * button press: show the device status. Suppressed while soft-off so the
 * device stays dark until the power-on gesture. */
static void qi_charger_callback(bool is_charging) {
  LOG_INF("Qi charger status changed: %s",
          is_charging ? "CHARGING" : "NOT CHARGING");
  if (soft_off_active) {
    return; /* stay dark while soft-off */
  }
  if (is_charging) {
    show_device_status();
  } else {
    led_indicator_stop();
  }
}

/* Double tap → CO2 readout. Flash the LAST reading's color while a fresh
 * measurement runs, then switch to the new reading's color if it changed.
 * measure_now() is synchronous (~600 ms), so get_data() returns the new
 * value right after it.
 *
 * Runs on its OWN workqueue, not the system queue: the LED flash animation
 * (led_indicator's pattern_work) lives on the system workqueue, so blocking it
 * for the ~600 ms measurement would freeze the flash mid-cycle — the readout
 * appeared as a static color instead of flashing. A dedicated queue keeps the
 * blocking measure off the system queue so the flash animates throughout. It
 * also can't run on the button queue, which must never block or rapid presses
 * would be missed mid-gesture. */
#define CO2_READOUT_FLASH_PERIOD_MS 500
#define CO2_READOUT_DURATION_MS 5000

#define CO2_READOUT_WQ_STACK_SIZE 2048
#define CO2_READOUT_WQ_PRIORITY K_PRIO_PREEMPT(9)
static K_KERNEL_STACK_DEFINE(co2_readout_wq_stack, CO2_READOUT_WQ_STACK_SIZE);
static struct k_work_q co2_readout_wq;

static void co2_readout_work_handler(struct k_work *work) {
  ARG_UNUSED(work);
  health_progress(HEALTH_READOUT, 35000);
  sensor_data_t data;

  /* Phase 1: flash the LAST reading's color for the full readout window as
   * immediate feedback while a fresh measurement is taken. */
  led_color_t last_color = LED_COLOR_WHITE;
  if (sensor_manager_get_data(&data) == 0 && data.valid) {
    last_color = led_indicator_get_co2_color(
        user_settings_apply_co2_correction(data.co2_ppm));
  }
  int64_t phase1_start = k_uptime_get();
  led_indicator_flash(last_color, CO2_READOUT_FLASH_PERIOD_MS,
                      CO2_READOUT_DURATION_MS);

  /* Take the fresh measurement (~600 ms). This handler runs on its own
   * workqueue, so the blocking measure overlaps phase 1 without stalling the
   * button queue or the system queue that animates the flash. */
  sensor_manager_measure_now();

  led_color_t new_color = LED_COLOR_WHITE;
  if (sensor_manager_get_data(&data) == 0 && data.valid) {
    uint16_t corrected = user_settings_apply_co2_correction(data.co2_ppm);
    new_color = led_indicator_get_co2_color(corrected);
    LOG_INF("Double tap: new reading CO2 %u ppm", corrected);
  }

  /* Let phase 1 (blinking the last reading) finish its full window before
   * switching, so the user sees the last reading blink for the whole 5 s and
   * then the fresh reading SOLID for the whole 5 s (the spec's 10 s
   * double-press budget). Phase 2 always runs — even when the level is
   * unchanged the user expects the fresh result to display. */
  int64_t elapsed = k_uptime_get() - phase1_start;
  if (elapsed < CO2_READOUT_DURATION_MS) {
    k_msleep(CO2_READOUT_DURATION_MS - elapsed);
  }

  /* Phase 2: fresh reading shown SOLID (steady, not blinking) for 5 s. */
  led_indicator_show_color(new_color, CO2_READOUT_DURATION_MS);
  health_progress(HEALTH_READOUT, 0);
}

static K_WORK_DEFINE(co2_readout_work, co2_readout_work_handler);

/* Fires TAP_DECISION_WINDOW_MS after the last short tap, once the burst has
 * settled, and acts on the final tap count. Runs on the system workqueue; both
 * actions are non-blocking (they hand off to led_indicator / co2_readout_wq). */
static void tap_decision_work_handler(struct k_work *work) {
  ARG_UNUSED(work);
  int count = tap_count;
  tap_count = 0;

  if (count == 1) {
    /* Single tap → device status (blue/red/white per UX spec). */
    show_device_status();
  } else if (count == 2) {
    /* Double tap → CO2 readout (own queue: the measurement blocks ~600 ms). */
    k_work_submit_to_queue(&co2_readout_wq, &co2_readout_work);
  } else {
    /* 3+ presses that didn't reach the 5-press reset (e.g. not charging, or an
     * aborted burst) → no gesture. */
    LOG_DBG("Tap burst of %d ignored (no matching gesture)", count);
  }
}

static K_WORK_DELAYABLE_DEFINE(tap_decision_work, tap_decision_work_handler);

/* Button event handler */
static void button_event_handler(button_event_t event) {
  /* Emergency input must remain available during calibration and sensor faults.
   * Runs on the button queue and never acquires a sensor/calibration mutex. */
  if (event == BUTTON_EVENT_RECOVERY_CONFIRMED) {
    LOG_WRN("Emergency hold confirmed on release: rebooting, settings preserved");
#ifdef CONFIG_AIRSPOT_CHARGING_DIAGNOSTICS
    diagnostics_reboot_event(DIAG_REBOOT_INTENT, 2);
#endif
    sys_reboot(SYS_REBOOT_COLD);
    return;
  }
  if (event == BUTTON_EVENT_RECOVERY_WARNING ||
      event == BUTTON_EVENT_RECOVERY_READY ||
      event == BUTTON_EVENT_RECOVERY_CANCELLED) {
    button_off_armed = false;
    tap_count = 0;
    k_work_cancel_delayable(&tap_decision_work);
    if (event == BUTTON_EVENT_RECOVERY_WARNING) {
      LOG_INF("Emergency hold: keep holding until white flashes, then release");
      led_indicator_flash(LED_COLOR_AMBER, 500, 5000);
    } else if (event == BUTTON_EVENT_RECOVERY_READY) {
      LOG_INF("Emergency hold ready: release within three seconds");
      led_indicator_flash(LED_COLOR_WHITE, 200, 3000);
    } else {
      LOG_INF("Emergency hold cancelled; release and press again");
      led_indicator_stop();
    }
    return;
  }
  if (event == BUTTON_EVENT_PRESSED) button_off_armed = false;
  if (calibration_service_is_active()) {
    button_off_armed = false;
    tap_count = 0;
    k_work_cancel_delayable(&tap_decision_work);
    LOG_INF("Calibration active - ignoring normal button event");
    return;
  }

  switch (event) {
  case BUTTON_EVENT_PRESSED:
    button_off_armed = false;
    if (soft_off_active) return;
    /* Count every press edge (hold duration is irrelevant — a press that
     * lingers still counts). A long hold also lands here as a single count, but
     * it never schedules a tap action: the decision timer is armed on RELEASE,
     * and a hold ends in BUTTON_EVENT_LONG_PRESS which clears the count. */
    tap_count++;

    /* 5 quick presses while on the charger → MCU reboot, fired immediately
     * on the 5th press (don't wait for the decision window). */
    if (tap_count >= RAPID_PRESS_RESET_COUNT && qi_charger_is_charging()) {
      LOG_INF("5-press reset while charging");
      k_work_cancel_delayable(&tap_decision_work);
      tap_count = 0;
      led_indicator_show_color(LED_COLOR_WHITE, 300);
      k_msleep(300);
#ifdef CONFIG_AIRSPOT_CHARGING_DIAGNOSTICS
      diagnostics_reboot_event(DIAG_REBOOT_INTENT, 3);
#endif
      sys_reboot(SYS_REBOOT_COLD);
      return;
    }
    break;

  case BUTTON_EVENT_RELEASED:
    if (button_off_armed) {
      button_off_armed = false;
      if (qi_charger_is_charging()) {
        if (soft_off_active) soft_on_requested = true;
        else soft_off_requested = true;
      }
      return;
    }
    if (soft_off_active) return;
    /* A press completed — (re)arm the single/double decision. Re-arming on
     * release means the window measures the pause between taps, so the burst
     * isn't fragmented by a press that lingers (the old bug). */
    if (tap_count > 0) {
      k_work_reschedule(&tap_decision_work, K_MSEC(TAP_DECISION_WINDOW_MS));
    }
    break;

  case BUTTON_EVENT_LONG_PRESS:
    /* A hold is not a tap: drop any pending tap decision and reset the count
     * so a stray status flash can't appear mid power-off gesture. */
    k_work_cancel_delayable(&tap_decision_work);
    tap_count = 0;
    /* Arm normal power transition; execute on release before the warning.
     * Continuing to hold must leave time for the emergency gesture. */
    if (qi_charger_is_charging()) {
      LOG_INF("Five-second hold: release for power on/off, or keep holding for recovery");
      button_off_armed = true;
    } else {
      LOG_DBG("Long press off charger - keep holding for recovery");
    }
    break;
  default:
    break;
  }
}

static void queue_co2_data(const sensor_data_t *data) {
  if (!data) return;
  /* One timestamp and all-or-nothing enqueue; diagnostics can cross BLE pages.
   * Keep the eight-byte legacy record layout and all existing type IDs. */
  struct history_event events[12];
  size_t n = 0;
#define SAMPLE(value_, type_) \
  events[n++] = (struct history_event){(uint16_t)(value_), type_}
  SAMPLE(data->sample_flags, RECORD_TYPE_SAMPLE_FLAGS);
  if (data->sample_flags & 1) {
    SAMPLE(data->raw_co2_ppm, RECORD_TYPE_RAW_CO2);
    SAMPLE(data->sensor_status, RECORD_TYPE_SAMPLE_STATUS);
  }
  if (data->valid) {
    SAMPLE(user_settings_apply_co2_correction(data->co2_ppm), RECORD_TYPE_CO2);
    SAMPLE(user_settings_get_co2_correction(), RECORD_TYPE_SAMPLE_CORRECTION);
    SAMPLE((int16_t)(data->temperature_c * 100.0f), RECORD_TYPE_SAMPLE_TEMPERATURE);
    SAMPLE(data->humidity_rh * 100.0f, RECORD_TYPE_SAMPLE_HUMIDITY);
    SAMPLE(data->pressure_hpa, RECORD_TYPE_SAMPLE_PRESSURE);
  }
  if (data->battery_mv) {
    SAMPLE(data->battery_percent, RECORD_TYPE_SAMPLE_BATTERY_PERCENT);
    SAMPLE(data->battery_mv, RECORD_TYPE_SAMPLE_BATTERY_MV);
  }
  /* 0=software disabled, 1=software enabled, 2=native paused, 3=native learning. */
  uint8_t native = user_settings_get_native_asc_mode();
  SAMPLE(native ? native + 1 : !!user_settings_get_auto_calibrate(), RECORD_TYPE_SAMPLE_ASC_MODE);
  SAMPLE(data->is_charging, RECORD_TYPE_SAMPLE_QI);
  (void)history_event_batch(events, n);
#undef SAMPLE
}

/* Pending bypass is not failed initialization. OTA still requires a valid
 * post-bypass sample before it can confirm the trial image. */
static int initial_measurement_result(int result) {
  sensor_data_t data;
  if (result && sensor_manager_get_data(&data) == 0 && !data.valid &&
      data.error_code == SENSOR_FAULT_STARTING) return 0;
  return result;
}

/* Sensor data callback - called when new measurement is available */
static void sensor_data_callback(const sensor_data_t *data) {
  if (!data) {
    return;
  }

  ota_service_observe_sample(data);

  if (!data->valid) {
    queue_co2_data(data);
    if (ble_service_is_connected()) protocol_send_realtime_co2();
    return;
  }

  /* Calibration must never accumulate a cached failed sensor reading. */
  software_asc_process_measurement(data->co2_ppm);
#if !defined(CONFIG_AIRSPOT_NATIVE_TEST_MODES)
  calibration_service_process_measurement(data->co2_ppm);
#endif

  uint16_t corrected_co2 = user_settings_apply_co2_correction(data->co2_ppm);
  queue_co2_data(data);

  LOG_INF("CO2=%uppm T=%.1f°C H=%.0f%% P=%.0fhPa Batt=%u%%%s", corrected_co2,
          (double)data->temperature_c, (double)data->humidity_rh,
          (double)data->pressure_hpa, data->battery_percent,
          data->is_charging ? " [CHG]" : "");

  /* Send CO2 data over BLE if connected */
  if (ble_service_is_connected()) {
    protocol_send_realtime_co2();
    LOG_DBG("Sent CO2 data over BLE");
  }

  /* Update battery service */
  /* Note: BAS is automatically updated via CONFIG_BT_BAS */


}

/* Called only from main, after shutdown, or on a rejected System OFF wake. */
static void enter_system_off(bool peripherals_started)
{
  const struct gpio_dt_spec wake_button = GPIO_DT_SPEC_GET(DT_ALIAS(sw0), gpios);
  const struct gpio_dt_spec qi = GPIO_DT_SPEC_GET(DT_NODELABEL(qi_chg_status), gpios);
  bool pressed = true;
  LOG_INF("System OFF: waiting for button release before arming P0.02");
  /* The off gesture ends while held. Sleeping immediately on an active SENSE
   * would wake immediately; wait on edges and only wake periodically to feed WDT. */
  for (;;) {
    watchdog_feed();
    int rc = button_driver_read_now(&pressed);
    if (rc) { LOG_ERR("Cannot read wake pin: %d", rc); sys_reboot(SYS_REBOOT_COLD); }
    if (!pressed) {
      k_msleep(20); /* Require a released debounce window before arming. */
      if (button_driver_read_now(&pressed) == 0 && !pressed) { break; }
    }
    button_driver_wait_for_change(K_SECONDS(1));
  }
  if (peripherals_started) {
    int rc = spi_flash_power_down();
    if (rc) { LOG_WRN("Flash sleep failed: %d", rc); }
  }
  led_driver_all_off();
  int rc = gpio_pin_interrupt_configure_dt(&qi, GPIO_INT_DISABLE);
  if (rc) { LOG_ERR("Cannot disable Qi interrupt: %d", rc); sys_reboot(SYS_REBOOT_COLD); }
  rc = button_driver_prepare_wakeup();
  if (rc) { LOG_ERR("Cannot prepare wake button: %d", rc); sys_reboot(SYS_REBOOT_COLD); }
  LOG_INF("Entering System OFF; wake source=P0.02 active high");
  /* No ISR may service/clear the asserted level between wake arming and OFF.
   * A press in that final window must wake us, not be lost. */
  unsigned int key = irq_lock();
  rc = gpio_pin_interrupt_configure_dt(&wake_button, GPIO_INT_LEVEL_ACTIVE);
  if (rc) {
    irq_unlock(key);
    LOG_ERR("Cannot arm System OFF wake: %d", rc);
    sys_reboot(SYS_REBOOT_COLD);
  }
  sys_poweroff();
}

/* System OFF resumes through reset/MCUboot. Qualify the existing charger + hold
 * gesture before starting BLE or sensors, so a tap cannot turn the product on. */
static void validate_system_off_wake(uint32_t hold_start)
{
  soft_off_active = true;
  /* A missing charger signal must not prevent the emergency gesture. */
  int ready = qi_charger_wait_ready(K_SECONDS(1));
  if (ready) LOG_WRN("Wake: charger unavailable; emergency hold remains available");
  unsigned cue = 0;
  for (;;) {
    watchdog_feed();
    bool pressed = false;
    if (button_driver_read_now(&pressed) != 0) break;
    uint32_t elapsed = k_uptime_get_32() - hold_start;
    if (!pressed) {
      k_msleep(20);
      if (button_driver_read_now(&pressed) != 0) break;
      if (pressed) continue;
      enum button_hold_action action = button_hold_release(
          elapsed, !ready && qi_charger_is_charging());
      led_indicator_stop();
      if (action != BUTTON_HOLD_CANCEL) {
        LOG_INF("Wake accepted on release: %s", action == BUTTON_HOLD_RECOVER ?
                "emergency (charger independent)" : "normal");
        soft_off_active = false;
        led_indicator_ramp(LED_COLOR_WHITE, 0, 100, 500, NULL);
        return;
      }
      break;
    }
    if (elapsed >= BUTTON_RECOVERY_EXPIRED_MS) break;
    if (elapsed >= BUTTON_RECOVERY_READY_MS && cue < 3) {
      cue = 3;
      LOG_INF("Emergency wake ready: release within three seconds");
      led_indicator_flash(LED_COLOR_WHITE, 200, 3000);
    } else if (elapsed >= BUTTON_RECOVERY_WARNING_MS && cue < 2) {
      cue = 2;
      led_indicator_flash(LED_COLOR_AMBER, 500, 5000);
    } else if (elapsed >= POWER_ON_HOLD_MS && cue < 1 &&
               !ready && qi_charger_is_charging()) {
      cue = 1;
      led_indicator_show_color(LED_COLOR_WHITE, 500);
    }
    k_msleep(20);
  }
  LOG_INF("Wake cancelled; release and press again");
  led_indicator_stop();
  enter_system_off(false);
}

/* Factory reset is the only path that physically disconnects the battery.
 * Settings/calibration/history are already committed before main enters here. */
static void enter_factory_off(void) {
  soft_off_active = true;
  sensor_manager_stop();
  k_timer_stop(&time_timer);
  ble_service_set_advertising_suppressed(true);
  if (ble_service_is_connected()) ble_service_disconnect();
  led_indicator_stop();
  led_driver_all_off();
  /* If the pad/button changed during erase, wait for removal/release. */
  for (;;) {
    watchdog_feed();
    if (!power_manager_prepare_factory_off()) {
      k_msleep(500); /* Allow input/VBUS capacitance to discharge. */
      watchdog_feed();
      int rc = power_manager_cut_battery();
      LOG_ERR("Factory reset power-off not completed: %d; retrying", rc);
      led_indicator_show_color(LED_COLOR_RED, 200);
    }
    k_msleep(500);
  }
}

static void enter_soft_off(void) {
  LOG_INF("Entering soft power-off");
  soft_off_active = true;

  /* Real fade-out (spec: "light fades off when turning off"). Software-PWM ramp
   * — the gpio-leds can't dim otherwise. Feed the watchdog first: the ramp
   * busy-waits for ~1 s and teardown follows, all under the 5 s WDT window. */
  watchdog_feed();
  led_indicator_ramp(LED_COLOR_WHITE, 100, 0, SOFT_OFF_FADE_MS, NULL);
  led_driver_all_off();

  /* Tear down the high-drain subsystems (same set as the battery lockout). */
  sensor_manager_stop();
  history_events_flush();
  k_timer_stop(&time_timer);
  /* Block advertising BEFORE disconnecting: otherwise the disconnect callback
   * re-advertises within ~100 ms and the phone reconnects in the race window
   * (observed: link back up 13 ms after our disconnect). With advertising
   * suppressed the disconnect is final until the power-on cold reboot. */
  ble_service_set_advertising_suppressed(true);
  if (ble_service_is_connected()) {
    ble_service_disconnect();
  }

  if (IS_ENABLED(CONFIG_AIRSPOT_POWER_OFF_ENABLED)) {
    enter_system_off(true);
  }

  /* Software fallback uses the same release-confirmed button events. */
  while (!soft_on_requested) {
    ota_service_poll();
    watchdog_feed();
    k_msleep(50);
  }

  LOG_INF("Power ON — cold reboot for clean start");
#ifdef CONFIG_AIRSPOT_CHARGING_DIAGNOSTICS
  diagnostics_reboot_event(DIAG_REBOOT_INTENT, 4);
#endif
  sys_reboot(SYS_REBOOT_COLD); /* does not return */
}

/* Store CO2 data to flash */
static void store_co2_data(void) {
  (void)history_events_process();
}

/**
 * First-run indicator on P2.09 / P2.08 / P2.06 (see overlay + PIN_ASSIGNMENTS.md).
 */
static void boot_early_led_pulse(void) {
  const struct device *gpio2 = DEVICE_DT_GET(DT_NODELABEL(gpio2));

  for (int i = 0; i < 200; i++) {
    if (device_is_ready(gpio2)) {
      break;
    }
    k_msleep(10);
  }

  if (!device_is_ready(gpio2)) {
    return;
  }

  static const uint8_t led_pins[] = {9, 8, 6};
  for (size_t i = 0; i < ARRAY_SIZE(led_pins); i++) {
    gpio_pin_configure(gpio2, led_pins[i], GPIO_OUTPUT_INACTIVE);
  }

  for (int round = 0; round < 2; round++) {
    for (size_t i = 0; i < ARRAY_SIZE(led_pins); i++) {
      gpio_pin_set(gpio2, led_pins[i], 1);
      k_msleep(80);
      gpio_pin_set(gpio2, led_pins[i], 0);
      k_msleep(80);
    }
  }
}

static void boot_wait_for_console(void) {
#if defined(CONFIG_UART_CONSOLE)
  const struct device *console = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));

  for (int i = 0; i < 100; i++) {
    if (device_is_ready(console)) {
      return;
    }
    k_msleep(10);
  }
#endif
}

/* First failing subsystem + errno are retained; later failures stay in RTT. */
static bool startup_check(uint16_t subsystem, int rc) {
  diagnostics_trace(DIAG_BOOT_STAGE, ((uint32_t)subsystem << 16) |
      ((uint32_t)(rc < 0 ? -rc : rc) & 0xffff));
  if (rc) diagnostics_record(DIAG_STARTUP_FAILED,
      ((uint32_t)subsystem << 16) | ((uint32_t)(rc < 0 ? -rc : rc) & 0xffff));
  return rc == 0;
}

int main(void) {
  int ret;
  bool startup_healthy = true;
  /* Sensor failures remain visible, but verified runtime recovery may satisfy
   * OTA sensor checks. Failures in other startup services remain blocking. */
  bool sensor_startup_healthy = true;
  uint32_t initial_reset_cause = 0;
  hwinfo_get_reset_cause(&initial_reset_cause);
#ifdef CONFIG_AIRSPOT_CHARGING_DIAGNOSTICS
  diagnostics_trace_boot(initial_reset_cause, nrfx_reset_reason_get());
#endif
  ota_service_init();
  ret = watchdog_init();
  startup_healthy &= startup_check(1, ret);
  if (ret) LOG_ERR("Watchdog unavailable: %d; trial confirmation disabled", ret);
#ifdef CONFIG_AIRSPOT_CHARGING_DIAGNOSTICS
  /* The settings subsystem serializes initialization/load/save internally.
   * Start before the battery gate so lockout/recovery also has durable logs. */
  diagnostics_init(initial_reset_cause);
#endif
  uint32_t wake_hold_start = k_uptime_get_32();
  history_events_boot(initial_reset_cause);
  bool waking_from_off = IS_ENABLED(CONFIG_AIRSPOT_POWER_OFF_ENABLED) &&
                        (initial_reset_cause & RESET_LOW_POWER_WAKE) &&
                        boot_is_img_confirmed();

  if (!waking_from_off) { boot_early_led_pulse(); }
  boot_wait_for_console();

  /* Boot banner */
  printk("\n\n");
  printk("========================================\n");
  printk("AirSpot Slim Firmware v%s\n", AIRSPOT_FIRMWARE_VERSION_STRING);
#if defined(CONFIG_UART_CONSOLE)
  printk("Logs: UART P1.02 TX @ 115200 (airspot logs uart)\n");
#elif defined(CONFIG_RTT_CONSOLE)
  printk("Logs: SEGGER RTT over SWD\n");
#endif
  printk("========================================\n");

  LOG_INF("========================================");
  LOG_INF("AirSpot Slim Firmware v%s", AIRSPOT_FIRMWARE_VERSION_STRING);
  LOG_INF("========================================");

  /* Save reset flags before clearing. The Nordic backend does not identify
   * brownout separately; zero/unspecified must not be labelled as brownout. */
  {
    uint32_t reset_cause = 0;
    if (hwinfo_get_reset_cause(&reset_cause) == 0) {
      LOG_INF("Reset cause: 0x%08X%s%s%s%s%s%s", reset_cause,
              (reset_cause & RESET_POR) ? " POR" : "",
              (reset_cause & RESET_BROWNOUT) ? " BROWNOUT" : "",
              (reset_cause & RESET_WATCHDOG) ? " WATCHDOG" : "",
              (reset_cause & RESET_SOFTWARE) ? " SOFTWARE" : "",
              (reset_cause & RESET_PIN) ? " PIN" : "",
              (reset_cause & RESET_LOW_POWER_WAKE) ? " LOWPOWER_WAKE" : "");
      hwinfo_clear_reset_cause();
    }
  }

  /*
   * ========================================
   * Driver Initialization
   * ========================================
   */

  /* Initialize LED driver */
  ret = led_driver_init();
  startup_healthy &= startup_check(2, ret);
  if (ret) {
    LOG_ERR("LED driver init failed: %d", ret);
  } else {
    LOG_INF("LED driver initialized");
#ifdef CONFIG_AIRSPOT_BOOT_LED_SELFTEST
    /* Boot LED color sweep — factory-test builds only. Normal devices boot
     * silently (UX rule: never light up without a reason). */
    led_driver_startup_sequence();
#endif
  }

  /* Initialize button driver */
  ret = button_driver_init();
  startup_healthy &= startup_check(3, ret);
  if (ret) {
    LOG_ERR("Button driver init failed: %d", ret);
  } else {
    LOG_INF("Button driver initialized");
    /* Register gestures after the wake gate; a held wake button is baseline. */
  }

  /* Initialize Battery driver */
  ret = battery_init();
  startup_healthy &= startup_check(4, ret);
  if (ret) {
    LOG_ERR("Battery init failed: %d", ret);
  } else {
    LOG_INF("Battery driver initialized");
  }

  /* Initialize Qi Charger driver */
  ret = qi_charger_init();
  startup_healthy &= startup_check(5, ret);
  if (ret) {
    LOG_ERR("Qi charger init failed: %d", ret);
  } else {
    LOG_INF("Qi charger driver initialized");
  }

  /* nPM1100 CHG/ERR: reporting only, never part of startup health. */
  ret = npm_status_init();
  if (ret) {
    LOG_WRN("nPM status init failed: %d", ret);
  }

  /* Initialize LED indicator service */
  ret = led_indicator_init();
  startup_healthy &= startup_check(6, ret);
  if (ret) {
    LOG_ERR("LED indicator init failed: %d", ret);
  } else {
    LOG_INF("LED indicator service initialized");
  }

  if (waking_from_off) {
    validate_system_off_wake(wake_hold_start);
  }
  button_driver_register_callback(button_event_handler);

  /* Dedicated workqueue for the double-tap CO2 readout so its blocking ~600 ms
   * measurement never stalls the system workqueue (LED flash animation). */
  k_work_queue_init(&co2_readout_wq);
  k_work_queue_start(&co2_readout_wq, co2_readout_wq_stack,
                     K_KERNEL_STACK_SIZEOF(co2_readout_wq_stack),
                     CO2_READOUT_WQ_PRIORITY, NULL);
  k_thread_name_set(&co2_readout_wq.thread, "co2_readout_wq");

  /*
   * ========================================
   * Boot-time Low-Battery Gate
   * ========================================
   *
   * If the pack is already below the lockout threshold, do NOT bring up BLE or
   * the sensors — that current draw is exactly what browns out a near-empty
   * cell and causes the boot→advertise→reset death-loop. Park in the lockout
   * loop (LED + charge watch) until charged above the recovery threshold, then
   * cold-reboot into a normal start. Battery/charger/LED drivers are already up.
   */
  {
    /* Two reads to let the EMA filter settle after a cold boot. */
    (void)battery_read_voltage_mv();
    int32_t boot_mv = battery_read_voltage_mv();
#ifdef CONFIG_AIRSPOT_CHARGING_DIAGNOSTICS
    uint16_t diagnostic_mv = 0;
    int diagnostic_rc = battery_get_ota_voltage(&diagnostic_mv);
    diagnostics_trace(DIAG_BATTERY_CONTEXT, (diagnostic_rc ? 0U : diagnostic_mv) |
        ((uint32_t)qi_charger_is_charging() << 16) |
        (diagnostic_rc ? (1U << 17) : 0U) | (1U << 18));
#endif
    LOG_INF("Boot battery: %d mV (lockout <%d, recover >=%d)", boot_mv,
            BATTERY_LOCKOUT_MV, BATTERY_RECOVER_MV);
    if (boot_mv > 0 && boot_mv < BATTERY_LOCKOUT_MV) {
      enter_low_battery_lockout(false); /* does not return until reboot */
    }
  }

  /*
   * ========================================
   * Service Initialization (order matters!)
   * ========================================
   */

  /* 1. User settings (loads from NVS) */
  ret = user_settings_init();
  startup_healthy &= startup_check(7, ret);
  if (ret) {
    LOG_WRN("User settings init failed: %d (using defaults)", ret);
  } else {
    LOG_INF("User settings initialized");
    LOG_INF("CO2 calibration correction loaded: %d ppm",
            user_settings_get_co2_correction());
  }

#ifndef CONFIG_AIRSPOT_CHARGING_DIAGNOSTICS
  diagnostics_init(initial_reset_cause);
#endif

  /* Initialize Factory Test Service */
  factory_test_init();

  /* Initialize Power Manager */
  ret = power_manager_init();
  startup_healthy &= startup_check(8, ret);
  if (ret) {
    LOG_WRN("Power manager init failed: %d", ret);
  } else {
    LOG_INF("Power manager initialized");
  }

  /* 2. BLE service (enables Bluetooth stack) */
  ret = ble_service_init();
  startup_healthy &= startup_check(9, ret);
  if (ret) {
    LOG_ERR("BLE service init failed: %d", ret);
  } else {
    LOG_INF("BLE service initialized");
  }

  /* 3. Protocol handler (initializes NUS) */
  software_asc_init();
  ret = protocol_init();
  startup_healthy &= startup_check(10, ret);
  if (ret) {
    LOG_ERR("Protocol init failed: %d", ret);
  } else {
    LOG_INF("Protocol handler initialized");
  }

  /* The watchdog already covers startup. Conditioning keepalives are bounded
   * by the main owner and cannot hide another worker's expired deadline. */
  /* 4. Sensor manager (initializes all sensors) */
  ret = sensor_manager_init();
  sensor_manager_register_callback(sensor_data_callback);
  sensor_startup_healthy &= startup_check(11, ret);
  if (ret) {
    LOG_ERR("Sensor manager init failed: %d", ret);
  } else {
    LOG_INF("Sensor manager initialized");
  }

  /* Register Qi charger callback for LED feedback (debounced in qi_charger.c) */
  qi_charger_register_callback(qi_charger_callback);

  /* 5. Data log (requires SPI flash) */
  ret = data_log_init();
  startup_healthy &= startup_check(12, ret);
  if (ret) {
    LOG_WRN("Data log init failed: %d (history disabled)", ret);
  } else {
    LOG_INF("Data log initialized");
  }

  /* 6. BLE mode service (starts advertising) */
  ret = ble_mode_init();
  startup_healthy &= startup_check(13, ret);
  if (ret) {
    LOG_ERR("BLE mode init failed: %d", ret);
    /* Try starting advertising directly */
    ble_service_start_advertising();
  } else {
    LOG_INF("BLE mode service initialized");
  }

  /* No persistent LED at boot — startup sequence already ran */

  /*
   * ========================================
   * Start Timers
   * ========================================
   */

  /* Time increment timer (1 second) */
  k_timer_init(&time_timer, time_timer_handler, NULL);
  k_timer_start(&time_timer, K_MSEC(TIME_INCREMENT_INTERVAL_MS),
                K_MSEC(TIME_INCREMENT_INTERVAL_MS));

  /*
   * ========================================
   * Start Sensor Measurements
   * ========================================
   */

  /* Get measurement interval from power mode (matches old firmware):
   * 0 = On Demand - manual only (button press or BLE request)
   * 1 = Low (3 min) - battery saving
   * 2 = Mid (1 min) - balanced
   * 3 = High (5 sec) - real-time
   */
  uint8_t power_mode = user_settings_get_power_mode();
  uint32_t interval_ms;
  switch (power_mode) {
  case 0: /* On demand - no automatic measurements */
    interval_ms = 0;
    break;
  case 1:                 /* Low power */
    interval_ms = 180000; /* 3 minutes */
    break;
  case 2:                /* Mid */
    interval_ms = 60000; /* 1 minute */
    break;
  case 3:               /* High */
    interval_ms = 5000; /* 5 seconds */
    break;
  default:
    interval_ms = 180000; /* Default to low power */
    break;
  }

  if (interval_ms == 0) {
    LOG_INF("Sensor mode: ON DEMAND (manual measurements only)");
    /* Do one initial measurement */
    ret = sensor_manager_measure_now();
    sensor_startup_healthy &= startup_check(14, initial_measurement_result(ret));
  } else {
    ret = sensor_manager_start(interval_ms);
    sensor_startup_healthy &= startup_check(15, ret);
    if (ret) {
      LOG_ERR("Failed to start sensor measurements: %d", ret);
    } else {
      LOG_INF("Sensor measurements started (interval: %u ms)", interval_ms);
    }
  }

  /* The interval alone does not select STCC4 continuous operation. Restore
   * the saved hardware mode too, including when its interval is already 5 s. */
  ret = sensor_manager_set_power_mode(power_mode);
  sensor_startup_healthy &= startup_check(16, ret);

  /*
   * ========================================
   * Initialization Complete
   * ========================================
   */

  LOG_INF("========================================");
  LOG_INF("System initialized %s", (startup_healthy && sensor_startup_healthy) ? "successfully" : "with errors");
  LOG_INF("BLE advertising as: %s", ble_service_get_device_name());
  LOG_INF("Watchdog: %s", (wdt_channel_id >= 0) ? "ENABLED (5s)" : "DISABLED");
  LOG_INF("Button: 1x status, 2x CO2 readout; on charger: hold 5s power "
          "then release for on/off, 5x reset; emergency: hold 15s, release before 18s");
  LOG_INF("========================================");


  /*
   * ========================================
   * Main Loop
   * ========================================
   */

  health_start();
  diagnostics_trace(DIAG_BOOT_STAGE, 0xffff0000U | ((startup_healthy && sensor_startup_healthy) ? 0U : 1U));
  ota_service_startup_complete(startup_healthy);
  sensor_manager_start_recovery();

  while (1) {
    ota_service_poll();
    software_asc_tick();
    /* Feed watchdog first - must happen at least every WDT_TIMEOUT_MS (5s) */
    watchdog_feed();

    protocol_process_factory_reset();
    if (power_manager_factory_off_requested()) enter_factory_off();

    /* Battery monitoring runs even in on-demand mode: tear down the
     * high-drain subsystems and park here until charged (does not return). */
    if (battery_monitor_poll()) {
      enter_low_battery_lockout(true);
    }

    /* Soft power-off requested by the button gesture (5 s hold on charger):
     * runs in the main thread, does not return until the power-on reboot. */
    if (boot_is_img_confirmed() &&
        (soft_off_requested || power_manager_take_off_request())) {
      soft_off_requested = false;
      enter_soft_off();
    }

    /* No idle/resting LED: per the UX light rule the device never stays
     * glowing — the LED only animates for explicit, timed indications. */

    /* Process any pending history requests - non-blocking check */
    protocol_process_history();

    /* Persist fresh samples, including on-demand measurements, once each. */
    store_co2_data();

    /* Non-blocking: just yield to let other threads run
     *
     * All work is event-driven:
     * - BLE events: handled by BLE stack threads
     * - Sensor measurements: handled by sensor_manager work queue
     * - Button press: handled by interrupt callback
     * - History requests: signaled via semaphore, processed here
     *
     * We use a short wait on the semaphore to:
     * - Process history requests immediately when they arrive
     * - Yield CPU when idle (power savings)
     * - Feed WDT regularly (100ms << 5s timeout)
     */
    if (data_log_wait_for_request(K_MSEC(100)) == 0) {
      /* Semaphore signaled - history request pending, loop immediately */
      continue;
    }
    /* Timeout - no request, that's fine, just loop again */
  }

  return 0;
}
