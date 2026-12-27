// A banked function with stack arguments reads them below the trampoline frame,
// so every call has to use the trampoline, whether the callee lands in common
// flash or in the caller's own bank. A static function that lands in another
// bank has to be reached through its trampoline as well.
// RUN: clang -target mcs51 -mcpu=cc2530 -O1 -nostdlib -Wl,--gc-sections \
// RUN:   -Wl,-T,%S/../../../lib/Target/MCS51/cc2530.ld -Wl,--no-check-sections \
// RUN:   %S/../../../lib/Target/MCS51/cc2530_startup.s %s -o %t.elf
// RUN: llvm-nm %t.elf > %t.txt
// RUN: llvm-objdump -d %t.elf >> %t.txt
// RUN: FileCheck %s --input-file=%t.txt

// Leave no room for "leaf" in the first bank.
__asm__(".section .bank1.fill,\"axR\"\n.space 0x7ff8\n");

__xdata volatile unsigned char value;

__attribute__((noinline)) unsigned char wide(unsigned long long v) {
  return (unsigned char)v;
}

__attribute__((noinline, section(".mcs51.autobank.leaf")))
static unsigned char leaf(unsigned char v) { return v + 1; }

__attribute__((noinline)) unsigned char forward(void) { return wide(value); }

int main(void) { return wide(1) + forward() + leaf(value); }

// CHECK-DAG: [[#%x,WIDE:]] T __mcs51_bankcall_wide
// CHECK-DAG: [[#%x,LEAF:]] t __mcs51_bankcall_leaf
// CHECK-LABEL: <main>:
// CHECK: lcall [[#%u,WIDE]]
// CHECK: lcall [[#%u,LEAF]]
