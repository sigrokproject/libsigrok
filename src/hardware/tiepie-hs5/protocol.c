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
#include <math.h>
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

/* ---- Register, I2C and serial helpers ---------------------------------- */

static int fpga_write(const struct sr_dev_inst *sdi, uint8_t reg,
	const uint8_t *data, uint8_t len)
{
	uint8_t cmd[4 + 16];

	if (len > 16)
		return SR_ERR_ARG;
	cmd[0] = CMD_FPGA_WRITE;
	cmd[1] = 0x00;
	cmd[2] = reg;
	cmd[3] = len;
	memcpy(&cmd[4], data, len);

	return tiepie_hs5_command(sdi, cmd, 4 + len, NULL, 2);
}

static int fpga_write8(const struct sr_dev_inst *sdi, uint8_t reg, uint8_t val)
{
	return fpga_write(sdi, reg, &val, 1);
}

static int fpga_write32(const struct sr_dev_inst *sdi, uint8_t reg,
	uint32_t val)
{
	uint8_t buf[4];

	WL32(buf, val);

	return fpga_write(sdi, reg, buf, sizeof(buf));
}

static int fpga_read(const struct sr_dev_inst *sdi, uint8_t reg,
	uint8_t len, uint8_t *out)
{
	const uint8_t cmd[] = { CMD_FPGA_READ, 0x00, reg, len };
	uint8_t reply[2 + 16];
	int ret;

	if (len > 16)
		return SR_ERR_ARG;
	if ((ret = tiepie_hs5_command(sdi, cmd, sizeof(cmd), reply,
			2 + len)) != SR_OK)
		return ret;
	if (out)
		memcpy(out, &reply[2], len);

	return SR_OK;
}

static int i2c_write(const struct sr_dev_inst *sdi, uint8_t addr,
	const uint8_t *data, uint8_t len)
{
	uint8_t cmd[6 + 32];

	if (len > 32)
		return SR_ERR_ARG;
	cmd[0] = CMD_I2C;
	cmd[1] = 0x00;
	cmd[2] = addr;
	cmd[3] = I2C_MODE_WRITE;
	cmd[4] = 0x00;
	cmd[5] = len;
	memcpy(&cmd[6], data, len);

	return tiepie_hs5_command(sdi, cmd, 6 + len, NULL, 3);
}

#define I2C_WRITE(sdi, addr, ...) ({ \
	const uint8_t _d[] = { __VA_ARGS__ }; \
	i2c_write(sdi, addr, _d, sizeof(_d)); \
})

static int i2c_read(const struct sr_dev_inst *sdi, uint8_t addr,
	uint8_t len, uint8_t *out)
{
	const uint8_t cmd[] = { CMD_I2C, 0x00, addr, I2C_MODE_READ, 0x00, len };
	uint8_t reply[3 + 32];
	int ret;

	if (len > 32)
		return SR_ERR_ARG;
	if ((ret = tiepie_hs5_command(sdi, cmd, sizeof(cmd), reply,
			3 + len)) != SR_OK)
		return ret;
	if (out)
		memcpy(out, &reply[3], len);

	return SR_OK;
}

/* Write a register pointer, then read len bytes. */
static int i2c_read_reg(const struct sr_dev_inst *sdi, uint8_t addr,
	uint8_t reg, uint8_t len, uint8_t *out)
{
	int ret;

	if ((ret = i2c_write(sdi, addr, &reg, 1)) != SR_OK)
		return ret;

	return i2c_read(sdi, addr, len, out);
}

static int spi_write(const struct sr_dev_inst *sdi, const uint8_t *cmd,
	size_t len)
{
	return tiepie_hs5_command(sdi, cmd, len, NULL, 3);
}

#define CHECK(x) do { int _r = (x); if (_r != SR_OK) return _r; } while (0)

/* ---- Si5338 clock generator --------------------------------------------- */

static int si_write(const struct sr_dev_inst *sdi, uint8_t reg, uint8_t val)
{
	return I2C_WRITE(sdi, I2C_SI5338, reg, val);
}

static int si_read(const struct sr_dev_inst *sdi, uint8_t reg, uint8_t *val)
{
	return i2c_read_reg(sdi, I2C_SI5338, reg, 1, val);
}

enum si_op {
	SI_WRITE,		/* Plain write (page select). */
	SI_WRITE_VERIFY,	/* Write, read back, write again. */
	SI_READ_WRITE,		/* Read, then write (read-modify-write). */
};

struct si_reg {
	enum si_op op;
	uint8_t reg;
	uint8_t val;
};

/*
 * Register map written by the vendor SDK, in its order. Registers 0x33 and
 * 0x36 (MultiSynth0) differ between the two programming passes and are
 * patched by si5338_program().
 */
