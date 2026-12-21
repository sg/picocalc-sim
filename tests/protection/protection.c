// A self-checking test of what an operating system's protection rests on, which none of the
// firmware the CI boots uses: stack limits, unprivileged code, the MPU, and faults on exception
// frames. The test runs privileged on the main stack and starts each piece of code under test on
// the process stack as a small kernel would, privileged or not, with each check printed to UART0.
#include <stdbool.h>
#include <stdint.h>

#define REG(a) (*(volatile uint32_t *)(a))
#define NS_REG(a) REG((a) + 0x20000)

#define UART0_DR 0x40070000u
#define UART0_FR 0x40070018u
#define UART0_CR 0x40070030u
#define RESETS_CLR 0x40023000u
#define RESETS_DONE 0x40020008u
#define CPUID 0xe000ed00u
#define VTOR 0xe000ed08u
#define ITM_STIM0 0xe0000000u
#define ITM_TCR 0xe0000e80u
#define SHPR1 0xe000ed18u
#define SHCSR 0xe000ed24u
#define CFSR 0xe000ed28u
#define HFSR 0xe000ed2cu
#define MMFAR 0xe000ed34u
#define BFAR 0xe000ed38u
#define CPACR 0xe000ed88u
#define MPU_CTRL 0xe000ed94u
#define MPU_RNR 0xe000ed98u
#define MPU_RBAR 0xe000ed9cu
#define MPU_RLAR 0xe000eda0u
#define SAU_CTRL 0xe000edd0u
#define SAU_RNR 0xe000edd8u
#define SAU_RBAR 0xe000eddcu
#define SAU_RLAR 0xe000ede0u
#define FPCCR 0xe000ef34u

#define MMFSR_IACCVIOL 0x01u
#define MMFSR_DACCVIOL 0x02u
#define MMFSR_MUNSTKERR 0x08u
#define MMFSR_MSTKERR 0x10u
#define MMFSR_MMARVALID 0x80u
#define BFSR_PRECISERR 0x0200u
#define BFSR_UNSTKERR 0x0800u
#define BFSR_STKERR 0x1000u
#define BFSR_BFARVALID 0x8000u
#define UFSR_NOCP 0x00080000u
#define UFSR_STKOF 0x00100000u
#define FRAME_FAULTS (MMFSR_MSTKERR | BFSR_STKERR | UFSR_STKOF)
#define HFSR_FORCED 0x40000000u
#define SHCSR_USGFAULTPENDED (1u << 12)
#define SHCSR_SVCALLPENDED (1u << 15)
#define SHCSR_BUSFAULTENA (1u << 17)

#define MPU_ENABLE 1u
#define MPU_HFNMIENA 2u
#define MPU_PRIVDEFENA 4u
#define AP_RW_PRIV 0u
#define AP_RW_ANY 1u
#define AP_RO_PRIV 2u
#define AP_RO_ANY 3u

// SRAM beyond the image, which the test's MPU regions divide up. The first four share a 64 KB
// page with addresses that no region has; the next two each have a whole page.
#define PRIV_DATA 0x20010000u
#define RO_DATA 0x20010100u
#define XN_CODE 0x20010200u
#define PRIV_CODE 0x20010300u
#define NO_REGION 0x20010400u
#define PRIV_PAGE 0x20020000u
#define RO_PAGE 0x20030000u
#define MAIN_STACK_PAGE 0x20070000u
#define NOTHING 0x30000100u

// As link.ld lays out the image.
#define NS_BASE 0x20008000u
#define NS_LIMIT 0x2000bfffu
#define NS_MPU_LIMIT 0x2000afffu
#define NS_STACK_TOP 0x2000b000u

#define THREAD_ON_MAIN_STACK 0xfffffff9u
#define THREAD_ON_PROCESS_STACK 0xfffffffdu
#define KILLED 0xdeadu
#define SURVIVED 0x600du
#define ANSWER 42u

enum { KILL, RESUME_LEAF, SKIP, COME_BACK, NEW_FRAME };

struct fault {
    uint32_t count, seq, ipsr, cfsr, hfsr, mmfar, bfar, shcsr, psp, msp, pc, msplim, r4, ns_cfsr, ns_mmfar;
};
struct at_exit {
    uint32_t basepri, primask, faultmask, psplim, control;
};

volatile struct fault fault;
volatile struct at_exit at_exit;
volatile uint32_t expect_fault, fault_action;
volatile uint32_t svc_count, svc_seq, svc_bad_frame, svc_bad_seq, svc_bad_shcsr, seq;
uint32_t fault_msplim, fault_r4, recover_sp, recover_pc, new_frame_pc, safe_sp;
static uint32_t *driver_frame;
static uint32_t pstack[1024] __attribute__((aligned(32)));
static uint32_t scratch;
static unsigned passes, fails;

#define STACK_LIMIT ((uint32_t)pstack + 256)
#define STACK_TOP ((uint32_t)pstack + sizeof(pstack))

