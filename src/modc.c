/*
 * Port of libs/ctrl/modc/v20/functions.bas and subs/ctrl_* (preset, shutdown, mute, volumen,
 * logic, select, toggle, limiter, compare, calculator, spdif, mix_i, device_sync, gain,
 * gain_quad, gain_irrc, mainclock, ess9038pro): all block types of the original.
 * At sysinit the defaults are written only with the factory reset enabled (factory.h).
 * License: CC BY-NC-SA 4.0 (derived from the Forge DSP firmware).
 */
#include "modc.h"
#include "gala.h"
#include "variant.h"
#include "level.h"
#include "api.h"
#include "bas_data.h"
#include "board.h"
#include "cmd.h"
#include "eram.h"
#include "events.h"
#include "flavour_data.h"
#include "i2c.h"
#include "iface.h"
#include "registers.h"
#include "factory.h"
#include "store.h"
#include "tick.h"
#include "biquad.h"
#include "dsp.h"
#include "ir.h"
#include "dsp_pool.h"

uint8_t modc_enable[MODC_N + 1], modc_type[MODC_N + 1];
uint8_t modc_flags[4 * MODC_N + 1], modc_events[4 * MODC_N + 1], modc_sets[4 * MODC_N + 1];
uint16_t modc_cfg_store[MODC_N + 1];
uint16_t modc_active_affect;
uint8_t modc_current_moc;
uint8_t modc_loadpreset, modc_cleanup;
static uint8_t modc_current_output;
void watchdog_kick(void);

#define M modc_current_moc
#define FLAG(k) modc_flags[((k) - 1) * MODC_N + M]
#define EVENT(k) modc_events[((k) - 1) * MODC_N + M]
#define SET(k) modc_sets[((k) - 1) * MODC_N + M]
#define OUT_VALUE events_field_value[BAS_EVENTS_FIELD_MODC_VALUE + M]  /* modc_output_value(n) */
#define CHG modc_is_changed[M]
#define BIT(v, n) (((v) >> (n)) & 1)
/* events_field_value(e) for an event number from the configuration; PORT: 0 for numbers
 * beyond the array (BASCOM reads whatever follows) */
static uint8_t EV(uint8_t e) { return e <= BAS_MAX_EVENTS ? events_field_value[e] : 0; }

/* PORT: which of the 4 events of a block are event inputs (bound); the port's types use some as
 * parameters: loudness 2..4 (M6, #51), GALA all (#71) */
static uint8_t binds_event(uint8_t type, uint8_t k)
{
	if (type == MODC_TYPE_LOUDNESS)
		return k == 1;
	return type != MODC_TYPE_GALA;
}

static void bind(uint8_t event, uint8_t moc_bit, uint8_t on)
{
	if (event < 1 || event > BAS_MAX_EVENTS)
		return;
	if (on)
		events_bind_modc[event] |= 1UL << moc_bit;
	else
		events_bind_modc[event] &= ~(1UL << moc_bit);
}

void modc_chk_affect(void)
{
	modc_active_affect = 0;
	for (uint8_t i = 1; i <= MODC_N; i++) {
		if (modc_enable[i] == 0)
			continue;
		if (modc_type[i] == BAS_MODC_TYPE_PRESET) modc_active_affect |= 1u << BAS_ONPRESET;
		if (modc_type[i] == BAS_MODC_TYPE_VOLUMEN) modc_active_affect |= 1u << BAS_ONOUTVOL;
	}
}

void modc_set_run(uint8_t typ)
{
	for (uint8_t i = 1; i <= MODC_N; i++) {
		if (modc_enable[i] == 0)
			continue;
		if ((modc_type[i] == BAS_MODC_TYPE_PRESET && typ == BAS_ONPRESET) ||
		    (modc_type[i] == BAS_MODC_TYPE_VOLUMEN && typ == BAS_ONOUTVOL))
			modc_is_changed[i] |= 1u << BAS_MODC_BIT_RUN;
	}
}

void modc_request_preset(uint8_t preset)
{
	modc_loadpreset = preset;
	modc_cleanup |= 1u << BAS_CU_LOADPRESET;
}

uint8_t modc_shutdown_enabled(void)
{
	for (uint8_t i = 1; i <= MODC_N; i++)
		if (modc_enable[i] > 0 && modc_type[i] == BAS_MODC_TYPE_SHUTDOWN)
			return 1;
	return 0;
}

void ctrl_modc_init(void)
{
	/* PORT (#81): defaults into the EEPROM at a factory reset, at an automatic sysinit only into
	 * the areas never written; then always from the EEPROM (up to 2.6.1 the defaults were used
	 * from RAM at every start of the lasting sysinit state and the stored blocks ignored) */
	watchdog_kick();
	if (eram_init_area(ERAM_EL(MODC_ENABLE_ERAM, 1), MODC_N))
		for (uint8_t i = 1; i <= MODC_N; i++)
			eram_wb(ERAM_EL(MODC_ENABLE_ERAM, i), BAS_LOOKUP_B(modc_enable_default, i - 1));
	if (eram_init_area(ERAM_EL(MODC_TYPE_ERAM, 1), MODC_N))
		for (uint8_t i = 1; i <= MODC_N; i++)
			eram_wb(ERAM_EL(MODC_TYPE_ERAM, i), BAS_LOOKUP_B(modc_type_default, i - 1));
	if (eram_init_area(ERAM_EL(MODC_FLAGS_ERAM, 1), 4 * MODC_N))
		for (uint8_t i = 1; i <= 4 * MODC_N; i++)
			eram_wb(ERAM_EL(MODC_FLAGS_ERAM, i), BAS_LOOKUP_B(modc_flags_default, i - 1));
	watchdog_kick();
	if (eram_init_area(ERAM_EL(MODC_EVENTS_ERAM, 1), 4 * MODC_N))
		for (uint8_t i = 1; i <= 4 * MODC_N; i++)
			eram_wb(ERAM_EL(MODC_EVENTS_ERAM, i), BAS_LOOKUP_B(modc_events_default, i - 1));
	watchdog_kick();
	if (eram_init_area(ERAM_EL(MODC_SETS_ERAM, 1), 4 * MODC_N))
		for (uint8_t i = 1; i <= 4 * MODC_N; i++)
			eram_wb(ERAM_EL(MODC_SETS_ERAM, i), BAS_LOOKUP_B(modc_sets_default, i - 1));
	watchdog_kick();
	for (uint8_t i = 1; i <= MODC_N; i++) {
		modc_enable[i] = eram_rb(ERAM_EL(MODC_ENABLE_ERAM, i));
		modc_type[i] = eram_rb(ERAM_EL(MODC_TYPE_ERAM, i));
	}
	for (uint8_t i = 1; i <= 4 * MODC_N; i++) {
		modc_flags[i] = eram_rb(ERAM_EL(MODC_FLAGS_ERAM, i));
		modc_events[i] = eram_rb(ERAM_EL(MODC_EVENTS_ERAM, i));
		modc_sets[i] = eram_rb(ERAM_EL(MODC_SETS_ERAM, i));
	}
	for (M = 1; M <= MODC_N; M++) {
		if (modc_enable[M] > 0) {
			CHG = 0xFF;
			/* PORT: gain_quad enables the PORTF pin interrupt here; the port polls */
			for (uint8_t k = 1; k <= 4; k++)
				if (EVENT(k) > 0 && binds_event(modc_type[M], k))
					bind(EVENT(k), (uint8_t)(M - 1), 1);
		} else {
			CHG = 0x00;
		}
	}
	modc_chk_affect();
	if (!(modc_active_affect & (1u << BAS_ONPRESET)))
		modc_request_preset(registers[BAS_REG_LOAD_PRESET]);
	else
		modc_set_run(BAS_ONPRESET);
}

