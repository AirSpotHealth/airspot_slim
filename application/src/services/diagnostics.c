/* Bounded fault journal. No sensor history addresses or settings keys reused. */
#include <services/history_events.h>
#include <string.h>
#include <stdio.h>
#include <zephyr/kernel.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/drivers/hwinfo.h>
#include <airspot/version.h>
#include <services/diagnostics.h>

#ifdef CONFIG_AIRSPOT_CHARGING_DIAGNOSTICS
#define CAPACITY 192
#define DIAG_SCHEMA 2
#define DIAG_NAMESPACE "qdiag"
#define KEY_DIGITS 3
#define QUEUE_CAPACITY 64
#else
#define CAPACITY 16
#define DIAG_SCHEMA 1
#define DIAG_NAMESPACE "diag"
#define KEY_DIGITS 2
#define QUEUE_CAPACITY 16
#endif
#define DIAG_RECORD_SIZE 28
static uint8_t records[CAPACITY][DIAG_RECORD_SIZE];
static uint32_t head;
static uint32_t seen;
static bool ready;
static struct k_spinlock lock;
struct event { uint32_t code, detail, uptime; };
K_MSGQ_DEFINE(events, sizeof(struct event), QUEUE_CAPACITY, 4);
static uint32_t dropped;
K_SEM_DEFINE(start, 0, 1);
/* Best effort warm-reset evidence. Never trust retained RAM without validation. */
static struct { uint32_t magic, event, detail, inverse; } retained __noinit;
static uint32_t reset_reason;
#ifdef CONFIG_AIRSPOT_CHARGING_DIAGNOSTICS
static volatile struct { uint32_t magic, pc, lr, inverse; } fault_registers __noinit;
void diagnostics_fatal(uint32_t reason, uint32_t pc, uint32_t lr)
{
    fault_registers.magic = 0;
    fault_registers.pc = pc;
    fault_registers.lr = lr;
    fault_registers.inverse = ~(pc ^ lr);
    fault_registers.magic = 0x51494654;
    diagnostics_reboot_event(DIAG_FATAL, reason);
}
#endif

static bool valid(const uint8_t *record)
{
    return record[0] == DIAG_SCHEMA && record[1] >= DIAG_BOOT &&
        record[1] <= DIAG_CHARGE_STATUS && sys_get_be32(record + 8) != 0 &&
        crc32_ieee(record, 24) == sys_get_be32(record + 24);
}
static int load(const char *name, size_t len, settings_read_cb read_cb, void *arg)
{
    unsigned index;
    if (strlen(name) != KEY_DIGITS) return 0;
    index = 0;
    for (unsigned i = 0; i < KEY_DIGITS; i++) {
        if (name[i] < '0' || name[i] > '9') return 0;
        index = index * 10 + name[i] - '0';
    }
    uint8_t record[DIAG_RECORD_SIZE];
    /* Diagnostic corruption must never fail application settings startup. */
    if (index >= CAPACITY || len != sizeof(record) ||
        read_cb(arg, record, sizeof(record)) != sizeof(record) || !valid(record)) return 0;
    uint32_t seq = sys_get_be32(record + 8);
    if ((seq - 1) % CAPACITY != index) return 0;
    k_spinlock_key_t key = k_spin_lock(&lock);
    /* user_settings_init() may later load all namespaces. Never overwrite
     * live diagnostic records with an older NVS slot during that reload. */
    if (DIAG_SCHEMA == 2 && ready) {
        k_spin_unlock(&lock, key);
        return 0;
    }
    memcpy(records[index], record, sizeof(record));
    if (seq > head) head = seq;
    k_spin_unlock(&lock, key);
    return 0;
}
SETTINGS_STATIC_HANDLER_DEFINE(diagnostics, DIAG_NAMESPACE, NULL, load, NULL, NULL);

