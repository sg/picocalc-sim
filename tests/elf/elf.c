// Starts from an ELF file in flash or in RAM, says which, then locks up inside stop_here, which the
// emulator's message about the lockup should name from the ELF's symbols.
#include <stdio.h>

#include "pico/stdlib.h"

void __attribute__((noinline)) stop_here(void)
{
    // At FAULTMASK's priority the undefined instruction's fault cannot be taken, so the core locks up
    // at this address.
    __asm volatile("cpsid f\n udf #0");
}

int main(void)
{
    stdio_init_all();
#if PICO_NO_FLASH
    printf("ELF STARTED in RAM\n");
#else
    printf("ELF STARTED in flash\n");
#endif
    stop_here();
}