static void modc_chk_events_changed(void)
{
	for (uint8_t e = 1; e <= BAS_MAX_EVENTS; e++) {
		if (events_is_changed[e] == 0)
			continue;
		events_is_changed[e] = 0;
		if (events_bind_modc[e] == 0)
			continue;
		for (uint8_t b = 0; b <= 31; b++)
			if (events_bind_modc[e] & (1UL << b))
				modc_is_changed[b + 1] |= 1u << BAS_MODC_BIT_EVENTS;
	}
}

static void modc_rebind_events(void)
{
	uint8_t mbit = (uint8_t)(M - 1);
	for (uint8_t e = 1; e <= BAS_MAX_EVENTS; e++)
		events_bind_modc[e] &= ~(1UL << mbit);
	if (modc_enable[M] > 0 && modc_type[M] > 0)
		for (uint8_t k = 1; k <= 4; k++)
			if (EVENT(k) > 0 && binds_event(modc_type[M], k))
				bind(EVENT(k), mbit, 1);
}

/* --- configuration (cmd_modc) --- */

void modc_set_enable(uint8_t value)
{
	modc_enable[M] = value;
	eram_wb(ERAM_EL(MODC_ENABLE_ERAM, M), value);
	modc_rebind_events();
	modc_chk_affect();
	CHG |= 1u << BAS_MODC_BIT_CHANGED_ONOFF;
}

static void volumen_sums_release(void);

void modc_set_type(uint8_t value)
{
	if (modc_type[M] == value)
		return;
	if (modc_type_version(value & 0x3F) == 0)
		value = BAS_MODC_TYPE_EMPTY;
	if (modc_type[M] == MODC_TYPE_GALA)
		gala_config(M, 0);  /* PORT (#71): the block is no GALA block any more */
	if (modc_type[M] == BAS_MODC_TYPE_VOLUMEN)
		volumen_sums_release();  /* PORT: the sums A/B back to 0 dB */
	modc_type[M] = value;
	eram_wb(ERAM_EL(MODC_TYPE_ERAM, M), value);
	if (value == BAS_MODC_TYPE_EMPTY) {
		modc_enable[M] = 0;
		eram_wb(ERAM_EL(MODC_ENABLE_ERAM, M), 0);
	}
	uint8_t a = M;
	for (uint8_t i = 1; i <= 4; i++) {
		modc_flags[a] = 0;
		modc_events[a] = 0;
		modc_sets[a] = 0;
		eram_wb(ERAM_EL(MODC_FLAGS_ERAM, a), 0);
		eram_wb(ERAM_EL(MODC_EVENTS_ERAM, a), 0);
		eram_wb(ERAM_EL(MODC_SETS_ERAM, a), 0);
		a = (uint8_t)(a + MODC_N);
	}
	/* PORT fix (#38): the original cleared event fields n, n+32, n+64 and n+96 in the loop
	 * above, i.e. also foreign fields such as remote out (3) or shutdown (4); only the
	 * block's own output is meant */
	events_field_value[BAS_EVENTS_FIELD_MODC_VALUE + M] = 0;
	if (value == BAS_MODC_TYPE_EMPTY)
		modc_chk_affect();
	else
		modc_rebind_events();
}

void modc_set_flags(uint8_t nr, uint8_t value)
{
	FLAG(nr) = value;
	eram_wb(ERAM_EL(MODC_FLAGS_ERAM, (nr - 1) * MODC_N + M), value);
	CHG |= 1u << BAS_MODC_BIT_FLAGS;
}

void modc_set_event(uint8_t nr, uint8_t value)
{
	CHG |= (uint8_t)(1u << (nr - 1));  /* modc_is_changed(n).modc_nr = 1 with the decremented nr */
	EVENT(nr) = value;
	eram_wb(ERAM_EL(MODC_EVENTS_ERAM, (nr - 1) * MODC_N + M), value);
	modc_rebind_events();
}

void modc_set_set(uint8_t nr, uint8_t value)
{
	SET(nr) = value;
	eram_wb(ERAM_EL(MODC_SETS_ERAM, (nr - 1) * MODC_N + M), value);
	CHG |= 1u << BAS_MODC_BIT_SETS;
}

/* --- block types --- */

static void out(uint8_t v) { event_set_value(modc_current_output, v); }

#if BAS_MODC_VERSION_PRESET == 20
static void modc_preset(void)
{
	if (CHG == 0)
		return;
	uint8_t a = store_preset;
	if (CHG & (1u << BAS_MODC_BIT_EVENTS)) {
		if (BIT(FLAG(1), 0) == 0) {
			a = (uint8_t)(EV(EVENT(4)) - 1);
		} else {
			a = 0;
			for (uint8_t i = 0; i <= (BAS_MODUL_MAX_PRESET == 4 ? 1 : 2); i++)
				if (EV(EVENT(i + 1)) > 0)
					a |= (uint8_t)(1u << i);
		}
	}
	a &= (uint8_t)(BAS_MODUL_MAX_PRESET - 1);
	modc_chk_affect();
	modc_request_preset(a);
	out(a);
}
#else
static void modc_preset(void) {}
#endif

static const uint16_t shutdown_event[cmd_req_words_max] = {0x0104, 0x7379, 0x7368, 0x0000, 0x0000};

/* PORT extension (#68): how long remote out (the amplifiers) stays on after ACC is gone, while the
 * outputs are already muted; ACC back in that time = unmute, no restart. Replaces set 3 of the
 * shutdown block on the way down (set 3 stays the wait after remote out on at the start).
 * EEPROM byte 0x0F12 in 100 ms, 0xFF = 5 s. */
#define SHUTDOWN_HOLD_ADDR 0x0F12
#define SHUTDOWN_HOLD_DEFAULT 50
uint16_t modc_shutdown_hold_ms(void)
{
	uint8_t v = eram_rb(SHUTDOWN_HOLD_ADDR);
	return (uint16_t)(v == 0xFF ? SHUTDOWN_HOLD_DEFAULT : v) * 100u;
}
uint8_t modc_set_shutdown_hold_ms(uint16_t ms)
{
	if (ms > 25400)
		return 0;
	uint8_t v = (uint8_t)((ms + 50) / 100);
	eram_wb(SHUTDOWN_HOLD_ADDR, v == SHUTDOWN_HOLD_DEFAULT ? 0xFF : v);
	return 1;
}

#if BAS_MODC_VERSION_SHUTDOWN == 20
static uint8_t sd_muted, sd_holding;
static uint16_t sd_hold_since;

