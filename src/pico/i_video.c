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
//	DOOM graphics stuff for Pico (320x240 ST7789V SPI LCD + 3s LOADING splash).
//

#if PICODOOM_RENDER_NEWHOPE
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

#include "pico/multicore.h"
#include "pico/sync.h"
#include "pico/time.h"
#include "hardware/gpio.h"
#include "picodoom.h"
#if PICO_ON_DEVICE
#include "hardware/spi.h"
#include "hardware/dma.h"
#include "hardware/structs/xip_ctrl.h"
#endif

// Реальные пины подключения (spi0)
#ifndef ST7789_SPI_INST
#define ST7789_SPI_INST spi0
#endif
#ifndef ST7789_SPI_BAUDRATE
#define ST7789_SPI_BAUDRATE (16 * 1000 * 1000)
#endif
#ifndef ST7789_SPI_CPOL
#define ST7789_SPI_CPOL SPI_CPOL_0
#endif
#ifndef ST7789_SPI_CPHA
#define ST7789_SPI_CPHA SPI_CPHA_0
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
#ifndef ST7789_PIN_BL
#define ST7789_PIN_BL -1
#endif
#ifndef ST7789_MADCTL
#define ST7789_MADCTL 0x60 // Landscape 320x240
#endif

#define LCD_WIDTH 320
#define LCD_HEIGHT 240
#define LOADING_SPLASH_MS 3000

static inline uint16_t rgb888_to_st7789_be(int r, int g, int b) {
    if (r < 0) r = 0; else if (r > 255) r = 255;
    if (g < 0) g = 0; else if (g > 255) g = 255;
    if (b < 0) b = 0; else if (b > 255) b = 255;
    uint16_t rgb565 = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
    return (uint16_t)((rgb565 >> 8) | (rgb565 << 8));
}

static const patch_t *stbar;

volatile uint8_t interp_in_use;

static boolean initialized = false;
boolean screenvisible = true;
boolean screensaver_mode = false;
isb_int8_t usegamma = 0;
unsigned int joywait = 0;

pixel_t *I_VideoBuffer;

uint8_t __aligned(4) frame_buffer[2][SCREENWIDTH * MAIN_VIEWHEIGHT];
static uint16_t palette[256];
static uint16_t __scratch_x("shared_pal") shared_pal[NUM_SHARED_PALETTES][16];
static int8_t next_pal = -1;

static uint16_t __aligned(4) line_buf[LCD_WIDTH];

semaphore_t render_frame_ready, display_frame_freed;
semaphore_t core1_launch;
static volatile bool splash_active = false;

uint8_t *text_screen_data;
static uint32_t *text_scanline_buffer_start;
static uint8_t *text_screen_cpy;
static uint8_t *text_font_cpy;

uint8_t display_frame_index;
uint8_t display_overlay_index;
uint8_t display_video_type;

typedef void (*scanline_func)(uint16_t *dest, int scanline);

static void scanline_func_none(uint16_t *dest, int scanline);
static void scanline_func_double(uint16_t *dest, int scanline);
static void scanline_func_single(uint16_t *dest, int scanline);
static void scanline_func_wipe(uint16_t *dest, int scanline);

scanline_func scanline_funcs[] = {
        scanline_func_none,     // VIDEO_TYPE_NONE
        scanline_func_none,     // VIDEO_TYPE_TEXT
        scanline_func_single,   // VIDEO_TYPE_SAVING
        scanline_func_double,   // VIDEO_TYPE_DOUBLE
        scanline_func_single,   // VIDEO_TYPE_SINGLE
        scanline_func_wipe,     // VIDEO_TYPE_WIPE
};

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
static int lcd_dma_chan = -1;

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
    lcd_cs_deselect();
}

