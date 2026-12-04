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

/*
 * The command encoding follows Hantek's Android SDK (ht6000api) byte for
 * byte. Several steps there use Java float and short arithmetic; they are
 * kept as float and int16_t here, because the device receives the rounded
 * results.
 */

#include <config.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "protocol.h"

#define TIMEBASE_500NS		7
#define FPGA_NEW_PROTOCOL	0xB002
#define CAL_OFFSET_VALID	0xFBCF
#define CAL_GAIN_VALID		0xFACF
#define CAL_GAIN_UNITY		1024
#define CAL_GAIN_MAX_DEVIATION	180
#define ADC_CENTER		128
#define ADC_RAW_LOW		28
#define ADC_RAW_SPAN		200
#define CODES_PER_DIV		31.0f	/* the SDK divides by 31, not 32 */
#define ADDRESS_WRAP		65536
#define CAL_OFFSET_CH_STRIDE	144	/* offset words per channel */
#define CAL_OFFSET_ROW_LEN	12	/* offset words per V/div row */
#define CAL_GAIN_CH_STRIDE	72	/* gain words per channel */
#define CAL_GAIN_ROW_LEN	6	/* gain words per V/div class */
#define PAUSE_ADC_SETUP_MS	3
#define PAUSE_FRONTEND_MS	4
#define PAUSE_FRONTEND_SETTLE_MS 50
#define ADC_SETUP_CMDS		5

/* HMCAD1511 ADC registers and field values, named as in its datasheet. */
#define HMCAD_REG_POWER		0x0f
#define HMCAD_REG_CGAIN4	0x2a
#define HMCAD_REG_CGAIN2_1	0x2b
#define HMCAD_REG_CHANNEL_NUM	0x31
#define HMCAD_REG_INP_SEL_ADC12	0x3a
#define HMCAD_REG_INP_SEL_ADC34	0x3b
#define HMCAD_POWER_ON		0x0000
#define HMCAD_INP_SEL_IP1	0x02
#define HMCAD_CLK_DIVIDE_1	0
#define HMCAD_CLK_DIVIDE_2	1
#define HMCAD_CLK_DIVIDE_4	2

SR_PRIV const uint64_t h6xx4_vdivs[H6XX4_NUM_VDIVS][2] = {
	{ 2, 1000 }, { 5, 1000 }, { 10, 1000 }, { 20, 1000 },
	{ 50, 1000 }, { 100, 1000 }, { 200, 1000 }, { 500, 1000 },
	{ 1, 1 }, { 2, 1 }, { 5, 1 }, { 10, 1 },
};

SR_PRIV const uint64_t h6xx4_timebases[H6XX4_NUM_TIMEBASES][2] = {
	{ 2, 1000000000 }, { 5, 1000000000 }, { 10, 1000000000 },
	{ 20, 1000000000 }, { 50, 1000000000 }, { 100, 1000000000 },
	{ 200, 1000000000 }, { 500, 1000000000 }, { 1, 1000000 },
	{ 2, 1000000 }, { 5, 1000000 }, { 10, 1000000 }, { 20, 1000000 },
	{ 50, 1000000 }, { 100, 1000000 }, { 200, 1000000 }, { 500, 1000000 },
	{ 1, 1000 }, { 2, 1000 }, { 5, 1000 }, { 10, 1000 }, { 20, 1000 },
	{ 50, 1000 }, { 100, 1000 }, { 200, 1000 }, { 500, 1000 },
	{ 1, 1 }, { 2, 1 }, { 5, 1 }, { 10, 1 }, { 20, 1 }, { 50, 1 },
	{ 100, 1 }, { 200, 1 }, { 500, 1 }, { 1000, 1 },
};

static const float vdiv_volts[H6XX4_NUM_VDIVS] = {
	0.002f, 0.005f, 0.01f, 0.02f, 0.05f, 0.1f,
	0.2f, 0.5f, 1.0f, 2.0f, 5.0f, 10.0f,
};

static const uint8_t gain_codes[H6XX4_NUM_VDIVS] = {
	13, 10, 7, 5, 2, 0, 5, 2, 0, 5, 2, 0,
};

static const uint32_t dividers[] = {
	2, 5, 10, 25, 50, 100, 250, 500, 1000, 2500, 5000, 10000, 25000,
	50000, 100000, 250000, 500000, 1000000, 2500000, 5000000,
	10000000, 25000000, 50000000, 100000000, 250000000, 500000000,
	500000000,
};

static int16_t wrap_int16(int64_t v)
{
	return (int16_t)(uint16_t)(v & 0xffff);
}

static void put_le(uint8_t *p, uint64_t v, int len)
{
	int i;

	for (i = 0; i < len; i++)
		p[i] = (v >> (8 * i)) & 0xff;
}

static int popcount4(uint8_t mask)
{
	int i, n;

	n = 0;
	for (i = 0; i < H6XX4_CHANNELS; i++)
		if (mask & (1 << i))
			n++;

	return n;
}

static int first_channel(uint8_t mask)
{
	int i;

	for (i = 0; i < H6XX4_CHANNELS; i++)
		if (mask & (1 << i))
			return i;

	return -1;
}

static int last_channel(uint8_t mask)
{
	int i;

	for (i = H6XX4_CHANNELS - 1; i >= 0; i--)
		if (mask & (1 << i))
			return i;

	return -1;
}

SR_PRIV int h6xx4_sampling_mode(uint8_t mask, unsigned int timebase)
{
	int count;

	count = popcount4(mask);
	if (count >= 3)
		return 4;
	if (count == 2)
		return timebase <= TIMEBASE_500NS ? 2 : 4;
	if (count == 1) {
		if (timebase < TIMEBASE_500NS)
			return 1;
		return timebase == TIMEBASE_500NS ? 2 : 4;
	}

	return 0;
}

