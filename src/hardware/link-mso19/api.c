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

static const uint32_t scanopts[] = {
	SR_CONF_CONN,
	SR_CONF_SERIALCOMM,
};

static const uint32_t drvopts[] = {
	SR_CONF_OSCILLOSCOPE,
	SR_CONF_LOGIC_ANALYZER,
};

static const uint32_t devopts[] = {
	SR_CONF_CONN | SR_CONF_GET,
	SR_CONF_LIMIT_SAMPLES | SR_CONF_GET | SR_CONF_SET,
	SR_CONF_LIMIT_FRAMES | SR_CONF_GET | SR_CONF_SET,
	SR_CONF_SAMPLERATE | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
	SR_CONF_TRIGGER_SOURCE | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
	SR_CONF_TRIGGER_LEVEL | SR_CONF_GET | SR_CONF_SET,
	SR_CONF_TRIGGER_MATCH | SR_CONF_LIST,
	SR_CONF_CAPTURE_RATIO | SR_CONF_GET | SR_CONF_SET,
	SR_CONF_HORIZ_TRIGGERPOS | SR_CONF_GET | SR_CONF_SET,
};

static const uint32_t devopts_cg_analog[] = {
	SR_CONF_NUM_VDIV | SR_CONF_GET,
	SR_CONF_VDIV | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
	SR_CONF_COUPLING | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
	SR_CONF_TRIGGER_SLOPE | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
	SR_CONF_TRIGGER_LEVEL | SR_CONF_GET | SR_CONF_SET,
	SR_CONF_PROBE_FACTOR | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
	SR_CONF_OFFSET | SR_CONF_GET | SR_CONF_SET,
};

static const uint32_t devopts_cg_digital[] = {
	SR_CONF_TRIGGER_SLOPE | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
	SR_CONF_LOGIC_THRESHOLD | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
};

static const char *coupling[] = {
	"DC", "AC",
};

static const uint64_t probe_factors[] = {
	1, 10, 100,
};

/*
 * Supported vertical display scales (5 mV/div .. 500 mV/div at 1x, up to
 * 5 V/div at 10x, 8 vertical divisions). The MSO-19 has a fixed-gain ADC
 * front-end, so changing V/div updates frontend display scaling without
 * altering the calibrated physical voltage values in SR_DF_ANALOG.
 */
static const uint64_t vdivs[][2] = {
	{ 5, 1000 },
	{ 10, 1000 },
	{ 20, 1000 },
	{ 50, 1000 },
	{ 100, 1000 },
	{ 200, 1000 },
	{ 500, 1000 },
	{ 1, 1 },
	{ 2, 1 },
	{ 5, 1 },
};

#define MSO_DEFAULT_VDIV_IDX 6 /* 500 mV/div */

static const char *trigger_sources[] = {
	"AUTO", "DSO", "LA",
};

static const char *dso_trigger_slopes[] = {
	"Rising", "Falling",
};

static const char *la_trigger_slopes[] = {
	"F->T", "T->F",
};

static const int32_t trigger_matches[] = {
	SR_TRIGGER_ZERO,
	SR_TRIGGER_ONE,
	SR_TRIGGER_RISING,
	SR_TRIGGER_FALLING,
};

static const char *logic_thresholds[] = {
	"1.2V Logic",
	"1.5V Logic",
	"1.8V Logic",
	"2.5V Logic",
	"3.0V Logic",
	"3.3V/5.0V Logic",
};

/* Values taken from USB wireshark capture */
static const uint16_t logic_threshold_values[] = {
	0x600,
	0x770,
	0x8ff,
	0xc70,
	0xeff,
	0xfff,
};

/* This function needs to be in api.c because we use the API indices
 * TRIGGER_SOURCE_* and TRIGGER_SLOPE_* to determine how to set the
 * trigger_register bits. */
SR_PRIV uint8_t mso_calc_trigger_register(struct dev_context *devc,
		uint16_t threshold_value)
{
	uint8_t source_bits, trig_out_bits, edge_bit, thresh_msb;

	trig_out_bits = TRIG_OUT_TRIGGER;
	source_bits = TRIG_SRC_DSO;
	edge_bit = TRIG_EDGE_RISING;
	thresh_msb = (threshold_value >> 8) & TRIG_THRESH_MSB_MASK;

	switch (devc->eff_trigger_source) {
	case TRIGGER_SOURCE_AUTO:
	case TRIGGER_SOURCE_DSO:
		source_bits = TRIG_SRC_DSO;
		switch (devc->eff_dso_trigger_slope) {
		case TRIGGER_SLOPE_RISING:
			edge_bit = TRIG_EDGE_RISING;
			break;
		case TRIGGER_SLOPE_FALLING:
			edge_bit = TRIG_EDGE_FALLING;
			break;
		}
		break;
	case TRIGGER_SOURCE_LA:
		source_bits = TRIG_SRC_LA;
		switch (devc->eff_la_trigger_slope) {
		case TRIGGER_SLOPE_F_T:
			edge_bit = TRIG_EDGE_F_T;
			break;
		case TRIGGER_SLOPE_T_F:
			edge_bit = TRIG_EDGE_T_F;
			break;
		}
		break;
	}

	return source_bits | trig_out_bits | edge_bit | thresh_msb;
}

