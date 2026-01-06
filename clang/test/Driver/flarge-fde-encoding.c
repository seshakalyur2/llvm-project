// REQUIRES: x86-registered-target
// RUN: %clang -### -c --target=x86_64-linux-gnu -flarge-fde-encoding %s 2>&1 | FileCheck %s --check-prefix=POS
// RUN: %clang -### -c --target=x86_64-linux-gnu -fno-large-fde-encoding %s 2>&1 | FileCheck %s --check-prefix=NEG
// RUN: %clang -### -c --target=x86_64-linux-gnu %s 2>&1 | FileCheck %s --check-prefix=DEFAULT

// POS: "-flarge-fde-encoding"
// NEG-NOT: "-flarge-fde-encoding"
// DEFAULT-NOT: "-flarge-fde-encoding"

int dummy;
