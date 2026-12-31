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

#include "dev.h"
#include "sched.h"   /* tick_count, sched_sleep */
#include "sync.h"    /* kmutex_t */
#include "task.h"    /* CURRENT_TCB */
#include "arch.h"
#ifdef PICOOS_DISPLAY_ENABLE
#include "../drivers/display.h"
#endif
#ifdef PICOOS_LED_ENABLE
#include "../drivers/led.h"
#endif

#ifdef PICOOS_WIFI_ENABLE
#include "wifi.h"
#endif
#ifdef PICOOS_BT_ENABLE
#include "bluetooth.h"
#endif

#include <stdio.h>
#include <stdint.h>
#include <string.h>

/* =========================================================================
 * Console device
 *
 * Backed by the Pico SDK's stdio layer, which routes to USB CDC when
 * pico_enable_stdio_usb() is set in CMakeLists.txt.
 * ========================================================================= */

/* The console lock (see dev.h).
 *
 * A thread that finds the lock taken polls it once per tick instead of
 * blocking in kmutex_lock().  That gives the wait a limit.  Without one, a low
 * thread that busy ones starve while it prints would hold up every other thread
 * that prints, for as long as they run.  (USB itself still stops until then,
 * because the starved thread has the SDK's USB lock too: #45.)
 *
 * s_wait_tick is when a waiter last polled.  While that is recent, a thread
 * that has not waited yet lets the waiters go first.  Otherwise one that
 * prints in a loop would take the lock again before they next looked.  It is a
 * time, not a count, so a waiter that is killed leaves nothing to undo. */
#define CONSOLE_POLITE_TICKS  3u

static kmutex_t          s_console;
static volatile uint32_t s_wait_tick;

static bool console_trylock(void)
{
    return tick_count - s_wait_tick >= CONSOLE_POLITE_TICKS &&
           kmutex_trylock(&s_console);
}

bool dev_console_lock(void)
{
    if (CURRENT_TCB == NULL || __get_IPSR() != 0u || __get_PRIMASK() != 0u) {
        return false;                /* cannot sleep here */
    }
    if (console_trylock()) {
        return true;
    }
    uint32_t start = tick_count;
    do {
        s_wait_tick = tick_count;
        sched_sleep(1);
        if (kmutex_trylock(&s_console)) {
            s_wait_tick = tick_count - CONSOLE_POLITE_TICKS;   /* others set it again */
            return true;
        }
    } while (tick_count - start < CONSOLE_WAIT_MS);
    return false;
}

void dev_console_unlock(bool locked)
{
    if (locked) {
        kmutex_unlock(&s_console);
    }
}

bool dev_console_busy(void)
{
    return s_console.owner_tid > 0;      /* -1 = free, 0 = before dev_init() */
}

/* console_open — open the console device.
 * The USB CDC port is always available after stdio_usb_init(); no setup
 * is needed here. */
static int console_open(void)
{
    return 0;   /* always available */
}

/* console_read — read up to len bytes from the USB CDC input buffer.
 * Uses getchar_timeout_us(0) (non-blocking) so it returns immediately with
 * however many bytes are available.  Returns the byte count (0 = no data). */
static int console_read(uint8_t *buf, uint32_t len)
{
    if (buf == NULL || len == 0u) {
        return -1;
    }
    /* Only USB input takes an SDK lock.  Without any, leave the console to the
     * threads that print: the shell polls here every millisecond. */
    bool     locked   = tud_cdc_available() != 0u && dev_console_lock();
    uint32_t received = 0u;
    while (received < len) {
        int ch = getchar_timeout_us(0u);   /* non-blocking */
        if (ch == PICO_ERROR_TIMEOUT) {
            break;
        }
        buf[received++] = (uint8_t)ch;
    }
    dev_console_unlock(locked);
    return (int)received;
}

/* console_write — write len bytes to the USB CDC output.
 * Calls putchar_raw() for each byte, bypassing the stdio buffering layer so
 * characters appear immediately on the host terminal. */
