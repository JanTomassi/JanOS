ENTRY(_start)
SECTIONS {
    . = 0x40080000;
    __text = .;
    .text : {
        KEEP(*(.boot))
        *(EXCLUDE_FILE (*user_demo.c.o) .text .text.*)
    }
    . = ALIGN(4096);
    __user = .;
    .user : { *user_demo.c.o(.text .text.* .rodata .rodata.*) }
    . = ALIGN(4096);
    __rodata = .;
    .rodata : { *(.rodata .rodata.*) }
    . = ALIGN(4096);
    __data = .;
    .data : { *(.data .data.*) }
    .bss (NOLOAD) : ALIGN(16) {
        __bss = .;
        *(.bss .bss.* COMMON)
        . = ALIGN(16);
        __bss_end = .;
        . += 32768;
        __stack_top = .;
    }
    ASSERT(__stack_top <= 0x401ff000, "kernel overlaps user stack")
    ASSERT(SIZEOF(.user) > 0, "missing user code")
    /DISCARD/ : { *(.comment .note* .eh_frame*) }
}
