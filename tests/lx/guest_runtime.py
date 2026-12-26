# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Linux distribution CPython. Run as uid 1001 in the Tunix guest only."""

import ctypes
import errno
import fcntl
import json
import mmap
import multiprocessing
import os
import resource
import select
import signal
import socket
import sqlite3
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib

print('Linux CPython:', sys.version, flush=True)
assert sys.executable == os.readlink('/proc/self/exe') == '/usr/bin/python3.13'
assert os.uname().sysname == 'Linux' and os.getuid() == 1001
assert os.sched_getaffinity(0)
assert 'x86_Thread_features_locked:\tshstk' in open('/proc/self/status').read()
layout = open('/proc/self/maps').read()
assert '[shstk]' in layout and all('wx' not in line.split()[1] for line in layout.splitlines())
assert dict(struct.iter_unpack('QQ', open('/proc/self/auxv', 'rb').read()))[6] == 4096
assert {'0', '1', '2'} <= set(os.listdir('/proc/self/fd'))
assert not os.path.exists('/mnt/hello')
assert not os.path.exists('/proc/meminfo')
assert not os.path.exists('/input/../hello')
assert 'nested' in os.listdir('/input')
assert open('/input/nested').read() == 'nested ext2 file\n'
assert os.getcwd() == '/'
assert set(os.listdir('/dev')) == {
    'null',
    'zero',
    'random',
    'urandom',
    'shm',
    'fd',
    'stdin',
    'stdout',
    'stderr',
}
assert os.readlink('/dev/stdin') == 'fd/0'
assert set(os.listdir('/dev/fd')) >= {'0', '1', '2'}
assert open('/dev/zero', 'rb').read(4) == bytes(4)
assert len(open('/dev/urandom', 'rb').read(31)) == 31
assert open('/dev/null', 'wb').write(b'abc') == 3

# The worker's anonymous mount is shared by its children. An unlinked
# mapping keeps exactly its original bytes, even after the name is reused.
assert tempfile.gettempdir() == '/tmp'
assert os.stat('/tmp').st_dev != os.stat('/dev/shm').st_dev
assert os.statvfs('/tmp').f_flag & os.ST_NOEXEC
with tempfile.TemporaryDirectory() as root:
    os.mkdir(root + '/dir')
    with open(root + '/data', 'w+b', buffering=0) as f:
        f.truncate(8192)
        assert not os.fstat(f.fileno()).st_blocks
        view = mmap.mmap(f.fileno(), 8192)
        snapshot = mmap.mmap(f.fileno(), 8192, access=mmap.ACCESS_COPY)
        view[4094:4100] = b'mapped'
        assert os.fstat(f.fileno()).st_blocks == 16
        assert os.pread(f.fileno(), 6, 4094) == b'mapped'
        snapshot[4094:4100] = b'copied'
        assert os.pread(f.fileno(), 6, 4094) == b'mapped'
        snapshot.close()
        os.link(f.name, root + '/alias')
        os.symlink('../alias', root + '/dir/link')
        assert os.stat(root + '/dir/link').st_ino == os.fstat(f.fileno()).st_ino
        os.replace(f.name, root + '/dir/data')
        os.unlink(root + '/alias')
        os.unlink(root + '/dir/data')
        assert os.fstat(f.fileno()).st_nlink == 0
        with open(f.name, 'xb') as replacement:
            replacement.write(b'new')
        f.truncate(4096)
        assert os.fstat(f.fileno()).st_blocks == 8
        f.truncate(8192)
        assert view[4094:4100] == b'ma' + bytes(4)
    assert view[4094:4100] == b'ma' + bytes(4)
    view.close()
# Leave the hierarchy populated, including hard links, at process exit.
# A later worker independently verifies it starts with an empty mount.
directory = '/tmp'
for _ in range(128):
    directory += '/d'
    os.mkdir(directory)
for i in range(100):
    with open(directory + '/' + str(i), 'wb') as f:
        f.write(b'contents')
    os.link(f.name, '/tmp/link' + str(i))
print('Linux CPython: private scratch, hard links, truncate and alias lifetime passed', flush=True)

# Force several capacity retries, independent of the default loader layout.
samples = [mmap.mmap(-1, 4096) for _ in range(160)]
assert len(open('/proc/self/maps').read()) > 8192
for sample in samples:
    sample.close()

