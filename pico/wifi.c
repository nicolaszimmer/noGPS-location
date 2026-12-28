/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "wifi.h"

#include <stdio.h>
#include <string.h>

#include "lwip/altcp_tls.h"
#include "lwip/dns.h"
#include "mbedtls/ssl.h"
#include "pico/cyw43_arch.h"
#include "pico/stdlib.h"

enum { join_ms = 20000, wait_ms = 20000, text_bytes = 28 * 1024, piece = 2048 };
unsigned char *wifi_heap;			/* lwipopts.h */
extern const uint8_t wifi_roots[], wifi_roots_end[];

static struct altcp_tls_config *trust;
static struct altcp_pcb *pcb;
static struct pbuf *came;			/* and has not been taken yet */
static uint16_t taken;				/* of its first piece */
static bool connected, closed, found, answered;
static ip_addr_t address;

/* Polls until the thing is there, or too long. */
static bool wait_until(bool (*there)(void))
{
	const absolute_time_t end = make_timeout_time_ms(wait_ms);
	while (!there()) {
		if (time_reached(end)) return false;
		cyw43_arch_poll();
		if (!there()) cyw43_arch_wait_for_work_until(make_timeout_time_ms(20));
	}
	return true;
}
static bool is_answered(void) { return answered; }
static bool is_connected(void) { return connected || closed; }
static bool has_come(void) { return came || closed; }

static void on_name(const char *name, const ip_addr_t *is, void *arg)
{
	(void)name, (void)arg;
	if (is) address = *is, found = true;
	answered = true;
}
static err_t on_connected(void *arg, struct altcp_pcb *p, err_t e) { (void)arg, (void)p; connected = e == ERR_OK, closed |= e != ERR_OK; return ERR_OK; }
static void on_error(void *arg, err_t e) { (void)arg, (void)e; pcb = NULL, closed = true; }		/* lwIP has thrown it away */
static err_t on_data(void *arg, struct altcp_pcb *p, struct pbuf *b, err_t e)
{
	(void)arg, (void)p, (void)e;
	if (!b) closed = true;
	else if (came) pbuf_cat(came, b);
	else came = b, taken = 0;
	return ERR_OK;
}

static void link_close(void)
{
	if (came) pbuf_free(came), came = NULL;
	if (pcb) {
		altcp_arg(pcb, NULL), altcp_recv(pcb, NULL), altcp_err(pcb, NULL);
		if (altcp_close(pcb) != ERR_OK) altcp_abort(pcb);
		pcb = NULL;
	}
	for (int k = 0; k < 10; k++) cyw43_arch_poll(), sleep_ms(20);		/* the good-bye still has to get out */
	if (trust) altcp_tls_free_config(trust), trust = NULL;
}

static const char *link_open(const char *host)
{
	connected = closed = found = answered = false;
	trust = altcp_tls_create_config_client(wifi_roots, (size_t)(wifi_roots_end - wifi_roots));
	if (!trust || !(pcb = altcp_tls_new(trust, IPADDR_TYPE_V4))) return "wifi: too little memory";
	/* Whose certificate it has to be; that it has to be a good one is in lwipopts.h */
	if (mbedtls_ssl_set_hostname(altcp_tls_context(pcb), host)) return "wifi: too little memory";
	altcp_recv(pcb, on_data), altcp_err(pcb, on_error);
	const err_t e = dns_gethostbyname(host, &address, on_name, NULL);
	if (e == ERR_OK) found = true;
	else if (e != ERR_INPROGRESS || !wait_until(is_answered) || !found) return "wifi: no such server";
	if (altcp_connect(pcb, &address, 443, on_connected) != ERR_OK || !wait_until(is_connected) || !connected) return "wifi: no trusted connection";
	return NULL;
}

static const uint8_t *rest;
static int left;
static bool is_written(void)
{
	while (left && !closed && pcb) {
		/* lwIP says how much its connection still takes, but one encrypted record takes 4 KB at most (mbedtls_config.h); and one that is only half gone would go twice */
		const int n = left < piece ? left : piece;
		if (altcp_sndbuf(pcb) < n) return false;
		const err_t e = altcp_write(pcb, rest, (uint16_t)n, TCP_WRITE_FLAG_COPY);
		if (e == ERR_MEM) return altcp_output(pcb), false;
		if (e != ERR_OK) { closed = true; break; }
		rest += n, left -= n;
	}
	if (pcb) altcp_output(pcb);
	return true;
}
static bool link_send(const void *data, int bytes)
{
	rest = data, left = bytes;
	return wait_until(is_written) && !closed;
}

static int link_receive(void *data, int most)
{
	if (!wait_until(has_come) || !came) return 0;
	int n = came->len - taken;
	if (n > most) n = most;
	memcpy(data, (const uint8_t *)came->payload + taken, (size_t)n), taken = (uint16_t)(taken + n);
	if (taken == came->len) {
		struct pbuf *const next = came->next;
		if (next) pbuf_ref(next);
		pbuf_free(came), came = next, taken = 0;
	}
	if (pcb) altcp_recved(pcb, (uint16_t)n);
	return n;
}

const char *wifi_upload(const struct wifi_settings *w, const char *name, uint32_t (*seconds)(void), void *room, int bytes, int *sent)
{
	static const struct upload_link link = {link_open, link_send, link_receive, link_close};
	*sent = 0, wifi_heap = (unsigned char *)room + text_bytes;
	if (bytes < text_bytes + MEM_SIZE + 64) return "wifi: too little memory";
	if (cyw43_arch_init_with_country(CYW43_COUNTRY(w->country[0], w->country[1], 0))) return "wifi: the chip does not start";
	cyw43_arch_enable_sta_mode();
	const int e = cyw43_arch_wifi_connect_timeout_ms(w->ssid, w->password[0] ? w->password : NULL, w->password[0] ? CYW43_AUTH_WPA2_AES_PSK : CYW43_AUTH_OPEN, join_ms);
	const char *wrong = !e ? NULL : e == PICO_ERROR_BADAUTH ? "wifi: wrong password" : "wifi: the network is not there";
	if (!wrong) wrong = upload_log(w, name, &link, seconds, room, text_bytes, sent);
	cyw43_arch_disable_sta_mode();
	cyw43_arch_deinit();
	return wrong;
}