static int console_write(const uint8_t *buf, uint32_t len)
{
    if (buf == NULL || len == 0u) {
        return -1;
    }
    bool locked = dev_console_lock();
    for (uint32_t i = 0u; i < len; i++) {
        putchar_raw((int)buf[i]);
    }
    dev_console_unlock(locked);
    return (int)len;
}

/* console_ioctl — not supported; the console has no configurable parameters
 * exposed through the device abstraction layer (baud rate, flow control, etc.
 * are managed by the Pico SDK / TinyUSB internally). */
static int console_ioctl(uint32_t cmd, void *arg)
{
    (void)cmd;
    (void)arg;
    return -1;
}

/* dev_console_poll — see dev.h.  stdio_flush() is the SDK's public way to
 * run tud_task() under stdio_usb_mutex.  The event check comes first so a
 * low-priority caller (the idle thread) takes the mutex only when there is
 * USB work.  Whoever holds the console lock runs tud_task() itself when it
 * prints, so skipping the poll then is harmless. */
void dev_console_poll(void)
{
    if (tud_task_event_ready() && console_trylock()) {
        stdio_flush();
        kmutex_unlock(&s_console);
    }
}

/* console_close — no-op; the USB CDC port remains open for the lifetime of
 * the firmware. */
static void console_close(void)
{
    /* nothing to do */
}

/* =========================================================================
 * Timer device
 * ========================================================================= */

/* timer_open — open the timer device.  No hardware initialisation is required
 * here because the RP2040 timer peripheral is always running after boot. */
static int timer_open(void)
{
    return 0;
}

/* timer_read — copy the current 64-bit microsecond timestamp into buf.
 * buf must point to at least sizeof(uint64_t) = 8 bytes.  Returns 8 on
 * success or -1 if buf is too small. */
static int timer_read(uint8_t *buf, uint32_t len)
{
    /* Read the 64-bit microsecond timestamp into buf. */
    if (buf == NULL || len < sizeof(uint64_t)) {
        return -1;
    }
    uint64_t us = time_us_64();
    memcpy(buf, &us, sizeof(uint64_t));
    return (int)sizeof(uint64_t);
}

/* timer_write — not supported; the hardware timer counter is read-only from
 * software on the RP2040. */
static int timer_write(const uint8_t *buf, uint32_t len)
{
    (void)buf;
    (void)len;
    return -1;
}

/* timer_ioctl — query timer values by command code.
 *   IOCTL_TIMER_GET_TICK : writes the 32-bit 1 ms scheduler tick count into
 *                          *(uint32_t *)arg.
 *   IOCTL_TIMER_GET_US   : writes the 64-bit microsecond hardware timestamp
 *                          into *(uint64_t *)arg.
 * Returns 0 on success, -1 for unknown commands or NULL arg. */
static int timer_ioctl(uint32_t cmd, void *arg)
{
    if (cmd == IOCTL_TIMER_GET_TICK) {
        if (arg == NULL) { return -1; }
        *(uint32_t *)arg = tick_count;
        return 0;
    }
    if (cmd == IOCTL_TIMER_GET_US) {
        if (arg == NULL) { return -1; }
        *(uint64_t *)arg = time_us_64();
        return 0;
    }
    return -1;
}

/* timer_close — no-op; the hardware timer cannot be stopped. */
static void timer_close(void)
{
    /* nothing to do */
}

/* =========================================================================
 * Flash device
 *
 * Phase 4: replace stubs with actual flash_range_erase / flash_range_program
 * calls, wrapping them in flash_safe_execute() to pause Core 1 and disable
 * the XIP cache before programming.
 * ========================================================================= */

/* flash_open — open the flash device.  No initialisation is required here;
 * actual flash I/O is managed by the filesystem layer (fs.c) which handles
 * the XIP cache and multicore lockout protocol directly. */
static int flash_open(void)
{
    return 0;
}

/* flash_read — stub.  Raw flash reads via this device node are not yet
 * implemented.  User-facing file I/O goes through fs.c which reads directly
 * from the XIP-mapped address space.
 * TODO Phase 5: expose a region of flash as a readable byte stream here. */