extern uint32_t run(void *fn, uint32_t a0, uint32_t a1, uint32_t unprivileged);
extern void run_exit(void);
extern uint32_t call_ns(void *fn, uint32_t arg);
extern uint32_t leaf_load(uint32_t a);
extern void leaf_store(uint32_t a, uint32_t v);
extern uint32_t leaf_ldrt(uint32_t a);
extern void leaf_strt(uint32_t a, uint32_t v);
extern void leaf_sp_ns(uint32_t sp);
extern uint32_t leaf_get_sp_ns(void);
extern uint32_t leaf_fp(uint32_t v);
extern void msp_push_low(void);
extern void msp_svc_low(void);
extern void msp_blxns_low(void *fn);
extern uint32_t msp_limit_ignored(void);
extern void v_special_registers(void), v_recurse(void), v_svc_low(void), v_msr_under(void), v_limit_raised(void);
extern void v_svc_at(void), v_return_at(void), ns_lower_sp(void), ns_load(void);
extern char site_load[], site_store[], site_ldrt[], site_strt[], site_sp_ns[], site_fp[], site_recurse[];
extern char site_svc_low[], site_msr_under[], site_limit_raised[], site_svc_at[];
extern char site_msp_push[], site_msp_svc[], site_msp_blxns[];

#define SPECIAL(name)                                                                              \
    static inline uint32_t get_##name(void)                                                        \
    {                                                                                              \
        uint32_t v;                                                                                \
        __asm volatile("mrs %0, " #name : "=r"(v));                                                \
        return v;                                                                                  \
    }                                                                                              \
    static inline void set_##name(uint32_t v)                                                      \
    {                                                                                              \
        __asm volatile("msr " #name ", %0\n isb" : : "r"(v) : "memory");                           \
    }
SPECIAL(psp)
SPECIAL(psplim)
SPECIAL(basepri)
SPECIAL(primask)
SPECIAL(faultmask)
SPECIAL(control)
SPECIAL(ipsr)
SPECIAL(msp_ns)
SPECIAL(msplim_ns)

static void putc_(char ch)
{
    while (REG(UART0_FR) & (1u << 5))
        ;
    REG(UART0_DR) = (uint8_t)ch;
}

static void puts_(const char *s)
{
    while (*s)
        putc_(*s++);
}

static void puthex(uint32_t v)
{
    puts_("0x");
    for (int i = 28; i >= 0; i -= 4)
        putc_("0123456789abcdef"[(v >> i) & 15]);
}

static void putdec(unsigned v)
{
    char buf[12], *p = buf + sizeof(buf) - 1;
    *p = 0;
    do
        *--p = (char)('0' + v % 10);
    while (v /= 10);
    puts_(p);
}

static void check(const char *what, uint32_t got, uint32_t want)
{
    puts_(got == want ? "ok   " : "FAIL ");
    puts_(what);
    puts_(" = ");
    puthex(got);
    if (got != want) {
        puts_(" want ");
        puthex(want);
        fails++;
    } else {
        passes++;
    }
    putc_('\n');
}

// One fault of this exception number with this in CFSR, or with ipsr 0 no fault at all.
static void check_fault(const char *what, uint32_t ipsr, uint32_t cfsr)
{
    bool ok = ipsr ? fault.count == 1 && fault.ipsr == ipsr && fault.cfsr == cfsr : fault.count == 0;
    puts_(ok ? "ok   " : "FAIL ");
    puts_(what);
    if (!ok) {
        puts_(": ");
        putdec(fault.count);
        puts_(" faults, exception ");
        putdec(fault.ipsr);
        puts_(" CFSR ");
        puthex(fault.cfsr);
        puts_(" want exception ");
        putdec(ipsr);
        puts_(" CFSR ");
        puthex(cfsr);
        fails++;
    } else {
        passes++;
    }
    putc_('\n');
}

void unexpected(uint32_t ipsr)
{
    REG(MPU_CTRL) = 0;
    puts_("UNEXPECTED exception ");
    putdec(ipsr);
    puts_(" CFSR ");
    puthex(fault.cfsr);
    puts_(" HFSR ");
    puthex(fault.hfsr);
    puts_(" pc ");
    puthex(fault.pc);
    putc_('\n');
    for (;;)
        ;
}

// Ends the code on the process stack: the test carries on after its call of run(), on the frame
// that call's SVC left on the main stack.
static uint64_t to_driver(uint32_t result)
{
    at_exit.basepri = get_basepri();
    at_exit.primask = get_primask();
    at_exit.faultmask = get_faultmask();
    at_exit.psplim = get_psplim();
    at_exit.control = get_control();
    set_control(0);
    // The frame a lazily saved floating-point context would go to is gone.
    REG(FPCCR) &= ~1u;
    driver_frame[0] = result;
    return (uint64_t)(uint32_t)driver_frame << 32 | THREAD_ON_MAIN_STACK;
}

static uint32_t *new_frame(uint32_t sp, uint32_t pc)
{
    uint32_t *f = (uint32_t *)(sp - 32);
    for (int i = 0; i < 5; i++)
        f[i] = 0;
    f[5] = (uint32_t)run_exit | 1;
    f[6] = pc & ~1u;
    f[7] = 0x01000000u;
    return f;
}

uint64_t on_svc(uint32_t *frame, uint32_t exc_return)
{
    // A fault on this exception's own frame that is still waiting its turn: the frame is not there
    // to say which SVC this was.
    if (REG(CFSR) & FRAME_FAULTS) {
        svc_bad_frame++;
        svc_bad_seq = ++seq;
        svc_bad_shcsr = REG(SHCSR);
        return exc_return;
    }
    switch (((uint8_t *)frame[6])[-2]) {
    case 0: {
        driver_frame = frame;
        uint32_t *f = new_frame(STACK_TOP, frame[0]);
        f[0] = frame[1];
        f[1] = frame[2];
        set_psp((uint32_t)f);
        set_control(frame[3] & 1);
        return THREAD_ON_PROCESS_STACK;
    }
    case 1:
        return to_driver(frame[0]);
    case 2:
        svc_count++;
        svc_seq = ++seq;
        return exc_return;
    case 3:
        set_psp(frame[0]);
        return exc_return;
    default:
        unexpected(11);
        return exc_return;
    }
}

uint64_t on_fault(uint32_t exc_return, uint32_t *msp)
{
    fault.count++;
    fault.seq = ++seq;
    fault.ipsr = get_ipsr();
    fault.cfsr = REG(CFSR);
    fault.hfsr = REG(HFSR);
    fault.mmfar = REG(MMFAR);
    fault.bfar = REG(BFAR);
    fault.shcsr = REG(SHCSR);
    fault.psp = get_psp();
    fault.msp = (uint32_t)msp;
    fault.msplim = fault_msplim;
    fault.r4 = fault_r4;
    fault.ns_cfsr = NS_REG(CFSR);
    fault.ns_mmfar = NS_REG(MMFAR);
    fault.pc = 0;
    REG(CFSR) = fault.cfsr;
    REG(HFSR) = fault.hfsr;
    NS_REG(CFSR) = fault.ns_cfsr;
    if (!expect_fault)
        unexpected(fault.ipsr);
    expect_fault = 0;
    uint32_t *frame = !(exc_return & 0x40) ? (uint32_t *)get_msp_ns() : (exc_return & 4) ? (uint32_t *)fault.psp : msp;
    switch (fault_action) {
    case RESUME_LEAF:
        fault.pc = frame[6];
        frame[6] = frame[5] & ~1u;
        return exc_return;
    case SKIP:
        fault.pc = frame[6];
        frame[6] += 2;
        return exc_return;
    case COME_BACK:
        // Below what this handler has on the stack; the code that is gone back to resets sp.
        return (uint64_t)(uint32_t)new_frame((uint32_t)msp - 224, recover_pc) << 32 | THREAD_ON_MAIN_STACK;
    case NEW_FRAME:
        set_psp((uint32_t)new_frame(safe_sp, new_frame_pc));
        return exc_return;
    default:
        // A frame that a bus error kept from being pushed or popped is not there to read either.
        if (!(fault.cfsr & (BFSR_STKERR | BFSR_UNSTKERR)))
            fault.pc = frame[6];
        // The exception this fault was taken in place of would otherwise follow it.
        REG(SHCSR) &= ~SHCSR_SVCALLPENDED;
        return to_driver(KILLED);
    }
}

static uint32_t attempt(void *fn, uint32_t a0, uint32_t a1, uint32_t unprivileged, uint32_t action)
{
    fault.count = 0;
    fault.ipsr = fault.cfsr = fault.pc = 0;
    svc_count = svc_bad_frame = 0;
    expect_fault = 1;
    fault_action = action;
    uint32_t r = run(fn, a0, a1, unprivileged);
    expect_fault = 0;
    return r;
}

// The same for code that runs as the test does, on the main stack.
static void arm(uint32_t action)
{
    fault.count = 0;
    fault.ipsr = fault.cfsr = fault.pc = 0;
    svc_count = svc_bad_frame = 0;
    expect_fault = 1;
    fault_action = action;
}

// ------------------------------------------------------------------ Stack limits

#define GUARD_WORDS 16

static void guard_fill(void)
{
    for (unsigned i = 0; i < GUARD_WORDS; i++)
        ((uint32_t *)STACK_LIMIT)[-1 - (int)i] = 0xa5a50000u + i;
}

static uint32_t guard_changed(void)
{
    uint32_t n = 0;
    for (unsigned i = 0; i < GUARD_WORDS; i++)
        n += ((uint32_t *)STACK_LIMIT)[-1 - (int)i] != 0xa5a50000u + i;
    return n;
}

// The fault's own frame goes where sp was, so sp below that says the instruction moved it.
static void lowers(const char *what, void *fn, char *site, uint32_t room, uint32_t frame, uint32_t unprivileged)
{
    guard_fill();
    set_psplim(STACK_LIMIT);
    uint32_t r = attempt(fn, STACK_LIMIT, 0, unprivileged, KILL);
    set_psplim(0);
    check_fault(what, 6, UFSR_STKOF);
    check("  at the instruction", fault.pc, (uint32_t)site);
    bool ok = r == KILLED && fault.psp == STACK_LIMIT + room - frame && !guard_changed();
    check("  with sp and the memory below the limit as they were", ok, 1);
}

#define LOWERS(what, name, room, frame, unprivileged)                                              \
    do {                                                                                           \
        extern void v_##name(void);                                                                \
        extern char site_##name[];                                                                 \
        lowers(what, v_##name, site_##name, room, frame, unprivileged);                            \
    } while (0)

static void fits(const char *what, void *fn)
{
    set_psplim(STACK_LIMIT);
    uint32_t r = attempt(fn, STACK_LIMIT, 0, 1, KILL);
    set_psplim(0);
    check_fault(what, 0, 0);
    check("  and the code went on", r, SURVIVED);
}

static void test_process_stack_limit(void)
{
    extern void v_pushfits(void), v_movfits(void);
    LOWERS("sub sp below PSPLIM is a UsageFault with STKOF", sub16, 64, 32, 1);
    LOWERS("sub.w sp below the limit", sub32, 64, 32, 1);
    LOWERS("sub.w sp by a register", subreg, 64, 32, 1);
    LOWERS("add sp of a negative register", addneg, 64, 32, 1);
    LOWERS("mov sp", movsp, 64, 32, 1);
    LOWERS("push", push, 32, 32, 1);
    LOWERS("stmdb sp!", stmdb, 32, 32, 1);
    LOWERS("str with writeback to sp", strpre, 32, 32, 1);
    LOWERS("strd with writeback to sp", strdpre, 32, 32, 1);
    LOWERS("vpush", vpush, 112, 104, 1);
    LOWERS("ldr with writeback to sp", ldrpost, 64, 32, 1);
    LOWERS("ldmdb sp!", ldmdb, 32, 32, 1);
    LOWERS("ldrd with writeback to sp", ldrdpost, 64, 32, 1);
    LOWERS("ldrb with writeback to sp", ldrbpost, 64, 32, 1);
    LOWERS("vldmdb sp!", vldmdb, 112, 104, 1);
    LOWERS("push by privileged code", push, 32, 32, 0);
    fits("push that ends at the limit", v_pushfits);
    fits("mov sp to the limit", v_movfits);

    // Enough calls to fill the stack exactly, so the fault's frame has no room either and sp is
    // left at the limit.
    guard_fill();
    set_psplim(STACK_LIMIT);
    attempt(v_recurse, 0, 0, 1, KILL);
    set_psplim(0);
    check_fault("calls that run out of stack", 6, UFSR_STKOF);
    check("  after as many as fit", fault.r4, (STACK_TOP - STACK_LIMIT) / 8);
    check("  with sp at the limit", fault.psp, STACK_LIMIT);
    check("  and nothing written below it", guard_changed(), 0);

    uint32_t steps = 0;
    set_psplim(STACK_LIMIT);
    attempt(v_msr_under, STACK_LIMIT, (uint32_t)&steps, 0, KILL);
    set_psplim(0);
    check("MSR PSP to below the limit, and an add that brings sp back above it, do not fault", steps, 3);
    check_fault("  an add that leaves sp below it does", 6, UFSR_STKOF);

    steps = 0;
    attempt(v_limit_raised, STACK_LIMIT, (uint32_t)&steps, 0, KILL);
    set_psplim(0);
    check("MSR PSPLIM to above sp, and an add that takes sp above it, do not fault", steps, 3);
    check_fault("  a sub that leaves sp below it does", 6, UFSR_STKOF);
    check("  and its frame, which does not fit, leaves sp at the limit", fault.psp, STACK_LIMIT + 1024);

    // An exception whose frame does not fit: the UsageFault is taken first, and the SVCall it was
    // waits for the handler to give the code a stack.
    guard_fill();
    new_frame_pc = (uint32_t)site_svc_low + 2;
    set_psplim(STACK_LIMIT);
    uint32_t r = attempt(v_svc_low, STACK_LIMIT, 0, 1, NEW_FRAME);
    set_psplim(0);
    check_fault("exception frame that would cross PSPLIM is a UsageFault with STKOF", 6, UFSR_STKOF);
    check("  sp is left at the limit", fault.psp, STACK_LIMIT);
    check("  nothing is written below it", guard_changed(), 0);
    check("  SVCall is left pending", fault.shcsr & SHCSR_SVCALLPENDED, SHCSR_SVCALLPENDED);
    check("  and is taken after the fault", svc_count == 1 && svc_seq > fault.seq && r == SURVIVED, 1);

    // With UsageFault below SVCall in priority the SVCall handler runs first, on a frame that is
    // not there, and the fault after it.
    REG(SHPR1) = 0x40u << 16;
    set_psplim(STACK_LIMIT);
    r = attempt(v_svc_low, STACK_LIMIT, 0, 1, KILL);
    set_psplim(0);
    REG(SHPR1) = 0;
    check_fault("the same with UsageFault at a lower priority than SVCall", 6, UFSR_STKOF);
    check("  SVCall is taken first, with UsageFault pending", svc_bad_frame == 1 && svc_bad_seq < fault.seq, 1);
    check("  as SHCSR shows", svc_bad_shcsr & SHCSR_USGFAULTPENDED, SHCSR_USGFAULTPENDED);
}

static void test_main_stack_limit(void)
{
    arm(COME_BACK);
    msp_push_low();
    check_fault("push below MSPLIM is a UsageFault with STKOF", 6, UFSR_STKOF);
    check("  its frame does not fit either, and sp is left at the limit", fault.msp, fault.msplim);
    check("  which was 16 bytes below sp", recover_sp - fault.msplim, 16);

    arm(COME_BACK);
    msp_svc_low();
    check_fault("exception frame that would cross MSPLIM", 6, UFSR_STKOF);
    check("  sp is left at the limit", fault.msp, fault.msplim);
    check("  SVCall is left pending and taken after the fault",
          (fault.shcsr & SHCSR_SVCALLPENDED) && svc_count == 1 && svc_seq > fault.seq, 1);

    check("the limit is ignored at HardFault's priority with CCR.STKOFHFNMIGN", msp_limit_ignored(), SURVIVED);
}

// ------------------------------------------------------------------ Unprivileged code

static void test_unprivileged(void)
{
    uint32_t seen[11];
    set_basepri(0x80);
    set_psplim(STACK_LIMIT);
    seen[10] = 0;
    attempt(v_special_registers, (uint32_t)seen, 0, 0, KILL);
    check("privileged MRS reads MSP", seen[0] >> 16, MAIN_STACK_PAGE >> 16);
    check("  PSP", seen[1], STACK_TOP);
    check("  PSPLIM", seen[2], STACK_LIMIT);
    check("  BASEPRI", seen[3], 0x80);
    check("  CONTROL", seen[4], 2);
    seen[10] = 1;
    attempt(v_special_registers, (uint32_t)seen, 0, 1, KILL);
    check_fault("unprivileged MRS, MSR and CPS do not fault", 0, 0);
    check("  MRS reads MSP as zero", seen[0], 0);
    check("  PSP", seen[1], 0);
    check("  PSPLIM", seen[2], 0);
    check("  BASEPRI", seen[3], 0);
    check("  PRIMASK and FAULTMASK", seen[5] | seen[6], 0);
    check("  but CONTROL as it is", seen[4], 3);
    check("  MSR leaves CONTROL as it was", seen[7], 3);
    check("  and BASEPRI", at_exit.basepri, 0x80);
    check("  and PSPLIM", at_exit.psplim, STACK_LIMIT);
    check("  MSR and CPS leave PRIMASK and FAULTMASK clear", at_exit.primask | at_exit.faultmask, 0);
    check("  MSR does set the flags", seen[8] & 0xf0000000u, 0xf0000000u);
    set_basepri(0);
    set_psplim(0);

    uint32_t r = attempt(leaf_load, CPUID, 0, 0, KILL);
    check_fault("privileged read of the system control space", 0, 0);
    check("  gives CPUID", r, REG(CPUID));
    attempt(leaf_load, CPUID, 0, 1, KILL);
    check_fault("unprivileged read of it is a BusFault", 5, BFSR_PRECISERR | BFSR_BFARVALID);
    check("  with its address", fault.bfar, CPUID);
    check("  at the instruction", fault.pc, (uint32_t)site_load);
    uint32_t vtor = REG(VTOR);
    attempt(leaf_store, VTOR, 0x10000000, 1, KILL);
    check_fault("unprivileged write to it is a BusFault", 5, BFSR_PRECISERR | BFSR_BFARVALID);
    check("  and changes nothing", REG(VTOR), vtor);
    REG(SHCSR) &= ~SHCSR_BUSFAULTENA;
    attempt(leaf_load, CPUID, 0, 1, KILL);
    REG(SHCSR) |= SHCSR_BUSFAULTENA;
    check_fault("with BusFault disabled it is a HardFault", 3, BFSR_PRECISERR | BFSR_BFARVALID);
    check("  that HFSR says was forced", fault.hfsr, HFSR_FORCED);
    attempt(leaf_load, ITM_TCR, 0, 1, KILL);
    check_fault("unprivileged read of the ITM is not a fault", 0, 0);
    attempt(leaf_store, ITM_STIM0, 'x', 1, KILL);
    check_fault("  nor is a write to a stimulus port", 0, 0);

    // CP10's field, which CP11 follows: 1 grants the FPU to privileged code alone.
    REG(CPACR) = (REG(CPACR) & ~(0xfu << 20)) | (0x5u << 20);
    r = attempt(leaf_fp, 7, 0, 0, KILL);
    check("privileged code uses a coprocessor that CPACR grants to it alone", r, 7);
    attempt(leaf_fp, 7, 0, 1, KILL);
    check_fault("unprivileged code gets a UsageFault with NOCP", 6, UFSR_NOCP);
    check("  at the instruction", fault.pc, (uint32_t)site_fp);
    REG(CPACR) |= 0xfu << 20;
    r = attempt(leaf_fp, 7, 0, 1, KILL);
    check("  and uses it once CPACR grants it in full", r, 7);
}

// ------------------------------------------------------------------ MPU

static void region(unsigned n, uint32_t base, uint32_t size, uint32_t ap, bool xn)
{
    REG(MPU_RNR) = n;
    REG(MPU_RBAR) = base | (ap << 1) | xn;
    REG(MPU_RLAR) = ((base + size - 1) & ~0x1fu) | 1;
}

// movs r0, #ANSWER; bx lr
static void put_code(uint32_t a)
{
    *(uint16_t *)a = 0x2000 | ANSWER;
    *(uint16_t *)(a + 2) = 0x4770;
}

static void denied_data(const char *what, void *fn, char *site, uint32_t a, uint32_t unprivileged)
{
    attempt(fn, a, 0x55555555, unprivileged, KILL);
    check_fault(what, 4, MMFSR_DACCVIOL | MMFSR_MMARVALID);
    check("  with its address, at the instruction", fault.mmfar == a && fault.pc == (uint32_t)site, 1);
}

static void denied_fetch(const char *what, uint32_t a, uint32_t unprivileged)
{
    attempt((void *)(a | 1), 0, 0, unprivileged, KILL);
    check_fault(what, 4, MMFSR_IACCVIOL);
    check("  at that address", fault.pc, a);
}

static void test_mpu(void)
{
    REG(PRIV_DATA) = 0x11112222;
    REG(RO_DATA) = 0x33334444;
    REG(NO_REGION) = 0x55556666;
    REG(PRIV_PAGE) = 0x77778888;
    REG(RO_PAGE) = 0x9999aaaa;
    put_code(XN_CODE);
    put_code(PRIV_CODE);
    put_code(NO_REGION + 0x100);
    put_code(PRIV_PAGE + 0x100);
    put_code(RO_PAGE + 0x100);
    region(0, 0x20000000, 0x10000, AP_RW_ANY, false);
    region(1, PRIV_DATA, 32, AP_RW_PRIV, true);
    region(2, RO_DATA, 32, AP_RO_ANY, true);
    region(3, XN_CODE, 256, AP_RW_ANY, true);
    region(4, PRIV_CODE, 256, AP_RO_PRIV, false);
    region(5, PRIV_PAGE, 0x10000, AP_RW_PRIV, false);
    region(6, RO_PAGE, 0x10000, AP_RO_ANY, true);
    region(7, MAIN_STACK_PAGE, 0x10000, AP_RW_PRIV, true);
    REG(MPU_CTRL) = MPU_ENABLE | MPU_PRIVDEFENA;

    uint32_t r = attempt(leaf_load, PRIV_DATA, 0, 0, KILL);
    check("privileged load from a privileged region", r, 0x11112222);
    denied_data("unprivileged load from it is a MemManage fault with DACCVIOL", leaf_load, site_load, PRIV_DATA, 1);
    denied_data("unprivileged store to it", leaf_store, site_store, PRIV_DATA, 1);
    check("  changes nothing", REG(PRIV_DATA), 0x11112222);
    r = attempt(leaf_load, RO_DATA, 0, 1, KILL);
    check("unprivileged load from a read-only region", r, 0x33334444);
    denied_data("unprivileged store to it", leaf_store, site_store, RO_DATA, 1);
    denied_data("privileged store to it", leaf_store, site_store, RO_DATA, 0);
    check("  changes nothing", REG(RO_DATA), 0x33334444);
    r = attempt(leaf_load, NO_REGION, 0, 0, KILL);
    check("privileged load from no region, with PRIVDEFENA", r, 0x55556666);
    denied_data("unprivileged load from no region", leaf_load, site_load, NO_REGION, 1);
    r = attempt(leaf_load, PRIV_PAGE, 0, 0, KILL);
    check("privileged load from a page that is all one privileged region", r, 0x77778888);
    denied_data("unprivileged load from it", leaf_load, site_load, PRIV_PAGE, 1);
    r = attempt(leaf_load, RO_PAGE, 0, 1, KILL);
    check("unprivileged load from a page that is all one read-only region", r, 0x9999aaaa);
    denied_data("unprivileged store to it", leaf_store, site_store, RO_PAGE, 1);
    attempt(leaf_store, (uint32_t)&scratch, 0x12345678, 1, KILL);
    check("unprivileged store to a region that allows it", scratch, 0x12345678);

    denied_fetch("unprivileged fetch from an execute-never region is a MemManage fault with IACCVIOL", XN_CODE, 1);
    denied_fetch("privileged fetch from it", XN_CODE, 0);
    r = attempt((void *)(PRIV_CODE | 1), 0, 0, 0, KILL);
    check("privileged code runs in a privileged region", r, ANSWER);
    denied_fetch("unprivileged fetch from it", PRIV_CODE, 1);
    r = attempt((void *)((NO_REGION + 0x100) | 1), 0, 0, 0, KILL);
    check("privileged code runs in no region, with PRIVDEFENA", r, ANSWER);
    denied_fetch("unprivileged fetch from no region", NO_REGION + 0x100, 1);
    r = attempt((void *)((PRIV_PAGE + 0x100) | 1), 0, 0, 0, KILL);
    check("privileged code runs in a page that is all one privileged region", r, ANSWER);
    denied_fetch("unprivileged fetch from it", PRIV_PAGE + 0x100, 1);
    denied_fetch("fetch from a page that is all one execute-never region", RO_PAGE + 0x100, 1);

    // LDRT and STRT are unprivileged accesses whatever code they are in.
    r = attempt(leaf_ldrt, RO_DATA, 0, 0, KILL);
    check("privileged LDRT from a region unprivileged code may read", r, 0x33334444);
    denied_data("privileged LDRT from a privileged region", leaf_ldrt, site_ldrt, PRIV_DATA, 0);
    denied_data("privileged STRT to it", leaf_strt, site_strt, PRIV_DATA, 0);
    attempt(leaf_ldrt, CPUID, 0, 0, KILL);
    check_fault("privileged LDRT from the system control space is a BusFault", 5, BFSR_PRECISERR | BFSR_BFARVALID);

    // Frames are pushed and popped with the privilege of the code they belong to.
    r = attempt(v_svc_at, PRIV_PAGE + 0x1000, 0, 0, KILL);
    check_fault("privileged code takes an exception with sp in a privileged region", 0, 0);
    check("  and returns from it", svc_count == 1 && r == SURVIVED, 1);
    new_frame_pc = (uint32_t)site_svc_at + 2;
    r = attempt(v_svc_at, PRIV_PAGE + 0x1000, 0, 1, NEW_FRAME);
    check_fault("unprivileged code's frame there is a MemManage fault with MSTKERR", 4, MMFSR_MSTKERR);
    check("  sp is moved all the same", fault.psp, PRIV_PAGE + 0x1000 - 32);
    check("  SVCall is left pending", fault.shcsr & SHCSR_SVCALLPENDED, SHCSR_SVCALLPENDED);
    check("  and is taken after the fault", svc_count == 1 && svc_seq > fault.seq && r == SURVIVED, 1);
    attempt(v_return_at, PRIV_PAGE + 0x1000, 0, 1, KILL);
    check_fault("return to unprivileged code with sp there is a MemManage fault with MUNSTKERR", 4, MMFSR_MUNSTKERR);

    // Without PRIVDEFENA privileged code has only the regions too, which leave out the UART, so
    // nothing is printed until the MPU is off. With HFNMIENA clear the MPU is not applied at
    // HardFault's priority and above, where FAULTMASK puts this code.
    REG(MPU_CTRL) = MPU_ENABLE;
    arm(KILL);
    set_faultmask(1);
    r = leaf_load(NO_REGION);
    set_faultmask(0);
    arm(RESUME_LEAF);
    leaf_load(NO_REGION);
    REG(MPU_CTRL) = 0;
    expect_fault = 0;
    check_fault("privileged load from no region, without PRIVDEFENA", 4, MMFSR_DACCVIOL | MMFSR_MMARVALID);
    check("  with its address", fault.mmfar, NO_REGION);
    check("  but not with FAULTMASK set and HFNMIENA clear", r, 0x55556666);

    attempt(leaf_load, PRIV_DATA, 0, 1, KILL);
    check_fault("with the MPU off again unprivileged code reads it all", 0, 0);

    // A region over the first vectors as well as region 0 refuses every load from them, but the
    // processor reads vectors with the default map, so the MemManage fault still finds its handler.
    uint32_t vtor = REG(VTOR);
    region(5, vtor, 32, AP_RW_ANY, false);
    REG(MPU_CTRL) = MPU_ENABLE | MPU_PRIVDEFENA;
    attempt(leaf_load, vtor + 16, 0, 0, KILL);
    REG(MPU_CTRL) = 0;
    region(5, PRIV_PAGE, 0x10000, AP_RW_PRIV, false);
    check_fault("privileged load from vectors two regions cover is a MemManage fault", 4,
                MMFSR_DACCVIOL | MMFSR_MMARVALID);
    check("  whose own vector is read all the same", fault.mmfar, vtor + 16);
}

// ------------------------------------------------------------------ Exception frames that cannot be reached

static void test_frames(void)
{
    attempt(v_svc_at, NOTHING, 0, 1, KILL);
    check_fault("exception frame where there is no memory is a BusFault with STKERR", 5, BFSR_STKERR);
    check("  SVCall is left pending", fault.shcsr & SHCSR_SVCALLPENDED, SHCSR_SVCALLPENDED);
    check("  and can be dropped by the handler", svc_count, 0);
    attempt(v_return_at, NOTHING, 0, 1, KILL);
    check_fault("return to a frame where there is no memory is a BusFault with UNSTKERR", 5, BFSR_UNSTKERR);
    REG(SHCSR) &= ~SHCSR_BUSFAULTENA;
    attempt(v_svc_at, NOTHING, 0, 1, KILL);
    REG(SHCSR) |= SHCSR_BUSFAULTENA;
    check_fault("with BusFault disabled the first is a HardFault", 3, BFSR_STKERR);
    check("  that HFSR says was forced", fault.hfsr, HFSR_FORCED);
}

// ------------------------------------------------------------------ Non-secure state

// Non-secure code's faults are not enabled, so each becomes a HardFault, which Secure state takes.
static void test_nonsecure(void)
{
    REG(SAU_RNR) = 0;
    REG(SAU_RBAR) = NS_BASE;
    REG(SAU_RLAR) = (NS_LIMIT & ~0x1fu) | 1;
    REG(SAU_CTRL) = 1;
    set_msp_ns(NS_STACK_TOP);
    set_msplim_ns(NS_STACK_TOP - 64);

    arm(SKIP);
    call_ns(ns_lower_sp, 0);
    check_fault("Non-secure sub sp below MSPLIM_NS is a HardFault", 3, 0);
    check("  forced by a Non-secure UsageFault with STKOF", fault.hfsr == HFSR_FORCED && fault.ns_cfsr == UFSR_STKOF, 1);

    arm(RESUME_LEAF);
    leaf_sp_ns(NS_STACK_TOP - 128);
    check_fault("Secure MSR SP_NS to below MSPLIM_NS is a UsageFault with STKOF", 6, UFSR_STKOF);
    check("  at the instruction", fault.pc, (uint32_t)site_sp_ns);
    check("  that leaves the stack pointer as it was", get_msp_ns(), NS_STACK_TOP);
    arm(RESUME_LEAF);
    leaf_sp_ns(NS_STACK_TOP - 32);
    check_fault("Secure MSR SP_NS to above it", 0, 0);
    check("  moves the stack pointer", get_msp_ns(), NS_STACK_TOP - 32);
    attempt(leaf_sp_ns, NS_STACK_TOP - 48, 0, 1, KILL);
    check_fault("unprivileged Secure code may MSR SP_NS too", 0, 0);
    check("  which moves the stack pointer", get_msp_ns(), NS_STACK_TOP - 48);
    check("  and may MRS SP_NS", attempt(leaf_get_sp_ns, 0, 0, 1, KILL), NS_STACK_TOP - 48);
    arm(KILL);
    set_msp_ns(NS_STACK_TOP - 128);
    check_fault("Secure MSR MSP_NS to below it does not fault", 0, 0);
    set_msp_ns(NS_STACK_TOP);
    set_msplim_ns(0);

    arm(COME_BACK);
    msp_blxns_low(ns_load);
    check_fault("BLXNS with no room for what it pushes is a UsageFault with STKOF", 6, UFSR_STKOF);

    // The Non-secure MPU, with one region for all the Non-secure memory but its last 4 KB.
    NS_REG(MPU_RNR) = 0;
    NS_REG(MPU_RBAR) = NS_BASE | (AP_RW_ANY << 1);
    NS_REG(MPU_RLAR) = (NS_MPU_LIMIT & ~0x1fu) | 1;
    NS_REG(MPU_CTRL) = MPU_ENABLE;
    REG(NS_BASE + 0x800) = 0x600df00d;
    arm(SKIP);
    uint32_t r = call_ns(ns_load, NS_BASE + 0x800);
    check_fault("Non-secure load from its MPU's region", 0, 0);
    check("  reads the memory", r, 0x600df00d);
    arm(SKIP);
    call_ns(ns_load, NS_MPU_LIMIT + 1);
    check_fault("Non-secure load from outside it is a HardFault", 3, 0);
    check("  forced by a Non-secure MemManage fault with DACCVIOL",
          fault.hfsr == HFSR_FORCED && fault.ns_cfsr == (MMFSR_DACCVIOL | MMFSR_MMARVALID), 1);
    check("  with its address", fault.ns_mmfar, NS_MPU_LIMIT + 1);
    arm(KILL);
    r = leaf_load(NS_MPU_LIMIT + 1);
    check_fault("which the Secure MPU, off, lets Secure code read", 0, 0);
    expect_fault = 0;
    NS_REG(MPU_CTRL) = 0;
    REG(SAU_CTRL) = 0;
}

// ------------------------------------------------------------------ Exclusive accesses

#define WATCHDOG_SCRATCH0 0x400d800cu

uint32_t excl_pair(volatile uint32_t *from, volatile uint32_t *to, uint32_t value);
uint32_t excl_pair_b(volatile uint32_t *from, volatile uint32_t *to, uint32_t value);
uint32_t excl_pair_h(volatile uint32_t *from, volatile uint32_t *to, uint32_t value);

// The RP2350's exclusive monitor covers the main SRAM alone, and anywhere else a store-exclusive
// is made like any other store and then reports that it failed (datasheet, 2.1.6.2).
static void test_exclusives(void)
{
    static volatile uint32_t word;
    volatile uint32_t *scratch = (volatile uint32_t *)WATCHDOG_SCRATCH0;
    word = 1;
    check("store-exclusive to main SRAM, after a load-exclusive there, succeeds", excl_pair(&word, &word, 2), 0);
    check("  and stores", word, 2);
    check("  with none before it, it fails", excl_pair(0, &word, 3), 1);
    check("  and stores nothing", word, 2);
    *scratch = 0x11111111;
    check("store-exclusive to a peripheral, after a load-exclusive there, reports failure",
          excl_pair(scratch, scratch, 0x22222222), 1);
    check("  but stores", *scratch, 0x22222222);
    check("  with none before it, it fails", excl_pair(0, scratch, 0x33333333), 1);
    check("  and stores nothing", *scratch, 0x22222222);
    check("  after a load-exclusive from main SRAM it reports failure", excl_pair(&word, scratch, 0x44444444), 1);
    check("  but stores", *scratch, 0x44444444);
    check("store-exclusive to main SRAM after a load-exclusive from a peripheral fails", excl_pair(scratch, &word, 5), 1);
    check("  and stores nothing", word, 2);
    check("the byte and halfword forms succeed in main SRAM",
          excl_pair_b(&word, &word, 0x55) + excl_pair_h(&word, &word, 0x6677), 0);
    check("  and store", word, 0x6677);
    check("  and report failure at a peripheral", excl_pair_b(scratch, scratch, 0) + excl_pair_h(scratch, scratch, 0), 2);
    *scratch = 0;
}

void main(void)
{
    REG(RESETS_CLR) = 1u << 26;
    while (!(REG(RESETS_DONE) & (1u << 26)))
        ;
    REG(UART0_CR) = 0x301;
    puts_("Protection test\n");
    REG(SHCSR) |= 7u << 16;
    REG(CPACR) |= 0xfu << 20;
    REG(MPU_CTRL) = 0;
    set_psplim(0);
    safe_sp = STACK_TOP;
    test_process_stack_limit();
    test_main_stack_limit();
    test_unprivileged();
    test_mpu();
    test_frames();
    test_nonsecure();
    test_exclusives();
    puts_(fails ? "PROT FAIL: " : "PROT PASS: ");
    putdec(passes);
    puts_(" passed, ");
    putdec(fails);
    puts_(" failed\n");
    for (;;)
        __asm volatile("wfi");
}
