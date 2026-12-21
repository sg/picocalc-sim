#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "chip.h"
#include "picocalc-sim/devices.h"
#include "picocalc-sim/net.h"
#include "picocalc-sim/sim.h"
#include "debug.h"
#include "elf.h"
#include "history.h"
#include "profile.h"
#include "uf2.h"

// The emulation thread. It runs both cores and the peripheral events in short chunks of emulated
// time, paces them against the host clock so the device runs at its real speed, and handles the
// resets, BOOTSEL and power changes that firmware, devices and the user request.

#define CHUNK_PS (1 * PS_PER_US)
#define SLICE_PS (2 * PS_PER_MS)

static chip_t chip;
static debug_t dbg;
static pthread_t thread;
static pthread_mutex_t lock;
static atomic_bool stop_flag;
static _Atomic picocalc_sim_state_t state = PICOCALC_SIM_RUNNING;
static char state_reason[128];
static atomic_bool power_on, bootsel_held, button_reset;
static double speed = 1.0;

static pthread_mutex_t uf2_lock = PTHREAD_MUTEX_INITIALIZER;
static char pending_uf2[4096];
// PICOCALC_SIM_STOP_AT_MS ends the run at an exact emulated time, so that with --trace two builds
// can be compared by the state digest they print.
static uint64_t stop_at_ps;
// PICOCALC_SIM_RESTART_AT_MS restarts the machine once at an exact emulated time, so the digest
// the second run ends with can be checked against a fresh launch's.
static uint64_t restart_at_ps;

// What picocalc_sim_machine_start has set up, for picocalc_sim_machine_stop or a failed start to
// take down.
static bool chip_ready, net_up, running;
static atomic_uint starts;
static atomic_bool restart_flag;
// The flash image this run keeps, once "none" and the default are worked out from
// picocalc_sim_opts.
static char flash_file[4096];
static const char *flash_path;
// With --flash none, each board's flash lasts from one restart to the next, as a power cycle
// would leave it, until picocalc-sim exits.
static uint8_t *kept_flash[8];

// Threads waiting for the lock, which the emulation thread hands over between slices. Running
// behind real time it never sleeps, and would otherwise take the lock back before a waiter woke.
static atomic_int lock_waiters;

void picocalc_sim_machine_lock(void)
{
    atomic_fetch_add(&lock_waiters, 1);
    pthread_mutex_lock(&lock);
    atomic_fetch_sub(&lock_waiters, 1);
}

void picocalc_sim_machine_unlock(void)
{
    pthread_mutex_unlock(&lock);
}

uint64_t picocalc_sim_uptime_us(void)
{
    return chip.now / PS_PER_US;
}

// Raspberry Pi's ROM running its USB boot, which is in Non-secure code in the ROM.
static atomic_bool usb_boot;

picocalc_sim_state_t picocalc_sim_state(void)
{
    picocalc_sim_state_t s = atomic_load(&state);
    return s == PICOCALC_SIM_RUNNING && atomic_load(&usb_boot) ? PICOCALC_SIM_BOOTSEL : s;
}

const char *picocalc_sim_state_reason(void)
{
    return state_reason;
}

const char *picocalc_sim_board_name(void)
{
    return chip.board ? chip.board->name : "?";
}

bool picocalc_sim_board_desc(int i, picocalc_sim_board_desc_t *d)
{
    for (int n = 0; n <= i; n++)
        if (!board_table[n].name)
            return false;
    const board_info_t *b = &board_table[i];
    *d = (picocalc_sim_board_desc_t){b->name, b->rp2040, b->wifi, b->flash_size >> 20, b->psram_size >> 20};
    return true;
}

double picocalc_sim_speed(void)
{
    return speed;
}

static void set_state(picocalc_sim_state_t s, const char *reason)
{
    snprintf(state_reason, sizeof(state_reason), "%s", reason);
    atomic_store(&state, s);
}

void picocalc_sim_reboot(const char *reason)
{
    atomic_store(&button_reset, true);
    chip_request(&chip, REQ_RESET, reason);
}

void picocalc_sim_stop(picocalc_sim_state_t s, const char *reason)
{
    if (s == PICOCALC_SIM_POWERED_OFF)
        chip_request(&chip, REQ_POWEROFF, reason);
    else if (s == PICOCALC_SIM_BOOTSEL)
        chip_request(&chip, REQ_BOOTSEL, reason);
}

void picocalc_sim_power_button(void)
{
    // Power comes back to every device at once, so they all start afresh as at a restart.
    if (atomic_load(&state) == PICOCALC_SIM_POWERED_OFF) {
        atomic_store(&power_on, true);
        picocalc_sim_request_restart();
    }
}

void picocalc_sim_bootsel_button(bool held)
{
    atomic_store(&bootsel_held, held);
}

void picocalc_sim_usb_plug(bool plugged)
{
    picocalc_sim_machine_lock();
    if (chip_ready && plugged != (chip.usb.host != NULL)) {
        if (plugged)
            usbhost_init(&chip);
        else
            usbhost_free(&chip);
        gpio_refresh_mask(&chip, 1ull << 24);
        picocalc_sim_log("usb: cable %s", plugged ? "plugged into the emulated host" : "unplugged");
    }
    picocalc_sim_machine_unlock();
}

size_t picocalc_sim_usb_serial_send(const uint8_t *data, size_t len)
{
    picocalc_sim_machine_lock();
    size_t n = chip_ready ? usbhost_serial_send(&chip, data, len) : 0;
    picocalc_sim_machine_unlock();
    return n;
}

size_t picocalc_sim_uart_send(int uart, const uint8_t *data, size_t len)
{
    if (uart < 0 || uart > 1)
        return 0;
    picocalc_sim_machine_lock();
    size_t n = chip_ready ? pl011_line_send(&chip, uart, data, len) : 0;
    picocalc_sim_machine_unlock();
    return n;
}

bool picocalc_sim_uart_config(int uart, unsigned *baud, char format[4])
{
    if (uart < 0 || uart > 1)
        return false;
    picocalc_sim_machine_lock();
    const pl011_t *s = &chip.uart[uart];
    uint64_t div64 = (uint64_t)s->ibrd * 64 + s->fbrd;
    bool on = chip_ready && (s->cr & 1) && div64 && chip.peri_hz;
    if (on) {
        // baud = clk / (16 * div), and div64 = 64 * div.
        *baud = (unsigned)((uint64_t)chip.peri_hz * 4 / div64);
        format[0] = (char)('5' + ((s->lcr_h >> 5) & 3));
        format[1] = !(s->lcr_h & 2) ? 'N' : (s->lcr_h & 4) ? 'E' : 'O';
        format[2] = (s->lcr_h & 8) ? '2' : '1';
        format[3] = 0;
    }
    picocalc_sim_machine_unlock();
    return on;
}

static atomic_uint serial_terminals;

