/*
 * Copyright 2026 Google Inc. + mithro@.
 *
 * v22: lean eMMC kernel-partition loader used as a fallback from the
 * netboot main entry when TFTP isn't reachable. NOT a full vboot —
 * skips signature verification (this only runs in dev mode anyway),
 * just locates the body in the vboot kernel partition and hands it to
 * the existing depthcharge boot() machinery.
 *
 * The body is expected to be a FIT image (which is what OpenWrt's
 * chromium google_wifi factory.bin writes to mmcblk0p1). boot() →
 * fit_load handles the rest exactly the same way the TFTP path does.
 *
 * This file is *deliberately small* so we don't blow past gale's
 * FW_MAIN_A CBFS slot (~66 KiB free) which is what was killing the
 * vboot_select_and_load_kernel-based fallback.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of
 * the License, or (at your option) any later version.
 */

#include <libpayload.h>
#include <stdint.h>
#include <string.h>

#include "base/gpt.h"
#include "boot/fit.h"
#include "drivers/storage/blockdev.h"
#include "image/symbols.h"
#include "netboot/emmc_fallback.h"
#include "vboot/boot.h"

/* Subset of VbKeyBlockHeader / VbKernelPreambleHeader, packed and at
 * known offsets. We only need:
 *   key block: magic[0..7] = "CHROMEOS", key_block_size at +0x10
 *   preamble (just after key block): preamble_size at +0x00
 * Both are __packed in vboot_reference. Mirror them here to avoid
 * dragging the rest of the vboot library headers in. */
struct __attribute__((packed)) kpart_keyblock_min {
	uint8_t  magic[8];          /* "CHROMEOS" */
	uint32_t hdr_version_major;
	uint32_t hdr_version_minor;
	uint64_t key_block_size;
};

struct __attribute__((packed)) kpart_preamble_min {
	uint64_t preamble_size;
};

/* GPT partition entry GUID for ChromeOS kernel ("FE3A2A5D-4F32-41A7-...").
 * For gale's eMMC the partition layout is determined by the
 * OpenWrt factory.bin dd; the kernel happens to be partition #1
 * (mmcblk0p1). We pick the first partition whose first block starts
 * with "CHROMEOS" rather than rely on GUID — simpler, and survives
 * different OpenWrt versions / partition tables. */

#define BLOCK_SIZE 512
#define KERNEL_SCAN_PARTITIONS 8  /* check up to first 8 partitions */

static void *kbuf(void)
{
	return &_kernel_start;
}

static size_t kbuf_size(void)
{
	return (uintptr_t)&_kernel_end - (uintptr_t)&_kernel_start;
}

/* Run the controllers' update() once so block devices appear. The
 * regular vboot path does this implicitly via VbSelectAndLoadKernel. */
static void update_block_controllers(void)
{
	BlockDevCtrlr *ctrlr;
	list_for_each(ctrlr, fixed_block_dev_controllers, list_node) {
		if (ctrlr->need_update && ctrlr->ops.update)
			ctrlr->ops.update(&ctrlr->ops);
	}
}

/* Read `count` blocks starting at LBA `start` from bdev into buf.
 * Returns 0 on full read, non-zero on short read. */
static int bdev_read_blocks(BlockDev *bdev, lba_t start, lba_t count,
			    void *buf)
{
	lba_t got = bdev->ops.read(&bdev->ops, start, count, buf);
	return (got == count) ? 0 : 1;
}

/* Try mmcblk0p<N> for N=1..KERNEL_SCAN_PARTITIONS: scan each candidate
 * via GPT, check for the CHROMEOS magic. Returns 0 on success with
 * partition start LBA + count in *out_lba and *out_blocks. */
static int find_kernel_partition(BlockDev *bdev, lba_t *out_lba,
				 lba_t *out_blocks)
{
	uint8_t *gpt_buf = kbuf();
	const lba_t gpt_lba = 1;
	const lba_t gpt_lba_count = 33; /* GPT primary header + entries */
	if (bdev_read_blocks(bdev, gpt_lba, gpt_lba_count, gpt_buf)) {
		printf("emmc: failed to read GPT header on %s\n", bdev->name);
		return 1;
	}

	/* Quick GPT entry walk: entries start at LBA 2 (right after the
	 * GPT header at LBA 1). Each entry is 128 bytes. The first
	 * 128-byte entry block we read at offset BLOCK_SIZE within
	 * gpt_buf. */
	const uint8_t *entries = gpt_buf + BLOCK_SIZE;
	for (int i = 0; i < KERNEL_SCAN_PARTITIONS; i++) {
		const uint8_t *e = entries + i * 128;
		uint64_t first_lba = *(uint64_t *)(e + 32);
		uint64_t last_lba  = *(uint64_t *)(e + 40);
		if (first_lba == 0 || last_lba <= first_lba)
			continue;

		/* Read the first block of this partition; check for the
		 * CHROMEOS magic. */
		uint8_t first_block[BLOCK_SIZE];
		if (bdev_read_blocks(bdev, first_lba, 1, first_block))
			continue;
		if (memcmp(first_block, "CHROMEOS", 8) != 0)
			continue;

		*out_lba = first_lba;
		*out_blocks = last_lba - first_lba + 1;
		printf("emmc: found CHROMEOS kernel at partition %d "
		       "(LBA %llu, %llu blocks)\n",
		       i + 1, (unsigned long long)first_lba,
		       (unsigned long long)*out_blocks);
		return 0;
	}
	return 1;
}

