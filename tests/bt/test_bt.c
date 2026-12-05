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
 * test_bt.c — names of Classic devices in a one-shot scan (src/kernel/bluetooth.c).
 *
 * A Classic device without a name in its inquiry response has to be asked for
 * it, and the radio takes one such request at a time.  Here a fake BTstack
 * stands in for the radio: it accepts one request, and the tests send the
 * events and move the clock.  bluetooth.c is included, not linked, so that the
 * fake functions can replace the stubs of bluetooth.h.
 */

#include <string.h>
#include "kernel/arch.h"
#include "kernel/bluetooth.h"
#include "kernel/wifi.h"
#include "../framework.h"

/* --- Fake clock and BTstack ----------------------------------------------- */
typedef struct {            /* what the tests pass as an HCI packet */
    uint8_t type, addr[BT_ADDR_LEN], status;
    const char *name;       /* in the inquiry response, or the answer; may be NULL */
} pkt_t;

#define P(p)  ((const pkt_t *)(const void *)(p))

static uint64_t now_us;
static bool     asking;                 /* a name request is outstanding */
static uint8_t  asked[BT_ADDR_LEN];
static int      requests;
static bool     inquiry_busy;           /* the last inquiry is being cancelled */
static int      inquiries;

static int fake_inquiry_start(void)
{
    if (inquiry_busy) return 0x0C;      /* command disallowed */
    inquiries++;
    return 0;
}

static int fake_name_request(const bd_addr_t addr)
{
    if (asking) return 0x0C;            /* command disallowed */
    asking = true;
    memcpy(asked, addr, BT_ADDR_LEN);
    requests++;
    return 0;
}

static void fake_reverse(const uint8_t *src, uint8_t *dst)
{
    for (int i = 0; i < BT_ADDR_LEN; i++) { dst[i] = src[BT_ADDR_LEN - 1 - i]; }
}

static const uint8_t *fake_str(const pkt_t *p)
{
    return (const uint8_t *)(p->name != NULL ? p->name : "");
}

#define time_us_64()                        now_us
#define gap_remote_name_request(a, m, c)    ((void)(m), (void)(c), fake_name_request(a))
#define gap_inquiry_start(len)              ((void)(len), fake_inquiry_start())
#define reverse_bd_addr(s, d)               fake_reverse(s, d)
#define bd_addr_cmp(a, b)                   memcmp(a, b, BT_ADDR_LEN)
#define hci_event_packet_get_type(p)        (P(p)->type)
#define gap_event_inquiry_result_get_bd_addr(p, a)      memcpy(a, P(p)->addr, BT_ADDR_LEN)
#define gap_event_inquiry_result_get_name_available(p)  (P(p)->name != NULL)
#define gap_event_inquiry_result_get_name(p)            fake_str(P(p))
#define gap_event_inquiry_result_get_name_len(p)        strlen((const char *)fake_str(P(p)))
#define hci_event_remote_name_request_complete_get_bd_addr(p, a)   memcpy(a, P(p)->addr, BT_ADDR_LEN)
#define hci_event_remote_name_request_complete_get_remote_name(p)  fake_str(P(p))
#define hci_event_remote_name_request_complete_get_status(p)       (P(p)->status)

#include "kernel/bluetooth.c"

/* --- The rest of the kernel ------------------------------------------------ */
tcb_t * volatile current_tcb[2];

void  wifi_lwip_begin(void)                                  { }
void  wifi_lwip_end(void)                                    { }
void  kmutex_init(kmutex_t *m)                               { (void)m; }
void  kmutex_lock(kmutex_t *m)                               { (void)m; }
bool  kmutex_unlock(kmutex_t *m)                             { (void)m; return true; }
void  event_flags_init(event_flags_t *e)                     { (void)e; }
void  event_flags_set(event_flags_t *e, uint32_t m)          { (void)e; (void)m; }
void  event_flags_clear(event_flags_t *e, uint32_t m)        { (void)e; (void)m; }
uint32_t event_flags_wait(event_flags_t *e, uint32_t m, bool all)
                                                             { (void)e; (void)all; return m; }
