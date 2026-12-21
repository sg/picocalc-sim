#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "picocalc-sim/bus.h"
#include "picocalc-sim/debugger.h"
#include "picocalc-sim/devices.h"
#include "picocalc-sim/frontend.h"
#include "picocalc-sim/sim.h"

// Drives the keyboard from a file, one command per line:
//   wait <ms>            type <text>          key <chord> [<ms> held]
//   screenshot <file>    restart              quit [code]          # comment
//   usb on|off           (plugs the board's USB port into a host, or unplugs it)
//   usb send <text>      (sends text to the firmware's USB serial port, which --usb-console opens)
//   usb copy <file>      (copies a UF2 onto the boot ROM's drive once it is mounted)
//   flash <file>         (flashes a UF2 as dropping it on the window does)
//   pin <gpio> 0|1|z     (drives a pin from outside the chip, or with z stops driving it)
//   uart0 send <text>    (sends text to UART0 as a USB-serial adapter on it would; uart1 for UART1)
//   debug halt|run|detach, debug step|over|out [core], debug write <address> <word>,
//   debug set <variable or register> [=] <value>, debug wait [ms],
//   debug dump <file> [<address> <length>]
//   debug break|clear|watch|unwatch|on|off|remove|enable|disable|stops|events|symbols|print|
//         backtrace|profile|history ...
//                        (does what the Debugger window does; addresses and values are expressions
//                        as emu/expr.h describes, so &counter is a variable's address and counter
//                        its value; the stop commands are those emu/debug.h lists, and print,
//                        backtrace, stops, and events, symbols, profile or history with no file,
//                        write to the log)
// type, usb send and uart0/uart1 send take the rest of the line with C escapes (\n \r \t \e \b \\);
// key takes chords such as ctrl+c, shift+up, brk or f6.

#define KEY_HOLD_MS 30
#define KEY_GAP_MS 40

static char *script_path;

// Undoes the C escapes in s, in place, giving the length.
static size_t unescape(char *s)
{
    char *o = s;
    for (const char *p = s; *p; p++) {
        char c = *p;
        if (c == '\\' && p[1]) {
            p++;
            switch (*p) {
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case 't': c = '\t'; break;
            case 'e': c = 0x1b; break;
            case 'b': c = '\b'; break;
            case '\\': c = '\\'; break;
            default: c = *p; break;
            }
        }
        *o++ = c;
    }
    return (size_t)(o - s);
}

static void unescape_and_type(char *s)
{
    size_t n = unescape(s);
    for (size_t i = 0; i < n; i++)
        if (!picocalc_sim_keys_type_char(s[i], KEY_HOLD_MS, KEY_GAP_MS))
            picocalc_sim_log("script: the PicoCalc has no key for 0x%02x", (unsigned char)s[i]);
}

static void usb_send(int lineno, char *s)
{
    size_t n = unescape(s), off = 0;
    while (off < n && !picocalc_sim_quit_requested(NULL)) {
        size_t k = picocalc_sim_usb_serial_send((const uint8_t *)s + off, n - off);
        if (!k && !picocalc_sim_usb_serial_is_open()) {
            picocalc_sim_log("script line %d: the USB serial port is not open", lineno);
            return;
        }
        off += k;
        if (!k)
            picocalc_sim_sleep_ns(10000000ull);
    }
}

static void uart_send(int uart, char *s)
{
    size_t n = unescape(s), off = 0;
    while (off < n && picocalc_sim_machine_running() && !picocalc_sim_quit_requested(NULL)) {
        size_t k = picocalc_sim_uart_send(uart, (const uint8_t *)s + off, n - off);
        off += k;
        if (!k)
            picocalc_sim_sleep_ns(10000000ull);
    }
}

// Waits up to ms for the machine to halt.
static bool wait_halted(unsigned ms)
{
    picocalc_sim_dbg_status_t st;
    for (unsigned waited = 0;; waited += 10) {
        picocalc_sim_dbg_status(&st);
        if (st.halted || waited >= ms || picocalc_sim_quit_requested(NULL))
            return st.halted;
        picocalc_sim_sleep_ns(10000000ull);
    }
}

