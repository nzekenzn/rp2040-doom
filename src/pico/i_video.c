//
// Copyright(C) 1993-1996 Id Software, Inc.
// Copyright(C) 2005-2014 Simon Howard
// Copyright(C) 2021-2022 Graham Sanderson
//
// This program is free software; you can redistribute it and/or
// modify it under the terms of the GNU General Public License
// as published by the Free Software Foundation; either version 2
// of the License, or (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// DESCRIPTION:
//     ST7789V 320x240 SPI0 display test for rp2040-doom (full ST7789 init).
//

#include <stdio.h>
#include <string.h>
#include <limits.h>
#include <doom/r_data.h>
#include "doom/f_wipe.h"
#include "pico.h"

#include "config.h"
#include "d_loop.h"
#include "deh_str.h"
#include "doomtype.h"
#include "i_input.h"
#include "i_joystick.h"
#include "i_system.h"
#include "i_timer.h"
#include "i_video.h"
#include "m_argv.h"
#include "m_config.h"
#include "m_misc.h"
#include "tables.h"
#include "v_diskicon.h"
#include "v_video.h"
#include "w_wad.h"
#include "z_zone.h"

#include "pico/sync.h"
#include "pico/time.h"
#include "hardware/gpio.h"
#include "picodoom.h"
#if PICO_ON_DEVICE
#include "hardware/spi.h"
#endif

// Распиновка по схеме (spi0, правый ряд RP2040)
#ifndef ST7789_SPI_INST
#define ST7789_SPI_INST spi0
#endif
#ifndef ST7789_SPI_BAUDRATE
#define ST7789_SPI_BAUDRATE (16 * 1000 * 1000)
#endif
#ifndef ST7789_PIN_MISO
#define ST7789_PIN_MISO 16
#endif
#ifndef ST7789_PIN_CS
#define ST7789_PIN_CS 17
#endif
#ifndef ST7789_PIN_SCK
#define ST7789_PIN_SCK 18
#endif
#ifndef ST7789_PIN_MOSI
#define ST7789_PIN_MOSI 19
#endif
#ifndef ST7789_PIN_DC
#define ST7789_PIN_DC 20
#endif
#ifndef ST7789_PIN_RST
#define ST7789_PIN_RST 21
#endif
#ifndef ST7789_MADCTL
#define ST7789_MADCTL 0x60 // 320x240 landscape
#endif

#define LCD_WIDTH 320
#define LCD_HEIGHT 240

static inline uint16_t rgb888_to_st7789_be(int r, int g, int b) {
    if (r < 0) r = 0; else if (r > 255) r = 255;
    if (g < 0) g = 0; else if (g > 255) g = 255;
    if (b < 0) b = 0; else if (b > 255) b = 255;
    uint16_t rgb565 = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
    return (uint16_t)((rgb565 >> 8) | (rgb565 << 8));
}

volatile uint8_t interp_in_use;

static boolean initialized = false;
boolean screenvisible = true;
boolean screensaver_mode = false;
isb_int8_t usegamma = 0;
unsigned int joywait = 0;

pixel_t *I_VideoBuffer;

uint8_t __aligned(4) frame_buffer[2][SCREENWIDTH * MAIN_VIEWHEIGHT];
static uint16_t __aligned(4) line_buf[LCD_WIDTH];

semaphore_t render_frame_ready, display_frame_freed;

uint8_t *text_screen_data;
uint8_t display_frame_index;
uint8_t display_overlay_index;
uint8_t display_video_type;

uint8_t *wipe_yoffsets;
int16_t *wipe_yoffsets_raw;
uint32_t *wipe_linelookup;
uint8_t next_video_type;
uint8_t next_frame_index;
uint8_t next_overlay_index;
#if !DEMO1_ONLY
uint8_t *next_video_scroll;
uint8_t *video_scroll;
#endif
volatile uint8_t wipe_min;
uint32_t *saved_scanline_buffer_ptrs[4];

