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
//	DOOM graphics stuff for Pico (ST7789 320x240 SPI).
//

#if PICODOOM_RENDER_NEWHOPE
#include <stdio.h>
#include <string.h>
#include <limits.h>
#include <doom/r_data.h>
#include <doom/doomstat.h>
#include <doom/am_map.h>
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
#include "st7789.h"

extern void I_UpdateSound(void);
extern wipestate_t wipestate;
extern vpatchlists_t *vpatchlists;

static const patch_t *stbar;

volatile uint8_t interp_in_use = 0;
uint8_t *text_screen_data = NULL;

static boolean initialized = false;
boolean screenvisible = true;
boolean screensaver_mode = false;
isb_int8_t usegamma = 0;
unsigned int joywait = 0;

pixel_t *I_VideoBuffer;

uint8_t __aligned(4) frame_buffer[2][SCREENWIDTH * MAIN_VIEWHEIGHT];
static uint16_t palette_be[256];
static uint16_t shared_pal_be[NUM_SHARED_PALETTES][16];
static int8_t next_pal = 0;

static uint16_t line_be[ST7789_WIDTH];

semaphore_t render_frame_ready, display_frame_freed;
semaphore_t core1_launch;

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

static inline uint16_t rgb8_to_565_be(uint8_t r, uint8_t g, uint8_t b)
{
    uint16_t v = (uint16_t)(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
    return (uint16_t)((v >> 8) | (v << 8));
}

void I_ShutdownGraphics(void)
{
}

void I_StartFrame(void)
{
}

void I_SetWindowTitle(const char *title)
{
}

void I_SetPaletteNum(int doompalette)
{
    next_pal = (int8_t)doompalette;
}

static void log_video_snapshot(const char *tag)
{
    if (!vpatchlists) {
        printf("DBG: %s vpatchlists=NULL gs=%d am=%d\n", tag, (int)gamestate, (int)automapactive);
        fflush(stdout);
        return;
    }
    printf("DBG: %s gs=%d am=%d nvt=%d dvt=%d ws=%d wmin=%d nfi=%d dfi=%d noi=%d doi=%d fb=%d ov0=%d ov1=%d stbar=%p\n",
           tag,
           (int)gamestate,
           (int)automapactive,
           (int)next_video_type,
           (int)display_video_type,
           (int)wipestate,
           (int)wipe_min,
           (int)next_frame_index,
           (int)display_frame_index,
           (int)next_overlay_index,
           (int)display_overlay_index,
           (int)vpatchlists->framebuffer->header.count,
           (int)vpatchlists->overlays[0]->header.count,
           (int)vpatchlists->overlays[1]->header.count,
           (const void *)stbar);
    fflush(stdout);
}

void I_FinishUpdate(void)
{
    static uint8_t fu_snap_cnt = 0;
    if (fu_snap_cnt < 4) {
        log_video_snapshot("fu");
        fu_snap_cnt++;
    }
    if (sem_try_acquire(&render_frame_ready)) {
        display_video_type = next_video_type;
        display_frame_index = next_frame_index;
        display_overlay_index = next_overlay_index;
#if !DEMO1_ONLY
        video_scroll = next_video_scroll;
#endif
        if (sem_available(&display_frame_freed) == 0) {
            sem_release(&display_frame_freed);
        }
    }
}

static void update_palette_if_needed(void)
{
    if (next_pal < 0) return;

    static const uint8_t *playpal;
    static bool calculate_palettes;
    if (!playpal) {
        lumpindex_t l = W_GetNumForName("PLAYPAL");
        playpal = W_CacheLumpNum(l, PU_STATIC);
        calculate_palettes = (W_LumpLength(l) == 768);
    }

    int pal_idx = next_pal;
    if (!calculate_palettes || pal_idx == 0) {
        const uint8_t *doompalette = playpal + pal_idx * 768;
        for (int i = 0; i < 256; i++) {
            int r = *doompalette++;
            int g = *doompalette++;
            int b = *doompalette++;
            if (usegamma) {
                r = gammatable[usegamma - 1][r];
                g = gammatable[usegamma - 1][g];
                b = gammatable[usegamma - 1][b];
            }
            palette_be[i] = rgb8_to_565_be((uint8_t)r, (uint8_t)g, (uint8_t)b);
        }
    } else {
        int mul, r0, g0, b0;
        if (pal_idx < 9) {
            mul = pal_idx * 65536 / 9;
            r0 = 255; g0 = b0 = 0;
        } else if (pal_idx < 13) {
            mul = (pal_idx - 8) * 65536 / 8;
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
            if (r < 0) r = 0; else if (r > 255) r = 255;
            if (g < 0) g = 0; else if (g > 255) g = 255;
            if (b < 0) b = 0; else if (b > 255) b = 255;
            palette_be[i] = rgb8_to_565_be((uint8_t)r, (uint8_t)g, (uint8_t)b);
        }
    }

    next_pal = -1;
    if (stbar) {
        for (int i = 0; i < NUM_SHARED_PALETTES; i++) {
            patch_t *patch = resolve_vpatch_handle(vpatch_for_shared_palette[i]);
            if (patch && vpatch_colorcount(patch) <= 16 && vpatch_has_shared_palette(patch)) {
                for (int j = 0; j < 16; j++) {
                    shared_pal_be[i][j] = palette_be[vpatch_palette(patch)[j]];
                }
            }
        }
    }
}

static void render_st7789_frame(void)
{
    bool got_new = sem_try_acquire(&render_frame_ready);
    if (!got_new) {
        for (int attempt = 0; attempt < 5; attempt++) {
            if (sem_acquire_timeout_ms(&render_frame_ready, 1)) {
                got_new = true;
                break;
            }
            I_UpdateSound();
        }
    }
    if (got_new) {
        display_video_type = next_video_type;
        display_frame_index = next_frame_index;
        display_overlay_index = next_overlay_index;
#if !DEMO1_ONLY
        video_scroll = next_video_scroll;
#endif
    }

    update_palette_if_needed();

    uint8_t idx = display_frame_index & 1u;
    const uint8_t *fb0 = frame_buffer[idx];

    int max_y = MAIN_VIEWHEIGHT;
    if (max_y > ST7789_HEIGHT) {
        max_y = ST7789_HEIGHT;
    }

    int max_x = SCREENWIDTH;
    if (max_x > ST7789_WIDTH) {
        max_x = ST7789_WIDTH;
    }

    for (int y = 0; y < max_y; y++) {
        const uint8_t *src = fb0 + y * SCREENWIDTH;
        for (int x = 0; x < max_x; x++) {
            line_be[x] = palette_be[src[x]];
        }
        for (int x = max_x; x < ST7789_WIDTH; x++) {
            line_be[x] = 0;
        }
        st7789_draw_rgb565_region(0, y, ST7789_WIDTH, 1, line_be);
    }

    int st_h = SCREENHEIGHT - MAIN_VIEWHEIGHT;
    int used_bottom = max_y;
    if (st_h > 0 && max_y + st_h <= ST7789_HEIGHT) {
        const uint8_t *st_src = frame_buffer[idx ^ 1u] + (MAIN_VIEWHEIGHT - st_h) * SCREENWIDTH;
        static bool stbar_logged = false;
        if (!stbar_logged && got_new) {
            int nz0 = 0, nz1 = 0;
            const uint8_t *p0 = frame_buffer[0] + (MAIN_VIEWHEIGHT - st_h) * SCREENWIDTH;
            const uint8_t *p1 = frame_buffer[1] + (MAIN_VIEWHEIGHT - st_h) * SCREENWIDTH;
            for (int k = 0; k < st_h * SCREENWIDTH; k++) {
                if (p0[k]) nz0++;
                if (p1[k]) nz1++;
            }
            printf("DBG: stbar st_h=%d idx=%d nz0=%d nz1=%d\n", st_h, (int)idx, nz0, nz1);
            log_video_snapshot("st");
            stbar_logged = true;
        }
        for (int row = 0; row < st_h; row++) {
            const uint8_t *src = st_src + row * SCREENWIDTH;
            for (int x = 0; x < max_x; x++) {
                line_be[x] = palette_be[src[x]];
            }
            for (int x = max_x; x < ST7789_WIDTH; x++) {
                line_be[x] = 0;
            }
            st7789_draw_rgb565_region(0, max_y + row, ST7789_WIDTH, 1, line_be);
        }
        used_bottom = max_y + st_h;
    }

    memset(line_be, 0, sizeof(line_be));
    for (int y = used_bottom; y < ST7789_HEIGHT; y++) {
        st7789_draw_rgb565_region(0, y, ST7789_WIDTH, 1, line_be);
    }

    if (got_new && sem_available(&display_frame_freed) == 0) {
        sem_release(&display_frame_freed);
    }
}

static void core1(void)
{
    sem_release(&core1_launch);
    while (true) {
        pd_core1_loop();
        if (initialized) {
            render_st7789_frame();
        }
        tight_loop_contents();
    }
}

void I_InitGraphics(void)
{
    st7789_init();
    st7789_show_loading();

    stbar = resolve_vpatch_handle(VPATCH_STBAR);
    sem_init(&render_frame_ready, 0, 2);
    sem_init(&display_frame_freed, 1, 2);
    sem_init(&core1_launch, 0, 1);
    pd_init();
    multicore_launch_core1(core1);
    sem_acquire_blocking(&core1_launch);
#if USE_ZONE_FOR_MALLOC
    disallow_core1_malloc = true;
#endif
    initialized = true;
}

void I_BindVideoVariables(void)
{
}

void I_StartTic(void)
{
    if (!initialized)
    {
        return;
    }

    I_GetEvent();
}

void I_UpdateNoBlit(void)
{
}

int I_GetPaletteIndex(int r, int g, int b)
{
    return 0;
}

#if !NO_USE_ENDDOOM
void I_Endoom(byte *endoom_data)
{
    (void)endoom_data;
}
#endif

void I_GraphicsCheckCommandLine(void)
{
}

void I_CheckIsScreensaver(void)
{
}

void I_DisplayFPSDots(boolean dots_on)
{
}
#endif
