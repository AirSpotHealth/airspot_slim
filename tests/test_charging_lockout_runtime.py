"""Use the real lockout loop to check bounded battery evidence without BLE."""
import unittest
from native_support import ROOT, run_c


class LockoutDiagnostics(unittest.TestCase):
    def test_entry_transitions_adc_error_and_minute_context(self):
        source=(ROOT/'application/src/main.c').read_text()
        code=source[source.index('static void enter_low_battery_lockout('):source.index('/* Timer callbacks */')]
        run_c(r'''
#include <stdint.h>
#include <stdbool.h>
#include <assert.h>
#include <setjmp.h>
#define CONFIG_AIRSPOT_CHARGING_DIAGNOSTICS 1
#include <services/diagnostics.h>
#define BATTERY_RECOVER_MV 3400
#define RECORD_TYPE_BATTERY_LOW 1
#define LED_COLOR_GREEN 1
#define SYS_REBOOT_COLD 1
#define LOG_WRN(...)
#define LOG_INF(...)
static int time_timer, cycle;
static unsigned count;
static uint32_t details[8];
static jmp_buf done;
static int64_t k_uptime_get(void){return cycle*1000;}
static void k_msleep(int ms){assert(ms==1000);if(++cycle==65)longjmp(done,1);}
static uint16_t battery_read_voltage_mv(void){return 3200;}
static int battery_get_ota_voltage(uint16_t *mv){*mv=3200;return cycle==2?-1:0;}
static bool qi_charger_is_charging(void){return cycle==1;}
static bool ble_service_is_connected(void){return false;}
static void ble_service_set_advertising_suppressed(bool value){}
static void ble_service_disconnect(void){}
static void ble_service_stop_advertising(void){}
static void protocol_send_low_battery_lockout(void){}
static void sensor_manager_stop(void){}
static void history_events_flush(void){}
static void history_event_record(uint16_t v,int type){}
static void k_timer_stop(int *timer){}
static void ota_service_poll(void){}
static void led_indicator_show_charging_low_battery(void){}
static void led_indicator_show_low_battery(void){}
static void led_indicator_show_color(int color,int duration){}
static bool battery_recovery_ready(bool c,bool valid,uint16_t mv,int64_t *since){return false;}
static void watchdog_feed(void){}
static void sys_reboot(int kind){assert(false);}
void diagnostics_trace(enum diagnostic_event event,uint32_t detail){
 assert(event==DIAG_BATTERY_CONTEXT&&count<8);details[count++]=detail;
}
void diagnostics_reboot_event(enum diagnostic_event event,uint32_t detail){assert(false);}
''' + code + r'''
int main(void) {
 if(!setjmp(done))enter_low_battery_lockout(false);
 assert(count==4); /* entry, on, off with ADC error, then one minute */
 assert(details[0]==(3200U|(1U<<19)));
 assert(details[1]==(3200U|(1U<<19)|(1U<<16)));
 assert(details[2]==((1U<<19)|(1U<<17)));
 assert(details[3]==details[0]);
 return 0;
}
''')


if __name__=='__main__': unittest.main()