static void modc_shutdown(void)
{
	if (EV(EVENT(1)) > 0) {
		if (!sd_muted) {
			/* PORT (#68): mute at the first edge, before the debounce (the original muted after it) */
			sd_muted = 1;
			api_set_out_mute_prio(api_mute_out_prio_system, api_mute_out_on);
		}
		if (SET(2) > OUT_VALUE) {
			delay_ms(50);
			out((uint8_t)(OUT_VALUE + 1));
			CHG |= 1u << BAS_MODC_BIT_EVENTS;
		} else if (!sd_holding) {
			sd_holding = 1;  /* PORT (#68): the main loop goes on, ACC may come back */
			sd_hold_since = tick_ms();
			CHG |= 1u << BAS_MODC_BIT_RUN;
		} else if ((uint16_t)(tick_ms() - sd_hold_since) < modc_shutdown_hold_ms()) {
			CHG |= 1u << BAS_MODC_BIT_RUN;
		} else {
#if BAS_FEATURE_MCU_TEMP > 0
			uint16_t t = events_adc_values[3];  /* peak MCU temperature since the start */
			if (t > events_adc_McuMaxTemp100C) errorcount(BAS_ERRORCOUNT_FW_MCUHIGHTEMP100C);
			else if (t > events_adc_McuMaxTemp95C) errorcount(BAS_ERRORCOUNT_FW_MCUHIGHTEMP95C);
			else if (t > events_adc_McuMaxTemp90C) errorcount(BAS_ERRORCOUNT_FW_MCUHIGHTEMP90C);
			else if (t > events_adc_McuMaxTemp85C) errorcount(BAS_ERRORCOUNT_FW_MCUHIGHTEMP85C);
#endif
			cmd_req_value[0] = 'o'; cmd_req_value[1] = 'k'; cmd_req_value[2] = 0;
			cmd_load_header(shutdown_event);
			cmd_sendevent();
			out(0x00);
			CHG = 0x00;
			sd_holding = 0;
			store_flush();  /* PORT (gui #55) */
			power_shutdown(0, SET(4));  /* the hold replaced set 3 */
		}
	} else {
		if (sd_muted)  /* PORT (#68): ACC back during debounce or hold */
			api_set_out_mute_prio(api_mute_out_prio_system, api_mute_out_off);
		sd_muted = sd_holding = 0;
		out(0x00);
		CHG = 0x00;
	}
}
#else
static void modc_shutdown(void) {}
#endif

#if BAS_MODC_VERSION_MUTE == 20
static void modc_mute(void)
{
	if (modc_enable[M] == 0) {
		api_set_out_mute_prio(api_mute_out_prio_modc, api_mute_out_off);
		out(0);
	} else if (EVENT(1) > 0) {
		uint8_t v = EV(EVENT(1)) > 0 ? FLAG(1) : api_mute_out_off;
		api_set_out_mute_prio(api_mute_out_prio_modc, v);
		out(v);
	}
}
#else
static void modc_mute(void) {}
#endif

static const uint16_t volumen_event[cmd_req_words_max] = {0x0104, 0x6761, 0x6F75, 0x7374, 0x0000};

/* PORT: flags 2 = the sums A/B (mixer rows C 1/2, chains 35/36; the original leaves flags 2 0):
 * bit 0 sum A with the attenuation of the odd outputs (event 1), bit 1 sum B with that of the
 * even outputs (event 2), bit 2 correction (event 3) and bit 3 balance (event 4, A left, B right)
 * on these sums too. Base 223 (0 dB), not stored; off or another type: back to 0 dB. */
static uint8_t vol_sums[MODC_N + 1];          /* sums driven per block */
static uint8_t vol_sum_v[MODC_N + 1][2];      /* level each block wants for sum A/B */

/* Review 19.11.2026: with two blocks on one sum the last one run won, and switching one off set
 * the sum to 0 dB while the other was still on. As with GALA the first block counts: the sum
 * follows the lowest numbered block that drives it, 0 dB without one. */
static void volumen_sums_set(uint8_t mask, const uint8_t *v)
{
	vol_sums[M] = mask;
	for (uint8_t s = 1; s <= 2; s++) {
		uint8_t bit = (uint8_t)(1u << (s - 1)), lvl = 223;
		if (mask & bit)
			vol_sum_v[M][s - 1] = v[s];
		for (uint8_t k = 1; k <= MODC_N; k++)
			if (vol_sums[k] & bit) {
				lvl = vol_sum_v[k][s - 1];
				break;
			}
		api_set_sum_vol(s, lvl);
	}
}

static void volumen_sums_release(void) { volumen_sums_set(0, 0); }

#if BAS_MODC_VERSION_VOLUMEN == 20
static uint8_t vol_correct(uint8_t b, uint8_t v)  /* correction around 0x10 */
{
	if (v > BAS_MODC_CORRECTION_MIDDLE) {
		uint8_t d = (uint8_t)(v - BAS_MODC_CORRECTION_MIDDLE);
		return (uint8_t)(255 - b) > d ? (uint8_t)(b + d) : 255;
	}
	uint8_t d = (uint8_t)(BAS_MODC_CORRECTION_MIDDLE - v);
	return b > d ? (uint8_t)(b - d) : 0;
}

static void modc_volumen(void)
{
	if (modc_enable[M] == 0) {
		volumen_sums_release();
		return;
	}
	{  /* PORT: sums A/B */
		uint8_t sm = FLAG(2) & 3, sv[3] = {0, 223, 223};
		if (sm) {
			for (uint8_t s = 1; s <= 2; s++) {
				uint8_t att = (uint8_t)(255 - EV(EVENT(s)));
				sv[s] = att >= sv[s] ? 0 : (uint8_t)(sv[s] - att);
			}
			if ((FLAG(2) & 4) && EVENT(3) > 0)
				for (uint8_t s = 1; s <= 2; s++)
					sv[s] = vol_correct(sv[s], EV(EVENT(3)));
			if ((FLAG(2) & 8) && EVENT(4) > 0) {
				uint8_t v = EV(EVENT(4));
				uint8_t d1 = v < BAS_MODC_BALANCE_MIDDLE ? (uint8_t)(BAS_MODC_BALANCE_MIDDLE - v) : 0;
				uint8_t d2 = v > BAS_MODC_BALANCE_MIDDLE ? (uint8_t)(v - BAS_MODC_BALANCE_MIDDLE) : 0;
				sv[1] = sv[1] > d1 ? (uint8_t)(sv[1] - d1) : 0;
				sv[2] = sv[2] > d2 ? (uint8_t)(sv[2] - d2) : 0;
			}
		}
		volumen_sums_set(sm, sv);
	}
	uint8_t b[14];
	for (uint8_t i = 1; i <= 8; i++)
		b[i] = api_get_out_vol(i);
	b[9] = (uint8_t)(255 - EV(EVENT(1)));   /* attenuation odd channels */
	b[10] = (uint8_t)(255 - EV(EVENT(2)));  /* attenuation even channels */
	for (uint8_t i = 1; i <= 8; i++) {
		uint8_t att = (i & 1) ? b[9] : b[10];
		b[i] = att >= b[i] ? 0 : (uint8_t)(b[i] - att);
	}
	if (EVENT(3) > 0) {  /* correction around 0x10 for the outputs in set 3 */
		uint8_t v = EV(EVENT(3));
		for (uint8_t i = 1; i <= 8; i++) {
			if (!BIT(SET(3), i - 1))
				continue;
			b[i] = vol_correct(b[i], v);
		}
	}
	if (EVENT(4) > 0) {  /* balance around 0x40 for the outputs in set 4 */
		uint8_t v = EV(EVENT(4));
		uint8_t left = 0, right = 0;
		if (v > BAS_MODC_BALANCE_MIDDLE)
			right = (uint8_t)(v - BAS_MODC_BALANCE_MIDDLE);
		else
			left = (uint8_t)(BAS_MODC_BALANCE_MIDDLE - v);
		for (uint8_t i = 0; i <= 7; i++) {
			if (!BIT(SET(4), i))
				continue;
			uint8_t d = (i & 1) ? right : left;
			b[i + 1] = b[i + 1] > d ? (uint8_t)(b[i + 1] - d) : 0;
		}
	}
	api_store = 0;
	for (uint8_t i = 0; i <= 7; i++)
		if (BIT(FLAG(1), i))
			api_set_out_vol_hw((uint8_t)(i + 1), b[i + 1]);
	api_store = 1;
	char *p = cmd_req_value;
	*p++ = '[';
	for (uint8_t i = 0; i <= 7; i++) {
		if (BIT(FLAG(1), i)) {
			uint8_t v = b[i + 1];
			if (v >= 100) *p++ = (char)('0' + v / 100);
			if (v >= 10) *p++ = (char)('0' + v / 10 % 10);
			*p++ = (char)('0' + v % 10);
		} else {
			*p++ = '-';
			*p++ = '1';
		}
		if (i < 7)
			*p++ = ',';
	}
	*p++ = ']';
	*p = 0;
	cmd_load_header(volumen_event);
	cmd_sendevent();
}
#else
static void modc_volumen(void) {}
#endif