SR_PRIV double h6xx4_sample_rate(unsigned int timebase, int mode)
{
	unsigned int step;
	double mantissa;

	if (timebase <= TIMEBASE_500NS) {
		if (timebase == TIMEBASE_500NS)
			return mode == 4 ? 2.5e8 : 5.0e8;
		if (mode == 4)
			return 2.5e8;
		return mode == 2 ? 5.0e8 : 1.0e9;
	}
	step = timebase + 1;
	mantissa = (step % 3 == 0) ? 1 : (step % 3 == 1) ? 2 : 5;

	return 2.5e11 / (mantissa * pow(10.0, step / 3));
}

SR_PRIV unsigned int h6xx4_pcb_number(const uint8_t *field, size_t len)
{
	unsigned int number, power;
	int i, digit;

	number = 0;
	power = 1;
	for (i = (int)len - 1; i >= 0; i--) {
		digit = field[i] - '0';
		if (digit >= 0 && digit <= 9) {
			number += digit * power;
			power *= 10;
		}
	}

	return number;
}

SR_PRIV void h6xx4_sanitize_offsets(uint16_t *cal)
{
	static const uint16_t defaults[] = {
		16602, (uint16_t)-5425, 17528, (uint16_t)-6335, 17710, (uint16_t)-6636,
	};
	int i, row, col;

	if (cal[H6XX4_CAL_OFFSET_LEN - 1] == CAL_OFFSET_VALID)
		return;
	for (i = 0; i < H6XX4_CAL_OFFSET_LEN - 1; i++) {
		row = (i % CAL_OFFSET_CH_STRIDE) / CAL_OFFSET_ROW_LEN;
		col = (i % CAL_OFFSET_CH_STRIDE) % CAL_OFFSET_ROW_LEN;
		if (row == 5 || row == 8 || row == 11)
			cal[i] = col < (int)G_N_ELEMENTS(defaults) ? defaults[col] : 0;
	}
}

SR_PRIV void h6xx4_sanitize_gains(uint16_t *cal)
{
	int i;

	for (i = 0; i < H6XX4_CAL_GAIN_LEN - 1; i++) {
		if (cal[H6XX4_CAL_GAIN_LEN - 1] != CAL_GAIN_VALID
				|| abs(wrap_int16(cal[i]) - CAL_GAIN_UNITY) > CAL_GAIN_MAX_DEVIATION)
			cal[i] = CAL_GAIN_UNITY;
	}
}

static struct h6xx4_cmd *add_cmd(struct h6xx4_cmd *cmds, int *n, int pause_ms)
{
	struct h6xx4_cmd *c;

	c = &cmds[(*n)++];
	memset(c, 0, sizeof(*c));
	c->pause_ms = pause_ms;

	return c;
}

static void cmd_bytes(struct h6xx4_cmd *c, const uint8_t *bytes, int len)
{
	memcpy(c->data, bytes, len);
	c->len = len;
}

static int adc_trim(double factor)
{
	double v;

	v = (1.0 - factor) / 0.003 + 32.0 + 0.5;
	if (v < 0.0)
		v = 0.0;
	if (v > 63.0)
		v = 63.0;

	return (int)v;
}

#define DIVIDED_TIMEBASE	9	/* 2 us/div: the fastest timebase that only divides the clock */
#define TICKS_PER_CLOCK		8	/* the window command counts 1 ns ticks */

/* The FPGA divides by 2.5 for register value 1 (D = 2), else by D. */
static double effective_divider(uint32_t divider)
{
	return divider == 2 ? 2.5 : divider;
}

SR_PRIV unsigned int h6xx4_effective_timebase(const struct h6xx4_settings *s)
{
	return s->divider ? DIVIDED_TIMEBASE : s->timebase;
}

SR_PRIV uint32_t h6xx4_divider_for_rate(double rate)
{
	uint32_t approx, d, best;
	double err, best_err;

	approx = (uint32_t)CLAMP(lround(H6XX4_SAMPLE_CLOCK / rate), 1, G_MAXUINT32 - 1);
	best = 1;
	best_err = fabs(H6XX4_SAMPLE_CLOCK - rate);
	for (d = MAX(approx, 2) - 1; d <= approx + 1; d++) {
		err = fabs(H6XX4_SAMPLE_CLOCK / effective_divider(d) - rate);
		if (err < best_err) {
			best = d;
			best_err = err;
		}
	}
	/* D = 2 and 3 are not neighbours of a large approximation; check them too. */
	for (d = 2; d <= 3; d++) {
		err = fabs(H6XX4_SAMPLE_CLOCK / effective_divider(d) - rate);
		if (err < best_err) {
			best = d;
			best_err = err;
		}
	}

	return best;
}

SR_PRIV double h6xx4_capture_rate(const struct h6xx4_settings *s)
{
	if (s->divider)
		return H6XX4_SAMPLE_CLOCK / effective_divider(s->divider);

	return h6xx4_sample_rate(s->timebase, h6xx4_sampling_mode(s->mask, s->timebase));
}

static double timebase_scale(unsigned int timebase, int mode)
{
	static const double steps[] = { 2.0, 4.0, 8.0 };
	unsigned int step;

	if (timebase <= TIMEBASE_500NS)
		return mode;
	if (timebase == 8)
		return 4.0;
	if (timebase == 9)
		return 8.0;
	if (timebase >= 10 && timebase <= 35) {
		step = timebase - 10;
		return steps[step % 3] * pow(10.0, step / 3 + 1);
	}

	return 1.0;
}

static int fpga_delay(uint16_t fpga_version)
{
	return (fpga_version == 0xA00A || fpga_version == 0xA00B) ? 246 : 230;
}

static void cmd_window(struct h6xx4_cmd *c, const struct h6xx4_settings *s,
		uint16_t fpga_version, int mode)
{
	double scale;
	float pre_f;
	int64_t depth, pre, post, start, length;

	scale = s->divider ? TICKS_PER_CLOCK * effective_divider(s->divider)
		: timebase_scale(s->timebase, mode);
	depth = MIN(s->depth, 65536);
	pre_f = (float)(s->trigger_position * depth);
	pre_f = pre_f / 100.0f;
	pre = (int)pre_f;
	post = depth - pre + 8;
	start = (int64_t)(((pre + 100) * scale + fpga_delay(fpga_version)) / 8.0);
	length = (int64_t)(post * scale / 8.0);
	c->data[0] = 0x10;
	put_le(&c->data[2], start, 6);
	put_le(&c->data[8], length, 6);
	c->len = 14;
}