with open('/input/nested', 'rb') as f:
    with mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as mapping:
        assert mapping[:] == b'nested ext2 file\n'

db = sqlite3.connect(':memory:')
assert db.execute('select 7 * 19').fetchone() == (133,)
db.close()
data = json.dumps(list(range(1000))).encode()
assert zlib.decompress(zlib.compress(data)) == data
print('Linux CPython: runtime files, modules and confined lookup passed', flush=True)


def check_thread():
    libc = ctypes.CDLL(None, use_errno=True)
    features = ctypes.c_ulong()
    assert libc.syscall(158, 0x5005, ctypes.byref(features)) == 0 and features.value == 1
    assert libc.syscall(158, 0x5002, 1) == -1 and ctypes.get_errno() == errno.EPERM


check_thread()


def label(name=None):
    glibc = ctypes.CDLL(None, use_errno=True)
    assert glibc.prctl(39, 0, 0, 0, 0) == 1  # PR_GET_NO_NEW_PRIVS
    result = ctypes.create_string_buffer(16)
    if name:
        assert glibc.prctl(15, name) == 0
    assert glibc.prctl(16, result) == 0
    return result.value


assert label() == b'python3.13'
assert label(b'Python main thread') == b'Python main thr'
child_ready = threading.Event()
finish = threading.Event()


def thread_main():
    check_thread()
    assert label() == b'Python main thr'
    assert label(b'worker') == b'worker'
    child_ready.set()
    finish.wait()


t = threading.Thread(target=thread_main)
t.start()
assert child_ready.wait(5) and label() == b'Python main thr'
assert {os.getpid(), t.native_id} <= set(map(int, os.listdir('/proc/self/task')))
pid = os.fork()
if not pid:
    check_thread()
    os._exit(17)
assert os.waitpid(pid, 0) == (pid, 17 << 8)
finish.set()
t.join()
print('Linux CPython: threads, fork and enforced shadow stacks passed', flush=True)
# multiprocessing waits on a sentinel and uses an AF_UNIX socketpair
# for its duplex pipe. Neither endpoint needs namespace-level authority.
context = multiprocessing.get_context("fork")


def child(pipe):
    check_thread()
    pipe.send_bytes(pipe.recv_bytes()[::-1])
    pipe.close()


lock = context.Lock()
lock.acquire()


def wake():
    lock.release()


owner = context.Process(target=wake)
owner.start()
assert lock.acquire(timeout=4)
lock.release()
owner.join(4)
assert owner.exitcode == 0
owner.close()
print('Linux CPython: private /dev/shm and process-shared semaphores passed', flush=True)
left, right = context.Pipe()
worker = context.Process(target=child, args=(right,))
worker.start()
right.close()
left.send_bytes(b"hello" * 10000)
assert left.poll(4) and left.recv_bytes() == b"olleh" * 10000
left.close()
worker.join(4)
assert worker.exitcode == 0
worker.close()
print('Linux CPython: multiprocessing and duplex transfer passed', flush=True)
exe = sys.executable
args = [exe, '-B', '-I', '-c', 'raise SystemExit(127)']
pid = os.posix_spawn(exe, args, {})
assert os.waitpid(pid, 0) == (pid, 127 << 8)
try:
    os.posix_spawn('/no/such/program', args, {})
except FileNotFoundError:
    pass
else:
    raise AssertionError('spawn lost exec error')
print('Linux CPython: posix_spawn and failure reporting passed', flush=True)

# Check both translations and the reaping transaction. A fault while
# writing rusage must not steal this child from the next waiter.
libc = ctypes.CDLL(None, use_errno=True)
usage = ctypes.create_string_buffer(144)
for who in (0, 1, -1):
    assert libc.getrusage(who, usage) == 0
    assert all(0 <= value < 1000000 for value in struct.unpack_from('4q', usage)[1::2])
assert os.times().elapsed > 0
before = resource.getrlimit(resource.RLIMIT_NOFILE)
changed = (before[0] - 1, before[1])
assert resource.prlimit(0, resource.RLIMIT_NOFILE, changed) == before
assert resource.prlimit(os.getpid(), resource.RLIMIT_NOFILE, before) == changed
assert resource.prlimit(0, resource.RLIMIT_NOFILE) == before
cpu = resource.getrlimit(resource.RLIMIT_CPU)
assert resource.prlimit(0, resource.RLIMIT_CPU, cpu) == cpu
pid = os.fork()
if not pid:
    os._exit(31)