static int flash_read(uint8_t *buf, uint32_t len)
{
    (void)buf;
    (void)len;
    return -1;
}

/* flash_write — stub.  Direct flash writes via this device node are not
 * implemented.  All flash programming goes through fs.c, which correctly
 * pauses Core 1 (multicore_lockout_start_blocking) and disables interrupts
 * around flash_range_erase / flash_range_program.
 * TODO Phase 5: implement sector-aligned buffered write with lockout. */
static int flash_write(const uint8_t *buf, uint32_t len)
{
    (void)buf;
    (void)len;
    return -1;
}

/* flash_ioctl — flash device control.
 *
 *   IOCTL_FLASH_GET_UID : copies the flash chip's FLASH_UID_SIZE-byte unique
 *                         ID into (uint8_t *)arg.  The SDK reads the ID once
 *                         at boot, so this is safe to call at any time.
 *
 * Future commands might include:
 *   IOCTL_FLASH_ERASE_SECTOR  — erase one 4 KB sector by offset
 *   IOCTL_FLASH_GET_INFO      — return flash size and page/sector geometry
 * TODO Phase 5: implement these commands with proper XIP lockout.
 * Returns 0 on success, -1 for unknown commands or NULL arg. */
static int flash_ioctl(uint32_t cmd, void *arg)
{
    if (cmd == IOCTL_FLASH_GET_UID) {
        if (arg == NULL) { return -1; }
        pico_unique_board_id_t uid;
        pico_get_unique_board_id(&uid);
        memcpy(arg, uid.id, FLASH_UID_SIZE);
        return 0;
    }
    return -1;
}

/* flash_close — no-op; flash is always accessible via XIP. */
static void flash_close(void)
{
    /* nothing to do */
}

/* =========================================================================
 * GPIO device (stub)
 * ========================================================================= */

/* gpio_open — nothing to do: each pin is set up when it is first used. */
static int gpio_open(void)
{
    return 0;
}

/* gpio_read — stub.  Bulk GPIO pin reads are not yet implemented.  Use
 * IOCTL_GPIO_GET_VAL to read a single pin value by pin number.
 * TODO Phase 5: encode a set of pin values into buf. */
static int gpio_read(uint8_t *buf, uint32_t len)
{
    (void)buf;
    (void)len;
    return -1;
}

/* gpio_write — stub.  Bulk GPIO pin writes are not yet implemented.  Use
 * IOCTL_GPIO_SET_VAL to drive a single pin.
 * TODO Phase 5: decode pin values from buf and apply them. */
static int gpio_write(const uint8_t *buf, uint32_t len)
{
    (void)buf;
    (void)len;
    return -1;
}

/* Pins that belong to the system on this build.  An app may read them but not
 * change them: that could stop the display or the radio. */
#define PIN_BIT(p)  (1ull << (p))

static const uint64_t gpio_system_pins = 0u
#ifdef PICOOS_DISPLAY_ENABLE
    | PIN_BIT(DISP_PIN_BTN_A) | PIN_BIT(DISP_PIN_BTN_B)
    | PIN_BIT(DISP_PIN_BTN_X) | PIN_BIT(DISP_PIN_BTN_Y)
    | PIN_BIT(DISP_PIN_DC)    | PIN_BIT(DISP_PIN_CS)
    | PIN_BIT(DISP_PIN_SCK)   | PIN_BIT(DISP_PIN_MOSI) | PIN_BIT(DISP_PIN_BL)
#endif
#ifdef PICOOS_LED_ENABLE
    | PIN_BIT(LED_PIN_R) | PIN_BIT(LED_PIN_G) | PIN_BIT(LED_PIN_B)
