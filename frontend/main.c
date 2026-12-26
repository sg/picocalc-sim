#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "picocalc-sim/devices.h"
#include "picocalc-sim/frontend.h"
#include "picocalc-sim/sim.h"

static void usage(const char *argv0)
{
    printf("usage: %s [options] [FIRMWARE.uf2|FIRMWARE.elf]\n"
           "\n"
           "Emulates a PicoCalc with an RP2350 or RP2040 board. A UF2 given on the command line is written into\n"
           "flash as if dropped on the BOOTSEL drive, and an ELF file from a build as picotool would\n"
           "write it; without either, whatever the flash already holds boots, as when the PicoCalc is\n"
           "switched on.\n"
           "\n"
           "  -b, --board NAME       pico2, pico2_w, pimoroni_pico_plus2_w, pico or pico_w (default: from\n"
           "                         the UF2, otherwise pico2)\n"
           "      --rom FILE         the RP2040 boot ROM, as b2.elf from github.com/raspberrypi/\n"
           "                         pico-bootrom-rp2040 or a 16 KB image (default\n"
           "                         ~/.local/share/picocalc-sim/rp2040-rom.elf or .bin); pico and\n"
           "                         pico_w need it\n"
           "      --rp2350-rom A4|A2|stand-in|FILE\n"
           "                         the RP2350 boot ROM: Raspberry Pi's A4 (the default) or A2, both\n"
           "                         built in; picocalc-sim's own stand-in; or a bootrom-combined.bin\n"
           "                         from github.com/raspberrypi/pico-bootrom-rp2350. The chip becomes\n"
           "                         the stepping the ROM is for: A2, with its pull-down erratum E9, or\n"
           "                         A3, which the A4 ROM runs on\n"
           "      --kbd-firmware 1.2|1.4|1.6|1.7|jcs\n"
           "                         the keyboard controller's firmware: clockworkpi's release (default\n"
           "                         1.6; 1.7 answers as 1.6 does) or jcs's rewrite, which answer some\n"
           "                         registers differently\n"
           "  -f, --flash FILE       flash image to use and keep (default\n"
           "                         ~/.local/share/picocalc-sim/BOARD.flash; 'none' for one kept in\n"
           "                         memory until picocalc-sim exits)\n"
           "      --erase-flash      start with erased flash\n"
           "      --watch            in the window, flash the UF2 again whenever its file changes, as\n"
           "                         when a build rewrites it\n"
           "  -c, --card IMAGE       SD card image (default ~/.local/share/picocalc-sim/sd.img if it\n"
           "                         exists)\n"
           "      --no-card          start with the card slot empty\n"
           "      --card-busy MS[:EVERY]\n"
           "                         have the card busy for MS milliseconds of emulated time after\n"
           "                         every EVERY blocks written (default 100), as some cards are\n"
           "      --headless         no window; use with --script and screenshots\n"
           "  -s, --script FILE      drive the keyboard from FILE (see frontend/script.c)\n"
           "  -t, --timeout SECONDS  quit after this long\n"
           "      --scale N          window scale factor from 1 to 8, such as 1.5 (default 2)\n"
           "      --screen-only      a window of the LCD alone, without the menu bar; a right-click\n"
           "                         on it brings up the menus\n"
           "      --always-on-top    keep the window above other windows\n"
           "      --fast             run SPI, I2C and UART transfers instantly\n"
           "      --protection       enforce the RP2350's stack limits, privilege and MPUs, which\n"
           "                         slows firmware that uses them, nearly twice for some\n"
           "      --lcd-warn-only    keep an LCD transfer that starts under 40 ns after chip select\n"
           "                         went high, and only log it, instead of losing it as the panel does\n"
           "      --unthrottled      run as fast as the host allows instead of at device speed\n"
           "      --console          print what the firmware sends on UART0\n"
           "      --battery PCT      battery level the keyboard controller reports (default 85)\n"
           "      --charging         report the battery as charging\n"
           "      --battery-life MINUTES\n"
           "                         emulated minutes a full battery lasts, and an empty one takes to\n"
           "                         charge (default 0: the level stays where it is set)\n"
           "      --screenshot-dir D where F11 saves screenshots (default .)\n"
           "      --volume PCT       loudness of the sound in the window (default 50)\n"
           "      --mute             no sound in the window\n"
           "      --wav FILE         record the sound to FILE (48 kHz stereo WAV) in emulated time\n"
           "      --gif FILE         record the LCD to FILE as an animated GIF in emulated time\n"
           "      --wifi-ap SSID[:PASSWORD]\n"
           "                         a virtual access point for scans and joins; repeat for more. Without\n"
           "                         one, any network name and password the firmware tries will join\n"
           "      --forward [ADDR:]HOSTPORT:PORT\n"
           "                         let connections to HOSTPORT on the host (127.0.0.1 unless ADDR is\n"
           "                         given; * for all interfaces) reach the firmware's TCP PORT; repeatable\n"
           "      --no-wifi          leave the W boards' radio out, as if it never answered\n"
           "      --usb              plug the board's USB port into a host that enumerates the device the\n"
           "                         firmware presents and logs what it finds\n"
           "      --usb-console      --usb, with this terminal on the firmware's USB serial port: what it\n"
           "                         sends is printed and what is typed goes to it; Ctrl+] quits\n"
           "      --usb-terminal     --terminal usb\n"
           "      --terminal PORT    in the window, show a terminal beside the LCD on PORT: usb for the\n"
           "                         firmware's USB serial port, uart0 for the PicoCalc's USB-C serial port\n"
           "                         (UART0), uart1 for an adapter on UART1, or off\n"
           "      --usbip [ADDR:]PORT\n"
           "                         --usb, exporting the device over USB/IP on PORT (127.0.0.1 unless\n"
           "                         ADDR is given; * for all interfaces), for `usbip attach -r HOST -b 1-1`\n"
           "      --uart0-tcp [ADDR:]PORT, --uart1-tcp [ADDR:]PORT\n"
           "                         a TCP server on PORT (127.0.0.1 unless ADDR is given; * for all\n"
           "                         interfaces) for a terminal program, such as PuTTY or Tera Term, as\n"
           "                         the far end of the UART: what it sends arrives at the UART's baud\n"
           "                         rate, and it gets what the firmware sends\n"
           "      --gdb [ADDR:]PORT  a GDB server on PORT (127.0.0.1 unless ADDR is given; * for all\n"
           "                         interfaces), as a debug probe on the Pico would be: `target remote\n"
           "                         :PORT` in GDB halts the machine\n"
           "      --symbols ELF      the debugger's names for the firmware from ELF, such as an app a\n"
           "                         loader flashes from the SD card (a UF2's own ELF file beside it is\n"
           "                         read without this)\n"
           "      --trace            log faults, unknown ROM calls and bus errors\n"
           "\n"
           "In the window, the menus change these settings and restart the machine. F11 saves a\n"
           "screenshot, Shift+F11 copies the LCD to the clipboard, Ctrl+Shift+F11 starts or stops\n"
           "recording it as a GIF, Ctrl+F11 shows the screen only or the menus again, F12 is the reset\n"
           "button, Shift+F12 resets into BOOTSEL, Ctrl+F12 flashes the UF2 again, and dropping a UF2\n"
           "or ELF file on the window flashes it (a .img file goes in as the SD card). PgUp, PgDn, Home,\n"
           "End, Insert and Pause are sent as the Shift chords the PicoCalc keyboard uses. What the window\n"
           "changes is saved in settings.ini in the data directory for its next launch, where an option\n"
           "given here overrides it; headless runs ignore that file.\n",
           argv0);
}