static void mso_set_trigger_level(struct dev_context *devc,
		double trigger_level)
{
	double voltage_range, max_level, min_level;

	voltage_range = 2.0 * devc->dso_probe_factor;
	max_level = voltage_range - devc->dso_offset_adjusted;
	min_level = -voltage_range - devc->dso_offset_adjusted;

	devc->dso_trigger_level = trigger_level;

	if (trigger_level < min_level)
		devc->dso_trigger_adjusted = min_level;
	else if (trigger_level > max_level)
		devc->dso_trigger_adjusted = max_level;
	else
		devc->dso_trigger_adjusted = trigger_level;

	if (trigger_level != devc->dso_trigger_adjusted)
		sr_info("Adjusted dso trigger level to %f", devc->dso_trigger_adjusted);
}

static void mso_set_trigger_pos(struct dev_context *devc, double trigger_pos)
{
	int pos;
	uint16_t sign_bit;

	devc->horiz_triggerpos = trigger_pos;

	pos = (int)round(devc->horiz_triggerpos * MSO_NUM_SAMPLES);
	sign_bit = TRIG_POS_IS_POSITIVE;
	if (pos < 0) {
		pos = -pos;
		sign_bit = TRIG_POS_IS_NEGATIVE;
		if (pos < (MSO_NUM_SAMPLES + 10)) {
			/*
			 * Vendor software disallows these holdoff values, but
			 * they sometimes work; warn about stability.
			 */
			sr_warn("Trigger holdoff > -1.011 may be unstable %f", devc->horiz_triggerpos);
		}
	} else if (pos >= MSO_NUM_SAMPLES) {
		pos = MSO_NUM_SAMPLES - 1;
	} else if (pos < 10) {
		/*
		 * Vendor software never runs trigger position < 10; it may
		 * fail to trigger reliably below 10 samples.
		 */
		sr_warn("Trigger position < .01 may be unstable %f", devc->horiz_triggerpos);
	}
	devc->ctltrig_pos = pos & TRIG_POS_VALUE_MASK;
	if (devc->ctltrig_pos)
		devc->ctltrig_pos |= sign_bit;
}

static void mso_set_offset_value(struct dev_context *devc, double offset)
{
	double scaled_value, limited_value, offset_vbit;
	uint16_t dac_center;
	int value;

	dac_center = mso_active_dac_offset(devc);
	offset_vbit = mso_active_offset_vbit(devc);

	devc->dso_offset = offset;
	scaled_value = devc->dso_offset / (double)devc->dso_probe_factor;
	limited_value = MIN(2.0, MAX(-2.0, scaled_value));
	value = (int)round((double)dac_center - (limited_value / offset_vbit));
	value = MIN(DAC_DSO_VALUE_MASK, MAX(0, value));
	devc->dso_offset_value = value;
	devc->dso_offset_adjusted = ((int)dac_center - value) *
		(double)devc->dso_probe_factor * offset_vbit;
	if (limited_value != scaled_value)
		sr_info("Adjusted dso offset to %f", devc->dso_offset_adjusted);

	/* Offset affects trigger level bounds and raw comparator code. */
	mso_set_trigger_level(devc, devc->dso_trigger_level);
}

static int mso_probe_handshake(struct sr_dev_inst *sdi)
{
	struct dev_context *devc;
	int ret;

	devc = sdi->priv;

	if (mso_transport_open(sdi) != SR_OK)
		return SR_ERR;

	mso_transport_flush(devc);
	ret = mso_reset_adc(sdi);
	if (ret == SR_OK) {
		mso_transport_flush(devc);
		ret = mso_read_status(devc, &devc->status);
	}
	mso_transport_close(sdi);

	return ret;
}

/*
 * Read the USB bcdDevice (device release number) of the CP2103 behind a
 * serial port. libserialport does not expose it, so look the device up via
 * libusb: prefer an exact USB bus/address match (Linux), and fall back to an
 * unambiguous bcdDevice from cached hub descriptors whenever bus/address is
 * unavailable (macOS) or uses different numbering (Windows, where
 * libserialport adds +1 to DeviceAddress vs. libusb). Returns 0 if
 * unavailable or ambiguous.
 */