static void modc_logic(void)
{
	uint8_t v = 0;
	for (uint8_t i = 0; i <= 3; i++)
		if (EVENT(i + 1) > 0 && EV(EVENT(i + 1)) > 0)
			v |= (uint8_t)(1u << i);
	v ^= FLAG(1) & 0x0F;
	uint8_t e = 0;
	for (uint8_t i = 4; i <= 7; i++) {
		e = BIT(FLAG(1), i) == 0 ? (v & SET(i - 3)) : (v ^ SET(i - 3));
		if (e > 0)
			break;
	}
	out(e > 0 ? 0x01 : 0x00);
}

static void modc_select(void)
{
	if (EVENT(3) == 0)
		return;
	uint8_t a = (uint8_t)((FLAG(1) & 0x03) << 1);
	if (EV(EVENT(3)) > 0)
		a |= 1;
	uint8_t e;
	switch (a) {
	case 0: case 4: e = EVENT(1); if (e > 0) out(EV(e)); break;
	case 1: case 3: e = EVENT(2); if (e > 0) out(EV(e)); break;
	case 2: case 6: e = SET(1); if (e > 0) out(e); break;
	case 5: case 7: e = SET(2); if (e > 0) out(e); break;
	}
}

static void modc_toggle(void)
{
	if (modc_enable[M] == 0) {
		out(0);
	} else if ((CHG & (1u << BAS_MODC_BIT_EVENTS)) && EVENT(1) > 0 && EV(EVENT(1)) == 0) {
		out(OUT_VALUE ^ 0x01);
	}
}

static void modc_limiter(void)
{
	if (EVENT(1) == 0)
		return;
	uint8_t a = EV(EVENT(1));
	if (a < SET(2)) a = SET(2);
	if (a > SET(1)) a = SET(1);
	double d = 100.0 / (double)(uint8_t)(SET(1) - SET(2));
	d *= (double)(uint8_t)(a - SET(2));
	if (BIT(FLAG(1), 7))
		d = 100.0 - d;
	d *= (double)(uint8_t)(SET(3) - SET(4)) / 100.0;
	/* PORT: set1 = set2 divides by zero (BASCOM: undefined value); result 0 here */
	uint8_t v = SET(1) == SET(2) ? 0 : (uint8_t)(int32_t)d;
	v = (uint8_t)(v + SET(4));
	if (v > SET(3))
		v = SET(3);
	out(v);
}

static void modc_compare(void)
{
	uint8_t b1 = EV(EVENT(1)), b2 = EV(EVENT(2)), b3 = EV(EVENT(3)), a = FLAG(1), e = 0;
	if (BIT(a, 0) && b3 >= b1) e++;
	if (BIT(a, 1) && b3 <= b1) e++;
	if (BIT(a, 2) && b3 >= b2) e++;
	if (BIT(a, 3) && b3 <= b2) e++;
	if (BIT(a, 4) && b3 >= SET(3)) e++;
	if (BIT(a, 5) && b3 <= SET(3)) e++;
	out(e > 0 ? b2 : b1);
}

static void modc_calculator(void)
{
	uint8_t a = FLAG(2), v = 0;
	if (BIT(a, 5) == 0) {
		if (EVENT(1) > 0)
			v = EV(EVENT(1));
	} else {
		v = SET(1);
	}
	uint16_t w = v;
	FLAG(2) |= 0x80;
	for (uint8_t k = 2; k <= 4; k++) {
		a = FLAG(k);
		if (!BIT(a, 7))
			continue;
		v = 0;
		if (BIT(a, 6) == 0) {
			if (EVENT(k) > 0)
				v = EV(EVENT(k));
		} else {
			v = SET(k);
		}
		if (BIT(a, 0)) w = (uint16_t)(w * v);
		if (BIT(a, 1)) w = v ? (uint16_t)(w / v) : 0xFFFF;  /* PORT: BASCOM word / 0 */
		if (BIT(a, 2)) w = (uint16_t)(w + v);
		if (BIT(a, 3)) w = (uint16_t)(w - v);
	}
	out((uint8_t)w);
}

static void modc_spdif(void)
{
#if BAS_MODC_VERSION_SPDIF == 20 && defined(ERAM_CT7302_REGISTER_OPTIONS)
	eram_wb(ERAM_CT7302_REGISTER_OPTIONS, FLAG(1));
#endif
}

static void modc_mix_i(void)
{
	uint8_t v = 1;
	for (uint8_t i = 1; i <= 4; i++)
		if (EVENT(i) > 0 && EV(EVENT(i)) > 0)
			v = i;
	out(v);
	api_set_mix_position(v);
}

/* PORT extension (#17): modc_mux_I (0x60), declared in the original, dialog in its GUI
 * ("Eingangs-Umschalter"): up to 4 events in a priority list, event 4 highest, set 1 the
 * fallback; the input of the highest active event (set k) goes to the active mixer position
 * when that position is ticked (flags 1 bits 0, 2, 4, 6 = positions 1..4). Like the other
 * automatic blocks it does not mark the EEPROM for saving. Output: the chosen input. */
static void modc_mux_i(void)
{
	uint8_t v = SET(1);
	for (uint8_t i = 2; i <= 4; i++)
		if (EVENT(i) > 0 && EV(EVENT(i)) > 0 && SET(i) > 0)
			v = SET(i);
	out(v);
	uint8_t pos = api_get_mix_position();
	if (v == 0 || pos < 1 || pos > 4 || !BIT(FLAG(1), 2 * (pos - 1)))
		return;
	uint8_t st = api_store;
	api_store = 0;
	api_set_in_input(v);
	api_store = st;
}

/* PORT extension (#14): modc_mono (0x6A), declared in the original, dialog in its GUI
 * ("Mono", CTRL_MONO_Settings): flags 1 bits 0..3 = output pairs 1/2..7/8 (0 = pair 7/8 as the
 * older dialog "Kanal 7+8"), set 1 = mode (1 stereo, 2 mono right, 3 mono left, 4 stereo to
 * mono), event 1 = on/off ("de/aktiviert über Event"; none = on while the block is enabled).
 * Works on the input mixer coefficients when they are written, the tuning is not changed.
 * Output: the mode in effect (0 = off). */
