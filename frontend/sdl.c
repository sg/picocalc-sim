#include "picocalc-sim/devices.h"
#include "picocalc-sim/frontend.h"
#include "picocalc-sim/keys.h"
#include "picocalc-sim/sim.h"

#ifndef PICOCALC_SIM_HAVE_SDL

bool picocalc_sim_frontend_sdl_available(void)
{
    return false;
}

int picocalc_sim_frontend_sdl_run(void)
{
    return picocalc_sim_frontend_headless_run();
}

#else

#include <math.h>
#include <stdio.h>
#include <string.h>

#include <SDL3/SDL.h>

#ifdef SDL_PLATFORM_WINDOWS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "ui.h"

bool picocalc_sim_frontend_sdl_available(void)
{
    return true;
}

typedef struct {
    SDL_Keycode sym;
    uint8_t key;
    bool synth_shift;
    // Typed from a character rather than a key; the oldest such is let go first. A character the
    // PicoCalc has no key for holds a place with key 0, so that its key-up lets go of nothing.
    bool from_char;
    unsigned seq;
} held_t;

static held_t held[32];
static int nheld;
static unsigned held_seq;

// Host keys the PicoCalc has no key for are sent as the Shift chords its keyboard uses for them.
static bool map_key(SDL_Keycode sym, uint8_t *key, bool *shift)
{
    *shift = false;
    if (sym >= 32 && sym < 127 && sym != SDLK_DELETE) {
        *key = (uint8_t)sym;
        return true;
    }
    switch (sym) {
    case SDLK_RETURN:
    case SDLK_KP_ENTER: *key = PC_KEY_ENTER; return true;
    case SDLK_BACKSPACE: *key = PC_KEY_BACKSPACE; return true;
    case SDLK_TAB: *key = PC_KEY_TAB; return true;
    case SDLK_ESCAPE: *key = PC_KEY_ESC; return true;
    case SDLK_DELETE: *key = PC_KEY_DEL; return true;
    case SDLK_UP: *key = PC_KEY_UP; return true;
    case SDLK_DOWN: *key = PC_KEY_DOWN; return true;
    case SDLK_LEFT: *key = PC_KEY_LEFT; return true;
    case SDLK_RIGHT: *key = PC_KEY_RIGHT; return true;
    case SDLK_F1: *key = PC_KEY_F1; return true;
    case SDLK_F2: *key = PC_KEY_F2; return true;
    case SDLK_F3: *key = PC_KEY_F3; return true;
    case SDLK_F4: *key = PC_KEY_F4; return true;
    case SDLK_F5: *key = PC_KEY_F5; return true;
    case SDLK_CAPSLOCK: *key = PC_KEY_CAPS_LOCK; return true;
    case SDLK_LSHIFT: *key = PC_KEY_LSHIFT; return true;
    case SDLK_RSHIFT: *key = PC_KEY_RSHIFT; return true;
    case SDLK_LCTRL:
    case SDLK_RCTRL: *key = PC_KEY_CTRL; return true;
    case SDLK_LALT:
    case SDLK_RALT: *key = PC_KEY_ALT; return true;
    case SDLK_F6: *key = PC_KEY_F1; *shift = true; return true;
    case SDLK_F7: *key = PC_KEY_F2; *shift = true; return true;
    case SDLK_F8: *key = PC_KEY_F3; *shift = true; return true;
    case SDLK_F9: *key = PC_KEY_F4; *shift = true; return true;
    case SDLK_F10: *key = PC_KEY_F5; *shift = true; return true;
    case SDLK_PAGEUP: *key = PC_KEY_UP; *shift = true; return true;
    case SDLK_PAGEDOWN: *key = PC_KEY_DOWN; *shift = true; return true;
    case SDLK_HOME: *key = PC_KEY_TAB; *shift = true; return true;
    case SDLK_END: *key = PC_KEY_DEL; *shift = true; return true;
    case SDLK_INSERT: *key = PC_KEY_ENTER; *shift = true; return true;
    case SDLK_PAUSE: *key = PC_KEY_ESC; *shift = true; return true;
    default: return false;
    }
}

// Restart + F1 holds the key itself from power-on, for as long as a boot loader may take to look.
#define BOOT_KEY_HOLD_US 3000000ull
static bool boot_key_down;

static void press(SDL_Keycode sym, uint8_t key, bool shift, bool from_char)
{
    if (nheld == (int)(sizeof(held) / sizeof(held[0])))
        return;
    bool synth = key && shift && !southbridge_shift_held(picocalc_sim_picocalc.sb);
    if (synth)
        picocalc_sim_keys_press(PC_KEY_LSHIFT);
    if (key)
        picocalc_sim_keys_press(key);
    held[nheld++] = (held_t){sym, key, synth, from_char, held_seq++};
}