static const struct si_reg si5338_map[] = {
	{ SI_WRITE, 0xff, 0x00 },
	{ SI_WRITE_VERIFY, 0x1c, 0x15 },
	{ SI_WRITE_VERIFY, 0x1d, 0x90 },
	{ SI_WRITE_VERIFY, 0x1e, 0xa0 },
	{ SI_READ_WRITE, 0x30, 0x56 },
	{ SI_READ_WRITE, 0x31, 0x90 },
	{ SI_READ_WRITE, 0x32, 0xc6 },
	{ SI_WRITE_VERIFY, 0x61, 0x17 },
	{ SI_WRITE_VERIFY, 0x62, 0x3b },
	{ SI_WRITE_VERIFY, 0x63, 0x64 },
	{ SI_WRITE_VERIFY, 0x64, 0x51 },
	{ SI_WRITE_VERIFY, 0x65, 0x00 },
	{ SI_WRITE_VERIFY, 0x66, 0x00 },
	{ SI_WRITE_VERIFY, 0x67, 0xf1 },
	{ SI_WRITE_VERIFY, 0x68, 0x3f },
	{ SI_WRITE_VERIFY, 0x69, 0x00 },
	{ SI_WRITE_VERIFY, 0x6a, 0x80 },
	{ SI_WRITE, 0xff, 0x00 },
	{ SI_READ_WRITE, 0x33, 0x07 },
	{ SI_WRITE_VERIFY, 0x35, 0x00 },
	{ SI_WRITE_VERIFY, 0x36, 0x08 },
	{ SI_WRITE_VERIFY, 0x37, 0x00 },
	{ SI_WRITE_VERIFY, 0x38, 0x00 },
	{ SI_WRITE_VERIFY, 0x39, 0x00 },
	{ SI_WRITE_VERIFY, 0x3a, 0x00 },
	{ SI_WRITE_VERIFY, 0x3b, 0x01 },
	{ SI_WRITE_VERIFY, 0x3c, 0x00 },
	{ SI_WRITE_VERIFY, 0x3d, 0x00 },
	{ SI_WRITE_VERIFY, 0x3e, 0x00 },
	{ SI_WRITE, 0xff, 0x00 },
	{ SI_WRITE_VERIFY, 0x40, 0x2a },
	{ SI_WRITE_VERIFY, 0x41, 0x02 },
	{ SI_WRITE_VERIFY, 0x42, 0x08 },
	{ SI_WRITE_VERIFY, 0x43, 0x00 },
	{ SI_WRITE_VERIFY, 0x44, 0x00 },
	{ SI_WRITE_VERIFY, 0x45, 0x00 },
	{ SI_WRITE_VERIFY, 0x46, 0x03 },
	{ SI_WRITE_VERIFY, 0x47, 0x00 },
	{ SI_WRITE_VERIFY, 0x48, 0x00 },
	{ SI_WRITE_VERIFY, 0x49, 0x00 },
	{ SI_WRITE, 0xff, 0x00 },
	{ SI_WRITE_VERIFY, 0x4b, 0x00 },
	{ SI_WRITE_VERIFY, 0x4c, 0x08 },
	{ SI_WRITE_VERIFY, 0x4d, 0x00 },
	{ SI_WRITE_VERIFY, 0x4e, 0x00 },
	{ SI_WRITE_VERIFY, 0x4f, 0x00 },
	{ SI_WRITE_VERIFY, 0x50, 0x00 },
	{ SI_WRITE_VERIFY, 0x51, 0x01 },
	{ SI_WRITE_VERIFY, 0x52, 0x00 },
	{ SI_WRITE_VERIFY, 0x53, 0x00 },
	{ SI_WRITE_VERIFY, 0x54, 0x00 },
	{ SI_WRITE, 0xff, 0x00 },
	{ SI_WRITE_VERIFY, 0x56, 0x00 },
	{ SI_WRITE_VERIFY, 0x57, 0x62 },
	{ SI_WRITE_VERIFY, 0x58, 0x00 },
	{ SI_WRITE_VERIFY, 0x59, 0x00 },
	{ SI_WRITE_VERIFY, 0x5a, 0x00 },
	{ SI_WRITE_VERIFY, 0x5b, 0x00 },
	{ SI_WRITE_VERIFY, 0x5c, 0x01 },
	{ SI_WRITE_VERIFY, 0x5d, 0x00 },
	{ SI_WRITE_VERIFY, 0x5e, 0x00 },
	{ SI_WRITE_VERIFY, 0x5f, 0x00 },
	{ SI_WRITE, 0xff, 0x00 },
};

#define SI_REG_STATUS		0xda	/* 218: PLL_LOL, LOS_*, SYS_CAL. */
#define SI_STATUS_MASK		0x15
#define SI_LOCK_DELAY_US	(25 * 1000)

/*
 * Program the Si5338 following its standard procedure, as the SDK does:
 * disable outputs, pause LOL, write the map, soft reset, wait, check lock,
 * copy the FCAL values, enable outputs.
 */
static int si5338_program(const struct sr_dev_inst *sdi, gboolean first)
{
	uint8_t v, v2, status;
	unsigned int i, tries;

	if (first) {
		CHECK(si_read(sdi, 0x22, &v));
		CHECK(si_write(sdi, 0x22, v));
	}
	CHECK(si_write(sdi, 0xff, 0x00));
	CHECK(si_write(sdi, 0xe6, 0x10));	/* OEB_ALL */
	CHECK(si_write(sdi, 0xf1, 0xe5));	/* DIS_LOL */

	for (i = 0; i < G_N_ELEMENTS(si5338_map); i++) {
		const struct si_reg *r = &si5338_map[i];
		uint8_t val = r->val;

		/* First pass: MultiSynth0 for 500 MHz; second: 100 MHz. */
		if (r->reg == 0x33)
			val = first ? 0x17 : 0x07;
		else if (r->reg == 0x36)
			val = first ? 0x00 : 0x08;

		switch (r->op) {
		case SI_WRITE:
			CHECK(si_write(sdi, r->reg, val));
			break;
		case SI_WRITE_VERIFY:
			CHECK(si_write(sdi, r->reg, val));
			CHECK(si_read(sdi, r->reg, &v));
			if (v != val)
				sr_dbg("Si5338 reg 0x%02x reads 0x%02x, "
					"wrote 0x%02x.", r->reg, v, val);
			CHECK(si_write(sdi, r->reg, val));
			break;
		case SI_READ_WRITE:
			CHECK(si_read(sdi, r->reg, &v));
			CHECK(si_write(sdi, r->reg, val));
			break;
		}
	}

	CHECK(si_read(sdi, SI_REG_STATUS, &status));
	CHECK(si_read(sdi, 0x31, &v));
	CHECK(si_write(sdi, 0x31, v & 0x7f));	/* FCAL_OVRD_EN off */
	CHECK(si_write(sdi, 0xf6, 0x02));	/* Soft reset */
	CHECK(si_write(sdi, 0xf1, 0x65));	/* Re-enable LOL */
	for (tries = 0; tries < 10; tries++) {
		g_usleep(SI_LOCK_DELAY_US);
		CHECK(si_read(sdi, SI_REG_STATUS, &status));
		if (!(status & SI_STATUS_MASK))
			break;
	}
	if (status & SI_STATUS_MASK)
		sr_warn("Si5338 did not lock (status 0x%02x).", status);

	/* Copy FCAL values to the active registers. */
	CHECK(si_read(sdi, 0xeb, &v));
	CHECK(si_write(sdi, 0x2d, v));
	CHECK(si_read(sdi, 0xec, &v));
	CHECK(si_write(sdi, 0x2e, v));
	CHECK(si_read(sdi, 0x2f, &v));
	CHECK(si_read(sdi, 0xed, &v2));
	CHECK(si_write(sdi, 0x2f, (v & 0xfc) | (v2 & 0x03)));
	CHECK(si_read(sdi, 0x31, &v));
	CHECK(si_write(sdi, 0x31, v | 0x80));	/* FCAL_OVRD_EN on */
	CHECK(si_write(sdi, 0x34, 0x10));
	CHECK(si_write(sdi, 0xe6, 0x00));	/* Enable outputs */
	if (first) {
		CHECK(si_write(sdi, 0x3f, 0x10));
		CHECK(si_write(sdi, 0x3f, 0x00));
	}

	return SR_OK;
}

