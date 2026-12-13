/*
 * This file is part of the libsigrok project.
 *
 * Copyright (C) 2026 Telmo Miguel-Medina <tmiguel@ubu.es>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef LIBSIGROK_HARDWARE_TIEPIE_HS5_PROTOCOL_H
#define LIBSIGROK_HARDWARE_TIEPIE_HS5_PROTOCOL_H

#include <stdint.h>
#include <glib.h>
#include <libusb.h>
#include <libsigrok/libsigrok.h>
#include "libsigrok-internal.h"

#define LOG_PREFIX "tiepie-hs5"

#define TIEPIE_HS5_VID			0x0e36
#define TIEPIE_HS5_PID			0x001b

/*
 * The HS5 is built around a Cypress EZ-USB FX2. After power-up it presents
 * the FX2 default descriptor (four alternate settings, alternate 0 without
 * endpoints, no strings) until the host loads the 8051 firmware. The running
 * firmware renumerates with one alternate setting holding six bulk endpoints.
 * Both states use the same VID/PID.
 */
#define TIEPIE_HS5_FX2_FIRMWARE		"tiepie-hs5-fx2.fw"
#define TIEPIE_HS5_FPGA_FIRMWARE	"tiepie-hs5-fpga.bin"
#define TIEPIE_HS5_FPGA_MAX_SIZE	(1024 * 1024)

#define USB_CONFIGURATION		1
#define USB_INTERFACE			0
#define FW_ENDPOINT_COUNT		6

#define EP_CMD_OUT			0x01
#define EP_CMD_IN			0x81
#define EP_FPGA_OUT			0x02
#define EP_DATA_IN			0x86
#define EP_EVENT_IN			0x88

#define CMD_TIMEOUT_MS			1000
#define FPGA_TIMEOUT_MS			3000
#define MAX_RENUM_DELAY_MS		5000
#define CPU_RESTART_DELAY_US		(50 * 1000)

/*
 * Command channel: the host writes [opcode, 0x00, parameters...] to EP 0x01
 * and the device answers on EP 0x81 with [opcode, status, data...]; status 0
 * means success. Opcode meanings below are derived from recorded SDK
 * sessions and are provisional where marked.
 */
enum tiepie_hs5_opcode {
	CMD_GET_INFO	= 0x00,	/* 11-byte FX2 information reply. */
	CMD_READ_MEM	= 0x01,	/* Data returned on EP 0x88. */
	CMD_READ_DATA	= 0x03,	/* Channel samples returned on EP 0x86. */
	CMD_ARM		= 0x05,	/* Provisional: 63-byte acquisition setup. */
	CMD_FPGA_LOAD	= 0x10,	/* Followed by the bitstream on EP 0x02. */
	CMD_FPGA_READ	= 0x11,	/* Read FPGA register(s). */
	CMD_FPGA_WRITE	= 0x12,	/* Write FPGA register(s). */
	CMD_I2C		= 0x20,	/* I2C transaction via the FX2. */
	CMD_CLOSE	= 0x30,
	CMD_INIT	= 0x31,
};

#define INFO_REPLY_LEN			11
#define MEM_HEADER_LEN			8
#define MEM_REGION_INFO			0x09
/*
 * One-byte events on EP 0x88 (provisional): after CMD_ARM the device sends
 * EVENT_ARMED, then EVENT_DATA_READY when the record can be read.
 */
#define EVENT_ARMED			0x06
#define EVENT_DATA_READY		0x04
#define FPGA_REG_MAGIC			0x08
#define FPGA_MAGIC_VALUE		0x47	/* Observed on one HS5-530XM. */

#define NUM_CHANNELS			2

struct dev_context {
	/* Monotonic time of the last FX2 firmware upload, 0 if none. */
	int64_t fw_updated;
	uint8_t fx2_info[INFO_REPLY_LEN];
	/* Device information/calibration block read at open (EP 0x88). */
	uint8_t *info;
	size_t info_len;
	uint8_t fpga_magic;
};

SR_PRIV int tiepie_hs5_fw_running(libusb_device *dev);
SR_PRIV int tiepie_hs5_command(const struct sr_dev_inst *sdi,
	const uint8_t *cmd, size_t cmd_len, uint8_t *reply, size_t reply_len);
SR_PRIV int tiepie_hs5_init(const struct sr_dev_inst *sdi);
SR_PRIV int tiepie_hs5_shutdown(const struct sr_dev_inst *sdi);
SR_PRIV int tiepie_hs5_wait_event(const struct sr_dev_inst *sdi,
	uint8_t expected, unsigned int timeout);

#endif
