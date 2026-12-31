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
 * test_bt.c — src/kernel/bluetooth.c: names of Classic devices in a one-shot scan,
 * bt_claim(), bt_power() and the ioctls of /dev/bluetooth.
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
static bool     le_scan;                /* the LE scan is on */
static int      hci_state;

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

static int fake_power(int on)
{
    if (on) { if (hci_state == HCI_STATE_OFF) hci_state = 1; }
    else    { if (hci_state != HCI_STATE_OFF) hci_state = HCI_STATE_HALTING; }
    return 0;
}

#define gap_start_scan()                    ((void)(le_scan = true))
#define gap_stop_scan()                     ((void)(le_scan = false))
#define hci_power_control(on)               fake_power(on)
#define hci_get_state()                     hci_state
#define btstack_event_state_get_state(p)    (P(p)->status)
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

static void test_claim(void)
{
    BEGIN_TEST(a_claimed_radio_is_the_drivers);
    static bt_scan_result_t res[BT_MAX_SCAN_RESULTS];
    start();
    CHECK(bt_claim("pad") == BT_ERR_BUSY, "not while a scan runs");
    found(1, "one");
    inquiry_over();
    bt_scan_stop();
    CHECK(bt_claim(NULL) == BT_ERR_ARG, "it needs a name");
    CHECK(bt_claim("pad") == 0 && bt_claim("pad") == 0, "twice by the same one is fine");
    CHECK(bt_claim("other") == BT_ERR_BUSY, "another one is refused");
    CHECK(strcmp(bt_claimed_by(), "pad") == 0, "it says who has it");

    CHECK(bt_scan() == -1, "a one-shot scan is refused");
    CHECK(bt_scan_start(NULL, NULL) == BT_ERR_BUSY, "so is a continuous one");
    int before = requests;
    found(2, NULL);
    CHECK(bt_copy_scan_results(res, BT_MAX_SCAN_RESULTS) == 1 && requests == before,
          "results are the driver's: not stored, no name asked");
    gap_start_scan();
    bt_scan_stop();
    CHECK(le_scan, "bt_scan_stop leaves the driver's LE scan on");

    bt_release("other");
    CHECK(bt_claimed_by() != NULL, "only who has it can release it");
    bt_release("pad");
    CHECK(bt_claimed_by() == NULL && bt_scan() == 0, "then scans work again");
    END_TEST();
}

static void test_power(void)
{
    BEGIN_TEST(power_off_and_on);
    start();
    bt_scan_stop();
    hci_state = HCI_STATE_WORKING;
    CHECK(bt_claim("pad") == 0, "a driver has the radio");
    gap_start_scan();
    CHECK(bt_power(false) == 0 && bt_get_state() == BT_STATE_OFF, "off at once");
    CHECK(bt_claimed_by() == NULL, "the driver lost it");
    bt_scan_poll();
    CHECK(!le_scan && hci_state == HCI_STATE_WORKING, "its LE scan ends; the power stays a moment");
    CHECK(bt_scan() == -1 && bt_claim("pad") == BT_ERR_NOTREADY, "nothing works while off");
    CHECK(bt_power(true) == BT_ERR_BUSY, "on has to wait until it is off");
    now_us += BT_OFF_MIN_US;
    bt_scan_poll();
    CHECK(hci_state == HCI_STATE_HALTING && bt_power(true) == BT_ERR_BUSY, "and all the way down");
    hci_state = HCI_STATE_OFF;
    CHECK(bt_power(true) == 0 && bt_get_state() == BT_STATE_OFF, "then it starts");
    send(BTSTACK_EVENT_STATE, 0, HCI_STATE_WORKING, NULL);
    CHECK(bt_get_state() == BT_STATE_IDLE && bt_scan() == 0, "and is ready when BTstack says so");

    CHECK(bt_power(false) == 0 && bt_power(false) == 0, "off twice is fine");
    CHECK(bt_scan_is_done() && bt_get_state() == BT_STATE_OFF, "and it ended the scan");
    now_us += BT_OFF_MIN_US;
    bt_scan_poll();
    g_state = BT_STATE_ERROR;
    CHECK(bt_power(true) == BT_ERR_NOTREADY && bt_power(false) == BT_ERR_NOTREADY,
          "nothing to power if BTstack never started");
    g_state = BT_STATE_IDLE;
    END_TEST();
}

