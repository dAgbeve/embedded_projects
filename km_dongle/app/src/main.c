#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/bluetooth/hci.h>
#include <bluetooth/scan.h>
#include <bluetooth/gatt_dm.h>
#include <bluetooth/services/hogp.h>

#include "media_keys.h"
#include "usb_kbd.h"

LOG_MODULE_REGISTER(km_dongle, LOG_LEVEL_INF);

/* Green LD1: lit while a keyboard is connected. */
static const struct gpio_dt_spec led_link = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);
/* Blue LD2: blinks while a new keyboard may be paired. */
static const struct gpio_dt_spec led_pair = GPIO_DT_SPEC_GET(DT_ALIAS(led3), gpios);
/* Red LD2: lights for a moment when all keyboards have been forgotten. */
static const struct gpio_dt_spec led_forget = GPIO_DT_SPEC_GET(DT_ALIAS(led1), gpios);
static const struct gpio_dt_spec button = GPIO_DT_SPEC_GET(DT_ALIAS(sw0), gpios);

/* Several keyboards can be remembered, but only one is connected at a time:
 * this is the one we are connecting or connected to, or NULL.
 */
static struct bt_conn *kbd_conn;

/* True while a new keyboard may be paired. See "Pairing" below. */
static bool pairing_window;

/* True if the keyboard we connected to was already bonded with us. */
static bool bonded_at_connect;

/* True if the pairing in progress showed a passkey. */
static bool passkey_shown;

/* True once the keyboard has proven it is ours: a bonded keyboard that
 * encrypted the link with the stored key, or a new one that just paired with
 * a passkey. Only then do its keys reach the PC.
 */
static bool link_trusted;

/* ---- Scanning --------------------------------------------------------- */