/* Generator clock alignment, written as one block from register 0x98. */
static int si5338_awg_sync(const struct sr_dev_inst *sdi)
{
	CHECK(I2C_WRITE(sdi, I2C_SI5338, 0x98, 0xfd, 0xff, 0xff, 0xbf, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80,
		0xf3, 0xff, 0x3f, 0x06, 0x00, 0x00, 0x00));
	CHECK(si_write(sdi, 0x3f, 0x10));
	CHECK(si_write(sdi, 0x3f, 0x00));
	CHECK(si_write(sdi, 0x3f, 0x60));

	return SR_OK;
}

/* ---- Front-end -------------------------------------------------------------- */

const double tiepie_hs5_ranges[NUM_RANGES] = {
	0.2, 0.4, 0.8, 2, 4, 8, 20, 40, 80,
};

/*
 * Per-unit calibration, recorded from the vendor SDK on one HS5-530XM: the
 * offset DAC word (I2C 0x09/0x0a), two ADC trim bytes in the serial word
 * and the gain correction of each range. Other units read a few
 * millivolts off zero and up to about 1 % off in gain with these values.
 */
static const uint16_t offset_dac[NUM_CHANNELS][NUM_RANGES] = {
	{ 0x0d32, 0x0bb7, 0x0af1, 0x0c1b, 0x0b29, 0x0aaa, 0x0c82, 0x0b62, 0x0ac6 },
	{ 0x0a7d, 0x09c7, 0x09db, 0x0a67, 0x09bc, 0x09d6, 0x0ab1, 0x09e2, 0x09e9 },
};
static const uint8_t adc_trim[NUM_CHANNELS][NUM_RANGES][2] = {
	{ { 0x7e, 0xbe }, { 0x7e, 0xbe }, { 0x3e, 0xde }, { 0x30, 0xd0 },
	  { 0x70, 0xb0 }, { 0x50, 0x90 }, { 0x80, 0x00 }, { 0x1e, 0xee },
	  { 0xc6, 0x46 } },
	{ { 0x10, 0x10 }, { 0x50, 0x50 }, { 0xd0, 0xd0 }, { 0xa6, 0xa6 },
	  { 0x16, 0x16 }, { 0x16, 0x16 }, { 0x40, 0x40 }, { 0xde, 0xde },
	  { 0x36, 0x36 } },
};
static const double range_gain[NUM_CHANNELS][NUM_RANGES] = {
	{ 1, 1, 1, 1, 1, 1, 1, 0.995383, 0.991247 },
	{ 1, 1, 1, 1, 1, 1, 1.002350, 0.995281, 0.990780 },
};

/* Volts per ADC count of a channel at its current range. */
static double volts_per_count(const struct dev_context *devc, int ch)
{
	int r = devc->range[ch];

	return tiepie_hs5_ranges[r] / ADC_FULL_SCALE * range_gain[ch][r];
}

static uint8_t frontend_word(const struct dev_context *devc, int ch)
{
	int r = devc->range[ch];

	return (devc->ac[ch] ? 0 : FE_DC) | (4 * (r % 3)) | (0x10 << (r / 3));
}

/* Input range and coupling of both channels. */
SR_PRIV int tiepie_hs5_frontend(const struct sr_dev_inst *sdi)
{
	static const uint8_t fe_addr[] = { I2C_CH1_FE, I2C_CH2_FE };
	static const uint8_t dac_addr[] = { I2C_CH1_DAC, I2C_CH2_DAC };
	struct dev_context *devc = sdi->priv;
	uint8_t spi[] = {
		CMD_SPI, 0x02, 0x0f, 0xaa, 0x00, 0xcc, 0x2c, 0x00, 0x00, 0xac,
		0x00, 0x00, 0x6c, 0x00, 0x00, 0xec, 0x00, 0x00,
	};
	uint8_t w;
	int ch, r;

	/* Cleared first: a change made meanwhile is applied next time. */
	devc->frontend_dirty = FALSE;

	for (ch = 0; ch < NUM_CHANNELS; ch++) {
		r = devc->range[ch];
		w = frontend_word(devc, ch);
		/* Decade bits off first, as the SDK does. */
		CHECK(I2C_WRITE(sdi, fe_addr[ch], 0x02, w & 0x8f));
		CHECK(I2C_WRITE(sdi, fe_addr[ch], 0x02, w));
		CHECK(I2C_WRITE(sdi, dac_addr[ch], offset_dac[ch][r] >> 8,
			offset_dac[ch][r] & 0xff));
		memcpy(&spi[7 + 6 * ch], adc_trim[ch][r], 2);
		sr_dbg("CH%d: %g V range, %s coupling.", ch + 1,
			tiepie_hs5_ranges[r], devc->ac[ch] ? "AC" : "DC");
	}
	CHECK(spi_write(sdi, spi, sizeof(spi)));

	return SR_OK;
}

