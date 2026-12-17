/*
 * Copyright (c) 20222 Graham Sanderson
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

// This is a rationalization of pd_render into something which does the sort on insert, but without all the memory
// chicanery we'll need from the final version

#include "picodoom.h"
#include "pico/sem.h"
#include "pico/time.h"
#include "hardware/gpio.h"
#include "pico/divider.h"
#include "image_decoder.h"
#include <set>
extern "C" {
#include "doom/d_main.h"
#include "doom/r_data.h"
#include "doom/r_sky.h"
#include "doom/r_things.h"
#include "doom/m_menu.h"
#include "doom/doomstat.h"
#include "doom/am_map.h"
#include "doom/m_menu.h"
#include "doom/st_stuff.h"
#include "doom/wi_stuff.h"
#include "doom/hu_stuff.h"
#include "doom/f_wipe.h"
#include "doom/f_finale.h"
#include "v_video.h"
#include "i_video.h"
}
// todo compare with and without
#define USE_XIPCPY 0
#if PICO_ON_DEVICE
#define USE_CORE1_FOR_FLATS 1
#endif
#define USE_CORE1_FOR_REGULAR 1
#ifdef PICO_SPINLOCK_ID_OS2
#define RENDER_SPIN_LOCK PICO_SPINLOCK_ID_OS2
#else
#define RENDER_SPIN_LOCK 15
#endif
//#define DEBUG_DECODER 1
//#define DEBUG_DECODER_BUFFERS 1
//#define DEBUG_COMPOSITE 1
// we wake up core1 during rendering whole rendering part of game loop.. during
// this time it can do sound updates (since the main core is clearly not)
semaphore_t core1_wake, core0_done, core1_done;

#if USE_CORE1_FOR_FLATS
semaphore_t core1_do_flats;
int16_t core1_fr_list;
#endif
#if USE_CORE1_FOR_REGULAR
semaphore_t core1_do_regular;
#endif
pre_wipe_state_t pre_wipe_state;
static int16_t sub_gamestate;
// todo look at using scratch RAM for local linked lists/buffers (we sort of have this with stack)

CU_REGISTER_DEBUG_PINS(flat_decode, patch_decode, full_render, render_thing, render_flat, start_end)
extern uint8_t restart_song_state;

//CU_SELECT_DEBUG_PINS(patch_decode)
//CU_SELECT_DEBUG_PINS(render_thing)
//CU_SELECT_DEBUG_PINS(full_render)
//CU_SELECT_DEBUG_PINS(start_end)

#if !PICO_ON_DEVICE
#include "../whd_gen/statsomizer.h"

std::set<int> textures, patches;
statsomizer tex_count("texcount"), patch_count("patchcount");
statsomizer patch_decoder_size("patch decoder size");
#endif

#if PICO_ON_DEVICE

#include "hardware/interp.h"

#endif

extern "C" {
#include "doomtype.h"
#include "doom/r_local.h"
#include "i_system.h"
#include "w_wad.h"
#include "z_zone.h"
#include "doom/r_plane.h"
void I_UpdateSound(void);
}
void draw_cast_sprite(int sprite_lump);
#pragma GCC push_options
#if PICO_ON_DEVICE
#pragma GCC optimize("O3")
#endif

wipestate_t wipestate;
static uint8_t post_wipecount;
static uint32_t dbg_add_col_calls;
static uint32_t dbg_add_plane_calls;
static uint32_t dbg_wipe_skip3_ticks;
static volatile uint32_t dbg_stage_marker;
static volatile uint32_t dbg_c1_stage_marker;
static volatile int dbg_last_flat_picnum = -1;
static volatile int dbg_last_patch_num = -1;
static volatile int dbg_last_tex_num = -1;
static volatile int dbg_last_fd_num = -1;
static volatile uint32_t dbg_last_move_ms;

extern int pd_frame;
static uint8_t render_frame_index;
static int16_t render_col_count;

static void pd_mark(uint32_t stg) {
    dbg_stage_marker = stg;
    if (get_core_num()) {
        dbg_c1_stage_marker = stg;
    }
#if PICO_ON_DEVICE
    dbg_last_move_ms = to_ms_since_boot(get_absolute_time());
#endif
}

static void pd_watchdog_poll(const char *ctx) {
#if PICO_ON_DEVICE
    static uint32_t last_report_ms;
    static uint32_t last_seen_stg;
    static int last_seen_pd;
    uint32_t now = to_ms_since_boot(get_absolute_time());
    if (dbg_stage_marker != last_seen_stg || pd_frame != last_seen_pd) {
        last_seen_stg = dbg_stage_marker;
        last_seen_pd = pd_frame;
        last_report_ms = now;
        return;
    }
    if ((uint32_t)(now - last_report_ms) >= 1000u) {
        last_report_ms = now;
        printf("STALL: ctx=%s pd=%d gs=%d stg=%lu c1=%lu pic=%d pat=%d tex=%d fd=%d rfi=%u cols=%d wipe=%d\n",
               ctx,
               pd_frame,
               (int)gamestate,
               (unsigned long)dbg_stage_marker,
               (unsigned long)dbg_c1_stage_marker,
               dbg_last_flat_picnum,
               dbg_last_patch_num,
               dbg_last_tex_num,
               dbg_last_fd_num,
               (unsigned)render_frame_index,
               (int)render_col_count,
               (int)wipestate);
        fflush(stdout);
    }
#else
    (void)ctx;
#endif
}

// todo these are only needed temporarily, so stack or "tmp buffer"
static uint16_t flat_decoder_buf[WHD_FLAT_DECODER_MAX_SIZE];
static uint8_t flat_decoder_tmp[WHD_FLAT_DECODER_MAX_SIZE];
#define PATCH_DECODER_HASH_SIZE 128
static_assert(__builtin_popcount(PATCH_DECODER_HASH_SIZE)==1, "");
static int16_t patch_hash_offsets[PATCH_DECODER_HASH_SIZE];
#define PATCH_DECODER_CIRCULAR_BUFFER_SIZE (2048-256)
static uint16_t patch_decoder_circular_buf[PATCH_DECODER_CIRCULAR_BUFFER_SIZE];
static uint16_t patch_decoder_circular_buf_write_pos;
static uint16_t patch_decoder_circular_buf_write_limit;
// this is used when decoding decoders, but also as a cache for up to 4 decoder tables (each of which are 256 bytes big)
static uint8_t patch_decoder_tmp[256 * WHD_MAX_COL_UNIQUE_PATCHES];
// which patch decoder table (or 0 if none) is stored in each of the 256 byte areas in patch_decoder_tmp
static uint16_t patch_decoder_tmp_table_patch_numbers[WHD_MAX_COL_UNIQUE_PATCHES];
// in case we max out columns during regular rendering, we will be left with gaps in the screen
// so we keep a bit set for each 4 columns (no harm in clearing columns a word wide)
static uint32_t not_fully_covered_cols[(SCREENWIDTH/4 + 31)/32];
static uint8_t not_fully_covered_yl, not_fully_covered_yh;
static int16_t fd_heads[MAX_FRAME_DRAWABLES]; // frame drawable linked lists
vpatchlists_t *vpatchlists;
int16_t visplane_heads[MAXVISPLANES];
int8_t flatnum_next[MAXVISPLANES];

#if USE_XIPCPY
#define FLAT_SOURCE_Z_SIZE 2400
static uint32_t flat_sourcez[FLAT_SOURCE_Z_SIZE/4];
#endif

#define xcolormaps colormaps

#define FUZZTABLE        50
#define FUZZOFF    (SCREENWIDTH)

const int16_t fuzzoffset[FUZZTABLE] =
        {
                FUZZOFF, -FUZZOFF, FUZZOFF, -FUZZOFF, FUZZOFF, FUZZOFF, -FUZZOFF,
                FUZZOFF, FUZZOFF, -FUZZOFF, FUZZOFF, FUZZOFF, FUZZOFF, -FUZZOFF,
                FUZZOFF, FUZZOFF, FUZZOFF, -FUZZOFF, -FUZZOFF, -FUZZOFF, -FUZZOFF,
                FUZZOFF, -FUZZOFF, -FUZZOFF, FUZZOFF, FUZZOFF, FUZZOFF, FUZZOFF, -FUZZOFF,
                FUZZOFF, -FUZZOFF, FUZZOFF, FUZZOFF, -FUZZOFF, -FUZZOFF, FUZZOFF,
                FUZZOFF, -FUZZOFF, -FUZZOFF, -FUZZOFF, -FUZZOFF, FUZZOFF, FUZZOFF,
                FUZZOFF, FUZZOFF, -FUZZOFF, FUZZOFF, FUZZOFF, -FUZZOFF, FUZZOFF
        };

#include <algorithm>

#if PICO_ON_DEVICE
//extern fixed_t FastFixedMul(fixed_t a, fixed_t b);
#define FastFixedMul FixedMulInline
#else
#define FastFixedMul FixedMul
#endif

#define USE_INTERP PICO_ON_DEVICE
#if USE_INTERP
#define span_interp interp1_hw
#endif

#if !PICO_ON_DEVICE
#define DUMP_SORTING 1
#endif
// seems to work
typedef unsigned int uint;

int pd_frame;
int pd_flag;
fixed_t pd_scale;

extern uint8_t __aligned(4) frame_buffer[2][SCREENWIDTH * MAIN_VIEWHEIGHT];
static uint8_t __aligned(4) visplane_bit[(SCREENWIDTH / 8) * MAIN_VIEWHEIGHT]; // this is also used for patch decoding in core1 (since flats are done by then)
static int8_t flatnum_first[256];

static uint8_t *render_frame_buffer;
static uint8_t render_overlay_index;

static_assert(NO_USE_DC_COLORMAP, "");
static_assert(USE_ROWAD, ""); // don't want things moving!

#define SHOW_COLUMN_STATS 0
#define SHOW_COSTLY_DATA_STATS 0

// we always want to collapse range of iscale and dda
#define SHIFT 7
#define DOWN_SHIFT(x) ((x) >> SHIFT) // only used for texturemid
#define MINI (-512*65536)
#define MAXI (512*65536-1 - (1 << SHIFT))
#define TEXTUREMID_PLANE (DOWN_SHIFT(MAXI)+1)
static_assert(TEXTUREMID_PLANE == 0x3ffff, "");

#define UP_SHIFT(x) ((x) << SHIFT) // only used for texturemid
#define CLAMP(x) (((x)<<13)>>13)

#define DDA_MIN 0
#define DDA_SHIFT 0
#define DDA_DOWN_SHIFT(x) ((x)>>DDA_SHIFT)
// note max is slightly over this, but the texture is likely unintelligable at this point anyway
#define DDA_MAX 0xfffff
#define DDA_CLAMP(x) (((uint)((x)<<12))>>12)
#define DDA_UP_SHIFT(x) ((x) << DDA_SHIFT)

bool next_frame_pause;

int pd_dump_frame = -1;

struct pd_column {
#if PD_COLUMN_DEBUG
    pd_column_type type;
#endif
    int16_t next;
    uint8_t yl;
    uint8_t yh;

    uint32_t scale: 24; // ? 22 + yh = 29
    uint8_t colormap_index: 5;

    uint8_t col_hi: 3;
    uint32_t col_lo: 5;

    int32_t texturemid: 19; // 0x7ffff for flat

    union {
        uint8_t plane;
        uint8_t fd_num;
        uint8_t x;
    };
};

#define TO_COL_HI(c) ((c)>>5)
#define TO_COL_LO(c) ((c)&0x1f)
#define FROM_COL_HI_LO(h,l) (((h)<<5)|(l))

struct __packed __aligned(2) flat_run {
    int16_t next;
    uint32_t x_start: 12;
    uint32_t x_end: 12;
    uint32_t y: 8;
};

static_assert(sizeof(flat_run) == 6, "");
static_assert(sizeof(pd_column) == 12, "");
static_assert(sizeof(pd_column) == sizeof(flat_run) * 2, ""); // we pack two into the space of the other

static __aligned(4) int16_t column_heads[SCREENWIDTH * 2];
#define fuzzy_column_heads (&column_heads[SCREENWIDTH])

static void SafeUpdateSound() {
    uint32_t prev_stg = dbg_stage_marker;
    pd_mark(prev_stg * 10u + 1u);
    boolean save = false;
    if (get_core_num()) {
        save = interp_in_use;
        // setting this causes the scanline code to save/restore the interp settings
        interp_in_use = true;
    }
    I_UpdateSound();
    if (get_core_num()) {
        interp_in_use = save;
    }
    pd_mark(prev_stg);
}

static bool column_is_psprite(const pd_column &c) {
    return c.scale == 0;
}

static bool column_is_nil(const pd_column &c) {
    return c.yl > c.yh || c.yh == 255;
}

const char *type_name(pd_column column) {
#if PD_COLUMN_DEBUG
    switch (column.type) {
        case PDCOL_MASKED:
            if (column_is_fuzzy(column)) return "fuzz";
            if (column_is_psprite(column)) return "player";
            return "masked";
        case PDCOL_BOTTOM:
            return "bottom";
        case PDCOL_CEILING:
            return "ceiling";
        case PDCOL_FLOOR:
            return "floor";
        case PDCOL_MID:
            return "mid";
        case PDCOL_SKY:
            return "sky";
        case PDCOL_TOP:
            return "top";
        default:
            return "<unknown>";
    }
#else
    if (column_is_psprite(column)) {
        return "player";
    }
    return "";
#endif
}

#if !PICO_RP2350
#define RENDER_COL_MAX 3600
#else
#define RENDER_COL_MAX 7200
#endif
static uint8_t __aligned(4) list_buffer[RENDER_COL_MAX * sizeof(pd_column) + 64*64]; // extra 64*64 is for one flat
static uint8_t *last_list_buffer_limit = list_buffer + sizeof(list_buffer);
#define MAX_CACHED_FLATS (sizeof(list_buffer) / 4096)
static uint8_t cached_flat_picnum[MAX_CACHED_FLATS];
static uint8_t cached_flat_slots;
static uint8_t *cached_flat0;
#define render_cols ((pd_column *)list_buffer)
#define flat_runs ((flat_run *)list_buffer)
static int16_t render_col_free;

static int16_t alloc_pd_column(int x) {
    if (render_col_free < 0) {
        if (render_col_count == RENDER_COL_MAX) {
            assert(x>=0 && x<SCREENWIDTH);
            not_fully_covered_cols[x/(4*32)] |= 1u << ((x/4)&31);
            return -1;
        }
        render_col_free = render_col_count++;
        render_cols[render_col_free].next = -1;
    }
    int16_t rc = render_col_free;
    render_col_free = render_cols[rc].next;
    render_cols[rc].next = -1;
    return rc;
}

static void free_pd_column(int16_t rc_index) {
    assert(rc_index >= 0);
    render_cols[rc_index].next = render_col_free;
    render_col_free = rc_index;
}

#if DUMP_SORTING

const char *column_desc(int index) {
    static char buf[128];
    pd_column &pd = render_cols[index];
    sprintf(buf, "%d %s %d->%d at %08x", index, type_name(pd), pd.yl, pd.yh, pd.scale);
    return buf;
}

static void dump_column_list(int x, const char *prefix, int i) {
    printf("%d: %s:\n", x, prefix);
    int last = -1;
    bool bad = false;
    for (; i != -1; i = render_cols[i].next) {
        printf("    %s\n", column_desc(i));
        if (render_cols[i].yl <= last) {
            bad = true;
        }
        last = render_cols[i].yh;
    }
    if (bad && x < SCREENWIDTH) {
        printf("oops\n");
    }
}

static void dump_column(int x, const char *prefix) {
    dump_column_list(x, prefix, column_heads[x]);
}

#endif

static void push_down_x_guts(int x, int16_t new_index) {
    int16_t *prev_existing_ptr = &column_heads[x];
    int16_t existing_index = *prev_existing_ptr;
    do {
        assert(existing_index == *prev_existing_ptr);

        pd_column &new_col = render_cols[new_index];
        assert(!column_is_nil(new_col));

        while (existing_index >= 0 && new_col.yl > render_cols[existing_index].yh) {
            prev_existing_ptr = &render_cols[existing_index].next;
            existing_index = *prev_existing_ptr;
        }
        if (existing_index < 0) {
            assert(*prev_existing_ptr == -1);
            *prev_existing_ptr = new_index;
            break;
        }

        pd_column &existing_col = render_cols[existing_index];
        assert(!column_is_nil(existing_col));

        if (new_col.yh < existing_col.yl) {
            *prev_existing_ptr = new_index;
            new_index = new_col.next;
            new_col.next = existing_index;
            if (new_index < 0) break;
            prev_existing_ptr = &new_col.next;
            *prev_existing_ptr = existing_index;
            continue;
        }
        assert(existing_col.yl <= new_col.yh);
        if (new_col.scale < existing_col.scale) {
            const auto &cf = new_col;
            auto &cb = existing_col;

            if (cf.yl <= cb.yl) {
                if (cf.yh >= cb.yh) {
                    *prev_existing_ptr = existing_col.next;
                    free_pd_column(existing_index);
                    existing_index = *prev_existing_ptr;
                } else {
                    cb.yl = cf.yh + 1;
                    assert(cb.yl <= cb.yh);
                    *prev_existing_ptr = new_index;
                    new_index = new_col.next;
                    new_col.next = existing_index;
                    if (new_index < 0) break;
                    prev_existing_ptr = &new_col.next;
                    *prev_existing_ptr = existing_index;
                }
            } else {
                if (cf.yh >= cb.yh) {
                    cb.yh = cf.yl - 1;
                    prev_existing_ptr = &existing_col.next;
                    existing_index = *prev_existing_ptr;
                } else {
                    int16_t extra_index = alloc_pd_column(x);
                    if (extra_index >= 0) {
                        render_cols[extra_index] = cb;
                        render_cols[extra_index].yl = cf.yh + 1;

                        cb.yh = cf.yl - 1;

                        render_cols[extra_index].next = existing_col.next;
                        existing_col.next = new_index;
                        new_index = new_col.next;
                        new_col.next = extra_index;

                        if (new_index < 0) break;
                        prev_existing_ptr = &new_col.next;
                        existing_index = extra_index;
                    } else {
                        cb.yh = cf.yl - 1;

                        new_index = new_col.next;
                        new_col.next = extra_index;

                        if (new_index < 0) break;

                        prev_existing_ptr = &existing_col.next;
                        existing_index = *prev_existing_ptr;
                    }
                }
            }
        } else {
            const auto &cf = existing_col;
            auto &cb = new_col;
            if (cf.yl <= cb.yl) {
                if (cf.yh >= cb.yh) {
                    int16_t to_free_index = new_index;
                    new_index = new_col.next;
                    free_pd_column(to_free_index);
                    if (new_index < 0) break;
                } else {
                    cb.yl = cf.yh + 1;
                    assert(cb.yl <= cb.yh);
                    prev_existing_ptr = &existing_col.next;
                    existing_index = *prev_existing_ptr;
                }
            } else {
                if (cf.yh >= cb.yh) {
                    cb.yh = cf.yl - 1;
                    *prev_existing_ptr = new_index;
                    new_index = new_col.next;
                    new_col.next = existing_index;
                    if (new_index < 0) break;
                    prev_existing_ptr = &new_col.next;
                    *prev_existing_ptr = existing_index;
                } else {
                    int16_t extra_index = alloc_pd_column(x);
                    if (extra_index >= 0) {
                        render_cols[extra_index] = cb;
                        render_cols[extra_index].yl = cf.yh + 1;

                        cb.yh = cf.yl - 1;

                        *prev_existing_ptr = new_index;
                        render_cols[extra_index].next = new_col.next;
                        new_col.next = existing_index;
                        new_index = extra_index;

                        prev_existing_ptr = &existing_col.next;
                        existing_index = *prev_existing_ptr;
                    } else {
                        cb.yh = cf.yl - 1;
                        *prev_existing_ptr = new_index;
                        new_index = new_col.next;
                        new_col.next = existing_index;
                        if (new_index < 0) break;
                        prev_existing_ptr = &new_col.next;
                        *prev_existing_ptr = existing_index;
                    }
                }
            }
        }
    } while (true);
}

static void push_down_x_fuzzy(int x, int16_t new_index) {
    int16_t existing_index = column_heads[x];
    do {
        pd_column &new_col = render_cols[new_index];
        assert(!column_is_nil(new_col));

        while (existing_index >= 0 && new_col.yl > render_cols[existing_index].yh) {
            existing_index = render_cols[existing_index].next;
        }
        if (existing_index < 0) {
            break;
        }

        pd_column &existing_col = render_cols[existing_index];
        assert(!column_is_nil(existing_col));

        if (new_col.yh < existing_col.yl) {
            int16_t tmp = new_index;
            new_index = new_col.next;
            new_col.next = fuzzy_column_heads[x];
            fuzzy_column_heads[x] = tmp;
            if (new_index < 0) break;
            continue;
        }
        assert(existing_col.yl <= new_col.yh);
        if (new_col.scale < existing_col.scale) {
            const auto &cf = new_col;
            auto &cb = existing_col;

            if (cf.yl <= cb.yl) {
                if (cf.yh >= cb.yh) {
                    existing_index = existing_col.next;
                } else {
                    int16_t tmp = new_index;
                    new_index = new_col.next;
                    new_col.next = fuzzy_column_heads[x];
                    fuzzy_column_heads[x] = tmp;
                    if (new_index < 0) break;
                }
            } else {
                if (cf.yh >= cb.yh) {
                    existing_index = existing_col.next;
                } else {
                    int16_t tmp = new_index;
                    new_index = new_col.next;
                    new_col.next = fuzzy_column_heads[x];
                    fuzzy_column_heads[x] = tmp;
                    if (new_index < 0) break;
                }
            }
        } else {
            const auto &cf = existing_col;
            auto &cb = new_col;
            if (cf.yl <= cb.yl) {
                if (cf.yh >= cb.yh) {
                    int16_t to_free_index = new_index;
                    new_index = new_col.next;
                    free_pd_column(to_free_index);
                    if (new_index < 0) break;
                } else {
                    cb.yl = cf.yh + 1;
                    assert(cb.yl <= cb.yh);
                    existing_index = existing_col.next;
                }
            } else {
                if (cf.yh >= cb.yh) {
                    cb.yh = cf.yl - 1;
                    int16_t tmp = new_index;
                    new_index = new_col.next;
                    new_col.next = fuzzy_column_heads[x];
                    fuzzy_column_heads[x] = tmp;
                    if (new_index < 0) break;
                } else {
                    int16_t extra_index = alloc_pd_column(x);
                    if (extra_index >= 0) {
                        render_cols[extra_index] = cb;
                        render_cols[extra_index].yl = cf.yh + 1;

                        cb.yh = cf.yl - 1;

                        render_cols[extra_index].next = new_col.next;
                        new_col.next = fuzzy_column_heads[x];
                        fuzzy_column_heads[x] = new_index;
                        new_index = extra_index;

                        existing_index = existing_col.next;
                    } else {
                        cb.yh = cf.yl - 1;
                        int16_t tmp = new_index;
                        new_index = new_col.next;
                        new_col.next = fuzzy_column_heads[x];
                        fuzzy_column_heads[x] = tmp;
                        if (new_index < 0) break;
                    }
                }
            }
        }
    } while (true);
    if (new_index >= 0) {
        int tmp = new_index;
        while (render_cols[tmp].next >= 0) tmp = render_cols[tmp].next;
        render_cols[tmp].next = fuzzy_column_heads[x];
        fuzzy_column_heads[x] = new_index;
    }
}

static void push_down_x(int x, int new_index) {
#if PICO_ON_DEVICE
#endif
    push_down_x_guts(x, new_index);
#if PICO_ON_DEVICE
#endif
}

void pd_begin_frame() {
    DEBUG_PINS_SET(start_end, 1);
    pd_mark(1);
    render_frame_buffer = nullptr;
    pd_mark(2);
    sem_release(&core1_wake);
    pd_mark(3);

    reset_framedrawables();
    pd_mark(4);
#if !PICO_ON_DEVICE
    textures.clear();
    patches.clear();
#endif
    memset(column_heads, -1, sizeof(column_heads));
    memset(visplane_bit, 0, sizeof(visplane_bit));
    for(uint i=0;i<count_of(not_fully_covered_cols);i++) not_fully_covered_cols[i] = 0;
    not_fully_covered_yl = 0;
    not_fully_covered_yh = MAIN_VIEWHEIGHT - 1;
    render_col_count = 0;
    render_col_free = -1;
    dbg_add_col_calls = 0;
    dbg_add_plane_calls = 0;
    pd_frame++;
    pd_mark(5);
    DEBUG_PINS_CLR(start_end, 1);
}

static void interp_init() {
#if USE_INTERP
    pd_mark(310);
    interp_config c = interp_default_config();

    c = interp_default_config();
    interp_config_set_add_raw(&c, true);
    interp_config_set_shift(&c, 4);
    interp_config_set_mask(&c, 6, 11);
    interp_set_config(span_interp, 0, &c);

    c = interp_default_config();
    interp_config_set_cross_input(&c, true);
    interp_config_set_shift(&c, 26);
    interp_config_set_mask(&c, 0, 5);
    interp_set_config(span_interp, 1, &c);
    pd_mark(311);
#endif
}

void pd_init() {
    pd_mark(100);
    sem_init(&core1_wake, 0, 1);
    sem_init(&core0_done, 0, 1);
    sem_init(&core1_done, 0, 1);
#if PICO_ON_DEVICE
    static_assert(sizeof(vpatchlists_t) < 0xc00, "");
#if !PICO_RP2350
    vpatchlists = (vpatchlists_t *)(USBCTRL_DPRAM_BASE + 0x400);
#else
    static_assert(SRAM_SCRATCH_X_BASE - 0xc00 >= SHORTPTR_BASE + 0x4000, "");
    vpatchlists = (vpatchlists_t *)(SRAM_SCRATCH_X_BASE - 0xc00);
#endif
#else
    vpatchlists = (vpatchlists_t*)malloc(sizeof(vpatchlists_t));
#endif
    vpatchlists->framebuffer->header.max = count_of(vpatchlists->framebuffer);
    vpatchlists->overlays[0]->header.max = vpatchlists->overlays[1]->header.max = count_of(vpatchlists->overlays[0]);
#if USE_CORE1_FOR_FLATS
    sem_init(&core1_do_flats, 0, 1);
#endif
#if USE_CORE1_FOR_REGULAR
    sem_init(&core1_do_regular, 0, 1);
#endif
    memset(patch_hash_offsets, -1, sizeof(patch_hash_offsets));
    patch_decoder_circular_buf_write_limit = PATCH_DECODER_CIRCULAR_BUFFER_SIZE;
    pd_mark(101);
}

void pd_add_span() {
    pd_mark(320);
}

#define FORCE_ISCALE 1

void pd_add_column(pd_column_type type) {
    pd_mark(330);
    dbg_add_col_calls++;
    int count = dc_yh - dc_yl;
    if (count < 0)
        return;

    fixed_t iscale;
#if FORCE_ISCALE
    if (true || type != PDCOL_SKY) {
        iscale = hw_divider_u32_quotient_inlined(0xffffffff, pd_scale);
    } else {
        iscale = 0x7fffffff;
    }
#else
    iscale = dc_iscale;
#endif
    if (iscale < DDA_MIN) {
        I_Error("dc_iscale %d\n", iscale);
    }
    if (iscale > DDA_MAX) {
        iscale = DDA_MAX;
    }
    fixed_t texturemid = dc_texturemid;
    if (texturemid < MINI) texturemid = MINI;
    if (texturemid > MAXI) texturemid = MAXI;

    int rc_index = alloc_pd_column(dc_x);
    if (rc_index < 0) return;
    render_cols[rc_index].yl = dc_yl;
    render_cols[rc_index].yh = dc_yh;
    assert(render_cols[rc_index].yl >= 0 && render_cols[rc_index].yl < MAIN_VIEWHEIGHT && render_cols[rc_index].yh >= 0 && render_cols[rc_index].yh < MAIN_VIEWHEIGHT);
    assert(!(pd_flag & 2));
    render_cols[rc_index].scale = pd_flag & 2 ? 0 : iscale;
    render_cols[rc_index].colormap_index = dc_colormap_index;
    render_cols[rc_index].next = -1;
    render_cols[rc_index].texturemid = DOWN_SHIFT(texturemid);

    render_cols[rc_index].fd_num = dc_source.fd_num;
    render_cols[rc_index].col_hi = TO_COL_HI(dc_source.col);
    render_cols[rc_index].col_lo = TO_COL_LO(dc_source.col);
#if !PICO_ON_DEVICE
    if (dc_source.real_id < 0) {
        patches.insert(-dc_source.real_id);
    } else {
        assert(dc_source.real_id < numtextures);
        textures.insert(dc_source.real_id);
    }
#endif
    push_down_x(dc_x, rc_index);
    pd_mark(331);
}

void pd_add_masked_columns(uint8_t *ys, int seg_count) {
    pd_mark(340);
    dbg_add_col_calls++;
    fixed_t iscale;
#if FORCE_ISCALE
    iscale = hw_divider_u32_quotient_inlined(0xffffffff, pd_scale);
#else
    iscale = dc_iscale;
#endif
    if (iscale < DDA_MIN) {
        I_Error("dc_iscale %d\n", iscale);
    }
    if (iscale > DDA_MAX) {
        iscale = DDA_MAX;
    }

    int rc_index = alloc_pd_column(dc_x);
    if (rc_index < 0) return;
    render_cols[rc_index].yl = ys[0];
    render_cols[rc_index].yh = ys[1];
    assert(render_cols[rc_index].yl >= 0 && render_cols[rc_index].yl < MAIN_VIEWHEIGHT && render_cols[rc_index].yh >= 0 && render_cols[rc_index].yh < MAIN_VIEWHEIGHT);

    assert(ys[1] >= ys[0]);
    render_cols[rc_index].scale = pd_flag & 2 ? 0 : iscale;
    render_cols[rc_index].colormap_index = dc_colormap_index;

    render_cols[rc_index].fd_num = dc_source.fd_num;
    render_cols[rc_index].col_hi = TO_COL_HI(dc_source.col);
    render_cols[rc_index].col_lo = TO_COL_LO(dc_source.col);
#if !PICO_ON_DEVICE
    if (dc_source.real_id < 0) {
        patches.insert(-dc_source.real_id);
    } else {
        assert(dc_source.real_id < numtextures);
        textures.insert(dc_source.real_id);
    }
#endif
    fixed_t texturemid = dc_texturemid - (ys[2] << FRACBITS);
    if (texturemid < MINI) texturemid = MINI;
    if (texturemid > MAXI) texturemid = MAXI;
    render_cols[rc_index].texturemid = DOWN_SHIFT(texturemid);
    int first_index = rc_index;
    for (int i = 1; i < seg_count; i++) {
        int new_rc_index = alloc_pd_column(dc_x);
        if (new_rc_index < 0) break;
        render_cols[new_rc_index] = render_cols[rc_index];
        render_cols[rc_index].next = new_rc_index;
        rc_index = new_rc_index;
        assert(ys[i * 3 + 1] >= ys[i * 3]);
        render_cols[rc_index].yl = ys[i * 3];
        render_cols[rc_index].yh = ys[i * 3 + 1];
        assert(render_cols[rc_index].yl >= 0 && render_cols[rc_index].yl < MAIN_VIEWHEIGHT && render_cols[rc_index].yh >= 0 && render_cols[rc_index].yh < MAIN_VIEWHEIGHT);
        texturemid = dc_texturemid - (ys[i*3 + 2] << FRACBITS);
        if (texturemid < MINI) texturemid = MINI;
        if (texturemid > MAXI) texturemid = MAXI;
        render_cols[rc_index].texturemid = DOWN_SHIFT(texturemid);
    }
    render_cols[rc_index].next = -1;
    if (dc_colormap_index < 0) {
        push_down_x_fuzzy(dc_x, first_index);
    } else {
        push_down_x(dc_x, first_index);
    }
    pd_mark(341);
}

static int lightlevel(int visplane) {
    int light = (visplanes[visplane].lightlevel >> LIGHTSEGSHIFT) + extralight;
    if (light >= LIGHTLEVELS)
        light = LIGHTLEVELS - 1;
    if (light < 0)
        light = 0;
    return light;
}

void pd_add_plane_column(int x, int yl, int yh, fixed_t scale, int floor, int fd_num) {
    pd_mark(350);
    dbg_add_plane_calls++;
    int rc_index = alloc_pd_column(x);
    if (rc_index < 0) return;
    int iscale = hw_divider_u32_quotient_inlined(0xffffffff, pd_scale);
    if (yh < yl) {
        return;
    }
    render_cols[rc_index].yl = yl;
    render_cols[rc_index].yh = yh;
    assert(render_cols[rc_index].yl >= 0 && render_cols[rc_index].yl < MAIN_VIEWHEIGHT && render_cols[rc_index].yh >= 0 && render_cols[rc_index].yh < MAIN_VIEWHEIGHT);
    render_cols[rc_index].scale = pd_flag & 2 ? 0 : iscale;
    render_cols[rc_index].colormap_index = dc_colormap_index;
    render_cols[rc_index].texturemid = TEXTUREMID_PLANE;
    render_cols[rc_index].fd_num = fd_num;
    render_cols[rc_index].next = -1;
    push_down_x(x, rc_index);
    pd_mark(351);
}

static void reclip_fuzz_columns() {
    pd_mark(360);
    for (int x = 0; x < SCREENWIDTH; x++) {
        int16_t cur = fuzzy_column_heads[x];
        fuzzy_column_heads[x] = -1;
        while (cur >= 0) {
            int16_t next = render_cols[cur].next;
            render_cols[cur].next = -1;
            push_down_x_fuzzy(x, cur);
            cur = next;
        }
    }
    pd_mark(361);
}

static int16_t predraw_visplanes() {
    pd_mark(370);
    int16_t free_list = -1;
    for (int x = 0; x < SCREENWIDTH; x++) {
        uint8_t *screen_col = render_frame_buffer + x;
        uint8_t *visplane_bit_col = visplane_bit + x / 8;
        uint8_t visplane_bit_bit = 1u << (x & 7u);
        int16_t *last = &column_heads[x];
        int16_t i = *last;
        while (i >= 0) {
            auto &c = render_cols[i];
            uint8_t *p = screen_col + c.yl * SCREENWIDTH;
            uint8_t color = c.plane;
            if (c.texturemid == TEXTUREMID_PLANE) {
                uint8_t *vp = visplane_bit_col + c.yl * SCREENWIDTH / 8;
                for (int y = c.yl; y <= c.yh; y++) {
                    *p = color;
                    p += SCREENWIDTH;
                    *vp |= visplane_bit_bit;
                    vp += SCREENWIDTH / 8;
                }
                *last = c.next;
                flat_run *fr = (flat_run *) (&c);
                i *= 2;
                fr[0].next = (int16_t) (i + 1);
                fr[1].next = free_list;
                free_list = i;
                i = *last;
            } else {
                last = &c.next;
                i = c.next;
            }
        }
    }
    pd_mark(371);
    return free_list;
}

static void re_sort_regular_columns_by_fd_num() {
    pd_mark(380);
    memset(fd_heads, -1, sizeof(fd_heads));
    for (int x = 0; x < SCREENWIDTH; x++) {
        int16_t i = column_heads[x];
        while (i >= 0) {
            auto &c = render_cols[i];
            assert(c.texturemid != TEXTUREMID_PLANE);
            int16_t fd_next = fd_heads[c.fd_num];
            fd_heads[c.fd_num] = (x >> 8) ? (i | 0x8000) : i;
            i = c.next;
            c.x = x;
            c.next = fd_next;
        }
    }
    pd_mark(381);
}

static void clip_columns(int yl, int yh) {
    pd_mark(390);
    memset(fd_heads, -1, sizeof(fd_heads));
    not_fully_covered_yl = yl;
    not_fully_covered_yh = yh;
    for (int x = 0; x < SCREENWIDTH; x++) {
        int16_t *prev = &column_heads[x];
        while (*prev >= 0) {
            auto &c = render_cols[*prev];
            if (c.yh < yl || c.yl > yh) {
                *prev = c.next;
            } else {
                if (c.yl < yl) c.yl = yl;
                if (c.yh > yh) c.yh = yh;
                prev = &c.next;
            }
        }
    }
    pd_mark(391);
}

static int translate_picnum(int picnum) {
    if (whd_flattospecial[picnum] != 0xff) {
        picnum = whd_specialtoflat[whd_flattranslation[whd_flattospecial[picnum]]];
    }
    return picnum;
}

static uint8_t *decode_flat_to_slot(int cache_slot, int picnum) {
    dbg_last_flat_picnum = picnum;
    pd_mark(2230);
    uint8_t *flat_data = cached_flat0 - cache_slot * 4096;
    DEBUG_PINS_SET(flat_decode, 1);
    uint16_t *pos = flat_decoder_buf;
    uint pos_size = count_of(flat_decoder_buf);
    uint16_t *rp_decoder = flat_decoder_buf;
    pd_mark(2231);
    const uint32_t *sourcez = (const uint32_t *) W_CacheLumpNum(firstflat + picnum, PU_STATIC);
    pd_mark(2232);
    th_bit_input bi;
#if USE_XIPCPY
    xip_copy_start(flat_sourcez, sourcez, (W_LumpLength(firstflat + picnum) + 3) / 4);
#define wait_for_input(amount) while (xip_copy_unfinished() && (bi.cur + amount) > ((uint8_t*)flat_sourcez) + xip_copy_progress() * 4)
        th_bit_input_init(&bi, (const uint8_t *)flat_sourcez);
#else
#define wait_for_input(x) ((void)0)
    th_bit_input_init(&bi, (const uint8_t *) sourcez);
#endif
    wait_for_input(512);
    if (th_bit(&bi)) {
        pos = th_read_simple_decoder(&bi, pos, pos_size, flat_decoder_tmp, count_of(flat_decoder_tmp));
    } else {
        pos = read_raw_pixels_decoder(&bi, pos, pos_size, flat_decoder_tmp, count_of(flat_decoder_tmp));
    }
    assert(pos < flat_decoder_buf + count_of(flat_decoder_buf));
    th_make_prefix_length_table(rp_decoder, flat_decoder_tmp);
    pd_mark(2233);
    wait_for_input(100000);
    bool have_same = th_bit(&bi);
    if (!have_same) {
        uint8_t *p = flat_data;
        for (int y = 0; y < 4096; y++) {
            *p++ = th_decode_table_special(rp_decoder, flat_decoder_tmp, &bi);
        }
    } else {
        for (int x = 0; x < 64; x++) {
            uint8_t *p = &flat_data[x * 64];
            if (th_bit(&bi)) {
                uint xf = th_read_bits(&bi, bitcount8(x));
                assert(xf < (uint) x);
                uint32_t *a = (uint32_t *) p;
                uint32_t *b = a + 16 * (int) (xf - x);
                for (int i = 0; i < 16; i++) {
                    a[i] = b[i];
                }
            } else {
                for (int y = 0; y < 64; y++) {
                    *p++ = th_decode_table_special(rp_decoder, flat_decoder_tmp, &bi);
                }
            }

        }
    }
    cached_flat_picnum[cache_slot] = picnum;
    pd_mark(2234);
    DEBUG_PINS_CLR(flat_decode, 1);
    return flat_data;
}

static void flush_visplanes(int8_t *flatnum_next, int numvisplanes) {
    pd_mark(2220);
    angle_t angle = (viewangle + x_to_viewangle(0)) >> ANGLETOFINESHIFT;
    fixed_t viewcosangle = finecosine(angle);
    fixed_t viewsinangle = finesine(angle);
#if MERGE_DISTSCALE0_INTO_VIEWCOSSINANGLE
    const fixed_t distscale0 = distscale(0);
    viewcosangle = FixedMul(distscale0, viewcosangle);
    viewsinangle = FixedMul(distscale0, viewsinangle);
#endif
    int cache_slot = 0;
    for(int pass=0;pass<2;pass++) {
        pd_mark(2221 + pass);
        for (int i = 0; i < numvisplanes; i++) {
            int picnum = translate_picnum(visplanes[i].picnum);
            dbg_last_flat_picnum = picnum;
            bool any = false;
            for(int vpcheck = flatnum_first[picnum]; vpcheck != -1; vpcheck = flatnum_next[vpcheck]) {
                if (visplane_heads[vpcheck] != -1) {
                    any = true;
                    break;
                }
            }
            if (any) {
#if PICO_ON_DEVICE
                restart_song_state |= 1;
                SafeUpdateSound();
                restart_song_state &= ~1;
                interp_init();
#endif
                uint8_t *flat_data = nullptr;
                if (!pass) {
                    for(cache_slot=0;cache_slot<cached_flat_slots;cache_slot++) {
                        if (cached_flat_picnum[cache_slot] == picnum) {
                            flat_data = cached_flat0 - cache_slot * 4096;
                        }
                    }
                    if (!flat_data) continue;
                } else {
                    cache_slot++;
                    assert(cached_flat_slots);
                    if (cache_slot >= cached_flat_slots) {
                        cache_slot = 0;
                    }
                }
                if (!flat_data) {
                    flat_data = decode_flat_to_slot(cache_slot, picnum);
                }
                pd_mark(2240);
                DEBUG_PINS_SET(render_flat, 2);
                DEBUG_PINS_SET(render_thing, 2);
                int8_t vp = flatnum_first[picnum];
                flatnum_first[picnum] = -1;
#if USE_INTERP
                span_interp->base[2] = (uintptr_t) flat_data;
#endif
                do {
                    pd_mark(2241);
                    visplane_t *pl = &visplanes[vp];

                    int last_y = -1;
                    fixed_t rel_height = abs(pl->height - viewz);
                    int startmap = ((LIGHTLEVELS - 1 - lightlevel(vp)) * 2) * NUMCOLORMAPS / LIGHTLEVELS;

                    const lighttable_t *colormap;
                    fixed_t xstep;
                    fixed_t ystep;
                    fixed_t xfrac;
                    fixed_t yfrac;
#if !USE_INTERP
                    uint32_t step;
                    uint32_t position;
#endif
                    for (int16_t fr = visplane_heads[vp]; fr != -1; fr = flat_runs[fr].next) {
                        if (flat_runs[fr].y >= MAIN_VIEWHEIGHT || flat_runs[fr].x_end <= flat_runs[fr].x_start ||
                            flat_runs[fr].x_end > SCREENWIDTH) {
                            continue;
                        }
                        int delta;
                        if (flat_runs[fr].y != last_y) {
                            fixed_t distance = FastFixedMul(rel_height, yslope[flat_runs[fr].y]);
                            xstep = FastFixedMul(distance, basexscale);
                            ystep = FastFixedMul(distance, baseyscale);
#if !MERGE_DISTSCALE0_INTO_VIEWCOSSINANGLE
                            const fixed_t distscale0 = 0x00016a75;
                            fixed_t length = FastFixedMul(distance, distscale0);
                            xfrac = viewx + FastFixedMul(viewcosangle, length);
                            yfrac = -viewy - FastFixedMul(viewsinangle, length);
#else
                            xfrac = viewx + FastFixedMul(viewcosangle, distance);
                            yfrac = -viewy - FastFixedMul(viewsinangle, distance);
#endif
                            int8_t colormap_index;
                            if (fixedcolormap) {
                                colormap_index = fixedcolormap;
                            } else {
                                unsigned index = distance >> LIGHTZSHIFT;
#if !NO_USE_ZLIGHT
                                if (index >= MAXLIGHTZ)
                                    index = MAXLIGHTZ - 1;
                                const int8_t *planezlight = &grs.zlight[pl->lightlevel * MAXLIGHTZ];
                                colormap_index = planezlight[index];
#else
                                fixed_t scale = hw_divider_s32_quotient_inlined((SCREENWIDTH / 4), (index + 1));
                                int level = startmap - scale;

                                if (level < 0)
                                    level = 0;

                                if (level >= NUMCOLORMAPS)
                                    level = NUMCOLORMAPS - 1;
                                colormap_index = level;
#endif
                            }
                            colormap = xcolormaps + colormap_index * 256;
                            delta = flat_runs[fr].x_start;
                            last_y = flat_runs[fr].y;
                        } else {
                            delta = flat_runs[fr].x_start;
                        }
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"

#if USE_INTERP
                        uint32_t position = ((yfrac << 10) & 0xffff0000)
                                            | ((xfrac >> 6) & 0x0000ffff);
                        uint32_t step = ((ystep << 10) & 0xffff0000)
                                        | ((xstep >> 6) & 0x0000ffff);
                        span_interp->accum[0] = position;
                        span_interp->base[0] = step;
#else
                        position = ((yfrac << 10) & 0xffff0000)
                                | ((xfrac >> 6) & 0x0000ffff);
                        step = ((ystep << 10) & 0xffff0000)
                                | ((xstep >> 6) & 0x0000ffff);
#endif
#pragma GCC diagnostic pop
#if USE_INTERP
                        span_interp->add_raw[0] = delta * span_interp->base[0];
#else
                        position += delta * step;
#endif
                        uint8_t *p = render_frame_buffer + flat_runs[fr].y * SCREENWIDTH + flat_runs[fr].x_start;
                        uint8_t *p_end = p + flat_runs[fr].x_end - flat_runs[fr].x_start;
                        while (p < p_end) {
#if USE_INTERP
                            const uint8_t *texel = (const uint8_t *) span_interp->pop[2];
#else
                            uint32_t xtemp = (position >> 4) & 0x0fc0;
                            uint32_t ytemp = (position >> 26);
                            uint32_t spot = xtemp | ytemp;
                            position += step;
                            const uint8_t *texel = &flat_data[spot];
#endif
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
                            *p++ = colormap[*texel];
#pragma GCC diagnostic pop
                        }
                    }
                    vp = flatnum_next[vp];
                } while (vp != -1);
                pd_mark(2242);
                DEBUG_PINS_CLR(render_thing, 2);
                DEBUG_PINS_CLR(render_flat, 2);
            }
        }
    }
    pd_mark(2229);
}

static void draw_visplanes(int16_t fr_list) {
    pd_mark(2210);
    if (!lastvisplane) {
        pd_mark(2219);
        return;
    }
    int numvisplanes = lastvisplane - visplanes;

    memset(visplane_heads, -1, numvisplanes * sizeof(visplane_heads[0]));
    memset(flatnum_first, -1, sizeof(flatnum_first));
    memset(flatnum_next, -1,  numvisplanes * sizeof(flatnum_next[0]));
    for (int i = 0; i < numvisplanes; i++) {
        static_assert(sizeof(visplanes[i].picnum) == 1, "");
        uint8_t picnum = translate_picnum(visplanes[i].picnum);
        flatnum_next[i] = flatnum_first[picnum];
        flatnum_first[picnum] = (int8_t) i;
    }
#if USE_INTERP
    interp_config c = interp_default_config();
    interp_config_set_add_raw(&c, true);
    interp_config_set_shift(&c, 4);
    interp_config_set_mask(&c, 6, 11);
    interp_set_config(span_interp, 0, &c);

    c = interp_default_config();
    interp_config_set_cross_input(&c, true);
    interp_config_set_shift(&c, 26);
    interp_config_set_mask(&c, 0, 5);
    interp_set_config(span_interp, 1, &c);
#endif
    pd_mark(2211);

    int16_t fr_pos = fr_list;
    for (int y = 0; y < viewheight; y++) {
        uint8_t *vp = &visplane_bit[y * (SCREENWIDTH / 8)];
        uint8_t *vp_end = vp + SCREENWIDTH / 8;
        uint bit = 0;
        uint8_t *p0 = &render_frame_buffer[y * SCREENWIDTH];
        uint8_t *p = p0;
        while (vp != vp_end) {
            assert(bit < 8);
            assert(0 == (*vp & ((1u << (bit)) - 1)));
            if (!*vp) {
                vp++;
                p += 8 - bit;
                bit = 0;
                continue;
            }
            while (!(*vp & (1u << bit))) bit++, p++;
            assert(bit < 8);
            assert(*p != 255);
            uint x_start = p - p0;
            uint8_t plane_num = *p;
            assert(plane_num < numvisplanes);
            while (bit < 8 && *p == plane_num && *vp & (1u << bit)) {
                p++;
                bit++;
            }
            if (bit == 8) {
                vp++;
                bit = 0;
                if (*vp == 255 && *p == plane_num) {
                    uint fourx = plane_num * 0x1010101;
                    assert(!(((uintptr_t) p) & 0x3));
                    while (vp < vp_end && *vp == 255 && ((uint32_t *) p)[0] == fourx && ((uint32_t *) p)[1] == fourx) {
                        p += 8;
                        vp++;
                    }
                }
                if (vp < vp_end) {
                    while (bit < 8 && *p == plane_num && *vp & (1u << bit)) {
                        p++;
                        bit++;
                    }
                    assert(bit != 8);
                    *vp &= ~((1u << bit) - 1);
                }
            } else {
                *vp &= ~((1u << bit) - 1);
            }
            if (fr_pos == -1) {
                pd_mark(2212);
                flush_visplanes(flatnum_next, numvisplanes);
                memset(visplane_heads, -1, MAXVISPLANES * 2);
                fr_pos = fr_list;
                pd_mark(2213);
                break;
            }
            auto &fr = flat_runs[fr_pos];
            fr.x_start = x_start;
            fr.x_end = p - p0;
            fr.y = y;
            int16_t tmp = fr.next;
            fr.next = visplane_heads[plane_num];
            visplane_heads[plane_num] = fr_pos;
            fr_pos = tmp;
        }
    }
    if (fr_pos != fr_list) {
        pd_mark(2214);
        flush_visplanes(flatnum_next, numvisplanes);
        pd_mark(2215);
    }
    pd_mark(225);
}

static inline void col_render(uint8_t *dest, uint count, const uint8_t *source, fixed_t frac, fixed_t fracstep, const lighttable_t* colormap) {
    do {
        *dest = colormap[source[(frac >> FRACBITS) & 127]];
        dest += SCREENWIDTH;
        frac += fracstep;
    } while (count--);
}

struct patch_hash_entry_header {
    uint16_t patch_num;
    int16_t next;
    uint16_t size:15;
    uint16_t encoding:1;
};

struct patch_decode_info {
    const patch_t *patch;
    const uint16_t *col_offsets;
    const uint16_t *decoder;
    uint data_index;
    patch_hash_entry_header header;
    uint16_t w;
};

#define PATCH_HASH_ENTRY_HEADER_HWORDS 3
static_assert(sizeof(struct patch_hash_entry_header)==2 * PATCH_HASH_ENTRY_HEADER_HWORDS, "");
static inline int patch_hash(int patch_num) {
    return patch_num & (PATCH_DECODER_HASH_SIZE - 1);
}

static inline int patch_offset_or_inverse_slot(int patch_num) {
    int slot = patch_hash(patch_num);
    int offset = patch_hash_offsets[slot];
    while (offset != -1) {
        patch_hash_entry_header *header = (patch_hash_entry_header *)(patch_decoder_circular_buf + offset);
        assert(slot == patch_hash(header->patch_num));
        if (header->patch_num == patch_num) return offset;
        offset = header->next;
    }
    return ~slot;
}

static void get_patch_decoder(int patch_num, patch_decode_info* pdis, int pdi_pos = 0, int pdi_count = 1) {
    dbg_last_patch_num = patch_num;
    pd_mark(400);
    auto& pdi = pdis[pdi_pos];
    pdi.patch = (patch_t *) W_CacheLumpNum(patch_num, PU_CACHE);
    pd_mark(401);
    bool simple_path = get_core_num();
    int offset_or_inverse_slot = patch_offset_or_inverse_slot(patch_num);
    uint data_index = 3 + patch_has_extra(pdi.patch);
    if (!simple_path && offset_or_inverse_slot >= 0) {
        data_index += ((uint8_t *) pdi.patch)[data_index * 2];
        patch_hash_entry_header *header = (patch_hash_entry_header *)(patch_decoder_circular_buf + offset_or_inverse_slot);
        assert(header->patch_num == patch_num);
        pdi.decoder = patch_decoder_circular_buf + offset_or_inverse_slot + PATCH_HASH_ENTRY_HEADER_HWORDS;
        pdi.header = *header;
    } else {
        DEBUG_PINS_SET(patch_decode, 1);
        int space_needed = patch_decoder_size_needed(pdi.patch) + PATCH_HASH_ENTRY_HEADER_HWORDS;
        uint16_t *pos;
        patch_hash_entry_header *header;
        if (simple_path) {
            pos = flat_decoder_buf;
            header = (patch_hash_entry_header*)pos;
        } else {
            while (patch_decoder_circular_buf_write_pos >=
                   patch_decoder_circular_buf_write_limit - space_needed) {
                if (patch_decoder_circular_buf_write_limit == PATCH_DECODER_CIRCULAR_BUFFER_SIZE) {
                    patch_decoder_circular_buf_write_pos = patch_decoder_circular_buf_write_limit = 0;
                } else {
                    patch_hash_entry_header *header = (patch_hash_entry_header *) (patch_decoder_circular_buf +
                                                                                   patch_decoder_circular_buf_write_limit);
                    if (header->patch_num) {
                        uint slot = patch_hash(header->patch_num);
                        int16_t *last = &patch_hash_offsets[slot];
                        while (*last != -1 && *last != patch_decoder_circular_buf_write_limit) {
                            last = &((patch_hash_entry_header *) (patch_decoder_circular_buf + *last))->next;
                        }
                        assert(*last != -1);
                        *last = ((patch_hash_entry_header *) (patch_decoder_circular_buf + *last))->next;
                        for (int p = 0; p < pdi_count; p++) {
                            if (pdis[p].header.patch_num == header->patch_num) {
                                pdis[p].decoder = nullptr;
                            }
                        }
                        patch_decoder_circular_buf_write_limit += header->size;
                    } else {
                        patch_decoder_circular_buf_write_limit = PATCH_DECODER_CIRCULAR_BUFFER_SIZE;
                    }
                }
            }
            pos = patch_decoder_circular_buf + patch_decoder_circular_buf_write_pos;
            uint slot = ~offset_or_inverse_slot;
            uint slot_offset = patch_decoder_circular_buf_write_pos;
            header = (patch_hash_entry_header *)(patch_decoder_circular_buf + slot_offset);
            assert( slot >=0 && slot < PATCH_DECODER_HASH_SIZE);
            header->next = patch_hash_offsets[slot];
            patch_hash_offsets[slot] = slot_offset;
        }
        header->patch_num = patch_num;
        pos += PATCH_HASH_ENTRY_HEADER_HWORDS;
        pdi.decoder = pos;
        const uint8_t *sourcez = pdi.patch + data_index * 2 + 1;
        data_index += ((uint8_t *) pdi.patch)[data_index * 2];
        th_bit_input bi;
        th_bit_input_init(&bi, (const uint8_t *) sourcez);
        header->encoding = th_read_bits(&bi, 1);
#define effective_decoder_buf_size sizeof(patch_decoder_tmp)
        static_assert(effective_decoder_buf_size <= count_of(patch_decoder_tmp), "");
        uint8_t *decoder_tmp = simple_path ? flat_decoder_tmp : patch_decoder_tmp;
        int decoder_tmp_use_estimate;
        switch (header->encoding) {
            case 0:
                if (th_bit(&bi)) {
                    pos = th_read_simple_decoder(&bi, pos, space_needed, decoder_tmp, effective_decoder_buf_size);
                } else {
                    pos = read_raw_pixels_decoder(&bi, pos, space_needed, decoder_tmp, effective_decoder_buf_size);
                }
                decoder_tmp_use_estimate = pos - pdi.decoder;
                break;
            case 1:
                pos = read_raw_pixels_decoder_c3(&bi, pos, space_needed, decoder_tmp, effective_decoder_buf_size);
                decoder_tmp_use_estimate = (pos - pdi.decoder) * 3;
                break;
            default:
                assert(false);
        }
        assert(pos - pdi.decoder <= space_needed  - PATCH_HASH_ENTRY_HEADER_HWORDS);
        assert(pos <= patch_decoder_circular_buf + patch_decoder_circular_buf_write_limit);
        if (!simple_path) {
            patch_decoder_tmp_table_patch_numbers[0] = 0;
            if (decoder_tmp_use_estimate > 256) {
                patch_decoder_tmp_table_patch_numbers[1] = 0;
                if (decoder_tmp_use_estimate > 512) {
                    patch_decoder_tmp_table_patch_numbers[2] = 0;
                    if (decoder_tmp_use_estimate > 768) {
                        patch_decoder_tmp_table_patch_numbers[3] = 0;
                    }
                }
            }
            assert(pos <= patch_decoder_circular_buf + PATCH_DECODER_CIRCULAR_BUFFER_SIZE - 1);
            header->size = pos + PATCH_HASH_ENTRY_HEADER_HWORDS - pdi.decoder;
#if !PICO_ON_DEVICE
            patch_decoder_size.record(header->size);
#endif
            patch_decoder_circular_buf_write_pos += header->size;
            patch_decoder_circular_buf[patch_decoder_circular_buf_write_pos] = 0;
        }
        pdi.header = *header;
        DEBUG_PINS_CLR(patch_decode, 1);
    }
    pdi.col_offsets = &((uint16_t*)pdi.patch)[data_index];
    uint w = patch_width(pdi.patch);
    assert(w > 0 && w <= 320);
    pdi.data_index = (data_index + w) * 2 + 2;
    pdi.w = (uint16_t) w;
    pd_mark(402);
}

const uint8_t *get_patch_decoder_table(uint patch_num, const uint16_t *decoder) {
    if (get_core_num()) {
        th_make_prefix_length_table(decoder,
                                    flat_decoder_tmp);
        return flat_decoder_tmp;
    } else {
        for (int i = 0; i < WHD_MAX_COL_UNIQUE_PATCHES; i++) {
            if (patch_num == patch_decoder_tmp_table_patch_numbers[i]) return patch_decoder_tmp + i * 256;
        }
        th_make_prefix_length_table(decoder,
                                    patch_decoder_tmp);
        patch_decoder_tmp_table_patch_numbers[0] = patch_num;
        return patch_decoder_tmp;
    }
}

const uint8_t *get_patch_decoder_table(uint patch_num, const uint16_t *decoder, int pos) {
    if (patch_num == patch_decoder_tmp_table_patch_numbers[pos]) return patch_decoder_tmp + pos * 256;
    th_make_prefix_length_table(decoder, patch_decoder_tmp + pos * 256);
    patch_decoder_tmp_table_patch_numbers[pos] = patch_num;
    return patch_decoder_tmp + pos * 256;
}

static void draw_patch_columns(int patch_num, int patch_head, int16_t *col_heads, uint8_t *col_height, int translated) {
    dbg_last_patch_num = patch_num;
    pd_mark(410);
    if (patch_num == skytexture_patch) {
        for(int j=patch_head; j != -1;) {
            auto &c = render_cols[j & 0x7fffu];
            c.scale = 0x10000;
            j = c.next;
        }
    }
    patch_decode_info pdi;
    get_patch_decoder(patch_num, &pdi);
    assert(pdi.w <= WHD_PATCH_MAX_WIDTH);
    memset(col_heads, -1, pdi.w * 2);
    int i = patch_head;
    assert(i != -1);
    int h = patch_height(pdi.patch);
    do {
        auto &c = render_cols[i & 0x7fffu];
        uint col = FROM_COL_HI_LO(c.col_hi, c.col_lo);
        assert(col < pdi.w);
        int16_t tmp = col_heads[col];
        col_heads[col] = (int16_t)i;
        i = c.next;
        c.next = tmp;

        fixed_t texturemid = UP_SHIFT(c.texturemid);
        fixed_t fracstep = DDA_UP_SHIFT(c.scale);
        if (!fracstep) fracstep = 0x10000;
        fixed_t start = (texturemid + (c.yl - centery) * fracstep) >> FRACBITS;
        fixed_t end = (texturemid + (c.yh - centery) * fracstep) >> FRACBITS;
        if (start < -1) {
            end = 128;
        }
        if (end < 0) end = 0;
        if (end >= h) end = h-1;
        if (tmp == -1 || end > col_height[col]) col_height[col] = (uint8_t)end;
    } while (i != -1);

    const uint16_t *col_offsets = pdi.col_offsets;
    const uint8_t *patch_decoder_table = get_patch_decoder_table(patch_num, pdi.decoder);
    pd_mark(411);
    for(int col = 0; col < pdi.w; col++) {
        i = col_heads[col];
        if (!(col & 63) && get_core_num()) {
            restart_song_state |= 1;
            SafeUpdateSound();
            restart_song_state &= ~1;
        }
        if (i != -1) {
            uint16_t col_offset = col_offsets[col];
            if (0xff == (col_offset >> 8)) {
                assert((col_offset&0xff)<pdi.w);
                col_offset = col_offsets[col_offset & 0xff];
            }
            uint8_t pixels[257];
            th_bit_input bi;
            if (patch_byte_addressed(pdi.patch)) {
                th_bit_input_init(&bi, pdi.patch + pdi.data_index + col_offset);
            } else {
                th_bit_input_init_bit_offset(&bi, pdi.patch + pdi.data_index, col_offset);
            }
            if (!pdi.header.encoding) {
                for (int j = 0; j <= col_height[col]; j++) {
                    pixels[j] = th_decode_table_special(pdi.decoder, patch_decoder_table, &bi);
                }
            } else {
                for (int j = 0; j <= col_height[col]; j++) {
                    uint16_t p = th_decode_table_special_16(pdi.decoder, patch_decoder_table, &bi);
                    if (p < 256) {
                        pixels[j] = p;
                    } else {
                        int prev = j - 1;
                        assert(prev>=0);
                        assert(1 == p >> 8);
                        p &= 0xff;
                        assert(p<7);
                        pixels[j] = pixels[prev] + p - 3;
                    }
                }
            }
#if USE_PICO_NET
            if (translated) {
                int base = 0x80 - translated * 0x20;
                for (int j = 0; j <= col_height[col]; j++) {
                    if ((pixels[j] >> 4) == 7) {
                        pixels[j] = base + (pixels[j]&0xf);
                    }
                }
            }
#endif
            if (h < 127) {
                pixels[127] = pixels[0];
                pixels[h] = pixels[h-1];
            }

            if (fixedcolormap || patch_num == skytexture_patch) {
#if NO_USE_DC_COLORMAP
                should_be_const lighttable_t *dc_colormap = colormaps + 256 * (patch_num == 1203 ? 0 : fixedcolormap);
#endif
                do {
                    const auto &c = render_cols[i & 0x7fffu];
                    uint8_t *p = render_frame_buffer + __mul_instruction(c.yl, SCREENWIDTH) + c.x +
                                 ((i & 0x8000u) >> 7u);
                    assert (c.texturemid != TEXTUREMID_PLANE);
                    fixed_t fracstep = DDA_UP_SHIFT(c.scale);
                    if (!fracstep) fracstep = 0x10000;
                    fixed_t frac = UP_SHIFT(c.texturemid) + (c.yl - centery) * fracstep;
                    col_render(p, c.yh - c.yl, pixels, frac, fracstep, dc_colormap);
                    i = c.next;
                } while (i != -1);
            } else {
                do {
                    const auto &c = render_cols[i & 0x7fffu];
                    uint8_t *p = render_frame_buffer + __mul_instruction(c.yl, SCREENWIDTH) + c.x +
                                 ((i & 0x8000u) >> 7u);
#if NO_USE_DC_COLORMAP
                    should_be_const lighttable_t *dc_colormap = colormaps + 256 * c.colormap_index;
#endif
                    assert (c.texturemid != TEXTUREMID_PLANE);
                    fixed_t fracstep = DDA_UP_SHIFT(c.scale);
                    if (!fracstep) fracstep = 0x10000;
                    fixed_t frac = UP_SHIFT(c.texturemid) + (c.yl - centery) * fracstep;
                    col_render(p, c.yh - c.yl, pixels, frac, fracstep, dc_colormap);
                    i = c.next;
                } while (i != -1);
            }
        }
    }
    pd_mark(412);
}

static void draw_composite_columns(int texture_num, int tex_head) {
    dbg_last_tex_num = texture_num;
    pd_mark(420);
    uint w = texture_width(texture_num);
    int16_t col_heads[w];
    memset(col_heads, -1, sizeof(col_heads));
    int i = tex_head;
    assert(i != -1);
    int min = 128;
    int max = 0;
    do {
        auto &c = render_cols[i & 0x7fffu];
        uint col = FROM_COL_HI_LO(c.col_hi, c.col_lo);
        assert(col < w);
        int16_t tmp = col_heads[col];
        col_heads[col] = (int16_t)i;
        i = c.next;
        c.next = tmp;

        fixed_t texturemid = UP_SHIFT(c.texturemid);
        fixed_t fracstep = DDA_UP_SHIFT(c.scale);
        if (!fracstep) fracstep = 0x10000;
        fixed_t start = (texturemid + (c.yl - centery) * fracstep) >> FRACBITS;
        fixed_t end = (texturemid + (c.yh - centery) * fracstep) >> FRACBITS;
        if (start < -1 || end > 128) {
            min = 0;
            max = 128;
        } else {
            min = std::min(min, start);
            max = std::max(max, end);
        }
    } while (i != -1);

    int pc = whd_textures[texture_num].patch_count;
    assert(pc);
    uint8_t *patch_table = &((uint8_t *)whd_textures)[whd_textures[texture_num].metdata_offset];
    uint8_t *metadata = patch_table + pc * 2;
    uint xx=0;
    while (xx < w) {
        uint b = *metadata++;
        xx += (b&0x7f)+1;
        if (b&0x80) metadata+=2;
    }
    patch_decode_info pdis[WHD_MAX_COL_UNIQUE_PATCHES];
    for(uint p=0;p<count_of(pdis);p++) {
        pdis[p].header.patch_num = 0;
    }
    pd_mark(421);
    for(uint base = 0; base < w;) {
        uint limit = base + *metadata++ + 1;
        assert(limit <= w);
        uint col;
        if (metadata[0] != 0xff) {
            for(col = base; col < limit; col++) {
                if (col_heads[col] != -1) break;
            }
            if (col != limit) {
                struct {
                    uint8_t y;
                    uint8_t count;
                    uint8_t pdi_index;
                    uint8_t col;
                    uint8_t src_offset;
                } runs[WHD_MAX_COL_SEGS];
                int run_count = 0;
                int y = 0;
                uint used_this_time = 0;
                do {
                    int local_patch = metadata[0];
                    int m1 = metadata[1];
                    if (local_patch & WHD_COL_SEG_EXPLICIT_Y) {
                        y = metadata[2];
                        metadata++;
                    }
                    int length = 1 + (m1 & 0x7f);
                    if (local_patch & WHD_COL_SEG_MEMCPY) {
                        if (y <= max && (y + length > min || (local_patch & WHD_COL_SEG_MEMCPY_SOURCE))) {
                            assert(run_count < WHD_MAX_COL_SEGS);
                            runs[run_count].pdi_index = local_patch & WHD_COL_SEG_MEMCPY_IS_BACKWARDS ? 0xff : 0xfe;
                            runs[run_count].y = y;
                            runs[run_count].src_offset = metadata[2];
                            runs[run_count].count = std::min(1 + max - y, length);
                            run_count++;
                        }
                        metadata += 3;
                    } else {
                        if (y <= max && (y + length > min || (local_patch & 0x20))) {
                            local_patch &= 0xf;
                            int patch_num = patch_table[local_patch * 2] | (patch_table[local_patch * 2 + 1] << 8);
                            uint p;
                            for (p = 0; p < count_of(pdis); p++) {
                                if (pdis[p].header.patch_num == patch_num) {
                                    break;
                                }
                            }
                            if (p == count_of(pdis)) {
                                assert(used_this_time < 15);
                                static const int lookup[15] = {
                                        3, 3, 3, 3, 3, 3, 3, 3,
                                        2, 2, 2, 2, 1, 1, 0
                                };
                                p = lookup[used_this_time];
                                get_patch_decoder(patch_num, pdis, p, count_of(pdis));
                            }
                            used_this_time |= (1u << p);
                            assert(run_count <= WHD_MAX_COL_SEGS);
                            runs[run_count].pdi_index = p;
                            runs[run_count].y = y;
                            runs[run_count].col = metadata[2] - base;
                            runs[run_count].src_offset = metadata[3];
                            runs[run_count].count = std::min(1 + max - y, length);
                            run_count++;
                        }
                        metadata += 4;
                    }
                    y += length;
                    if (m1 >= 128) break;
                } while (true);
                const uint8_t *decoder_tables[count_of(pdis)];
                for (uint p = 0; p < count_of(pdis); p++) {
                    if (used_this_time & (1u << p)) {
                        if (!pdis[p].decoder) {
                            get_patch_decoder(pdis[p].header.patch_num, pdis, p, count_of(pdis));
                            p = -1; continue;
                        }
                        decoder_tables[p] = get_patch_decoder_table(pdis[p].header.patch_num, pdis[p].decoder, p);
                    }
                }
                for (col = base; col < limit; col++) {
                    i = col_heads[col];
                    if (i != -1) {
                        uint8_t pixels[129];
                        for(int r=0;r<run_count;r++) {
                            const auto &run = runs[r];
                            assert(run.y + run.count <= 128);
                            if (run.pdi_index >= 0xfe) {
                                if (run.pdi_index == 0xfe) {
                                    for (int yy = 0; yy < run.count; yy++) {
                                        pixels[run.y + yy] = pixels[run.src_offset + yy];
                                    }
                                } else {
                                    for (int yy = run.count-1; yy >= 0; yy--) {
                                        pixels[run.y + yy] = pixels[run.src_offset + yy];
                                    }
                                }
                            } else {
                                const auto &pdi = pdis[run.pdi_index];
                                const uint16_t *col_offsets = pdi.col_offsets;
                                const uint8_t *patch_decoder_table = decoder_tables[run.pdi_index];
                                uint8_t pcol = col + run.col;
                                assert(pcol < patch_width(pdi.patch));
                                uint16_t col_offset = col_offsets[pcol];
                                if (0xff == (col_offset >> 8)) {
                                    assert((col_offset & 0xff) < w);
                                    col_offset = col_offsets[col_offset & 0xff];
                                }
                                th_bit_input bi;
                                if (patch_byte_addressed(pdi.patch)) {
                                    th_bit_input_init(&bi, pdi.patch + pdi.data_index +
                                                           col_offset);
                                } else {
                                    th_bit_input_init_bit_offset(&bi, pdi.patch + pdi.data_index,
                                                                 col_offset);
                                }
                                uint8_t *lp = pixels + run.y;
                                if (!pdi.header.encoding) {
                                    for (int j = 0; j < run.src_offset; j++) {
                                        th_decode_table_special(pdi.decoder, patch_decoder_table, &bi);
                                    }
                                    for (int j = 0; j < run.count; j++) {
                                        lp[j] = th_decode_table_special(pdi.decoder, patch_decoder_table, &bi);
                                    }
                                } else {
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
                                    uint8_t prev_pixel;
#pragma GCC diagnostic pop
                                    for (int j = 0; j < run.src_offset; j++) {
                                        uint16_t p = th_decode_table_special_16(pdi.decoder, patch_decoder_table, &bi);
                                        if (p < 256) {
                                            prev_pixel = p;
                                        } else {
                                            p &= 0xff;
                                            assert(p < 7);
                                            prev_pixel = prev_pixel + p - 3;
                                        }
                                    }
                                    for (int j = 0; j < run.count; j++) {
                                        uint16_t p = th_decode_table_special_16(pdi.decoder, patch_decoder_table, &bi);
                                        if (p < 256) {
                                            lp[j] = p;
                                        } else {
                                            p &= 0xff;
                                            assert(p < 7);
                                            lp[j] = prev_pixel + p - 3;
                                        }
                                        prev_pixel = lp[j];
                                    }
                                }
                            }
                        }
                        uint hh = texture_height(texture_num) >> FRACBITS;
                        if (hh != 128) {
                            pixels[127] = pixels[0];
                            pixels[hh] = pixels[hh - 1];
                        }
                        if (fixedcolormap) {
#if NO_USE_DC_COLORMAP
                            should_be_const lighttable_t *dc_colormap = colormaps + 256 * fixedcolormap;
#endif
                            do {
                                const auto &c = render_cols[i & 0x7fffu];
                                uint8_t *p = render_frame_buffer + __mul_instruction(c.yl, SCREENWIDTH) + c.x +
                                             ((i & 0x8000u) >> 7u);
                                assert (c.texturemid != TEXTUREMID_PLANE);
                                fixed_t fracstep = DDA_UP_SHIFT(c.scale);
                                if (!fracstep) fracstep = 0x10000;
                                fixed_t frac = UP_SHIFT(c.texturemid) + (c.yl - centery) * fracstep;
                                col_render(p, c.yh - c.yl, pixels, frac, fracstep, dc_colormap);
                                i = c.next;
                            } while (i != -1);
                        } else {
                            do {
                                const auto &c = render_cols[i & 0x7fffu];
                                uint8_t *p = render_frame_buffer + __mul_instruction(c.yl, SCREENWIDTH) + c.x +
                                             ((i & 0x8000u) >> 7u);
#if NO_USE_DC_COLORMAP
                                should_be_const lighttable_t *dc_colormap = colormaps + 256 * c.colormap_index;
#endif
                                assert (c.texturemid != TEXTUREMID_PLANE);
                                fixed_t fracstep = DDA_UP_SHIFT(c.scale);
                                if (!fracstep) fracstep = 0x10000;
                                fixed_t frac = UP_SHIFT(c.texturemid) + (c.yl - centery) * fracstep;
                                col_render(p, c.yh - c.yl, pixels, frac, fracstep, dc_colormap);
                                i = c.next;
                            } while (i != -1);
                        }
                    }
                }
            } else {
                int last;
                do {
                    last = metadata[1] & 0x80;
                    bool has_y = metadata[0] & WHD_COL_SEG_EXPLICIT_Y;
                    if (metadata[0] & 0x80) {
                        metadata += 3 + has_y;
                    } else {
                        metadata += 4 + has_y;
                    }
                } while (!last);
            }
        } else {
            metadata += 2;
        }
        base = limit;
    }
    pd_mark(422);
}

static void __noinline draw_regular_columns(int core) {
    pd_mark(430 + core);
    if (!core) {
        for(int fd_num=0; fd_num < num_framedrawables; fd_num++) {
            dbg_last_fd_num = fd_num;
            int i = fd_heads[fd_num];
            if (i != -1 && framedrawables[fd_num].real_id > 0) {
                pd_mark(432);
                DEBUG_PINS_SET(render_thing, 1<<core);
                draw_composite_columns(framedrawables[fd_num].real_id, i);
                DEBUG_PINS_CLR(render_thing, 1<<core);
                pd_mark(433);
            }
        }
    }
    spin_lock_t *lock = spin_lock_instance(RENDER_SPIN_LOCK);
    uint8_t *buffer;
    if (core) {
        static_assert(sizeof(visplane_bit) >= WHD_PATCH_MAX_WIDTH, "");
        buffer = visplane_bit;
    } else {
        buffer = (uint8_t *)__builtin_alloca(WHD_PATCH_MAX_WIDTH * 3);
    }
    for(int fd_num=0; fd_num < num_framedrawables; fd_num++) {
        dbg_last_fd_num = fd_num;
        int i = fd_heads[fd_num];
        if (i != -1) {
            uint32_t save = spin_lock_blocking(lock);
            int id = framedrawables[fd_num].real_id;
            if (id < 0) {
                framedrawables[fd_num].real_id = 0;
            }
            spin_unlock(lock, save);
            if (id < 0) {
                pd_mark(434 + core);
                DEBUG_PINS_SET(render_thing, 1<<core);
                int translated = 0;
                if (fd_num == translated_fds[0]) {
                    translated = 1;
                } else if (fd_num == translated_fds[1]) {
                    translated = 2;
                } else if (fd_num == translated_fds[2]) {
                    translated = 3;
                }
                draw_patch_columns(-id, i, (int16_t*)buffer, buffer + WHD_PATCH_MAX_WIDTH * 2, translated);
                DEBUG_PINS_CLR(render_thing, 1<<core);
                pd_mark(436 + core);
            }
        }
    }
    pd_mark(439 + core);
}

int8_t fuzzpos;

static void draw_fuzz_columns() {
    pd_mark(450);
    for (int x = 0; x < SCREENWIDTH; x++) {
        const lighttable_t *darken_map = xcolormaps + 256 * 6;
        int16_t i = fuzzy_column_heads[x];
        while (i >= 0) {
            const auto &c = render_cols[i];
            uint8_t *screen_col = render_frame_buffer + x;
            int yl = c.yl;
            int yh = c.yh;
            assert(yl <= MAIN_VIEWHEIGHT);
            assert(yh <= MAIN_VIEWHEIGHT);
            if (yl == 0) yl = 1;
            if (yh >= MAIN_VIEWHEIGHT - 1) yh = MAIN_VIEWHEIGHT - 2;

            if (yl <= yh) {
                uint8_t *p = screen_col + yl * SCREENWIDTH;
                for (int y = 0; y <= yh - yl; y++) {
                    *p = darken_map[p[fuzzoffset[fuzzpos]]];

                    if (++fuzzpos == FUZZTABLE)
                        fuzzpos = 0;
                    p += SCREENWIDTH;
                }
            }
            i = c.next;
        }
    }
    pd_mark(451);
}

static void draw_splash(int patch_num, int top, int bottom, uint8_t *dest, int single_col = -1) {
    dbg_last_patch_num = patch_num;
    pd_mark(460);
    patch_decode_info pdi;
    get_patch_decoder(patch_num, &pdi);
    int w = patch_width(pdi.patch);
    int h = patch_height(pdi.patch);
    assert(w == 320 && h == 200);
    const uint16_t *col_offsets = pdi.col_offsets;
    const uint8_t *patch_decoder_table = get_patch_decoder_table(patch_num, pdi.decoder);
    uint32_t delta = (bottom - top) * SCREENWIDTH - 1;
    int col;
    int stride;
    if (single_col < 0) {
        col = 0;
        stride = SCREENWIDTH;
    } else {
        col = single_col;
        w = col + 1;
        stride = 1;
    }
    pd_mark(461);
    for (; col < w; col++) {
        uint16_t col_offset = col_offsets[col];
        if (0xff == (col_offset >> 8)) {
            assert((col_offset & 0xff) < pdi.w);
            col_offset = col_offsets[col_offset & 0xff];
        }
        th_bit_input bi;
        if (patch_byte_addressed(pdi.patch)) {
            th_bit_input_init(&bi, pdi.patch + pdi.data_index + col_offset);
        } else {
            th_bit_input_init_bit_offset(&bi, pdi.patch + pdi.data_index, col_offset);
        }
        if (!pdi.header.encoding) {
            assert(false);
        } else {
            int y;

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
            uint8_t prev_pixel;
#pragma GCC diagnostic pop
            for (y = 0; y < top; y++) {
                uint16_t p = th_decode_table_special_16(pdi.decoder, patch_decoder_table, &bi);
                if (p < 256) {
                    prev_pixel = p;
                } else {
                    p &= 0xff;
                    assert(p < 7);
                    prev_pixel = prev_pixel + p - 3;
                }
            }
            for (; y < bottom; y++) {
                uint16_t p = th_decode_table_special_16(pdi.decoder, patch_decoder_table, &bi);
                if (p < 256) {
                    *dest = p;
                } else {
                    p &= 0xff;
                    assert(p < 7);
                    *dest = prev_pixel + p - 3;
                }
                prev_pixel = *dest;
                dest += stride;
            }
            dest -= delta;
        }
    }
    pd_mark(462);
}

extern "C" int M_Random();

void maybe_draw_single_screen(int patch_num) {
    pd_mark(470 + sub_gamestate);
    if (sub_gamestate == 0) {
        next_video_type = VIDEO_TYPE_SINGLE;
        draw_splash(patch_num, 0, MAIN_VIEWHEIGHT, frame_buffer[render_frame_index]);
        sub_gamestate = 1;
    } else if (sub_gamestate == 1) {
        draw_splash(patch_num, MAIN_VIEWHEIGHT, SCREENHEIGHT,
                    frame_buffer[render_frame_index^1] + (MAIN_VIEWHEIGHT - 32) * SCREENWIDTH);
        sub_gamestate = 2;
    }
    pd_mark(475);
}

void draw_stbar_on_framebuffer(int frame, boolean refresh) {
    pd_mark(480);
    V_BeginPatchList(vpatchlists->framebuffer);
    ST_drawWidgets(refresh);
    I_VideoBuffer = frame_buffer[frame] - 32 * SCREENWIDTH;
    V_RestoreBuffer();
    V_DrawPatchList(vpatchlists->framebuffer);
    I_VideoBuffer = render_frame_buffer;
    pd_mark(481);
}

static void draw_framebuffer_patches_fullscreen() {
    pd_mark(490);
    V_RestoreBuffer();
    vpatch_clip_bottom = MAIN_VIEWHEIGHT;
    V_DrawPatchList(vpatchlists->framebuffer);
    I_VideoBuffer = frame_buffer[render_frame_index^1] - 32 * SCREENWIDTH;
    V_RestoreBuffer();
    vpatch_clip_top = SCREENHEIGHT-32;
    vpatch_clip_bottom = SCREENHEIGHT;
    V_DrawPatchList(vpatchlists->framebuffer);
    vpatch_clip_top = 0;
    I_VideoBuffer = frame_buffer[render_frame_index];
    pd_mark(491);
}

void draw_fullscreen_background(int top, int bottom) {
    pd_mark(500);
    assert(top < bottom);
    assert((top < MAIN_VIEWHEIGHT && bottom <= MAIN_VIEWHEIGHT) ||
           (top >= MAIN_VIEWHEIGHT && bottom > MAIN_VIEWHEIGHT));
    int patch_num = 0;
    byte *top_pixel = top < MAIN_VIEWHEIGHT ? render_frame_buffer + top * SCREENWIDTH :
                        frame_buffer[render_frame_index^1] + (top - 32) * SCREENWIDTH;
    switch (gamestate) {
        case GS_INTERMISSION:
            pd_mark(501);
            patch_num = wi_background_patch_num;
            break;
        case GS_DEMOSCREEN:
            pd_mark(502);
            patch_num = W_GetNumForName(pagename);
            break;
        case GS_FINALE:
            pd_mark(503);
            if (finalestage == F_STAGE_TEXT) {
                int picnum = W_GetNumForName(finaleflat);
                if (picnum) {
                    int cache_slot;
                    uint8_t *flat_data = 0;
                    for (cache_slot = 0; cache_slot < cached_flat_slots; cache_slot++) {
                        if (cached_flat_picnum[cache_slot] == picnum) {
                            flat_data = cached_flat0 - cache_slot * 4096;
                        }
                    }
                    if (!flat_data) {
                        assert(cached_flat_slots);
                        cache_slot = 0;
                        flat_data = decode_flat_to_slot(cache_slot, picnum - firstflat);
                    }
                    for (int y = top; y < bottom; y++) {
                        uint8_t *src = flat_data + (y & 63);
                        for(int i=0;i<SCREENWIDTH;i++) {
                            *top_pixel++ = src[(i&63)*64];
                        }
                    }
                }
            } else if (finalestage == F_STAGE_ARTSCREEN) {
                const char *ln = F_ArtScreenLumpName();
                if (!ln) {
#if !DEMO1_ONLY
                    patch_num = W_GetNumForName("PFUB1");
#endif
                } else {
                    patch_num = W_GetNumForName(ln);
                }
#if !NO_USE_FINALE_CAST
            } else if (finalestage == F_STAGE_CAST) {
                patch_num = W_GetNumForName("BOSSBACK");
#endif
            }
        default:
            break;
    }
    if (patch_num) {
        pd_mark(504);
        draw_splash(patch_num, top, bottom, top_pixel);
    }
    if (gamestate == GS_INTERMISSION) {
        pd_mark(505);
        V_BeginPatchList(vpatchlists->framebuffer);
        WI_Drawer();
        if (top >= MAIN_VIEWHEIGHT) {
            I_VideoBuffer = frame_buffer[render_frame_index ^ 1] - 32 * SCREENWIDTH;
        }
        V_RestoreBuffer();
        vpatch_clip_top = top;
        vpatch_clip_bottom = bottom;
        V_DrawPatchList(vpatchlists->framebuffer);
        vpatch_clip_top = 0;
        vpatch_clip_bottom = SCREENHEIGHT;
        I_VideoBuffer = render_frame_buffer;
    }
    pd_mark(509);
}

static void uh_oh_discard_columns(int render_col_limit) {
    pd_mark(510);
    for (int x = 0; x < SCREENWIDTH * 2; x++) {
        int16_t *last = &column_heads[x];
        int16_t i = *last;
        while (i >= 0) {
            auto &c = render_cols[i];
            if (i >= render_col_limit) {
                if (x < SCREENWIDTH) {
                    uint8_t *dest = render_frame_buffer + x + c.yl * SCREENWIDTH;
                    for(int y = c.yh -c.yl; y >= 0; y--, dest += SCREENWIDTH) {
                        *dest = 0;
                    }
                }
                *last = c.next;
                i = *last;
            } else {
                last = &c.next;
                i = c.next;
            }
        }
    }
    pd_mark(511);
}

void pd_end_frame(int wipe_start) {
    DEBUG_PINS_SET(start_end, 2);
    pd_mark(10);
#if !PICO_ON_DEVICE
#endif
    reclip_fuzz_columns();
#if PICO_ON_DEVICE
    while (!sem_available(&display_frame_freed)) {
        pd_mark(11);
        I_UpdateSound();
        pd_watchdog_poll("wait_display_frame_freed");
    }
#endif
    pd_mark(12);
    sem_acquire_blocking(&display_frame_freed);
    pd_mark(121);
    bool showing_help = inhelpscreens;
    static boolean was_in_help;
    if (gamestate == GS_LEVEL) {
        if (!wipestate && (!showing_help || !was_in_help)) render_frame_index ^= 1;
    } else {
        assert(render_col_count == 0);
    }
    render_frame_buffer = frame_buffer[render_frame_index];

    static uint32_t pd_end_dbg_cnt = 0;
    if (gamestate == GS_LEVEL && ((pd_end_dbg_cnt++ % 60u) == 0u)) {
        int vps = lastvisplane ? (int)(lastvisplane - visplanes) : 0;
        printf("PD_END: pd=%d rfi=%u cols=%d addc=%u addp=%u vps=%d wipe=%d\n",
               pd_frame,
               (unsigned)render_frame_index,
               (int)render_col_count,
               (unsigned)dbg_add_col_calls,
               (unsigned)dbg_add_plane_calls,
               vps,
               (int)wipestate);
        fflush(stdout);
    }

    DEBUG_PINS_SET(full_render, 1);

    uint8_t *list_buffer_limit = list_buffer + count_of(list_buffer);
    if (!inhelpscreens) {
        if (was_in_help) {
            next_video_type = gamestate == GS_LEVEL ? VIDEO_TYPE_DOUBLE : VIDEO_TYPE_SINGLE;
            wipestate = WIPESTATE_NONE;
            post_wipecount = 0;
            sub_gamestate = 0;
        }
        switch (wipestate) {
            case WIPESTATE_NONE: {
                pd_mark(122);
                dbg_wipe_skip3_ticks = 0;
                if (wipe_start) {
                    pd_mark(123);
                    if (gamestate != GS_LEVEL) {
                        render_frame_index ^= 1;
                        render_frame_buffer = frame_buffer[render_frame_index];
                        I_VideoBuffer = render_frame_buffer;
                        draw_fullscreen_background(0, MAIN_VIEWHEIGHT - 32);
                    }
                    if (next_video_type == VIDEO_TYPE_DOUBLE) {
                        draw_stbar_on_framebuffer(render_frame_index, false);
                    }
                    clip_columns(0, MAIN_VIEWHEIGHT - 32 - 1);
                    next_video_type = VIDEO_TYPE_WIPE;
                    memset(cached_flat_picnum, -1, sizeof(cached_flat_picnum));
                    wipe_yoffsets_raw = (int16_t *) (list_buffer_limit - 4096);
                    wipe_yoffsets = list_buffer_limit - 4096 + SCREENWIDTH * 2;

                    memset(wipe_yoffsets, 0, SCREENWIDTH);
                    wipe_yoffsets_raw[0] = -6;
                    for (int i = 1; i < SCREENWIDTH; i++) {
                        int r = (M_Random() % 3) - 1;
                        wipe_yoffsets_raw[i] = wipe_yoffsets_raw[i - 1] + r;
                        if (wipe_yoffsets_raw[i] > 0) wipe_yoffsets_raw[i] = 0;
                        else if (wipe_yoffsets_raw[i] == -12) wipe_yoffsets_raw[i] = -11;
                    }
                    wipe_linelookup = (uint32_t *) (wipe_yoffsets + SCREENWIDTH);
                    uint screen_front = render_frame_index ^ 1;
                    uint32_t base;
#if PICO_ON_DEVICE
                    base = (uintptr_t) &frame_buffer[0][0];
#else
                    base = 0;
#endif
                    for (int i = 0; i < SCREENHEIGHT; i++) {
                        if (i < MAIN_VIEWHEIGHT)
                            wipe_linelookup[i] = base + screen_front * SCREENWIDTH * MAIN_VIEWHEIGHT + i * SCREENWIDTH;
                        else
                            wipe_linelookup[i] =
                                    base + (screen_front ^ 1) * SCREENWIDTH * MAIN_VIEWHEIGHT + (i - 32) * SCREENWIDTH;
                    }
                    wipestate = WIPESTATE_SKIP1;
                    wipe_min = 0;
                }
                break;
            }
            case WIPESTATE_SKIP1: {
                pd_mark(124);
                wipestate = WIPESTATE_REDRAW2;
                break;
            }
            case WIPESTATE_REDRAW1: {
                pd_mark(125);
                clip_columns(MAIN_VIEWHEIGHT - 32, MAIN_VIEWHEIGHT - 1);
                if (gamestate != GS_LEVEL) {
                    draw_fullscreen_background(MAIN_VIEWHEIGHT - 32, MAIN_VIEWHEIGHT);
                }
                wipestate = WIPESTATE_SKIP2;
                break;
            }
            case WIPESTATE_SKIP2: {
                pd_mark(126);
                if (wipe_min > 64) wipestate = WIPESTATE_REDRAW2;
                break;
            }
            case WIPESTATE_REDRAW2: {
                pd_mark(127);
                if (gamestate == GS_LEVEL) {
                    draw_stbar_on_framebuffer(render_frame_index ^ 1, true);
                } else {
                    draw_fullscreen_background(MAIN_VIEWHEIGHT, SCREENHEIGHT);
                }
                wipestate = WIPESTATE_SKIP3;
                dbg_wipe_skip3_ticks = 0;
                break;
            }
            case WIPESTATE_SKIP3: {
                pd_mark(128);
                dbg_wipe_skip3_ticks++;
                if (wipe_min >= 200 || dbg_wipe_skip3_ticks >= 30) {
                    next_video_type = gamestate == GS_LEVEL ? VIDEO_TYPE_DOUBLE : VIDEO_TYPE_SINGLE;
                    wipestate = WIPESTATE_NONE;
                    post_wipecount = 0;
                }
                break;
            }
        }
    }
    I_VideoBuffer = render_frame_buffer;
    if (wipestate) list_buffer_limit -= 4096;
    uint8_t *this_time_limit = std::min(list_buffer_limit, last_list_buffer_limit);
    if (cached_flat0 != this_time_limit - 4096) {
        cached_flat0 = this_time_limit - 4096;
        memset(cached_flat_picnum, -1, sizeof(cached_flat_picnum));
    }
    last_list_buffer_limit = list_buffer_limit;

    int new_cache_flat_slots = 1 + ((int)(cached_flat0 - list_buffer - render_col_count * sizeof(pd_column))) / 4096;
    if (new_cache_flat_slots < 1) {
        int render_col_limit = (cached_flat0 - list_buffer ) / sizeof(pd_column);
        new_cache_flat_slots = 1;
        uh_oh_discard_columns(render_col_limit);
    } else if (render_col_count == RENDER_COL_MAX) {
        static int foo;
        (void)foo;
    }
    for(int i=cached_flat_slots; i<new_cache_flat_slots; i++) {
        cached_flat_picnum[i] = 0xff;
    }
    cached_flat_slots = new_cache_flat_slots;

    if (showing_help) {
        memset(column_heads, -1, sizeof(column_heads));
    } else {
        for (uint i = 0; i < count_of(not_fully_covered_cols); i++) {
            if (not_fully_covered_cols[i]) {
                for (int j = 0; j < 32; j++) {
                    if (not_fully_covered_cols[i] & (1u << j)) {
                        uint32_t *dest = (uint32_t *) (render_frame_buffer + i * 4 * 32 + j * 4 +
                                                       not_fully_covered_yl * SCREENHEIGHT);
                        for (int y = not_fully_covered_yl; y <= not_fully_covered_yh; y++, dest += SCREENWIDTH / 4) {
                            *dest = 0;
                        }
                    }
                }
            }
        }
    }
    pd_mark(13);
    int16_t fr_list = predraw_visplanes();
    pd_mark(131);

#if !USE_CORE1_FOR_FLATS
    draw_visplanes(fr_list);
#else
    core1_fr_list = fr_list;
    sem_release(&core1_do_flats);
#endif
    re_sort_regular_columns_by_fd_num();
    pd_mark(132);
#if USE_CORE1_FOR_REGULAR
    sem_release(&core1_do_regular);
#endif
    draw_regular_columns(0);
    pd_mark(133);
#if !DEMO1_ONLY
    if (gamestate == GS_FINALE && finalestage == F_STAGE_CAST && !wipestate) {
        int sprite_lump = F_CastSprite();
        draw_cast_sprite(sprite_lump);
    }
#endif
    pd_mark(14);
    sem_release(&core0_done);
    while (!sem_try_acquire(&core1_done)) {
        pd_mark(141);
        pd_watchdog_poll("wait_core1_done");
    }
    pd_mark(15);
    draw_fuzz_columns();
    pd_mark(151);
    DEBUG_PINS_CLR(full_render, 1);
    NetUpdate();
    pd_mark(152);

    if (gamestate == GS_FINALE) {
        pd_mark(153);
        V_BeginPatchList(vpatchlists->framebuffer);
        F_Drawer();
        draw_framebuffer_patches_fullscreen();
    }
    V_BeginPatchList(vpatchlists->overlays[render_overlay_index]);
    if (!showing_help) {
        was_in_help = false;
        switch (gamestate) {
            case GS_LEVEL:
                pd_mark(154);
                if (!wipestate) {
                    if (automapactive)
                        AM_Drawer();
                    ST_Drawer(false, !pre_wipe_state);
                    sub_gamestate = 0;
                    next_video_type = VIDEO_TYPE_DOUBLE;
                }
                break;

            case GS_INTERMISSION: {
                pd_mark(155);
                static int16_t *wipe_yoffsets_raw;
                if (!wipestate && post_wipecount < 2) {
                    if (post_wipecount == 1 && wi_background_patch_num) {
                        draw_splash(wi_background_patch_num, 0, MAIN_VIEWHEIGHT, frame_buffer[render_frame_index]);
                        draw_splash(wi_background_patch_num, MAIN_VIEWHEIGHT, SCREENHEIGHT,
                                    frame_buffer[render_frame_index ^ 1] + (MAIN_VIEWHEIGHT - 32) * SCREENWIDTH);
                    }
                    post_wipecount++;
                }
                if (pre_wipe_state) {
                    V_BeginPatchList(vpatchlists->framebuffer);
                }
                if (!wipestate) WI_Drawer();
                if (pre_wipe_state) {
                    draw_framebuffer_patches_fullscreen();
                }
                break;
            }
            case GS_FINALE: {
                pd_mark(156);
#if !DEMO1_ONLY
                if (finalestage==F_STAGE_ARTSCREEN && !F_ArtScreenLumpName() && !wipestate) {
                    static uint16_t last_scroll;
                    int scroll = SCREENWIDTH - F_BunnyScrollPos();
                    if (last_scroll > scroll) last_scroll = 0;
                    if (scroll > last_scroll) {
                        next_video_scroll = list_buffer + SCREENHEIGHT * render_frame_index;
                        int patch_num = W_GetNumForName("PFUB2");
                        if (scroll != SCREENWIDTH) {
                            draw_splash(patch_num, 0, SCREENHEIGHT, next_video_scroll, SCREENWIDTH - 1 - scroll);
                        }
                        last_scroll++;
                    } else {
                        next_video_scroll = nullptr;
                    }
                    F_BunnyDrawPatches();
                } else {
                    next_video_scroll = nullptr;
                }
#endif
                break;
            }
            case GS_DEMOSCREEN: {
                pd_mark(157);
                if (!wipestate) {
                    static bool warmup_done;
                    if (!warmup_done) {
                        draw_stbar_on_framebuffer(render_frame_index, false);
                        warmup_done = true;
                    }
                    int pnum = W_GetNumForName(pagename);
                    assert(pnum);
                    maybe_draw_single_screen(pnum);
                }
                break;
            }
        }
    } else {
        pd_mark(158);
        static const char *last_name;
        if (!was_in_help) {
            next_video_type = VIDEO_TYPE_SINGLE;
            last_name = NULL;
            was_in_help = true;
        }
        if (gamestate == GS_LEVEL) {
            ST_doPaletteStuff();
        }
        const char *name = nullptr;
        switch (inhelpscreens & 127) {
            case 1:
                name = "HELP1";
                break;
            case 2:
                name = "HELP2";
                break;
            case 3:
                name = "HELP";
                break;
        }
        if (name) {
            if (last_name != name) {
                sub_gamestate = 0;
                last_name = name;
            }
            int pnum = W_GetNumForName(name);
            maybe_draw_single_screen(pnum);
        }
    }
    pd_mark(159);
    ST_FpsDrawer(-1);

    bool render_menu_etc_to_fb = !advancedemo && !pre_wipe_state && next_video_type == VIDEO_TYPE_DOUBLE && !inhelpscreens;
    if (render_menu_etc_to_fb) {
        V_BeginPatchList(vpatchlists->framebuffer);
    }

    if (!pre_wipe_state && !wipestate && gamestate == GS_LEVEL && gametic && !inhelpscreens) {
        pd_mark(160);
        HU_Drawer();
    }
#if !DEMO1_ONLY
    if (gamestate == GS_FINALE && finalestage == F_STAGE_CAST && !wipestate) {
        pd_mark(161);
        F_CastDrawer();
    }
#endif
    pd_mark(162);
    M_Drawer();

    if (render_menu_etc_to_fb) {
        pd_mark(163);
        V_RestoreBuffer();
        V_DrawPatchList(vpatchlists->framebuffer);
    }
    if (pre_wipe_state == PRE_WIPE_EXTRA_FRAME_NEEDED) {
        pre_wipe_state = PRE_WIPE_EXTRA_FRAME_DONE;
    }

    next_frame_index = render_frame_index;
    next_overlay_index = render_overlay_index;
    render_overlay_index ^= 1;
#if !DEMO1_ONLY
    if (next_video_type == VIDEO_TYPE_SINGLE && gamestate != GS_FINALE) {
        next_video_scroll = nullptr;
    }
#endif
    pd_mark(16);
    sem_release(&render_frame_ready);
    pd_mark(17);
    DEBUG_PINS_CLR(start_end, 2);
}

void pd_core1_loop() {
#if PICO_ON_DEVICE
    pd_mark(20);
    sem_acquire_blocking(&core1_wake);
    pd_mark(21);
#if USE_CORE1_FOR_FLATS
    while (!sem_acquire_timeout_ms(&core1_do_flats, 1)) {
        pd_mark(211);
        SafeUpdateSound();
    }
    pd_mark(22);
    interp_in_use = true;
    draw_visplanes(core1_fr_list);
    interp_in_use = false;
    pd_mark(23);
#if USE_CORE1_FOR_REGULAR
    while (!sem_acquire_timeout_ms(&core1_do_regular, 1)) {
        pd_mark(231);
        SafeUpdateSound();
    }
    pd_mark(24);
    draw_regular_columns(1);
    pd_mark(25);
#endif
#endif
    while (!sem_acquire_timeout_ms(&core0_done, 1)) {
        pd_mark(251);
        SafeUpdateSound();
    }
    pd_mark(26);
#endif
    sem_release(&core1_done);
    pd_mark(27);
}

#if PICO_ON_DEVICE
extern "C" {
#include "i_picosound.h"
}
static uint8_t old_video_type;
void pd_start_save_pause(void) {
    pd_mark(600);
    I_PicoSoundFade(false);
    while (!sem_available(&display_frame_freed) || I_PicoSoundFading()) {
        pd_mark(601);
        I_UpdateSound();
        pd_watchdog_poll("save_pause_wait1");
    }
    sem_acquire_blocking(&display_frame_freed);
    old_video_type = next_video_type;
    if (old_video_type == VIDEO_TYPE_DOUBLE) {
        draw_stbar_on_framebuffer(render_frame_index ^ 1, false);
    }
    next_video_type = VIDEO_TYPE_SAVING;
    sem_release(&render_frame_ready);
    while (!sem_available(&display_frame_freed)) {
        pd_mark(602);
        I_UpdateSound();
        pd_watchdog_poll("save_pause_wait2");
    }
    sem_acquire_blocking(&display_frame_freed);
    pd_mark(603);
}

void pd_end_save_pause(void) {
    pd_mark(610);
    next_video_type = old_video_type;
    sem_release(&render_frame_ready);
    I_PicoSoundFade(true);
    while (I_PicoSoundFading()) {
        pd_mark(611);
        I_UpdateSound();
        pd_watchdog_poll("save_pause_end");
    }
    pd_mark(612);
}

#endif

#pragma GCC pop_options

void th_bit_overrun(th_bit_input *bi) {
    pd_mark(999);
    panic("BIT OVERRUN");
}

uint8_t *pd_get_work_area(uint32_t *size) {
    *size = last_list_buffer_limit - list_buffer;
    return list_buffer;
}

#if !DEMO1_ONLY
void draw_cast_sprite(int sprite_lump) {
    dbg_last_patch_num = sprite_lump;
    pd_mark(700);
    boolean flip;
    if (sprite_lump < 0) {
        sprite_lump = -1 - sprite_lump;
        flip = true;
    } else {
        flip = false;
    }
    vissprite_t avis;
    vissprite_t *vis = &avis;
    vis->mobjflags = 0;

    int ypos = (145 << FRACBITS) - sprite_topoffset(sprite_lump);
    vis->texturemid = ((SCREENHEIGHT / 2) << FRACBITS) + FRACUNIT / 2 - ypos;
    vis->x1 = SCREENWIDTH / 2 - (sprite_offset(sprite_lump) >> FRACBITS);
    vis->x2 = vis->x1 + ((sprite_width(sprite_lump) - 1) >> FRACBITS);
    vis->scale = pspritescale << detailshift;

    if (flip) {
        vis->xiscale = -pspriteiscale;
        vis->startfrac = sprite_width(sprite_lump) - 1;
    } else {
        vis->xiscale = pspriteiscale;
        vis->startfrac = 0;
    }

    vis->patch = sprite_lump;
    vis->colormap = 0;

    pd_flag |= 2;
    R_DrawVisSprite(vis, 0, 0);
    pd_flag &= ~2;

    uint8_t buffer[WHD_PATCH_MAX_WIDTH * 3];
    int16_t head = -1;
    const int height = MAIN_VIEWHEIGHT - 32;
    for (int x = 0; x < SCREENWIDTH; x++) {
        int16_t i = column_heads[x];
        while (i >= 0) {
            auto &c = render_cols[i];
            int16_t fd_next = head;
            head = (x >> 8) ? (i | 0x8000) : i;
            i = c.next;
            c.x = x;
            if (c.yh>167-32) c.yh = 167-32;
            c.next = fd_next;
        }
    }
    render_frame_buffer = frame_buffer[render_frame_index ^ 1];
    const int top = 41;
    draw_splash(W_GetNumForName("BOSSBACK"), top, top + height, render_frame_buffer);
    draw_patch_columns(firstspritelump+sprite_lump, head, (int16_t *) buffer, buffer + WHD_PATCH_MAX_WIDTH * 2, 0);

    static_assert(top + height > MAIN_VIEWHEIGHT, "");
    memcpy(frame_buffer[render_frame_index] + top * SCREENWIDTH, render_frame_buffer, (MAIN_VIEWHEIGHT - top) * SCREENWIDTH);
    memcpy(render_frame_buffer + (MAIN_VIEWHEIGHT-32) * SCREENWIDTH, render_frame_buffer + (MAIN_VIEWHEIGHT - top) * SCREENWIDTH, (top + height - MAIN_VIEWHEIGHT) * SCREENWIDTH);
    pd_mark(701);
}
#endif
