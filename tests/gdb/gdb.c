// For a debugger to stop and look into: count() adds one to counter every millisecond until the
// debugger sets release, and the firmware then prints release and stops at a BKPT, which a debugger
// steps past to let it print that it is done.
#include <stdio.h>

#include "pico/stdlib.h"

volatile uint32_t counter;
volatile uint32_t release;

void __attribute__((noinline)) count(void)
{
    counter++;
}

int main(void)
{
    stdio_init_all();
    printf("GDB TEST READY\n");
    while (!release) {
        count();
        sleep_ms(1);
    }
    printf("GDB TEST RELEASED %lu\n", (unsigned long)release);
    __breakpoint();
    printf("GDB TEST DONE\n");
    for (;;)
        tight_loop_contents();
}
