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
 * wifi_ap.c — the board's own WiFi network (access point).  See wifi.h.
 *
 * The CYW43 driver runs the radio side.  This file sets the address and answers
 * DHCP, so a computer that joins gets an address without any set-up.
 */

#ifdef PICOOS_WIFI_AP_ENABLE

#include "wifi.h"
#include "arch.h"
#include "dhcpd.h"

#include <string.h>

#include "pico/cyw43_arch.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/udp.h"

#define DHCP_SERVER_PORT  67u
#define DHCP_CLIENT_PORT  68u
#define AP_MAX_STATIONS   16        /* more than the chip allows */

/* All guarded by the lwIP lock (wifi_lwip_begin/end). */
static bool            s_up;
static struct udp_pcb *s_dhcp_pcb;
static dhcpd_t         s_dhcpd;

/* Who has joined, as of the last wifi_ap_poll().  Asking the radio means an
 * ioctl that waits for the chip, which must not happen inside its own packet
 * processing, where dhcp_recv() runs. */
static uint8_t         s_joined[AP_MAX_STATIONS * 6];
static int             s_n_joined;
static bool            s_joined_known;
static uint32_t        s_joined_ms;

/* Runs in the async context: a low-priority IRQ on core 0. */
static void dhcp_recv(void *arg, struct udp_pcb *pcb, struct pbuf *p,
                      const ip_addr_t *src, u16_t port)
{
    (void)arg; (void)src; (void)port;
    static uint8_t req[576], reply[DHCPD_REPLY_SIZE];   /* too big for the IRQ stack */

    if (p == NULL) { return; }
    u16_t len = pbuf_copy_partial(p, req, sizeof(req), 0);
    pbuf_free(p);

    size_t n = dhcpd_handle(&s_dhcpd, req, len, s_joined_known ? s_joined : NULL,
                            (size_t)s_n_joined, reply);
    if (n == 0u) { return; }
    struct pbuf *q = pbuf_alloc(PBUF_TRANSPORT, (u16_t)n, PBUF_RAM);
    if (q == NULL) { return; }      /* the client asks again */
    memcpy(q->payload, reply, n);
    (void)udp_sendto_if(pcb, q, IP_ADDR_BROADCAST, DHCP_CLIENT_PORT,
                        &cyw43_state.netif[CYW43_ITF_AP]);
    pbuf_free(q);
}

/* Caller holds the lwIP lock. */
static void ap_down(void)
{
    if (s_dhcp_pcb != NULL) {
        udp_remove(s_dhcp_pcb);
        s_dhcp_pcb = NULL;
    }
    if (s_up) {
        cyw43_wifi_set_up(&cyw43_state, CYW43_ITF_AP, false, cyw43_arch_get_country_code());
        s_up = false;
    }
}

