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
 * led.h — Pimoroni Pico Display Pack tri-color RGB LED driver interface
 *
 * Hardware: active-low RGB LED on GPIO 6 (R), 7 (G), 8 (B).
 * PWM slices: GPIO 6 → slice 3 chan A, GPIO 7 → slice 3 chan B,
 *             GPIO 8 → slice 4 chan A.
 *
 * The LED device is exposed at /dev/led through the VFS and is registered
 * in the device table as DEV_LED.  See dev.h for IOCTL_LED_* constants.
 */

#ifndef DRIVERS_LED_H
#define DRIVERS_LED_H

#include <stdint.h>

/* -------------------------------------------------------------------------
 * Hardware pin definitions
 * ------------------------------------------------------------------------- */
#define LED_PIN_R  6u
#define LED_PIN_G  7u
#define LED_PIN_B  8u

/* -------------------------------------------------------------------------
 * Device driver interface — linked into devices[] in dev.c.  Use dev_open()
 * and so on with DEV_LED; dev.h says what each call does.  Opening and closing
 * both turn the LED off.  led_shell_register() is called by dev_init().
 * ------------------------------------------------------------------------- */
int  led_open(void);
int  led_read(uint8_t *buf, uint32_t len);
int  led_write(const uint8_t *buf, uint32_t len);
int  led_ioctl(uint32_t cmd, void *arg);
void led_close(void);
void led_shell_register(void);

#endif /* DRIVERS_LED_H */
