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
 * gamepad.c — one Bluetooth game controller.  See gamepad.h.
 *
 * Two BTstack hosts sit side by side and feed one decoder:
 *
 *   Classic   hid_host: the robot pages the controller while pairing; later
 *             the controller pages the robot when it is switched on, so the
 *             robot stays connectable while a Classic controller is paired.
 *   LE        hids_host (HID over GATT): the robot connects, the Security
 *             Manager pairs (later: re-encrypts with the bond), then the HID
 *             service is discovered and its reports arrive as notifications.
 *             After pairing, gap_auto_connection_start() reconnects whenever
 *             the controller advertises.
 *
 * Concurrency.  Every BTstack callback, and so every state change below, runs
 * in the CYW43 async context (a low-priority IRQ on core 0).  Threads read the
 * state only between wifi_lwip_begin() and wifi_lwip_end().  Commands from
 * threads (pair, forget, cancel) are only recorded there; a zero-delay BTstack
 * timer carries them out in the async context.  That matters for forget and
 * pair: deleting the bond writes BTstack's flash bank, and flash_safe_execute()
 * works only on core 0.
 *
 * The bond.  BTstack keeps the link key (Classic) or the LTK (LE) itself.  We
 * add one TLV record, gp_bond_t, so that after a reboot we know which device
 * is ours and how to reach it.
 */
#ifdef PICOOS_GAMEPAD_ENABLE

#include "kernel/arch.h"
#include "kernel/gamepad.h"
#include "kernel/bluetooth.h"
#include "kernel/wifi.h"        /* wifi_lwip_begin/end */
#include "kernel/syscall.h"     /* sys_sleep */
#include "shell/shell.h"
#include "btstack.h"
#include "btstack_tlv.h"
#include "ble/gatt-service/hids_host.h"
#include <string.h>
#include <stdlib.h>

/* ---- tuning -------------------------------------------------------------- */
#define GP_INQUIRY_LEN        4u        /* x 1.28 s, then start again        */
#define GP_CONNECT_TIMEOUT_MS 15000u    /* connect + pair + discover         */
#define GP_SWITCH_RETRY_MS    1000u     /* re-ask for full reports           */
#define GP_SWITCH_TRIES       3u
#define GP_DESC_SIZE          512u      /* HID report descriptor storage     */

/* Classic link supervision timeout, in 0.625 ms slots: a controller that is
 * switched off or out of range is dropped after 1 s, not the default 20 s. */
#define GP_LINK_SUPERVISION   1600u

/* LE connection: 7.5-15 ms interval, no slave latency, 500 ms supervision
 * timeout (units of 10 ms), for the same reason. */
#define GP_LE_INTERVAL_MIN    6u        /* x 1.25 ms */
#define GP_LE_INTERVAL_MAX    12u
#define GP_LE_SUPERVISION     50u

#define GP_TLV_TAG  ((((uint32_t)'G') << 24) | (((uint32_t)'P') << 16) | \
                     (((uint32_t)'A') << 8) | 'D')
#define GP_BOND_MAGIC 0x47504231u      /* "GPB1" */

/* HID usages we decode. */
#define UP_GENERIC_DESKTOP 0x01u
#define UP_SIMULATION      0x02u
#define UP_BUTTON          0x09u
#define UP_CONSUMER        0x0Cu
#define U_X   0x30u
#define U_Y   0x31u
#define U_Z   0x32u
#define U_RX  0x33u
#define U_RY  0x34u
#define U_RZ  0x35u
#define U_HAT 0x39u
#define U_ACCELERATOR 0xC4u
#define U_BRAKE       0xC5u
#define U_RECORD      0xB2u             /* Xbox Share button */

/* GAP appearance values (HID category). */
#define APPEARANCE_JOYSTICK 0x03C3u
#define APPEARANCE_GAMEPAD  0x03C4u

/* ---- state (async context) ----------------------------------------------- */
typedef struct {
    uint32_t magic;
    uint8_t  le;
    uint8_t  addr_type;
    uint8_t  kind;
    uint8_t  pad;
    bd_addr_t addr;
    char     name[GP_NAME_LEN];
} gp_bond_t;

static gp_bond_t          g_bond;
static bool               g_paired;

static volatile gamepad_link_t g_link = GP_LINK_OFF;
static bool               g_pairing;          /* a pair window is open      */
static uint32_t           g_pair_end_ms;

/* The connection being set up or in use. */
static bool               g_cand_le;
static bd_addr_t          g_cand_addr;
static bd_addr_type_t     g_cand_addr_type;
static gamepad_kind_t     g_cand_kind;
static char               g_cand_name[GP_NAME_LEN];
static hci_con_handle_t   g_handle = HCI_CON_HANDLE_INVALID;   /* LE */
static uint16_t           g_hid_cid;          /* Classic                    */
static uint16_t           g_hids_cid;         /* LE                         */
static bool               g_desc_ok;
static bool               g_le_report_id_prefix;   /* see decode_le()       */

static gamepad_state_t    g_state;
static uint64_t           g_last_us;
static uint32_t           g_reports;
static uint32_t           g_connects;

/* Pro Controller protocol (kind GP_KIND_SWITCH). */
static uint8_t            g_sw_counter;
static uint8_t            g_sw_tries;
static bool               g_sw_full;          /* 0x30 reports arriving      */
static uint8_t            g_sw_out[11];       /* hid_host keeps the pointer */

/* Thread commands, carried out by cmd_timer_handler(). */
#define CMD_PAIR    (1u << 0)
#define CMD_FORGET  (1u << 1)
#define CMD_CANCEL  (1u << 2)
static uint8_t            g_cmd;
static uint32_t           g_cmd_pair_ms;

static btstack_timer_source_t g_cmd_timer;
static btstack_timer_source_t g_pair_timer;
static btstack_timer_source_t g_conn_timer;
static btstack_timer_source_t g_sw_timer;

static btstack_packet_callback_registration_t g_hci_cb;
static btstack_packet_callback_registration_t g_sm_cb;

static uint8_t            g_desc_classic[GP_DESC_SIZE];
static uint8_t            g_desc_le[GP_DESC_SIZE];

/* A one-entry GATT database: the GAP device name.  Some LE controllers read
 * it, and an ATT request with no server to answer it stalls the link.  Made
 * with BTstack's tool/compile_gatt.py from
 *     PRIMARY_SERVICE, GAP_SERVICE
 *     CHARACTERISTIC, GAP_DEVICE_NAME, READ, "picoOS"                     */
