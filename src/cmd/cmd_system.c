/*
 * Port of libs/cmd/v20/common/subs/cmd_system: baud, boot, channel.name, cycles, debug.*,
 * echo, errors, firmware, info, key.*, ping, cfg.change, feature.attributes, gui.panes,
 * poti, temperature, reinit and hardware.memory.eram (both only with FORGE_FACTORY_RESET).
 * License: CC BY-NC-SA 4.0 (derived from the Forge DSP firmware, Mark Duprau).
 */
#include "boottime.h"
#include <math.h>
#ifdef __AVR__
#include <avr/pgmspace.h>
#endif
#include <string.h>
#include "api.h"
#include "bas_data.h"
#include "biquad.h"
#include "dsp.h"
#include "events.h"
#include "flavour_data.h"
#include "hwcheck.h"
#include "level.h"
#include "gala.h"
#include "dsp_pool.h"
#include "i2c.h"
#include "iface.h"
#include "supply.h"
#include "modc.h"
#include "store.h"
#include "tas3108.h"
#include "factory.h"
#include "ct7302.h"
#include "identity.h"
#include "sys_init.h"
#include "sd.h"
#include "limiter.h"
#include "hwcheck.h"
void watchdog_kick(void);
#include "cmd.h"
#include "flavour.h"
#include "dsp_pool.h"
#include "mcuid.h"
#include "version.h"
#include "eram.h"
#include "registers.h"

/* hooks into later modules */
void mcu_reset_delayed(void);  /* power.c: debug_close, waitms 1000, software reset */

#define Q() out_chr('"')

/* --- set ----------------------------------------------------------------------- */

/* system.boot: restart. PORT fix: the original declares eeprom_bootloader_seq_1/2 (0xAA, 0x55
 * at EEPROM 0/1) but never writes them, so system.boot only restarted. The Forge bootloader
 * (chip45boot3 build of the original) starts when the application is empty, the key at PB6 is
 * pressed, or EEPROM 0/1 = 0xAA/0x55; it sets both back to 0xFF when it starts the application.
 * Writing them here lets system.boot enter the bootloader without the key. */
static void cmd_set_system_boot(void)
{
	if (req_w(cmd_req_word_three) != 0x0000) {
		cmd_error_unknown();
	} else {
		eram_wb(ERAM_EEPROM_BOOTLOADER_SEQ_1, 0xAA);  /* bootloader_seq_1 */
		eram_wb(ERAM_EEPROM_BOOTLOADER_SEQ_2, 0x55);  /* bootloader_seq_2 */
		cmd_answer_ok();
		mcu_reset_delayed();
	}
}

static void cmd_set_system_baud(void)
{
	/* PORT extension (#62): set system.baud.usb=N (N = rate / 1200: 32, 96, 192, 384), only from
	 * the USB-COM; the answer comes at the old rate, then it switches (not stored) */
	if (req_w(cmd_req_word_three) == 0x7573 && req_w(cmd_req_word_four) == 0x0000) {
		int16_t n = cmd_reg_var_integers[1];
		if (buart_channel != iface_buart_channel[iface_ch_usb]) {
			cmd_error_unknown_para();
			return;
		}
		if (n != 32 && n != 96 && n != 192 && n != 384) {
			cmd_error_cmd_oor();
			return;
		}
		cmd_answer_ok();
		iface_usb_baud((uint32_t)n * 1200u);
		return;
	}
	uint8_t v = (uint8_t)cmd_reg_var_integers[1];
	if (REQ_B(8) != cmd_req_number) {
		cmd_error_unknown();
		return;
	}
	/* only #2..#4 (mediaport, RS485 master, RS485 slave); the USB-COM rate stays */
	if (REQ_B(7) >= 0x02 && REQ_B(7) <= 0x04) {
		set_register((uint8_t)(REQ_B(7) - 1 + BAS_REG_BAUD_CH1), v);
		cmd_answer_ok();
	} else {
		cmd_error_unknown_para();
	}
}

static void cmd_set_system_channel_name(void)
{
	if (REQ_B(10) != cmd_req_number) {
		cmd_error_unknown();
		return;
	}
	if (!(cmd_reg_var_state & (1 << cmd_reg_state_isString))) {
		cmd_error_unknown_para();
		return;
	}
	uint8_t a = REQ_B(9);
	if (a >= 1 && a <= BAS_FLOW_MAX_OUT_CHANNEL) {
		cmd_req_value[BAS_CHANNEL_NAMES_ZERO - 1] = 0;  /* cmd_req_values(channel_names_zero) = 0 */
		eram_write_str(ERAM_EL(CHANNEL_NAMES, a), ERAM_CHANNEL_NAMES_SIZE, cmd_req_value);
		cmd_answer_ok();
	} else {
		cmd_error_cmd_oor();
	}
}

/* PORT extension (#55): names of the inputs, system.channel.in.N (N = mixer input 1..8: 1..6
 * analog as gain.in.N, 7/8 digital), up to 16 characters, "" deletes. Stored outside the EEPROM
 * layout of the original; never written storage (0xFF) reads as "". */
#define EE_INPUT_NAMES 0x0C00
#define INPUT_NAMES 8
#define INPUT_NAME_SIZE 17
static uint16_t input_name_addr(uint8_t n) { return (uint16_t)(EE_INPUT_NAMES + (n - 1) * INPUT_NAME_SIZE); }

static void cmd_set_system_channel_input(void)
{
	if (REQ_B(10) != cmd_req_number) {
		cmd_error_unknown();
		return;
	}
	if (!(cmd_reg_var_state & (1 << cmd_reg_state_isString))) {
		cmd_error_unknown_para();
		return;
	}
	uint8_t n = REQ_B(9);
	if (n < 1 || n > INPUT_NAMES) {
		cmd_error_cmd_oor();
		return;
	}
	cmd_req_value[INPUT_NAME_SIZE - 1] = 0;  /* 16 characters, as the output names */
	eram_write_str(input_name_addr(n), INPUT_NAME_SIZE, cmd_req_value);
	cmd_answer_ok();
}

static void cmd_set_system_channel(void)
{
	switch (req_w(cmd_req_word_three)) {
	case 0x6E61: cmd_set_system_channel_name(); break;
	case 0x696E: cmd_set_system_channel_input(); break;  /* PORT extension (#55) */
	default: cmd_error_unknown();
	}
}

/* select case lo to hi, without type-limit warnings when lo is 0 */
static int in_range(int v, int lo, int hi) { return v >= lo && v <= hi; }

static void cmd_set_system_debug(void)
{
	uint8_t b = (uint8_t)cmd_reg_var_integers[1];
	switch (req_w(cmd_req_word_three)) {
	case 0x6869: {  /* hide: value = crc16(mcuid) - level */
		uint16_t w = bas_crc16((const uint8_t *)mcuid_string, (uint8_t)strlen(mcuid_string));
		w = (uint16_t)(w - (uint16_t)cmd_reg_var_integers[1]);
		if (w <= 6) {
			set_register(BAS_REG_DEBUGHIDE, (uint8_t)w);
			cmd_answer_ok();
		} else {
			set_register(BAS_REG_DEBUGHIDE, BAS_DBGLVL_INIT_HIDE);
			cmd_error_unknown();
		}
		break;
	}
	case 0x6D6F:
		if (in_range(b, BAS_DBGLVL_MIN, BAS_DBGLVL_MAX)) {
			set_register(BAS_REG_DEBUGMODE, b);
			cmd_answer_ok();
		} else {
			cmd_error_cmd_oor();
		}
		break;
	case 0x6F75:
		if (b <= BAS_DEBUGOUT_MAX) {
			set_register(BAS_REG_DEBUGOUT, b);
			cmd_answer_ok();
		} else {
			cmd_error_cmd_oor();
		}
		break;
	default:
		cmd_error_unknown();
	}
}

