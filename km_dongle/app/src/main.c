#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/bluetooth/hci.h>
#include <bluetooth/scan.h>
#include <bluetooth/gatt_dm.h>
#include <bluetooth/services/hogp.h>

#include "usb_kbd.h"

LOG_MODULE_REGISTER(km_dongle, LOG_LEVEL_INF);

static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);
static const struct gpio_dt_spec button = GPIO_DT_SPEC_GET(DT_ALIAS(sw0), gpios);

/* The one keyboard we are connecting or connected to, or NULL. */
static struct bt_conn *kbd_conn;

/* ---- Scanning --------------------------------------------------------- */

static void scan_start(void)
{
	int err = bt_scan_start(BT_SCAN_TYPE_SCAN_ACTIVE);

	if (err && err != -EALREADY) {
		LOG_ERR("Scan start failed (%d)", err);
		return;
	}

	LOG_INF("Scanning for a HID keyboard");
}

static void try_connect(struct bt_scan_device_info *info)
{
	int err;

	if (kbd_conn) {
		return;
	}

	/* The radio cannot scan and start a connection at the same time. */
	bt_scan_stop();

	err = bt_conn_le_create(info->recv_info->addr, BT_CONN_LE_CREATE_CONN,
				info->conn_param, &kbd_conn);
	if (err) {
		LOG_ERR("Connect failed (%d)", err);
		kbd_conn = NULL;
		scan_start();
	}
}

/* An advertiser that lists the HID service: a keyboard in pairing mode. */
static void scan_filter_match(struct bt_scan_device_info *info,
			      struct bt_scan_filter_match *match,
			      bool connectable)
{
	char addr[BT_ADDR_LE_STR_LEN];

	bt_addr_le_to_str(info->recv_info->addr, addr, sizeof(addr));
	LOG_INF("HID device found: %s", addr);

	if (connectable) {
		try_connect(info);
	}
}

/* A bonded keyboard calling us by address: it wants to reconnect. */
static void scan_filter_no_match(struct bt_scan_device_info *info,
				 bool connectable)
{
	if (info->recv_info->adv_type == BT_GAP_ADV_TYPE_ADV_DIRECT_IND) {
		LOG_INF("Bonded device is calling us");
		try_connect(info);
	}
}

BT_SCAN_CB_INIT(scan_cb, scan_filter_match, scan_filter_no_match, NULL, NULL);

static int scan_init(void)
{
	struct bt_scan_init_param param = {
		.connect_if_match = false,
		.scan_param = NULL,
		.conn_param = BT_LE_CONN_PARAM_DEFAULT,
	};
	int err;

	bt_scan_init(&param);
	bt_scan_cb_register(&scan_cb);

	err = bt_scan_filter_add(BT_SCAN_FILTER_TYPE_UUID, BT_UUID_HIDS);
	if (err) {
		return err;
	}

	return bt_scan_filter_enable(BT_SCAN_UUID_FILTER, false);
}

/* ---- HID over Bluetooth ----------------------------------------------- */

/* Our view of the keyboard's HID service: its reports and how to reach them. */
static struct bt_hogp hogp;

/* The HHKB sends its keys as report 1, already in the 8-byte layout of a USB
 * boot keyboard (modifiers, reserved, six key codes), so it can go to the PC
 * unchanged. Reports 2 to 5 are one byte each and are not forwarded yet.
 * These numbers were observed on an HHKB Professional Hybrid Type-S.
 */
#define KBD_REPORT_ID 1

/* The last key state sent to the PC. */
static uint8_t last_keys[USB_KBD_REPORT_SIZE];

static void forward_keys(const uint8_t *keys)
{
	/* The keyboard repeats some reports; the PC only needs changes. */
	if (memcmp(keys, last_keys, sizeof(last_keys)) == 0) {
		return;
	}

	memcpy(last_keys, keys, sizeof(last_keys));
	usb_kbd_send(keys);
}

/* Without this, a key held when the link drops would repeat forever. */
static void release_all_keys(void)
{
	static const uint8_t none[USB_KBD_REPORT_SIZE];

	forward_keys(none);
}

/* Called for every report the keyboard sends, i.e. on each key change. */
static uint8_t report_received(struct bt_hogp *hogp_ctx,
			       struct bt_hogp_rep_info *rep,
			       uint8_t err, const uint8_t *data)
{
	char text[3 * 16 + 1] = "";
	size_t size;

	if (!data) {
		return BT_GATT_ITER_STOP;
	}

	size = MIN(bt_hogp_rep_size(rep), 16);
	for (size_t i = 0; i < size; i++) {
		snprintk(&text[3 * i], 4, " %02x", data[i]);
	}

	LOG_INF("Report id %u:%s", bt_hogp_rep_id(rep), text);

	if (bt_hogp_rep_id(rep) == KBD_REPORT_ID &&
	    bt_hogp_rep_size(rep) == USB_KBD_REPORT_SIZE) {
		forward_keys(data);
	}

	return BT_GATT_ITER_CONTINUE;
}