static uint16_t mso_read_bcd_device(struct sr_context *ctx,
		const struct sp_port *port)
{
#ifdef HAVE_LIBUSB_1_0
	libusb_device **devlist;
	struct libusb_device_descriptor des;
	ssize_t i, n;
	int bus, address;
	gboolean have_bus_addr, ambiguous;
	uint16_t bcd, fallback_bcd;

	if (!ctx || !ctx->libusb_ctx || !port)
		return 0;

	have_bus_addr = (sp_get_port_usb_bus_address(port, &bus, &address) ==
			 SP_OK);

	n = libusb_get_device_list(ctx->libusb_ctx, &devlist);
	if (n < 0)
		return 0;

	bcd = 0;
	fallback_bcd = 0;
	ambiguous = FALSE;

	for (i = 0; i < n; i++) {
		if (libusb_get_device_descriptor(devlist[i], &des) != 0 ||
		    des.idVendor != USB_VENDOR || des.idProduct != USB_PRODUCT)
			continue;

		if (have_bus_addr &&
		    libusb_get_bus_number(devlist[i]) == bus &&
		    libusb_get_device_address(devlist[i]) == address) {
			bcd = des.bcdDevice;
			break;
		}

		if (fallback_bcd == 0)
			fallback_bcd = des.bcdDevice;
		else if (fallback_bcd != des.bcdDevice)
			ambiguous = TRUE;
	}
	libusb_free_device_list(devlist, 1);

	if (bcd == 0 && !ambiguous)
		bcd = fallback_bcd;

	return bcd;
#else
	(void)ctx;
	(void)port;

	return 0;
#endif
}

static struct sr_dev_inst *mso_init_dev_inst(struct dev_context *devc,
		const char *product, const char *serial_num,
		uint16_t bcd_device, const char *conn_label)
{
	struct sr_dev_inst *sdi;
	struct sr_channel_group *cg;
	const char *model;
	unsigned int i;
	char channel_name[8];

	/*
	 * MSO-19 stores factory calibration and hardware revision in the USB
	 * iSerial string descriptor. Fall back to nominal defaults when
	 * iSerial is unavailable (e.g., PTY or serial forwarder).
	 */
	if (!serial_num || mso_parse_serial(serial_num, product, devc) != SR_OK) {
		sr_warn("Could not read MSO-19 calibration from USB iSerial "
			"on %s (%s); using default calibration constants.",
			conn_label, serial_num ? serial_num : "unavailable");
		mso_apply_default_calibration(devc);
	}

	/* Must precede any samplerate setup: selects the divider table. */
	model = mso_select_hw_variant(devc, product, bcd_device);

	devc->ctlbase1 = BIT_CTL1_ADC_ENABLE;
	devc->trigger_source = TRIGGER_SOURCE_AUTO;
	devc->dso_trigger_slope = TRIGGER_SLOPE_RISING;
	devc->la_trigger_slope = TRIGGER_SLOPE_F_T;
	devc->capture_ratio = 50;
	mso_set_trigger_pos(devc, 0.5);
	devc->coupling = coupling[0];
	devc->cur_rate = SR_MHZ(1);
	devc->dso_probe_factor = 1;
	devc->vdiv_idx = MSO_DEFAULT_VDIV_IDX;
	devc->limit_samples = 0;
	devc->limit_frames = 0;
	devc->logic_threshold = ARRAY_SIZE(logic_thresholds) - 1;
	devc->logic_threshold_value = logic_threshold_values[devc->logic_threshold];
	mso_set_offset_value(devc, 0.0);

	devc->protocol_trigger.spimode = 0;
	for (i = 0; i < ARRAY_SIZE(devc->protocol_trigger.word); i++) {
		devc->protocol_trigger.word[i] = 0;
		devc->protocol_trigger.mask[i] = 0xff;
	}

	sdi = g_malloc0(sizeof(*sdi));
	sdi->status = SR_ST_INACTIVE;
	sdi->vendor = g_strdup("Link Instruments");
	sdi->model = g_strdup(model);
	if (devc->have_calibration) {
		sdi->version = g_strdup_printf("r%u", devc->hwrev);
		sdi->serial_num = g_strdup_printf("%06u", devc->unit_serial);
	} else if (serial_num) {
		sdi->serial_num = g_strdup(serial_num);
	}
	sdi->connection_id = g_strdup(conn_label);
	sdi->priv = devc;

	cg = sr_channel_group_new(sdi, "LA", NULL);
	for (i = 0; i < MSO_NUM_LOGIC_CHANNELS; i++) {
		g_snprintf(channel_name, sizeof(channel_name), "D%u", i);
		cg->channels = g_slist_append(cg->channels,
				sr_channel_new(sdi, i, SR_CHANNEL_LOGIC, TRUE,
					channel_name));
	}
	devc->cg_logic = cg;

	cg = sr_channel_group_new(sdi, "DSO", NULL);
	devc->analog_channel = sr_channel_new(sdi, MSO_ANALOG_CHANNEL_INDEX,
			SR_CHANNEL_ANALOG, TRUE, "A0");
	cg->channels = g_slist_append(cg->channels, devc->analog_channel);
	devc->cg_analog = cg;

	return sdi;
}

