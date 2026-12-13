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

static const uint32_t scanopts[] = {
	SR_CONF_CONN,
};

static const uint32_t drvopts[] = {
	SR_CONF_OSCILLOSCOPE,
};

static const uint32_t devopts[] = {
	SR_CONF_CONN | SR_CONF_GET,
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
			for (l = conn_devices; l; l = l->next) {
				usb = l->data;
				if (usb->bus == libusb_get_bus_number(devlist[i]) &&
						usb->address == libusb_get_device_address(devlist[i]))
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
			waited_ms = (g_get_monotonic_time() - devc->fw_updated) / 1000;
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

	if (tiepie_hs5_shutdown(sdi) != SR_OK)
		sr_warn("HS5 did not acknowledge the close command.");
	libusb_release_interface(usb->devhdl, USB_INTERFACE);
	libusb_close(usb->devhdl);
	usb->devhdl = NULL;

	return SR_OK;
}

static void clear_helper(struct dev_context *devc)
{
	g_free(devc->info);
}

static int dev_clear(const struct sr_dev_driver *di)
{
	return std_dev_clear_with_callback(di,
		(std_dev_clear_callback)clear_helper);
}

static int config_get(uint32_t key, GVariant **data,
	const struct sr_dev_inst *sdi, const struct sr_channel_group *cg)
{
	struct sr_usb_dev_inst *usb;
	char str[128];

	(void)cg;

	if (!sdi)
		return SR_ERR_ARG;

	switch (key) {
	case SR_CONF_CONN:
		usb = sdi->conn;
		snprintf(str, sizeof(str), "%d.%d", usb->bus, usb->address);
		*data = g_variant_new_string(str);
		break;
	default:
		return SR_ERR_NA;
	}

	return SR_OK;
}

static int config_set(uint32_t key, GVariant *data,
	const struct sr_dev_inst *sdi, const struct sr_channel_group *cg)
{
	(void)key;
	(void)data;
	(void)sdi;
	(void)cg;

	/* No setting is exposed until the protocol for it is decoded. */
	return SR_ERR_NA;
}

static int config_list(uint32_t key, GVariant **data,
	const struct sr_dev_inst *sdi, const struct sr_channel_group *cg)
{
	if (cg)
		return SR_ERR_NA;

	return STD_CONFIG_LIST(key, data, sdi, cg, scanopts, drvopts, devopts);
}

static int dev_acquisition_start(const struct sr_dev_inst *sdi)
{
	(void)sdi;

	/* Block acquisition (M3) is not implemented yet. */
	sr_err("Acquisition is not implemented yet.");

	return SR_ERR_NA;
}

static int dev_acquisition_stop(struct sr_dev_inst *sdi)
{
	(void)sdi;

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