static uint8_t mono_mask[MODC_N + 1];

static void modc_mono(void)
{
	uint8_t mask = FLAG(1) & 0x0F;
	if (mask == 0)
		mask = 0x08;
	uint8_t mode = SET(1) >= 1 && SET(1) <= 4 ? SET(1) : 1;
	uint8_t on = modc_enable[M] > 0 && (EVENT(1) == 0 || EV(EVENT(1)) > 0);
	for (uint8_t p = 0; p < 4; p++) {
		if (mask & (1u << p))
			api_set_mix_mono((uint8_t)(p + 1), on ? mode : 1);
		else if (mono_mask[M] & (1u << p))
			api_set_mix_mono((uint8_t)(p + 1), 1);  /* dropped from the block */
	}
	mono_mask[M] = mask;
	out(on ? mode : 0);
}

/* PORT extension (#16): modc_mixer (0x6D), declared in the original without a body; its GUI
 * dialog CTRL_MIXER_Settings ("Analoger Mischer") shows sets 1..3 = "gain input pair 1..3",
 * 0..100 %, flags and events hidden. The block weights the analog input pairs on top of the
 * stored mixer (api_set_mix_input_gain), the tuning is not changed; disabled = 100 %.
 * Output: the gain of pair 1. */
static void modc_mixer(void)
{
	uint8_t on = modc_enable[M] > 0;
	for (uint8_t p = 1; p <= 3; p++)
		api_set_mix_input_gain(p, on ? (SET(p) > 100 ? 100 : SET(p)) : 100);
	out(api_get_mix_input_gain(1));
}

static const uint16_t block_event[cmd_req_words_max] = {0xFF03, 0x6576, 0x626C, 0x0000, 0x0000};

/* sends "event.block.N=[a,b,c,d]" to the slave port about every 480 passes or on a change */
static void modc_device_sync(void)
{
	if (modc_cfg_store[M] == 0) {
		modc_cfg_store[M] = 480;
		CHG |= 1u << BAS_MODC_BIT_RUN;
	}
	modc_cfg_store[M]--;
	if (CHG == 0)
		return;
	uint8_t v = (uint8_t)((FLAG(1) & 0x03) + 1);
	uint8_t ch = buart_channel;
	buart_channel = iface_buart_channel[iface_ch_slave];
	cmd_load_header(block_event);
	REQ_B(8) = cmd_req_number;
	REQ_B(7) = v;
	cmd_answer_header();
	out_chr('[');
	for (uint8_t i = 1; i <= 4; i++) {
		out_u16(EVENT(i) > 0 ? EV(EVENT(i)) : 0);
		if (i < 4)
			out_chr(',');
	}
	out_chr(']');
	out_crlf();
	buart_channel = ch;
}

/* flags1 bits 3..7: log10, log10_inv, alog10, alog10_inv curves, invert */
static uint8_t curve(uint8_t a)
{
	uint8_t f = FLAG(1);
	if (BIT(f, 3)) a = BAS_LOOKUP_B(modc_log10, a);
	if (BIT(f, 4)) a = BAS_LOOKUP_B(modc_log10_inv, a);
	if (BIT(f, 5)) a = BAS_LOOKUP_B(modc_alog10, a);
	if (BIT(f, 6)) a = BAS_LOOKUP_B(modc_alog10_inv, a);
	if (BIT(f, 7)) a = (uint8_t)(255 - a);
	return a;
}

/* pot (ADCA channel 1/2 by flag1 bit 0) scaled between set2 (low, x256) and set1 (high),
 * curve, then reduced to set3 steps. Word arithmetic as BASCOM (wraps below set2). */
static void modc_gain(void)
{
	if (CHG & (1u << BAS_MODC_BIT_CHANGED_ONOFF))
		modc_cfg_store[M] = 0;
	uint16_t w1 = (uint16_t)((BIT(FLAG(1), 0) == 0 ? events_adc_values[1] : events_adc_values[2]) << 5);
	if (w1 == modc_cfg_store[M])
		return;
	modc_cfg_store[M] = w1;
	uint16_t w2 = (uint16_t)(SET(2) << 8);
	uint8_t span = (uint8_t)(SET(1) - SET(2));
	uint8_t step = SET(3) ? (uint8_t)(255 / SET(3)) : 0;
	if (span == 0 || step == 0)  /* PORT: division by zero in the original (undefined) */
		return;
	uint8_t a = (uint8_t)((uint16_t)(w1 - w2) / span);
	a = (uint8_t)(curve(a) / step);
	if (OUT_VALUE != a)
		out(a);
}

/* rotary encoder (timer_tce0_value): sets 1..4 = start value, step, max, min */
static void modc_gain_quad(void)
{
	if (CHG) {
		if (CHG & (1u << BAS_MODC_BIT_CHANGED_ONOFF))
			CHG |= 1u << BAS_MODC_BIT_SETS;
		if (CHG & (1u << BAS_MODC_BIT_SETS)) {
			if (SET(1) > 0) timer_tce0_value = SET(1);
			if (SET(2) > 0) timer_tce0_factor = SET(2);
			if (SET(3) > 0) timer_tce0_max = SET(3);
			if (SET(4) > 0) timer_tce0_min = SET(4);
		}
	}
	int16_t v = timer_tce0_value;
	if ((int16_t)modc_cfg_store[M] != v) {
		modc_cfg_store[M] = (uint16_t)v;
		out(curve((uint8_t)v));
	}
}

/* IR remote volume: enable switches the IR master on (setup register), flag2 = IR setup bits,
 * sets = start value, step, max, min; output also to the ir.volume event */
static void modc_gain_irrc(void)
{
	if (CHG) {
		if (CHG & (1u << BAS_MODC_BIT_CHANGED_ONOFF)) {
			uint8_t a = registers[BAS_REG_EXT_IRSETUP];
			if (modc_enable[M] == 0)
				a &= (uint8_t)~(1u << BAS_IRRECEIVER_STATE_ON);
			else
				a |= 1u << BAS_IRRECEIVER_STATE_ON;
			set_register(BAS_REG_EXT_IRSETUP, a);
			CHG |= (1u << BAS_MODC_BIT_FLAGS) | (1u << BAS_MODC_BIT_SETS);
		}
		if (CHG & (1u << BAS_MODC_BIT_FLAGS))
			set_register(BAS_REG_EXT_IRSETUP, (uint8_t)((FLAG(2) & 0x3F) + (registers[BAS_REG_EXT_IRSETUP] & 0xC0)));
		if (CHG & (1u << BAS_MODC_BIT_SETS)) {
			if (SET(1) > 0) irreceiver_value = SET(1);
			if (SET(2) > 0) irreceiver_factor = SET(2);
			if (SET(3) > 0) irreceiver_value_max = SET(3);
			if (SET(4) > 0) irreceiver_value_min = SET(4);
		}
	}
	if ((int16_t)modc_cfg_store[M] != irreceiver_value) {
		modc_cfg_store[M] = (uint16_t)irreceiver_value;
		uint8_t a = curve((uint8_t)irreceiver_value);
		out(a);
		event_set_value(BAS_EVENTS_FIELD_IR_VOLUME, a);
	}
}
/* main clock: sets 1/2 = fine tune (integer), set 3 = index into data_modc_mainclock; stored in
 * the EEPROM, used by si5338 at the next start. Written only when changed, as the original. */