static void lcd_write_data(const uint8_t *data, size_t len) {
    if (!len) return;
    lcd_dc_data();
    lcd_cs_select();
    spi_write_blocking(ST7789_SPI_INST, data, len);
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
    spi_set_format(ST7789_SPI_INST, 8, ST7789_SPI_CPOL, ST7789_SPI_CPHA, SPI_MSB_FIRST);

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
        gpio_put(ST7789_PIN_RST, 0);
        sleep_ms(20);
        gpio_put(ST7789_PIN_RST, 1);
        sleep_ms(120);
    }

    if (ST7789_PIN_BL >= 0) {
        gpio_init(ST7789_PIN_BL);
        gpio_set_dir(ST7789_PIN_BL, GPIO_OUT);
        gpio_put(ST7789_PIN_BL, 1);
    }

    lcd_write_cmd(0x01); // SWRESET
    sleep_ms(120);
    lcd_write_cmd(0x11); // SLPOUT
    sleep_ms(120);

    uint8_t colmod = 0x55; // 16-bit/pixel RGB565
    lcd_write_cmd_data(0x3A, &colmod, 1);

    uint8_t madctl = ST7789_MADCTL;
    lcd_write_cmd_data(0x36, &madctl, 1);

    lcd_write_cmd(0x21); // INVON
    lcd_write_cmd(0x13); // NORON
    sleep_ms(10);
    lcd_write_cmd(0x29); // DISPON
    sleep_ms(20);

    lcd_dma_chan = dma_claim_unused_channel(true);
}

static void st7789_send_line(const uint16_t *pixels, int count) {
    lcd_dc_data();
    lcd_cs_select();
    if (lcd_dma_chan >= 0) {
        dma_channel_config c = dma_channel_get_default_config(lcd_dma_chan);
        channel_config_set_transfer_data_size(&c, DMA_SIZE_8);
        channel_config_set_read_increment(&c, true);
        channel_config_set_write_increment(&c, false);
        channel_config_set_dreq(&c, spi_get_dreq(ST7789_SPI_INST, true));
        dma_channel_configure(lcd_dma_chan, &c,
                              &spi_get_hw(ST7789_SPI_INST)->dr,
                              pixels, count * 2, true);
        dma_channel_wait_for_finish_blocking(lcd_dma_chan);
    } else {
        spi_write_blocking(ST7789_SPI_INST, (const uint8_t *)pixels, count * 2);
    }
    while (spi_is_busy(ST7789_SPI_INST)) tight_loop_contents();
    lcd_cs_deselect();
}

// Простой 5x7 шрифт для надписи "LOADING"
static const uint8_t glyph_L[7] = { 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F };
static const uint8_t glyph_O[7] = { 0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E };
static const uint8_t glyph_A[7] = { 0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 };
static const uint8_t glyph_D[7] = { 0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E };
static const uint8_t glyph_I[7] = { 0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x1F };
static const uint8_t glyph_N[7] = { 0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11 };
static const uint8_t glyph_G[7] = { 0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F };

static const uint8_t *loading_glyphs[7] = {
    glyph_L, glyph_O, glyph_A, glyph_D, glyph_I, glyph_N, glyph_G
};

static void st7789_draw_loading_splash(void) {
    const uint16_t bg_color = rgb888_to_st7789_be(10, 20, 60);
    const uint16_t fg_color = rgb888_to_st7789_be(255, 230, 40);

    // Масштаб шрифта 4x: 7 символов * (5*4 + 1*4) - 1*4 = 164 px ширины, 28 px высоты
    const int scale = 4;
    const int char_w = 5 * scale;
    const int char_h = 7 * scale;
    const int advance = 6 * scale;
    const int total_w = 7 * advance - scale;
    const int start_x = (LCD_WIDTH - total_w) / 2;
    const int start_y = (LCD_HEIGHT - char_h) / 2;

    st7789_set_window(0, 0, LCD_WIDTH - 1, LCD_HEIGHT - 1);

    for (int y = 0; y < LCD_HEIGHT; y++) {
        for (int x = 0; x < LCD_WIDTH; x++) {
            line_buf[x] = bg_color;
        }
        if (y >= start_y && y < start_y + char_h) {
            int gy = (y - start_y) / scale;
            for (int c = 0; c < 7; c++) {
                int cx0 = start_x + c * advance;
                int cx1 = cx0 + char_w;
                if (cx1 > 0 && cx0 < LCD_WIDTH) {
                    const uint8_t *g = loading_glyphs[c];
                    uint8_t row_bits = g[gy];
                    for (int gx = 0; gx < 5; gx++) {
                        if (row_bits & (1u << (4 - gx))) {
                            for (int sx = 0; sx < scale; sx++) {
                                int px = cx0 + gx * scale + sx;
                                if (px >= 0 && px < LCD_WIDTH) {
                                    line_buf[px] = fg_color;
                                }
                            }
                        }
                    }
                }
            }
        }
        st7789_send_line(line_buf, LCD_WIDTH);
    }
}
#endif