static GSList *scan_probe_port(struct sr_context *ctx, GSList *devices,
		const char *port_name, const char *serialcomm,
		gboolean explicit_conn)
{
	struct sp_port *port;
	int usb_vid, usb_pid;
	gboolean usb_matched;
	char *product, *serial_num;
	const char *tmp;
	uint16_t bcd_device;
	struct dev_context *devc;
	struct sr_dev_inst *sdi;

	port = NULL;
	usb_matched = FALSE;
	product = NULL;
	serial_num = NULL;
	bcd_device = 0;

	if (g_ascii_strncasecmp(port_name, "tcp-raw", 7) != 0 &&
	    sp_get_port_by_name(port_name, &port) == SP_OK) {
		if (sp_get_port_transport(port) == SP_TRANSPORT_USB &&
		    sp_get_port_usb_vid_pid(port, &usb_vid, &usb_pid) == SP_OK) {
			if (usb_vid == USB_VENDOR && usb_pid == USB_PRODUCT) {
				usb_matched = TRUE;
			} else if (!explicit_conn) {
				sp_free_port(port);
				return devices;
			} else {
				sr_warn("Port %s has USB VID:PID %04x:%04x "
					"(expected %04x:%04x); probing "
					"because conn= was specified.",
					port_name, usb_vid, usb_pid,
					USB_VENDOR, USB_PRODUCT);
			}
			tmp = sp_get_port_usb_product(port);
			if (tmp)
				product = g_strdup(tmp);
			tmp = sp_get_port_usb_serial(port);
			if (tmp)
				serial_num = g_strdup(tmp);
			bcd_device = mso_read_bcd_device(ctx, port);
		} else if (!explicit_conn) {
			sp_free_port(port);
			return devices;
		}
		sp_free_port(port);
	} else if (!explicit_conn) {
		return devices;
	}

	devc = g_malloc0(sizeof(*devc));
	devc->serial = sr_serial_dev_inst_new(port_name, serialcomm);

	sdi = mso_init_dev_inst(devc, product, serial_num, bcd_device,
			port_name);
	sdi->inst_type = SR_INST_SERIAL;
	sdi->conn = devc->serial;

	g_free(product);
	g_free(serial_num);

	/*
	 * When the port does not carry the MSO-19 USB VID:PID (for instance,
	 * an explicit PTY or serial forwarder), verify that an MSO-19 responds
	 * on the line before claiming the device.
	 */
	if (!usb_matched && mso_probe_handshake(sdi) != SR_OK) {
		sr_dbg("No MSO-19 response on %s.", port_name);
		sr_serial_dev_inst_free(devc->serial);
		g_free(devc);
		sdi->conn = NULL;
		sdi->priv = NULL;
		sr_dev_inst_free(sdi);
		return devices;
	}

	return g_slist_append(devices, sdi);
}

#ifdef HAVE_LIBUSB_1_0
static GSList *scan_probe_usb(struct sr_context *ctx, GSList *devices,
		const char *conn_spec)
{
	GSList *usb_devs, *l;
	struct sr_usb_dev_inst *usb;
	struct libusb_device_descriptor des;
	libusb_device *dev;
	char product_buf[128], serial_buf[128], conn_id[64];
	const char *product, *serial_num;
	uint16_t bcd_device;
	struct dev_context *devc;
	struct sr_dev_inst *sdi;

	if (!ctx || !ctx->libusb_ctx)
		return devices;

	usb_devs = sr_usb_find(ctx->libusb_ctx, conn_spec);
	for (l = usb_devs; l; l = l->next) {
		usb = l->data;
		product = NULL;
		serial_num = NULL;
		bcd_device = 0;

		if (sr_usb_open(ctx->libusb_ctx, usb) != SR_OK) {
			sr_dbg("Skipping unopenable USB device %u.%u.",
			       usb->bus, usb->address);
			sr_usb_dev_inst_free(usb);
			continue;
		}

		dev = libusb_get_device(usb->devhdl);
		if (!dev || libusb_get_device_descriptor(dev, &des) != 0 ||
		    des.idVendor != USB_VENDOR || des.idProduct != USB_PRODUCT) {
			sr_dbg("Skipping non-MSO-19 USB device %u.%u.",
			       usb->bus, usb->address);
			sr_usb_close(usb);
			sr_usb_dev_inst_free(usb);
			continue;
		}

		bcd_device = des.bcdDevice;
		if (des.iProduct &&
		    libusb_get_string_descriptor_ascii(
			usb->devhdl, des.iProduct,
			(unsigned char *)product_buf,
			sizeof(product_buf)) > 0)
			product = product_buf;
		if (des.iSerialNumber &&
		    libusb_get_string_descriptor_ascii(
			usb->devhdl, des.iSerialNumber,
			(unsigned char *)serial_buf,
			sizeof(serial_buf)) > 0)
			serial_num = serial_buf;
		sr_usb_close(usb);

		g_snprintf(conn_id, sizeof(conn_id), "usb/%u.%u",
			   usb->bus, usb->address);

		devc = g_malloc0(sizeof(*devc));
		devc->usb = usb;
		devc->sr_ctx = ctx;

		sdi = mso_init_dev_inst(devc, product, serial_num, bcd_device,
				conn_id);
		sdi->inst_type = SR_INST_USB;
		sdi->conn = usb;

		devices = g_slist_append(devices, sdi);
	}
	g_slist_free(usb_devs);

	return devices;
}
#endif

