#ifndef LOCACHY_INPUT_MATCH_H
#define LOCACHY_INPUT_MATCH_H

#include <stddef.h>
#include <stdint.h>

/* Return codes marked in held[0..max_code) that are no longer down, up to
 * out_cap entries, or -1 on ioctl failure. */
int base_evdev_sync_released(int fd, const uint8_t *held, size_t max_code, uint16_t *out_codes, size_t out_cap);

#endif
