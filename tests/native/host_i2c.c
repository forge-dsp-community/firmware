/*
 * Host backend of the TWI primitives: a 24xx512 model (page writes wrap inside 128-byte
 * pages like the real chip) on bus 1 at 0xA8, and a log of all transfers.
 *   "#i2clog=1" in the input prints every transfer as  @i2c<bus>: S 50 .. P
 */
#include <stdio.h>
#include <string.h>
#include "i2c.h"

uint8_t i2c_err;
int host_i2c_log;
uint8_t at24[65536];
/* further 24xx512: DSP program EEPROMs (1,A0), (2,A0), (2,A2) */
struct ee { uint8_t bus, addr; uint8_t *mem; uint32_t writes; uint8_t stuck; };
uint8_t dspee[3][65536];
struct ee ees[4] = { {1, 0xA8, at24, 0, 0}, {1, 0xA0, dspee[0], 0, 0}, {2, 0xA0, dspee[1], 0, 0}, {2, 0xA2, dspee[2], 0, 0} };
static struct ee *cur_ee[3];
static uint16_t eptr[3];
struct dspboot_diag dspboot_diag[3];
void i2c_sda_wait4silence(uint8_t bus, uint8_t pre, uint8_t s) { (void)bus; (void)pre; (void)s; }
static uint8_t cur_dev[3], state[3];  /* state: 0 idle, 1 addr hi, 2 addr lo, 3 data */

/* simple register devices ("#i2cdev=<bus>,<addr hex>"): first written byte = register pointer */
struct regdev { uint8_t bus, addr, ptr, off, regs[256], used, readonly, block, nack; uint8_t blocks[256][32]; };
static struct regdev devs[16];
static uint8_t fault_bus, fault_addr;  /* "#dspfault": the next block read fails and register 0 gets garbage (#120) */
void host_i2c_fault(uint8_t bus, uint8_t addr) { fault_bus = bus; fault_addr = addr; }
static struct regdev *cur_rd[3];

static struct regdev *find(uint8_t bus, uint8_t addr);
void host_i2c_readonly(uint8_t bus, uint8_t addr);
void host_i2c_nack(uint8_t bus, uint8_t addr, uint8_t n)
{
	struct regdev *d = find(bus, addr);
	if (d)
		d->nack = n;
}
void host_i2c_add(uint8_t bus, uint8_t addr)
{
	for (int i = 0; i < 16; i++)
		if (!devs[i].used) {
			devs[i].used = 1;
			devs[i].bus = bus;
			devs[i].addr = addr & 0xFE;
			return;
		}
}

uint8_t *host_i2c_regs(uint8_t bus, uint8_t addr)
{
	for (int i = 0; i < 16; i++)
		if (devs[i].used && devs[i].bus == bus && devs[i].addr == (addr & 0xFE))
			return devs[i].regs;
	return NULL;
}

static struct regdev *find(uint8_t bus, uint8_t addr)
{
	for (int i = 0; i < 16; i++)
		if (devs[i].used && devs[i].bus == bus && devs[i].addr == (addr & 0xFE))
			return &devs[i];
	return NULL;
}
static int logged[3];

unsigned long host_delay_total;  /* "#delays": sum of all delay_ms since the last read */
void delay_ms(uint16_t ms) { host_delay_total += ms; }
void i2c_bus_init(uint8_t bus) { channel_open |= 1u << (4 + bus); }
unsigned long host_i2c_speed_calls[4];  /* "#i2cspeeds": i2c_speed calls per mode (0 base, 1 fast, 2 check, 3 ramp) */
void i2c_speed(uint8_t bus, uint8_t fast) { (void)bus; if (fast < 4) host_i2c_speed_calls[fast]++; }
uint8_t twi_sda(uint8_t bus) { (void)bus; return 1; }
uint8_t twi_scl_out(uint8_t bus) { (void)bus; return 1; }
uint8_t twi_master_status(uint8_t bus) { (void)bus; return 0x01; }  /* bus state idle */
void twi_bus_clear(uint8_t bus) { (void)bus; }
uint8_t twi_bus_recover(uint8_t bus) { (void)bus; return 1; }

static void lg(uint8_t bus, const char *fmt, unsigned v)
{
	if (!host_i2c_log)
		return;
	if (!logged[bus]) { printf("@i2c%u:", bus); logged[bus] = 1; }
	printf(fmt, v);
}

void twi_start(uint8_t bus) { state[bus] = 0xFE; i2c_err = 0; lg(bus, " S%.0u", 0); }
void twi_repstart(uint8_t bus) { state[bus] = 0xFE; lg(bus, " Sr%.0u", 0); }

