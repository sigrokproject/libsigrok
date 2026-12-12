/*
 * This file is part of the libsigrok project.
 *
 * Copyright (C) 2011 Daniel Ribeiro <drwyrm@gmail.com>
 * Copyright (C) 2012 Renato Caldas <rmsc@fe.up.pt>
 * Copyright (C) 2013 Lior Elazary <lelazary@yahoo.com>
 * Copyright (C) 2022 Paul Kasemir <paul.kasemir@gmail.com>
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
#include "protocol.h"

#define LA_TRIGGER_MASK_IGNORE_ALL  0xff
#define TRIG_THRESH_START	    0x200 /* Equates to a trigger at 0.0 volts */
#define TRIG_THRESH_MAX		    0x3ff /* 10-bit DAC/comparator threshold */
#define TRIG_WIDTH_MIN_SAMPLES	    3
#define MSO_SERIAL_TIMEOUT_MS	    100
#define MSO_DAC_SETTLE_US	    5000
#define MSO_ANALOG_SETTLE_US	    20000
#define MSO_ADC_CLIP_LOW	    16
#define MSO_ADC_CLIP_HIGH	    1007
#define MSO_STATUS_RETRY_US	    (100 * 1000)
#define MSO_FRAME_TIMEOUT_US	    (500 * 1000)
#define MSO_DATA_SYNC_BIT	    0x40

#define VBIT_CALIBRATION_DENOMINATOR (10000.0 * 1000.0)
#define OFFSET_VBIT_CALIBRATION_NUMERATOR 3.0

#define MSO_DEFAULT_VBIT_RAW	42874U
#define MSO_DEFAULT_DAC_OFFSET	343U
#define MSO_DEFAULT_OFFSET_DIV	500U
#define MSO_ISERIAL_BASE_LEN	19
#define MSO_ISERIAL_EXT_LEN	30

static const uint8_t mso_head[] = { 0x40, 0x4c, 0x44, 0x53, 0x7e };
static const uint8_t mso_foot[] = { 0x7e };

/*
 * Encode a 4-bit register address and 8-bit value into the 16-bit big-endian
 * CPLD wire word documented on the sigrok MSO-19 wiki.
 */
static inline uint16_t mso_trans(uint8_t addr, uint8_t val)
{
	uint16_t word;

	word = (val & 0x3f) |
		(((uint16_t)(val & 0xc0)) << 6) |
		(((uint16_t)(addr & 0x0f)) << 8) |
		(((uint16_t)(~val & 0x20)) << 1) |
		(((uint16_t)(~val & 0x80)) << 7);

	return g_htons(word);
}

#ifdef HAVE_LIBUSB_1_0
#define CP210X_INTERFACE	0
#define CP210X_EP_OUT		0x01
#define CP210X_EP_IN		0x81
#define CP210X_MAX_PKT		64
#define CP210X_REQTYPE_OUT	(LIBUSB_ENDPOINT_OUT | \
				 LIBUSB_REQUEST_TYPE_VENDOR | \
				 LIBUSB_RECIPIENT_INTERFACE)
#define CP210X_REQ_IFC_ENABLE	0x00
#define CP210X_REQ_SET_LINE_CTL	0x03
#define CP210X_REQ_SET_MHS	0x07
#define CP210X_REQ_PURGE	0x12
#define CP210X_REQ_SET_FLOW	0x13
#define CP210X_REQ_SET_BAUDRATE	0x1e
#define CP210X_CTRL_TIMEOUT_MS	200
#define CP210X_BAUDRATE		460800U

static gboolean mso_is_usb(const struct dev_context *devc)
{
	return devc && devc->usb != NULL;
}

static int mso_cp210x_ctrl(libusb_device_handle *hdl, uint8_t req,
			   uint16_t val, uint8_t *data, uint16_t len)
{
	int ret;

	ret = libusb_control_transfer(hdl, CP210X_REQTYPE_OUT, req, val,
			CP210X_INTERFACE, data, len, CP210X_CTRL_TIMEOUT_MS);
	if (ret < 0) {
		sr_err("CP2103 control transfer 0x%02x failed: %s.",
		       req, libusb_error_name(ret));
		return SR_ERR_IO;
	}

	return SR_OK;
}

static int mso_cp210x_init(libusb_device_handle *hdl)
{
	uint8_t baud[4];
	uint8_t flow[16];
	int ret;

	/* Enable UART. */
	ret = mso_cp210x_ctrl(hdl, CP210X_REQ_IFC_ENABLE, 0x0001, NULL, 0);
	if (ret != SR_OK)
		return ret;

	/* Set 460800 baud (little-endian uint32). */
	baud[0] = (uint8_t)(CP210X_BAUDRATE & 0xff);
	baud[1] = (uint8_t)((CP210X_BAUDRATE >> 8) & 0xff);
	baud[2] = (uint8_t)((CP210X_BAUDRATE >> 16) & 0xff);
	baud[3] = (uint8_t)((CP210X_BAUDRATE >> 24) & 0xff);
	ret = mso_cp210x_ctrl(hdl, CP210X_REQ_SET_BAUDRATE, 0,
			baud, sizeof(baud));
	if (ret != SR_OK)
		return ret;

	/* 8N1 (8 data bits = 0x0800, no parity = 0x0000, 1 stop = 0x0000). */
	ret = mso_cp210x_ctrl(hdl, CP210X_REQ_SET_LINE_CTL, 0x0800, NULL, 0);
	if (ret != SR_OK)
		return ret;

	/* No hardware or software (XON/XOFF) flow control. */
	memset(flow, 0, sizeof(flow));
	ret = mso_cp210x_ctrl(hdl, CP210X_REQ_SET_FLOW, 0,
			flow, sizeof(flow));
	if (ret != SR_OK)
		return ret;

	/* Deassert DTR and RTS (mask bits 0x0100 | 0x0200, state 0). */
	ret = mso_cp210x_ctrl(hdl, CP210X_REQ_SET_MHS, 0x0300, NULL, 0);
	if (ret != SR_OK)
		return ret;

	/* Purge RX and TX FIFOs. */
	return mso_cp210x_ctrl(hdl, CP210X_REQ_PURGE, 0x000f, NULL, 0);
}

static int mso_usb_rx_fill(struct dev_context *devc, unsigned int timeout_ms)
{
	size_t avail, req_len, rem;
	int ret, transferred;

	if (devc->usb_rx_head == devc->usb_rx_tail) {
		devc->usb_rx_head = 0;
		devc->usb_rx_tail = 0;
	} else if (devc->usb_rx_head > 0 &&
		   sizeof(devc->usb_rx_buf) - devc->usb_rx_tail < CP210X_MAX_PKT) {
		rem = devc->usb_rx_tail - devc->usb_rx_head;
		memmove(devc->usb_rx_buf, devc->usb_rx_buf + devc->usb_rx_head,
			rem);
		devc->usb_rx_head = 0;
		devc->usb_rx_tail = rem;
	}

	avail = sizeof(devc->usb_rx_buf) - devc->usb_rx_tail;
	req_len = (avail / CP210X_MAX_PKT) * CP210X_MAX_PKT;
	if (req_len == 0)
		return 0;

	transferred = 0;
	ret = libusb_bulk_transfer(devc->usb->devhdl, CP210X_EP_IN,
			devc->usb_rx_buf + devc->usb_rx_tail, (int)req_len,
			&transferred, timeout_ms);
	if (transferred > 0)
		devc->usb_rx_tail += (size_t)transferred;

	if (ret != 0 && ret != LIBUSB_ERROR_TIMEOUT) {
		sr_err("USB bulk read failed: %s.", libusb_error_name(ret));
		return SR_ERR_IO;
	}

	return transferred;
}
#else
static gboolean mso_is_usb(const struct dev_context *devc)
{
	(void)devc;
	return FALSE;
}
#endif