int wifi_ap_start(const char *ssid, const char *password, uint8_t channel)
{
    if (ssid == NULL || password == NULL || channel < 1u || channel > 11u) {
        return WIFI_ERR_ARG;
    }
    size_t ssid_len = strlen(ssid), key_len = strlen(password);
    if (ssid_len < 1u || ssid_len > 32u || key_len < 8u || key_len > 63u) {
        return WIFI_ERR_ARG;
    }

    wifi_lwip_begin();
    ap_down();                      /* the driver ignores changes while it is up */

    cyw43_wifi_ap_set_ssid(&cyw43_state, ssid_len, (const uint8_t *)ssid);
    cyw43_wifi_ap_set_password(&cyw43_state, key_len, (const uint8_t *)password);
    cyw43_wifi_ap_set_auth(&cyw43_state, CYW43_AUTH_WPA2_AES_PSK);
    cyw43_wifi_ap_set_channel(&cyw43_state, channel);
    cyw43_wifi_set_up(&cyw43_state, CYW43_ITF_AP, true, cyw43_arch_get_country_code());
    s_up = true;

    static const uint8_t ip[4] = { WIFI_AP_IP };
    struct netif *n = &cyw43_state.netif[CYW43_ITF_AP];
    ip4_addr_t addr, mask, none;
    IP4_ADDR(&addr, ip[0], ip[1], ip[2], ip[3]);
    IP4_ADDR(&mask, 255, 255, 255, 0);
    ip4_addr_set_zero(&none);
    netif_set_addr(n, &addr, &mask, &none);
    /* The driver makes the newest interface the default route.  Ours leads
     * nowhere, so give it back to a network joined with wifi_connect(). */
    netif_set_default(&cyw43_state.netif[CYW43_ITF_STA]);

    dhcpd_init(&s_dhcpd, ip);
    s_joined_known = false;         /* until the next wifi_ap_poll() */
    int rc = 0;
    s_dhcp_pcb = udp_new();
    if (s_dhcp_pcb == NULL) {
        rc = WIFI_ERR_NOMEM;
    } else if (udp_bind(s_dhcp_pcb, IP_ADDR_ANY, DHCP_SERVER_PORT) != ERR_OK) {
        rc = WIFI_ERR_BIND;
    } else {
        udp_bind_netif(s_dhcp_pcb, n);
        udp_recv(s_dhcp_pcb, dhcp_recv, NULL);
    }
    if (rc != 0) { ap_down(); }
    wifi_lwip_end();
    return rc;
}

void wifi_ap_stop(void)
{
    wifi_lwip_begin();
    ap_down();
    wifi_lwip_end();
}

bool wifi_ap_is_up(void)
{
    return s_up;
}

void wifi_ap_poll(void)
{
    uint32_t now = to_ms_since_boot(get_absolute_time());
    if (now - s_joined_ms < 1000u) { return; }
    s_joined_ms = now;
    wifi_lwip_begin();
    if (s_up) {
        s_n_joined = AP_MAX_STATIONS;
        cyw43_wifi_ap_get_stas(&cyw43_state, &s_n_joined, s_joined);
        s_joined_known = true;
    }
    wifi_lwip_end();
}

_Static_assert(WIFI_AP_LEASES == DHCPD_LEASES, "wifi.h and dhcpd.h disagree");

int wifi_ap_get_leases(wifi_ap_lease_t out[WIFI_AP_LEASES])
{
    int n = 0;
    wifi_lwip_begin();              /* dhcp_recv() cannot run meanwhile */
    if (s_up) {
        for (unsigned i = 0u; i < DHCPD_LEASES; i++) {
            wifi_ap_lease_t *l = &out[i];
            memset(l, 0, sizeof(*l));
            l->ip_last  = (uint8_t)(DHCPD_FIRST_HOST + i);
            l->used     = s_dhcpd.lease[i].last_used != 0u;
            l->declined = l->used && s_dhcpd.lease[i].declined;
            if (!l->used) { continue; }
            l->age = s_dhcpd.clock - s_dhcpd.lease[i].last_used;
            memcpy(l->mac, s_dhcpd.lease[i].mac, 6u);
            if (!s_joined_known) {
                l->joined = WIFI_LEASE_UNKNOWN;
            } else {
                l->joined = WIFI_LEASE_LEFT;
                for (int j = 0; j < s_n_joined; j++) {
                    if (memcmp(&s_joined[6 * j], l->mac, 6u) == 0) {
                        l->joined = WIFI_LEASE_JOINED;
                    }
                }
            }
        }
        n = (int)DHCPD_LEASES;
    }
    wifi_lwip_end();
    return n;
}

int wifi_ap_clients(void)
{
    static uint8_t macs[AP_MAX_STATIONS * 6];   /* guarded by the lwIP lock */
    int n = 0;
    wifi_lwip_begin();
    if (s_up) {
        n = AP_MAX_STATIONS;
        cyw43_wifi_ap_get_stas(&cyw43_state, &n, macs);
    }
    wifi_lwip_end();
    return n;
}

#endif /* PICOOS_WIFI_AP_ENABLE */