static void release(int i)
{
    if (held[i].key)
        picocalc_sim_keys_release(held[i].key);
    if (held[i].synth_shift)
        picocalc_sim_keys_release(PC_KEY_LSHIFT);
    held[i] = held[--nheld];
}

static void key_down(SDL_Keycode sym)
{
    uint8_t key;
    bool shift;
    if (map_key(sym, &key, &shift))
        press(sym, key, shift, false);
}

static void key_up(SDL_Keycode sym)
{
    for (int i = 0; i < nheld; i++) {
        if (!held[i].from_char && held[i].sym == sym) {
            release(i);
            return;
        }
    }
}

#ifdef SDL_PLATFORM_WINDOWS
// Remote Desktop in its Unicode mode, and other tools that type for a person, send characters as
// VK_PACKET keystrokes, which carry no scancode for SDL to report a key from. TranslateMessage
// turns each into a WM_CHAR with the character, so the PicoCalc is typed from that instead.
static bool char_due;
static int ups_due;

static void char_up(void)
{
    int oldest = -1;
    for (int i = 0; i < nheld; i++)
        if (held[i].from_char && (oldest < 0 || held[i].seq < held[oldest].seq))
            oldest = i;
    if (oldest >= 0)
        release(oldest);
}

static bool SDLCALL windows_message(void *userdata, MSG *msg)
{
    (void)userdata;
    switch (msg->message) {
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        if (msg->wParam != VK_PACKET) {
            // The character of an ordinary key is SDL's to make text of.
            char_due = false;
            ups_due = 0;
            return true;
        }
        // Bit 30 is set on the repeats of a key held down, which the PicoCalc's keyboard lacks.
        if (!(msg->lParam & (1L << 30))) {
            TranslateMessage(msg);
            char_due = true;
        }
        return false;
    case WM_KEYUP:
    case WM_SYSKEYUP:
        if (msg->wParam != VK_PACKET)
            return true;
        if (char_due)
            ups_due++;
        else
            char_up();
        return false;
    case WM_CHAR:
        if (!char_due)
            return true;
        char_due = false;
        // A text field or the terminal takes the character as text, through SDL.
        bool to_ui = ui_wants_keyboard() || !picocalc_sim_machine_running();
        uint8_t key = 0;
        bool shift = false;
        if (to_ui || msg->wParam >= 0x80 || !picocalc_sim_keys_for_char((char)msg->wParam, &key, &shift))
            key = 0;
        press(0, key, shift, true);
        // A key let go before its character came, as a fast injection can, is let go now.
        for (; ups_due > 0; ups_due--)
            char_up();
        return to_ui;
    default:
        return true;
    }
}
#endif

static void release_all(void)
{
    while (nheld)
        release(nheld - 1);
}

// A key held through the power switch is down as the PicoCalc starts, which is how uf2loader is
// asked for its menu, so keys still held on the host are pressed again on the new machine.
static void press_held(const SDL_Keycode *syms, int n)
{
    const bool *down = SDL_GetKeyboardState(NULL);
    for (int i = 0; i < n; i++)
        if (down[SDL_GetScancodeFromKey(syms[i], NULL)])
            key_down(syms[i]);
}

static void SDLCALL audio_cb(void *ctx, SDL_AudioStream *stream, int additional, int total)
{
    static int16_t buf[2 * 1024];
    int frames = (additional + 3) / 4;
    int gain = picocalc_sim_opts.volume * 256 / 100;
    while (frames > 0) {
        int n = frames < 1024 ? frames : 1024;
        picocalc_audio_pull(picocalc_sim_picocalc.audio, buf, (size_t)n);
        for (int i = 0; i < 2 * n; i++)
            buf[i] = (int16_t)(buf[i] * gain / 256);
        SDL_PutAudioStreamData(stream, buf, n * 4);
        frames -= n;
    }
}

static SDL_AudioStream *open_audio(void)
{
    if (picocalc_sim_opts.mute || !picocalc_sim_machine_running())
        return NULL;
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        picocalc_sim_log("no sound: %s", SDL_GetError());
        return NULL;
    }
    // SDL3 would pick 1024 frames at 48 kHz; 512 keeps the sound closer behind the picture.
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "512");
    SDL_AudioSpec spec = {.format = SDL_AUDIO_S16, .channels = 2, .freq = 48000};
    SDL_AudioStream *stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, audio_cb, NULL);
    if (!stream) {
        picocalc_sim_log("no sound: %s", SDL_GetError());
        return NULL;
    }
    if (!picocalc_audio_play(picocalc_sim_picocalc.audio)) {
        SDL_DestroyAudioStream(stream);
        return NULL;
    }
    SDL_ResumeAudioStreamDevice(stream);
    return stream;
}

