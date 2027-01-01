#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Exercise isolated AHCI disks; never opens a host block device."""
from qemu_platform import (GUEST_MEMORY_MIB, gpu_aperture, gpu_device_options, gpu_device_suffix, native_wait_args,
                           native_wait_profile)
import argparse
import contextlib
import errno
import json
import os
import shutil
from pathlib import Path
import subprocess
import socket
import hashlib
import re
import tempfile
import time

from smoke import LOCAL_QEMU, SGR
from terminal_fixture import Keyboard, has_shell_prompt, shell_prompt_count
from qemu_affinity import Qmp
from iommu_test import qmp_commands
import pci_group_fixture
import partition_fixture
import fat32_fixture
import ext2_fixture
import root_image
import uefi


# These runners parse the complete serial transcript in their own harness.
EXTERNAL_TIMINGS = ('firefox', 'pgo')
SDK_TOPOLOGY = ('userfs', 'platform', 'rust', *EXTERNAL_TIMINGS)
QT_PRODUCTS = ('qt6', 'qt6-egl', 'quickshell', 'quickshell-egl', 'pgo-egl')

FAILURE_MODES = {'io-error': 1, 'timeout': 2, 'iommu-fault': 3,
                 'requester-fault': 4, 'flush-error': 5}
SLOW_IO_NS = 3_000_000_000  # Beyond the data deadline, within the flush deadline.


def disk_digest(path):
    """Large development disks must not be buffered in host RAM."""
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def replay_copy(raw, report):
    """Require journal replay alone to restore a private ext4 snapshot."""
    result = subprocess.run(['e2fsck', '-p', '-E', 'journal_only', str(raw)],
                            capture_output=True, env=dict(os.environ, LC_ALL='C'))
    report.write_bytes(result.stdout + result.stderr)
    assert result.returncode in (0, 1) and b'while recovering journal' not in result.stderr


def exercise_busybox(qmp, serial):
    """Real PS/2 job control, with a separate observation boundary per command."""
    def text():
        return SGR.sub(b'', serial.read_bytes()).decode(errors='replace')

    def keys(values):
        for key in values:
            qmp_commands(qmp, [('human-monitor-command', {'command-line': 'sendkey ' + key + ' 10'})])
            time.sleep(.025)

    keyboard = Keyboard(qmp)

    def line(value):
        keyboard.type_text(value + '\n')

    def wait(fragment, start, count=1):
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            observed = text()[start:]
            if '[panic]' in observed or 'FAILED' in observed:
                raise RuntimeError('BusyBox job-control guest failed')
            if observed.count(fragment) >= count:
                return observed
            time.sleep(.025)
        raise RuntimeError('BusyBox job-control timeout waiting for ' + fragment)

    def command(value):
        start = len(text())
        line(value)
        return wait('busybox-test$ ', start)

    line('cat')
    start = len(text())
    line('before-stop')
    wait('before-stop', start, 2)
    start = len(text())
    keys(['ctrl-z'])
    wait('busybox-test$ ', start)
    observed = command('jobs')
    assert 'Stopped' in observed or 'TSTP' in observed
    command('bg')
    time.sleep(.1)
    observed = command('jobs')
    assert 'Stopped' in observed or 'TTIN' in observed
    line('fg')
    time.sleep(.1)
    start = len(text())
    line('job-input')
    wait('job-input', start, 2)
    start = len(text())
    keys(['ctrl-c'])
    wait('busybox-test$ ', start)

    line('cat | cat')
    start = len(text())
    line('pipeline-data')
    wait('pipeline-data', start, 2)
    start = len(text())
    keys(['ctrl-z'])
    wait('busybox-test$ ', start)
    observed = command('jobs')
    assert 'Stopped' in observed or 'TSTP' in observed
    line('fg')
    time.sleep(.1)
    start = len(text())
    keys(['ctrl-c'])
    wait('busybox-test$ ', start)

    command('mode-job')
    # The stopped job disabled ICANON/ECHO. A usable, echoed shell command
    # followed by the job's own mode check exercises both restoration directions.
    start = len(text())
    keys(list('jobx') + ['backspace', 's', 'ret'])
    observed = wait('busybox-test$ ', start)
    assert 'mode-job' in observed and '\b \b' in observed and 'not found' not in observed
    assert 'mode-job: foreground modes restored' in command('fg')
    start = len(text())
    keys(list('echo') + ['spc'] + list('shell') + ['minus'] + list('inpux') +
         ['backspace', 't', 'ret'])
    wait('busybox-test$ ', start)
    # A real nested ash consumes PS/2 bytes through the PTY master bridge;
    # line discipline, job signals and mode restoration remain in terminal-srv.
    start = len(text())
    line('PS1=pty-inner ptyrun sh -i')
    wait('\npty-inner', start)

    def nested_command(value):
        start = len(text())
        line(value)
        return wait('\npty-inner', start)

    nested = nested_command('echo pty-shell-ready')
    assert '\npty-shell-ready\n' in nested.replace('\r', '')
    start = len(text())
    line('cat')
    line('pty-input')
    wait('pty-input', start, 2)
    start = len(text())
    keys(['ctrl-z'])
    wait('\npty-inner', start)
    nested_jobs = nested_command('jobs')
    assert 'Stopped' in nested_jobs or 'TSTP' in nested_jobs
    line('fg')
    time.sleep(.1)
    start = len(text())
    keys(['ctrl-c'])
    wait('\npty-inner', start)
    start = len(text())
    line('exit 0')
    wait('busybox-test$ ', start)
    restored = command('echo pty-console-restored')
    assert '\npty-console-restored\n' in restored.replace('\r', '')
    assert 'job control turned off' not in text()
    line('exit')


def exercise_virgl_staging(qmp, serial):
    """Limit new mappings only in the disposable guest. Existing leases stay live."""
    from httpget_fixture import guest_command
    key = 'vm.service_mapping_space_limit'
    original = guest_command(qmp, serial, 'sysctl ' + key, key + ' = ')
    previous = re.search(re.escape(key) + r' = (\d+)', original)
    if not previous:
        raise RuntimeError('Missing service mapping budget')
    try:
        guest_command(qmp, serial, 'sysctl ' + key + '=1', key + ' = 1')
        report = guest_command(qmp, serial, '/usr/bin/mesa-smoke --staging',
                               'VA staging under mapping pressure passed')
        if ('VA GLES version=' not in report or 'renderer=virgl' not in report or
                'VA wide texture rows passed' not in report or 'tunix virgl:' in report):
            raise RuntimeError('VirGL staging failed: ' + report)
    finally:
        guest_command(qmp, serial, 'sysctl ' + key + '=' + previous[1], key + ' = ' + previous[1])


def exercise_sdk_shell(qmp, serial, *, benchmark=False, pressure=False, mesa_backend=None, coreutils_fs=None,
                       utilities=False, utilities_benchmark=False, bash=False, pipe_benchmark=False, toolchain=False, native_build=False, native_product=None, htop=False, dg_run=False, maintainer=False, compiler_install=False, rebuilt_ed=False):
    """Execute installed SDK programs through real shell input; never on Linux."""
    commands = [('sdk-launch', 'SDK image startup:')] if benchmark else [
        ('sdk-smoke', 'SDK shared libc TLS fork IFUNC module passed'),
        ('sdk-relocations', 'SDK large static relocation table and IFUNC passed'),
        ('sdk-exec', 'SDK compiler-sized images, large exec vectors and interpreter chains passed'),
        ('sdk-reclaim', 'SDK image reclaim execution fork pins reload passed'),
        ('sdk-compression', 'SDK compressed paging execution fork roundtrip passed'),
    ]
    if htop:
        commands = [('htop-test', 'htop native PTY qualification passed')]
    if native_build:
        commands = [('native-build', 'GNU native compiler and LTO archive passed')]
    if rebuilt_ed:
        commands = [('rebuilt-ed', 'GNU bootstrap package installed and executed')]
    if compiler_install:
        commands = [('install-compiler', 'GNU native compiler and LTO archive passed')]
    if dg_run:
        commands = [('native-build', 'TUNIX-DG-END ')]
    if maintainer:
        commands = [('native-build', 'GNU native Autotools suite passed')]
    if native_product == 'userfs':
        profile = ' bench' if benchmark else ' pressure' if pressure else ''
        commands = [('userfs-tests' + profile, 'Userfs integration passed')]
    elif native_product == 'gvfs':
        commands = [('gvfs-tests bench', 'GVfs benchmark passed')] if benchmark else [
            ('gvfs-tests', 'GVfs desktop integration passed')]
    elif native_product == 'inotify' and benchmark:
        commands = [('inotify-bench', 'inotify benchmark passed')]
    elif native_product == 'inotify':
        commands = [('inotify-probe', 'inotify VFS qualification passed'),
                    ('inotify-toolkit', 'GIO and Qt native file monitors passed'),
                    ('inotify-toolkit overflow', 'GIO and Qt overflow recovery passed')]
    elif native_product == 'platform':
        commands = [('platform-bench', 'platform benchmark passed')]
    elif native_product in ('vm', 'vm-fragment'):
        commands = [('vm-bench', 'VM benchmark passed')]
    elif native_product == 'lx-packages':
        commands = [('lx-packages', 'Linux runtime package integration passed')]
    elif native_product == 'cache-scale':
        commands = [('cache-pressure', 'VM cache growth, pressure reclaim and regrowth passed')]
    elif native_product == 'mesa':
        options = ' --benchmark' if benchmark else ''
        if pressure:
            options = ' --pressure ' + str(gpu_aperture('virtio-vga-gl')['hostmem'])
        commands = [] if mesa_backend == 'linear' else [
            ('mesa-smoke' + options, 'Mesa EGL qualification passed')]
        if mesa_backend and not benchmark and not pressure:
            commands.append(('mesa-exchange ' + mesa_backend, 'Mesa provider exchange passed'))
    elif native_product == 'virgl-cts':
        commands = [('virgl-cts', 'VirGL CTS groups passed')]
    elif native_product == 'wayland-wire':
        commands = [('wayland-smoke', 'Wayland wire and event-loop qualification passed')]
    elif native_product == 'wayland-scene':
        commands = [('wayland-scene-test', 'Wayland scene qualification passed')]
    elif native_product == 'xwayland':
        commands = [('test-xwayland', 'Xwayland native qualification passed')]
    elif native_product == 'wlroots':
        commands = [('wlroots-smoke', 'wlroots nested outputs and independent resize passed')]
    elif native_product in ('tvvt-desktop', 'tvvt-upgrade'):
        commands = [('test-tvvt-desktop', 'TVVT nested terminal, decorations, panel taskbar and fullscreen passed')]
        if native_product == 'tvvt-upgrade':
            commands.insert(0, ('test-tvvt-upgrade', 'TVVT native package upgrade passed'))
    elif native_product in QT_PRODUCTS:
        product = native_product.removesuffix('-egl')
        option = ' egl' if native_product.endswith('-egl') else ''
        commands = [(f'test-{product}{option}', f'{product} Tunix qualification passed')]
    elif native_product == 'pgo':
        commands = [('native-build', 'Tunix optimization workload passed')]
    elif native_product == 'fonts':
        # Ask the guest to find installed TTF, OTF and collection faces by
        # family, both on the initial scan and when reusing its cache.
        commands = [('fc-match hack', 'Hack-Regular.ttf'),
                    ('fc-match carlito', 'Carlito-Regular.ttf'),
                    ('fc-match inconsolata', 'Inconsolata.otf'),
                    ('fc-match jetbrainsmono', 'JetBrainsMono-Regular.ttf'),
                    ('fc-match notosanscjkjp', 'NotoSansCJK-Regular.ttc'),
                    ('fc-match notosanskannada', 'NotoSansKannada-Regular.ttf'),
                    ('fc-match hack', 'Hack-Regular.ttf')]
    elif native_product == 'firefox':
        commands = [('native-build', 'Firefox native qualification passed')]
    elif native_product in ('secure-dns', 'cargo-http2'):
        commands = [('native-build', f'{native_product} qualification passed')]
    elif native_product == 'llvm':
        commands = [('native-build', 'Clang native qualification passed')]
    elif native_product == 'rust':
        commands = [('native-build', 'Rust native qualification passed')]
    elif native_product == 'driver-sdk':
        commands = [('native-build', 'Native driver SDK qualification passed')]
    elif native_product:
        product = {'cmake-matrix': 'CMake matrix', 'perl': 'Perl', 'libtool': 'Libtool', 'cmake': 'CMake'}[native_product]
        commands = [('native-build', f'GNU native {product} build passed')]
    if toolchain:
        commands = [('gnu-dynamic', 'GNU cross target passed'), ('gnu-static', 'GNU cross target passed'),
                    ('gnu-hosted', 'GNU hosted C++ passed'), ('gnu-protector', 'GNU stack protector passed'),
                    ('compare-ed', 'GNU and SDK ed passed')]
    if bash:
        commands = [('sdk-smoke', 'SDK packaged Bash passed')]
    if pipe_benchmark:
        commands.append(('sdk-smoke --pipe-benchmark', 'SDK pipe benchmark passed'))
    if pressure and not native_product:
        commands = [("sdk-pressure", "SDK pressure roundtrip passed:")]
    if coreutils_fs:
        commands = [(f"coreutils-smoke {coreutils_fs}", "Coreutils native command suite passed:")]
    if utilities:
        commands = [("wave3-smoke", "Wave3 native utility suite passed:"),
                    ("wave3-static", "Wave3 static codec archives passed")]
    if utilities_benchmark:
        commands = [("wave3-bench", "Wave3 benchmark passed")]
    failures = ("SDK failure", "SDK reclaim failure", "SDK compression failure",
                "SDK pressure failure", "Coreutils failure", "Coreutils unexpected",
                "Coreutils abnormal", "Wave3 failure", "Wave3 unexpected",
                "Wave3 benchmark failure", "VM benchmark failure", "platform failure", "inotify failure", "GVfs failure", "Userfs failure", "Xwayland fixture failed", "[panic]")
    if native_product in ('secure-dns', 'cargo-http2'):
        failures += ('network qualification failed',)
    if native_product == 'lx-packages':
        failures += ('Linux package failure',)
    if native_product == 'gvfs':
        # The process which reports a critical can be a bus-activated
        # daemon. Its exit alone does not determine the command status.
        failures += ('CRITICAL', 'Error calling org.gtk.vfs.MonitorClient.')
    results = []
    for program, marker in commands:
        start = serial.stat().st_size
        for char in '/usr/bin/' + program + '\n':
            key = {'/': 'slash', '-': 'minus', ' ': 'spc', '\n': 'ret'}.get(char, char)
            qmp_commands(qmp, [('human-monitor-command', {'command-line': 'sendkey ' + key + ' 10'})])
            time.sleep(.025)
        long_native = native_product and native_product not in ('lx-packages', 'fonts', 'gvfs', 'vm', 'vm-fragment', 'platform', 'userfs', 'inotify', 'mesa', 'wayland-wire', 'wayland-scene', 'wlroots', 'xwayland', 'tvvt-desktop', 'tvvt-upgrade', *QT_PRODUCTS)
        deadline = time.monotonic() + (14400 if native_product == "cmake" else 150 if native_product in ('firefox', 'pgo', 'pgo-egl', 'secure-dns', 'cargo-http2') else 3600 if long_native else 600 if maintainer or compiler_install else 120 if utilities or utilities_benchmark else 60)
        cursor = start
        transcript = bytearray()
        qt_key = False
        linux_capture = False
        while time.monotonic() < deadline:
            with serial.open('rb') as console:
                console.seek(cursor)
                chunk = console.read()
                cursor = console.tell()
            if not chunk:
                time.sleep(.05)
                continue
            transcript.extend(chunk)
            # A source build can emit megabytes of Make output. Its complete
            # transcript is already on disk; only the final status is parsed.
            if native_product and len(transcript) > 65536:
                del transcript[:-65536]
            observed = SGR.sub(b'', transcript).decode(errors='replace')
            if (native_product == 'lx-packages' and not linux_capture and
                    'Linux Wayland EGL: resized frame visible' in observed):
                from lx.tunix_fixture import capture_scanout
                capture_scanout(qmp.parent)
                linux_capture = True
            if native_product in QT_PRODUCTS:
                if 'tunix virgl:' in observed or 'refused VirGL' in observed:
                    raise RuntimeError('Qt graphics operation failed: ' + observed)
                if not qt_key and ('Qt Widgets raster frame' in observed or 'QS clipboard ready' in observed):
                    qmp_commands(qmp, [('send-key', {'hold-time': 20, 'keys': [{'type': 'qcode', 'data': 'a'}]})])
                    qt_key = True
            if any(failure in observed for failure in failures):
                raise RuntimeError('SDK guest fixture failed: ' + observed)
            if has_shell_prompt(observed) and marker not in observed:
                raise RuntimeError('SDK program exited without its success marker: ' + observed)
            if marker in observed and has_shell_prompt(observed):
                if native_product == 'qt6-egl' and 'Qt GL renderer virgl' not in observed:
                    raise RuntimeError('Qt did not use the QEMU GPU renderer: ' + observed)
                print('PASS: native SDK ' + program)
                prefixes = (marker, 'Wave3 benchmark ', 'SDK pipe ', 'inotify timing ',
                            'GVfs timing ', 'userfs timing ')
                if native_product == 'firefox':
                    prefixes += ('Firefox ', 'SpiderMonkey ', 'NSPR ', 'NSS ', 'build metrics: ')
                if native_product == 'llvm':
                    prefixes += ('Clang ', 'clang ', 'LLD ', 'build metrics: ')
                if native_product == 'rust':
                    prefixes += ('Rust ', 'ABI: ', 'runtime: ', 'deep shadow-stack ', 'Mio ',
                                 'Rayon ', 'Tokio ', 'Native Cargo SDK: ', 'Hyper ', 'build metrics: ')
                for line in observed.splitlines():
                    if line.startswith(prefixes):
                        print(line)
                results.append(observed)
                break
            time.sleep(.05)
        else:
            raise RuntimeError('SDK guest fixture timeout: ' + program + '; see serial')
    return '\n'.join(results)