/* ---- Generator ------------------------------------------------------------ */

/* Serial setup words recorded from the SDK. */
static const uint8_t spi_setup_a[] = {
	CMD_SPI, 0x02, 0x1e, 0x00, 0x00, 0x80, 0x8c, 0x00, 0x80, 0x5c, 0x08,
	0x08, 0xdc, 0x08, 0x08, 0x62, 0x00, 0x00, 0xca, 0x00, 0x80, 0xa4, 0x00,
	0x00, 0xcc, 0x00, 0x40, 0xf0, 0x40, 0x00, 0xf0, 0x00, 0x00,
};
static const uint8_t spi_setup_b[] = {
	CMD_SPI, 0x02, 0x1e, 0x00, 0x00, 0x80, 0x8c, 0x00, 0x10, 0x5c, 0x10,
	0x08, 0xdc, 0x20, 0x40, 0x62, 0x00, 0x00, 0xca, 0x00, 0x20, 0xa4, 0x00,
	0x00, 0xcc, 0x00, 0x40, 0xf0, 0x40, 0x00, 0xf0, 0x00, 0x00,
};

#define FPGA_REG_AWG_CTRL	0x47
#define FPGA_REG_STATE		0x12

/*
 * Generator output ranges (peak volts) with their I2C 0x20 selector and
 * the amplitude DAC slope (counts per peak volt), fitted on SDK sessions.
 */
#define AWG_NUM_RANGES		3
static const double awg_range_peak[AWG_NUM_RANGES] = { 0.12, 1.2, 12 };
static const uint8_t awg_range_sel[AWG_NUM_RANGES] = { 0x06, 0x05, 0x04 };
static const double awg_amp_slope[AWG_NUM_RANGES] = { 24520, 2906, 297 };
#define AWG_AMP_ZERO		44
#define AWG_OFFSET_ZERO		0x7fb
#define AWG_OFFSET_SLOPE	160	/* Counts per volt, decreasing. */
#define AWG_TRIM_ZERO		0x66f
#define AWG_TRIM_POS_SLOPE	375	/* Trim counts per volt of offset. */
#define AWG_TRIM_NEG_SLOPE	187
#define AWG_TRIM2		0x84a
#define AWG_DC_SAMPLES		1024

/* Poll the FPGA state register until it reads 'want' (10 ms steps). */
static int wait_state(const struct sr_dev_inst *sdi, uint8_t want,
	unsigned int tries)
{
	uint8_t v = 0;

	while (tries--) {
		CHECK(fpga_read(sdi, FPGA_REG_STATE, 1, &v));
		if (v == want)
			return SR_OK;
		g_usleep(10 * 1000);
	}
	sr_dbg("FPGA state 0x%02x, expected 0x%02x.", v, want);

	return SR_OK;
}

/*
 * Waveform buffer of n samples holding 'periods' periods, played at
 * AWG_CLOCK / (div + 1) with the divider in FPGA register 0x49. As the SDK
 * does, short periods are repeated to fill at least AWG_MIN_BUFFER samples
 * and long ones use the smallest divider that fits; noise is a random
 * sequence updated at twice the frequency.
 */
static void awg_timing(const struct dev_context *devc, uint32_t *n,
	uint32_t *periods, uint32_t *div)
{
	double total = AWG_CLOCK / devc->awg_frequency;

	*periods = 1;
	*div = 0;
	switch (devc->awg_waveform) {
	case AWG_DC:
		*n = AWG_DC_SAMPLES;
		break;
	case AWG_NOISE:
		*n = AWG_NOISE_SAMPLES;
		*div = (uint32_t)MAX(llround(total / 2) - 1, 0);
		break;
	default:
		if (total < AWG_MIN_BUFFER)
			*periods = (uint32_t)ceil(AWG_MIN_BUFFER / total);
		else if (total > AWG_MAX_SAMPLES)
			*div = (uint32_t)ceil(total / AWG_MAX_SAMPLES) - 1;
		*n = (uint32_t)CLAMP(llround(total * *periods / (*div + 1)),
			AWG_MIN_BUFFER, AWG_MAX_SAMPLES);
		break;
	}
}

/* Output frequency actually generated for the current settings. */
SR_PRIV double tiepie_hs5_awg_frequency(const struct dev_context *devc)
{
	uint32_t n, periods, div;

	awg_timing(devc, &n, &periods, &div);
	switch (devc->awg_waveform) {
	case AWG_DC:
		return 0;
	case AWG_NOISE:
		return AWG_CLOCK / (div + 1) / 2;
	default:
		return AWG_CLOCK / (div + 1) * periods / n;
	}
}

static uint8_t *awg_waveform(const struct dev_context *devc, uint32_t n,
	uint32_t periods)
{
	uint8_t *buf = g_malloc(2 * (size_t)n);
	double d = CLAMP(devc->awg_duty, 0.001, 0.999);
	double x, y;
	uint32_t i;
	long code;

	for (i = 0; i < n; i++) {
		x = fmod((double)i * periods / n, 1.0);	/* Phase, 0..1 */
		switch (devc->awg_waveform) {
		case AWG_SQUARE:
			y = x < d ? 1.0 : -1.0;
			break;
		case AWG_TRIANGLE:
			/* Starts at zero, rising for a fraction d of the period. */
			x = fmod(x + d / 2, 1.0);
			y = x < d ? 2 * x / d - 1 : 1 - 2 * (x - d) / (1 - d);
			break;
		case AWG_RAMP_UP:
			y = 2 * x - 1;
			break;
		case AWG_RAMP_DOWN:
			y = 1 - 2 * x;
			break;
		case AWG_DC:
			y = 0;
			break;
		case AWG_NOISE:
			y = g_random_double_range(-1.0, 1.0);
			break;
		case AWG_SINE:
		default:
			y = sin(2 * G_PI * x);
			break;
		}
		/* 14-bit offset-binary, left-aligned: as the SDK's sine. */
		code = lround(8191.5 * (1.0 + y));
		code = CLAMP(code, 0, 16383);
		WL16(&buf[2 * i], (uint16_t)(code << 2));
	}

	return buf;
}

