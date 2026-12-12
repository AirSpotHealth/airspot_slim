#include <zephyr/kernel.h>
#include <zephyr/sys/reboot.h>
#include <services/history_events.h>
#include <services/diagnostics.h>

/* SPI/NVS and kernel locks are unsafe here. Leave minimal evidence for boot. */
void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *esf)
{
  ARG_UNUSED(esf);
  history_retain_fault((uint16_t)reason);
#ifdef CONFIG_AIRSPOT_CHARGING_DIAGNOSTICS
  diagnostics_fatal(reason, esf ? esf->basic.pc : 0, esf ? esf->basic.lr : 0);
#endif
  sys_reboot(SYS_REBOOT_COLD);
  CODE_UNREACHABLE;
}
