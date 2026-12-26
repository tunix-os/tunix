# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Preflight the Linux disk fixture. This never executes the foreign images."""

import hashlib
import json
import io
import os
import tarfile
import re
from pathlib import Path
import shutil
import tempfile
import subprocess

from .runtime import PREFIX, image_record, verify
from .archives import digest as digest_file, pinned


def capture_scanout(work):
    """Look for the actual resized Linux client on the native VirGL output."""
    png = work / "linux-wayland.png"
    subprocess.run(
        ["vncdo", "-t", "10", "--nocursor", "-s", str(work / "graphics.sock"), "capture", str(png)],
        check=True,
    )
    ppm = subprocess.check_output(["convert", str(png), "-depth", "8", "ppm:-"])
    magic, size, maximum, pixels = ppm.split(b"\n", 3)
    width, height = map(int, size.split())
    if magic != b"P6" or maximum != b"255" or len(pixels) != width * height * 3:
        raise RuntimeError("invalid Linux Wayland EGL capture")
    # Discover the window position. The compositor controls placement.
    row = bytes((0, 0, 255)) * 112 + bytes((0, 255, 0)) * 112
    position = pixels.find(row)
    if (
        position < 0
        or position % 3
        or (position // 3) % width + 224 > width
        or any(not pixels.startswith(row, position + line * width * 3) for line in range(144))
    ):
        raise RuntimeError("missing 224x144 blue and green window on the VirGL scanout")
    print("PASS: Linux client EGL resize, Wayland presentation and VirGL scanout")


def cpython_tests(downloads, root):
    """Only the regression VM gets upstream CPython test sources."""
    name = "Python-3.13.7.tar.xz"
    data = pinned(
        downloads / name,
        f"https://www.python.org/ftp/python/3.13.7/{name}",
        "5462f9099dfd30e238def83c71d91897d8caa5ff6ebc7a50f14d4802cdaaa79a",
    )
    prefix = "Python-3.13.7/Lib/test/"
    suites = (
        "contextlib",
        "fcntl",
        "fork1",
        "mmap",
        "selectors",
        "tempfile",
        "bisect",
        "epoll",
        "heapq",
        "poll",
        "queue",
        "sched",
        "struct",
        "zlib",
    )
    names = {
        "__init__.py",
        "fork_wait.py",
        "tf_inherit_check.py",
        *(f"test_{suite}.py" for suite in suites),
    }
    destination = root / "usr/lib/python3.13/test"
    with tarfile.open(fileobj=io.BytesIO(data), mode="r:xz") as archive:
        for member in archive:
            if not member.isfile() or not member.name.startswith(prefix):
                continue
            relative = member.name[len(prefix) :]
            if relative not in names and not (
                relative.startswith(("support/", "libregrtest/")) and relative.endswith(".py")
            ):
                continue
            path = destination / relative
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(archive.extractfile(member).read())
        (destination / "LICENSE").write_bytes(archive.extractfile("Python-3.13.7/LICENSE").read())
    # test_contextlib uses these as chdir targets. No tests need their contents.
    for directory in ("archivetestdata", "data"):
        (destination / directory).mkdir(exist_ok=True)
    (root / "regressions").write_text(" ".join(suites))


def install_runtime(source, root):
    runtime = verify(source)
    install = root / 'linux-root'
    shutil.copytree(source, install, symlinks=True)
    # Use a real, pure wheel for the offline pip install. No dependency on
    # host caches, a package index in the guest, or any executable grants.
    url = 'https://files.pythonhosted.org/packages/20/12/38679034af332785aac8774540895e234f4d07f7545804097de4b666afd8/packaging-25.0-py3-none-any.whl'
    (install / Path(url).name).write_bytes(
        pinned(
            source.parent / 'downloads' / Path(url).name,
            url,
            '29572ef2b1f17581046b3a2227d5c611fb25ec70ca1ba8554b24b0e69331a484',
        )
    )
    # A throwaway loopback peer for the guest's real CPython SSL stack.
    # Neither the key nor its one-certificate trust store enters a package.
    subprocess.run(
        [
            'openssl',
            'req',
            '-x509',
            '-newkey',
            'ec',
            '-pkeyopt',
            'ec_paramgen_curve:P-256',
            '-nodes',
            '-days',
            '2',
            '-subj',
            '/CN=localhost',
            '-addext',
            'subjectAltName=DNS:localhost',
            '-keyout',
            install / 'peer.key',
            '-out',
            install / 'peer.pem',
        ],
        check=True,
        stdout=subprocess.DEVNULL,
    )
    (install / 'peer.key').chmod(0o644)
    if os.environ.get("LX_PYTHON_TESTS") == "1":
        cpython_tests(source.parent / "downloads", install)
    tests = Path(__file__).resolve().parents[2] / 'tests/lx'
    shutil.copy(source.parent / 'performance', install / 'usr/bin/lx-performance')
    (install / 'etc/linux-run.d/tests.list').write_text('exec /usr/bin/lx-performance\n')
    if candidates := runtime.get('qualification'):
        # Only the disposable guest init consumes the provisional measurement.
        # This is never part of a distribution package or persistent root.
        (install / 'candidate').write_text(candidates['measurement'])
        shutil.copyfile(tests / 'workload.py', install / 'workload.py')
    for program in sorted(tests.glob('guest_*.py')):
        shutil.copyfile(program, install / program.name)


def prepare(qualifier, root, report):
    # Include explicit dlopen targets in addition to the DT_NEEDED closure.
    directory = root / 'linux'
    good = [
        root / 'linux-static.elf',
        root / 'linux-pie.elf',
        directory / 'echo',
        directory / 'cat',
        directory / 'ipc',
        directory / 'dynamic',
        directory / 'ld.so',
        directory / 'test.so',
        directory / 'libz.so.1',
    ]
    inventory = json.loads(
        subprocess.check_output([qualifier, 'check', '--json', '-L', directory, *good])
    )
    bad = [root / 'linux-unmarked.elf', directory / 'unmarked.so', directory / 'runtime-branch']
    rejected = json.loads(subprocess.check_output([qualifier, 'inspect', '--json', *bad]))
    if [(obj['x86_feature_1'] or 0) & 3 for obj in rejected['objects']] != [0, 0, 1]:
        raise ValueError('expected unmarked executable, unmarked DSO and IBT-only executable')
    if (
        rejected['files'][str(bad[-1])]
        != hashlib.sha256((qualifier.parent / 'runtime-branch').read_bytes()).hexdigest()
    ):
        raise ValueError('stale IBT-only Linux control')
    images = inventory['files'] | rejected['files']
    for command in ('cat', 'echo'):
        original = Path('/usr/bin') / command
        if images[str(directory / command)] != hashlib.sha256(original.read_bytes()).hexdigest():
            raise ValueError(f'stale Linux {command} executable')
    # The launcher is a native Tunix executable, outside the Linux inventory.
    launcher = root / 'linux-run.elf'
    images[str(launcher)] = hashlib.sha256(launcher.read_bytes()).hexdigest()
    report.write_text(
        json.dumps(dict(positive=inventory, negative=rejected), indent=2, sort_keys=True) + '\n'
    )
    return {str(Path(path).relative_to(root)): sha for path, sha in images.items()}


def verify_work(disk):
    """Verify real worker writeback independently of the in-guest VFS."""
    part = disk.with_suffix('.lx-volume')
    with disk.open('rb') as src, part.open('wb') as dst:
        if src.read(14) != b'tunix-lx-work\0':
            raise ValueError('missing Linux workspace marker')
        src.seek(2048 * 512)
        shutil.copyfileobj(src, dst)
    value = subprocess.check_output(
        ['debugfs', '-R', 'cat /lx-work/result', part], stderr=subprocess.DEVNULL
    )
    if value != b'Linux worker persisted\n':
        raise ValueError(f'unexpected Linux workspace: {value!r}')


def timings(log, serial, wait, work):
    """Same-worker vDSO control and separate identical workers for I/O."""
    clock = re.search(rb'LX clocks: glibc=(\d+) vdso=(\d+) syscall=(\d+) ns/read', log)
    if not clock:
        raise ValueError('missing Linux clock measurement')
    metrics = dict(zip(('glibc', 'vdso', 'syscall'), map(int, clock.groups())))
    launch = re.search(rb'LX startup: explicit=(\d+) runtime=(\d+) ns/launch', log)
    if not launch:
        raise ValueError('missing Linux startup measurement')
    startup = dict(zip(('explicit', 'runtime'), map(int, launch.groups())))
    measurements = {}
    for path, size, mode, ns, count, waits in re.findall(
        r'LX (socketpair|TCP): bytes=(\d+) (glibc|syscall)=(\d+) ns/pair direct=(\d+) waits=(\d+)',
        log.decode(errors='replace'),
    ):
        direct = mode == 'glibc'
        if bool(int(count)) != direct:
            raise ValueError('unexpected direct completion count')
        if direct and wait and not (int(waits) & {'mwaitx': 1, 'waitpkg': 2}[wait]):
            raise ValueError('Linux adapter did not qualify ' + wait)
        measurements.setdefault(path + '-' + size, {})[mode] = {
            'ns_per_pair': int(ns),
            'completions': int(count),
        }
    if len(measurements) != 4 or any(len(entry) != 2 for entry in measurements.values()):
        raise ValueError('missing Linux adapter measurements')
    if wait:
        result = dict(
            clock_ns=metrics,
            startup_ns=startup,
            transport=measurements,
            wait=wait,
            workload=digest_file(work / "performance"),
        )
        serial.with_suffix('.timings.json').write_text(json.dumps(result, indent=2) + '\n')
        print('Linux worker measurements:', json.dumps(result))


def verify_run(work, serial, wait=None):
    """Bind the successful controls, mapped DSOs and exact runtime together."""
    runtime = verify(work / 'root')
    log = serial.read_bytes()
    required = [
        b'Linux worker: static, dynamic, CET, retirement and confinement passed',
        b'LX clocks: glibc=',
        b'Linux CET: child received SEGV_CPERR',
        b'Linux PTY: interactive Bash passed',
        b'Linux CPython: private scratch, hard links, truncate and alias lifetime passed',
        b'Linux CPython: private /dev/shm and process-shared semaphores passed',
        b'Linux CPython: SQLite WAL and shared snapshots passed',
        b'Linux CPython: multiprocessing and duplex transfer passed',
        b'Linux IPC: isolated System V objects and lifecycle passed',
        b'Linux CPython: isolated pip installed a pure wheel and imported it',
        b'Linux CPython: network-srv IPv4 and IPv6 passed',
        b'Linux CPython: verified TLS over network-srv passed',
        b'Linux CPython: glibc NSS via network-srv A/AAAA, UDP and reverse hosts passed',
    ]
    if os.environ.get("LX_PYTHON_TESTS") == "1":
        required.append(b'Linux CPython: upstream regressions passed')
    if any(marker not in log for marker in required):
        raise RuntimeError('missing Linux worker result')
    timings(log, serial, wait, work)
    evidence = runtime.get('qualification')
    if not evidence:
        return
    records = [json.loads(line[10:]) for line in log.splitlines() if line.startswith(b'LX wheels ')]
    if (
        len(records) != 1
        or records[0]['threads'] < 2
        or b'LX extensions: ordinary worker rejects an unmarked library' not in log
        or b'LX extensions: withdrawal and status checks passed' not in log
    ):
        raise RuntimeError('missing Linux wheel controls')
    actual = set(records[0]['images'])
    wheel = {name for name in actual if name.startswith('/wheels/')}
    if wheel != set(evidence['libraries']) or not actual <= set(runtime['images']):
        raise RuntimeError('mapped Linux objects differ from the admitted catalog')
    proof = dict(
        evidence,
        status='passed',
        runtime=digest_file(work / 'runtime.json'),
        workload=digest_file(Path(__file__).resolve().parents[2] / 'tests/lx/workload.py'),
        serial=digest_file(serial),
        result=records[0],
        checker=runtime['checker'],
        artifacts=digest_file(serial.with_suffix('.hashes.json')),
        images={
            name: dict(
                sha256=entry['sha256'], shstk=entry['shstk'], properties=entry['x86_feature_1']
            )
            for name, entry in runtime['images'].items()
            if entry['kind'] != 'exec' or name == evidence['program']
        },
    )
    report = serial.with_suffix('.wheels.json')
    report.write_text(json.dumps(proof, sort_keys=True, indent=2) + '\n')
    print(f"Tunix KVM locked SHSTK, {len(wheel)} wheel DSOs verified. See {report}")


def package_cases(packages, overlay):
    """Install archives into the disposable fixture, never into the host."""
    import ports
    import tpkg
    import tpkg_image
    import tpkg_repo

    target = json.loads(tpkg_image.TARGET.read_bytes())
    directory = overlay / 'usr/share/lx-fixture'
    directory.mkdir(parents=True)
    for file in packages.glob('*.tpkg'):
        _, record = tpkg_repo.read_manifest(file)
        shutil.copyfile(file, directory / (record['name'] + '.tpkg'))
        if record['name'] == 'linux-python3-wheels':
            abi = record['linux_abi']
            measurement = abi['qualification']['measurement']
            if 'evidence' in abi and abi['evidence']['measurement'] != measurement:
                raise ValueError('evidence mismatch')
            (directory / 'candidate').write_text(measurement)
            shutil.copyfile(
                Path(__file__).resolve().parents[2] / 'tests/lx/workload.py',
                directory / 'workload.py',
            )
    script = Path(__file__).resolve().parents[2] / 'tests/lx/packages.sh'
    install = overlay / 'usr/bin/lx-packages'
    shutil.copyfile(script, install)
    install.chmod(0o755)
    shutil.copy(packages.parents[1] / 'userspace/lx-as-user.elf', install.with_name('lx-as-user'))
    # Use the same real program and a correctly delimited private catalog
    # in each control. Change just one input to the installer or solver.
    _, utils = tpkg_repo.read_manifest(next(packages.glob('linux-utils-*.tpkg')))
    base = PREFIX
    # No hand-written package dependency may help this test. The first
    # provider has the right SONAME and a different version of the symbol.
    for version in ('1', '2', None):
        kind = 'library' if version else 'program'
        name = 'linux-lx-test' if version else 'linux-lx-link'
        guest = '/lib/liblx-test.so.1' if version else '/usr/bin/lx-link'
        build = packages.parent
        source = build / ('version-' + version if version else '') / Path(guest).name
        inventory = json.loads(
            subprocess.check_output([build / 'lxqualify', 'inspect', '--json', source])
        )
        info = image_record(inventory['objects'][0], kind)
        with tempfile.TemporaryDirectory(dir=build) as tmp:
            tree = Path(tmp)
            image = tree / base / guest[1:]
            image.parent.mkdir(parents=True)
            shutil.copyfile(source, image)
            image.chmod(0o644 if version else 0o755)
            catalog = tree / base / 'etc/linux-run.d' / (name + '.list')
            catalog.parent.mkdir(parents=True)
            catalog.write_text(('dso ' if version else 'exec ') + guest + '\n')
            catalog.chmod(0o644)
            for parent in tree.rglob('*'):
                if parent.is_dir():
                    parent.chmod(0o755)
            abi = dict(
                version=1, architecture='x86_64', images={str(image.relative_to(tree)): info}
            )
            manifest = tpkg_image.system_manifest(name, version or '1', target, linux_abi=abi)
            manifest['files'] = ports.inventory(tree)
            tpkg.pack(directory / ('link-' + (version or 'use') + '.tpkg'), manifest, tree)

    source = packages.parent / 'root/usr/bin/echo'
    for bad in ('role', 'abi', 'path', 'directory', 'digest', 'version', 'catalog', 'stale', 'isa'):
        name = 'linux-invalid-' + bad
        # Inventory validation is lexical. Exercise the out-of-tree file before
        # the now-invalid /linux catalog can independently reject this archive.
        prefix = Path('bin') if bad == 'path' else base / 'usr/bin'
        with tempfile.TemporaryDirectory(dir=packages.parent) as tmp:
            tree = Path(tmp)
            if bad == 'directory':
                (tree / 'etc' / name).mkdir(parents=True)
            image = tree / prefix / name
            image.parent.mkdir(exist_ok=True, parents=True)
            shutil.copyfile(source, image)
            image.chmod(0o755)
            catalog = tree / base / 'etc/linux-run.d' / (name + '.list')
            catalog.parent.mkdir(exist_ok=True, parents=True)
            directive = 'dso' if bad == 'role' else 'exec'
            extra = {'catalog': 'dso /lib/unused.so\n', 'stale': 'exec /usr/bin/missing\n'}
            catalog.write_text(f"{directive} /usr/bin/{name}\n" + extra.get(bad, ''))
            catalog.chmod(0o644)
            for parent in tree.rglob('*'):
                if parent.is_dir():
                    parent.chmod(0o755)
            original = utils['linux_abi']['images'][str(base / 'usr/bin/echo')]
            record = dict(original)
            if bad == 'role':
                record['role'] = 'library'
            elif bad == 'digest':
                record['sha256'] = '0' * 64
            elif bad == 'version':
                record['links'] = [*record['links'], ['need', 'libc.so.6', 'GLIBC_9.99']]
            elif bad == 'isa':
                record['isa_needed'] ^= 4
            images = {str(image.relative_to(tree)): record}
            if bad == 'stale':
                images[str(base / 'usr/bin/missing')] = original
            abi = dict(architecture='x86_64', version=2 if bad == 'abi' else 1, images=images)
            manifest = tpkg_image.system_manifest(name, '1', target, linux_abi=abi)
            manifest['files'] = ports.inventory(tree)
            tpkg.pack(directory / ('bad-' + bad + '.tpkg'), manifest, tree)
