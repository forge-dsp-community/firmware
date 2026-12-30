#ifndef HWCHECK_H
#define HWCHECK_H
#include <stdint.h>
/* end of systeminit.bas ("checks evaluate"): found peripherals against the variant */
uint16_t hw_check_expected_other(void);
uint16_t hw_check_expected_dsp(void);
uint8_t hw_check_evaluate(void);  /* 1 = mismatch: outputs muted (prio hardware) */
/* PORT (#45): DSP cores missing -> one software reset; hw_dsp_restarted = this start followed one */
void hw_check_dsp_restart(void);
void hw_check_dsp_watch(void);  /* PORT (#94): restart when DSP core 1 has stopped, 64 Hz */
void hw_check_watch_power_on(void);  /* PORT (#96): start that is no software reset: restart limit from 0 */
extern uint8_t hw_dsp_restarted;
/* EEPROM addresses of hwcheck.c */
#define EE_DSP_RESTART 0x0F11  /* byte: 1 = the last start restarted for missing DSP cores */
#define EE_WATCH_TRIPS 0x0F17  /* byte: restarts by the watch since the last power-on, 0xFF = 0 */
#endif
