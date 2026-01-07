# REQUIRES: x86

## Test that demonstrates LSDA encoding overflow when .gcc_except_table is placed
## far from .text/.eh_frame, and the fix using medium code model with 64-bit encodings.
##
## With the small code model, 32-bit encodings (udata4) are used for LSDAEncoding.
## With the medium code model, 64-bit encodings (absptr) are used which can
## address the full 64-bit address space without overflow.

# RUN: rm -rf %t && split-file %s %t

## Compile IR with small code model - uses 32-bit LSDA encoding (udata4)
# RUN: llc -mtriple=x86_64-linux-gnu -code-model=small -filetype=obj %t/test.ll -o %t/test-small.o

## Compile IR with medium code model - uses 64-bit LSDA encoding (absptr)
# RUN: llc -mtriple=x86_64-linux-gnu -code-model=medium -filetype=obj %t/test.ll -o %t/test-medium.o

## Test 1: With small model encoding, placing .gcc_except_table far from .text
## causes a relocation overflow error.
# RUN: not ld.lld %t/test-small.o -T %t/far.lds -o /dev/null 2>&1 | \
# RUN:   FileCheck %s --check-prefix=OVERFLOW

## Test 2: With medium model encoding (64-bit), no overflow occurs.
# RUN: ld.lld %t/test-medium.o -T %t/far.lds -o %t/out

# OVERFLOW: error: {{.*}}:(.eh_frame+0x{{[0-9a-fA-F]+}}): relocation {{.*}} out of range

#--- test.ll
target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"

@_ZTIi = dso_local constant ptr null

define dso_local i32 @_start() uwtable personality ptr @personality {
entry:
  invoke void @callee()
          to label %ret unwind label %lpad

lpad:
  %0 = landingpad { ptr, i32 }
          catch ptr @_ZTIi
  br label %ret

ret:
  ret i32 0
}

define dso_local void @callee() {
  ret void
}

define dso_local i32 @personality(...) {
  ret i32 0
}

#--- far.lds
SECTIONS {
  . = 0x1000;
  .text : { *(.text*) }
  .eh_frame : { *(.eh_frame) }
  . = 0x100001000;
  .gcc_except_table : { *(.gcc_except_table*) }
  .data : { *(.data*) }
}
