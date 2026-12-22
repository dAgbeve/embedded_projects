#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/usb/class/usbd_hid.h>
#include <zephyr/logging/log.h>

#include "usb_kbd.h"

LOG_MODULE_REGISTER(usb_kbd, LOG_LEVEL_INF);

/* Zephyr's sample IDs. Fine on your own desk, not for a published device. */
#define USB_VID 0x2fe3
#define USB_PID 0x0007

/* ---- What the dongle tells the PC about itself ------------------------ */

USBD_DEVICE_DEFINE(km_usbd, DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0)),
		   USB_VID, USB_PID);

USBD_DESC_LANG_DEFINE(km_lang);
USBD_DESC_MANUFACTURER_DEFINE(km_mfr, "km_dongle");
USBD_DESC_PRODUCT_DEFINE(km_product, "km_dongle keyboard receiver");
IF_ENABLED(CONFIG_HWINFO, (USBD_DESC_SERIAL_NUMBER_DEFINE(km_sn)));

/* One configuration: bus powered, up to 100 mA (the unit is 2 mA), and able
 * to wake a sleeping PC.
 */
USBD_DESC_CONFIG_DEFINE(km_cfg_desc, "Default");
USBD_CONFIGURATION_DEFINE(km_config, USB_SCD_REMOTE_WAKEUP, 50, &km_cfg_desc);

/* The standard boot keyboard layout: 8 bytes in, 1 LED byte out. */
static const uint8_t report_desc[] = HID_KEYBOARD_REPORT_DESC();

/* Media keys: two 16-bit slots, each holding the code of a key that is down.
 * Any code from 0 to 0x3ff of the "consumer" group is allowed, which covers
 * volume, mute, eject, brightness, play/pause and the like.
 */
static const uint8_t media_desc[] = {
	0x05, 0x0c,       /* Usage Page (Consumer)        */
	0x09, 0x01,       /* Usage (Consumer Control)     */
	0xa1, 0x01,       /* Collection (Application)     */
	0x15, 0x00,       /*   Logical Minimum (0)        */
	0x26, 0xff, 0x03, /*   Logical Maximum (0x3ff)    */
	0x19, 0x00,       /*   Usage Minimum (0)          */
	0x2a, 0xff, 0x03, /*   Usage Maximum (0x3ff)      */
	0x75, 0x10,       /*   Report Size (16 bits)      */
	0x95, 0x02,       /*   Report Count (2)           */
	0x81, 0x00,       /*   Input (Data, Array)        */
	0xc0,             /* End Collection               */
};

/* The two interfaces, in the order they are declared in app.overlay. */
enum iface {
	IFACE_KBD,
	IFACE_MEDIA,
	IFACE_COUNT,
};

static const struct device *const hid_devs[IFACE_COUNT] = {
	[IFACE_KBD] = DEVICE_DT_GET(DT_NODELABEL(hid_dev_0)),
	[IFACE_MEDIA] = DEVICE_DT_GET(DT_NODELABEL(hid_dev_1)),
};

/* ---- Sending reports -------------------------------------------------- */

/* True once the PC has configured the interface. */
static bool iface_ready[IFACE_COUNT];

/* One report on its way to the PC, and the interface it belongs to. */
struct tx_item {
	uint8_t iface;
	uint8_t len;
	uint8_t data[USB_KBD_REPORT_SIZE];
};

/* Reports wait here until the PC collects them. */
K_MSGQ_DEFINE(report_q, sizeof(struct tx_item), 16, 1);

/* The USB driver needs its buffer aligned and alive during the transfer. */
UDC_STATIC_BUF_DEFINE(tx_report, USB_KBD_REPORT_SIZE);

static int queue_report(enum iface iface, const uint8_t *report, size_t len)
{
	struct tx_item item = { .iface = iface, .len = len };
	int err;

	memcpy(item.data, report, len);

	err = k_msgq_put(&report_q, &item, K_NO_WAIT);
	if (err) {
		LOG_WRN("Report dropped, the PC is not collecting them");
	}

	return err;
}

int usb_kbd_send(const uint8_t report[USB_KBD_REPORT_SIZE])
{
	return queue_report(IFACE_KBD, report, USB_KBD_REPORT_SIZE);
}

int usb_kbd_send_media(const uint8_t report[USB_MEDIA_REPORT_SIZE])
{
	return queue_report(IFACE_MEDIA, report, USB_MEDIA_REPORT_SIZE);
}

static bool report_has_keys(const struct tx_item *item)
{
	for (size_t i = 0; i < item->len; i++) {
		if (item->data[i] != 0) {
			return true;
		}
	}

	return false;
}

/* Submitting waits until the PC has taken the report, so it gets a thread. */
static void tx_thread_fn(void *p1, void *p2, void *p3)
{
	struct tx_item item;
	int err;

	while (true) {
		k_msgq_get(&report_q, &item, K_FOREVER);

		if (!iface_ready[item.iface]) {
			continue;
		}

		/* A sleeping PC collects nothing. A key press asks it to wake;
		 * that key itself is not delivered.
		 */
		if (usbd_is_suspended(&km_usbd)) {
			if (report_has_keys(&item)) {
				usbd_wakeup_request(&km_usbd);
			}
			continue;
		}

		memcpy(tx_report, item.data, item.len);
		err = hid_device_submit_report(hid_devs[item.iface], item.len,
					       tx_report);
		if (err) {
			LOG_WRN("Report not sent (%d)", err);
		}
	}
}

