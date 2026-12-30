/*
 * XMEGA TWI master as BASCOM's i2cstart / i2cwbyte / i2crepstart / i2crbyte / i2cstop
 * (config twic/twie = 100000). Bus 1 = TWIC (SDA PC0, SCL PC1), bus 2 = TWIE (PE0, PE1).
 * PORT: transfers time out after ~10 ms (BASCOM waits); the error is kept in i2c_err.
 * License: CC BY-NC-SA 4.0
 */
#include "boottime.h"
#include <avr/io.h>
#include <util/delay.h>
#include <avr/interrupt.h>
#include "board.h"
#include "i2c.h"
#include "log.h"
#include "watchdog.h"

/* PORT (#66): bus clock as a build option, 100 kHz as the original (BAUD 155). Transfers that are
 * checked (DSP writes read back, EEPROM reads with a checksum) can run at FORGE_I2C_FAST_KHZ: at 400 kHz
 * the DEV unit saw a read-back difference about once in 16000 DSP writes, at 100 kHz none in 43000;
 * a checked transfer repeats, an unchecked one (configuration of DAC, clock, receiver) stays slow. */
#ifndef FORGE_I2C_KHZ
#define FORGE_I2C_KHZ 100
#endif
#ifndef FORGE_I2C_FAST_KHZ
#define FORGE_I2C_FAST_KHZ 100   /* user decision 14.11.2026: 100 everywhere; 400 as an option (see above) */
#endif
/* PORT (#67): the program check of the DSP EEPROMs at the start only reads; a wrong sum is read
 * again at the base clock before the EEPROM is written (user decision 14.11.2026: 400 kHz there) */
#ifndef FORGE_I2C_CHECK_KHZ
#define FORGE_I2C_CHECK_KHZ 400
#endif
/* Prüfung 19.11.2026 (user: 400 kHz while fading): the intermediate steps of a clickless fade are
 * written at this clock. Each is read back and repeated like every DSP write, and the next step
 * overwrites it within 1/64 s; the last step of a fade, the stored state, keeps FORGE_I2C_FAST_KHZ. */
#ifndef FORGE_I2C_RAMP_KHZ
#define FORGE_I2C_RAMP_KHZ 400
#endif
#define TWI_BAUDRAMP ((F_CPU / (2UL * 1000UL * FORGE_I2C_RAMP_KHZ)) - 5)
#define TWI_BAUDVAL ((F_CPU / (2UL * 1000UL * FORGE_I2C_KHZ)) - 5)
#define TWI_BAUDFAST ((F_CPU / (2UL * 1000UL * FORGE_I2C_FAST_KHZ)) - 5)
#define TWI_BAUDCHECK ((F_CPU / (2UL * 1000UL * FORGE_I2C_CHECK_KHZ)) - 5)

#define TIMEOUT 40000u

uint8_t i2c_err;
static uint8_t pending_start[3], reading[3];

static TWI_t *twi(uint8_t bus) { return bus == 1 ? &TWIC : &TWIE; }
static PORT_t *port(uint8_t bus) { return bus == 1 ? &PORTC : &PORTE; }

void i2c_speed(uint8_t bus, uint8_t fast)
{
	twi(bus)->MASTER.BAUD = fast == I2C_RAMP ? TWI_BAUDRAMP : fast == I2C_CHECK ? TWI_BAUDCHECK
	                      : fast ? TWI_BAUDFAST : TWI_BAUDVAL;   /* between transfers only */
}

void delay_ms(uint16_t ms)
{
	while (ms--) {
		_delay_ms(1);
		watchdog_reset();
	}
}

void i2c_bus_init(uint8_t bus)
{
	PORT_t *p = port(bus);
	p->OUTSET = PIN0_bm | PIN1_bm;  /* "set both sda & scl to high to reset the I2C interface" */
	TWI_t *t = twi(bus);
	t->MASTER.BAUD = TWI_BAUDVAL;
	t->MASTER.CTRLA = TWI_MASTER_ENABLE_bm;
	t->MASTER.STATUS = TWI_MASTER_BUSSTATE_IDLE_gc;
	channel_open |= 1u << (4 + bus);
	i2c_reset(bus);
}