static GSList *scan(struct sr_dev_driver *di, GSList *options)
{
	GSList *devices, *usb_ports, *l;
	const char *conn, *serialcomm;
	struct sr_config *src;
	struct drv_context *drvc;
	struct sr_context *ctx;
#ifdef HAVE_LIBUSB_1_0
	const char *usb_spec;
	uint16_t vid, pid;
	uint8_t bus, addr;
#endif

	devices = NULL;
	conn = NULL;
	serialcomm = SERIALCOMM;
	drvc = di->context;
	ctx = drvc ? drvc->sr_ctx : NULL;

	for (l = options; l; l = l->next) {
		src = l->data;
		switch (src->key) {
		case SR_CONF_CONN:
			conn = g_variant_get_string(src->data, NULL);
			break;
		case SR_CONF_SERIALCOMM:
			serialcomm = g_variant_get_string(src->data, NULL);
			break;
		}
	}

	if (conn) {
#ifdef HAVE_LIBUSB_1_0
		usb_spec = conn;
		if (g_ascii_strncasecmp(conn, "usb/", 4) == 0)
			usb_spec = conn + 4;
		vid = pid = 0;
		bus = addr = 0;
		if (g_ascii_strncasecmp(conn, "tcp-raw", 7) != 0 &&
		    conn[0] != '/' &&
		    sr_usb_split_conn(usb_spec, &vid, &pid, &bus, &addr) == SR_OK &&
		    ((vid && pid) || (bus && addr))) {
			sr_info("Probing direct USB %s.", usb_spec);
			devices = scan_probe_usb(ctx, devices, usb_spec);
		} else {
			sr_info("Probing %s.", conn);
			devices = scan_probe_port(ctx, devices, conn,
					serialcomm, TRUE);
		}
#else
		sr_info("Probing %s.", conn);
		devices = scan_probe_port(ctx, devices, conn, serialcomm, TRUE);
#endif
	} else {
		usb_ports = sr_serial_find_usb(USB_VENDOR, USB_PRODUCT);
		for (l = usb_ports; l; l = l->next) {
			sr_info("Probing USB port %s.", (const char *)l->data);
			devices = scan_probe_port(ctx, devices, l->data,
					serialcomm, FALSE);
		}
		g_slist_free_full(usb_ports, g_free);
#ifdef HAVE_LIBUSB_1_0
		/*
		 * Fall back to direct libusb CP2103 access when no OS serial
		 * VCP port is bound to 3195:f190 (e.g. macOS).
		 */
		if (!devices) {
			sr_info("No serial port for %04x:%04x; probing direct "
				"USB.", USB_VENDOR, USB_PRODUCT);
			devices = scan_probe_usb(ctx, devices, "3195.f190");
		}
#endif
	}

	return std_scan_complete(di, devices);
}

static int dev_open(struct sr_dev_inst *sdi)
{
	int ret;
	struct dev_context *devc;

	devc = sdi->priv;

	if (mso_transport_open(sdi) != SR_OK)
		return SR_ERR;

	mso_transport_flush(devc);

	ret = mso_reset_adc(sdi);
	if (ret != SR_OK)
		goto error_close;

	mso_transport_flush(devc);

	ret = mso_read_status(devc, &devc->status);
	if (ret != SR_OK)
		goto error_close;

	ret = mso_reset_fsm(sdi);
	if (ret != SR_OK)
		goto error_close;

	return SR_OK;
error_close:
	mso_transport_close(sdi);
	return ret;
}

static int dev_close(struct sr_dev_inst *sdi)
{
	struct dev_context *devc;

	devc = sdi ? sdi->priv : NULL;
	if (devc && devc->acq_running)
		stop_acquisition(sdi);

	return mso_transport_close(sdi);
}