SR_PRIV int mso_transport_open(struct sr_dev_inst *sdi)
{
	struct dev_context *devc;
#ifdef HAVE_LIBUSB_1_0
	int ret, cfg;
#endif

	devc = sdi->priv;
	if (devc->serial)
		return std_serial_dev_open(sdi);

#ifdef HAVE_LIBUSB_1_0
	if (devc->usb) {
		if (!devc->sr_ctx || !devc->sr_ctx->libusb_ctx)
			return SR_ERR_ARG;

		ret = sr_usb_open(devc->sr_ctx->libusb_ctx, devc->usb);
		if (ret != SR_OK)
			return ret;

		(void)libusb_set_auto_detach_kernel_driver(
			devc->usb->devhdl, 1);

		/*
		 * On macOS, unclaimed vendor-specific USB devices may start
		 * unconfigured (cfg == 0); select configuration 1 before
		 * claiming interface 0.
		 */
		cfg = 0;
		if (libusb_get_configuration(devc->usb->devhdl, &cfg) == 0 &&
		    cfg != 1) {
			ret = libusb_set_configuration(devc->usb->devhdl, 1);
			if (ret != 0) {
				sr_err("Failed to set USB configuration 1: %s.",
				       libusb_error_name(ret));
				sr_usb_close(devc->usb);
				return SR_ERR_IO;
			}
		}

		ret = libusb_claim_interface(devc->usb->devhdl,
				CP210X_INTERFACE);
		if (ret != 0) {
			sr_err("Failed to claim USB interface %d: %s.",
			       CP210X_INTERFACE, libusb_error_name(ret));
			sr_usb_close(devc->usb);
			return SR_ERR_IO;
		}
		devc->usb_claimed = TRUE;
		devc->usb_rx_head = 0;
		devc->usb_rx_tail = 0;

		ret = mso_cp210x_init(devc->usb->devhdl);
		if (ret != SR_OK) {
			libusb_release_interface(devc->usb->devhdl,
					CP210X_INTERFACE);
			devc->usb_claimed = FALSE;
			sr_usb_close(devc->usb);
			return ret;
		}

		sdi->status = SR_ST_ACTIVE;
		return SR_OK;
	}
#endif

	return SR_ERR_ARG;
}

SR_PRIV int mso_transport_close(struct sr_dev_inst *sdi)
{
	struct dev_context *devc;

	devc = sdi ? sdi->priv : NULL;
	if (!devc)
		return SR_ERR_ARG;

	if (devc->serial)
		return std_serial_dev_close(sdi);

#ifdef HAVE_LIBUSB_1_0
	if (devc->usb) {
		if (devc->usb->devhdl) {
			if (devc->usb_claimed) {
				(void)mso_cp210x_ctrl(devc->usb->devhdl,
						CP210X_REQ_IFC_ENABLE, 0x0000,
						NULL, 0);
				libusb_release_interface(devc->usb->devhdl,
						CP210X_INTERFACE);
				devc->usb_claimed = FALSE;
			}
			sr_usb_close(devc->usb);
		}
		devc->usb_rx_head = 0;
		devc->usb_rx_tail = 0;
		sdi->status = SR_ST_INACTIVE;
		return SR_OK;
	}
#endif

	return SR_ERR_ARG;
}

SR_PRIV void mso_transport_flush(struct dev_context *devc)
{
#ifdef HAVE_LIBUSB_1_0
	int n;
#endif

	if (!devc)
		return;

	if (devc->serial) {
		serial_flush(devc->serial);
		return;
	}

#ifdef HAVE_LIBUSB_1_0
	if (devc->usb && devc->usb->devhdl) {
		devc->usb_rx_head = 0;
		devc->usb_rx_tail = 0;
		(void)mso_cp210x_ctrl(devc->usb->devhdl, CP210X_REQ_PURGE,
				0x000f, NULL, 0);
		do {
			devc->usb_rx_head = 0;
			devc->usb_rx_tail = 0;
			n = mso_usb_rx_fill(devc, 2);
		} while (n > 0);
		devc->usb_rx_head = 0;
		devc->usb_rx_tail = 0;
	}
#endif
}

SR_PRIV int mso_transport_source_add(const struct sr_dev_inst *sdi)
{
	struct dev_context *devc;

	devc = sdi->priv;
	if (devc->serial)
		return serial_source_add(sdi->session, devc->serial, G_IO_IN,
				MSO_POLL_TIMEOUT_MS, mso_receive_data,
				(void *)sdi);

#ifdef HAVE_LIBUSB_1_0
	if (devc->usb)
		return sr_session_fd_source_add(sdi->session, devc, -1, 0,
				MSO_POLL_TIMEOUT_MS, mso_receive_data,
				(void *)sdi);
#endif

	return SR_ERR_ARG;
}

SR_PRIV void mso_transport_source_remove(const struct sr_dev_inst *sdi)
{
	struct dev_context *devc;

	devc = sdi->priv;
	if (devc->serial) {
		serial_source_remove(sdi->session, devc->serial);
		return;
	}

#ifdef HAVE_LIBUSB_1_0
	if (devc->usb)
		sr_session_source_remove_internal(sdi->session, devc);
#endif
}

static int mso_transport_write(struct dev_context *devc, const uint8_t *buf,
			       size_t len, unsigned int timeout_ms)
{
	unsigned int tmo;
#ifdef HAVE_LIBUSB_1_0
	size_t written;
	int ret, transferred;
#endif

	if (devc->serial) {
		tmo = MAX(timeout_ms,
			(unsigned int)serial_timeout(devc->serial, (int)len));
		return serial_write_blocking(devc->serial, buf, len, tmo);
	}

#ifdef HAVE_LIBUSB_1_0
	if (devc->usb && devc->usb->devhdl) {
		written = 0;
		while (written < len) {
			transferred = 0;
			ret = libusb_bulk_transfer(devc->usb->devhdl,
					CP210X_EP_OUT,
					(unsigned char *)(buf + written),
					(int)(len - written), &transferred,
					timeout_ms);
			if (transferred > 0)
				written += (size_t)transferred;
			if (ret == LIBUSB_ERROR_TIMEOUT)
				break;
			if (ret != 0) {
				sr_err("USB bulk write failed: %s.",
				       libusb_error_name(ret));
				return SR_ERR_IO;
			}
		}
		return (int)written;
	}
#endif

	return SR_ERR_ARG;
}

static int mso_transport_read_blocking(struct dev_context *devc, uint8_t *buf,
				       size_t len, unsigned int timeout_ms)
{
#ifdef HAVE_LIBUSB_1_0
	int64_t deadline_us, rem_us;
	size_t got, chunk;
	int ret;
#endif

	if (devc->serial)
		return serial_read_blocking(devc->serial, buf, len, timeout_ms);

#ifdef HAVE_LIBUSB_1_0
	if (devc->usb && devc->usb->devhdl) {
		got = 0;
		deadline_us = g_get_monotonic_time() +
			(int64_t)timeout_ms * 1000;
		while (got < len) {
			if (devc->usb_rx_tail > devc->usb_rx_head) {
				chunk = MIN(len - got,
					devc->usb_rx_tail - devc->usb_rx_head);
				memcpy(buf + got,
				       devc->usb_rx_buf + devc->usb_rx_head,
				       chunk);
				devc->usb_rx_head += chunk;
				got += chunk;
				continue;
			}
			rem_us = deadline_us - g_get_monotonic_time();
			if (rem_us <= 0)
				break;
			ret = mso_usb_rx_fill(devc,
				(unsigned int)MAX(1, (rem_us + 999) / 1000));
			if (ret < 0)
				return ret;
		}
		return (int)got;
	}
#endif

	return SR_ERR_ARG;
}

