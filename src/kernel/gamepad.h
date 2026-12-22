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
 * gamepad.h — one Bluetooth game controller (pico_w / pico2_w).
 *
 * Built when CMake PICOOS_GAMEPAD is ON (PICOOS_GAMEPAD_ENABLE).  The board
 * pairs with one controller and remembers it in BTstack's flash bank:
 *
 *   - Bluetooth Classic HID: Switch Pro Controller and most wireless
 *     third-party Switch controllers.
 *   - Bluetooth LE HID over GATT: Xbox Wireless Controllers with current
 *     firmware (Series X|S, One S/X model 1708).
 *
 * After pairing, the controller reconnects by itself when it is switched on.
 * Whatever the controller, gamepad_get() returns the same layout, named by
 * position as on an Xbox controller: A is the bottom face button, B the right
 * one, X the left and Y the top.  On a Nintendo layout the bottom button is
 * labelled B, the right one A.
 *
 * All BTstack work runs in the CYW43 async context; the functions below take
 * its lock and may be called from any thread.
 */
#ifndef KERNEL_GAMEPAD_H
#define KERNEL_GAMEPAD_H

#ifdef PICOOS_GAMEPAD_ENABLE

#include <stdbool.h>
#include <stdint.h>

/* Buttons, by position (see above). */
#define GP_BTN_A          (1u << 0)   /* bottom face button  */
#define GP_BTN_B          (1u << 1)   /* right face button   */
#define GP_BTN_X          (1u << 2)   /* left face button    */
#define GP_BTN_Y          (1u << 3)   /* top face button     */
#define GP_BTN_LB         (1u << 4)   /* left shoulder       */
#define GP_BTN_RB         (1u << 5)   /* right shoulder      */
#define GP_BTN_LT         (1u << 6)   /* left trigger, pressed past half  */
#define GP_BTN_RT         (1u << 7)   /* right trigger, pressed past half */
#define GP_BTN_BACK       (1u << 8)   /* View / Minus        */
#define GP_BTN_START      (1u << 9)   /* Menu / Plus         */
#define GP_BTN_HOME       (1u << 10)  /* Xbox / Home         */
#define GP_BTN_LSTICK     (1u << 11)  /* left stick pressed  */
#define GP_BTN_RSTICK     (1u << 12)  /* right stick pressed */
#define GP_BTN_UP         (1u << 13)  /* d-pad               */
#define GP_BTN_DOWN       (1u << 14)
#define GP_BTN_LEFT       (1u << 15)
#define GP_BTN_RIGHT      (1u << 16)
#define GP_BTN_SHARE      (1u << 17)  /* Share / Capture     */

/* The controller's state.  Sticks run from -1 to 1: x is +1 pushed right,
 * y is +1 pushed up (away from you).  Triggers run from 0 (released) to 1. */
typedef struct {
    bool     connected;     /* false: everything below is zero            */
    bool     streaming;     /* the controller sends reports all the time,
                             * not only on a change, so age_ms > ~100 says
                             * the link is failing (see age_ms)          */
    uint32_t seq;           /* reports decoded since boot                 */
    uint32_t age_ms;        /* since the last report                      */
    float    lx, ly;        /* left stick                                 */
    float    rx, ry;        /* right stick                                */
    float    lt, rt;        /* triggers                                   */
    uint32_t buttons;       /* GP_BTN_* bits                              */
} gamepad_state_t;

typedef enum {
    GP_LINK_OFF        = 0, /* Bluetooth not up yet                       */
    GP_LINK_UNPAIRED   = 1, /* no controller remembered                   */
    GP_LINK_WAITING    = 2, /* paired; waiting for it to be switched on   */
    GP_LINK_PAIRING    = 3, /* looking for a controller in pairing mode   */
    GP_LINK_CONNECTING = 4, /* found one; connecting / encrypting         */
    GP_LINK_CONNECTED  = 5, /* reports arriving                           */
} gamepad_link_t;

typedef enum {
    GP_KIND_UNKNOWN = 0,
    GP_KIND_GENERIC = 1,    /* decoded from its HID report descriptor     */
    GP_KIND_XBOX    = 2,    /* Microsoft, over LE                         */
    GP_KIND_SWITCH  = 3,    /* Nintendo Pro Controller protocol           */
} gamepad_kind_t;

#define GP_NAME_LEN 32

typedef struct {
    gamepad_link_t link;
    bool           paired;
    bool           le;              /* LE (HID over GATT), else Classic   */
    uint8_t        addr[6];         /* MSB first, as printed               */
    gamepad_kind_t kind;
    char           name[GP_NAME_LEN];
    uint32_t       reports;         /* reports decoded since boot          */
    uint32_t       connects;        /* successful connections since boot   */
    uint32_t       pair_ms_left;    /* GP_LINK_PAIRING: time left          */
} gamepad_info_t;

/* Error codes. */
#define GP_ERR_NOTREADY  (-1)   /* Bluetooth not up yet                    */
#define GP_ERR_BUSY      (-2)   /* a Bluetooth scan is running             */

/* Called by bt_init() before the radio is powered on. */
void        gamepad_init(void);

/* Forget the remembered controller and look for a new one for timeout_ms.
 * Returns at once (0 or GP_ERR_*); watch gamepad_info().link.  The first
 * gamepad in pairing mode that is found is taken. */
int         gamepad_pair(uint32_t timeout_ms);
void        gamepad_pair_cancel(void);

/* Disconnect and forget the remembered controller. */
void        gamepad_forget(void);

/* Copy the current state.  Returns s->connected. */
bool        gamepad_get(gamepad_state_t *s);
void        gamepad_info(gamepad_info_t *info);

/* True while pairing or connecting: bt_scan() and bt_scan_start() refuse. */
bool        gamepad_busy(void);

const char *gamepad_link_str(gamepad_link_t link);
const char *gamepad_kind_str(gamepad_kind_t kind);

#endif /* PICOOS_GAMEPAD_ENABLE */
#endif /* KERNEL_GAMEPAD_H */
