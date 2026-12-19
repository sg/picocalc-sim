#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// The Debugger window's look into the machine, which the script's debug commands share: registers,
// disassembly, memory and a view of each peripheral. Looking changes nothing, as memory is read
// without the side effects a read by the firmware would have. The window becomes an attached
// debugger once it halts the machine, steps or sets a breakpoint, and from then until it detaches a
// BKPT halts the machine rather than raising a HardFault. Each function takes the machine's lock.

typedef struct {
    // A machine is running, an RP2040 or an RP2350.
    bool ready, rp2040;
    // The window is attached; a debugger on the GDB server is.
    bool attached, gdb;
    // While halted, the core that stopped the machine and why: "breakpoint" or "BKPT", or for a
    // watch, device event or fault, a sentence in stop instead.
    bool halted;
    int stop_core;
    const char *why;
    char stop[256];
    // Each core's state, such as "running at 10000234 (main+0x12)".
    char core[2][128];
} picocalc_sim_dbg_status_t;

void picocalc_sim_dbg_status(picocalc_sim_dbg_status_t *s);
void picocalc_sim_dbg_halt(void);
void picocalc_sim_dbg_run(void);
bool picocalc_sim_dbg_step(int core);
// Steps over a call: runs until the instruction after it, or else steps.
bool picocalc_sim_dbg_step_over(int core);
// Runs until the function the core is in returns to its caller, in the caller's frame.
bool picocalc_sim_dbg_step_out(int core);
// Runs until a core reaches addr, or until anything else halts the machine first.
bool picocalc_sim_dbg_run_to(uint32_t addr);

typedef struct {
    uint32_t pc, sp;
    // The exception the frame's code runs in, 0 in Thread mode, and its name, such as "HardFault" or
    // "IRQ 3".
    uint16_t exception;
    char handler[16];
    // How the frame was found: 'r' from the core's registers, 'c' from the ELF file's call frame
    // information, 'p' from the function's own instructions, what its prologue pushed or its epilogue
    // has left to restore, 'e' from the registers an exception saved when it interrupted the code, 's'
    // from a return address found on the stack, which may be left from an earlier call.
    char how;
    // "function+0x12", or "" without names.
    char where[96];
} picocalc_sim_dbg_frame_t;

// The calls that led to where the core stands, innermost first; returns how many, at most max.
int picocalc_sim_dbg_calls(int core, picocalc_sim_dbg_frame_t *out, int max);
// Frame n as a line of a backtrace, such as "#1  10000202  down+0x12"; prev is frame n-1, or NULL.
const char *picocalc_sim_dbg_frame_text(int n, const picocalc_sim_dbg_frame_t *f, const picocalc_sim_dbg_frame_t *prev,
                                        char *buf, size_t len);
void picocalc_sim_dbg_detach(void);
// Sets a plain breakpoint, or takes away all the window's breakpoints at addr.
bool picocalc_sim_dbg_breakpoint(uint32_t addr, bool set);
// The addresses of the window's breakpoints, up to max of them; returns how many there are.
int picocalc_sim_dbg_breakpoints(uint32_t *addrs, int max);

typedef struct {
    const char *name;
    int id;
    uint32_t value;
    // Floating-point registers come after a heading of their own.
    bool fp;
} picocalc_sim_dbg_reg_t;

// The core's registers, those its chip has; returns how many.
int picocalc_sim_dbg_registers(int core, picocalc_sim_dbg_reg_t *regs, int max);
bool picocalc_sim_dbg_write_register(int core, int id, uint32_t value);

typedef struct {
    uint32_t addr;
    unsigned len;
    uint16_t hw[2];
    bool readable;
    // The function or variable starting here, if any.
    char label[64];
    // The mnemonic, a tab and the operands, as GNU objdump writes them, with the function a branch
    // goes to; then what objdump would note, with the word a literal load reads.
    char text[160];
    char comment[160];
} picocalc_sim_dbg_insn_t;

int picocalc_sim_dbg_disassemble(int core, uint32_t addr, int count, picocalc_sim_dbg_insn_t *out);
// Where to start disassembling so that `before` instructions come ahead of addr, lined up with it.
uint32_t picocalc_sim_dbg_back(int core, uint32_t addr, int before);