static int mso_transport_read_nonblocking(struct dev_context *devc,
					  uint8_t *buf, size_t len)
{
#ifdef HAVE_LIBUSB_1_0
	size_t avail, chunk;
	int ret;
#endif

	if (devc->serial)
		return serial_read_nonblocking(devc->serial, buf, len);

#ifdef HAVE_LIBUSB_1_0
	if (devc->usb && devc->usb->devhdl) {
		avail = devc->usb_rx_tail - devc->usb_rx_head;
		if (avail == 0) {
			ret = mso_usb_rx_fill(devc, (len > 1) ? 10 : 2);
			if (ret < 0)
				return ret;
			avail = devc->usb_rx_tail - devc->usb_rx_head;
		}
		if (avail == 0)
			return 0;

		chunk = MIN(len, avail);
		memcpy(buf, devc->usb_rx_buf + devc->usb_rx_head, chunk);
		devc->usb_rx_head += chunk;
		return (int)chunk;
	}
#endif

	return SR_ERR_ARG;
}

static int mso_send_control_message(struct dev_context *devc,
				    const uint16_t payload[], size_t n)
{
	size_t payload_size, total_size;
	uint8_t *buf, *copy_ptr;
	int ret;

	if (!devc || (!payload && n > 0))
		return SR_ERR_ARG;

	payload_size = n * sizeof(*payload);
	total_size = payload_size + sizeof(mso_head) + sizeof(mso_foot);

	buf = g_malloc(total_size);
	copy_ptr = buf;
	memcpy(copy_ptr, mso_head, sizeof(mso_head));
	copy_ptr += sizeof(mso_head);
	if (payload_size > 0) {
		memcpy(copy_ptr, payload, payload_size);
		copy_ptr += payload_size;
	}
	memcpy(copy_ptr, mso_foot, sizeof(mso_foot));

	ret = mso_transport_write(devc, buf, total_size, MSO_SERIAL_TIMEOUT_MS);
	g_free(buf);

	if (ret < 0) {
		sr_err("Failed to write control message (%d).", ret);
		return SR_ERR_IO;
	}
	if ((size_t)ret < total_size) {
		sr_err("Control message write timed out (%d/%zu bytes).",
		       ret, total_size);
		return SR_ERR_TIMEOUT;
	}

	return SR_OK;
}

static uint16_t mso_bank_select(const struct dev_context *devc, uint8_t bank)
{
	if (bank > 2)
		sr_err("Unsupported register bank %u.", bank);

	return mso_trans(REG_CTL2, devc->ctlbase2 | BITS_CTL2_BANK(bank));
}

static uint16_t mso_calc_trigger_threshold(const struct dev_context *devc)
{
	double volts, raw_delta, vbit;
	int raw;

	vbit = mso_active_vbit(devc);
	if (vbit <= 0.0 || !devc->dso_probe_factor)
		return TRIG_THRESH_START;

	/*
	 * Hardware trigger comparator sees the offset-shifted signal at 1x
	 * scale, so add the adjusted offset and divide by probe factor * vbit.
	 */
	volts = devc->dso_trigger_adjusted + devc->dso_offset_adjusted;
	raw_delta = volts / (double)devc->dso_probe_factor / vbit;
	raw = (int)round((double)TRIG_THRESH_START - raw_delta);

	if (raw < 0)
		raw = 0;
	else if (raw > TRIG_THRESH_MAX)
		raw = TRIG_THRESH_MAX;

	return (uint16_t)raw;
}

static uint8_t mso_calc_trigger_width(const struct dev_context *devc)
{
	uint64_t width_samples;

	width_samples = ((uint64_t)devc->dso_trigger_width * devc->cur_rate) /
		UINT64_C(1000000000);
	if (width_samples <= TRIG_WIDTH_MIN_SAMPLES)
		return TRIG_WIDTH_MIN_SAMPLES;
	if (width_samples - TRIG_WIDTH_MIN_SAMPLES > 0xff)
		return 0xff;

	return (uint8_t)(width_samples - TRIG_WIDTH_MIN_SAMPLES);
}

static uint16_t mso_calc_hw_trigger_pos(const struct dev_context *devc)
{
	uint16_t mag, sign, offset, max_mag;

	mag = devc->ctltrig_pos & TRIG_POS_VALUE_MASK;
	sign = devc->ctltrig_pos & TRIG_POS_IS_NEGATIVE;

	/*
	 * Compensate for the CPLD trigger comparator pipeline delay (from
	 * Link Instruments' mso19fcgi ConfigureTriggerPosition).
	 */
	if (devc->cur_rate >= SR_MHZ(200))
		offset = 11;
	else if (devc->cur_rate >= SR_MHZ(50))
		offset = 9;
	else
		offset = 3;

	/*
	 * Positive pre-trigger positions index into the 1,024-sample buffer
	 * (0..1023); negative holdoff uses the full 15-bit counter range.
	 */
	max_mag = sign ? TRIG_POS_VALUE_MASK : (MSO_NUM_SAMPLES - 1);
	if (mag + offset > max_mag)
		mag = max_mag;
	else
		mag += offset;

	return mag | sign;
}

SR_PRIV int mso_configure_trigger(const struct sr_dev_inst *sdi)
{
	struct dev_context *devc;
	uint16_t threshold_value, hw_trig_pos;
	uint16_t ops[18];
	uint8_t reg_trig, trig_width;
	size_t n;

	devc = sdi->priv;
	threshold_value = mso_calc_trigger_threshold(devc);
	/* REG_TRIG also holds the 2 MSB bits from the 10-bit threshold. */
	reg_trig = mso_calc_trigger_register(devc, threshold_value);
	trig_width = mso_calc_trigger_width(devc);
	hw_trig_pos = mso_calc_hw_trigger_pos(devc);

	n = 0;
	ops[n++] = mso_trans(REG_TRIG_THRESH, threshold_value & 0xff);
	ops[n++] = mso_trans(REG_TRIG, reg_trig);
	ops[n++] = mso_trans(REG_TRIG_LA_VAL, devc->la_trigger);
	ops[n++] = mso_trans(REG_TRIG_LA_MASK, devc->la_trigger_mask);
	ops[n++] = mso_trans(REG_TRIG_POS_LSB, hw_trig_pos & 0xff);
	ops[n++] = mso_trans(REG_TRIG_POS_MSB, (hw_trig_pos >> 8) & 0xff);
	ops[n++] = mso_trans(REG_TRIG_WIDTH, trig_width);

	/* Select the SPI/I2C trigger config bank. */
	ops[n++] = mso_bank_select(devc, 2);
	/* Configure the SPI/I2C protocol trigger. */
	ops[n++] = mso_trans(REG_PT_WORD(0), devc->protocol_trigger.word[0]);
	ops[n++] = mso_trans(REG_PT_WORD(1), devc->protocol_trigger.word[1]);
	ops[n++] = mso_trans(REG_PT_WORD(2), devc->protocol_trigger.word[2]);
	ops[n++] = mso_trans(REG_PT_WORD(3), devc->protocol_trigger.word[3]);
	ops[n++] = mso_trans(REG_PT_MASK(0), devc->protocol_trigger.mask[0]);
	ops[n++] = mso_trans(REG_PT_MASK(1), devc->protocol_trigger.mask[1]);
	ops[n++] = mso_trans(REG_PT_MASK(2), devc->protocol_trigger.mask[2]);
	ops[n++] = mso_trans(REG_PT_MASK(3), devc->protocol_trigger.mask[3]);
	ops[n++] = mso_trans(REG_PT_SPIMODE, devc->protocol_trigger.spimode);
	/* Return to bank 0. */
	ops[n++] = mso_bank_select(devc, 0);

	sr_dbg("Configuring trigger: thresh=0x%03x, reg_trig=0x%02x, "
	       "la_val=0x%02x, la_mask=0x%02x, pos=0x%04x (hw=0x%04x), "
	       "width=%u.",
	       threshold_value, reg_trig, devc->la_trigger,
	       devc->la_trigger_mask, devc->ctltrig_pos, hw_trig_pos,
	       trig_width);
	return mso_send_control_message(devc, ops, n);
}