static void modc_mainclock(void)
{
#if BAS_MODC_VERSION_MAINCLOCK == 20
	if (variant_v30())
		return;  /* PORT (#69): no clock generator */
	uint16_t fine = (uint16_t)(SET(1) | SET(2) << 8);
	if (eram_rw(ERAM_SI5338_CUSTOM_MCLK_FINE_TUNE) != fine)
		eram_ww(ERAM_SI5338_CUSTOM_MCLK_FINE_TUNE, fine);
	uint8_t i = SET(3);
	if (i >= sizeof data_modc_mainclock / 4)  /* PORT: the original reads beyond the table */
		return;
	uint32_t clk = (uint32_t)BAS_LOOKUP_W(data_modc_mainclock, 2 * i) |
	               (uint32_t)BAS_LOOKUP_W(data_modc_mainclock, 2 * i + 1) << 16;
	uint16_t a = ERAM_EL(SI5338_OUT_CLOCK_ERAM, BAS_SI5338_MAX_DRIVERS);
	if (eram_rd(a) != clk)
		eram_wd(a, clk);
#endif
}

/* ES9038Pro: set 1 = system mute register value (filter/mute bits); default when disabled */
static void modc_ess9038pro(void)
{
#if BAS_MODC_VERSION_ESS9038PRO == 20
	if (CHG == 0)
		return;
	if (CHG & (1u << BAS_MODC_BIT_CHANGED_ONOFF))
		CHG |= 1u << BAS_MODC_BIT_SETS;
	if (!(CHG & (1u << BAS_MODC_BIT_SETS)))
		return;
	uint8_t a;
	if (modc_enable[M] == 0) {
		SET(1) = BAS_ES90X8PRO_FB_SYSMUTE_INIT;
		eram_wb(ERAM_EL(MODC_SETS_ERAM, M), BAS_ES90X8PRO_FB_SYSMUTE_INIT);
		a = BAS_ES90X8PRO_FB_SYSMUTE_INIT;
	} else {
		a = SET(1);
	}
	eram_wb(ERAM_ES90X8PRO_FB_SYSMUTE_ERAM, a);
	out(a);
#endif
}

uint8_t modc_type_version(uint8_t t)
{
	if (t == (MODC_TYPE_LOUDNESS & 0x3F))
		return 20;  /* PORT extension: loudness (M6) */
	if (t == (MODC_TYPE_MUX_I & 0x3F))
		return 20;  /* PORT extension: mux_I (#17) */
	if (t == (MODC_TYPE_MONO & 0x3F))
		return 20;  /* PORT extension: mono (#14) */
	if (t == (MODC_TYPE_MIXER & 0x3F))
		return 20;  /* PORT extension: mixer (#16) */
	if (t == (MODC_TYPE_GALA & 0x3F))
		return 21;  /* PORT extension: GALA (#71); 21: sums A/B for GALA (sets 4) and volumen (flags 2) */
	if (t == (BAS_MODC_TYPE_MAINCLOCK & 0x3F) && variant_v30())
		return 0;  /* PORT (#69): 96ELN PCB 3.0 has no clock generator */
	return BAS_LOOKUP_B(data_mods_versions, t);
}

/* --- loudness (M6, #6) ----------------------------------------------------------------------
 * Equal-loudness compensation: the lower the volume below a reference, the more bass and treble
 * are raised (bass and treble shelf, ISO 226 approximated). Field layout as the loudness dialog
 * of the original GUI (CTRL_LOUDNESS_Settings, "pro Kanalpaar"):
 *   flags 1 bits 0..3  output pairs 1/2, 3/4, 5/6, 7/8: their last two biquads are used
 *                      (second to last: bass shelf, last: treble shelf); PORT: bit 4 = input
 *                      path 35/36 (before the mixer)
 *   flags 3 / 4        bass / treble "gain" 1..250 (GUI: /100): boost in dB per dB of
 *                      attenuation below the reference (0 = 0.40 / 0.15)
 *   sets 1+2 / 3+4     bass / treble shelf frequency in Hz, little endian (0 = 100 / 10000)
 *   event 1            "Loudness Input": volume, 0..255 in the gain scale (0.5 dB/step,
 *                      223 = 0 dB); 0 = gain.spdif.1
 *   PORT: flags 2      reference (no boost at or above), 0 = 223
 *   PORT: event 2      step per MODC pass (32 Hz) in 0.01 dB, 0 = 20 (0.2 dB); smaller steps
 *                      make smaller transients while the shelves track (#51), but track slower.
 *                      On the input path both shelves moving at once take turns: half the rate
 *   PORT: event 3      input mask (bit n = core-1 input n+1): the measured RMS level of these
 *                      inputs is the volume (255 = 0 dBFS RMS, 0.5 dB/step), see level.h;
 *                      0 = event 1 / gain.spdif as before. Event 4: time constant in 0.1 s
 * The boost is capped at 12 dB (data_power_gain), writes only the DSP (no EEPROM, no mute).
 * PORT (#77): the slots must be free (no active filter of the loaded preset), an active filter there is
 * never replaced. Switched on, off or to other channels with the outputs muted; in between the shelves
 * stay in the slots, also at 0 dB (LD_RELEASE gives them back to the stored biquads).
 * Output (event 96+N): bass boost in 0.5 dB steps. */
static int16_t ld_cur[2][MODC_N + 1];   /* hundredths of dB: [0] bass, [1] treble; -1 = rewrite */
#define LD_RELEASE (-1)
static uint8_t ld_turn;
static uint8_t ld_valid[MODC_N + 1], ld_moving[MODC_N + 1], ld_mask[MODC_N + 1];

/* run the loudness blocks again: volume source changed (gain.spdif) or biquads rewritten */
void modc_loudness_touch(void)
{
	for (uint8_t i = 1; i <= MODC_N; i++)
		if (modc_type[i] == MODC_TYPE_LOUDNESS)
			modc_is_changed[i] |= 1u << BAS_MODC_BIT_RUN;
}

void modc_loudness_invalidate(void)
{
	for (uint8_t i = 1; i <= MODC_N; i++)
		ld_valid[i] = 0;
	modc_loudness_touch();
}

/* PORT (#77): a slot is busy when the loaded preset keeps an active filter there (type set, flag
 * "on"); never written storage (0xFF) and filters switched off count as free.
 * PORT (CODE_REVIEW 4.1): read once per change of the stored biquads (store_bq_gen) and kept in RAM;
 * each read is an I2C transfer from the preset EEPROM and a ramp step asked up to 20 of them.
 * Slot index: channel index c of loudness_channels (0..9) * 2 + k (0 = second to last, 1 = last). */
static uint32_t ld_busy_bits, ld_busy_known;
static uint8_t ld_busy_gen, ld_busy_preset = 0xFF;

static uint8_t slot_busy_read(uint16_t nr)
{
	uint16_t keep = store_bq_nr;
	store_bq_nr = nr;
	store_load_bqtv();
	store_bq_nr = keep;
	uint8_t type = buffer_bytes[1], flags = buffer_bytes[2];
	return type != BAS_DSP_BQTYPE_ALL_PASS && type != 0xFF && (flags & (1u << BAS_DSP_BQ_FLAGS_ALL_PASS));
}

