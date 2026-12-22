#include <stdbool.h>
#include <string.h>

#include <zephyr/sys/util.h>

#include "media_keys.h"
#include "usb_kbd.h"

/* The USB HID name for the group that media keys belong to. */
#define PAGE_CONSUMER 0x0c

/* The highest key code our USB media interface can carry (see usb_kbd.c). */
#define USAGE_MAX 0x03ff

/* One media key: which report it is in, which bit, and its USB key code. */
struct media_key {
	uint8_t report_id;
	uint16_t bit;
	uint16_t usage;
	bool pressed;
};

static struct media_key keys[48];
static size_t key_count;

/* The last media key state sent to the PC. */
static uint8_t last_report[USB_MEDIA_REPORT_SIZE];

/* Tell the PC which media keys are down: up to two key codes, 16 bits each. */
static void send_state(void)
{
	uint8_t report[USB_MEDIA_REPORT_SIZE] = { 0 };
	size_t used = 0;

	for (size_t i = 0; i < key_count && used < sizeof(report); i++) {
		if (keys[i].pressed) {
			report[used++] = keys[i].usage & 0xff;
			report[used++] = keys[i].usage >> 8;
		}
	}

	if (memcmp(report, last_report, sizeof(report)) == 0) {
		return;
	}

	memcpy(last_report, report, sizeof(report));
	usb_kbd_send_media(report);
}

void media_keys_report(uint8_t report_id, const uint8_t *data, size_t len)
{
	bool ours = false;

	for (size_t i = 0; i < key_count; i++) {
		size_t byte = keys[i].bit / 8;

		if (keys[i].report_id != report_id || byte >= len) {
			continue;
		}

		keys[i].pressed = (data[byte] >> (keys[i].bit % 8)) & 1;
		ours = true;
	}

	if (ours) {
		send_state();
	}
}

void media_keys_reset(void)
{
	key_count = 0;
	send_state();
}

/* ---- Reading the report map ------------------------------------------- */

/* A report map is a list of items. Each starts with one byte that packs the
 * item's kind (type and tag) and how many value bytes follow it. Only the
 * items needed to locate one-bit media keys are understood; the rest are
 * skipped.
 */
#define ITEM_LONG 0xfe

#define TYPE_MAIN   0
#define TYPE_GLOBAL 1
#define TYPE_LOCAL  2

#define MAIN_INPUT 8

#define GLOBAL_USAGE_PAGE   0
#define GLOBAL_REPORT_SIZE  7
#define GLOBAL_REPORT_ID    8
#define GLOBAL_REPORT_COUNT 9

#define LOCAL_USAGE     0
#define LOCAL_USAGE_MIN 1

/* Bits in the value of an Input item. */
#define INPUT_CONSTANT BIT(0) /* padding, carries nothing */
#define INPUT_VARIABLE BIT(1) /* one field per key, not a list of key codes */

/* How many bits of each report have been described so far. */
struct report_fill {
	uint8_t report_id;
	uint16_t bits;
};

static uint16_t *fill_of(struct report_fill *fills, size_t *count, size_t max,
			 uint8_t report_id)
{
	for (size_t i = 0; i < *count; i++) {
		if (fills[i].report_id == report_id) {
			return &fills[i].bits;
		}
	}

	if (*count == max) {
		return NULL;
	}

	fills[*count].report_id = report_id;
	fills[*count].bits = 0;

	return &fills[(*count)++].bits;
}

static void add_key(uint8_t report_id, uint16_t bit, uint32_t page,
		    uint32_t usage)
{
	if (page != PAGE_CONSUMER || usage == 0 || usage > USAGE_MAX ||
	    key_count == ARRAY_SIZE(keys)) {
		return;
	}

	keys[key_count].report_id = report_id;
	keys[key_count].bit = bit;
	keys[key_count].usage = usage;
	keys[key_count].pressed = false;
	key_count++;
}

int media_keys_learn(const uint8_t *map, size_t len)
{
	/* Global items: they stay in force until changed. */
	uint32_t usage_page = 0;
	uint32_t report_size = 0;
	uint32_t report_count = 0;
	uint8_t report_id = 0;

	/* Local items: they apply to the next main item only. A usage given
	 * in four bytes carries its own page in the upper half.
	 */
	uint32_t usages[32];
	size_t usage_count = 0;
	bool usage_overflow = false;
	uint32_t usage_min = 0;
	bool has_usage_min = false;

	struct report_fill fills[16];
	size_t fill_count = 0;
	size_t i = 0;

	key_count = 0;

	while (i < len) {
		uint8_t prefix = map[i++];
		size_t size = prefix & 0x03;
		uint8_t type = (prefix >> 2) & 0x03;
		uint8_t tag = prefix >> 4;
		uint32_t value = 0;

		if (prefix == ITEM_LONG) {
			if (i >= len) {
				break;
			}
			i += 2 + map[i];
			continue;
		}

		if (size == 3) {
			size = 4;
		}

		if (i + size > len) {
			break;
		}

		for (size_t k = 0; k < size; k++) {
			value |= (uint32_t)map[i + k] << (8 * k);
		}
		i += size;

		if (type == TYPE_GLOBAL) {
			switch (tag) {
			case GLOBAL_USAGE_PAGE:
				usage_page = value;
				break;
			case GLOBAL_REPORT_SIZE:
				report_size = value;
				break;
			case GLOBAL_REPORT_ID:
				report_id = value;
				break;
			case GLOBAL_REPORT_COUNT:
				report_count = value;
				break;
			default:
				break;
			}
			continue;
		}

		if (type == TYPE_LOCAL) {
			if (tag == LOCAL_USAGE) {
				if (usage_count < ARRAY_SIZE(usages)) {
					usages[usage_count++] = value;
				} else {
					usage_overflow = true;
				}
			} else if (tag == LOCAL_USAGE_MIN) {
				usage_min = value;
				has_usage_min = true;
			}
			continue;
		}

		if (type != TYPE_MAIN) {
			continue;
		}

		if (tag == MAIN_INPUT) {
			uint16_t *bits = fill_of(fills, &fill_count,
						 ARRAY_SIZE(fills), report_id);
			bool one_bit_keys = !(value & INPUT_CONSTANT) &&
					    (value & INPUT_VARIABLE) &&
					    report_size == 1 && !usage_overflow;

			if (bits == NULL) {
				break;
			}

			for (uint32_t k = 0; one_bit_keys && k < report_count; k++) {
				uint32_t usage;

				if (usage_count > 0) {
					/* A short list: the last entry repeats. */
					usage = usages[MIN(k, usage_count - 1)];
				} else if (has_usage_min) {
					usage = usage_min + k;
				} else {
					break;
				}

				add_key(report_id, *bits + k,
					(usage >> 16) ? (usage >> 16) : usage_page,
					usage & 0xffff);
			}

			*bits += report_size * report_count;
		}

		/* Every main item uses up the local items before it. */
		usage_count = 0;
		usage_overflow = false;
		has_usage_min = false;
	}

	return key_count;
}
