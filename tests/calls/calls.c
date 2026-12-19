// Calls that nest, recurse, use a large stack frame or one sized at run time and run inside an
// interrupt and on core 1, then a fault, for a debugger's call stack, Step out and Step over to work
// through.
#include <stdio.h>

#include "pico/multicore.h"
#include "pico/stdlib.h"

volatile uint32_t sink;
volatile bool irq_done, core1_done;

uint32_t __attribute__((noinline)) leaf(uint32_t x)
{
    return x * 3 + sink;
}

// Storing the result in a volatile before using it keeps the compiler from turning the recursion
// into a loop.
uint32_t __attribute__((noinline)) down(uint32_t n)
{
    if (n == 0)
        return leaf(n);
    sink = down(n - 1);
    return sink + 1;
}

uint32_t __attribute__((noinline)) frame_hog(uint32_t n)
{
    volatile uint32_t buf[40];
    for (uint32_t i = 0; i < 40; i++)
        buf[i] = n + i;
    return leaf(buf[n % 40]);
}

// The array moves the stack pointer by an amount known only at run time, so the caller can only be
// found through the frame pointer that the call frame information says the function keeps.
uint32_t __attribute__((noinline)) on_the_stack(uint32_t n)
{
    volatile uint32_t buf[n];
    for (uint32_t i = 0; i < n; i++)
        buf[i] = i;
    return leaf(buf[n - 1]) + buf[0];
}

void __attribute__((noinline)) in_irq(void)
{
    sink += leaf(7);
}

static int64_t alarm_fired(alarm_id_t id, void *data)
{
    in_irq();
    irq_done = true;
    return 0;
}

void __attribute__((noinline)) on_core1(void)
{
    sink += leaf(99);
}

// Core 1 starts here from the boot ROM's launch code, which has no names, so its calls end there.
static void core1_main(void)
{
    on_core1();
    core1_done = true;
    for (;;)
        tight_loop_contents();
}

void __attribute__((noinline)) fault_here(void)
{
    __asm volatile("udf #0");
}

int main(void)
{
    stdio_init_all();
    printf("CALLS READY\n");
    sink = down(3);
    sink += frame_hog(5);
    sink += on_the_stack(23);
    add_alarm_in_us(200, alarm_fired, NULL, true);
    while (!irq_done)
        tight_loop_contents();
    multicore_launch_core1(core1_main);
    while (!core1_done)
        tight_loop_contents();
    printf("CALLS DONE %lu\n", (unsigned long)sink);
    fault_here();
    for (;;)
        tight_loop_contents();
}