void diagnostics_record(enum diagnostic_event event, uint32_t detail)
{
    if (event < DIAG_BOOT || event > DIAG_CHARGE_STATUS) return;
    uint32_t now = k_uptime_get_32();
    struct event item = {event, detail, DIAG_SCHEMA == 2 ? now : now / 1000};
    /* Original faults remain once-per-boot; diagnostic timeline events repeat. */
    k_spinlock_key_t key = k_spin_lock(&lock);
    uint32_t bit = 1U << event;
    bool repeat = DIAG_SCHEMA == 2 && event >= DIAG_QI_STATE;
    bool eligible = repeat || !(seen & bit);
    if (eligible && dropped && DIAG_SCHEMA == 2) {
        struct event loss = {DIAG_TRACE_DROPPED, dropped, now};
        if (k_msgq_put(&events, &loss, K_NO_WAIT) == 0) dropped = 0;
    }
    bool accepted = eligible && k_msgq_put(&events, &item, K_NO_WAIT) == 0;
    if (accepted) seen |= bit;
    else if (eligible && dropped != UINT32_MAX) dropped++;
    k_spin_unlock(&lock, key);
    if (accepted) {
        if (event == DIAG_STARTUP_FAILED)
            (void)history_event_record((uint16_t)detail, RECORD_TYPE_SDK_ERROR);
        else if (event == DIAG_ROLLBACK_REQUESTED || event == DIAG_OTA_REJECTED)
            (void)history_event_record(0, RECORD_TYPE_DFU_FAIL);
        else if (event == DIAG_WATCHDOG)
            (void)history_event_record((uint16_t)detail, RECORD_TYPE_FAULT_RESET);
    }
}
void diagnostics_reboot_event(enum diagnostic_event event, uint32_t detail)
{
    retained.detail = detail;
    retained.event = event;
    retained.inverse = ~(detail ^ (uint32_t)event);
    retained.magic = 0x41535744;
}
void diagnostics_watchdog(uint32_t workers)
{
    diagnostics_reboot_event(DIAG_WATCHDOG, workers);
    diagnostics_record(DIAG_WATCHDOG, workers);
}
void diagnostics_init(uint32_t reset_cause)
{
    reset_reason = reset_cause;
    k_sem_give(&start);
}
static void journal_thread(void *a, void *b, void *c)
{
    ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);
    k_sem_take(&start, K_FOREVER);
    bool storage_ok = settings_subsys_init() == 0;
    if (storage_ok) storage_ok = settings_load_subtree(DIAG_NAMESPACE) == 0;
    k_spinlock_key_t key = k_spin_lock(&lock);
    ready = true;
    k_spin_unlock(&lock, key);
    diagnostics_record(DIAG_BOOT, reset_reason);
    if ((reset_reason & (RESET_WATCHDOG | RESET_SOFTWARE)) &&
        retained.magic == 0x41535744 &&
        (retained.detail ^ retained.event) == ~retained.inverse &&
        (retained.event == DIAG_WATCHDOG || retained.event == DIAG_ROLLBACK_REQUESTED ||
         (DIAG_SCHEMA == 2 && (retained.event == DIAG_REBOOT_INTENT || retained.event == DIAG_FATAL)))) {
        diagnostics_record(retained.event, retained.detail);
#ifdef CONFIG_AIRSPOT_CHARGING_DIAGNOSTICS
        if (retained.event == DIAG_FATAL && fault_registers.magic == 0x51494654 &&
            (fault_registers.pc ^ fault_registers.lr) == ~fault_registers.inverse) {
            diagnostics_trace(DIAG_FATAL_PC, fault_registers.pc);
            diagnostics_trace(DIAG_FATAL_LR, fault_registers.lr);
        }
#endif
    }
#ifdef CONFIG_AIRSPOT_CHARGING_DIAGNOSTICS
    fault_registers.magic = 0;