static int awg_upload(const struct sr_dev_inst *sdi, uint32_t n,
	uint32_t periods)
{
	struct dev_context *devc = sdi->priv;
	const uint8_t data_cmd = CMD_AWG_DATA, end_cmd = CMD_AWG_END;
	uint8_t *wave;
	int ret;

	wave = awg_waveform(devc, n, periods);
	ret = tiepie_hs5_command(sdi, &data_cmd, 1, NULL, 2);
	if (ret == SR_OK)
		ret = bulk_write(sdi, EP_AWG_OUT, wave, 2 * (size_t)n,
			AWG_TIMEOUT_MS);
	g_free(wave);
	if (ret == SR_OK)
		ret = tiepie_hs5_command(sdi, &end_cmd, 1, NULL, 2);

	return ret;
}

static int awg_dac(const struct sr_dev_inst *sdi, uint8_t ch, double code)
{
	long c = CLAMP(lround(code), 0, 4095);

	return I2C_WRITE(sdi, I2C_AWG_DAC, ch, (c >> 4) & 0xff, (c << 4) & 0xf0);
}

/*
 * Generator start in the SDK's order. Amplitude and offset use DAC slopes
 * fitted on SDK sessions of one HS5-530XM.
 */
static int awg_setup(const struct sr_dev_inst *sdi)
{
	struct dev_context *devc = sdi->priv;
	uint32_t n, periods, div;
	double peak = devc->awg_waveform == AWG_DC ? 0 : devc->awg_vpp / 2;
	double off = devc->awg_offset;
	double amp_code, off_code, trim_code;
	int r, i;

	awg_timing(devc, &n, &periods, &div);
	for (r = 0; r < AWG_NUM_RANGES - 1 && peak > awg_range_peak[r]; r++)
		;
	amp_code = AWG_AMP_ZERO + awg_amp_slope[r] * peak;
	off_code = AWG_OFFSET_ZERO - AWG_OFFSET_SLOPE * off;
	trim_code = AWG_TRIM_ZERO -
		(off > 0 ? AWG_TRIM_POS_SLOPE : AWG_TRIM_NEG_SLOPE) * off;

	sr_info("Generator: %.6g Hz (%u samples, %u periods, divider %u), "
		"%.3f Vpp, %+.3f V offset, %g V range.",
		tiepie_hs5_awg_frequency(devc), n, periods, div + 1, 2 * peak,
		off, awg_range_peak[r]);
	g_usleep(20 * 1000);
	CHECK(fpga_write8(sdi, 0x76, 0x00));
	CHECK(awg_dac(sdi, 0, off_code));
	CHECK(I2C_WRITE(sdi, I2C_AWG_DAC, 0x02, 0x68, 0x10));
	CHECK(I2C_WRITE(sdi, I2C_AWG_DAC, 0x01, 0x63, 0xa0));
	CHECK(I2C_WRITE(sdi, I2C_AWG_DAC, 0x03, 0x9f, 0x20));
	CHECK(I2C_WRITE(sdi, I2C_AWG_IO, 0x02, awg_range_sel[r]));
	CHECK(fpga_write8(sdi, FPGA_REG_AWG_CTRL, 0x01));
	CHECK(fpga_write8(sdi, FPGA_REG_AWG_CTRL, 0x82));
	CHECK(awg_upload(sdi, n, periods));
	CHECK(fpga_write8(sdi, FPGA_REG_AWG_CTRL, 0x00));
	CHECK(fpga_write32(sdi, 0x4d, n));
	CHECK(fpga_write32(sdi, 0x51, n - 1));
	CHECK(awg_dac(sdi, 2, trim_code));
	CHECK(awg_dac(sdi, 1, amp_code));
	CHECK(awg_dac(sdi, 3, AWG_TRIM2));
	for (i = 0; i < 2; i++) {
		CHECK(si5338_awg_sync(sdi));
		CHECK(fpga_write8(sdi, FPGA_REG_AWG_CTRL, 0x00));
		g_usleep(25 * 1000);
		CHECK(fpga_write8(sdi, FPGA_REG_AWG_CTRL, 0x01));
		CHECK(fpga_write32(sdi, 0x49, div));
	}
	/* Output switching, with the SDK's settling times. */
	CHECK(I2C_WRITE(sdi, I2C_AWG_IO, 0x03, 0x06));
	CHECK(fpga_write8(sdi, 0x46, 0x01));
	g_usleep(150 * 1000);
	CHECK(I2C_WRITE(sdi, I2C_AWG_IO, 0x03, 0x04));
	g_usleep(50 * 1000);
	CHECK(I2C_WRITE(sdi, I2C_AWG_IO, 0x03, 0x00));
	g_usleep(50 * 1000);
	CHECK(I2C_WRITE(sdi, I2C_AWG_IO, 0x03, 0x80));
	g_usleep(10 * 1000);
	CHECK(fpga_write8(sdi, 0x58, 0x00));
	CHECK(fpga_write8(sdi, 0x5a, 0x00));
	CHECK(fpga_write8(sdi, 0x75, 0x00));
	CHECK(fpga_write8(sdi, FPGA_REG_AWG_CTRL, 0x80));
	devc->awg_running = TRUE;

	return SR_OK;
}

