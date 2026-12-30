/*
 * Presets in the external 24xx512 (bus 1, 0xA8): port of libs/store/cores (functions.bas).
 * Per preset: values frame storage_non_biquadvalues (mix, mux, volumes, mute, phase, delays,
 * selector, gain, CRC16) at lookup(preset, data_store_addr_values), biquads as 5 words
 * each at lookup(preset, data_store_addr_bqtv) + nr * 10.
 */
#ifndef STORE_H_
#define STORE_H_
#include <stdint.h>
#include "flavour.h"

extern uint8_t storage_non_biquadvalues[BAS_STORAGE_FRAMESIZE + 1];  /* 1-based */
extern uint8_t store_preset;        /* 0-based index into the address tables */
extern uint16_t store_bq_nr;        /* 0-based biquad number */
extern uint16_t store_chksum_error;
extern uint8_t store_bq_gen;        /* PORT: changes with every write/load/erase/move of stored biquads */
extern uint16_t hardware_other;

void at24c512_detect(void);         /* libs/eeprom/at24c512/init.bas */
void store_init(void);              /* libs/store/init.bas */
/* PORT (gui #55): the values frame is stored once, STORE_QUIET_TICKS passes of store_mainloop (8 Hz,
 * 0.6 to 0.75 s) after the last change. Whoever changes store_preset, reads or rewrites the preset
 * EEPROM or restarts the MCU calls store_flush first. The limiter values (#109, device EEPROM) wait for
 * the same quiet time. */
#define STORE_QUIET_TICKS 6
void store_changed(void);           /* a value of the frame changed (it already plays) */
void store_changed_limiter(void);   /* a limiter value changed (it already plays) */
void store_flush(void);             /* store all pending changes now */
void store_discard(void);           /* forget a pending change of the frame: it is stored or replaced */
void store_load_values_all(void);
void store_load_values_checked(void);  /* the same, read again on a checksum error */
/* PORT (#97): 1 = the values frame of the loaded preset could not be read: defaults in RAM (outputs off), all
 * outputs muted (api_mute_out_prio_data) until a valid frame is loaded or stored */
extern uint8_t store_values_bad;
void store_values_valid(void);      /* the frame in RAM is the stored one again: ends the mute */
void store_save_values_all(void);
void store_load_bqtv(void);         /* -> buffer_bytes(1..10), backwards as BASCOM */
void store_save_bqtv(void);         /* <- buffer_bytes(1..10) */
void store_load_bqtype(void);       /* -> buffer_byte: last byte of the biquad record */
uint16_t storage_chksum_get(void);
void store_load_bq(void);           /* biquad raw + crc from the DSP EEPROM -> buffer_bytes(1..22) */
void store_restore_biquad_raw(void);
void store_restore_biquad(uint16_t nr);  /* PORT (#77): one stored biquad into the DSP */
void store_load_preset(void);
void store_mainloop(void);
void store_set_preset(void);
extern uint8_t store_preset_copy_from, store_preset_copy_to;
void store_copy_preset(void);      /* store_preset_copy_from -> store_preset_copy_to, all EEPROMs */
void store_reset_values(void);     /* defaults of the values frame */
void store_save_bq(void);          /* buffer_bytes(1..20) + crc -> DSP EEPROM */
void store_erase_preset(void);     /* store_preset: defaults, default biquads, all-pass types */
/* PORT (#47): stored biquad (raw + crc and type/values) of one virtual number, in all presets */
void store_bq_move(uint16_t from, uint16_t to);  /* same DSP core */
void store_bq_clear(uint16_t nr);                /* default biquad, all-pass type */
#endif
