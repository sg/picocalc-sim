#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// Such as "v1.2.3", or "v1.2.3-4-gabcdef0-dirty" between releases.
extern const char picocalc_sim_version[];

int picocalc_sim_frontend_sdl_run(void);
int picocalc_sim_frontend_headless_run(void);
bool picocalc_sim_frontend_sdl_available(void);

void picocalc_sim_script_start(const char *path);

bool picocalc_sim_png_write(const char *path, const uint32_t *argb, int width, int height);
// The image as a PNG or BMP file's bytes, which the caller frees; NULL if memory runs out.
uint8_t *picocalc_sim_png_encode(const uint32_t *argb, int width, int height, size_t *len);
uint8_t *picocalc_sim_bmp_encode(const uint32_t *argb, int width, int height, size_t *len);
// What the LCD shows, PICOCALC_SIM_LCD_WIDTH by PICOCALC_SIM_LCD_HEIGHT; false while the machine is
// stopped.
bool picocalc_sim_lcd_grab(uint32_t *pixels);
// Saves the LCD as a PNG; on failure, why (if not NULL) says what went wrong.
bool picocalc_sim_screenshot(const char *path, char *why, size_t whylen);
// A timestamped PNG in the screenshot directory: path gets its full path, written or not.
bool picocalc_sim_screenshot_auto(char *path, size_t pathlen, char *why, size_t whylen);
// The full path of a new timestamped file with extension ext in the screenshot directory.
void picocalc_sim_shot_path(char *path, size_t pathlen, const char *ext);

// A TCP server at [ADDR:]PORT for a terminal program on UART0's or UART1's far end, in place of the
// one it had, or none for NULL or ""; false, with why, if the spec is wrong or it cannot listen.
bool picocalc_sim_uart_tcp_open(int uart, const char *spec, char *why, size_t whylen);
// Whether spec is [ADDR:]PORT, with an IPv4 ADDR or *, and the address and port it gives.
bool picocalc_sim_uart_tcp_parse(const char *spec, uint32_t *ip, uint16_t *port);
// Where the UART's server listens and who is connected, or why it is not listening; "" if off.
void picocalc_sim_uart_tcp_status(int uart, char *text, size_t len);
// Passes what the firmware sent on the UART to its TCP client, if it has one.
void picocalc_sim_uart_tcp_out(int uart, const uint8_t *data, size_t len);

// The GDB server at [ADDR:]PORT in place of the one there was, or none for NULL or ""; false, with
// why, if the spec is wrong or it cannot listen.
bool picocalc_sim_gdb_open(const char *spec, char *why, size_t whylen);
// Where the GDB server listens and who is connected, or why it is not listening; "" if off.
void picocalc_sim_gdb_status(char *text, size_t len);

// Physical key presses on the PicoCalc keyboard, as a person would make them.
void picocalc_sim_keys_press(uint8_t key);
void picocalc_sim_keys_release(uint8_t key);
// The PicoCalc key that types c, and whether Shift has to be held for it; false if it has none.
bool picocalc_sim_keys_for_char(char c, uint8_t *key, bool *shift);
// Types one character, pressing Shift around it when the PicoCalc needs it; false if it has no key.
bool picocalc_sim_keys_type_char(char c, unsigned hold_ms, unsigned gap_ms);
// Presses a chord such as "ctrl+alt+del", "shift+up", "brk" or "enter".
bool picocalc_sim_keys_chord(const char *spec, unsigned hold_ms);

const char *picocalc_sim_window_title(void);

// The window's settings file in the data directory. Loading sets picocalc_sim_opts from it, except
// for the long options named in cli, which the command line gave.
void picocalc_sim_settings_load(const char *const *cli, int ncli);
const char *picocalc_sim_settings_get(const char *key);
// A NULL value removes the setting.
void picocalc_sim_settings_set(const char *key, const char *value);
void picocalc_sim_settings_set_list(const char *key, const char *const *values, int n);
bool picocalc_sim_settings_save(void);

// The Debugger window's setup for each firmware, kept in debugger.ini in the data directory: the
// commands that set its breakpoints and stops, and its Watch list. Returns how many lines the
// firmware's setup has, in *lines until picocalc_sim_setup_free.
int picocalc_sim_setup_get(const char *firmware, char ***lines);
void picocalc_sim_setup_free(char **lines, int n);
// Replaces the firmware's setup, putting it first in the file; no lines removes it.
bool picocalc_sim_setup_put(const char *firmware, const char *const *lines, int n);

#ifdef __cplusplus
}
#endif