/* Ask the keyboard to send us every input report it has. */
static void hid_ready_work_fn(struct k_work *work)
{
	struct bt_hogp_rep_info *rep = NULL;
	int err;

	LOG_INF("HID service ready");

	while ((rep = bt_hogp_rep_next(&hogp, rep)) != NULL) {
		if (bt_hogp_rep_type(rep) != BT_HIDS_REPORT_TYPE_INPUT) {
			continue;
		}

		err = bt_hogp_rep_subscribe(&hogp, rep, report_received);
		if (err) {
			LOG_ERR("Subscribe to report id %u failed (%d)",
				bt_hogp_rep_id(rep), err);
		} else {
			LOG_INF("Subscribed to input report id %u",
				bt_hogp_rep_id(rep));
		}
	}

	LOG_INF("Boot keyboard report: %s",
		hogp.rep_boot.kbd_inp ? "offered" : "not offered");
}

static K_WORK_DEFINE(hid_ready_work, hid_ready_work_fn);

static void hogp_ready(struct bt_hogp *hogp_ctx)
{
	k_work_submit(&hid_ready_work);
}

static void hogp_prep_error(struct bt_hogp *hogp_ctx, int err)
{
	LOG_ERR("HID service setup failed (%d)", err);
}

static const struct bt_hogp_init_params hogp_params = {
	.ready_cb = hogp_ready,
	.prep_error_cb = hogp_prep_error,
};

/* Discovery: ask the keyboard for the contents of its HID service. */
static void discovery_completed(struct bt_gatt_dm *dm, void *context)
{
	int err;

	LOG_INF("HID service found");

	err = bt_hogp_handles_assign(dm, &hogp);
	if (err) {
		LOG_ERR("Could not read the HID service (%d)", err);
	}

	bt_gatt_dm_data_release(dm);
}

static void discovery_not_found(struct bt_conn *conn, void *context)
{
	LOG_ERR("This device has no HID service");
}

static void discovery_error(struct bt_conn *conn, int err, void *context)
{
	LOG_ERR("Discovery failed (%d)", err);
}

static const struct bt_gatt_dm_cb discovery_cb = {
	.completed = discovery_completed,
	.service_not_found = discovery_not_found,
	.error_found = discovery_error,
};

/* ---- Connection ------------------------------------------------------- */

static void connected(struct bt_conn *conn, uint8_t conn_err)
{
	int err;

	if (conn != kbd_conn) {
		return;
	}

	if (conn_err) {
		LOG_ERR("Connection failed (0x%02x)", conn_err);
		bt_conn_unref(kbd_conn);
		kbd_conn = NULL;
		scan_start();
		return;
	}

	LOG_INF("Connected");
	gpio_pin_set_dt(&led, 1);

	/* Ask for an encrypted link. This starts pairing, or reuses the bond. */
	err = bt_conn_set_security(conn, BT_SECURITY_L2);
	if (err == -ENOMEM) {
		LOG_ERR("Already bonded to another keyboard. Hold SW1 for 3 s to forget it.");
	} else if (err) {
		LOG_ERR("Security request failed (%d)", err);
	}
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	if (conn != kbd_conn) {
		return;
	}

	LOG_INF("Disconnected (reason 0x%02x)", reason);
	gpio_pin_set_dt(&led, 0);
	release_all_keys();

	k_work_cancel(&hid_ready_work);
	if (bt_hogp_assign_check(&hogp)) {
		bt_hogp_release(&hogp);
	}

	bt_conn_unref(kbd_conn);
	kbd_conn = NULL;
	scan_start();
}

static void security_changed(struct bt_conn *conn, bt_security_t level,
			     enum bt_security_err sec_err)
{
	int err;

	if (sec_err) {
		LOG_ERR("Security failed (level %u, err %d)", level, sec_err);
		return;
	}

	LOG_INF("Link encrypted (level %u)", level);

	/* This callback can fire again later; discover only once. */
	if (bt_hogp_assign_check(&hogp)) {
		return;
	}

	/* The keyboard only reveals its HID service on an encrypted link. */
	err = bt_gatt_dm_start(conn, BT_UUID_HIDS, &discovery_cb, NULL);
	if (err) {
		LOG_ERR("Could not start discovery (%d)", err);
	}
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = connected,
	.disconnected = disconnected,
	.security_changed = security_changed,
};

/* ---- Pairing ---------------------------------------------------------- */

