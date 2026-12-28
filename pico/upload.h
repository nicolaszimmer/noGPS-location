/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Hands the log over to the server of server/, as 'pi5-lte-scan log --upload' does. Only what is said: the way there is somebody else's (wifi.c, or a test). */
#ifndef PICO_UPLOAD_H
#define PICO_UPLOAD_H
#include <stdbool.h>
#include <stdint.h>

/* In a sector of the flash of its own. Whoever has the Pico can read it. */
struct wifi_settings {
	char ssid[33], password[64], host[64], key[64];
	char country[3];
	uint8_t none;
	uint16_t every_min;		/* 0: only when asked */
};
extern const uint8_t *wifi_flash;	/* that sector; these two write there, see log.h */
extern void wifi_erase(void);
extern void wifi_program(const uint8_t page[256]);
bool wifi_settings_get(struct wifi_settings *w);	/* false: there are none */
void wifi_settings_put(const struct wifi_settings *w);	/* NULL: none from now on */

/* An encrypted connection. All wait until it is done, or too long. */
struct upload_link {
	const char *(*open)(const char *host);		/* NULL, or what is wrong */
	bool (*send)(const void *data, int bytes);
	int (*receive)(void *data, int most);		/* at least one byte; 0: the other side has closed it, or too long */
	void (*close)(void);
};
/* Asks the server for the time, which goes into the log, and sends all observations since the last time. room: at least 24 KB. NULL, or what went wrong. */
const char *upload_log(const struct wifi_settings *w, const char *name, const struct upload_link *link, uint32_t (*seconds)(void), char *room, int bytes, int *sent);
int upload_waiting(void);		/* observations not sent yet */
/* wifi: tells what is set, but no password and no key. wifi ssid|password|host|key HEX: a part; wifi save CC MINUTES: from now on; wifi off. NULL, or what is wrong */
const char *wifi_obeys(char *words);
#endif