/* PORT extension (#31): set system.key.info="MODEL-PCB" chooses the identity of a build that
 * serves several identical variants (key.info.list); stored in the EEPROM */
static void cmd_set_system_key(void)
{
	if (req_w(cmd_req_word_three) != 0x696E || req_w(cmd_req_word_four) != 0x0000) {
		cmd_error_unknown();
		return;
	}
	if (!identity_set(cmd_req_value)) {  /* quotes already removed by the parser */
		cmd_error_cmd_oor();
		return;
	}
	cmd_answer_ok();
}

/* PORT extension (Prüfung 19.11.2026): set system.number=20000023 stores the production number
 * ("Fertigungsnummer") of the device, up to 3 capital letters and 8 digits (#88); =0 clears it. For the flasher and
 * by hand (the original 1.10.x reported it in key.info, see identity.h). */
static void cmd_set_system_serial(void)
{
	if (req_w(cmd_req_word_three) != 0x0000) {
		cmd_error_unknown();
		return;
	}
	if (!identity_serial_set(cmd_req_value)) {  /* quotes already removed by the parser */
		cmd_error_cmd_oor();
		return;
	}
	cmd_answer_ok();
}

/* system.reinit: factory reset at the next start (deletes all settings and the tuning).
 * PORT (#81): also without FORGE_FACTORY_RESET; keeps the calibrations and the identity and
 * prints the calibrations beforehand ("note them down"), see factory.h. */
static void cmd_set_system_reinit(void)
{
	if (req_w(cmd_req_word_three) != 0x0000) {
		cmd_error_unknown();
		return;
	}
	factory_print_calibration();
	factory_request();
	cmd_answer_ok();
	mcu_reset_delayed();
}

/* system.hardware.memory.eram: writes 0x0F and 0xF0 to the whole internal EEPROM, reads back,
 * then factory reset */
static const uint16_t memory_eram_event[cmd_req_words_max] = {0x0104, 0x7379, 0x6861, 0x6D65, 0x6572};

static void hex2s(char *p, uint8_t b)
{
	static const char h[] = "0123456789ABCDEF";
	p[0] = h[b >> 4];
	p[1] = h[b & 15];
}

/* #100: the test addresses the cells themselves (eram_hw_*), not through eram_at(): on the 96ELN with
 * PCB 3.0 that shift would test 33 bytes twice and leave the last 33 untested */
static void mem_pass(uint8_t v)
{
	uint16_t e = 0;
	for (uint16_t w = 0; w <= BAS_MCU_ERAM_SIZE; w++) {
		if (eram_hw_read(w) != v)
			eram_hw_write(w, v);
		watchdog_kick();
	}
	for (uint16_t w = 0; w <= BAS_MCU_ERAM_SIZE; w++) {
		uint8_t r = eram_hw_read(w);
		if (r != v) {
			e++;
			char t[40] = "error@addr[&H";
			char *p = t + 13;
			hex2s(p, (uint8_t)(w >> 8)); p += 2;  /* hex() of a word: 4 digits */
			hex2s(p, (uint8_t)w); p += 2;
			*p++ = ']'; *p++ = '&'; *p++ = 'H'; hex2s(p, v); p += 2;
			*p++ = ':'; *p++ = '&'; *p++ = 'H'; hex2s(p, r); p += 2;
			*p = 0;
			cmd_load_header(memory_eram_event);
			cmd_answer_header();
			out_str(t);
			out_crlf();
		}
		watchdog_kick();
	}
	if (e == 0) {
		char t[12] = "ok(&H";
		hex2s(t + 5, v);
		t[7] = ')';
		t[8] = 0;
		cmd_load_header(memory_eram_event);
		cmd_answer_header();
		out_str(t);
		out_crlf();
	}
}

/* bytes the memory test must not lose (PORT #81): identity, supply and VCC calibration,
 * production number, fine tune of the main clock */
static const uint16_t mem_keep_addr[] = {0x0F00, 0x0F01, 0x0F04, 0x0F05, 0x0F06, 0x0F07, 0x0F08, 0x0F09, 0x0F0A, 0x0F0B, 0x0F0F, 0x0F10,
	CFG_VERSION_ADDR, CFG_VERSION_ADDR + 1, CFG_VERSION_ADDR + 2, CFG_VERSION_ADDR + 3,
	IDENTITY_SERIAL_ADDR, IDENTITY_SERIAL_ADDR + 1, IDENTITY_SERIAL_ADDR + 2, IDENTITY_SERIAL_ADDR + 3,
	IDENTITY_SERIAL_ADDR + 4, IDENTITY_SERIAL_ADDR + 5, IDENTITY_SERIAL_ADDR + 6, IDENTITY_SERIAL_ADDR + 7,
	IDENTITY_SERIAL_ADDR + 8, IDENTITY_SERIAL_ADDR + 9, IDENTITY_SERIAL_ADDR + 10, IDENTITY_SERIAL_ADDR + 11,
#ifdef ERAM_SI5338_CUSTOM_MCLK_FINE_TUNE
	ERAM_SI5338_CUSTOM_MCLK_FINE_TUNE, ERAM_SI5338_CUSTOM_MCLK_FINE_TUNE + 1,
#endif
};
#define MEM_KEEP (sizeof mem_keep_addr / sizeof mem_keep_addr[0])

/* system.hardware.memory.eram: memory test of the internal EEPROM, then factory reset.
 * PORT (#81): also without FORGE_FACTORY_RESET; the calibrations and the identity are kept. */
static void cmd_set_system_hardware(void)
{
	if (req_w(cmd_req_word_three) != 0x6D65 || req_w(cmd_req_word_four) != 0x6572) {
		cmd_error_unknown();
		return;
	}
	uint8_t keep[MEM_KEEP];
	cfg_changed();  /* #63: the test writes past eram_wb */
	for (uint8_t i = 0; i < MEM_KEEP; i++)
		keep[i] = eram_rb(mem_keep_addr[i]);
	factory_print_calibration();
	cmd_answer_ok();
	mem_pass(0x0F);
	mem_pass(0xF0);
	for (uint8_t i = 0; i < MEM_KEEP; i++)
		eram_wb(mem_keep_addr[i], keep[i]);
	factory_request();
	mcu_reset_delayed();
}

/* system.cfg.change=on|off: on = a series of changes follows, outputs that a change mutes stay muted
 * (auto unmute counter "on", 16383 passes); off = done, unmuted 8 passes later */
static void cmd_set_system_cfg(void)
{
	if (req_w(cmd_req_word_three) != 0x6368 || req_w(cmd_req_word_four) != 0x0000) {
		cmd_error_unknown();
		return;
	}
	if (!(cmd_reg_var_states[1] & (1 << cmd_reg_state_isBoolean))) {
		cmd_error_unknown_para();
		return;
	}
	api_autounmute_counter = cmd_reg_var_integers[1] == 0 ? BAS_API_AUTOUNMUTE_SET : BAS_API_AUTOUNMUTE_ON;
	cmd_answer_ok();
}

/* PORT extension (#63): get system.cfg.version = [number of the stored settings, loaded preset]. Both
 * the same as at the last read: nothing stored has changed since. 0 = do not cache (the values of the
 * preset are damaged and not the stored ones, #97) */
static void cmd_get_system_cfg(void)
{
	if (req_w(cmd_req_word_three) != 0x7665 || req_w(cmd_req_word_four) != 0x0000) {
		cmd_error_unknown();
		return;
	}
	store_flush();  /* a change that waits for its quiet time belongs to this number */
	uint32_t v = cfg_version();
	cmd_answer_header();
	out_chr('[');
	out_u32(store_values_bad ? 0 : v);
	out_chr(',');
	out_u16(store_preset);
	out_chr(']');
	out_crlf();
}

