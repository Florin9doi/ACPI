ENTRY(efi_main)
SECTIONS
{
  . = 0x1000;
  .text   : { *(.text*) }
  . = ALIGN(4096);
  .data   : { *(.rodata*) *(.data*) *(.bss*) *(COMMON) }
  . = ALIGN(4096);
  .reloc  : { KEEP(*(.reloc)) }
  /DISCARD/ : { *(.note*) *(.comment*) *(.eh_frame*) *(.dyn*) *(.gnu*) *(.hash) *(.interp) }
}