/* The board wires CH1..CH4 to the ADC inputs IP4..IP1. */
static uint16_t adc_input(int ch)
{
	return HMCAD_INP_SEL_IP1 << (H6XX4_CHANNELS - 1 - ch);
}

/* The same input for both ADC cores of a pair (low and high byte). */
static uint16_t adc_pair_input(int ch)
{
	return adc_input(ch) * 0x0101;
}

static void add_adc_write(struct h6xx4_cmd *cmds, int *n, int pause_ms,
		uint8_t reg, uint16_t value)
{
	cmd_bytes(add_cmd(cmds, n, pause_ms), (const uint8_t[]){ 0x08, 0, 0,
		value & 0xff, value >> 8, reg, 0x04, 0 }, 8);
}

static void add_adc_setup(struct h6xx4_cmd *cmds, int *n,
		const struct h6xx4_settings *s)
{
	/*
	 * Dual mode with one enabled channel: the core pairs ADC1/2 and
	 * ADC3/4 sample these channels, the enabled one and a neighbour.
	 */
	static const int single_channel_pairs[H6XX4_CHANNELS][2] = {
		{ 0, 1 }, { 2, 1 }, { 2, 3 }, { 0, 3 },
	};
	uint8_t gain[H6XX4_CHANNELS];
	uint16_t inp_sel_12, inp_sel_34, gain_value;
	uint8_t gain_reg;
	int i, mode, clk_divide, ch, pair_a, pair_b, gain_b;

	mode = h6xx4_sampling_mode(s->mask, h6xx4_effective_timebase(s));
	if (!mode)
		return;
	for (i = 0; i < H6XX4_CHANNELS; i++)
		gain[i] = s->vdiv[i] < H6XX4_NUM_VDIVS ? gain_codes[s->vdiv[i]] : 0;
	ch = first_channel(s->mask);

	if (mode == 4) {
		inp_sel_12 = adc_input(0) | adc_input(1) << 8;
		inp_sel_34 = adc_input(2) | adc_input(3) << 8;
		clk_divide = HMCAD_CLK_DIVIDE_4;
		gain_reg = HMCAD_REG_CGAIN4;
		gain_value = gain[0] | gain[1] << 4 | gain[2] << 8 | gain[3] << 12;
	} else {
		gain_b = gain[ch];
		if (mode == 1) {
			pair_a = ch;
			pair_b = ch;
		} else if (popcount4(s->mask) == 1) {
			pair_a = single_channel_pairs[ch][0];
			pair_b = single_channel_pairs[ch][1];
		} else {
			pair_a = ch;
			pair_b = last_channel(s->mask);
			gain_b = gain[pair_b];
		}
		inp_sel_12 = adc_pair_input(pair_a);
		inp_sel_34 = adc_pair_input(pair_b);
		clk_divide = mode == 2 ? HMCAD_CLK_DIVIDE_2 : HMCAD_CLK_DIVIDE_1;
		gain_reg = HMCAD_REG_CGAIN2_1;
		/* Fields cgain2_ch1, cgain2_ch2, cgain1_ch1. */
		gain_value = gain[ch] | gain_b << 4 | gain[ch] << 8;
	}

	add_adc_write(cmds, n, 0, HMCAD_REG_INP_SEL_ADC12, inp_sel_12);
	add_adc_write(cmds, n, PAUSE_ADC_SETUP_MS, HMCAD_REG_INP_SEL_ADC34, inp_sel_34);
	add_adc_write(cmds, n, PAUSE_ADC_SETUP_MS, HMCAD_REG_POWER, HMCAD_POWER_ON);
	add_adc_write(cmds, n, PAUSE_ADC_SETUP_MS, HMCAD_REG_CHANNEL_NUM,
		mode | clk_divide << 8);
	add_adc_write(cmds, n, PAUSE_ADC_SETUP_MS, gain_reg, gain_value);
}

static void cmd_channel_select(struct h6xx4_cmd *c, const struct h6xx4_settings *s, int mode)
{
	int count, last_full_rate_tb, rate_halvings, max_halvings;
	int source_disabled, source_slot;
	unsigned int tb;
	uint8_t mask, src, byte2;

	mask = s->mask;
	tb = h6xx4_effective_timebase(s);
	src = s->trigger_source;
	count = popcount4(mask);
	/*
	 * How often the sample rate is halved below the maximum for the
	 * channel count, capped per count. Its meaning inside the FPGA is
	 * not known.
	 */
	if (count == 1) {
		last_full_rate_tb = TIMEBASE_500NS - 1;
		max_halvings = 3;
	} else if (count == 2) {
		last_full_rate_tb = TIMEBASE_500NS;
		max_halvings = 2;
	} else if (count >= 3) {
		last_full_rate_tb = TIMEBASE_500NS + 1;
		max_halvings = 1;
	} else {
		last_full_rate_tb = 0;
		max_halvings = 0;
	}
	rate_halvings = CLAMP((int)tb - last_full_rate_tb, 0, max_halvings);
	source_disabled = (mask >> src) & 1 ? 0 : 1;
	if (mode == 1)
		source_slot = 0;
	else if (mode == 2 && count == 1)
		source_slot = (mask == 1 || mask == 4) ? 0 : 1;
	else if (mode == 2)
		source_slot = (mask >> src) == 1 ? 1 : 0;
	else if (mode == 4)
		source_slot = src;
	else
		source_slot = 0;
	byte2 = 63 & (((mask & 15) << 2) | (rate_halvings & 3));
	/*
	 * Bit 6 enables peak detect, as Hantek's Windows driver sets it; the
	 * Android SDK masks this byte to 6 bits.
	 */
	if (s->peak_detect)
		byte2 |= 0x40;
	cmd_bytes(c, (const uint8_t[]){ 0x12, 0, byte2, 0, (max_halvings - rate_halvings) & 3,
		((source_disabled << 2) | source_slot) & 0xff }, 6);
}

