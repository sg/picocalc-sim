// Calls that nest, recurse, use a large stack frame and run inside an interrupt, then a fault, for a
// debugger's call stack, Step out and Step over to work through.
#include <stdio.h>

#include "pico/stdlib.h"

volatile uint32_t sink;
volatile bool irq_done;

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
    add_alarm_in_us(200, alarm_fired, NULL, true);
    while (!irq_done)
        tight_loop_contents();
    printf("CALLS DONE %lu\n", (unsigned long)sink);
    fault_here();
    for (;;)
        tight_loop_contents();
}
