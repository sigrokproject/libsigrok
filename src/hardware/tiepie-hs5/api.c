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

static const uint32_t scanopts[] = {
	SR_CONF_CONN,
};

static const uint32_t drvopts[] = {
	SR_CONF_OSCILLOSCOPE,
};

static const uint32_t devopts[] = {
	SR_CONF_CONN | SR_CONF_GET,
	SR_CONF_SAMPLERATE | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
	SR_CONF_LIMIT_SAMPLES | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
	SR_CONF_LIMIT_FRAMES | SR_CONF_GET | SR_CONF_SET,
	SR_CONF_HORIZ_TRIGGERPOS | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
	SR_CONF_TRIGGER_SOURCE | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
	SR_CONF_TRIGGER_SLOPE | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
	SR_CONF_TRIGGER_LEVEL | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
	/* Built-in generator. */
	SR_CONF_ENABLED | SR_CONF_GET | SR_CONF_SET,
	SR_CONF_PATTERN_MODE | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
	SR_CONF_OUTPUT_FREQUENCY | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
	SR_CONF_AMPLITUDE | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
	SR_CONF_OFFSET | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
	SR_CONF_DUTY_CYCLE | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
};

static const uint32_t devopts_cg[] = {
	SR_CONF_VDIV | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
	SR_CONF_COUPLING | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
};

/* The range is the full scale (+/-); sigrok works in volts per division. */
#define DIVS_PER_RANGE		4

static const char *couplings[] = { "DC", "AC" };

static const char *trigger_slopes[] = {
	[SLOPE_RISING] = "r",
	[SLOPE_FALLING] = "f",
	[SLOPE_EITHER] = "e",
};

static const char *trigger_sources[] = { "none", "CH1", "CH2" };

/* rate = 100 MHz / (divider + 1); 500 kHz, 1 MHz and 2 MHz match the SDK. */
static const uint64_t samplerates[] = {
	SR_KHZ(1), SR_KHZ(2), SR_KHZ(5), SR_KHZ(10), SR_KHZ(20), SR_KHZ(50),
	SR_KHZ(100), SR_KHZ(200), SR_KHZ(500), SR_MHZ(1), SR_MHZ(2),
	SR_MHZ(5), SR_MHZ(10), SR_MHZ(20), SR_MHZ(25), SR_MHZ(50),
	SR_MHZ(100),
};

static const char *awg_waveforms[] = {
	[AWG_SINE] = "sine",
	[AWG_SQUARE] = "square",
	[AWG_TRIANGLE] = "triangle",
	[AWG_RAMP_UP] = "ramp-up",
	[AWG_RAMP_DOWN] = "ramp-down",
	[AWG_DC] = "dc",
	[AWG_NOISE] = "noise",
};

static const char *channel_names[NUM_CHANNELS] = { "CH1", "CH2" };

static struct sr_dev_inst *hs5_dev_new(libusb_device *dev,
	const char *connection_id)
{
	struct sr_dev_inst *sdi;
	struct sr_channel_group *cg;
	struct sr_channel *ch;
	struct dev_context *devc;
	unsigned int i;

	sdi = g_malloc0(sizeof(*sdi));
	sdi->status = SR_ST_INACTIVE;
	sdi->vendor = g_strdup("TiePie");
	sdi->model = g_strdup("Handyscope HS5");
	sdi->connection_id = g_strdup(connection_id);
	sdi->inst_type = SR_INST_USB;
	sdi->conn = sr_usb_dev_inst_new(libusb_get_bus_number(dev),
		libusb_get_device_address(dev), NULL);

	for (i = 0; i < NUM_CHANNELS; i++) {
		ch = sr_channel_new(sdi, i, SR_CHANNEL_ANALOG, TRUE,
			channel_names[i]);
		cg = sr_channel_group_new(sdi, channel_names[i], NULL);
		cg->channels = g_slist_append(cg->channels, ch);
	}

	devc = g_malloc0(sizeof(*devc));
	devc->samplerate = SR_MHZ(1);
	devc->limit_samples = DEFAULT_RECORD_LENGTH;
	devc->limit_frames = 1;
	for (i = 0; i < NUM_CHANNELS; i++)
		devc->range[i] = 5;		/* 8 V */
	devc->trigger_slope = SLOPE_RISING;
	devc->awg_waveform = AWG_SINE;
	devc->awg_frequency = 1000.0;
	devc->awg_vpp = 1.0;
	devc->awg_duty = 0.5;
	sdi->priv = devc;

	return sdi;
}

