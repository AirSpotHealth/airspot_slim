"""Run the diagnostic build journal with simulated storage and reset boundaries."""
import re
import unittest
from native_support import ROOT, BYTEORDER, CRC, run_c
from history_support import STUBS
from test_diagnostics_runtime import SHIMS, BOUNDARIES


class ChargingJournal(unittest.TestCase):
    def execute(self, body):
        code = (ROOT / 'application/src/services/diagnostics.c').read_text()
        code = re.sub(r'^#include <(?:zephyr/|airspot/)[^>]+>\n', '', code, flags=re.M)
        code = code.replace('#include <services/history_events.h>\n', '')
        shims = SHIMS.replace('[16][12]', '[64][12]').replace('count==16', 'count==64').replace('%16', '%64')
        boundaries = BOUNDARIES.replace('[16]', '[192]').replace('i<16', 'i<192').replace('index<16', 'index<192')
        boundaries = boundaries.replace('char key[3]', 'char key[4]').replace('"%02u"', '"%03u"').replace('diag/%u', 'qdiag/%u')
        boundaries = boundaries.replace('head=seen=0', 'head=seen=dropped=0')
        run_c('#define CONFIG_AIRSPOT_CHARGING_DIAGNOSTICS 1\n#define RESET_CPU_LOCKUP 256\n' +
              shims + STUBS + BYTEORDER + CRC + code + boundaries + '\nint main(void) {\n' + body + '\nreturn 0;}')

    def test_repeated_transitions_survive_reboot_and_ring_wrap(self):
        self.execute(r'''
        reset_fixture();boot(0);
        for(int i=0;i<240;i++) {
            diagnostics_trace(DIAG_QI_STATE,i&1);
            if(!setjmp(drained))journal_thread(NULL,NULL,NULL);
        }
        assert(head==241);boot(RESET_SOFTWARE);assert(head==242);
        uint8_t out[36];
        for(int i=0;i<192;i++) {
            assert(diagnostics_read(i,242,out)==36 && out[3]==192);
            assert(sys_get_be32(out+16)==242-i && out[8]==2 && out[14]==0);
            assert(sys_get_be32(out+20)==42000); /* ms, not seconds */
        }
        assert(diagnostics_read(192,242,out)==8 && out[1]==1);
        assert(diagnostics_read(0,241,out)==8 && out[1]==3);
        ''')

    def test_overflow_is_reported_and_faults_stay_deduplicated(self):
        self.execute(r'''
        reset_fixture();boot(0);
        for(int i=0;i<100;i++) diagnostics_trace(DIAG_QI_STATE,i&1);
        assert(events.count==64 && dropped==36);
        if(!setjmp(drained))journal_thread(NULL,NULL,NULL);
        diagnostics_trace(DIAG_BATTERY_CONTEXT,3700);
        diagnostics_record(DIAG_SENSOR_FAILED,7);
        diagnostics_record(DIAG_SENSOR_FAILED,8);
        if(!setjmp(drained))journal_thread(NULL,NULL,NULL);
        uint8_t out[36];assert(dropped==0);
        assert(diagnostics_read(2,0,out)==36 && out[9]==DIAG_TRACE_DROPPED);
        assert(sys_get_be32(out+24)==36);
        assert(diagnostics_read(0,0,out)==36 && out[9]==DIAG_SENSOR_FAILED);
        assert(sys_get_be32(out+24)==7);
        ''')

    def test_failed_storage_records_explicitly_not_durable(self):
        self.execute(r'''
        reset_fixture();fail_save=1;boot(0);
        uint8_t out[36];assert(diagnostics_read(0,0,out)==36);
        assert(out[14]==1 && valid(out+8));
        fail_save=0;boot(0);
        assert(head==1 && diagnostics_read(0,0,out)==36 && out[14]==0);
        ''')

    def test_previous_stage_valid_only_on_warm_reset(self):
        self.execute(r'''
        reset_fixture();boot(0);
        diagnostics_trace(DIAG_BOOT_STAGE,11U<<16);
        diagnostics_trace_boot(RESET_WATCHDOG,0x02);
        if(!setjmp(drained))journal_thread(NULL,NULL,NULL);
        uint8_t out[36];assert(diagnostics_read(2,0,out)==36);
        assert(out[9]==DIAG_PREVIOUS_STAGE && sys_get_be32(out+24)==(11U<<16));
        unsigned before=head;
        diagnostics_trace_boot(0,0);
        if(!setjmp(drained))journal_thread(NULL,NULL,NULL);
        assert(head==before+2); /* raw + entry, no previous stage on cold reset */
        checkpoint.magic=0x51495354;checkpoint.inverse=checkpoint.stage;
        diagnostics_trace_boot(RESET_SOFTWARE,4);
        if(!setjmp(drained))journal_thread(NULL,NULL,NULL);
        assert(head==before+4);
        ''')

    def test_global_settings_reload_cannot_replace_live_records(self):
        self.execute(r'''
        reset_fixture();boot(0);
        uint8_t stale[28];memcpy(stale,disk[0],28);
        sys_put_be32(123,stale+16);sys_put_be32(crc32_ieee(stale,24),stale+24);
        assert(load("000",28,reader,stale)==0);
        uint8_t out[36];assert(diagnostics_read(0,0,out)==36);
        assert(sys_get_be32(out+24)==0);
        ''')

    def test_crash_addresses_are_retained_and_validated(self):
        self.execute(r'''
        reset_fixture();diagnostics_fatal(4,0x123456,0x789abc);
        boot(RESET_SOFTWARE);uint8_t out[36];
        assert(head==4 && diagnostics_read(0,0,out)==36 && out[9]==DIAG_FATAL_LR);
        assert(sys_get_be32(out+24)==0x789abc);
        assert(diagnostics_read(1,0,out)==36 && out[9]==DIAG_FATAL_PC);
        assert(sys_get_be32(out+24)==0x123456);
        diagnostics_fatal(4,0x12,0x34);fault_registers.inverse^=1;
        boot(RESET_SOFTWARE);assert(head==6); /* reason preserved, addresses rejected */
        ''')

    def test_fatal_and_intent_survive_once(self):
        self.execute(r'''
        reset_fixture();diagnostics_reboot_event(DIAG_FATAL,4);
        boot(RESET_SOFTWARE);uint8_t out[36];
        assert(head==2 && diagnostics_read(0,0,out)==36 && out[9]==DIAG_FATAL);
        boot(RESET_SOFTWARE);assert(head==3);
        diagnostics_reboot_event(DIAG_REBOOT_INTENT,3);
        boot(RESET_SOFTWARE);assert(head==5);
        assert(diagnostics_read(0,0,out)==36 && out[9]==DIAG_REBOOT_INTENT);
        ''')


if __name__ == '__main__':
    unittest.main()
