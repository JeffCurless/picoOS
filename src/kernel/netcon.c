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
 * netcon.c — the shell over TCP.  See netcon.h.
 *
 * Who touches what:
 *   lwIP callbacks   run in the async context (a low-priority IRQ on core 0)
 *                    or inside wifi_lwip_end().  They fill the receive ring.
 *   the thread       does everything else that calls lwIP, between
 *                    wifi_lwip_begin/end: sends the transmit ring, opens the
 *                    receive window again, drops dead connections.
 *   stdio hooks      called by any thread that prints or reads.  They only use
 *                    the rings, never lwIP, and never wait: the SDK calls
 *                    out_chars with its print lock held, which spins.
 *
 * The receive ring has one writer and one reader (the shell), so it needs no
 * lock.  The transmit ring has several writers and uses one of the SDK's striped
 * spinlocks, since all the claimable ones are taken (docs/locking.md).
 */

#ifdef PICOOS_WIFI_AP_ENABLE

#include "netcon.h"
#include "arch.h"
#include "mem.h"
#include "syscall.h"
#include "task.h"
#include "wifi.h"

#include <string.h>

#include "pico/cyw43_arch.h"
#include "pico/stdio.h"
#include "pico/stdio/driver.h"
#include "lwip/pbuf.h"
#include "lwip/tcp.h"

#define RING          4096u          /* power of two, larger than TCP_WND */
#define PRIORITY         3u          /* above apps: a busy one must not block output */
#define STACK         1536u
#define IN_FLIGHT_MAX 2048u          /* leaves room in lwIP's 4 KB heap */
#define DEAD_MS      12000u          /* unanswered for this long: gone */

_Static_assert(TCP_WND < RING, "the receive ring must hold a full TCP window");

/* Ring indexes run freely; index % RING is the position. */
static uint8_t          *s_rx, *s_tx;    /* RING bytes each, from netcon_start() */
static volatile uint32_t s_rx_head, s_rx_tail;
static volatile uint32_t s_tx_head, s_tx_tail;
static volatile bool     s_lost;
static spin_lock_t      *s_tx_lock;

static volatile bool     s_connected;

/* Changes when a connection starts or ends, so the shell can drop a line that
 * a computer left unfinished (netcon_session()).  s_rx_start is where the
 * newest connection's input starts in the receive ring: what an earlier one
 * sent and the shell has not read yet is skipped.  Both written by the lwIP
 * callbacks only. */
static volatile uint32_t s_session;
static volatile uint32_t s_rx_start;
static uint32_t          s_read_session;  /* the reader's: when it last skipped */

/* Guarded by the lwIP lock. */
static struct tcp_pcb   *s_listen, *s_pcb;
static uint32_t          s_owed;         /* received, window not reopened yet */
static uint32_t          s_acked_tail;   /* s_rx_tail when it last was */
static uint32_t          s_alive_ms;     /* last sign of life */
static bool              s_thread;

static uint32_t now_ms(void)
{
    return to_ms_since_boot(get_absolute_time());
}

/* ---- transmit ring ------------------------------------------------------ */

/* Caller holds s_tx_lock. */
static void tx_copy(const char *buf, uint32_t len)
{
    uint32_t head = s_tx_head;
    for (uint32_t i = 0u; i < len; i++) {
        s_tx[(head + i) % RING] = (uint8_t)buf[i];
    }
    __dmb();
    s_tx_head = head + len;
}

/* All or nothing, so output is lost in pieces, not letters. */
static void tx_put(const char *buf, uint32_t len)
{
    static const char lost[] = "\r\n" NETCON_LOST "\r\n";
    uint32_t irq  = spin_lock_blocking(s_tx_lock);
    uint32_t room = RING - (s_tx_head - s_tx_tail);
    uint32_t mark = s_lost ? (uint32_t)sizeof(lost) - 1u : 0u;
    if (len + mark <= room) {
        if (mark != 0u) {
            tx_copy(lost, mark);
            s_lost = false;
        }
        tx_copy(buf, len);
    } else {
        s_lost = true;
    }
    spin_unlock(s_tx_lock, irq);
}

/* ---- stdio driver ------------------------------------------------------- */

static void netcon_out(const char *buf, int len)
{
    if (s_connected && len > 0) { tx_put(buf, (uint32_t)len); }
}