static uint8_t busy(TWI_t *t)
{
	return (t->MASTER.STATUS & TWI_MASTER_BUSSTATE_gm) == TWI_MASTER_BUSSTATE_BUSY_gc;
}

static uint8_t wait(TWI_t *t, uint8_t flags)
{
	for (uint16_t n = 0; n < TIMEOUT; n++)
		if (t->MASTER.STATUS & flags)
			return 1;
	i2c_err = 1;
	/* #90: another master (a TAS3108 loading its program) holds the bus: leave it alone. A bus
	 * clear or a forced IDLE here broke the program load of DSP core 2 on the 96LN. */
	if (busy(t))
		return 0;
	/* PORT (#80): a slave that holds SDA low is freed right away (8 x SCL, as i2c_reset), not only
	 * when a read path calls i2c_reset; otherwise every following write waits the full timeout */
	t->MASTER.CTRLC = TWI_MASTER_CMD_STOP_gc;
	uint8_t bus = t == &TWIC ? 1 : 2;
	if (twi_sda(bus) == 0)
		twi_bus_clear(bus);
	t->MASTER.STATUS = TWI_MASTER_BUSSTATE_IDLE_gc;
	return 0;
}

/* #90: BASCOM's i2cstart waits until the bus is free; the TAS3108 are bus masters for about 1 s
 * after their reset (program load from the EEPROM). Wait for that up to TWI_BUSY_MAX_MS; a bus
 * state that stays BUSY longer is taken as stale and set to IDLE. */
#define TWI_BUSY_MAX_MS 2000
uint16_t twi_busy_waited_ms[3];  /* diagnostics: ms waited for another master since the start */

static void wait_bus_free(TWI_t *t, uint8_t bus)
{
	uint16_t ms = 0;
	while (busy(t)) {
		if (ms >= TWI_BUSY_MAX_MS) {
			t->MASTER.STATUS = TWI_MASTER_BUSSTATE_IDLE_gc;
			break;
		}
		delay_ms(1);
		ms++;
	}
	twi_busy_waited_ms[bus] = (uint16_t)(twi_busy_waited_ms[bus] + ms);
}

void twi_start(uint8_t bus) { pending_start[bus] = 1; i2c_err = 0; }
void twi_repstart(uint8_t bus) { pending_start[bus] = 1; }

void twi_wbyte(uint8_t bus, uint8_t b)
{
	TWI_t *t = twi(bus);
	if (pending_start[bus]) {
		pending_start[bus] = 0;
		reading[bus] = b & 1;
		wait_bus_free(t, bus);
		t->MASTER.ADDR = b;  /* (repeated) start + address */
		if (reading[bus]) {
			/* the first byte is clocked in automatically; NACK on the address sets WIF */
			if (!wait(t, TWI_MASTER_RIF_bm | TWI_MASTER_WIF_bm) || (t->MASTER.STATUS & TWI_MASTER_WIF_bm))
				i2c_err = 1;
			return;
		}
	} else {
		t->MASTER.DATA = b;
	}
	if (wait(t, TWI_MASTER_WIF_bm) && (t->MASTER.STATUS & TWI_MASTER_RXACK_bm))
		i2c_err = 1;  /* NACK */
}

uint8_t twi_rbyte(uint8_t bus, uint8_t ack)
{
	TWI_t *t = twi(bus);
	if (!wait(t, TWI_MASTER_RIF_bm))
		return 0xFF;
	uint8_t v = t->MASTER.DATA;
	if (ack)
		t->MASTER.CTRLC = TWI_MASTER_CMD_RECVTRANS_gc;  /* ACK, next byte */
	return v;  /* NACK + STOP follow in twi_stop */
}

