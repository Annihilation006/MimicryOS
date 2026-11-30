ENTRY(_start)
SECTIONS {
  . = 0;
  .text : { KEEP(*(.text._start)) *(.text*) }
  .rodata : { *(.rodata*) }
  .data : { *(.data*) }
  /DISCARD/ : { *(.bss*) *(.comment) *(.note*) *(.eh_frame*) }
}
