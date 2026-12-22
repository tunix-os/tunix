#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Exercise the production HTTP client against fragmented hostile HTTP peers."""
from pathlib import Path
import socket
import subprocess
import tempfile
import threading
import sys
import time

binary = str(Path(sys.argv[1]).resolve())
payload = bytes(range(256)) * 8192

with tempfile.TemporaryDirectory(prefix='tunix-httpget-') as tmp:
    output = Path(tmp) / 'download.iso'
    def run(response, good=True, expected=b'', options=(), stall=False, occupied=False,
            hostname='example.test', override=True, ipv6=False):
        output.write_bytes(b'previous file')
        partial = Path(str(output) + '.part')
        if occupied:
            partial.write_bytes(b'another download')
        server = socket.socket(socket.AF_INET6 if ipv6 else socket.AF_INET)
        server.bind(('::1' if ipv6 else '127.0.0.1', 0))
        server.listen(1)
        port = server.getsockname()[1]
        received = []
        def peer():
            connection, _ = server.accept()
            with connection:
                request = b''
                while b'\r\n\r\n' not in request:
                    request += connection.recv(1024)
                received.append(request)
                try:
                    # Framing frequently crosses socket-read boundaries.
                    for at in range(0, min(128, len(response)), 3):
                        connection.sendall(response[at:min(at + 3, 128)])
                    connection.sendall(response[128:])
                    if stall:
                        time.sleep(3)
                except (BrokenPipeError, ConnectionResetError):
                    pass
            server.close()
        thread = threading.Thread(target=peer, daemon=True)
        thread.start()
        address = ['--address', '::1' if ipv6 else '127.0.0.1'] if override else []
        result = subprocess.run([binary, '-o', str(output), *address,
                                 '--timeout', '2', *options, f'http://{hostname}:{port}/image.iso?q=1'],
                                capture_output=True, timeout=10)
        thread.join(3)
        assert not thread.is_alive()
        assert (result.returncode == 0) == good, result.stderr
        assert output.read_bytes() == (expected if good and '--discard' not in options else b'previous file'), result.stderr
        if '--stats' in options:
            assert b'httpget-stats bytes=' in result.stderr, result.stderr
        if '--discard' in options:
            assert b'write_calls=0 write_ns=0 fsync_ns=0' in result.stderr, result.stderr
        if occupied:
            assert partial.read_bytes() == b'another download'
            partial.unlink()
        else:
            assert not partial.exists()
        assert f'Host: {hostname}:{port}\r\n'.encode() in received[0]
        assert received[0].startswith(b'GET /image.iso?q=1 HTTP/1.1\r\n')
    run(b'HTTP/1.1 200 OK\r\nContent-Length: ' + str(len(payload)).encode() + b'\r\n\r\n' + payload, True, payload)
    run(b'HTTP/1.1 200 OK\r\nContent-Length: ' + str(len(payload)).encode() + b'\r\n\r\n' + payload,
        True, payload, hostname='localhost', override=False)
    run(b'HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\nipv6', True, b'ipv6',
        hostname='[::1]', override=False, ipv6=True)
    run(b'HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\nipv6', True, b'ipv6',
        hostname='example.test', ipv6=True, options=('-6',))
    for size in ['1', '4096', '65536', '1048576']:
        run(b'HTTP/1.1 200 OK\r\nContent-Length: ' + str(len(payload)).encode() + b'\r\n\r\n' + payload,
            True, payload, options=('--stats', '--write-buffer', size))
    run(b'HTTP/1.1 200 OK\r\nContent-Length: ' + str(len(payload)).encode() + b'\r\n\r\n' + payload,
        options=('--stats', '--discard'))
    run(b'HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\nshort', False,
        options=('--write-buffer', '65536'))
    run(b'HTTP/1.0 200 OK\r\n\r\nbody\x00bytes', True, b'body\x00bytes')
    run(b'HTTP/1.1 103 Early Hints\r\nLink: x\r\n\r\nHTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3;x=y\r\nabc\r\n2\r\n\x00z\r\n0\r\nX-Check: yes\r\n\r\n', True, b'abc\x00z')
    run(b'HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n', True)
    for headers, body in [
        (b'Content-Length: 100', b'short'),
        (b'Content-Length: 4294967297', b'short'),
        (b'Content-Length: 18446744073709551616', b''),
        (b'Content-Length: 1\r\nContent-Length: 2', b'ab'),
        (b'Content-Length: 1\r\nTransfer-Encoding: chunked', b'0\r\n\r\n'),
        (b'Transfer-Encoding: gzip', b''),
        (b'Content-Encoding: gzip', b''),
        (b'Content-Length : 1', b'a'),
        (b'Content-Length: 1\x00x', b'a'),
        (b'Transfer-Encoding: chunked', b'3\r\nab'),
        (b'Transfer-Encoding: chunked', b'1\r\nxBAD'),
        (b'Transfer-Encoding: chunked', b'0\r\nContent-Length: 5\r\n\r\n'),
        (b'Transfer-Encoding: chunked', b'10000000000000000\r\n'),
        (b'X-Oversized: ' + b'a' * 9000, b''),
    ]:
        run(b'HTTP/1.1 200 OK\r\n' + headers + b'\r\n\r\n' + body, False)
    run(b'HTTP/1.1 302 Found\r\nLocation: https://example.test/a\r\nContent-Length: 0\r\n\r\n', False)
    run(b'HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\nx', False, stall=True)
    run(b'HTTP/1.1 200 OK\r\nContent-Length: 1\r\n\r\nx', False, occupied=True)
    run(b'HTTP/1.1 404 Not Found\r\nContent-Length: 4\r\n\r\nnope', False)
    for url in ['https://example.test/a', 'http://user@host/a', 'http://host:0/a',
                'http://host:65536/a', 'http://host/a\r\nInjected: x', 'http://host/a#b',
                'http://[bad::ipv6]/', 'http://[::1]:bad/', 'http://[::1/', 'http:///a']:
        result = subprocess.run([binary, url], capture_output=True)
        assert result.returncode == 2, (url, result.stderr)
print('httpget: streaming binary/length/chunked/EOF, malformed framing, redirects and URL validation passed')
