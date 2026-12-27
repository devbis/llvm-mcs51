// RUN: clang -target mcs51 -mcpu=cc2530 -O1 -S %s -o - | FileCheck %s

// cc2530.ld places .bank1 in bank 1 just like .bank1.*, so such a function is
// banked: it has a trampoline and reads stack arguments below its frame.

__attribute__((section(".bank1")))
unsigned char wide(unsigned long long v) { return (unsigned char)v; }

// CHECK-LABEL: wide:
// CHECK: mov a, 129
// CHECK: add a, #251
// CHECK: .section .text.bankthunks.
// CHECK: __mcs51_bankcall_wide:
// CHECK: mov 159, #1