K_THREAD_DEFINE(usb_kbd_tx, 1024, tx_thread_fn, NULL, NULL, NULL,
		K_PRIO_PREEMPT(5), 0, 0);

/* ---- Requests from the PC --------------------------------------------- */

static uint32_t idle_duration;

static void kbd_iface_ready(const struct device *dev, const bool ready)
{
	LOG_INF("Keyboard interface is %s", ready ? "ready" : "not ready");
	iface_ready[IFACE_KBD] = ready;
}

static int kbd_get_report(const struct device *dev, const uint8_t type,
			  const uint8_t id, const uint16_t len,
			  uint8_t *const buf)
{
	return 0;
}

/* The PC sets the lock LEDs: bit 0 Num, bit 1 Caps, bit 2 Scroll. */
static int kbd_set_report(const struct device *dev, const uint8_t type,
			  const uint8_t id, const uint16_t len,
			  const uint8_t *const buf)
{
	if (type != HID_REPORT_TYPE_OUTPUT || len < 1) {
		return -ENOTSUP;
	}

	LOG_INF("PC set keyboard LEDs to 0x%02x", buf[0]);

	return 0;
}

static void kbd_set_idle(const struct device *dev, const uint8_t id,
			 const uint32_t duration)
{
	idle_duration = duration;
}

static uint32_t kbd_get_idle(const struct device *dev, const uint8_t id)
{
	return idle_duration;
}

/* A BIOS sends this to ask for the simple boot format. */
static void kbd_set_protocol(const struct device *dev, const uint8_t proto)
{
	LOG_INF("PC selected %s protocol", proto == 0U ? "boot" : "report");
}

static void kbd_output_report(const struct device *dev, const uint16_t len,
			      const uint8_t *const buf)
{
	kbd_set_report(dev, HID_REPORT_TYPE_OUTPUT, 0U, len, buf);
}

static struct hid_device_ops kbd_ops = {
	.iface_ready = kbd_iface_ready,
	.get_report = kbd_get_report,
	.set_report = kbd_set_report,
	.set_idle = kbd_set_idle,
	.get_idle = kbd_get_idle,
	.set_protocol = kbd_set_protocol,
	.output_report = kbd_output_report,
};

/* The media key interface only sends; the PC has nothing to set on it. */
static void media_iface_ready(const struct device *dev, const bool ready)
{
	LOG_INF("Media key interface is %s", ready ? "ready" : "not ready");
	iface_ready[IFACE_MEDIA] = ready;
}

static int media_get_report(const struct device *dev, const uint8_t type,
			    const uint8_t id, const uint16_t len,
			    uint8_t *const buf)
{
	return 0;
}

static struct hid_device_ops media_ops = {
	.iface_ready = media_iface_ready,
	.get_report = media_get_report,
};

/* ---- Start-up --------------------------------------------------------- */

int usb_kbd_init(void)
{
	int err;

	if (!device_is_ready(hid_devs[IFACE_KBD]) ||
	    !device_is_ready(hid_devs[IFACE_MEDIA])) {
		return -ENODEV;
	}

	err = hid_device_register(hid_devs[IFACE_KBD], report_desc,
				  sizeof(report_desc), &kbd_ops);
	if (err) {
		return err;
	}

	err = hid_device_register(hid_devs[IFACE_MEDIA], media_desc,
				  sizeof(media_desc), &media_ops);
	if (err) {
		return err;
	}

	err = usbd_add_descriptor(&km_usbd, &km_lang);
	if (err) {
		return err;
	}

	err = usbd_add_descriptor(&km_usbd, &km_mfr);
	if (err) {
		return err;
	}

	err = usbd_add_descriptor(&km_usbd, &km_product);
	if (err) {
		return err;
	}

	IF_ENABLED(CONFIG_HWINFO, (
		err = usbd_add_descriptor(&km_usbd, &km_sn);
	))
	if (err) {
		return err;
	}

	err = usbd_add_configuration(&km_usbd, USBD_SPEED_FS, &km_config);
	if (err) {
		return err;
	}

	/* Adds every USB function in the build: console, keyboard, media keys. */
	err = usbd_register_all_classes(&km_usbd, USBD_SPEED_FS, 1, NULL);
	if (err) {
		return err;
	}

	/* With the console present, tell the PC this device has several
	 * functions. Without it (release build) it is a plain HID device.
	 */
	if (IS_ENABLED(CONFIG_USBD_CDC_ACM_CLASS)) {
		usbd_device_set_code_triple(&km_usbd, USBD_SPEED_FS,
					    USB_BCC_MISCELLANEOUS, 0x02, 0x01);
	}

	err = usbd_init(&km_usbd);
	if (err) {
		return err;
	}

	return usbd_enable(&km_usbd);
}
