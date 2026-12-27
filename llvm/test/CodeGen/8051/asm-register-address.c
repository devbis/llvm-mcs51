// RUN: clang -target mcs51 -mcpu=cc2530 -O0 -ffreestanding -S %s -o %t.s
// RUN: FileCheck %s --implicit-check-not='{{mov (r[0-7], @r1|@r1, r[0-7])}}' < %t.s
// RUN: clang -target mcs51 -mcpu=cc2530 -c %t.s -o %t.o

// A register moved to or from @r1 is encoded by its DATA address, so the
// assembly has to name that address to be assembled again.
unsigned short copy(unsigned short x) {
  volatile unsigned short local = x;
  return local;
}
// CHECK: mov @r1, {{[0-7]$}}
// CHECK: mov {{[0-7]}}, @r1
