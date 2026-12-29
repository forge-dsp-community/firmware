/*
 * PORT extension (#58): output limiter, see include/limiter.h and tools/dsp_limiter.py.
 * Per output (DO slot of core 3 for outputs 1-4, core 2 for 5-8): 1 - T, 0 = off; per core
 * [attack factor, 1 - release, release]. A core whose outputs are all off gets attack = 1 and the
 * block is bit transparent there.
 *   set system.dsp.limiter.N=T      T in tenths of dBFS, 0 = off, -240 .. 0
 *   set system.dsp.limiter.attack=A tenths of ms (1 .. 1000), set system.dsp.limiter.release=R ms (1 .. 5000)
 *   get system.dsp.limiter = [T1..T8], .attack, .release
 * License: CC BY-NC-SA 4.0
 */
#include <math.h>
#include "limiter.h"
#include "biquad.h"
#include "cmd.h"
#include "dsp.h"
#include "boottime.h"
#include "eram.h"
#include "flavour.h"
#include "i2c.h"
#include "store.h"
#include "tas3108.h"

#include "dsp_pool.h"

#define EE_MAGIC   0x0F30   /* 0x4C = valid */
#define EE_T       0x0F31   /* 8 bytes: threshold in -0.5 dB steps (0 = off, 1..48) */
#define EE_ATTACK  0x0F39   /* word: tenths of ms */
#define EE_RELEASE 0x0F3B   /* word: ms */
#define MAGIC 0x4C
#define DEF_ATTACK 1        /* 0.1 ms */
#define DEF_RELEASE 100     /* ms */

/* output n (1..8) -> DO slot of its core, as the level meter (#52) */
static const uint8_t do_slot[4] = {2, 3, 0, 1};

uint8_t limiter_available(void) { return dsp_limiter_sub(0) != 0; }

/* #109: a change goes to the DSP at once, into the EEPROM only after the quiet time of store.c, once per
 * fader move. Between the two the values are here; without a pending change the EEPROM is read. */
static struct { uint8_t t[8]; uint16_t attack, release; } ram;  /* fields as in the EEPROM */
static uint8_t pending;

static uint8_t valid(void) { return eram_rb(EE_MAGIC) == MAGIC; }

static uint8_t steps(uint8_t out)  /* -0.5 dB steps */
{
	uint8_t s = pending ? ram.t[out - 1] : valid() ? eram_rb((uint16_t)(EE_T + out - 1)) : 0;
	return s > 48 ? 0 : s;
}

int16_t limiter_threshold(uint8_t out)
{
	return out < 1 || out > 8 ? 0 : (int16_t)(-5 * (int16_t)steps(out));
}

uint16_t limiter_attack(void)
{
	uint16_t v = pending ? ram.attack : valid() ? eram_rw(EE_ATTACK) : 0;
	return v >= 1 && v <= 1000 ? v : DEF_ATTACK;
}

uint16_t limiter_release(void)
{
	uint16_t v = pending ? ram.release : valid() ? eram_rw(EE_RELEASE) : 0;
	return v >= 1 && v <= 5000 ? v : DEF_RELEASE;
}

static void change(void)  /* before a value in ram is set */
{
	if (!pending) {
		for (uint8_t n = 1; n <= 8; n++)
			ram.t[n - 1] = steps(n);
		ram.attack = limiter_attack();
		ram.release = limiter_release();
		pending = 1;
	}
	store_changed_limiter();
}

void limiter_store(void)
{
	if (!pending)
		return;
	for (uint8_t i = 0; i < 8; i++)
		eram_wb((uint16_t)(EE_T + i), ram.t[i]);  /* only bytes that differ are written */
	eram_ww(EE_ATTACK, ram.attack);
	eram_ww(EE_RELEASE, ram.release);
	eram_wb(EE_MAGIC, MAGIC);
	pending = 0;
}

uint8_t limiter_set_threshold(uint8_t out, int16_t tenths)
{
	if (out < 1 || out > 8 || tenths > 0 || tenths < LIMITER_MIN_TENTHS)
		return 0;
	change();
	ram.t[out - 1] = (uint8_t)((-tenths + 2) / 5);  /* 0.5 dB steps */
	return 1;
}

uint8_t limiter_set_attack(uint16_t v)
{
	if (v < 1 || v > 1000)
		return 0;
	change();
	ram.attack = v;
	return 1;
}

uint8_t limiter_set_release(uint16_t v)
{
	if (v < 1 || v > 5000)
		return 0;
	change();
	ram.release = v;
	return 1;
}

/* buffer_dwords for a register of n words: the lowest address is sent first = dword n */
static void put_words(const uint32_t *w, uint8_t n)
{
	for (uint8_t j = 0; j < n; j++) {
		uint8_t at = (uint8_t)((n - 1 - j) * 4 + 1);
		for (uint8_t b = 0; b < 4; b++)
			buffer_bytes[at + b] = (uint8_t)(w[j] >> (8 * b));
	}
}

static void write_reg(uint8_t core, uint8_t sub, const uint32_t *w, uint8_t n)
{
	dsp_core = core;
	dsp_reg = sub;
	put_words(w, n);
	dsp_set_reg((uint8_t)(n * 4));
}

