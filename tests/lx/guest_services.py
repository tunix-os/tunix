# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Disk-backed, explicit local and Internet grants in a Tunix worker."""

from concurrent.futures import ThreadPoolExecutor
import array
import errno
import os
import socket
import ssl
import struct
import threading

assert 'processor' in open('/proc/cpuinfo').read()
assert 'MemAvailable:' in open('/proc/meminfo').read()
assert open('/sys/devices/system/cpu/online').read().strip().startswith('0')
assert not os.listdir('/tmp')
try:
    open('/dev/shm/no-ipc-grant', 'wb')
except OSError as exc:
    assert exc.errno in (errno.EROFS, errno.EACCES, errno.EPERM), exc
else:
    raise AssertionError('unexpected named IPC')
os.chdir('/work')
assert os.getcwd() == '/work'
assert not os.path.exists('/work/../hello')
with open('new', 'wb') as f:
    f.write(b'Linux worker persisted\n')
    f.flush()
    os.fsync(f.fileno())
os.replace('new', 'result')
with open('/work/result', 'rb') as f:
    assert f.read() == b'Linux worker persisted\n'
dirfd = os.open('.', os.O_RDONLY | os.O_DIRECTORY)
os.fsync(dirfd)
os.close(dirfd)
for name in ['/work/../not-allowed', '/usr/bin/new']:
    try:
        open(name, 'w')
    except OSError as e:
        assert e.errno in (errno.EACCES, errno.EPERM, errno.EROFS), e
    else:
        raise AssertionError(name)
print('Linux CPython: writable delegation and read-only runtime passed', flush=True)


def exchange(family, address):
    with socket.socket(family) as listener, socket.socket(family) as client:
        listener.bind(address)
        listener.listen(4)
        client.settimeout(5)
        client.connect(listener.getsockname())
        peer, remote = listener.accept()
        with peer:
            peer.settimeout(5)
            client.sendall(b'hello')
            assert peer.recv(16) == b'hello'
            peer.sendall(b'world')
            assert client.recv(16) == b'world'
            if family == socket.AF_UNIX:
                with open('result', 'rb') as f:
                    assert socket.send_fds(client, [b'R'], [f.fileno()]) == 1
                # Python 3.13 recv_fds does not forward its flags argument.
                tag, control, flags, _ = peer.recvmsg(
                    1, socket.CMSG_SPACE(4), socket.MSG_CMSG_CLOEXEC
                )
                assert control[0][:2] == (socket.SOL_SOCKET, socket.SCM_RIGHTS)
                fds = array.array('i', control[0][2])
                assert tag == b'R' and len(fds) == 1 and not os.get_inheritable(fds[0])
                with os.fdopen(fds[0], 'rb') as f:
                    assert f.read() == b'Linux worker persisted\n'


exchange(socket.AF_UNIX, '/work/local')
os.unlink('local')
print('Linux CPython: pathname sockets and explicit descriptor transfer passed', flush=True)
exchange(socket.AF_INET, ('127.0.0.1', 0))
exchange(socket.AF_INET6, ('::1', 0))
print('Linux CPython: network-srv IPv4 and IPv6 passed', flush=True)


# Use real OpenSSL records over the Linux ABI network path. Exercise partial
# records in both directions and propagate server errors through the future.
def tls(request, connection):
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain('/peer.pem', '/peer.key')
    connection.settimeout(5)
    with context.wrap_socket(connection, server_side=True) as stream:
        with stream.makefile('rb') as source:
            assert source.read(len(request)) == request
        stream.sendall(request[::-1])


with socket.socket() as listener, ThreadPoolExecutor(max_workers=1) as executor:
    listener.bind(('127.0.0.1', 0))
    listener.listen(1)
    data = bytes(range(256)) * 129
    context = ssl.create_default_context(cafile='/peer.pem')
    with socket.create_connection(listener.getsockname(), timeout=5) as client:
        connection, _ = listener.accept()
        sent = executor.submit(tls, data, connection)
        with context.wrap_socket(client, server_hostname='localhost') as stream:
            assert stream.getpeercert() and stream.version()
            stream.sendall(data)
            with stream.makefile('rb') as source:
                assert source.read(len(data)) == data[::-1]
        sent.result(timeout=5)
print('Linux CPython: verified TLS over network-srv passed', flush=True)


# A controlled DNS upstream proves getaddrinfo uses network-srv. There is
# no resolv.conf and glibc has no independent nameserver fallback.
queries = set()
with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as server:
    server.bind(('127.0.0.1', 5353))
    server.settimeout(5)

    def respond():
        while len(queries) != 2:
            request, peer = server.recvfrom(4096)
            end = request.index(b'\0', 12) + 1
            kind, cls = struct.unpack_from('!HH', request, end)
            assert cls == 1 and kind in (1, 28)
            assert request[12:end].lower() == b'\x07example\x04test\x00'
            data = (
                socket.inet_pton(socket.AF_INET, '192.0.2.7')
                if kind == 1
                else socket.inet_pton(socket.AF_INET6, '2001:db8::7')
            )
            reply = request[:2] + struct.pack('!5H', 0x8180, 1, 1, 0, 0)
            reply += (
                request[12 : end + 4] + struct.pack('!HHHIH', 0xC00C, kind, 1, 60, len(data)) + data
            )
            server.sendto(reply, peer)
            queries.add(kind)

    worker = threading.Thread(target=respond)
    worker.start()
    addresses = socket.getaddrinfo('example.test.', 80, type=socket.SOCK_STREAM)
    worker.join()
    assert queries == {1, 28}
    assert {a[-1][0] for a in addresses} == {'192.0.2.7', '2001:db8::7'}, addresses
    assert socket.gethostbyname('example.test.') == '192.0.2.7'
    assert socket.gethostbyaddr('127.0.0.1')[0] == 'localhost'
print('Linux CPython: glibc NSS via network-srv A/AAAA, UDP and reverse hosts passed', flush=True)
