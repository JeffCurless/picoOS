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

#ifndef KERNEL_DEV_H
#define KERNEL_DEV_H

#include <stdbool.h>
#include <stdint.h>

/* -------------------------------------------------------------------------
 * Device IDs
 * ------------------------------------------------------------------------- */
typedef enum {
    DEV_CONSOLE = 0,
    DEV_TIMER,
    DEV_FLASH,
    DEV_GPIO,
#ifdef PICOOS_DISPLAY_ENABLE
    DEV_DISPLAY,    /* Pimoroni Pico Display Pack (ST7789, SPI0) */
#endif
#ifdef PICOOS_LED_ENABLE
    DEV_LED,        /* Pimoroni Pico Display Pack tri-color RGB LED */
#endif
#ifdef PICOOS_WIFI_ENABLE
    DEV_NETWORK,    /* WiFi, on the CYW43 chip */
#endif
#ifdef PICOOS_BT_ENABLE
    DEV_BLUETOOTH,  /* Bluetooth, on the same chip */
#endif
    DEV_PROJECT,    /* the first of DEV_MAX_PROJECT IDs that dev_register() gives out */
    DEV_COUNT = DEV_PROJECT + 4     /* sentinel — always last */
} dev_id_t;

#define DEV_MAX_PROJECT  ((int)DEV_COUNT - (int)DEV_PROJECT)

/* -------------------------------------------------------------------------
 * ioctl command codes
 * ------------------------------------------------------------------------- */
#define IOCTL_TIMER_GET_TICK    0x0100u   /* arg: uint32_t * — ms since the scheduler started */
#define IOCTL_TIMER_GET_US      0x0101u   /* arg: uint64_t * — us since reset    */

/* arg: uint32_t *, pointing at a word that holds the pin number plus, for the
 * SET commands, the new setting << 16.  A pin that belongs to the display, the
 * LED or the radio, or that a peripheral uses, can be read but not changed. */
#define IOCTL_GPIO_SET_DIR      0x0200u   /* pin | (dir << 16), 1 = output       */
#define IOCTL_GPIO_SET_VAL      0x0201u   /* pin | (val << 16)                   */
#define IOCTL_GPIO_GET_VAL      0x0202u   /* pin; the word becomes 0 or 1        */
#define IOCTL_FLASH_GET_UID     0x0500u   /* arg: uint8_t[FLASH_UID_SIZE] — fills ID */

/* Size of the unique ID burned into every Pico's QSPI flash chip. */
#define FLASH_UID_SIZE          8u

#ifdef PICOOS_DISPLAY_ENABLE
/* Display IOCTL commands (0x0300–0x030F) --------------------------------- */
#define IOCTL_DISP_CLEAR        0x0300u  /* arg: NULL — fill FB with bg color   */
#define IOCTL_DISP_FLUSH        0x0301u  /* arg: NULL — send changed rows to panel */
#define IOCTL_DISP_SET_BG       0x0302u  /* arg: uint8_t *  — new background    */
#define IOCTL_DISP_DRAW_PIXEL   0x0303u  /* arg: disp_pixel_arg_t *             */
#define IOCTL_DISP_DRAW_LINE    0x0304u  /* arg: disp_line_arg_t *              */
#define IOCTL_DISP_DRAW_RECT    0x0305u  /* arg: disp_rect_arg_t *              */
#define IOCTL_DISP_DRAW_TEXT    0x0306u  /* arg: disp_text_arg_t *              */
#define IOCTL_DISP_SET_BL       0x0307u  /* arg: uint8_t * — backlight 0–255   */
#define IOCTL_DISP_GET_BTNS     0x0308u  /* arg: uint8_t * — button bitmask    */
#define IOCTL_DISP_GET_DIMS     0x0309u  /* arg: disp_dims_arg_t *             */

/* Button bitmask bits */
#define DISP_BTN_A  (1u << 0)   /* GPIO 12, active-low */
#define DISP_BTN_B  (1u << 1)   /* GPIO 13 */
#define DISP_BTN_X  (1u << 2)   /* GPIO 14 */
#define DISP_BTN_Y  (1u << 3)   /* GPIO 15 */

/* ioctl argument structs --------------------------------------------------
 * Pixels outside the panel are skipped.  scale is 1-4 (0 counts as 1) times
 * the 8x8 font.  filled is 0 for an outline. */
typedef struct { uint16_t x, y; uint8_t color, _pad;                       } disp_pixel_arg_t;
typedef struct { uint16_t x0,y0,x1,y1; uint8_t color, _pad;               } disp_line_arg_t;
typedef struct { uint16_t x,y,w,h; uint8_t color,filled,_pad1,_pad2;      } disp_rect_arg_t;
typedef struct { uint16_t x,y; uint8_t color,bg,scale,_pad; const char *str; } disp_text_arg_t;
typedef struct { uint16_t width, height;                                    } disp_dims_arg_t;
#endif /* PICOOS_DISPLAY_ENABLE */

#ifdef PICOOS_LED_ENABLE
/* LED IOCTL commands (0x0400–0x040F) ------------------------------------- */
#define IOCTL_LED_SET_RGB   0x0400u  /* arg: uint32_t * packed as 0x00RRGGBB */
#define IOCTL_LED_OFF       0x0401u  /* arg: ignored — turns LED off          */
#endif /* PICOOS_LED_ENABLE */

#ifdef PICOOS_WIFI_ENABLE
/* Network IOCTL commands (0x0600-0x060F) ----------------------------------
 * Each is one function of wifi.h, and returns its error codes. */