static int config_get(uint32_t key, GVariant **data,
	const struct sr_dev_inst *sdi, const struct sr_channel_group *cg)
{
	struct dev_context *devc;

	if (!sdi)
		return SR_ERR_ARG;

	devc = sdi->priv;

	switch (key) {
	case SR_CONF_CONN:
		if (cg)
			return SR_ERR_NA;
		if (!sdi->connection_id)
			return SR_ERR_NA;
		*data = g_variant_new_string(sdi->connection_id);
		break;
	case SR_CONF_SAMPLERATE:
		if (cg)
			return SR_ERR_NA;
		*data = g_variant_new_uint64(devc->cur_rate);
		break;
	case SR_CONF_LIMIT_SAMPLES:
		if (cg)
			return SR_ERR_NA;
		*data = g_variant_new_uint64(devc->limit_samples);
		break;
	case SR_CONF_LIMIT_FRAMES:
		if (cg)
			return SR_ERR_NA;
		*data = g_variant_new_uint64(devc->limit_frames);
		break;
	case SR_CONF_CAPTURE_RATIO:
		if (cg)
			return SR_ERR_NA;
		*data = g_variant_new_uint64(devc->capture_ratio);
		break;
	case SR_CONF_NUM_VDIV:
		if (!cg)
			return SR_ERR_CHANNEL_GROUP;
		if (!CG_IS_ANALOG(devc, cg))
			return SR_ERR_NA;
		*data = g_variant_new_int32(MSO_NUM_VDIV);
		break;
	case SR_CONF_VDIV:
		if (!cg)
			return SR_ERR_CHANNEL_GROUP;
		if (!CG_IS_ANALOG(devc, cg))
			return SR_ERR_NA;
		*data = std_gvar_tuple_u64(vdivs[devc->vdiv_idx][0],
				vdivs[devc->vdiv_idx][1]);
		break;
	case SR_CONF_COUPLING:
		if (!cg)
			return SR_ERR_CHANNEL_GROUP;
		if (!CG_IS_ANALOG(devc, cg))
			return SR_ERR_NA;
		*data = g_variant_new_string(devc->coupling);
		break;
	case SR_CONF_PROBE_FACTOR:
		if (!cg)
			return SR_ERR_CHANNEL_GROUP;
		if (!CG_IS_ANALOG(devc, cg))
			return SR_ERR_NA;
		*data = g_variant_new_uint64(devc->dso_probe_factor);
		break;
	case SR_CONF_TRIGGER_SOURCE:
		if (cg)
			return SR_ERR_NA;
		*data = g_variant_new_string(trigger_sources[devc->trigger_source]);
		break;
	case SR_CONF_TRIGGER_SLOPE:
		if (!cg)
			return SR_ERR_CHANNEL_GROUP;
		if (CG_IS_ANALOG(devc, cg))
			*data = g_variant_new_string(dso_trigger_slopes[devc->dso_trigger_slope]);
		else if (CG_IS_DIGITAL(devc, cg))
			*data = g_variant_new_string(la_trigger_slopes[devc->la_trigger_slope]);
		else
			return SR_ERR_NA;
		break;
	case SR_CONF_TRIGGER_LEVEL:
		if (cg && !CG_IS_ANALOG(devc, cg))
			return SR_ERR_NA;
		*data = g_variant_new_double(devc->dso_trigger_level);
		break;
	case SR_CONF_OFFSET:
		if (!cg)
			return SR_ERR_CHANNEL_GROUP;
		if (!CG_IS_ANALOG(devc, cg))
			return SR_ERR_NA;
		*data = g_variant_new_double(devc->dso_offset);
		break;
	case SR_CONF_HORIZ_TRIGGERPOS:
		if (cg)
			return SR_ERR_NA;
		*data = g_variant_new_double(devc->horiz_triggerpos);
		break;
	case SR_CONF_LOGIC_THRESHOLD:
		if (!cg)
			return SR_ERR_CHANNEL_GROUP;
		if (!CG_IS_DIGITAL(devc, cg))
			return SR_ERR_NA;
		*data = g_variant_new_string(logic_thresholds[devc->logic_threshold]);
		break;
	default:
		return SR_ERR_NA;
	}

	return SR_OK;
}

