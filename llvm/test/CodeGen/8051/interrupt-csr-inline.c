// RUN: clang -target mcs51 -mcpu=cc2530 -O1 -S %s -o - | FileCheck %s

// The shared save and restore routines use A and DPTR, which a handler has not
// saved yet when it would call them, so it saves callee-saved registers inline.

extern volatile unsigned a, b, c, d, e, f;
void g(void);

void isr(void) __attribute__((interrupt(1)));
void isr(void) {
  unsigned x = a, y = b, z = c, w = d, u = e, v = f;
  g();
  a = x; b = y; c = z; d = w; e = u; f = v;
}

// CHECK-LABEL: isr:
// CHECK-NOT: __mcs51_save_
// CHECK: push 224
// CHECK-NOT: __mcs51_save_
// CHECK-NOT: __mcs51_restore_
// CHECK-NOT: __mcs51_return_
// CHECK: reti
