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
 * display.h — Pimoroni Pico Display Pack / Display Pack 2 driver interface
 *
 * Select the target display at build time:
 *   default (PICOOS_DISPLAY_PACK2 not set): Display Pack  — ST7789  240×135
 *   -DPICOOS_DISPLAY_PACK2=1              : Display Pack 2 — ST7789V 320×240
 *
 * GPIO pinout (identical for both models):
 *   SPI0: SCK=18, MOSI=19, CS=17, DC=16, BL=20
 *   Buttons: A=12, B=13, X=14, Y=15
 *
 * The display device is exposed at /dev/display through the VFS and is
 * registered in the device table as DEV_DISPLAY.  See dev.h for the full
 * IOCTL_DISP_* command set and argument struct definitions.
 */

#ifndef DRIVERS_DISPLAY_H
#define DRIVERS_DISPLAY_H

#include <stdint.h>

/* -------------------------------------------------------------------------
 * Hardware pin definitions
 * ------------------------------------------------------------------------- */
#define DISP_PIN_BTN_A 12u
#define DISP_PIN_BTN_B 13u
#define DISP_PIN_BTN_X 14u
#define DISP_PIN_BTN_Y 15u
#define DISP_PIN_DC   16u
#define DISP_PIN_CS   17u
#define DISP_PIN_SCK  18u
#define DISP_PIN_MOSI 19u
#define DISP_PIN_BL   20u

/* -------------------------------------------------------------------------
 * Panel geometry — set by the PICOOS_DISPLAY_PACK2 compile flag.
 * Display Pack  : ST7789  240×135 (physical panel 320×240, viewport offset 40/53)
 * Display Pack 2: ST7789V 320×240 (full panel, no viewport offset)
 * ------------------------------------------------------------------------- */
#ifdef PICOOS_DISPLAY_PACK2
#define DISP_WIDTH   320u
#define DISP_HEIGHT  240u
#else
#define DISP_WIDTH   240u
#define DISP_HEIGHT  135u
#endif

/* -------------------------------------------------------------------------
 * Color helpers — RGB332 (8-bit: R[7:5] G[4:2] B[1:0])
 *
 * Takes full 8-bit r, g, b components and packs the top bits.
 * The framebuffer stores one byte per pixel; the flush expands to RGB565
 * before sending over SPI (the ST7789 only accepts 16-bit color over SPI).
 * Memory cost: 240×135×1 = 32,400 bytes vs 64,800 for RGB565.
 * ------------------------------------------------------------------------- */
#define RGB332(r,g,b) \
    ((uint8_t)(((r) & 0xE0u) | (((g) & 0xE0u) >> 3) | (((b) & 0xC0u) >> 6)))

#define COLOR_BLACK   RGB332(  0,   0,   0)
#define COLOR_WHITE   RGB332(255, 255, 255)
#define COLOR_RED     RGB332(255,   0,   0)
#define COLOR_GREEN   RGB332(  0, 255,   0)
#define COLOR_BLUE    RGB332(  0,   0, 255)
#define COLOR_YELLOW  RGB332(255, 255,   0)
#define COLOR_CYAN    RGB332(  0, 255, 255)
#define COLOR_MAGENTA RGB332(255,   0, 255)

/* -------------------------------------------------------------------------
 * Boot splash image — generated at build time by tools/mkimage.py from
 * PICOOS_SPLASH_IMAGE (src/CMakeLists.txt).  One RGB332 byte per pixel,
 * row-major, exactly the framebuffer layout.  const, so it stays in flash.
 * ------------------------------------------------------------------------- */
#ifdef PICOOS_HAS_SPLASH_IMAGE
extern const uint8_t picoos_splash_img[DISP_WIDTH * DISP_HEIGHT];
#endif

/* -------------------------------------------------------------------------
 * Called by dev_init() to register the 'display' shell command.
 * ------------------------------------------------------------------------- */
void display_shell_register(void);

/* -------------------------------------------------------------------------
 * Device interface — linked into devices[] in dev.c.  Use dev_open() and so
 * on with DEV_DISPLAY; dev.h says what each call does.  dev_init() opens the
 * display at boot.
 * ------------------------------------------------------------------------- */
int  display_open(void);
int  display_read(uint8_t *buf, uint32_t len);
int  display_write(const uint8_t *buf, uint32_t len);
int  display_ioctl(uint32_t cmd, void *arg);
void display_close(void);

#endif /* DRIVERS_DISPLAY_H */