/* PORT extension (#40): system.startup.N="<command>" stores a start command (N 1..8, up to
 * 32 characters, "" deletes), written with ':' instead of '=' (e.g. "set.1 gain.out.2:150"):
 * the parser keeps only the text after the last '='. The commands run once after the first
 * preset load of a start.
 * Commands that restart or reset the device are refused (endless restart). */
static void cmd_set_system_startup(void)
{
	if (REQ_B(8) != cmd_req_number || req_w(cmd_req_word_four) != 0x0000) {
		cmd_error_unknown();
		return;
	}
	if (!(cmd_reg_var_state & (1 << cmd_reg_state_isString))) {
		cmd_error_unknown_para();
		return;
	}
	uint8_t i = REQ_B(7);
	if (i < 1 || i > ERAM_SYS_INIT_SETS_ERAM_COUNT || strlen(cmd_req_value) >= ERAM_SYS_INIT_SETS_ERAM_SIZE
	    || strstr(cmd_req_value, "system.boot") || strstr(cmd_req_value, "system.reinit")
	    || strstr(cmd_req_value, "system.startup")) {
		cmd_error_cmd_oor();
		return;
	}
	eram_write_str(ERAM_EL(SYS_INIT_SETS_ERAM, i), ERAM_SYS_INIT_SETS_ERAM_SIZE, cmd_req_value);
	cmd_answer_ok();
}

static void print_startup(uint8_t i)
{
	char l[ERAM_SYS_INIT_SETS_ERAM_SIZE + 1];
	sys_init_get(i, l);
	REQ_B(8) = cmd_req_number;
	REQ_B(7) = i;
	cmd_answer_header();
	Q(); out_str(l); Q();
	out_crlf();
}

/* PORT extension (#67): get system.startup.time = ms from the clock start to each start phase
 * (include/boottime.h, BT_REGISTERS … BT_UNMUTED), -1 = not reached; last: ms in the bootloader before */
static void startup_time(void)
{
	out_str(" <.");
	out_u16(REQ_B(cmd_req_receiver));
	out_str(" system.startup.time=[");
	for (uint8_t i = 1; i < BT_COUNT; i++) {
		if (i > 1)
			out_chr(',');
		uint16_t t = boot_time_ms(i);
		if (i == BT_BOOTLOADER)
			out_u16(t == 0xFFFF ? 0 : t - 1);  /* stored + 1 (0 = never set) */
		else if (t == 0xFFFF)
			out_str("-1");
		else
			out_u16(t);
	}
	out_chr(']');
	out_crlf();
}

/* PORT extension: get system.uptime = s since power-on (bootloader included), ms as [s, ms] */
static void cmd_get_system_uptime(void)
{
	if (req_w(cmd_req_word_three) != 0x0000) { cmd_error_unknown(); return; }
	uint32_t ms = boot_uptime_ms();
	cmd_answer_header();
	out_chr('[');
	out_u32(ms / 1000u);
	out_chr(',');
	out_u16((uint16_t)(ms % 1000u));
	out_chr(']');
	out_crlf();
}

static void cmd_get_system_startup(void)
{
	if (req_w(cmd_req_word_three) == 0x7469 && req_w(cmd_req_word_four) == 0x0000) {
		startup_time();
	} else if (req_w(cmd_req_word_three) == 0x002A) {
		for (uint8_t i = 1; i <= ERAM_SYS_INIT_SETS_ERAM_COUNT; i++)
			print_startup(i);
	} else if (REQ_B(8) == cmd_req_number && req_w(cmd_req_word_four) == 0x0000) {
		uint8_t i = REQ_B(7);
		if (i >= 1 && i <= ERAM_SYS_INIT_SETS_ERAM_COUNT)
			print_startup(i);
		else
			cmd_error_cmd_oor();
	} else {
		cmd_error_unknown();
	}
}

/* PORT extension (#46): supply voltage monitoring, see include/supply.h.
 *   get system.supply          [VCC mV, supply mV or -1]
 *   get system.supply.raw      [VCC raw, GVOL1, GVOL2]
 *   system.supply.source       0 off, 1 = GVOL1, 2 = GVOL2
 *   system.supply.cal          [raw1,mV1,raw2,mV2]
 *   system.supply.low          mV, 0 = off (event system.supply=low/ok)
 *   system.supply.mute         0/1: mute the outputs while low
 *   set system.supply.vcc=mV   calibrate VCC to a multimeter value; get: gain in 1/10000 */
static void out_list(const int16_t *v, uint8_t n)
{
	cmd_answer_header();
	out_chr('[');
	for (uint8_t i = 0; i < n; i++) {
		if (i)
			out_chr(',');
		out_i16(v[i]);
	}
	out_chr(']');
	out_crlf();
}

/* PORT extension (#54): get system.limits = the limits a GUI needs, read from the tables of this
 * build instead of being built into the GUI:
 *   system.limits         = ["biquad","types","out","in","names"]
 *   system.limits.biquad  = [f min, f max, gain min, gain max, q min, q max, b min, b max]
 *                           (Hz, 0.1 dB, 1/1000, Hz; data_ranges_biquad_*, as biquad.CH.N clamps)
 *   system.limits.types   = biquad types this build computes
 *   system.limits.out     = [samples per DSP, DSP of output 1, …]   (delay memory, issue #53)
 *   system.limits.in      = [samples per DSP, DSP of input 1, …]    ([] without input delays)
 *   system.limits.names   = [characters of an output name, of an input name]
 * The header is written here: the words are not in the header tables. */
static void limits_header(const char *word)
{
	out_str(" <.");
	out_u16(REQ_B(cmd_req_receiver));
	out_str(" system.limits");
	out_str(word);
	out_chr('=');
}

static void out_u16_list(const uint16_t *v, uint8_t n)
{
	out_chr('[');
	for (uint8_t i = 0; i < n; i++) {
		if (i)
			out_chr(',');
		out_u16(v[i]);
	}
	out_chr(']');
	out_crlf();
}

static void cmd_get_system_limits(void)
{
	int16_t v[10];
	switch (req_w(cmd_req_word_three)) {
	case 0x0000:
		limits_header("");
		out_str("[\"biquad\",\"types\",\"out\",\"in\",\"names\"]");
		out_crlf();
		break;
	case 0x6269:  /* biquad: values 2..5 of the range tables (f, gain, q, b) */
		for (uint8_t c = 2; c <= 5; c++) {
			v[2 * (c - 2)] = (int16_t)BAS_LOOKUP_W(data_ranges_biquad_min_I, c);
			v[2 * (c - 2) + 1] = (int16_t)BAS_LOOKUP_W(data_ranges_biquad_max_I, c);
		}
		limits_header(".biquad");
		out_chr('[');
		for (uint8_t i = 0; i < 8; i++) {
			if (i)
				out_chr(',');
			out_i16(v[i]);
		}
		out_chr(']');
		out_crlf();
		break;
	case 0x7479: {  /* types: the original 0..20 (17 band pass by the port) and the port's 21, 22 */
		uint16_t t[DSP_BQTYPE_PHASE_ANGLE + 1];
		for (uint8_t i = 0; i <= DSP_BQTYPE_PHASE_ANGLE; i++)
			t[i] = i;
		limits_header(".types");
		out_u16_list(t, DSP_BQTYPE_PHASE_ANGLE + 1);
		break;
	}
	case 0x6F75: {  /* out */
		uint16_t t[BAS_FLOW_MAX_OUT_CHANNEL + 1];
		t[0] = DELAY_MEM_SAMPLES;  /* delay.N units (Prüfung 19.11.2026) */
		for (uint8_t i = 1; i <= BAS_FLOW_MAX_OUT_CHANNEL; i++)
			t[i] = BAS_LOOKUP_B(data_flow_pair_delay_dsp, i);
		limits_header(".out");
		out_u16_list(t, BAS_FLOW_MAX_OUT_CHANNEL + 1);
		break;
	}
	case 0x696E: {  /* in */
		limits_header(".in");
#if BAS_FEATURE_INPUT_DELAY > 0
		uint16_t t[BAS_STORE_DELAY_IN_COUNT + 1];
		t[0] = DELAY_MEM_SAMPLES;  /* delay.N units (Prüfung 19.11.2026) */
		for (uint8_t i = 1; i <= BAS_STORE_DELAY_IN_COUNT; i++)
			t[i] = BAS_LOOKUP_B(data_flow_pair_delay_in_dsp, i);
		out_u16_list(t, BAS_STORE_DELAY_IN_COUNT + 1);
#else
		out_str("[]");
		out_crlf();
#endif
		break;
	}
	case 0x6E61: {  /* names */
		uint16_t t[2] = {ERAM_CHANNEL_NAMES_SIZE - 1, INPUT_NAME_SIZE - 1};
		limits_header(".names");
		out_u16_list(t, 2);
		break;
	}
	default:
		cmd_error_unknown();
	}
}