#endif
#ifdef CYW43_DEFAULT_PIN_WL_REG_ON     /* W boards: wired to the radio chip */
    | PIN_BIT(CYW43_DEFAULT_PIN_WL_REG_ON)  | PIN_BIT(CYW43_DEFAULT_PIN_WL_DATA_OUT)
    | PIN_BIT(CYW43_DEFAULT_PIN_WL_DATA_IN) | PIN_BIT(CYW43_DEFAULT_PIN_WL_HOST_WAKE)
    | PIN_BIT(CYW43_DEFAULT_PIN_WL_CLOCK)   | PIN_BIT(CYW43_DEFAULT_PIN_WL_CS)
#endif
    ;

/* gpio_ioctl — configure and read/write individual GPIO pins.
 *
 * All commands take a uint32_t *arg with the following encoding:
 *   bits  7:0  — GPIO pin number (0-based)
 *   bits 23:16 — direction (IOCTL_GPIO_SET_DIR: 0=in, 1=out) or
 *                output value (IOCTL_GPIO_SET_VAL: 0=low, 1=high)
 *
 *   IOCTL_GPIO_SET_DIR — call gpio_set_dir() for the specified pin.
 *   IOCTL_GPIO_SET_VAL — call gpio_put() for the specified pin.
 *   IOCTL_GPIO_GET_VAL — read the pin level; overwrites *arg with 0 or 1.
 *
 * A pin that nothing has used since reset becomes a GPIO input here, with its
 * output value low.  The value can be set before the direction, so that an
 * output starts at the right level.
 *
 * Returns 0 on success.  Returns -1 for an unknown command, a NULL arg, a pin
 * the chip does not have, and an attempt to change a pin that belongs to the
 * system or that a peripheral (PWM, SPI, ...) is using. */
static int gpio_ioctl(uint32_t cmd, void *arg)
{
    if (arg == NULL ||
        (cmd != IOCTL_GPIO_SET_DIR && cmd != IOCTL_GPIO_SET_VAL && cmd != IOCTL_GPIO_GET_VAL)) {
        return -1;
    }

    uint32_t *word = (uint32_t *)arg;
    uint32_t  pin  = *word & 0xFFu;
    bool      on   = ((*word >> 16) & 0x1u) != 0u;
    if (pin >= NUM_BANK0_GPIOS) {
        return -1;
    }

    gpio_function_t func = gpio_get_function(pin);
    if (cmd != IOCTL_GPIO_GET_VAL &&
        ((gpio_system_pins & PIN_BIT(pin)) != 0u ||
         (func != GPIO_FUNC_NULL && func != GPIO_FUNC_SIO))) {
        return -1;
    }
    if (func == GPIO_FUNC_NULL) {
        gpio_init(pin);
    }

    if (cmd == IOCTL_GPIO_SET_DIR) {
        gpio_set_dir(pin, on ? GPIO_OUT : GPIO_IN);
    } else if (cmd == IOCTL_GPIO_SET_VAL) {
        gpio_put(pin, on);
    } else {
        *word = gpio_get(pin) ? 1u : 0u;
    }
    return 0;
}

/* gpio_close — no-op; GPIO pin state is preserved after the device is closed
 * so peripherals connected to pins continue to operate. */
static void gpio_close(void)
{
    /* nothing to do */
}

/* =========================================================================
 * Device registry
 * ========================================================================= */

