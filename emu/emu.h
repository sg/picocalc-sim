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

#if defined(__GNUC__)
#define likely(x) __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)
#else
#define likely(x) (x)
#define unlikely(x) (x)
#endif

typedef struct chip chip_t;
typedef struct cpu cpu_t;

// Emulated time is kept in picoseconds so clock changes never accumulate rounding drift.
#define PS_PER_NS 1000ull
#define PS_PER_US 1000000ull
#define PS_PER_MS 1000000000ull
#define PS_PER_S 1000000000000ull

typedef struct emu_event {
    uint64_t when;
    void (*fn)(chip_t *m, struct emu_event *ev);
    void *ctx;
    struct emu_event *next;
    bool queued;
} emu_event_t;

void ev_schedule(chip_t *m, emu_event_t *ev, uint64_t when);
void ev_cancel(chip_t *m, emu_event_t *ev);

enum {
    CPU_RUN,
    CPU_WFI,
    CPU_WFE,
    CPU_OFF,
    CPU_LOCKUP,
    // Held by the RCP, which stalls the coprocessor port until the core is reset.
    CPU_STALL,
    // Halted by a debugger, which resumes it.
    CPU_HALT,
};

#define MAX_EXC 96

typedef struct {
    uint32_t csr, rvr, cvr;
    uint64_t t;
    bool countflag;
    emu_event_t ev;
} systick_t;

// One security state's MPU.
typedef struct {
    uint32_t ctrl, rnr, rbar[8], rlar[8], mair[2];
} mpu_t;

// Banked registers have a Secure copy under the plain name and a Non-secure one ending in _ns, and
// r[13] is the current stack pointer, whose own slot is stale until the core switches stacks.
struct cpu {
    uint32_t r[16];
    uint32_t apsr;
    uint32_t ipsr;
    uint32_t itstate;
    uint32_t msp, psp, msplim, psplim;
    uint32_t control;
    uint32_t primask, basepri, faultmask;
    int id;
    int state;
    bool v8;
    bool event;
    bool check_exc;
    bool fault;
    // The exception a fault flagged by a memory access or check raises: a BusFault, UsageFault
    // or SecureFault.
    uint8_t fault_exc;
    bool ns;
    // Whether the core's bus accesses are Non-secure: in Non-secure state, or on core 1 while
    // ACCESSCTRL's FORCE_CORE_NS is set.
    bool bus_ns;
    uint32_t cyc;
    uint32_t fetch_line;
    uint64_t t;
    uint64_t insns;
    // Loads and stores go through these: the chip's pages in Secure state, and none in
    // Non-secure state, so that every access there takes the path that checks its attribution.
    // With an MPU on they hold only the pages it lets the running code use whole. rpage is the
    // first of four tables laid out as the chip's are, which the PAGES_ offsets reach.
    uint8_t **rpage, **wpage;
    // Instruction fetches from fw_lo up to fw_lo + fw_size need no attribution check, nor do
    // Non-secure loads and stores in the same way from dw_lo.
    uint32_t fw_lo, fw_size, dw_lo, dw_size;
    // PROT_ bits for what bus_read, bus_write and the instructions that need privilege must check.
    uint8_t prot;
    // Whether the firmware has ever set a stack limit, dropped privilege or enabled an MPU on this
    // core, and whether something those depend on has changed since they were last worked out.
    bool prot_used, prot_stale;
    // The limit of the stack in use, or 0 with none, and what sp was before the instruction
    // running, which it goes back to when the instruction would take it below that limit.
    uint32_t sp_lim, sp_was;

    uint32_t msp_ns, psp_ns, msplim_ns, psplim_ns;
    uint32_t control_ns, primask_ns, basepri_ns, faultmask_ns;

    uint32_t nvic_en[2], nvic_pend[2], nvic_itns[2];
    uint8_t nvic_pri[64];
    uint8_t shpr[16], shpr_ns[16];
    bool pend_pendsv, pend_systick, pend_pendsv_ns, pend_systick_ns, pend_nmi;
    // Pending faults and SVCalls by number, which only a fault in the stacking for another
    // exception leaves waiting; pend_sys_ns has the Non-secure instances of the banked ones.
    uint32_t pend_sys, pend_sys_ns;
    // Active exceptions by number, with banked exceptions' Secure instances; active_ns holds
    // their Non-secure instances.
    uint32_t active[3], active_ns;
    uint32_t vtor, scr, ccr, shcsr, cfsr, hfsr, mmfar, bfar, cpacr, nsacr, aircr;
    uint32_t vtor_ns, scr_ns, ccr_ns, shcsr_ns, cfsr_ns, mmfar_ns, cpacr_ns, aircr_ns;
    uint32_t fpccr, fpcar, fpdscr, fpccr_ns, fpcar_ns, fpdscr_ns;
    mpu_t mpu[2];
    uint32_t sau_ctrl, sau_rnr, sau_rbar[8], sau_rlar[8], sfsr, sfar;
    uint8_t pri_mask;