SR_PRIV int tiepie_hs5_awg_stop(const struct sr_dev_inst *sdi)
{
	struct dev_context *devc = sdi->priv;
	int i;

	if (!devc->awg_running)
		return SR_OK;
	CHECK(I2C_WRITE(sdi, I2C_AWG_IO, 0x03, 0x00));
	g_usleep(10 * 1000);
	CHECK(I2C_WRITE(sdi, I2C_AWG_IO, 0x03, 0x0f));
	CHECK(fpga_write8(sdi, 0x46, 0x00));
	g_usleep(25 * 1000);
	CHECK(fpga_write8(sdi, FPGA_REG_AWG_CTRL, 0x00));
	CHECK(wait_state(sdi, 0x02, 5));
	CHECK(fpga_write8(sdi, FPGA_REG_AWG_CTRL, 0x01));
	CHECK(fpga_write8(sdi, FPGA_REG_AWG_CTRL, 0x00));
	for (i = 0; i < 11; i++) {
		g_usleep(10 * 1000);
		CHECK(fpga_read(sdi, FPGA_REG_STATE, 1, NULL));
	}
	CHECK(fpga_write8(sdi, FPGA_REG_AWG_CTRL, 0x01));
	devc->awg_running = FALSE;
	sr_info("Generator stopped.");

	return SR_OK;
}

/*
 * Configure clocks, front-end and (if enabled) the generator, in the order
 * of the vendor SDK.
 */
SR_PRIV int tiepie_hs5_setup(const struct sr_dev_inst *sdi)
{
	struct dev_context *devc = sdi->priv;
	uint8_t buf[2];

	CHECK(fpga_read(sdi, 0x15, 1, NULL));
	CHECK(i2c_read_reg(sdi, I2C_IO, 0x06, 2, NULL));
	CHECK(i2c_read_reg(sdi, I2C_IO, 0x02, 2, NULL));
	CHECK(I2C_WRITE(sdi, I2C_IO, 0x04, 0x00, 0x00));

	CHECK(si5338_program(sdi, TRUE));
	CHECK(fpga_write8(sdi, 0x04, 0x00));
	CHECK(fpga_write8(sdi, 0x02, 0x00));
	CHECK(fpga_write8(sdi, FPGA_REG_AWG_CTRL, 0x00));
	CHECK(fpga_write8(sdi, 0x01, 0xff));
	CHECK(spi_write(sdi, spi_setup_a, sizeof(spi_setup_a)));
	CHECK(fpga_read(sdi, FPGA_REG_MAGIC, 1, NULL));
	CHECK(fpga_write8(sdi, 0x57, 0x00));
	CHECK(fpga_write8(sdi, 0x59, 0x00));

	devc->awg_running = FALSE;
	if (devc->awg_enabled)
		CHECK(awg_setup(sdi));

	CHECK(si5338_program(sdi, FALSE));
	CHECK(spi_write(sdi, spi_setup_b, sizeof(spi_setup_b)));
	CHECK(fpga_write8(sdi, 0x04, 0x01));
	CHECK(fpga_write8(sdi, 0x01, 0x02));
	if (devc->awg_running) {
		CHECK(fpga_write8(sdi, FPGA_REG_AWG_CTRL, 0x00));
		CHECK(wait_state(sdi, 0x02, 5));
		CHECK(si5338_awg_sync(sdi));
		g_usleep(25 * 1000);
		CHECK(fpga_write8(sdi, FPGA_REG_AWG_CTRL, 0x01));
		CHECK(fpga_write8(sdi, FPGA_REG_AWG_CTRL, 0x80));
	}

	CHECK(i2c_read_reg(sdi, I2C_TEMP, 0x00, 2, buf));
	sr_dbg("Board temperature %.1f C.", (int16_t)RB16(buf) / 256.0);

	return tiepie_hs5_frontend(sdi);
}

/* ---- Block acquisition --------------------------------------------------- */

/* One event byte from EP 0x88, or 0 if none arrived within the timeout. */
static int poll_event(const struct sr_dev_inst *sdi, unsigned int timeout,
	uint8_t *event)
{
	struct sr_usb_dev_inst *usb = sdi->conn;
	uint8_t buf[512];
	int ret, n = 0;

	*event = 0;
	ret = libusb_bulk_transfer(usb->devhdl, EP_EVENT_IN, buf, sizeof(buf),
		&n, timeout);
	if (ret == LIBUSB_ERROR_TIMEOUT)
		return SR_OK;
	if (ret != 0) {
		sr_err("Read from EP 0x%02x failed: %s.", EP_EVENT_IN,
			libusb_error_name(ret));
		return SR_ERR_IO;
	}
	if (n > 0)
		*event = buf[0];
	sr_spew("Event 0x%02x (%d bytes).", *event, n);

	return SR_OK;
}

static int read_channel(const struct sr_dev_inst *sdi, uint8_t ch,
	uint8_t *buf, size_t len)
{
	uint8_t cmd[11];
	const uint8_t done = CMD_READ_DONE;
	size_t actual;

	cmd[0] = CMD_READ_DATA;
	cmd[1] = ch;
	WL32(&cmd[2], 0);
	WL32(&cmd[6], len / 2);
	cmd[10] = 0x02;
	CHECK(tiepie_hs5_command(sdi, cmd, sizeof(cmd), NULL, 2));
	CHECK(bulk_read(sdi, EP_DATA_IN, buf, len,
		CMD_TIMEOUT_MS + len / 10000, &actual));
	if (actual != len) {
		sr_err("CH%u: got %zu of %zu bytes.", ch, actual, len);
		return SR_ERR_DATA;
	}

	return tiepie_hs5_command(sdi, &done, 1, NULL, 2);
}

static uint32_t pretrigger_samples(const struct dev_context *devc)
{
	return (uint32_t)llround(devc->limit_samples * devc->pretrigger);
}

