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
#define EP_AWG_OUT			0x04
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
	CMD_AWG_END	= 0x08,	/* End of a waveform upload. */
	CMD_AWG_DATA	= 0x09,	/* Waveform samples follow on EP 0x04. */
	CMD_FPGA_LOAD	= 0x10,	/* Followed by the bitstream on EP 0x02. */
	CMD_FPGA_READ	= 0x11,	/* Read FPGA register(s). */
	CMD_FPGA_WRITE	= 0x12,	/* Write FPGA register(s). */
	CMD_I2C		= 0x20,	/* I2C transaction via the FX2. */
	CMD_SPI		= 0x24,	/* Provisional: serial setup of ADC/front-end. */
	CMD_CLOSE	= 0x30,
	CMD_INIT	= 0x31,
	CMD_READ_DONE	= 0xf6,	/* Sent after each channel read. */
};

/* I2C devices behind the FX2 (roles are provisional). */
#define I2C_SI5338			0x70	/* Clock generator. */
#define I2C_IO				0x27	/* Probably an I/O expander. */
#define I2C_TEMP			0x4c	/* Temperature sensor. */
#define I2C_CH1_FE			0x21	/* CH1 front-end (range relays). */
#define I2C_CH2_FE			0x22
#define I2C_CH1_DAC			0x09	/* CH1 offset DAC. */
#define I2C_CH2_DAC			0x0a
#define I2C_AWG_DAC			0x1f	/* Generator amplitude/offset DACs. */
#define I2C_AWG_IO			0x20	/* Generator output switching. */
#define I2C_MODE_WRITE			0x00
#define I2C_MODE_READ			0x04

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

/*
 * Block acquisition. Each channel record is offset-binary 16-bit
 * little-endian in a ring buffer of W = N + 1024 words (rounded up to a
 * multiple of four) for a record of N samples. After the record, FPGA
 * register 0x02 holds a pointer that counts down from 2 W; bit 26 is set
 * once the ring has wrapped. The trigger sample is at word
 * (2 W - k - pointer) mod W, with k = 7 after a trigger event and 6 after
 * the automatic (timeout) trigger. Before the first wrap only the words
 * from RING_FIRST_WORD on hold samples of this record.
 */
#define ADC_BASE_CLOCK			100000000ULL	/* rate = clock / (div + 1) */
#define ADC_MIDPOINT			32768
#define ARM_CMD_LEN			63
#define ARM_POST_EXTRA			20	/* Arm field = post samples + 20. */
#define RING_EXTRA			1024
#define RING_FIRST_WORD			24
#define RING_PTR_MASK			0x03ffffffU
#define RING_WRAPPED			(1U << 26)
#define TRIGGER_TIMEOUT_US		100000	/* Auto trigger after 0.1 s. */
#define TRIGGER_TIMEOUT_INFINITE	0x80000000U
#define TRIGGER_HYSTERESIS		0.01	/* Fraction of the full scale. */
#define TRIGGER_BLOCK			19	/* CH1 trigger block in arm. */
#define TRIGGER_BLOCK_STRIDE		17
#define EVENT_TIMEOUT_MS		3000
#define EVENT_POLL_MS			10

#define MIN_RECORD_LENGTH		16
#define MAX_RECORD_LENGTH		(16 * 1000 * 1000)
#define DEFAULT_RECORD_LENGTH		10000

/*
 * Input ranges (full scale, volts). The front-end word on I2C 0x21/0x22
 * holds DC coupling (bit 7), an attenuator (0x00, 0x04, 0x08 for x1, x2,
 * x4) and a decade stage (0x10, 0x20, 0x40); it is written once with the
 * decade bits clear, then with them set.
 */
#define NUM_RANGES			9
#define FE_DC				0x80

/*
 * Volts = (raw - ADC_ZERO) * range / ADC_FULL_SCALE * gain. ADC_ZERO and
 * ADC_FULL_SCALE reproduce the vendor SDK on every range; the gain
 * correction of the 20 V to 80 V ranges, the offset DAC words and the ADC
 * trim words were recorded on one HS5-530XM and are per-unit calibration.
 */
