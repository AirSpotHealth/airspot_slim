#ifndef AIRSPOT_DIAGNOSTICS_H
#define AIRSPOT_DIAGNOSTICS_H
#include <stdint.h>
#include <stddef.h>
enum diagnostic_event {
    DIAG_BOOT = 1, DIAG_WATCHDOG, DIAG_STARTUP_FAILED, DIAG_TRIAL,
    DIAG_CONFIRMED, DIAG_ROLLBACK_REQUESTED, DIAG_SENSOR_FAILED,
    DIAG_OTA_REJECTED, DIAG_STORAGE_FAILED,
    DIAG_I2C_FAILED, DIAG_SAMPLE_FAILED, DIAG_CO2_CONTEXT,
    DIAG_RECOVERY_RESULT, DIAG_FACTORY_RESET_FAILED, DIAG_SENSOR_POWER,
    DIAG_QI_STATE, DIAG_QI_ACTIVITY, DIAG_BATTERY_CONTEXT, DIAG_BOOT_STAGE,
    DIAG_PREVIOUS_STAGE, DIAG_BLE_LINK, DIAG_RESET_RAW, DIAG_REBOOT_INTENT,
    DIAG_TRACE_DROPPED, DIAG_FATAL, DIAG_FATAL_PC, DIAG_FATAL_LR,
    DIAG_CHARGE_STATUS /* detail: npm_status byte | qi << 8 */
};
void diagnostics_init(uint32_t reset_cause);
/* Trace calls are no-ops in production; safe to enqueue from ISR, no flash I/O. */
#ifdef CONFIG_AIRSPOT_CHARGING_DIAGNOSTICS
void diagnostics_trace(enum diagnostic_event event, uint32_t detail);
void diagnostics_trace_boot(uint32_t reset_cause, uint32_t raw_cause);
void diagnostics_fatal(uint32_t reason, uint32_t pc, uint32_t lr);
#else
static inline void diagnostics_trace(enum diagnostic_event event, uint32_t detail)
{ (void)event; (void)detail; }
static inline void diagnostics_trace_boot(uint32_t cause, uint32_t raw)
{ (void)cause; (void)raw; }
#endif
void diagnostics_record(enum diagnostic_event event, uint32_t detail);
void diagnostics_watchdog(uint32_t workers);
void diagnostics_reboot_event(enum diagnostic_event event, uint32_t detail);
/* Payload: schema,status,index,count,head-sequence BE, optional 28-byte record. */
size_t diagnostics_read(uint8_t index, uint32_t expected_head, uint8_t *out);
#endif