SR_PRIV int mso_configure_threshold_level(const struct sr_dev_inst *sdi)
{
	struct dev_context *devc;

	devc = sdi->priv;

	return mso_dac_out(sdi, DAC_SELECT_LA | devc->logic_threshold_value);
}

SR_PRIV int mso_read_buffer(const struct sr_dev_inst *sdi)
{
	struct dev_context *devc;
	uint16_t ops[1];

	devc = sdi->priv;
	ops[0] = mso_trans(REG_BUFFER, 0);

	sr_dbg("Requesting buffer dump.");
	return mso_send_control_message(devc, ARRAY_AND_SIZE(ops));
}

SR_PRIV int mso_arm(const struct sr_dev_inst *sdi)
{
	struct dev_context *devc;
	uint16_t ops[3];

	devc = sdi->priv;
	ops[0] = mso_trans(REG_CTL1, devc->ctlbase1 | BIT_CTL1_RESETFSM);
	ops[1] = mso_trans(REG_CTL1, devc->ctlbase1 | BIT_CTL1_ARM);
	ops[2] = mso_trans(REG_CTL1, devc->ctlbase1);

	sr_dbg("Requesting trigger arm.");
	return mso_send_control_message(devc, ARRAY_AND_SIZE(ops));
}

SR_PRIV int mso_force_capture(const struct sr_dev_inst *sdi)
{
	struct dev_context *devc;
	uint16_t ops[2];

	devc = sdi->priv;
	ops[0] = mso_trans(REG_CTL1, devc->ctlbase1 | BIT_CTL1_FORCE_TRIGGER);
	ops[1] = mso_trans(REG_CTL1, devc->ctlbase1);

	sr_dbg("Requesting forced capture.");
	return mso_send_control_message(devc, ARRAY_AND_SIZE(ops));
}

SR_PRIV int mso_dac_out(const struct sr_dev_inst *sdi, uint16_t val)
{
	struct dev_context *devc;
	uint16_t ops[4];
	int ret;

	devc = sdi->priv;
	/*
	 * Clear BIT_CTL1_LOAD_DAC before asserting it to guarantee a rising
	 * edge, and keep BIT_CTL1_LOAD_DAC asserted while the CPLD shifts the
	 * 16-bit word out to the serial SPI DAC (clearing it in the same
	 * packet aborts the SPI transfer).
	 */
	ops[0] = mso_trans(REG_DAC_MSB, (val >> 8) & 0xff);
	ops[1] = mso_trans(REG_DAC_LSB, val & 0xff);
	ops[2] = mso_trans(REG_CTL1, devc->ctlbase1);
	ops[3] = mso_trans(REG_CTL1, devc->ctlbase1 | BIT_CTL1_LOAD_DAC);

	sr_dbg("Setting DAC word to 0x%04x.", val);
	ret = mso_send_control_message(devc, ARRAY_AND_SIZE(ops));
	if (ret != SR_OK)
		return ret;

	g_usleep(MSO_DAC_SETTLE_US);

	return SR_OK;
}

static int mso_parse_digits(const char *s, size_t len, unsigned int *val_out)
{
	unsigned int acc;
	size_t i;

	acc = 0;
	for (i = 0; i < len; i++) {
		if (!g_ascii_isdigit(s[i]))
			return SR_ERR;
		acc = acc * 10 + (unsigned int)(s[i] - '0');
	}
	*val_out = acc;

	return SR_OK;
}

SR_PRIV double mso_active_vbit(const struct dev_context *devc)
{
	return (devc->cur_rate == SR_MHZ(200)) ? devc->vbit200 : devc->vbit;
}

SR_PRIV uint16_t mso_active_dac_offset(const struct dev_context *devc)
{
	return (devc->cur_rate == SR_MHZ(200)) ?
		devc->dac_offset200 : devc->dac_offset;
}

SR_PRIV double mso_active_offset_vbit(const struct dev_context *devc)
{
	return (devc->cur_rate == SR_MHZ(200)) ?
		devc->offset_vbit200 : devc->offset_vbit;
}

SR_PRIV void mso_apply_default_calibration(struct dev_context *devc)
{
	devc->vbit = (double)MSO_DEFAULT_VBIT_RAW / VBIT_CALIBRATION_DENOMINATOR;
	devc->dac_offset = MSO_DEFAULT_DAC_OFFSET;
	devc->offset_vbit = OFFSET_VBIT_CALIBRATION_NUMERATOR /
		MSO_DEFAULT_OFFSET_DIV;

	devc->vbit200 = devc->vbit;
	devc->dac_offset200 = devc->dac_offset;
	devc->offset_vbit200 = devc->offset_vbit;

	devc->hwmodel = 0;
	devc->hwrev = 2;
	devc->unit_serial = 0;
	devc->have_calibration = FALSE;

	sr_dbg("Using default MSO-19 calibration: vbit=%.7f V/LSB, "
	       "dac_offset=%u, offset_vbit=%.7f V/LSB.",
	       devc->vbit, devc->dac_offset, devc->offset_vbit);
}

SR_PRIV int mso_parse_serial(const char *serial_num, const char *product,
			     struct dev_context *devc)
{
	unsigned int u1, u2, u3, u4, u5, u6;
	unsigned int u1_200, u2_200, u3_200;
	size_t len;

	/* Hardware variant detection is done in mso_select_hw_variant(). */
	(void)product;

	if (!serial_num)
		return SR_ERR;

	len = strlen(serial_num);
	if (len < MSO_ISERIAL_BASE_LEN)
		return SR_ERR;

	/*
	 * Parse factory calibration and hardware revision from USB iSerial
	 * (based on sigrok wiki and Link Instruments mso19fcgi Parse19Sn):
	 *   [0..4]   5 digits: ADC voltage slope (u1 / 1e7 V/LSB)
	 *   [5..7]   3 digits: 12-bit DAC center code for 0V DSO offset
	 *   [8..10]  3 digits: DAC offset slope (3.0 / u3 V/LSB)
	 *   [11]     1 digit : hardware model
	 *   [12]     1 digit : hardware revision
	 *   [13..18] 6 digits: unit serial number
	 * Optional extended 30-digit MSO-19.2 block for 200 MSa/s:
	 *   [19..23] 5 digits: 200 MSa/s ADC voltage slope
	 *   [24..26] 3 digits: 200 MSa/s DAC center code
	 *   [27..29] 3 digits: 200 MSa/s DAC offset slope
	 */
	if (mso_parse_digits(serial_num, 5, &u1) != SR_OK ||
	    mso_parse_digits(serial_num + 5, 3, &u2) != SR_OK ||
	    mso_parse_digits(serial_num + 8, 3, &u3) != SR_OK ||
	    mso_parse_digits(serial_num + 11, 1, &u4) != SR_OK ||
	    mso_parse_digits(serial_num + 12, 1, &u5) != SR_OK ||
	    mso_parse_digits(serial_num + 13, 6, &u6) != SR_OK)
		return SR_ERR;

	if (u1 == 0)
		u1 = MSO_DEFAULT_VBIT_RAW;
	if (u2 == 0 || u2 > DAC_DSO_VALUE_MASK)
		u2 = MSO_DEFAULT_DAC_OFFSET;
	if (u3 == 0)
		u3 = MSO_DEFAULT_OFFSET_DIV;

	devc->vbit = (double)u1 / VBIT_CALIBRATION_DENOMINATOR;
	devc->dac_offset = u2;
	devc->offset_vbit = OFFSET_VBIT_CALIBRATION_NUMERATOR / u3;
	devc->hwmodel = u4;
	devc->hwrev = u5;
	devc->unit_serial = u6;