static SDL_Window *create_window(void)
{
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, picocalc_sim_window_title());
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, PICOCALC_SIM_LCD_WIDTH);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, PICOCALC_SIM_LCD_HEIGHT);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, true);
    // shown once the UI has worked out its size
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIDDEN_BOOLEAN, true);
    SDL_Window *window = SDL_CreateWindowWithProperties(props);
    SDL_DestroyProperties(props);
    return window;
}

// The LCD fills the space it has. A whole multiple of its pixels, give or take a screen pixel, is
// drawn as exactly that, each LCD pixel a square; any other size takes SDL's pixel-art scaling,
// which keeps every LCD pixel the same size and blends only the screen pixel where two meet.
static SDL_FRect lcd_rect(SDL_Renderer *renderer, float top, bool *whole)
{
    int w, h;
    SDL_GetCurrentRenderOutputSize(renderer, &w, &h);
    float aw = fmaxf((float)w - ui_side_width(), 0.0f), ah = (float)h - top;
    float scale = fmaxf(fminf(aw / PICOCALC_SIM_LCD_WIDTH, ah / PICOCALC_SIM_LCD_HEIGHT), 0.0f);
    float n = floorf(scale);
    *whole = n >= 1 && (scale - n) * PICOCALC_SIM_LCD_WIDTH < 1;
    if (*whole)
        scale = n;
    float lw = floorf(PICOCALC_SIM_LCD_WIDTH * scale), lh = floorf(PICOCALC_SIM_LCD_HEIGHT * scale);
    return (SDL_FRect){floorf((aw - lw) / 2), top + floorf((ah - lh) / 2), lw, lh};
}

int picocalc_sim_frontend_sdl_run(void)
{
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) {
        picocalc_sim_log("SDL could not start (%s); running headless", SDL_GetError());
        return picocalc_sim_frontend_headless_run();
    }
#ifdef SDL_PLATFORM_WINDOWS
    SDL_SetWindowsMessageHook(windows_message, NULL);
