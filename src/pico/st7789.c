#include "st7789.h"

#include <string.h>
#include "pico/stdlib.h"
#include "hardware/spi.h"
#include "hardware/gpio.h"

#define ST7789_SPI_INST spi0
#define ST7789_BAUDRATE  (24000000u)

#define CMD_SWRESET 0x01
#define CMD_SLPOUT  0x11
#define CMD_NORON   0x13
#define CMD_INVON   0x21
#define CMD_INVOFF  0x20
#define CMD_DISPON  0x29
#define CMD_CASET   0x2A
#define CMD_RASET   0x2B
#define CMD_RAMWR   0x2C
#define CMD_MADCTL  0x36
#define CMD_COLMOD  0x3A

static inline uint16_t rgb565_be(uint8_t r, uint8_t g, uint8_t b)
{
    uint16_t v = (uint16_t)(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
    return (uint16_t)((v >> 8) | (v << 8));
}

static inline void cs_low(void)
{
    gpio_put(ST7789_PIN_CS, 0);
}

static inline void cs_high(void)
{
    gpio_put(ST7789_PIN_CS, 1);
}

static inline void dc_cmd(void)
{
    gpio_put(ST7789_PIN_DC, 0);
}

static inline void dc_data(void)
{
    gpio_put(ST7789_PIN_DC, 1);
}

static void write_cmd(uint8_t cmd)
{
    cs_low();
    dc_cmd();
    spi_write_blocking(ST7789_SPI_INST, &cmd, 1);
    cs_high();
}

static void write_cmd_data(uint8_t cmd, const uint8_t *data, size_t len)
{
    cs_low();
    dc_cmd();
    spi_write_blocking(ST7789_SPI_INST, &cmd, 1);
    if (len > 0 && data != NULL) {
        dc_data();
        spi_write_blocking(ST7789_SPI_INST, data, len);
    }
    cs_high();
}

static void set_addr_window(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
    uint8_t col_buf[4] = {
        (uint8_t)(x0 >> 8), (uint8_t)(x0 & 0xFFu),
        (uint8_t)(x1 >> 8), (uint8_t)(x1 & 0xFFu)
    };
    uint8_t row_buf[4] = {
        (uint8_t)(y0 >> 8), (uint8_t)(y0 & 0xFFu),
        (uint8_t)(y1 >> 8), (uint8_t)(y1 & 0xFFu)
    };
    write_cmd_data(CMD_CASET, col_buf, sizeof(col_buf));
    write_cmd_data(CMD_RASET, row_buf, sizeof(row_buf));
    write_cmd(CMD_RAMWR);
}

static void hardware_reset(void)
{
    gpio_put(ST7789_PIN_RST, 0);
    sleep_ms(30);
    gpio_put(ST7789_PIN_RST, 1);
    sleep_ms(120);
}

void st7789_init(void)
{
    spi_init(ST7789_SPI_INST, ST7789_BAUDRATE);
    spi_set_format(ST7789_SPI_INST, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);

    gpio_set_function(ST7789_PIN_SCK, GPIO_FUNC_SPI);
    gpio_set_function(ST7789_PIN_MOSI, GPIO_FUNC_SPI);
    gpio_set_function(ST7789_PIN_MISO, GPIO_FUNC_SPI);

    gpio_init(ST7789_PIN_CS);
    gpio_set_dir(ST7789_PIN_CS, GPIO_OUT);
    gpio_put(ST7789_PIN_CS, 1);

    gpio_init(ST7789_PIN_DC);
    gpio_set_dir(ST7789_PIN_DC, GPIO_OUT);
    gpio_put(ST7789_PIN_DC, 1);

    gpio_init(ST7789_PIN_RST);
    gpio_set_dir(ST7789_PIN_RST, GPIO_OUT);
    gpio_put(ST7789_PIN_RST, 1);

    hardware_reset();

    write_cmd(CMD_SWRESET);
    sleep_ms(150);

    write_cmd(CMD_SLPOUT);
    sleep_ms(120);

    uint8_t colmod = 0x55; /* 16-bit/pixel RGB565 */
    write_cmd_data(CMD_COLMOD, &colmod, 1);

    /* 320x240 landscape */
    uint8_t madctl = 0x60;
    write_cmd_data(CMD_MADCTL, &madctl, 1);

    write_cmd(CMD_INVON);
    write_cmd(CMD_NORON);
    sleep_ms(10);
    write_cmd(CMD_DISPON);
    sleep_ms(30);
}

void st7789_fill(uint16_t color_be)
{
    uint16_t line[ST7789_WIDTH];
    for (int i = 0; i < ST7789_WIDTH; i++) {
        line[i] = color_be;
    }

    set_addr_window(0, 0, ST7789_WIDTH - 1, ST7789_HEIGHT - 1);
    cs_low();
    dc_data();
    for (int y = 0; y < ST7789_HEIGHT; y++) {
        spi_write_blocking(ST7789_SPI_INST, (const uint8_t *)line, sizeof(line));
    }
    cs_high();
}

static const uint8_t *glyph_8x8(char ch)
{
    static const uint8_t glyph_L[8] = { 0x60, 0x60, 0x60, 0x60, 0x60, 0x60, 0x60, 0x7E };
    static const uint8_t glyph_O[8] = { 0x3C, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x3C };
    static const uint8_t glyph_A[8] = { 0x18, 0x3C, 0x66, 0x66, 0x7E, 0x66, 0x66, 0x66 };
    static const uint8_t glyph_D[8] = { 0x78, 0x6C, 0x66, 0x66, 0x66, 0x66, 0x6C, 0x78 };
    static const uint8_t glyph_I[8] = { 0x7E, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x7E };
    static const uint8_t glyph_N[8] = { 0x66, 0x76, 0x7E, 0x7E, 0x6E, 0x66, 0x66, 0x66 };
    static const uint8_t glyph_G[8] = { 0x3C, 0x66, 0x60, 0x6E, 0x66, 0x66, 0x66, 0x3E };
    static const uint8_t glyph_space[8] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };

    switch (ch) {
        case 'L': return glyph_L;
        case 'O': return glyph_O;
        case 'A': return glyph_A;
        case 'D': return glyph_D;
        case 'I': return glyph_I;
        case 'N': return glyph_N;
        case 'G': return glyph_G;
        default:  return glyph_space;
    }
}

