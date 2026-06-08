/*
 * Copyright 2013 Google Inc.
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
 */

#include <libpayload.h>
#include <vboot_nvstorage.h>
#include <vboot_api.h>

#include "base/init_funcs.h"
#include "base/timestamp.h"
#include "config.h"
#include "debug/cli/common.h"
#include "drivers/input/input.h"
#include "drivers/net/net.h"
#include "drivers/power/power.h"
#include "drivers/video/display.h"
#include "net/uip.h"
#include "net/uip_arp.h"
#include "netboot/dhcp.h"
#include "netboot/netboot.h"
#include "netboot/params.h"
#include "netboot/emmc_fallback.h"
#include "netboot/tftp.h"
#include "vboot/boot.h"
#include "vboot/util/flag.h"
#include "vboot/vbnv.h"

static void enable_graphics(void)
{
	display_init();
	backlight_update(1);

	if (!CONFIG_OPROM_MATTERS)
		return;

	int oprom_loaded = flag_fetch(FLAG_OPROM);

	// Manipulating vboot's internal data and calling its internal
	// functions is NOT NICE and will give you athlete's foot and make
	// you unpopular at parties. Right now it's the only way to ensure
	// graphics are enabled, though, so it's a necessary evil.
	if (!oprom_loaded) {
		printf("Enabling graphics.\n");

		vbnv_write(VBNV_OPROM_NEEDED, 1);

		printf("Rebooting.\n");
		if (cold_reboot())
			halt();
	}
}

static void print_ip_addr(const uip_ipaddr_t *ip)
{
	printf("%d.%d.%d.%d", uip_ipaddr1(ip), uip_ipaddr2(ip),
		uip_ipaddr3(ip), uip_ipaddr4(ip));
}

static void print_mac_addr(const uip_eth_addr *mac)
{
	for (int i = 0; i < ARRAY_SIZE(mac->addr); i++)
		printf("%s%02x", i ? ":" : "", mac->addr[i]);
}

static void * const payload = (void *)(uintptr_t)CONFIG_KERNEL_START;
static const uint32_t MaxPayloadSize = CONFIG_KERNEL_SIZE;

/* For the OpenWrt initramfs FIT: rootfs is embedded in the kernel image,
 * no root=/rdinit= needed — just kernel console. */
static char cmd_line[4096] = "console=ttyMSM0,115200n8";

int try_dhcp(uip_ipaddr_t *my_ip,
	     uip_ipaddr_t *next_ip,
	     uip_ipaddr_t *server_ip,
	     const char **dhcp_bootfile)
{
	static int mac_addr_set = 0;

	if (!mac_addr_set) {
		// Plug in the MAC address.
		const uip_eth_addr *mac_addr = net_get_mac();
		if (!mac_addr)
			halt();
		printf("MAC: ");
		print_mac_addr(mac_addr);
		printf("\n");
		uip_setethaddr(*mac_addr);
	}

	if (dhcp_request(next_ip, server_ip, dhcp_bootfile))
		return 1;

	printf("My ip is ");
	uip_gethostaddr(my_ip);
	print_ip_addr(my_ip);
	printf("\nThe DHCP server ip is ");
	print_ip_addr(server_ip);
	printf("\n");
	return 0;
}

/* v22: How long to wait for ethernet link before giving up on TFTP and
 * falling back to eMMC vboot. The Pi-side dnsmasq comes up fast, so 15 s
 * is comfortable; without a link partner this is the maximum hang the
 * user sees before the eMMC kernel boots. */
#define NETBOOT_LINK_TIMEOUT_MS  15000

/* v22: How many DHCP discover/request rounds to attempt before giving
 * up. try_dhcp's own retry interval is several seconds, so 4 rounds is
 * roughly 30 s of trying. */
#define NETBOOT_DHCP_MAX_TRIES  4

/* Returns 0 on a successful boot handoff (which usually never returns),
 * non-zero on any TFTP/DHCP/link failure so the caller can fall back
 * to eMMC vboot. */
