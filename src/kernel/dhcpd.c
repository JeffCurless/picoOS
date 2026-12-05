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
 * dhcpd.c — turn DHCP requests into replies (RFC 2131).  See dhcpd.h.
 */

#include "dhcpd.h"

#include <string.h>

/* Fixed part of a packet */
#define OFS_OP        0u
#define OFS_HTYPE     1u
#define OFS_HLEN      2u
#define OFS_XID       4u
#define OFS_FLAGS    10u
#define OFS_CIADDR   12u
#define OFS_YIADDR   16u
#define OFS_SIADDR   20u
#define OFS_GIADDR   24u
#define OFS_CHADDR   28u
#define OFS_MAGIC   236u
#define OFS_OPTIONS 240u

#define OPT_PAD           0u
#define OPT_MASK          1u
#define OPT_REQUESTED_IP 50u
#define OPT_LEASE_TIME   51u
#define OPT_TYPE         53u
#define OPT_SERVER_ID    54u
#define OPT_END         255u

enum { DISCOVER = 1, OFFER, REQUEST, DECLINE, ACK, NAK, RELEASE, INFORM };

#define LEASE_SECONDS  86400u

static const uint8_t magic[4] = { 99u, 130u, 83u, 99u };

void dhcpd_init(dhcpd_t *d, const uint8_t server_ip[4])
{
    memset(d, 0, sizeof(*d));
    memcpy(d->server_ip, server_ip, 4u);
}

/* Find an option of exactly `size` bytes; NULL if absent or cut short. */
static const uint8_t *option(const uint8_t *req, size_t len, uint8_t code, uint8_t size)
{
    size_t i = OFS_OPTIONS;
    while (i < len && req[i] != OPT_END) {
        if (req[i] == OPT_PAD) {
            i++;
            continue;
        }
        if (i + 2u > len || i + 2u + req[i + 1u] > len) {
            return NULL;
        }
        if (req[i] == code) {
            return (req[i + 1u] == size) ? &req[i + 2u] : NULL;
        }
        i += 2u + (size_t)req[i + 1u];
    }
    return NULL;
}

static int find_mac(const dhcpd_t *d, const uint8_t *mac)
{
    for (unsigned i = 0u; i < DHCPD_LEASES; i++) {
        if (d->lease[i].last_used != 0u && !d->lease[i].declined &&
            memcmp(d->lease[i].mac, mac, 6u) == 0) {
            return (int)i;
        }
    }
    return -1;
}

/* Which lease has this address?  -1 if it is not one of ours. */
static int find_ip(const dhcpd_t *d, const uint8_t *ip)
{
    if (memcmp(ip, d->server_ip, 3u) != 0 || ip[3] < DHCPD_FIRST_HOST ||
        ip[3] >= DHCPD_FIRST_HOST + DHCPD_LEASES) {
        return -1;
    }
    return (int)(ip[3] - DHCPD_FIRST_HOST);
}

static void take(dhcpd_t *d, int i, const uint8_t *mac)
{
    memcpy(d->lease[i].mac, mac, 6u);
    d->lease[i].declined  = false;
    d->lease[i].last_used = ++d->clock;
}

static bool is_joined(const uint8_t *mac, const uint8_t *joined, size_t n_joined)
{
    if (joined == NULL) {
        return true;               /* not known: assume it is still here */
    }
    for (size_t i = 0u; i < n_joined; i++) {
        if (memcmp(&joined[6u * i], mac, 6u) == 0) {
            return true;
        }
    }
    return false;
}

/* The lease to offer, in this order: the one it has; a free one; the quietest
 * one of a computer that has left; the quietest declined one.  -1 if every
 * address belongs to a computer that is still here. */
static int choose(const dhcpd_t *d, const uint8_t *mac,
                  const uint8_t *joined, size_t n_joined)
{
    int best = find_mac(d, mac);
    if (best >= 0) {
        return best;
    }
    int declined = -1;
    for (int i = 0; i < (int)DHCPD_LEASES; i++) {
        const uint32_t used = d->lease[i].last_used;
        if (used == 0u) {
            return i;
        }
        if (d->lease[i].declined) {
            if (declined < 0 || used < d->lease[declined].last_used) {
                declined = i;
            }
        } else if (!is_joined(d->lease[i].mac, joined, n_joined) &&
                   (best < 0 || used < d->lease[best].last_used)) {
            best = i;
        }
    }
    return best >= 0 ? best : declined;
}