static const char *base_name(const char *path)
{
    const char *b = path;
    for (const char *p = path; *p; p++)
        if (*p == '/' || *p == '\\')
            b = p + 1;
    return b;
}

void picocalc_sim_usb_serial_attach(unsigned terminal, bool on)
{
    picocalc_sim_machine_lock();
    unsigned was = atomic_load(&serial_terminals);
    unsigned now = on ? was | terminal : was & ~terminal;
    atomic_store(&serial_terminals, now);
    if (chip_ready && !was != !now)
        usbhost_serial_wanted_changed(&chip);
    picocalc_sim_machine_unlock();
}

bool picocalc_sim_usb_serial_attached(unsigned terminal)
{
    return (atomic_load(&serial_terminals) & terminal) != 0;
}

bool picocalc_sim_usb_serial_wanted(void)
{
    return atomic_load(&serial_terminals) != 0;
}

int picocalc_sim_usb_serial_state(char *product, size_t cap)
{
    picocalc_sim_machine_lock();
    int s = chip_ready ? usbhost_serial_state(&chip, product, cap) : PICOCALC_SIM_USB_SERIAL_UNPLUGGED;
    if (!chip_ready && cap)
        *product = 0;
    picocalc_sim_machine_unlock();
    return s;
}

bool picocalc_sim_usb_drive_copy(const char *path, char *err, size_t errlen)
{
    size_t len;
    uint8_t *data = uf2_read_raw(path, &len, err, errlen);
    if (!data)
        return false;
    picocalc_sim_machine_lock();
    bool plugged = chip_ready && chip.usb.host;
    bool ok = plugged && usbhost_drive_copy(&chip, data, len, base_name(path));
    picocalc_sim_machine_unlock();
    if (!plugged) {
        free(data);
        snprintf(err, errlen, "the USB cable is unplugged");
    } else if (!ok) {
        snprintf(err, errlen, "the drive is busy copying another UF2");
    }
    return ok;
}

bool picocalc_sim_usb_serial_is_open(void)
{
    picocalc_sim_machine_lock();
    bool open = chip_ready && usbhost_serial_is_open(&chip);
    picocalc_sim_machine_unlock();
    return open;
}

// ---------------------------------------------------------------------------------------------
// Flash persistence

static void flash_save(void)
{
    if (!flash_path || !chip.flash || !chip.flash_dirty)
        return;
    FILE *f = fopen(flash_path, "r+b");
    if (!f)
        f = fopen(flash_path, "w+b");
    if (!f) {
        picocalc_sim_log("cannot write flash image %s: %s", flash_path, strerror(errno));
        return;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    if (size != (long)chip.flash_size) {
        fseek(f, 0, SEEK_SET);
        fwrite(chip.flash, 1, chip.flash_size, f);
    } else {
        fseek(f, (long)chip.flash_dirty_lo, SEEK_SET);
        fwrite(chip.flash + chip.flash_dirty_lo, 1, chip.flash_dirty_hi - chip.flash_dirty_lo, f);
    }
    fclose(f);
    chip.flash_dirty = false;
}

static void flash_load(void)
{
    uint8_t **kept = &kept_flash[chip.board - board_table];
    if (picocalc_sim_opts.erase_flash) {
        free(*kept);
        *kept = NULL;
        return;
    }
    if (!flash_path) {
        if (*kept) {
            free(chip.flash);
            chip.flash = *kept;
            *kept = NULL;
        }
        return;
    }
    FILE *f = fopen(flash_path, "rb");
    if (!f)
        return;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size > 0 && size <= (long)chip.flash_size && fread(chip.flash, 1, (size_t)size, f) != (size_t)size)
        picocalc_sim_log("short read from flash image %s", flash_path);
    fclose(f);
}

// ---------------------------------------------------------------------------------------------
// UF2 download

// The symbols of the image last written into flash or RAM, from its ELF file or the ELF file beside
// its UF2, or of an ELF file loaded by hand. They stay across restarts that write nothing, since the
// flash keeps the image.
static elf_symbols_t symbols;
static char symbols_path[4096], last_image[4096];
// Symbols loaded by hand are for an image this machine may not have written, such as an app a
// loader flashed from the SD card, so only writing another image drops them.
static bool symbols_by_hand;

static int block_order(const void *a, const void *b)
{
    uint32_t x = ((const uf2_block_t *)a)->addr, y = ((const uf2_block_t *)b)->addr;
    return x < y ? -1 : x > y;
}

// The flash blocks of the image last written, sorted by address, to tell whether the code the cores
// run from flash is still that image's: a loader such as uf2loader may have put an app from the SD
// card in flash since, or before in a flash file kept from an earlier run, which neither the image's
// file nor its names describe.
static uf2_file_t image;
static bool other_code;
// The 256-byte pages of the flash window whose code was found to be the image's, in the code
// generation pages_gen; a flash write or a reset starts a new generation.
static uint8_t image_pages[(16u << 20) / 256 / 8];
static uint32_t pages_gen;

static bool image_holds(uint32_t addr, const uint8_t *code, uint32_t len)
{
    while (len) {
        size_t lo = 0, hi = image.count;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            if (image.blocks[mid].addr <= addr)
                lo = mid + 1;
            else
                hi = mid;
        }
        if (!lo)
            return false;
        const uf2_block_t *b = &image.blocks[lo - 1];
        if (addr >= b->addr + b->len)
            return false;
        uint32_t n = b->addr + b->len - addr;
        if (n > len)
            n = len;
        if (memcmp(b->data + (addr - b->addr), code, n))
            return false;
        addr += n;
        code += n;
        len -= n;
    }
    return true;
}

static void flash_code(chip_t *m, uint32_t pc, const uint8_t *code, uint32_t len)
{
    if (pages_gen != m->code_gen) {
        memset(image_pages, 0, sizeof(image_pages));
        pages_gen = m->code_gen;
    }
    // Flash shows through more than one address range, and through the RP2350's address
    // translation, which puts a partition at XIP_BASE; the image's addresses are XIP_BASE's.
    uint32_t off = pc & 0x00ffffffu, page = off >> 8;
    if (image_pages[page >> 3] & (1u << (page & 7)))
        return;
    if (!image_holds(XIP_BASE | off, code, len)) {
        other_code = true;
        m->flash_code = NULL;
        return;
    }
    image_pages[page >> 3] |= (uint8_t)(1u << (page & 7));
}

static void check_flash_code(void)
{
    chip.flash_code = image.count && !other_code ? flash_code : NULL;
}

// A RAM image's code runs from SRAM, which nothing checks.
static void watch_image(const char *path)
{
    char err[256];
    uf2_free(&image);
    other_code = false;
    if (uf2_load(path, &image, err, sizeof(err)) && !image.ram) {
        size_t n = 0;
        for (size_t i = 0; i < image.count; i++)
            if ((image.blocks[i].addr >> 24) == (XIP_BASE >> 24))
                image.blocks[n++] = image.blocks[i];
        image.count = n;
        qsort(image.blocks, image.count, sizeof(*image.blocks), block_order);
    } else {
        uf2_free(&image);
    }
    check_flash_code();
}

