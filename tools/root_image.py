#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Create/check a regular-file ext2 or ext4 data image without mounts or loop devices."""
import argparse
import errno
import fcntl
import json
import os
import re
from pathlib import Path
import shutil
import sqlite3
import stat
import struct
import subprocess
import tempfile
import uuid
import busybox_manifest
import recovery_manifest

FIRST = 2048 * 512
MIB = 1024 * 1024
# Keep the disk ABI reproducible even if the host enables features such as
# inline_data, encryption or bigalloc by default. See ports/e2fsprogs/mke2fs.conf.
DEFAULT_FILESYSTEM = "ext4"
FILESYSTEM_FEATURES = {
    'ext2': 'none,filetype,ext_attr,sparse_super,large_file',
    'ext4': ('none,filetype,ext_attr,sparse_super,large_file,resize_inode,dir_index,'
             'has_journal,extent,huge_file,flex_bg,metadata_csum,metadata_csum_seed,'
             '64bit,dir_nlink,extra_isize,orphan_file,fast_commit'),
}
LOGIN_POLICIES = ('firstboot', 'autologin', 'demo', 'graphical', 'demo-graphical')


def regular(path):
    info = path.lstat()
    if not stat.S_ISREG(info.st_mode):
        raise ValueError('image must be a regular file, not a symlink or device')


def command(*args):
    return subprocess.run(args, check=True, capture_output=True)


def debugfs_path(value):
    """Quote one debugfs pathname, including spaces, without creating commands."""
    value = str(value)
    if any(char in value for char in ('\n', '\r', '\0')):
        raise ValueError('control character in image pathname')
    return '"' + value.replace('\\', '\\\\').replace('"', '\\"') + '"'


def default_root_options(filesystem):
    return 'rw,noatime,data=writeback' if filesystem == 'ext4' else 'rw'


def validate_root_options(filesystem, root_options):
    """Validate the bootable subset of tunix/fstab.hpp before publishing an image."""
    if filesystem not in FILESYSTEM_FEATURES:
        raise ValueError('unsupported root filesystem')
    mode, fast = None, False
    for option in root_options.split(','):
        if option in ('defaults', 'auto', 'fail', 'ro', 'rw', 'dev', 'nodev', 'suid',
                      'nosuid', 'exec', 'noatime'):
            continue
        if filesystem == 'ext4':
            if option in ('data=ordered', 'data=writeback', 'data=journal'):
                mode = option[5:]
                continue
            if option in ('fast_commit', 'nofast_commit'):
                fast = option == 'fast_commit'
                continue
            # The upper 24 bits of the mount options word hold the interval.
            if re.fullmatch('commit=[0-9]+', option) and int(option[7:]) < 1 << 24:
                continue
        raise ValueError(f'invalid {filesystem} root option {option!r}')
    if fast and mode == 'journal':
        raise ValueError('fast_commit conflicts with data=journal')
    return mode


def initial_accounts(tree, root_shell, *, reserved_ids=None):
    """Read the same fixed Unix identities as user-srv's empty-store bootstrap."""
    source = recovery_manifest.SOURCE_TREE / 'include/tunix/internal/account_ids.def'
    names = set()
    ids = set() if reserved_ids is None else reserved_ids
    for line in source.read_text().splitlines():
        line = line.strip()
        if not line or line.startswith('//'):
            continue
        core = re.fullmatch(r'TU_CORE_ID\(([a-z_][a-z0-9_]*), ([0-9]+)\)', line)
        service = re.fullmatch(r'TU_SYSTEM_ID\("([a-z_][a-z0-9_-]*)", ([0-9]+), "(/[^"]+)"\)', line)
        if core:
            name, number = core.groups()
        elif service:
            name, number, path = service.groups()
        else:
            raise ValueError(f'invalid account declaration: {line}')
        uid = int(number)
        if name == 'admin' or name in names or uid in ids:
            raise ValueError(f'duplicate fixed account: {line}')
        names.add(name)
        ids.add(uid)
        if service and not (tree / path[1:]).is_file():
            continue
        yield name, uid, '/nonexistent' if uid else '/root', '/usr/sbin/nologin' if uid else root_shell