static device_t devices[DEV_COUNT] = {
    [DEV_CONSOLE] = {
        .id    = DEV_CONSOLE,
        .name  = "console",
        .open  = console_open,
        .read  = console_read,
        .write = console_write,
        .ioctl = console_ioctl,
        .close = console_close,
    },
    [DEV_TIMER] = {
        .id    = DEV_TIMER,
        .name  = "timer",
        .open  = timer_open,
        .read  = timer_read,
        .write = timer_write,
        .ioctl = timer_ioctl,
        .close = timer_close,
    },
    [DEV_FLASH] = {
        .id    = DEV_FLASH,
        .name  = "flash",
        .open  = flash_open,
        .read  = flash_read,
        .write = flash_write,
        .ioctl = flash_ioctl,
        .close = flash_close,
    },
    [DEV_GPIO] = {
        .id    = DEV_GPIO,
        .name  = "gpio",
        .open  = gpio_open,
        .read  = gpio_read,
        .write = gpio_write,
        .ioctl = gpio_ioctl,
        .close = gpio_close,
    },
#ifdef PICOOS_DISPLAY_ENABLE
    [DEV_DISPLAY] = {
        .id    = DEV_DISPLAY,
        .name  = "display",
        .open  = display_open,
        .read  = display_read,
        .write = display_write,
        .ioctl = display_ioctl,
        .close = display_close,
    },
#endif
#ifdef PICOOS_LED_ENABLE
    [DEV_LED] = {
        .id    = DEV_LED,
        .name  = "led",
        .open  = led_open,
        .read  = led_read,
        .write = led_write,
        .ioctl = led_ioctl,
        .close = led_close,
    },
#endif
#ifdef PICOOS_WIFI_ENABLE
    /* Control only: data would go through vfs_read(), which holds the lock of
     * the whole VFS while the driver runs. */
    [DEV_NETWORK] = {
        .id    = DEV_NETWORK,
        .name  = "network",
        .open  = wifi_dev_open,
        .ioctl = wifi_dev_ioctl,
    },
#endif
#ifdef PICOOS_BT_ENABLE
    [DEV_BLUETOOTH] = {
        .id    = DEV_BLUETOOTH,
        .name  = "bluetooth",
        .open  = bt_dev_open,
        .ioctl = bt_dev_ioctl,
    },
#endif
    /* DEV_PROJECT and up: empty until dev_register() */
};

static kmutex_t s_register;     /* one dev_register() at a time */

/* dev_init — initialise the device layer.
 *
 * picoOS's own devices are in the table at compile time; only the locks need
 * setting up.  Projects add theirs later, with dev_register(). */
void dev_init(void)
{
    kmutex_init(&s_console);
    kmutex_init(&s_register);
#ifdef PICOOS_DISPLAY_ENABLE
    display_shell_register();   /* register 'display' shell command (no-op if PICOOS_DISPLAY_SHELL unset) */
    dev_open(DEV_DISPLAY);      /* eager init — hardware ready before scheduler starts, splash fires here */
#endif
#ifdef PICOOS_LED_ENABLE
    led_shell_register();       /* register 'led' shell command (no-op if PICOOS_LED_SHELL unset) */
#endif
}

device_t *dev_get(dev_id_t id)
{
    if (id >= DEV_COUNT || devices[id].name == NULL) {
        return NULL;
    }
    return &devices[id];
}

int dev_register(const device_t *dev)
{
    if (dev == NULL || dev->name == NULL) { return -1; }

    int id = -1;
    kmutex_lock(&s_register);
    for (int i = (int)DEV_PROJECT; i < (int)DEV_COUNT; i++) {
        if (devices[i].name == NULL) {
            device_t d = *dev;
            d.id   = (dev_id_t)i;
            d.name = NULL;
            devices[i] = d;
            __dmb();                        /* the name makes it visible */
            devices[i].name = dev->name;
            id = i;
            break;
        }
    }
    kmutex_unlock(&s_register);
    return id;
}

int dev_open(dev_id_t id)
{
    device_t *d = dev_get(id);
    if (d == NULL || d->open == NULL) { return -1; }
    return d->open();
}

int dev_read(dev_id_t id, uint8_t *buf, uint32_t len)
{
    device_t *d = dev_get(id);
    if (d == NULL || d->read == NULL) { return -1; }
    return d->read(buf, len);
}

int dev_write(dev_id_t id, const uint8_t *buf, uint32_t len)
{
    device_t *d = dev_get(id);
    if (d == NULL || d->write == NULL) { return -1; }
    return d->write(buf, len);
}

int dev_ioctl(dev_id_t id, uint32_t cmd, void *arg)
{
    device_t *d = dev_get(id);
    if (d == NULL || d->ioctl == NULL) { return -1; }
    return d->ioctl(cmd, arg);
}

void dev_close(dev_id_t id)
{
    device_t *d = dev_get(id);
    if (d == NULL || d->close == NULL) { return; }
    d->close();
}
