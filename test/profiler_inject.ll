; RUN: %opt -load-pass-plugin=%plugin -passes="optiguard-prof,verify" -S < %s | %FileCheck %s

; CHECK: @__optiguard_cnt_foo = private global [3 x i64] zeroinitializer
; CHECK: @__optiguard_names_foo = private constant [3 x ptr]
; CHECK: @llvm.global_ctors = appending global

; CHECK-LABEL: define i32 @foo(
; CHECK-LABEL: entry:
; CHECK: %og.cnt{{.*}} = load i64, ptr {{.*}}__optiguard_cnt_foo
; CHECK: %og.cnt.next{{.*}} = add i64 %og.cnt{{.*}}, 1
; CHECK: store i64 %og.cnt.next{{.*}}, ptr {{.*}}__optiguard_cnt_foo
; CHECK-LABEL: pos:
; CHECK: %og.cnt{{.*}} = load i64, ptr {{.*}}__optiguard_cnt_foo
; CHECK: %og.cnt.next{{.*}} = add i64 %og.cnt{{.*}}, 1
; CHECK: store i64 %og.cnt.next{{.*}}, ptr {{.*}}__optiguard_cnt_foo
; CHECK-LABEL: neg:
; CHECK: %og.cnt{{.*}} = load i64, ptr {{.*}}__optiguard_cnt_foo
; CHECK: %og.cnt.next{{.*}} = add i64 %og.cnt{{.*}}, 1
; CHECK: store i64 %og.cnt.next{{.*}}, ptr {{.*}}__optiguard_cnt_foo

; Verify PHI nodes stay strictly before inserted counter instrumentation
; CHECK-LABEL: define i32 @with_phi(
; CHECK-LABEL: done:
; CHECK-NEXT: %res = phi i32
; CHECK-NEXT: %og.cnt{{.*}} = load i64, ptr {{.*}}__optiguard_cnt_with_phi

; CHECK-DAG: declare void @__optiguard_register(ptr, ptr, ptr, i64)
; CHECK-DAG: declare void @__optiguard_report()
; CHECK-DAG: declare i32 @atexit(ptr)

; Verify module init constructor registers function counters and atexit hook
; CHECK-LABEL: define internal void @__optiguard_init()
; CHECK: call void @__optiguard_register(
; CHECK: call i32 @atexit(ptr @__optiguard_report)

define i32 @foo(i32 %x) {
entry:
  %c = icmp sgt i32 %x, 0
  br i1 %c, label %pos, label %neg

pos:
  ret i32 %x

neg:
  %sub = sub i32 0, %x
  ret i32 %sub
}

define i32 @with_phi(i1 %cond) {
entry:
  br i1 %cond, label %t, label %f

t:
  br label %done

f:
  br label %done

done:
  %res = phi i32 [ 1, %t ], [ 2, %f ]
  ret i32 %res
}