info = os.waitid(os.P_PID, pid, os.WEXITED | os.WNOWAIT)
assert (info.si_pid, info.si_uid, info.si_status, info.si_code) == (pid, 1001, 31, os.CLD_EXITED)
assert libc.wait4(pid, None, 0, ctypes.c_void_p(1)) == -1 and ctypes.get_errno() == errno.EFAULT
reaped, status, stats = os.wait4(pid, 0)
assert (reaped, status) == (pid, 31 << 8) and stats.ru_stime >= 0
blocked = {signal.SIGUSR1}
previous = signal.pthread_sigmask(signal.SIG_BLOCK, blocked)
assert libc.sigqueue(os.getpid(), signal.SIGUSR1, 127) == 0
notice = signal.sigtimedwait(blocked, 1)
assert (notice.si_code, notice.si_pid, notice.si_uid, notice.si_status) == (
    -1,
    os.getpid(),
    1001,
    127,
), notice
assert signal.sigtimedwait(blocked, 0) is None


# signalfd shares the blocked queue with sigtimedwait. A fork inherits
# the mask and file, never a route to its parent's pending signals.
def sfd(fd, signum, flags=os.O_NONBLOCK | os.O_CLOEXEC):
    mask = ctypes.c_uint64(1 << (signum - 1))
    return libc.syscall(289, fd, ctypes.byref(mask), 8, flags)


fd = sfd(-1, signal.SIGUSR1)
assert fd >= 0 and not os.get_inheritable(fd)
with select.epoll() as signals:
    signals.register(fd, select.EPOLLIN)
    assert signals.poll(0) == []
    assert libc.sigqueue(os.getpid(), signal.SIGUSR1, 65) == 0
    assert signals.poll(1) == [(fd, select.EPOLLIN)]
    pid = os.fork()
    if pid == 0:
        try:
            os.read(fd, 128)
        except BlockingIOError:
            os.kill(os.getpid(), signal.SIGUSR1)
            record = os.read(fd, 128)
            os._exit(0 if struct.unpack_from('I', record, 12)[0] == os.getpid() else 1)
        os._exit(2)
    assert os.waitpid(pid, 0) == (pid, 0)
    record = os.read(fd, 256)
    assert len(record) == 128 and struct.unpack_from('IiiII', record) == (
        signal.SIGUSR1,
        0,
        -1,
        os.getpid(),
        1001,
    )
    assert struct.unpack_from('iQ', record, 44)[0] == 65
    assert struct.unpack_from('Q', record, 48)[0] == 65
    assert not signals.poll(0)
    signal.pthread_sigmask(signal.SIG_BLOCK, {signal.SIGUSR2})
    os.kill(os.getpid(), signal.SIGUSR2)
    assert not signals.poll(0)
    assert sfd(fd, signal.SIGUSR2) == fd
    assert signals.poll(1) == [(fd, select.EPOLLIN)]
    assert os.read(fd, 128)[0] == signal.SIGUSR2
os.close(fd)
fd = sfd(-1, signal.SIGUSR1, os.O_CLOEXEC)


def send_signal():
    time.sleep(0.01)
    os.kill(os.getpid(), signal.SIGUSR1)


t = threading.Thread(target=send_signal)
t.start()
assert os.read(fd, 128)[0] == signal.SIGUSR1
t.join()
os.close(fd)
signal.pthread_sigmask(signal.SIG_SETMASK, previous)
print('Linux CPython: wait, resource usage and queued signals passed', flush=True)

result = subprocess.run(
    ['/usr/bin/grep', '-w', 'two'],
    input=b'one\ntwo\nthree\n',
    capture_output=True,
    check=True,
    timeout=10,
)
assert result.stdout == b'two\n', result
result = subprocess.run(
    ['/usr/bin/bash', '-c', 'echo LX | /usr/bin/cat'], capture_output=True, check=True, timeout=10
)
assert result.stdout == b'LX\n', result
assert (
    subprocess.check_output(['/usr/bin/bash', '-c', 'cat <(echo process)'], timeout=10)
    == b'process\n'
)
assert subprocess.check_output('echo shell | cat', shell=True, timeout=10) == b'shell\n'
print('Linux CPython: unmodified grep, bash pipeline and subprocess passed', flush=True)