def exercise_network_shell(qmp, serial, recovery=False):
    """Run installed disk tools, including the persistent loopback stanza."""
    mapping = {' ': 'spc', '-': 'minus', '.': 'dot', '/': 'slash', ';': 'semicolon'}
    commands = [('ifquery --list', '\nlo\n'),
                ('ifdown lo', None), ('ip link show', 'lo: DOWN mtu'),
                ('ifup -a', None), ('ip addr show', '127.0.0.1/8 dev lo'),
                ('ip route show', None), ('ip neigh show', None)]
    # Repeated idle snapshots exercise configuration wake/capture ordering with
    # no packet traffic to hide a lost administrative wake. Keep this outside
    # timed downloads and use the same production management path as the shell.
    commands += [('ip neigh show', None)] * 16
    for command, expected in commands:
        start = len(serial.read_bytes())
        for char in command:
            qmp_commands(qmp, [('human-monitor-command', {'command-line': 'sendkey ' + mapping.get(char, char) + ' 10'})])
            time.sleep(.025)
        qmp_commands(qmp, [('human-monitor-command', {'command-line': 'sendkey ret 10'})])
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            text = SGR.sub(b'', serial.read_bytes()[start:]).decode(errors='replace').replace('\r', '')
            if has_shell_prompt(text):
                if expected and expected not in text:
                    raise RuntimeError('network shell command failed: ' + text)
                if 'network:' in text or 'ip:' in text or 'not found' in text:
                    raise RuntimeError('network shell error: ' + text)
                break
            time.sleep(.025)
        else:
            raise RuntimeError('network shell timeout: ' + command)

    if recovery:
        def remaining():
            start = len(serial.read_bytes())
            for char in 'ip -j link':
                qmp_commands(qmp, [('human-monitor-command', {'command-line': 'sendkey ' + mapping.get(char, char) + ' 10'})])
                time.sleep(.025)
            qmp_commands(qmp, [('human-monitor-command', {'command-line': 'sendkey ret 10'})])
            deadline = time.monotonic() + 15
            while time.monotonic() < deadline:
                text = SGR.sub(b'', serial.read_bytes()[start:]).decode(errors='replace')
                for line in text.splitlines():
                    if line.startswith('{'):
                        return json.loads(line)['quiet_remaining_ns']
                time.sleep(.025)
            raise RuntimeError('missing network recovery JSON')
        quiet = remaining()
        if not 0 < quiet <= 120_000_000_000:
            raise RuntimeError('production recovery quiet gate missing')
        # This test uses the real production lifetime, never a shortened fixture.
        end = time.monotonic() + quiet / 1e9 + 0.2
        while time.monotonic() < end:
            time.sleep(min(1, end - time.monotonic()))
        if remaining() != 0:
            raise RuntimeError('production recovery quiet gate did not expire')


def exercise_compatibility_shell(qmp, serial):
    """Check init's real delegated FD/environment and installed disk launcher."""
    def text():
        return SGR.sub(b'', serial.read_bytes()).decode(errors='replace').replace('\r', '')

    start = len(text())
    mapping = {' ': 'spc', '-': 'minus', '.': 'dot'}
    for char in 'compat-run sysctl -n kernel.ostype':
        key = mapping.get(char, char)
        qmp_commands(qmp, [('human-monitor-command', {'command-line': 'sendkey ' + key + ' 10'})])
        time.sleep(.025)
    qmp_commands(qmp, [('human-monitor-command', {'command-line': 'sendkey ret 10'})])
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        observed = text()[start:]
        if has_shell_prompt(observed):
            if '\nTunix\n' not in observed:
                raise RuntimeError('compatibility shell command failed: ' + observed)
            return
        if '[panic]' in observed or 'FAILED' in observed:
            raise RuntimeError('compatibility shell guest failed')
        time.sleep(.025)
    raise RuntimeError('compatibility shell command timed out')