static int netcon_in(char *buf, int len)
{
    uint32_t tail = s_rx_tail;
    uint32_t session = s_session;
    if (session != s_read_session) {
        __dmb();
        s_read_session = session;
        uint32_t start = s_rx_start;
        if ((int32_t)(start - tail) > 0) {
            tail = start;            /* left by a computer that has gone */
            s_rx_tail = tail;
        }
    }
    uint32_t n    = s_rx_head - tail;
    if (n == 0u || len <= 0) { return PICO_ERROR_NO_DATA; }
    __dmb();
    if (n > (uint32_t)len) { n = (uint32_t)len; }
    for (uint32_t i = 0u; i < n; i++) {
        buf[i] = (char)s_rx[(tail + i) % RING];
    }
    __dmb();
    s_rx_tail = tail + n;
    return (int)n;
}

static stdio_driver_t s_driver = {
    .out_chars = netcon_out,
    .in_chars  = netcon_in,
#if PICO_STDIO_ENABLE_CRLF_SUPPORT
    .crlf_enabled = PICO_STDIO_DEFAULT_CRLF,
#endif
};

/* ---- connection (lwIP lock held, or in a callback) ---------------------- */

static void forget(void)
{
    if (s_pcb != NULL) { s_session++; }
    s_connected = false;
    s_pcb       = NULL;
}

static void drop(void)
{
    struct tcp_pcb *pcb = s_pcb;
    if (pcb == NULL) { return; }
    forget();
    tcp_arg(pcb, NULL);
    tcp_err(pcb, NULL);             /* tcp_abort would call it */
    tcp_abort(pcb);
}

static void on_error(void *arg, err_t err)
{
    (void)arg; (void)err;
    forget();                       /* lwIP has freed the pcb */
}

static err_t on_sent(void *arg, struct tcp_pcb *pcb, u16_t len)
{
    (void)arg; (void)pcb; (void)len;
    s_alive_ms = now_ms();
    return ERR_OK;
}

static err_t on_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
    (void)arg; (void)err;
    if (p == NULL) {                /* the computer closed the connection */
        tcp_recv(pcb, NULL);
        tcp_sent(pcb, NULL);
        tcp_err(pcb, NULL);
        forget();
        if (tcp_close(pcb) != ERR_OK) {
            tcp_abort(pcb);
            return ERR_ABRT;
        }
        return ERR_OK;
    }
    /* The window is smaller than the ring, so this fits unless the shell has not
     * read what an earlier connection sent and has not skipped it yet either.
     * Then lwIP offers it again. */
    uint32_t head = s_rx_head;
    if (p->tot_len > RING - (head - s_rx_tail)) { return ERR_MEM; }
    for (struct pbuf *q = p; q != NULL; q = q->next) {
        for (u16_t i = 0u; i < q->len; i++) {
            s_rx[head++ % RING] = ((const uint8_t *)q->payload)[i];
        }
    }
    __dmb();
    s_rx_head   = head;
    s_owed     += p->tot_len;
    s_alive_ms  = now_ms();
    pbuf_free(p);
    return ERR_OK;
}

static err_t on_accept(void *arg, struct tcp_pcb *pcb, err_t err)
{
    (void)arg;
    if (err != ERR_OK || pcb == NULL) { return ERR_VAL; }

    if (s_pcb != NULL) {
        if (!ip_addr_cmp(&s_pcb->remote_ip, &pcb->remote_ip)) {
            static const char busy[] = NETCON_BUSY "\r\n";
            (void)tcp_write(pcb, busy, sizeof(busy) - 1u, 0);
            (void)tcp_output(pcb);
            if (tcp_close(pcb) != ERR_OK) {
                tcp_abort(pcb);
                return ERR_ABRT;
            }
            return ERR_OK;
        }
        drop();                     /* the same computer again: replace it */
    }

    uint32_t irq = spin_lock_blocking(s_tx_lock);
    s_tx_tail = s_tx_head;          /* not for this computer */
    s_lost    = false;
    spin_unlock(s_tx_lock, irq);
    s_owed       = 0u;
    s_rx_start   = s_rx_head;       /* skip what the last one left unread */
    s_acked_tail = s_rx_head;
    s_alive_ms   = now_ms();

    tcp_nagle_disable(pcb);
    ip_set_option(pcb, SOF_KEEPALIVE);
    pcb->keep_idle  = 5000u;
    pcb->keep_intvl = 3000u;
    pcb->keep_cnt   = 3u;
    tcp_recv(pcb, on_recv);
    tcp_sent(pcb, on_sent);
    tcp_err(pcb, on_error);
    s_pcb       = pcb;
    __dmb();
    s_session++;
    s_connected = true;
    return ERR_OK;
}

/* ---- thread ------------------------------------------------------------- */