try:
    socket.socket(socket.AF_INET, socket.SOCK_STREAM)
except PermissionError:
    pass
else:
    raise AssertionError('ungranted network')

# Demand count overdue periodic deadlines, including elapsed 1 ns periods,
# without making the host process run an interrupt at this frequency.
for clock_id in (time.CLOCK_MONOTONIC, time.CLOCK_BOOTTIME, time.CLOCK_REALTIME):
    timer = os.timerfd_create(clock_id, flags=os.TFD_NONBLOCK | os.TFD_CLOEXEC)
    assert os.timerfd_gettime_ns(timer) == (0, 0)
    with select.epoll() as poller:
        poller.register(timer, select.EPOLLIN)
        target = time.clock_gettime_ns(clock_id) + 10_000_000
        flags = os.TFD_TIMER_ABSTIME
        if clock_id == time.CLOCK_REALTIME:
            flags |= os.TFD_TIMER_CANCEL_ON_SET
        assert os.timerfd_settime_ns(timer, flags=flags, initial=target) == (0, 0)
        assert poller.poll(1) == [(timer, select.EPOLLIN)]
        assert time.clock_gettime_ns(clock_id) >= target
        assert struct.unpack('Q', os.read(timer, 8)) == (1,)
        assert not poller.poll(0)
        assert os.timerfd_settime_ns(timer, initial=1, interval=1) == (0, 0)
        time.sleep(0.002)
        assert os.timerfd_gettime_ns(timer)[1] == 1
        assert struct.unpack('Q', os.read(timer, 9))[0] >= 1_000_000
        assert os.timerfd_settime_ns(timer)[1] == 1
        assert not poller.poll(0)
        try:
            os.read(timer, 8)
        except BlockingIOError:
            pass
        else:
            raise AssertionError('disarmed timer still readable')
    os.close(timer)
timer = os.timerfd_create(time.CLOCK_MONOTONIC)
os.timerfd_settime_ns(timer, initial=5_000_000)
assert os.eventfd_read(timer) == 1
os.close(timer)
print('Linux CPython: signalfd and timerfd poll, sleep and overrun passed', flush=True)

counter = os.eventfd(0, os.EFD_CLOEXEC | os.EFD_NONBLOCK)
with socket.socketpair()[0] as temp:
    temp.setblocking(False)
    assert fcntl.fcntl(temp, fcntl.F_GETFL) & os.O_NONBLOCK
reader, writer = socket.socketpair()
with select.epoll() as ep:
    for source in [counter, reader]:
        ep.register(source, select.EPOLLIN)
    assert not ep.poll(0)
    os.eventfd_write(counter, 37)
    assert writer.sendmsg([b'Tu', b'nix']) == 5
    assert dict(ep.poll(1)) == {counter: select.EPOLLIN, reader.fileno(): select.EPOLLIN}
    assert os.eventfd_read(counter) == 37
    assert reader.recvmsg(50)[0] == b'Tunix'
    ep.modify(counter, select.EPOLLOUT)
    assert ep.poll(0) == [(counter, select.EPOLLOUT)]
    ep.unregister(counter)
    assert not ep.poll(0)
reader.close()
writer.close()
os.close(counter)
fd = os.memfd_create('data', os.MFD_CLOEXEC | os.MFD_ALLOW_SEALING)
assert os.write(fd, b'abc') == 3
os.posix_fallocate(fd, 1, 8192)
assert os.lseek(fd, 0, os.SEEK_CUR) == 3
assert os.fstat(fd).st_size == 8193
assert os.pread(fd, 8193, 0) == b'abc' + bytes(8190)
os.ftruncate(fd, 3)
fcntl.fcntl(fd, fcntl.F_ADD_SEALS, fcntl.F_SEAL_GROW)
try:
    os.posix_fallocate(fd, 1, 199)
except PermissionError:
    pass
else:
    raise AssertionError('memfd unexpectedly grew')
os.close(fd)
print('Linux CPython: sockets, epoll, eventfd, memfd and isolated network passed', flush=True)
