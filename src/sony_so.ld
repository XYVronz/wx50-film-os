PHDRS
{
  text PT_LOAD FILEHDR PHDRS FLAGS(5); /* R + X */
  data PT_LOAD FLAGS(6);               /* R + W */
  dynamic PT_DYNAMIC FLAGS(6);
}

SECTIONS
{
  . = SIZEOF_HEADERS;
  .hash          : { *(.hash) } :text
  .dynsym        : { *(.dynsym) } :text
  .dynstr        : { *(.dynstr) } :text
  .rel.dyn       : { *(.rel.dyn) } :text
  .rel.plt       : { *(.rel.plt) } :text
  .plt           : { *(.plt) } :text
  .text          : { *(.text .text.*) } :text
  .rodata        : { *(.rodata .rodata.*) } :text
  .ARM.exidx     : { *(.ARM.exidx* .gnu.linkonce.armexidx.*) } :text

  . = ALIGN(0x8000) + (. & 0x7fff);
  .dynamic       : { *(.dynamic) } :data :dynamic
  .got           : { *(.got.plt) *(.got) } :data
  .data          : { *(.data .data.*) } :data
  .bss           : { *(.bss .bss.* COMMON) } :data
}
