#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Stage a focused slice of Mozilla's jit-tests for the installed Tunix shell."""

from pathlib import Path
import shlex
import shutil
import sys
from types import SimpleNamespace

# Exercise the seams in the port. Missing test families and changes to
# expected outcomes require review when rebasing. Leave negative tests,
# slow tests and the combinatorial flag matrix to the full Mozilla runner.
CASES = (
    'baseline/blinterp-trial-inlining.js', 'baseline/getter_setter.js',
    'cacheir/inlinable-native-accessor-*.js', 'cacheir/getter-setter-guards*.js',
    'warp/bailout-inline-*.js', 'warp/trial-inline-gc-*.js',
    'ion/bailout-*.js', 'ion/exc-bailout-*.js', 'ion/inlining/getelem-getter-*.js',
    'ion/nursery-getter-setter*.js', 'ion/unboxed-objects-invalidate.js',
    'gc/incremental-compacting.js', 'gc/jsscript-mark-children.js',
    'profiler/debugmode-osr-resume-addr.js', 'profiler/enterjit-osr*.js',
    'profiler/exception-unwind-hook.js', 'profiler/native-trampoline.js',
    'debug/Debugger-onEnterFrame-resumption-0[1-5].js', 'debug/Frame-onStep-resumption-0[1-5].js',
    'debug/Frame-onPop-async-01.js', 'debug/Frame-onStep-generator-resumption-*.js',
    'wasm/js-direct-call-wasm.js', 'wasm/lazy-stubs-jitentry.js',
    'wasm/trap-exit-stack-alignment.js', 'wasm/tail-calls/return_call*.js',
    'wasm/tail-calls/exceptions.js', 'wasm/exceptions/calls.js', 'wasm/exceptions/stack.js',
    'wasm/exceptions/throw-to-js.js', 'wasm/exceptions/side-effects-in-try.js',
)


def prepare(source, overlay):
    js = source / 'js/src'
    sys.path.insert(0, str(js / 'tests'))
    from lib.jittests import JitTest

    options = SimpleNamespace(valgrind=False, valgrind_all=False, test_reflect_stringify=None)
    root = js / 'jit-test'
    guest = '/usr/share/firefox-test/jit-test'
    out = overlay / guest[1:]
    for name in ('lib', 'modules'):
        shutil.copytree(root / name, out / name)
    # lib/non262.js loads a helper from outside the jit-test directory.
    helper = Path('tests/non262/shell.js')
    (out.parent / helper.parent).mkdir(parents=True)
    shutil.copyfile(js / helper, out.parent / helper)
    with (out / 'cases.sh').open('x') as script:
        for pattern in CASES:
            paths = sorted((root / 'tests').glob(pattern))
            if not paths:
                sys.exit(f'Missing upstream JIT tests: {pattern}')
            for path in paths:
                case = JitTest.from_file(str(path), options)
                if (case.expect_status or case.expect_error or case.expect_crash or
                        case.skip_if_cond or case.other_script_includes or case.tz_pacific):
                    sys.exit(f'Review upstream JIT directives: {path}')
                dest = out / path.relative_to(root)
                dest.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(path, dest)
                case.jitflags.insert(0, '--fast-warmup')
                args = case.command([], guest + '/lib/', guest + '/modules/', '.',
                                    remote_prefix=guest + '/tests')
                # The runner takes the platform from the build host.
                platform = args.index('-e') + 1
                assert args[platform].startswith('const platform=')
                args[platform] = 'const platform="tunix"'
                print(shlex.join(['check', case.relpath_tests, *args]), file=script)


if __name__ == '__main__':
    prepare(Path(sys.argv[1]).resolve(), Path(sys.argv[2]))