static void cmd_channel_offset(struct h6xx4_cmd *c, const uint16_t *cal,
		const struct h6xx4_settings *s, int ch, int mode)
{
	/* V/div index -> calibrated V/div row and divisor; -1: calibrated itself. */
	static const int rows[H6XX4_NUM_VDIVS] = { 5, 5, 5, 5, 5, -1, 8, 8, -1, 11, 11, -1 };
	static const float divisors[H6XX4_NUM_VDIVS] = {
		50.0f, 20.0f, 10.0f, 5.0f, 2.0f, 0, 5.0f, 2.0f, 0, 5.0f, 2.0f, 0,
	};
	unsigned int column, vdiv, level, low, high, mid, half;
	int row, base;
	float t, span, value;
	int16_t dac;

	column = mode == 4 ? 4 : mode == 2 ? 2 : 0;
	vdiv = s->vdiv[ch];
	level = s->level[ch];
	row = rows[vdiv];
	base = ch * CAL_OFFSET_CH_STRIDE + column;
	if (row >= 0) {
		low = cal[base + row * CAL_OFFSET_ROW_LEN];
		high = cal[base + row * CAL_OFFSET_ROW_LEN + 1];
		t = (float)(int)(low + high);
		t = t / 2.0f;
		t = t + 0.5f;
		mid = (uint16_t)(int)t;
		if (vdiv == 3) {
			half = (uint16_t)(int)(((int)high - (int)mid) / 5.0 + 0.5);
		} else {
			t = (float)((int)high - (int)mid);
			t = t / divisors[vdiv];
			t = t + 0.5f;
			half = (uint16_t)(int)t;
		}
		high = (uint16_t)(mid + half);
		low = (uint16_t)(mid - half);
	} else {
		low = cal[base + vdiv * CAL_OFFSET_ROW_LEN];
		high = cal[base + vdiv * CAL_OFFSET_ROW_LEN + 1];
	}
	span = (float)((int)high - (int)low);
	value = span / 255.0f;
	value = value * (float)level;
	value = value + (float)low;
	dac = wrap_int16((int)value);
	cmd_bytes(c, (const uint8_t[]){ ch == 0 ? 0 : 1 << (ch - 1), 0,
		(uint16_t)dac & 0xff, ((uint16_t)dac >> 8) & 0xff }, 4);
}

static int vdiv_class(unsigned int vdiv)
{
	if (vdiv <= 5)
		return 5;
	if (vdiv <= 8)
		return 7;

	return 9;
}

static int16_t gain_cal(const uint16_t *gains, const struct h6xx4_settings *s,
		int ch, int k)
{
	return wrap_int16(gains[ch * CAL_GAIN_CH_STRIDE
		+ vdiv_class(s->vdiv[ch]) * CAL_GAIN_ROW_LEN + k]);
}

static void cmd_gain_calibration(struct h6xx4_cmd *c, const uint16_t *gains,
		const struct h6xx4_settings *s, int mode)
{
	int16_t cal[4];
	int levels[4];
	int k, ch, first, second;
	int64_t value;

	if (mode == 1) {
		ch = first_channel(s->mask);
		for (k = 0; k < 4; k++) {
			cal[k] = gain_cal(gains, s, ch, 0);
			levels[k] = s->level[ch];
		}
	} else if (mode == 2) {
		first = first_channel(s->mask);
		second = last_channel(s->mask);
		for (k = 0; k < 4; k++) {
			cal[k] = gain_cal(gains, s, first, 1);
			levels[k] = s->level[first];
		}
		if (second != first) {
			levels[2] = s->level[second];
			levels[3] = s->level[second];
		}
	} else {
		for (k = 0; k < 4; k++) {
			cal[k] = gain_cal(gains, s, k, 2);
			levels[k] = s->level[k];
		}
	}
	c->data[0] = 0x1e;
	for (k = 0; k < 4; k++) {
		levels[k] = wrap_int16((int)(((levels[k] & 0xffff) - ADC_CENTER) * 200.0 / 256.0 + 128.5));
		WL16(&c->data[2 + 2 * k], (uint16_t)cal[k]);
	}
	for (k = 0; k < 4; k++) {
		if (cal[k] == CAL_GAIN_UNITY)
			continue;
		value = (int)((1.0 - (uint16_t)cal[k] / 1024.0)
			* (levels[k] & 0xffff) * 1024.0 + 0.5);
		if (value < 0)
			value += 33554432;
		WL32(&c->data[10 + 4 * k], value);
	}
	c->len = 26;
}

static void cmd_trigger_level(struct h6xx4_cmd *c, uint8_t level)
{
	float t;
	int center, upper, lower, k;

	t = (float)(level * 200);
	t = t / 256.0f;
	t = t + 28.5f;
	center = wrap_int16((int)t);
	upper = wrap_int16(center + 4);
	lower = wrap_int16(center - 4);
	upper = CLAMP(upper, 0, 228);
	lower = MAX(lower, 0);
	if (lower > 228)
		lower = 552;	/* the SDK's clamp writes 552; kept for byte equality */
	c->data[0] = 0x07;
	c->data[1] = 0;
	for (k = 0; k < 4; k++) {
		c->data[2 + 4 * k] = upper & 0xff;
		c->data[3 + 4 * k] = upper & 0xff;
		c->data[4 + 4 * k] = lower & 0xff;
		c->data[5 + 4 * k] = lower & 0xff;
	}
	for (k = 0; k < 8; k++)
		c->data[18 + k] = center & 0xff;
	c->len = 26;
}

