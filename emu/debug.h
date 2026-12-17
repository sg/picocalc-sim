#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "emu.h"

// The machine as a debugger on the GDB server or the Debugger window sees it. Both cores halt and
// resume together, and emulated time stands still while they are halted: the timers and watchdog
// pause for a debugger on the chip too, but there the other peripherals run on. Each function takes
// the machine's lock; those that look at the chip fail while no machine is running.

// Who attaches and sets breakpoints, so that one detaching leaves the other's breakpoints in place.
// The window's step over sets a breakpoint of its own kind, which it takes away once it stops.
enum { DEBUG_GDB, DEBUG_WINDOW, DEBUG_STEP_OVER };

typedef struct {
    bool rp2040;
    uint32_t rom_size, flash_size, sram_size;
} debug_target_t;

bool debug_target(debug_target_t *t);
// While any debugger is attached, BKPT halts the machine rather than raising a HardFault. Detaching
// clears that debugger's breakpoints, and once none is left attached lets the machine run on.
void debug_attach(int client, bool on);
bool debug_attached(int client);
void debug_request_halt(void);
// 0 while the machine runs, otherwise the signal its stop is reported with; *core is the core that
// stopped it, or the one last stepped.
int debug_halted(int *core);
void debug_resume(void);
bool debug_step(int core);
bool debug_read_reg(int core, int reg, uint32_t *v);
bool debug_write_reg(int core, int reg, uint32_t v);
// Memory as the core sees it, its own SIO and PPB included. Returns how many bytes it read before
// an address with nothing behind it.
size_t debug_read_mem(int core, uint32_t addr, uint8_t *buf, size_t len);
// Flash takes writes only through debug_flash_erase and debug_flash_write, as a probe programs it.
bool debug_write_mem(int core, uint32_t addr, const uint8_t *buf, size_t len);
bool debug_flash_erase(uint32_t addr, uint32_t len);
bool debug_flash_write(uint32_t addr, const uint8_t *buf, size_t len);
void debug_flash_done(void);
bool debug_breakpoint(int client, uint32_t addr, bool set);
// The client's breakpoints, up to max of them; returns how many it has.
int debug_breakpoints(int client, uint32_t *addrs, int max);
// Resets the chip as the Pico's reset button does, leaving it halted at the boot ROM's first
// instruction or running.
bool debug_reset(bool halt);
const char *debug_core_state(int core, char *buf, size_t len);
// For the Debugger window's views, with the machine's lock held: the running chip, or NULL while
// none is, and the symbols of the image last written.
struct chip *debug_chip(void);
const struct elf_symbols *debug_symbols(void);