static inline void palette_convert_scanline(uint16_t *dest, const uint8_t *src) {
    for (int i = 0; i < SCREENWIDTH; i++) {
        dest[i] = palette[*src++];
    }
}

static void scanline_func_none(uint16_t *dest, int scanline) {
    (void)scanline;
    memset(dest, 0, LCD_WIDTH * sizeof(uint16_t));
}

static void scanline_func_double(uint16_t *dest, int scanline) {
    if (scanline < MAIN_VIEWHEIGHT) {
        const uint8_t *src = frame_buffer[display_frame_index] + scanline * SCREENWIDTH;
        palette_convert_scanline(dest, src);
    } else {
        memset(dest, 0, LCD_WIDTH * sizeof(uint16_t));
    }
}

static void scanline_func_single(uint16_t *dest, int scanline) {
    uint8_t *src;
    if (scanline < MAIN_VIEWHEIGHT) {
        src = frame_buffer[display_frame_index] + scanline * SCREENWIDTH;
    } else {
        int y = scanline - 32;
        if (y < 0) y = 0;
        if (y >= MAIN_VIEWHEIGHT) y = MAIN_VIEWHEIGHT - 1;
        src = frame_buffer[display_frame_index ^ 1] + y * SCREENWIDTH;
    }
#if !DEMO1_ONLY
    if (video_scroll) {
        for (int i = SCREENWIDTH - 1; i > 0; i--) {
            src[i] = src[i - 1];
        }
        src[0] = video_scroll[scanline < MAIN_VIEWHEIGHT ? scanline : MAIN_VIEWHEIGHT - 1];
    }
#endif
    palette_convert_scanline(dest, src);
}

static void scanline_func_wipe(uint16_t *dest, int scanline) {
    const uint8_t *src;
    if (scanline < MAIN_VIEWHEIGHT) {
        src = frame_buffer[display_frame_index] + scanline * SCREENWIDTH;
    } else {
        int y = scanline - 32;
        if (y < 0) y = 0;
        if (y >= MAIN_VIEWHEIGHT) y = MAIN_VIEWHEIGHT - 1;
        src = frame_buffer[display_frame_index ^ 1] + y * SCREENWIDTH;
    }
    if (!wipe_yoffsets || !wipe_linelookup) {
        palette_convert_scanline(dest, src);
        return;
    }
    for (int i = 0; i < SCREENWIDTH; i++) {
        int rel = scanline - wipe_yoffsets[i];
        if (rel < 0) {
            dest[i] = palette[src[i]];
        } else {
#if PICO_ON_DEVICE
            const uint8_t *flip = (const uint8_t *)wipe_linelookup[rel];
#else
            const uint8_t *flip = &frame_buffer[0][0] + wipe_linelookup[rel];
#endif
            if (flip >= &frame_buffer[0][0] && flip < &frame_buffer[0][0] + 2 * SCREENWIDTH * MAIN_VIEWHEIGHT) {
                dest[i] = palette[flip[i]];
            } else {
                dest[i] = palette[src[i]];
            }
        }
    }
}