SR_PRIV int h6xx4_build_configure(const struct h6xx4_settings *s,
		const struct h6xx4_calibration *cal, uint16_t fpga_version,
		unsigned int pcb_number, struct h6xx4_cmd *cmds)
{
	struct h6xx4_cmd *c;
	uint8_t values[H6XX4_CHANNELS];
	int n, mode, trim, ch, high_range, mid_range, dc;
	uint32_t divider;

	if (!s->mask)
		return 0;
	n = 0;
	mode = h6xx4_sampling_mode(s->mask, h6xx4_effective_timebase(s));

	c = add_cmd(cmds, &n, 0);
	if (fpga_version >= FPGA_NEW_PROTOCOL)
		cmd_bytes(c, (const uint8_t[]){ 0x0b, 0, 0, 0xe1, 0xf5, 0x05, 3, 0 }, 8);
	else
		cmd_bytes(c, (const uint8_t[]){ 0x0b, 0, 0, 0xe1, 0xf5, 0x05 }, 6);

	if (pcb_number == 105)
		trim = mode == 4 ? 55 : mode == 2 ? 10 : 0;
	else if (pcb_number == 106)
		trim = adc_trim(mode == 4 ? 0.95 : mode == 2 ? 1.08 : 1.1);
	else
		trim = mode == 4 ? 63 : mode == 2 ? 48 : 25;
	c = add_cmd(cmds, &n, 0);
	cmd_bytes(c, (const uint8_t[]){ 0x08, 0, 0, trim, 0, 0x55, 0x04, 0 }, 8);

	cmd_window(add_cmd(cmds, &n, 0), s, fpga_version, mode);
	add_adc_setup(cmds, &n, s);

	if (s->divider)
		divider = s->divider;
	else
		divider = s->timebase >= 10 && (size_t)(s->timebase - 10) < G_N_ELEMENTS(dividers)
			? dividers[s->timebase - 10] : 1;
	c = add_cmd(cmds, &n, 0);
	c->data[0] = 0x0f;
	WL32(&c->data[2], divider - 1);
	c->len = 6;

	cmd_window(add_cmd(cmds, &n, 0), s, fpga_version, mode);

	for (ch = 0; ch < H6XX4_CHANNELS; ch++) {
		dc = s->coupling[ch] == H6XX4_DC;
		high_range = s->vdiv[ch] > 8;
		mid_range = s->vdiv[ch] > 5;
		/* Bit 7 limits the bandwidth (Windows driver bCHBWLimit). */
		values[ch] = (s->bandwidth_limit[ch] ? 1 : 0) << 7
			| high_range << 6 | (1 - high_range) << 5 | mid_range << 4
			| (1 - mid_range) << 3 | dc << 2 | 1 << 1;
	}
	c = add_cmd(cmds, &n, 0);
	cmd_bytes(c, (const uint8_t[]){ 0x08, 0, values[0], values[1],
		values[2], values[3], 1, 0 }, 8);
	c = add_cmd(cmds, &n, PAUSE_FRONTEND_MS);
	cmd_bytes(c, (const uint8_t[]){ 0x08, 0, values[0] & 0x86, values[1] & 0x86,
		values[2] & 0x86, values[3] & 0x86, 1, 1 }, 8);

	add_adc_setup(cmds, &n, s);
	cmds[n - ADC_SETUP_CMDS].pause_ms = PAUSE_FRONTEND_SETTLE_MS;

	cmd_channel_select(add_cmd(cmds, &n, 0), s, mode);
	for (ch = 0; ch < H6XX4_CHANNELS; ch++)
		cmd_channel_offset(add_cmd(cmds, &n, 0), cal->offsets, s, ch, mode);
	cmd_gain_calibration(add_cmd(cmds, &n, 0), cal->gains, s, mode);
	cmd_trigger_level(add_cmd(cmds, &n, 0), s->trigger_level);

	c = add_cmd(cmds, &n, 0);
	cmd_bytes(c, (const uint8_t[]){ 0x11, 0, 0, s->slope, 1, 0 }, 6);
	c = add_cmd(cmds, &n, 0);
	cmd_bytes(c, (const uint8_t[]){ 0x03, 0,
		/* Roll mode streams without waiting for a trigger, as in the SDK. */
		(s->auto_sweep || s->roll ? 1 : 0) | (s->roll ? 2 : 0), 0 }, 4);

	return n;
}

SR_PRIV int h6xx4_channels_read(uint8_t mask)
{
	int count;

	count = popcount4(mask);

	return count == 3 ? 4 : count;
}

/*
 * Longest seamless record per channel. The 64 KiB ring buffer is shared by
 * the channels read; a record filling all of it starts with stale data
 * (seen on hardware with 2 and 4 channels), one packet per channel less
 * does not.
 */
SR_PRIV uint32_t h6xx4_max_depth(uint8_t mask)
{
	int n;

	n = h6xx4_channels_read(mask);

	return n ? ADDRESS_WRAP / n - H6XX4_DEPTH_STEP : 0;
}

#define ROLL_WRAP	65535	/* both vendor drivers wrap the roll position at 0xffff */

/*
 * Plan one roll read from a pointer reply. Returns FALSE when there is
 * nothing to read; otherwise the buffer address and the samples per channel
 * to read. Updates the state either way.
 */
SR_PRIV gboolean h6xx4_roll_step(struct h6xx4_roll_state *state, int64_t pointer,
		uint8_t mask, uint32_t *address, uint32_t *count)
{
	int64_t write, available;
	int n, odd;

	n = h6xx4_channels_read(mask);
	write = (pointer >> 16) & 0xffff;
	available = write >= state->last ? write - state->last
		: write + ADDRESS_WRAP - state->last;
	available -= available % n;
	if (available <= 1)
		return FALSE;
	if (!state->started) {
		state->started = TRUE;
		state->last = write;
		return FALSE;
	}
	if (available > H6XX4_ROLL_MAX_SAMPLES * n) {
		available = H6XX4_ROLL_MAX_SAMPLES * n;
		write = state->last + available;
		if (write > ROLL_WRAP)
			write -= ROLL_WRAP;
	}
	odd = available % 2;
	*address = state->last;
	*count = available / n - odd;
	state->last = write - odd;

	return *count > 0;
}

