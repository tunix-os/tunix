#!/usr/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# Run from an ordinary user's writable directory on the persistent build disk.
set -eu
export HOME="$PWD" TMPDIR="$PWD/tmp" CONFIG_SHELL=/usr/bin/bash LC_ALL=C
export PATH="$HOME/toolchain/bin:/usr/bin:/bin"
jobs=${TUNIX_BUILD_JOBS:-4}
triple=x86_64-unknown-tunix
prefix="$HOME/toolchain"
mkdir -p sources tmp obj "$prefix"
cd sources
tar -xf /usr/share/toolchain-sources.tar
sha256sum -c SHA256SUMS
for archive in *.archive; do
    name=${archive%.archive}
    printf '\nExtracting and patching %s\n' "$name"
    mkdir "$name"
    tar --checkpoint=8192 --checkpoint-action=echo -xf "$archive" --strip-components=1 -C "$name"
    for delta in "$name"-*.patch; do
        test -f "$delta" || continue
        patch -d "$name" -p1 --batch --fuzz=0 <"$delta"
    done
done

configure() {
    mkdir "$HOME/obj/$1"
    cd "$HOME/obj/$1"
    local src="$HOME/sources/$1/configure"
    shift
    "$CONFIG_SHELL" "$src" --build="$triple" --host="$triple" --prefix="$prefix" "$@"
}

# Keep release-specific generators in a private prefix. GCC's top-level
# Makefile.in is distributed already generated and uses AutoGen separately.
(
    regen="$HOME/regen"
    export PATH="$regen/bin:$PATH"
    for tool in autoconf-regen automake-regen; do
        mkdir "$HOME/obj/$tool"
        cd "$HOME/obj/$tool"
        # These old build-aux scripts predate Tunix. Use the same pinned
        # config.guess/config.sub as the toolchain they regenerate.
        for file in $(find "$HOME/sources/$tool" -name config.guess -o -name config.sub); do
            cp "$HOME/sources/gcc/${file##*/}" "$file"
        done
        "$CONFIG_SHELL" "$HOME/sources/$tool/configure" --prefix="$regen"
        make -j"$jobs"
        make install
    done
    autoconf --version | grep '2.69'
    automake --version | grep '1.15.1'
)

for library in gmp mpfr mpc; do
    args=(--disable-shared --enable-static --with-pic)
    # GMP 6.2's compiler probes pass arguments to functions declared f().
    # C23 makes that a prototype with zero arguments. Keep this dialect local
    # to GCC's pinned prerequisites, including their configure probes.
    args+=(CFLAGS="-O2 -std=gnu17")
    case $library in
        mpfr) args+=(--with-gmp="$prefix");;
        mpc) args+=(--with-gmp="$prefix" --with-mpfr="$prefix");;
    esac
    configure "$library" "${args[@]}"
    make -j"$jobs"
    make install
done
configure binutils --target="$triple" --disable-nls --disable-gdb --disable-gprof --disable-gprofng \
    --disable-sim --disable-werror --enable-plugins --with-system-zlib
make -j"$jobs"
make install
configure gcc --target="$triple" --enable-bootstrap --enable-languages=c,c++ --enable-threads=posix \
    --enable-shared --disable-multilib --disable-nls --disable-libsanitizer --disable-libquadmath \
    --disable-libgomp --disable-libssp --disable-libvtv --disable-libstdcxx-pch --disable-symvers \
    --disable-gnu-unique-object --enable-initfini-array --enable-cet --with-arch=x86-64-v3 \
    --with-gmp="$prefix" --with-mpfr="$prefix" --with-mpc="$prefix" --with-system-zlib
# GCC's native target includes the stage2/stage3 comparison in bootstrap-lean.
make -j"$jobs" bootstrap-lean
make install
export CC="$prefix/bin/gcc" CXX="$prefix/bin/g++"
test "$("$CC" -dumpmachine)" = "$triple"
# Tunix loads shared runtimes from its installed library directories. Link
# these archives explicitly to exercise the freshly rebuilt runtime in the
# private prefix while the system's installed seed remains available.
for library in libgcc.a libstdc++.a; do
    case $("$CXX" -print-file-name="$library") in
        "$prefix"/*) ;;
        *) echo "bootstrap selected a foreign $library" >&2; exit 1 ;;
    esac
done
cat >"$HOME/verify-runtime.cc" <<'EOF'
#include <stdexcept>
#include <vector>
int main() {
    try { std::vector<int>{42}.at(1); }
    catch (const std::out_of_range&) { return 0; }
    return 1;
}
EOF
"$CXX" -std=c++20 -static-libstdc++ -static-libgcc "$HOME/verify-runtime.cc" -o "$HOME/verify-runtime"
"$HOME/verify-runtime"
for project in make autoconf automake libtool; do
    args=()
    # Make 4.4.1's bundled fnmatch uses a pre-C23 unprototyped declaration.
    if test "$project" = make; then
        args+=(--without-guile --disable-nls CFLAGS="-g -O2 -std=gnu17")
    fi
    configure "$project" "${args[@]}"
    make_args=()
    if test "$project" = libtool; then
        # The port patches both released macros and their generated configure.
        make_args+=(am__aclocal_m4_deps= am__configure_deps= lt_aclocal_m4_deps=)
    fi
    make -j"$jobs" "${make_args[@]}"
    make "${make_args[@]}" install
done
mkdir "$HOME/obj/ed"
cd "$HOME/obj/ed"
"$HOME/sources/ed/configure" --prefix=/usr CC="$CC"
make -j"$jobs"
make check
make DESTDIR="$HOME/ed-package" install
mkdir -p "$HOME/ed-package/usr/share/licenses/ed"
cp "$HOME/sources/ed/COPYING" "$HOME/ed-package/usr/share/licenses/ed/"
rm -f "$HOME/ed-package/usr/share/info/dir"
tar -C "$HOME/ed-package" -cf /tmp/native-ed-package.tar usr
sync /tmp/native-ed-package.tar
echo 'GNU native three-stage bootstrap and rebuilt ed passed'
