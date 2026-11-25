/* Test-only synthetic addresses. These are not X6200 reservations. */
ENTRY(arm_test_init)
MEMORY {
    SIM_CODE (rx) : ORIGIN = 0x01000000, LENGTH = 2M
    SIM_RAM (rw) : ORIGIN = 0x02000000, LENGTH = 512K
}
SECTIONS {
    .text 0x01002000 : { *(.text*) *(.rodata*) } > SIM_CODE
    .ARM.extab : { *(.ARM.extab*) } > SIM_CODE
    .ARM.exidx : { *(.ARM.exidx*) } > SIM_CODE
    .data : { *(.data*) } > SIM_RAM
    .bss (NOLOAD) : { *(.bss*) *(COMMON) } > SIM_RAM
    /DISCARD/ : { *(.comment) *(.note*) }
}