/* PORT extension (#52): get system.vu = RMS level of the mixer inputs G1..G8 for the level
 * meter of the GUI (gain scale, 255 = 0 dBFS, 0 = no signal). Asking keeps the measurement
 * running for 3 s (level.h). */
static void cmd_get_system_vu(void)
{
	uint8_t u[8];
	int16_t v[8];
	if (req_w(cmd_req_word_three) == 0x6F75 && req_w(cmd_req_word_four) == 0x0000) {
		/* PORT extension (#52, step 2): get system.vu.out = outputs 1..8 */
		if (!level_vu_out_get(u)) {
			cmd_error_unknown();
			return;
		}
	} else if (req_w(cmd_req_word_three) == 0x7370 && req_w(cmd_req_word_four) == 0x0000) {
		/* PORT extension (#91): get system.vu.spdif = [L, R] at the tap of the S/PDIF output
		 * (core 1 DO7/DO8 = mixer outputs 1/2 before the output chains, #82) */
		if (!level_vu_spdif_get(u)) {
			cmd_error_unknown();
			return;
		}
		v[0] = u[0];
		v[1] = u[1];
		out_list(v, 2);
		return;
	} else if (req_w(cmd_req_word_three) != 0x0000 || !level_inputs_known()) {
		cmd_error_unknown();  /* #90: no false zeros where the input addresses are not known */
		return;
	} else
		level_vu_get(u);
	for (uint8_t i = 0; i < 8; i++)
		v[i] = u[i];
	out_list(v, 8);
}

/* PORT extension (#47): dynamic biquad pools.
 *   get system.biquads    = [[channel, core, biquads, minimum, pool of the core], …] in pool order
 *                           ([] without pools)
 *   set system.biquads.K  = [biquads of the channels of core K in pool order]; the sum must not
 *                           exceed the pool of the core (core 1 has spare biquads, step 7). The stored presets move along (band b stays band b,
 *                           new bands start as defaults), then the MCU restarts and writes the new
 *                           DSP program. */
static void cmd_get_system_biquads(void)
{
	if (req_w(cmd_req_word_three) != 0x0000) {
		cmd_error_unknown();
		return;
	}
	cmd_answer_header();
	out_chr('[');
	for (uint8_t k = 1; k <= dsp_pool_cores(); k++) {
		uint8_t first, n = dsp_pool_channels(k, &first);
		for (uint8_t i = 0; i < n; i++) {
			uint8_t q = (uint8_t)(first + i);
			if (q)
				out_chr(',');
			out_chr('[');
			out_u16(dsp_pool_channel(q));
			out_chr(',');
			out_u16(k);
			out_chr(',');
			out_u16(dsp_pool_len(q));
			out_chr(',');
			out_u16(dsp_pool_min(q));
			out_chr(',');
			out_u16(dsp_pool_size(k));
			out_chr(']');
		}
	}
	out_chr(']');
	out_crlf();
}

static void cmd_set_system_biquads(void)
{
	uint8_t first, len[8];
	if (REQ_B(8) != cmd_req_number) {
		cmd_error_unknown();
		return;
	}
	uint8_t k = REQ_B(7);
	uint8_t n = dsp_pool_channels(k, &first);
	if (n == 0 || cmd_reg_var_count != n) {
		cmd_error_cmd_oor();
		return;
	}
	uint8_t same = 1;
	for (uint8_t i = 0; i < n; i++) {
		int16_t v = cmd_reg_var_integers[i + 1];
		if (v < 1 || v > 255) {
			cmd_error_cmd_oor();
			return;
		}
		len[i] = (uint8_t)v;
		same &= len[i] == dsp_pool_len((uint8_t)(first + i));
	}
	if (same) {
		cmd_answer_ok();
		return;
	}
	if (dsp_pool_set(k, len)) {
		cmd_error_cmd_oor();
		return;
	}
	cmd_answer_ok();
	mcu_reset_delayed();
}

static void cmd_get_system_supply(void)
{
	int16_t v[4];
	switch (req_w(cmd_req_word_three)) {
	case 0x0000:
		v[0] = (int16_t)supply_vcc_mv();
		v[1] = supply_ext_mv();
		out_list(v, 2);
		break;
	case 0x7261:
		v[0] = (int16_t)supply_vcc_raw();
		v[1] = (int16_t)supply_gvol_raw(1);
		v[2] = (int16_t)supply_gvol_raw(2);
		out_list(v, 3);
		break;
	case 0x736F: cmd_answer_header(); out_u16(supply_source()); out_crlf(); break;
	case 0x6361: supply_get_cal(v); out_list(v, 4); break;
	case 0x6C6F: cmd_answer_header(); out_u16(supply_low_mv()); out_crlf(); break;
	case 0x6D75: cmd_answer_header(); out_u16(supply_mute()); out_crlf(); break;
	case 0x7663: cmd_answer_header(); out_u16(supply_vcc_gain()); out_crlf(); break;
	default: cmd_error_unknown();
	}
}

/* PORT extension (#72): get system.timing = longest run in ms of each task of the main loop since
 * the start (src/loopcall.c, order of the LT_ ids), then the longest pass and the number of passes
 * over 100 ms; set system.timing=0 starts the measurement again */
extern uint16_t loop_max_ms[];
extern uint16_t loop_slow;
#define LOOP_TASKS 19
static void cmd_get_system_timing(void)
{
	if (req_w(cmd_req_word_three) != 0x0000) { cmd_error_unknown(); return; }
	cmd_answer_header();
	out_chr('[');
	for (uint8_t i = 0; i < LOOP_TASKS; i++) {
		out_u16(loop_max_ms[i]);
		out_chr(',');
	}
	out_u16(loop_slow);
	out_chr(']');
	out_crlf();
}
static void cmd_set_system_timing(void)
{
	if (req_w(cmd_req_word_three) != 0x0000 || cmd_reg_var_integers[1] != 0) { cmd_error_cmd_oor(); return; }
	for (uint8_t i = 0; i < LOOP_TASKS; i++)
		loop_max_ms[i] = 0;
	loop_slow = 0;
	cmd_answer_ok();
}

/* PORT extension (#71): set system.kmh = speed for the GALA block (source 0), 0..300 km/h; it
 * holds for the block's timeout. Without the change mute of the other system commands: a car
 * sends it several times per second. get system.kmh = [km/h, volume boost 0.1 dB, bass boost
 * 0.1 dB, source] (source 255 = no GALA block on) */
static void cmd_set_system_kmh(void)
{
	int16_t a = cmd_reg_var_integers[1];
	if (req_w(cmd_req_word_three) != 0x0000) { cmd_error_unknown(); return; }
	if (a < 0 || !gala_set_kmh((uint16_t)a)) { cmd_error_cmd_oor(); return; }
	cmd_answer_ok();
}

