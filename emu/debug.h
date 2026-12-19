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
// The window's step over sets a breakpoint of its own kind, which it takes away once it stops, and
// the code stops below share one more, as each decides for itself whether to halt.
enum { DEBUG_GDB, DEBUG_WINDOW, DEBUG_STEP_OVER, DEBUG_STOPS };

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
// Which core the step's own breakpoints halt, and the stack pointer it must have climbed back to.
void debug_step_from(int core, uint32_t sp);
// The client's breakpoints, up to max of them; returns how many it has.
int debug_breakpoints(int client, uint32_t *addrs, int max);
// Resets the chip as the Pico's reset button does, leaving it halted at the boot ROM's first
// instruction or running.
bool debug_reset(bool halt);
const char *debug_core_state(int core, char *buf, size_t len);
// For the Debugger window's views, with the machine's lock held: the running chip, or NULL while
// none is, and the symbols of the image last written.
struct chip *debug_chip(void);
// An exception's name into buf, with which interrupt it is for one of those.
const char *debug_exception_name(struct chip *m, unsigned n, char *buf, size_t len);
const struct elf_symbols *debug_symbols(void);
// Takes the names from an ELF file in place of the image's own until another image is written,
// saying in out how many it read or why it could not. Without the machine's lock held.
bool debug_load_symbols(const char *path, char *out, size_t len);
// The ELF file the names came from, or "" for none; returns how many functions it names.
size_t debug_symbols_file(char *path, size_t len, size_t *variables);
// The firmware being debugged: an ELF file loaded by hand, or else the ELF file the names came from
// or the UF2 or ELF file last written, while the code running from flash is that image's. Otherwise
// "", with why there is none in why.
void debug_firmware_file(char *path, size_t len, char *why, size_t why_len);
// Whether code that is not the image last written has run from flash since it was written, when no
// names were loaded by hand; image_name gets the image's file name.
bool debug_other_code(char *image_name, size_t len);
// The id cpu_debug_read takes for a register named as the Debugger window names it, such as r3,
// sp, xpsr or s0.
bool debug_register_id(const char *name, int *id);

// Stops besides GDB's own breakpoints, which each debugger sets for itself and loses when it
// detaches: breakpoints on code, with conditions and log messages; data watches; and events in the
// emulated devices (SD card blocks, outgoing TCP connections) and the cores (faults). Each either
// halts the machine or only logs that it happened. The script, the GDB server's monitor and the
// Debugger window share one command language for them:
//   break <address> [if <condition>] [log [<message>]]
//   watch <variable or address> [<length>] [write|read|access] [changes|=<value>]
//   on sd-write|sd-read [<first block> [<last block>]]
//   on net-connect [<host>][:<port>]
//   on fault
//   on stack-overflow [<the lowest address of the stack of the core given with it>]
//   on null-pointer
// each followed by any of: log, halt, once, disabled, after <hits>, and except for the SD card and
// network, core 0|1. Then:
//   clear <address>      unwatch <variable or address>|all
//   off sd-write|sd-read|net-connect|fault|stack-overflow|null-pointer|all
//   remove <id>          enable|disable <id>|all
//   stops                events [<file>]
//   symbols [<ELF file>] (loads the names the commands use, as debug_load_symbols does)
//   print <message>      (the message with its values as core 0 has them now)
//   backtrace|bt [<core>] (the calls that led to where the core stands, with the machine halted)
//   profile start [calls] [every <microseconds>] | stop | clear | [<functions>] | write <file> |
//           folded <file> (where the cores spend their time, as emu/profile.h describes)
//   history on | off | clear | [<instructions>] [core 0|1] [write <file> | full <file>]
//           (the instructions each core ran last, as emu/history.h describes)
// Addresses, conditions and the values a message shows in braces, as {r2} or {r1:s}, are
// expressions as emu/expr.h describes. A condition runs on to the next of the words above, and a
// breakpoint's log takes the rest of the line as its message. Returns false with the reason in out;
// otherwise out says what was done, or holds the list asked for.
bool debug_stop_command(int client, const char *line, char *out, size_t outlen);
// GDB's watchpoints, of the kinds its Z2, Z3 and Z4 packets ask for: 1 write, 2 read, 3 access.
bool debug_gdb_watch(bool set, uint32_t addr, uint32_t len, int access);
// Takes away all the client's stops, as detaching does.
void debug_stops_drop(int client);
// The text for why the machine last halted when a stop halted it, or NULL; for a GDB watchpoint,
// the address it watched and its kind as above.
const char *debug_stop_reason(void);
bool debug_stop_gdb_watch(uint32_t *addr, int *access);
void debug_stop_reason_clear(void);

// For the chip, with the machine's lock held. debug_stops_pages takes the pages a watch covers out
// of the tables the cores use for plain memory, so accesses to them reach the bus functions, which
// call debug_watch_access: before a write, with the value written, or after a read, with the value
// read. c is NULL for DMA.
struct chip;
void debug_stops_pages(struct chip *m);
void debug_watch_access(struct chip *m, cpu_t *c, uint32_t addr, int size, uint32_t v, bool write);
// For a core whose sp an instruction, or with entry an exception's frame, has just lowered to
// below its sp_floor.
void debug_stack_low(cpu_t *c, bool entry);
// A core has stopped at one of GDB's breakpoints, for the list of events.
void debug_breakpoint_hit(cpu_t *c, uint32_t pc);
// A core has reached the address of one or more code stops: they count and log the hit when their
// conditions hold, and the result is whether any of them halts.
bool debug_code_stop(cpu_t *c, uint32_t pc);
// With the machine's lock held, once the names have changed: works out each stop's addresses again
// from the command that set it, so that a breakpoint on a function follows it into a new build.
void debug_stops_resymbol(void);
// Takes away the stops that were set to act only once and have, between slices.
void debug_stops_tidy(void);
// A fault taken, after the exception's entry, or the lockup it led to. exc is the exception taken
// and from the one first raised, which differ when it escalated to HardFault.
void debug_fault_taken(cpu_t *c, unsigned exc, unsigned from, uint32_t pc, const char *why, bool lockup);