#define IOCTL_NET_GET_STATE   0x0600u  /* arg: uint32_t * — a wifi_state_t          */
#define IOCTL_NET_GET_MAC     0x0601u  /* arg: uint8_t[6]                           */
#define IOCTL_NET_GET_IP      0x0602u  /* arg: char[WIFI_IP_STR_LEN]                */
#define IOCTL_NET_CONNECT     0x0603u  /* arg: wifi_connect_arg_t * — up to 30 s    */
#define IOCTL_NET_DISCONNECT  0x0604u  /* arg: ignored                              */
#define IOCTL_NET_SCAN        0x0605u  /* arg: ignored — start one, returns at once */
#define IOCTL_NET_SCAN_DONE   0x0606u  /* arg: uint32_t * — 1 when it has finished  */
#define IOCTL_NET_GET_RESULTS 0x0607u  /* arg: wifi_results_arg_t *                 */
#endif /* PICOOS_WIFI_ENABLE */

#ifdef PICOOS_BT_ENABLE
/* Bluetooth IOCTL commands (0x0700-0x070F) --------------------------------
 * Each is one function of bluetooth.h, and returns its error codes. */
#define IOCTL_BT_GET_STATE    0x0700u  /* arg: uint32_t * — a bt_state_t            */
#define IOCTL_BT_POWER        0x0701u  /* arg: uint32_t * — 1 = on, 0 = off         */
#define IOCTL_BT_SCAN         0x0702u  /* arg: ignored — start one, returns at once */
#define IOCTL_BT_SCAN_STOP    0x0703u  /* arg: ignored                              */
#define IOCTL_BT_SCAN_DONE    0x0704u  /* arg: uint32_t * — 1 when it has finished  */
#define IOCTL_BT_GET_RESULTS  0x0705u  /* arg: bt_results_arg_t *                   */
#endif /* PICOOS_BT_ENABLE */

/* Projects number the ioctls of their own devices from here up. */
#define IOCTL_PROJECT_BASE    0x8000u

/* -------------------------------------------------------------------------
 * Device descriptor
 * ------------------------------------------------------------------------- */
typedef struct {
    dev_id_t    id;
    const char *name;
    int       (*open)(void);
    int       (*read)(uint8_t *buf, uint32_t len);
    int       (*write)(const uint8_t *buf, uint32_t len);
    int       (*ioctl)(uint32_t cmd, void *arg);
    void      (*close)(void);
} device_t;

/* -------------------------------------------------------------------------
 * Device manager API
 * ------------------------------------------------------------------------- */

/* Set up the console lock, the display and the LED.  Called once by main(). */
void      dev_init(void);

/* dev_register — add a device of a project's own.
 *   Copies *dev, whose id is ignored and whose name must stay valid.  An
 *   operation left NULL makes the matching dev_*() call return -1; a device
 *   without open cannot be opened.
 *   Returns its ID, for the calls below and for vfs_mount_dev(), or -1 if dev or
 *   its name is NULL or all DEV_MAX_PROJECT are taken.  May sleep; call it from
 *   picoos_project_init(). */
int       dev_register(const device_t *dev);

/* The descriptor of a device, or NULL for a bad id. */
device_t *dev_get(dev_id_t id);

/* Call the driver of device id.  All but dev_close() return -1 for a bad id
 * and for what the device cannot do.  The network and bluetooth ioctls also
 * return the other error codes of wifi.h and bluetooth.h, all negative.
 * Otherwise dev_open() and dev_ioctl() return 0, and dev_read() and dev_write() the number of bytes.
 *
 *              read                         write
 *   console    what was typed, never waits  text
 *   timer      the time in us (8 bytes)     -
 *   flash      -                            -
 *   gpio       -                            -
 *   display    -                            RGB332 pixels, from where the last
 *                                           write ended; dev_open() goes back
 *                                           to the top left
 *   led        -                            3 bytes: R, G, B
 *   network    -                            -
 *   bluetooth  -                            -
 *
 * Only the LED has to be opened before its ioctls.  The console,
 * network and bluetooth lock themselves: threads that share another device must take turns themselves. */
int       dev_open(dev_id_t id);
int       dev_read(dev_id_t id, uint8_t *buf, uint32_t len);
int       dev_write(dev_id_t id, const uint8_t *buf, uint32_t len);
int       dev_ioctl(dev_id_t id, uint32_t cmd, void *arg);
void      dev_close(dev_id_t id);

/* dev_console_lock / dev_console_unlock — take turns on the console.
 *
 * Every thread that calls the SDK's stdio (printf, putchar_raw, stdio_flush,
 * ...) must hold this lock; shell_print(), /dev/console and dev_console_poll()
 * do it for you.  The SDK's own locks belong to a core, not a thread, so on
 * their own they lose output when a thread is preempted while printing (#44).
 *
 * dev_console_lock() sleeps until it is the caller's turn, for at most
 * CONSOLE_WAIT_MS.  It returns false without the lock if that runs out, or at
 * once where it cannot sleep: before the scheduler starts, in an interrupt, or
 * with interrupts off.  Print anyway then, and pass the result to
 * dev_console_unlock().  Not recursive. */
#define CONSOLE_WAIT_MS  1000u
bool      dev_console_lock(void);
void      dev_console_unlock(bool locked);

/* dev_console_busy — does a thread hold the console lock?  For panic_halt(): that
 * thread may have been stopped in the middle of the USB code. */
bool      dev_console_busy(void);

/* dev_console_poll — service the USB stack (TinyUSB) from a thread, on
 * either core.  Use this, never tud_task() directly: it runs tud_task()
 * under the SDK's stdio_usb mutex, the lock the SDK's own USB IRQ and
 * printf take, so TinyUSB is never entered from both cores at once.  It never
 * blocks (the idle thread calls it): if a thread is using the console, it does
 * nothing, and the next call tries again. */
void      dev_console_poll(void);

#endif /* KERNEL_DEV_H */
