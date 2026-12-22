#ifndef MEDIA_KEYS_H_
#define MEDIA_KEYS_H_

#include <stddef.h>
#include <stdint.h>

/* Media keys (volume, mute, eject, brightness and so on) do not travel in the
 * keyboard report. Each keyboard packs them into extra reports in its own way
 * and describes that packing in its "report map". This module reads the map,
 * then translates those reports into one fixed format for the PC.
 */

/* Work out from the keyboard's report map where its media keys are.
 * Returns how many were found.
 */
int media_keys_learn(const uint8_t *map, size_t len);

/* Handle one report from the keyboard. Reports without media keys are
 * ignored.
 */
void media_keys_report(uint8_t report_id, const uint8_t *data, size_t len);

/* Forget the keyboard's layout and release any media key still held. */
void media_keys_reset(void);

#endif /* MEDIA_KEYS_H_ */
