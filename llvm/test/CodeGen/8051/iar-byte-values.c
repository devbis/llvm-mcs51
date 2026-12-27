// RUN: clang -target mcs51 -mcpu=cc2530 -Oz -mabi=iar -S %s -o - | FileCheck %s

typedef unsigned char u8;

// A byte result goes to R1 although the front end widens it.
u8 increment(u8 x) { return x + 1; }
// CHECK-LABEL: increment:
// CHECK: inc r1
// CHECK-NEXT: ret

void six(u8, u8, u8, u8, u8, u8);

// R1 also addresses the stack frame. Reloading the other arguments must keep
// the first one, and releasing the XSTACK byte must go through ?XSP, whose
// address the linker chooses. A local function calls with the same rules.
static __attribute__((noinline)) void from_local(void) {
  for (u8 i = 0; i != 40; ++i)
    six(1, 2, 3, 4, 5, 0x5a);
}
void caller(void) { from_local(); }
// CHECK-LABEL: from_local:
// CHECK: push 1
// CHECK: pop 1
// CHECK: lcall six
// CHECK-NEXT: mov a, "?XSP"
// CHECK-NEXT: add a, #1
// CHECK-NEXT: mov "?XSP", a
