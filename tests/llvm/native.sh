#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2027 Tunix contributors
set -eu
export HOME=$PWD PATH=/usr/bin:/bin
clang -v
test "$(clang -dumpmachine)" = x86_64-unknown-tunix
test "$(llvm-config-23 --host-target)" = x86_64-unknown-tunix
ld.lld -v
cat > target.c <<'END'
#if !defined(__tunix__) || !defined(__SHSTK__) || !defined(__ADX__) || !defined(__SHA__) || \
    !defined(__AVX2__) || !defined(__BMI2__) || !defined(__XSAVEC__) || !defined(__CLWB__) || \
    !defined(__CET__) || !(__CET__ & 2)
#error incomplete native feature baseline
#endif
#include <stdio.h>
static _Thread_local int counter;
int main(void) { puts("Clang native C and TLS"); return ++counter != 1; }
END
clang -O2 -Wall -Werror target.c -o target
llvm-readelf --notes target | grep SHSTK
./target
cat > base.h <<'END'
struct Interface { virtual int answer() = 0; };
extern Interface& object();
END
cat > provider.cc <<'END'
#include "base.h"
struct Provider final : Interface { int answer() override { throw 42; } };
Interface& object() { static Provider instance; return instance; }
END
cat > caller.cc <<'END'
#include "base.h"
#include <cstdio>
#include <thread>
thread_local int value = 3;
int main() {
    int result = 0;
    std::thread t([&] {
        try { result = object().answer(); }
        catch (int n) { result = n; ++value; }
    });
    t.join();
    std::puts("Clang native C++ threads, ThinLTO, CFI and exceptions");
    return result != 42 || value != 3;
}
END
flags="-O2 -pthread -flto=thin -fvisibility=hidden -fsanitize=cfi-vcall -fsanitize-trap=cfi-vcall"
clang++ $flags -c provider.cc
llvm-ar rcs provider.a provider.o
clang++ $flags caller.cc provider.a -o caller
llvm-readelf --notes caller | grep SHSTK
./caller
cat > consumer.c <<'END'
#include <llvm-c/Core.h>
#include <clang-c/Index.h>
#include <stdio.h>
int main(void) {
    unsigned major = 0;
    LLVMGetVersion(&major, NULL, NULL);
    CXString version = clang_getClangVersion();
    puts(clang_getCString(version));
    clang_disposeString(version);
    return major != 23;
}
END
clang consumer.c $(llvm-config-23 --cflags --ldflags --libs core) -lclang -o consumer
./consumer
echo 'Clang native qualification passed'