/* Trigger block of one channel in the arm command. */
static void trigger_block(uint8_t *b, const struct dev_context *devc, int ch)
{
	double level, hyst = TRIGGER_HYSTERESIS * 65536;
	uint16_t lo, hi, lvl;

	if (devc->trigger_source != ch + 1) {
		b[0] = b[1] = b[2] = 0x00;
		memset(&b[3], 0xff, 8);
		return;
	}
	/* Thresholds are raw ADC codes. */
	level = ADC_ZERO + devc->trigger_level / volts_per_count(devc, ch);
	lvl = CLAMP(lround(level), 0, 65535);
	lo = CLAMP(lround(level - hyst), 0, 65535);
	hi = CLAMP(lround(level + hyst), 0, 65535);
	b[0] = 0x0d;
	b[1] = 0x21;
	switch (devc->trigger_slope) {
	case SLOPE_FALLING:
		b[2] = 0x0f;
		lo = hi;
		break;
	case SLOPE_EITHER:
		b[2] = 0x3c;
		break;
	case SLOPE_RISING:
	default:
		b[2] = 0xf0;
		hi = lo;
		break;
	}
	WL16(&b[3], lo);
	WL16(&b[5], hi);
	WL16(&b[7], lvl);
	WL16(&b[9], lvl);
}

static int arm(const struct sr_dev_inst *sdi)
{
	struct dev_context *devc = sdi->priv;
	/* Recorded configuration; fields filled in below. */
	uint8_t cmd[ARM_CMD_LEN] = {
		CMD_ARM, 0x02, 0x63, 0x00, 0x00, 0x00, 0x18, 0x00, 0x00, 0x00,
		0x24, 0x27, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff,
		0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 0xff, 0x00, 0x00, 0x00, 0x10, 0x32,
		0x54, 0x76, 0x0f,
	};
	const uint8_t chmap[] = { 0x11, 0x22, 0x44, 0x88, 0, 0, 0, 0 };
	const uint8_t r86[] = { 0x00, 0x00, 0x44, 0x44 };
	const uint8_t r5b[] = { 0x01, 0x00 };
	uint32_t n = devc->limit_samples, pre = pretrigger_samples(devc);
	uint32_t words = (n + RING_EXTRA + 3) & ~3U;
	uint64_t timeout = devc->samplerate * TRIGGER_TIMEOUT_US / 1000000;
	uint8_t event;
	int ch, i;

	/* Drop events left over from an aborted acquisition. */
	for (i = 0; i < 8; i++) {
		CHECK(poll_event(sdi, 1, &event));
		if (!event)
			break;
	}

	devc->ring_words = words;
	devc->rec_samples = n;
	devc->rec_pre = pre;
	devc->rec_trigger_source = devc->trigger_source;
	for (ch = 0; ch < NUM_CHANNELS; ch++)
		devc->rec_scale[ch] = volts_per_count(devc, ch);
	WL32(&cmd[2], (uint32_t)(ADC_BASE_CLOCK / devc->samplerate - 1));
	WL32(&cmd[10], n - pre + ARM_POST_EXTRA);
	for (ch = 0; ch < NUM_CHANNELS; ch++)
		trigger_block(&cmd[TRIGGER_BLOCK + ch * TRIGGER_BLOCK_STRIDE],
			devc, ch);
	timeout = devc->trigger_source ? TRIGGER_TIMEOUT_INFINITE :
		MAX(timeout, 1);

	CHECK(fpga_write8(sdi, 0x44, 0x00));
	CHECK(fpga_write8(sdi, 0x45, 0x00));
	CHECK(fpga_write8(sdi, 0x7d, 0x00));
	CHECK(fpga_write8(sdi, 0x7f, 0x00));
	CHECK(fpga_write8(sdi, 0x84, 0x01));
	CHECK(fpga_write8(sdi, 0x85, 0x01));
	CHECK(fpga_write(sdi, 0x86, r86, sizeof(r86)));
	CHECK(fpga_write8(sdi, 0x8a, 0x03));
	CHECK(fpga_write(sdi, 0x8b, chmap, sizeof(chmap)));
	CHECK(fpga_write32(sdi, 0x69, 0));
	CHECK(fpga_write8(sdi, 0x6d, 0x00));
	CHECK(fpga_write32(sdi, 0x61, (uint32_t)timeout));
	CHECK(fpga_write(sdi, 0x5b, r5b, sizeof(r5b)));
	CHECK(fpga_write32(sdi, 0x5d, words / 2));
	CHECK(fpga_write32(sdi, 0x93, words * 2));
	CHECK(fpga_write8(sdi, 0x6f, 0x00));
	CHECK(fpga_write8(sdi, 0x70, 0x00));
	CHECK(fpga_write8(sdi, 0x78, 0x06));

	return tiepie_hs5_command(sdi, cmd, sizeof(cmd), NULL, 2);
}

#define SEND_CHUNK	65536

/* Send 'count' samples from ring word 'first' on, wrapping at the end. */
static void send_samples(const struct sr_dev_inst *sdi, struct sr_channel *ch,
	const uint8_t *ring, uint32_t first, uint32_t count)
{
	struct dev_context *devc = sdi->priv;
	struct sr_datafeed_packet packet;
	struct sr_datafeed_analog analog;
	struct sr_analog_encoding encoding;
	struct sr_analog_meaning meaning;
	struct sr_analog_spec spec;
	double scale = devc->rec_scale[ch->index];
	int digits = (int)ceil(-log10(scale));
	uint32_t i, n, word = first;
	float *volts;

	if (!count)
		return;
	volts = g_malloc(MIN(count, SEND_CHUNK) * sizeof(float));
	while (count) {
		n = MIN(count, SEND_CHUNK);
		for (i = 0; i < n; i++) {
			volts[i] = scale * (RL16(&ring[2 * word]) - ADC_ZERO);
			if (++word == devc->ring_words)
				word = 0;
		}
		sr_analog_init(&analog, &encoding, &meaning, &spec, digits);
		analog.meaning->mq = SR_MQ_VOLTAGE;
		analog.meaning->unit = SR_UNIT_VOLT;
		analog.meaning->mqflags = 0;
		analog.meaning->channels = g_slist_append(NULL, ch);
		analog.num_samples = n;
		analog.data = volts;
		packet.type = SR_DF_ANALOG;
		packet.payload = &analog;
		sr_session_send(sdi, &packet);
		g_slist_free(analog.meaning->channels);
		count -= n;
	}
	g_free(volts);
}