static inline uint draw_vpatch(uint16_t *dest, patch_t *patch, vpatchlist_t *vp, uint off) {
    int repeat = vp->entry.repeat;
    dest += vp->entry.x;
    int w = vpatch_width(patch);
    const uint8_t *data0 = vpatch_data(patch);
    const uint8_t *data = data0 + off;
    if (!vpatch_has_shared_palette(patch)) {
        const uint8_t *pal = vpatch_palette(patch);
        switch (vpatch_type(patch)) {
            case vp4_runs: {
                uint16_t *p = dest;
                uint16_t *pend = dest + w;
                uint8_t gap;
                while (0xff != (gap = *data++)) {
                    p += gap;
                    int len = *data++;
                    for (int i = 1; i < len; i += 2) {
                        uint v = *data++;
                        *p++ = palette[pal[v & 0xf]];
                        *p++ = palette[pal[v >> 4]];
                    }
                    if (len & 1) {
                        *p++ = palette[pal[(*data++) & 0xf]];
                    }
                    assert(p <= pend);
                    if (p == pend) break;
                }
                break;
            }
            case vp4_alpha: {
                uint16_t *p = dest;
                for (int i = 0; i < w / 2; i++) {
                    uint v = *data++;
                    if (v & 0xf) p[0] = palette[pal[v & 0xf]];
                    if (v >> 4) p[1] = palette[pal[v >> 4]];
                    p += 2;
                }
                if (w & 1) {
                    uint v = *data++;
                    if (v & 0xf) p[0] = palette[pal[v & 0xf]];
                }
                break;
            }
            case vp4_solid: {
                uint16_t *p = dest;
                for (int i = 0; i < w / 2; i++) {
                    uint v = *data++;
                    p[0] = palette[pal[v & 0xf]];
                    p[1] = palette[pal[v >> 4]];
                    p += 2;
                }
                if (w & 1) {
                    uint v = *data++;
                    p[0] = palette[pal[v & 0xf]];
                }
                break;
            }
            case vp6_runs: {
                uint16_t *p = dest;
                uint16_t *pend = dest + w;
                uint8_t gap;
                while (0xff != (gap = *data++)) {
                    p += gap;
                    int len = *data++;
                    for (int i = 3; i < len; i += 4) {
                        uint v = *data++;
                        v |= (*data++) << 8;
                        v |= (*data++) << 16;
                        *p++ = palette[pal[v & 0x3f]];
                        *p++ = palette[pal[(v >> 6) & 0x3f]];
                        *p++ = palette[pal[(v >> 12) & 0x3f]];
                        *p++ = palette[pal[(v >> 18) & 0x3f]];
                    }
                    len &= 3;
                    if (len--) {
                        uint v = *data++;
                        *p++ = palette[pal[v & 0x3f]];
                        if (len--) {
                            v >>= 6;
                            v |= (*data++) << 2;
                            *p++ = palette[pal[v & 0x3f]];
                            if (len--) {
                                v >>= 6;
                                v |= (*data++) << 4;
                                *p++ = palette[pal[v & 0x3f]];
                                assert(!len);
                            }
                        }
                    }
                    assert(p <= pend);
                    if (p == pend) break;
                }
                break;
            }
            case vp8_runs: {
                uint16_t *p = dest;
                uint16_t *pend = dest + w;
                uint8_t gap;
                while (0xff != (gap = *data++)) {
                    p += gap;
                    int len = *data++;
                    for (int i = 0; i < len; i++) {
                        *p++ = palette[pal[*data++]];
                    }
                    assert(p <= pend);
                    if (p == pend) break;
                }
                break;
            }
            case vp_border: {
                dest[0] = palette[*data++];
                uint16_t col = palette[*data++];
                for (int i = 1; i < w - 1; i++) dest[i] = col;
                dest[w - 1] = palette[*data++];
                break;
            }
            default:
                assert(false);
                break;
        }
    } else {
        uint sp = vpatch_shared_palette(patch);
        uint16_t *pal16 = shared_pal[sp];
        assert(sp < NUM_SHARED_PALETTES);
        switch (vpatch_type(patch)) {
            case vp4_solid: {
                uint16_t *p = dest;
                for (int i = 0; i < w / 2; i++) {
                    uint v = *data++;
                    p[0] = pal16[v & 0xf];
                    p[1] = pal16[v >> 4];
                    p += 2;
                }
                if (w & 1) {
                    uint v = *data++;
                    p[0] = pal16[v & 0xf];
                }
                break;
            }
            case vp4_alpha: {
                uint16_t *p = dest;
                for (int i = 0; i < w / 2; i++) {
                    uint v = *data++;
                    if (v & 0xf) p[0] = pal16[v & 0xf];
                    if (v >> 4) p[1] = pal16[v >> 4];
                    p += 2;
                }
                if (w & 1) {
                    uint v = *data++;
                    if (v & 0xf) p[0] = pal16[v & 0xf];
                }
                break;
            }
            default:
                assert(false);
        }
    }
    if (repeat) {
        if (vp->entry.patch_handle == VPATCH_M_THERMM) w--;
        for (int i = 0; i < repeat * w; i++) {
            dest[w + i] = dest[i];
        }
    }
    return data - data0;
}

