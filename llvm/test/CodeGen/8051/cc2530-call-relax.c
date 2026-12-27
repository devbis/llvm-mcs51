// RUN: clang -target mcs51 -mcpu=cc2530 -mabi=iar -O0 -ffunction-sections \
// RUN:   -Wl,--gc-sections -Wl,--no-check-sections %s -o %t.elf
// RUN: llvm-objdump -d %t.elf | FileCheck %s

__attribute__((noinline, section(".mcs51.autobank.relax_target")))
unsigned char relax_target(unsigned char value) {
  return value + 1;
}

__attribute__((noinline, section(".mcs51.autobank.relax_caller")))
unsigned char relax_caller(unsigned char value) {
  return relax_target(value) + 1;
}

int main(void) { return relax_caller(0); }

// The linker assigns both functions to bank 1 and shortens their same-page
// direct call from LCALL to ACALL.
// CHECK-LABEL: <relax_caller>:
// CHECK: acall {{[0-9]+}}
