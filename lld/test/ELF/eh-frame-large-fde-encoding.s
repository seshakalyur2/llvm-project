# REQUIRES: x86

## Test that demonstrates FDE encoding overflow when .eh_frame is placed
## far from .text, and the fix using 8-byte (sdata8) FDE encoding.
##
## With the default 4-byte FDE encoding (sdata4), a PC-relative offset
## to .text can overflow if .eh_frame is placed more than 2GB away.
## Using -large-fde-encoding (or mcmodel=large) switches to 8-byte
## FDE encoding which can address the full 64-bit address space.

# RUN: rm -rf %t && split-file %s %t

## Test 1: With default sdata4 encoding, placing .eh_frame far from .text
## causes an overflow error.
# RUN: llvm-mc -filetype=obj -triple=x86_64-linux-gnu --large-fde-encoding=false \
# RUN:   %t/test.s -o %t/test-small.o
# RUN: not ld.lld %t/test-small.o -T %t/far.lds -o /dev/null 2>&1 | \
# RUN:   FileCheck %s --check-prefix=OVERFLOW

## Test 2: With sdata8 encoding via -large-fde-encoding, no overflow.
# RUN: llvm-mc -filetype=obj -triple=x86_64-linux-gnu -large-fde-encoding \
# RUN:   %t/test.s -o %t/test-large.o
# RUN: ld.lld %t/test-large.o -T %t/far.lds -o %t/out

# OVERFLOW: ld.lld: error: <internal>:(.eh_frame+0x{{[0-9a-fA-F]+}}): relocation R_X86_64_PC32 out of range

#--- test.s
.text
.globl _start
.type _start, @function
_start:
  .cfi_startproc
  ret
  .cfi_endproc

#--- far.lds
SECTIONS {
  ## Place .text at a low address
  . = 0x1000;
  .text : { *(.text) }

  ## Place .eh_frame more than 2GB away to trigger overflow with sdata4
  . = 0x100001000;
  .eh_frame : { *(.eh_frame) }
}
