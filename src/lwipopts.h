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

#ifndef LWIPOPTS_H
#define LWIPOPTS_H

/*
 * lwipopts.h — lwIP configuration for picoOS
 *
 * Built with pico_cyw43_arch_lwip_threadsafe_background, which drives CYW43
 * from a hardware alarm IRQ.  NO_SYS=1 still applies — it tells lwIP not to
 * use its own OS abstraction layer, independent of the CYW43 arch variant.
 *
 * Memory budget note (RP2040, 264 KB SRAM):
 *   lwIP heap (MEM_SIZE)         4 KB
 *   PBUF pool (8 × 1535 B)     ~12 KB
 *   TCP/UDP state structs       ~2 KB
 *   ─────────────────────────────────
 *   Total                      ~18 KB
 *
 * A project that needs more (say, UDP sockets of its own) names a header in
 * the CMake variable PICOOS_LWIP_CONFIG.  It is included first, and what it
 * defines replaces the settings below that are inside an #ifndef.  See
 * docs/project-submodule.md.
 */
#ifdef PICOOS_LWIP_CONFIG_FILE
#include PICOOS_LWIP_CONFIG_FILE
#endif

/* ---- Required by lwIP ----------------------------------------------------- */
#define NO_SYS                      1   /* lwIP runs without its own OS layer */
#define LWIP_SOCKET                 0   /* no POSIX socket API                */
#define LWIP_NETCONN                0   /* no netconn API                     */

/* ---- Memory allocator ----------------------------------------------------- */
/* MEM_LIBC_MALLOC must be 0 with threadsafe_background: CYW43 callbacks run
 * from an IRQ context where calling libc malloc is not safe. */
#define MEM_LIBC_MALLOC             0
#define MEM_ALIGNMENT               4
#ifndef MEM_SIZE
#define MEM_SIZE                    4096    /* lwIP internal heap size          */
#endif

/* ---- Packet buffers ------------------------------------------------------- */
/* Every received packet takes one, whatever its size, as each can hold a full
 * TCP_MSS.  It goes back as soon as the packet is handled, so only packets that
 * must wait for others use up the pool.  Both kinds are limited, so that one
 * sender cannot take all the buffers: by default lwIP would let fragments have
 * 10, and TCP data that arrives out of order any number. */
#ifndef PBUF_POOL_SIZE
#define PBUF_POOL_SIZE              8
#endif
#ifndef IP_REASS_MAX_PBUFS
#define IP_REASS_MAX_PBUFS          4       /* fragments, all senders together:
                                             * datagrams up to ~5.9 KB          */
#endif
#ifndef MEMP_NUM_REASSDATA
#define MEMP_NUM_REASSDATA          2       /* incomplete datagrams at a time   */
#endif
#ifndef TCP_OOSEQ_MAX_PBUFS
#define TCP_OOSEQ_MAX_PBUFS         2       /* out of order, per connection; the
                                             * window is 2 segments anyway      */
#endif

/* ---- Protocols ------------------------------------------------------------ */
#define LWIP_ARP                    1
#define LWIP_ETHERNET               1
#define LWIP_ICMP                   1       /* ping support                     */
#define LWIP_RAW                    1
#define LWIP_IPV4                   1
#define LWIP_UDP                    1       /* required for DHCP                */
#define LWIP_TCP                    1       /* available for future student use */
#define LWIP_DHCP                   1       /* DHCP client for IP assignment    */
#ifndef LWIP_DNS
#define LWIP_DNS                    0       /* not needed yet                   */
#endif
#define LWIP_IGMP                   1       /* multicast group membership       */

/* ---- TCP tuning (conservative for RP2040) --------------------------------- */
#define TCP_MSS                     1460
#define TCP_WND                     (2 * TCP_MSS)   /* netcon.c holds one window */
#define TCP_SND_BUF                 (4 * TCP_MSS)
#define TCP_SND_QUEUELEN            ((2 * (TCP_SND_BUF) + (TCP_MSS - 1)) / (TCP_MSS))
#ifndef MEMP_NUM_TCP_SEG
#define MEMP_NUM_TCP_SEG            16
#endif
#define SO_REUSE                    1       /* without it SOF_REUSEADDR does nothing, and
                                             * netcon cannot listen again for 2 minutes
                                             * after it closed a connection (TIME_WAIT) */
#define LWIP_TCP_KEEPALIVE          1       /* netcon: notice a vanished computer */
#ifndef MEMP_NUM_UDP_PCB
#define MEMP_NUM_UDP_PCB            6       /* DHCP client and server, 2 multicast */
#endif

/* ---- Callbacks ------------------------------------------------------------ */
#define LWIP_NETIF_STATUS_CALLBACK  1   /* called when IP address changes      */
#define LWIP_NETIF_LINK_CALLBACK    1   /* called when link goes up/down       */
#define LWIP_NETIF_HOSTNAME         1   /* allow setting a hostname            */
#define LWIP_NETIF_TX_SINGLE_PBUF   1   /* more efficient for CYW43           */

/* ---- DHCP tweaks ---------------------------------------------------------- */
#define DHCP_DOES_ARP_CHECK         0   /* skip ARP probe — faster association */
#define LWIP_DHCP_DOES_ACD_CHECK    0   /* skip address conflict detection     */

/* ---- Checksum ------------------------------------------------------------- */
#define LWIP_CHKSUM_ALGORITHM       3   /* best algorithm for Cortex-M0+      */

/* ---- Debug (disabled in production builds) -------------------------------- */
#define LWIP_DEBUG                  0
#define LWIP_STATS                  0

#endif /* LWIPOPTS_H */