static const uint8_t gp_att_db[] = {
    1,                                                          /* version */
    0x0a, 0x00, 0x02, 0x00, 0x01, 0x00, 0x00, 0x28, 0x00, 0x18,
    0x0d, 0x00, 0x02, 0x00, 0x02, 0x00, 0x03, 0x28, 0x02, 0x03, 0x00, 0x00, 0x2a,
    0x0e, 0x00, 0x02, 0x00, 0x03, 0x00, 0x00, 0x2a,
    'p', 'i', 'c', 'o', 'O', 'S',
    0x00, 0x00,                                                 /* end */
};

/* ---- helpers ------------------------------------------------------------- */
static uint32_t now_ms(void)
{
    return (uint32_t)(time_us_64() / 1000u);
}

static void set_timer(btstack_timer_source_t *t, uint32_t ms,
                      void (*fn)(btstack_timer_source_t *))
{
    btstack_run_loop_remove_timer(t);
    btstack_run_loop_set_timer_handler(t, fn);
    btstack_run_loop_set_timer(t, ms);
    btstack_run_loop_add_timer(t);
}

static void copy_name(char *dst, const uint8_t *src, size_t len)
{
    if (len >= GP_NAME_LEN) len = GP_NAME_LEN - 1u;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static void state_clear(void)
{
    memset(&g_state, 0, sizeof(g_state));
}

/* ---- the bond ------------------------------------------------------------ */
static void bond_load(void)
{
    const btstack_tlv_t *tlv;
    void *ctx;
    btstack_tlv_get_instance(&tlv, &ctx);
    g_paired = false;
    if (tlv == NULL) return;
    gp_bond_t b;
    int len = tlv->get_tag(ctx, GP_TLV_TAG, (uint8_t *)&b, sizeof(b));
    if (len == (int)sizeof(b) && b.magic == GP_BOND_MAGIC) {
        g_bond   = b;
        g_paired = true;
    }
}

static void bond_save(void)
{
    const btstack_tlv_t *tlv;
    void *ctx;
    btstack_tlv_get_instance(&tlv, &ctx);
    memset(&g_bond, 0, sizeof(g_bond));
    g_bond.magic     = GP_BOND_MAGIC;
    g_bond.le        = g_cand_le ? 1u : 0u;
    g_bond.addr_type = (uint8_t)g_cand_addr_type;
    g_bond.kind      = (uint8_t)g_cand_kind;
    memcpy(g_bond.addr, g_cand_addr, sizeof(bd_addr_t));
    memcpy(g_bond.name, g_cand_name, GP_NAME_LEN);
    g_paired = true;
    if (tlv != NULL)
        tlv->store_tag(ctx, GP_TLV_TAG, (const uint8_t *)&g_bond, sizeof(g_bond));
}

/* Drop our record and every key BTstack holds: picoOS bonds with nothing
 * else.  Writes flash, so async context only. */
static void bond_delete(void)
{
    const btstack_tlv_t *tlv;
    void *ctx;
    btstack_tlv_get_instance(&tlv, &ctx);
    if (tlv != NULL) tlv->delete_tag(ctx, GP_TLV_TAG);
    gap_delete_all_link_keys();
    for (int i = 0; i < le_device_db_max_count(); i++) {
        int       type = BD_ADDR_TYPE_UNKNOWN;
        bd_addr_t a;
        sm_key_t  irk;
        le_device_db_info(i, &type, a, irk);
        if (type != BD_ADDR_TYPE_UNKNOWN) le_device_db_remove(i);
    }
    g_paired = false;
    memset(&g_bond, 0, sizeof(g_bond));
}

/* ---- link management ----------------------------------------------------- */
static void start_pair_scan(void);

/* Not connected: wait for the bonded controller, or look for one while a
 * pair window is open. */
static void go_idle(void)
{
    btstack_run_loop_remove_timer(&g_conn_timer);
    btstack_run_loop_remove_timer(&g_sw_timer);
    g_handle   = HCI_CON_HANDLE_INVALID;
    g_hid_cid  = 0u;
    g_hids_cid = 0u;
    g_desc_ok  = false;
    g_sw_full  = false;
    state_clear();

    if (g_pairing && (int32_t)(g_pair_end_ms - now_ms()) > 0) {
        start_pair_scan();
        return;
    }
    if (g_pairing) {
        g_pairing = false;
        btstack_run_loop_remove_timer(&g_pair_timer);
    }
    if (g_paired) {
        g_link = GP_LINK_WAITING;
        if (g_bond.le) {
            gap_connectable_control(0);
            gap_auto_connection_start((bd_addr_type_t)g_bond.addr_type, g_bond.addr);
        } else {
            gap_connectable_control(1);   /* the controller pages us */
        }
    } else {
        g_link = GP_LINK_UNPAIRED;
        gap_connectable_control(0);
    }
}

static void stop_pair_scan(void)
{
    gap_inquiry_stop();
    gap_stop_scan();
}

static void start_pair_scan(void)
{
    g_link = GP_LINK_PAIRING;
    gap_inquiry_start(GP_INQUIRY_LEN);
    /* Active scan, so a controller that names itself only in the scan
     * response is still recognised.  30 ms interval, 30 ms window. */
    gap_set_scan_parameters(1, 48, 48);
    gap_start_scan();
}

static void disconnect_current(void)
{
    if (g_hid_cid != 0u) hid_host_disconnect(g_hid_cid);
    if (g_handle != HCI_CON_HANDLE_INVALID) gap_disconnect(g_handle);
}

/* A disconnect normally ends in a close event, which calls go_idle().  If
 * none comes, give up on it after this long. */
#define GP_CLOSE_WAIT_MS 3000u

static void force_idle_handler(btstack_timer_source_t *t)
{
    (void)t;
    if (g_link == GP_LINK_CONNECTING || g_link == GP_LINK_CONNECTED) go_idle();
}

static void conn_timeout_handler(btstack_timer_source_t *t)
{
    (void)t;
    if (g_link != GP_LINK_CONNECTING) return;
    if (g_hid_cid == 0u && g_handle == HCI_CON_HANDLE_INVALID && g_cand_le) {
        gap_connect_cancel();     /* still waiting for the LE connection */
        go_idle();
        return;
    }
    disconnect_current();
    set_timer(&g_conn_timer, GP_CLOSE_WAIT_MS, force_idle_handler);
}

static void pair_timeout_handler(btstack_timer_source_t *t)
{
    (void)t;
    if (!g_pairing) return;
    g_pairing = false;
    if (g_link == GP_LINK_PAIRING) {
        stop_pair_scan();
        go_idle();
    }
    /* CONNECTING: let that attempt finish (conn_timeout_handler bounds it). */
}

/* A connection is up and reports may come.  Save the bond on first pairing. */
static void link_up(void)
{
    btstack_run_loop_remove_timer(&g_conn_timer);
    if (g_pairing) {
        g_pairing = false;
        btstack_run_loop_remove_timer(&g_pair_timer);
        bond_save();
    }
    state_clear();
    g_state.connected = true;
    g_last_us = time_us_64();
    g_link    = GP_LINK_CONNECTED;
    g_connects++;
}

/* ---- decoding ------------------------------------------------------------ */
/* Raw button numbers (HID button usage - 1) to GP_BTN_* bits, per layout. */
static const uint32_t map_generic[] = {
    GP_BTN_A, GP_BTN_B, GP_BTN_X, GP_BTN_Y, GP_BTN_LB, GP_BTN_RB,
    GP_BTN_BACK, GP_BTN_START, GP_BTN_LSTICK, GP_BTN_RSTICK, GP_BTN_HOME,
};
static const uint32_t map_xbox[] = {      /* Xbox Wireless, LE firmware 5.x */
    GP_BTN_A, GP_BTN_B, 0, GP_BTN_X, GP_BTN_Y, 0, GP_BTN_LB, GP_BTN_RB,
    0, 0, GP_BTN_BACK, GP_BTN_START, GP_BTN_HOME, GP_BTN_LSTICK, GP_BTN_RSTICK,
};
static const uint32_t map_switch[] = {    /* Pro Controller simple report 0x3F */
    GP_BTN_A, GP_BTN_B, GP_BTN_X, GP_BTN_Y, GP_BTN_LB, GP_BTN_RB,
    GP_BTN_LT, GP_BTN_RT, GP_BTN_BACK, GP_BTN_START, GP_BTN_LSTICK,
    GP_BTN_RSTICK, GP_BTN_HOME, GP_BTN_SHARE,
};

static uint32_t map_buttons(uint32_t raw, gamepad_kind_t kind)
{
    const uint32_t *map;
    size_t n;
    switch (kind) {
    case GP_KIND_XBOX:   map = map_xbox;   n = sizeof(map_xbox) / sizeof(map_xbox[0]);     break;
    case GP_KIND_SWITCH: map = map_switch; n = sizeof(map_switch) / sizeof(map_switch[0]); break;
    default:             map = map_generic; n = sizeof(map_generic) / sizeof(map_generic[0]); break;
    }
    uint32_t out = 0u;
    for (size_t i = 0; i < n; i++) {
        if ((raw & (1u << i)) != 0u) out |= map[i];
    }
    return out;
}

/* Hat switch value 0..7 (clockwise from up) to d-pad bits. */
static uint32_t hat_to_dpad(int32_t hat)
{
    static const uint32_t dirs[8] = {
        GP_BTN_UP,                  GP_BTN_UP | GP_BTN_RIGHT,
        GP_BTN_RIGHT,               GP_BTN_DOWN | GP_BTN_RIGHT,
        GP_BTN_DOWN,                GP_BTN_DOWN | GP_BTN_LEFT,
        GP_BTN_LEFT,                GP_BTN_UP | GP_BTN_LEFT,
    };
    return (hat >= 0 && hat < 8) ? dirs[hat] : 0u;
}

/* A stick axis of `size` bits to -1..1.  The logical range is taken to be the
 * whole field (0..2^n-1, or -2^(n-1)..2^(n-1)-1 when the minimum is negative),
 * which holds for every gamepad descriptor seen so far. */
static float axis_norm(int32_t v, uint32_t size, int32_t lmin)
{
    if (size == 0u || size > 16u) return 0.0f;
    float half = (float)(1u << (size - 1u));
    float f = lmin < 0 ? (float)v / half : ((float)v - half) / half;
    return clampf(f, -1.0f, 1.0f);
}

static float trigger_norm(int32_t v, uint32_t size)
{
    if (size == 0u || size > 16u) return 0.0f;
    return clampf((float)v / (float)((1u << size) - 1u), 0.0f, 1.0f);
}

static void report_done(void)
{
    if ((g_state.buttons & GP_BTN_LT) != 0u && g_state.lt < 0.5f) g_state.lt = 1.0f;
    if ((g_state.buttons & GP_BTN_RT) != 0u && g_state.rt < 0.5f) g_state.rt = 1.0f;
    if (g_state.lt >= 0.5f) g_state.buttons |= GP_BTN_LT;
    if (g_state.rt >= 0.5f) g_state.buttons |= GP_BTN_RT;
    g_state.seq++;
    g_reports++;
    g_last_us = time_us_64();
}

/* Decode an input report with its HID descriptor.  rep starts with the
 * report ID when the descriptor declares IDs.  Fields a report does not carry
 * keep their last value (controllers send battery and other reports too). */
static void decode_hid(const uint8_t *desc, uint16_t dlen,
                       const uint8_t *rep, uint16_t rlen, gamepad_kind_t kind)
{
    if (desc == NULL || dlen == 0u || rlen == 0u) return;

    btstack_hid_parser_t p;
    btstack_hid_parser_init(&p, desc, dlen, HID_REPORT_TYPE_INPUT, rep, rlen);

    float    ax[6] = {0};               /* X Y Z Rx Ry Rz */
    bool     has[6] = {false};
    float    brake = 0.0f, accel = 0.0f;
    bool     has_brake = false, has_accel = false;
    uint32_t raw = 0u;
    bool     has_buttons = false;
    int32_t  hat = -1;
    bool     has_hat = false;
    bool     share = false, has_share = false;

    while (btstack_hid_parser_has_more(&p)) {
        uint16_t page, usage;
        int32_t  v;
        btstack_hid_parser_get_field(&p, &page, &usage, &v);
        uint32_t size = p.descriptor_usage_item.size;
        int32_t  lmin = p.descriptor_usage_item.global_logical_minimum;

        if (page == UP_GENERIC_DESKTOP) {
            if (usage >= U_X && usage <= U_RZ) {
                unsigned i = (unsigned)(usage - U_X);
                ax[i]  = axis_norm(v, size, lmin);
                has[i] = true;
            } else if (usage == U_HAT) {
                hat     = v - lmin;
                if (lmin == 0 && v > 7) hat = -1;     /* null state */
                has_hat = true;
            }
        } else if (page == UP_BUTTON) {
            has_buttons = true;
            if (v != 0 && usage >= 1u && usage <= 32u) raw |= 1u << (usage - 1u);
        } else if (page == UP_SIMULATION) {
            if (usage == U_BRAKE)       { brake = trigger_norm(v, size); has_brake = true; }
            if (usage == U_ACCELERATOR) { accel = trigger_norm(v, size); has_accel = true; }
        } else if (page == UP_CONSUMER && usage == U_RECORD) {
            share = v != 0; has_share = true;
        }
    }

    bool any = has[0] || has[1] || has_buttons || has_hat || has_brake ||
               has_accel || has_share;
    if (!any) return;

    if (has[0]) g_state.lx = ax[0];
    if (has[1]) g_state.ly = -ax[1];
    /* Right stick: Rx/Ry when the descriptor has them (Switch layout),
     * otherwise Z/Rz (Xbox and most DirectInput pads). */
    if (has[3])      g_state.rx = ax[3];
    else if (has[2]) g_state.rx = ax[2];
    if (has[4])      g_state.ry = -ax[4];
    else if (has[5]) g_state.ry = -ax[5];
    if (has_brake) g_state.lt = brake;
    if (has_accel) g_state.rt = accel;

    uint32_t keep = 0u;
    if (has_buttons || has_hat) {
        uint32_t dpad = has_hat ? hat_to_dpad(hat)
                                : (g_state.buttons & (GP_BTN_UP | GP_BTN_DOWN |
                                                      GP_BTN_LEFT | GP_BTN_RIGHT));
        uint32_t btns = has_buttons ? map_buttons(raw, kind)
                                    : (g_state.buttons & ~(GP_BTN_UP | GP_BTN_DOWN |
                                                           GP_BTN_LEFT | GP_BTN_RIGHT |
                                                           GP_BTN_SHARE));
        keep = g_state.buttons & GP_BTN_SHARE;
        g_state.buttons = btns | dpad | keep;
        if (!has_buttons) g_state.buttons &= ~(GP_BTN_LT | GP_BTN_RT);
    }
    if (has_share) {
        if (share) g_state.buttons |= GP_BTN_SHARE;
        else       g_state.buttons &= ~GP_BTN_SHARE;
    }
    report_done();
}

/* Pro Controller standard input (reports 0x30 and 0x21), from byte 2 of the
 * report data: 3 button bytes, then two 12-bit sticks of 3 bytes each. */
static float switch_axis(uint32_t v)
{
    /* Centre 2048; about +-1500 at full travel (factory calibration differs
     * per controller, so leave a margin and clamp). */
    return clampf(((float)v - 2048.0f) / 1500.0f, -1.0f, 1.0f);
}

static void decode_switch_std(const uint8_t *d)
{
    uint8_t r = d[2], s = d[3], l = d[4];
    uint32_t b = 0u;
    if (r & 0x04u) b |= GP_BTN_A;       /* Nintendo B, bottom */
    if (r & 0x08u) b |= GP_BTN_B;       /* Nintendo A, right  */
    if (r & 0x01u) b |= GP_BTN_X;       /* Nintendo Y, left   */
    if (r & 0x02u) b |= GP_BTN_Y;       /* Nintendo X, top    */
    if (r & 0x40u) b |= GP_BTN_RB;
    if (r & 0x80u) b |= GP_BTN_RT;
    if (s & 0x01u) b |= GP_BTN_BACK;
    if (s & 0x02u) b |= GP_BTN_START;
    if (s & 0x04u) b |= GP_BTN_RSTICK;
    if (s & 0x08u) b |= GP_BTN_LSTICK;
    if (s & 0x10u) b |= GP_BTN_HOME;
    if (s & 0x20u) b |= GP_BTN_SHARE;
    if (l & 0x01u) b |= GP_BTN_DOWN;
    if (l & 0x02u) b |= GP_BTN_UP;
    if (l & 0x04u) b |= GP_BTN_RIGHT;
    if (l & 0x08u) b |= GP_BTN_LEFT;
    if (l & 0x40u) b |= GP_BTN_LB;
    if (l & 0x80u) b |= GP_BTN_LT;

    const uint8_t *ls = &d[5], *rs = &d[8];
    g_state.lx = switch_axis((uint32_t)ls[0] | ((uint32_t)(ls[1] & 0x0Fu) << 8));
    g_state.ly = switch_axis((uint32_t)(ls[1] >> 4) | ((uint32_t)ls[2] << 4));
    g_state.rx = switch_axis((uint32_t)rs[0] | ((uint32_t)(rs[1] & 0x0Fu) << 8));
    g_state.ry = switch_axis((uint32_t)(rs[1] >> 4) | ((uint32_t)rs[2] << 4));
    g_state.lt = (b & GP_BTN_LT) ? 1.0f : 0.0f;
    g_state.rt = (b & GP_BTN_RT) ? 1.0f : 0.0f;
    g_state.buttons = b;
    report_done();
}

/* Send a Pro Controller subcommand: output report 0x01 = packet counter,
 * 8 bytes of neutral rumble, subcommand, argument. */
static void switch_subcmd(uint8_t cmd, uint8_t arg)
{
    static const uint8_t rumble[8] = { 0x00, 0x01, 0x40, 0x40, 0x00, 0x01, 0x40, 0x40 };
    g_sw_out[0] = g_sw_counter++ & 0x0Fu;
    memcpy(&g_sw_out[1], rumble, sizeof(rumble));
    g_sw_out[9]  = cmd;
    g_sw_out[10] = arg;
    hid_host_send_report(g_hid_cid, 0x01, g_sw_out, sizeof(g_sw_out));
}

/* Ask for full reports (0x30, sent every 15 ms) until they come. */
static void switch_timer_handler(btstack_timer_source_t *t)
{
    (void)t;
    if (g_sw_full || g_hid_cid == 0u || g_sw_tries >= GP_SWITCH_TRIES) return;
    g_sw_tries++;
    switch_subcmd(0x03u, 0x30u);              /* set input report mode */
    set_timer(&g_sw_timer, GP_SWITCH_RETRY_MS, switch_timer_handler);
}

static void decode_classic(const uint8_t *rep, uint16_t len)
{
    if (len < 1u) return;
    uint8_t id = rep[0];
    if (g_cand_kind == GP_KIND_SWITCH && len >= 12u && (id == 0x30u || id == 0x21u)) {
        if (id == 0x30u) {
            if (!g_sw_full) {
                g_sw_full = true;
                btstack_run_loop_remove_timer(&g_sw_timer);
                switch_subcmd(0x30u, 0x01u);   /* player 1 light on */
            }
            g_state.streaming = true;
        }
        decode_switch_std(&rep[1]);
        return;
    }
    if (!g_desc_ok) return;
    decode_hid(hid_descriptor_storage_get_descriptor_data(g_hid_cid),
               hid_descriptor_storage_get_descriptor_len(g_hid_cid),
               rep, len, g_cand_kind);
}

/* hids_host puts the report ID in front of every report, even when the
 * descriptor declares none; then it has to come off again. */
static void decode_le(uint8_t service, const uint8_t *rep, uint16_t len)
{
    const uint8_t *desc = hids_host_descriptor_storage_get_descriptor_data(g_hids_cid, service);
    uint16_t dlen       = hids_host_descriptor_storage_get_descriptor_len(g_hids_cid, service);
    if (!g_le_report_id_prefix) {
        if (len < 2u) return;
        rep++;
        len--;
    }
    decode_hid(desc, dlen, rep, len, g_cand_kind);
}

/* ---- recognising a controller while pairing ------------------------------ */
/* Class of Device: major class Peripheral (0x05), minor joystick or gamepad. */
static bool cod_is_gamepad(uint32_t cod)
{
    if (((cod >> 8) & 0x1Fu) != 0x05u) return false;
    uint32_t sub = (cod >> 2) & 0x0Fu;
    return sub == 0x01u || sub == 0x02u;
}

static bool contains(const char *s, const char *what)
{
    return strstr(s, what) != NULL;
}

/* An LE advertisement from a gamepad: the gamepad or joystick appearance, or
 * the HID service together with a name that says controller or gamepad. */
static bool adv_is_gamepad(const uint8_t *ad, uint8_t len, char *name,
                           bool *microsoft)
{
    bool hid = false;
    uint16_t appearance = 0u;
    name[0] = '\0';
    *microsoft = false;
    ad_context_t it;
    for (ad_iterator_init(&it, len, ad); ad_iterator_has_more(&it); ad_iterator_next(&it)) {
        uint8_t        type = ad_iterator_get_data_type(&it);
        uint8_t        n    = ad_iterator_get_data_len(&it);
        const uint8_t *d    = ad_iterator_get_data(&it);
        switch (type) {
        case BLUETOOTH_DATA_TYPE_INCOMPLETE_LIST_OF_16_BIT_SERVICE_CLASS_UUIDS:
        case BLUETOOTH_DATA_TYPE_COMPLETE_LIST_OF_16_BIT_SERVICE_CLASS_UUIDS:
            for (uint8_t i = 0; i + 1u < n; i += 2u) {
                if (little_endian_read_16(d, i) == ORG_BLUETOOTH_SERVICE_HUMAN_INTERFACE_DEVICE)
                    hid = true;
            }
            break;
        case BLUETOOTH_DATA_TYPE_APPEARANCE:
            if (n >= 2u) appearance = little_endian_read_16(d, 0);
            break;
        case BLUETOOTH_DATA_TYPE_SHORTENED_LOCAL_NAME:
        case BLUETOOTH_DATA_TYPE_COMPLETE_LOCAL_NAME:
            copy_name(name, d, n);
            break;
        case BLUETOOTH_DATA_TYPE_MANUFACTURER_SPECIFIC_DATA:
            if (n >= 2u && little_endian_read_16(d, 0) == 0x0006u) *microsoft = true;
            break;
        default:
            break;
        }
    }
    if (appearance == APPEARANCE_GAMEPAD || appearance == APPEARANCE_JOYSTICK) return true;
    return hid && (contains(name, "ontroller") || contains(name, "amepad"));
}

/* ---- BTstack callbacks --------------------------------------------------- */
static void on_inquiry_result(const uint8_t *packet)
{
    uint32_t cod = gap_event_inquiry_result_get_class_of_device(packet);
    if (!cod_is_gamepad(cod)) return;

    stop_pair_scan();
    g_cand_le = false;
    gap_event_inquiry_result_get_bd_addr(packet, g_cand_addr);
    g_cand_addr_type = BD_ADDR_TYPE_ACL;
    g_cand_kind = GP_KIND_GENERIC;      /* refined by its descriptor */
    g_cand_name[0] = '\0';
    if (gap_event_inquiry_result_get_name_available(packet))
        copy_name(g_cand_name, gap_event_inquiry_result_get_name(packet),
                  gap_event_inquiry_result_get_name_len(packet));
    g_link = GP_LINK_CONNECTING;
    set_timer(&g_conn_timer, GP_CONNECT_TIMEOUT_MS, conn_timeout_handler);
    if (hid_host_connect(g_cand_addr, HID_PROTOCOL_MODE_REPORT, &g_hid_cid) != ERROR_CODE_SUCCESS) {
        g_hid_cid = 0u;
        go_idle();
    }
}

static void on_adv_report(const uint8_t *packet)
{
    uint8_t evt = gap_event_advertising_report_get_advertising_event_type(packet);
    if (evt != 0u && evt != 1u) return;     /* connectable only */
    char name[GP_NAME_LEN];
    bool ms;
    if (!adv_is_gamepad(gap_event_advertising_report_get_data(packet),
                        gap_event_advertising_report_get_data_length(packet),
                        name, &ms)) return;

    stop_pair_scan();
    g_cand_le = true;
    gap_event_advertising_report_get_address(packet, g_cand_addr);
    g_cand_addr_type = (bd_addr_type_t)gap_event_advertising_report_get_address_type(packet);
    g_cand_kind = (ms || contains(name, "Xbox")) ? GP_KIND_XBOX : GP_KIND_GENERIC;
    memcpy(g_cand_name, name, GP_NAME_LEN);
    g_link = GP_LINK_CONNECTING;
    set_timer(&g_conn_timer, GP_CONNECT_TIMEOUT_MS, conn_timeout_handler);
    if (gap_connect(g_cand_addr, g_cand_addr_type) != ERROR_CODE_SUCCESS) go_idle();
}

static void gatt_handler(uint8_t type, uint16_t channel, uint8_t *packet, uint16_t size);

/* Encrypted: discover the HID service.  Once per connection, though pairing
 * and re-encryption may both report success. */
static void hids_connect(void)
{
    if (g_hids_cid != 0u) return;
    if (hids_host_connect(g_handle, gatt_handler, HID_PROTOCOL_MODE_REPORT, &g_hids_cid) != ERROR_CODE_SUCCESS) {
        g_hids_cid = 0u;
        gap_disconnect(g_handle);
    }
}

static void hci_handler(uint8_t type, uint16_t channel, uint8_t *packet, uint16_t size)
{
    (void)channel; (void)size;
    if (type != HCI_EVENT_PACKET) return;

    switch (hci_event_packet_get_type(packet)) {
    case BTSTACK_EVENT_STATE:
        if (btstack_event_state_get_state(packet) == HCI_STATE_WORKING &&
            g_link == GP_LINK_OFF) {
            bond_load();
            if (g_paired) {
                g_cand_le        = g_bond.le != 0u;
                g_cand_addr_type = (bd_addr_type_t)g_bond.addr_type;
                g_cand_kind      = (gamepad_kind_t)g_bond.kind;
                memcpy(g_cand_addr, g_bond.addr, sizeof(bd_addr_t));
                memcpy(g_cand_name, g_bond.name, GP_NAME_LEN);
            }
            go_idle();
        }
        break;

    case GAP_EVENT_INQUIRY_RESULT:
        if (g_link == GP_LINK_PAIRING) on_inquiry_result(packet);
        break;

    case GAP_EVENT_INQUIRY_COMPLETE:
        if (g_link == GP_LINK_PAIRING) gap_inquiry_start(GP_INQUIRY_LEN);
        break;

    case GAP_EVENT_ADVERTISING_REPORT:
        if (g_link == GP_LINK_PAIRING) on_adv_report(packet);
        break;

    case HCI_EVENT_META_GAP:
        if (hci_event_gap_meta_get_subevent_code(packet) == GAP_SUBEVENT_LE_CONNECTION_COMPLETE) {
            bd_addr_t a;
            gap_subevent_le_connection_complete_get_peer_address(packet, a);
            bool ours = g_cand_le && bd_addr_cmp(a, g_cand_addr) == 0 &&
                        (g_link == GP_LINK_CONNECTING || g_link == GP_LINK_WAITING);
            if (!ours) break;
            if (gap_subevent_le_connection_complete_get_status(packet) != ERROR_CODE_SUCCESS) {
                go_idle();
                break;
            }
            g_handle = gap_subevent_le_connection_complete_get_connection_handle(packet);
            if (g_link == GP_LINK_WAITING) {
                gap_auto_connection_stop_all();
                g_link = GP_LINK_CONNECTING;
                set_timer(&g_conn_timer, GP_CONNECT_TIMEOUT_MS, conn_timeout_handler);
            }
            sm_request_pairing(g_handle);   /* re-encrypts when bonded */
        }
        break;

    case HCI_EVENT_DISCONNECTION_COMPLETE:
        if (g_handle != HCI_CON_HANDLE_INVALID &&
            hci_event_disconnection_complete_get_connection_handle(packet) == g_handle) {
            go_idle();
        }
        break;

    case HCI_EVENT_PIN_CODE_REQUEST: {
        /* Legacy pairing, from controllers older than Bluetooth 2.1. */
        bd_addr_t a;
        hci_event_pin_code_request_get_bd_addr(packet, a);
        gap_pin_code_response(a, "0000");
        break;
    }

    case HCI_EVENT_USER_CONFIRMATION_REQUEST: {
        /* Secure Simple Pairing, "just works": accept our candidate only. */
        bd_addr_t a;
        hci_event_user_confirmation_request_get_bd_addr(packet, a);
        if (bd_addr_cmp(a, g_cand_addr) == 0) gap_ssp_confirmation_response(a);
        else gap_ssp_confirmation_negative(a);
        break;
    }

    case HCI_EVENT_HID_META:
        switch (hci_event_hid_meta_get_subevent_code(packet)) {
        case HID_SUBEVENT_INCOMING_CONNECTION: {
            bd_addr_t a;
            hid_subevent_incoming_connection_get_address(packet, a);
            uint16_t cid = hid_subevent_incoming_connection_get_hid_cid(packet);
            bool ok = g_paired && !g_bond.le && bd_addr_cmp(a, g_bond.addr) == 0 &&
                      g_link == GP_LINK_WAITING &&
                      hid_subevent_incoming_connection_get_status(packet) == ERROR_CODE_SUCCESS;
            if (ok) {
                g_hid_cid = cid;
                g_link    = GP_LINK_CONNECTING;
                set_timer(&g_conn_timer, GP_CONNECT_TIMEOUT_MS, conn_timeout_handler);
                hid_host_accept_connection(cid, HID_PROTOCOL_MODE_REPORT);
            } else {
                hid_host_decline_connection(cid);
            }
            break;
        }
        case HID_SUBEVENT_CONNECTION_OPENED:
            if (hid_subevent_connection_opened_get_status(packet) != ERROR_CODE_SUCCESS) {
                g_hid_cid = 0u;
                go_idle();
                break;
            }
            g_hid_cid = hid_subevent_connection_opened_get_hid_cid(packet);
            g_desc_ok = false;
            g_sw_full = false;
            g_sw_tries = 0u;
            gap_connectable_control(0);
            link_up();
            break;
        case HID_SUBEVENT_DESCRIPTOR_AVAILABLE:
            if (hid_subevent_descriptor_available_get_status(packet) != ERROR_CODE_SUCCESS) break;
            g_desc_ok = true;
            /* Report 0x30 in the descriptor = the Pro Controller protocol,
             * which Nintendo's and most third-party Switch controllers use. */
            if (btstack_hid_report_id_valid(0x30u,
                    hid_descriptor_storage_get_descriptor_data(g_hid_cid),
                    hid_descriptor_storage_get_descriptor_len(g_hid_cid)) == HID_REPORT_ID_VALID) {
                if (g_cand_kind != GP_KIND_SWITCH) {
                    g_cand_kind = GP_KIND_SWITCH;
                    if (g_paired && g_bond.kind != (uint8_t)GP_KIND_SWITCH) bond_save();
                }
                set_timer(&g_sw_timer, 0u, switch_timer_handler);
            }
            break;
        case HID_SUBEVENT_REPORT:
            if (g_link != GP_LINK_CONNECTED) break;
            {
                const uint8_t *r = hid_subevent_report_get_report(packet);
                uint16_t       n = hid_subevent_report_get_report_len(packet);
                if (n >= 2u && r[0] == 0xA1u) decode_classic(r + 1, (uint16_t)(n - 1u));
            }
            break;
        case HID_SUBEVENT_CONNECTION_CLOSED:
            if (hid_subevent_connection_closed_get_hid_cid(packet) == g_hid_cid) {
                g_hid_cid = 0u;
                go_idle();
            }
            break;
        default:
            break;
        }
        break;

    default:
        break;
    }
}

static void sm_handler(uint8_t type, uint16_t channel, uint8_t *packet, uint16_t size)
{
    (void)channel; (void)size;
    if (type != HCI_EVENT_PACKET) return;
    switch (hci_event_packet_get_type(packet)) {
    case SM_EVENT_JUST_WORKS_REQUEST:
        sm_just_works_confirm(sm_event_just_works_request_get_handle(packet));
        break;
    case SM_EVENT_NUMERIC_COMPARISON_REQUEST:
        sm_numeric_comparison_confirm(sm_event_numeric_comparison_request_get_handle(packet));
        break;
    case SM_EVENT_PAIRING_COMPLETE:
        if (sm_event_pairing_complete_get_handle(packet) != g_handle) break;
        if (sm_event_pairing_complete_get_status(packet) == ERROR_CODE_SUCCESS) hids_connect();
        else gap_disconnect(g_handle);
        break;
    case SM_EVENT_REENCRYPTION_COMPLETE:
        if (sm_event_reencryption_complete_get_handle(packet) != g_handle) break;
        if (sm_event_reencryption_complete_get_status(packet) == ERROR_CODE_SUCCESS) hids_connect();
        else gap_disconnect(g_handle);   /* the controller lost the bond: pair again */
        break;
    default:
        break;
    }
}

static void gatt_handler(uint8_t type, uint16_t channel, uint8_t *packet, uint16_t size)
{
    (void)type; (void)channel; (void)size;
    if (hci_event_packet_get_type(packet) != HCI_EVENT_GATTSERVICE_META) return;
    switch (hci_event_gattservice_meta_get_subevent_code(packet)) {
    case GATTSERVICE_SUBEVENT_HID_SERVICE_CONNECTED:
        if (gattservice_subevent_hid_service_connected_get_status(packet) != ERROR_CODE_SUCCESS) {
            gap_disconnect(g_handle);
            break;
        }
        g_le_report_id_prefix = btstack_hid_report_id_declared(
            hids_host_descriptor_storage_get_descriptor_data(g_hids_cid, 0),
            hids_host_descriptor_storage_get_descriptor_len(g_hids_cid, 0));
        link_up();
        break;
    case GATTSERVICE_SUBEVENT_HID_REPORT:
        if (g_link != GP_LINK_CONNECTED) break;
        decode_le(gattservice_subevent_hid_report_get_service_index(packet),
                  gattservice_subevent_hid_report_get_report(packet),
                  gattservice_subevent_hid_report_get_report_len(packet));
        break;
    default:
        break;
    }
}

/* ---- thread commands ----------------------------------------------------- */
static void cmd_timer_handler(btstack_timer_source_t *t)
{
    (void)t;
    uint8_t cmd = g_cmd;
    g_cmd = 0u;

    if (cmd & (CMD_FORGET | CMD_PAIR)) {
        gap_auto_connection_stop_all();
        gap_connectable_control(0);
        bond_delete();
        g_cand_le = false;
        memset(g_cand_addr, 0, sizeof(g_cand_addr));
        g_cand_name[0] = '\0';
        g_cand_kind = GP_KIND_UNKNOWN;
    }
    if (cmd & CMD_CANCEL) {
        g_pairing = false;
        btstack_run_loop_remove_timer(&g_pair_timer);
        if (g_link == GP_LINK_PAIRING) stop_pair_scan();
    }
    if (cmd & CMD_PAIR) {
        g_pairing     = true;
        g_pair_end_ms = now_ms() + g_cmd_pair_ms;
        set_timer(&g_pair_timer, g_cmd_pair_ms, pair_timeout_handler);
    }

    /* Forget and pair drop any connection; cancel drops a pairing attempt
     * that has not finished, but not a remembered controller. */
    bool drop = (cmd & (CMD_FORGET | CMD_PAIR)) != 0u ||
                ((cmd & CMD_CANCEL) != 0u && g_link == GP_LINK_CONNECTING && !g_paired);
    if (g_hid_cid != 0u || g_handle != HCI_CON_HANDLE_INVALID) {
        if (drop) {
            disconnect_current();                     /* the close event calls go_idle() */
            set_timer(&g_conn_timer, GP_CLOSE_WAIT_MS, force_idle_handler);
        }
        return;
    }
    if (g_link == GP_LINK_CONNECTING) {
        if (!drop) return;
        if (g_cand_le) gap_connect_cancel();
    }
    go_idle();
}

/* Caller holds the async context lock. */
static void post_cmd(uint8_t cmd)
{
    g_cmd |= cmd;
    set_timer(&g_cmd_timer, 0u, cmd_timer_handler);
}

/* ---- public API ---------------------------------------------------------- */
int gamepad_pair(uint32_t timeout_ms)
{
    if (timeout_ms == 0u) timeout_ms = 30000u;
    wifi_lwip_begin();
    int rc = 0;
    if (g_link == GP_LINK_OFF) {
        rc = GP_ERR_NOTREADY;
    } else if (bt_get_state() == BT_STATE_SCANNING || bt_scan_running()) {
        rc = GP_ERR_BUSY;
    } else {
        g_cmd &= (uint8_t)~CMD_CANCEL;
        g_cmd_pair_ms = timeout_ms;
        post_cmd(CMD_PAIR);
    }
    wifi_lwip_end();
    return rc;
}

void gamepad_pair_cancel(void)
{
    wifi_lwip_begin();
    g_cmd &= (uint8_t)~CMD_PAIR;
    post_cmd(CMD_CANCEL);
    wifi_lwip_end();
}

void gamepad_forget(void)
{
    wifi_lwip_begin();
    g_cmd &= (uint8_t)~CMD_PAIR;
    post_cmd(CMD_FORGET | CMD_CANCEL);
    wifi_lwip_end();
}

bool gamepad_get(gamepad_state_t *s)
{
    wifi_lwip_begin();
    *s = g_state;
    uint64_t last = g_last_us;
    wifi_lwip_end();
    if (s->connected) {
        s->age_ms = (uint32_t)((time_us_64() - last) / 1000u);
    } else {
        memset(s, 0, sizeof(*s));
    }
    return s->connected;
}

void gamepad_info(gamepad_info_t *info)
{
    memset(info, 0, sizeof(*info));
    wifi_lwip_begin();
    info->link     = g_link;
    info->paired   = g_paired;
    info->reports  = g_reports;
    info->connects = g_connects;
    bool have = g_paired || g_link == GP_LINK_CONNECTING || g_link == GP_LINK_CONNECTED;
    if (have) {
        info->le   = g_cand_le;
        info->kind = g_cand_kind;
        memcpy(info->addr, g_cand_addr, 6);
        memcpy(info->name, g_cand_name, GP_NAME_LEN);
        info->name[GP_NAME_LEN - 1] = '\0';
    }
    if (g_pairing) {
        int32_t left = (int32_t)(g_pair_end_ms - now_ms());
        info->pair_ms_left = left > 0 ? (uint32_t)left : 0u;
    }
    wifi_lwip_end();
}

bool gamepad_busy(void)
{
    return g_pairing || (g_cmd & CMD_PAIR) != 0u;
}

const char *gamepad_link_str(gamepad_link_t link)
{
    switch (link) {
    case GP_LINK_OFF:        return "off";
    case GP_LINK_UNPAIRED:   return "not paired";
    case GP_LINK_WAITING:    return "waiting";
    case GP_LINK_PAIRING:    return "pairing";
    case GP_LINK_CONNECTING: return "connecting";
    case GP_LINK_CONNECTED:  return "connected";
    }
    return "?";
}

const char *gamepad_kind_str(gamepad_kind_t kind)
{
    switch (kind) {
    case GP_KIND_UNKNOWN: return "unknown";
    case GP_KIND_GENERIC: return "generic HID";
    case GP_KIND_XBOX:    return "Xbox";
    case GP_KIND_SWITCH:  return "Switch Pro";
    }
    return "?";
}

/* ---- shell command ------------------------------------------------------- */
static void print_info(void)
{
    gamepad_info_t i;
    gamepad_info(&i);
    shell_print("Gamepad   : %s", gamepad_link_str(i.link));
    if (i.link == GP_LINK_PAIRING || i.link == GP_LINK_CONNECTING) {
        if (i.pair_ms_left > 0u)
            shell_print(" (%u s left)", (unsigned)((i.pair_ms_left + 999u) / 1000u));
    }
    shell_print("\r\n");
    if (i.paired || i.link == GP_LINK_CONNECTING || i.link == GP_LINK_CONNECTED) {
        shell_print("Device    : %02X:%02X:%02X:%02X:%02X:%02X  %s  %s  %s\r\n",
                    i.addr[0], i.addr[1], i.addr[2], i.addr[3], i.addr[4], i.addr[5],
                    i.le ? "LE" : "Classic", gamepad_kind_str(i.kind),
                    i.name[0] ? i.name : "(no name)");
    }
    shell_print("Reports   : %u   connections: %u\r\n",
                (unsigned)i.reports, (unsigned)i.connects);
}

static void print_state(const gamepad_state_t *s)
{
    static const char *const names[] = {
        "A", "B", "X", "Y", "LB", "RB", "LT", "RT", "Back", "Start", "Home",
        "LS", "RS", "Up", "Down", "Left", "Right", "Share",
    };
    shell_print("L %+5.2f %+5.2f  R %+5.2f %+5.2f  T %4.2f %4.2f  age %3u ms ",
                (double)s->lx, (double)s->ly, (double)s->rx, (double)s->ry,
                (double)s->lt, (double)s->rt, (unsigned)s->age_ms);
    for (unsigned b = 0; b < sizeof(names) / sizeof(names[0]); b++) {
        if (s->buttons & (1u << b)) shell_print(" %s", names[b]);
    }
    shell_print("\r\n");
}

static int cmd_gamepad(int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "status") == 0) {
        print_info();
        return 0;
    }
    if (strcmp(argv[1], "pair") == 0) {
        uint32_t s = argc > 2 ? (uint32_t)atoi(argv[2]) : 30u;
        if (s == 0u || s > 300u) s = 30u;
        int rc = gamepad_pair(s * 1000u);
        if (rc == GP_ERR_NOTREADY) { shell_print("Bluetooth not ready\r\n"); return -1; }
        if (rc == GP_ERR_BUSY)     { shell_print("A Bluetooth scan is running\r\n"); return -1; }
        shell_print("Pairing for %u s: put the controller in pairing mode\r\n", (unsigned)s);
        shell_print("(Xbox: hold the pair button on top; Switch Pro: hold the sync button)\r\n");
        /* Returns at once, so `gamepad cancel` can be typed meanwhile. */
        shell_print("`gamepad` shows how it is going; `gamepad cancel` stops looking\r\n");
        return 0;
    }
    if (strcmp(argv[1], "cancel") == 0) {
        gamepad_pair_cancel();
        shell_print("Stopped looking\r\n");
        return 0;
    }
    if (strcmp(argv[1], "forget") == 0) {
        gamepad_forget();
        shell_print("Controller forgotten\r\n");
        return 0;
    }
    if (strcmp(argv[1], "watch") == 0) {
        uint32_t s = argc > 2 ? (uint32_t)atoi(argv[2]) : 10u;
        if (s == 0u || s > 600u) s = 10u;
        for (uint32_t t = 0; t < s * 5u; t++) {
            gamepad_state_t st;
            if (gamepad_get(&st)) print_state(&st);
            else shell_print("not connected\r\n");
            sys_sleep(200);
        }
        return 0;
    }
    shell_print("Usage: gamepad [status|pair [s]|cancel|forget|watch [s]]\r\n");
    return -1;
}

