#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// MinGW checks formats against whichever printf the build selected, here its C99 one.
#ifndef PICOCALC_SIM_PRINTF_FORMAT
#ifdef __MINGW_PRINTF_FORMAT
#define PICOCALC_SIM_PRINTF_FORMAT __MINGW_PRINTF_FORMAT
#else
#define PICOCALC_SIM_PRINTF_FORMAT printf
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

// The serial ports a terminal can be on: the firmware's USB serial port, or a USB-serial adapter on
// UART0 (the PicoCalc's USB-C port) or UART1.
enum {
    PICOCALC_SIM_PORT_NONE = -1,
    PICOCALC_SIM_PORT_USB,
    PICOCALC_SIM_PORT_UART0,
    PICOCALC_SIM_PORT_UART1,
    PICOCALC_SIM_PORTS
};
// "usb", "uart0", "uart1", or "off" for none; parsing gives -2 for anything else.
const char *picocalc_sim_port_name(int port);
int picocalc_sim_port_parse(const char *name);

typedef struct picocalc_sim_options {
    const char *board;
    // The board for when neither board nor the UF2 names one; the window's last.
    const char *default_board;
    const char *flash_path;
    const char *rom_path;
    // Raspberry Pi's RP2350 boot ROM, run in place of picocalc-sim's stand-in when given.
    const char *rp2350_rom_path;
    // The keyboard controller's firmware, as --kbd-firmware takes it; NULL for 1.6.
    const char *kbd_firmware;
    const char *card_path;
    // How long the SD card is busy for after every so many blocks written to it; 0 ms for never.
    int card_busy_ms, card_busy_every;
    const char *uf2_path;
    // An ELF file whose names the debugger uses for the firmware, as for an app a loader flashes.
    const char *symbols_path;
    const char *script_path;
    const char *screenshot_dir;
    bool fast;
    // Enforce stack limits, privilege and the MPU, which costs time in firmware that uses them.
    bool protection;
    // Keep an LCD transfer that starts too soon after chip select went high, and only log it.
    bool lcd_warn_only;
    bool unthrottled;
    bool console;
    bool headless;
    bool trace;
    bool erase_flash;
    // The window's size as a multiple of the LCD's; whole numbers draw each LCD pixel as a square.
    float scale;
    double timeout_s;
    int battery;
    bool charging;
    // Emulated minutes a full battery lasts, and an empty one takes to charge; 0 keeps it as set.
    double battery_life;
    bool no_wifi;
    // A host on the far end of the board's USB cable, and a terminal on the device's serial port.
    bool usb;
    bool usb_console;
    // [ADDR:]PORT to export the device on over USB/IP, or NULL.
    const char *usbip;
    // The port the window's terminal beside the LCD shows, or PICOCALC_SIM_PORT_NONE.
    int terminal;
    // [ADDR:]PORT of a TCP server for each UART's far end, or NULL.
    const char *uart_tcp[2];
    // [ADDR:]PORT of the GDB server, or NULL.
    const char *gdb;
    // In the window, flash the UF2 again whenever its file changes.
    bool watch;
    // The window shows the LCD alone, and stays above other windows.
    bool screen_only, always_on_top;
    const char *wifi_aps[16];
    int wifi_ap_count;
    const char *forwards[16];
    int forward_count;
    const char *wav_path;
    const char *gif_path;
    bool mute;
    int volume;
} picocalc_sim_options_t;

extern picocalc_sim_options_t picocalc_sim_opts;

void picocalc_sim_log(const char *fmt, ...) __attribute__((format(PICOCALC_SIM_PRINTF_FORMAT, 1, 2)));
// The most recent picocalc_sim_log lines, for a frontend to show: line i (counting from the first
// ever logged) is copied out if it is still kept.
unsigned picocalc_sim_log_count(void);
bool picocalc_sim_log_line(unsigned i, char *buf, size_t cap);

uint64_t picocalc_sim_mono_ns(void);
// Time since power-on on the emulated chip, which device models use for their own timing.
uint64_t picocalc_sim_uptime_us(void);
void picocalc_sim_sleep_ns(uint64_t ns);
// Builds the path of FILE in picocalc-sim's data directory: $XDG_DATA_HOME/picocalc-sim
// (~/.local/share/picocalc-sim) or %LOCALAPPDATA%\picocalc-sim on Windows.
void picocalc_sim_data_path(char *path, size_t cap, const char *file, bool create_dir);

typedef enum {
    PICOCALC_SIM_RUNNING,
    PICOCALC_SIM_BOOTSEL,
    PICOCALC_SIM_POWERED_OFF,
    PICOCALC_SIM_HALTED,
} picocalc_sim_state_t;

picocalc_sim_state_t picocalc_sim_state(void);
const char *picocalc_sim_state_reason(void);