void twi_stop(uint8_t bus)
{
	TWI_t *t = twi(bus);
	t->MASTER.CTRLC = (reading[bus] ? TWI_MASTER_ACKACT_bm : 0) | TWI_MASTER_CMD_STOP_gc;
	reading[bus] = 0;
}

uint8_t twi_sda(uint8_t bus) { return port(bus)->IN & PIN0_bm ? 1 : 0; }
uint8_t twi_scl_out(uint8_t bus) { return port(bus)->OUT & PIN1_bm ? 1 : 0; }
uint8_t twi_master_status(uint8_t bus) { return twi(bus)->MASTER.STATUS; }

void twi_bus_clear(uint8_t bus)
{
	TWI_t *t = twi(bus);
	PORT_t *p = port(bus);
	t->MASTER.CTRLA &= ~TWI_MASTER_ENABLE_bm;  /* TWIx_MASTER_CTRLA.3 = 0 */
	for (uint8_t i = 0; i < 8; i++) {
		p->OUTCLR = PIN1_bm;
		_delay_us(1);
		p->OUTSET = PIN1_bm;
		_delay_us(1);
	}
	p->OUTSET = PIN0_bm;                       /* portc.0 = 1 */
	t->MASTER.CTRLA |= TWI_MASTER_ENABLE_bm;
	t->MASTER.STATUS = TWI_MASTER_BUSSTATE_IDLE_gc;
}

/* PORT (#120): i2c_rbuffer for a TAS3108, clocked by software. A read of a TAS3108 by the TWI could end in another
 * chip: in the middle of the data the CT7302 (0x20) saw a START and took the following bits, one bit off, for
 * an address and a register. With a data byte 0x10 that is a write to 0x20: found on the bench as loudness
 * coefficients in its registers, S/PDIF input silent (30.12.2026). The bit in question is the first one after
 * the ACK. Assumed, not measured: the TAS3108 puts it out late, when SCL is high already. The TWI cannot make
 * the clock low phase after the ACK longer; here it lasts TAS_ACK_LOW_US more. On the bench 3 hits in 1600
 * changes before, none in 5600 with it. SCL open drain, waits for a slave that holds it. */
#define TAS_ACK_LOW_US 20

static uint8_t tas_half;  /* 1 = 100 kHz, 0 = the faster clocks */
static void tas_pause(void) { if (tas_half) _delay_us(4.5); else _delay_us(1.3); }

static void scl_low(PORT_t *p) { p->DIRSET = PIN1_bm; _delay_us(0.6); }  /* SDA changes only after SCL is low */

static void scl_high(PORT_t *p)
{
	p->DIRCLR = PIN1_bm;
	for (uint16_t n = 0; n < 11000 && !(p->IN & PIN1_bm); n++)
		_delay_us(1);
	if (!(p->IN & PIN1_bm))
		i2c_err = 1;
	tas_pause();
}

static uint8_t tas_bit(PORT_t *p, uint8_t out)  /* SCL is low before and after */
{
	if (out)
		p->DIRCLR = PIN0_bm;
	else
		p->DIRSET = PIN0_bm;
	tas_pause();
	scl_high(p);
	uint8_t in = p->IN & PIN0_bm;
	scl_low(p);
	return in;
}

static void tas_start(PORT_t *p)  /* also repeated: SCL is low then */
{
	p->DIRCLR = PIN0_bm;
	tas_pause();
	scl_high(p);
	p->DIRSET = PIN0_bm;
	tas_pause();
	scl_low(p);
}

static void tas_stop(PORT_t *p)
{
	p->DIRSET = PIN0_bm;
	tas_pause();
	scl_high(p);
	p->DIRCLR = PIN0_bm;
	tas_pause();
}

