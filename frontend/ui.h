#pragma once

#include <stdbool.h>

#include <SDL3/SDL.h>

#ifdef __cplusplus
extern "C" {
#endif

void ui_init(SDL_Window *window, SDL_Renderer *renderer);
void ui_shutdown(void);
// Sizes the window for the LCD at a scale plus the menu bar, and the terminal beside it when that
// is shown.
void ui_fit_window(float scale);
// The width the terminal takes at the window's right, in render pixels.
float ui_side_width(void);
// True when the event belongs to the UI, such as a key typed into one of its text fields.
bool ui_event(const SDL_Event *e);
// True while a text field, the terminal or a window such as Settings has the keyboard rather than
// the PicoCalc.
bool ui_wants_keyboard(void);
void ui_drop_file(const char *path);
// Saves a screenshot and shows over the LCD where it went, or why it failed.
void ui_screenshot(void);
// Puts the LCD's image on the clipboard and says so over the LCD.
void ui_copy_screen(void);
// Flashes the UF2 given on the command line, or the last one flashed, again from its file.
void ui_reflash(void);
// Shows the LCD alone, without the menu bar and terminal, or shows them again.
void ui_toggle_screen_only(void);
// Starts recording the LCD to a GIF in the screenshot folder, or stops and saves it.
void ui_record_gif(void);
// Must come before every restart, so that a failed one can show what went wrong.
void ui_restarting(void);
// True once after Restart + F1 is chosen, for the restart it asked for to hold the key.
bool ui_take_boot_key(void);
// Lays out this frame's UI and returns the height of the menu bar in render pixels.
float ui_frame(void);
void ui_render(void);

#ifdef __cplusplus
}
#endif
