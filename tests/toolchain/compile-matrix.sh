#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# Run in a dedicated configured Unix Makefiles tree. -B rebuilds the same
# objects each time without forcing a global cache drop or rebuilding GCC.
set -eu
cd "$1"
rules=Source/CMakeFiles/CMakeLib.dir/build.make
set --
for stem in AddCompileDefinitions AddCompileOptions AddCustomCommand AddCustomTarget \
    AddDefinitions AddDependencies AddExecutable AddLibrary AddLinkOptions AddSubDirectory \
    AddTest AuxSourceDirectory Block Break Build CMakeDiagnostic CMakeHostSystemInformation \
    CMakeLanguage CMakePath CMakePkgConfig CMakePolicy ConfigureFile Continue DefineProperty
do
    set -- "$@" "Source/CMakeFiles/CMakeLib.dir/cm${stem}Command.cxx.o"
done
stats() {
    if test -x /bin/sysctl && /bin/sysctl vm.cache_frames >/dev/null 2>&1; then
        /bin/sysctl vm.cache_frames vm.cache_dirty vm.cache_reads vm.cache_writes \
            vm.cache_refaults vm.cache_evictions vm.domain_profile vm.domain_wait_ns vm.free_pages
    fi
}
stats
for jobs in 1 4 12 24; do
    for pass in first repeat; do
        start=$(date +%s%N)
        make -B -j"$jobs" -f "$rules" "$@" >compile-matrix.log
        end=$(date +%s%N)
        echo "compile-matrix jobs=$jobs pass=$pass objects=$# elapsed_ms=$(((end-start)/1000000))"
        stats
    done
done
