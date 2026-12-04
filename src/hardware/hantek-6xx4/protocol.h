/*
 * This file is part of the libsigrok project.
 *
 * Copyright (C) 2026 Andrew Shevchuk <dev.ashevchuk@gmail.com>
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

#ifndef LIBSIGROK_HARDWARE_HANTEK_6XX4_PROTOCOL_H
#define LIBSIGROK_HARDWARE_HANTEK_6XX4_PROTOCOL_H

#include <stdint.h>
#include <glib.h>
#include <libsigrok/libsigrok.h>
#include "libsigrok-internal.h"

#define LOG_PREFIX "hantek-6xx4"

#define H6XX4_CHANNELS		4
#define H6XX4_DEFAULT_DEPTH	4096
#define H6XX4_NUM_TIMEBASES	36	/* 2 ns/div .. 1000 s/div */
#define H6XX4_FIRST_ROLL_TIMEBASE 25	/* 500 ms/div; slower timebases stream (roll mode) */
#define H6XX4_ROLL_MAX_SAMPLES	4096	/* per channel and read, as the SDK reads */
#define H6XX4_ROLL_INTERVAL_US	100000	/* the SDK reads roll data every 100 ms */
#define H6XX4_NUM_VDIVS		12	/* 2 mV/div .. 10 V/div */
#define H6XX4_CAL_OFFSET_LEN	577
#define H6XX4_CAL_GAIN_LEN	289
#define H6XX4_MAX_CMD_LEN	26
#define H6XX4_MAX_CMDS		32
#define H6XX4_DEPTH_STEP	512	/* record lengths are whole USB packets */

enum h6xx4_coupling {
	H6XX4_DC,
	H6XX4_AC,
	H6XX4_GND,
};

/* Acquisition settings, in the units and index spaces of the vendor SDK. */
struct h6xx4_settings {
	uint8_t mask;			/* enabled channels, bit 0 = CH1 */
	uint8_t vdiv[H6XX4_CHANNELS];	/* index into the V/div table */
	uint8_t coupling[H6XX4_CHANNELS];
	uint8_t level[H6XX4_CHANNELS];	/* screen code (0..255) of 0 V */
	uint8_t timebase;		/* index into the timebase table */
	gboolean auto_sweep;
	uint8_t slope;			/* 0 rising, 1 falling */
	uint8_t trigger_source;		/* channel index */
	uint8_t trigger_level;		/* screen code */
	uint8_t trigger_position;	/* percent of the record before the trigger */
	uint32_t depth;			/* samples per channel */
	gboolean roll;
	gboolean peak_detect;
	gboolean bandwidth_limit[H6XX4_CHANNELS];
	uint32_t divider;		/* sample clock divider; 0 takes it from the timebase */
};

/* Read position of a roll-mode acquisition. */
struct h6xx4_roll_state {
	uint32_t last;		/* buffer address up to which data has been read */
	gboolean started;	/* the first read only latches the write position */
};

struct h6xx4_calibration {
	uint16_t offsets[H6XX4_CAL_OFFSET_LEN];
	uint16_t gains[H6XX4_CAL_GAIN_LEN];
};

/* One bulk command and the pause the vendor software keeps before it. */
struct h6xx4_cmd {
	uint8_t len;
	uint8_t data[H6XX4_MAX_CMD_LEN];
	uint8_t pause_ms;
};

struct dev_context {
	uint16_t fpga_version;
	unsigned int pcb_number;
	struct h6xx4_calibration cal;
	struct h6xx4_settings settings;	/* mask and trigger level filled at start */
	uint64_t probe_factor[H6XX4_CHANNELS];
	double trigger_volts;		/* at the probe tip of the trigger source */
	double horiz_triggerpos;	/* 0.0 .. 1.0 */
	uint64_t limit_frames;
	uint64_t num_frames;
	uint64_t limit_samples;
	uint64_t limit_msec;
	uint64_t num_samples;
	int64_t start_time;
	int64_t next_roll_read;
	struct h6xx4_roll_state roll;
	gboolean stop_requested;
	uint8_t *buf;			/* raw record of the running acquisition */
};

SR_PRIV extern const uint64_t h6xx4_vdivs[H6XX4_NUM_VDIVS][2];
SR_PRIV extern const uint64_t h6xx4_timebases[H6XX4_NUM_TIMEBASES][2];

#define H6XX4_SAMPLE_CLOCK	125000000.0

SR_PRIV int h6xx4_sampling_mode(uint8_t mask, unsigned int timebase);
SR_PRIV unsigned int h6xx4_effective_timebase(const struct h6xx4_settings *s);
SR_PRIV double h6xx4_capture_rate(const struct h6xx4_settings *s);
SR_PRIV uint32_t h6xx4_divider_for_rate(double rate);
SR_PRIV double h6xx4_sample_rate(unsigned int timebase, int mode);
SR_PRIV unsigned int h6xx4_pcb_number(const uint8_t *field, size_t len);
SR_PRIV void h6xx4_sanitize_offsets(uint16_t *cal);
SR_PRIV void h6xx4_sanitize_gains(uint16_t *cal);
SR_PRIV int h6xx4_build_configure(const struct h6xx4_settings *s,
		const struct h6xx4_calibration *cal, uint16_t fpga_version,
		unsigned int pcb_number, struct h6xx4_cmd *cmds);
SR_PRIV uint32_t h6xx4_start_address(const struct h6xx4_settings *s,
		int64_t pointer, uint16_t fpga_version);
SR_PRIV int64_t h6xx4_parse_pointer(const uint8_t *reply);
SR_PRIV int h6xx4_channels_read(uint8_t mask);
SR_PRIV uint32_t h6xx4_max_depth(uint8_t mask);
SR_PRIV gboolean h6xx4_roll_step(struct h6xx4_roll_state *state, int64_t pointer,
		uint8_t mask, uint32_t *address, uint32_t *count);
SR_PRIV uint8_t h6xx4_code_from_raw(uint8_t raw);
SR_PRIV float h6xx4_volts_per_code(unsigned int vdiv, float probe);

SR_PRIV int h6xx4_init(const struct sr_dev_inst *sdi);
SR_PRIV int h6xx4_configure(const struct sr_dev_inst *sdi);
SR_PRIV int h6xx4_rearm(const struct sr_dev_inst *sdi);
SR_PRIV int hantek_6xx4_receive_data(int fd, int revents, void *cb_data);

#endif