static void test_power_off_waits_for_a_name(void)
{
    BEGIN_TEST(power_off_waits_for_the_name_being_asked);
    start();
    hci_state = HCI_STATE_WORKING;
    found(1, NULL);
    CHECK(requests == 1, "a device is asked for its name");
    bt_scan_stop();
    CHECK(bt_scan() == 0, "another scan forgets about it, the radio does not");
    bt_power(false);
    now_us += BT_OFF_MIN_US;
    bt_scan_poll();
    CHECK(hci_state == HCI_STATE_WORKING, "power stays on until it answers");
    send(BTSTACK_EVENT_STATE, 0, HCI_STATE_WORKING, NULL);
    CHECK(bt_get_state() == BT_STATE_OFF, "though the state is off");
    answer("one");
    bt_scan_poll();
    CHECK(hci_state == HCI_STATE_HALTING, "then it goes off");

    hci_state = HCI_STATE_OFF;
    bt_power(true);
    send(BTSTACK_EVENT_STATE, 0, HCI_STATE_WORKING, NULL);
    hci_state = HCI_STATE_WORKING;
    start();
    found(1, NULL);
    bt_power(false);
    now_us += BT_NAME_REQ_TIMEOUT_US;
    bt_scan_poll();
    CHECK(hci_state == HCI_STATE_HALTING, "an answer that never comes does not keep it on");
    g_state = BT_STATE_IDLE;
    END_TEST();
}

static void test_device(void)
{
    BEGIN_TEST(dev_bluetooth_ioctls);
    static bt_scan_result_t res[BT_MAX_SCAN_RESULTS];
    start();
    uint32_t v = 99u;
    CHECK(bt_dev_open() == 0, "it opens");
    CHECK(bt_dev_ioctl(IOCTL_BT_GET_STATE, &v) == 0 && v == BT_STATE_SCANNING, "the state");
    CHECK(bt_dev_ioctl(IOCTL_BT_SCAN, NULL) == -1, "a second scan is refused");
    found(1, "one");
    inquiry_over();
    CHECK(bt_dev_ioctl(IOCTL_BT_SCAN_DONE, &v) == 0 && v == 1u, "the scan is done");
    bt_results_arg_t r = { .buf = res, .max = BT_MAX_SCAN_RESULTS, .count = -1 };
    CHECK(bt_dev_ioctl(IOCTL_BT_GET_RESULTS, &r) == 0 && r.count == 1, "with one result");
    CHECK(strcmp(res[0].name, "one") == 0, "the right one");
    r.buf = NULL;
    CHECK(bt_dev_ioctl(IOCTL_BT_GET_RESULTS, &r) < 0, "no buffer is refused");
    CHECK(bt_dev_ioctl(IOCTL_BT_GET_STATE, NULL) < 0 && bt_dev_ioctl(0xFFFFu, &v) < 0,
          "so are NULL and an unknown command");
    CHECK(bt_dev_ioctl(IOCTL_BT_SCAN_STOP, NULL) == 0, "stop");
    END_TEST();
}

int main(void)
{
    printf("=== bluetooth tests ===\n");
    test_every_device_is_asked();
    test_no_classic_devices();
    test_wait_for_names();
    test_give_up();
    test_unreachable();
    test_left_over_request();
    test_after_a_cut_short_scan();
    test_continuous();
    test_claim();
    test_power();
    test_power_off_waits_for_a_name();
    test_device();
    SUMMARY();
}