void __noinline new_frame_init_overlays_palette_and_wipe() {
    if (display_video_type >= FIRST_VIDEO_TYPE_WITH_OVERLAYS) {
        memset(vpatchlists->vpatch_next, 0, sizeof(vpatchlists->vpatch_next));
        memset(vpatchlists->vpatch_starters, 0, sizeof(vpatchlists->vpatch_starters));
        memset(vpatchlists->vpatch_doff, 0, sizeof(vpatchlists->vpatch_doff));
        vpatchlist_t *overlays = vpatchlists->overlays[display_overlay_index];
        for (int i = overlays->header.size - 1; i > 0; i--) {
            assert(overlays[i].entry.y < count_of(vpatchlists->vpatch_starters));
            vpatchlists->vpatch_next[i] = vpatchlists->vpatch_starters[overlays[i].entry.y];
            vpatchlists->vpatch_starters[overlays[i].entry.y] = i;
        }
        if (next_pal != -1) {
            static const uint8_t *playpal;
            static bool calculate_palettes;
            if (!playpal) {
                lumpindex_t l = W_GetNumForName("PLAYPAL");
                playpal = W_CacheLumpNum(l, PU_STATIC);
                calculate_palettes = W_LumpLength(l) == 768;
            }
            if (!calculate_palettes || !next_pal) {
                const uint8_t *doompalette = playpal + next_pal * 768;
                for (int i = 0; i < 256; i++) {
                    int r = *doompalette++;
                    int g = *doompalette++;
                    int b = *doompalette++;
                    if (usegamma) {
                        r = gammatable[usegamma - 1][r];
                        g = gammatable[usegamma - 1][g];
                        b = gammatable[usegamma - 1][b];
                    }
                    palette[i] = rgb888_to_st7789_be(r, g, b);
                }
            } else {
                int mul, r0, g0, b0;
                if (next_pal < 9) {
                    mul = next_pal * 65536 / 9;
                    r0 = 255; g0 = b0 = 0;
                } else if (next_pal < 13) {
                    mul = (next_pal - 8) * 65536 / 8;
                    r0 = 215; g0 = 186; b0 = 69;
                } else {
                    mul = 65536 / 8;
                    r0 = b0 = 0; g0 = 256;
                }
                const uint8_t *doompalette = playpal;
                for (int i = 0; i < 256; i++) {
                    int r = *doompalette++;
                    int g = *doompalette++;
                    int b = *doompalette++;
                    r += ((r0 - r) * mul) >> 16;
                    g += ((g0 - g) * mul) >> 16;
                    b += ((b0 - b) * mul) >> 16;
                    palette[i] = rgb888_to_st7789_be(r, g, b);
                }
            }
            next_pal = -1;
            assert(vpatch_type(stbar) == vp4_solid);
            for (int i = 0; i < NUM_SHARED_PALETTES; i++) {
                patch_t *patch = resolve_vpatch_handle(vpatch_for_shared_palette[i]);
                assert(vpatch_colorcount(patch) <= 16);
                assert(vpatch_has_shared_palette(patch));
                for (int j = 0; j < 16; j++) {
                    shared_pal[i][j] = palette[vpatch_palette(patch)[j]];
                }
            }
        }
        if (display_video_type == VIDEO_TYPE_WIPE) {
            if (wipe_min <= 200) {
                bool regular = display_overlay_index;
                int new_wipe_min = 200;
                for (int i = 0; i < SCREENWIDTH; i++) {
                    int v;
                    if (wipe_yoffsets_raw[i] < 0) {
                        if (regular) {
                            wipe_yoffsets_raw[i]++;
                        }
                        v = 0;
                    } else {
                        int dy = (wipe_yoffsets_raw[i] < 16) ? (1 + wipe_yoffsets_raw[i] + regular) / 2 : 4;
                        if (wipe_yoffsets_raw[i] + dy > 200) {
                            v = 200;
                        } else {
                            wipe_yoffsets_raw[i] += dy;
                            v = wipe_yoffsets_raw[i];
                        }
                    }
                    wipe_yoffsets[i] = v;
                    if (v < new_wipe_min) new_wipe_min = v;
                }
                assert(new_wipe_min >= wipe_min);
                wipe_min = new_wipe_min;
            }
        }
    }
}

