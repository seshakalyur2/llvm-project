; RUN: llc -O0 -mtriple=spirv64-unknown-unknown < %s | FileCheck %s
; RUN: %if spirv-tools %{ llc -O0 -mtriple=spirv64-unknown-unknown -filetype=obj < %s  | spirv-val %}

target triple = "spirv64-amd-amdhsa"

define spir_func i1 @eq(i1 %p) addrspace(4) {
  ; CHECK: Begin function eq
  ; CHECK: OpLogicalEqual
  %r = icmp eq i1 false, %p
  ret i1 %r
}

define spir_func i1 @ne(i1 %p) addrspace(4) {
  ; CHECK: Begin function ne
  ; CHECK: OpLogicalNotEqual
  %r = icmp ne i1 false, %p
  ret i1 %r
}

define spir_func i1 @ugt(i1 %p) addrspace(4) {
  ; CHECK: Begin function ugt
  ; CHECK: OpUGreaterThan
  %r = icmp ugt i1 false, %p
  ret i1 %r
}

define spir_func i1 @uge(i1 %p) addrspace(4) {
  ; CHECK: Begin function uge
  ; CHECK: OpUGreaterThanEqual
  %r = icmp uge i1 false, %p
  ret i1 %r
}

define spir_func i1 @ult(i1 %p) addrspace(4) {
  ; CHECK: Begin function ult
  ; CHECK: OpULessThan
  %r = icmp ult i1 false, %p
  ret i1 %r
}

define spir_func i1 @ule(i1 %p) addrspace(4) {
  ; CHECK: Begin function ule
  ; CHECK: OpULessThanEqual
  %r = icmp ule i1 false, %p
  ret i1 %r
}

define spir_func i1 @sgt(i1 %p) addrspace(4) {
  ; CHECK: Begin function sgt
  ; CHECK: OpSGreaterThan
  %r = icmp sgt i1 false, %p
  ret i1 %r
}

define spir_func i1 @sge(i1 %p) addrspace(4) {
  ; CHECK: Begin function sge
  ; CHECK: OpSGreaterThanEqual
  %r = icmp sge i1 false, %p
  ret i1 %r
}

define spir_func i1 @slt(i1 %p) addrspace(4) {
  ; CHECK: Begin function slt
  ; CHECK: OpSLessThan 
  %r = icmp slt i1 false, %p
  ret i1 %r
}

define spir_func i1 @sle(i1 %p) addrspace(4) {
  ; CHECK: Begin function sle
  ; CHECK: OpSLessThanEqual 
  %r = icmp sle i1 false, %p
  ret i1 %r
}