// Whether the ELF file's image is in the UF2, so that its names fit the code the UF2 holds.
static bool image_matches(const char *uf2_path, const char *elf_path)
{
    uf2_file_t u, e;
    char err[256];
    if (!uf2_load(uf2_path, &u, err, sizeof(err)))
        return false;
    if (!elf_load(elf_path, &e, err, sizeof(err))) {
        uf2_free(&u);
        return false;
    }
    qsort(u.blocks, u.count, sizeof(*u.blocks), block_order);
    bool same = e.count > 0;
    for (size_t i = 0; same && i < e.count; i++) {
        const uf2_block_t *b = bsearch(&e.blocks[i], u.blocks, u.count, sizeof(*u.blocks), block_order);
        same = b && b->len == e.blocks[i].len && !memcmp(b->data, e.blocks[i].data, b->len);
    }
    uf2_free(&u);
    uf2_free(&e);
    return same;
}

// The ELF file a build writes beside a UF2, app.elf for app.uf2, if there is one.
static bool elf_beside(const char *uf2_path, char *out, size_t len)
{
    const char *dot = strrchr(base_name(uf2_path), '.');
    if (!dot || strcasecmp(dot, ".uf2"))
        return false;
    snprintf(out, len, "%.*s.elf", (int)(dot - uf2_path), uf2_path);
    FILE *f = fopen(out, "rb");
    if (f)
        fclose(f);
    return f != NULL;
}

static void wrote_image(const char *path)
{
    watch_image(path);
    // A restart with a UF2 given writes the same image again.
    if (symbols_by_hand && !strcmp(path, last_image))
        return;
    snprintf(last_image, sizeof(last_image), "%s", path);
    symbols_by_hand = false;
    elf_symbols_free(&symbols);
    symbols_path[0] = 0;
    char from[4096];
    if (elf_file(path)) {
        snprintf(from, sizeof(from), "%s", path);
    } else if (!elf_beside(path, from, sizeof(from))) {
        from[0] = 0;
    } else if (!image_matches(path, from)) {
        picocalc_sim_log("%s is from another build than %s, so its names were not loaded", base_name(from),
                         base_name(path));
        from[0] = 0;
    }
    if (from[0] && elf_symbols_load(from, &symbols)) {
        snprintf(symbols_path, sizeof(symbols_path), "%s", from);
        picocalc_sim_log("%zu function names from %s", symbols.functions, from);
    }
    debug_stops_resymbol();
}

bool debug_load_symbols(const char *path, char *out, size_t len)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        snprintf(out, len, "Cannot open %s: %s.", path, strerror(errno));
        return false;
    }
    fclose(f);
    elf_symbols_t s;
    if (!elf_symbols_load(path, &s)) {
        snprintf(out, len, "%s is not an ELF file with function names in it.", path);
        return false;
    }
    picocalc_sim_machine_lock();
    elf_symbols_free(&symbols);
    symbols = s;
    snprintf(symbols_path, sizeof(symbols_path), "%s", path);
    symbols_by_hand = true;
    debug_stops_resymbol();
    picocalc_sim_machine_unlock();
    snprintf(out, len, "%zu function names from %s", s.functions, path);
    picocalc_sim_log("%s", out);
    return true;
}

void debug_firmware_file(char *path, size_t len, char *why, size_t why_len)
{
    picocalc_sim_machine_lock();
    path[0] = why[0] = 0;
    if (symbols_by_hand)
        snprintf(path, len, "%s", symbols_path);
    else if (other_code)
        snprintf(why, why_len,
                 "the code running from flash is not %s's, as when a loader has started an app from the SD card",
                 base_name(last_image));
    else if (symbols.count || last_image[0])
        snprintf(path, len, "%s", symbols.count ? symbols_path : last_image);
    else
        snprintf(why, why_len, "this firmware was not loaded from a file");
    picocalc_sim_machine_unlock();
}

bool debug_other_code(char *image_name, size_t len)
{
    picocalc_sim_machine_lock();
    bool other = other_code && !symbols_by_hand;
    snprintf(image_name, len, "%s", other ? base_name(last_image) : "");
    picocalc_sim_machine_unlock();
    return other;
}

size_t debug_symbols_file(char *path, size_t len, size_t *variables)
{
    picocalc_sim_machine_lock();
    snprintf(path, len, "%s", symbols.count ? symbols_path : "");
    size_t functions = symbols.count ? symbols.functions : 0;
    if (variables)
        *variables = symbols.count - functions;
    picocalc_sim_machine_unlock();
    return functions;
}

static bool program_uf2_locked(const char *path, char *err, size_t errlen)
{
    uf2_file_t f;
    if (!uf2_load(path, &f, err, errlen))
        return false;
    bool ok = uf2_program(&chip, &f, err, errlen);
    bool ram = f.ram;
    uf2_free(&f);
    if (ok)
        wrote_image(path);
    if (ok && ram) {
        picocalc_sim_log("loaded %s into %s RAM", path, chip.board->name);
    } else if (ok) {
        flash_save();
        picocalc_sim_log("wrote %s to %s flash", path, chip.board->name);
    }
    return ok;
}

bool picocalc_sim_flash_uf2(const char *path, char *err, size_t errlen)
{
    uf2_file_t f;
    if (!uf2_load(path, &f, err, errlen))
        return false;
    size_t missing = f.missing;
    uf2_free(&f);
    if (missing) {
        snprintf(err, errlen, "%s lacks %zu of its blocks, as if it were still being written", path, missing);
        return false;
    }
    pthread_mutex_lock(&uf2_lock);
    snprintf(pending_uf2, sizeof(pending_uf2), "%s", path);
    pthread_mutex_unlock(&uf2_lock);
    return true;
}

// ---------------------------------------------------------------------------------------------
// Run loop

static void debug_halt_all(int signal, int core);

