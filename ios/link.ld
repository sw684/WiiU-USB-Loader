OUTPUT_ARCH(arm)
SECTIONS
{
	. = BASE;
	.image : { KEEP(*(.head)) *(.text*) *(.rodata*) *(.data*) *(.bss*) *(COMMON) . = ALIGN(0x40); }
	/DISCARD/ : { *(.ARM*) *(.comment) *(.note*) }
	.bad : { *(.got*) *(.rel*) }
}
ASSERT(SIZEOF(.bad) == 0, "not position independent")