static void send_some(struct tcp_pcb *pcb)
{
    bool wrote = false;
    for (;;) {
        uint32_t tail = s_tx_tail;
        uint32_t n    = s_tx_head - tail;
        uint32_t busy = TCP_SND_BUF - tcp_sndbuf(pcb);
        if (n == 0u || busy >= IN_FLIGHT_MAX) { break; }
        __dmb();
        uint32_t to_end = RING - tail % RING;
        if (n > to_end)               { n = to_end; }
        if (n > IN_FLIGHT_MAX - busy) { n = IN_FLIGHT_MAX - busy; }
        if (n > TCP_MSS)              { n = TCP_MSS; }
        if (busy == 0u)               { s_alive_ms = now_ms(); }   /* start waiting */
        if (tcp_write(pcb, &s_tx[tail % RING], (u16_t)n, TCP_WRITE_FLAG_COPY) != ERR_OK) {
            break;                  /* out of memory for now: try again soon */
        }
        s_tx_tail = tail + n;
        wrote = true;
    }
    if (wrote) { (void)tcp_output(pcb); }
}

static void netcon_thread(void *arg)
{
    (void)arg;
    uint32_t checked = 0u;
    for (;;) {
        if (!s_connected) {
            sys_sleep(50);
            continue;
        }
        bool work = s_tx_head != s_tx_tail || s_rx_tail != s_acked_tail;
        if (work || now_ms() - checked >= 500u) {
            checked = now_ms();
            wifi_lwip_begin();
            struct tcp_pcb *pcb = s_pcb;
            if (pcb != NULL) {
                /* The reader may not have skipped yet: then tail is behind
                 * this connection's start, and nothing is read. */
                uint32_t tail = s_rx_tail;
                int32_t  read = (int32_t)(tail - s_acked_tail);
                uint32_t n    = read > 0 ? (uint32_t)read : 0u;
                if (read > 0) { s_acked_tail = tail; }
                if (n > s_owed) { n = s_owed; }
                if (n > 0u) {
                    s_owed -= n;
                    tcp_recved(pcb, (u16_t)n);
                }
                send_some(pcb);
                /* Keepalive only watches an idle connection.  With output
                 * waiting, lwIP would retry for minutes. */
                if (tcp_sndbuf(pcb) < TCP_SND_BUF && now_ms() - s_alive_ms > DEAD_MS) {
                    drop();
                }
            }
            wifi_lwip_end();
        }
        sys_sleep(2);
    }
}

/* ---- API ---------------------------------------------------------------- */

int netcon_start(void)
{
    if (!wifi_ap_is_up()) { return WIFI_ERR_ARG; }
    netcon_stop();

    if (!s_thread) {                /* first time: these stay for good */
        if (s_rx == NULL) {
            s_rx = kmalloc(2u * RING);
            if (s_rx == NULL) { return WIFI_ERR_NOMEM; }
            s_tx = s_rx + RING;
        }
        s_tx_lock = spin_lock_instance(next_striped_spin_lock_num());
        if (task_create_thread(task_get_kernel_proc(), "netcon", netcon_thread,
                               NULL, PRIORITY, STACK) == NULL) {
            return WIFI_ERR_NOMEM;
        }
        s_thread = true;
        stdio_set_driver_enabled(&s_driver, true);
    }

    int rc = WIFI_ERR_NOMEM;
    wifi_lwip_begin();
    struct tcp_pcb *pcb = tcp_new_ip_type(IPADDR_TYPE_V4);
    if (pcb != NULL) {
        ip_addr_t ip;
        static const uint8_t b[4] = { WIFI_AP_IP };
        IP_ADDR4(&ip, b[0], b[1], b[2], b[3]);
        ip_set_option(pcb, SOF_REUSEADDR);
        /* Only from our own network, never one joined with wifi_connect(). */
        tcp_bind_netif(pcb, &cyw43_state.netif[CYW43_ITF_AP]);
        if (tcp_bind(pcb, &ip, NETCON_PORT) != ERR_OK) {
            tcp_abort(pcb);
            rc = WIFI_ERR_BIND;
        } else {
            struct tcp_pcb *l = tcp_listen_with_backlog(pcb, 2);
            if (l == NULL) {
                tcp_abort(pcb);
            } else {
                tcp_accept(l, on_accept);
                s_listen = l;
                rc = 0;
            }
        }
    }
    wifi_lwip_end();
    return rc;
}

void netcon_stop(void)
{
    wifi_lwip_begin();
    drop();
    if (s_listen != NULL) {
        (void)tcp_close(s_listen);
        s_listen = NULL;
    }
    wifi_lwip_end();
}

bool netcon_connected(void)
{
    return s_connected;
}

uint32_t netcon_session(void)
{
    return s_session;
}

#endif /* PICOOS_WIFI_AP_ENABLE */