static void scan_start(void)
{
	int err = bt_scan_start(BT_SCAN_TYPE_SCAN_ACTIVE);

	if (err && err != -EALREADY) {
		LOG_ERR("Scan start failed (%d)", err);
		return;
	}

	LOG_INF("Scanning");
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

/* An advertiser that lists the HID service. */
static void scan_filter_match(struct bt_scan_device_info *info,
			      struct bt_scan_filter_match *match,
			      bool connectable)
{
	const bt_addr_le_t *addr = info->recv_info->addr;
	bool bonded = bt_le_bond_exists(BT_ID_DEFAULT, addr);
	char text[BT_ADDR_LE_STR_LEN];

	if (!connectable) {
		return;
	}

	/* Strangers are only welcome while the pairing window is open, and
	 * while it is open the keyboards we already know have to wait.
	 */
	if (bonded == pairing_window) {
		return;
	}

	bt_addr_le_to_str(addr, text, sizeof(text));
	LOG_INF("%s keyboard found: %s", bonded ? "Bonded" : "New", text);
	try_connect(info);
}

/* A bonded keyboard calling us by address: it wants to reconnect. */
static void scan_filter_no_match(struct bt_scan_device_info *info,
				 bool connectable)
{
	if (!pairing_window &&
	    info->recv_info->adv_type == BT_GAP_ADV_TYPE_ADV_DIRECT_IND &&
	    bt_le_bond_exists(BT_ID_DEFAULT, info->recv_info->addr)) {
		LOG_INF("Bonded keyboard is calling us");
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
 * unchanged. This number was observed on an HHKB Professional Hybrid Type-S.
 * Its other reports carry the media keys; see media_keys.c.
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

/* Called for every report the keyboard sends, i.e. on each key change.
 * Deliberately not logged: the serial console would become a keylogger.
 */
static uint8_t report_received(struct bt_hogp *hogp_ctx,
			       struct bt_hogp_rep_info *rep,
			       uint8_t err, const uint8_t *data)
{
	if (!data) {
		return BT_GATT_ITER_STOP;
	}

	if (!link_trusted) {
		return BT_GATT_ITER_CONTINUE;
	}

	if (bt_hogp_rep_id(rep) == KBD_REPORT_ID &&
	    bt_hogp_rep_size(rep) == USB_KBD_REPORT_SIZE) {
		forward_keys(data);
	} else {
		media_keys_report(bt_hogp_rep_id(rep), data,
				  bt_hogp_rep_size(rep));
	}

	return BT_GATT_ITER_CONTINUE;
}

/* The keyboard's report map: its own description of every report it sends.
 * It is longer than one Bluetooth packet, so it arrives in pieces.
 */
static uint8_t report_map[512];
static size_t report_map_len;

static void report_map_done(void)
{
	int found = media_keys_learn(report_map, report_map_len);

	if (found > 0) {
		LOG_INF("Media keys: %d found in the report map", found);
	} else {
		LOG_WRN("Media keys: none found in the report map");
		LOG_HEXDUMP_WRN(report_map, report_map_len, "Report map");
	}
}

static void report_map_piece(struct bt_hogp *hogp_ctx, uint8_t err,
			     const uint8_t *data, size_t size, size_t offset)
{
	struct bt_conn *conn = bt_hogp_conn(hogp_ctx);
	size_t full;

	/* The keyboard left while we were reading. */
	if (!conn) {
		return;
	}

	/* A piece smaller than a full packet is the last one. */
	full = bt_gatt_get_mtu(conn) - 1;

	if (err || !data) {
		size = 0;
	}

	size = MIN(size, sizeof(report_map) - report_map_len);
	if (size > 0) {
		memcpy(&report_map[report_map_len], data, size);
		report_map_len += size;
	}

	if (size == full &&
	    bt_hogp_map_read(hogp_ctx, report_map_piece, report_map_len,
			     K_NO_WAIT) == 0) {
		return;
	}

	report_map_done();
}

/* The stack can only have a few requests to the keyboard under way at once
 * (CONFIG_BT_ATT_TX_COUNT), and the subscriptions in hid_ready_work_fn() use
 * them all. So the report map is asked for a moment later, and asked again
 * if there is still no room.
 */
#define REPORT_MAP_RETRY K_MSEC(100)
#define REPORT_MAP_TRIES 30

static int report_map_tries;

static void report_map_work_fn(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	int err;

	if (!bt_hogp_ready_check(&hogp)) {
		return;
	}

	report_map_len = 0;
	err = bt_hogp_map_read(&hogp, report_map_piece, 0, K_NO_WAIT);
	if (err == 0) {
		return;
	}

	if ((err == -ENOMEM || err == -EBUSY || err == -EAGAIN) &&
	    ++report_map_tries < REPORT_MAP_TRIES) {
		k_work_schedule(dwork, REPORT_MAP_RETRY);
		return;
	}

	LOG_ERR("Could not read the report map (%d)", err);
}

static K_WORK_DELAYABLE_DEFINE(report_map_work, report_map_work_fn);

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

	/* Then find out which of those reports carry media keys. */
	report_map_tries = 0;
	k_work_schedule(&report_map_work, REPORT_MAP_RETRY);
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

	bonded_at_connect = bt_le_bond_exists(BT_ID_DEFAULT, bt_conn_get_dst(conn));
	passkey_shown = false;
	link_trusted = false;

	LOG_INF("Connected to a %s keyboard", bonded_at_connect ? "bonded" : "new");
	gpio_pin_set_dt(&led_link, 1);

	/* Ask for an encrypted link. This starts pairing, or reuses the bond. */
	err = bt_conn_set_security(conn, BT_SECURITY_L2);
	if (err) {
		LOG_ERR("Security request failed (%d)", err);
		bt_conn_disconnect(conn, BT_HCI_ERR_AUTH_FAIL);
	}
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	if (conn != kbd_conn) {
		return;
	}

	LOG_INF("Disconnected (reason 0x%02x)", reason);
	gpio_pin_set_dt(&led_link, 0);
	link_trusted = false;
	release_all_keys();
	media_keys_reset();

	k_work_cancel(&hid_ready_work);
	k_work_cancel_delayable(&report_map_work);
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

		/* A link that already proved itself stays up: this was only a
		 * refused attempt to pair again on top of it.
		 */
		if (!link_trusted) {
			bt_conn_disconnect(conn, BT_HCI_ERR_AUTH_FAIL);
		}
		return;
	}

	LOG_INF("Link encrypted (level %u)", level);

	/* Outside the pairing window pairing_accept() refuses every pairing,
	 * so the link can only have been encrypted with the stored key, which
	 * proves this is our keyboard. A new keyboard is trusted later, when
	 * pairing completes with a passkey.
	 */
	if (bonded_at_connect && !pairing_window) {
		link_trusted = true;
	}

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

/* A new keyboard is accepted only during the pairing window, which opens when
 * SW1 is held and closes after a minute or once a keyboard has paired. The
 * rest of the time the dongle talks to its bonded keyboards and nothing else.
 *
 * Up to CONFIG_BT_MAX_PAIRED keyboards are remembered. Pairing one more makes
 * the Bluetooth stack forget the one that has gone unused the longest.
 */
#define PAIRING_WINDOW K_SECONDS(60)

static void blink_timer_fn(struct k_timer *timer)
{
	gpio_pin_toggle_dt(&led_pair);
}

static K_TIMER_DEFINE(blink_timer, blink_timer_fn, NULL);

static void pairing_window_close(void)
{
	pairing_window = false;
	k_timer_stop(&blink_timer);
	gpio_pin_set_dt(&led_pair, 0);
}

static void pairing_timeout_work_fn(struct k_work *work)
{
	if (!pairing_window) {
		return;
	}

	LOG_INF("Pairing window closed, no keyboard was paired");
	pairing_window_close();

	/* Drop a keyboard that connected but never finished pairing. */
	if (kbd_conn && !link_trusted) {
		bt_conn_disconnect(kbd_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}
}

static K_WORK_DELAYABLE_DEFINE(pairing_timeout_work, pairing_timeout_work_fn);

/* Accept one more keyboard for a minute. The keyboards already paired stay
 * paired, but the connected one is dropped to free the radio for the new one.
 */
static void pairing_window_open(void)
{
	pairing_window = true;
	k_timer_start(&blink_timer, K_NO_WAIT, K_MSEC(250));
	k_work_reschedule(&pairing_timeout_work, PAIRING_WINDOW);

	if (kbd_conn) {
		bt_conn_disconnect(kbd_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}

	LOG_WRN("Pairing window open for 60 s");
}

static void forget_led_off(struct k_timer *timer)
{
	gpio_pin_set_dt(&led_forget, 0);
}

static K_TIMER_DEFINE(forget_led_timer, forget_led_off, NULL);

/* Forget every keyboard. The pairing window stays open for a fresh start. */
static void forget_all(void)
{
	int err = bt_unpair(BT_ID_DEFAULT, BT_ADDR_LE_ANY);

	if (err) {
		LOG_ERR("Could not erase the bonds (%d)", err);
		return;
	}

	gpio_pin_set_dt(&led_forget, 1);
	k_timer_start(&forget_led_timer, K_SECONDS(1), K_NO_WAIT);
	k_work_reschedule(&pairing_timeout_work, PAIRING_WINDOW);

	LOG_WRN("All keyboards forgotten");
}

/* The dongle has no display, so it shows the passkey by typing it on the PC
 * through its own USB keyboard interface. Click into any text field first.
 */
static unsigned int passkey_to_type;

static void type_passkey_work_fn(struct k_work *work)
{
	static const uint8_t release[USB_KBD_REPORT_SIZE];
	char digits[7];

	snprintk(digits, sizeof(digits), "%06u", passkey_to_type);

	for (size_t i = 0; i < 6; i++) {
		uint8_t press[USB_KBD_REPORT_SIZE] = { 0 };

		/* USB key codes: "1" to "9" are 0x1e to 0x26, "0" is 0x27. */
		press[2] = (digits[i] == '0') ? 0x27 : 0x1e + (digits[i] - '1');

		usb_kbd_send(press);
		usb_kbd_send(release);
	}
}

static K_WORK_DEFINE(type_passkey_work, type_passkey_work_fn);

/* What the other side says it has, in its answer to our pairing request. */
#define IO_KEYBOARD_ONLY    0x02
#define IO_KEYBOARD_DISPLAY 0x04
#define AUTH_REQ_BONDING    0x01

/* Asked before any pairing proceeds. Pairing is refused outside the window,
 * and inside it for a device that has no keys to type a passkey on or that
 * would not remember us.
 */
static enum bt_security_err pairing_accept(struct bt_conn *conn,
					   const struct bt_conn_pairing_feat *const feat)
{
	if (!pairing_window) {
		LOG_WRN("Pairing refused: the pairing window is closed");
		return BT_SECURITY_ERR_PAIR_NOT_ALLOWED;
	}

	if (feat->io_capability != IO_KEYBOARD_ONLY &&
	    feat->io_capability != IO_KEYBOARD_DISPLAY) {
		LOG_WRN("Pairing refused: the device cannot take a passkey");
		return BT_SECURITY_ERR_PAIR_NOT_ALLOWED;
	}

	if (!(feat->auth_req & AUTH_REQ_BONDING)) {
		LOG_WRN("Pairing refused: the device would not store the bond");
		return BT_SECURITY_ERR_PAIR_NOT_ALLOWED;
	}

	return BT_SECURITY_ERR_SUCCESS;
}

static void passkey_display(struct bt_conn *conn, unsigned int passkey)
{
	passkey_shown = true;
	passkey_to_type = passkey;
	k_work_submit(&type_passkey_work);

	LOG_INF("Passkey %06u: type it on the new keyboard, then Enter", passkey);
}

static void pairing_cancel(struct bt_conn *conn)
{
	LOG_WRN("Pairing cancelled");
}

/* A device that paired without a passkey could be anyone nearby. Forget it
 * again, and only it; forgetting a connected device also disconnects it.
 */
static void reject_work_fn(struct k_work *work)
{
	if (kbd_conn) {
		bt_unpair(BT_ID_DEFAULT, bt_conn_get_dst(kbd_conn));
	}
}

static K_WORK_DEFINE(reject_work, reject_work_fn);

static void pairing_complete(struct bt_conn *conn, bool bonded)
{
	if (!passkey_shown || !bonded) {
		LOG_WRN("Refusing a device that paired without a passkey");
		k_work_submit(&reject_work);
		return;
	}

	LOG_INF("Keyboard paired");
	link_trusted = true;

	k_work_cancel_delayable(&pairing_timeout_work);
	pairing_window_close();
}

static void pairing_failed(struct bt_conn *conn, enum bt_security_err reason)
{
	LOG_ERR("Pairing failed (reason %d)", reason);

	if (!link_trusted) {
		bt_conn_disconnect(conn, BT_HCI_ERR_AUTH_FAIL);
	}
}

/* Offering only passkey_display tells the keyboard "I have a display". */
static struct bt_conn_auth_cb auth_callbacks = {
	.pairing_accept = pairing_accept,
	.passkey_display = passkey_display,
	.cancel = pairing_cancel,
};

/* Called for each keyboard that is forgotten, whoever decided it: the
 * button, or the stack making room for a new keyboard.
 */
static void bond_deleted(uint8_t id, const bt_addr_le_t *peer)
{
	char text[BT_ADDR_LE_STR_LEN];

	bt_addr_le_to_str(peer, text, sizeof(text));
	LOG_INF("Forgot keyboard %s", text);
}

static struct bt_conn_auth_info_cb auth_info_callbacks = {
	.pairing_complete = pairing_complete,
	.pairing_failed = pairing_failed,
	.bond_deleted = bond_deleted,
};

/* ---- Button ----------------------------------------------------------- */

/* Holding SW1 for three seconds opens the pairing window, to add a keyboard.
 * Holding it on, for ten seconds in all, forgets every keyboard.
 */
#define PAIR_HOLD   K_SECONDS(3)
#define FORGET_HOLD K_SECONDS(10)

static void pair_hold_work_fn(struct k_work *work)
{
	pairing_window_open();
}

static void forget_hold_work_fn(struct k_work *work)
{
	forget_all();
}

static K_WORK_DELAYABLE_DEFINE(pair_hold_work, pair_hold_work_fn);
static K_WORK_DELAYABLE_DEFINE(forget_hold_work, forget_hold_work_fn);
static struct gpio_callback button_cb;

/* Runs in interrupt context, where Bluetooth calls are not allowed, so it
 * only starts or stops a countdown that a worker thread acts on.
 */
static void button_changed(const struct device *port, struct gpio_callback *cb,
			   uint32_t pins)
{
	if (gpio_pin_get_dt(&button) > 0) {
		k_work_schedule(&pair_hold_work, PAIR_HOLD);
		k_work_schedule(&forget_hold_work, FORGET_HOLD);
	} else {
		k_work_cancel_delayable(&pair_hold_work);
		k_work_cancel_delayable(&forget_hold_work);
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

static void count_bond(const struct bt_bond_info *info, void *user_data)
{
	int *count = user_data;

	(*count)++;
}

int main(void)
{
	int bonds = 0;
	int err;

	if (!gpio_is_ready_dt(&led_link) || !gpio_is_ready_dt(&led_pair) ||
	    !gpio_is_ready_dt(&led_forget)) {
		LOG_ERR("LEDs are not ready");
		return 0;
	}

	gpio_pin_configure_dt(&led_link, GPIO_OUTPUT_INACTIVE);
	gpio_pin_configure_dt(&led_pair, GPIO_OUTPUT_INACTIVE);
	gpio_pin_configure_dt(&led_forget, GPIO_OUTPUT_INACTIVE);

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

	bt_foreach_bond(BT_ID_DEFAULT, count_bond, &bonds);
	if (bonds == 0) {
		LOG_INF("No keyboard paired. Hold SW1 for 3 s to pair one.");
	} else {
		LOG_INF("Keyboards paired: %d of %d", bonds, CONFIG_BT_MAX_PAIRED);
	}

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