static void handle_requests(void)
{
    pthread_mutex_lock(&chip.power_lock);
    bool reset = chip.req_reset, bootsel = chip.req_bootsel, poweroff = chip.req_poweroff;
    char reason[96];
    memcpy(reason, chip.req_reason, sizeof(reason));
    chip.req_reset = chip.req_bootsel = chip.req_poweroff = false;
    atomic_store(&chip.req_any, false);
    pthread_mutex_unlock(&chip.power_lock);

    char path[4096] = "";
    pthread_mutex_lock(&uf2_lock);
    if (pending_uf2[0]) {
        memcpy(path, pending_uf2, sizeof(path));
        pending_uf2[0] = 0;
    }
    pthread_mutex_unlock(&uf2_lock);
    if (path[0]) {
        char err[256];
        // With a boot ROM's drive mounted, the file goes onto the drive and the ROM writes it.
        if (usbhost_drive_mounted(&chip)) {
            size_t len;
            uint8_t *data = uf2_read_raw(path, &len, err, sizeof(err));
            if (!data)
                picocalc_sim_log("%s", err);
            else if (!usbhost_drive_copy(&chip, data, len, base_name(path)))
                picocalc_sim_log("the drive is busy copying another UF2");
            else
                wrote_image(path);
            return;
        }
        if (program_uf2_locked(path, err, sizeof(err))) {
            set_state(PICOCALC_SIM_RUNNING, "");
            chip_reset(&chip, true);
        } else {
            picocalc_sim_log("%s", err);
        }
        return;
    }

    if (poweroff) {
        picocalc_sim_log("power off: %s", reason);
        flash_save();
        set_state(PICOCALC_SIM_POWERED_OFF, reason);
        for (int i = 0; i < 2; i++)
            chip.core[i].state = CPU_OFF;
        return;
    }
    if (bootsel) {
        picocalc_sim_log("BOOTSEL: %s", reason);
        flash_save();
        set_state(PICOCALC_SIM_BOOTSEL, reason);
        for (int i = 0; i < 2; i++)
            chip.core[i].state = CPU_OFF;
        return;
    }
    if (reset) {
        if (chip.trace)
            picocalc_sim_log("reset: %s", reason);
        flash_save();
        set_state(PICOCALC_SIM_RUNNING, "");
        bool button = atomic_exchange(&button_reset, false), held = atomic_load(&bootsel_held);
        // The reset button pulls RUN low, which resets the watchdog too, unlike its own reboots.
        if (button) {
            memset(chip.wd_scratch, 0, sizeof(chip.wd_scratch));
            chip.wd_reason = 0;
            chip.bootram_write_once[0] = chip.bootram_write_once[1] = 0;
            chip.boot_type = held ? 2 : 0;
        }
        chip_reset(&chip, true);
        if (atomic_exchange(&dbg.halt_after_reset, false) && atomic_load(&dbg.attached))
            debug_halt_all(5, 0);
        // A person holds BOOTSEL through the reset button and lets go once the board has started,
        // long after the ROM has looked at it, and before any reset the ROM itself then makes.
        if (button)
            chip.bootsel_until = held && chip.real_rom ? chip.now + 100 * PS_PER_MS : 0;
    }
}

static void run_chunk(uint64_t target)
{
    chip_t *m = &chip;
    for (int i = 0; i < 2; i++) {
        cpu_t *c = &m->core[i];
        if (c->state == CPU_OFF || c->state == CPU_LOCKUP || c->state == CPU_STALL) {
            if (profile_on && c->t < target)
                profile_idle(c, target, false);
            c->t = target;
            continue;
        }
        if (c->t < target) {
            if (profile_on)
                profile_run(c, target);
            else
                cpu_run(c, target);
            if (unlikely(c->hist))
                history_drain(c);
        }
        // A core halted by the debugger keeps its time, to go on from where it stopped.
        if (c->state != CPU_RUN && c->state != CPU_HALT && c->t < target) {
            if (profile_on)
                profile_idle(c, target, c->state == CPU_WFI || c->state == CPU_WFE);
            c->t = target;
        }
        if (c->t > m->now)
            m->now = c->t;
    }
    if (m->now < target)
        m->now = target;
}

static bool cores_idle(void)
{
    for (int i = 0; i < 2; i++)
        if (chip.core[i].state == CPU_RUN)
            return false;
    return true;
}

static void fire_events(void)
{
    chip_t *m = &chip;
    while (m->events && m->events->when <= m->now) {
        emu_event_t *ev = m->events;
        m->events = ev->next;
        ev->queued = false;
        ev->next = NULL;
        ev->fn(m, ev);
    }
}

static void drop_breakpoints(unsigned owner);

// The machine halts as a whole: a sleeping core wakes, as entering Debug state ends a sleep. A step
// over's breakpoint has done its work once anything halts the machine.
static void debug_halt_all(int signal, int core)
{
    for (int i = 0; i < 2; i++) {
        cpu_t *c = &chip.core[i];
        if (c->state == CPU_RUN || c->state == CPU_WFI || c->state == CPU_WFE)
            c->state = CPU_HALT;
    }
    dbg.stop_core = core;
    atomic_store(&dbg.halted, signal);
    drop_breakpoints(1u << DEBUG_STEP_OVER);
}

// Halts the machine once a core has stopped at a breakpoint, BKPT or watch, a device event has
// fired a stop, or the debugger has asked it to; returns whether it has.
static bool debug_noticed(void)
{
    if (!atomic_load_explicit(&dbg.attached, memory_order_relaxed))
        return false;
    int core = chip.core[0].state == CPU_HALT ? 0 : chip.core[1].state == CPU_HALT ? 1 : -1;
    bool stop = atomic_exchange(&dbg.stop_req, false);
    if (core < 0 && !stop && !atomic_exchange(&dbg.halt_req, false)) {
        // A breakpoint set to stop once keeps its place while the machine is halted there.
        debug_stops_tidy();
        return false;
    }
    // SIGTRAP for a breakpoint or stop, SIGINT for the debugger's own request.
    debug_halt_all(core >= 0 || stop ? 5 : 2, core >= 0 ? core : dbg.stop_core);
    return true;
}

static void run_slice(void)
{
    chip_t *m = &chip;
    uint64_t end = m->now + SLICE_PS;
    if (stop_at_ps && end > stop_at_ps)
        end = stop_at_ps;
    while (m->now < end && !atomic_load(&stop_flag)) {
        uint64_t target = m->now + CHUNK_PS;
        if (m->events && m->events->when < target)
            target = m->events->when > m->now ? m->events->when : m->now + 1;
        if (stop_at_ps && target > end)
            target = end;
        run_chunk(target);
        fire_events();
        if (debug_noticed())
            break;
        if (cores_idle()) {
            // Nothing runs until the next event, so emulated time can jump straight to it.
            uint64_t next = m->events ? m->events->when : end;
            if (next > end)
                next = end;
            if (next > m->now) {
                m->now = next;
                for (int i = 0; i < 2; i++)
                    if (m->core[i].t < next) {
                        if (profile_on)
                            profile_idle(&m->core[i], next, m->core[i].state == CPU_WFI || m->core[i].state == CPU_WFE);
                        m->core[i].t = next;
                    }
            }
            fire_events();
            for (int i = 0; i < 2; i++)
                if (m->core[i].state == CPU_WFI || m->core[i].state == CPU_WFE)
                    cpu_poke(&m->core[i]);
            for (int i = 0; i < 2; i++) {
                cpu_t *c = &m->core[i];
                if ((c->state == CPU_WFI || c->state == CPU_WFE) && cpu_irq_wakes(c))
                    break;
            }
        }
        if (atomic_load(&m->req_any))
            break;
    }
}