// Requests the device models and the frontend make of the machine; all are thread-safe.
void picocalc_sim_reboot(const char *reason);
void picocalc_sim_stop(picocalc_sim_state_t state, const char *reason);
// Switches a powered-off PicoCalc back on, which restarts the machine with its flash as it was.
void picocalc_sim_power_button(void);
void picocalc_sim_bootsel_button(bool held);
// Writes a UF2 file into flash as BOOTSEL's mass-storage drive would, then reboots.
bool picocalc_sim_flash_uf2(const char *path, char *err, size_t errlen);
// Plugs the board's USB port into a host, or unplugs it, while the machine runs.
void picocalc_sim_usb_plug(bool plugged);
// Sends bytes to the firmware's USB serial port, giving how many the host took: none unless the
// host has the port open, and fewer than len while its buffer is full.
size_t picocalc_sim_usb_serial_send(const uint8_t *data, size_t len);
bool picocalc_sim_usb_serial_is_open(void);
// Copies a UF2 onto the boot ROM's drive once the host has mounted it, as dragging it onto the
// drive would; false, with a reason, if the cable is unplugged or the file is no UF2.
bool picocalc_sim_usb_drive_copy(const char *path, char *err, size_t errlen);
// Terminals on that port, a bit each; the host keeps the port open while any is attached.
enum { PICOCALC_SIM_TERMINAL_CONSOLE = 1, PICOCALC_SIM_TERMINAL_WINDOW = 2 };
void picocalc_sim_usb_serial_attach(unsigned terminal, bool on);
bool picocalc_sim_usb_serial_attached(unsigned terminal);
// The emulation thread's view of whether any is, with the machine locked.
bool picocalc_sim_usb_serial_wanted(void);
enum {
    PICOCALC_SIM_USB_SERIAL_UNPLUGGED,
    PICOCALC_SIM_USB_SERIAL_NO_DEVICE,
    PICOCALC_SIM_USB_SERIAL_FAILED,
    PICOCALC_SIM_USB_SERIAL_NO_PORT,
    PICOCALC_SIM_USB_SERIAL_CLOSED,
    PICOCALC_SIM_USB_SERIAL_OPEN,
    PICOCALC_SIM_USB_SERIAL_EXPORTED,
};
// Where the port stands, and the product name of the device that has it once enumerated.
int picocalc_sim_usb_serial_state(char *product, size_t cap);

void picocalc_sim_request_quit(int code);
bool picocalc_sim_quit_requested(int *code);

// Held by the emulation thread while it runs; other threads take it to touch chip state.
void picocalc_sim_machine_lock(void);
void picocalc_sim_machine_unlock(void);

bool picocalc_sim_machine_start(void);
bool picocalc_sim_machine_running(void);
// Takes down everything picocalc_sim_machine_start set up, saving flash and finishing any
// recording.
void picocalc_sim_machine_stop(void);
// Stops the machine and starts it as a fresh launch with the current picocalc_sim_opts would,
// except that a flash of "none" keeps what it held. Call it from the frontend's thread while
// nothing else touches picocalc_sim_picocalc; false if the machine could not start, which leaves it
// stopped.
bool picocalc_sim_machine_restart(void);
// Asks the frontend to restart the machine when it next can; safe from any thread.
void picocalc_sim_request_restart(void);
bool picocalc_sim_restart_requested(void);
// How many times the machine has started, so a thread that asked for a restart can wait for it.
unsigned picocalc_sim_machine_starts(void);
const char *picocalc_sim_board_name(void);
// Whether a debugger has the machine halted: the Debugger window, a script's debug commands, or one
// on the GDB server.
bool picocalc_sim_debugger_halted(void);
// Whether the debugger on the GDB server is the only one attached.
bool picocalc_sim_debugger_gdb_only(void);

typedef struct {
    const char *name;
    bool rp2040, wifi;
    unsigned flash_mb, psram_mb;
} picocalc_sim_board_desc_t;
// The boards --board accepts; false once i is past the last.
bool picocalc_sim_board_desc(int i, picocalc_sim_board_desc_t *d);
double picocalc_sim_speed(void);

void picocalc_sim_console_out(int uart, uint8_t byte);
// What the firmware sent on UART0 or UART1, on the emulation thread.
void picocalc_sim_uart_out(int uart, const uint8_t *data, size_t len);
// Sends bytes to the firmware's UART as a USB-serial adapter on its pins would, at the UART's baud
// rate; returns how many there was room for.
size_t picocalc_sim_uart_send(int uart, const uint8_t *data, size_t len);
// The baud rate and format (such as "8N1") the firmware set a UART to; false while it is disabled.
bool picocalc_sim_uart_config(int uart, unsigned *baud, char format[4]);
// What the firmware sent on its USB serial port, on the emulation thread.
void picocalc_sim_usb_serial_out(const uint8_t *data, size_t len);
// Makes the terminal picocalc-sim runs in the far end of that port, for --usb-console.
void picocalc_sim_usb_console_start(void);

#ifdef __cplusplus
}
#endif