	devc->vbit200 = devc->vbit;
	devc->dac_offset200 = devc->dac_offset;
	devc->offset_vbit200 = devc->offset_vbit;

	if (len >= MSO_ISERIAL_EXT_LEN &&
	    mso_parse_digits(serial_num + 19, 5, &u1_200) == SR_OK &&
	    mso_parse_digits(serial_num + 24, 3, &u2_200) == SR_OK &&
	    mso_parse_digits(serial_num + 27, 3, &u3_200) == SR_OK) {
		if (u1_200 != 0)
			devc->vbit200 = (double)u1_200 /
				VBIT_CALIBRATION_DENOMINATOR;
		if (u2_200 != 0 && u2_200 <= DAC_DSO_VALUE_MASK)
			devc->dac_offset200 = u2_200;
		if (u3_200 != 0)
			devc->offset_vbit200 =
				OFFSET_VBIT_CALIBRATION_NUMERATOR / u3_200;
	}

	devc->have_calibration = TRUE;

	sr_dbg("Parsed MSO-19 calibration from iSerial '%s': model=%u, "
	       "rev=%u, S/N=%06u, vbit=%.7f V/LSB, dac_offset=%u, "
	       "offset_vbit=%.7f V/LSB (200MSa/s: vbit=%.7f, dac_offset=%u, "
	       "offset_vbit=%.7f).",
	       serial_num, devc->hwmodel, devc->hwrev, devc->unit_serial,
	       devc->vbit, devc->dac_offset, devc->offset_vbit,
	       devc->vbit200, devc->dac_offset200, devc->offset_vbit200);

	return SR_OK;
}

SR_PRIV int mso_reset_adc(const struct sr_dev_inst *sdi)
{
	struct dev_context *devc;
	uint16_t ops[3];
	int ret;

	devc = sdi->priv;
	ops[0] = mso_bank_select(devc, 0);
	ops[1] = mso_trans(REG_CTL1, devc->ctlbase1 | BIT_CTL1_RESETADC);
	ops[2] = mso_trans(REG_CTL1, devc->ctlbase1);

	sr_dbg("Requesting ADC reset.");
	ret = mso_send_control_message(devc, ARRAY_AND_SIZE(ops));
	if (ret == SR_OK)
		g_usleep(MSO_ANALOG_SETTLE_US);

	return ret;
}

SR_PRIV int mso_reset_fsm(const struct sr_dev_inst *sdi)
{
	struct dev_context *devc;
	uint16_t ops[2];

	devc = sdi->priv;
	ops[0] = mso_trans(REG_CTL1, devc->ctlbase1 | BIT_CTL1_RESETFSM);
	ops[1] = mso_trans(REG_CTL1, devc->ctlbase1);

	sr_dbg("Requesting FSM reset.");
	return mso_send_control_message(devc, ARRAY_AND_SIZE(ops));
}

SR_PRIV int mso_start_frame(const struct sr_dev_inst *sdi)
{
	struct dev_context *devc;
	int ret;

	devc = sdi->priv;
	devc->reading_buffer = FALSE;
	devc->status_pending = FALSE;
	devc->buffer_n = 0;
	devc->status = 0;

	ret = mso_arm(sdi);
	if (ret != SR_OK)
		return ret;

	ret = mso_request_status(devc);
	if (ret != SR_OK)
		return ret;

	devc->status_pending = TRUE;
	devc->frame_start_us = g_get_monotonic_time();

	return SR_OK;
}

SR_PRIV void stop_acquisition(const struct sr_dev_inst *sdi)
{
	struct dev_context *devc;

	devc = sdi->priv;
	if (!devc || !devc->acq_running)
		return;

	devc->acq_running = FALSE;
	devc->reading_buffer = FALSE;
	devc->status_pending = FALSE;
	devc->buffer_n = 0;

	mso_transport_source_remove(sdi);

	/* Abort any pending hardware trigger and reset the CPLD FSM. */
	(void)mso_reset_fsm(sdi);
	mso_transport_flush(devc);

	std_session_send_df_end(sdi);
}

/*
 * Clock divider settings (REG_CLKRATE1/2 and BIT_CTL2_SLOWMODE).
 *
 * The values fit the following pattern (inferred from the table, not from
 * vendor documentation): in "fast" mode the low two bits of CLKRATE1 select
 * the clock path; with path 3 the divider is
 * ((CLKRATE1 >> 2) << 8 | CLKRATE2) + 2 off a 100 MHz base clock. In slow
 * mode a 1 MHz base clock is divided by (divider + 1).
 * E.g. 0x0fe6 -> 0x3e6 + 2 = 1000 -> 100 kHz, 0x07f3 (slow) -> 500 -> 2 kHz.
 *
 * These values were taken from USB captures of the vendor software and
 * verified on hardware (see commit "Use correct value for 5MHz sample
 * rate"). They apply to the original MSO-19 and the MSO-19.2 (gray label).
 */
static const struct rate_map rate_map_100mhz[] = {
	{ SR_MHZ(200), 0x0205, 0 },
	{ SR_MHZ(100), 0x0105, 0 },
	{ SR_MHZ(50),  0x0005, 0 },
	{ SR_MHZ(20),  0x0303, 0 },
	{ SR_MHZ(10),  0x0308, 0 },
	{ SR_MHZ(5),   0x0312, 0 },
	{ SR_MHZ(2),   0x0330, 0 },
	{ SR_MHZ(1),   0x0362, 0 },
	{ SR_KHZ(500), 0x03c6, 0 },
	{ SR_KHZ(200), 0x07f2, 0 },
	{ SR_KHZ(100), 0x0fe6, 0 },
	{ SR_KHZ(50),  0x1fce, 0 },
	{ SR_KHZ(20),  0x4f86, 0 },
	{ SR_KHZ(10),  0x9f0e, 0 },
	{ SR_KHZ(5),   0x03c7, BIT_CTL2_SLOWMODE },
	{ SR_KHZ(2),   0x07f3, BIT_CTL2_SLOWMODE },
	{ SR_KHZ(1),   0x0fe7, BIT_CTL2_SLOWMODE },
	{ SR_HZ(500),  0x1fcf, BIT_CTL2_SLOWMODE },
	{ SR_HZ(200),  0x4f87, BIT_CTL2_SLOWMODE },
	{ SR_HZ(100),  0x9f0f, BIT_CTL2_SLOWMODE },
};

/*
 * Clock divider settings for the MSO-19.3 (blue label), taken verbatim from
 * CalcRateMSBLSB() in Link Instruments' mso19fcgi (PiMSO19) reference code.
 * Divisors follow ((CLKRATE1 >> 2) << 8 | CLKRATE2) + 2 off a 200 MHz base
 * clock (and a 2 MHz base clock when BIT_CTL2_SLOWMODE is set), even though
 * the trailing source comments in mso19fcgi still show the older 100 MHz
 * divisors. The 200 MSa/s setting (0x0205) is identical in both tables, and
 * 100 Hz is not available (commented out in mso19fcgi).
 *
 * NOTE: Which hardware revision mso19fcgi targets is not explicitly stated in
 * its source, so selecting this table for MSO-19.3 (blue label) is based on
 * revision chronology and has not yet been verified on MSO-19.3 hardware.
 */
