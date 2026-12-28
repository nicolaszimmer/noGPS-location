/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lwIP for one upload (wifi.c): one connection at a time, polled. All of its memory is the room that the search for cells does not need then. */
#ifndef LWIPOPTS_H
#define LWIPOPTS_H
extern unsigned char *wifi_heap;
#define LWIP_RAM_HEAP_POINTER wifi_heap
#define MEM_SIZE (120 * 1024)
#define MEM_ALIGNMENT 4
#define MEMP_MEM_MALLOC 1
#define NO_SYS 1
#define LWIP_SOCKET 0
#define LWIP_NETCONN 0
#define LWIP_ARP 1
#define LWIP_ETHERNET 1
#define LWIP_IPV4 1
#define LWIP_ICMP 1
#define LWIP_RAW 0
#define LWIP_TCP 1
#define LWIP_UDP 1
#define LWIP_DNS 1
#define LWIP_DHCP 1
#define DHCP_DOES_ARP_CHECK 0
#define LWIP_DHCP_DOES_ACD_CHECK 0
#define LWIP_NETIF_STATUS_CALLBACK 1
#define LWIP_NETIF_LINK_CALLBACK 1
#define LWIP_NETIF_HOSTNAME 1
#define LWIP_NETIF_TX_SINGLE_PBUF 1
#define LWIP_TCP_KEEPALIVE 0
#define TCP_MSS 1460
#define TCP_WND (16 * 1024)		/* an encrypted record may have so much, and comes in one piece */
#define TCP_SND_BUF (4 * TCP_MSS)
#define TCP_SND_QUEUELEN ((4 * TCP_SND_BUF + TCP_MSS - 1) / TCP_MSS)
#define PBUF_POOL_SIZE 16
#define LWIP_CHKSUM_ALGORITHM 3
#define LWIP_ALTCP 1
#define LWIP_ALTCP_TLS 1
#define LWIP_ALTCP_TLS_MBEDTLS 1
/* lwIP's own default would accept anybody's certificate */
#define ALTCP_MBEDTLS_AUTHMODE MBEDTLS_SSL_VERIFY_REQUIRED
#define LWIP_STATS 0
#define LWIP_DEBUG 0
#endif
