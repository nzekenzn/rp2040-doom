#ifndef _ST7789_H_
#define _ST7789_H_

#include <stdint.h>
#include <stdbool.h>

#define ST7789_WIDTH  320
#define ST7789_HEIGHT 240

#define ST7789_PIN_MISO 16
#define ST7789_PIN_CS   17
#define ST7789_PIN_SCK  18
#define ST7789_PIN_MOSI 19
#define ST7789_PIN_DC   20
#define ST7789_PIN_RST  21

void st7789_init(void);
void st7789_fill(uint16_t color_be);
void st7789_show_loading(void);
void st7789_draw_rgb565_region(int x, int y, int w, int h, const uint16_t *pixels_be);

#endif
