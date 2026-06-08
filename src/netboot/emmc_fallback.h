/*
 * Copyright 2026 Google Inc. + mithro@.
 *
 * v22: lean eMMC kernel-partition loader used as a fallback from the
 * netboot main entry when TFTP isn't reachable. NOT a full vboot —
 * skips signature verification (this only runs in dev mode anyway),
 * just locates the body in the vboot kernel partition and hands it to
 * the existing depthcharge boot() machinery.
 *
 * Kept deliberately small so the netboot.elf still fits in gale's
 * FW_MAIN_A CBFS slot.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of
 * the License, or (at your option) any later version.
 */

#ifndef __NETBOOT_EMMC_FALLBACK_H__
#define __NETBOOT_EMMC_FALLBACK_H__

/* Try to boot the OpenWrt (or other ChromeOS-kernel-format) image from
 * the eMMC's kernel partition. Picks the first fixed block device with
 * a ChromeOS-magic'd kernel partition; for gale that's /dev/mmcblk0p1.
 *
 * `cmd_line` is reused verbatim (the netboot path already populated it
 * from the SHARED_DATA params region — root=, panic=, console=, etc.).
 *
 * Returns only on failure. On success, boot() takes over and never
 * returns. */
int emmc_boot_kernel_fallback(const char *cmd_line);

#endif /* __NETBOOT_EMMC_FALLBACK_H__ */