static void *machine_main(void *arg)
{
    (void)arg;
    uint64_t host0 = picocalc_sim_mono_ns(), emu0 = chip.now;
    uint64_t last_save = host0, speed_host = host0, speed_emu = chip.now;
    pthread_mutex_lock(&lock);
    while (!atomic_load(&stop_flag)) {
        handle_requests();
        if (!atomic_load(&dbg.halted))
            debug_noticed();
        picocalc_sim_state_t s = atomic_load(&state);
        if (s != PICOCALC_SIM_RUNNING || atomic_load(&dbg.halted)) {
            // Time stands still here, but the UARTs would still have sent what was in their FIFOs.
            if (chip_ready)
                pl011_tx_release(&chip, true);
            pthread_mutex_unlock(&lock);
            picocalc_sim_sleep_ns(10 * 1000000ull);
            pthread_mutex_lock(&lock);
            uint64_t host = picocalc_sim_mono_ns();
            // Powered off or in the stand-in ROM's BOOTSEL nothing runs, so with a stop time set the
            // clock moves on to it without emulating anything; a debugger's halt keeps it still.
            if (stop_at_ps && !atomic_load(&dbg.halted)) {
                uint64_t to = picocalc_sim_opts.unthrottled ? stop_at_ps : emu0 + (host - host0) * PS_PER_NS;
                if (to > stop_at_ps)
                    to = stop_at_ps;
                if (to > chip.now) {
                    chip.now = to;
                    for (int i = 0; i < 2; i++)
                        if (chip.core[i].t < to)
                            chip.core[i].t = to;
                }
                if (chip.now >= stop_at_ps) {
                    atomic_store(&stop_flag, true);
                    picocalc_sim_request_quit(0);
                    break;
                }
            }
            host0 = host;
            emu0 = chip.now;
            continue;
        }
        run_slice();
        atomic_store(&usb_boot, chip.real_rom && chip.core[0].ns && chip.core[0].r[15] < 0x8000u);
        pinwave_advance(&chip);
        pl011_tx_release(&chip, false);
        picocalc_board_slice();
        if (restart_at_ps && chip.now >= restart_at_ps) {
            restart_at_ps = 0;
            picocalc_sim_request_restart();
        }
        if (stop_at_ps && chip.now >= stop_at_ps) {
            atomic_store(&stop_flag, true);
            picocalc_sim_request_quit(0);
            break;
        }
        pthread_mutex_unlock(&lock);

        uint64_t host = picocalc_sim_mono_ns();
        if (!picocalc_sim_opts.unthrottled) {
            uint64_t want = host0 + (chip.now - emu0) / PS_PER_NS;
            if (want > host + 200000)
                picocalc_sim_sleep_ns(want - host);
            else if (host > want + 100000000ull) {
                host0 = host;
                emu0 = chip.now;
            }
        }
        if (host - speed_host > 1000000000ull) {
            speed = (double)(chip.now - speed_emu) / PS_PER_NS / (double)(host - speed_host);
            speed_host = host;
            speed_emu = chip.now;
        }
        for (int spins = 0; atomic_load(&lock_waiters) && spins < 1000; spins++)
            sched_yield();
        pthread_mutex_lock(&lock);
        if (host - last_save > 2000000000ull) {
            flash_save();
            last_save = host;
        }
    }
    pl011_tx_release(&chip, true);
    flash_save();
    pthread_mutex_unlock(&lock);
    return NULL;
}

// The RP2040's boot ROM can't be shipped with the emulator, so it comes from a file: --rom, or
// rp2040-rom.elf (or .bin) in the data directory.
static bool load_rp2040_rom(void)
{
    char path[4096], err[512];
    const char *p = picocalc_sim_opts.rom_path;
    if (!p) {
        picocalc_sim_data_path(path, sizeof(path), "rp2040-rom.elf", false);
        FILE *fp = fopen(path, "rb");
        if (!fp)
            picocalc_sim_data_path(path, sizeof(path), "rp2040-rom.bin", false);
        else
            fclose(fp);
        p = path;
    }
    if (rp2040_load_rom(&chip, p, err, sizeof(err)))
        return true;
    picocalc_sim_log("%s", err);
    picocalc_sim_log("the RP2040 boards run the chip's own boot ROM: download b2.elf from "
              "https://github.com/raspberrypi/pico-bootrom-rp2040/releases and pass it with --rom, or save it as %s",
              picocalc_sim_opts.rom_path ? "rp2040-rom.elf in the data directory" : p);
    return false;
}

static const board_info_t *pick_board(const uf2_file_t *f)
{
    if (picocalc_sim_opts.board) {
        const board_info_t *b = board_find(picocalc_sim_opts.board);
        if (!b)
            picocalc_sim_log("unknown board %s", picocalc_sim_opts.board);
        return b;
    }
    const char *hint = f ? uf2_board_hint(f) : NULL;
    bool rp2040 = f && f->family == UF2_FAMILY_RP2040;
    if (hint) {
        const board_info_t *b = board_find(hint);
        if (b && b->rp2040 == rp2040)
            return b;
    }
    const board_info_t *b = picocalc_sim_opts.default_board ? board_find(picocalc_sim_opts.default_board) : NULL;
    if (!b || (f && b->rp2040 != rp2040))
        b = board_find(rp2040 ? "pico" : "pico2");
    if (hint)
        picocalc_sim_log("image was built for board %s; running it on a %s", hint, b->name);
    return b;
}

// Takes down whatever picocalc_sim_machine_start set up, in the order nothing freed is used again.
static void teardown(void)
{
    // The frontend's other threads look at picocalc_sim_picocalc with the machine locked.
    picocalc_sim_machine_lock();
    picocalc_board_free();
    picocalc_sim_machine_unlock();
    if (chip_ready) {
        cyw43_free(&chip);
        usbhost_free(&chip);
    }
    devices_detach_all();
    if (net_up)
        picocalc_sim_net_shutdown();
    net_up = false;
    // Also after a failed start, which would otherwise lose what flash_load took out.
    if (chip_ready && !flash_path) {
        uint8_t **kept = &kept_flash[chip.board - board_table];
        free(*kept);
        *kept = chip.flash;
        chip.flash = NULL;
    }
    if (chip_ready)
        chip_free(&chip);
    chip_ready = false;
    pthread_mutex_lock(&uf2_lock);
    pending_uf2[0] = 0;
    pthread_mutex_unlock(&uf2_lock);
}