static int config_set(uint32_t key, GVariant *data,
	const struct sr_dev_inst *sdi, const struct sr_channel_group *cg)
{
	struct dev_context *devc;
	uint64_t tmp_u64;
	double pos;
	int idx;

	devc = sdi->priv;

	switch (key) {
	case SR_CONF_SAMPLERATE:
		if (cg)
			return SR_ERR_NA;
		tmp_u64 = g_variant_get_uint64(data);
		if (!mso_rate_supported(devc, tmp_u64)) {
			sr_err("Unsupported samplerate %" PRIu64 " Hz.", tmp_u64);
			return SR_ERR_ARG;
		}
		/* Programmed into the hardware at acquisition start. */
		devc->cur_rate = tmp_u64;
		/* 200 MSa/s has its own factory DAC/ADC calibration values. */
		mso_set_offset_value(devc, devc->dso_offset);
		break;
	case SR_CONF_LIMIT_SAMPLES:
		if (cg)
			return SR_ERR_NA;
		devc->limit_samples = g_variant_get_uint64(data);
		break;
	case SR_CONF_LIMIT_FRAMES:
		if (cg)
			return SR_ERR_NA;
		devc->limit_frames = g_variant_get_uint64(data);
		break;
	case SR_CONF_CAPTURE_RATIO:
		if (cg)
			return SR_ERR_NA;
		tmp_u64 = g_variant_get_uint64(data);
		if (tmp_u64 > 100)
			return SR_ERR_ARG;
		devc->capture_ratio = tmp_u64;
		mso_set_trigger_pos(devc, (double)tmp_u64 / 100.0);
		break;
	case SR_CONF_VDIV:
		if (!cg)
			return SR_ERR_CHANNEL_GROUP;
		if (!CG_IS_ANALOG(devc, cg))
			return SR_ERR_NA;
		idx = std_u64_tuple_idx(data, ARRAY_AND_SIZE(vdivs));
		if (idx < 0)
			return SR_ERR_ARG;
		devc->vdiv_idx = idx;
		break;
	case SR_CONF_TRIGGER_SOURCE:
		if (cg)
			return SR_ERR_NA;
		idx = std_str_idx(data, ARRAY_AND_SIZE(trigger_sources));
		if (idx < 0)
			return SR_ERR_ARG;
		devc->trigger_source = idx;
		break;
	case SR_CONF_TRIGGER_SLOPE:
		if (!cg)
			return SR_ERR_CHANNEL_GROUP;
		if (CG_IS_ANALOG(devc, cg)) {
			idx = std_str_idx(data, ARRAY_AND_SIZE(dso_trigger_slopes));
			if (idx < 0)
				return SR_ERR_ARG;
			devc->dso_trigger_slope = idx;
		} else if (CG_IS_DIGITAL(devc, cg)) {
			idx = std_str_idx(data, ARRAY_AND_SIZE(la_trigger_slopes));
			if (idx < 0)
				return SR_ERR_ARG;
			devc->la_trigger_slope = idx;
		} else {
			return SR_ERR_NA;
		}
		break;
	case SR_CONF_TRIGGER_LEVEL:
		if (cg && !CG_IS_ANALOG(devc, cg))
			return SR_ERR_NA;
		mso_set_trigger_level(devc, g_variant_get_double(data));
		break;
	case SR_CONF_OFFSET:
		if (!cg)
			return SR_ERR_CHANNEL_GROUP;
		if (!CG_IS_ANALOG(devc, cg))
			return SR_ERR_NA;
		mso_set_offset_value(devc, g_variant_get_double(data));
		break;
	case SR_CONF_HORIZ_TRIGGERPOS:
		if (cg)
			return SR_ERR_NA;
		pos = g_variant_get_double(data);
		/* Negative position equates to trigger holdoff. */
		if (pos < -10.0 || pos > 1.0) {
			sr_err("Trigger position (%f) should be between -10.0 and 1.0.", pos);
			return SR_ERR_ARG;
		}
		mso_set_trigger_pos(devc, pos);
		if (pos >= 0.0)
			devc->capture_ratio = (uint64_t)(pos * 100.0 + 0.5);
		else
			devc->capture_ratio = 0;
		break;
	case SR_CONF_COUPLING:
		if (!cg)
			return SR_ERR_CHANNEL_GROUP;
		if (!CG_IS_ANALOG(devc, cg))
			return SR_ERR_NA;
		idx = std_str_idx(data, ARRAY_AND_SIZE(coupling));
		if (idx < 0)
			return SR_ERR_ARG;
		devc->coupling = coupling[idx];
		break;
	case SR_CONF_PROBE_FACTOR:
		if (!cg)
			return SR_ERR_CHANNEL_GROUP;
		if (!CG_IS_ANALOG(devc, cg))
			return SR_ERR_NA;
		idx = std_u64_idx(data, ARRAY_AND_SIZE(probe_factors));
		if (idx < 0)
			return SR_ERR_ARG;
		devc->dso_probe_factor = probe_factors[idx];
		/* Probe factor affects offset and trigger level bounds. */
		mso_set_offset_value(devc, devc->dso_offset);
		break;
	case SR_CONF_LOGIC_THRESHOLD:
		if (!cg)
			return SR_ERR_CHANNEL_GROUP;
		if (!CG_IS_DIGITAL(devc, cg))
			return SR_ERR_NA;
		idx = std_str_idx(data, ARRAY_AND_SIZE(logic_thresholds));
		if (idx < 0)
			return SR_ERR_ARG;
		devc->logic_threshold = idx;
		devc->logic_threshold_value =
			logic_threshold_values[devc->logic_threshold];
		break;
	default:
		return SR_ERR_NA;
	}

	return SR_OK;
}

