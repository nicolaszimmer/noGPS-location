/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef PICO_WIFI_H
#define PICO_WIFI_H
#include <stdint.h>

#include "upload.h"
/* One upload of the log over Wi-Fi, with the chip's normal firmware: the only time that this program transmits. After a restart, before anything else has used the chip or room,
 * and another restart must follow. bytes: 150 KB. NULL, or what went wrong. */
const char *wifi_upload(const struct wifi_settings *w, const char *name, uint32_t (*seconds)(void), void *room, int bytes, int *sent);
#endif