static GSList *scan(struct sr_dev_driver *di, GSList *options)
{
	struct drv_context *drvc = di->context;
	struct libusb_device_descriptor des;
	struct sr_dev_inst *sdi;
	struct dev_context *devc;
	struct sr_config *src;
	libusb_device **devlist;
	GSList *l, *devices = NULL, *conn_devices = NULL;
	const char *conn = NULL;
	char connection_id[64];
	ssize_t count, i;

	for (l = options; l; l = l->next) {
		src = l->data;
		if (src->key == SR_CONF_CONN)
			conn = g_variant_get_string(src->data, NULL);
	}
	if (conn)
		conn_devices = sr_usb_find(drvc->sr_ctx->libusb_ctx, conn);

	count = libusb_get_device_list(drvc->sr_ctx->libusb_ctx, &devlist);
	for (i = 0; i < count; i++) {
		if (conn) {
			struct sr_usb_dev_inst *usb = NULL;
			uint8_t bus = libusb_get_bus_number(devlist[i]);
			uint8_t addr = libusb_get_device_address(devlist[i]);

			for (l = conn_devices; l; l = l->next) {
				usb = l->data;
				if (usb->bus == bus && usb->address == addr)
					break;
			}
			if (!l)
				continue;
		}
		if (libusb_get_device_descriptor(devlist[i], &des) != 0 ||
				des.idVendor != TIEPIE_HS5_VID ||
				des.idProduct != TIEPIE_HS5_PID)
			continue;
		if (usb_get_port_path(devlist[i], connection_id,
				sizeof(connection_id)) < 0)
			continue;

		sdi = hs5_dev_new(devlist[i], connection_id);
		devc = sdi->priv;
		if (!tiepie_hs5_fw_running(devlist[i])) {
			sr_info("HS5 at %s has no firmware, uploading.",
				connection_id);
			if (ezusb_upload_firmware(drvc->sr_ctx, devlist[i],
					USB_CONFIGURATION,
					TIEPIE_HS5_FX2_FIRMWARE) != SR_OK) {
				/*
				 * Another process may have just uploaded the
				 * firmware, so the device is leaving the bus
				 * to renumerate. Keep it: dev_open() waits for
				 * the firmware descriptor and fails if it
				 * never appears.
				 */
				sr_warn("Firmware upload failed for HS5 at %s; "
					"it may already be renumerating.",
					connection_id);
			}
			devc->fw_updated = g_get_monotonic_time();
		}
		devices = g_slist_append(devices, sdi);
	}
	if (count >= 0)
		libusb_free_device_list(devlist, 1);
	g_slist_free_full(conn_devices, (GDestroyNotify)sr_usb_dev_inst_free);

	return std_scan_complete(di, devices);
}

/* Open the HS5 at the instance's port once it runs the TiePie firmware. */
static int open_running(struct sr_dev_inst *sdi)
{
	struct drv_context *drvc = sdi->driver->context;
	struct sr_usb_dev_inst *usb = sdi->conn;
	struct libusb_device_descriptor des;
	libusb_device **devlist;
	char connection_id[64];
	ssize_t count, i;
	int ret = SR_ERR;

	count = libusb_get_device_list(drvc->sr_ctx->libusb_ctx, &devlist);
	for (i = 0; i < count; i++) {
		if (libusb_get_device_descriptor(devlist[i], &des) != 0 ||
				des.idVendor != TIEPIE_HS5_VID ||
				des.idProduct != TIEPIE_HS5_PID)
			continue;
		if (usb_get_port_path(devlist[i], connection_id,
				sizeof(connection_id)) < 0 ||
				strcmp(connection_id, sdi->connection_id) != 0)
			continue;
		if (!tiepie_hs5_fw_running(devlist[i]))
			break;
		if (libusb_open(devlist[i], &usb->devhdl) != 0)
			break;
		/* The address changes when the firmware renumerates. */
		usb->bus = libusb_get_bus_number(devlist[i]);
		usb->address = libusb_get_device_address(devlist[i]);
		ret = SR_OK;
		break;
	}
	if (count >= 0)
		libusb_free_device_list(devlist, 1);

	return ret;
}