static bool start(uf2_file_t *f)
{
    const char *stop_ms = getenv("PICOCALC_SIM_STOP_AT_MS");
    stop_at_ps = stop_ms && *stop_ms ? (uint64_t)(atof(stop_ms) * PS_PER_MS) : 0;
    static bool restart_at_read;
    if (!restart_at_read) {
        restart_at_read = true;
        const char *restart_ms = getenv("PICOCALC_SIM_RESTART_AT_MS");
        if (restart_ms && *restart_ms)
            restart_at_ps = (uint64_t)(atof(restart_ms) * PS_PER_MS);
    }
    atomic_store(&stop_flag, false);
    // Switching back on is no new launch, so the flash keeps what it holds and no recording begins.
    if (atomic_exchange(&power_on, false)) {
        picocalc_sim_opts.uf2_path = NULL;
        picocalc_sim_opts.wav_path = NULL;
        picocalc_sim_opts.gif_path = NULL;
        picocalc_sim_opts.erase_flash = false;
    }
    set_state(PICOCALC_SIM_RUNNING, "");
    speed = 1.0;

    char err[256];
    if (picocalc_sim_opts.uf2_path && !uf2_load(picocalc_sim_opts.uf2_path, f, err, sizeof(err))) {
        picocalc_sim_log("%s", err);
        return false;
    }
    bool have_uf2 = f->blocks != NULL;
    const board_info_t *b = pick_board(have_uf2 ? f : NULL);
    if (!b)
        return false;
    chip_init(&chip, b);
    chip_ready = true;
    chip.symbols = &symbols;
    chip.dbg = &dbg;
    check_flash_code();
    // The debuggers' watches outlive the chip, so the new one's page tables must leave them out.
    chip_rebuild_pages(&chip);
    if (picocalc_sim_opts.usb)
        usbhost_init(&chip);
    chip.trace = picocalc_sim_opts.trace;
    chip.protection = picocalc_sim_opts.protection;
    g_fast_bus = picocalc_sim_opts.fast;
    if (!picocalc_sim_opts.flash_path) {
        char file[64];
        snprintf(file, sizeof(file), "%s.flash", b->name);
        picocalc_sim_data_path(flash_file, sizeof(flash_file), file, true);
        flash_path = flash_file;
    } else if (!strcmp(picocalc_sim_opts.flash_path, "none")) {
        flash_path = NULL;
    } else {
        snprintf(flash_file, sizeof(flash_file), "%s", picocalc_sim_opts.flash_path);
        flash_path = flash_file;
    }
    flash_load();
    if (b->rp2040 && !load_rp2040_rom())
        return false;
    // Raspberry Pi's A4 ROM unless another is named, or picocalc-sim's own stand-in.
    const char *rp2350_rom = picocalc_sim_opts.rp2350_rom_path ? picocalc_sim_opts.rp2350_rom_path : "A4";
    if (!b->rp2040 && strcmp(rp2350_rom, "stand-in") != 0) {
        char err[512];
        if (!rp2350_load_rom(&chip, rp2350_rom, err, sizeof(err))) {
            picocalc_sim_log("%s", err);
            return false;
        }
        if (rp2350_builtin_rom(rp2350_rom))
            picocalc_sim_log("boot ROM: Raspberry Pi's RP2350-A%c, built in", rp2350_rom[1]);
        else
            picocalc_sim_log("boot ROM: %s", rp2350_rom);
    } else if (!b->rp2040) {
        picocalc_sim_log("boot ROM: picocalc-sim's stand-in");
    }
    picocalc_sim_machine_lock();
    bool board = picocalc_board_init();
    picocalc_sim_machine_unlock();
    if (!board)
        return false;
    // The card is in the slot when the PicoCalc is switched on, as a fresh launch has it.
    if (picocalc_sim_opts.card_path && !sdcard_insert(picocalc_sim_picocalc.sd, picocalc_sim_opts.card_path))
        picocalc_sim_log("continuing with the card slot empty");
    if (b->wifi && !picocalc_sim_opts.no_wifi) {
        net_up = true;
        if (!picocalc_sim_net_init())
            return false;
        cyw43_init(&chip);
    }
    if (have_uf2 && !f->ram) {
        if (!uf2_program(&chip, f, err, sizeof(err))) {
            picocalc_sim_log("%s", err);
            return false;
        }
        picocalc_sim_log("wrote %s to %s flash", picocalc_sim_opts.uf2_path, b->name);
        flash_save();
        wrote_image(picocalc_sim_opts.uf2_path);
    }
    picocalc_sim_log("%s: %s, %u MB flash%s%s", b->name, b->rp2040 ? "RP2040" : "RP2350", b->flash_size >> 20,
              b->psram_size ? ", 8 MB PSRAM" : "",
              !b->wifi ? "" : picocalc_sim_opts.no_wifi ? ", CYW43439 left out (--no-wifi)" : ", CYW43439 WiFi");
    if (flash_path)
        picocalc_sim_log("flash image: %s", flash_path);
    uint32_t boot_type = chip.boot_type;
    uint32_t p0 = chip.boot_param[0], p1 = chip.boot_param[1];
    chip_power_on(&chip);
    chip.boot_type = boot_type;
    chip.boot_param[0] = p0;
    chip.boot_param[1] = p1;
    // A RAM image goes in once power-on has given SRAM its random contents, as BOOTSEL's drive
    // would put it there, and the board then resets without losing it.
    if (have_uf2 && f->ram) {
        if (!uf2_program(&chip, f, err, sizeof(err))) {
            picocalc_sim_log("%s", err);
            return false;
        }
        picocalc_sim_log("loaded %s into %s RAM", picocalc_sim_opts.uf2_path, b->name);
        wrote_image(picocalc_sim_opts.uf2_path);
        chip_reset(&chip, true);
    }
    if (picocalc_sim_opts.symbols_path && !(symbols_by_hand && !strcmp(symbols_path, picocalc_sim_opts.symbols_path)) &&
        !debug_load_symbols(picocalc_sim_opts.symbols_path, err, sizeof(err)))
        picocalc_sim_log("--symbols: %s", err);
    if (pthread_create(&thread, NULL, machine_main, NULL) != 0) {
        picocalc_sim_log("cannot start the emulation thread");
        return false;
    }
    return true;
}

bool picocalc_sim_machine_running(void)
{
    return running;
}

bool picocalc_sim_machine_start(void)
{
    if (running)
        return true;
    static bool lock_ready;
    if (!lock_ready) {
        pthread_mutexattr_t attr;
        pthread_mutexattr_init(&attr);
        pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
        pthread_mutex_init(&lock, &attr);
        pthread_mutexattr_destroy(&attr);
        lock_ready = true;
    }
    uf2_file_t f = {0};
    bool ok = start(&f);
    uf2_free(&f);
    if (!ok) {
        teardown();
        return false;
    }
    running = true;
    atomic_fetch_add(&starts, 1);
    return true;
}