static void cmd_get_system_kmh(void)
{
	if (req_w(cmd_req_word_three) != 0x0000) { cmd_error_unknown(); return; }
	cmd_answer_header();
	out_chr('[');
	out_u16(gala_kmh());
	out_chr(',');
	out_u16(gala_vol_tenths());
	out_chr(',');
	out_u16((uint16_t)(gala_bass_hundredths() / 10));
	out_chr(',');
	out_u16(gala_source());
	out_chr(']');
	out_crlf();
}

/* PORT extension (#68): system.shutdown.hold = ms remote out stays on after ACC off (muted) */
static void cmd_set_system_shutdown(void)
{
	int16_t a = cmd_reg_var_integers[1];
	if (req_w(cmd_req_word_three) != 0x686F) { cmd_error_unknown(); return; }
	if (a < 0 || !modc_set_shutdown_hold_ms((uint16_t)a)) { cmd_error_cmd_oor(); return; }
	cmd_answer_ok();
}

/* PORT extension (#82): system.spdif.out = 0 input scan (as the original), 1 = S/PDIF output from
 * the DSP (mixer rows 3/4 of core 1 = output 1/2 before the output chains, CT7302 0x22 on I2S IN-2); out of range without a second CT7302 or with the
 * four channel option */
static void cmd_set_system_spdif(void)
{
#if BAS_MODUL_CT7302 > 0
	int16_t a = cmd_reg_var_integers[1];
	uint16_t w3 = req_w(cmd_req_word_three);
	if (w3 == 0x7261) {   /* PORT (#83): system.spdif.rate in kHz, 0 = reference clock */
		if (a < 0 || a > 255 || !ct7302_set_spdif_rate((uint8_t)a)) { cmd_error_cmd_oor(); return; }
		cmd_answer_ok();
		return;
	}
	if (w3 == 0x686F) {   /* PORT (#95): system.spdif.hold = 1 hold the input scan while the active S/PDIF input is locked */
		if (a < 0 || a > 1 || !ct7302_set_spdif_hold((uint8_t)a)) { cmd_error_cmd_oor(); return; }
		cmd_answer_ok();
		return;
	}
	if (w3 != 0x6F75) { cmd_error_unknown(); return; }
	if (a < 0 || a > 1 || !ct7302_set_spdif_out((uint8_t)a)) { cmd_error_cmd_oor(); return; }
	cmd_answer_ok();
#else
	cmd_error_unknown();
#endif
}

static void cmd_get_system_spdif(void)
{
#if BAS_MODUL_CT7302 > 0
	uint16_t w3 = req_w(cmd_req_word_three);
	if (w3 != 0x6F75 && w3 != 0x7261 && w3 != 0x686F && w3 != 0x7265) { cmd_error_unknown(); return; }
	cmd_answer_header();
	out_u16(w3 == 0x7265 ? ct7302_20_resets : w3 == 0x7261 ? ct7302_spdif_rate() : w3 == 0x686F ? ct7302_spdif_hold() : ct7302_spdif_out_dsp());
	out_crlf();
#else
	cmd_error_unknown();
#endif
}

static void cmd_get_system_shutdown(void)
{
	if (req_w(cmd_req_word_three) != 0x686F) { cmd_error_unknown(); return; }
	cmd_answer_header();
	out_u16(modc_shutdown_hold_ms());
	out_crlf();
}

static void cmd_set_system_supply(void)
{
	int16_t a = cmd_reg_var_integers[1];
	switch (req_w(cmd_req_word_three)) {
	case 0x736F:
		if (a < 0 || a > 2) { cmd_error_cmd_oor(); return; }
		supply_set_source((uint8_t)a);
		break;
	case 0x6361: {
		int16_t c[4];
		if (cmd_reg_var_count != 4) { cmd_error_cmd_oor(); return; }
		for (uint8_t i = 0; i < 4; i++)
			c[i] = cmd_reg_var_integers[i + 1];
		if (!supply_set_cal(c)) { cmd_error_cmd_oor(); return; }
		break;
	}
	case 0x6C6F:
		if (a < 0) { cmd_error_cmd_oor(); return; }
		supply_set_low_mv((uint16_t)a);
		break;
	case 0x6D75:
		if (a != 0 && a != 1) { cmd_error_cmd_oor(); return; }
		supply_set_mute((uint8_t)a);
		break;
	case 0x7663:
		if (a < 2000 || a > 4000 || !supply_set_vcc_mv((uint16_t)a)) { cmd_error_cmd_oor(); return; }
		break;
	default: cmd_error_unknown(); return;
	}
	cmd_answer_ok();
}

/* --- dispatch tables (PORT): one row per system command. The first two letters of the name are
 * the command word the parser keeps (e.g. "temperature" = 0x7465). The rest of the row lists the
 * paths below it for get/set system.help, '|'-separated; an empty first path = the bare command,
 * N/K = number, * = all. A new row is dispatched and listed in the help at the same time. */
#ifndef PROGMEM
#define PROGMEM
#endif
#define SYS_SPEC_STR(spec, fn) spec "\n"
#define SYS_FN(spec, fn) fn,
typedef void (*sys_fn)(void);

/* index of the row of command word w in a table of '\n'-terminated specs, -1 if none */
static int8_t sys_find(const char *spec, uint8_t n, uint16_t w)
{
	const uint8_t *p = (const uint8_t *)spec;
	for (uint8_t i = 0; i < n; i++) {
		if ((uint16_t)(bas_data_byte(p) << 8 | bas_data_byte(p + 1)) == w)
			return (int8_t)i;
		while (bas_data_byte(p++) != '\n')
			;
	}
	return -1;
}

static void sys_call(const sys_fn *t, int8_t i)
{
#ifdef __AVR__
	sys_fn fn = (sys_fn)pgm_read_ptr(&t[i]);
#else
	sys_fn fn = t[i];
#endif
	fn();
}

/* "get system.vu", "get system.vu.out", … for one table */
static void sys_help(const char *spec, uint8_t n, const char *verb, uint8_t *first)
{
	const uint8_t *p = (const uint8_t *)spec;
	for (uint8_t i = 0; i < n; i++) {
		const uint8_t *name = p;
		uint8_t len = 0;
		while (bas_data_byte(p) != '|' && bas_data_byte(p) != '\n') {
			p++;
			len++;
		}
		do {  /* one entry per path; a row without paths is the bare command */
			if (bas_data_byte(p) == '|')
				p++;
			if (!*first)
				out_chr(',');
			*first = 0;
			Q();
			out_str(verb);
			out_str(" system.");
			for (uint8_t k = 0; k < len; k++)
				out_chr((char)bas_data_byte(name + k));
			for (; bas_data_byte(p) != '|' && bas_data_byte(p) != '\n'; p++)
				out_chr((char)bas_data_byte(p));
			Q();
		} while (bas_data_byte(p) == '|');
		p++;  /* '\n' */
	}
}

static void cmd_set_system_errors(void);
#define SYS_SET(X) \
	X("baud|.N|.usb", cmd_set_system_baud) /* .usb: PORT extension (#62) */ \
	X("biquads|.K", cmd_set_system_biquads) /* PORT extension (#47) */ \
	X("boot", cmd_set_system_boot) \
	X("cfg|.change", cmd_set_system_cfg) \
	X("channel|.in.N|.name.N", cmd_set_system_channel) \
	X("debug|.hide|.mode|.out", cmd_set_system_debug) \
	X("dsp|.limiter.N|.limiter.attack|.limiter.release|.trace", cmd_set_system_dsp) /* PORT extension (#58, #94) */ \
	X("errors", cmd_set_system_errors) /* PORT extension: =0 empties the counters */ \
	X("hardware|.memory.eram", cmd_set_system_hardware) \
	X("key|.info", cmd_set_system_key) \
	X("reinit", cmd_set_system_reinit) \
	X("number", cmd_set_system_serial) /* PORT extension: production number */ \
	X("sd|.backup.N|.backup.eeprom|.backup.flash|.backup.preset|.restore.N|.restore.eeprom|.restore.preset|.close|.create|.delete|.export|.open|.seek|.write", cmd_set_system_sd) /* PORT extension (#24, #61) */ \
	X("startup|.N", cmd_set_system_startup) /* PORT extension (#40) */ \
	X("supply|.cal|.low|.mute|.source|.vcc", cmd_set_system_supply) /* PORT extension (#46) */ \
	X("shutdown|.hold", cmd_set_system_shutdown) /* PORT extension (#68) */ \
	X("spdif|.out|.rate|.hold", cmd_set_system_spdif) /* PORT extension (#82, #83, #95) */ \
	X("timing", cmd_set_system_timing) /* PORT extension (#72) */ \
	X("kmh", cmd_set_system_kmh) /* PORT extension (#71) */ \