static int dev_open(struct sr_dev_inst *sdi)
{
	struct dev_context *devc = sdi->priv;
	struct sr_usb_dev_inst *usb = sdi->conn;
	int64_t waited_ms = 0;
	int ret;

	ret = open_running(sdi);
	if (ret != SR_OK && devc->fw_updated > 0) {
		sr_info("Waiting for the HS5 to renumerate.");
		while (ret != SR_OK && waited_ms < MAX_RENUM_DELAY_MS) {
			g_usleep(100 * 1000);
			ret = open_running(sdi);
			waited_ms = (g_get_monotonic_time() -
				devc->fw_updated) / 1000;
		}
		if (ret == SR_OK)
			sr_info("HS5 renumerated after %" PRIi64 " ms.", waited_ms);
	}
	if (ret != SR_OK) {
		sr_err("Unable to open the HS5.");
		return SR_ERR;
	}
	devc->fw_updated = 0;

	if ((ret = libusb_claim_interface(usb->devhdl, USB_INTERFACE)) != 0) {
		sr_err("Unable to claim interface: %s.", libusb_error_name(ret));
		libusb_close(usb->devhdl);
		usb->devhdl = NULL;
		return SR_ERR;
	}
	/* The firmware's only alternate setting holds the endpoints. */

	if ((ret = tiepie_hs5_init(sdi)) != SR_OK) {
		libusb_release_interface(usb->devhdl, USB_INTERFACE);
		libusb_close(usb->devhdl);
		usb->devhdl = NULL;
		return ret;
	}

	return SR_OK;
}

static int dev_close(struct sr_dev_inst *sdi)
{
	struct sr_usb_dev_inst *usb = sdi->conn;

	if (!usb->devhdl)
		return SR_ERR_BUG;

	if (tiepie_hs5_awg_stop(sdi) != SR_OK)
		sr_warn("Unable to stop the generator.");
	if (tiepie_hs5_shutdown(sdi) != SR_OK)
		sr_warn("HS5 did not acknowledge the close command.");
	libusb_release_interface(usb->devhdl, USB_INTERFACE);
	libusb_close(usb->devhdl);
	usb->devhdl = NULL;
	((struct dev_context *)sdi->priv)->configured = FALSE;

	return SR_OK;
}

static void clear_helper(struct dev_context *devc)
{
	g_free(devc->info);
	g_free(devc->record);
}

static int dev_clear(const struct sr_dev_driver *di)
{
	return std_dev_clear_with_callback(di,
		(std_dev_clear_callback)clear_helper);
}

static int cg_index(const struct sr_channel_group *cg)
{
	struct sr_channel *ch;

	if (!cg || !cg->channels)
		return -1;
	ch = cg->channels->data;

	return ch->index < NUM_CHANNELS ? ch->index : -1;
}

static GVariant *vdiv_variant(double range)
{
	/* Millivolts per division: exact for the 1-2-5 ranges. */
	uint64_t mv = (uint64_t)llround(range * 1000 / DIVS_PER_RANGE);

	return g_variant_new("(tt)", mv, (uint64_t)1000);
}

/* Generator settings take effect at the next acquisition start. */
static void awg_changed(struct dev_context *devc)
{
	if (devc->awg_enabled)
		devc->configured = FALSE;
}