#endif
    SDL_Window *window = create_window();
    if (!window) {
        picocalc_sim_log("SDL window failed (%s); running headless", SDL_GetError());
        SDL_Quit();
        return picocalc_sim_frontend_headless_run();
    }
    SDL_Renderer *renderer = SDL_CreateRenderer(window, NULL);
    if (!renderer)
        renderer = SDL_CreateRenderer(window, SDL_SOFTWARE_RENDERER);
    if (renderer)
        picocalc_sim_log("window: SDL's %s renderer", SDL_GetRendererName(renderer));
    SDL_SetRenderVSync(renderer, 1);
    SDL_Texture *texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING,
                                             PICOCALC_SIM_LCD_WIDTH, PICOCALC_SIM_LCD_HEIGHT);
    SDL_SetTextureScaleMode(texture, SDL_SCALEMODE_NEAREST);
    SDL_ScaleMode lcd_mode = SDL_SCALEMODE_NEAREST;
    static uint32_t pixels[PICOCALC_SIM_LCD_WIDTH * PICOCALC_SIM_LCD_HEIGHT];
    ui_init(window, renderer);
    ui_fit_window(picocalc_sim_opts.scale);
    SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    SDL_ShowWindow(window);
    SDL_AudioStream *audio = open_audio();
    bool muted = picocalc_sim_opts.mute;

    uint64_t start = picocalc_sim_mono_ns();
    uint32_t last_lcd = ~0u, last_sb = ~0u;
    char last_title[256] = "";
    int code = 0;
    bool running = true;
    while (running) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            bool ui_took = ui_event(&e);
            switch (e.type) {
            case SDL_EVENT_QUIT:
                running = false;
                break;
            case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                // SDL quits by itself only once every window is closed, Settings and the like too.
                if (SDL_GetWindowFromEvent(&e) == window)
                    running = false;
                break;
            case SDL_EVENT_KEY_DOWN:
                if (e.key.repeat || ui_took || !picocalc_sim_machine_running())
                    break;
                if (e.key.key == SDLK_F11 && (e.key.mod & SDL_KMOD_CTRL) && (e.key.mod & SDL_KMOD_SHIFT))
                    ui_record_gif();
                else if (e.key.key == SDLK_F11 && (e.key.mod & SDL_KMOD_CTRL))
                    ui_toggle_screen_only();
                else if (e.key.key == SDLK_F11 && (e.key.mod & SDL_KMOD_SHIFT))
                    ui_copy_screen();
                else if (e.key.key == SDLK_F11)
                    ui_screenshot();
                else if (e.key.key == SDLK_F12 && (e.key.mod & SDL_KMOD_CTRL))
                    ui_reflash();
                else if (e.key.key == SDLK_F12) {
                    // The BOOTSEL button on the Pico, held while the reset button is pressed.
                    picocalc_sim_bootsel_button((e.key.mod & SDL_KMOD_SHIFT) != 0);
                    picocalc_sim_reboot("reset button");
                } else
                    key_down(e.key.key);
                break;
            case SDL_EVENT_KEY_UP:
                // even when the UI has the keyboard, a key the PicoCalc saw go down must come up
                key_up(e.key.key);
                break;
            case SDL_EVENT_DROP_FILE:
                if (!ui_took)
                    ui_drop_file(e.drop.data);
                break;
            case SDL_EVENT_WINDOW_FOCUS_LOST:
                release_all();
                break;
            default:
                break;
            }
        }

        if (picocalc_sim_restart_requested()) {
            SDL_Keycode carried[sizeof(held) / sizeof(held[0])];
            // A key that switched the machine on stood in for the power button, so is not typed.
            int ncarried = picocalc_sim_state() == PICOCALC_SIM_POWERED_OFF ? 0 : nheld;
            for (int i = 0; i < nheld; i++)
                carried[i] = held[i].sym;
            // The devices are about to be freed, so nothing may hold a key or pull sound from them.
            release_all();
            if (audio)
                SDL_DestroyAudioStream(audio);
            audio = NULL;
            ui_restarting();
            boot_key_down = false;
            bool boot_key = ui_take_boot_key();
            // A machine that fails to start stays stopped, and the UI says why.
            if (picocalc_sim_machine_restart()) {
                press_held(carried, ncarried);
                if (boot_key) {
                    picocalc_sim_keys_press(PC_KEY_F1);
                    boot_key_down = true;
                }
                audio = open_audio();
            }
            last_lcd = last_sb = ~0u;
        }
        // Timed on the emulated clock, so the key is down as long for a slow machine as a fast one.
        if (boot_key_down && picocalc_sim_machine_running() && picocalc_sim_uptime_us() >= BOOT_KEY_HOLD_US) {
            picocalc_sim_keys_release(PC_KEY_F1);
            boot_key_down = false;
        }
        if (picocalc_sim_opts.mute != muted) {
            muted = picocalc_sim_opts.mute;
            if (audio)
                SDL_DestroyAudioStream(audio);
            audio = open_audio();
        }
        if (picocalc_sim_machine_running())
            southbridge_tick(picocalc_sim_picocalc.sb);
        if (picocalc_sim_quit_requested(&code))
            break;
        if (picocalc_sim_opts.timeout_s > 0 && (picocalc_sim_mono_ns() - start) / 1e9 >= picocalc_sim_opts.timeout_s)
            break;

        bool on = picocalc_sim_machine_running();
        uint32_t lcd_gen = on ? st7365p_generation(picocalc_sim_picocalc.lcd) : 0;
        uint32_t sb_gen = on ? southbridge_generation(picocalc_sim_picocalc.sb) : 0;
        if (on && (lcd_gen != last_lcd || sb_gen != last_sb)) {
            last_lcd = lcd_gen;
            last_sb = sb_gen;
            st7365p_render(picocalc_sim_picocalc.lcd, pixels, southbridge_lcd_backlight(picocalc_sim_picocalc.sb));
            SDL_UpdateTexture(texture, NULL, pixels, PICOCALC_SIM_LCD_WIDTH * 4);
        }
        const char *title = picocalc_sim_window_title();
        if (strcmp(title, last_title) != 0) {
            snprintf(last_title, sizeof(last_title), "%s", title);
            SDL_SetWindowTitle(window, title);
        }
        float top = ui_frame();
        SDL_SetRenderDrawColor(renderer, 24, 24, 24, 255);
        SDL_RenderClear(renderer);
        if (on) {
            bool whole;
            SDL_FRect dst = lcd_rect(renderer, top, &whole);
            SDL_ScaleMode mode = whole ? SDL_SCALEMODE_NEAREST : SDL_SCALEMODE_PIXELART;
            if (mode != lcd_mode && SDL_SetTextureScaleMode(texture, mode))
                lcd_mode = mode;
            SDL_RenderTexture(renderer, texture, NULL, &dst);
        }
        ui_render();
        SDL_RenderPresent(renderer);
        SDL_Delay(8);
    }

    if (audio)
        SDL_DestroyAudioStream(audio);
    ui_shutdown();
    SDL_DestroyTexture(texture);
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return code;
}

#endif