/*
 * Bytes 0-1 trigger address, 2-3 write address, 4 phase. The SDK sums the
 * low four bytes in a signed int and drops every capture whose write
 * address is 0x8000 or above (a third of them on hardware); read unsigned.
 */
SR_PRIV int64_t h6xx4_parse_pointer(const uint8_t *reply)
{
	return (int64_t)RL32(reply) | ((int64_t)reply[4] << 32);
}

SR_PRIV uint32_t h6xx4_start_address(const struct h6xx4_settings *s,
		int64_t pointer, uint16_t fpga_version)
{
	double scale, fraction;
	int64_t address, write_pos, phase, correction, lag;
	int mode, n;

	mode = h6xx4_sampling_mode(s->mask, h6xx4_effective_timebase(s));
	scale = s->divider ? TICKS_PER_CLOCK * effective_divider(s->divider)
		: timebase_scale(s->timebase, mode);
	lag = scale > 0 ? (int)(fpga_delay(fpga_version) / scale) : 0;
	fraction = s->trigger_position / 100.0;
	write_pos = (pointer >> 16) & 0xffff;
	phase = (pointer >> 32) & 0xffff;
	n = h6xx4_channels_read(s->mask);
	address = (int64_t)(write_pos - n * ((1.0 - fraction) * s->depth
		+ fraction * s->depth));
	if (address < 0)
		address += ADDRESS_WRAP;
	phase = (7 - phase) & 7;
	if (n == 1)
		correction = phase & 7;
	else if (n == 2)
		correction = (phase & 3) - 4;
	else if (n == 4)
		correction = (phase & 1) - 6;
	else
		correction = 0;
	address = address + correction * n - lag * n;
	if (address < 0)
		address += ADDRESS_WRAP;

	return address;
}

SR_PRIV uint8_t h6xx4_code_from_raw(uint8_t raw)
{
	int code;

	code = wrap_int16((int)(256.0 * (raw - ADC_RAW_LOW) / ADC_RAW_SPAN + 0.5));

	return CLAMP(code, 0, 255);
}

SR_PRIV float h6xx4_volts_per_code(unsigned int vdiv, float probe)
{
	return vdiv_volts[vdiv] * probe / CODES_PER_DIV;
}

#define USB_TIMEOUT_MS		1000
#define EP_BULK_OUT		0x02
#define EP_BULK_IN		0x86
#define VENDOR_OUT		0x40
#define VENDOR_IN		0xc0
#define REQ_CHECK		0xea
#define REQ_COMMAND_BEGIN	0xb3
#define REQ_SPEED		0xb2
#define REQ_EEPROM		0xa2
#define REQ_ID			0xe3
#define INFO_ADDR		0x1580
#define INFO_LEN		71
#define ID_ADDR			0x15f0
#define CAL_OFFSET_ADDR		0x1600
#define CAL_GAIN_ADDR		0x1b00
#define PCB_VERSION_OFFSET	14
#define PCB_VERSION_LEN		6
#define FPGA_VERSION_REPEATS	3
#define STATUS_READY		0x02
#define POINTER_LEN		5
#define REPLY_MAX		512

static int control_in(struct sr_usb_dev_inst *usb, uint8_t req, uint16_t value,
		uint8_t *buf, uint16_t len)
{
	return libusb_control_transfer(usb->devhdl, VENDOR_IN, req, value, 0,
		buf, len, USB_TIMEOUT_MS);
}

static int control_out(struct sr_usb_dev_inst *usb, uint8_t req,
		const uint8_t *data, uint16_t len)
{
	uint8_t buf[16];

	memcpy(buf, data, len);

	return libusb_control_transfer(usb->devhdl, VENDOR_OUT, req, 0, 0,
		buf, len, USB_TIMEOUT_MS);
}

static int command_begin(struct sr_usb_dev_inst *usb)
{
	static const uint8_t begin[10] = { 0x0f, 0x03, 0x03, 0x03 };
	uint8_t speed[10];
	int ret;

	ret = control_out(usb, REQ_COMMAND_BEGIN, begin, sizeof(begin));
	if (ret < 0)
		return ret;

	/* The device answers 1 byte although the vendor software asks for 10. */
	return control_in(usb, REQ_SPEED, 0, speed, sizeof(speed));
}

static int send_command(struct sr_usb_dev_inst *usb, const uint8_t *data, int len)
{
	int ret, transferred;

	ret = command_begin(usb);
	if (ret < 0)
		return ret;
	ret = libusb_bulk_transfer(usb->devhdl, EP_BULK_OUT, (uint8_t *)data, len,
		&transferred, USB_TIMEOUT_MS);
	if (ret == 0 && transferred != len)
		return LIBUSB_ERROR_IO;

	return ret;
}

static int read_reply(struct sr_usb_dev_inst *usb, uint8_t *buf, int len)
{
	uint8_t speed[10];
	int ret, transferred;

	ret = control_in(usb, REQ_SPEED, 0, speed, sizeof(speed));
	if (ret < 0)
		return ret;
	ret = libusb_bulk_transfer(usb->devhdl, EP_BULK_IN, buf, len,
		&transferred, USB_TIMEOUT_MS);

	return ret < 0 ? ret : transferred;
}

static int read_exact(struct sr_usb_dev_inst *usb, uint8_t req, uint16_t addr,
		uint8_t *buf, uint16_t len)
{
	int ret;

	ret = control_in(usb, req, addr, buf, len);
	if (ret < 0)
		return ret;

	return ret == len ? 0 : LIBUSB_ERROR_IO;
}

static int read_calibration(struct sr_usb_dev_inst *usb, uint16_t addr,
		uint16_t *out, int count)
{
	uint8_t raw[2 * H6XX4_CAL_OFFSET_LEN];
	int ret, i;

	ret = command_begin(usb);
	if (ret < 0)
		return ret;
	ret = read_exact(usb, REQ_EEPROM, addr, raw, 2 * count);
	if (ret < 0)
		return ret;
	for (i = 0; i < count; i++)
		out[i] = RL16(&raw[2 * i]);

	return 0;
}