static int config_get(uint32_t key, GVariant **data,
	const struct sr_dev_inst *sdi, const struct sr_channel_group *cg)
{
	struct dev_context *devc;
	struct sr_usb_dev_inst *usb;
	char str[128];
	int idx;

	if (!sdi)
		return SR_ERR_ARG;
	devc = sdi->priv;

	if (cg) {
		if ((idx = cg_index(cg)) < 0)
			return SR_ERR_ARG;
		switch (key) {
		case SR_CONF_VDIV:
			*data = vdiv_variant(tiepie_hs5_ranges[devc->range[idx]]);
			return SR_OK;
		case SR_CONF_COUPLING:
			*data = g_variant_new_string(couplings[devc->ac[idx]]);
			return SR_OK;
		default:
			return SR_ERR_NA;
		}
	}

	switch (key) {
	case SR_CONF_CONN:
		usb = sdi->conn;
		snprintf(str, sizeof(str), "%d.%d", usb->bus, usb->address);
		*data = g_variant_new_string(str);
		break;
	case SR_CONF_SAMPLERATE:
		*data = g_variant_new_uint64(devc->samplerate);
		break;
	case SR_CONF_LIMIT_SAMPLES:
		*data = g_variant_new_uint64(devc->limit_samples);
		break;
	case SR_CONF_LIMIT_FRAMES:
		*data = g_variant_new_uint64(devc->limit_frames);
		break;
	case SR_CONF_HORIZ_TRIGGERPOS:
		*data = g_variant_new_double(devc->pretrigger);
		break;
	case SR_CONF_TRIGGER_SOURCE:
		*data = g_variant_new_string(trigger_sources[devc->trigger_source]);
		break;
	case SR_CONF_TRIGGER_SLOPE:
		*data = g_variant_new_string(trigger_slopes[devc->trigger_slope]);
		break;
	case SR_CONF_TRIGGER_LEVEL:
		*data = g_variant_new_double(devc->trigger_level);
		break;
	case SR_CONF_ENABLED:
		*data = g_variant_new_boolean(devc->awg_enabled);
		break;
	case SR_CONF_PATTERN_MODE:
		*data = g_variant_new_string(awg_waveforms[devc->awg_waveform]);
		break;
	case SR_CONF_OUTPUT_FREQUENCY:
		*data = g_variant_new_double(tiepie_hs5_awg_frequency(devc));
		break;
	case SR_CONF_AMPLITUDE:
		*data = g_variant_new_double(devc->awg_vpp);
		break;
	case SR_CONF_OFFSET:
		*data = g_variant_new_double(devc->awg_offset);
		break;
	case SR_CONF_DUTY_CYCLE:
		*data = g_variant_new_double(devc->awg_duty * 100);
		break;
	default:
		return SR_ERR_NA;
	}

	return SR_OK;
}

