/* The vDSO's layout (build.sh): one PT_LOAD from offset 0, the data page 16 KB below it, no writable data. */
SECTIONS {
  PROVIDE(_dkl_vvar = . - 0x4000);
  . = SIZEOF_HEADERS;
  .hash : { *(.hash) } :text
  .gnu.hash : { *(.gnu.hash) }
  .dynsym : { *(.dynsym) }
  .dynstr : { *(.dynstr) }
  .gnu.version : { *(.gnu.version) }
  .gnu.version_d : { *(.gnu.version_d) }
  .gnu.version_r : { *(.gnu.version_r) }
  .note : { *(.note.*) } :text
  .dynamic : { *(.dynamic) } :text :dynamic
  .rodata : { *(.rodata*) } :text
  .text : { *(.text*) } :text
  /DISCARD/ : { *(.data .data.* .bss .bss.* .got .got.plt .plt .eh_frame .eh_frame_hdr .comment) }
}
PHDRS {
  text PT_LOAD FLAGS(5) FILEHDR PHDRS;
  dynamic PT_DYNAMIC FLAGS(4);
}