static const struct rate_map rate_map_200mhz[] = {
	{ SR_MHZ(200), 0x0205, 0 },
	{ SR_MHZ(100), 0x0103, 0 },
	{ SR_MHZ(50),  0x0302, 0 },
	{ SR_MHZ(20),  0x0308, 0 },
	{ SR_MHZ(10),  0x0312, 0 },
	{ SR_MHZ(5),   0x0326, 0 },
	{ SR_MHZ(2),   0x0362, 0 },
	{ SR_MHZ(1),   0x03c6, 0 },
	{ SR_KHZ(500), 0x078e, 0 },
	{ SR_KHZ(200), 0x0fe6, 0 },
	{ SR_KHZ(100), 0x1fce, 0 },
	{ SR_KHZ(50),  0x3f9e, 0 },
	{ SR_KHZ(20),  0x9f0e, 0 },
	{ SR_KHZ(10),  0x03c6, BIT_CTL2_SLOWMODE },
	{ SR_KHZ(5),   0x078e, BIT_CTL2_SLOWMODE },
	{ SR_KHZ(2),   0x0fe6, BIT_CTL2_SLOWMODE },
	{ SR_KHZ(1),   0x1fce, BIT_CTL2_SLOWMODE },
	{ SR_HZ(500),  0x3f9e, BIT_CTL2_SLOWMODE },
	{ SR_HZ(200),  0x9f0e, BIT_CTL2_SLOWMODE },
};

#define MSO_MAX_RATES	MAX(ARRAY_SIZE(rate_map_100mhz), \
				ARRAY_SIZE(rate_map_200mhz))

#define MSO_BCD_MSO19_2		0x0320
#define MSO_BCD_MSO19_3		0x0330

/*
 * Select the hardware generation and its clock divider table.
 *
 * Detection order:
 *  1. iProduct containing "REV_03" or "19.3" -> MSO-19.3 (from a comment
 *     preserved from the vendor application in the original driver).
 *  2. USB bcdDevice (CP2103 device release number):
 *       < 3.20 -> MSO-19, 3.2x -> MSO-19.2, >= 3.30 -> MSO-19.3.
 *     3.10 was observed on the sigrok wiki unit and 3.20 on a tested
 *     MSO-19.2. The 3.30 boundary for MSO-19.3 is an assumption.
 *  3. Unknown (no USB descriptor available) -> MSO-19.2.
 *
 * Returns the model name for the device instance.
 */
SR_PRIV const char *mso_select_hw_variant(struct dev_context *devc,
		const char *product, uint16_t bcd_device)
{
	const char *reason;

	devc->bcd_device = bcd_device;

	if (product && (strstr(product, "REV_03") || strstr(product, "19.3"))) {
		devc->hw_variant = MSO_HW_MSO19_3;
		reason = "iProduct";
	} else if (product &&
		   (strstr(product, "REV_02") || strstr(product, "19.2"))) {
		devc->hw_variant = MSO_HW_MSO19_2;
		reason = "iProduct";
	} else if (bcd_device >= MSO_BCD_MSO19_3) {
		devc->hw_variant = MSO_HW_MSO19_3;
		reason = "bcdDevice";
	} else if (bcd_device >= MSO_BCD_MSO19_2) {
		devc->hw_variant = MSO_HW_MSO19_2;
		reason = "bcdDevice";
	} else if (bcd_device != 0) {
		devc->hw_variant = MSO_HW_MSO19;
		reason = "bcdDevice";
	} else {
		devc->hw_variant = MSO_HW_MSO19_2;
		reason = "default (bcdDevice unavailable)";
	}

	if (devc->hw_variant == MSO_HW_MSO19_3) {
		devc->rate_table = rate_map_200mhz;
		devc->rate_table_len = ARRAY_SIZE(rate_map_200mhz);
		sr_warn("Detected MSO-19.3 (%s); using the 200 MHz base clock "
			"divider table, which is untested on MSO-19.3 "
			"hardware.", reason);
	} else {
		devc->rate_table = rate_map_100mhz;
		devc->rate_table_len = ARRAY_SIZE(rate_map_100mhz);
	}

	sr_dbg("Hardware variant %d selected by %s (bcdDevice=%x.%02x, "
	       "iProduct='%s').", devc->hw_variant, reason,
	       bcd_device >> 8, bcd_device & 0xff, product ? product : "");

	switch (devc->hw_variant) {
	case MSO_HW_MSO19:
		return "MSO-19";
	case MSO_HW_MSO19_3:
		return "MSO-19.3";
	case MSO_HW_MSO19_2:
	default:
		return "MSO-19.2";
	}
}

static void mso_get_rate_table(const struct dev_context *devc,
		const struct rate_map **table, size_t *len)
{
	if (devc && devc->rate_table) {
		*table = devc->rate_table;
		*len = devc->rate_table_len;
	} else {
		*table = rate_map_100mhz;
		*len = ARRAY_SIZE(rate_map_100mhz);
	}
}

static const struct rate_map *mso_find_rate(const struct dev_context *devc,
		uint64_t rate)
{
	const struct rate_map *table;
	size_t i, len;

	mso_get_rate_table(devc, &table, &len);
	for (i = 0; i < len; i++) {
		if (table[i].rate == rate)
			return &table[i];
	}

	return NULL;
}

SR_PRIV gboolean mso_rate_supported(const struct dev_context *devc,
		uint64_t rate)
{
	return mso_find_rate(devc, rate) != NULL;
}

SR_PRIV GVariant *mso_samplerates_list(const struct dev_context *devc)
{
	const struct rate_map *table;
	uint64_t rates[MSO_MAX_RATES];
	size_t i, len;

	mso_get_rate_table(devc, &table, &len);

	/* Present the rates in ascending order. */
	for (i = 0; i < len; i++)
		rates[i] = table[len - 1 - i].rate;

	return std_gvar_samplerates(rates, len);
}

SR_PRIV int mso_configure_rate(const struct sr_dev_inst *sdi, uint64_t rate)
{
	struct dev_context *devc;
	const struct rate_map *entry;
	uint16_t ops[3];
	int ret;

	devc = sdi->priv;

	entry = mso_find_rate(devc, rate);
	if (!entry) {
		sr_err("Unsupported samplerate %" PRIu64 " Hz.", rate);
		return SR_ERR_ARG;
	}

	devc->ctlbase2 = entry->slowmode;
	ops[0] = mso_bank_select(devc, 0);
	ops[1] = mso_trans(REG_CLKRATE1, (entry->val >> 8) & 0xff);
	ops[2] = mso_trans(REG_CLKRATE2, entry->val & 0xff);

	sr_dbg("Configuring samplerate %" PRIu64 " Hz (clkrate=0x%04x, "
	       "slowmode=0x%02x).", rate, entry->val, entry->slowmode);
	ret = mso_send_control_message(devc, ARRAY_AND_SIZE(ops));
	if (ret == SR_OK)
		devc->cur_rate = rate;

	return ret;
}

static int mso_validate_status(uint8_t val)
{
	uint8_t action;

	action = BITS_STATUS_ACTION(val);
	if (action == 0 || action > STATUS_DATA_READY || (val & 0xc0)) {
		sr_err("Invalid status byte 0x%02x.", val);
		return SR_ERR_DATA;
	}

	return SR_OK;
}

SR_PRIV int mso_request_status(struct dev_context *devc)
{
	uint16_t ops[1];

	ops[0] = mso_trans(REG_STATUS, 0);

	sr_spew("Requesting trigger status.");
	return mso_send_control_message(devc, ARRAY_AND_SIZE(ops));
}

SR_PRIV int mso_read_status(struct dev_context *devc, uint8_t *status)
{
	uint8_t buf;
	int ret;

	ret = mso_request_status(devc);
	if (!status || ret != SR_OK)
		return ret;

	buf = 0;
	ret = mso_transport_read_blocking(devc, &buf, 1, MSO_SERIAL_TIMEOUT_MS);
	if (ret < 0) {
		sr_err("Failed to read status byte (%d).", ret);
		return SR_ERR_IO;
	}
	if (ret == 0) {
		sr_err("Timed out waiting for status byte.");
		return SR_ERR_TIMEOUT;
	}

	ret = mso_validate_status(buf);
	if (ret == SR_OK) {
		*status = buf;
		sr_dbg("Status is 0x%02x.", *status);
	}

	return ret;
}