pcb_t *task_find_process(uint32_t pid)
{
    static pcb_t me = { .alive = true };
    (void)pid;
    return &me;
}
tcb_t *task_find_thread(uint32_t tid)                        { (void)tid; return NULL; }
tcb_t *task_create_thread_on(pcb_t *p, const char *n, void (*e)(void *), void *a, uint8_t pr,
                             uint32_t s, int8_t af, uint32_t *tid)
{
    (void)p; (void)n; (void)e; (void)a; (void)pr; (void)s; (void)af; (void)tid;
    return NULL;
}
int32_t syscall_dispatch(uint32_t n, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    (void)n; (void)a; (void)b; (void)c; (void)d;
    return 1;               /* sys_getpid() */
}
int  shell_register_cmd(const shell_cmd_t *c)                { (void)c; return 0; }
void shell_print(const char *fmt, ...)                       { (void)fmt; }

/* --- Helpers --------------------------------------------------------------- */
static void send(uint8_t type, uint8_t dev, uint8_t status, const char *name)
{
    pkt_t p = { .type = type, .addr = { 0x10, 0x20, 0x30, 0x40, 0x50, dev },
                .status = status, .name = name };
    packet_handler(HCI_EVENT_PACKET, 0, (uint8_t *)&p, sizeof(p));
}

static void found(uint8_t dev, const char *name) { send(GAP_EVENT_INQUIRY_RESULT, dev, 0, name); }
static void inquiry_over(void)                   { send(GAP_EVENT_INQUIRY_COMPLETE, 0, 0, NULL); }

/* The device being asked answers, or with NULL, cannot be reached. */
static void answer(const char *name)
{
    CHECK(asking, "a name request is outstanding");
    asking = false;
    send(HCI_EVENT_REMOTE_NAME_REQUEST_COMPLETE, asked[BT_ADDR_LEN - 1], name ? 0 : 4, name);
}

static void start(void)
{
    bt_scan_stop();
    g_state  = BT_STATE_IDLE;
    asking   = false;
    requests = 0;
    now_us  += 60u * 1000000u;
    CHECK(bt_scan() == 0, "the scan starts");
}

static const char *name_of(uint8_t dev)
{
    static bt_scan_result_t res[BT_MAX_SCAN_RESULTS];
    int n = bt_copy_scan_results(res, BT_MAX_SCAN_RESULTS);
    for (int i = 0; i < n; i++) {
        if (res[i].addr[0] == dev) { return res[i].name; }   /* LSB first */
    }
    return "not found";
}

/* --- Tests ------------------------------------------------------------------ */
static void test_every_device_is_asked(void)
{
    BEGIN_TEST(devices_found_while_one_is_asked_get_names_too);
    start();
    found(1, NULL);
    found(2, NULL);
    found(3, NULL);
    CHECK(requests == 1, "the radio takes one request at a time");
    answer("one");
    answer("two");
    answer("three");
    CHECK(requests == 3 && !asking, "each device is asked once");
    CHECK(strcmp(name_of(1), "one") == 0 && strcmp(name_of(2), "two") == 0 &&
          strcmp(name_of(3), "three") == 0, "each has its own name");
    CHECK(!bt_scan_is_done(), "the inquiry still runs");
    inquiry_over();
    CHECK(bt_scan_is_done() && bt_get_state() == BT_STATE_IDLE, "then the scan is done at once");
    END_TEST();
}

static void test_no_classic_devices(void)
{
    BEGIN_TEST(nothing_to_ask_means_no_extra_wait);
    start();
    found(1, "has one");
    CHECK(requests == 0, "a name in the inquiry response needs no request");
    inquiry_over();
    CHECK(bt_scan_is_done(), "done with the inquiry");
    CHECK(strcmp(name_of(1), "has one") == 0, "the name is kept");
    END_TEST();
}