static uint8_t *put(uint8_t *p, uint8_t code, const uint8_t *data, uint8_t size)
{
    *p++ = code;
    *p++ = size;
    memcpy(p, data, size);
    return p + size;
}

static size_t make_reply(const dhcpd_t *d, const uint8_t *req, uint8_t type,
                         int lease, uint8_t *reply)
{
    static const uint8_t mask[4] = { 255u, 255u, 255u, 0u };
    static const uint8_t time[4] = { (uint8_t)(LEASE_SECONDS >> 24), (uint8_t)(LEASE_SECONDS >> 16),
                                     (uint8_t)(LEASE_SECONDS >> 8), (uint8_t)LEASE_SECONDS };
    memset(reply, 0, DHCPD_REPLY_SIZE);
    reply[OFS_OP]    = 2u;
    reply[OFS_HTYPE] = 1u;
    reply[OFS_HLEN]  = 6u;
    memcpy(&reply[OFS_XID],    &req[OFS_XID],    4u);
    memcpy(&reply[OFS_FLAGS],  &req[OFS_FLAGS],  2u);
    memcpy(&reply[OFS_GIADDR], &req[OFS_GIADDR], 4u);
    memcpy(&reply[OFS_CHADDR], &req[OFS_CHADDR], 16u);
    memcpy(&reply[OFS_MAGIC],  magic, 4u);

    uint8_t *p = put(&reply[OFS_OPTIONS], OPT_TYPE, &type, 1u);
    p = put(p, OPT_SERVER_ID, d->server_ip, 4u);
    if (type != NAK) {
        p = put(p, OPT_MASK, mask, 4u);
        memcpy(&reply[OFS_SIADDR], d->server_ip, 4u);
        if (lease >= 0) {
            p = put(p, OPT_LEASE_TIME, time, 4u);
            memcpy(&reply[OFS_YIADDR], d->server_ip, 3u);
            reply[OFS_YIADDR + 3u] = (uint8_t)(DHCPD_FIRST_HOST + (unsigned)lease);
        } else {
            memcpy(&reply[OFS_CIADDR], &req[OFS_CIADDR], 4u);
        }
    }
    *p = OPT_END;
    return DHCPD_REPLY_SIZE;
}

size_t dhcpd_handle(dhcpd_t *d, const uint8_t *req, size_t len,
                    const uint8_t *joined, size_t n_joined,
                    uint8_t reply[DHCPD_REPLY_SIZE])
{
    if (len < OFS_OPTIONS || req[OFS_OP] != 1u || req[OFS_HTYPE] != 1u ||
        req[OFS_HLEN] != 6u || memcmp(&req[OFS_MAGIC], magic, 4u) != 0) {
        return 0u;
    }
    const uint8_t *type = option(req, len, OPT_TYPE, 1u);
    if (type == NULL) {
        return 0u;
    }
    const uint8_t *mac    = &req[OFS_CHADDR];
    const uint8_t *server = option(req, len, OPT_SERVER_ID, 4u);
    bool ours = (server == NULL || memcmp(server, d->server_ip, 4u) == 0);
    int  have = find_mac(d, mac);

    switch (*type) {
    case DISCOVER: {
        int i = choose(d, mac, joined, n_joined);
        if (i < 0) {
            return 0u;             /* no address left for it */
        }
        take(d, i, mac);           /* keep it for the request that follows */
        return make_reply(d, req, OFFER, i, reply);
    }
    case REQUEST: {
        if (!ours) {
            return 0u;             /* it chose another server */
        }
        const uint8_t *want = option(req, len, OPT_REQUESTED_IP, 4u);
        if (want == NULL) {
            want = &req[OFS_CIADDR];
        }
        /* A computer may ask for the address it had before we were switched
         * off: let it, if nobody else has it. */
        int i = find_ip(d, want);
        if (i < 0 || (i != have && (have >= 0 || d->lease[i].last_used != 0u))) {
            return make_reply(d, req, NAK, -1, reply);
        }
        take(d, i, mac);
        return make_reply(d, req, ACK, i, reply);
    }
    case DECLINE:
        /* Set the address aside, held by nobody, as if just given out. */
        if (ours && have >= 0) {
            memset(d->lease[have].mac, 0, 6u);
            d->lease[have].declined  = true;
            d->lease[have].last_used = ++d->clock;
        }
        return 0u;
    case RELEASE:
        if (ours && have >= 0) {
            d->lease[have].last_used = 0u;
        }
        return 0u;
    case INFORM:
        return make_reply(d, req, ACK, -1, reply);
    default:
        return 0u;
    }
}
