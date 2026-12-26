; RUN: %opt -load-pass-plugin=%plugin -passes="optiguard-dce,verify" -S < %s | %FileCheck %s

; Test 1: Pre-guard (%n <=u %len) + loop induction (%i <u %n) implies
; the inner bounds check (%i <u %len) is always true and can be folded away.
; CHECK-LABEL: @loop_transitive_bounds(
; CHECK-LABEL: loop.body:
; CHECK-NOT: %bcheck = icmp ult
; CHECK-NOT: br i1 %bcheck
; CHECK: br label %loop.latch
; CHECK-NOT: trap:
define i64 @loop_transitive_bounds(ptr %arr, i64 %n, i64 %len) {
entry:
  %pre = icmp ule i64 %n, %len
  br i1 %pre, label %loop.header, label %exit

loop.header:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop.latch ]
  %sum = phi i64 [ 0, %entry ], [ %sum.next, %loop.latch ]
  %cond = icmp ult i64 %i, %n
  br i1 %cond, label %loop.body, label %exit

loop.body:
  %bcheck = icmp ult i64 %i, %len
  br i1 %bcheck, label %loop.latch, label %trap

loop.latch:
  %gep = getelementptr inbounds i64, ptr %arr, i64 %i
  %val = load i64, ptr %gep
  %sum.next = add i64 %sum, %val
  %i.next = add nuw nsw i64 %i, 1
  br label %loop.header

trap:
  ret i64 -1

exit:
  %res = phi i64 [ 0, %entry ], [ %sum, %loop.header ]
  ret i64 %res
}

; Test 2: Constant-trip-count loop proven by ScalarEvolution.
; CHECK-LABEL: @loop_const_bound_scev(
; CHECK-LABEL: loop.body:
; CHECK-NOT: %in_bounds = icmp ult
; CHECK-NOT: br i1 %in_bounds
; CHECK: br label %loop.latch
; CHECK-NOT: trap:
define i32 @loop_const_bound_scev(ptr %arr) {
entry:
  br label %loop.header

loop.header:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop.latch ]
  %acc = phi i32 [ 0, %entry ], [ %acc.next, %loop.latch ]
  %loop.cond = icmp ult i64 %i, 64
  br i1 %loop.cond, label %loop.body, label %exit

loop.body:
  %in_bounds = icmp ult i64 %i, 128
  br i1 %in_bounds, label %loop.latch, label %trap

loop.latch:
  %ptr = getelementptr inbounds i32, ptr %arr, i64 %i
  %elem = load i32, ptr %ptr
  %acc.next = add i32 %acc, %elem
  %i.next = add nuw nsw i64 %i, 1
  br label %loop.header

trap:
  ret i32 -1

exit:
  ret i32 %acc
}