static uint64_t fnv1a(uint64_t h, const void *data, size_t len)
{
    const uint8_t *p = data;
    for (size_t i = 0; i < len; i++)
        h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

// Everything a change to the CPU core could disturb: registers, time and instruction counts on
// both cores, and the whole of SRAM.
static uint64_t state_digest(void)
{
    uint64_t h = 0xcbf29ce484222325ull;
    h = fnv1a(h, &chip.now, sizeof(chip.now));
    for (int i = 0; i < 2; i++) {
        const cpu_t *c = &chip.core[i];
        h = fnv1a(h, c->r, sizeof(c->r));
        h = fnv1a(h, &c->apsr, sizeof(c->apsr));
        h = fnv1a(h, &c->ipsr, sizeof(c->ipsr));
        h = fnv1a(h, &c->itstate, sizeof(c->itstate));
        h = fnv1a(h, &c->state, sizeof(c->state));
        h = fnv1a(h, &c->t, sizeof(c->t));
        h = fnv1a(h, &c->insns, sizeof(c->insns));
        h = fnv1a(h, c->s, sizeof(c->s));
        h = fnv1a(h, &c->fpscr, sizeof(c->fpscr));
    }
    return fnv1a(h, chip.sram, sizeof(chip.sram));
}

void picocalc_sim_machine_stop(void)
{
    if (!running)
        return;
    atomic_store(&stop_flag, true);
    pthread_join(thread, NULL);
    running = false;
    if (chip.trace) {
        picocalc_sim_log("stopped at %.3f s emulated, clk_sys %llu Hz", (double)chip.now / PS_PER_S,
                  (unsigned long long)chip.sys_hz);
        for (int i = 0; i < 2; i++) {
            picocalc_sim_log("core %d: %llu instructions", i, (unsigned long long)chip.core[i].insns);
            cpu_dump(&chip.core[i]);
        }
        picocalc_sim_log("state digest %016llx", (unsigned long long)state_digest());
        for (int i = 0; i < 3; i++)
            picocalc_sim_log("pio%d: %llu instructions stepped", i, (unsigned long long)chip.pio[i].stepped);
        picocalc_sim_log("code: %llu blocks decoded", (unsigned long long)chip.blocks_built);
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 4; j++) {
                pio_sm_t *sm = &chip.pio[i].sm[j];
                if (chip.pio[i].ctrl & (1u << j))
                    picocalc_sim_log("pio%d sm%d pc=%u x=%08x y=%08x osr=%d isr=%d tx=%d rx=%d%s", i, j, sm->pc, sm->x, sm->y,
                              sm->osr_count, sm->isr_count, sm->txn, sm->rxn, sm->stalled ? " stalled" : "");
            }
        for (int i = 0; i < 16; i++) {
            dma_ch_t *c = &chip.dma.ch[i];
            if (c->ctrl & (1u << 26))
                picocalc_sim_log("dma%d busy ctrl=%08x read=%08x write=%08x count=%08x", i, c->ctrl, c->read_addr,
                          c->write_addr, c->trans_count);
        }
    }
    teardown();
}

bool picocalc_sim_machine_restart(void)
{
    picocalc_sim_machine_stop();
    return picocalc_sim_machine_start();
}

void picocalc_sim_request_restart(void)
{
    atomic_store(&restart_flag, true);
}

bool picocalc_sim_restart_requested(void)
{
    return atomic_exchange(&restart_flag, false);
}

unsigned picocalc_sim_machine_starts(void)
{
    return atomic_load(&starts);
}

// ---------------------------------------------------------------------------------------------
// Debugger

bool debug_target(debug_target_t *t)
{
    picocalc_sim_machine_lock();
    bool ok = chip_ready;
    if (ok)
        *t = (debug_target_t){chip.rp2040, chip.rp2040 ? 0x4000u : ROM_SIZE, chip.flash_size, chip.sram_size};
    picocalc_sim_machine_unlock();
    return ok;
}

// Translated blocks end at breakpoints, so they are made again for the new set.
static void breakpoints_changed(void)
{
    if (chip_ready)
        cpu_code_changed(&chip);
}

// Takes away the owner's claim on each breakpoint, and the breakpoints no one else set.
static void drop_breakpoints(unsigned owner)
{
    int before = dbg.nbp;
    for (int i = 0; i < dbg.nbp;) {
        dbg.bp_owners[i] &= (uint8_t)~owner;
        if (dbg.bp_owners[i]) {
            i++;
        } else {
            dbg.nbp--;
            dbg.bp[i] = dbg.bp[dbg.nbp];
            dbg.bp_owners[i] = dbg.bp_owners[dbg.nbp];
        }
    }
    if (dbg.nbp != before)
        breakpoints_changed();
}

void debug_attach(int client, bool on)
{
    picocalc_sim_machine_lock();
    unsigned bit = 1u << client;
    dbg.clients = on ? dbg.clients | bit : dbg.clients & ~bit;
    atomic_store(&dbg.attached, dbg.clients != 0);
    atomic_store(&dbg.gdb_only, dbg.clients == 1u << DEBUG_GDB);
    bool last = !dbg.clients;
    if (!on) {
        drop_breakpoints(client == DEBUG_WINDOW ? bit | 1u << DEBUG_STEP_OVER : bit);
        debug_stops_drop(client);
        if (last) {
            atomic_store(&dbg.halt_req, false);
            atomic_store(&dbg.stop_req, false);
            debug_stop_reason_clear();
        }
    }
    picocalc_sim_machine_unlock();
    if (!on && last)
        debug_resume();
}

void debug_step_from(int core, uint32_t sp)
{
    picocalc_sim_machine_lock();
    dbg.step_core = core;
    dbg.step_sp = sp;
    picocalc_sim_machine_unlock();
}

bool debug_attached(int client)
{
    picocalc_sim_machine_lock();
    bool on = (dbg.clients >> client) & 1;
    picocalc_sim_machine_unlock();
    return on;
}

void debug_request_halt(void)
{
    atomic_store(&dbg.halt_req, true);
}

int debug_halted(int *core)
{
    int signal = atomic_load(&dbg.halted);
    if (core)
        *core = dbg.stop_core;
    return signal;
}

void debug_resume(void)
{
    picocalc_sim_machine_lock();
    for (int i = 0; chip_ready && i < 2; i++) {
        cpu_t *c = &chip.core[i];
        if (c->state == CPU_HALT)
            c->state = CPU_RUN;
        // An interrupt may have become pending, or been unmasked by the debugger, while halted.
        c->check_exc = true;
        c->dbg_resumed = true;
        c->dbg_resume_pc = c->r[15];
    }
    debug_stop_reason_clear();
    // A halt asked for while the machine was already halted has been met, and must not halt the run.
    atomic_store(&dbg.halt_req, false);
    atomic_store(&dbg.halted, 0);
    picocalc_sim_machine_unlock();
}

bool debug_step(int core)
{
    picocalc_sim_machine_lock();
    bool ok = chip_ready && core >= 0 && core < 2 && atomic_load(&dbg.halted);
    if (ok) {
        cpu_t *c = &chip.core[core];
        debug_stop_reason_clear();
        cpu_debug_step(c);
        // Events due by the end of the instruction happen, as they would had the machine run on.
        if (c->t > chip.now) {
            chip.now = c->t;
            fire_events();
        }
        dbg.stop_core = core;
    }
    picocalc_sim_machine_unlock();
    return ok;
}

