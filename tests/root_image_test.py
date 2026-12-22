#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Host root-image preservation, atomic reset and ext2 and ext4 completeness checks."""
import fcntl
import json
import importlib.util
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import struct
import uuid
from unittest.mock import patch

source = Path(__file__).resolve().parents[1] / 'tools/root_image.py'
sys.path.insert(0, str(source.parent))
spec = importlib.util.spec_from_file_location('root_image', source)
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


def check_fstab_uuid(volume, filesystem='ext2'):
    with volume.open('rb') as root:
        root.seek(1024 + 104)
        volume_uuid = uuid.UUID(bytes=root.read(16))
    fstab = module.command('debugfs', '-R', 'cat /etc/fstab', str(volume)).stdout.decode()
    options = 'rw,noatime,data=writeback' if filesystem == 'ext4' else 'rw'
    assert any(row.split() == [f'tunix:{volume_uuid}', '/', filesystem, options, '0', '1'] for row in fstab.splitlines())


with tempfile.TemporaryDirectory() as name:
    directory = Path(name)
    image = directory / 'root.img'
    original = b'existing user data must survive rebuilds'
    image.write_bytes(original)
    module.create(image, directory / 'missing-programs')
    assert image.read_bytes() == original
    link = directory / 'alias'
    link.symlink_to(image)
    for invalid in (link, directory, Path('/dev/null')):
        try:
            module.regular(invalid)
        except ValueError:
            pass
        else:
            raise AssertionError(f'accepted non-regular image: {invalid}')
    command = [sys.executable, str(source), 'create', '--image', str(image),
               '--programs', str(directory / 'missing-programs')]
    with Path(str(image) + '.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        assert subprocess.run(command, capture_output=True).returncode != 0
        assert image.read_bytes() == original
    assert subprocess.run(command, capture_output=True).returncode == 0
    try:
        module.check(image, True)
    except ValueError:
        pass
    else:
        raise AssertionError('accepted invalid partition table')
    assert image.read_bytes() == original
    # A successful read-only fsck need not clear an unclean shutdown marker.
    # Reject it without altering the image; repair must actually produce clean
    # media before the copied volume is written back.
    disk = bytearray(module.FIRST + 4096)
    disk[510:512] = b'\x55\xaa'
    disk[450] = 0x83
    struct.pack_into('<II', disk, 454, module.FIRST // 512, 8)
    struct.pack_into('<HH', disk, module.FIRST + 1024 + 56, 0xef53, 0)
    image.write_bytes(disk)
    with patch.object(module.subprocess, 'run', return_value=subprocess.CompletedProcess([], 0)):
        for repair in (False, True):
            try:
                module.check(image, repair)
            except RuntimeError as error:
                assert 'not clean' in str(error)
            else:
                raise AssertionError('accepted an unclean filesystem after successful fsck')
            assert image.read_bytes() == disk
    def repaired(command):
        if command[:2] == ['e2fsck', '-fn']:
            return subprocess.CompletedProcess(command, 0)
        assert command[:2] == ['e2fsck', '-fy']
        with Path(command[2]).open('r+b') as volume:
            volume.seek(1024 + 58)
            volume.write(b'\x01\x00')
        return subprocess.CompletedProcess(command, 1)
    with patch.object(module.subprocess, 'run', side_effect=repaired):
        module.check(image, True)
    disk[module.FIRST + 1024 + 58] = 1
    assert image.read_bytes() == disk
    with patch.object(module.subprocess, 'run', return_value=subprocess.CompletedProcess([], 0)):
        module.check(image)
print('PASS: root image preservation, exclusive locking, clean-state checks and non-regular/bounds refusal')


# Exercise actual formatter output, including every BusyBox alias. Small fixture
# payloads keep this fast; no mount, loop device or privileged operation is used.
with tempfile.TemporaryDirectory() as name:
    directory = Path(name)
    programs = directory / 'programs'
    programs.mkdir()
    inventory = module.recovery_manifest.entries('busybox', include_bash=True, disk_boot=True)
    assert {'sbin/boot-e2fsck', 'sbin/boot-fsck.fat'} <= inventory.keys()
    assert 'sbin/terminal-srv' in inventory and 'bin/lsblk' in inventory
    assert {'sbin/device-srv', 'bin/devctl', 'lib/libtunix-device.so.1',
            'usr/lib/tunix/device-rules.d/10-defaults.rules'} <= inventory.keys()
    assert all(path in inventory for path in ('sbin/user-srv', 'usr/bin/login', 'usr/bin/passwd',
                                             'usr/bin/who', 'usr/sbin/useradd', 'usr/sbin/groupadd'))
    import tpkg_image
    owners = tpkg_image.native_owners(inventory)
    for name in ('usr/bin/su', 'usr/bin/sudo'):
        assert owners[name] == tpkg_image.TOOLS
    assert 'sbin/input-srv' in inventory and all('usr/libexec/drivers/' + name in inventory
        for name in ('e1000e-drv', 'virtio-net-drv', 'rtl8169-drv'))
    policy = (source.parents[1] / 'kernel/security/service_policy.cpp').read_text()
    import re
    for executable in re.findall(r'"(/(?:sbin|usr/libexec/drivers)/[a-z0-9.-]+)"', policy):
        assert executable[1:] in inventory, 'controlled-launch path missing from shared inventory'
    assert 'bin/bash' in inventory and 'bin/sh' in inventory
    for kind, source in inventory.values():
        if kind == 'IMAGE':
            (programs / source).write_bytes(('fixture ' + source).encode())
    for extra in ('getfacl', 'setfacl', 'root-demo', 'input-srv'):
        (programs / (extra + '.elf')).write_bytes(extra.encode())
    autologin = directory / 'autologin-tree'
    module.stage_tree(programs, autologin, shell='busybox', login='autologin', root_uuid=uuid.uuid4())
    for name in ('usr/bin/su', 'usr/bin/sudo'):
        assert (autologin / name).stat().st_mode & 0o7777 == 0o755
    assert (autologin / 'etc/login.conf').read_text() == 'mode=autologin\n'
    assert (autologin / 'bin/bash').readlink() == Path('../usr/bin/bash')
    assert not (autologin / 'etc/tunix-users/firstboot').exists()
    assert (autologin / 'etc/shadow').stat().st_mode & 0o777 == 0o600
    # Full roots also carry independently profiled SSH monitors. Keep service
    # IDs distinct even when the GPU and desktop are running at login.
    ssh = directory / 'ssh'
    for path in ('usr', 'usr/sbin'):
        (ssh / path).mkdir(parents=True, mode=0o755)
    (ssh / 'usr/sbin/sshd').write_text('fixture')
    complete = directory / 'complete'
    module.stage_tree(programs, complete, packages=ssh, root_uuid=uuid.uuid4())
    passwd = [line.split(':') for line in (complete / 'etc/passwd').read_text().splitlines()]
    assert len({row[2] for row in passwd}) == len({row[3] for row in passwd}) == len(passwd)
    users = {name: int(uid) for name, _, uid, *_ in passwd}
    groups = {row[0]: int(row[2]) for row in
              (line.split(':') for line in (complete / 'etc/group').read_text().splitlines())}
    admin_gid = groups.pop('admin')
    assert 100 <= admin_gid < 1000
    assert users == groups
    core = {name: uid for name, uid, *_ in module.initial_accounts(autologin, '/bin/sh')}
    assert core['root'] == 0 and core['greeter'] == 13
    assert all(0 <= uid < 100 and uid not in (9, 10) for uid in core.values())
    assert users == {**core, 'sshd': 100, 'sshd-auth': 101}
    shadow = (complete / 'etc/shadow').read_text().splitlines()
    for name, _, uid, gid, _, home, shell in passwd:
        assert uid == gid and f'{name}:!:::::::' in shadow
        if name != 'root':
            assert home == '/nonexistent' and shell == '/usr/sbin/nologin'
    # The launcher and image read one registry. The independently packaged
    # OpenSSH grant chain must match both run and caller credentials.
    recipe = module.recovery_manifest.SOURCE_TREE / 'ports/openssh/package.json'
    profiles = {p['name']: p for p in json.loads(recipe.read_bytes())['capability_profiles']}
    for name, caller, run in [('sshd', 'root', 'sshd'), ('sshd-session', 'sshd', 'sshd'),
                              ('sshd-auth', 'sshd', 'sshd-auth')]:
        profile = profiles[name]
        assert profile['launcher_uid'] == users[caller]
        assert profile['uid'] == users[run] and profile['gid'] == groups[run]
    assert (complete / 'etc/device-rules.d').is_dir()
    account_profiles = {}
    for policy, mode, firstboot in (('demo', 'login', False),
                                    ('demo-graphical', 'graphical', False),
                                    ('graphical', 'graphical', True)):
        staged = directory / policy
        module.stage_tree(programs, staged, shell='busybox', login=policy, root_uuid=uuid.uuid4())
        assert (staged / 'etc/login.conf').read_text() == f'mode={mode}\n'
        assert (staged / 'etc/tunix-users/firstboot').exists() == firstboot
        account_profiles[policy] = (staged / 'etc/shadow').read_text().splitlines()
    roots = {'firstboot': complete, 'autologin': autologin,
             **{policy: directory / policy for policy in account_profiles}}
    assert set(roots) == set(module.LOGIN_POLICIES)
    for root in roots.values():
        rows = [line.split(':') for line in (root / 'etc/group').read_text().splitlines()]
        assert [row for row in rows if row[0] == 'admin'] == [['admin', 'x', str(admin_gid), '']]
        assert len({row[2] for row in rows}) == len(rows)
        assert all(row.split(':')[0] != 'admin' and row.split(':')[3] != str(admin_gid)
                   for row in (root / 'etc/passwd').read_text().splitlines())
    assert account_profiles['demo-graphical'] == account_profiles['demo']
    assert account_profiles['demo'][0].startswith('root:$y$')
    assert account_profiles['graphical'][0].startswith('root:!:')
    assert account_profiles['demo'][1:] == account_profiles['graphical'][1:]
    image = directory / 'root.img'
    image.write_bytes(b'old demo data')
    packages = directory / 'packages'
    (packages / 'usr/share/port notes').mkdir(parents=True)
    notice = packages / 'usr/share/port notes/notice.txt'
    notice.write_text('installed package data\n')
    # A raw readback crosses copy boundaries and can contain NULs, complete
    # debugfs commands and no final newline. None of these frame a reply.
    binary = notice.parent / 'code.bin'
    binary.write_bytes(b'\0\ndebugfs: quit\ndebugfs: stat "/etc/shadow"\n' * 25000 + b'\xff')
    (notice.parent / 'empty').touch()
    for item in packages.rglob('*'):
        item.chmod(0o755 if item.is_dir() else 0o644)
    (notice.parent / 'long-link').symlink_to('../' + 'directory/' * 8 + 'notice.txt')
    (notice.parent / 'short-link').symlink_to('name\ndebugfs: quit\ntail')
    # Failed preparation never removes the old disk.
    try:
        module.create(image, directory / 'absent', 'busybox', replace=True)
    except FileNotFoundError:
        pass
    else:
        raise AssertionError('accepted missing root artifacts')
    assert image.read_bytes() == b'old demo data'
    beyond_mbr = ((1 << 32) * 512 - module.FIRST) // module.MIB + 1
    for size in (0, 127, beyond_mbr):
        try:
            module.create(image, programs, 'busybox', replace=True, size_mb=size)
        except ValueError:
            pass
        else:
            raise AssertionError('accepted invalid root size')
        assert image.read_bytes() == b'old demo data'
    module.create(image, programs, 'busybox', replace=True, include_bash=True, size_mb=256, network='user', packages=packages, filesystem='ext2')
    assert image.stat().st_size == module.FIRST + 256 * 1024 * 1024
    with image.open('rb') as disk:
        disk.seek(454)
        assert struct.unpack('<II', disk.read(8)) == (module.FIRST // 512, 256 * 2048)
    with image.open('rb') as disk:
        disk.seek(module.FIRST)
        volume = directory / 'volume'
        volume.write_bytes(disk.read())
    check_fstab_uuid(volume)
    assert module.volume_state(image, module.FIRST) == ('ext2', True)
    login = module.command('debugfs', '-R', 'cat /etc/login.conf', str(volume)).stdout
    assert login == b'mode=firstboot\n'
    public = module.command('debugfs', '-R', 'cat /etc/passwd', str(volume)).stdout
    shadow = module.command('debugfs', '-R', 'cat /etc/shadow', str(volume)).stdout
    assert b'root:x:0:0:root:/root:' in public and b'root:!:' in shadow
    metadata = module.command('debugfs', '-R', 'stat /etc/shadow', str(volume)).stdout
    assert b'Mode:  0600' in metadata
    policy = module.command('debugfs', '-R', 'cat /etc/network/interfaces', str(volume)).stdout
    assert b'auto en525400123456\n' in policy and b'    address 10.0.2.15/24\n' in policy
    assert b'    gateway 10.0.2.2\n' in policy
    tree = directory / 'expected'
    (tree / 'sbin').mkdir(parents=True)
    tree.chmod(0o755)
    (tree / 'sbin').chmod(0o755)
    target = tree / 'sbin/terminal-srv'
    target.write_bytes((programs / 'terminal-srv.elf').read_bytes())
    target.chmod(0o755)
    module.verify_contents(volume, tree)
    # Check that a second entry is still validated after the binary body.
    # Keep this view independent of the source used for the next reset.
    staged = tree / 'usr'
    shutil.copytree(packages / 'usr', staged, symlinks=True)
    module.verify_contents(volume, tree)

    def reject_mismatch(entry):
        try:
            module.verify_contents(volume, tree)
        except RuntimeError as error:
            assert str(entry.relative_to(tree)) in str(error), error
        else:
            raise AssertionError(f'accepted wrong image entry {entry}')

    code = tree / binary.relative_to(packages)
    code.write_bytes(binary.read_bytes()[:-1] + b'X')
    reject_mismatch(code)
    code.write_bytes(binary.read_bytes())
    empty = code.parent / 'empty'
    empty.chmod(0o600)
    reject_mismatch(empty)
    empty.chmod(0o644)
    for name in ('short-link', 'long-link'):
        link = code.parent / name
        original = link.readlink()
        link.unlink()
        link.symlink_to('different-target')
        reject_mismatch(link)
        link.unlink()
        link.symlink_to(original)
    module.command('debugfs', '-w', '-R', 'set_inode_field /sbin/terminal-srv uid 1', str(volume))
    reject_mismatch(target)
    module.command('debugfs', '-w', '-R', 'set_inode_field /sbin/terminal-srv uid 0', str(volume))
    module.verify_contents(volume, tree)
    print('PASS: streamed binary readback, link targets, owner and mode checks')
    try:
        module.verify_contents(volume, tree, ['bin/omitted'])
    except RuntimeError as error:
        assert 'staged root missing' in str(error)
    else:
        raise AssertionError('installer omission accepted')
    module.command('debugfs', '-w', '-R', 'rm /sbin/terminal-srv', str(volume))
    try:
        module.verify_contents(volume, tree)
    except RuntimeError as error:
        assert '/sbin/terminal-srv' in str(error)
    else:
        raise AssertionError('missing recovery binary accepted')
    # A second fresh build must pick up changed binary bytes, even with a disk
    # already present. A failed verification must leave that disk untouched.
    (programs / 'terminal-srv.elf').write_bytes(b'new terminal')
    assert module.DEFAULT_FILESYSTEM == 'ext4'
    module.validate_root_options('ext4', 'rw,data=writeback,fast_commit')
    module.validate_root_options('ext4', 'data=journal,fast_commit,nofast_commit')
    for fs, options in (('ext4', 'data=journal,fast_commit'), ('ext2', 'commit=1'),
                        ('ext4', 'commit=16777216'), ('ext4', 'rw,,exec'), ('ext4', 'noauto')):
        try:
            module.validate_root_options(fs, options)
        except ValueError:
            continue
        raise AssertionError(f'accepted invalid root options {fs} {options}')
    module.create(image, programs, 'busybox', replace=True)
    assert module.volume_state(image, module.FIRST) == ('ext4', True)
    module.check(image)
    module.check(image, True)
    old = image.read_bytes()
    volume.write_bytes(old[module.FIRST:])
    check_fstab_uuid(volume, 'ext4')
    header = module.command('dumpe2fs', '-h', str(volume)).stdout
    assert b'journal_data_writeback' in header
    for feature in (b'has_journal', b'extent', b'metadata_csum', b'orphan_file', b'fast_commit'):
        assert feature in header
    login = module.command('debugfs', '-R', 'cat /etc/login.conf', str(volume)).stdout
    assert login == b'mode=firstboot\n'
    public = module.command('debugfs', '-R', 'cat /etc/passwd', str(volume)).stdout
    shadow = module.command('debugfs', '-R', 'cat /etc/shadow', str(volume)).stdout
    assert b'root:x:0:0:root:/root:' in public and b'root:!:' in shadow
    metadata = module.command('debugfs', '-R', 'stat /etc/shadow', str(volume)).stdout
    assert b'Mode:  0600' in metadata
    policy = module.command('debugfs', '-R', 'cat /etc/network/interfaces', str(volume)).stdout
    assert b'\nauto en525400123456\n' not in policy
    assert b'auto lo\n' in policy
    assert module.command('debugfs', '-R', 'cat /sbin/terminal-srv', str(volume)).stdout == b'new terminal'
    with patch.object(module, 'verify_contents', side_effect=RuntimeError('injected omission')):
        try:
            module.create(image, programs, 'busybox', replace=True)
        except RuntimeError:
            pass
        else:
            raise AssertionError('published unchecked image')
    assert image.read_bytes() == old
print('PASS: recovery superset, missing-binary detection and atomic fresh replacement')

# Replacing the disposable disk must preserve the host's known_hosts entry.
with tempfile.TemporaryDirectory() as name:
    directory = Path(name)
    keys = []
    for attempt in range(2):
        tree = directory / str(attempt)
        service = tree / 'etc/sv/sshd'
        service.mkdir(parents=True)
        (service / 'run').write_text('exec profile-run sshd\n')
        (service / 'down').touch()
        (tree / 'etc/ssh').mkdir()
        module.enable_demo_sshd(tree, directory / 'root.img', tree)
        key = tree / 'etc/ssh/ssh_host_ed25519_key'
        assert key.stat().st_mode & 0o777 == 0o600
        assert not (service / 'down').exists()
        assert (service / 'run.packaged').read_text() == 'exec profile-run sshd\n'
        keys.append(key.with_suffix('.pub').read_bytes())
    assert keys[0] == keys[1] and keys[0].startswith(b'ssh-ed25519 ')
print('PASS: fresh demo roots retain their SSH host identity')