// Memory as core sees it; a byte that cannot be read without changing the chip has valid false.
void picocalc_sim_dbg_peek(int core, uint32_t addr, uint8_t *buf, bool *valid, size_t len);
// Writes as a debug probe does, with the effects a write has; flash takes none.
bool picocalc_sim_dbg_poke(int core, uint32_t addr, const uint8_t *buf, size_t len);
// Works out an expression as emu/expr.h describes, with core's registers and memory: as an address,
// in which a bare number is hex, or as a value. Returns false with the reason in err.
bool picocalc_sim_dbg_eval(int core, const char *text, bool address, uint32_t *value, char *err, size_t errlen);
// An address such as 20000818, &counter, main+0x10, sp or *ptr.
bool picocalc_sim_dbg_address(int core, const char *expr, uint32_t *addr);
// Writes the value of an expression to a register, a variable of 1, 2 or 4 bytes, or memory such as
// *p or byte(x); flash takes no writes.
bool picocalc_sim_dbg_assign(int core, const char *place, const char *value, char *err, size_t errlen);
// An expression's value on a core, also written as fmt gives: u, d, x, c, s or f, as in a log
// message's braces. Returns false with the reason in out.
bool picocalc_sim_dbg_format(int core, const char *text, char fmt, uint32_t *value, char *out, size_t len);
// Where an expression's value is held: a register, or size bytes of memory at addr. Returns false,
// with the reason in err, for a value worked out from others, such as counter + 1.
bool picocalc_sim_dbg_place(int core, const char *text, bool *reg, uint32_t *addr, int *size, char *err,
                            size_t errlen);
// "name+0x12" for an address in a function or variable, otherwise "".
const char *picocalc_sim_dbg_symbol(uint32_t addr, char *buf, size_t len);
// Takes the names from an ELF file, as for an app a loader flashed from the SD card, until another
// image is written; out says how many it read, or why it could not.
bool picocalc_sim_dbg_load_symbols(const char *path, char *out, size_t len);
// The ELF file the names come from, or "" for none; returns how many functions it names.
size_t picocalc_sim_dbg_symbols_file(char *path, size_t len, size_t *variables);
// The firmware being debugged, which the window keeps a setup for: an ELF file loaded by hand, or
// else the ELF file its names came from or the UF2 or ELF file last written, while the code running
// from flash is that image's. Otherwise "", with why there is none in why.
void picocalc_sim_dbg_firmware(char *path, size_t len, char *why, size_t why_len);

typedef struct {
    // 0 for a heading, then deeper for what is under it.
    uint8_t depth;
    char name[40];
    char value[64];
    char note[200];
} picocalc_sim_dbg_row_t;

// The peripheral views the running chip has, such as "GPIO" and "UART"; returns how many.
int picocalc_sim_dbg_views(const char **names, int max);
// A view's rows, up to max of them; returns how many there are.
int picocalc_sim_dbg_view(int view, picocalc_sim_dbg_row_t *rows, int max);