#if PICO_ON_DEVICE
static inline void lcd_cs_select(void) {
    gpio_put(ST7789_PIN_CS, 0);
}

static inline void lcd_cs_deselect(void) {
    gpio_put(ST7789_PIN_CS, 1);
}

static inline void lcd_dc_cmd(void) {
    gpio_put(ST7789_PIN_DC, 0);
}

static inline void lcd_dc_data(void) {
    gpio_put(ST7789_PIN_DC, 1);
}

static void lcd_write_cmd(uint8_t cmd) {
    lcd_dc_cmd();
    lcd_cs_select();
    spi_write_blocking(ST7789_SPI_INST, &cmd, 1);
    while (spi_is_busy(ST7789_SPI_INST)) tight_loop_contents();
    lcd_cs_deselect();
}

static void lcd_write_data(const uint8_t *data, size_t len) {
    if (!len) return;
    lcd_dc_data();
    lcd_cs_select();
    spi_write_blocking(ST7789_SPI_INST, data, len);
    while (spi_is_busy(ST7789_SPI_INST)) tight_loop_contents();
    lcd_cs_deselect();
}

static void lcd_write_cmd_data(uint8_t cmd, const uint8_t *data, size_t len) {
    lcd_write_cmd(cmd);
    if (len > 0) {
        lcd_write_data(data, len);
    }
}

static void st7789_set_window(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1) {
    uint8_t caset[4] = {
        (uint8_t)(x0 >> 8), (uint8_t)(x0 & 0xFF),
        (uint8_t)(x1 >> 8), (uint8_t)(x1 & 0xFF),
    };
    uint8_t raset[4] = {
        (uint8_t)(y0 >> 8), (uint8_t)(y0 & 0xFF),
        (uint8_t)(y1 >> 8), (uint8_t)(y1 & 0xFF),
    };
    lcd_write_cmd_data(0x2A, caset, sizeof(caset));
    lcd_write_cmd_data(0x2B, raset, sizeof(raset));
    lcd_write_cmd(0x2C); // RAMWR
}

static void st7789_init_hw(void) {
    spi_init(ST7789_SPI_INST, ST7789_SPI_BAUDRATE);
    spi_set_format(ST7789_SPI_INST, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);

    gpio_set_function(ST7789_PIN_SCK, GPIO_FUNC_SPI);
    gpio_set_function(ST7789_PIN_MOSI, GPIO_FUNC_SPI);
#if ST7789_PIN_MISO >= 0
    gpio_set_function(ST7789_PIN_MISO, GPIO_FUNC_SPI);
#endif

    gpio_init(ST7789_PIN_CS);
    gpio_set_dir(ST7789_PIN_CS, GPIO_OUT);
    gpio_put(ST7789_PIN_CS, 1);

    gpio_init(ST7789_PIN_DC);
    gpio_set_dir(ST7789_PIN_DC, GPIO_OUT);
    gpio_put(ST7789_PIN_DC, 1);

    if (ST7789_PIN_RST >= 0) {
        gpio_init(ST7789_PIN_RST);
        gpio_set_dir(ST7789_PIN_RST, GPIO_OUT);
        gpio_put(ST7789_PIN_RST, 1);
        sleep_ms(20);
        gpio_put(ST7789_PIN_RST, 0);
        sleep_ms(40);
        gpio_put(ST7789_PIN_RST, 1);
        sleep_ms(150);
    }

    lcd_write_cmd(0x01); // SWRESET
    sleep_ms(150);
    lcd_write_cmd(0x11); // SLPOUT
    sleep_ms(150);

    // Порог/питание и режимы ST7789V
    static const uint8_t porctrl[] = { 0x0C, 0x0C, 0x00, 0x33, 0x33 };
    lcd_write_cmd_data(0xB2, porctrl, sizeof(porctrl));

    static const uint8_t gctrl[] = { 0x35 };
    lcd_write_cmd_data(0xB7, gctrl, sizeof(gctrl));

    static const uint8_t vcoms[] = { 0x19 };
    lcd_write_cmd_data(0xBB, vcoms, sizeof(vcoms));

    static const uint8_t lcmctrl[] = { 0x2C };
    lcd_write_cmd_data(0xC0, lcmctrl, sizeof(lcmctrl));

    static const uint8_t vdvvrhen[] = { 0x01 };
    lcd_write_cmd_data(0xC2, vdvvrhen, sizeof(vdvvrhen));

    static const uint8_t vrhs[] = { 0x12 };
    lcd_write_cmd_data(0xC3, vrhs, sizeof(vrhs));

    static const uint8_t vdvs[] = { 0x20 };
    lcd_write_cmd_data(0xC4, vdvs, sizeof(vdvs));

    static const uint8_t frctrl2[] = { 0x0F };
    lcd_write_cmd_data(0xC6, frctrl2, sizeof(frctrl2));

    static const uint8_t pwctrl1[] = { 0xA4, 0xA1 };
    lcd_write_cmd_data(0xD0, pwctrl1, sizeof(pwctrl1));

    uint8_t colmod = 0x55; // 16-bit RGB565
    lcd_write_cmd_data(0x3A, &colmod, 1);

    uint8_t madctl = ST7789_MADCTL;
    lcd_write_cmd_data(0x36, &madctl, 1);

    lcd_write_cmd(0x21); // INVON
    lcd_write_cmd(0x13); // NORON
    sleep_ms(10);
    lcd_write_cmd(0x29); // DISPON
    sleep_ms(50);
}