SR_PRIV int h6xx4_init(const struct sr_dev_inst *sdi)
{
	/* ADC start-up register writes and the pause the vendor keeps before each. */
	static const struct {
		uint8_t pause_ms;
		uint8_t data[8];
	} init_regs[] = {
		{ 0, { 0x08, 0, 0, 0x77, 0x47, 0x12, 0x04, 0 } },
		{ 2, { 0x08, 0, 0, 0x03, 0x00, 0x33, 0x04, 0 } },
		{ 2, { 0x08, 0, 0, 0x65, 0x00, 0x30, 0x02, 0 } },
		{ 2, { 0x08, 0, 0, 0x28, 0xf1, 0x0f, 0x02, 0 } },
		{ 15, { 0x08, 0, 0, 0x12, 0x38, 0x01, 0x02, 0 } },
	};
	static const uint8_t check[10] = { 0 };
	static const uint8_t version_cmd[2] = { 0x0c, 0 };
	struct dev_context *devc;
	struct sr_usb_dev_inst *usb;
	uint8_t reply[REPLY_MAX], info[INFO_LEN], id[4];
	unsigned int i;
	int ret;

	devc = sdi->priv;
	usb = sdi->conn;

	/* The vendor software sends this; the FX2 firmware stalls it. */
	control_out(usb, REQ_CHECK, check, sizeof(check));

	for (i = 0; i < FPGA_VERSION_REPEATS; i++) {
		ret = send_command(usb, version_cmd, sizeof(version_cmd));
		if (ret < 0)
			goto err;
	}
	ret = read_reply(usb, reply, sizeof(reply));
	if (ret < 0)
		goto err;
	if (ret < 2) {
		ret = LIBUSB_ERROR_IO;
		goto err;
	}
	devc->fpga_version = RL16(reply);

	ret = read_exact(usb, REQ_EEPROM, INFO_ADDR, info, sizeof(info));
	if (ret < 0)
		goto err;
	ret = read_exact(usb, REQ_ID, ID_ADDR, id, sizeof(id));
	if (ret < 0)
		goto err;
	devc->pcb_number = h6xx4_pcb_number(&info[PCB_VERSION_OFFSET], PCB_VERSION_LEN);

	for (i = 0; i < G_N_ELEMENTS(init_regs); i++) {
		g_usleep(init_regs[i].pause_ms * 1000);
		ret = send_command(usb, init_regs[i].data, 8);
		if (ret < 0)
			goto err;
	}

	ret = read_calibration(usb, CAL_OFFSET_ADDR, devc->cal.offsets,
			H6XX4_CAL_OFFSET_LEN);
	if (ret < 0)
		goto err;
	if (devc->cal.offsets[H6XX4_CAL_OFFSET_LEN - 1] != CAL_OFFSET_VALID)
		sr_warn("No offset calibration in the EEPROM; using defaults.");
	h6xx4_sanitize_offsets(devc->cal.offsets);
	ret = read_calibration(usb, CAL_GAIN_ADDR, devc->cal.gains,
			H6XX4_CAL_GAIN_LEN);
	if (ret < 0)
		goto err;
	h6xx4_sanitize_gains(devc->cal.gains);

	sr_info("FPGA version 0x%04x, PCB %u.", devc->fpga_version, devc->pcb_number);

	return SR_OK;

err:
	sr_err("Device initialization failed: %s.", libusb_error_name(ret));
	return SR_ERR;
}

SR_PRIV int h6xx4_configure(const struct sr_dev_inst *sdi)
{
	struct dev_context *devc;
	struct h6xx4_cmd cmds[H6XX4_MAX_CMDS];
	int i, n, ret;

	devc = sdi->priv;
	n = h6xx4_build_configure(&devc->settings, &devc->cal, devc->fpga_version,
		devc->pcb_number, cmds);
	for (i = 0; i < n; i++) {
		g_usleep(cmds[i].pause_ms * 1000);
		ret = send_command(sdi->conn, cmds[i].data, cmds[i].len);
		if (ret < 0) {
			sr_err("Configuration failed: %s.", libusb_error_name(ret));
			return SR_ERR;
		}
	}

	return SR_OK;
}

SR_PRIV int h6xx4_rearm(const struct sr_dev_inst *sdi)
{
	struct dev_context *devc;
	uint8_t start[4] = { 0x03, 0, 0, 0 };

	devc = sdi->priv;
	start[2] = devc->settings.auto_sweep ? 1 : 0;

	return send_command(sdi->conn, start, sizeof(start)) < 0 ? SR_ERR : SR_OK;
}

static int read_status(const struct sr_dev_inst *sdi, unsigned int *status)
{
	static const uint8_t cmd[2] = { 0x06, 0 };
	uint8_t reply[REPLY_MAX];
	int ret;

	ret = send_command(sdi->conn, cmd, sizeof(cmd));
	if (ret < 0)
		return ret;
	ret = read_reply(sdi->conn, reply, sizeof(reply));
	if (ret < 0)
		return ret;
	if (ret < 2)
		return LIBUSB_ERROR_IO;
	*status = RL16(reply);

	return 0;
}

static int read_pointer(struct sr_usb_dev_inst *usb, int64_t *pointer)
{
	static const uint8_t cmd[2] = { 0x0d, 0 };
	uint8_t reply[REPLY_MAX];
	int ret;

	ret = send_command(usb, cmd, sizeof(cmd));
	if (ret < 0)
		return ret;
	ret = read_reply(usb, reply, sizeof(reply));
	if (ret < 0)
		return ret;
	if (ret < POINTER_LEN)
		return LIBUSB_ERROR_IO;
	*pointer = h6xx4_parse_pointer(reply);

	return 0;
}