static int mso_recover_frame(const struct sr_dev_inst *sdi)
{
	struct dev_context *devc;
	int ret;

	devc = sdi->priv;
	mso_transport_flush(devc);
	ret = mso_reset_fsm(sdi);
	if (ret != SR_OK)
		return ret;
	mso_transport_flush(devc);

	return mso_start_frame(sdi);
}

static void mso_emit_frame(const struct sr_dev_inst *sdi)
{
	struct dev_context *devc;
	struct sr_datafeed_packet packet;
	struct sr_datafeed_logic logic;
	struct sr_datafeed_analog analog;
	struct sr_analog_encoding encoding;
	struct sr_analog_meaning meaning;
	struct sr_analog_spec spec;
	uint8_t logic_out[MSO_NUM_SAMPLES];
	float analog_out[MSO_NUM_SAMPLES];
	uint64_t remaining, eff_limit_frames;
	gboolean samples_done, frames_done, clipped;
	double vbit;
	uint16_t raw_adc;
	int i, samples_to_send, trigger_sample, pre_samples, post_samples;

	devc = sdi->priv;
	vbit = mso_active_vbit(devc);
	clipped = FALSE;

	for (i = 0; i < MSO_NUM_SAMPLES; i++) {
		raw_adc = (devc->buffer[i * 3] & 0x3f) |
			((uint16_t)(devc->buffer[i * 3 + 1] & 0x0f) << 6);
		if (raw_adc <= MSO_ADC_CLIP_LOW || raw_adc >= MSO_ADC_CLIP_HIGH)
			clipped = TRUE;
		analog_out[i] = (float)(((512.0 - (double)raw_adc) * vbit *
			(double)devc->dso_probe_factor) -
			devc->dso_offset_adjusted);
		logic_out[i] = ((devc->buffer[i * 3 + 1] & 0x30) >> 4) |
			((devc->buffer[i * 3 + 2] & 0x3f) << 2);
	}

	if (devc->analog_enabled && clipped && devc->num_frames == 0) {
		sr_warn("Analog input reached ADC full-scale limit "
			"(1x window is [%.2f V, %.2f V] at offset %.2f V; "
			"adjust DSO offset, e.g. offset=-2.0 for 0..4 V, "
			"or use a 10x probe with probe_factor=10).",
			-2.0 * devc->dso_probe_factor - devc->dso_offset_adjusted,
			2.0 * devc->dso_probe_factor - devc->dso_offset_adjusted,
			devc->dso_offset);
	}

	samples_to_send = MSO_NUM_SAMPLES;
	if (devc->limit_samples > 0 && devc->limit_samples > devc->num_samples) {
		remaining = devc->limit_samples - devc->num_samples;
		if (remaining < (uint64_t)samples_to_send)
			samples_to_send = (int)remaining;
	}

	if (!devc->use_trigger || (devc->ctltrig_pos & TRIG_POS_IS_NEGATIVE)) {
		trigger_sample = -1;
		pre_samples = samples_to_send;
	} else {
		trigger_sample = devc->ctltrig_pos & TRIG_POS_VALUE_MASK;
		pre_samples = MIN(trigger_sample, samples_to_send);
	}
	post_samples = samples_to_send - pre_samples;

	memset(&logic, 0, sizeof(logic));
	logic.unitsize = sizeof(*logic_out);

	if (devc->analog_enabled) {
		sr_analog_init(&analog, &encoding, &meaning, &spec, 4);
		analog.meaning->channels =
			g_slist_append(NULL, devc->analog_channel);
		analog.meaning->mq = SR_MQ_VOLTAGE;
		analog.meaning->unit = SR_UNIT_VOLT;
		analog.meaning->mqflags = (devc->coupling[0] == 'D') ?
			SR_MQFLAG_DC : SR_MQFLAG_AC;
	}

	if (devc->limit_frames > 0)
		std_session_send_df_frame_begin(sdi);

	if (pre_samples > 0) {
		if (devc->logic_enabled) {
			packet.type = SR_DF_LOGIC;
			packet.payload = &logic;
			logic.length = pre_samples * sizeof(*logic_out);
			logic.data = logic_out;
			sr_session_send(sdi, &packet);
		}
		if (devc->analog_enabled) {
			packet.type = SR_DF_ANALOG;
			packet.payload = &analog;
			analog.num_samples = pre_samples;
			analog.data = analog_out;
			sr_session_send(sdi, &packet);
		}
	}

	if (trigger_sample >= 0 && trigger_sample < samples_to_send)
		std_session_send_df_trigger(sdi);

	if (post_samples > 0) {
		if (devc->logic_enabled) {
			packet.type = SR_DF_LOGIC;
			packet.payload = &logic;
			logic.length = post_samples * sizeof(*logic_out);
			logic.data = logic_out + pre_samples;
			sr_session_send(sdi, &packet);
		}
		if (devc->analog_enabled) {
			packet.type = SR_DF_ANALOG;
			packet.payload = &analog;
			analog.num_samples = post_samples;
			analog.data = analog_out + pre_samples;
			sr_session_send(sdi, &packet);
		}
	}

	if (devc->limit_frames > 0)
		std_session_send_df_frame_end(sdi);

	if (devc->analog_enabled)
		g_slist_free(analog.meaning->channels);

	devc->num_samples += samples_to_send;
	devc->num_frames++;

	samples_done = (devc->limit_samples > 0 &&
			devc->num_samples >= devc->limit_samples);
	eff_limit_frames = devc->limit_frames;
	if (devc->limit_samples == 0 && devc->limit_frames == 0)
		eff_limit_frames = 1;
	frames_done = (eff_limit_frames > 0 &&
		       devc->num_frames >= eff_limit_frames);

	if (samples_done || frames_done) {
		sr_dbg("Acquisition complete (%" PRIu64 " samples, %" PRIu64
		       " frames).", devc->num_samples, devc->num_frames);
		stop_acquisition(sdi);
		return;
	}

	if (mso_start_frame(sdi) != SR_OK) {
		sr_err("Failed to re-arm hardware for next frame.");
		stop_acquisition(sdi);
	}
}

