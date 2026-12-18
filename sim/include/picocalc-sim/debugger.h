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
// Runs until a core reaches addr, or until anything else halts the machine first.
bool picocalc_sim_dbg_run_to(uint32_t addr);
void picocalc_sim_dbg_detach(void);
bool picocalc_sim_dbg_breakpoint(uint32_t addr, bool set);
// The window's breakpoints, up to max of them; returns how many there are.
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
// A hex address, a register name such as pc or sp, or a symbol with an optional +offset.
bool picocalc_sim_dbg_address(int core, const char *expr, uint32_t *addr);
// "name+0x12" for an address in a function or variable, otherwise "".
const char *picocalc_sim_dbg_symbol(uint32_t addr, char *buf, size_t len);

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

// The window's stops, its code breakpoints first. A watch, device event or fault stop has an id to
// remove it by; a code breakpoint is removed by its address.
enum {
    PICOCALC_SIM_STOP_CODE,
    PICOCALC_SIM_STOP_WATCH,
    PICOCALC_SIM_STOP_SD_WRITE,
    PICOCALC_SIM_STOP_SD_READ,
    PICOCALC_SIM_STOP_NET_CONNECT,
    PICOCALC_SIM_STOP_FAULT,
};
typedef struct {
    int id, kind;
    uint32_t addr;
    // Where it applies, such as "counter (20000a40), 4 bytes" or "blocks 100 to 200", and on what,
    // such as "write, value changes".
    char what[128];
    char when[64];
    bool log;
    uint32_t hits;
} picocalc_sim_dbg_stop_t;
int picocalc_sim_dbg_stops(picocalc_sim_dbg_stop_t *out, int max);
bool picocalc_sim_dbg_remove_stop(const picocalc_sim_dbg_stop_t *s);
// Runs one of the stop commands that emu/debug.h lists for the window, which it attaches; returns
// false with the reason in out.
bool picocalc_sim_dbg_command(const char *line, char *out, size_t len);
// What the stops have seen fire, from any debugger, oldest first: the entries after seq `after`, up
// to max of them; returns how many it copied. The log keeps the latest 2048.
typedef struct {
    uint64_t seq;
    // Emulated time, in microseconds since the machine started.
    uint64_t us;
    char text[200];
} picocalc_sim_dbg_hit_t;
int picocalc_sim_dbg_hits(uint64_t after, picocalc_sim_dbg_hit_t *out, int max);
void picocalc_sim_dbg_clear_hits(void);
// Writes a register by its name in the register list, such as pc or r3.
bool picocalc_sim_dbg_set_register(int core, const char *name, uint32_t value);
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
