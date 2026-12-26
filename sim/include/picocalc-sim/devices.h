#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PICOCALC_SIM_LCD_WIDTH 320
#define PICOCALC_SIM_LCD_HEIGHT 320

typedef struct {
    unsigned sck, mosi, miso, cs;
} picocalc_sim_spi_pins_t;

typedef struct st7365p st7365p_t;
st7365p_t *st7365p_create(picocalc_sim_spi_pins_t pins, unsigned dc_pin, unsigned rst_pin);
// Composes what the panel shows (scroll, inversion, sleep, backlight) into 320x320 ARGB8888.
void st7365p_render(st7365p_t *lcd, uint32_t *argb, uint8_t backlight);
uint32_t st7365p_generation(st7365p_t *lcd);
void st7365p_destroy(st7365p_t *lcd);

typedef struct southbridge southbridge_t;
// Takes the firmware from picocalc_sim_opts.kbd_firmware.
southbridge_t *southbridge_create(unsigned sda_pin, unsigned scl_pin, uint8_t addr);
// Whether --kbd-firmware knows a firmware by this name: 1.2, 1.4, 1.6, 1.7 or jcs.
bool southbridge_firmware_known(const char *name);
// key is the unshifted code of a physical key; the model applies Shift and Caps Lock itself.
void southbridge_key(southbridge_t *sb, uint8_t key, bool pressed);
void southbridge_tick(southbridge_t *sb);
// Cuts the PicoCalc's power, as the controller does when asked to or when its power button is held.
void southbridge_power_off(southbridge_t *sb, const char *reason);
uint8_t southbridge_lcd_backlight(southbridge_t *sb);
uint8_t southbridge_kbd_backlight(southbridge_t *sb);
bool southbridge_caps_lock(southbridge_t *sb);
bool southbridge_shift_held(southbridge_t *sb);
void southbridge_set_battery(southbridge_t *sb, uint8_t percent, bool charging);
// How many emulated minutes a full battery lasts, and an empty one takes to charge; 0 keeps the
// level where it is set.
void southbridge_set_battery_life(southbridge_t *sb, double minutes);
// The level the controller reports now.
uint8_t southbridge_battery(southbridge_t *sb);

// Records the LCD to path as an animated GIF in emulated time, a frame whenever it changes, looked
// at every 20 ms, until picocalc_gif_close or the machine stops; why says what went wrong.
bool picocalc_gif_record(const char *path, char *why, size_t whylen);
bool picocalc_gif_recording(void);
// Finishes the file; it is complete once this returns.
void picocalc_gif_close(void);
// From the emulation thread between slices, with the machine locked.
void picocalc_gif_sample(st7365p_t *lcd, southbridge_t *sb);
uint32_t southbridge_generation(southbridge_t *sb);
void southbridge_destroy(southbridge_t *sb);

typedef struct sdcard sdcard_t;
sdcard_t *sdcard_create(picocalc_sim_spi_pins_t pins, int detect_pin);
bool sdcard_insert(sdcard_t *sd, const char *image_path);
void sdcard_eject(sdcard_t *sd);
void sdcard_flush(sdcard_t *sd);
bool sdcard_present(sdcard_t *sd);
// Takes MS[:EVERY] into picocalc_sim_opts, as --card-busy does; false if it is not that.
bool sdcard_parse_busy(const char *text);
// Closes the image without the card-detect pin seeing it leave.
void sdcard_destroy(sdcard_t *sd);

// The mainboard's filters on the two audio pins, as 48 kHz stereo; it costs nothing until it is
// recorded or played.
typedef struct picocalc_audio picocalc_audio_t;
picocalc_audio_t *picocalc_audio_create(unsigned left_pin, unsigned right_pin);
// Writes everything from now on to a WAV file, in emulated time, ending any earlier recording.
bool picocalc_audio_record(picocalc_audio_t *a, const char *wav_path);
bool picocalc_audio_recording(picocalc_audio_t *a);
void picocalc_audio_close(picocalc_audio_t *a);
// Starts filling the playback buffer that picocalc_audio_pull empties, from the host's audio thread.
bool picocalc_audio_play(picocalc_audio_t *a);
// Fills n stereo frames, padding with silence while the buffer builds up; returns frames that
// came from the device.
size_t picocalc_audio_pull(picocalc_audio_t *a, int16_t *frames, size_t n);
// Finishes any recording; nothing may be pulling.
void picocalc_audio_destroy(picocalc_audio_t *a);

// The mainboard's PSRAM, an ESP-PSRAM64H on GPIOs; sio_pins are SIO0 (SI) to SIO3.
typedef struct esp_psram esp_psram_t;
esp_psram_t *esp_psram_create(unsigned cs_pin, unsigned sck_pin, const unsigned sio_pins[4]);
void esp_psram_destroy(esp_psram_t *p);

typedef struct picocalc {
    st7365p_t *lcd;
    southbridge_t *sb;
    sdcard_t *sd;
    picocalc_audio_t *audio;
    esp_psram_t *psram;
} picocalc_t;

extern picocalc_t picocalc_sim_picocalc;
bool picocalc_board_init(void);
// From the emulation thread after each slice, with the machine locked.
void picocalc_board_slice(void);
// Frees the devices picocalc_board_init made; the machine drops their pin registrations.
void picocalc_board_free(void);

#ifdef __cplusplus
}
#endif