static void passkey_display(struct bt_conn *conn, unsigned int passkey)
{
	LOG_INF("Type %06u on the keyboard, then Enter", passkey);
}

static void pairing_cancel(struct bt_conn *conn)
{
	LOG_WRN("Pairing cancelled");
}

static void pairing_complete(struct bt_conn *conn, bool bonded)
{
	LOG_INF("Pairing complete, bonded: %d", bonded);
}

static void pairing_failed(struct bt_conn *conn, enum bt_security_err reason)
{
	LOG_ERR("Pairing failed (reason %d)", reason);
}

/* Offering only passkey_display tells the keyboard "I have a display". */
static struct bt_conn_auth_cb auth_callbacks = {
	.passkey_display = passkey_display,
	.cancel = pairing_cancel,
};

static struct bt_conn_auth_info_cb auth_info_callbacks = {
	.pairing_complete = pairing_complete,
	.pairing_failed = pairing_failed,
};

/* ---- Button ----------------------------------------------------------- */

/* SW1 held for three seconds erases the stored bond, so the keyboard can be
 * paired again. A short press types the letter "a" over USB, as a test.
 */
#define FORGET_HOLD K_SECONDS(3)

static void forget_work_fn(struct k_work *work)
{
	int err = bt_unpair(BT_ID_DEFAULT, BT_ADDR_LE_ANY);

	if (err) {
		LOG_ERR("Could not erase the bond (%d)", err);
		return;
	}

	LOG_WRN("Bond erased");

	/* Drop a keyboard we could not pair with, so it reconnects and pairs. */
	if (kbd_conn) {
		bt_conn_disconnect(kbd_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}
}

static void test_key_work_fn(struct k_work *work)
{
	/* Key code 0x04 is "a". Byte 2 is the first of the six key slots. */
	static const uint8_t press[USB_KBD_REPORT_SIZE] = { [2] = 0x04 };
	static const uint8_t release[USB_KBD_REPORT_SIZE];

	LOG_INF("Typing a test key");
	usb_kbd_send(press);
	usb_kbd_send(release);
}

static K_WORK_DELAYABLE_DEFINE(forget_work, forget_work_fn);
static K_WORK_DEFINE(test_key_work, test_key_work_fn);
static struct gpio_callback button_cb;

/* Runs in interrupt context, where Bluetooth and USB calls are not allowed,
 * so it only hands jobs to a worker thread.
 */
static void button_changed(const struct device *port, struct gpio_callback *cb,
			   uint32_t pins)
{
	static int64_t last_edge;
	int64_t now = k_uptime_get();

	/* A mechanical switch bounces for a few milliseconds; ignore that. */
	if (now - last_edge < 30) {
		return;
	}
	last_edge = now;

	if (gpio_pin_get_dt(&button) > 0) {
		/* Pressed: start the three-second countdown. */
		k_work_schedule(&forget_work, FORGET_HOLD);
	} else if (k_work_delayable_is_pending(&forget_work)) {
		/* Released early: it was a short press. */
		k_work_cancel_delayable(&forget_work);
		k_work_submit(&test_key_work);
	}
}

static int button_init(void)
{
	int err;

	if (!gpio_is_ready_dt(&button)) {
		return -ENODEV;
	}

	err = gpio_pin_configure_dt(&button, GPIO_INPUT);
	if (err) {
		return err;
	}

	gpio_init_callback(&button_cb, button_changed, BIT(button.pin));
	gpio_add_callback(button.port, &button_cb);

	return gpio_pin_interrupt_configure_dt(&button, GPIO_INT_EDGE_BOTH);
}

/* ---- Start-up --------------------------------------------------------- */

int main(void)
{
	int err;

	if (!gpio_is_ready_dt(&led)) {
		LOG_ERR("LED is not ready");
		return 0;
	}

	gpio_pin_configure_dt(&led, GPIO_OUTPUT_INACTIVE);

	/* USB first: the log console travels over it. */
	err = usb_kbd_init();
	if (err) {
		LOG_ERR("USB failed to start (%d)", err);
		return 0;
	}

	bt_hogp_init(&hogp, &hogp_params);

	bt_conn_auth_cb_register(&auth_callbacks);
	bt_conn_auth_info_cb_register(&auth_info_callbacks);

	err = bt_enable(NULL);
	if (err) {
		LOG_ERR("Bluetooth failed to start (%d)", err);
		return 0;
	}

	/* Loads our identity and any stored bond from flash. */
	settings_load();

	err = button_init();
	if (err) {
		LOG_ERR("Button setup failed (%d)", err);
		return 0;
	}

	err = scan_init();
	if (err) {
		LOG_ERR("Scan setup failed (%d)", err);
		return 0;
	}

	scan_start();
	return 0;
}
