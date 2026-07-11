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

#include <assert.h>
#include <endian.h>
#include <libpayload.h>
#include <stdint.h>

#include "drivers/net/net.h"
#include "net/net.h"
#include "net/uip.h"
#include "net/uip_udp_packet.h"
#include "netboot/tftp.h"

typedef enum TftpStatus
{
	TftpPending = 0,
	TftpSuccess = 1,
	TftpFailure = 2
} TftpStatus;

// Wait this long for the next data block before resending our last
// packet (the read request or an ack). Mirrors dhcp.c's
// DhcpRespTimeoutUs.
static const uint64_t TftpRespTimeoutUs = 3 * 1000 * 1000;

// How many consecutive timeout rounds (no forward progress) before the
// transfer is abandoned. Giving up cleanly hands control back to the
// vboot/eMMC fallback and the boot-level reboot-retry loop, which is
// the correct recovery. The old loop resent after EVERY empty
// net_poll() -- no timeout at all -- so a single lost DATA packet
// turned this client into a line-rate ack cannon (observed live
// 2026-07-11: ~160k acks/s, each duplicate ack eliciting another DATA
// resend from the server) that starved its own receive path forever.
static const int TftpMaxResends = 4;

static TftpStatus tftp_status;

static uint8_t *tftp_dest;
static int tftp_got_response;
static int tftp_blocknum;
static uint32_t tftp_total_size;
static uint32_t tftp_max_size;

typedef struct TftpAckPacket
{
	uint16_t opcode;
	uint16_t block;
} TftpAckPacket;

static void tftp_print_error_pkt(void)
{
	if (uip_datalen() >= 4) {
		uint16_t error;
		memcpy(&error, (uint8_t *)uip_appdata + 2,
			sizeof(error));
		error = ntohw(error);
		printf("Error code %d", error);
		switch (error) {
		case TftpUndefined:
			printf(" (Undefined)\n");
			break;
		case TftpFileNotFound:
			printf(" (File not found)\n");
			break;
		case TftpAccessViolation:
			printf(" (Access violation)\n");
			break;
		case TftpNoSpace:
			printf(" (Not enough space)\n");
			break;
		case TftpIllegalOp:
			printf(" (Illegal operation)\n");
			break;
		case TftpUnknownId:
			printf(" (Unknown transfer ID)\n");
			break;
		case TftpFileExists:
			printf(" (File already exists)\n");
			break;
		case TftpNoSuchUser:
			printf(" (No such user)\n");
			break;
		default:
			printf("\n");
		}
	}
	if (uip_datalen() > 4) {
		// Copy out the error message so we can null terminate it.
		int message_len = uip_datalen() - 4 + 1;
		char *message = xmalloc(message_len);

		message[message_len - 1] = 0;
		memcpy(message, uip_appdata, message_len - 1);
		printf("Error message: %s\n", message);
		free(message);
	}
}

static void tftp_callback(void)
{
	// If there isn't at least an opcode, ignore the packet.
	if (!uip_newdata())
		return;
	if (uip_datalen() < 2)
		return;

	if (!uip_udp_conn->rport) {
		int srcport_offset = offsetof(struct uip_udpip_hdr, srcport);
		memcpy(&uip_udp_conn->rport,
			&uip_buf[CONFIG_UIP_LLH_LEN + srcport_offset],
			sizeof(uip_udp_conn->rport));
	}

	// Extract the opcode.
	uint16_t opcode;
	memcpy(&opcode, uip_appdata, sizeof(opcode));
	opcode = ntohw(opcode);

	// If there was an error, report it and stop the transfer.
	if (opcode == TftpError) {
		tftp_status = TftpFailure;
		printf(" error!\n");
		tftp_print_error_pkt();
		return;
	}

	// We should only get data packets. Those are at least 4 bytes long.
	if (opcode != TftpData || uip_datalen() < 4)
		return;

	// Get the block number.
	uint16_t blocknum;
	memcpy(&blocknum, (uint8_t *)uip_appdata + 2, sizeof(blocknum));
	blocknum = ntohw(blocknum);

	// Ignore blocks which are duplicated or out of order.
	if (blocknum != tftp_blocknum)
		return;

	void *new_data = (uint8_t *)uip_appdata + 4;
	int new_data_len = uip_datalen() - 4;

	// If the block is too big, reject it.
	if (new_data_len > TftpMaxBlockSize)
		return;

	// If we're out of space give up.
	if (new_data_len > tftp_max_size - tftp_total_size) {
		tftp_status = TftpFailure;
		printf("TFTP transfer too large.\n");
		return;
	}

	// If there's any data, copy it in.
	if (new_data_len) {
		memcpy(tftp_dest, new_data, new_data_len);
		tftp_dest += new_data_len;
	}
	tftp_total_size += new_data_len;

	// If this block was less than the maximum size, the transfer is
	// done. Ack it (RFC 1350 requires acknowledging the final DATA
	// packet) so the server closes the transfer instead of retrying.
	if (new_data_len < TftpMaxBlockSize) {
		TftpAckPacket ack = {
			htonw(TftpAck),
			htonw(tftp_blocknum)
		};
		memcpy(uip_appdata, &ack, sizeof(ack));
		uip_udp_send(sizeof(ack));
		tftp_status = TftpSuccess;
		return;
	}

	// Prepare an ack.
	TftpAckPacket ack = {
		htonw(TftpAck),
		htonw(tftp_blocknum)
	};
	memcpy(uip_appdata, &ack, sizeof(ack));
	uip_udp_send(sizeof(ack));

	// Move on to the next block.
	tftp_blocknum++;

	if (!(tftp_blocknum % 10)) {
		// Give some feedback that something is happening.
		printf("#");
	}
	tftp_got_response = 1;
}

