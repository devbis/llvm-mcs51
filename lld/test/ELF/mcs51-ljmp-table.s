# Entries of an ljmp table are indexed with a 3-byte stride by "jmp @a+dptr",
# so linker relaxation must not shorten them. A lone ljmp is still relaxed.
# RUN: llvm-mc -triple=mcs51 -filetype=obj %s -o %t.o
# RUN: ld.lld -m elf32-mcs51 -Ttext=0x100 -e entry --defsym='"?XSP"=0x30' %t.o -o %t
# RUN: llvm-objdump -d %t | FileCheck %s

        .text
        .globl entry
        .type entry,@function
entry:
        ljmp first
        ret
table:
        ljmp first
        ljmp second
        ljmp first
first:
        ret
second:
        ret
        .size entry, .-entry

# CHECK: 100: {{.*}} ajmp
# CHECK: 103: {{.*}} ljmp
# CHECK: 106: {{.*}} ljmp
# CHECK: 109: {{.*}} ljmp
