// Test firmware for ci/history-test.sh, which looks in the execution history for each thing this
// does: loops with known numbers of turns, an SVC, three SysTick interrupts, starting and
// resetting core 1, and a HardFault at the end.
#include "hardware/structs/systick.h"
#include "pico/multicore.h"
#include "pico/stdlib.h"

uint32_t loop_plain(uint32_t turns);
uint32_t loop_nested(uint32_t outer, uint32_t inner);
uint32_t loop_calls(uint32_t turns);
uint32_t loop_twins(void);
void svc_once(void);
void fault_here(void);

volatile uint32_t result, svcs, ticks, core1_ran;

__attribute__((noinline)) void finished(void)
{
    for (;;)
        __asm volatile("wfi");
}

void isr_svcall(void)
{
    svcs++;
}

void isr_systick(void)
{
    ticks++;
}

void isr_hardfault(void)
{
    finished();
}

// The test halts at each of these to turn history on, read it, or clear it.
__attribute__((noinline)) void stretch_start(void)
{
    __asm volatile("nop");
}

__attribute__((noinline)) void stretch_end(void)
{
    __asm volatile("nop");
}

__attribute__((noinline)) void loops_done(void)
{
    __asm volatile("nop");
}

__attribute__((noinline)) void again_done(void)
{
    __asm volatile("nop");
}

__attribute__((noinline)) void exceptions_done(void)
{
    __asm volatile("nop");
}

__attribute__((noinline)) void core1_reset_done(void)
{
    __asm volatile("nop");
}

static void core1_main(void)
{
    core1_ran = loop_plain(50);
    for (;;)
        __asm volatile("wfi");
}

int main(void)
{
    // Time for a script to set its first breakpoint, since the machine starts as the script does.
    busy_wait_ms(50);
    stretch_start();
    result = loop_plain(12);
    result += loop_nested(3, 4);
    result += loop_calls(5);
    stretch_end();

    result += loop_plain(1000);
    result += loop_nested(6, 40);
    result += loop_calls(300);
    result += loop_twins();
    loops_done();
    // Code that has run many times already, for history turned on only now.
    result += loop_plain(7);
    again_done();

    svc_once();
    // An interrupt every 2000 cycles of the system clock, three times.
    systick_hw->rvr = 1999;
    systick_hw->cvr = 0;
    systick_hw->csr = 7;
    while (ticks < 3)
        tight_loop_contents();
    systick_hw->csr = 0;
    exceptions_done();

    multicore_launch_core1(core1_main);
    while (!core1_ran)
        tight_loop_contents();
    multicore_reset_core1();
    core1_reset_done();

    fault_here();
    finished();
}