def stage_tree(programs, tree, shell="busybox", include_bash=False, network="isolated", packages=None, login="firstboot", package_seed=None, *, root_uuid,
               filesystem=DEFAULT_FILESYSTEM, root_options=None, root_pass=1):
    """Populate a fresh OS tree from the shared recovery inventory."""
    if login not in LOGIN_POLICIES:
        raise ValueError("unsupported root login policy")
    if network not in ("isolated", "user", "user-dhcp"):
        raise ValueError("unsupported root network profile")
    programs, tree = Path(programs), Path(tree)
    for name in ('bin', 'sbin', 'lib', 'dev', 'etc', 'var', 'tmp', 'home', 'root', 'run',
                 'mnt', 'recovery', 'proc', 'sys', 'usr', 'usr/bin', 'usr/sbin', 'usr/lib',
                 'usr/libexec', 'usr/libexec/drivers', 'usr/include', 'usr/share', 'usr/local', 'var/tmp',
                 'etc/device-rules.d'):
        (tree / name).mkdir(parents=True, exist_ok=True)
        (tree / name).chmod(0o755)
    (tree / 'tmp').chmod(0o1777)
    # Different users' X displays share this conventional socket directory.
    # Provision it under root ownership before any unprivileged session starts.
    (tree / 'tmp/.X11-unix').mkdir(exist_ok=True)
    (tree / 'tmp/.X11-unix').chmod(0o1777)
    (tree / 'var/tmp').chmod(0o1777)
    # Zsh's default HOME holds history and completion caches for the root user.
    (tree / 'root').chmod(0o700)
    inventory = recovery_manifest.entries(shell, include_bash, disk_boot=True)
    # Optional display power firmware lives on disk with its redistribution
    # notice. The embedded recovery driver needs no on-disk firmware.
    for name in ('adlp_dmc.bin', 'adlp_dmc_ver2_16.bin', 'LICENSE.i915', 'README.tunix.md'):
        inventory[f'lib/firmware/i915/{name}'] = ('DATA', f'third_party/i915/{name}')
    for destination, (kind, source) in inventory.items():
        target = tree / destination
        # A group-writable host umask must not make new inventory ancestors
        # (for example /lib/firmware) ineligible for native tpkg ownership.
        # Leave explicit modes such as /root and /tmp alone.
        for parent in reversed(Path(destination).parents):
            directory = tree / parent
            if not directory.exists():
                directory.mkdir()
                directory.chmod(0o755)
        if kind == 'LINK':
            target.symlink_to(source)
        elif kind == 'TEXT':
            target.write_text(source)
            target.chmod(0o644)
        elif kind == 'DATA':
            shutil.copyfile(recovery_manifest.SOURCE_TREE / source, target)
            target.chmod(0o644)
        elif source != 'busybox.elf':
            shutil.copyfile(programs / source, target)
            target.chmod(0o755)
    contracts = programs.parent / 'generated/driver-contract'
    if contracts.is_dir():
        catalog = tree / 'usr/share/tunix/driver-abi'
        catalog.mkdir(parents=True, mode=0o755)
        catalog.parent.chmod(0o755)
        for profile in contracts.glob('*.json'):
            shutil.copyfile(profile, catalog / profile.name)
            (catalog / profile.name).chmod(0o644)
    signing = programs.parent / 'driver-signing'
    for destination in inventory:
        if destination.startswith('usr/libexec/drivers/') and destination.endswith('-drv'):
            record = signing / (Path(destination).name + '.record')
            if record.is_file():
                target = tree / (destination + '.record')
                shutil.copyfile(record, target)
                target.chmod(0o644)
    if shell == 'busybox':
        busybox_manifest.install(programs / 'busybox.elf', tree / 'bin')
    # Provide the conventional interpreter path for packages installed now or
    # later by tpkg. Explicit standalone Bash images already own /bin/bash.
    if 'bin/bash' not in inventory:
        (tree / 'bin/bash').symlink_to('../usr/bin/bash')
    # Disk-only conveniences are a superset of the recovery inventory.
    for name in ('getfacl', 'setfacl', 'root-demo'):
        shutil.copyfile(programs / (name + '.elf'), tree / 'bin' / name)
        (tree / 'bin' / name).chmod(0o755)
    (tree / 'etc/network').mkdir()
    (tree / 'etc/network').chmod(0o755)
    policy = ('# Tunix IP policy; use ip link to find stable MAC-derived names.\n'
              'auto lo\niface lo inet loopback\n')
    if network == 'user':
        policy += ('# QEMU user-mode NAT with the default virtual NIC.\n'
                   'auto en525400123456\niface en525400123456 inet static\n'
                   '    address 10.0.2.15/24\n    gateway 10.0.2.2\n')
    elif network == 'user-dhcp':
        policy += ('# QEMU user-mode NAT with DHCP on the default virtual NIC.\n'
                   'auto en525400123456\niface en525400123456 inet dhcp\n')
    else:
        policy += ('# Example (replace the interface and subnet before enabling):\n'
                   '# auto en525400123456\n# iface en525400123456 inet static\n'
                   '#     address 192.168.1.10/24\n#     gateway 192.168.1.1\n')
    if network in ('user', 'user-dhcp'):
        policy += 'iface en525400123456 inet6 auto\n'
    (tree / 'etc/network/interfaces').write_text(policy)
    (tree / 'etc/network/interfaces').chmod(0o644)
    (tree / 'etc/network/resolver.conf').write_text(
        'nameserver 10.0.2.3\n' if network == 'user' else '# Static DNS policy; use ip dns load after editing.\n')
    # Login Bash reads the system profile before the user's login files.
    (tree / 'etc/profile').write_text(
        'case $- in *i*)\n'
        '    if [ -n "${BASH_VERSION-}" ] && [ -r /etc/bash.bashrc ]; then\n'
        '        . /etc/bash.bashrc\n'
        '    fi\n'
        'esac\n')
    (tree / 'etc/hosts').write_text('127.0.0.1 localhost\n::1 localhost\n')
    (tree / 'etc/services').write_text('ssh 22/tcp\nhttp 80/tcp\nhttps 443/tcp\ndomain 53/tcp\ndomain 53/udp\n')
    for path in ('etc/network/resolver.conf', 'etc/profile', 'etc/hosts', 'etc/services'):
        (tree / path).chmod(0o644)
    if root_options is None:
        root_options = default_root_options(filesystem)
    validate_root_options(filesystem, root_options)
    if root_pass not in (0, 1):
        raise ValueError('invalid root pass number')
    root_source = f'tunix:{uuid.UUID(str(root_uuid))}'
    (tree / 'etc/fstab').write_text(
        '# source target type options dump pass\n'
        f'{root_source} / {filesystem} {root_options} 0 {root_pass}\n'
        '# UUID=<filesystem-uuid> /mnt/data ext2 defaults,noauto 0 0\n'
        '# disk0p2 /mnt/shared fat32 rw,nosuid,nodev,noexec,nofail 0 0\n'
        '# Pass 0 skips checking; use pass 2 to check secondary volumes before mount.\n')
    (tree / 'etc/fstab').chmod(0o644)
    (tree / 'etc/storage-srv.conf').write_text(
        '# Startup ceilings; user-srv authentication and kernel grants also apply.\n'
        '# Decimal rights: PROBE=1 READ=2 WRITE=4 LAYOUT=8 LAYOUT_META=32.\n'
        'workers=2\nroot_rights=47\nadmin_rights=47\n')
    (tree / 'etc/storage-srv.conf').chmod(0o644)
    tree.chmod(0o755)
    assembly = None
    if packages:
        from ports import merge
        from tpkg_image import ASSEMBLY, STATE
        metadata = Path(packages) / ASSEMBLY
        if metadata.is_file():
            assembly = json.loads(metadata.read_bytes())
            if assembly.get('version') != 1:
                raise ValueError('unsupported assembled package inventory')
        if any((Path(packages) / relative).is_symlink()
               for relative in ('var', 'var/lib', STATE)):
            raise ValueError('package overlay redirects the package state directory')
        state = Path(packages) / STATE
        if state.is_dir() and any(state.iterdir()):
            raise ValueError('package overlay supplies live package state')
        base = {str(path.relative_to(tree)) for path in tree.rglob('*')}
        merge(Path(packages), tree, exclude=(ASSEMBLY,))

    # Only fresh trees receive account defaults. create() returns before staging
    # existing images; update-tools never replaces identity/configuration files.
    shell_path = '/usr/bin/zsh' if (tree / 'usr/bin/zsh').is_file() else '/bin/bash' if shell == 'bash' else '/bin/sh'
    reserved_ids = set()
    accounts = list(initial_accounts(tree, shell_path, reserved_ids=reserved_ids))
    # Mirror user-srv's descending system GID allocation, reserving even
    # uninstalled packages. The policy group has no corresponding login.
    admin_gid = next((gid for gid in range(999, 99, -1) if gid not in reserved_ids), None)
    if admin_gid is None:
        raise ValueError('no free system GID for admin')
    (tree / 'etc/passwd').write_text(''.join(f'{name}:x:{uid}:{uid}:{name}:{home}:{sh}\n' for name, uid, home, sh in accounts))
    groups = ''.join(f'{name}:x:{uid}:\n' for name, uid, _, _ in accounts)
    (tree / 'etc/group').write_text(groups + f'admin:x:{admin_gid}:\n')
    # Public libxcrypt yescrypt test vector for the empty password. Use the
    # normal authentication path and keep service accounts locked.
    demo_root_hash = '$y$j75$.......$/FQush7wojITE6a6KwAF4pUyKZAyYRCYJdWcgqjTeS7'
    demo_account = login in ('demo', 'demo-graphical')
    (tree / 'etc/shadow').write_text(''.join(
        f'{name}:{demo_root_hash if demo_account and name == "root" else "!"}:::::::\n'
        for name, *_ in accounts))
    (tree / 'etc/shadow').chmod(0o600)
    for name in ('passwd', 'group'):
        (tree / 'etc' / name).chmod(0o644)
    (tree / 'etc/tunix-users').mkdir(mode=0o700)
    (tree / 'etc/tunix-users').chmod(0o700)
    if login in ('firstboot', 'graphical'):
        (tree / 'etc/tunix-users/firstboot').write_text('tunix first-boot setup v1\n')
        (tree / 'etc/tunix-users/firstboot').chmod(0o600)
    # Image policy selects accounts separately from init's console mode.
    mode = {'demo': 'login', 'demo-graphical': 'graphical'}.get(login, login)
    (tree / 'etc/login.conf').write_text(f'mode={mode}\n')
    (tree / 'etc/login.conf').chmod(0o644)
    (tree / 'etc/skel').mkdir(mode=0o755, exist_ok=True)
    if assembly is not None:
        from ports import inventory as scan
        import tpkg_image
        version, api = tpkg_image.system_versions(programs)
        record = tpkg_image.seed(tree, assembly, base, scan, version=version, api=api,
                                 native=tpkg_image.native_owners(inventory),
                                 linked=programs.parent / 'dns-libs/copyright')
        tpkg_image.write_database(tree, record)
        if package_seed is not None:
            package_seed.write_text(json.dumps(record, sort_keys=True) + "\n")
    elif package_seed is not None:
        raise ValueError('system package export requires an assembled ports inventory')
    return inventory


