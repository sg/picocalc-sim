// Takes each core's stack below its lowest address and reads and writes through null pointers, each
// in a known way, for a debugger's stack overflow and null pointer stops to report, with between
// them a deep call that stays inside the stack and reads of the boot ROM that firmware may make.
#include "hardware/irq.h"
#include "pico/bootrom.h"
#include "pico/multicore.h"
#include "pico/stdlib.h"

#define BIG 0xc00
#define NVIC_ISPR 0xe000e200u

extern char __StackBottom, __StackOneBottom;
void edge_irq(uint32_t sp, volatile uint32_t *ispr, uint32_t bit);
void probe_push(uint32_t sp, uint32_t by), probe_sub(uint32_t sp, uint32_t by), probe_add_reg(uint32_t sp, uint32_t by);
void probe_push_one(uint32_t sp, uint32_t by), probe_far(uint32_t sp, uint32_t by), probe_psp(uint32_t sp, uint32_t by);
void probe_mov(uint32_t sp, uint32_t to), probe_edge(uint32_t sp, uint32_t to);
void probe_push_wide(uint32_t sp, uint32_t by), probe_str_back(uint32_t sp, uint32_t by);
void probe_strd_back(uint32_t sp, uint32_t by), probe_sub_wide(uint32_t sp, uint32_t by);
void probe_subw(uint32_t sp, uint32_t by), probe_sub_reg(uint32_t sp, uint32_t by);
void probe_vpush(uint32_t sp, uint32_t by);

struct thing {
    uint32_t a, b, c;
};

volatile uint32_t sink;
volatile bool core1_done;
// Read at run time, so that the compiler cannot tell the pointers made from it are null.
static void *volatile nothing;

static inline uint32_t sp_now(void)
{
    uint32_t sp;
    __asm volatile("mov %0, sp" : "=r"(sp));
    return sp;
}

// Calls itself until sp is at or below the address given.
__attribute__((noinline)) static uint32_t descend(uint32_t until)
{
    volatile uint32_t here[4];
    here[0] = sink;
    if (sp_now() > until)
        sink = descend(until) + 1;
    return here[0] + 1;
}

// A frame larger than the stack, which the compiler makes with one subtraction from sp.
__attribute__((noinline)) static uint32_t big(void)
{
    volatile uint8_t room[BIG];
    room[0] = (uint8_t)sink;
    room[BIG - 1] = 1;
    return (uint32_t)room[0] + room[BIG - 1];
}

static void spare_isr(void)
{
}

__attribute__((noinline)) static void rom_reads(void)
{
    sink = (uintptr_t)rom_func_lookup(ROM_FUNC_CONNECT_INTERNAL_FLASH);
    sink = *(volatile uint8_t *)0x13;
    sink = *(volatile uint8_t *)0x1000;
}

__attribute__((noinline)) static void null_read(void)
{
    struct thing *p = nothing;
    sink = p->c;
}

__attribute__((noinline)) static void null_byte(void)
{
    volatile uint8_t *p = nothing;
    sink = *p;
}

__attribute__((noinline)) static void null_write(void)
{
    struct thing *p = nothing;
    p->b = 1;
}

__attribute__((noinline)) void staged(void)
{
    sink++;
}

// A call that pushes with sp back inside the stack, which is how a debugger sees that an overflow
// is over.
__attribute__((noinline)) static void back(void)
{
    staged();
    sink++;
}

__attribute__((noinline)) void finished(void)
{
    sink++;
}

static void core1_main(void)
{
    uint32_t lowest = (uint32_t)&__StackOneBottom;
    sink = descend(lowest + 0x100);
    sink = descend(lowest - 0x200);
    core1_done = true;
    for (;;)
        __asm volatile("wfi");
}

int main(void)
{
    uint32_t lowest = (uint32_t)&__StackBottom;
    sink = descend(lowest + 0x100);
    rom_reads();
    staged();

    unsigned irq = (unsigned)user_irq_claim_unused(true);
    irq_set_exclusive_handler(irq, spare_isr);
    irq_set_enabled(irq, true);
    edge_irq(lowest + 16, (volatile uint32_t *)(NVIC_ISPR + 4 * (irq / 32)), 1u << (irq % 32));
    back();

    // A push of one word that ends with sp at the stack's lowest address, which is still inside it.
    probe_push_one(lowest + 4, 0);
    back();
    // Each starts at the stack's lowest address, so that the instruction alone takes sp below it.
    static void (*const probes[])(uint32_t, uint32_t) = {
        probe_push,      probe_sub,       probe_add_reg,   probe_mov,
#if !PICO_RP2040
        probe_push_wide, probe_str_back,  probe_strd_back, probe_sub_wide, probe_subw, probe_sub_reg, probe_vpush,
#endif
    };
    for (unsigned i = 0; i < count_of(probes); i++) {
        probes[i](lowest, probes[i] == probe_add_reg ? (uint32_t)-12 : probes[i] == probe_mov ? lowest - 20 : 12);
        back();
    }
    // An overflow that ends with sp put at the stack's lowest address, which is back inside the
    // stack, so that the one after it is a new overflow.
    probe_edge(lowest, lowest);
    back();
    // Neither of these is the main stack overflowing: a push far below it, as on a stack placed
    // elsewhere, and a push below it by a thread on the process stack.
    probe_far(lowest - 0x20000, 0);
    probe_psp(lowest - 0x40, 0);
    back();
    sink = big();
    sink = descend(lowest - 0x700);
    back();
    // A second overflow after the first is over.
    sink = descend(lowest - 0x100);
    back();

    // A reset of core 1 first, as firmware that starts it more than once does, which a debugger's
    // stack stop has to last through.
    multicore_reset_core1();
    multicore_launch_core1(core1_main);
    while (!core1_done)
        tight_loop_contents();

    null_read();
    null_byte();
    null_write();
    finished();
    for (;;)
        __asm volatile("wfi");
}
