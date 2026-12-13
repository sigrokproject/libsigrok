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

#include <config.h>
#include <string.h>
#include "protocol.h"

/* Nonzero if the descriptor is the TiePie firmware's, not the FX2 default. */
SR_PRIV int tiepie_hs5_fw_running(libusb_device *dev)
{
	struct libusb_config_descriptor *config;
	int running = 0;

	if (libusb_get_config_descriptor(dev, 0, &config) != 0)
		return 0;
	if (config->bNumInterfaces >= 1) {
		const struct libusb_interface *intf = &config->interface[0];

		running = intf->num_altsetting == 1 &&
			intf->altsetting[0].bNumEndpoints == FW_ENDPOINT_COUNT;
	}
	libusb_free_config_descriptor(config);

	return running;
}

static int bulk_write(const struct sr_dev_inst *sdi, uint8_t ep,
	const uint8_t *buf, size_t len, unsigned int timeout)
{
	struct sr_usb_dev_inst *usb = sdi->conn;
	int ret, transferred = 0;

	ret = libusb_bulk_transfer(usb->devhdl, ep, (unsigned char *)buf,
		len, &transferred, timeout);
	if (ret != 0) {
		sr_err("Write to EP 0x%02x failed: %s.", ep,
			libusb_error_name(ret));
		return SR_ERR_IO;
	}
	if ((size_t)transferred != len) {
		sr_err("Short write to EP 0x%02x: %d of %zu bytes.", ep,
			transferred, len);
		return SR_ERR_IO;
	}

	return SR_OK;
}

static int bulk_read(const struct sr_dev_inst *sdi, uint8_t ep,
	uint8_t *buf, size_t len, unsigned int timeout, size_t *actual)
{
	struct sr_usb_dev_inst *usb = sdi->conn;
	int ret, transferred = 0;

	ret = libusb_bulk_transfer(usb->devhdl, ep, buf, len, &transferred,
		timeout);
	if (ret != 0) {
		sr_err("Read from EP 0x%02x failed: %s.", ep,
			libusb_error_name(ret));
		return SR_ERR_IO;
	}
	*actual = transferred;

	return SR_OK;
}

static int read_reply(const struct sr_dev_inst *sdi, uint8_t opcode,
	uint8_t *reply, size_t reply_len, unsigned int timeout)
{
	uint8_t buf[64];
	size_t actual;
	int ret;

	if (reply_len < 2 || reply_len > sizeof(buf))
		return SR_ERR_ARG;
	if ((ret = bulk_read(sdi, EP_CMD_IN, buf, sizeof(buf), timeout,
			&actual)) != SR_OK)
		return ret;
	if (actual != reply_len || buf[0] != opcode) {
		sr_err("Unexpected reply to command 0x%02x: %zu bytes, "
			"opcode 0x%02x.", opcode, actual, actual ? buf[0] : 0);
		return SR_ERR_DATA;
	}
	if (buf[1] != 0) {
		sr_err("Command 0x%02x failed with status 0x%02x.", opcode,
			buf[1]);
		return SR_ERR;
	}
	if (reply)
		memcpy(reply, buf, reply_len);

	return SR_OK;
}

SR_PRIV int tiepie_hs5_command(const struct sr_dev_inst *sdi,
	const uint8_t *cmd, size_t cmd_len, uint8_t *reply, size_t reply_len)
{
	int ret;

	if ((ret = bulk_write(sdi, EP_CMD_OUT, cmd, cmd_len,
			CMD_TIMEOUT_MS)) != SR_OK)
		return ret;

	return read_reply(sdi, cmd[0], reply, reply_len, CMD_TIMEOUT_MS);
}

/*
 * Read a memory region. The command is acknowledged on EP 0x81 only after
 * the data has been delivered on EP 0x88.
 */
static int read_mem(const struct sr_dev_inst *sdi, uint8_t region,
	uint8_t *buf, uint16_t len)
{
	const uint8_t cmd[] = { CMD_READ_MEM, 0x00, region, len >> 8, len & 0xff };
	size_t actual;
	int ret;

	if ((ret = bulk_write(sdi, EP_CMD_OUT, cmd, sizeof(cmd),
			CMD_TIMEOUT_MS)) != SR_OK)
		return ret;
	if ((ret = bulk_read(sdi, EP_EVENT_IN, buf, len, CMD_TIMEOUT_MS,
			&actual)) != SR_OK)
		return ret;
	if (actual != len) {
		sr_err("Memory region 0x%02x: got %zu of %u bytes.", region,
			actual, len);
		return SR_ERR_DATA;
	}

	return read_reply(sdi, CMD_READ_MEM, NULL, 2, CMD_TIMEOUT_MS);
}

