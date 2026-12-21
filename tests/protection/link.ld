/* Secure code and data, then the code the test runs in Non-secure state, where protection.c's SAU
   region is. */
MEMORY {
    S (rwx) : ORIGIN = 0x20000000, LENGTH = 32K
    NS (rx) : ORIGIN = 0x20008000, LENGTH = 4K
}
SECTIONS {
    .s : { KEEP(*(.vectors)) *(.text*) *(.rodata*) *(.data*) . = ALIGN(4); } > S
    .bss (NOLOAD) : { __bss_start = .; *(.bss*) *(COMMON) . = ALIGN(4); __bss_end = .; } > S
    .ns : { *(.ns_text*) . = ALIGN(4); } > NS
    /DISCARD/ : { *(.ARM.exidx*) *(.comment) }
}
