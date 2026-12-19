// Spends known shares of its time in a few functions, for the profiler to find: heavy() takes three
// times as long as light(); deep() calls itself five times before it spins, so its time must count
// once, not once for each call; timed()'s load takes twice as long as the add after it; hops()
// does little but call hop() and have it return; a timer interrupt every millisecond takes about a
// twentieth of core 0's time, at a period that is a whole number of the profiler's; core 0 sleeps
// for a while each round; core 1 spins for a while, then for good in a function whose caller ends
// with the call; and after the last round core 0 calls finished(), for a breakpoint.
#include "hardware/clocks.h"
#include "pico/multicore.h"
#include "pico/stdlib.h"

#define TURNS 400000u
#define ROUNDS 12

uint32_t spin_light(uint32_t n), spin_heavy(uint32_t n), spin_deep(uint32_t n), spin_tick(uint32_t n);
uint32_t spin_core1(uint32_t n), timed(uint32_t n, const uint32_t *word), hops(uint32_t n);
void no_return(void);

volatile uint32_t sink;
const uint32_t one = 1;

uint32_t __attribute__((noinline)) light(void)
{
    return spin_light(TURNS) + 1;
}

uint32_t __attribute__((noinline)) heavy(void)
{
    return spin_heavy(3 * TURNS) + 1;
}

// Storing the result in a volatile before using it keeps the compiler from turning the recursion
// into a loop.
uint32_t __attribute__((noinline)) deep(uint32_t calls)
{
    if (!calls)
        return spin_deep(TURNS) + 1;
    sink = deep(calls - 1);
    return sink + 1;
}

// A twentieth of a millisecond at three clock cycles a turn.
static bool tick(repeating_timer_t *t)
{
    (void)t;
    sink += spin_tick(clock_get_hz(clk_sys) / 60000);
    return true;
}

void __attribute__((noinline)) finished(void)
{
    __asm volatile("nop");
}

// Something to do after the call keeps the compiler from leaving core1_main() with a jump to it.
static void core1_main(void)
{
    sink += spin_core1(TURNS);
    no_return();
    sink++;
}

int main(void)
{
    static repeating_timer_t timer;
    multicore_launch_core1(core1_main);
    add_repeating_timer_us(-1000, tick, NULL, &timer);
    for (int round = 0; round < ROUNDS; round++) {
        sink += light();
        sink += heavy();
        sink += deep(5);
        sink += timed(TURNS / 2, &one);
        sink += hops(TURNS / 4);
        sleep_ms(20);
    }
    finished();
    for (;;)
        __asm volatile("wfi");
}
