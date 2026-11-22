// SPDX-License-Identifier: GPL-2.0+
/* Microchip Sparx5 Switch driver
 *
 * Handle Watchdog pretimeout by resetting the switch core as the
 * hardware watchdog does not do this. On Sparx5 the CPU is reset together
 * with it, like on a software reboot.
 *
 * Copyright (c) 2026 Microchip Technology Inc. and its subsidiaries.
 */

#include "sparx5_main.h"

/* GENERAL_CTRL:IF_SI_OWNER: the SPI interface is owned by the boot master */
#define SPX5_WDT_IF_SI_OWNER_SIBM	1

static void sparx5_watchdog_reset_chip(struct sparx5 *sparx5)
{
	/* Sparx5: reset the CPU together with the switch core, so that a
	 * watchdog reset leaves the chip in the same state as a software
	 * reboot:
	 *
	 * 1. Hand the SPI interface back to the boot master, or the boot ROM
	 *    may not be able to read the bootloader from SPI flash.
	 * 2. Clear the VCore protection that sparx5-switch-reset set at boot.
	 * 3. SOFT_CHIP_RST, which then resets the CPU and the switch core
	 *    together.
	 *
	 * If this handler never runs (the CPU is too stuck to take the
	 * interrupt), the watchdog timeout still resets the CPU.
	 */
	if (is_sparx5(sparx5)) {
		/* Racy with the SPI mux (drivers/mux/sparx5-spi.c), which updates
		 * GENERAL_CTRL through the CPU syscon regmap from process
		 * context. Not serialized, since the chip is reset right after.
		 * If the mux writes in between, the SPI interface may stay with
		 * the owner the mux selected.
		 */
		spx5_rmw(CPU_GENERAL_CTRL_IF_SI_OWNER_SET(SPX5_WDT_IF_SI_OWNER_SIBM),
			 CPU_GENERAL_CTRL_IF_SI_OWNER,
			 sparx5, CPU_GENERAL_CTRL);

		spx5_rmw(CPU_RESET_PROT_STAT_SYS_RST_PROT_VCORE_SET(0),
			 CPU_RESET_PROT_STAT_SYS_RST_PROT_VCORE,
			 sparx5, CPU_RESET_PROT_STAT);

		/* Emergency level, so that it reaches the console before the
		 * reset
		 */
		dev_emerg(sparx5->dev, "watchdog pretimeout, resetting chip\n");
	} else {
		dev_emerg(sparx5->dev, "watchdog pretimeout, resetting switch core\n");
	}

	spx5_wr(GCB_SOFT_RST_SOFT_CHIP_RST_SET(1), sparx5, GCB_SOFT_RST);
}

/* Reset in hard interrupt context, this does not depend on any pretimeout governor */
static irqreturn_t sparx5_watchdog_handler(int irq, void *args)
{
	struct sparx5 *sparx5 = args;

	/* CONFIG_DEBUG_SHIRQ calls shared handlers once more while freeing them */
	if (!READ_ONCE(sparx5->wdt_armed))
		return IRQ_NONE;

	sparx5_watchdog_reset_chip(sparx5);

	return IRQ_HANDLED;
}

void sparx5_watchdog_init(struct sparx5 *sparx5)
{
	int err;

	/* without the interrupt only the CPU is reset, the switch core is not */
	if (sparx5->wdt_irq < 0) {
		dev_info(sparx5->dev, "no watchdog pretimeout support\n");
		return;
	}

	/* armed before the handler is installed, since the shared line can
	 * deliver a pretimeout as soon as the handler has been registered
	 */
	WRITE_ONCE(sparx5->wdt_armed, true);

	err = devm_request_irq(sparx5->dev, sparx5->wdt_irq,
			       sparx5_watchdog_handler,
			       IRQF_SHARED | IRQF_TRIGGER_RISING,
			       "sparx5-watchdog", sparx5);

	if (err) {
		dev_err(sparx5->dev, "watchdog irq %d not available: %d\n",
			sparx5->wdt_irq, err);
		WRITE_ONCE(sparx5->wdt_armed, false);
		sparx5->wdt_irq = -ENXIO;
	}
}

void sparx5_watchdog_deinit(struct sparx5 *sparx5)
{
	if (sparx5->wdt_irq < 0)
		return;

	/* disarm first, freeing a shared irq can call the handler one last time */
	WRITE_ONCE(sparx5->wdt_armed, false);

	/* free our own action only, the line is shared with the watchdog driver */
	devm_free_irq(sparx5->dev, sparx5->wdt_irq, sparx5);
	sparx5->wdt_irq = -ENXIO;
}
