; RUN: %opt -load-pass-plugin=%plugin -passes="optiguard-dce,verify" -S < %s | %FileCheck %s

; Negative test 1: Value reloaded from memory after a potentially aliasing store.
; The pass MUST NOT eliminate the second check.
; CHECK-LABEL: @must_not_elim_aliased_reload(
; CHECK: %v2 = load i32, ptr %p
; CHECK: %c2 = icmp slt i32 %v2, 10
; CHECK: br i1 %c2, label %safe, label %trap
define i32 @must_not_elim_aliased_reload(ptr %p, ptr %q) {
entry:
  %v1 = load i32, ptr %p
  %c1 = icmp slt i32 %v1, 10
  br i1 %c1, label %after_store, label %exit

after_store:
  store i32 42, ptr %q
  %v2 = load i32, ptr %p
  %c2 = icmp slt i32 %v2, 10
  br i1 %c2, label %safe, label %trap

safe:
  ret i32 %v2

trap:
  ret i32 -1

exit:
  ret i32 0
}

; Negative test 2: Signed guard (%x <s 10) does NOT imply unsigned check
; (%x <u 10) because %x may be negative.
; CHECK-LABEL: @must_not_elim_signedness_mismatch(
; CHECK: %ucheck = icmp ult i32 %x, 10
; CHECK: br i1 %ucheck, label %safe, label %trap
define i32 @must_not_elim_signedness_mismatch(i32 %x) {
entry:
  %scheck = icmp slt i32 %x, 10
  br i1 %scheck, label %inner, label %exit

inner:
  %ucheck = icmp ult i32 %x, 10
  br i1 %ucheck, label %safe, label %trap

safe:
  ret i32 %x

trap:
  ret i32 -1

exit:
  ret i32 0
}

; Negative test 3: Non-dominating merge block reachable from both true/false
; edges of the guard MUST NOT have its check folded.
; CHECK-LABEL: @must_not_elim_non_dominating_merge(
; CHECK: %c2 = icmp slt i32 %x, 10
; CHECK: br i1 %c2, label %safe, label %trap
define i32 @must_not_elim_non_dominating_merge(i32 %x) {
entry:
  %c1 = icmp slt i32 %x, 10
  br i1 %c1, label %left, label %right

left:
  br label %merge

right:
  br label %merge

merge:
  %c2 = icmp slt i32 %x, 10
  br i1 %c2, label %safe, label %trap

safe:
  ret i32 1

trap:
  ret i32 -1
}