static void debug_command(int lineno, char *s)
{
    char *arg = s;
    while (*arg && !isspace((unsigned char)*arg))
        arg++;
    if (*arg)
        *arg++ = '\0';
    while (isspace((unsigned char)*arg))
        arg++;
    uint32_t addr = 0;
    bool ok = true;
    if (!strcmp(s, "halt")) {
        picocalc_sim_dbg_halt();
        ok = wait_halted(5000);
    } else if (!strcmp(s, "run")) {
        picocalc_sim_dbg_run();
    } else if (!strcmp(s, "detach")) {
        picocalc_sim_dbg_detach();
    } else if (!strcmp(s, "step")) {
        ok = picocalc_sim_dbg_step(atoi(arg));
    } else if (!strcmp(s, "over")) {
        ok = picocalc_sim_dbg_step_over(atoi(arg)) && wait_halted(5000);
    } else if (!strcmp(s, "out")) {
        ok = picocalc_sim_dbg_step_out(atoi(arg)) && wait_halted(5000);
    } else if (!strcmp(s, "write")) {
        char *value = arg;
        while (*value && !isspace((unsigned char)*value))
            value++;
        if (*value)
            *value++ = '\0';
        uint32_t v = (uint32_t)strtoul(value, NULL, 0);
        uint8_t bytes[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
        ok = picocalc_sim_dbg_address(0, arg, &addr) && picocalc_sim_dbg_poke(0, addr, bytes, 4);
    } else if (!strcmp(s, "set")) {
        // The place ends at a lone =, or else at the first space.
        char *eq = NULL, *value;
        for (char *p = arg; *p && !eq; p++)
            if (*p == '=' && p[1] != '=' && (p == arg || !strchr("=!<>", p[-1])))
                eq = p;
        if (eq) {
            *eq = '\0';
            value = eq + 1;
        } else {
            for (value = arg; *value && !isspace((unsigned char)*value);)
                value++;
            if (*value)
                *value++ = '\0';
        }
        char err[256];
        if (!picocalc_sim_dbg_assign(0, arg, value, err, sizeof(err))) {
            picocalc_sim_log("script line %d: debug set: %s", lineno, err);
            return;
        }
    } else if (!strcmp(s, "break") || !strcmp(s, "clear") || !strcmp(s, "watch") || !strcmp(s, "unwatch") ||
               !strcmp(s, "on") || !strcmp(s, "off") || !strcmp(s, "remove") || !strcmp(s, "enable") ||
               !strcmp(s, "disable") || !strcmp(s, "stops") || !strcmp(s, "events") || !strcmp(s, "symbols") ||
               !strcmp(s, "print") || !strcmp(s, "backtrace") || !strcmp(s, "bt") || !strcmp(s, "profile") ||
               !strcmp(s, "history")) {
        char line[512];
        static char out[16384];
        snprintf(line, sizeof(line), "%s %s", s, arg);
        if (!picocalc_sim_dbg_command(line, out, sizeof(out))) {
            picocalc_sim_log("script line %d: debug %s: %s", lineno, line, out);
            return;
        }
        if (!strcmp(s, "stops") || !strcmp(s, "print") || (!strcmp(s, "events") && !*arg) ||
            (!strcmp(s, "symbols") && !*arg) || !strcmp(s, "backtrace") || !strcmp(s, "bt") || !strcmp(s, "profile") ||
            !strcmp(s, "history"))
            for (char *l = out, *nl; *l; l = nl + 1) {
                if (!(nl = strchr(l, '\n')))
                    nl = l + strlen(l) - 1;
                else
                    *nl = '\0';
                picocalc_sim_log("%s", l);
            }
    } else if (!strcmp(s, "wait")) {
        ok = wait_halted(*arg ? (unsigned)strtoul(arg, NULL, 10) : 5000);
    } else if (!strcmp(s, "dump")) {
        char *at = arg;
        while (*at && !isspace((unsigned char)*at))
            at++;
        if (*at)
            *at++ = '\0';
        char *len = at;
        while (*len && !isspace((unsigned char)*len))
            len++;
        if (*len)
            *len++ = '\0';
        if (*at)
            ok = picocalc_sim_dbg_address(0, at, &addr);
        ok = ok && picocalc_sim_dbg_dump(arg, addr, *at ? (size_t)strtoul(len, NULL, 0) : 0);
    } else {
        picocalc_sim_log("script line %d: unknown debug command '%s'", lineno, s);
        return;
    }
    if (!ok)
        picocalc_sim_log("script line %d: debug %s %s failed", lineno, s, arg);
}

static void *script_thread(void *arg)
{
    (void)arg;
    FILE *f = fopen(script_path, "r");
    if (!f) {
        picocalc_sim_log("cannot open script %s", script_path);
        picocalc_sim_request_quit(2);
        return NULL;
    }
    char line[1024];
    int lineno = 0;
    while (fgets(line, sizeof(line), f)) {
        lineno++;
        line[strcspn(line, "\r\n")] = '\0';
        char *cmd = line;
        while (isspace((unsigned char)*cmd))
            cmd++;
        if (!*cmd || *cmd == '#')
            continue;
        char *rest = cmd;
        while (*rest && !isspace((unsigned char)*rest))
            rest++;
        if (*rest)
            *rest++ = '\0';
        if (strcmp(cmd, "type") != 0)
            while (isspace((unsigned char)*rest))
                rest++;

        if (!strcmp(cmd, "wait")) {
            picocalc_sim_sleep_ns((uint64_t)strtoul(rest, NULL, 10) * 1000000ull);
        } else if (!strcmp(cmd, "type")) {
            unescape_and_type(rest);
        } else if (!strcmp(cmd, "key")) {
            char *ms = rest;
            while (*ms && !isspace((unsigned char)*ms))
                ms++;
            if (*ms)
                *ms++ = '\0';
            unsigned hold = *ms ? (unsigned)strtoul(ms, NULL, 10) : KEY_HOLD_MS;
            if (!picocalc_sim_keys_chord(rest, hold))
                picocalc_sim_log("script line %d: unknown key '%s'", lineno, rest);
            picocalc_sim_sleep_ns(KEY_GAP_MS * 1000000ull);
        } else if (!strcmp(cmd, "screenshot")) {
            picocalc_sim_screenshot(rest, NULL, 0);
        } else if (!strcmp(cmd, "restart")) {
            unsigned n = picocalc_sim_machine_starts();
            picocalc_sim_request_restart();
            while (picocalc_sim_machine_starts() == n && !picocalc_sim_quit_requested(NULL))
                picocalc_sim_sleep_ns(10000000ull);
        } else if (!strcmp(cmd, "usb") && (!strcmp(rest, "on") || !strcmp(rest, "off"))) {
            picocalc_sim_opts.usb = !strcmp(rest, "on");
            picocalc_sim_usb_plug(picocalc_sim_opts.usb);
        } else if (!strcmp(cmd, "usb") && !strncmp(rest, "send ", 5)) {
            usb_send(lineno, rest + 5);
        } else if (!strcmp(cmd, "usb") && !strncmp(rest, "copy ", 5)) {
            char err[256];
            if (!picocalc_sim_usb_drive_copy(rest + 5, err, sizeof(err)))
                picocalc_sim_log("script line %d: %s", lineno, err);
        } else if (!strcmp(cmd, "pin")) {
            unsigned pin;
            char level;
            // z lets go of the pin, which then follows its own pulls again
            if (sscanf(rest, "%u %c", &pin, &level) == 2 && strchr("01z", level))
                picocalc_sim_gpio_drive_input(pin, level == 'z' ? -1 : level - '0');
            else
                picocalc_sim_log("script line %d: pin takes a GPIO number and 0, 1 or z", lineno);
        } else if (!strcmp(cmd, "card") && !strcmp(rest, "eject")) {
            sdcard_eject(picocalc_sim_picocalc.sd);
            picocalc_sim_opts.card_path = NULL;
        } else if (!strcmp(cmd, "card") && !strncmp(rest, "insert ", 7)) {
            // kept for the life of the run, since a restart puts the same card back
            char *path = strdup(rest + 7);
            if (path && sdcard_insert(picocalc_sim_picocalc.sd, path))
                picocalc_sim_opts.card_path = path;
            else
                picocalc_sim_log("script line %d: the card was not put in", lineno);
        } else if (!strcmp(cmd, "flash")) {
            char err[256];
            if (picocalc_sim_flash_uf2(rest, err, sizeof(err)))
                picocalc_sim_log("flashing %s", rest);
            else
                picocalc_sim_log("script line %d: %s", lineno, err);
        } else if ((!strcmp(cmd, "uart0") || !strcmp(cmd, "uart1")) && !strncmp(rest, "send ", 5)) {
            uart_send(cmd[4] - '0', rest + 5);
        } else if (!strcmp(cmd, "debug")) {
            debug_command(lineno, rest);
        } else if (!strcmp(cmd, "quit")) {
            fclose(f);
            picocalc_sim_request_quit(*rest ? atoi(rest) : 0);
            return NULL;
        } else {
            picocalc_sim_log("script line %d: unknown command '%s'", lineno, cmd);
        }
    }
    fclose(f);
    return NULL;
}

void picocalc_sim_script_start(const char *path)
{
    script_path = strdup(path);
    pthread_t t;
    pthread_create(&t, NULL, script_thread, NULL);
    pthread_detach(t);
}