static const char sys_set_spec[] PROGMEM = SYS_SET(SYS_SPEC_STR);
static const sys_fn sys_set_fn[] PROGMEM = { SYS_SET(SYS_FN) };
#define SYS_SET_N (sizeof sys_set_fn / sizeof sys_set_fn[0])

/* PORT (#79): set system.* mutes the outputs for a moment (the original, for every subcommand). Commands
 * that do not touch the audio path keep the sound: the USB rate (the app and the GUI switch it on every
 * connect, the sound dropped for 1.2 s), the card file commands (reading the log or a backup chopped
 * the sound into 1.2 s pieces), the error counters and the timings. sd.restore rewrites the tuning and
 * still mutes. The limiter is set by ear (#108): dragging a value kept the outputs silent. */
static uint8_t system_set_mutes(void)
{
	uint16_t w2 = req_w(cmd_req_word_two), w3 = req_w(cmd_req_word_three);
	if (w2 == 0x6B6D) return 0;                     /* kmh (#71) */
	if (w2 == 0x6261 && w3 == 0x7573) return 0;     /* baud.usb */
	if (w2 == 0x7364 && w3 != 0x7265) return 0;     /* sd.*, not sd.restore */
	if (w2 == 0x6572 || w2 == 0x7469) return 0;     /* errors, timing */
	if (w2 == 0x6E75) return 0;                     /* number */
	if (w2 == 0x6473 && w3 == 0x6C69) return 0;     /* dsp.limiter (#108) */
	if (w2 == 0x7370 && w3 == 0x686F) return 0;     /* spdif.hold (#95): only the scan of (22) */
	return 1;
}

void cmd_set_system(void)
{
	if (req_w(cmd_req_word_two) == 0x6B6D) {  /* PORT (#71): system.kmh without the change mute */
		cmd_set_system_kmh();
		return;
	}
	if (system_set_mutes())
		api_set_out_mute_change();
	int8_t i = sys_find(sys_set_spec, SYS_SET_N, req_w(cmd_req_word_two));
	if (i >= 0)
		sys_call(sys_set_fn, i);
	else
		cmd_error_unknown();
}

/* --- get ----------------------------------------------------------------------- */

static void print_channel_name(uint8_t a)
{
	char n[ERAM_CHANNEL_NAMES_SIZE];
	eram_read_str(ERAM_EL(CHANNEL_NAMES, a), sizeof n, n);
	cmd_answer_header();
	Q(); out_str(n); Q();
	out_crlf();
}

static void print_input_name(uint8_t n)
{
	char t[INPUT_NAME_SIZE];
	eram_read_str(input_name_addr(n), sizeof t, t);
	if ((uint8_t)t[0] == 0xFF)
		t[0] = 0;
	cmd_answer_header();
	Q(); out_str(t); Q();
	out_crlf();
}

static void cmd_get_system_channel(void)
{
	if (req_w(cmd_req_word_three) == 0x696E) {  /* PORT extension (#55): system.channel.in.N */
		if (req_w(cmd_req_word_four) == 0x002A) {
			REQ_B(10) = cmd_req_number;
			for (uint8_t n = 1; n <= INPUT_NAMES; n++) {
				REQ_B(9) = n;
				print_input_name(n);
			}
		} else if (REQ_B(10) == cmd_req_number && REQ_B(9) >= 1 && REQ_B(9) <= INPUT_NAMES) {
			print_input_name(REQ_B(9));
		} else {
			cmd_error_cmd_oor();
		}
		return;
	}
	if (req_w(cmd_req_word_three) != 0x6E61) {
		cmd_error_unknown();
		return;
	}
	if (req_w(cmd_req_word_four) == 0x002A) {
		REQ_B(10) = cmd_req_number;
		for (uint8_t a = 1; a <= BAS_FLOW_MAX_OUT_CHANNEL; a++) {
			REQ_B(9) = a;
			print_channel_name(a);
		}
	} else if (REQ_B(10) == cmd_req_number) {
		uint8_t a = REQ_B(9);
		if (a >= 1 && a <= BAS_FLOW_MAX_OUT_CHANNEL)
			print_channel_name(a);
		else
			cmd_error_cmd_oor();
	} else {
		cmd_error_unknown();
	}
}

static void cmd_get_system_cycles(void)
{
	cmd_answer_header();
	out_u16(eram_rw(ERAM_DEVICE_BOOTCYCLES_ERAM));
	out_crlf();
}

static void cmd_get_system_debug(void)
{
	switch (req_w(cmd_req_word_three)) {
	case 0x6D6F: cmd_answer_header(); out_u16(registers[BAS_REG_DEBUGMODE]); out_crlf(); break;
	case 0x6F75: cmd_answer_header(); out_u16(registers[BAS_REG_DEBUGOUT]); out_crlf(); break;
	default: cmd_error_unknown();
	}
}

/* PORT extension: set system.errors=0 empties the error counters */
static void cmd_set_system_errors(void)
{
	if (req_w(cmd_req_word_three) != 0x0000 || (cmd_reg_var_state & (1 << cmd_reg_state_isString))) {
		cmd_error_unknown();
		return;
	}
	if (cmd_reg_var_integers[1] != 0) {
		cmd_error_cmd_oor();
		return;
	}
	errorcount_clear();
	cmd_answer_ok();
}

static void cmd_get_system_errors(void)
{
	if (req_w(cmd_req_word_three) != 0x0000) {
		cmd_error_unknown();
		return;
	}
	cmd_answer_header();
	out_chr('[');
	uint8_t c = 0;
	for (uint8_t i = 1; i <= BAS_ERROR_COUNT_MAX; i++) {
		if (error_count_type[i] < 0xFF) {
			if (c > 0)
				out_chr(',');
			out_chr('[');
			out_u16(error_count_type[i]);
			out_chr(',');
			out_u16(eram_rw(ERAM_EL(ERROR_COUNT_ERAM, i)));
			out_chr(']');
			c++;
		}
	}
	out_chr(']');
	out_crlf();
}

static void cmd_get_system_echo(void)
{
	cmd_answer_header();
	Q(); out_str(cmd_req_value); Q();
	out_crlf();
}

static void cmd_get_system_firmware(void)
{
	/* the BASCOM select repeats word two, kept */
	if (req_w(cmd_req_word_two) != 0x6669) {
		cmd_error_unknown();
		return;
	}
	switch (req_w(cmd_req_word_three)) {
	case 0x0000:
		/* version(2): protocol level of the BASCOM firmware, the GUI decides features by it */
		cmd_answer_header();
		Q(); out_str(FW_COMPAT_VERSION); Q();
		out_crlf();
		break;
	case 0x706F:
		/* NEW (not in BASCOM, which answers "unknown command"): system.firmware.port;
		 * ".port" is not in the header tables, so the header is written here */
		out_str(" <.");
		out_u16(REQ_B(cmd_req_receiver));
		out_str(" system.firmware.port=");
		Q(); out_str(FW_VERSION_STR); Q();
		out_crlf();
		break;
	default:
		cmd_error_unknown();
	}
}