#endif
    retained.magic = 0;
    struct event item;
    while (true) {
        k_msgq_get(&events, &item, K_FOREVER);
        uint8_t record[DIAG_RECORD_SIZE] = {DIAG_SCHEMA, item.code,
            AIRSPOT_FIRMWARE_VERSION_MAJOR, AIRSPOT_FIRMWARE_VERSION_MINOR};
        sys_put_be16(AIRSPOT_FIRMWARE_VERSION_PATCH, record + 4);
        key = k_spin_lock(&lock);
        /* Saturation avoids ambiguous sequence wrap; impossible in normal life. */
        if (head == UINT32_MAX) { k_spin_unlock(&lock, key); continue; }
        uint32_t seq = ++head;
        unsigned index = (seq - 1) % CAPACITY;
        sys_put_be32(seq, record + 8);
        sys_put_be32(item.uptime, record + 12);
        sys_put_be32(item.detail, record + 16);
        sys_put_be32(reset_reason, record + 20);
        /* Schema 2 flags bit 0: record not yet known to be durable. */
        if (DIAG_SCHEMA == 2) record[6] = 1;
        sys_put_be32(crc32_ieee(record, 24), record + 24);
        memcpy(records[index], record, sizeof(record));
        k_spin_unlock(&lock, key);
        if (storage_ok) {
            char name[16];
            snprintf(name, sizeof(name), DIAG_NAMESPACE "/%0*u", KEY_DIGITS, index);
            record[6] = 0;
            sys_put_be32(crc32_ieee(record, 24), record + 24);
            /* One atomic NVS value per event. Stop retries after storage failure. */
            if (settings_save_one(name, record, sizeof(record))) storage_ok = false;
            else {
                key = k_spin_lock(&lock);
                memcpy(records[index], record, sizeof(record));
                k_spin_unlock(&lock, key);
            }
        }
    }
}
K_THREAD_DEFINE(diagnostic_thread, 2048, journal_thread, NULL, NULL, NULL, 10, 0, 0);

size_t diagnostics_read(uint8_t index, uint32_t expected_head, uint8_t *out)
{
    k_spinlock_key_t key = k_spin_lock(&lock);
    out[0] = 1; out[1] = 0; out[2] = index;
    out[3] = head < CAPACITY ? head : CAPACITY;
    sys_put_be32(head, out + 4);
    size_t size = 8;
    if (!ready) out[1] = 2;
    else if (expected_head && expected_head != head) out[1] = 3;
    else if (index >= out[3]) out[1] = 1;
    else {
        uint8_t *record = records[(head - index - 1) % CAPACITY];
        if (!valid(record) || sys_get_be32(record + 8) != head - index) out[1] = 4;
        else { memcpy(out + 8, record, DIAG_RECORD_SIZE); size += DIAG_RECORD_SIZE; }
    }
    k_spin_unlock(&lock, key);
    return size;
}

#ifdef CONFIG_AIRSPOT_CHARGING_DIAGNOSTICS
/* Stage evidence is best effort RAM retention, never proof after power loss. */
static volatile struct { uint32_t magic, stage, inverse; } checkpoint __noinit;
void diagnostics_trace(enum diagnostic_event event, uint32_t detail)
{
    if (event == DIAG_BOOT_STAGE) {
        checkpoint.magic = 0;
        checkpoint.stage = detail;
        checkpoint.inverse = ~detail;
        checkpoint.magic = 0x51495354;
    }
    diagnostics_record(event, detail);
}
void diagnostics_trace_boot(uint32_t cause, uint32_t raw)
{
    if ((cause & (RESET_SOFTWARE | RESET_WATCHDOG | RESET_CPU_LOCKUP)) &&
        checkpoint.magic == 0x51495354 && checkpoint.stage == ~checkpoint.inverse)
        diagnostics_trace(DIAG_PREVIOUS_STAGE, checkpoint.stage);
    checkpoint.magic = 0;
    diagnostics_trace(DIAG_RESET_RAW, raw);
    diagnostics_trace(DIAG_BOOT_STAGE, 0); /* entered application */
}
#endif