static int read_block(struct sr_usb_dev_inst *usb, uint32_t address,
		uint8_t *buf, uint32_t length)
{
	uint8_t cmd[4], speed[10];
	int ret, transferred;

	cmd[0] = 0x0e;
	cmd[1] = 0;
	WL16(&cmd[2], address);
	ret = send_command(usb, cmd, sizeof(cmd));
	if (ret < 0)
		return ret;
	cmd[0] = 0x05;
	WL16(&cmd[2], length / 2);
	ret = send_command(usb, cmd, sizeof(cmd));
	if (ret < 0)
		return ret;
	ret = control_in(usb, REQ_SPEED, 0, speed, sizeof(speed));
	if (ret < 0)
		return ret;
	ret = libusb_bulk_transfer(usb->devhdl, EP_BULK_IN, buf, length,
		&transferred, USB_TIMEOUT_MS);
	if (ret < 0)
		return ret;

	return (uint32_t)transferred == length ? 0 : LIBUSB_ERROR_IO;
}

/* Send count samples per channel from devc->buf, interleaved over n channels. */
static void send_samples(const struct sr_dev_inst *sdi, int n, uint32_t count)
{
	struct dev_context *devc;
	struct sr_datafeed_packet packet;
	struct sr_datafeed_analog analog;
	struct sr_analog_encoding encoding;
	struct sr_analog_meaning meaning;
	struct sr_analog_spec spec;
	struct sr_channel *ch;
	GSList *l;
	float *volts, scale;
	uint32_t i;
	int slot, idx;
	uint8_t code;

	devc = sdi->priv;
	volts = g_malloc(count * sizeof(float));
	for (l = sdi->channels; l; l = l->next) {
		ch = l->data;
		if (!ch->enabled)
			continue;
		idx = ch->index;
		/* Three enabled channels are read as four, in channel order. */
		slot = n == 4 ? idx : popcount4(devc->settings.mask & ((1 << idx) - 1));
		scale = h6xx4_volts_per_code(devc->settings.vdiv[idx], devc->probe_factor[idx]);
		for (i = 0; i < count; i++) {
			code = devc->settings.coupling[idx] == H6XX4_GND
				? devc->settings.level[idx]
				: h6xx4_code_from_raw(devc->buf[i * n + slot]);
			volts[i] = (code - devc->settings.level[idx]) * scale;
		}

		/* One decimal more than the ADC step needs, so rounding stays below a step. */
		sr_analog_init(&analog, &encoding, &meaning, &spec,
			1 - (int)floorf(log10f(scale)));
		analog.meaning->mq = SR_MQ_VOLTAGE;
		analog.meaning->unit = SR_UNIT_VOLT;
		analog.meaning->channels = g_slist_append(NULL, ch);
		analog.num_samples = count;
		analog.data = volts;
		packet.type = SR_DF_ANALOG;
		packet.payload = &analog;
		sr_session_send(sdi, &packet);
		g_slist_free(analog.meaning->channels);
	}
	g_free(volts);
}

static int capture_frame(const struct sr_dev_inst *sdi)
{
	struct dev_context *devc;
	unsigned int status;
	int64_t pointer;
	uint32_t address;
	int ret, n;

	devc = sdi->priv;
	ret = read_status(sdi, &status);
	if (ret < 0)
		return ret;
	if (!(status & STATUS_READY))
		return 0;

	ret = read_pointer(sdi->conn, &pointer);
	if (ret < 0)
		return ret;
	n = h6xx4_channels_read(devc->settings.mask);
	address = h6xx4_start_address(&devc->settings, pointer, devc->fpga_version);
	ret = read_block(sdi->conn, address, devc->buf, n * devc->settings.depth);
	if (ret < 0)
		return ret;

	std_session_send_df_frame_begin(sdi);
	send_samples(sdi, n, devc->settings.depth);
	std_session_send_df_frame_end(sdi);
	devc->num_frames++;
	if (devc->limit_frames && devc->num_frames >= devc->limit_frames)
		return 1;

	return h6xx4_rearm(sdi) == SR_OK ? 0 : LIBUSB_ERROR_IO;
}

static int roll_read(const struct sr_dev_inst *sdi)
{
	struct dev_context *devc;
	int64_t pointer;
	uint32_t address, count;
	int ret, n;

	devc = sdi->priv;
	ret = read_pointer(sdi->conn, &pointer);
	if (ret < 0)
		return ret;
	if (!h6xx4_roll_step(&devc->roll, pointer, devc->settings.mask, &address, &count))
		return 0;
	if (devc->limit_samples && devc->num_samples + count > devc->limit_samples)
		count = devc->limit_samples - devc->num_samples;
	n = h6xx4_channels_read(devc->settings.mask);
	ret = read_block(sdi->conn, address, devc->buf, n * count);
	if (ret < 0)
		return ret;
	send_samples(sdi, n, count);
	devc->num_samples += count;

	return devc->limit_samples && devc->num_samples >= devc->limit_samples;
}

SR_PRIV int hantek_6xx4_receive_data(int fd, int revents, void *cb_data)
{
	struct sr_dev_inst *sdi;
	struct dev_context *devc;
	int64_t now;
	int ret;

	(void)fd;
	(void)revents;

	sdi = cb_data;
	if (!sdi)
		return TRUE;
	devc = sdi->priv;
	if (!devc)
		return TRUE;

	if (devc->stop_requested) {
		sr_session_source_remove(sdi->session, -1);
		std_session_send_df_end(sdi);
		g_free(devc->buf);
		devc->buf = NULL;
		return TRUE;
	}

	now = g_get_monotonic_time();
	if (devc->settings.roll) {
		if (now < devc->next_roll_read)
			return TRUE;
		devc->next_roll_read = now + H6XX4_ROLL_INTERVAL_US;
		ret = roll_read(sdi);
	} else {
		ret = capture_frame(sdi);
	}
	if (ret < 0)
		sr_err("Acquisition failed: %s.", libusb_error_name(ret));
	if (ret != 0 || (devc->limit_msec
			&& (uint64_t)(now - devc->start_time) / 1000 >= devc->limit_msec))
		devc->stop_requested = TRUE;

	return TRUE;
}