def enable_demo_sshd(tree, image, work):
    """Retain the demo VM's host identity when its disposable root is rebuilt."""
    for directory in ('etc', 'etc/ssh', 'etc/sv', 'etc/sv/sshd'):
        if (tree / directory).is_symlink():
            raise ValueError(f'demo SSH directory is a symlink: /{directory}')
    service = tree / 'etc/sv/sshd'
    if not (service / 'run').is_file():
        return  # Explicit custom port selections can omit OpenSSH.
    key = image.with_name(image.name + '.ssh_host_ed25519_key')
    if not os.path.lexists(key):
        generated = work / 'host-key'
        command('ssh-keygen', '-q', '-t', 'ed25519', '-N', '', '-f', str(generated))
        os.link(generated, key)  # The caller holds the image lock.
    regular(key)
    if key.stat().st_uid != os.getuid() or key.stat().st_mode & 0o077:
        raise ValueError(f'demo SSH host key must be private to its owner: {key}')
    guest_key = tree / 'etc/ssh/ssh_host_ed25519_key'
    public = command('ssh-keygen', '-y', '-P', '', '-f', str(key)).stdout
    with os.fdopen(os.open(guest_key, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), 'wb') as out:
        out.write(key.read_bytes())
    with guest_key.with_suffix('.pub').open('xb') as out:
        out.write(public)
    (service / 'run').rename(service / 'run.packaged')
    shutil.copyfile(Path(__file__).with_name('demo') / 'sshd-first-run', service / 'run')
    (service / 'run').chmod(0o755)
    (service / 'down').unlink()