static int config_set(uint32_t key, GVariant *data,
	const struct sr_dev_inst *sdi, const struct sr_channel_group *cg)
{
	struct dev_context *devc = sdi->priv;
	uint64_t rate, p, q;
	double freq, d;
	int idx, i;

	if (cg) {
		if ((idx = cg_index(cg)) < 0)
			return SR_ERR_ARG;
		switch (key) {
		case SR_CONF_VDIV:
			g_variant_get(data, "(tt)", &p, &q);
			if (!q)
				return SR_ERR_ARG;
			d = (double)p / q * DIVS_PER_RANGE;
			for (i = 0; i < NUM_RANGES; i++)
				if (fabs(tiepie_hs5_ranges[i] - d) < 1e-6 * d)
					break;
			if (i == NUM_RANGES) {
				sr_err("No %g V range.", d);
				return SR_ERR_ARG;
			}
			devc->range[idx] = i;
			devc->frontend_dirty = TRUE;
			devc->rearm = TRUE;
			return SR_OK;
		case SR_CONF_COUPLING:
			if ((i = std_str_idx(data, ARRAY_AND_SIZE(couplings))) < 0)
				return SR_ERR_ARG;
			devc->ac[idx] = i == 1;
			devc->frontend_dirty = TRUE;
			devc->rearm = TRUE;
			return SR_OK;
		default:
			return SR_ERR_NA;
		}
	}

	switch (key) {
	case SR_CONF_SAMPLERATE:
		rate = g_variant_get_uint64(data);
		if (rate == 0 || rate > ADC_BASE_CLOCK) {
			sr_err("Sample rate must be 1 Hz to 100 MHz.");
			return SR_ERR_ARG;
		}
		/* rate = 100 MHz / n: use the nearest n, as the SDK does. */
		devc->samplerate = ADC_BASE_CLOCK /
			MAX(llround((double)ADC_BASE_CLOCK / rate), 1);
		if (devc->samplerate != rate)
			sr_info("Sample rate %" PRIu64 " Hz.", devc->samplerate);
		break;
	case SR_CONF_LIMIT_SAMPLES:
		p = g_variant_get_uint64(data);
		if (p < MIN_RECORD_LENGTH || p > MAX_RECORD_LENGTH) {
			sr_err("Record length must be %d to %d samples.",
				MIN_RECORD_LENGTH, MAX_RECORD_LENGTH);
			return SR_ERR_ARG;
		}
		devc->limit_samples = p;
		break;
	case SR_CONF_LIMIT_FRAMES:
		devc->limit_frames = g_variant_get_uint64(data);
		break;
	case SR_CONF_HORIZ_TRIGGERPOS:
		d = g_variant_get_double(data);
		if (d < 0 || d > 1)
			return SR_ERR_ARG;
		devc->pretrigger = d;
		break;
	case SR_CONF_TRIGGER_SOURCE:
		if ((i = std_str_idx(data, ARRAY_AND_SIZE(trigger_sources))) < 0)
			return SR_ERR_ARG;
		devc->trigger_source = i;
		break;
	case SR_CONF_TRIGGER_SLOPE:
		if ((i = std_str_idx(data, ARRAY_AND_SIZE(trigger_slopes))) < 0)
			return SR_ERR_ARG;
		devc->trigger_slope = i;
		break;
	case SR_CONF_TRIGGER_LEVEL:
		devc->trigger_level = g_variant_get_double(data);
		break;
	case SR_CONF_ENABLED:
		devc->awg_enabled = g_variant_get_boolean(data);
		if (!devc->awg_enabled && sdi->status == SR_ST_ACTIVE &&
				!devc->acquiring)
			return tiepie_hs5_awg_stop(sdi);
		/* Generator settings take effect at the next acquisition. */
		devc->configured = FALSE;
		break;
	case SR_CONF_PATTERN_MODE:
		if ((idx = std_str_idx(data, ARRAY_AND_SIZE(awg_waveforms))) < 0)
			return SR_ERR_ARG;
		devc->awg_waveform = idx;
		awg_changed(devc);
		break;
	case SR_CONF_OUTPUT_FREQUENCY:
		freq = g_variant_get_double(data);
		if (freq < AWG_MIN_FREQUENCY || freq > AWG_MAX_FREQUENCY) {
			sr_err("Generator frequency out of range.");
			return SR_ERR_ARG;
		}
		devc->awg_frequency = freq;
		awg_changed(devc);
		break;
	case SR_CONF_AMPLITUDE:
		d = g_variant_get_double(data);
		if (d < 0 || d > AWG_MAX_VPP)
			return SR_ERR_ARG;
		devc->awg_vpp = d;
		awg_changed(devc);
		break;
	case SR_CONF_OFFSET:
		d = g_variant_get_double(data);
		if (fabs(d) > AWG_MAX_OFFSET)
			return SR_ERR_ARG;
		devc->awg_offset = d;
		awg_changed(devc);
		break;
	case SR_CONF_DUTY_CYCLE:
		d = g_variant_get_double(data);
		if (d <= 0 || d >= 100)
			return SR_ERR_ARG;
		devc->awg_duty = d / 100;
		awg_changed(devc);
		break;
	default:
		return SR_ERR_NA;
	}
	/* A running acquisition picks the change up at the next arm. */
	if (key != SR_CONF_LIMIT_FRAMES)
		devc->rearm = TRUE;

	return SR_OK;
}