def verify_extents(raw, text, block):
    """Check the sparse prefix, every reserved block and exact metadata charge."""
    dump = subprocess.check_output(['debugfs', '-R', 'dump_extents /work/reserved', str(raw)],
                                   stderr=subprocess.DEVNULL, text=True)
    start = (2 * 4096 + 13) // block
    data = metadata = 0
    for line in dump.splitlines()[1:]:
        fields = re.match(r'\s*(\d+)/\s*(\d+)\s+\d+/\s*\d+\s+(\d+) -\s*(\d+)', line)
        assert fields, dump
        level, depth, first, last = map(int, fields.groups())
        if level < depth:
            metadata += 1
            continue
        assert first == start + data and last >= first, dump
        data += last - first + 1
    assert start + data == 50 * 4096 // block, dump
    assert 'Uninit' in dump, dump
    sectors = int(re.search(r'extent allocation: sectors=(\d+)', text)[1])
    assert sectors == (data + metadata) * (block // 512), (sectors, dump)


def expected_marker(args):
    if args.profile == 'root-recovery':
        return 'using embedded recovery'
    if args.user_service:
        return 'user-service: native accounts, credentials, authentication, rights and restart passed'
    if args.profile == 'root':
        return 'disk-root: disk executable, devfs, recovery and persistent write passed'
    if args.production:
        return 'ahci: kernel controller ready disks=2'
    if args.profile == 'fat32-write':
        return 'userspace: writable FAT32 names, identity, lifetime and persistence passed'
    if args.profile == 'ext2-write':
        return 'userspace: writable ext2 namespace, metadata, sparse I/O, append and image leases passed'
    if args.profile == 'exec':
        return 'userspace: disk static/dynamic exec, TLS, COW, permissions and rollback passed'
    if args.profile == 'ext2':
        return 'userspace: ext2 disk files, ACL permissions and confined symlinks passed'
    if args.profile == 'fat32':
        return 'userspace: FAT32 disk files, names, readonly policy and concurrent dup offsets passed'
    if args.profile == 'partitions':
        return 'partition-test: GPT/MBR discovery, unaligned slices, shared cache and bounds passed'
    if args.profile == 'normal':
        return 'ahci-test: real reads/writes, queued flush, two ports and bounds passed'
    if args.profile == 'group-denied':
        return 'ahci: initialization refused'
    return f'ahci-test: failure mode={FAILURE_MODES[args.profile]} retained=17 BME=0'


def readback(qmp, qtest, device_id='storage'):
    buses = qmp_commands(qmp, [('query-pci', {})])[0]
    found = []
    def visit(bus):
        for device in bus['devices']:
            if device.get('qdev_id') == device_id:
                found.append((device['bus'], device))
            bridge = device.get('pci_bridge')
            if bridge and 'devices' in bridge:
                visit({'number': bridge['bus']['number'], 'devices': bridge['devices']})
    for bus in buses:
        visit(bus)
    if len(found) != 1:
        raise RuntimeError('missing independent storage controller in QMP')
    bus, device = found[0]
    base = next(region['address'] for region in device['regions'] if region['bar'] == 5)
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
        sock.settimeout(3)
        sock.connect(str(qtest))
        with sock.makefile('rwb') as stream:
            def command(text):
                stream.write((text + '\n').encode())
                stream.flush()
                result = stream.readline().decode().split()
                if not result or result[0] != 'OK':
                    raise RuntimeError('qtest readback failed')
                return int(result[1], 0) if len(result) == 2 else None
            original = command('inl 0xcf8')
            try:
                selector = 0x80000004 | (bus << 16) | (device['slot'] << 11) | (device['function'] << 8)
                command(f'outl 0xcf8 {selector}')
                pci_command = command('inw 0xcfc')
            finally:
                command(f'outl 0xcf8 {original}')
            return {'bus': bus, 'bar5': base, 'pci_command': pci_command,
                    'ghc': command(f'readl {base + 4}'),
                    'ports': [{'ci': command(f'readl {base + 0x138 + p * 0x80}'),
                               'clb': command(f'readl {base + 0x100 + p * 0x80}'),
                               'tfd': command(f'readl {base + 0x120 + p * 0x80}')}
                              for p in range(2)]}


def run(args):
    app_benchmark = args.tvvt_suite and args.tvvt_suite.endswith('-benchmark')
    webgl = args.tvvt_suite == 'firefox' and os.getenv('FIREFOX_WEBGL_SOURCE')
    measure_wayland = (args.wayland_latency or args.tvvt_native_latency or app_benchmark
                       or (args.sdk_benchmark and args.native_product == 'mesa'))
    if measure_wayland:
        from wayland_latency import renderer_helpers
        args.helper_cpus = renderer_helpers(args.vcpu_pins, args.helper_cpus)
    clean_shutdown = args.native_product in ('cmake', 'cmake-matrix', 'vm', 'vm-fragment', 'platform', 'cache-scale', 'lx-packages', 'fonts', 'gvfs', 'userfs', 'inotify', 'driver-sdk', 'rust', 'llvm', 'secure-dns', 'cargo-http2', 'firefox', 'pgo', 'mesa', 'virgl-cts',
                                               'wayland-wire', 'wayland-scene', 'wlroots', 'xwayland', 'tvvt-desktop', 'tvvt-upgrade', *QT_PRODUCTS)
    args.output.mkdir(parents=True, exist_ok=True)
    label = ('uefi' if args.uefi else 'bios') + '-' + args.vendor + '-' + args.profile + ('-nvme' if args.transport == 'nvme' else '') + ('-nic' if args.nic else '') + ('-production' if args.production else '') + ('-shell' if args.shell else '') + ('-one-disk' if args.one_disk else '')
    if args.slow_flush:
        label += '-slow-flush'
    if args.wayland_greeter:
        label += '-greeter'
    if args.multi_controller:
        label += "-multi-controller"
    executable_hashes = {}
    worker_images = {}
    if args.profile == 'exec':
        boot_bytes = args.disk.read_bytes() if not args.uefi else None
        names = ['disk-static.elf', 'disk-dynamic.elf', 'libdisk.so', 'ld.so']
        if args.linux_qualifier:
            from lx.tunix_fixture import prepare
            label += '-linux-bench' if args.linux_benchmark else '-linux'
            (args.output / (label + '.wheels.json')).unlink(missing_ok=True)
            worker_images = prepare(args.linux_qualifier, args.executables,
                                    args.output / (label + '.inventory.json'))
            names.extend(worker_images)
        for name in names:
            payload = (args.executables / name).read_bytes()
            executable_hashes[name] = hashlib.sha256(payload).hexdigest()
            if boot_bytes is not None and name != 'ld.so':
                assert payload not in boot_bytes, f'{name} unexpectedly embedded in BIOS image'
    if args.profile in ('root', 'root-recovery'):
        payload = (args.executables / 'root-demo.elf').read_bytes()
        executable_hashes['root-demo.elf'] = hashlib.sha256(payload).hexdigest()
        if not args.uefi:
            assert payload not in args.disk.read_bytes(), 'root demo unexpectedly embedded'
    if args.root_fs == 'ext4' and args.profile in ('ext2', 'ext2-write', 'exec'):
        # Retain all data policies when a host runs the full geometry matrix.
        label = label.replace('-ext2', '-ext4')
        if args.profile == 'exec':
            label += '-ext4'
        if args.profile == 'ext2-write':
            label += '-' + (args.ext4_data or 'ordered')
    if args.ext2_indexed: label += '-indexed'
    if args.ext2_block_bytes != 1024: label += f'-block{args.ext2_block_bytes}'
    serial = (args.output / (label + '.serial')).resolve()
    serial.unlink(missing_ok=True)
    with tempfile.TemporaryDirectory(prefix='tunix-ahci-') as work:
        work = Path(work)
        data = []
        disk_count = (18 if args.storage_tools and args.transport == 'nvme' else
                      1 if args.one_disk else 3 if args.mount_fs else 2)
        for n in range(disk_count):
            path = work / f'data{n}.raw'
            with path.open('wb') as f:
                f.truncate(16 * 1024 * 1024)
                f.write(bytes((i * 17 + n * 31) & 255 for i in range(65536)))
            if args.profile == 'partitions':
                path.write_bytes(partition_fixture.image(gpt=(n == 0), tail_sectors=1))
            if args.profile in ('fat32', 'fat32-write'):
                path.write_bytes(fat32_fixture.disk(work / f'fat{n}'))
            if args.profile in ('ext2', 'exec', 'ext2-write'):
                path.write_bytes(ext2_fixture.disk(work / f'ext{n}', args.executables if args.profile == 'exec' else None, args.executables if args.profile == 'ext2-write' else None, indexed=args.ext2_indexed,
                                                   block=args.ext2_block_bytes,
                                                   extra_programs=worker_images,
                                                   linux_root=(args.linux_qualifier.parent / 'root'
                                                               if args.linux_qualifier and not n else None),
                                                   ext4_features='fast_commit' if args.root_fs == 'ext4' else None,
                                                   ext4_data=args.ext4_data))
            if args.profile in ('root', 'root-recovery'):
                path.unlink()
                if n == 1 and args.native_product in ('inotify', 'gvfs'):
                    path.write_bytes(fat32_fixture.disk(work / 'watch-fat'))
                elif n == 2 and args.mount_fs:
                    path.write_bytes(partition_fixture.wide_image())
                elif n and args.storage_tools:
                    with path.open('wb') as disk:
                        disk.truncate(32 << 20)
                elif n == 0 and args.root_source:
                    subprocess.run(['cp', '--reflink=auto', '--sparse=always',
                                    args.root_source, path], check=True)
                else:
                    fixtures = [(args.unix_socket_probe, 'tmp/unix-socket-probe')] if args.unix_socket_probe else []
                    if args.account_exec:
                        fixtures.append((args.executables / 'account-probe.elf', 'usr/bin/account-probe', 0o755))
                    if args.fsbench:
                        import storage_workload
                        script = work / 'fs-test'
                        storage_workload.prepare(script, args)
                        fixtures.append((script, 'tmp/fs-test'))
                    if args.scheduler_probe:
                        fixtures += [(args.scheduler_probe, 'bin/sched-interactive'),
                                     (args.executables / 'libc.so.1', 'lib/libc.so.1')]
                    root_image.create(path, args.executables, args.shell_kind if args.shell else 'keytest', login="firstboot" if args.login_fixture else "autologin",
                                      fixture_files=fixtures, filesystem=args.root_fs,
                                      root_options=args.root_options, root_pass=args.root_pass,
                                      # The size of the embedded tools changes with each build.
                                      # Size from the actual tree plus simultaneous benchmark files.
                                      workload_mb=(args.fsbench_large * 5 if args.fsbench_mixed else
                                                   args.fsbench_large + 32 if args.fsbench else 0),
                                      network='user-dhcp' if args.dhcp or args.dhcp_peer else 'user' if args.httpget or args.sntp else 'isolated',
                                      size_mb=max(256, args.volume_mib, args.fsbench_large + max(128, args.fsbench_large // 4),
                                                  args.httpget_size_mib * 3 + 128 if args.httpget and args.httpget_size_mib > 8 else 128))
            if args.mount_fs and n == 0:
                import mount_fixture
                mount_fixture.prepare(path, work, args.root_fs, args.boot_fsck)
            data.append(path)
        original_hashes = []
        for path in data:
            with path.open('rb') as stream:
                # Finish fixture creation before starting the guest. Otherwise
                # its first sector flush can inherit gigabytes of host writeback
                # and time out before the first filesystem operation completes.
                os.fsync(stream.fileno())
                original_hashes.append(hashlib.file_digest(stream, 'sha256').hexdigest())
        qmp, qtest = work / 'qmp', work / 'qtest'
        benchmark = any((args.linux_benchmark, args.app_bench, args.fsbench, args.httpget_profile, args.https_benchmark,
                         args.openssh_raw_port, args.unix_socket_benchmark, args.dbus_benchmark, args.scheduler_probe,
                         args.sdk_benchmark, args.utilities_benchmark, args.pipe_benchmark,
                         args.native_product == 'cmake-matrix'))
        wait = native_wait_profile()
        command = [str(LOCAL_QEMU), '-machine', 'q35,kernel-irqchip=split',
                   '-accel', 'kvm', *native_wait_args('host,migratable=off', wait),
                   *(['-mem-prealloc'] if args.preallocate_memory else []),
                   '-smp', str(args.build_cpus), '-m', str(args.memory_mib) + 'M',
                   '-drive', f'file={args.disk.resolve()},format=raw,if=ide,index=0,snapshot=on',
                   '-boot', 'c', '-display', 'none', '-monitor', 'none', '-serial', f'file:{serial}',
                   '-qmp', f'unix:{qmp},server=on,wait=off',
                   '-qtest', f'unix:{qtest},server=on,wait=off', '-qtest-log', '/dev/null', '-S',
                   '-nic', 'none', '-no-reboot', '-no-shutdown',
                   *([] if args.native_product or args.tvvt_w9_load else
                     ['-trace', f'enable=ide_bus_exec_cmd,file={(args.output / (label + ".trace")).resolve()}']),
                   *(['-trace', 'enable=pci_nvme_io_cmd', '-trace', 'enable=pci_nvme_read',
                      '-trace', 'enable=pci_nvme_write', '-trace', f'enable=pci_nvme_enqueue_req_completion,file={(args.output / (label + ".trace")).resolve()}']
                     if args.httpget_profile and args.transport == 'nvme' else []),
                   '-device', 'pcie-root-port,id=storageport,bus=pcie.0,addr=5,chassis=5',
                   '-device', ('nvme,id=storage,bus=storageport,addr=0,serial=TUNIXFS,max_ioqpairs=4,msix_qsize=5' if args.transport == 'nvme' else 'ich9-ahci,id=storage,bus=storageport,addr=0'),
                   '-fw_cfg', 'name=opt/tunix/iommu,string=q35-isolated-v1',
                   '-device', ('intel-iommu,id=vi,intremap=on' if args.vendor == 'intel' else
                               'amd-iommu,id=vi,dma-remap=on,intremap=on,xtsup=on,device-iotlb=off'),
                   *uefi.flags(args, work)]
        def graphics_device(driver, resolution):
            if args.tvvt_w9_size:
                w, h = args.tvvt_w9_size
                resolution = f'xres={w},yres={h}'
            if not args.tvvt_extended:
                return f'{driver},bus=gpurp,iommu_platform=on,{resolution}{gpu_device_suffix(driver)}'
            # Distinct modes catch coordinate, buffer-size and ownership mixups.
            return json.dumps({'driver': driver, 'bus': 'gpurp', 'id': 'testdisplay',
                               'iommu_platform': True, **gpu_device_options(driver),
                               'max_outputs': 3 if args.tvvt_hotplug else 2,
                               'outputs': [{'name': 'Primary', 'xres': 1920, 'yres': 1080},
                                           {'name': 'Side', 'xres': 1280, 'yres': 800}]})

        if args.mesa_linear or args.native_product in ('qt6', 'quickshell') or args.wayland_output or args.wayland_seat or (args.wayland_login and args.tvvt_native != 'egl'):
            resolution = 'xres=1920,yres=1080' if args.wayland_login else 'xres=1280,yres=800'
            command += ['-vga', 'none', '-device', 'pcie-root-port,id=gpurp,bus=pcie.0,addr=2,chassis=1',
                        '-device', graphics_device('virtio-vga', resolution)]
        # Capture uses QEMU's silence source exclusively. Never open a host
        # microphone to validate guest permissions or application playback.
        audio = args.tvvt_suite in ('sound', 'firefox-audio', 'supertuxkart')
        if audio:
            backend = 'none,id=snd'
            if args.tvvt_suite == 'firefox-audio':
                path = (args.output / 'browser.wav').resolve()
                path.unlink(missing_ok=True)
                backend = f'wav,id=snd,path={path},out.frequency=48000'
            command += ['-audiodev', backend + ',timer-period=2000',
                        '-device', 'pcie-root-port,id=soundport,bus=pcie.0,addr=7,chassis=7,hotplug=off',
                        '-device', 'virtio-sound-pci,bus=soundport,addr=0,audiodev=snd,iommu_platform=on']
        if (args.tvvt_hotplug or args.tvvt_suite == 'display') and args.tvvt_native == 'pixman':
            command += ['-vnc', f'unix:{work}/graphics.sock',
                        '-vnc', f'unix:{work}/side.sock,display=testdisplay,head=1']
        if args.wayland_second_gpu:
            if not args.wayland_login:
                raise ValueError('second display GPU requires graphical login')
            command += ['-device', 'pcie-root-port,id=secondgpu,bus=pcie.0,addr=4,chassis=4',
                        '-device', 'virtio-vga,bus=secondgpu,iommu_platform=on,xres=1024,yres=768']
        if args.wayland_seat or args.wayland_greeter or args.tvvt_native:
            command += ['-device', 'pcie-root-port,id=usbrp,bus=pcie.0,addr=6,chassis=6',
                        '-device', 'qemu-xhci,id=usb,bus=usbrp,addr=0,msi=on,msix=off',
                        '-device', 'usb-mouse,bus=usb.0,port=1']
        if args.tvvt_suite == 'sound':
            command += ['-device', 'usb-kbd,bus=usb.0,port=2']
        if args.linux_render or args.native_product in ('qt6-egl', 'quickshell-egl', 'pgo-egl') or args.mesa_virgl or args.wayland_egl or args.wayland_latency or args.tvvt_native == 'egl':
            command[command.index('-display') + 1] = 'egl-headless'
            command += ['-vga', 'none', '-device', 'pcie-root-port,id=gpurp,bus=pcie.0,addr=2,chassis=1',
                        '-device', graphics_device('virtio-vga-gl', 'xres=1920,yres=1080'),
                        # Games and WebGL runs can submit millions of draws.
                        # Verify their renderer and output in the app fixture.
                        *([] if args.wayland_latency or args.tvvt_native_latency or webgl or
                            args.tvvt_suite in ('xwayland-benchmark', 'supertuxkart') or
                            (args.sdk_benchmark and args.mesa_virgl) else [
                            '-trace', 'enable=virtio_gpu_cmd_ctx_submit',
                            '-trace', 'enable=virtio_gpu_cmd_res_xfer_toh_2d',
                            '-trace', 'enable=virtio_gpu_cmd_res_xfer_toh_3d',
                            '-trace', 'enable=virtio_gpu_cmd_res_xfer_fromh_3d']),
                        '-vnc', f'unix:{work}/graphics.sock']
            if args.tvvt_extended:
                command += ['-vnc', f'unix:{work}/side.sock,display=testdisplay,head=1']
        elif args.tvvt_interactive_samples:
            # Keep the same frontend clock as VirGL. VNC alone backs off to
            # idle polling and would bury isolated 2D updates behind the host.
            command[command.index('-display') + 1] = 'egl-headless'
            command += ['-vnc', f'unix:{work}/graphics.sock']
        if args.tvvt_hotplug:
            if not args.tvvt_extended:
                raise ValueError('monitor hotplug requires the extended fixture')
            command += ['-vnc', f'unix:{work}/late.sock,display=testdisplay,head=2']
        if args.multi_controller:
            command += ['-device', 'pcie-root-port,id=secondport,bus=pcie.0,addr=6,chassis=6',
                        '-device', 'ich9-ahci,id=second,bus=secondport,addr=0']
        if args.app_bench_topology:
            command[command.index('-smp') + 1] = args.app_bench_topology
            if 'AuthenticAMD' in Path('/proc/cpuinfo').read_text():
                command[command.index('-cpu') + 1] += ',topoext=on'
            command[command.index('-machine') + 1] += ',smp-cache.0.cache=l3,smp-cache.0.topology=die'
        if (args.linux_benchmark or args.scheduler_probe or args.tvvt_native_latency
                or args.tvvt_suite in ('platform-benchmark', 'xwayland-benchmark')
                or (args.sdk_benchmark and args.native_product in SDK_TOPOLOGY)):
            import interactive_fixture
            interactive_fixture.configure_topology(command, args.vcpu_pins)
        if args.nic:
            command += ['-device', 'pcie-root-port,id=nicport,bus=pcie.0,addr=3,chassis=3',
                        '-device', ('virtio-net-pci,disable-legacy=on,iommu_platform=on,ats=off,mq=off,vectors=2' if args.httpget_nic == 'virtio' else 'e1000e') + ',id=nic0,bus=nicport,addr=0,romfile=,mac=52:54:00:12:34:56']
        if (args.httpget or args.openssh or args.sntp or args.dhcp_peer or args.https_tools
                or (args.nic and (args.tpkg_tools or args.native_product in ('firefox', 'secure-dns', 'cargo-http2')
                                  or args.tvvt_suite == 'firefox-live'))):
            command[-1] += ',netdev=httpwire'
            backend = 'user,id=httpwire,net=10.0.2.0/24'
            if args.ssh_forward:
                backend += f',hostfwd=tcp:127.0.0.1:{args.ssh_forward}-:22'
            if args.openssh_raw_port:
                backend += f',hostfwd=tcp:127.0.0.1:{args.openssh_raw_port}-:2222'
            command += ['-netdev', backend]
            if args.httpget_capture:
                command += ['-object', f'filter-dump,id=httpcap,netdev=httpwire,file={args.output.resolve() / (label + ".pcap")}']
        if args.profile not in ('normal', 'group-denied', 'root', 'root-recovery'):
            command += ['-fw_cfg', f'name=opt/tunix/ahci-test,string={"ext2" if args.profile in ("exec", "ext2-write") else "fat32" if args.profile == "fat32-write" else args.profile}']
        for n, path in enumerate(data):
            if n == 0 and (args.slow_flush or args.profile in ('io-error', 'timeout', 'flush-error')):
                # errno=0 makes blkdebug delay a real flush and then forward it.
                rule = {'event': 'flush_to_disk' if args.slow_flush or args.profile == 'flush-error' else 'write_aio',
                        'errno': 0 if args.slow_flush else errno.EIO, 'once': True,
                        'delay-ns': SLOW_IO_NS if args.slow_flush or args.profile == 'timeout' else 0}
                command += ['-blockdev', json.dumps({'driver': 'file', 'node-name': 'file0', 'filename': str(path)}),
                            '-blockdev', json.dumps({'driver': 'blkdebug', 'node-name': 'debug0', 'image': 'file0',
                                                  'inject-error': [rule]}),
                            '-blockdev', json.dumps({'driver': 'raw', 'node-name': 'data0', 'file': 'debug0'})]
            else:
                command += ['-drive', f'file={path},format=raw,if=none,id=data{n},cache=writeback']
            port = 'second.0' if args.multi_controller and n == 1 else f'storage.{n}'
            command += ['-device', (f'nvme-ns,drive=data{n},bus=storage,nsid={n+1},shared=off,logical_block_size=512,physical_block_size=4096' if args.transport == 'nvme' else f'ide-hd,drive=data{n},bus={port},logical_block_size=512,physical_block_size=4096,werror=report,rerror=report')]
        if (args.scheduler_probe or args.httpget_profile or args.sdk_benchmark or
                args.utilities_benchmark or args.https_benchmark or args.pipe_benchmark or
                args.htop or args.openssh_raw_port or args.unix_socket_benchmark or args.dbus_benchmark or args.app_bench or measure_wayland or args.linux_benchmark):
            command = ['taskset', '-c', ','.join(map(str, args.helper_cpus)), *command]
        network = contextlib.nullcontext((None, None))
        if args.dhcp_peer:
            import dhcp4_fixture
            network = dhcp4_fixture.link()
        with (args.output / (label + '.stderr')).open('w') as error, network as (peer, guest):
            pass_fds = ()
            if guest:
                pass_fds = (guest.fileno(),)
                command[command.index('-netdev') + 1] = f'socket,id=httpwire,fd={guest.fileno()}'
            if measure_wayland:
                # Disable host Mesa's threaded GL paths equally in both guests.
                # Radeon worker LLC chasing can otherwise override test affinity.
                from wayland_latency import renderer_environment
                command = [*renderer_environment(), *command]
            record_backing = args.sdk_benchmark and args.native_product in ('platform', 'vm', 'vm-fragment')
            if record_backing:
                import qemu_backing
                command = qemu_backing.command(command)
            (args.output / (label + '.command.json')).write_text(json.dumps(command, indent=2))
            process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=error,
                                       stderr=error, pass_fds=pass_fds)
            if guest:
                guest.close()
            try:
                gpu_port = (2,) if args.linux_render or args.native_product in QT_PRODUCTS or args.mesa_virgl or args.mesa_linear or args.wayland_output or args.wayland_egl or args.wayland_seat or args.wayland_login or args.wayland_latency else ()
                nic_port = (3,) if args.nic else ()
                storage_ports = (5, 6) if args.multi_controller else (5,)
                usb_port = (6,) if args.wayland_seat or args.wayland_greeter or args.tvvt_native else ()
                evidence = pci_group_fixture.configure(qtest, args.profile != 'group-denied',
                                                       ports=gpu_port + ((4,) if args.wayland_second_gpu else ()) + nic_port + storage_ports + usb_port + ((7,) if audio else ()))
                (args.output / (label + '.acs.json')).write_text(json.dumps(evidence, indent=2))
                affinity = None
                if (args.scheduler_probe or args.httpget_profile or args.sdk_benchmark or
                        args.utilities_benchmark or args.https_benchmark or args.pipe_benchmark or
                        args.htop or args.openssh_raw_port or args.unix_socket_benchmark or args.dbus_benchmark or args.app_bench or measure_wayland or args.linux_benchmark):
                    from qemu_affinity import (pin_vcpus, pin_helpers, host_topology, validate_pins,
                                               verify_affinity)
                    pins, helpers = args.vcpu_pins, args.helper_cpus
                    validate_pins(pins, helpers, host_topology())
                    monitor = Qmp(qmp, process)
                    affinity = pin_vcpus(monitor, process, pins, helpers, place_render_helpers=measure_wayland)
                    pin_helpers(process, affinity)
                    monitor.close()
                qmp_commands(qmp, [('cont', {})])
                deadline = time.monotonic() + (420 if args.login_fixture or args.wayland_latency else 90)
                if args.tvvt_panel_profile:
                    deadline += args.tvvt_panel_profile
                captured_egl = False
                captured_wayland = False
                captured_glfw = False
                egl_trace_start = None
                exercised_input = False
                input_prompt_count = 0
                from login_fixture import LoginFixture
                if args.wayland_login:
                    from wayland_login_fixture import GraphicalLoginFixture, BootGreeterFixture
                    if args.tvvt_native:
                        from tvvt_native_fixture import NativeDesktopFixture
                        measure = None
                        if args.tvvt_doom:
                            from interactive_fixture import kick_counts, profile_pages

                            def measure(*, repin=False):
                                if repin:
                                    pin_helpers(process, affinity)
                                verified = verify_affinity(process, affinity)
                                kernel = args.disk.parent.parent / 'kernel/tunix.elf'
                                return dict(affinity=verified, counts=kick_counts(
                                    qtest, profile_pages(qtest, kernel, args.build_cpus)))
                        elif args.tvvt_geany or app_benchmark:
                            def measure(stage):
                                if stage == 'measurement_start':
                                    affinity['moved_helpers'] = pin_helpers(process, affinity)
                                affinity[stage] = verify_affinity(process, affinity)
                                (args.output / (label + '.affinity.json')).write_text(
                                    json.dumps(affinity, indent=2) + '\n')
                        elif args.tvvt_key_latency:
                            from wayland_key_latency import measure_tunix_keys
                            def measure(case, samples):
                                measure_tunix_keys(args, process, affinity, qmp, qtest, case, samples)
                        elif args.tvvt_native_latency:
                            from wayland_latency import measure_tunix
                            def measure(x, y, **case):
                                measure_tunix(args, process, affinity, work, qmp, qtest, x=x, y=y, **case)
                        # This fixture explicitly boots virtio-vga-gl for the EGL desktop.
                        # Assert hardware identity here, outside applications and GL libraries.
                        login = NativeDesktopFixture(qmp, serial, args.uefi, work, args.tvvt_native,
                                                     args.tvvt_native_panel, measure, apps=args.tvvt_apps, bus=args.tvvt_bus,
                                                     panel_profile=args.tvvt_panel_profile, suite=args.tvvt_suite,
                                                     expected_renderer='virgl' if args.tvvt_native == 'egl' else None,
                                                     interactive_samples=args.tvvt_interactive_samples,
                                                     scale=args.tvvt_w9_scale, scanout=args.tvvt_w9_size,
                                                     workers=args.build_cpus, loads=args.tvvt_w9_load,
                                                     w9_trace=args.tvvt_w9_trace, tuning=args.sysctl,
                                                     results=args.output, animation=args.tvvt_w9_animation,
                                                     key_latency=args.tvvt_key_latency, key_flush=args.tvvt_key_flush,
                                                     game=args.tvvt_game, game_delay=args.tvvt_game_delay,
                                                     geany=args.tvvt_geany, doom=args.tvvt_doom,
                                                     force_compose=args.tvvt_force_compose,
                                                     sync_present=args.tvvt_sync_present, extended=args.tvvt_extended, hotplug=args.tvvt_hotplug, guard=args.tvvt_guard, capture=args.tvvt_capture,
                                                     profile_trace=args.tvvt_profile_trace)
                    elif args.wayland_greeter:
                        login = BootGreeterFixture(qmp, serial, args.uefi, apps=args.tvvt_apps)
                    else:
                        login = GraphicalLoginFixture(qmp, serial, args.uefi)
                elif args.account_exec:
                    from account_fixture import AccountFixture
                    login = AccountFixture(qmp, serial, args.uefi, process)
                else:
                    login = LoginFixture(qmp, serial, args.uefi, process) if args.login_fixture else None
                exercised_busybox = False
                exercised_compatibility = False
                seat_steps = set()
                marker = expected_marker(args)
                while time.monotonic() < deadline:
                    text = SGR.sub(b'', serial.read_bytes()).decode(errors='replace') if serial.exists() else ''
                    if args.wayland_seat:
                        for uid in (65534, 65533):
                            for step, mark in enumerate(('ready', 'first key', 'click', 'VT away', 'VT returned')):
                                if (uid, step) in seat_steps or f'Wayland live seat {mark} uid={uid}' not in text:
                                    continue
                                if step == 1:
                                    events = [
                                        {'type': 'rel', 'data': {'axis': 'x', 'value': -98}},
                                        {'type': 'rel', 'data': {'axis': 'y', 'value': -56}},
                                    ]
                                    # Drive the virtual USB mouse through actual HID
                                    # reports. Start at the center of 1280x800.
                                    for _ in range(6):
                                        qmp_commands(qmp, [('input-send-event', {'events': events})])
                                        time.sleep(.015)
                                    qmp_commands(qmp, [('input-send-event', {'events': [
                                        {'type': 'btn', 'data': {'button': 'left', 'down': True}},
                                    ]})])
                                    time.sleep(.05)
                                    qmp_commands(qmp, [('input-send-event', {'events': [
                                        {'type': 'btn', 'data': {'button': 'left', 'down': False}},
                                    ]})])
                                elif step in (2, 3):
                                    if step == 3:
                                        if f'Wayland live text VT active uid={uid}' not in text:
                                            continue
                                        capture = work / 'seat-text.ppm'
                                        qmp_commands(qmp, [('screendump', {'filename': str(capture.resolve())})])
                                        _, size, _, pixels = capture.read_bytes().split(b'\n', 3)
                                        width, height = map(int, size.split())
                                        at = (height // 2 * width + width // 2) * 3
                                        if len(set(pixels)) < 3 or pixels[at:at + 3] == bytes((24, 32, 48)):
                                            raise RuntimeError('text VT pixels absent during Wayland suspend')
                                    Keyboard(qmp).key('ctrl-alt-f12')
                                else:
                                    Keyboard(qmp).type_text('a' if step == 0 else 'b')
                                seat_steps.add((uid, step))
                    if args.wayland_latency and not captured_wayland and 'Wayland latency ready' in text:
                        from wayland_latency import measure_tunix
                        measure_tunix(args, process, affinity, work, qmp, qtest)
                        Keyboard(qmp).type_text('a')
                        captured_wayland = True
                    if args.wayland_output and not captured_wayland and 'Wayland native pixels visible' in text:
                        capture = work / 'wayland.ppm'
                        qmp_commands(qmp, [('screendump', {'filename': str(capture.resolve())})])
                        magic, size, maximum, pixels = capture.read_bytes().split(b'\n', 3)
                        width, height = map(int, size.split())
                        if magic != b'P6' or maximum != b'255' or len(pixels) != width * height * 3:
                            raise RuntimeError('invalid Wayland scanout capture')
                        at = (16 * width + 16) * 3
                        background = (220 * width + 280) * 3
                        if pixels[at:at + 3] != bytes((170, 255, 85)) or pixels[background:background + 3] != bytes((24, 32, 48)):
                            raise RuntimeError('shared pixel lease did not reach Wayland scanout')
                        print('PASS: Wayland software pixels on the 2D scanout')
                        captured_wayland = True
                    if args.wayland_egl and not captured_wayland and 'Wayland GPU pixels visible' in text:
                        png = work / 'wayland-egl.png'
                        subprocess.run(['vncdo', '-t', '10', '--nocursor', '-s', str(work / 'graphics.sock'),
                                        'capture', str(png)], check=True)
                        ppm = subprocess.check_output(['convert', str(png), '-depth', '8', 'ppm:-'])
                        magic, size, maximum, pixels = ppm.split(b'\n', 3)
                        width, height = map(int, size.split())
                        if magic != b'P6' or maximum != b'255' or len(pixels) != width * height * 3:
                            raise RuntimeError('invalid Wayland EGL capture')
                        def pixel(x, y):
                            offset = (y * width + x) * 3
                            return tuple(pixels[offset:offset + 3])

                        checks = {(16, 16): (170, 0, 16), (40, 40): (85, 128, 8),
                                  (40, 105): (85, 0, 136), (135, 40): (170, 0, 16),
                                  (280, 220): (24, 32, 48)}
                        for point, expected in checks.items():
                            actual = pixel(*point)
                            if any(abs(a - b) > 1 for a, b in zip(actual, expected)):
                                raise RuntimeError(f'Wayland EGL pixel {point}: expected {expected}, got {actual}')
                        print('PASS: mixed Wayland EGL and SHM pixels on the VirGL scanout')
                        captured_wayland = True
                    if args.wayland_egl and not captured_glfw and 'GLFW Wayland fullscreen ready' in text:
                        png = work / 'glfw.png'
                        capture_deadline = time.monotonic() + 5
                        while time.monotonic() < capture_deadline:
                            subprocess.run(['vncdo', '-t', '5', '--nocursor', '-s', str(work / 'graphics.sock'),
                                            'capture', str(png)], check=True)
                            ppm = subprocess.check_output(['convert', str(png), '-depth', '8', 'ppm:-'])
                            _, size, _, pixels = ppm.split(b'\n', 3)
                            width, height = map(int, size.split())
                            # Verify distant points to distinguish the resized scanout from
                            # a still-windowed or partially painted frame.
                            points = ((16, 16), (width - 17, 16), (16, height - 17),
                                      (width - 17, height - 17))
                            offsets = [(y * width + x) * 3 for x, y in points]
                            colors = [tuple(pixels[at:at + 3]) for at in offsets]
                            if all(all(abs(a - b) <= 1 for a, b in zip(color, (19, 149, 223)))
                                   for color in colors):
                                break
                            time.sleep(.02)
                        else:
                            raise RuntimeError(f'GLFW fullscreen frame did not fill the {width}x{height} scanout: {colors}')
                        qmp_commands(qmp, [('send-key', {'keys': [{'type': 'qcode', 'data': 'a'}],
                                                         'hold-time': 750})])
                        print('PASS: GLFW fullscreen pixels on the VirGL scanout')
                        captured_glfw = True
                    if args.mesa_virgl and egl_trace_start is None and 'init: accelerated GPU front visible ' in text:
                        egl_trace_start = (args.output / (label + '.stderr')).stat().st_size
                    if args.mesa_virgl and not captured_egl and 'init: accelerated GPU resized ' in text:
                        timing = text.split('init: accelerated GPU resized ', 1)[1].splitlines()[0]
                        width, height = map(int, timing.split(':', 1)[0].split('x'))
                        png = work / 'egl.png'
                        subprocess.run(['vncdo', '-t', '10', '--nocursor', '-s', str(work / 'graphics.sock'),
                                        'capture', str(png)], check=True)
                        ppm = subprocess.check_output(['convert', str(png), '-depth', '8', 'ppm:-'])
                        if ppm.split(b'\n', 3) != [b'P6', f'{width} {height}'.encode(),
                                                       b'255', bytes((23, 137, 199)) * (width * height)]:
                            raise RuntimeError('captured EGL scanout does not match the textured draw')
                        if 'init: EGL export retained after renderer exit' not in text:
                            raise RuntimeError('missing EGL export lifetime marker')
                        if not args.sdk_benchmark:
                            if egl_trace_start is None:
                                raise RuntimeError('missing EGL presentation trace start')
                            with (args.output / (label + '.stderr')).open('rb') as gpu_trace:
                                gpu_trace.seek(egl_trace_start)
                                if b'res_xfer_' in gpu_trace.read():
                                    raise RuntimeError('guest pixel transfers occurred during EGL presentation')
                            if args.native_product == 'virgl-cts':
                                # The scanout check is complete. CTS deliberately
                                # reads pixels on every case and otherwise logs
                                # millions of transfers that we never inspect.
                                qmp_commands(qmp, [('trace-event-set-state', {
                                    'name': 'virtio_gpu_cmd_*', 'enable': False})])
                        print('PASS: EGL pixels on resized scanout, ' + timing)
                        captured_egl = True
                    if '[panic]' in text and '\n' in text[text.index('[panic]'):]:
                        if args.profile == 'group-denied' and 'ahci: initialization refused' in text:
                            break
                        raise RuntimeError('guest panic; see serial')
                    if args.driver_refusal and has_shell_prompt(text):
                        expected = ('disabled by device policy' if args.driver_refusal == errno.ECANCELED
                                    else f'disk admission refused policy=2 errno={args.driver_refusal}')
                        if expected not in text or 'nic: backend=' in text:
                            raise RuntimeError('unexpected disk driver admission result')
                        print('PASS: NIC refusal before activation, shell available: ' + expected)
                        return
                    if args.profile == 'root' and 'root: disk refused' in text:
                        raise RuntimeError(next(line for line in text.splitlines() if 'root: disk refused' in line))
                    if process.poll() is not None:
                        raise RuntimeError('QEMU exited; see stderr')
                    if login:
                        # The browser harness has its own progress watchdog.
                        # Don't charge a long, active suite against login and
                        # shutdown time or depend on the number of test pages.
                        if webgl or args.tvvt_suite == 'firefox-live':
                            tick_started = time.monotonic()
                        login.tick(text)
                        if webgl or args.tvvt_suite == 'firefox-live':
                            deadline += time.monotonic() - tick_started
                    if getattr(args, 'busybox_input', False) and not exercised_busybox and 'busybox-test$ ' in text:
                        exercise_busybox(qmp, serial)
                        exercised_busybox = True
                    # Overflow closes the entire unit, including NIC admission.
                    nic_ready = (not args.nic or args.profile in ('iommu-fault', 'root-recovery') or
                                 'init: signed NIC service ready' in text)
                    cache_ready = (args.production or args.profile != 'normal' or
                                   'ahci-test: shared metadata cache and real SATA writeback/flush passed' in text)
                    reserve_ready = (args.production or args.profile != 'normal' or (
                        'ahci-test: cold metadata read with all progress slots held passed' in text and
                        'ahci-test: reserved writeback completed with normal slots full and staging allocation denied' in text))
                    media_ready = (args.profile != 'partitions' or
                                   'partition-test: stable media admission, stale cache invalidation and last-slice exclusion passed' in text and
                                   'partition-test: exclusive writable epochs, unaligned writes, flush and reopen passed' in text and
                                   'partition-test: partial final cache page read and write passed' in text and
                                   'partition-test: private full, crossing and partial replay pages passed' in text and
                                   'partition-test: selective sync, completed dependencies and fallback closure passed' in text and
                                   'partition-test: 161 disjoint dependencies kept sync inode-scoped' in text and
                                   'partition-test: shared media, disjoint volumes, overlap refusal and retained readonly slices passed' in text and
                                   'vfs: grouped physical ownership, inactive overlap and subpage retirement passed' in text and
                                   'vfs: batched ownership rollback, pinned-range refusal and reclaim fallback passed' in text)
                    if args.mount_fs and 'mount-test: FAILED' in text:
                        raise RuntimeError('mount native fixture failed; see serial')
                    images_ready = (args.profile not in ('ext2', 'exec') or
                                    'image-test: lazy fork/split backing, detached media, budgets and reclamation passed' in text)
                    busybox_ready = (not args.busybox_default or
                                     'userspace: native BusyBox FAT32 commands/persistence passed' in text)
                    prompt_ready = has_shell_prompt(text) if args.shell or args.busybox_default else 'keytest: ready>' in text
                    if benchmark and prompt_ready and f'init: native wait backend={wait}' not in text:
                        raise RuntimeError(f'benchmark requires qualified {wait.upper()} in userspace')
                    if args.linux_benchmark and 'cpu=0' in text and 'measurement_start' not in affinity:
                        if 'LX clocks:' in text:
                            raise RuntimeError('late benchmark placement')
                        affinity['moved_helpers'] = pin_helpers(process, affinity)
                        affinity['measurement_start'] = verify_affinity(process, affinity)
                    if args.linux_benchmark and prompt_ready and 'measurement_end' not in affinity:
                        affinity['measurement_end'] = verify_affinity(process, affinity)
                        (args.output / (label + '.affinity.json')).write_text(json.dumps(affinity, indent=2))
                    if args.app_bench and prompt_ready:
                        from app_benchmark import exercise
                        from qemu_affinity import pin_helpers, verify_affinity
                        if not re.search(r'root: ext[24] root active', text) or 'clock: common source=validated-TSC' not in text:
                            raise RuntimeError('application benchmarks require a disk root and qualified common TSC')
                        pin_helpers(process, affinity)
                        affinity['measurement_start'] = verify_affinity(process, affinity)
                        exercise(qmp, serial, args.app_bench, args.app_bench_samples, args.app_bench_workers)
                        affinity['measurement_end'] = verify_affinity(process, affinity)
                        (args.output / (label + '.affinity.json')).write_text(json.dumps(affinity, indent=2))
                        return
                    if login and not login.done:
                        prompt_ready = False
                    if args.compatibility and not exercised_compatibility and has_shell_prompt(text):
                        if 'init: signed compatibility service ready; views require compat-run' not in text:
                            raise RuntimeError('compatibility provider did not report readiness')
                        exercise_compatibility_shell(qmp, serial)
                        exercised_compatibility = True
                    if (marker in text and prompt_ready and nic_ready and cache_ready and
                            reserve_ready and media_ready and images_ready and busybox_ready and
                            (not args.compatibility or 'userspace: signed compatibility views, scoped authority, sysctl and restart passed' in text)):
                        if not exercised_input:
                            # The power button now asks init to reboot. Keep this
                            # storage/keyboard fixture running; power_test.py
                            # covers SCI delivery and clean power transitions.
                            if args.shell:
                                input_prompt_count = shell_prompt_count(text)
                                tester = (login and not args.tvvt_guard and args.tvvt_suite != 'settings-demo'
                                          and (not args.tvvt_w9_load or (args.tvvt_geany and not args.sysctl)))
                                destination = '/home/tester/shellroot' if tester else '/var/shellroot'
                                line = f'echo shellroot > {destination}'
                            else:
                                line = 'echo storage' if args.busybox_default else 'storage'
                            # Reconnecting the monitor per key can span an entire
                            # journal timer. Keep the physical key events and pace
                            # them with the same keyboard helper as the workload.
                            with contextlib.closing(Qmp(qmp, process)) as control:
                                Keyboard(qmp, command=control.command).type_text(line + '\n')
                            exercised_input = True
                        if args.shell:
                            input_done = shell_prompt_count(text) >= max(input_prompt_count + 1, 3 if args.compatibility else 2)
                        elif args.busybox_default:
                            input_done = '\nstorage\n' in text.replace('\r', '')
                        else:
                            input_done = 'keytest: received: storage' in text
                        if input_done:
                            if args.shell and not args.tvvt_native:
                                # Closing a shell redirection is not a durability boundary.
                                # Sync only the setup phase, before a measured operation or
                                # an intentional unsynced crash. Minimal images lack coreutils.
                                from httpget_fixture import guest_command
                                sync_command = f'/bin/root-demo --sync {destination}; echo persisted:$?'
                                with contextlib.closing(Qmp(qmp, process)) as control:
                                    report = guest_command(qmp, serial, sync_command, timeout=15,
                                                           command=control.command)
                                if 'persisted:0' not in report.splitlines():
                                    raise RuntimeError('fixture sync failed: ' + report)
                            if args.scheduler_probe:
                                import interactive_fixture
                                interactive_fixture.exercise(qmp, qtest, serial, process, affinity, args.output, args.disk, args.scheduler_placement,
                                                             not args.scheduler_no_trace, getattr(args, "http_port", None), args.scheduler_keys)
                            if args.sdk_smoke:
                                if args.sysctl:
                                    from httpget_fixture import guest_command
                                    for setting in args.sysctl:
                                        name, value = setting.split('=', 1)
                                        guest_command(qmp, serial, 'sysctl ' + setting,
                                                      name + ' = ' + str(int(value)))
                                if (args.utilities_benchmark or args.https_benchmark or args.pipe_benchmark
                                        or args.sdk_benchmark and args.native_product in EXTERNAL_TIMINGS
                                        or args.htop or args.openssh_raw_port) and 'clock: common source=validated-TSC' not in text:
                                    raise RuntimeError('userland timing requires a qualified common TSC')
                                if affinity:
                                    from qemu_affinity import pin_helpers, verify_affinity
                                    pin_helpers(process, affinity)
                                    affinity['measurement_start'] = verify_affinity(process, affinity)
                                if args.tpkg_tools:
                                    import tpkg_fixture
                                    observed = tpkg_fixture.exercise(qmp, serial)
                                elif args.storage_tools:
                                    import storage_fixture
                                    observed = storage_fixture.exercise(qmp, serial, disk_count, args.root_fs)
                                elif args.htop:
                                    observed = exercise_sdk_shell(qmp, serial, htop=True)
                                    import wave10_fixture
                                    wave10_fixture.exercise(qmp, serial)
                                elif args.wave7_tools:
                                    import wave7_fixture
                                    observed = wave7_fixture.exercise(qmp, serial, uefi=args.uefi)
                                elif args.openssh:
                                    from openssh_fixture import exercise
                                    observed = exercise(qmp, serial, args.ssh_forward, args.openssh_key, args.openssh_raw_port)
                                elif args.https_tools:
                                    import https_fixture
                                    observed = https_fixture.exercise(qmp, serial, args.https_port, benchmark=args.https_benchmark, internet=args.https_internet, http_port=args.https_http_port, h2_port=args.https_h2_port)
                                elif args.vim:
                                    import vim_fixture
                                    observed = vim_fixture.exercise(qmp, serial, uefi=args.uefi)
                                elif args.bash_tools:
                                    import bash_fixture
                                    observed = exercise_sdk_shell(qmp, serial, bash=True, pipe_benchmark=args.pipe_benchmark)
                                    observed += bash_fixture.exercise(qmp, serial)
                                elif args.terminal_tools:
                                    import wave4_fixture
                                    observed = wave4_fixture.exercise(qmp, serial, uefi=args.uefi)
                                else:
                                    observed = exercise_sdk_shell(qmp, serial, benchmark=args.sdk_benchmark,
                                                                  pressure=args.sdk_pressure,
                                                                  mesa_backend=('linear' if args.mesa_linear else
                                                                                'device' if args.mesa_virgl else 'software'),
                                                                  coreutils_fs=args.root_fs if args.coreutils else None,
                                                                  utilities=args.utilities,
                                                                  utilities_benchmark=args.utilities_benchmark, toolchain=args.toolchain_probes, native_build=args.native_build, native_product=args.native_product, dg_run=args.dg_run, maintainer=args.maintainer_tools, compiler_install=args.compiler_install, rebuilt_ed=args.rebuilt_ed)
                                if args.sdk_pressure and args.native_product == 'mesa':
                                    exercise_virgl_staging(qmp, serial)
                                if args.sdk_benchmark and args.native_product in ('mesa', 'inotify', 'gvfs', 'userfs', 'vm', 'vm-fragment', 'platform', 'rust'):
                                    suite = args.native_product
                                    prefix = ('GVfs' if suite == 'gvfs' else suite) + ' timing '
                                    if suite == 'platform':
                                        prefix = 'platform '
                                    timings = [line for line in observed.splitlines() if line.startswith(prefix)]
                                    if not timings:
                                        raise RuntimeError(f'{suite} timings missing')
                                    if suite == 'mesa':
                                        # Carry the contexts and renderer with the timings.
                                        # A reference log might have used a different capset.
                                        timings[:0] = [line for line in observed.splitlines()
                                                       if line.startswith(('VA GL version=',
                                                                           'VA GLES version='))]
                                        timings.extend(line for line in observed.splitlines()
                                                       if line.startswith('render NOP batch='))
                                    if suite == 'vm':
                                        wake = [line for line in observed.splitlines()
                                                if line.startswith('vm wake ')]
                                        if not wake:
                                            raise RuntimeError('VM foreground samples missing')
                                        timings.extend(wake)
                                        timings.extend(line for line in observed.splitlines()
                                                       if line.startswith(('vm relocation ', 'vm shared ', 'vm file ',
                                                                           'VM zero-fill ')))
                                    (args.output / f'{label}.{suite}.txt').write_text(
                                        '\n'.join(timings) + '\n')
                                elif args.sdk_benchmark and args.native_product not in EXTERNAL_TIMINGS:
                                    match = re.search(r'SDK image startup: iterations=(\d+) mean_ns=(\d+)', observed)
                                    if not match:
                                        raise RuntimeError('SDK startup timing missing')
                                    (args.output / (label + '.sdk.json')).write_text(json.dumps({
                                        'iterations': int(match[1]), 'mean_ns': int(match[2])}, indent=2))
                                if args.utilities_benchmark:
                                    rows = [dict((key, int(value)) for key, value in
                                                 re.findall(r'(\w+)=(\d+)', line))
                                            for line in observed.splitlines()
                                            if line.startswith('Wave3 benchmark codec=')]
                                    timers = re.search(r'Wave3 benchmark timers: ([^\r\n]+)', observed)
                                    if len(rows) != 3 or not timers:
                                        raise RuntimeError('codec/timer benchmark measurements missing')
                                    report = dict(codecs=rows,
                                                  timers={key: int(value) for key, value in
                                                          re.findall(r'(\w+)=(\d+)', timers[1])})
                                    (args.output / (label + '.userland.json')).write_text(json.dumps(report, indent=2))
                                if affinity:
                                    affinity['measurement_end'] = verify_affinity(process, affinity)
                                    if record_backing:
                                        affinity['host_memory'] = qemu_backing.snapshot(process)
                                    (args.output / (label + '.affinity.json')).write_text(json.dumps(affinity, indent=2))
                            if args.shell and args.shell_kind == "busybox":
                                if not args.fsbench and not args.scheduler_probe and not login and not args.user_service and not peer and not args.sdk_pressure and not args.coreutils and not args.utilities and not args.utilities_benchmark and not args.terminal_tools and not args.bash_tools and not args.toolchain_probes and not args.native_build and not args.native_product and not args.rebuilt_ed and not args.htop and not args.sntp and not args.daemons and not args.dbus and not args.unix_socket_probe and not args.wave7_tools and not args.storage_tools and not args.tpkg_tools and not args.vim and not args.https_tools and not args.openssh:
                                    exercise_network_shell(qmp, serial, args.network_recovery)
                                if args.unix_socket_probe:
                                    from httpget_fixture import guest_command
                                    command = '/tmp/unix-socket-probe'
                                    if args.unix_socket_benchmark:
                                        from qemu_affinity import verify_affinity
                                        if 'clock: common source=validated-TSC' not in text:
                                            raise RuntimeError('Unix socket timing requires a qualified common TSC')
                                        pin_helpers(process, affinity)
                                        affinity['measurement_start'] = verify_affinity(process, affinity)
                                        command += ' --measure'
                                    observed = guest_command(qmp, serial, command,
                                                             '\nunix sockets: pathname transports passed\r\n')
                                    if args.unix_socket_benchmark:
                                        affinity['measurement_end'] = verify_affinity(process, affinity)
                                        (args.output / (label + '.affinity.json')).write_text(json.dumps(affinity, indent=2))
                                        for sample in observed.splitlines():
                                            if sample.startswith('unix sockets: bytes='):
                                                print(sample)
                                    print(f'PASS: pathname Unix sockets in the {args.root_fs} guest')
                                if args.dbus:
                                    import dbus_fixture
                                    if args.dbus_benchmark:
                                        if 'clock: common source=validated-TSC' not in text:
                                            raise RuntimeError('D-Bus timing requires a qualified common TSC')
                                        pin_helpers(process, affinity)
                                        affinity['measurement_start'] = verify_affinity(process, affinity)
                                        dbus_fixture.measure(qmp, serial, args.output, args.dbus_sweep)
                                        affinity['measurement_end'] = verify_affinity(process, affinity)
                                        (args.output / (label + '.affinity.json')).write_text(json.dumps(affinity, indent=2))
                                    else:
                                        dbus_fixture.exercise(qmp, serial)
                                if args.daemons:
                                    import daemon_fixture
                                    daemon_fixture.exercise(qmp, serial)
                                if args.sntp:
                                    import sntp_fixture
                                    sntp_fixture.exercise(qmp, serial, *args.sntp_ports)
                                if args.httpget or args.fsbench or peer:
                                    import httpget_fixture
                                    if affinity:
                                        from qemu_affinity import pin_helpers, verify_affinity
                                        pin_helpers(process, affinity)
                                        affinity["measurement_start"] = verify_affinity(process, affinity)
                                    cache_before = None
                                    if args.fsbench:
                                        import storage_metrics
                                        counter_address = storage_metrics.address(args.disk.parent.parent / 'kernel' / 'tunix.elf')
                                        cache_before = storage_metrics.snapshot(qmp, qtest, counter_address)
                                    if args.fsbench and not args.root_source:
                                        with contextlib.closing(Qmp(qmp, process)) as control:
                                            storage_workload.exercise(qmp, serial, args, control.command)
                                    elif args.httpget_ipv6:
                                        httpget_fixture.exercise6(qmp, serial, args.http_port, args.httpget_profile)
                                    else:
                                        httpget_fixture.exercise(
                                            qmp, serial, getattr(args, "http_port", 0),
                                            args.httpget_profile, args.fsbench, args.fsbench_large,
                                            () if args.sdk_smoke else args.sysctl, args.fsbench_profile,
                                            args.fsbench_streams, args.httpget_owner_profile, args.dhcp,
                                            peer, passes=args.httpget_passes)
                                    if cache_before is not None:
                                        cache_after = storage_metrics.snapshot(qmp, qtest, counter_address)
                                        deep = storage_metrics.profile_snapshot(qmp, qtest, args.disk.parent.parent / 'kernel' / 'tunix.elf')
                                        if args.fsbench_mixed:
                                            deep['workload'] = 'mixed'
                                            if any(s.startswith('vm.storage_profile=') and int(s.split('=')[1])
                                                   for s in args.sysctl):
                                                for bank, factor in ((2, 1 << 20), (5, 1 << 18)):
                                                    count = sum(r['bytes'] for r in deep['rows']
                                                                if r['bank'] == bank and r['phase'] == 'ext2_write')
                                                    assert count == args.fsbench_large * factor, 'incomplete mixed profile'
                                        (args.output / (label + '.profile.json')).write_text(json.dumps(deep, indent=2))
                                        if (args.fsbench_profile and args.fsbench_large and
                                                any(setting.startswith('vm.storage_profile=') and int(setting.split('=')[1])
                                                    for setting in args.sysctl)):
                                            for bank in (2, 5):
                                                rows = [r for r in deep['rows'] if r['bank'] == bank and r['phase'] == 'ext2_write']
                                                assert sum(r['bytes'] for r in rows) == args.fsbench_large << 20, 'incomplete write-phase profiling'

                                        if any(cache_after[key] < cache_before[key] for key in cache_before):
                                            raise RuntimeError('cache counter regression')
                                        (args.output / (label + '.cache.json')).write_text(json.dumps({
                                            'before': cache_before, 'after': cache_after,
                                            'delta': {key: cache_after[key] - cache_before[key] for key in cache_before}
                                        }, indent=2))
                                    if affinity:
                                        affinity["measurement_end"] = verify_affinity(process, affinity)
                                        (args.output / (label + ".affinity.json")).write_text(json.dumps(affinity, indent=2))
                            if args.tvvt_native:
                                # The desktop tests stop QEMU after returning to
                                # the shell. A successful close gives no durable
                                # write guarantee. Persist the marker and directory
                                # explicitly before independent offline inspection.
                                from httpget_fixture import guest_command
                                sync = f'/usr/bin/sync {destination} {Path(destination).parent}'
                                report = guest_command(qmp, serial, sync + '; echo persisted:$?', timeout=15)
                                if 'persisted:0' not in report.splitlines():
                                    raise RuntimeError('desktop fixture sync failed: ' + report)
                            if args.fsbench_crash:
                                import httpget_fixture
                                httpget_fixture.crash_point(qmp, serial)
                            if args.tpkg_tools:
                                tpkg_fixture.crash_point(qmp, serial)
                            break
                    time.sleep(.05)
                else:
                    raise RuntimeError('AHCI timeout; see serial')
                qmp_commands(qmp, [('stop', {})])
                if args.slow_flush:
                    stats = qmp_commands(qmp, [('query-blockstats', {})])[0]
                    assert any(d.get('node-name') == 'data0' and
                               d['stats']['flush_total_time_ns'] >= SLOW_IO_NS
                               for d in stats), 'missing delayed flush on data0'
                if args.transport == 'nvme':
                    from nvme_test import readback as nvme_readback
                    hardware = nvme_readback(qmp, qtest)[0]
                else:
                    hardware = readback(qmp, qtest)
                    if args.multi_controller:
                        peer = readback(qmp, qtest, 'second')
                        assert peer['bus'] != hardware['bus'] and peer['pci_command'] & 4
                        assert text.count('kernel controller ready disks=1') == 2
                        if args.profile == 'io-error':
                            assert 'peer controller read verified after containment' in text
                        hardware['second'] = peer
                (args.output / (label + '.hardware.json')).write_text(json.dumps(hardware, indent=2))
                assert bool(hardware['pci_command'] & 4) == (args.profile in ('normal', 'partitions', 'fat32', 'fat32-write', 'ext2', 'exec', 'ext2-write', 'root', 'root-recovery')), 'incorrect hardware BME'
                if clean_shutdown:
                    if args.wayland_seat:
                        for uid in (65534, 65533):
                            if f'Wayland live keyboard, pointer and isolation passed uid={uid}' not in text:
                                raise RuntimeError(f'missing active Wayland seat coverage for UID {uid}')
                        if text.count('Wayland output lease released') != 2:
                            raise RuntimeError('missing seat logout or text VT restoration')
                        print('PASS: two isolated Wayland sessions with protected keyboard and USB mouse routing')
                    if args.wayland_output:
                        if not captured_wayland or 'Wayland output lease released' not in text:
                            raise RuntimeError('missing Wayland scanout or lease retirement')
                        capture = work / 'restored.ppm'
                        qmp_commands(qmp, [('screendump', {'filename': str(capture.resolve())})])
                        restored = capture.read_bytes().split(b'\n', 3)[3]
                        if len(set(restored)) < 3 or restored[at:at + 3] == bytes((170, 255, 85)):
                            raise RuntimeError('text VT was not restored after the Wayland lease')
                        print('PASS: text VT restored with a working shell')
                    if args.wayland_latency_trace:
                        from wayland_latency import collect_guest_frames
                        collect_guest_frames(text, args.output)
                    if args.wayland_latency and (not captured_wayland or "Wayland output lease released" not in text):
                        raise RuntimeError("latency run did not release its output")
                    if args.wayland_egl:
                        if not captured_wayland or not captured_glfw or 'Wayland output lease released' not in text:
                            raise RuntimeError('missing Wayland EGL scanout or lease retirement')
                        for marker in ('Wayland microui toolkit frame presented through EGL',
                                       'Upstream Weston SHM and EGL windows ran together',
                                       'GLFW Wayland output, EGL resize and keyboard passed',
                                       'Wayland compositor crash disconnected its client and restored the text VT'):
                            if marker not in text:
                                raise RuntimeError(f'missing Wayland client coverage: {marker}')
                        trace = (args.output / (label + '.stderr')).read_bytes()
                        if b'virtio_gpu_cmd_ctx_submit' not in trace or b'res_xfer_fromh_3d' in trace:
                            raise RuntimeError('Wayland EGL did not present entirely on the GPU')
                        print('PASS: VirGL command submission without guest pixel readback')
                    # Source builds leave unrelated buffered metadata dirty.
                    # Qualify their installed files across a normal guest shutdown.
                    qmp_commands(qmp, [('cont', {})])
                    Keyboard(qmp).type_text('/bin/shutdown\n')
                    deadline = time.monotonic() + 90
                    while time.monotonic() < deadline:
                        if qmp_commands(qmp, [('query-status', {})])[0]['status'] == 'shutdown':
                            break
                        time.sleep(.1)
                    else:
                        raise RuntimeError('native CMake guest failed to power off')
                    shutdown_log = serial.read_bytes()
                    if re.search(rb'network-srv: socket owner=\d+ protocol failure', shutdown_log):
                        raise RuntimeError('network owner failed before clean shutdown')
                    if b'filesystems frozen and clean; ACPI ' not in shutdown_log:
                        raise RuntimeError('guest omitted its clean filesystem shutdown marker')
                # Stop the emulator before independent host-side inspection.
                process.kill()
                process.wait(timeout=10)
                for n, path in enumerate(data):
                    if args.profile == 'root-recovery':
                        assert disk_digest(path) == original_hashes[n], 'recovery changed data disk'
                        continue
                    if args.profile == 'fat32-write':
                        if n:
                            assert disk_digest(path) == original_hashes[n]
                        else:
                            raw = (args.output / (label + '.fat32.raw')).resolve()
                            with path.open('rb') as disk, raw.open('wb') as volume:
                                disk.seek(2048 * 512)
                                shutil.copyfileobj(disk, volume, 1024 * 1024)
                            result = subprocess.run(['fsck.fat','-n',str(raw)],capture_output=True)
                            (args.output / (label + '.fsck.txt')).write_bytes(result.stdout + result.stderr)
                            # A mounted FAT is deliberately dirty; no allocation/namespace errors.
                            report = result.stdout.decode()
                            allowed = ('fsck.fat ', 'Dirty bit is set. Fs was not properly unmounted and some data may be corrupt.',
                                       ' Automatically removing dirty bit.', 'Leaving filesystem unchanged.')
                            assert result.returncode in (0,1) and all(not line or line.startswith(allowed) or
                                re.fullmatch(re.escape(str(raw)) + r': [0-9]+ files, [0-9]+/[0-9]+ clusters',line)
                                for line in report.splitlines()), report
                            result = subprocess.run(['mtype','-i',str(raw),'::/work/persist.txt'],capture_output=True,check=True)
                            assert result.stdout == b'persistent FAT32 bytes\n', repr(result.stdout)
                            boundary = 15 * 4096
                            expected = bytearray(boundary + 2701)
                            expected[boundary + 17] = ord('P')
                            expected[boundary + 2700] = ord('Q')
                            result = subprocess.run(['mtype', '-i', str(raw), '::/work/locked-tail'],
                                                    capture_output=True, check=True)
                            assert result.stdout == expected, 'FAT32 resized file contents differ'
                            if args.busybox_default:
                                result = subprocess.run(['mtype', '-i', str(raw), '::/busybox/moved'], capture_output=True, check=True)
                                assert result.stdout == b'alpha\ngamma\n', repr(result.stdout)
                        continue
                    if args.profile in ('ext2-write', 'root'):
                        if n == 1 and args.native_product in ('inotify', 'gvfs'):
                            raw = work / 'watch-fat.raw'
                            with path.open('rb') as source, raw.open('wb') as dest:
                                source.seek(fat32_fixture.FIRST * 512)
                                shutil.copyfileobj(source, dest)
                            subprocess.run(['fsck.fat', '-n', str(raw)], check=True)
                            assert fat32_fixture.run('mtype', '-i', str(raw), '::HELLO.TXT') == fat32_fixture.HELLO
                            continue
                        if n == 1 and args.storage_tools:
                            import storage_fixture
                            storage_fixture.verify(path, serial)
                            continue
                        if n:
                            assert disk_digest(path) == original_hashes[n]
                        else:
                            if clean_shutdown:
                                actual, clean = root_image.volume_state(path, root_image.FIRST)
                                assert actual == args.root_fs and clean, 'root still needs recovery after shutdown'
                            if clean_shutdown or (args.tvvt_native and args.root_fs == 'ext2'):
                                # Use the offset IO option only for in-place inspection.
                                raw = f'{path}?offset={root_image.FIRST}'
                            else:
                                # Crash recovery needs a private, writable image. Preserve
                                # holes in large roots and retain only diagnostic output
                                # from one-shot workloads. A failed fsbench run saves
                                # the original volume separately before cleanup.
                                transient = args.openssh_raw_port or args.tvvt_native or args.fsbench_scratch
                                raw_dir = work if transient else args.output
                                raw = (raw_dir / (label + f'.{args.root_fs}.raw')).resolve()
                                with path.open('rb') as disk, raw.open('wb') as volume:
                                    root_image.copy_sparse(disk, volume, root_image.FIRST, 0)
                            if args.mount_fs:
                                import mount_fixture
                                assert 'mount-test: shared-volume filesystems, busy refusal, readonly, scope and persistent reopen passed' in text
                                assert 'mount-test: wide GPT snapshot, partition I/O and metadata fence passed' in text
                                if args.boot_fsck:
                                    assert text.index("fsck: pass 1 checking tunix:disk0p3") < text.index("fsck: pass 2 checking")
                                    assert "fsck: LABEL=MOUNTFAT repaired" in text
                                    assert "fsck: pass 2 checking tunix:disk0p2" not in text
                                mount_fixture.verify(path, args.output, args.boot_fsck)
                            if (args.profile == 'root' and not args.openssh_raw_port and not clean_shutdown
                                    and not args.wayland_login and not args.fsbench_scratch):
                                # Keep the untouched pre-replay image for a second boot.
                                # Large root fixtures can be mostly empty. Preserve holes
                                # and publish the snapshot only after a complete copy.
                                with tempfile.TemporaryDirectory(dir=args.output) as staging:
                                    saved = Path(staging) / 'cut.img'
                                    with path.open('rb') as src, saved.open('xb') as dst:
                                        root_image.copy_sparse(src, dst, 0, 0)
                                    saved.replace(args.output / (label + '.data.img'))
                            if login:
                                assert login.done
                                if args.tvvt_capture:
                                    login.verify_screenshots(raw)
                                if args.tvvt_panel_profile and args.tvvt_key_latency:
                                    login.collect_panel_keys(raw)
                                if args.wayland_disk_driver:
                                    assert "authenticated disk image /usr/libexec/drivers/virtio-gpu-drv" in text
                                if args.wayland_second_gpu:
                                    assert "signed GPU service ready; drivers=2" in text, "second display driver never enrolled"
                                (args.output / (label + '.login.json')).write_text(json.dumps(login.report(), indent=2))
                            # A power cut can leave the newest synced bytes in JBD2.
                            # Replay only on the extracted copy. Keep the unmodified
                            # image for a second boot with Tunix's own recovery path.
                            if args.root_fs == 'ext4' and isinstance(raw, Path):
                                replay_copy(raw, args.output / (label + '.replay.txt'))
                            result = subprocess.run(['e2fsck','-fn',str(raw)],capture_output=True)
                            (args.output / (label + '.fsck.txt')).write_bytes(result.stdout + result.stderr)
                            if args.fsbench_crash:
                                # Journal replay must restore structural consistency without
                                # repairs. Only unjournaled ext2 may require a full check.
                                allowed = (0,) if args.root_fs == 'ext4' else (0, 4)
                                assert result.returncode in allowed, 'unexpected fsck inspection failure'
                                def baseline():
                                    for name in ('bench', 'bench2', 'overwrite', 'parallel1', 'parallel2'):
                                        saved = subprocess.check_output(['debugfs', '-R', 'cat /home/' + name, str(raw)], stderr=subprocess.DEVNULL)
                                        assert len(saved) == (8 if name in ('bench', 'bench2') else 2) << 20
                                        assert httpget_fixture.verify_storage_pattern(saved, name == 'overwrite')
                                baseline()
                                repair = subprocess.run(['e2fsck', '-fy', str(raw)], capture_output=True)
                                (args.output / (label + '.repair.txt')).write_bytes(repair.stdout + repair.stderr)
                                assert repair.returncode in (0, 1), 'crash recovery failed'
                                baseline()
                                checked = subprocess.run(['e2fsck', '-fn', str(raw)], capture_output=True)
                                (args.output / (label + '.repaired-fsck.txt')).write_bytes(checked.stdout + checked.stderr)
                                assert checked.returncode == 0, 'repaired filesystem inconsistent'
                            else:
                                assert result.returncode == 0, 'writable filesystem consistency failure'
                            if args.collect_profiles:
                                # The volume is clean, checked and no longer in use by the guest.
                                from pgo_guest import extract
                                if any(marker in serial.read_bytes() for marker in
                                       (b'profiling:/tmp/tunix-pgo/', b'libgcov profiling error:')):
                                    raise ValueError('GCC reported incomplete profile output, see ' + str(serial))
                                extract(raw, args.collect_profiles)
                            if args.tpkg_tools:
                                import tpkg_fixture
                                tpkg_fixture.verify(raw)
                            if args.wave7_tools:
                                import wave7_fixture
                                wave7_fixture.verify(raw)
                            if args.utilities:
                                import userland_fixture
                                userland_fixture.verify(raw)
                            result = subprocess.run(['debugfs','-R','cat /var/persist' if args.profile == 'root' else 'cat /work/persist',str(raw)],capture_output=True,check=True)
                            assert result.stdout == (b'disk root persistence\n' * args.root_count if args.profile == 'root' else b'persistent userspace bytes\n'), repr(result.stdout)
                            if args.profile == 'ext2-write':
                                assert 'inode flags, append-only I/O and immutable writer exclusion passed' in text
                                assert 'user.* binary xattrs, ACLs, descriptor rights, symlinks and orphan reads passed' in text
                                reserved = subprocess.run(
                                    ['debugfs', '-R', 'cat /work/reserved', str(raw)],
                                    capture_output=True, check=True).stdout
                                expected = bytearray(50 * 4096 - 51)
                                expected[2 * 4096 + 13] = ord('A')
                                expected[13 * 4096 + 1024] = ord('Y')
                                assert reserved == expected, 'reserved file contents or size differ'
                                if args.root_fs == 'ext4':
                                    mode = args.ext4_data or 'ordered'
                                    assert f'ext4-test: effective data={mode}' in text
                                    assert 'ext4 keep-size, mapped hole punch and zero-range passed' in text
                                    assert 'file fault windows, COW, protections, dirty pressure' in text
                                    assert 'per-inode data journal, policy transitions' in text
                                    mixed = bytearray(b'a' * (65 * 4096 - 23))
                                    mixed[3], mixed[-1] = ord('3'), ord('z')
                                    mixed[57::4096] = b'm' * 65
                                    mixed[4095:4098] = b'end'
                                    for kind, expected in [('log', mixed), ('home', b'F' * len(mixed))]:
                                        path = '/work/mixed-' + kind
                                        assert subprocess.check_output(
                                            ['debugfs', '-R', 'cat ' + path, str(raw)]) == expected, path
                                    changed = subprocess.check_output(
                                        ['debugfs', '-R', 'cat /work/changed', str(raw)])
                                    expected = bytearray(b'a' * 7 + b'b' * (65536 - 13) + b'a' * 6)
                                    expected[35::4096] = b'c' * 16
                                    expected[4095] = ord('d')
                                    expected[4096 + 43::4096] = b'e' * 15
                                    expected[32767:32769] = b'fg'
                                    expected[-1] = ord('h')
                                    expected[36::4096] = b'i' * 16
                                    expected[4096 + 44::4096] = b'j' * 15
                                    assert changed == expected, 'stale buffered or mapped journal snapshot'
                                    mapped = subprocess.check_output(
                                        ['debugfs', '-R', 'cat /work/mapped-sync', str(raw)])
                                    assert mapped == bytes(4103) + b'M' + bytes(12288 - 4104), (
                                        'MS_SYNC lost a sparse file allocation')
                                    verify_extents(raw, text, args.ext2_block_bytes)
                            if args.shell:
                                result = subprocess.run(['debugfs', '-R', 'cat ' + destination, str(raw)],
                                                        capture_output=True, check=True)
                                assert result.stdout == b'shellroot\n', repr(result.stdout)
                                if args.account_exec:
                                    from account_fixture import verify_audit
                                    verify_audit(raw)
                                if args.fsbench:
                                    import storage_workload
                                    storage_workload.verify_files(
                                        raw, '/home', args.fsbench_large, args.fsbench_profile,
                                        args.fsbench_streams, args.fsbench_mixed)
                                    print('PASS: fsbench exact persisted bytes')
                                if args.httpget:
                                    import httpget_fixture
                                    files = [('fetched.iso', httpget_fixture.PAYLOAD), ('chunked', httpget_fixture.CHUNKED)]
                                    if args.scheduler_probe:
                                        files.append(('scheduler.iso', httpget_fixture.PAYLOAD))
                                    for file, expected in files:
                                        saved = subprocess.run(['debugfs', '-R', 'cat /home/' + file, str(raw)], capture_output=True, check=True).stdout
                                        assert saved == expected, 'HTTP persistent payload mismatch: ' + file
                                    print('PASS: native httpget binary/chunked downloads persisted, truncated response preserved previous file')
                        continue
                    if args.linux_qualifier and n == 1:
                        from lx.tunix_fixture import verify_work
                        verify_work(path)
                        continue
                    if args.profile in ('fat32', 'ext2', 'exec'):
                        assert disk_digest(path) == original_hashes[n], 'filesystem read changed disk'
                        continue
                    if args.profile == 'partitions':
                        assert path.read_bytes() == partition_fixture.image(gpt=(n == 0), tail_sectors=1), 'partition test changed disk'
                        continue
                    with path.open('rb') as f:
                        expected = bytes((i * 17 + n * 31) & 255 for i in range(65536))
                        assert f.read(65536) == expected, 'input disk region changed'
                        if (args.profile == 'normal' and not args.production) or (args.profile == 'flush-error' and n == 0):
                            expected = bytes((0xa5 ^ i ^ n) & 255 for i in range(65536))
                            assert f.read(65536) == expected, 'persisted disk content mismatch'
                        elif args.profile == 'iommu-fault' and n == 0:
                            f.read(65536)  # Device may write partial/poisoned data before containment.
                        assert not any(f.read()), 'write escaped requested extent'
                (args.output / (label + '.hashes.json')).write_text(json.dumps({
                    'kernel_image': disk_digest(args.disk),
                    'executables': executable_hashes,
                    'data_before': original_hashes,
                    'data': [disk_digest(path) for path in data]}, indent=2))
                if args.profile == 'normal' and not args.production:
                    trace = (args.output / (label + '.trace')).read_text()
                    assert trace.count('cmd 0xea') >= 2, 'ATA FLUSH CACHE EXT not observed'
                if args.tpkg_tools:
                    # Ext4 must replay on the unaltered crash disk inside Tunix.
                    # Only the legacy ext2 fixture repairs its reboot copy here.
                    if args.root_fs == 'ext2':
                        tpkg_fixture.check_before_reboot(
                            raw, data[0], args.output / (label + '.wal-reboot.fsck.txt'))
                    tpkg_fixture.reboot(command, qmp, qtest, serial, args.nic)
                    with tempfile.TemporaryDirectory(prefix='tpkg-reboot-') as recovered:
                        root = Path(recovered) / 'root.raw'
                        with data[0].open('rb') as source, root.open('wb') as target:
                            root_image.copy_sparse(source, target, root_image.FIRST, 0)
                        if args.root_fs == 'ext4':
                            replay_copy(root, args.output / (label + '.wal-reboot.replay.txt'))
                            subprocess.run(['e2fsck', '-fn', root], check=True, capture_output=True)
                        tpkg_fixture.verify(root, checkpointed=True)
                if args.production:
                    detail = 'production driver and keyboard startup; disks unchanged'
                elif clean_shutdown:
                    if args.linux_render:
                        guest_log = serial.read_bytes()
                        if any(marker not in guest_log for marker in
                               (b'Linux EGL: GLES renderer: virgl', b'Linux EGL: GL renderer: virgl',
                                b'Linux EGL: texture, blend and readback passed',
                                b'Linux Wayland EGL: resized frame visible')):
                            raise RuntimeError('missing Linux ABI VirGL readback')
                    if args.mesa_virgl:
                        guest_log = serial.read_bytes()
                        if not captured_egl:
                            raise RuntimeError('missing accelerated EGL screen capture')
                        if b'GLES renderer: virgl' not in guest_log or b'GL renderer: virgl' not in guest_log:
                            raise RuntimeError('Mesa qualification did not use VirGL')
                    detail = args.native_product + ' qualification, clean shutdown and independent e2fsck'
                elif args.profile in ('ext2-write','root'):
                    detail = ('unsynced VM stop, synchronized baseline intact before/after fsck repair'
                              if args.fsbench_crash else
                              'userspace mutations, abrupt VM stop, persistent bytes and clean e2fsck')
                elif args.profile == 'exec':
                    detail = 'disk-only static/dynamic execution, image lifetimes and unchanged disk hashes'
                    if args.linux_qualifier:
                        from lx.tunix_fixture import verify_run
                        verify_run(args.linux_qualifier.parent, serial, wait if args.linux_benchmark else None)
                        detail = ('native disk execution, confined Linux glibc worker, CPython, '
                                  'services, unchanged runtime and verified workspace writes')
                elif args.profile == 'fat32-write':
                    detail = 'writable FAT32, independent fsck/mtools and persistent bytes'
                elif args.profile in ('fat32', 'ext2'):
                    detail = 'userspace filesystem reads, VFS lifetime and unchanged disk hashes'
                elif args.profile == 'partitions':
                    detail = 'GPT/MBR discovery and cached partition reads; disks unchanged'
                elif args.profile == 'group-denied':
                    detail = 'whole-group refusal with host-verified BME=0'
                elif args.profile == 'normal':
                    detail = 'real DMA/IRQ, FIFO flush and host-verified persistent bytes'
                else:
                    detail = 'failure containment, retained backing and OS progress'
                print(f'PASS: {args.transport.upper()} {label} {detail}')
            except Exception:
                if args.fsbench and data:
                    # Freeze the evidence before TemporaryDirectory removes
                    # the raw image. Keep the untouched journal for replay.
                    if process.poll() is None:
                        process.kill()
                        process.wait(timeout=10)
                    with tempfile.TemporaryDirectory(dir=args.output) as staging:
                        saved = Path(staging) / 'failed.raw'
                        with data[0].open('rb') as src, saved.open('xb') as dst:
                            root_image.copy_sparse(src, dst, root_image.FIRST, 0)
                        saved.replace(args.output / f'{label}.failed.{args.root_fs}')
                if args.native_product:
                    process.terminate()
                    process.wait(timeout=10)
                    # Preserve one scratch filesystem for inspecting config.sh,
                    # generated Makefiles and the precise failed compile.
                    subprocess.run(['dd', 'if=' + str(data[0]),
                                    'of=' + str(args.output / f'native-build-failure.{args.root_fs}'),
                                    'bs=1M', 'skip=1', 'conv=sparse', 'status=none'], check=True)
                raise
            finally:
                if process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--disk', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--multi-controller', action='store_true', help='place each data disk on an independent AHCI controller')
    parser.add_argument('--transport', choices=('ahci', 'nvme'), default='ahci')
    parser.add_argument('--vendor', choices=['amd', 'intel'], default='amd')
    parser.add_argument('--executables', type=Path)
    parser.add_argument('--linux-benchmark', action='store_true', help='pin and verify Linux ABI timing runs')
    parser.add_argument('--linux-qualifier', type=Path, help='preflight and require Linux worker tests')
    parser.add_argument('--root-source', type=Path)
    parser.add_argument('--collect-profiles', type=Path, help='extract GCC training data after clean shutdown')
    parser.add_argument('--mount-fs', action='store_true')
    parser.add_argument('--boot-fsck', action='store_true', help='Dirty the mount fixture and exercise embedded checkers')
    parser.add_argument('--user-service', action='store_true')
    parser.add_argument('--login-fixture', action='store_true')
    parser.add_argument('--account-exec', action='store_true')
    parser.add_argument('--wayland-greeter', action='store_true')
    parser.add_argument('--tvvt-apps', action='store_true')
    parser.add_argument('--tvvt-bus', action='store_true')
    parser.add_argument('--wayland-login', action='store_true')
    parser.add_argument('--wayland-second-gpu', action='store_true')
    parser.add_argument('--wayland-disk-driver', action='store_true')
    parser.add_argument('--tvvt-native', choices=('pixman', 'egl'))
    parser.add_argument('--tvvt-native-panel', choices=('none', 'gtk', 'waybar', 'quickshell'), default='none')
    parser.add_argument('--tvvt-suite', choices=('accounts', 'settings', 'settings-demo', 'layout', 'display', 'firefox',
                                                  'firefox-live', 'firefox-audio', 'sound', 'supertuxkart',
                                                  'xwayland', 'xwayland-benchmark', 'files', 'files-benchmark', 'launcher',
                                                  'launcher-benchmark', 'platform-benchmark'))
    parser.add_argument('--tvvt-guard', action='store_true')
    parser.add_argument('--tvvt-capture', action='store_true')
    parser.add_argument('--tvvt-extended', action='store_true')
    parser.add_argument('--tvvt-hotplug', action='store_true')
    parser.add_argument('--tvvt-force-compose', action='store_true')
    parser.add_argument('--tvvt-panel-profile', type=int, nargs='?', const=4, metavar='SECONDS',
                        help='sample panel idle counters before input (default 4 seconds)')
    parser.add_argument('--tvvt-native-latency', action='store_true')
    parser.add_argument('--tvvt-interactive-samples', type=int, default=0,
                        help='run desktop GUI and terminal latency cases with and without CPU load')
    parser.add_argument('--tvvt-w9-load', choices=('idle', 'cpu', 'io', 'gpu', 'render', 'glmark'),
                        action='append', default=[])
    parser.add_argument('--tvvt-w9-trace', action='store_true')
    parser.add_argument('--tvvt-w9-animation', type=int, default=0)
    parser.add_argument('--tvvt-w9-scale', type=int, default=100, choices=(100, 125, 150, 175, 200, 250))
    parser.add_argument('--tvvt-w9-size', metavar='WIDTHxHEIGHT')
    parser.add_argument('--tvvt-profile-trace', action='store_true')
    parser.add_argument('--tvvt-geany', choices=('idle', 'compile', 'compile-1', 'compile-8', 'compile-32', 'glmark'))
    parser.add_argument('--tvvt-doom', choices=('idle', 'cpu'))
    parser.add_argument('--tvvt-game', type=int, choices=(0, 60, 120))
    parser.add_argument('--tvvt-game-delay', action='store_true')
    parser.add_argument('--tvvt-sync-present', action='store_true')
    parser.add_argument('--tvvt-key-pointer', action='store_true')
    parser.add_argument('--tvvt-key-flush', action='store_true')
    parser.add_argument('--tvvt-key-latency', choices=('paced', 'burst'),
                        help='measure PS/2 driver entry to Wayland callback without redraws')
    parser.add_argument('--key-seed', type=int, default=1)
    parser.add_argument('--root-fs', choices=root_image.FILESYSTEM_FEATURES)
    parser.add_argument('--root-options', default=None)
    parser.add_argument('--root-pass', type=int, choices=(0, 1), default=1)
    parser.add_argument('--root-count', type=int, default=1)
    parser.add_argument('--slow-flush', action='store_true',
                        help='delay the first successful AHCI flush beyond the write deadline')
    parser.add_argument('--profile', choices=['normal', 'io-error', 'timeout', 'iommu-fault', 'requester-fault', 'flush-error', 'group-denied', 'partitions', 'fat32', 'fat32-write', 'ext2', 'exec', 'ext2-write', 'root', 'root-recovery'], default='normal')
    parser.add_argument('--shell', action='store_true')
    parser.add_argument('--network-recovery', action='store_true')
    def runtime_setting(value):
        import re
        if not re.fullmatch(r'(?:vm|fs|kern[.]sched|net)[.][a-z_][a-z0-9_]*(?:[.][a-z_][a-z0-9_]*)*=[0-9]+', value):
            raise argparse.ArgumentTypeError('expected native setting=unsigned-decimal')
        return value
    parser.add_argument('--sysctl', action='append', type=runtime_setting, default=[])
    def cpu_list(value):
        try:
            result = [int(n) for n in value.split(',')]
        except ValueError:
            raise argparse.ArgumentTypeError('expected comma-separated CPU numbers')
        if not result or min(result) < 0 or len(set(result)) != len(result):
            raise argparse.ArgumentTypeError('expected distinct nonnegative CPU numbers')
        return result
    parser.add_argument('--vcpu-pins', type=cpu_list, default=[1, 2])
    parser.add_argument('--helper-cpus', type=cpu_list, default=[0, 8, 16, 24])
    parser.add_argument('--preallocate-memory', action='store_true',
                        help='Populate guest RAM before measurement to separate host demand faults')
    parser.add_argument('--volume-mib', type=int, default=0, metavar='MiB',
                        help='Minimum disposable fsbench filesystem size, independent of workload')
    parser.add_argument('--fsbench-streams', type=int, default=0,
                        help='Barrier-started streams sharing --fsbench-large total MiB')
    parser.add_argument('--fsbench', action='store_true')
    parser.add_argument('--fsbench-scratch', action='store_true',
                        help='Keep logs but discard successful disposable fsbench images')
    parser.add_argument('--fsbench-profile', action='store_true')
    parser.add_argument('--fsbench-sync4k', action='store_true',
                        help='fdatasync each 4 KiB append in parallel storage benchmarks')
    parser.add_argument('--fsbench-mixed', action='store_true')
    parser.add_argument('--fsbench-crash', action='store_true', help='Abrupt stop after unsynced writes; verify synchronized baseline and fsck repair')
    parser.add_argument('--fsbench-large', type=int, default=0, metavar='MiB')
    parser.add_argument('--dg-run', action='store_true')
    parser.add_argument('--native-product', choices=('perl', 'libtool', 'cmake', 'cmake-matrix', 'vm', 'vm-fragment', 'platform', 'cache-scale', 'lx-packages', 'fonts', 'gvfs', 'userfs', 'inotify', 'driver-sdk', 'rust', 'llvm', 'secure-dns', 'cargo-http2', 'firefox', 'pgo', 'mesa', 'virgl-cts', 'wayland-wire', 'wayland-scene', 'wlroots', 'xwayland', 'tvvt-desktop', 'tvvt-upgrade', *QT_PRODUCTS))
    parser.add_argument('--wayland-output', action='store_true')
    parser.add_argument('--wayland-seat', action='store_true')
    parser.add_argument('--wayland-latency-trace', action='store_true')
    parser.add_argument('--wayland-latency', action='store_true')
    parser.add_argument('--wayland-egl', action='store_true')
    mesa = parser.add_mutually_exclusive_group()
    mesa.add_argument('--mesa-virgl', action='store_true')
    mesa.add_argument('--mesa-linear', action='store_true')
    parser.add_argument('--linux-render', action='store_true')
    parser.add_argument('--maintainer-tools', action='store_true')
    parser.add_argument('--compiler-install', action='store_true')
    parser.add_argument('--rebuilt-ed', action='store_true')
    parser.add_argument('--native-build', action='store_true')
    parser.add_argument('--toolchain-probes', action='store_true')
    parser.add_argument('--htop', action='store_true')
    parser.add_argument('--wave7-tools', action='store_true')
    parser.add_argument('--storage-tools', action='store_true')
    parser.add_argument('--tpkg-tools', action='store_true')
    parser.add_argument('--openssh-raw-port', type=int)
    parser.add_argument('--ssh-forward', type=int)
    parser.add_argument('--openssh-key', type=Path)
    parser.add_argument('--openssh', action='store_true')
    parser.add_argument('--https-tools', action='store_true')
    parser.add_argument('--https-internet', action='store_true')
    parser.add_argument('--https-benchmark', action='store_true')
    parser.add_argument('--scheduler-no-trace', action='store_true')
    parser.add_argument('--scheduler-keys', action='store_true')
    parser.add_argument('--scheduler-placement', action='store_true')
    parser.add_argument('--scheduler-probe', type=Path)
    parser.add_argument('--https-port', type=int, default=0)
    parser.add_argument('--https-h2-port', type=int, default=0)
    parser.add_argument('--https-http-port', type=int, default=0)
    parser.add_argument('--sntp', action='store_true')
    parser.add_argument('--app-bench',
                        choices=('openssl', 'coremark', 'c-ray', '7zip', 'stockfish', 'interbench'),
                        action='append')
    parser.add_argument('--app-bench-samples', type=int, default=1)
    parser.add_argument('--app-bench-workers', type=cpu_list, default=[1, 2])
    parser.add_argument('--app-bench-topology')
    parser.add_argument('--daemons', action='store_true')
    parser.add_argument('--dbus', action='store_true')
    parser.add_argument('--dbus-sweep', action='store_true')
    parser.add_argument('--dbus-benchmark', action='store_true')
    parser.add_argument('--unix-socket-probe', type=Path)
    parser.add_argument('--unix-socket-benchmark', action='store_true')
    parser.add_argument('--httpget', action='store_true')
    parser.add_argument('--httpget-ipv6', action='store_true', help='IPv6 SLAAC and HTTP through the NAT backend')
    parser.add_argument('--dhcp', action='store_true', help='Acquire, renew and release the QEMU NAT lease')
    parser.add_argument('--dhcp-peer', action='store_true', help='Isolated short lease, DNS and expiry fixture')
    parser.add_argument('--httpget-nic', choices=('e1000e', 'virtio'), default='e1000e')
    parser.add_argument('--httpget-size-mib', type=int, default=8, choices=range(1, 257))
    parser.add_argument('--httpget-owner-profile', action='store_true', help='Collect opt-in network owner counters')
    parser.add_argument('--httpget-capture', action=argparse.BooleanOptionalAction,
                        help='Capture NIC packets (default on for --httpget-profile)')
    parser.add_argument('--httpget-passes', type=int, default=2,
                        help='Timed discard, file and buffered-file repetitions')
    parser.add_argument('--httpget-profile', '--io-profile', action='store_true', help='9950X pinned diagnostic comparison')
    parser.add_argument('--shell-kind', choices=('bash', 'busybox'), default='bash')
    parser.add_argument('--build-cpus', type=int, default=2, choices=range(2, 33))
    parser.add_argument('--memory-mib', type=int, default=GUEST_MEMORY_MIB, choices=range(128, 65537))
    parser.add_argument('--sdk-pressure', action='store_true')
    parser.add_argument('--coreutils', action='store_true', help='run the packaged native coreutils suite')
    parser.add_argument('--utilities', action='store_true', help='run packaged archive/codec/text utilities')
    parser.add_argument('--sdk-smoke', action='store_true')
    parser.add_argument('--vim', action='store_true', help='run native Vim edit/display/job fixtures')
    parser.add_argument('--pipe-benchmark', action='store_true')
    parser.add_argument('--bash-tools', action='store_true', help='exercise packaged Bash and its interactive terminal')
    parser.add_argument('--terminal-tools', action='store_true', help='run native curses/Readline/bc/zsh keyboard fixtures')
    parser.add_argument('--utilities-benchmark', action='store_true', help='matched codec and process-timer fixture with verified vCPU placement')
    parser.add_argument('--sdk-benchmark', action='store_true',
                        help='time repeated native dynamic execs with verified vCPU placement')
    parser.add_argument('--busybox-default', action='store_true', help='default sh prompt on a FAT32 data fixture')
    parser.add_argument('--busybox-input', action='store_true')
    parser.add_argument('--one-disk', action='store_true')
    parser.add_argument('--compatibility', action='store_true', help='require signed compatibility/provider and shared-filesystem tests')
    parser.add_argument('--ext2-block-bytes', type=int, choices=[1024, 2048, 4096], default=1024)
    parser.add_argument('--ext4-data', choices=['ordered', 'journal', 'writeback'],
                        help='set on-disk data mode in ext4 mutation fixtures')
    parser.add_argument('--ext2-indexed', action='store_true', help='exercise dir_index and resize_inode fixtures')
    parser.add_argument('--driver-refusal', type=int, help='expected disk NIC admission errno')
    parser.add_argument('--nic', action='store_true')
    parser.add_argument('--production', action='store_true')
    uefi.arguments(parser)
    args = parser.parse_args()
    # Synthetic ext2 format fixtures keep their own selection. For a supplied
    # root choose the offline replay procedure from the actual image, even
    # when the build default has changed since its creation.
    if args.profile == 'root' and args.root_source:
        filesystem, _ = root_image.volume_state(args.root_source, root_image.FIRST)
        if args.root_fs and args.root_fs != filesystem:
            parser.error('--root-fs differs from the supplied root image')
        args.root_fs = filesystem
    elif not args.root_fs:
        args.root_fs = root_image.DEFAULT_FILESYSTEM if args.profile == 'root' else 'ext2'
    if args.tvvt_panel_profile is not None:
        if not args.tvvt_interactive_samples:
            parser.error('--tvvt-panel-profile requires an interactive benchmark')
        # libwayland's event timer takes a signed int number of milliseconds.
        if not 1 <= args.tvvt_panel_profile <= 2147483647 // 1000:
            parser.error('panel idle duration must fit a positive signed 32-bit millisecond timer')
    if args.tvvt_native_latency and args.tvvt_native != 'egl' and not args.tvvt_interactive_samples:
        parser.error('the native TVVT latency fixture requires --tvvt-native egl')
    if args.tvvt_interactive_samples and (args.tvvt_interactive_samples < 1 or
            not args.tvvt_native or not args.tvvt_native_latency or args.tvvt_native_panel not in ('waybar', 'quickshell')):
        parser.error('--tvvt-interactive-samples requires a positive count, native latency and a production panel')
    if args.tvvt_w9_load and (not args.tvvt_interactive_samples or
            len(args.tvvt_w9_load) != len(set(args.tvvt_w9_load)) or
            (set(args.tvvt_w9_load) & {'gpu', 'render', 'glmark'} and args.tvvt_native != 'egl')):
        parser.error('select distinct W9 load cases with native latency and VirGL for GPU load')
    if 'glmark' in args.tvvt_w9_load and not args.tvvt_key_latency:
        parser.error('the glmark load requires the key latency profile')
    if args.tvvt_w9_size is not None:
        if not re.fullmatch(r'[1-9][0-9]*x[1-9][0-9]*', args.tvvt_w9_size):
            parser.error('W9 output size must be WIDTHxHEIGHT')
        args.tvvt_w9_size = tuple(map(int, args.tvvt_w9_size.split('x')))
    if (args.tvvt_w9_scale != 100 or args.tvvt_w9_size) and (
            not args.tvvt_interactive_samples or args.tvvt_native_panel != 'quickshell' or
            args.tvvt_extended or args.tvvt_panel_profile or args.tvvt_game is not None or args.tvvt_geany or
            args.tvvt_doom or args.tvvt_key_latency or 'render' in args.tvvt_w9_load):
        parser.error('scaled replay requires the Quickshell GUI and terminal benchmark without fixed pointer targets')
    if args.tvvt_force_compose and not (args.tvvt_native == 'egl' and args.tvvt_w9_animation):
        parser.error('the composition comparison needs an EGL animation')
    if args.tvvt_sync_present and not args.tvvt_native:
        parser.error('synchronous presentation requires the native desktop')
    if args.tvvt_w9_trace and not args.tvvt_w9_load:
        parser.error('W9 trace requires a selected workload')
    if args.tvvt_profile_trace and (not args.tvvt_w9_load or not args.tvvt_native_latency or
            args.tvvt_key_latency or args.tvvt_w9_trace or args.tvvt_game is not None or args.tvvt_geany):
        parser.error('profiling overhead uses the ordinary pixel latency workload')
    if args.tvvt_geany and (args.tvvt_w9_load != ['idle'] or args.tvvt_native != 'egl' or
            args.tvvt_game is not None or args.tvvt_key_latency or not args.tvvt_native_latency):
        parser.error('Geany replay needs its own native EGL latency profile')
    if args.tvvt_doom and (args.tvvt_w9_load != [args.tvvt_doom] or
            not args.tvvt_interactive_samples or args.tvvt_geany or args.tvvt_game is not None or
            args.tvvt_key_latency or args.tvvt_native != 'egl'):
        parser.error('Doom needs a dedicated native EGL idle or CPU-load run')
    if args.tvvt_game_delay and args.tvvt_game is None:
        parser.error('frame delay requires the game fixture')
    if args.tvvt_game is not None and (args.tvvt_w9_load != ['idle'] or
            args.tvvt_native != 'egl' or args.tvvt_key_latency or not args.tvvt_native_latency):
        parser.error('game fixture needs native EGL latency with idle load selection')
    if args.tvvt_key_pointer and not args.tvvt_key_latency:
        parser.error('mixed pointer traffic requires keyboard latency')
    if args.tvvt_key_flush and not (args.tvvt_key_latency and args.tvvt_w9_trace):
        parser.error('key flush experiment requires the keyboard trace')
    if args.tvvt_key_latency and (not args.tvvt_w9_load or not args.tvvt_interactive_samples or
            args.tvvt_w9_animation):
        parser.error('key latency requires W9 load selection without animation')
    if args.tvvt_w9_animation and (args.tvvt_w9_animation < 1 or
            not args.tvvt_w9_load or args.tvvt_native != 'egl'):
        parser.error('W9 animation requires VirGL, a selected load case, and a positive frame count')
    if args.multi_controller and (args.profile not in ("normal", "io-error") or args.transport != "ahci" or args.one_disk):
        parser.error("two-controller coverage requires the two-disk AHCI normal or io-error fixture")
    if args.app_bench and not (args.profile == 'root' and args.shell and args.root_source):
        parser.error('--app-bench requires a root image and its shell')
    if args.app_bench and args.app_bench_samples < 1:
        parser.error('--app-bench-samples must be positive')
    topology_benchmark = (args.tvvt_native_latency
                          or args.sdk_benchmark and args.native_product in SDK_TOPOLOGY
                          or args.tvvt_suite in ('platform-benchmark', 'xwayland-benchmark'))
    if topology_benchmark:
        args.build_cpus = len(args.vcpu_pins)
    if args.collect_profiles and not (args.profile == 'root' and args.native_product and args.one_disk):
        parser.error('profile collection requires a single disposable native root')
    if args.build_cpus != 2 and not (topology_benchmark or args.native_build or args.native_product in ('rust', 'llvm', 'secure-dns', 'cargo-http2', 'firefox', 'driver-sdk', 'pgo') or args.app_bench or args.scheduler_probe or args.sdk_pressure or args.fsbench):
        parser.error('custom CPU counts require a native build, benchmark, scheduler probe or pressure fixture')
    if sum((args.sdk_pressure, args.sdk_benchmark, args.coreutils, args.utilities, args.utilities_benchmark, args.terminal_tools, args.bash_tools, args.vim)) > 1:
        parser.error('pressure, startup benchmarking, coreutils and utilities use separate fixtures')
    args.sdk_smoke = args.sdk_smoke or args.sdk_benchmark or args.sdk_pressure or args.coreutils or args.utilities or args.utilities_benchmark or args.terminal_tools or args.bash_tools or args.vim or args.htop or args.wave7_tools or args.storage_tools or args.tpkg_tools
    if args.httpget_capture is None:
        args.httpget_capture = args.httpget_profile
    if args.httpget_passes < 1:
        parser.error('--httpget-passes must be positive')
    if args.httpget_owner_profile and not (args.httpget and args.httpget_profile):
        parser.error('--httpget-owner-profile requires --httpget and --httpget-profile')
    if args.app_bench and (len(args.vcpu_pins) != args.build_cpus
                           or not 1 <= min(args.app_bench_workers) <= max(args.app_bench_workers) <= args.build_cpus):
        parser.error('application benchmark worker counts and pins must fit the guest CPUs')
    if args.scheduler_probe and (args.build_cpus not in (2, 4) or len(args.vcpu_pins) != args.build_cpus):
        parser.error('scheduler probe requires two or four matching vCPU pins')
    if args.fsbench and len(args.vcpu_pins) != args.build_cpus:
        parser.error('storage benchmark needs one pin per vCPU')
    if not (topology_benchmark or args.app_bench or args.scheduler_probe or args.fsbench) and len(args.vcpu_pins) != 2:
        parser.error('this fixture requires exactly two vCPU pins')
    if args.volume_mib < 0 or args.volume_mib and (
            not args.fsbench or args.profile != 'root' or args.root_source):
        parser.error('--volume-mib requires a generated fsbench root and a nonnegative size')
    if args.fsbench_scratch and not args.fsbench:
        parser.error('--fsbench-scratch requires --fsbench')
    if args.fsbench_large < 0:
        parser.error('--fsbench-large cannot be negative')
    if args.fsbench_sync4k and not args.fsbench_streams:
        parser.error('sync4k requires --fsbench-streams')
    if args.fsbench_mixed and not (
            args.fsbench and args.shell and args.shell_kind == 'busybox' and args.profile == 'root'
            and args.httpget_profile and args.fsbench_large and not args.fsbench_crash
            and not args.fsbench_profile and not args.fsbench_streams and not args.root_source):
        parser.error('mixed requires --io-profile and a separate positive --fsbench-large workload')
    if args.fsbench_streams:
        if not (args.fsbench and args.shell and args.shell_kind == 'busybox' and
                args.profile == 'root' and args.httpget_profile and
                args.fsbench_large >= args.fsbench_streams > 0 and
                args.fsbench_large % args.fsbench_streams == 0):
            parser.error('streams require root BusyBox fsbench, --io-profile and divisible total MiB')
        if args.fsbench_profile or args.fsbench_crash:
            parser.error('streams cannot use sequential phase banks or crash mode')
    if args.fsbench_crash and not (args.fsbench and args.shell and args.shell_kind == 'busybox' and args.profile == 'root'):
        parser.error('--fsbench-crash requires the root BusyBox fsbench fixture')
    if args.profile == 'exec' and not args.executables:
        parser.error('exec requires --executables')
    if args.linux_benchmark and not args.linux_qualifier:
        parser.error('--linux-benchmark requires --linux-qualifier')
    if args.linux_qualifier and args.profile != 'exec':
        parser.error('--linux-qualifier requires --profile exec')
    if args.slow_flush and (args.profile != 'normal' or args.production):
        parser.error('--slow-flush requires the normal AHCI self-test')
    if args.production and args.profile != 'normal':
        parser.error('--production requires --profile normal')
    if args.busybox_default and args.profile != 'fat32-write':
        parser.error('--busybox-default requires fat32-write')
    if (args.shell or args.one_disk or args.busybox_input) and args.profile != 'root':
        parser.error('--shell/--one-disk require root profile')
    if args.transport == 'nvme' and args.profile not in ('fat32', 'fat32-write', 'ext2', 'ext2-write', 'exec', 'root', 'root-recovery'):
        parser.error('NVMe reuse is limited to transport-independent filesystem fixtures')
    if args.dhcp_peer and (args.httpget or not args.nic or not args.shell or
                           args.shell_kind != 'busybox'):
        parser.error('--dhcp-peer requires a dedicated --nic --shell --shell-kind busybox run')
    if args.dhcp and not args.httpget:
        parser.error('--dhcp requires --httpget')
    if args.sntp and args.httpget:
        parser.error('--sntp and --httpget are separate network fixtures')
    if args.unix_socket_probe and not (args.profile == 'root' and args.shell and
                                       args.shell_kind == 'busybox' and not args.root_source):
        parser.error('--unix-socket-probe requires a generated BusyBox root')
    if args.dbus_benchmark and (not args.dbus or len(args.vcpu_pins) != args.build_cpus):
        parser.error('D-Bus timing requires a D-Bus guest and one pin per vCPU')
    if args.unix_socket_benchmark and not args.unix_socket_probe:
        parser.error('--unix-socket-benchmark requires --unix-socket-probe')
    if args.httpget_ipv6 and not args.httpget:
        parser.error('--httpget-ipv6 requires --httpget')
    if args.httpget:
        if not (args.nic and args.shell and args.shell_kind == "busybox"):
            parser.error("--httpget requires --nic --shell --shell-kind busybox")
        import httpget_fixture
        httpget_fixture.PAYLOAD = bytes(range(256)) * (args.httpget_size_mib * 4096)
        with httpget_fixture.server(args.httpget_ipv6) as args.http_port:
            run(args)
    elif args.sntp:
        if not (args.nic and args.shell and args.shell_kind == 'busybox'):
            parser.error('--sntp requires --nic --shell --shell-kind busybox')
        import sntp_fixture
        with sntp_fixture.server() as ipv4, sntp_fixture.server(ipv6=True) as ipv6:
            args.sntp_ports = ipv4, ipv6
            run(args)
    else:
        run(args)
