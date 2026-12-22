#ifndef USB_KBD_H_
#define USB_KBD_H_

#include <stdint.h>

/* A boot-protocol keyboard report: modifiers, reserved, six key codes. */
#define USB_KBD_REPORT_SIZE 8

/* Bring up USB with the keyboard interface and the log console. */
int usb_kbd_init(void);

/* Queue one report for the PC. Safe to call from any thread, never blocks. */
int usb_kbd_send(const uint8_t report[USB_KBD_REPORT_SIZE]);

#endif /* USB_KBD_H_ */