static void test_wait_for_names(void)
{
    BEGIN_TEST(scan_waits_for_the_last_name);
    start();
    found(1, NULL);
    found(2, NULL);
    inquiry_over();
    CHECK(!bt_scan_is_done() && bt_get_state() == BT_STATE_SCANNING, "two names are missing");
    CHECK(bt_scan() == -1, "so it still runs");
    answer("one");
    CHECK(!bt_scan_is_done(), "one is missing");
    now_us += BT_NAME_WAIT_US - 1u;
    bt_scan_poll();
    CHECK(!bt_scan_is_done(), "it may still come");
    answer("two");
    CHECK(bt_scan_is_done(), "done with the last name");
    CHECK(strcmp(name_of(2), "two") == 0, "which is in the results");
    END_TEST();
}

static void test_give_up(void)
{
    BEGIN_TEST(scan_does_not_wait_for_ever);
    start();
    found(1, NULL);
    found(2, NULL);
    inquiry_over();
    now_us += BT_NAME_WAIT_US;
    bt_scan_poll();
    CHECK(bt_scan_is_done() && bt_get_state() == BT_STATE_IDLE, "done without the names");
    answer(NULL);
    CHECK(!asking, "nobody else is asked after the scan");
    END_TEST();
}

static void test_unreachable(void)
{
    BEGIN_TEST(a_device_that_does_not_answer_holds_up_nobody);
    start();
    found(1, NULL);
    found(2, NULL);
    answer(NULL);
    answer("two");
    CHECK(requests == 2 && !asking, "the first is not asked again");
    CHECK(strcmp(name_of(1), "") == 0 && strcmp(name_of(2), "two") == 0, "the second has its name");
    inquiry_over();
    CHECK(bt_scan_is_done(), "and the scan is done");
    END_TEST();
}

static void test_left_over_request(void)
{
    BEGIN_TEST(request_left_over_from_the_last_scan);
    start();
    found(1, NULL);
    bt_scan_stop();
    CHECK(bt_scan_is_done(), "cut short");
    CHECK(bt_scan() == 0, "the next scan starts");
    found(2, NULL);
    CHECK(requests == 1, "but the radio is still asking the first device");
    answer("one");
    CHECK(requests == 2, "then it is the second one's turn");
    answer("two");
    CHECK(strcmp(name_of(2), "two") == 0, "and it has its name");
    CHECK(strcmp(name_of(1), "not found") == 0, "the first is not in this scan");
    inquiry_over();
    CHECK(bt_scan_is_done(), "done");
    END_TEST();
}

static void test_after_a_cut_short_scan(void)
{
    BEGIN_TEST(scan_right_after_one_that_was_cut_short);
    start();
    bt_scan_stop();
    inquiry_busy = true;
    inquiries    = 0;
    CHECK(bt_scan() == 0, "the next scan starts");
    inquiry_over();                    /* of the first one */
    bt_scan_poll();
    CHECK(!bt_scan_is_done() && inquiries == 0, "the old inquiry does not end it");
    inquiry_busy = false;
    bt_scan_poll();
    bt_scan_poll();
    CHECK(inquiries == 1, "it gets an inquiry of its own, once");
    inquiry_over();
    bt_scan_poll();
    CHECK(bt_scan_is_done() && inquiries == 1, "and ends with it");
    END_TEST();
}

static void test_continuous(void)
{
    BEGIN_TEST(continuous_scan_asks_one_by_one_too);
    start();
    bt_scan_stop();
    CHECK(bt_scan_start(NULL, NULL) == 0, "continuous scan starts");
    found(1, NULL);
    found(2, NULL);
    inquiry_over();
    CHECK(bt_get_state() == BT_STATE_SCANNING, "and goes on after an inquiry");
    answer("one");
    CHECK(requests == 2, "the second device is asked");
    bt_scan_stop();
    answer("two");
    CHECK(!asking && bt_get_state() == BT_STATE_IDLE, "nothing happens after the stop");
    END_TEST();
}

int main(void)
{
    printf("=== bluetooth name tests ===\n");
    test_every_device_is_asked();
    test_no_classic_devices();
    test_wait_for_names();
    test_give_up();
    test_unreachable();
    test_left_over_request();
    test_after_a_cut_short_scan();
    test_continuous();
    SUMMARY();
}