int netboot(uip_ipaddr_t *tftp_ip, char *bootfile, char *argsfile, char *args)
{
	if (net_wait_for_link_timeout(NETBOOT_LINK_TIMEOUT_MS)) {
		printf("netboot: no link; aborting and letting caller "
		       "fall back to eMMC vboot.\n");
		return 1;
	}

	// Start up the network stack.
	uip_init();

	// Find out who we are.
	uip_ipaddr_t my_ip, next_ip, server_ip;
	const char *dhcp_bootfile;
	int dhcp_tries = 0;
	while (try_dhcp(&my_ip, &next_ip, &server_ip, &dhcp_bootfile)) {
		if (++dhcp_tries >= NETBOOT_DHCP_MAX_TRIES) {
			printf("netboot: DHCP failed %d times; falling back "
			       "to eMMC vboot.\n", dhcp_tries);
			return 1;
		}
		printf("Dhcp failed, retrying (%d/%d).\n",
		       dhcp_tries, NETBOOT_DHCP_MAX_TRIES);
	}

	if (!tftp_ip) {
		tftp_ip = &next_ip;
		printf("TFTP server IP supplied by DHCP server: ");
	} else {
		printf("TFTP server IP predefined by user: ");
	}
	print_ip_addr(tftp_ip);
	printf("\n");

	// Download the bootfile.
	uint32_t size;
	if (!bootfile) {
		bootfile = (char *)dhcp_bootfile;
		printf("Bootfile supplied by DHCP server: %s\n", bootfile);
	} else {
		printf("Bootfile predefined by user: %s\n", bootfile);
	}

	if (tftp_read(payload, tftp_ip, bootfile, &size, MaxPayloadSize)) {
		printf("Tftp failed; falling back to eMMC vboot.\n");
		if (dhcp_release(server_ip))
			printf("Dhcp release failed.\n");
		return 1;
	}
	printf("The bootfile was %d bytes long.\n", size);

	// Try to download command line file via TFTP if argsfile is specified
	if (argsfile && !(tftp_read(cmd_line, tftp_ip, argsfile, &size,
			sizeof(cmd_line) - 1))) {
		while (cmd_line[size - 1] <= ' ')  // strip trailing whitespace
			if (!--size) break;	   // and control chars (\n, \r)
		cmd_line[size] = '\0';
		while (size--)			   // replace inline control
			if (cmd_line[size] < ' ')  // chars with spaces
				cmd_line[size] = ' ';
		printf("Command line loaded dynamically from TFTP file: %s\n",
				argsfile);
	// If that fails or file wasn't specified fall back to args parameter
	} else if (args) {
		if (args != cmd_line)
			strncpy(cmd_line, args, sizeof(cmd_line) - 1);
		printf("Command line predefined by user.\n");
	}

	// We're done on the network, so release our IP.
	if (dhcp_release(server_ip)) {
		printf("Dhcp release failed.\n");
		return 1;
	}

	// Add tftp server IP into command line.
	static const char def_tftp_cmdline[] = " tftpserverip=xxx.xxx.xxx.xxx";
	int cmd_line_size = strlen(cmd_line);
	if (cmd_line_size + sizeof(def_tftp_cmdline) - 1 >= sizeof(cmd_line)) {
		printf("Out of space adding TFTP server IP to the command line.\n");
		return 1;
	}
	sprintf(&cmd_line[cmd_line_size], " tftpserverip=%d.%d.%d.%d",
		uip_ipaddr1(tftp_ip), uip_ipaddr2(tftp_ip),
		uip_ipaddr3(tftp_ip), uip_ipaddr4(tftp_ip));
	printf("The command line is: %s\n", cmd_line);

	// Boot.
	struct boot_info bi = {
		.kernel = payload,
		.cmd_line = cmd_line,
	};

	boot(&bi);

	/* boot() only returns on failure to actually hand off to the
	 * kernel (e.g. malformed FIT). Treat that as "TFTP path failed,
	 * try eMMC". */
	return 1;
}

int main(void) __attribute__((weak, alias("netboot_entry")));
int netboot_entry(void)
{
	// Initialize some consoles.
	serial_console_init();
	cbmem_console_init();
	video_console_init();
	input_init();

	printf("\n\nStarting netboot on " CONFIG_BOARD "...\n");

	timestamp_init();

	if (run_init_funcs())
		halt();

	// Make sure graphics are available if they aren't already.
	enable_graphics();

	if (CONFIG_CLI)
		console_loop();

	srand(timer_raw_value());

	uip_ipaddr_t *tftp_ip;
	char *bootfile, *argsfile;
	if (netboot_params_read(&tftp_ip, cmd_line, sizeof(cmd_line),
				&bootfile, &argsfile))
		printf("ERROR: Failed to read netboot parameters from flash\n");

	/* v22: try TFTP first. netboot() now returns non-zero on failure
	 * (link timeout / DHCP timeout / TFTP fail / malformed FIT)
	 * instead of halting. If it returns, fall back to vboot from the
	 * eMMC kernel partition — gale ships with OpenWrt installed
	 * there after the user's factory.bin → /dev/mmcblk0 dd. */
	if (!netboot(tftp_ip, bootfile, argsfile, cmd_line)) {
		printf("Got to the end!\n");
		halt();
	}

	printf("\n=== Falling back to eMMC kernel partition ===\n");
	/* emmc_boot_kernel_fallback returns only on failure (it hands off
	 * to the kernel on success, never returning). */
	emmc_boot_kernel_fallback(cmd_line);

	printf("eMMC fallback also failed; halting.\n");
	halt();
	return 0;
}