void twi_wbyte(uint8_t bus, uint8_t b)
{
	lg(bus, " %02X", b);
	if (state[bus] == 0xFE) {
		cur_dev[bus] = b;
		state[bus] = (b & 1) ? 4 : 1;
		cur_rd[bus] = find(bus, b);
		cur_ee[bus] = NULL;
		for (int i = 0; i < 4; i++)
			if (ees[i].bus == bus && ees[i].addr == (b & 0xFE))
				cur_ee[bus] = &ees[i];
		if (cur_rd[bus] && cur_rd[bus]->nack) {  /* "#i2cnack": still busy (TAS3108 loading) */
			cur_rd[bus]->nack--;
			cur_rd[bus] = NULL;
		}
		if (!cur_rd[bus] && !cur_ee[bus])
			i2c_err = 1;  /* NACK: nobody at this address */
		return;
	}
	if (cur_rd[bus]) {
		if (state[bus] == 1) {
			cur_rd[bus]->ptr = b;
			cur_rd[bus]->off = 0;
			state[bus] = 3;
		} else if (cur_rd[bus]->block) {  /* TAS3108: a sub address holds a whole block */
			if (!cur_rd[bus]->readonly && cur_rd[bus]->off < 32)
				cur_rd[bus]->blocks[cur_rd[bus]->ptr][cur_rd[bus]->off] = b;
			cur_rd[bus]->off++;
		} else if (!cur_rd[bus]->readonly) {
			cur_rd[bus]->regs[cur_rd[bus]->ptr++] = b;
		} else {
			cur_rd[bus]->ptr++;
		}
		return;
	}
	if (!cur_ee[bus])
		return;
	switch (state[bus]) {
	case 1: eptr[bus] = (uint16_t)(b << 8); state[bus] = 2; break;
	case 2: eptr[bus] |= b; state[bus] = 3; break;
	case 3:
		if (!cur_ee[bus]->stuck)   /* #66: "#ee_stuck": writes get lost (a disturbed bus) */
			cur_ee[bus]->mem[eptr[bus]] = b;
		cur_ee[bus]->writes++;
		eptr[bus] = (uint16_t)((eptr[bus] & ~0x7F) | ((eptr[bus] + 1) & 0x7F));  /* page wrap */
		break;
	}
}

uint8_t twi_rbyte(uint8_t bus, uint8_t ack)
{
	uint8_t v = 0xFF;
	if (fault_bus == bus && cur_rd[bus] && cur_rd[bus]->block && cur_rd[bus]->addr == fault_addr) {
		static const uint8_t junk[4] = { 0x06, 0x00, 0x8B, 0xFB };
		memcpy(cur_rd[bus]->blocks[0], junk, 4);
		fault_bus = 0;
		i2c_err = 1;
		cur_rd[bus]->off++;
		return (uint8_t)~cur_rd[bus]->blocks[cur_rd[bus]->ptr][cur_rd[bus]->off - 1];
	}
	if (cur_rd[bus] && cur_rd[bus]->block)
		v = cur_rd[bus]->off < 32 ? cur_rd[bus]->blocks[cur_rd[bus]->ptr][cur_rd[bus]->off++] : 0;
	else if (cur_rd[bus])
		v = cur_rd[bus]->regs[cur_rd[bus]->ptr++];
	else if (cur_ee[bus])
		v = cur_ee[bus]->mem[eptr[bus]++];  /* sequential/current-address read */
	lg(bus, " r%02X", v);
	if (!ack)
		lg(bus, "N%.0u", 0);
	return v;
}

void twi_stop(uint8_t bus)
{
	lg(bus, " P%.0u", 0);
	if (host_i2c_log && logged[bus]) { printf("\n"); logged[bus] = 0; }
	state[bus] = 0;
}

void host_i2c_readonly(uint8_t bus, uint8_t addr)
{
	struct regdev *d = find(bus, addr);
	if (d)
		d->readonly = 1;
}

void host_i2c_block(uint8_t bus, uint8_t addr)
{
	struct regdev *d = find(bus, addr);
	if (d)
		d->block = 1;
}

const uint8_t *host_i2c_blockdata(uint8_t bus, uint8_t addr, uint8_t reg)
{
	struct regdev *d = find(bus, addr);
	return d ? d->blocks[reg] : NULL;
}

/* #66: the EEPROM at bus/addr loses every write (verification test) */
void host_ee_stuck(uint8_t bus, uint8_t addr, uint8_t on)
{
	for (int i = 0; i < 4; i++)
		if (ees[i].bus == bus && ees[i].addr == addr)
			ees[i].stuck = on;
}