#define XSTR(x) STR(x)
#define STR(x) #x

static void cmd_get_system_info(void)
{
	if (req_w(cmd_req_word_three) != 0x0000) {
		cmd_error_unknown();
		return;
	}
	cmd_answer_header();
	out_str("[\"");
	out_str(identity_model());
	out_str("\","
	        XSTR(BAS_FLOW_SAMPLE_RATE) "," XSTR(BAS_FLOW_MAX_AD_PAIR) ","
	        XSTR(BAS_FLOW_MAX_SPDIF_PAIR) "," XSTR(BAS_FLOW_MAX_OUT_PAIRS) ","
	        XSTR(BAS_MODUL_MAX_PRESET) ",32]");
	out_crlf();
}

static void cmd_get_system_key_info(void)
{
	switch (req_w(cmd_req_word_four)) {
	case 0x0000:
		cmd_answer_header();
		Q();
		out_str(BAS_VENDOR_ID "-");
		out_str(identity_model());
		out_chr('-');
		out_str(identity_board());
		out_chr('-');
		out_str(mcuid_string);
		out_str("-CCBYNCSA-" FW_BUILD_DATE "-MDD");
		Q();
		out_crlf();
		break;
	case 0x626F:
		cmd_answer_header();
		Q(); out_str(identity_board()); Q();
		out_crlf();
		break;
	case 0x7479:
		cmd_answer_header();
		Q(); out_str(identity_model()); Q();
		out_crlf();
		break;
	case 0x7665:
		cmd_answer_header();
		Q(); out_str(BAS_VENDOR_ID_LARGE); Q();
		out_crlf();
		break;
	case 0x6C69: {  /* PORT extension (#31): key.info.list = identities this build can take */
		char buf[16];
		cmd_answer_header();
		out_chr('[');
		for (uint8_t i = 0; i < identity_count(); i++) {
			if (i)
				out_chr(',');
			Q(); out_str(identity_name(i, buf)); Q();
		}
		out_chr(']');
		out_crlf();
		break;
	}
	default:
		cmd_error_unknown();
	}
}

static void cmd_get_system_key(void)
{
	switch (req_w(cmd_req_word_three)) {
	case 0x696E: cmd_get_system_key_info(); break;
	default: cmd_error_unknown();
	}
}

/* PORT extension: get system.number = "20000023", "" when not known */
static void cmd_get_system_serial(void)
{
	if (req_w(cmd_req_word_three) != 0x0000) {
		cmd_error_unknown();
		return;
	}
	char buf[IDENTITY_SERIAL_LEN + 1];
	identity_serial(buf);
	cmd_answer_header();
	Q(); out_str(buf); Q();
	out_crlf();
}

static void cmd_get_system_ping(void)
{
	if (req_w(cmd_req_word_three) == 0x0000) {
		cmd_answer_header();
		out_str("\"pong\"");
		out_crlf();
	} else {
		cmd_error_unknown();
	}
}

/* lookupstr(i, label) on a table of NUL-terminated strings */
static void out_lookupstr(const uint8_t *t, uint8_t i)
{
	uint16_t p = 0;
	while (i--)
		while (bas_data_byte(&t[p++]) != 0)
			;
	for (uint8_t c; (c = bas_data_byte(&t[p])) != 0; p++)
		out_chr((char)c);
}

static void cmd_get_system_feature(void)
{
	if (req_w(cmd_req_word_three) != 0x6174) {  /* attributes */
		cmd_error_unknown();
		return;
	}
	uint8_t a = BAS_FEATURE_ATTRIBUTES_NULL;
	switch (req_w(cmd_req_word_four)) {
	case 0x0000: cmd_answer_header(); out_str(BAS_FEATURE_ATTRIBUTES); out_crlf(); return;
	case 0x6672: a = BAS_FEATURE_ATTRIBUTES_FR; break;
	case 0x6877: a = BAS_FEATURE_ATTRIBUTES_HW; break;
	case 0x6F61: a = BAS_FEATURE_ATTRIBUTES_OA; break;
	case 0x6F62: a = BAS_FEATURE_ATTRIBUTES_OB; break;
	}
	if (a == BAS_FEATURE_ATTRIBUTES_NULL) {
		cmd_error_unknown();
		return;
	}
	cmd_two_character = req_w(cmd_req_word_four);
	cmd_answer_header();
	if (a == BAS_FEATURE_ATTRIBUTES_HW) {  /* expected and found peripherals */
		out_chr('[');
		out_u16(BAS_CHK_CHANNEL_OPEN); out_chr(','); out_u16(channel_open); out_chr(',');
		out_u16(hw_check_expected_dsp()); out_chr(','); out_u16(hardware_dsp); out_chr(',');
		out_u16(hw_check_expected_other()); out_chr(',');  /* PORT fix #32 */ out_u16(hardware_other);
		out_chr(']');
	} else {
		out_lookupstr(data_feature_attributes, a);
	}
	out_crlf();
}

static void cmd_get_system_gui(void)
{
	if (req_w(cmd_req_word_three) != 0x7061) {  /* panes */
		cmd_error_unknown();
		return;
	}
	uint8_t a = BAS_GUI_PANES_NULL;
	switch (req_w(cmd_req_word_four)) {
	case 0x0000: cmd_answer_header(); out_str(BAS_GUI_PANES); out_crlf(); return;
	case 0x6271: a = BAS_GUI_PANES_BQ; break;
	case 0x696E: a = BAS_GUI_PANES_IN; break;
	case 0x6F75: a = BAS_GUI_PANES_OU; break;
	case 0x7379: a = BAS_GUI_PANES_SY; break;
	}
	if (a == BAS_GUI_PANES_NULL) {
		cmd_error_unknown();
		return;
	}
	cmd_two_character = req_w(cmd_req_word_four);
	cmd_answer_header();
	out_lookupstr(data_gui_panes, a);
	out_crlf();
}

static void cmd_get_system_poti(void)
{
	switch (req_w(cmd_req_word_three)) {
	case 0x2301: cmd_answer_header(); out_u16(events_adc_values[1]); out_crlf(); break;
	case 0x2302: cmd_answer_header(); out_u16(events_adc_values[2]); out_crlf(); break;
	default: cmd_error_unknown();
	}
}

/* str(d, 2) */
static void out_fixed2(double d)
{
	int32_t v = bas_round_i32(d * 100.0);
	if (v < 0) {
		out_chr('-');
		v = -v;
	}
	out_u16((uint16_t)(v / 100));
	out_chr('.');
	out_chr((char)('0' + v / 10 % 10));
	out_chr((char)('0' + v % 10));
}

static void cmd_get_system_temp(void)
{
	if (events_adc_values[4] < events_adc_McuMaxTempOOR) {
		cmd_answer_header();
		out_str("nop");
		out_crlf();
		return;
	}
	double d = (double)(int32_t)events_adc_values[4] * events_adc_temp_correction;  /* kelvin */
	switch (req_w(cmd_req_word_three)) {
	case 0x0000:
	case 0x6B65: break;                                    /* kelvin */
	case 0x6365: d -= BAS_EVENTS_ADC_KELVIN2CELCIUS; break; /* celsius */
	case 0x6661: d = (d - BAS_EVENTS_ADC_KELVIN2CELCIUS) * 1.8 + 32; break;
	default: cmd_error_unknown(); return;
	}
	cmd_answer_header();
	out_fixed2(d);
	out_crlf();
}

/* PORT extension (diagnostics for #22): get system.hardware.boot.N reads 64 bytes of the boot
 * section (0x40000 + (N-1)*64, N 1..128) read-only, as hex. Shows whether the lock bits (BLBB) allow
 * the application to read the bootloader (WLOCK) or not (RWLOCK: the MCU returns no data). */
