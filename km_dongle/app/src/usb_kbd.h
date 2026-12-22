#ifndef USB_KBD_H_
#define USB_KBD_H_

#include <stdint.h>

/* A boot-protocol keyboard report: modifiers, reserved, six key codes. */
#define USB_KBD_REPORT_SIZE 8

/* A media key report: the USB key codes of up to two media keys that are
 * down, 16 bits each, low byte first. Zero means "no key".
 */
#define USB_MEDIA_REPORT_SIZE 4

/* Bring up USB with the keyboard, the media keys and the log console. */
int usb_kbd_init(void);

/* Queue one report for the PC. Safe to call from any thread, never blocks. */
int usb_kbd_send(const uint8_t report[USB_KBD_REPORT_SIZE]);
int usb_kbd_send_media(const uint8_t report[USB_MEDIA_REPORT_SIZE]);

#endif /* USB_KBD_H_ */
