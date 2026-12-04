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

#include <config.h>
#include <math.h>
#include <string.h>
#include "protocol.h"

#define USB_VID			0x04b5
#define USB_PID			0x6cde
#define USB_INTERFACE		0
#define NUM_HDIV		10
#define NUM_VDIV		8
#define DEFAULT_VDIV		8	/* 1 V/div */
#define DEFAULT_TIMEBASE	17	/* 1 ms/div */
#define DEFAULT_LEVEL		128	/* 0 V at the screen centre */
#define FRONTEND_SETTLE_US	200000	/* the input drifts for a few ms after configuration */
#define POLL_INTERVAL_MS	3	/* as the vendor SDK polls */

static struct sr_dev_driver hantek_6xx4_driver_info;

static const uint32_t scanopts[] = {
	SR_CONF_CONN,
};

static const uint32_t drvopts[] = {
	SR_CONF_OSCILLOSCOPE,
};

static const uint32_t devopts[] = {
	SR_CONF_CONN | SR_CONF_GET,
	SR_CONF_LIMIT_FRAMES | SR_CONF_GET | SR_CONF_SET,
	SR_CONF_LIMIT_SAMPLES | SR_CONF_GET | SR_CONF_SET,
	SR_CONF_LIMIT_MSEC | SR_CONF_GET | SR_CONF_SET,
	SR_CONF_TIMEBASE | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
	SR_CONF_SAMPLERATE | SR_CONF_GET | SR_CONF_SET,
	SR_CONF_NUM_HDIV | SR_CONF_GET,
	SR_CONF_NUM_VDIV | SR_CONF_GET,
	SR_CONF_TRIGGER_SOURCE | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
	SR_CONF_TRIGGER_SLOPE | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
	SR_CONF_TRIGGER_LEVEL | SR_CONF_GET | SR_CONF_SET,
	SR_CONF_HORIZ_TRIGGERPOS | SR_CONF_GET | SR_CONF_SET,
	/* The same setting in percent, the form PulseView offers. */
	SR_CONF_CAPTURE_RATIO | SR_CONF_GET | SR_CONF_SET,
	SR_CONF_CONTINUOUS | SR_CONF_GET | SR_CONF_SET,
	SR_CONF_BUFFERSIZE | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
	SR_CONF_PEAK_DETECTION | SR_CONF_GET | SR_CONF_SET,
	/* Set for all channels at once; per channel through the channel groups. */
	SR_CONF_VDIV | SR_CONF_SET,
	SR_CONF_COUPLING | SR_CONF_SET,
	SR_CONF_PROBE_FACTOR | SR_CONF_SET,
	SR_CONF_FILTER | SR_CONF_SET,
};

static const uint32_t devopts_cg[] = {
	SR_CONF_VDIV | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
	SR_CONF_COUPLING | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
	SR_CONF_PROBE_FACTOR | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
	SR_CONF_FILTER | SR_CONF_GET | SR_CONF_SET,
};

static const char *channel_names[] = { "CH1", "CH2", "CH3", "CH4" };
static const char *coupling_options[] = { "DC", "AC", "GND" };
static const char *trigger_slopes[] = { "r", "f" };
static const uint64_t probe_factors[] = { 1, 10, 20, 50, 100, 500, 1000 };
/* Samples per channel; the longest three are the limits for 3-4, 2 and 1 channels. */
static const uint64_t buffersizes[] = { 4096, 8192, 15872, 32256, 65024 };

static struct sr_dev_inst *dev_new(void)
{
	struct sr_dev_inst *sdi;
	struct sr_channel *ch;
	struct sr_channel_group *cg;
	struct dev_context *devc;
	unsigned int i;

	sdi = g_malloc0(sizeof(*sdi));
	sdi->status = SR_ST_INACTIVE;
	sdi->vendor = g_strdup("Hantek");
	sdi->model = g_strdup("6254BD");
	sdi->inst_type = SR_INST_USB;

	for (i = 0; i < H6XX4_CHANNELS; i++) {
		ch = sr_channel_new(sdi, i, SR_CHANNEL_ANALOG, i == 0, channel_names[i]);
		cg = sr_channel_group_new(sdi, channel_names[i], NULL);
		cg->channels = g_slist_append(cg->channels, ch);
	}