static int config_list(uint32_t key, GVariant **data,
	const struct sr_dev_inst *sdi, const struct sr_channel_group *cg)
{
	GVariantBuilder gvb;
	int i;

	if (cg) {
		switch (key) {
		case SR_CONF_DEVICE_OPTIONS:
			*data = std_gvar_array_u32(ARRAY_AND_SIZE(devopts_cg));
			return SR_OK;
		case SR_CONF_VDIV:
			g_variant_builder_init(&gvb, G_VARIANT_TYPE_ARRAY);
			for (i = 0; i < NUM_RANGES; i++)
				g_variant_builder_add_value(&gvb,
					vdiv_variant(tiepie_hs5_ranges[i]));
			*data = g_variant_builder_end(&gvb);
			return SR_OK;
		case SR_CONF_COUPLING:
			*data = g_variant_new_strv(ARRAY_AND_SIZE(couplings));
			return SR_OK;
		default:
			return SR_ERR_NA;
		}
	}

	switch (key) {
	case SR_CONF_SCAN_OPTIONS:
	case SR_CONF_DEVICE_OPTIONS:
		return STD_CONFIG_LIST(key, data, sdi, cg, scanopts, drvopts,
			devopts);
	case SR_CONF_LIMIT_SAMPLES:
		*data = std_gvar_tuple_u64(MIN_RECORD_LENGTH, MAX_RECORD_LENGTH);
		break;
	case SR_CONF_TRIGGER_SOURCE:
		*data = g_variant_new_strv(ARRAY_AND_SIZE(trigger_sources));
		break;
	case SR_CONF_TRIGGER_SLOPE:
		*data = g_variant_new_strv(ARRAY_AND_SIZE(trigger_slopes));
		break;
	case SR_CONF_SAMPLERATE:
		*data = std_gvar_samplerates(ARRAY_AND_SIZE(samplerates));
		break;
	case SR_CONF_PATTERN_MODE:
		*data = g_variant_new_strv(ARRAY_AND_SIZE(awg_waveforms));
		break;
	/* Limits as (min, max, step), for front ends that build spin boxes. */
	case SR_CONF_HORIZ_TRIGGERPOS:
		*data = std_gvar_min_max_step(0, 1, 0.01);
		break;
	case SR_CONF_TRIGGER_LEVEL:
		*data = std_gvar_min_max_step(-tiepie_hs5_ranges[NUM_RANGES - 1],
			tiepie_hs5_ranges[NUM_RANGES - 1], 0.001);
		break;
	case SR_CONF_OUTPUT_FREQUENCY:
		*data = std_gvar_min_max_step(AWG_MIN_FREQUENCY,
			AWG_MAX_FREQUENCY, 0.01);
		break;
	case SR_CONF_AMPLITUDE:
		*data = std_gvar_min_max_step(0, AWG_MAX_VPP, 0.001);
		break;
	case SR_CONF_OFFSET:
		*data = std_gvar_min_max_step(-AWG_MAX_OFFSET, AWG_MAX_OFFSET,
			0.001);
		break;
	case SR_CONF_DUTY_CYCLE:
		*data = std_gvar_min_max_step(1, 99, 0.1);
		break;
	default:
		return SR_ERR_NA;
	}

	return SR_OK;
}

static int dev_acquisition_start(const struct sr_dev_inst *sdi)
{
	struct dev_context *devc = sdi->priv;
	int ret;

	if (!devc->configured) {
		/* Set first: a change made meanwhile clears it again. */
		devc->configured = TRUE;
		if ((ret = tiepie_hs5_setup(sdi)) != SR_OK) {
			devc->configured = FALSE;
			return ret;
		}
	} else if (devc->frontend_dirty) {
		if ((ret = tiepie_hs5_frontend(sdi)) != SR_OK)
			return ret;
	}
	devc->num_frames = 0;
	devc->armed = FALSE;
	devc->acquiring = TRUE;
	std_session_send_df_header(sdi);
	sr_session_source_add(sdi->session, -1, 0, 10,
		tiepie_hs5_receive_data, (void *)sdi);

	return SR_OK;
}

static int dev_acquisition_stop(struct sr_dev_inst *sdi)
{
	struct dev_context *devc = sdi->priv;

	if (!devc->acquiring)
		return SR_OK;
	devc->acquiring = FALSE;
	sr_session_source_remove(sdi->session, -1);
	std_session_send_df_end(sdi);

	return SR_OK;
}

static struct sr_dev_driver tiepie_hs5_driver_info = {
	.name = "tiepie-hs5",
	.longname = "TiePie Handyscope HS5",
	.api_version = 1,
	.init = std_init,
	.cleanup = std_cleanup,
	.scan = scan,
	.dev_list = std_dev_list,
	.dev_clear = dev_clear,
	.config_get = config_get,
	.config_set = config_set,
	.config_list = config_list,
	.dev_open = dev_open,
	.dev_close = dev_close,
	.dev_acquisition_start = dev_acquisition_start,
	.dev_acquisition_stop = dev_acquisition_stop,
	.context = NULL,
};
SR_REGISTER_DEV_DRIVER(tiepie_hs5_driver_info);