void st7789_show_loading(void)
{
    const char *text = "LOADING";
    const int scale = 4;
    const int char_w = 8 * scale;
    const int spacing = 4 * scale;
    const int len = 7;
    const int total_w = len * char_w + (len - 1) * spacing;
    const int total_h = 8 * scale;
    const int start_x = (ST7789_WIDTH - total_w) / 2;
    const int start_y = (ST7789_HEIGHT - total_h) / 2;

    uint16_t bg_be = rgb565_be(0x00, 0x00, 0x80);
    uint16_t fg_be = rgb565_be(0xFF, 0xFF, 0xFF);

    st7789_fill(bg_be);

    uint16_t row_buf[ST7789_WIDTH];
    for (int y = 0; y < ST7789_HEIGHT; y++) {
        for (int x = 0; x < ST7789_WIDTH; x++) {
            row_buf[x] = bg_be;
        }
        if (y >= start_y && y < start_y + total_h) {
            int gy = (y - start_y) / scale;
            for (int c = 0; c < len; c++) {
                const uint8_t *g = glyph_8x8(text[c]);
                uint8_t bits = g[gy];
                int cx0 = start_x + c * (char_w + spacing);
                for (int gx = 0; gx < 8; gx++) {
                    if (bits & (0x80u >> gx)) {
                        for (int sx = 0; sx < scale; sx++) {
                            int px = cx0 + gx * scale + sx;
                            if (px >= 0 && px < ST7789_WIDTH) {
                                row_buf[px] = fg_be;
                            }
                        }
                    }
                }
            }
            set_addr_window(0, (uint16_t)y, ST7789_WIDTH - 1, (uint16_t)y);
            cs_low();
            dc_data();
            spi_write_blocking(ST7789_SPI_INST, (const uint8_t *)row_buf, sizeof(row_buf));
            cs_high();
        }
    }

    sleep_ms(300);
}

void st7789_draw_rgb565_region(int x, int y, int w, int h, const uint16_t *pixels_be)
{
    if (w <= 0 || h <= 0 || pixels_be == NULL) return;
    if (x < 0 || y < 0 || (x + w) > ST7789_WIDTH || (y + h) > ST7789_HEIGHT) return;

    set_addr_window((uint16_t)x, (uint16_t)y, (uint16_t)(x + w - 1), (uint16_t)(y + h - 1));
    cs_low();
    dc_data();
    spi_write_blocking(ST7789_SPI_INST, (const uint8_t *)pixels_be, (size_t)w * (size_t)h * sizeof(uint16_t));
    cs_high();
}