	devc = g_malloc0(sizeof(*devc));
	for (i = 0; i < H6XX4_CHANNELS; i++) {
		devc->settings.vdiv[i] = DEFAULT_VDIV;
		devc->settings.coupling[i] = H6XX4_DC;
		devc->settings.level[i] = DEFAULT_LEVEL;
		devc->probe_factor[i] = 1;
	}
	devc->settings.timebase = DEFAULT_TIMEBASE;
	devc->settings.auto_sweep = TRUE;
	devc->settings.depth = H6XX4_DEFAULT_DEPTH;
	devc->horiz_triggerpos = 0.5;
	sdi->priv = devc;

	return sdi;
}

static GSList *scan(struct sr_dev_driver *di, GSList *options)
{
	struct drv_context *drvc;
	struct sr_dev_inst *sdi;
	struct sr_config *src;
	struct sr_usb_dev_inst *usb;
	struct libusb_device_descriptor des;
	libusb_device **devlist;
	GSList *l, *devices, *conn_devices;
	const char *conn;
	char connection_id[64];
	gboolean wanted;
	int i;

	drvc = di->context;
	devices = NULL;
	conn = NULL;
	for (l = options; l; l = l->next) {
		src = l->data;
		if (src->key == SR_CONF_CONN)
			conn = g_variant_get_string(src->data, NULL);
	}
	conn_devices = conn ? sr_usb_find(drvc->sr_ctx->libusb_ctx, conn) : NULL;

	libusb_get_device_list(drvc->sr_ctx->libusb_ctx, &devlist);
	for (i = 0; devlist[i]; i++) {
		libusb_get_device_descriptor(devlist[i], &des);
		if (des.idVendor != USB_VID || des.idProduct != USB_PID)
			continue;
		wanted = !conn;
		for (l = conn_devices; l; l = l->next) {
			usb = l->data;
			if (usb->bus == libusb_get_bus_number(devlist[i])
					&& usb->address == libusb_get_device_address(devlist[i]))
				wanted = TRUE;
		}
		if (!wanted)
			continue;
		if (usb_get_port_path(devlist[i], connection_id, sizeof(connection_id)) < 0)
			continue;

		sdi = dev_new();
		sdi->connection_id = g_strdup(connection_id);
		sdi->conn = sr_usb_dev_inst_new(libusb_get_bus_number(devlist[i]),
			libusb_get_device_address(devlist[i]), NULL);
		devices = g_slist_append(devices, sdi);
	}
	libusb_free_device_list(devlist, 1);
	g_slist_free_full(conn_devices, (GDestroyNotify)sr_usb_dev_inst_free);

	return std_scan_complete(di, devices);
}

static int dev_open(struct sr_dev_inst *sdi)
{
	struct sr_dev_driver *di;
	struct drv_context *drvc;
	struct sr_usb_dev_inst *usb;
	int ret;

	di = sdi->driver;
	drvc = di->context;
	usb = sdi->conn;

	if (sr_usb_open(drvc->sr_ctx->libusb_ctx, usb) != SR_OK)
		return SR_ERR;
	ret = libusb_claim_interface(usb->devhdl, USB_INTERFACE);
	if (ret < 0) {
		sr_err("Unable to claim interface: %s.", libusb_error_name(ret));
		sr_usb_close(usb);
		return SR_ERR;
	}
	if (h6xx4_init(sdi) != SR_OK) {
		libusb_release_interface(usb->devhdl, USB_INTERFACE);
		sr_usb_close(usb);
		return SR_ERR;
	}

	return SR_OK;
}

static int dev_close(struct sr_dev_inst *sdi)
{
	struct sr_usb_dev_inst *usb;

	usb = sdi->conn;
	if (!usb->devhdl)
		return SR_OK;
	libusb_release_interface(usb->devhdl, USB_INTERFACE);
	sr_usb_close(usb);

	return SR_OK;
}

static int cg_index(const struct sr_dev_inst *sdi, const struct sr_channel_group *cg)
{
	return cg ? g_slist_index(sdi->channel_groups, cg) : -1;
}

