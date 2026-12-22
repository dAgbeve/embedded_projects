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

/* One configuration: bus powered, up to 100 mA (the unit is 2 mA). */
USBD_DESC_CONFIG_DEFINE(km_cfg_desc, "Default");
USBD_CONFIGURATION_DEFINE(km_config, 0, 50, &km_cfg_desc);

/* The standard boot keyboard layout: 8 bytes in, 1 LED byte out. */
static const uint8_t report_desc[] = HID_KEYBOARD_REPORT_DESC();

static const struct device *const hid_dev = DEVICE_DT_GET_ONE(zephyr_hid_device);

/* ---- Sending reports -------------------------------------------------- */

/* True once the PC has configured the keyboard interface. */
static bool iface_ready;

/* Reports wait here until the PC collects them. */
K_MSGQ_DEFINE(report_q, USB_KBD_REPORT_SIZE, 8, 1);

/* The USB driver needs its buffer aligned and alive during the transfer. */
UDC_STATIC_BUF_DEFINE(tx_report, USB_KBD_REPORT_SIZE);

int usb_kbd_send(const uint8_t report[USB_KBD_REPORT_SIZE])
{
	int err = k_msgq_put(&report_q, report, K_NO_WAIT);

	if (err) {
		LOG_WRN("Report dropped, the PC is not collecting them");
	}

	return err;
}

/* Submitting waits until the PC has taken the report, so it gets a thread. */
static void tx_thread_fn(void *p1, void *p2, void *p3)
{
	int err;

	while (true) {
		k_msgq_get(&report_q, tx_report, K_FOREVER);

		if (!iface_ready) {
			continue;
		}

		err = hid_device_submit_report(hid_dev, USB_KBD_REPORT_SIZE,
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
	iface_ready = ready;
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

/* ---- Start-up --------------------------------------------------------- */

int usb_kbd_init(void)
{
	int err;

	if (!device_is_ready(hid_dev)) {
		return -ENODEV;
	}

	err = hid_device_register(hid_dev, report_desc, sizeof(report_desc),
				  &kbd_ops);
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

	/* Adds every USB function in the build: the console and the keyboard. */
	err = usbd_register_all_classes(&km_usbd, USBD_SPEED_FS, 1, NULL);
	if (err) {
		return err;
	}

	/* Tells the PC this is a device with several functions. */
	usbd_device_set_code_triple(&km_usbd, USBD_SPEED_FS,
				    USB_BCC_MISCELLANEOUS, 0x02, 0x01);

	err = usbd_init(&km_usbd);
	if (err) {
		return err;
	}

	return usbd_enable(&km_usbd);
}