/* Read the finished record and send it as one frame. */
static int read_record(const struct sr_dev_inst *sdi)
{
	struct dev_context *devc = sdi->priv;
	const uint32_t words = devc->ring_words;
	const size_t len = (size_t)words * 2;
	uint32_t n = devc->rec_samples, pre = devc->rec_pre;
	uint32_t status, ptr, trig, avail, valid_pre, first;
	uint8_t buf[4], source;
	gboolean event, first_lap;
	struct sr_datafeed_packet packet;
	struct sr_channel *ch;
	GSList *l;
	int i;

	CHECK(fpga_read(sdi, 0x02, 4, buf));
	status = RL32(buf);
	CHECK(fpga_read(sdi, 0x16, 2, NULL));
	CHECK(fpga_read(sdi, 0x01, 1, &source));
	CHECK(fpga_read(sdi, 0x09, 1, NULL));
	CHECK(fpga_read(sdi, 0x10, 1, NULL));
	CHECK(fpga_read(sdi, 0x14, 1, NULL));

	ptr = status & RING_PTR_MASK;
	event = source != 0;	/* 0x01: CH1, 0x10: CH2 */
	trig = (uint32_t)((((int64_t)2 * words - (event ? 7 : 6) - ptr) %
		words + words) % words);
	/* Before the first wrap, only words from RING_FIRST_WORD on hold data. */
	first_lap = !(status & RING_WRAPPED) && ptr >= words;
	if (!first_lap)
		avail = pre;
	else
		avail = trig > RING_FIRST_WORD ? trig - RING_FIRST_WORD : 0;
	valid_pre = MIN(pre, avail);
	first = (trig + words - valid_pre) % words;
	sr_dbg("Record: status 0x%08x, source 0x%02x, %s trigger at word %u, "
		"%u of %u pre-trigger samples.", status, source,
		event ? "event" : "auto", trig, valid_pre, pre);

	if (devc->record_size != 2 * len) {
		g_free(devc->record);
		devc->record = g_malloc(2 * len);
		devc->record_size = 2 * len;
	}
	/* Read both channels, as the SDK does; send the enabled ones. */
	for (i = 0; i < NUM_CHANNELS; i++)
		CHECK(read_channel(sdi, i + 1, devc->record + i * len, len));

	std_session_send_df_frame_begin(sdi);
	for (l = sdi->channels; l; l = l->next) {
		ch = l->data;
		if (ch->enabled && ch->index < NUM_CHANNELS)
			send_samples(sdi, ch, devc->record + ch->index * len,
				first, valid_pre);
	}
	if (devc->rec_trigger_source && event) {
		packet.type = SR_DF_TRIGGER;
		packet.payload = NULL;
		sr_session_send(sdi, &packet);
	}
	for (l = sdi->channels; l; l = l->next) {
		ch = l->data;
		if (ch->enabled && ch->index < NUM_CHANNELS)
			send_samples(sdi, ch, devc->record + ch->index * len,
				trig, n - pre);
	}
	std_session_send_df_frame_end(sdi);

	return SR_OK;
}

SR_PRIV int tiepie_hs5_receive_data(int fd, int revents, void *cb_data)
{
	struct sr_dev_inst *sdi = cb_data;
	struct dev_context *devc;
	uint64_t fill_ms;
	uint8_t event;

	(void)fd;
	(void)revents;

	if (!sdi || !(devc = sdi->priv) || !devc->acquiring)
		return TRUE;

	/* Settings changed while waiting: drop this record and arm again. */
	if (devc->armed && devc->rearm) {
		sr_dbg("Settings changed, arming again.");
		devc->armed = FALSE;
	}

	if (!devc->armed) {
		/*
		 * Apply what changed since the last record here, in the
		 * session thread, so that a front end that keeps the
		 * acquisition running (SmuView) can change everything.
		 */
		devc->rearm = FALSE;
		if (!devc->configured) {
			/* Set first: a change made meanwhile clears it again. */
			devc->configured = TRUE;
			if (tiepie_hs5_awg_stop(sdi) != SR_OK ||
					tiepie_hs5_setup(sdi) != SR_OK) {
				devc->configured = FALSE;
				goto fail;
			}
		} else if (devc->frontend_dirty) {
			if (tiepie_hs5_frontend(sdi) != SR_OK)
				goto fail;
		}
		if (arm(sdi) != SR_OK)
			goto fail;
		devc->armed = TRUE;
		fill_ms = (uint64_t)devc->ring_words * 1000 / devc->samplerate;
		devc->arm_deadline = devc->trigger_source ? 0 :
			g_get_monotonic_time() + 1000 * (EVENT_TIMEOUT_MS +
			TRIGGER_TIMEOUT_US / 1000 + fill_ms);
		return TRUE;
	}

	if (poll_event(sdi, EVENT_POLL_MS, &event) != SR_OK)
		goto fail;
	if (event != EVENT_DATA_READY) {
		if (devc->arm_deadline &&
				g_get_monotonic_time() > devc->arm_deadline) {
			sr_err("Timeout waiting for the record.");
			goto fail;
		}
		return TRUE;
	}

	devc->armed = FALSE;
	if (read_record(sdi) != SR_OK)
		goto fail;
	devc->num_frames++;
	if (devc->limit_frames && devc->num_frames >= devc->limit_frames)
		sr_dev_acquisition_stop(sdi);

	return TRUE;

fail:
	sr_err("Acquisition failed.");
	devc->armed = FALSE;
	sr_dev_acquisition_stop(sdi);

	return TRUE;
}
