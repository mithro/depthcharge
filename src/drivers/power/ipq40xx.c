/*
 * Copyright 2015 Google Inc.
 *
 * See file CREDITS for list of people who contributed to this
 * project.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of
 * the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but without any warranty; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston,
 * MA 02111-1307 USA
 */

#include <libpayload.h>
#include "base/container_of.h"
#include "drivers/power/power.h"
#include "board/gale/board.h"

#define GCNT_PSHOLD		((void *)0x004AB000u)

/*
 * KPSS watchdog (qcom,kpss-wdt-ipq4019 @ 0xB017000, sleep-clock driven).
 * Register layout and arming sequence per U-Boot/Linux qcom-wdt (kpss):
 * disable, reset counter, program bark/bite, enable. A bite resets the
 * whole SoC through SBL -- the same mechanism the shipping OS uses to
 * reboot ipq40xx, with no dependence on PSHOLD board wiring.
 */
#define KPSS_WDT_BASE		((void *)0x0B017000u)
#define KPSS_WDT_RST		(KPSS_WDT_BASE + 0x04)
#define KPSS_WDT_EN		(KPSS_WDT_BASE + 0x08)
#define KPSS_WDT_BARK_TIME	(KPSS_WDT_BASE + 0x10)
#define KPSS_WDT_BITE_TIME	(KPSS_WDT_BASE + 0x14)
#define KPSS_WDT_SLEEP_HZ	32768

static int ipq40xx_cold_reboot(struct PowerOps *me)
{
	/*
	 * The legacy TCSR_BOOT_MISC_DETECT / TCSR_RESET_DEBUG_SW_ENTRY /
	 * GCNT_PSHOLD pokes take an asynchronous external abort on gale
	 * (bus error, observed DFSR 0x1c06; the abort handler then halts,
	 * so no reset ever happened and the netboot->eMMC->reboot retry
	 * loop died here). Use the KPSS watchdog instead: armed with a
	 * ~250 ms bite, the SoC resets even if later code crashes.
	 */
	writel(0, KPSS_WDT_EN);
	writel(1, KPSS_WDT_RST);
	writel(KPSS_WDT_SLEEP_HZ / 8, KPSS_WDT_BARK_TIME);
	writel(KPSS_WDT_SLEEP_HZ / 4, KPSS_WDT_BITE_TIME);
	writel(1, KPSS_WDT_EN);

	for (;;)
		;
	return 0;
}

static int ipq40xx_power_off(struct PowerOps *me)
{
	printf("Power off not yet implemented, invoking cold_reboot().\n");
	return ipq40xx_cold_reboot(me);
}

PowerOps *new_ipq40xx_power_ops(void)
{
	PowerOps *pops = xzalloc(sizeof(*pops));

	pops->cold_reboot = ipq40xx_cold_reboot;
	pops->power_off = ipq40xx_power_off;

	return pops;
}
