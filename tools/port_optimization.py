# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Policy for target compilation. Host generators never inherit target flags."""

import json
from pathlib import Path
import re
import subprocess
import sys


def backend(recipe):
    """Identify the compiler boundary, independent of the port's name."""
    system = recipe.get('build_system', 'configure')
    if system in ('data', 'gcc-product', 'native-product', 'rust-product'):
        return system
    if system in ('cargo', 'firefox', 'llvm'):
        return system
    if system == 'meson' or recipe.get('cxx'):
        return 'gnu'
    return 'sdk'


def policy(recipe, profile):
    """Resolve a requested policy against the exported userspace profile.

    An opt-out needs a reason. A port cannot turn LTO back on in a debugging
    SDK, change the ISA contract or pass arbitrary flags through this field.
    """
    engine = backend(recipe)
    settings = recipe.get('optimization', {})
    if not isinstance(settings, dict) or settings.keys() - {'lto', 'reason', 'level', 'pgo'}:
        raise ValueError('invalid optimization policy for ' + recipe['name'])
    if engine not in ('sdk', 'gnu', 'cargo', 'firefox', 'llvm'):
        if settings:
            raise ValueError('no target compilation for ' + recipe['name'])
        return dict(backend=engine)
    mode = settings.get('lto', 'full')
    if mode not in ('full', 'off'):
        raise ValueError('expected lto full or off for ' + recipe['name'])
    reason = settings.get('reason', '')
    if not isinstance(reason, str) or (mode == 'off') != bool(reason.strip()):
        raise ValueError('only an LTO exception requires a reason: ' + recipe['name'])
    level = settings.get('level', 2)
    if type(level) is not int or level not in (2, 3):
        raise ValueError('expected optimization level 2 or 3 for ' + recipe['name'])
    enabled = '-flto' in profile['flags']
    result = dict(backend=engine, level=level, lto=mode if enabled else 'off')
    if reason:
        result['reason'] = reason.strip()
    if 'pgo' in settings:
        workload = settings['pgo']
        if (engine == 'cargo' or not isinstance(workload, dict) or
                workload.keys() != {'training', 'revision'} or
                not isinstance(workload['training'], str) or
                not re.fullmatch(r'[a-z0-9][a-z0-9_-]*', workload['training']) or
                type(workload['revision']) is not int or workload['revision'] < 1):
            raise ValueError('invalid GCC training workload for ' + recipe['name'])
    return result


def selection(recipe, profile):
    """Keep compatible requests stable when the effective compiler was unchanged.

    C ports using the SDK already key on its complete flags. Prebuilt products
    have their own producer. Neither needs a mass rebuild for a wrapper change.
    """
    options = policy(recipe, profile)
    if (recipe.get('optimization', {}).keys() - {'pgo'} or
            (options.get('lto') == 'full' and options['backend'] != 'sdk')):
        return options
    return None


def cross_tools(compiler, target):
    """Use the plugin matching the compiler that emitted the GCC IR."""
    root = Path(compiler).parent
    return {name.upper(): str(root / (target + '-gcc-' + name))
            for name in ('ar', 'ranlib', 'nm')}


def configure(view, recipe, options, inputs, environment, feedback):
    """Set up a private target toolchain, shared by configure, build and install."""
    metadata = view / 'sdk.json'
    sdk = json.loads(metadata.read_bytes())
    flags = sdk.get('flags', [])
    if 'lto' not in options:
        return
    if options['lto'] == 'off' and '-flto' in flags:
        flags[:] = [arg for arg in flags if arg not in ('-flto', '-fno-fat-lto-objects')]
        flags.append('-fno-lto')
    if 'level' in recipe.get('optimization', {}):
        flags[:] = [arg for arg in flags if not re.fullmatch('-O.', arg)]
        flags.append('-O' + str(options['level']))
    if feedback:
        sdk['feedback'] = feedback
    sdk['optimization'] = options
    metadata.write_text(json.dumps(sdk, indent=2) + '\n')
    if options['lto'] == 'full' and options['backend'] in ('gnu', 'firefox', 'cargo'):
        for key in ('AR', 'RANLIB', 'NM'):
            path = inputs['CROSS_' + key]['path']
            if not path:
                raise ValueError('missing GCC LTO tool: ' + inputs['CROSS_' + key]['command'])
            environment[key] = path


def compiler(output, role, inputs, target, flags, options, feedback):
    """The same target driver is used for probes, compilation and final links."""
    binary = inputs[role]['path']
    if not binary or subprocess.check_output([binary, '-dumpmachine'], text=True).strip() != target:
        raise ValueError('a Tunix-targeting compiler is required; set TUNIX_' + role)
    frontend = output / ('cc-' + ('cpp' if role == 'CROSS_CXX' else 'c'))
    # The real driver owns target defaults, including CET. Keep LTO local to
    # C/C++ translation units. Hand-written assembly remains machine code.
    args = []
    if options['lto'] == 'full':
        worker = 'jobserver' if '--jobserver-auth=' in flags else '1'
        args.extend(['-flto=' + worker, '-fno-fat-lto-objects'])
    else:
        # Some upstream release makefiles enable LTO themselves. Keep the
        # non-LTO SDK and a documented package opt-out authoritative.
        args.append('-fno-lto')
    if options['lto'] == 'full' or options['level'] != 2:
        args.append('-O' + str(options['level']))
    frontend.write_text(f'#!{sys.executable}\n' +
                        f'compiler = {binary!r}\n' +
                        f'options = {args!r}\n' + f'feedback = {feedback!r}\n' + FRONTEND)
    frontend.chmod(0o755)
    return str(frontend)


# Several build systems put the entire linker command in a response file.
# Keep the original file immutable and preserve Make's jobserver descriptors.
FRONTEND = '''import os
from pathlib import Path
import shlex
import subprocess
import sys
from contextlib import ExitStack
from tempfile import NamedTemporaryFile

link = True
previous = None

def translate(arg):
    global link, previous
    if feedback:
        if arg in ('-E', '-c', '-S', '-M', '-MM', '-r', '-Wl,-r', '-fsyntax-only'):
            link = False
        # Absolute -o paths bypass GCC's profile prefix remapping.
        if previous == '-o' and os.path.isabs(arg):
            arg = os.path.relpath(arg)
        previous = arg
    if arg == "-pthread":
        return "-D_REENTRANT"
    if arg in ("-lpthread", "-ldl"):
        return "-lc"
    return arg

args = []
rewrote = False
with ExitStack() as files:
    for arg in sys.argv[1:]:
        if arg.startswith("@") and Path(arg[1:]).is_file():
            original = shlex.split(Path(arg[1:]).read_text())
            translated = list(map(translate, original))
            if translated != original:
                response = files.enter_context(
                    NamedTemporaryFile(mode="w", dir=Path(__file__).parent))
                response.write(shlex.join(translated))
                response.flush()
                arg = "@" + response.name
                rewrote = True
        else:
            arg = translate(arg)
        args.append(arg)
    # GCC's last -O switch wins. Apply one policy to CMake release flags,
    # Meson defaults and Make projects. Probes must see the same flags.
    if feedback:
        options.extend(feedback['flags'])
        if link:
            options.extend(feedback['link'])
    command = [compiler, *args, *options]
    if not rewrote:
        os.execv(compiler, command)
    sys.exit(subprocess.call(command, close_fds=False))
'''