static void tas_send(PORT_t *p, uint8_t b)
{
	for (uint8_t i = 0; i < 8; i++, b <<= 1)
		tas_bit(p, b & 0x80);
	if (tas_bit(p, 1))
		i2c_err = 1;  /* NACK */
	_delay_us(TAS_ACK_LOW_US);
}

static uint8_t tas_receive(PORT_t *p, uint8_t ack)
{
	uint8_t v = 0;
	for (uint8_t i = 0; i < 8; i++)
		v = (uint8_t)(v << 1 | tas_bit(p, 1));
	tas_bit(p, !ack);
	p->DIRCLR = PIN0_bm;
	_delay_us(TAS_ACK_LOW_US);
	return v;
}

void twi_tas_read(uint8_t bus)
{
	TWI_t *t = twi(bus);
	PORT_t *p = port(bus);
	for (uint16_t n = 0; n < TIMEOUT; n++)  /* the STOP of the last transfer */
		if ((t->MASTER.STATUS & TWI_MASTER_BUSSTATE_gm) != TWI_MASTER_BUSSTATE_OWNER_gc)
			break;
	wait_bus_free(t, bus);
	i2c_err = 0;
	tas_half = t->MASTER.BAUD >= TWI_BAUDVAL;
	uint8_t dir = p->DIR & (PIN0_bm | PIN1_bm);
	p->DIRCLR = PIN0_bm | PIN1_bm;
	t->MASTER.CTRLA &= ~TWI_MASTER_ENABLE_bm;
	p->OUTCLR = PIN0_bm | PIN1_bm;
	if (!(p->IN & PIN0_bm))  /* a slave is still sending: 9 clocks hold a NACK for it, then a STOP */
		for (uint8_t i = 0; i < 9; i++) {
			scl_low(p);
			tas_bit(p, 1);
		}
	scl_low(p);
	tas_stop(p);
	tas_start(p);
	tas_send(p, i2c_device_addr);
	if (!i2c_err)
		tas_send(p, i2c_reg);
	if (!i2c_err) {
		tas_start(p);
		tas_send(p, (uint8_t)(i2c_device_addr + 1));
	}
	do {
		buffer_bytes[i2c_size ? i2c_size : 1] = i2c_err ? 0xFF : tas_receive(p, i2c_size > 1);
		if (i2c_size > 1)
			i2c_size--;
		else
			break;
	} while (1);
	tas_stop(p);
	p->OUTSET = PIN0_bm | PIN1_bm;
	p->DIRSET = dir;
	t->MASTER.CTRLA |= TWI_MASTER_ENABLE_bm;
	t->MASTER.STATUS = TWI_MASTER_BUSSTATE_IDLE_gc;
}

/* PORT (#112): frees the bus for the program load of the TAS3108. Unlike twi_bus_clear (as the original:
 * 8 clocks of 1 us, no STOP) it goes on until SDA is high, at most 9 clocks a round at 100 kHz, and ends
 * with a STOP, so that every device on the bus is idle afterwards. Only during the start: no other master
 * may be active. SDA is an input with pull-up (pins.bas), SCL an output. */
uint8_t twi_bus_recover(uint8_t bus)
{
	TWI_t *t = twi(bus);
	PORT_t *p = port(bus);
	t->MASTER.CTRLA &= ~TWI_MASTER_ENABLE_bm;
	p->DIRCLR = PIN0_bm;
	p->OUTSET = PIN0_bm;
	for (uint8_t round = 0; round < 3; round++) {
		for (uint8_t i = 0; i < 9 && !(p->IN & PIN0_bm); i++) {
			p->OUTCLR = PIN1_bm;
			_delay_us(5);
			p->OUTSET = PIN1_bm;
			_delay_us(5);
		}
		p->OUTCLR = PIN1_bm;   /* STOP: SDA low -> high while SCL is high */
		_delay_us(5);
		p->OUTCLR = PIN0_bm;
		p->DIRSET = PIN0_bm;
		_delay_us(5);
		p->OUTSET = PIN1_bm;
		_delay_us(5);
		p->DIRCLR = PIN0_bm;
		p->OUTSET = PIN0_bm;
		_delay_us(10);
		if (p->IN & PIN0_bm)
			break;
	}
	t->MASTER.CTRLA |= TWI_MASTER_ENABLE_bm;
	t->MASTER.STATUS = TWI_MASTER_BUSSTATE_IDLE_gc;
	return twi_sda(bus);
}