static int load_fpga(const struct sr_dev_inst *sdi)
{
	struct drv_context *drvc = sdi->driver->context;
	uint8_t cmd[5];
	uint8_t *image;
	size_t size;
	int ret;

	image = sr_resource_load(drvc->sr_ctx, SR_RESOURCE_FIRMWARE,
		TIEPIE_HS5_FPGA_FIRMWARE, &size, TIEPIE_HS5_FPGA_MAX_SIZE);
	if (!image)
		return SR_ERR;

	/* Opcode followed by the image length, 32-bit big-endian. */
	cmd[0] = CMD_FPGA_LOAD;
	WB32(&cmd[1], size);
	sr_dbg("Loading %zu-byte FPGA image.", size);
	ret = tiepie_hs5_command(sdi, cmd, sizeof(cmd), NULL, 2);
	if (ret == SR_OK)
		ret = bulk_write(sdi, EP_FPGA_OUT, image, size, FPGA_TIMEOUT_MS);
	if (ret == SR_OK)
		ret = read_reply(sdi, CMD_FPGA_LOAD, NULL, 2, FPGA_TIMEOUT_MS);
	g_free(image);
	if (ret != SR_OK)
		sr_err("FPGA configuration failed.");

	return ret;
}

static int read_info(const struct sr_dev_inst *sdi)
{
	struct dev_context *devc = sdi->priv;
	uint8_t header[MEM_HEADER_LEN];
	uint32_t len;
	int ret;

	if ((ret = read_mem(sdi, MEM_REGION_INFO, header, sizeof(header))) != SR_OK)
		return ret;
	len = RL32(&header[4]);
	if (len < MEM_HEADER_LEN || len > 0xffff) {
		sr_err("Implausible information block length %u.", len);
		return SR_ERR_DATA;
	}
	g_free(devc->info);
	devc->info = g_malloc(len);
	devc->info_len = len;
	if ((ret = read_mem(sdi, MEM_REGION_INFO, devc->info, len)) != SR_OK)
		return ret;
	if (memcmp(devc->info, header, sizeof(header)) != 0) {
		sr_err("Information block header changed between reads.");
		return SR_ERR_DATA;
	}
	sr_dbg("Read %u-byte information block.", len);

	return SR_OK;
}

SR_PRIV int tiepie_hs5_wait_event(const struct sr_dev_inst *sdi, uint8_t expected,
	unsigned int timeout)
{
	uint8_t buf[512];
	size_t actual;
	int ret;

	if ((ret = bulk_read(sdi, EP_EVENT_IN, buf, sizeof(buf), timeout,
			&actual)) != SR_OK)
		return ret;
	if (actual != 1 || buf[0] != expected) {
		sr_err("Expected event 0x%02x, got %zu bytes (0x%02x).",
			expected, actual, actual ? buf[0] : 0);
		return SR_ERR_DATA;
	}

	return SR_OK;
}

/*
 * Bring the instrument from "FX2 firmware running" to "FPGA configured and
 * identified". This is the open sequence observed from the vendor SDK.
 */
SR_PRIV int tiepie_hs5_init(const struct sr_dev_inst *sdi)
{
	struct dev_context *devc = sdi->priv;
	struct sr_usb_dev_inst *usb = sdi->conn;
	const uint8_t get_info = CMD_GET_INFO;
	const uint8_t init = CMD_INIT;
	const uint8_t read_magic[] = { CMD_FPGA_READ, 0x00, FPGA_REG_MAGIC, 1 };
	uint8_t reply[INFO_REPLY_LEN];
	int ret;

	/* Restart the RAM-resident 8051 firmware, as the vendor SDK does. */
	if (ezusb_reset(usb->devhdl, 1) < 0 || ezusb_reset(usb->devhdl, 0) < 0)
		return SR_ERR_IO;
	g_usleep(CPU_RESTART_DELAY_US);

	if ((ret = tiepie_hs5_command(sdi, &get_info, 1, devc->fx2_info,
			INFO_REPLY_LEN)) != SR_OK)
		return ret;
	if ((ret = load_fpga(sdi)) != SR_OK)
		return ret;
	if ((ret = read_info(sdi)) != SR_OK)
		return ret;
	if ((ret = tiepie_hs5_command(sdi, &init, 1, NULL, 2)) != SR_OK)
		return ret;
	if ((ret = tiepie_hs5_command(sdi, read_magic, sizeof(read_magic),
			reply, 3)) != SR_OK)
		return ret;
	devc->fpga_magic = reply[2];
	if (devc->fpga_magic != FPGA_MAGIC_VALUE)
		sr_warn("Unexpected FPGA magic value 0x%02x.", devc->fpga_magic);
	sr_info("HS5 initialized (FPGA magic 0x%02x).", devc->fpga_magic);

	return SR_OK;
}

SR_PRIV int tiepie_hs5_shutdown(const struct sr_dev_inst *sdi)
{
	const uint8_t close_cmd = CMD_CLOSE;

	return tiepie_hs5_command(sdi, &close_cmd, 1, NULL, 2);
}