#define ADC_ZERO			32769.5
#define ADC_FULL_SCALE			32640.0

/*
 * Arbitrary waveform generator: 14-bit samples, left-aligned offset-binary
 * 16-bit little-endian, played at 240 MS/s; the output frequency is
 * 240 MHz / (divider + 1) divided by the number of samples in one
 * period, with the divider in FPGA register 0x49. Quad DAC on
 * I2C 0x1f: channel 0 sets the offset, channel 1 the amplitude, channels
 * 2 and 3 are trims. I2C 0x20 register 2 selects the output range.
 */
#define AWG_CLOCK			240000000.0
#define AWG_MIN_BUFFER			1024
#define AWG_MAX_SAMPLES			(4 * 1024 * 1024)
#define AWG_MIN_FREQUENCY		0.01
#define AWG_MAX_FREQUENCY		30e6
#define AWG_NOISE_SAMPLES		(512 * 1024)
#define AWG_TIMEOUT_MS			5000
#define AWG_MAX_VPP			24.0
#define AWG_MAX_OFFSET			12.0

enum awg_waveform {
	AWG_SINE,
	AWG_SQUARE,
	AWG_TRIANGLE,
	AWG_RAMP_UP,
	AWG_RAMP_DOWN,
	AWG_DC,
	AWG_NOISE,
};

enum trigger_slope {
	SLOPE_RISING,
	SLOPE_FALLING,
	SLOPE_EITHER,
};

struct dev_context {
	/* Monotonic time of the last FX2 firmware upload, 0 if none. */
	int64_t fw_updated;
	uint8_t fx2_info[INFO_REPLY_LEN];
	/* Device information/calibration block read at open (EP 0x88). */
	uint8_t *info;
	size_t info_len;
	uint8_t fpga_magic;

	/* Acquisition settings. */
	uint64_t samplerate;
	uint64_t limit_samples;
	uint64_t limit_frames;
	double pretrigger;		/* Fraction of the record, 0..1. */
	int range[NUM_CHANNELS];	/* Index into the range table. */
	gboolean ac[NUM_CHANNELS];
	int trigger_source;		/* 0 = none, else channel number. */
	enum trigger_slope trigger_slope;
	double trigger_level;		/* Volts. */

	/* Acquisition state. */
	uint64_t num_frames;
	gboolean configured;
	gboolean frontend_dirty;
	gboolean acquiring;
	gboolean armed;
	gboolean rearm;			/* Settings changed while armed. */
	int64_t arm_deadline;		/* 0 = wait for the trigger forever. */
	uint32_t ring_words;
	/* Settings of the armed record, as read_record must use them. */
	uint32_t rec_samples;
	uint32_t rec_pre;
	int rec_trigger_source;
	double rec_scale[NUM_CHANNELS];
	uint8_t *record;
	size_t record_size;

	/* Generator settings and state. */
	gboolean awg_enabled;
	gboolean awg_running;
	enum awg_waveform awg_waveform;
	double awg_frequency;
	double awg_vpp;
	double awg_offset;
	double awg_duty;		/* Square and triangle symmetry, 0..1. */
};

extern const double tiepie_hs5_ranges[NUM_RANGES];

SR_PRIV int tiepie_hs5_fw_running(libusb_device *dev);
SR_PRIV int tiepie_hs5_command(const struct sr_dev_inst *sdi,
	const uint8_t *cmd, size_t cmd_len, uint8_t *reply, size_t reply_len);
SR_PRIV int tiepie_hs5_init(const struct sr_dev_inst *sdi);
SR_PRIV int tiepie_hs5_shutdown(const struct sr_dev_inst *sdi);
SR_PRIV int tiepie_hs5_setup(const struct sr_dev_inst *sdi);
SR_PRIV int tiepie_hs5_frontend(const struct sr_dev_inst *sdi);
SR_PRIV int tiepie_hs5_awg_stop(const struct sr_dev_inst *sdi);
SR_PRIV int tiepie_hs5_receive_data(int fd, int revents, void *cb_data);
SR_PRIV double tiepie_hs5_awg_frequency(const struct dev_context *devc);

#endif