// The window's breakpoints and stops, in the order they were set, each with an id to remove, enable
// or disable it by.
enum {
    PICOCALC_SIM_STOP_CODE,
    PICOCALC_SIM_STOP_WATCH,
    PICOCALC_SIM_STOP_SD_WRITE,
    PICOCALC_SIM_STOP_SD_READ,
    PICOCALC_SIM_STOP_NET_CONNECT,
    PICOCALC_SIM_STOP_FAULT,
    PICOCALC_SIM_STOP_STACK,
    PICOCALC_SIM_STOP_NULL,
};
typedef struct {
    int id, kind;
    uint32_t addr;
    // Where it applies, such as "counter (20000a40), 4 bytes" or "blocks 100 to 200", and on what,
    // such as "write, value changes" or "executed if r2 > 512, after 3 hits".
    char what[128];
    char when[224];
    bool enabled, log;
    // The core it applies to, or -1 for either; a breakpoint's condition and log message, or "".
    int core;
    char cond[128];
    char message[128];
    uint32_t hits;
    // The command that sets it again, as the window saves it.
    char command[400];
} picocalc_sim_dbg_stop_t;
int picocalc_sim_dbg_stops(picocalc_sim_dbg_stop_t *out, int max);
bool picocalc_sim_dbg_remove_stop(const picocalc_sim_dbg_stop_t *s);
// Returns false with the reason in out when enabling a breakpoint finds no room for its address.
bool picocalc_sim_dbg_enable_stop(int id, bool on, char *out, size_t len);
// Runs one of the stop commands that emu/debug.h lists for the window, which it attaches; returns
// false with the reason in out.
bool picocalc_sim_dbg_command(const char *line, char *out, size_t len);
// What the stops have seen fire, from any debugger, oldest first: the entries after seq `after`, up
// to max of them; returns how many it copied. The log keeps the latest 2048.
typedef struct {
    uint64_t seq;
    // Emulated time, in microseconds since the machine started.
    uint64_t us;
    // The instruction it happened at and the memory it touched, where it has them.
    bool has_pc, has_addr;
    uint32_t pc, addr;
    char text[200];
} picocalc_sim_dbg_hit_t;
int picocalc_sim_dbg_hits(uint64_t after, picocalc_sim_dbg_hit_t *out, int max);
void picocalc_sim_dbg_clear_hits(void);
// The profiler, which the profile commands start, stop and clear: how it is taking samples, and
// how many it has taken on each core while the core ran code, slept waiting for an interrupt, or was
// held in reset, stalled or locked up. lost counts those with no room left to record in full.
typedef struct {
    bool on, calls;
    uint32_t every_us;
    uint64_t ran[2], asleep[2], stopped[2], lost;
} picocalc_sim_dbg_profile_t;
void picocalc_sim_dbg_profile(picocalc_sim_dbg_profile_t *p);
// A function, or a 256-byte stretch of code that no name covers, with how many samples found each
// core in it (self) and in it or anything it had called (total, the same as self unless callers
// were recorded), and its instruction with the most samples.
typedef struct {
    uint32_t addr, size, hot;
    bool named;
    uint64_t self[2], total[2];
    char name[96];
} picocalc_sim_dbg_profile_row_t;
// The rows with any samples, those with the most in them first; returns how many, at most max.
int picocalc_sim_dbg_profile_rows(picocalc_sim_dbg_profile_row_t *out, int max);
// How many samples found the core at each of n addresses.
void picocalc_sim_dbg_profile_at(int core, const uint32_t *addrs, int n, uint64_t *out);
// Execution history, which the history commands turn on and off and clear: whether the cores are
// recording what they run, and how many instructions back each core's history goes.
typedef struct {
    bool on;
    uint64_t kept[2];
} picocalc_sim_dbg_history_t;
void picocalc_sim_dbg_history(picocalc_sim_dbg_history_t *p);
enum {
    PICOCALC_SIM_HISTORY_INSN,
    // An exception taken or returned from, a reset, or a place where nothing was recorded.
    PICOCALC_SIM_HISTORY_NOTE,
    // The rows before this one that are part of one more repeat than it is ran this many times, as
    // its text says, with whether what repeated starts before the first row.
    PICOCALC_SIM_HISTORY_REPEAT,
};
typedef struct {
    int kind;
    // How many repeats the row is part of.
    int depth;
    uint32_t addr;
    uint64_t times;
    char text[96];
    // For an instruction, the function it is in.
    char where[96];
} picocalc_sim_dbg_history_row_t;
// Returns how many rows it wrote for the last lines instructions a core ran, the oldest first, with
// the notes and repeats among them: the newest max rows where there are more.
int picocalc_sim_dbg_history_rows(int core, int lines, picocalc_sim_dbg_history_row_t *out, int max);
// For the emulated devices, from the machine's thread: what a device stop may fire on. name is the
// host name the firmware last looked up for ip, or NULL.
void picocalc_sim_dbg_sd_block(bool write, uint32_t block);
void picocalc_sim_dbg_net_connect(uint32_t ip, uint16_t port, const char *name);
// Writes what the window shows into a text file: the status, each core's registers and the code
// around its pc, every peripheral view, and len bytes of memory from addr as core 0 sees it.
bool picocalc_sim_dbg_dump(const char *path, uint32_t addr, size_t len);

#ifdef __cplusplus
}
#endif