    uint32_t s[32];
    uint32_t fpscr;

    bool excl_valid;
    uint32_t excl_addr;

    // The Secure SysTick, then the Non-secure one.
    systick_t syst[2];

    int hle_state;
    uint32_t hle_val;

    // Set when a debugger resumes the core, so that a breakpoint where it stands lets that
    // instruction run rather than stopping it again at once.
    bool dbg_resumed;
    uint32_t dbg_resume_pc;
    // The address of the instruction running, which a data watch reports as the one that made the
    // access; r15 already holds the next one's by then.
    uint32_t cur_pc;

    // A reset of the core clears what is above this, and keeps what follows.
    chip_t *m;
    // An instruction or an exception's frame that would take sp below this gets a closer look:
    // the higher of sp_lim and sp_stop, the floor a stack stop on this core set, each 0 if unset.
    uint32_t sp_floor, sp_stop;
    // The page tables an enabled Secure MPU leaves privileged and unprivileged code, made when
    // first needed, and a count of the changes to the MPU that they are checked against.
    struct cpu_view *view[2];
    uint32_t mpu_gen;
    // Where the core writes a record each time it starts on a stretch of code, and how many it
    // has written, for emu/history.h: NULL while no history is kept.
    uint32_t *hist;
    uint32_t hist_n;
};

void cpu_reset(cpu_t *c);
void cpu_run(cpu_t *c, uint64_t until);
// Forgets every translated block, which a new machine could otherwise mistake for its own code.
void cpu_flush_code(void);
// Has the cores forget translated code before they next run, once no native code is running.
void cpu_code_changed(chip_t *m);
uint32_t cpu_ppb_read(cpu_t *c, uint32_t off);
void cpu_ppb_write(cpu_t *c, uint32_t off, uint32_t v);
static inline void cpu_poke(cpu_t *c)
{
    c->check_exc = true;
}
void cpu_wake(cpu_t *c, bool event);
bool cpu_irq_wakes(cpu_t *c);
// Whether Non-secure state may access a; if not, a SecureFault is flagged.
bool cpu_ns_access(cpu_t *c, uint32_t a);
// Whether the SAU and IDAU make a load or store to a Non-secure.
bool cpu_attr_ns(cpu_t *c, uint32_t a);
static inline bool cpu_privileged(const cpu_t *c)
{
    return c->ipsr != 0 || !((c->ns ? c->control_ns : c->control) & 1);
}
// From a core's rpage, in pages: its tables for stores, for loads that cost no XIP cache lookup
// and for the pages whose code it may run without a check of each fetch.
#define PAGES_W 0x10000
#define PAGES_PLAIN 0x20000
#define PAGES_X 0x30000
// The core's privilege is unprivileged, or the MPU of its security state applies to it.
#define PROT_UNPRIV 1
#define PROT_MPU 2
// Whether the MPU and the core's privilege allow a load from a or a store to it; if not, the
// MemManage fault or BusFault is flagged. Only for a core with prot set.
bool cpu_access_ok(cpu_t *c, uint32_t a, bool write);
// Tells the cores that the chip's page tables have changed, or only xpage for the flash windows.
void cpu_pages_changed(chip_t *m);
void cpu_flash_changed(chip_t *m);
// Sets the floor of a stack stop on the core: 0 for none.
void cpu_stack_stop(cpu_t *c, uint32_t floor);
void cpu_undefined(cpu_t *c, uint32_t pc, uint32_t op);
const char *cpu_state_name(const cpu_t *c);
void cpu_dump(const cpu_t *c);
void cpu_return_from_hle(cpu_t *c);

// The registers a debugger reads and writes, after r0 to r12; the unsuffixed ones are those of the
// security state the core is in.
enum {
    CPU_DREG_SP = 13,
    CPU_DREG_LR,
    CPU_DREG_PC,
    CPU_DREG_XPSR,
    CPU_DREG_MSP,
    CPU_DREG_PSP,
    CPU_DREG_PRIMASK,
    CPU_DREG_BASEPRI,
    CPU_DREG_FAULTMASK,
    CPU_DREG_CONTROL,
    CPU_DREG_MSP_NS,
    CPU_DREG_PSP_NS,
    CPU_DREG_MSP_S,
    CPU_DREG_PSP_S,
    CPU_DREG_FPSCR,
    CPU_DREG_S0,
};
uint32_t cpu_debug_read(cpu_t *c, int reg);
void cpu_debug_write(cpu_t *c, int reg, uint32_t v);
// One instruction. An interrupt that is due waits until the core runs again, so that a step stays
// in the code being stepped.
void cpu_debug_step(cpu_t *c);

void emu_log(const char *fmt, ...) __attribute__((format(PICOCALC_SIM_PRINTF_FORMAT, 1, 2)));