static int config_get(uint32_t key, GVariant **data,
	const struct sr_dev_inst *sdi, const struct sr_channel_group *cg)
{
	struct dev_context *devc;
	struct sr_usb_dev_inst *usb;
	struct h6xx4_settings *s;
	double rate;
	int ch;

	if (!sdi)
		return SR_ERR_ARG;
	devc = sdi->priv;
	s = &devc->settings;

	if (cg) {
		ch = cg_index(sdi, cg);
		if (ch < 0)
			return SR_ERR_CHANNEL_GROUP;
		switch (key) {
		case SR_CONF_VDIV:
			*data = g_variant_new("(tt)", h6xx4_vdivs[s->vdiv[ch]][0],
				h6xx4_vdivs[s->vdiv[ch]][1]);
			break;
		case SR_CONF_COUPLING:
			*data = g_variant_new_string(coupling_options[s->coupling[ch]]);
			break;
		case SR_CONF_PROBE_FACTOR:
			*data = g_variant_new_uint64(devc->probe_factor[ch]);
			break;
		case SR_CONF_FILTER:
			*data = g_variant_new_boolean(s->bandwidth_limit[ch]);
			break;
		default:
			return SR_ERR_NA;
		}
		return SR_OK;
	}

	switch (key) {
	case SR_CONF_CONN:
		usb = sdi->conn;
		*data = g_variant_new_printf("%d.%d", usb->bus, usb->address);
		break;
	case SR_CONF_LIMIT_FRAMES:
		*data = g_variant_new_uint64(devc->limit_frames);
		break;
	case SR_CONF_LIMIT_SAMPLES:
		*data = g_variant_new_uint64(devc->limit_samples);
		break;
	case SR_CONF_LIMIT_MSEC:
		*data = g_variant_new_uint64(devc->limit_msec);
		break;
	case SR_CONF_TIMEBASE:
		*data = g_variant_new("(tt)", h6xx4_timebases[s->timebase][0],
			h6xx4_timebases[s->timebase][1]);
		break;
	case SR_CONF_SAMPLERATE:
		if (s->divider)
			rate = h6xx4_capture_rate(s);
		else
			rate = h6xx4_sample_rate(s->timebase,
				h6xx4_sampling_mode(s->mask ? s->mask : 1, s->timebase));
		*data = g_variant_new_uint64((uint64_t)rate);
		break;
	case SR_CONF_NUM_HDIV:
		*data = g_variant_new_int32(NUM_HDIV);
		break;
	case SR_CONF_NUM_VDIV:
		*data = g_variant_new_int32(NUM_VDIV);
		break;
	case SR_CONF_TRIGGER_SOURCE:
		*data = g_variant_new_string(channel_names[s->trigger_source]);
		break;
	case SR_CONF_TRIGGER_SLOPE:
		*data = g_variant_new_string(trigger_slopes[s->slope]);
		break;
	case SR_CONF_TRIGGER_LEVEL:
		*data = g_variant_new_double(devc->trigger_volts);
		break;
	case SR_CONF_HORIZ_TRIGGERPOS:
		*data = g_variant_new_double(devc->horiz_triggerpos);
		break;
	case SR_CONF_CAPTURE_RATIO:
		*data = g_variant_new_uint64((uint64_t)lround(devc->horiz_triggerpos * 100));
		break;
	case SR_CONF_CONTINUOUS:
		*data = g_variant_new_boolean(s->auto_sweep);
		break;
	case SR_CONF_BUFFERSIZE:
		*data = g_variant_new_uint64(s->depth);
		break;
	case SR_CONF_PEAK_DETECTION:
		*data = g_variant_new_boolean(s->peak_detect);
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
	struct h6xx4_settings *s;
	double pos;
	uint64_t rate;
	int ch, idx, first, last;

	devc = sdi->priv;
	s = &devc->settings;

	/* Without a channel group, the per-channel keys apply to every channel. */
	if (cg || key == SR_CONF_VDIV || key == SR_CONF_COUPLING || key == SR_CONF_PROBE_FACTOR
			|| key == SR_CONF_FILTER) {
		first = 0;
		last = H6XX4_CHANNELS - 1;
		if (cg) {
			first = cg_index(sdi, cg);
			if (first < 0)
				return SR_ERR_CHANNEL_GROUP;
			last = first;
		}
		switch (key) {
		case SR_CONF_VDIV:
			idx = std_u64_tuple_idx(data, ARRAY_AND_SIZE(h6xx4_vdivs));
			if (idx < 0)
				return SR_ERR_ARG;
			for (ch = first; ch <= last; ch++)
				s->vdiv[ch] = idx;
			break;
		case SR_CONF_COUPLING:
			idx = std_str_idx(data, ARRAY_AND_SIZE(coupling_options));
			if (idx < 0)
				return SR_ERR_ARG;
			for (ch = first; ch <= last; ch++)
				s->coupling[ch] = idx;
			break;
		case SR_CONF_PROBE_FACTOR:
			idx = std_u64_idx(data, ARRAY_AND_SIZE(probe_factors));
			if (idx < 0)
				return SR_ERR_ARG;
			for (ch = first; ch <= last; ch++)
				devc->probe_factor[ch] = probe_factors[idx];
			break;
		case SR_CONF_FILTER:
			for (ch = first; ch <= last; ch++)
				s->bandwidth_limit[ch] = g_variant_get_boolean(data);
			break;
		default:
			return SR_ERR_NA;
		}
		return SR_OK;
	}

	switch (key) {
	case SR_CONF_LIMIT_FRAMES:
		devc->limit_frames = g_variant_get_uint64(data);
		break;
	case SR_CONF_LIMIT_SAMPLES:
		devc->limit_samples = g_variant_get_uint64(data);
		break;
	case SR_CONF_LIMIT_MSEC:
		devc->limit_msec = g_variant_get_uint64(data);
		break;
	case SR_CONF_TIMEBASE:
		idx = std_u64_tuple_idx(data, ARRAY_AND_SIZE(h6xx4_timebases));
		if (idx < 0)
			return SR_ERR_ARG;
		s->timebase = idx;
		s->divider = 0;
		break;
	case SR_CONF_SAMPLERATE:
		/* Any rate up to 125 MSa/s as a clock divider; faster through the timebase. */
		rate = g_variant_get_uint64(data);
		if (rate == 0 || rate > H6XX4_SAMPLE_CLOCK)
			return SR_ERR_ARG;
		s->divider = h6xx4_divider_for_rate(rate);
		break;
	case SR_CONF_TRIGGER_SOURCE:
		idx = std_str_idx(data, ARRAY_AND_SIZE(channel_names));
		if (idx < 0)
			return SR_ERR_ARG;
		s->trigger_source = idx;
		break;
	case SR_CONF_TRIGGER_SLOPE:
		idx = std_str_idx(data, ARRAY_AND_SIZE(trigger_slopes));
		if (idx < 0)
			return SR_ERR_ARG;
		s->slope = idx;
		break;
	case SR_CONF_TRIGGER_LEVEL:
		devc->trigger_volts = g_variant_get_double(data);
		break;
	case SR_CONF_HORIZ_TRIGGERPOS:
		pos = g_variant_get_double(data);
		if (pos < 0.0 || pos > 1.0)
			return SR_ERR_ARG;
		devc->horiz_triggerpos = pos;
		break;
	case SR_CONF_CAPTURE_RATIO:
		if (g_variant_get_uint64(data) > 100)
			return SR_ERR_ARG;
		devc->horiz_triggerpos = g_variant_get_uint64(data) / 100.0;
		break;
	case SR_CONF_CONTINUOUS:
		s->auto_sweep = g_variant_get_boolean(data);
		break;
	case SR_CONF_BUFFERSIZE:
		idx = std_u64_idx(data, ARRAY_AND_SIZE(buffersizes));
		if (idx < 0)
			return SR_ERR_ARG;
		s->depth = buffersizes[idx];
		break;
	case SR_CONF_PEAK_DETECTION:
		s->peak_detect = g_variant_get_boolean(data);
		break;
	default:
		return SR_ERR_NA;
	}

	return SR_OK;
}

static int config_list(uint32_t key, GVariant **data,
	const struct sr_dev_inst *sdi, const struct sr_channel_group *cg)
{
	if (!cg) {
		switch (key) {
		case SR_CONF_SCAN_OPTIONS:
		case SR_CONF_DEVICE_OPTIONS:
			return STD_CONFIG_LIST(key, data, sdi, cg, scanopts, drvopts, devopts);
		case SR_CONF_TIMEBASE:
			*data = std_gvar_tuple_array(ARRAY_AND_SIZE(h6xx4_timebases));
			break;
		case SR_CONF_TRIGGER_SOURCE:
			*data = g_variant_new_strv(ARRAY_AND_SIZE(channel_names));
			break;
		case SR_CONF_TRIGGER_SLOPE:
			*data = g_variant_new_strv(ARRAY_AND_SIZE(trigger_slopes));
			break;
		case SR_CONF_BUFFERSIZE:
			*data = std_gvar_array_u64(ARRAY_AND_SIZE(buffersizes));
			break;
		default:
			return SR_ERR_NA;
		}
		return SR_OK;
	}

	switch (key) {
	case SR_CONF_DEVICE_OPTIONS:
		*data = std_gvar_array_u32(ARRAY_AND_SIZE(devopts_cg));
		break;
	case SR_CONF_VDIV:
		*data = std_gvar_tuple_array(ARRAY_AND_SIZE(h6xx4_vdivs));
		break;
	case SR_CONF_COUPLING:
		*data = g_variant_new_strv(ARRAY_AND_SIZE(coupling_options));
		break;
	case SR_CONF_PROBE_FACTOR:
		*data = std_gvar_array_u64(ARRAY_AND_SIZE(probe_factors));
		break;
	default:
		return SR_ERR_NA;
	}

	return SR_OK;
}

static int dev_acquisition_start(const struct sr_dev_inst *sdi)
{
	struct dev_context *devc;
	struct h6xx4_settings *s;
	struct sr_channel *ch;
	GSList *l;
	double code;
	unsigned int src;

	devc = sdi->priv;
	s = &devc->settings;

	s->mask = 0;
	for (l = sdi->channels; l; l = l->next) {
		ch = l->data;
		if (ch->enabled)
			s->mask |= 1 << ch->index;
	}
	if (!s->mask) {
		sr_err("No channel enabled.");
		return SR_ERR;
	}
	/* From 500 ms/div the device streams; data is read as it arrives. */
	s->roll = !s->divider && s->timebase >= H6XX4_FIRST_ROLL_TIMEBASE;
	if (!s->roll && s->depth > h6xx4_max_depth(s->mask)) {
		sr_err("Buffer size %u exceeds %u samples for the enabled channels.",
			s->depth, h6xx4_max_depth(s->mask));
		return SR_ERR_ARG;
	}

	src = s->trigger_source;
	code = s->level[src] + devc->trigger_volts
		/ h6xx4_volts_per_code(s->vdiv[src], devc->probe_factor[src]);
	if (code < 0 || code > 255) {
		sr_err("Trigger level is outside the screen of %s.", channel_names[src]);
		return SR_ERR_ARG;
	}
	s->trigger_level = (uint8_t)lround(code);
	s->trigger_position = (uint8_t)lround(devc->horiz_triggerpos * 100);

	g_free(devc->buf);
	devc->buf = g_malloc(h6xx4_channels_read(s->mask)
		* (s->roll ? H6XX4_ROLL_MAX_SAMPLES : s->depth));
	devc->num_frames = 0;
	devc->num_samples = 0;
	devc->stop_requested = FALSE;
	memset(&devc->roll, 0, sizeof(devc->roll));

	if (h6xx4_configure(sdi) != SR_OK)
		return SR_ERR;
	if (!s->roll) {
		/* Discard the capture armed during configuration, which records the drift. */
		g_usleep(FRONTEND_SETTLE_US);
		if (h6xx4_rearm(sdi) != SR_OK)
			return SR_ERR;
	}
	devc->start_time = g_get_monotonic_time();
	devc->next_roll_read = devc->start_time;

	std_session_send_df_header(sdi);
	sr_session_source_add(sdi->session, -1, 0, POLL_INTERVAL_MS,
		hantek_6xx4_receive_data, (void *)sdi);

	return SR_OK;
}

static int dev_acquisition_stop(struct sr_dev_inst *sdi)
{
	struct dev_context *devc;

	/*
	 * Frontends such as PulseView may call this from another thread, even
	 * while dev_acquisition_start() is still running; the poll callback
	 * winds the acquisition up in the session thread.
	 */
	devc = sdi->priv;
	devc->stop_requested = TRUE;

	return SR_OK;
}

static struct sr_dev_driver hantek_6xx4_driver_info = {
	.name = "hantek-6xx4",
	.longname = "Hantek 6xx4",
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
SR_REGISTER_DEV_DRIVER(hantek_6xx4_driver_info);
