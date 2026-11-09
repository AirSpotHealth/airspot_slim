"""Exercise the actual Qi debounce decision with electrical input sequences."""
import unittest
from native_support import ROOT, run_c


class QiDiagnosticTests(unittest.TestCase):
    def test_short_glitch_is_visible_without_changing_charge_callback(self):
        source = (ROOT / 'application/src/drivers/qi_charger.c').read_text()
        function = source[source.index('static void run_debounce(void)'):source.index('static void debounce_work_handler')]
        run_c(r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#define CONFIG_AIRSPOT_CHARGING_DIAGNOSTICS 1
#include <services/diagnostics.h>
#define QI_DEBOUNCE_INTERVAL_US 30000
#define QI_DEBOUNCE_SAMPLES 3
#define MIN(a,b) ((a)<(b)?(a):(b))
#define LOG_INF(...)
static int qi_edges, callbacks, index_;
static bool stable_charging, input[3];
static unsigned count;
static uint32_t kinds[16], values[16];
void diagnostics_trace(enum diagnostic_event event, uint32_t detail) {
 assert(count<16);kinds[count]=event;values[count++]=detail;
}
static int atomic_set(int *value,int next) {int old=*value;*value=next;return old;}
static void k_usleep(int us) {}
static bool read_gpio_charging(void) {return input[index_++];}
static void callback(bool charging) {callbacks++;assert(charging==stable_charging);}
static void (*user_callback)(bool)=callback;
''' + function + r'''
int main(void) {
 run_debounce();assert(count==1&&kinds[0]==DIAG_QI_STATE&&values[0]==2&&callbacks==0);
 /* A short active glitch fails majority but its two edges remain evidence. */
 index_=0;input[0]=true;qi_edges=2;run_debounce();
 assert(count==2&&kinds[1]==DIAG_QI_ACTIVITY&&values[1]==((2U<<8)|2));
 assert(!stable_charging&&callbacks==0&&qi_edges==0);
 index_=0;input[1]=true;qi_edges=1;run_debounce();
 assert(stable_charging&&callbacks==1&&kinds[3]==DIAG_QI_STATE&&values[3]==1);
 index_=0;input[0]=input[1]=false;qi_edges=1;run_debounce();
 assert(!stable_charging&&callbacks==2&&kinds[5]==DIAG_QI_STATE&&values[5]==0);
 return 0;
}
''')


if __name__ == '__main__': unittest.main()
