; RUN: %opt -load-pass-plugin=%plugin -passes="optiguard-dce,verify" -S < %s | %FileCheck %s

; Test 1: Exact dominating predicate (%x <u %n) implies dominated duplicate.
; CHECK-LABEL: @exact_redundant_icmp(
; CHECK-NOT: %dup = icmp ult
; CHECK-NOT: br i1 %dup
; CHECK: br label %safe
; CHECK-NOT: trap:
define i32 @exact_redundant_icmp(i32 %x, i32 %n) {
entry:
  %guard = icmp ult i32 %x, %n
  br i1 %guard, label %check2, label %exit

check2:
  %dup = icmp ult i32 %x, %n
  br i1 %dup, label %safe, label %trap

safe:
  ret i32 %x

trap:
  ret i32 -1

exit:
  ret i32 0
}

; Test 2: Strictly stronger dominating constant bound (%x <s 5 implies %x <s 10).
; CHECK-LABEL: @stronger_bound(
; CHECK-NOT: %weak = icmp slt
; CHECK-NOT: br i1 %weak
; CHECK: br label %ok
; CHECK-NOT: bad:
define i32 @stronger_bound(i32 %x) {
entry:
  %strong = icmp slt i32 %x, 5
  br i1 %strong, label %inner, label %other

inner:
  %weak = icmp slt i32 %x, 10
  br i1 %weak, label %ok, label %bad

ok:
  ret i32 1

bad:
  ret i32 -1

other:
  ret i32 0
}

; Test 3: Negated dominating branch (false edge of %p == null implies %p != null).
; CHECK-LABEL: @negated_null_check(
; CHECK-NOT: %not_null = icmp ne
; CHECK-NOT: br i1 %not_null
; CHECK: br label %deref
; CHECK-NOT: fail:
define i32 @negated_null_check(ptr %p) {
entry:
  %is_null = icmp eq ptr %p, null
  br i1 %is_null, label %ret_zero, label %use

use:
  %not_null = icmp ne ptr %p, null
  br i1 %not_null, label %deref, label %fail

deref:
  %v = load i32, ptr %p
  ret i32 %v

fail:
  ret i32 -1

ret_zero:
  ret i32 0
}