int emmc_boot_kernel_fallback(const char *cmd_line)
{
	update_block_controllers();

	BlockDev *bdev = NULL;
	BlockDev *cur;
	list_for_each(cur, fixed_block_devices, list_node) {
		bdev = cur;
		printf("emmc: candidate block device %s (block_size=%u, "
		       "block_count=%llu)\n",
		       cur->name ?: "(unnamed)", cur->block_size,
		       (unsigned long long)cur->block_count);
		break;  /* first one wins for now */
	}
	if (!bdev) {
		printf("emmc: no fixed block devices.\n");
		return 1;
	}
	if (bdev->block_size != BLOCK_SIZE) {
		printf("emmc: unexpected block size %u (want %u)\n",
		       bdev->block_size, BLOCK_SIZE);
		return 1;
	}

	lba_t k_lba, k_blocks;
	if (find_kernel_partition(bdev, &k_lba, &k_blocks))
		return 1;

	/* Cap the read to what fits in the kernel buffer. */
	size_t bytes_in_buf = kbuf_size();
	lba_t  blocks_in_buf = bytes_in_buf / BLOCK_SIZE;
	if (k_blocks > blocks_in_buf) {
		printf("emmc: clamping partition read from %llu to %llu blocks "
		       "(buffer is %zu B)\n",
		       (unsigned long long)k_blocks,
		       (unsigned long long)blocks_in_buf, bytes_in_buf);
		k_blocks = blocks_in_buf;
	}

	uint8_t *buf = kbuf();
	if (bdev_read_blocks(bdev, k_lba, k_blocks, buf)) {
		printf("emmc: failed to read kernel partition\n");
		return 1;
	}
	printf("emmc: read %llu blocks (%llu KB) from kernel partition\n",
	       (unsigned long long)k_blocks,
	       (unsigned long long)k_blocks / 2);

	struct kpart_keyblock_min *kb = (void *)buf;
	if (memcmp(kb->magic, "CHROMEOS", 8) != 0) {
		printf("emmc: kernel partition magic mismatch (got %02x%02x%02x%02x...)\n",
		       buf[0], buf[1], buf[2], buf[3]);
		return 1;
	}
	uint64_t key_block_size = kb->key_block_size;
	if (key_block_size == 0 || key_block_size > 4 * 1024) {
		printf("emmc: implausible key_block_size %llu — bailing\n",
		       (unsigned long long)key_block_size);
		return 1;
	}

	struct kpart_preamble_min *pre = (void *)(buf + key_block_size);
	uint64_t preamble_size = pre->preamble_size;
	if (preamble_size == 0 || preamble_size > 64 * 1024) {
		printf("emmc: implausible preamble_size %llu — bailing\n",
		       (unsigned long long)preamble_size);
		return 1;
	}

	uint64_t body_off = key_block_size + preamble_size;
	printf("emmc: key_block_size=0x%llx preamble_size=0x%llx body_off=0x%llx\n",
	       (unsigned long long)key_block_size,
	       (unsigned long long)preamble_size,
	       (unsigned long long)body_off);

	/* Copy the body to kernel_start so boot()/fit_load() find a FIT
	 * exactly where they expect to. */
	uint8_t *body_src = buf + body_off;
	size_t body_len = (k_blocks * BLOCK_SIZE) - body_off;
	memmove(buf, body_src, body_len);
	printf("emmc: body now at kernel_start, %zu bytes — invoking boot()\n",
	       body_len);

	/* cmd_line was populated by netboot.c (the SHARED_DATA netboot
	 * params plus tftpserverip) and handed to us. Pass it through
	 * so the kernel still sees root=/dev/mmcblk0p2 etc. boot() takes
	 * a non-const char *; the cast is fine because boot() doesn't
	 * modify it. */
	struct boot_info bi = {
		.kernel = buf,
		.cmd_line = (char *)cmd_line,
	};
	boot(&bi);

	printf("emmc: boot() returned — kernel handoff failed.\n");
	return 1;
}