int picocalc_sim_frontend_headless_run(void)
{
    if (!picocalc_sim_machine_running())
        return 1;
    uint64_t start = picocalc_sim_mono_ns();
    int code = 0;
    for (;;) {
        if (picocalc_sim_restart_requested() && !picocalc_sim_machine_restart())
            return 1;
        southbridge_tick(picocalc_sim_picocalc.sb);
        if (picocalc_sim_quit_requested(&code))
            return code;
        if (picocalc_sim_opts.timeout_s > 0 && (picocalc_sim_mono_ns() - start) / 1e9 >= picocalc_sim_opts.timeout_s)
            return 0;
        picocalc_sim_sleep_ns(10000000ull);
    }
}

static const char *default_card(void)
{
    static char path[4096];
    picocalc_sim_data_path(path, sizeof(path), "sd.img", false);
    struct stat st;
    return stat(path, &st) == 0 ? path : NULL;
}

int main(int argc, char **argv)
{
    const char *card = NULL;
    bool no_card = false;

    enum {
        OPT_HEADLESS = 256,
        OPT_SCALE,
        OPT_FAST,
        OPT_PROTECTION,
        OPT_LCD_WARN_ONLY,
        OPT_KBD_FIRMWARE,
        OPT_CARD_BUSY,
        OPT_UNTHROTTLED,
        OPT_CONSOLE,
        OPT_BATTERY,
        OPT_CHARGING,
        OPT_SHOTS,
        OPT_NOCARD,
        OPT_TRACE,
        OPT_ERASE,
        OPT_WIFI_AP,
        OPT_FORWARD,
        OPT_NO_WIFI,
        OPT_USB,
        OPT_USB_CONSOLE,
        OPT_USB_TERMINAL,
        OPT_TERMINAL,
        OPT_USBIP,
        OPT_UART0_TCP,
        OPT_UART1_TCP,
        OPT_WATCH,
        OPT_GDB,
        OPT_BATTERY_LIFE,
        OPT_SCREEN_ONLY,
        OPT_ALWAYS_ON_TOP,
        OPT_VOLUME,
        OPT_MUTE,
        OPT_WAV,
        OPT_GIF,
        OPT_ROM,
        OPT_RP2350_ROM,
        OPT_SYMBOLS,
    };
    static const struct option longopts[] = {
        {"board", required_argument, NULL, 'b'},
        {"flash", required_argument, NULL, 'f'},
        {"rom", required_argument, NULL, OPT_ROM},
        {"rp2350-rom", required_argument, NULL, OPT_RP2350_ROM},
        {"erase-flash", no_argument, NULL, OPT_ERASE},
        {"card", required_argument, NULL, 'c'},
        {"no-card", no_argument, NULL, OPT_NOCARD},
        {"headless", no_argument, NULL, OPT_HEADLESS},
        {"script", required_argument, NULL, 's'},
        {"timeout", required_argument, NULL, 't'},
        {"scale", required_argument, NULL, OPT_SCALE},
        {"fast", no_argument, NULL, OPT_FAST},
        {"protection", no_argument, NULL, OPT_PROTECTION},
        {"lcd-warn-only", no_argument, NULL, OPT_LCD_WARN_ONLY},
        {"kbd-firmware", required_argument, NULL, OPT_KBD_FIRMWARE},
        {"card-busy", required_argument, NULL, OPT_CARD_BUSY},
        {"unthrottled", no_argument, NULL, OPT_UNTHROTTLED},
        {"console", no_argument, NULL, OPT_CONSOLE},
        {"battery", required_argument, NULL, OPT_BATTERY},
        {"charging", no_argument, NULL, OPT_CHARGING},
        {"screenshot-dir", required_argument, NULL, OPT_SHOTS},
        {"trace", no_argument, NULL, OPT_TRACE},
        {"wifi-ap", required_argument, NULL, OPT_WIFI_AP},
        {"forward", required_argument, NULL, OPT_FORWARD},
        {"no-wifi", no_argument, NULL, OPT_NO_WIFI},
        {"usb", no_argument, NULL, OPT_USB},
        {"usb-console", no_argument, NULL, OPT_USB_CONSOLE},
        {"usb-terminal", no_argument, NULL, OPT_USB_TERMINAL},
        {"terminal", required_argument, NULL, OPT_TERMINAL},
        {"usbip", required_argument, NULL, OPT_USBIP},
        {"uart0-tcp", required_argument, NULL, OPT_UART0_TCP},
        {"uart1-tcp", required_argument, NULL, OPT_UART1_TCP},
        {"watch", no_argument, NULL, OPT_WATCH},
        {"gdb", required_argument, NULL, OPT_GDB},
        {"symbols", required_argument, NULL, OPT_SYMBOLS},
        {"battery-life", required_argument, NULL, OPT_BATTERY_LIFE},
        {"screen-only", no_argument, NULL, OPT_SCREEN_ONLY},
        {"always-on-top", no_argument, NULL, OPT_ALWAYS_ON_TOP},
        {"volume", required_argument, NULL, OPT_VOLUME},
        {"mute", no_argument, NULL, OPT_MUTE},
        {"wav", required_argument, NULL, OPT_WAV},
        {"gif", required_argument, NULL, OPT_GIF},
        {"help", no_argument, NULL, 'h'},
        {NULL, 0, NULL, 0},
    };
    // The long names of the options given, which the settings file then leaves alone.
    const char *given[sizeof(longopts) / sizeof(longopts[0])];
    int ngiven = 0;
    int opt;
    while ((opt = getopt_long(argc, argv, "b:f:c:s:t:h", longopts, NULL)) != -1) {
        for (const struct option *o = longopts; o->name; o++)
            if (o->val == opt && ngiven < (int)(sizeof(given) / sizeof(given[0])))
                given[ngiven++] = opt == OPT_USB_TERMINAL ? "terminal" : o->name;
        switch (opt) {
        case 'b': picocalc_sim_opts.board = optarg; break;
        case 'f': picocalc_sim_opts.flash_path = optarg; break;
        case OPT_ROM: picocalc_sim_opts.rom_path = optarg; break;
        case OPT_RP2350_ROM: picocalc_sim_opts.rp2350_rom_path = optarg; break;
        case OPT_ERASE: picocalc_sim_opts.erase_flash = true; break;
        case 'c': card = optarg; break;
        case OPT_NOCARD: no_card = true; break;
        case OPT_HEADLESS: picocalc_sim_opts.headless = true; break;
        case 's': picocalc_sim_opts.script_path = optarg; break;
        case 't': picocalc_sim_opts.timeout_s = atof(optarg); break;
        case OPT_SCALE: {
            float s = strtof(optarg, NULL);
            picocalc_sim_opts.scale = s < 1 ? 1 : s > 8 ? 8 : s;
            break;
        }
        case OPT_FAST: picocalc_sim_opts.fast = true; break;
        case OPT_PROTECTION: picocalc_sim_opts.protection = true; break;
        case OPT_LCD_WARN_ONLY: picocalc_sim_opts.lcd_warn_only = true; break;
        case OPT_KBD_FIRMWARE:
            if (!southbridge_firmware_known(optarg)) {
                fprintf(stderr, "--kbd-firmware takes 1.2, 1.4, 1.6, 1.7 or jcs, not '%s'\n", optarg);
                return 2;
            }
            picocalc_sim_opts.kbd_firmware = optarg;
            break;
        case OPT_CARD_BUSY:
            if (!sdcard_parse_busy(optarg)) {
                fprintf(stderr, "--card-busy takes MS[:EVERY], with MS up to 60000, not '%s'\n", optarg);
                return 2;
            }
            break;
        case OPT_UNTHROTTLED: picocalc_sim_opts.unthrottled = true; break;
        case OPT_CONSOLE: picocalc_sim_opts.console = true; break;
        case OPT_BATTERY: picocalc_sim_opts.battery = atoi(optarg); break;
        case OPT_CHARGING: picocalc_sim_opts.charging = true; break;
        case OPT_SHOTS: picocalc_sim_opts.screenshot_dir = optarg; break;
        case OPT_TRACE: picocalc_sim_opts.trace = true; break;
        case OPT_WIFI_AP:
            if (picocalc_sim_opts.wifi_ap_count < 16)
                picocalc_sim_opts.wifi_aps[picocalc_sim_opts.wifi_ap_count++] = optarg;
            break;
        case OPT_FORWARD:
            if (picocalc_sim_opts.forward_count < 16)
                picocalc_sim_opts.forwards[picocalc_sim_opts.forward_count++] = optarg;
            break;
        case OPT_NO_WIFI: picocalc_sim_opts.no_wifi = true; break;
        case OPT_USB: picocalc_sim_opts.usb = true; break;
        case OPT_USB_CONSOLE: picocalc_sim_opts.usb = picocalc_sim_opts.usb_console = true; break;
        case OPT_USB_TERMINAL: picocalc_sim_opts.terminal = PICOCALC_SIM_PORT_USB; break;
        case OPT_TERMINAL: {
            int port = picocalc_sim_port_parse(optarg);
            if (port < PICOCALC_SIM_PORT_NONE) {
                fprintf(stderr, "--terminal takes usb, uart0, uart1 or off, not '%s'\n", optarg);
                return 2;
            }
            picocalc_sim_opts.terminal = port;
            break;
        }
        case OPT_USBIP:
            picocalc_sim_opts.usbip = optarg;
            picocalc_sim_opts.usb = true;
            break;
        case OPT_UART0_TCP:
        case OPT_UART1_TCP:
            if (!picocalc_sim_uart_tcp_parse(optarg, NULL, NULL)) {
                fprintf(stderr, "--uart%d-tcp takes [ADDR:]PORT, not '%s'\n", opt - OPT_UART0_TCP, optarg);
                return 2;
            }
            picocalc_sim_opts.uart_tcp[opt - OPT_UART0_TCP] = optarg;
            break;
        case OPT_WATCH: picocalc_sim_opts.watch = true; break;
        case OPT_GDB:
            if (!picocalc_sim_uart_tcp_parse(optarg, NULL, NULL)) {
                fprintf(stderr, "--gdb takes [ADDR:]PORT, not '%s'\n", optarg);
                return 2;
            }
            picocalc_sim_opts.gdb = optarg;
            break;
        case OPT_SYMBOLS: picocalc_sim_opts.symbols_path = optarg; break;
        case OPT_SCREEN_ONLY: picocalc_sim_opts.screen_only = true; break;
        case OPT_ALWAYS_ON_TOP: picocalc_sim_opts.always_on_top = true; break;
        case OPT_BATTERY_LIFE: {
            char *end;
            double minutes = strtod(optarg, &end);
            if (end == optarg || *end || minutes < 0) {
                fprintf(stderr, "--battery-life takes a number of minutes, not '%s'\n", optarg);
                return 2;
            }
            picocalc_sim_opts.battery_life = minutes;
            break;
        }
        case OPT_VOLUME: {
            int v = atoi(optarg);
            picocalc_sim_opts.volume = v < 0 ? 0 : v > 100 ? 100 : v;
            break;
        }
        case OPT_MUTE: picocalc_sim_opts.mute = true; break;
        case OPT_WAV: picocalc_sim_opts.wav_path = optarg; break;
        case OPT_GIF: picocalc_sim_opts.gif_path = optarg; break;
        case 'h': usage(argv[0]); return 0;
        default: usage(argv[0]); return 2;
        }
    }
    if (optind < argc)
        picocalc_sim_opts.uf2_path = argv[optind++];
    if (optind < argc) {
        usage(argv[0]);
        return 2;
    }
    bool window = !picocalc_sim_opts.headless && picocalc_sim_frontend_sdl_available();
    if (window) {
        picocalc_sim_settings_load(given, ngiven);
        const char *saved = picocalc_sim_settings_get("card");
        if (saved && *saved && !card && !no_card) {
            if (!strcmp(saved, "none"))
                no_card = true;
            else
                card = saved;
        }
    }
    if (!card && !no_card)
        card = default_card();
    picocalc_sim_opts.card_path = no_card ? NULL : card;

    // Before the machine starts, so a client can connect in time to see the firmware's first output.
    for (int u = 0; u < 2; u++) {
        char why[200];
        if (picocalc_sim_opts.uart_tcp[u])
            picocalc_sim_uart_tcp_open(u, picocalc_sim_opts.uart_tcp[u], why, sizeof(why));
    }
    if (picocalc_sim_opts.gdb) {
        char why[200];
        picocalc_sim_gdb_open(picocalc_sim_opts.gdb, why, sizeof(why));
    }

    // The window can show why the machine did not start, and has the settings to fix it.
    if (!picocalc_sim_machine_start() && !window)
        return 1;
    if (!card && !no_card)
        picocalc_sim_log("no SD card (make one with picocalc-sim-mkcard and pass it with --card)");

    if (picocalc_sim_opts.script_path)
        picocalc_sim_script_start(picocalc_sim_opts.script_path);
    if (picocalc_sim_opts.usb_console)
        picocalc_sim_usb_console_start();

    int code;
    if (window)
        code = picocalc_sim_frontend_sdl_run();
    else
        code = picocalc_sim_frontend_headless_run();

    picocalc_sim_machine_stop();
    fflush(NULL);
    exit(code);
}