def finalize_volume(raw, tree, inventory, work):
    """Install trusted root ownership in a newly populated volume, then verify it.

    mke2fs -d preserves the host user's IDs. The prepared tree may contain
    login policy, privileged executables and service configuration. Verify
    the actual volume before publishing it or incorporating it into a GPT.
    """
    paths = ['/', '/lost+found'] + ['/' + str(p.relative_to(tree)) for p in tree.rglob('*')]
    batch = work / 'owners'
    batch.write_text('\n'.join(f'set_inode_field {debugfs_path(p)} {field} 0'
                               for p in paths for field in ('uid', 'gid')) + '\n')
    command('debugfs', '-w', '-f', str(batch), str(raw))
    command('e2fsck', '-fn', str(raw))
    verify_contents(raw, tree, inventory)


def create(path, programs, shell="keytest", replace=False, include_bash=False, size_mb=None, network="isolated", packages=None, login="firstboot", package_seed=None, fixture_files=(), demo_sshd=False, partition_only=False, system_packages=None, tvvt_panel=None, tvvt_gpu=False, *,
           filesystem=DEFAULT_FILESYSTEM, root_options=None, root_pass=1, workload_mb=0):
    """Caller holds the image lock; replacement publishes only after verification."""
    if size_mb is not None:
        if size_mb < 128:
            raise ValueError("root must be at least 128 MiB")
        if not partition_only and FIRST + size_mb * MIB > (1 << 32) * 512:
            raise ValueError("root exceeds the MBR sector range")
    path = Path(path)
    if os.path.lexists(path):
        regular(path)
        if not replace:
            print(f'Preserving existing root image: {path}')
            return
    if package_seed and (Path(package_seed).resolve() == path.resolve() or os.path.lexists(package_seed)):
        raise ValueError('package seed output must be a new path distinct from the image')
    programs = Path(programs)
    with tempfile.TemporaryDirectory(prefix='root-image-', dir=path.parent) as tmp:
        tmp = Path(tmp)
        tree = tmp / 'tree'
        root_uuid = uuid.uuid4()
        registration = tmp / 'seed.json' if package_seed or system_packages else None
        inventory = stage_tree(programs, tree, shell, include_bash, network, packages, login,
                               registration, root_uuid=root_uuid, filesystem=filesystem,
                               root_options=root_options, root_pass=root_pass)
        if tvvt_panel or tvvt_gpu:
            session = tree / 'etc/tvvt-wc'
            if session.is_symlink() or not session.resolve().is_relative_to(tree):
                raise ValueError('invalid TVVT session directory')
            session.mkdir(exist_ok=True)
            session.chmod(0o755)
            for name, value in [('panel', tvvt_panel), ('renderer', 'egl' if tvvt_gpu else None)]:
                if value:
                    with (session / name).open('x') as stream:
                        stream.write(value + '\n')
                    (session / name).chmod(0o644)
        if demo_sshd:
            enable_demo_sshd(tree, path, tmp)
        for source, destination, *mode in fixture_files:
            target = tree / destination
            if not target.resolve().is_relative_to(tree) or target.exists() or target.is_symlink():
                raise ValueError(f'invalid fixture file {destination}')
            shutil.copy2(source, target)
            if mode:
                permissions, = mode
                target.chmod(permissions)
        if size_mb is None or workload_mb:
            # Allow space for block rounding, indirect blocks, inode tables and
            # writes by the fixture. Many small files may need more inodes than
            # their byte count alone would provision at mke2fs's default density.
            entries = [p.lstat() for p in tree.rglob('*')]
            payload = sum((st.st_size + 4095) // 4096 * 4096 for st in entries)
            required = max((payload + workload_mb * MIB) * 5 // 4, len(entries) * 16384) + 16 * MIB
            size_mb = max(size_mb or 128, (required + MIB - 1) // MIB)
        size = size_mb * MIB
        if not partition_only and FIRST + size > (1 << 32) * 512:
            raise ValueError("staged root exceeds the MBR sector range")
        raw = tmp / 'volume'
        with raw.open('wb') as out:
            out.truncate(size)
        command('mke2fs','-q','-F','-t',filesystem,'-b','4096','-I','256','-m','0',
                '-O',FILESYSTEM_FEATURES[filesystem],'-U',str(root_uuid),'-d',str(tree),str(raw))
        # Keep explicit root policy in the superblock for mounts outside Tunix.
        options = default_root_options(filesystem) if root_options is None else root_options
        mode = validate_root_options(filesystem, options)
        if mode:
            policy = 'journal_data' if mode == 'journal' else 'journal_data_' + mode
            command('tune2fs', '-o', policy, str(raw))
        finalize_volume(raw, tree, inventory, tmp)
        result = raw
        if not partition_only:
            header = bytearray(FIRST)
            header[510:512] = b'\x55\xaa'
            header[450] = 0x83
            struct.pack_into('<II',header,454,FIRST//512,size//512)
            result = tmp / 'image'
            # Preserve holes in the raw partition on the fresh destination.
            with result.open('wb') as out:
                out.write(header)
                out.truncate(FIRST + size)
            command('dd', f'if={raw}', f'of={result}', 'bs=64K', 'oflag=seek_bytes',
                    f'seek={FIRST}', 'conv=notrunc,sparse,fsync', 'status=none')
        result.chmod(0o600)
        if system_packages is not None:
            from tpkg_image import archive_system_packages
            archive_system_packages(tree, json.loads(registration.read_bytes()), system_packages)
        if package_seed:
            if not (tmp / 'seed.json').is_file():
                raise ValueError('package seed export requires staged package inventory')
            flags = os.O_CREAT | os.O_EXCL | os.O_WRONLY
            with os.fdopen(os.open(package_seed, flags, 0o600), 'wb') as out:
                out.write((tmp / 'seed.json').read_bytes())
        # Publish only a complete, verified image. Ordinary creation refuses
        # races; explicit reset atomically replaces the old regular file.
        if replace:
            os.replace(result, path)
        else:
            os.link(result, path)
        print(f'Created {filesystem} root image: {path}')


def verify_contents(volume, tree, required=()):
    """Compare the formatted root to every staged entry, allowing extra files.

    debugfs may succeed on a missing path. Read back metadata and payloads
    through one read-only session. Stream file contents so memory use stays
    independent of the largest desktop or toolchain binary.
    """
    for relative in required:
        if not os.path.lexists(tree / relative):
            raise RuntimeError(f'staged root missing recovery content: /{relative}')
    # A file for stdin avoids a pipe deadlock when debugfs starts emitting
    # data before it has consumed the full list of paths.
    directory = Path(volume).parent
    with (tempfile.TemporaryFile(dir=directory) as commands,
          tempfile.TemporaryFile(dir=directory) as diagnostics):
        entries = []
        for expected in [tree, *sorted(tree.rglob('*'))]:
            path = '/' + str(expected.relative_to(tree)) if expected != tree else '/'
            quoted = os.fsencode(debugfs_path(path)) + b'\n'
            status = expected.lstat()
            entries.append((expected, path, quoted, status))
            commands.write(b'stat ' + quoted)
            if stat.S_ISREG(status.st_mode):
                commands.write(b'cat ' + quoted)
        commands.write(b'quit\n')
        commands.seek(0)
        with subprocess.Popen(['debugfs', '-f', '-', str(volume)], stdin=commands,
                              stdout=subprocess.PIPE, stderr=diagnostics,
                              env=dict(os.environ, LC_ALL='C')) as reader:
            try:
                check_debugfs_stream(reader.stdout, volume, entries)
            except BaseException:
                reader.kill()
                raise
            if reader.wait():
                diagnostics.seek(0)
                raise RuntimeError(f'root readback failed: {os.fsdecode(diagnostics.read())}')
    print('Verified root contains every recovery file and staged extra')


def check_debugfs_stream(stream, volume, entries):
    """Use command echoes for metadata only. File contents are length-delimited."""
    echo = stream.readline()
    for expected, path, quoted, status in entries:
        failure = f'root missing or mismatched recovery/staged content: {path}'
        if echo != b'debugfs: stat ' + quoted:
            raise RuntimeError(failure)
        target = os.fsencode(os.readlink(expected)) if stat.S_ISLNK(status.st_mode) else None
        fast_link = False
        lines = []
        while (echo := stream.readline()) and not echo.startswith(b'debugfs: '):
            # A literal link can contain a newline followed by a fake prompt.
            # Consume the whole record before looking for the next echo.
            if target is not None and echo.startswith(b'Fast link dest: '):
                link = b'Fast link dest: "' + target + b'"\n'
                rest = link[len(echo):]
                if not link.startswith(echo) or stream.read(len(rest)) != rest:
                    raise RuntimeError(failure)
                fast_link = True
            else:
                lines.append(echo)
        info = b''.join(lines)
        mode = re.search(rb'Mode:\s+([0-7]+)', info)
        owner = re.search(rb'User:\s+([0-9]+)\s+Group:\s+([0-9]+)', info)
        if (not mode or int(mode[1], 8) != stat.S_IMODE(status.st_mode)
                or not owner or owner.groups() != (b'0', b'0')):
            raise RuntimeError(failure)
        if target is not None:
            if b'Type: symlink' not in info:
                raise RuntimeError(failure)
            if not fast_link:
                # Long symlinks store the literal target in ordinary blocks.
                actual = command('debugfs', '-R', f'cat {debugfs_path(path)}', str(volume))
                if actual.stdout != target:
                    raise RuntimeError(failure)
        elif stat.S_ISDIR(status.st_mode):
            if b'Type: directory' not in info:
                raise RuntimeError(failure)
        else:
            size = re.search(rb'\bSize:\s+([0-9]+)', info)
            if (b'Type: regular' not in info or not size or int(size[1]) != status.st_size
                    or echo != b'debugfs: cat ' + quoted):
                raise RuntimeError(failure)
            with expected.open('rb') as staged:
                while chunk := staged.read(shutil.COPY_BUFSIZE):
                    if stream.read(len(chunk)) != chunk:
                        raise RuntimeError(failure)
            echo = stream.readline()
    if echo != b'debugfs: quit\n' or stream.read(1):
        raise RuntimeError('unexpected end of filesystem verification stream')


def copy_sparse(source, destination, start, offset):
    """Copy into a new file preserving holes, including a possible final hole."""
    src, dst = source.fileno(), destination.fileno()
    destination.flush()
    end = os.fstat(src).st_size
    os.ftruncate(dst, offset + end - start)
    cursor = start
    while cursor < end:
        try:
            cursor = os.lseek(src, cursor, os.SEEK_DATA)
            limit = min(os.lseek(src, cursor, os.SEEK_HOLE), end)
        except OSError as error:
            if error.errno == errno.ENXIO:
                break
            if error.errno not in (errno.EINVAL, errno.EOPNOTSUPP):
                raise
            limit = end
        if limit <= cursor:
            raise ValueError('invalid sparse image extent')
        while cursor < limit:
            amount = min(limit - cursor, 16 * MIB)
            write_at = offset + cursor - start
            try:
                done = os.copy_file_range(src, dst, amount, cursor, write_at)
            except OSError as error:
                if error.errno not in (errno.EINVAL, errno.ENOSYS, errno.EXDEV, errno.EOPNOTSUPP):
                    raise
                done = os.pwrite(dst, os.pread(src, amount, cursor), write_at)
            if done <= 0:
                raise OSError('short image copy')
            cursor += done


def publish_volume(path, header, volume):
    """A failed repair or interrupted copy must leave the existing disk unchanged."""
    replacement = volume.parent / 'image'
    with replacement.open('xb') as out, volume.open('rb') as data:
        out.write(header)
        copy_sparse(data, out, 0, FIRST)
        os.fchmod(out.fileno(), stat.S_IMODE(path.stat().st_mode))
        os.fsync(out.fileno())
    os.replace(replacement, path)


def volume_state(path, offset=0):
    """Inspect an ext-family superblock at a known regular-file fixture offset.

    Only for selecting fixture checks. The kernel independently validates
    the feature masks, geometry, checksums and boot policy.
    """
    regular(path)
    with path.open('rb') as source:
        source.seek(offset + 1024)
        superblock = source.read(1024)
    if len(superblock) != 1024 or struct.unpack_from('<H', superblock, 56)[0] != 0xef53:
        raise ValueError('missing ext filesystem superblock')
    state = struct.unpack_from('<H', superblock, 58)[0]
    incompat, ro_compat = struct.unpack_from('<II', superblock, 96)
    # EXTENTS identifies our ext4 format. RECOVER and ORPHAN_PRESENT can
    # both require recovery while VALID_FS remains set on journaled media.
    filesystem = 'ext4' if incompat & 0x40 else 'ext2'
    clean = state == 1 and not (incompat & 4 or ro_compat & 0x10000)
    return filesystem, clean


def check(path, repair=False):
    regular(path)
    with path.open('rb') as disk:
        header = disk.read(FIRST)
        if len(header) != FIRST or header[510:512] != b'\x55\xaa' or header[450] != 0x83:
            raise ValueError('unsupported root image partition table')
        first, count = struct.unpack_from('<II', header, 454)
        if first != FIRST // 512 or count * 512 != path.stat().st_size - FIRST:
            raise ValueError('root partition bounds mismatch')
        with tempfile.TemporaryDirectory(prefix='root-check-', dir=path.parent) as tmp:
            raw = Path(tmp) / 'volume'
            with raw.open('wb') as out:
                copy_sparse(disk, out, FIRST, 0)
            for option in (('-fy', '-fn') if repair else ('-fn',)):
                result = subprocess.run(['e2fsck', option, str(raw)])
                if result.returncode and not (option == '-fy' and result.returncode == 1):
                    raise RuntimeError(f'filesystem check failed: {result.returncode}')
            # e2fsck -fn can report success with a dirty state or pending replay.
            filesystem, clean = volume_state(raw)
            if not clean:
                raise RuntimeError(f'{filesystem} filesystem is not clean, '
                                   'run offline recovery before use')
            if repair:
                publish_volume(path, header, raw)


def update_tools(path, programs):
    """Offline, atomic refresh of managed commands; preserve all other disk data."""
    check(path)
    programs = Path(programs).resolve()
    with tempfile.TemporaryDirectory(prefix='root-update-', dir=path.parent) as temp:
        temp = Path(temp)
        volume = temp / 'volume'
        with path.open('rb') as disk, volume.open('wb') as out:
            header = disk.read(FIRST)
            copy_sparse(disk, out, FIRST, 0)
        # Registered native tools must change through tpkg, which also updates
        # their hashes, install reasons and capability profile dependencies.
        database = temp / 'installed.db'
        for suffix in ('', '-wal'):
            command('debugfs', '-R',
                    f'dump /var/lib/tpkg/installed.db{suffix} {debugfs_path(str(database) + suffix)}',
                    str(volume))
        if database.exists():
            with sqlite3.connect(database) as db:
                registered = db.execute("SELECT 1 FROM packages WHERE name='tunix-tools'").fetchone()
            if registered:
                raise ValueError('use tpkg add --replace with the exported tunix-tools archive')
        commands = []
        binaries = {name: 'process.elf' for name in
                    ('ps', 'top', 'lscpu', 'lspci', 'lsblk', 'lsusb', 'dmesg', 'sntp', 'ifquery', 'ip',
                     'ifup', 'ifdown', 'httpget', 'netcat', 'fsbench', 'sysctl', 'resolve', 'displayctl', 'clear', 'workload', 'confine')}
        binaries.update(reboot='power.elf', shutdown='power.elf')
        for name, source in binaries.items():
            staged = temp / name
            shutil.copyfile(programs / source, staged)
            commands += [f'rm /bin/{name}', f'write "{staged}" /bin/{name}',
                         f'set_inode_field /bin/{name} mode 0100755',
                         f'set_inode_field /bin/{name} uid 0',
                         f'set_inode_field /bin/{name} gid 0']
        commands += ['rm /bin/poweroff', 'symlink /bin/poweroff /bin/shutdown']
        batch = temp / 'commands'
        batch.write_text('\n'.join(commands) + '\n')
        command('debugfs', '-w', '-f', str(batch), str(volume))
        # debugfs can report command failures with exit status zero. Verify every
        # installed byte before publishing the replacement disk.
        for name, source in binaries.items():
            result = command('debugfs', '-R', f'cat /bin/{name}', str(volume))
            if result.stdout != (programs / source).read_bytes():
                raise RuntimeError(f'failed to install {name}')
        result = command('debugfs', '-R', 'stat /bin/poweroff', str(volume))
        if b'"/bin/shutdown"' not in result.stdout:
            raise RuntimeError('failed to install poweroff symlink')
        command('e2fsck', '-fn', str(volume))
        publish_volume(path, header, volume)
        print(f'Updated managed commands in root: {path}')


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('action',choices=('create','reset','check','repair','update-tools'))
    parser.add_argument('--image',type=Path,required=True)
    parser.add_argument('--programs',type=Path)
    parser.add_argument('--include-bash', action='store_true')
    parser.add_argument('--size-mb', type=int, help='explicit volume size; otherwise fit the staged tree')
    parser.add_argument('--filesystem', choices=FILESYSTEM_FEATURES, default=DEFAULT_FILESYSTEM)
    parser.add_argument('--root-options', default=None, help='mount options in the new fstab')
    parser.add_argument('--network', choices=('isolated', 'user', 'user-dhcp'), default='isolated')
    parser.add_argument('--tvvt-panel', choices=('waybar', 'quickshell', 'none'))
    parser.add_argument('--tvvt-gpu', action='store_true')
    parser.add_argument('--login', choices=LOGIN_POLICIES, default='firstboot')
    parser.add_argument('--shell', choices=('busybox', 'bash', 'keytest'), default='keytest')
    parser.add_argument('--package-seed', type=Path, help='export registration data for a matching root')
    parser.add_argument('--system-packages', type=Path, help='export native tools, drivers and metapackage archives')
    parser.add_argument('--packages', type=Path, help='merge an assembled ports payload into a fresh image')
    parser.add_argument('--tvvt-config', type=Path, help='install a system terminal configuration')
    parser.add_argument('--demo-sshd', action='store_true', help='provision SSH for a disposable demo VM')
    args=parser.parse_args()
    args.image.parent.mkdir(parents=True,exist_ok=True)
    with (Path(str(args.image)+'.lock')).open('a') as lock:
        fcntl.flock(lock,fcntl.LOCK_EX|fcntl.LOCK_NB)
        if args.action in ('create','reset'):
            if args.programs is None: parser.error('--programs required')
            create(args.image, args.programs, args.shell, replace=args.action == 'reset',
                   include_bash=args.include_bash, size_mb=args.size_mb, network=args.network, packages=args.packages, login=args.login, package_seed=args.package_seed, demo_sshd=args.demo_sshd,
                   fixture_files=[(args.tvvt_config, "etc/tvvt.conf", 0o644)] if args.tvvt_config else (),
                   system_packages=args.system_packages, tvvt_panel=args.tvvt_panel,
                   tvvt_gpu=args.tvvt_gpu, filesystem=args.filesystem, root_options=args.root_options)
        elif args.action == 'update-tools':
            if args.programs is None: parser.error('--programs required')
            update_tools(args.image, args.programs)
        else: check(args.image,args.action=='repair')

if __name__=='__main__':
    main()