bool debug_read_reg(int core, int reg, uint32_t *v)
{
    picocalc_sim_machine_lock();
    bool ok = chip_ready && core >= 0 && core < 2;
    if (ok)
        *v = cpu_debug_read(&chip.core[core], reg);
    picocalc_sim_machine_unlock();
    return ok;
}

bool debug_write_reg(int core, int reg, uint32_t v)
{
    picocalc_sim_machine_lock();
    bool ok = chip_ready && core >= 0 && core < 2;
    if (ok)
        cpu_debug_write(&chip.core[core], reg, v);
    picocalc_sim_machine_unlock();
    return ok;
}

// The widest access the address and length allow, as a probe reads peripheral registers whole.
static int access_size(uint32_t addr, size_t left)
{
    if (!(addr & 3) && left >= 4)
        return 4;
    if (!(addr & 1) && left >= 2)
        return 2;
    return 1;
}

size_t debug_read_mem(int core, uint32_t addr, uint8_t *buf, size_t len)
{
    picocalc_sim_machine_lock();
    size_t done = 0;
    while (chip_ready && core >= 0 && core < 2 && done < len) {
        int size = access_size(addr + (uint32_t)done, len - done);
        bool ok = true;
        uint32_t v = probe_read(&chip.core[core], addr + (uint32_t)done, size, &ok);
        if (!ok)
            break;
        for (int i = 0; i < size; i++)
            buf[done + (size_t)i] = (uint8_t)(v >> (8 * i));
        done += (size_t)size;
    }
    picocalc_sim_machine_unlock();
    return done;
}

static bool in_flash(uint32_t addr)
{
    return addr >= XIP_BASE && addr < XIP_SRAM_BASE;
}

bool debug_write_mem(int core, uint32_t addr, const uint8_t *buf, size_t len)
{
    if (len && (in_flash(addr) || in_flash(addr + (uint32_t)len - 1)))
        return false;
    picocalc_sim_machine_lock();
    bool ok = chip_ready && core >= 0 && core < 2;
    for (size_t done = 0; ok && done < len;) {
        int size = access_size(addr + (uint32_t)done, len - done);
        uint32_t v = 0;
        for (int i = 0; i < size; i++)
            v |= (uint32_t)buf[done + (size_t)i] << (8 * i);
        probe_write(&chip.core[core], addr + (uint32_t)done, v, size, &ok);
        done += (size_t)size;
    }
    picocalc_sim_machine_unlock();
    return ok;
}

// Flash offsets, as a probe programs the device behind the QSPI pins without ATRANS translation.
static bool flash_range(uint32_t addr, size_t len, uint32_t *off)
{
    *off = addr - XIP_BASE;
    return addr >= XIP_BASE && *off <= chip.flash_size && len <= chip.flash_size - *off;
}

bool debug_flash_erase(uint32_t addr, uint32_t len)
{
    picocalc_sim_machine_lock();
    uint32_t off;
    bool ok = chip_ready && flash_range(addr, len, &off) && !(off & 0xfff);
    if (ok)
        flash_erase(&chip, off, len);
    picocalc_sim_machine_unlock();
    return ok;
}

bool debug_flash_write(uint32_t addr, const uint8_t *buf, size_t len)
{
    picocalc_sim_machine_lock();
    uint32_t off;
    bool ok = chip_ready && flash_range(addr, len, &off);
    if (ok)
        flash_program(&chip, off, buf, (uint32_t)len);
    picocalc_sim_machine_unlock();
    return ok;
}

void debug_flash_done(void)
{
    picocalc_sim_machine_lock();
    if (chip_ready) {
        xip_flush(&chip);
        flash_save();
        // The debugger wrote an image of its own, whose names picocalc-sim does not have.
        elf_symbols_free(&symbols);
        symbols_path[0] = last_image[0] = 0;
        symbols_by_hand = false;
        uf2_free(&image);
        other_code = false;
        check_flash_code();
        debug_stops_resymbol();
    }
    picocalc_sim_machine_unlock();
}

bool debug_breakpoint(int client, uint32_t addr, bool set)
{
    addr &= ~1u;
    uint8_t bit = (uint8_t)(1u << client);
    picocalc_sim_machine_lock();
    int i = 0;
    while (i < dbg.nbp && dbg.bp[i] != addr)
        i++;
    bool ok = true;
    if (set && i == dbg.nbp) {
        ok = dbg.nbp < DEBUG_MAX_BREAKPOINTS;
        if (ok) {
            dbg.bp[dbg.nbp] = addr;
            dbg.bp_owners[dbg.nbp++] = bit;
            breakpoints_changed();
        }
    } else if (set) {
        dbg.bp_owners[i] |= bit;
    } else if (i < dbg.nbp && (dbg.bp_owners[i] &= (uint8_t)~bit) == 0) {
        dbg.nbp--;
        dbg.bp[i] = dbg.bp[dbg.nbp];
        dbg.bp_owners[i] = dbg.bp_owners[dbg.nbp];
        breakpoints_changed();
    }
    picocalc_sim_machine_unlock();
    return ok;
}

int debug_breakpoints(int client, uint32_t *addrs, int max)
{
    picocalc_sim_machine_lock();
    int n = 0;
    for (int i = 0; i < dbg.nbp; i++)
        if ((dbg.bp_owners[i] >> client) & 1) {
            if (n < max)
                addrs[n] = dbg.bp[i];
            n++;
        }
    picocalc_sim_machine_unlock();
    return n;
}

bool debug_reset(bool halt)
{
    if (!chip_ready)
        return false;
    atomic_store(&dbg.halt_after_reset, halt);
    picocalc_sim_reboot("debugger");
    // The machine's thread makes the reset with its lock held, so once it has taken the request
    // the lock waits for the reset to finish.
    for (int i = 0; i < 200 && atomic_load(&chip.req_any); i++)
        picocalc_sim_sleep_ns(5 * 1000000ull);
    picocalc_sim_machine_lock();
    picocalc_sim_machine_unlock();
    if (!halt)
        debug_resume();
    return true;
}

const char *debug_core_state(int core, char *buf, size_t len)
{
    picocalc_sim_machine_lock();
    if (!chip_ready || core < 0 || core > 1) {
        snprintf(buf, len, "not running");
    } else {
        const cpu_t *c = &chip.core[core];
        char at[96];
        snprintf(buf, len, "core %d, %s at %08x%s", core, cpu_state_name(c), c->r[15],
                 elf_symbol_note(&symbols, c->r[15], at, sizeof(at)));
    }
    picocalc_sim_machine_unlock();
    return buf;
}

chip_t *debug_chip(void)
{
    return chip_ready ? &chip : NULL;
}

const elf_symbols_t *debug_symbols(void)
{
    return &symbols;
}

bool picocalc_sim_debugger_halted(void)
{
    return atomic_load(&dbg.halted) != 0;
}

bool picocalc_sim_debugger_gdb_only(void)
{
    return atomic_load(&dbg.gdb_only);
}
