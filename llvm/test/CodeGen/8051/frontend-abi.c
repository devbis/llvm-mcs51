// RUN: clang -target mcs51 -fsyntax-only %s
// RUN: clang -target mcs51 -S -emit-llvm -o - %s | FileCheck %s --check-prefix=IR
// RUN: clang -target mcs51 -### -fsyntax-only %s 2>&1 | FileCheck %s --check-prefix=DEFAULT
// RUN: clang -target mcs51 -fsigned-char -### -fsyntax-only %s 2>&1 | FileCheck %s --check-prefix=SIGNED --implicit-check-not=-fno-signed-char
// RUN: clang -target mcs51 -mcpu=cc2530 -### %s -o %t 2>&1 \
// RUN:   | FileCheck %s --check-prefix=LINK --implicit-check-not=crt1.o \
// RUN:       --implicit-check-not=crti.o --implicit-check-not=-lgcc \
// RUN:       --implicit-check-not=-lc --implicit-check-not=-dynamic-linker \
// RUN:       --implicit-check-not=eh-frame-hdr
// RUN: clang -target mcs51 -mcpu=cc2530 -mabi=iar -### %s -o %t 2>&1 \
// RUN:   | FileCheck %s --check-prefix=IARLINK
// RUN: clang -target mcs51 -mcpu=cc2530 -### %s -o %t 2>&1 \
// RUN:   | FileCheck %s --check-prefix=LINK --implicit-check-not=--icf \
// RUN:       --implicit-check-not=-iar --implicit-check-not=_iar
// RUN: clang -target mcs51 -mcpu=cc2530 -nostdlib -### %s -o %t 2>&1 \
// RUN:   | FileCheck %s --check-prefix=NOSTDLIB \
// RUN:       --implicit-check-not=cc2530.ld \
// RUN:       --implicit-check-not=cc2530_startup.o \
// RUN:       --implicit-check-not=mcs51-runtime.o
// RUN: clang -target mcs51 -mcpu=cc2530 -fno-function-sections \
// RUN:   -fno-data-sections -### -fsyntax-only %s 2>&1 \
// RUN:   | FileCheck %s --check-prefix=NOSECTIONS \
// RUN:       --implicit-check-not="-ffunction-sections" \
// RUN:       --implicit-check-not="-fdata-sections"

// DEFAULT: "-cc1" "-triple" "mcs51"
// DEFAULT-SAME: "-ffreestanding"
// DEFAULT-SAME: "-fno-signed-char"
// SIGNED: "-cc1" "-triple" "mcs51"
// LINK: {{ld.lld}}
// LINK-SAME: "-static"
// IARLINK: "-target-abi" "iar"
// IARLINK: cc2530_iar.ld
// IARLINK: "--icf=safe"
// IARLINK: cc2530_startup-iar.o
// IARLINK: cc2530_iar_xstack.o
// IARLINK: mcs51-runtime-iar.o
// NOSTDLIB: "-ffunction-sections"
// NOSTDLIB-SAME: "-fdata-sections"
// NOSTDLIB: {{ld.lld}}
// NOSECTIONS: "-cc1"

#ifndef __8051__
#error "missing MCS-51 predefined macro"
#endif
#ifndef __CHAR_UNSIGNED__
#error "plain char must be unsigned on MCS-51"
#endif
#if __STDC_HOSTED__ != 0
#error "MCS-51 is a freestanding target by default"
#endif

_Static_assert(sizeof(void *) == 2, "near pointers are 16-bit");
_Static_assert(sizeof(char) == 1, "char is 8-bit");
_Static_assert(sizeof(int) == 2, "int is 16-bit");
_Static_assert(sizeof(long) == 4, "long is 32-bit");
_Static_assert(sizeof(float) == 4, "float is 32-bit");
_Static_assert(sizeof(double) == 4, "double is 32-bit");

int entry(void) { return 0; }

// IR: target datalayout = "e-p:16:8-p1:8:8-p2:8:8-p3:8:8-p4:16:8-p5:16:8-p6:8:8-p7:8:8-p8:32:8-A2-i1:8-i8:8-i16:8-i32:8-i64:8-f32:8-f64:8-n8:16"
// IR: target triple = "mcs51"
// IR: define dso_local i16 @entry()