/* outputs 1-4 are on core 3, 5-8 on core 2 */
static uint8_t core_of(uint8_t out) { return out <= 4 ? 3 : 2; }

static uint8_t core_limits(uint8_t core)  /* an output of the core has a threshold */
{
	for (uint8_t n = 1; n <= 8; n++)
		if (core_of(n) == core && limiter_threshold(n) != 0)
			return 1;
	return 0;
}

static void write_threshold(uint8_t out)
{
	int16_t t = limiter_threshold(out);
	/* one word: the DSP takes a register over word by word, not in one sample (#108) */
	uint32_t w = t ? 0x00800000UL - dsp_math_to523(pow(10.0, t / 200.0)) : 0;
	write_reg(core_of(out), dsp_limiter_sub(do_slot[(out - 1) % 4]), &w, 1);
}

static void write_times(uint8_t core)
{
	const double fs = BAS_FLOW_SAMPLE_RATE;
	uint32_t r = dsp_math_to523(1.0 - exp(-1000.0 / (limiter_release() * fs)));
	uint32_t w[3];
	w[0] = core_limits(core) ? dsp_math_to523(exp(-10000.0 / (limiter_attack() * fs))) : 0x00800000UL;
	w[1] = 0x00800000UL - r;  /* 1 - rel exactly, so that g = 1 stays 1 */
	w[2] = r;
	write_reg(core, dsp_limiter_sub(4), w, 3);
}

void limiter_apply(void)
{
	if (!limiter_available())
		return;
	for (uint8_t n = 1; n <= 8; n++)
		write_threshold(n);
	write_times(2);
	write_times(3);
}

/* #108: a change is written while the outputs play, so only what it affects. The attack factor of a
 * core changes with its first threshold (written before it) and its last one (after it): the soft
 * part then works whenever a threshold is active, the block never only clips. */
static uint8_t change_threshold(uint8_t out, int16_t tenths)
{
	uint8_t core = core_of(out), was = core_limits(core);
	if (!limiter_set_threshold(out, tenths))
		return 0;
	uint8_t is = core_limits(core);
	if (is && !was)
		write_times(core);
	write_threshold(out);
	if (was && !is)
		write_times(core);
	return 1;
}

static uint8_t change_times(uint8_t ok)
{
	if (ok) {
		write_times(2);
		write_times(3);
	}
	return ok;
}

/* --- commands ------------------------------------------------------------------------------ */
static void out_limits(void)
{
	cmd_answer_header();
	out_chr('[');
	for (uint8_t n = 1; n <= 8; n++) {
		if (n > 1)
			out_chr(',');
		out_i16(limiter_threshold(n));
	}
	out_chr(']');
	out_crlf();
}

void cmd_get_system_dsp(void)
{
	if (req_w(cmd_req_word_three) == 0x7472 && req_w(cmd_req_word_four) == 0x0000) {  /* trace (#94) */
		dsp_trace_out();
		return;
	}
	if (req_w(cmd_req_word_three) == 0x6672 && req_w(cmd_req_word_four) == 0x0000) {  /* free: stack reserve (#94) */
		cmd_answer_header();
		out_u16(boot_stack_free());
		out_crlf();
		return;
	}
	if (!limiter_available() || req_w(cmd_req_word_three) != 0x6C69) {  /* limiter */
		cmd_error_unknown();
		return;
	}
	uint16_t w4 = req_w(cmd_req_word_four);
	if (REQ_B(10) == cmd_req_number) {
		uint8_t n = REQ_B(9);
		if (n < 1 || n > 8) { cmd_error_cmd_oor(); return; }
		cmd_answer_header(); out_i16(limiter_threshold(n)); out_crlf();
	} else if (w4 == 0x0000 || w4 == 0x002A) {
		out_limits();
	} else if (w4 == 0x6174) {   /* attack */
		cmd_answer_header(); out_u16(limiter_attack()); out_crlf();
	} else if (w4 == 0x7265) {   /* release */
		cmd_answer_header(); out_u16(limiter_release()); out_crlf();
	} else {
		cmd_error_unknown();
	}
}

void cmd_set_system_dsp(void)
{
	if (req_w(cmd_req_word_three) == 0x7472) {  /* trace=0: record again (#94) */
		dsp_trace_reset();
		cmd_answer_ok();
		return;
	}
	if (!limiter_available() || req_w(cmd_req_word_three) != 0x6C69) {
		cmd_error_unknown();
		return;
	}
	int16_t v = cmd_reg_var_integers[1];
	uint16_t w4 = req_w(cmd_req_word_four);
	uint8_t ok;
	if (REQ_B(10) == cmd_req_number)
		ok = change_threshold(REQ_B(9), v);
	else if (w4 == 0x6174)
		ok = change_times(v > 0 && limiter_set_attack((uint16_t)v));
	else if (w4 == 0x7265)
		ok = change_times(v > 0 && limiter_set_release((uint16_t)v));
	else {
		cmd_error_unknown();
		return;
	}
	if (!ok) {
		cmd_error_cmd_oor();
		return;
	}
	cmd_answer_ok();
}
