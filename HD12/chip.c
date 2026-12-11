#include <pin.h>
#include <tick.h>
#include <timer.h>
#include <debug.h>
#include <common.h>
#include <chip.h>
#include <system.h>
#include <dbgi2c.h>

/* wait debug i2c ready */
#define CHIP_BOOT_TIME	1500
#define C2C_LINK_STATUS 0x7050000208
#define C2C_START       0xdeadbeef
#define C2C_PULLUP      0x5a5a5a5a

static volatile int is_chip_ready;
static volatile int is_chip_enabled;
static volatile int need_enable_chip;

static volatile int chip_vddr_status;

/*
 * C2C retimer reset handshake.
 *
 * HOST_PWRGD is the retimer reset switch: low holds the retimer in reset,
 * high releases it. One reset cycle is:
 *
 *   both APs clear their mailbox (0)  -> assert HOST_PWRGD (retimer in reset)
 *   both APs write 0xdeadbeef         -> release HOST_PWRGD, ack both with
 *                                        0x5a5a5a5a
 *
 * The two SOCs of a card are driven by two independent APs whose rebinds can
 * be seconds apart, so requiring both registers to read the same value at the
 * same instant made the handshake depend on AP timing and produced 30s
 * timeouts. Latch each SOC's clear/request instead. A SOC's request latch is
 * dropped when it clears again, so every cycle starts with a fresh
 * clear-before-request (which the AP driver always does).
 */
static unsigned char c2c_cleared[SOC_NUM];
static unsigned char c2c_requested[SOC_NUM];

/* read one SOC's mailbox; returns 0 on success */
static int c2c_read_mailbox(int soc, uint32_t *val)
{
	int retry;

	for (retry = 0; retry < 3; retry++) {
		if (dbgi2c_read32(soc, C2C_LINK_STATUS, val) == 0)
			return 0;
		mdelay(1);
	}
	return -1;
}

/* update the per-SOC latches from one mailbox value */
static void c2c_track(int soc, uint32_t val)
{
	if (val == 0x0) {
		c2c_cleared[soc] = 1;
		c2c_requested[soc] = 0;	/* new request cycle */
	} else if (val == C2C_START) {
		c2c_requested[soc] = 1;
	}
}

int chip_is_enabled(void)
{
	if (is_chip_enabled)
		return tick64_get() > CHIP_BOOT_TIME;
	else
		return false;
}

void chip_destroy(void)
{
	nvic_disable_irq(PCIE_RESET_NVIC);
	exti_interrupt_disable(PCIE_RESET_EXTI);
	exti_reset_request(PCIE_RESET_EXTI);
	timer_stop();
	is_chip_ready = 0;
}
void sys_rst_enable(void)
{
	/* PB0 is adc pin in this pcb, next pcb version will change other pin,
	 * so, now hw version is not work, becasuse this pin is used
	 * to control pcie switch prst
	 */
	gpio_bit_set(SYS_RST_X_H_BM0_PORT, SYS_RST_X_H_BM0_PIN);
	gpio_bit_set(SYS_RST_X_H_BM1_PORT, SYS_RST_X_H_BM1_PIN);

	/* count from 0 when first time enabled */

	if (!is_chip_enabled)
		tick64_set(0);

	is_chip_enabled = true;
}

void sys_rst_disable(void)
{
	is_chip_enabled = false;

	gpio_bit_reset(SYS_RST_X_H_BM0_PORT, SYS_RST_X_H_BM0_PIN);
	gpio_bit_reset(SYS_RST_X_H_BM1_PORT, SYS_RST_X_H_BM1_PIN);
}

int chip_enable(void)
{
	return is_chip_enabled;
}

void c2c_rst_enbale(void)
{
	gpio_bit_set(BM0_C2C2_L0_ERST_H_PORT, BM0_C2C2_L0_ERST_H_PIN);
	gpio_bit_set(BM1_C2C4_L0_ERST_H_PORT, BM1_C2C4_L0_ERST_H_PIN);
}

void set_vddr_wake_status(int chip, int flag)
{
	if (flag){
		if (chip == 0)
			gpio_bit_set(BM0_VDDR_WAKE_PORT, BM0_VDDR_WAKE_PIN);
		else
			gpio_bit_set(BM1_VDDR_WAKE_PORT, BM1_VDDR_WAKE_PIN);
	} else {
		if (chip == 0)
			gpio_bit_reset(BM0_VDDR_WAKE_PORT, BM0_VDDR_WAKE_PIN);
		else
			gpio_bit_reset(BM1_VDDR_WAKE_PORT, BM1_VDDR_WAKE_PIN);
	}

	chip_vddr_status &= 1 << chip;
}

int get_chip_vddr_status(int chip)
{
	return (chip_vddr_status & 1 << chip);
}

void host_powergood_init(void)
{
	gpio_mode_set(HOST_PWRGD_PORT, GPIO_MODE_OUTPUT, GPIO_PUPD_PULLDOWN, HOST_PWRGD_PIN);
	gpio_output_options_set(HOST_PWRGD_PORT, GPIO_OTYPE_PP, GPIO_OSPEED_50MHZ, HOST_PWRGD_PIN);
	gpio_bit_reset(HOST_PWRGD_PORT, HOST_PWRGD_PIN);
	dbg_printf("HOST_PWRGD after power sequence: %d\n", gpio_output_bit_get(HOST_PWRGD_PORT, HOST_PWRGD_PIN));
}

/*
 * Both SOCs have cleared their mailbox -> a retimer reset cycle is starting.
 * Assert the retimer reset switch now; it stays asserted until both SOCs
 * have written 0xdeadbeef (see c2c_check()). Latching the clears lets the
 * second SOC arrive seconds after the first.
 */
void reset_c2c(void)
{
	uint32_t val;
	int i, all;

	/* the retimer is already held in reset */
	if (!gpio_output_bit_get(HOST_PWRGD_PORT, HOST_PWRGD_PIN))
		return;

	for (i = 0; i < SOC_NUM; i++) {
		if (c2c_read_mailbox(i, &val))
			return;
		c2c_track(i, val);
	}

	all = 1;
	for (i = 0; i < SOC_NUM; i++)
		if (!c2c_cleared[i])
			all = 0;
	if (!all)
		return;

	gpio_bit_reset(HOST_PWRGD_PORT, HOST_PWRGD_PIN);
	dbg_printf("C2C link down, pull down HOST_PWRGD\n");
}

/*
 * Both SOCs have requested the retimer reset -> release it (raise
 * HOST_PWRGD) and write the 0x5a5a5a5a ack to both.
 */
void c2c_check(void)
{
	uint32_t val;
	int i, all;

	/* the retimer is released: nothing to do until a new reset cycle */
	if (gpio_output_bit_get(HOST_PWRGD_PORT, HOST_PWRGD_PIN))
		return;

	for (i = 0; i < SOC_NUM; i++) {
		if (c2c_read_mailbox(i, &val))
			return;
		c2c_track(i, val);
	}

	all = 1;
	for (i = 0; i < SOC_NUM; i++)
		if (!c2c_requested[i])
			all = 0;
	if (!all)
		return;

	gpio_bit_set(HOST_PWRGD_PORT, HOST_PWRGD_PIN);
	dbg_printf("C2C link start, pull up HOST_PWRGD\n");

	for (i = 0; i < SOC_NUM; i++) {
		if (dbgi2c_write32(i, C2C_LINK_STATUS, C2C_PULLUP))
			dbg_printf("C2C PULLUP write failed on SOC%d\n", i);
		c2c_cleared[i] = 0;
		c2c_requested[i] = 0;
	}
}