static void st7789_fill_solid(uint16_t color_be) {
    for (int x = 0; x < LCD_WIDTH; x++) {
        line_buf[x] = color_be;
    }
    st7789_set_window(0, 0, LCD_WIDTH - 1, LCD_HEIGHT - 1);
    for (int y = 0; y < LCD_HEIGHT; y++) {
        lcd_write_data((const uint8_t *)line_buf, LCD_WIDTH * 2);
    }
}

static void st7789_run_test_pattern(void) {
    while (true) {
        st7789_fill_solid(rgb888_to_st7789_be(220, 20, 20));  // Красный
        sleep_ms(800);
        st7789_fill_solid(rgb888_to_st7789_be(20, 220, 20));  // Зелёный
        sleep_ms(800);
        st7789_fill_solid(rgb888_to_st7789_be(20, 60, 240));  // Синий
        sleep_ms(800);
        st7789_fill_solid(rgb888_to_st7789_be(240, 220, 20)); // Жёлтый
        sleep_ms(800);
    }
}
#endif

void I_ShutdownGraphics(void) {}
void I_StartFrame(void) {}
void I_SetWindowTitle(const char *title) { (void)title; }
void I_SetPaletteNum(int doompalette) { (void)doompalette; }
void I_FinishUpdate(void) {}

void I_InitGraphics(void) {
    sem_init(&render_frame_ready, 0, 2);
    sem_init(&display_frame_freed, 1, 2);
#if PICO_ON_DEVICE
    st7789_init_hw();
    st7789_run_test_pattern();
#endif
    initialized = true;
}

void I_BindVideoVariables(void) {}

void I_StartTic(void) {
    if (!initialized) {
        return;
    }
    I_GetEvent();
}

void I_UpdateNoBlit(void) {}
int I_GetPaletteIndex(int r, int g, int b) {
    (void)r; (void)g; (void)b;
    return 0;
}

#if !NO_USE_ENDDOOM
void I_Endoom(byte *endoom_data) {
    (void)endoom_data;
}
#endif

void I_GraphicsCheckCommandLine(void) {}
void I_CheckIsScreensaver(void) {}
void I_DisplayFPSDots(boolean dots_on) { (void)dots_on; }