static uint8_t slot_busy(uint8_t c, uint8_t k, uint16_t nr)
{
	if (store_preset >= BAS_MODUL_MAX_PRESET)
		return 0;
	if (ld_busy_gen != store_bq_gen || ld_busy_preset != store_preset) {
		ld_busy_known = ld_busy_bits = 0;
		ld_busy_gen = store_bq_gen;
		ld_busy_preset = store_preset;
	}
	uint32_t bit = 1UL << (2 * c + k);
	if (!(ld_busy_known & bit)) {
		ld_busy_known |= bit;
		if (slot_busy_read(nr))
			ld_busy_bits |= bit;
	}
	return (ld_busy_bits & bit) != 0;
}

static void loudness_channels(uint8_t mask, uint8_t *chs);

uint8_t modc_loudness_busy(uint8_t mask)
{
	uint8_t chs[10], n = 0;
	loudness_channels(mask & 0x1F, chs);
	for (uint8_t c = 0; c < 10; c++) {
		if (!chs[c])
			continue;
		uint8_t lim = flow_bq_limit(chs[c]);
		if (lim < 2) {  /* PORT (CODE_REVIEW 2): no room for the shelves at all: refused, not silent */
			n = (uint8_t)(n + 2);
			continue;
		}
		uint16_t o = flow_bq_offset(chs[c]);
		n = (uint8_t)(n + slot_busy(c, 0, (uint16_t)(o + lim - 1)) + slot_busy(c, 1, (uint16_t)(o + lim)));
	}
	return n;
}

static void loudness_write(uint8_t c, uint8_t ch, uint8_t last_offset, uint8_t type, double f, int16_t hundredths)
{
	uint8_t lim = flow_bq_limit(ch);
	if (ch < 1 || ch > BAS_FLOW_MAX_CHANNELS || lim < 2)
		return;
	uint32_t raw[6];
	uint16_t nr = (uint16_t)(flow_bq_offset(ch) + lim - last_offset);
	uint8_t busy = hundredths >= 0 && slot_busy(c, (uint8_t)(1 - last_offset), nr);
	if (hundredths > 0 && busy)
		return;  /* PORT (#77): a filter of the preset (e.g. after a preset change) is never replaced */
	if (hundredths < 0 || busy) {
		/* PORT fix (#77): 0 dB gives the slot back to the stored filter of the preset; it wrote a
		 * pass-through here, so filters in the last two slots were gone from the DSP after the
		 * start, a preset load or switching the block off, until they were written again.
		 * A free slot of a running block keeps the shelf at 0 dB instead (flat, same poles): the DSP takes
		 * the coefficients one by one, and from a pass-through to a shelf that mix is unstable for some
		 * samples, a full scale spike each time the volume came below the reference (as #92) */
		if (store_preset < BAS_MODUL_MAX_PRESET)
			store_restore_biquad(nr);  /* no preset loaded yet: its load writes the slot */
		return;
	} else {
		dsp_bq_cache_values[BAS_DSP_BQ_CACHE_VALUE_F] = f;
		dsp_bq_cache_values[BAS_DSP_BQ_CACHE_VALUE_Q] = 0.7071;
		dsp_bq_cache_values[BAS_DSP_BQ_CACHE_VALUE_GAIN] = hundredths / 100.0;
		dsp_bq_cache_values[BAS_DSP_BQ_CACHE_VALUE_B] = 0;
		dsp_bq_calc_type(type);
		dsp_bq_calcto5coeff();
		dsp_bq_convert2raw(raw);
	}
	dsp_bq_virt_nr = nr;
	dsp_calc_core();
	dsp_calc_reg();
	dsp_set_biquad(raw);
}

static int16_t ld_step(int16_t cur, int16_t target, int16_t step)
{
	if (cur < 0)
		return target;  /* first write after (re)start */
	if (target > cur + step) return (int16_t)(cur + step);
	if (target < cur - step) return (int16_t)(cur - step);
	return target;
}

static void loudness_channels(uint8_t mask, uint8_t *chs)  /* chs: 10 entries, 0 = none */
{
	for (uint8_t p = 0; p < 4; p++) {
		chs[2 * p] = (mask & (1u << p)) ? (uint8_t)(2 * p + 1) : 0;
		chs[2 * p + 1] = (mask & (1u << p)) ? (uint8_t)(2 * p + 2) : 0;
	}
	chs[8] = (mask & 0x10) ? 35 : 0;
	chs[9] = (mask & 0x10) ? 36 : 0;
}

static void loudness_apply(uint8_t mask, uint8_t k, double f, int16_t hundredths)
{
	uint8_t chs[10];
	loudness_channels(mask, chs);
	for (uint8_t c = 0; c < 10; c++)
		if (chs[c])
			loudness_write(c, chs[c], (uint8_t)(1 - k),  /* bass: last-1, treble: last */
			               k == 0 ? BAS_DSP_BQTYPE_BASS_SHELF : BAS_DSP_BQTYPE_TREBLE_SHELF, f, hundredths);
}

static void modc_loudness(void)
{
	uint8_t mask = FLAG(1) & 0x1F;
	uint8_t vol = EVENT(1) ? EV(EVENT(1)) : api_get_spdif_vol(1);
	uint8_t ref = FLAG(2) ? FLAG(2) : 223;
	/* PORT (#51): event 3 = mask of core-1 inputs whose measured RMS level replaces the volume
	 * (dynamic loudness), event 4 = time constant in 0.1 s (0 = 3 s) */
	level_config(modc_enable[M] > 0 ? EVENT(3) : 0, EVENT(4));
	if (EVENT(3) && modc_enable[M] > 0)
		vol = level_valid() ? level_value() : ref;
	uint8_t slope[2] = {FLAG(3) ? FLAG(3) : 40, FLAG(4) ? FLAG(4) : 15};
	uint16_t fb = (uint16_t)(SET(1) | SET(2) << 8), ft = (uint16_t)(SET(3) | SET(4) << 8);
	double freq[2] = {fb >= 10 && fb <= 20000 ? fb : 100.0, ft >= 10 && ft <= 40000 ? ft : 10000.0};
	int16_t target[2] = {0, 0};
	if (modc_enable[M] > 0 && vol < ref) {
		int16_t att = (int16_t)((ref - vol) * 50);  /* hundredths of dB */
		for (uint8_t k = 0; k < 2; k++) {
			int32_t t = (int32_t)att * slope[k] / 100;
			target[k] = (int16_t)(t > 1200 ? 1200 : t);  /* 12 dB */
		}
	}
	if (modc_enable[M] > 0) {  /* PORT (#71): speed-dependent bass from the GALA block */
		int32_t t = (int32_t)target[0] + gala_bass_hundredths();
		target[0] = (int16_t)(t > 1200 ? 1200 : t);
	}
	uint8_t on = modc_enable[M] > 0;
	if (!on && !ld_valid[M]) {  /* never ran since the preset load: nothing in the slots */
		out(0);
		ld_moving[M] = 0;
		return;
	}
	if ((!on || !ld_valid[M] || ld_mask[M] != mask) && store_preset < BAS_MODUL_MAX_PRESET)
		api_set_out_mute_change();  /* pass-through <-> shelf clicks, see loudness_write */
	if (!on) {
		for (uint8_t k = 0; k < 2; k++)
			loudness_apply(ld_mask[M], k, freq[k], LD_RELEASE);
		ld_valid[M] = ld_moving[M] = 0;
		out(0);
		return;
	}
	if (!ld_valid[M] || ld_mask[M] != mask) {
		if (ld_valid[M] && (ld_mask[M] & ~mask))  /* channels dropped from the block */
			for (uint8_t k = 0; k < 2; k++)
				loudness_apply((uint8_t)(ld_mask[M] & ~mask), k, freq[k], LD_RELEASE);
		ld_cur[0][M] = ld_cur[1][M] = -1;
		ld_mask[M] = mask;
		ld_valid[M] = 1;
	}
	uint8_t moving = 0;
	int16_t step = EVENT(2) ? EVENT(2) : 20;
	if (step % 10 == 0)  /* 0.1 dB grid as before: unchanged results for the default step */
		for (uint8_t k = 0; k < 2; k++)
			target[k] = (int16_t)(target[k] / 10 * 10);
	/* Sums A/B: four biquads of DSP core 1 per pass stopped the core while the volume was dragged (2 of 15
	 * drags on the device, as #94). While both shelves move they take turns there, two biquads per pass;
	 * the first write is muted and goes at once */
	uint8_t only = 2;
	if ((mask & 0x10) && ld_cur[0][M] >= 0 && ld_cur[0][M] != target[0] && ld_cur[1][M] != target[1])
		only = ld_turn ^= 1;
	for (uint8_t k = 0; k < 2; k++) {
		int16_t next = k == (only ^ 1) ? ld_cur[k][M] : ld_step(ld_cur[k][M], target[k], step);
		if (next != ld_cur[k][M]) {
			loudness_apply(mask, k, freq[k], next);
			ld_cur[k][M] = next;
		}
		if (next != target[k])
			moving = 1;
	}
	out((uint8_t)(ld_cur[0][M] / 50));
	ld_moving[M] = moving;
}

