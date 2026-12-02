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

/* test_dhcpd.c — DHCP requests in, replies out.  No network needed. */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "dhcpd.h"
#include "../framework.h"

static const uint8_t SERVER[4] = { 192, 168, 77, 1 };
enum { DISCOVER = 1, OFFER, REQUEST, DECLINE, ACK, NAK, RELEASE, INFORM };

static uint8_t reply[DHCPD_REPLY_SIZE];

static size_t build(uint8_t *p, int type, uint8_t who, const uint8_t *want, const uint8_t *server)
{
    memset(p, 0, 576);
    p[0] = 1; p[1] = 1; p[2] = 6;
    p[4] = 0xAA; p[7] = who;
    p[28] = 2; p[33] = who;
    p[236] = 99; p[237] = 130; p[238] = 83; p[239] = 99;
    size_t i = 240;
    p[i++] = 0;                                         /* padding is allowed */
    p[i++] = 12; p[i++] = 3; p[i++] = 'p'; p[i++] = 'c'; p[i++] = '1';
    p[i++] = 53; p[i++] = 1; p[i++] = (uint8_t)type;
    if (want)   { p[i++] = 50; p[i++] = 4; memcpy(&p[i], want, 4);   i += 4; }
    if (server) { p[i++] = 54; p[i++] = 4; memcpy(&p[i], server, 4); i += 4; }
    p[i++] = 255;
    return i;
}

static const uint8_t *opt(uint8_t code)
{
    size_t i = 240;
    while (i < sizeof(reply) && reply[i] != 255) {
        if (reply[i] == code) { return &reply[i + 2]; }
        i += 2u + reply[i + 1];
    }
    return NULL;
}

/* Returns the reply's type, 0 for none. */
static int ask(dhcpd_t *d, int type, uint8_t who, const uint8_t *want, const uint8_t *server)
{
    uint8_t req[576];
    size_t len = build(req, type, who, want, server);
    if (dhcpd_handle(d, req, len, reply) == 0) { return 0; }
    const uint8_t *t = opt(53);
    return t ? *t : -1;
}

static int join(dhcpd_t *d, uint8_t who)   /* last byte of the address it gets */
{
    uint8_t ip[4];
    if (ask(d, DISCOVER, who, NULL, NULL) != OFFER) { return -1; }
    memcpy(ip, &reply[16], 4);
    if (ask(d, REQUEST, who, ip, SERVER) != ACK || memcmp(ip, &reply[16], 4) != 0) { return -1; }
    return ip[3];
}

static void test_join(void)
{
    BEGIN_TEST(a_computer_joins);
    dhcpd_t d;
    dhcpd_init(&d, SERVER);
    CHECK(join(&d, 1) == 10, "first address");
    CHECK(reply[0] == 2 && reply[4] == 0xAA && reply[7] == 1 && reply[33] == 1, "echoed fields");
    CHECK(opt(54) && memcmp(opt(54), SERVER, 4) == 0, "server id");
    CHECK(opt(1) && opt(1)[2] == 255 && opt(1)[3] == 0, "mask");
    CHECK(opt(51) != NULL, "lease time");
    CHECK(opt(3) == NULL && opt(6) == NULL, "no gateway or DNS");
    CHECK(join(&d, 2) == 11 && join(&d, 1) == 10, "each keeps its own");
    END_TEST();
}

static void test_remembered(void)
{
    BEGIN_TEST(a_remembered_address);
    dhcpd_t d;
    const uint8_t had[4] = { 192, 168, 77, 13 }, home[4] = { 192, 168, 1, 13 };
    const uint8_t self[4] = { 192, 168, 77, 1 }, past[4] = { 192, 168, 77, 10 + DHCPD_LEASES };
    dhcpd_init(&d, SERVER);
    CHECK(ask(&d, REQUEST, 1, had, NULL) == ACK && reply[19] == 13, "free: granted");
    CHECK(ask(&d, REQUEST, 2, had, NULL) == NAK, "taken: refused");
    CHECK(ask(&d, REQUEST, 2, home, NULL) == NAK, "another network: refused");
    CHECK(ask(&d, REQUEST, 2, self, NULL) == NAK, "ours: refused");
    CHECK(ask(&d, REQUEST, 2, past, NULL) == NAK, "outside the range: refused");
    CHECK(ask(&d, REQUEST, 2, NULL, NULL) == NAK, "no address: refused");
    CHECK(ask(&d, REQUEST, 2, had, home) == 0, "for another server: ignored");
    END_TEST();
}

static void test_full(void)
{
    BEGIN_TEST(more_computers_than_addresses);
    dhcpd_t d;
    dhcpd_init(&d, SERVER);
    for (uint8_t i = 0; i < DHCPD_LEASES; i++) { CHECK(join(&d, (uint8_t)(i + 1)) == 10 + i, "fill"); }
    CHECK(join(&d, 1) == 10, "still has it");
    CHECK(join(&d, 100) == 11, "takes the quietest one");
    CHECK(ask(&d, RELEASE, 5, NULL, SERVER) == 0, "no reply to a release");
    CHECK(join(&d, 101) == 14, "reuses a released one");
    CHECK(ask(&d, INFORM, 9, NULL, NULL) == ACK && reply[19] == 0, "inform");
    END_TEST();
}

static void test_damaged(void)
{
    BEGIN_TEST(damaged_packets);
    dhcpd_t d;
    dhcpd_init(&d, SERVER);
    uint8_t good[576];
    const uint8_t want[4] = { 192, 168, 77, 10 };
    size_t len = build(good, REQUEST, 1, want, SERVER);
    srand(1);
    for (int n = 0; n < 200000; n++) {
        /* An exact-size copy, so the sanitizer sees any read past the end. */
        size_t cut = (n % 3 == 0) ? (size_t)rand() % (len + 1) : len;
        uint8_t *p = malloc(cut ? cut : 1);
        if (p == NULL) { break; }
        memcpy(p, good, cut);
        for (int k = rand() % 4; k > 0 && cut > 0; k--) {
            size_t at = (rand() & 1) && cut > 240 ? 240 + (size_t)rand() % (cut - 240)
                                                  : (size_t)rand() % cut;
            p[at] = (uint8_t)rand();
        }
        size_t r = dhcpd_handle(&d, p, cut, reply);
        if (r != 0 && r != DHCPD_REPLY_SIZE) { CHECK(false, "reply size"); }
        free(p);
    }
    END_TEST();
}

int main(void)
{
    printf("dhcpd tests\n");
    test_join();
    test_remembered();
    test_full();
    test_damaged();
    SUMMARY();
}