void __no_inline_not_in_flash_func(new_frame_stuff)() {
    if (sem_available(&render_frame_ready)) {
        sem_acquire_blocking(&render_frame_ready);
        display_video_type = next_video_type;
        display_frame_index = next_frame_index;
        display_overlay_index = next_overlay_index;
#if !DEMO1_ONLY
        video_scroll = next_video_scroll;
#endif
        sem_release(&display_frame_freed);
    } else {
#if !DEMO1_ONLY
        video_scroll = NULL;
#endif
    }
    if (display_video_type != VIDEO_TYPE_SAVING) {
        new_frame_init_overlays_palette_and_wipe();
    }
}

static void lcd_render_and_flush_frame(void) {
    if (splash_active) {
        return;
    }

    new_frame_stuff();

#if PICO_ON_DEVICE
    st7789_set_window(0, 0, LCD_WIDTH - 1, LCD_HEIGHT - 1);
#endif

    for (int scanline = 0; scanline < LCD_HEIGHT; scanline++) {
        scanline_func fn = scanline_funcs[display_video_type];
        if (fn) {
            fn(line_buf, scanline);
        } else {
            memset(line_buf, 0, LCD_WIDTH * sizeof(uint16_t));
        }

        if (display_video_type >= FIRST_VIDEO_TYPE_WITH_OVERLAYS) {
            assert(scanline < (int)count_of(vpatchlists->vpatch_starters));
            int prev = 0;
            for (int vp = vpatchlists->vpatch_starters[scanline]; vp;) {
                int next = vpatchlists->vpatch_next[vp];
                while (vpatchlists->vpatch_next[prev] && vpatchlists->vpatch_next[prev] < vp) {
                    prev = vpatchlists->vpatch_next[prev];
                }
                assert(prev != vp);
                assert(vpatchlists->vpatch_next[prev] != vp);
                vpatchlists->vpatch_next[vp] = vpatchlists->vpatch_next[prev];
                vpatchlists->vpatch_next[prev] = vp;
                prev = vp;
                vp = next;
            }
            vpatchlist_t *overlays = vpatchlists->overlays[display_overlay_index];
            prev = 0;
            for (int vp = vpatchlists->vpatch_next[prev]; vp; vp = vpatchlists->vpatch_next[prev]) {
                patch_t *patch = resolve_vpatch_handle(overlays[vp].entry.patch_handle);
                int yoff = scanline - overlays[vp].entry.y;
                if (yoff < vpatch_height(patch)) {
                    vpatchlists->vpatch_doff[vp] = draw_vpatch(line_buf, patch, &overlays[vp],
                                                               vpatchlists->vpatch_doff[vp]);
                    prev = vp;
                } else {
                    vpatchlists->vpatch_next[prev] = vpatchlists->vpatch_next[vp];
                }
            }
        }

#if PICO_ON_DEVICE
        st7789_send_line(line_buf, LCD_WIDTH);
#endif
    }
}

static void core1() {
#if PICO_ON_DEVICE
    st7789_init_hw();
    splash_active = true;
    st7789_draw_loading_splash();
#endif
    sem_release(&core1_launch);
    while (true) {
        pd_core1_loop();
        lcd_render_and_flush_frame();
    }
}

void I_ShutdownGraphics(void) {}
void I_StartFrame(void) {}
void I_SetWindowTitle(const char *title) { (void)title; }
void I_SetPaletteNum(int doompalette) { next_pal = doompalette; }
void I_FinishUpdate(void) {}

void I_InitGraphics(void) {
    stbar = resolve_vpatch_handle(VPATCH_STBAR);
    sem_init(&render_frame_ready, 0, 2);
    sem_init(&display_frame_freed, 1, 2);
    sem_init(&core1_launch, 0, 1);
    pd_init();
    multicore_launch_core1(core1);
    sem_acquire_blocking(&core1_launch);
#if PICO_ON_DEVICE
    sleep_ms(LOADING_SPLASH_MS);
    splash_active = false;
#endif
#if USE_ZONE_FOR_MALLOC
    disallow_core1_malloc = true;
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

#endif