/* --- GALA (#71): speed-dependent volume and loudness, see gala.h -----------------------------
 *   flags 1        outputs (bit 0 = output 1) whose volume is raised
 *   flags 2        speed source: 0 = set system.kmh (USB/RS485), 1..3 = ground input Imp 1..3,
 *                  4..6 = ground input switch 1..3 (pulses of the speed signal)
 *   flags 3        start: no boost up to this speed (km/h)
 *   flags 4        volume boost limit in 0.5 dB steps (0 = 12 = 6 dB, at most 24 = 12 dB)
 *   event 1        volume boost per 10 km/h above the start, 0.1 dB (0 = 10 = 1 dB)
 *   event 2        bass boost per 10 km/h for the loudness block, 0.1 dB (0 = none)
 *   event 3        bass boost limit in 0.5 dB steps (0 = 12 = 6 dB, at most 24 = 12 dB)
 *   event 4        change rate in 0.1 dB/s (0 = 10 = 1 dB/s, at most 30 = 3 dB/s)
 *   sets 1+2       pulses per km, little endian (0 = 4000)
 *   sets 3         command source: no value for this long -> 0 km/h, 0.1 s (0 = 30 = 3 s)
 *   sets 4         PORT (version 21): bit 0/1 = the level of sum A/B (chains 35/36) is raised too
 * Events 1..4 are parameters, not bound. Only the first enabled GALA block works.
 * Output (event 96+N): speed in km/h (up to 255). */
static void modc_gala(void)
{
	if (modc_enable[M] == 0 || FLAG(2) > GALA_SRC_MAX) {
		gala_config(M, 0);
		return;
	}
	struct gala_cfg c;
	uint16_t ppk = (uint16_t)(SET(1) | SET(2) << 8);
	c.out_mask = FLAG(1);
	c.source = FLAG(2);
	c.start_kmh = FLAG(3);
	c.vol_max = FLAG(4) ? FLAG(4) : 12;
	c.vol_slope = EVENT(1) ? EVENT(1) : 10;
	c.bass_slope = EVENT(2);
	c.bass_max = EVENT(3) ? EVENT(3) : 12;
	c.ramp = EVENT(4) ? EVENT(4) : 10;
	c.pulses_km = ppk ? ppk : 4000;
	c.timeout = SET(3) ? SET(3) : 30;
	c.sum_mask = SET(4) & 3;
	gala_config(M, &c);
}

void ctrl_modc_mainloop(void)
{
	api_remote_out_mainloop();  /* PORT (#102) */
	for (M = 1; M <= MODC_N; M++) {
		modc_current_output = (uint8_t)(BAS_EVENTS_FIELD_MODC_VALUE + M);
		watchdog_kick();
		uint8_t type = modc_type[M];
		if (type == BAS_MODC_TYPE_EMPTY)
			continue;
		if (!((CHG & (1u << BAS_MODC_BIT_CHANGED_ONOFF)) || modc_enable[M] > 0))
			continue;
		modc_chk_events_changed();
		switch (type) {
		case BAS_MODC_TYPE_DEVICE_SYNC: modc_device_sync(); break;
		case BAS_MODC_TYPE_GAIN:        modc_gain(); break;
		case BAS_MODC_TYPE_GAIN_QUAD:   modc_gain_quad(); break;
		case BAS_MODC_TYPE_GAIN_IRRC:   modc_gain_irrc(); break;
		default:
			if (CHG == 0)
				break;
			switch (type) {
			case BAS_MODC_TYPE_PRESET:     modc_preset(); break;
			case BAS_MODC_TYPE_SHUTDOWN:   modc_shutdown(); break;
			case BAS_MODC_TYPE_MAINCLOCK:  modc_mainclock(); break;
			case BAS_MODC_TYPE_SPDIF:      modc_spdif(); break;
			case BAS_MODC_TYPE_ESS9038PRO: modc_ess9038pro(); break;
			case MODC_TYPE_LOUDNESS:       modc_loudness(); break;  /* PORT extension (M6) */
			case MODC_TYPE_MUX_I:          modc_mux_i(); break;     /* PORT extension (#17) */
			case MODC_TYPE_MONO:           modc_mono(); break;      /* PORT extension (#14) */
			case MODC_TYPE_MIXER:          modc_mixer(); break;     /* PORT extension (#16) */
			case MODC_TYPE_GALA:           modc_gala(); break;      /* PORT extension (#71) */
			case BAS_MODC_TYPE_VOLUMEN:    modc_volumen(); break;
			case BAS_MODC_TYPE_MUTE:       modc_mute(); break;
			case BAS_MODC_TYPE_MIX_I:      modc_mix_i(); break;
			case BAS_MODC_TYPE_LOGIC:      modc_logic(); break;
			case BAS_MODC_TYPE_SELECT:     modc_select(); break;
			case BAS_MODC_TYPE_TOGGLE:     modc_toggle(); break;
			case BAS_MODC_TYPE_LIMITER:    modc_limiter(); break;
			case BAS_MODC_TYPE_COMPARE:    modc_compare(); break;
			case BAS_MODC_TYPE_CALCULATOR: modc_calculator(); break;
			}
		}
		watchdog_kick();
		if (type != BAS_MODC_TYPE_SHUTDOWN)
			CHG = 0x00;
		if (type == MODC_TYPE_LOUDNESS && ld_moving[M])
			CHG = 1u << BAS_MODC_BIT_RUN;  /* PORT (M6): keep following the volume */
	}
	if (modc_cleanup & (1u << BAS_CU_LOADPRESET)) {
		api_preset_load(modc_loadpreset);
		modc_cleanup &= (uint8_t)~(1u << BAS_CU_LOADPRESET);
	}
}
