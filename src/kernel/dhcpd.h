/*
 * MIT License with Commons Clause
 *
 * Copyright (c) 2026 Jeff Curless
 *
 * Required Notice: Copyright (c) 2026 Jeff Curless.
 *
 * This software is licensed under the MIT License, subject to the Commons Clause
 * License Condition v1.0. You may use, copy, modify, and distribute this software,
 * but you may not sell the software itself, offer it as a paid service, or use it
 * in a product or service whose value derives substantially from the software
 * without prior written permission from the copyright holder.
 */

/*
 * dhcpd.h — the packet half of a small DHCP server.
 *
 * It gives addresses to the computers that join the robot's or board's own
 * WiFi network (wifi_ap_start()).  This file only turns a request into a reply:
 * no lwIP, no locks, no clock, so tests/dhcpd runs it on the PC.  wifi_ap.c
 * moves the packets.
 *
 * The network is a /24.  The server is at server_ip, and clients get .10 and up.
 * Replies carry no gateway and no DNS server, because there is no internet
 * here: a computer that is also on another network keeps using that one.
 */

#ifndef KERNEL_DHCPD_H
#define KERNEL_DHCPD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DHCPD_LEASES       8u
#define DHCPD_FIRST_HOST  10u      /* last byte of the first client address */
#define DHCPD_REPLY_SIZE 300u      /* the smallest size every client accepts */

typedef struct {
    uint8_t  server_ip[4];
    uint32_t clock;                /* counts requests: who was seen last */
    struct {
        uint8_t  mac[6];
        bool     declined;         /* something else uses the address */
        uint32_t last_used;        /* 0 = free */
    } lease[DHCPD_LEASES];
} dhcpd_t;

void dhcpd_init(dhcpd_t *d, const uint8_t server_ip[4]);

/* Handle one packet received on UDP port 67.  joined holds the MAC addresses
 * (6 bytes each) of the n_joined computers on the network now: a lease is
 * given to another computer only if its own is not one of them.  NULL if that
 * is not known: then no lease is given to another computer.  Returns the
 * length of the reply to broadcast to port 68, or 0 for no reply.
 *
 * An address a computer declines (something else answers on it) is set aside
 * and offered again only when no other one is left. */
size_t dhcpd_handle(dhcpd_t *d, const uint8_t *req, size_t len,
                    const uint8_t *joined, size_t n_joined,
                    uint8_t reply[DHCPD_REPLY_SIZE]);

#endif /* KERNEL_DHCPD_H */