static void cmd_get_system_hardware_dsp(void)
{
	cmd_answer_header();
	out_chr('[');
	for (uint8_t b = 1; b <= 2; b++) {
		const struct dspboot_diag *d = &dspboot_diag[b];
		if (b > 1)
			out_chr(',');
		out_u16(d->sda_low_ms); out_chr(',');
		out_u16(d->edges); out_chr(',');
		out_u16(d->quiet_ms); out_chr(',');
		out_u16(d->timeout); out_chr(',');
		out_u16(d->retries);  /* PORT (#45) */
	}
	out_chr(',');
	out_u16(hw_dsp_restarted);  /* PORT (#45): 1 = this start followed a restart for missing cores */
	out_chr(']');
	out_crlf();
}

/* PORT diagnostics (#57): get system.hardware.dsp.1 = this start, .2 = the start before the last
 * DSP restart (hw_check_dsp_restart), [valid, core 1..3 [found, written, verify, state bytes 4..1,
 * version bytes 4..1, bus freed], bus 1/2 as system.hardware.dsp] */
static void out_bytes_rev(const uint8_t *b)
{
	for (int8_t i = 3; i >= 0; i--) {
		out_chr(',');
		out_u16(b[i]);
	}
}

static void cmd_get_system_hardware_dsp_rec(uint8_t n)
{
	const struct dsp_boot_rec *r = n == 1 ? &dsp_boot_now : &dsp_boot_prev;
	uint8_t valid = n == 1 || dsp_boot_prev_valid();
	cmd_answer_header();
	out_chr('[');
	out_u16(valid);
	if (valid) {
		for (uint8_t c = 0; c < 3; c++) {
			const struct dsp_boot_core *k = &r->core[c];
			out_str(",[");
			out_u16(k->found); out_chr(',');
			out_u16(k->written); out_chr(',');
			out_u16(k->verify);
			out_bytes_rev(k->state);
			out_bytes_rev(k->version);
			out_chr(',');
			out_u16(k->bus_cleared);  /* #58: bus freed after the EEPROM work */
			out_chr(',');
			out_u16(k->recovered);  /* #112: program load repeated with a freed bus */
			out_chr(']');
		}
		for (uint8_t b = 1; b <= 2; b++) {
			const struct dspboot_diag *d = n == 1 ? &dspboot_diag[b] : &r->bus[b];
			out_str(",[");
			out_u16(d->sda_low_ms); out_chr(',');
			out_u16(d->edges); out_chr(',');
			out_u16(d->quiet_ms); out_chr(',');
			out_u16(d->timeout); out_chr(',');
			out_u16(d->retries);
			out_chr(']');
		}
	}
	out_chr(']');
	out_crlf();
}

static void cmd_get_system_hardware(void)
{
	if (req_w(cmd_req_word_three) == 0x6473 && REQ_B(10) == cmd_req_number) {
		uint8_t n = REQ_B(9);
		if (n < 1 || n > 2) {
			cmd_error_cmd_oor();
			return;
		}
		cmd_get_system_hardware_dsp_rec(n);
		return;
	}
	if (req_w(cmd_req_word_three) == 0x6473 && req_w(cmd_req_word_four) == 0x0000) {
		cmd_get_system_hardware_dsp();  /* PORT diagnostics: DSP program load per bus */
		return;
	}
	if (req_w(cmd_req_word_three) != 0x626F || REQ_B(10) != cmd_req_number) {
		cmd_error_unknown();
		return;
	}
	uint8_t n = REQ_B(9);
	if (n < 1 || n > 128) {
		cmd_error_cmd_oor();
		return;
	}
	uint16_t off = (uint16_t)((n - 1) * 64u);
	cmd_answer_header();
	Q();
	for (uint8_t i = 0; i < 64; i++) {
#ifdef __AVR__
		uint8_t b = pgm_read_byte_far(0x40000UL + off + i);
#else
		uint8_t b = (uint8_t)(0xFF ^ ((off + i) & 0));  /* host build: no boot section */
#endif
		static const char hx[] = "0123456789ABCDEF";
		out_chr(hx[b >> 4]);
		out_chr(hx[b & 15]);
	}
	Q();
	out_crlf();
}

static void cmd_get_system_help(void);
#define SYS_GET(X) \
	X("biquads", cmd_get_system_biquads) /* PORT extension (#47) */ \
	X("cfg|.version", cmd_get_system_cfg) /* PORT extension (#63) */ \
	X("channel|.in.N|.in.*|.name.N|.name.*", cmd_get_system_channel) \
	X("cycles", cmd_get_system_cycles) \
	X("debug|.mode|.out", cmd_get_system_debug) \
	X("echo", cmd_get_system_echo) \
	X("errors", cmd_get_system_errors) \
	X("feature|.attributes|.attributes.fr|.attributes.hw|.attributes.oa|.attributes.ob", cmd_get_system_feature) \
	X("firmware||.port", cmd_get_system_firmware) \
	X("gui|.panes|.panes.bq|.panes.in|.panes.ou|.panes.sy", cmd_get_system_gui) \
	X("hardware|.boot.N|.dsp|.dsp.N", cmd_get_system_hardware) /* PORT extension (#22, #45, #57) */ \
	X("help", cmd_get_system_help) /* PORT extension */ \
	X("info", cmd_get_system_info) \
	X("key|.info|.info.board|.info.list|.info.type|.info.version", cmd_get_system_key) \
	X("limits||.biquad|.in|.names|.out|.types", cmd_get_system_limits) /* PORT extension (#54) */ \
	X("ping", cmd_get_system_ping) \
	X("number", cmd_get_system_serial) /* PORT extension: production number */ \
	X("poti|.N", cmd_get_system_poti) \
	X("dsp|.limiter|.limiter.N|.limiter.attack|.limiter.release|.trace|.free", cmd_get_system_dsp) /* PORT extension (#58, #94) */ \
	X("sd||.backup|.files|.read", cmd_get_system_sd) /* PORT extension (#24, #61) */ \
	X("startup|.N|.*|.time", cmd_get_system_startup) /* PORT extension (#40, #67) */ \
	X("supply||.cal|.low|.mute|.raw|.source|.vcc", cmd_get_system_supply) /* PORT extension (#46) */ \
	X("shutdown|.hold", cmd_get_system_shutdown) /* PORT extension (#68) */ \
	X("spdif|.out|.rate|.hold|.resets", cmd_get_system_spdif) /* PORT extension (#82, #83, #95, #130) */ \
	X("uptime", cmd_get_system_uptime) /* PORT extension */ \
	X("timing", cmd_get_system_timing) /* PORT extension (#72) */ \
	X("kmh", cmd_get_system_kmh) /* PORT extension (#71) */ \
	X("temperature||.celsius|.fahrenheit|.kelvin", cmd_get_system_temp) \
	X("vu||.out|.spdif", cmd_get_system_vu) /* PORT extension (#52, #91) */ \

static const char sys_get_spec[] PROGMEM = SYS_GET(SYS_SPEC_STR);
static const sys_fn sys_get_fn[] PROGMEM = { SYS_GET(SYS_FN) };
#define SYS_GET_N (sizeof sys_get_fn / sizeof sys_get_fn[0])

/* PORT extension: get system.help = every get and set system command, built from the tables */
static void cmd_get_system_help(void)
{
	if (req_w(cmd_req_word_three) != 0x0000) {
		cmd_error_unknown();
		return;
	}
	uint8_t first = 1;
	cmd_answer_header();
	out_chr('[');
	sys_help(sys_get_spec, SYS_GET_N, "get", &first);
	sys_help(sys_set_spec, SYS_SET_N, "set", &first);
	out_chr(']');
	out_crlf();
}

void cmd_get_system(void)
{
	int8_t i = sys_find(sys_get_spec, SYS_GET_N, req_w(cmd_req_word_two));
	if (i >= 0)
		sys_call(sys_get_fn, i);
	else
		cmd_error_unknown();
}