int tftp_read(void *dest, uip_ipaddr_t *server_ip, const char *bootfile,
	uint32_t *size, uint32_t max_size)
{
	// Build the read request packet.
	uint16_t opcode = htonw(TftpReadReq);
	int opcode_len = sizeof(opcode);

	int name_len = strlen(bootfile) + 1;

	const char mode[] = "Octet";
	int mode_len = sizeof(mode);

	int read_req_len = opcode_len + name_len + mode_len;
	uint8_t *read_req = xmalloc(read_req_len);

	memcpy(read_req, &opcode, opcode_len);
	memcpy(read_req + opcode_len, bootfile, name_len);
	memcpy(read_req + opcode_len + name_len, mode, mode_len);

	// Set up the UDP connection.
	struct uip_udp_conn *conn = uip_udp_new(server_ip, htonw(TftpPort));
	if (!conn) {
		printf("Failed to set up UDP connection.\n");
		free(read_req);
		return -1;
	}

	// Send the request.
	printf("Sending tftp read request... ");
	uip_udp_packet_send(conn, read_req, read_req_len);
	conn->rport = 0;
	printf("done.\n");

	// Prepare for the transfer.
	printf("Waiting for the transfer... ");
	tftp_status = TftpPending;
	tftp_dest = dest;
	tftp_blocknum = 1;
	tftp_total_size = 0;
	tftp_max_size = max_size;

	// Poll the network driver until the transaction is done. Resend
	// only after TftpRespTimeoutUs without forward progress (mirroring
	// dhcp_send_packet), and give up after TftpMaxResends consecutive
	// timeout rounds so the caller can fall through to the eMMC path.

	net_set_callback(&tftp_callback);
	int resends = 0;
	while (tftp_status == TftpPending) {
		tftp_got_response = 0;
		uint64_t start = timer_us(0);
		do {
			net_poll();
		} while (tftp_status == TftpPending && !tftp_got_response &&
			 timer_us(start) < TftpRespTimeoutUs);
		if (tftp_got_response) {
			// Forward progress: a fresh stall gets a fresh
			// resend budget.
			resends = 0;
			continue;
		}
		if (tftp_status != TftpPending)
			break;

		if (++resends > TftpMaxResends) {
			printf("TFTP timed out after %d retries.\n",
			       TftpMaxResends);
			tftp_status = TftpFailure;
			break;
		}

		// No response. Resend our last packet and try again.
		if (tftp_blocknum == 1) {
			// Resend the read request.
			conn->rport = htonw(TftpPort);
			uip_udp_packet_send(conn, read_req, read_req_len);
			conn->rport = 0;
		} else {
			// Resend the last ack.
			TftpAckPacket ack = {
				htonw(TftpAck),
				htonw(tftp_blocknum - 1)
			};
			uip_udp_packet_send(conn, &ack, sizeof(ack));
		}
	}
	uip_udp_remove(conn);
	free(read_req);
	net_set_callback(NULL);

	// See what happened.
	if (tftp_status == TftpFailure) {
		// The error was printed when it was received.
		return -1;
	} else {
		if (size)
			*size = tftp_total_size;
		printf(" done.\n");
		return 0;
	}
}