static const shell_cmd_t gamepad_cmd = {
    "gamepad",
    "gamepad [status|pair [s]|cancel|forget|watch [s]]",
    cmd_gamepad
};

/* ---- init ---------------------------------------------------------------- */
void gamepad_init(void)
{
    l2cap_init();

    sm_init();
    sm_set_io_capabilities(IO_CAPABILITY_NO_INPUT_NO_OUTPUT);
    sm_set_authentication_requirements(SM_AUTHREQ_SECURE_CONNECTION | SM_AUTHREQ_BONDING);
    g_sm_cb.callback = sm_handler;
    sm_add_event_handler(&g_sm_cb);

    att_server_init(gp_att_db, NULL, NULL);
    gatt_client_init();
    hids_host_init(g_desc_le, sizeof(g_desc_le));

    hid_host_init(g_desc_classic, sizeof(g_desc_classic));
    hid_host_register_packet_handler(hci_handler);

    gap_set_local_name("picoOS 00:00:00:00:00:00");
    gap_ssp_set_io_capability(SSP_IO_CAPABILITY_NO_INPUT_NO_OUTPUT);
    gap_set_bondable_mode(1);
    gap_set_default_link_policy_settings(LM_LINK_POLICY_ENABLE_SNIFF_MODE |
                                         LM_LINK_POLICY_ENABLE_ROLE_SWITCH);
    hci_set_master_slave_policy(HCI_ROLE_MASTER);
    gap_set_link_supervision_timeout(GP_LINK_SUPERVISION);
    gap_set_connection_parameters(0x0060, 0x0030, GP_LE_INTERVAL_MIN, GP_LE_INTERVAL_MAX,
                                  0, GP_LE_SUPERVISION, 0, 0);

    g_hci_cb.callback = hci_handler;
    hci_add_event_handler(&g_hci_cb);

    shell_register_cmd(&gamepad_cmd);
}

#endif /* PICOOS_GAMEPAD_ENABLE */
