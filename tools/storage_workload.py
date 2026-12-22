# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Shared fsbench sequence. Install once so host typing delays cannot pace writeback."""
import os
import shutil
import subprocess

from httpget_fixture import guest_command, verify_storage_pattern


def workload(large=0, profile=False, streams=0, *, tunix=False, mixed=False, sync4k=False):
    """Return the same shell workload on every peer, with explicit child status checks."""
    if mixed:
        return (f'fsbench /home/large {large} mixed\n' if tunix else
                f'/fsbench /mnt/large {large} mixed\nsync\n')
    if streams:
        command = 'fsbench /home/streams' if tunix else '/fsbench /mnt/streams'
        mode = 'parallel-sync' if sync4k else 'parallel'
        return f'{command} {large // streams} {mode} {streams}\n'
    script = f'''
/fsbench /mnt/bench 8
/fsbench /mnt/bench2 8
for n in 1 2 3; do
    /fsbench /mnt/bench 8 read & a=$!
    /fsbench /mnt/bench2 8 read & b=$!
    wait "$a"
    wait "$b"
done
/fsbench /mnt/overwrite 2 overwrite
/fsbench /mnt/parallel1 2 & a=$!
/fsbench /mnt/parallel2 2 & b=$!
wait "$a"
wait "$b"
/fsbench /mnt/reclaim {large or 8} remove
/fsbench /mnt/orphan 8 orphan
/fsbench /mnt/truncated 8 truncate
'''
    if large:
        script += f'/fsbench /mnt/large {large}' + (' profile' if profile else '') + '\n'
    # Every fsbench verifies the file and syncs the parent. The peer scripts
    # also issue sync before unmounting. Tunix stops abruptly to test recovery.
    if tunix:
        return script.replace('/mnt/', '/home/').replace('/fsbench ', 'fsbench ')
    return script + 'sync\n'


def prepare(path, args):
    commands = workload(args.fsbench_large, args.fsbench_profile, args.fsbench_streams,
                        tunix=True, mixed=args.fsbench_mixed, sync4k=args.fsbench_sync4k)
    settings = ''.join(f'sysctl {setting}\n' for setting in args.sysctl)
    path.write_text('set -eu\n' + settings + '''sysctl -d -a
trap 'rc=$?; if [ "$rc" -ne 0 ]; then sysctl -d -a; fi; exit "$rc"' EXIT
''' + commands + '''
for k in vm.ext2_peak_publishers vm.domain_wait_ns vm.domain_read_peak vm.cache_refaults \
         vm.cache_evictions vm.cache_shard_hits vm.cache_descriptors vm.metadata_reclaimed \
         vm.scratch_hits vm.scratch_misses vm.scratch_backing vm.free_pages vm.cache_frames \
         fs.ext4.full_commits fs.ext4.fast_commits fs.ext4.log_bytes fs.ext4.checkpoints \
         fs.ext4.aborts; do
    sysctl "$k"
done
echo storage-suite-passed
''')


def exercise(qmp, serial, args, command=None):
    report = guest_command(qmp, serial, 'sh /tmp/fs-test', 'storage-suite-passed',
                           timeout=300 if args.fsbench_profile else 150, command=command)
    for setting in args.sysctl:
        name, value = setting.split('=', 1)
        assert name + ' = ' + str(int(value)) in report, setting
    assert 'vm.file_cache_pages =' in report and 'vm.metadata_reclaimed =' in report
    # sysctl -d -a also printed the initial counters with units. Require
    # the final, undecorated read so a clean start cannot mask an abort.
    assert 'fs.ext4.aborts = 0' in report.splitlines(), 'journal aborted during workload'
    if args.fsbench_large > args.memory_mib:
        # A stream larger than the entire VM exercises managed page retirement.
        def progressed(counter):
            return any(line.startswith(counter + ' = ') and line.split()[-1].isdigit()
                       and int(line.split()[-1]) > 0 for line in report.splitlines())

        assert progressed('vm.cache_evictions'), 'no cache turnover'
        if args.fsbench_mixed:
            assert progressed('vm.metadata_reclaimed'), 'no metadata reclamation'
    check_report(report, args.fsbench_large, args.fsbench_streams, args.fsbench_mixed, args.fsbench_sync4k)


def check_report(report, large, streams, mixed, sync4k=False):
    """Check completion independently of the final shell marker."""
    if streams:
        assert 'fsbench_parallel: verified' in report
        if sync4k:
            assert report.count(f'fsbench_sync4k count={large // streams * 256} ') == streams
        expected = streams
    elif mixed:
        for marker in (f'fsbench_mmap pages={large * 256} ',
                       f'fsbench_aliases pairs={large * 256} ',
                       f'fsbench_random pages={large * 256} ',
                       f'fsbench_sync4k count={large * 64} ',
                       f'fsbench_clean count={large * 64} ',
                       f'fsbench_metadata files={large * 256} '):
            assert marker in report, marker
        expected = 1
    else:
        for marker in ('unlink_ns=', 'final_close_ns=', 'truncate_ns='):
            assert marker in report, marker
        expected = 14 + bool(large)
    assert report.count('fsbench: verified') == expected


def files(large, profile, streams, mixed):
    """Yield each surviving file, its byte length and which pattern it contains."""
    if streams:
        for i in range(streams):
            yield f'streams.{i}', (large // streams) << 20, False
    elif mixed:
        yield 'large', (large * 5) << 18, False  # 4 KiB appended per four data pages
    else:
        for name, mib in (('bench', 8), ('bench2', 8), ('overwrite', 2),
                          ('parallel1', 2), ('parallel2', 2), ('truncated', 0)):
            yield name, mib << 20, name == 'overwrite'
        if large:
            yield 'large', large << 20, profile


def verify_files(raw, directory, large, profile, streams, mixed):
    """Use an independent reader and bounded scratch even for multi-GiB tests."""
    # The default journal and fast-log sizes depend on the filesystem,
    # even when workload bytes match. Record actual geometry after timing.
    if shutil.which('dumpe2fs'):
        header = subprocess.run(['dumpe2fs', '-h', str(raw)], text=True, errors='replace',
                                env=dict(os.environ, LC_ALL='C'), capture_output=True, check=True)
        for line in header.stdout.splitlines():
            if line.startswith(('Block count:', 'Block size:', 'Total journal blocks:',
                                'Fast commit length:')):
                print('fsbench volume', line)
    for name, size, alternate in files(large, profile, streams, mixed):
        path = directory + '/' + name
        with subprocess.Popen(['debugfs', '-R', 'cat ' + path, str(raw)],
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE) as proc:
            offset = 0
            while data := proc.stdout.read(8 << 20):
                if not verify_storage_pattern(data, alternate, offset):
                    raise RuntimeError(f'{path}: persisted bytes differ at or after {offset}')
                offset += len(data)
            diagnostic = proc.stderr.read().decode(errors='replace')
            if proc.wait() or offset != size or 'not found' in diagnostic.lower():
                raise RuntimeError(f'{path}: read {offset}, expected {size}. {diagnostic}')