static int config_list(uint32_t key, GVariant **data,
	const struct sr_dev_inst *sdi, const struct sr_channel_group *cg)
{
	struct dev_context *devc;

	devc = sdi ? sdi->priv : NULL;
	if (cg && !devc)
		return SR_ERR_ARG;

	switch (key) {
	case SR_CONF_SCAN_OPTIONS:
		if (cg)
			return SR_ERR_NA;
		return STD_CONFIG_LIST(key, data, sdi, cg, scanopts, drvopts, devopts);
	case SR_CONF_DEVICE_OPTIONS:
		if (!cg)
			return STD_CONFIG_LIST(key, data, sdi, cg, scanopts, drvopts, devopts);
		else if (CG_IS_ANALOG(devc, cg))
			*data = std_gvar_array_u32(ARRAY_AND_SIZE(devopts_cg_analog));
		else if (CG_IS_DIGITAL(devc, cg))
			*data = std_gvar_array_u32(ARRAY_AND_SIZE(devopts_cg_digital));
		else
			return SR_ERR_NA;
		break;
	case SR_CONF_SAMPLERATE:
		if (cg)
			return SR_ERR_NA;
		*data = mso_samplerates_list(sdi ? sdi->priv : NULL);
		break;
	case SR_CONF_VDIV:
		if (!cg)
			return SR_ERR_CHANNEL_GROUP;
		if (!CG_IS_ANALOG(devc, cg))
			return SR_ERR_NA;
		*data = std_gvar_tuple_array(ARRAY_AND_SIZE(vdivs));
		break;
	case SR_CONF_PROBE_FACTOR:
		if (!cg)
			return SR_ERR_CHANNEL_GROUP;
		if (!CG_IS_ANALOG(devc, cg))
			return SR_ERR_NA;
		*data = std_gvar_array_u64(ARRAY_AND_SIZE(probe_factors));
		break;
	case SR_CONF_COUPLING:
		if (!cg)
			return SR_ERR_CHANNEL_GROUP;
		if (!CG_IS_ANALOG(devc, cg))
			return SR_ERR_NA;
		*data = g_variant_new_strv(ARRAY_AND_SIZE(coupling));
		break;
	case SR_CONF_TRIGGER_SOURCE:
		if (cg)
			return SR_ERR_NA;
		*data = g_variant_new_strv(ARRAY_AND_SIZE(trigger_sources));
		break;
	case SR_CONF_TRIGGER_SLOPE:
		if (!cg)
			return SR_ERR_CHANNEL_GROUP;
		if (CG_IS_ANALOG(devc, cg))
			*data = g_variant_new_strv(ARRAY_AND_SIZE(dso_trigger_slopes));
		else if (CG_IS_DIGITAL(devc, cg))
			*data = g_variant_new_strv(ARRAY_AND_SIZE(la_trigger_slopes));
		else
			return SR_ERR_NA;
		break;
	case SR_CONF_TRIGGER_MATCH:
		if (cg)
			return SR_ERR_NA;
		*data = std_gvar_array_i32(ARRAY_AND_SIZE(trigger_matches));
		break;
	case SR_CONF_LOGIC_THRESHOLD:
		if (!cg)
			return SR_ERR_CHANNEL_GROUP;
		if (!CG_IS_DIGITAL(devc, cg))
			return SR_ERR_NA;
		*data = g_variant_new_strv(ARRAY_AND_SIZE(logic_thresholds));
		break;
	default:
		return SR_ERR_NA;
	}

	return SR_OK;
}

static int dev_acquisition_start(const struct sr_dev_inst *sdi)
{
	struct dev_context *devc;
	int ret;

	devc = sdi->priv;
	if (devc->acq_running)
		return SR_ERR;

	devc->num_samples = 0;
	devc->num_frames = 0;
	devc->buffer_n = 0;
	devc->reading_buffer = FALSE;
	devc->status_pending = FALSE;

	mso_set_offset_value(devc, devc->dso_offset);

	ret = mso_configure_channels(sdi);
	if (ret != SR_OK) {
		sr_err("Failed to configure channels.");
		return ret;
	}

	mso_transport_flush(devc);

	if (devc->coupling[0] == 'D')
		devc->ctlbase1 |= BIT_CTL1_DC_COUPLING;
	else
		devc->ctlbase1 &= ~BIT_CTL1_DC_COUPLING;

	ret = mso_reset_fsm(sdi);
	if (ret != SR_OK)
		return ret;

	/*
	 * When switching into AC coupling, allow the 1 MOhm input AC coupling
	 * capacitor to discharge any prior DC bias before arming.
	 */
	if (devc->analog_enabled && devc->coupling[0] == 'A' &&
	    devc->hw_coupling != 'A')
		g_usleep(MSO_AC_SETTLE_US);
	devc->hw_coupling = devc->coupling[0];

	ret = mso_configure_rate(sdi, devc->cur_rate);
	if (ret != SR_OK)
		return ret;

	ret = mso_dac_out(sdi, DAC_SELECT_DSO | devc->dso_offset_value);
	if (ret != SR_OK)
		return ret;

	ret = mso_configure_threshold_level(sdi);
	if (ret != SR_OK)
		return ret;

	ret = mso_configure_trigger(sdi);
	if (ret != SR_OK)
		return ret;

	ret = mso_start_frame(sdi);
	if (ret != SR_OK)
		return ret;

	ret = mso_transport_source_add(sdi);
	if (ret != SR_OK) {
		(void)mso_reset_fsm(sdi);
		return ret;
	}

	devc->acq_running = TRUE;

	std_session_send_df_header(sdi);

	return SR_OK;
}

static int dev_acquisition_stop(struct sr_dev_inst *sdi)
{
	stop_acquisition(sdi);

	return SR_OK;
}

static struct sr_dev_driver link_mso19_driver_info = {
	.name = "link-mso19",
	.longname = "Link Instruments MSO-19",
	.api_version = 1,
	.init = std_init,
	.cleanup = std_cleanup,
	.scan = scan,
	.dev_list = std_dev_list,
	.dev_clear = std_dev_clear,
	.config_get = config_get,
	.config_set = config_set,
	.config_list = config_list,
	.dev_open = dev_open,
	.dev_close = dev_close,
	.dev_acquisition_start = dev_acquisition_start,
	.dev_acquisition_stop = dev_acquisition_stop,
	.context = NULL,
};
SR_REGISTER_DEV_DRIVER(link_mso19_driver_info);
