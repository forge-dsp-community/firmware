/* Internal EEPROM access (config eeprom = mapped). License: CC BY-NC-SA 4.0 */
#include "eram.h"
#include "flavour.h"
#include "hwcheck.h"
#include "registers.h"

uint8_t eram_v30;  /* PORT (#69): EEPROM layout of the V30-96ELN build, see eram.h */

/* PORT (#63): see eram.h */
static uint8_t cfg_unseen;  /* moved on since the last read; 0 after a start: somebody may know the number */

static void cfg_store(uint32_t v)
{
	/* the high byte first: a power loss in between leaves a higher number, never a used one */
	for (uint8_t i = CFG_VERSION_LEN; i-- > 0;) {
		uint8_t b = (uint8_t)(v >> (8 * i));
		if (eram_hw_read(CFG_VERSION_ADDR + i) != b)
			eram_hw_write(CFG_VERSION_ADDR + i, b);
	}
}

void cfg_changed(void)
{
	if (cfg_unseen)
		return;
	cfg_unseen = 1;
	uint32_t v = eram_rd(CFG_VERSION_ADDR);
	if (v != 0xFFFFFFFFUL)  /* never read: nobody knows a number */
		cfg_store(v + 1);
}

uint32_t cfg_version(void)
{
	uint32_t v = eram_rd(CFG_VERSION_ADDR);
	if (v == 0xFFFFFFFFUL)
		cfg_store(v = 1);
	cfg_unseen = 0;
	return v;
}

/* written by the firmware on its own, or not a setting: the number stays */
static uint8_t cfg_not(uint16_t a)
{
	return (a >= ERAM_ERROR_COUNT_TYPE_ERAM && a < ERAM_ERROR_COUNT_ERAM + 2u * BAS_ERROR_COUNT_MAX)
	    || a == ERAM_DEVICE_BOOTCYCLES_ERAM || a == ERAM_DEVICE_BOOTCYCLES_ERAM + 1
	    || a == ERAM_EEPROM_BOOTLOADER_SEQ_1 || a == ERAM_EEPROM_BOOTLOADER_SEQ_2
	    || a == ERAM_EL(REGISTERS_ERAM, BAS_REG_STARTUP_STATE)
	    || a == ERAM_EL(REGISTERS_ERAM, BAS_REG_LOAD_PRESET)  /* the answer names the preset */
	    || a == EE_DSP_RESTART || a == EE_WATCH_TRIPS;
}

void eram_wb(uint16_t a, uint8_t v)
{
	a = eram_at(a);
	if (eram_hw_read(a) == v)
		return;
	if (!cfg_not(a))
		cfg_changed();
	eram_hw_write(a, v);
}

void eram_read_str(uint16_t a, uint8_t size, char *dst)
{
	uint8_t i;
	for (i = 0; i + 1 < size; i++) {
		dst[i] = (char)eram_rb(a + i);
		if (!dst[i])
			return;
	}
	dst[i] = 0;
}

void eram_write_str(uint16_t a, uint8_t size, const char *s)
{
	uint8_t i;
	for (i = 0; i + 1 < size && s[i]; i++)
		eram_wb(a + i, (uint8_t)s[i]);
	eram_wb(a + i, 0);
}

#ifdef __AVR__
#include <avr/io.h>
#include <avr/interrupt.h>

static void nvm_wait(void)
{
	while (NVM.STATUS & NVM_NVMBUSY_bm)
		;
}

uint8_t eram_hw_read(uint16_t a)
{
	nvm_wait();
	return *(volatile uint8_t *)(MAPPED_EEPROM_START + a);
}

void eram_hw_write(uint16_t a, uint8_t v)
{
	nvm_wait();
	uint8_t sreg = SREG;
	cli();
	/* clear the page buffer, load one byte through the mapping, erase+write that page */
	NVM.CMD = NVM_CMD_ERASE_EEPROM_BUFFER_gc;
	CCP = CCP_IOREG_gc;
	NVM.CTRLA = NVM_CMDEX_bm;
	nvm_wait();
	NVM.CMD = NVM_CMD_NO_OPERATION_gc;
	*(volatile uint8_t *)(MAPPED_EEPROM_START + a) = v;  /* loads the page buffer */
	NVM.CMD = NVM_CMD_ERASE_WRITE_EEPROM_PAGE_gc;
	NVM.ADDR0 = a & 0xFF;
	NVM.ADDR1 = a >> 8;
	NVM.ADDR2 = 0;
	CCP = CCP_IOREG_gc;
	NVM.CTRLA = NVM_CMDEX_bm;
	NVM.CMD = NVM_CMD_NO_OPERATION_gc;
	SREG = sreg;
	nvm_wait();
}
#endif