/* libs/interface/V40/5,6: i2cN_sda_wait4silence. The TAS3108 load their program from the
 * EEPROM as bus masters after the reset is released; wait until SDA was quiet for s ms.
 * PORT: "bitwait sda, reset" (DSP starts loading) gets a 2 s limit instead of waiting
 * for the watchdog. */
static volatile uint16_t sda_count[3];
ISR(PORTC_INT1_vect) { sda_count[1]++; }
ISR(PORTE_INT1_vect) { sda_count[2]++; }

struct dspboot_diag dspboot_diag[3];

static void i2c_sda_wait4silence_body(uint8_t bus, uint8_t pre, uint8_t s)
{
	PORT_t *p = port(bus);
	struct dspboot_diag *d = &dspboot_diag[bus];
	p->INT1MASK = PIN0_bm;                                   /* portX_int1mask = 1 */
	p->INTCTRL = (p->INTCTRL & ~PORT_INT1LVL_gm) | PORT_INT1LVL_LO_gc;
	uint16_t c0 = sda_count[bus];
	uint16_t w = (uint16_t)(c0 - 1);
	delay_ms(pre);
	uint16_t t = 0;
	for (; (p->IN & PIN0_bm) && t < 2000; t++)
		delay_ms(1);
	d->sda_low_ms = t;
	d->timeout = t >= 2000;
	uint16_t q = 0;
	while (w != sda_count[bus]) {
		w = sda_count[bus];
		delay_ms(s);
		q += s;
	}
	d->quiet_ms = q;
	d->edges = (uint16_t)(sda_count[bus] - c0);
	p->INTCTRL &= ~PORT_INT1LVL_gm;                          /* disable PORTx_INT1 */
}

/* PORT (#112): SDA low without a single edge: the bus is stuck and the cores cannot load their program (96ELN,
 * bus 2, about every tenth restart; core 3 then reported an error state and the MCU restarted). Put the
 * cores back into reset, free the bus and let them load again. The start sequence releases the reset
 * right before this wait, nothing behind it has been set up yet. */
#define LOAD_RETRIES 2
static void reset_cores(uint8_t bus, uint8_t on)
{
	if (bus == 1) {
		if (on) PIN_CLR(PIN_PERIPHERAL_DEVICES_RESET1); else PIN_SET(PIN_PERIPHERAL_DEVICES_RESET1);
	} else {
		if (on) PIN_CLR(PIN_PERIPHERAL_DEVICES_RESET2); else PIN_SET(PIN_PERIPHERAL_DEVICES_RESET2);
	}
}

void i2c_sda_wait4silence(uint8_t bus, uint8_t pre, uint8_t s)
{
	i2c_sda_wait4silence_body(bus, pre, s);
	for (uint8_t i = 0; i < LOAD_RETRIES && dspboot_diag[bus].edges == 0 && !twi_sda(bus); i++) {
		reset_cores(bus, 1);
		delay_ms(10);
		uint8_t held = !twi_sda(bus);  /* not by the cores */
		dspboot_diag[bus].recovered += held ? 0x11 : 0x01;
		twi_bus_recover(bus);
		log_event(LOG_WARN, LOGM_DSP, LOGE_DSP_BUS_CLEARED, bus, held ? 0x101 : 0x100);
		reset_cores(bus, 0);
		i2c_sda_wait4silence_body(bus, pre, s);
	}
	boot_mark((uint8_t)(bus == 1 ? BT_DSP_BOOT_BUS1 : BT_DSP_BOOT_BUS2));
}
