// Draws known pictures on the PicoCalc's LCD a known time apart, for picocalc-sim's CI
// (ci/gif-test.sh), which records them with --gif and checks the file: the panel's power-on noise,
// then red, a white square, the square moved, and blue, 100 ms apart.
#include <stdio.h>

#include "hardware/gpio.h"
#include "hardware/spi.h"
#include "pico/stdlib.h"

#define LCD_SCK 10
#define LCD_TX 11
#define LCD_RX 12
#define LCD_CS 13
#define LCD_DC 14
#define LCD_RST 15

#define RED 0xf800
#define WHITE 0xffff
#define BLUE 0x001f

static void command(uint8_t cmd, const uint8_t *data, size_t n)
{
    gpio_put(LCD_CS, 0);
    gpio_put(LCD_DC, 0);
    spi_write_blocking(spi1, &cmd, 1);
    gpio_put(LCD_DC, 1);
    if (n)
        spi_write_blocking(spi1, data, n);
    gpio_put(LCD_CS, 1);
}

static void fill(unsigned x, unsigned y, unsigned w, unsigned h, uint16_t colour)
{
    const uint8_t cols[4] = {x >> 8, x & 0xff, (x + w - 1) >> 8, (x + w - 1) & 0xff};
    const uint8_t rows[4] = {y >> 8, y & 0xff, (y + h - 1) >> 8, (y + h - 1) & 0xff};
    command(0x2a, cols, 4);
    command(0x2b, rows, 4);
    static uint8_t line[2 * 320];
    for (unsigned i = 0; i < w; i++) {
        line[2 * i] = colour >> 8;
        line[2 * i + 1] = colour & 0xff;
    }
    const uint8_t ramwr = 0x2c;
    gpio_put(LCD_CS, 0);
    gpio_put(LCD_DC, 0);
    spi_write_blocking(spi1, &ramwr, 1);
    gpio_put(LCD_DC, 1);
    for (unsigned j = 0; j < h; j++)
        spi_write_blocking(spi1, line, 2 * w);
    gpio_put(LCD_CS, 1);
}

int main(void)
{
    stdio_init_all();
    spi_init(spi1, 62500000);
    gpio_set_function(LCD_SCK, GPIO_FUNC_SPI);
    gpio_set_function(LCD_TX, GPIO_FUNC_SPI);
    gpio_set_function(LCD_RX, GPIO_FUNC_SPI);
    const unsigned outs[] = {LCD_CS, LCD_DC, LCD_RST};
    for (unsigned i = 0; i < 3; i++) {
        gpio_init(outs[i]);
        gpio_set_dir(outs[i], GPIO_OUT);
        gpio_put(outs[i], 1);
    }
    gpio_put(LCD_RST, 0);
    sleep_ms(10);
    gpio_put(LCD_RST, 1);
    sleep_ms(120);
    command(0x11, NULL, 0);
    sleep_ms(120);
    command(0x3a, (const uint8_t[]){0x55}, 1);
    command(0x36, (const uint8_t[]){0x48}, 1);
    // This panel shows true colour with inversion on.
    command(0x21, NULL, 0);
    command(0x29, NULL, 0);
    printf("LCD NOISE\n");
    sleep_ms(100);
    fill(0, 0, 320, 320, RED);
    printf("LCD RED\n");
    sleep_ms(100);
    fill(20, 30, 40, 40, WHITE);
    printf("LCD SQUARE\n");
    sleep_ms(100);
    fill(20, 30, 40, 40, RED);
    fill(200, 220, 40, 40, WHITE);
    printf("LCD MOVED\n");
    sleep_ms(100);
    fill(0, 0, 320, 320, BLUE);
    printf("LCD DONE\n");
    for (;;)
        tight_loop_contents();
}