SR_PRIV int mso_receive_data(int fd, int revents, void *cb_data)
{
	struct sr_dev_inst *sdi;
	struct dev_context *devc;
	uint8_t status_byte, action;
	uint16_t start_idx, i, skip;
	int64_t now_us;
	int n;

	(void)fd;

	sdi = cb_data;
	if (!sdi)
		return TRUE;

	devc = sdi->priv;
	if (!devc || !devc->acq_running)
		return TRUE;

	if (revents & (G_IO_ERR | G_IO_HUP)) {
		sr_err("Serial port error/hangup during acquisition.");
		stop_acquisition(sdi);
		return TRUE;
	}

	now_us = g_get_monotonic_time();

	if (!devc->reading_buffer) {
		if ((revents & G_IO_IN) ||
		    (mso_is_usb(devc) && devc->status_pending)) {
			n = mso_transport_read_nonblocking(devc,
					&status_byte, 1);
			if (n < 0) {
				sr_err("Failed to read status byte (%d).", n);
				stop_acquisition(sdi);
				return TRUE;
			}
			if (n > 0) {
				devc->status_pending = FALSE;
				if ((status_byte & MSO_DATA_SYNC_BIT) ||
				    mso_validate_status(status_byte) != SR_OK) {
					sr_warn("Unexpected byte 0x%02x while "
						"polling status; flushing and "
						"retrying.", status_byte);
					mso_transport_flush(devc);
					return TRUE;
				}

				devc->status = status_byte;
				action = BITS_STATUS_ACTION(status_byte);
				if (action == STATUS_DATA_READY) {
					devc->reading_buffer = TRUE;
					devc->buffer_n = 0;
					devc->frame_start_us = now_us;
					if (mso_read_buffer(sdi) != SR_OK)
						stop_acquisition(sdi);
				} else if (!devc->use_trigger &&
					   action == STATUS_TRIGGER_WAIT) {
					if (mso_force_capture(sdi) != SR_OK ||
					    mso_request_status(devc) != SR_OK) {
						stop_acquisition(sdi);
						return TRUE;
					}
					devc->status_pending = TRUE;
					devc->frame_start_us = now_us;
				}
				return TRUE;
			}
		}

		/* Periodic timer wakeup: poll trigger status if due. */
		if (!devc->status_pending ||
		    (now_us - devc->frame_start_us) > MSO_STATUS_RETRY_US) {
			if (mso_request_status(devc) != SR_OK) {
				stop_acquisition(sdi);
				return TRUE;
			}
			devc->status_pending = TRUE;
			devc->frame_start_us = now_us;
		}
		return TRUE;
	}

	/* Reading 3,072-byte sample frame. */
	if ((revents & G_IO_IN) || mso_is_usb(devc)) {
		start_idx = devc->buffer_n;
		n = mso_transport_read_nonblocking(devc,
				devc->buffer + devc->buffer_n,
				MSO_FRAME_BYTES - devc->buffer_n);
		if (n < 0) {
			sr_err("Failed to read sample buffer (%d).", n);
			stop_acquisition(sdi);
			return TRUE;
		}
		devc->buffer_n += (uint16_t)n;

		/* Skip any late in-flight status bytes preceding the frame. */
		if (start_idx == 0 && devc->buffer_n > 0) {
			skip = 0;
			while (skip < devc->buffer_n &&
			       !(devc->buffer[skip] & MSO_DATA_SYNC_BIT))
				skip++;
			if (skip > 0) {
				devc->buffer_n -= skip;
				if (devc->buffer_n > 0)
					memmove(devc->buffer,
						devc->buffer + skip,
						devc->buffer_n);
			}
		}

		/* Every byte of the 3,072-byte data frame must set bit 6. */
		for (i = start_idx; i < devc->buffer_n; i++) {
			if (!(devc->buffer[i] & MSO_DATA_SYNC_BIT) ||
			    (devc->buffer[i] & 0x80)) {
				sr_warn("Corrupted sample frame at byte %u "
					"(0x%02x); discarding and re-arming.",
					i, devc->buffer[i]);
				if (mso_recover_frame(sdi) != SR_OK)
					stop_acquisition(sdi);
				return TRUE;
			}
		}

		if (devc->buffer_n >= MSO_FRAME_BYTES) {
			devc->reading_buffer = FALSE;
			devc->buffer_n = 0;
			mso_emit_frame(sdi);
			return TRUE;
		}
	}

	if ((now_us - devc->frame_start_us) > MSO_FRAME_TIMEOUT_US) {
		sr_warn("Timed out receiving sample frame (%u/%u bytes); "
			"discarding and re-arming.",
			devc->buffer_n, MSO_FRAME_BYTES);
		if (mso_recover_frame(sdi) != SR_OK)
			stop_acquisition(sdi);
	}

	return TRUE;
}

SR_PRIV int mso_configure_channels(const struct sr_dev_inst *sdi)
{
	struct dev_context *devc;
	struct sr_channel *ch;
	struct sr_trigger *trigger;
	struct sr_trigger_stage *stage;
	struct sr_trigger_match *match;
	gboolean has_analog_trig, has_logic_trig;
	unsigned int logic_edge_count;
	uint8_t channel_bit;
	GSList *l, *m;

	devc = sdi->priv;

	devc->logic_enabled = FALSE;
	devc->analog_enabled = FALSE;
	for (l = sdi->channels; l; l = l->next) {
		ch = l->data;
		if (!ch->enabled)
			continue;
		if (ch->type == SR_CHANNEL_LOGIC)
			devc->logic_enabled = TRUE;
		else if (ch->type == SR_CHANNEL_ANALOG)
			devc->analog_enabled = TRUE;
	}
	if (!devc->logic_enabled && !devc->analog_enabled) {
		sr_err("No channels enabled.");
		return SR_ERR;
	}

	/*
	 * Initialize effective per-run trigger parameters from user-configured
	 * options so session triggers (-t) do not overwrite config_get() state.
	 */
	devc->la_trigger_mask = LA_TRIGGER_MASK_IGNORE_ALL;
	devc->la_trigger = 0x00;
	devc->eff_dso_trigger_slope = devc->dso_trigger_slope;
	devc->eff_la_trigger_slope = devc->la_trigger_slope;

	if (devc->trigger_source == TRIGGER_SOURCE_AUTO) {
		devc->use_trigger = FALSE;
		devc->eff_trigger_source = TRIGGER_SOURCE_DSO;
	} else {
		devc->use_trigger = TRUE;
		devc->eff_trigger_source = devc->trigger_source;
	}

	trigger = sr_session_trigger_get(sdi->session);
	if (!trigger || !trigger->stages)
		return SR_OK;

	if (g_slist_length(trigger->stages) > 1) {
		sr_err("This device only supports a single trigger stage.");
		return SR_ERR_ARG;
	}

	has_analog_trig = FALSE;
	has_logic_trig = FALSE;
	logic_edge_count = 0;

	stage = trigger->stages->data;
	for (m = stage->matches; m; m = m->next) {
		match = m->data;
		if (!match->channel->enabled)
			continue;

		if (match->channel->type == SR_CHANNEL_ANALOG) {
			if (has_logic_trig) {
				sr_err("Cannot trigger on analog and digital "
				       "channels simultaneously.");
				return SR_ERR_ARG;
			}
			switch (match->match) {
			case SR_TRIGGER_RISING:
				devc->eff_dso_trigger_slope =
					TRIGGER_SLOPE_RISING;
				break;
			case SR_TRIGGER_FALLING:
				devc->eff_dso_trigger_slope =
					TRIGGER_SLOPE_FALLING;
				break;
			default:
				sr_err("Unsupported analog trigger match %d.",
				       match->match);
				return SR_ERR_ARG;
			}
			has_analog_trig = TRUE;
		} else if (match->channel->type == SR_CHANNEL_LOGIC) {
			if (has_analog_trig) {
				sr_err("Cannot trigger on analog and digital "
				       "channels simultaneously.");
				return SR_ERR_ARG;
			}
			if (match->channel->index < 0 ||
			    match->channel->index >= MSO_NUM_LOGIC_CHANNELS)
				return SR_ERR_ARG;

			channel_bit = 1U << match->channel->index;
			devc->la_trigger_mask &= ~channel_bit;

			switch (match->match) {
			case SR_TRIGGER_ZERO:
				devc->la_trigger &= ~channel_bit;
				break;
			case SR_TRIGGER_ONE:
				devc->la_trigger |= channel_bit;
				break;
			case SR_TRIGGER_RISING:
				logic_edge_count++;
				devc->la_trigger |= channel_bit;
				devc->eff_la_trigger_slope = TRIGGER_SLOPE_F_T;
				break;
			case SR_TRIGGER_FALLING:
				logic_edge_count++;
				devc->la_trigger &= ~channel_bit;
				devc->eff_la_trigger_slope = TRIGGER_SLOPE_F_T;
				break;
			default:
				sr_err("Unsupported digital trigger match %d.",
				       match->match);
				return SR_ERR_ARG;
			}
			has_logic_trig = TRUE;
		}
	}

	if (logic_edge_count > 1) {
		sr_err("Only one digital channel edge trigger is supported.");
		return SR_ERR_ARG;
	}

	if (has_analog_trig) {
		devc->use_trigger = TRUE;
		devc->eff_trigger_source = TRIGGER_SOURCE_DSO;
	} else if (has_logic_trig) {
		devc->use_trigger = TRUE;
		devc->eff_trigger_source = TRIGGER_SOURCE_LA;
		devc->eff_la_trigger_slope = TRIGGER_SLOPE_F_T;
	}

	return SR_OK;
}
