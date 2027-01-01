# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""An independent TLS endpoint over the actual QEMU NIC and Tunix resolver."""

from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import select
import shutil
import socket
import ssl
import subprocess
from threading import Thread

from fixtures import TESTS, certificates
from httpget_fixture import dns_server


@contextmanager
def http2_peer(work):
    """Also cover HTTP/2 with a separate TLS implementation when Node is installed."""
    node = shutil.which('node')
    if not node:
        print('SKIP: HTTP/2 peer needs host Node.js')
        yield None
        return
    with subprocess.Popen([node, TESTS / 'http2.cjs'], cwd=work, text=True,
                          stdout=subprocess.PIPE) as peer:
        try:
            if not select.select([peer.stdout], [], [], 15)[0]:
                raise RuntimeError('HTTP/2 test peer did not start')
            yield int(peer.stdout.readline())
        finally:
            peer.terminate()
    streams = (work / 'streams').read_text().splitlines()
    if not {'/', '/style.css', '/paint.js'}.issubset(streams):
        raise RuntimeError('missing HTTP/2 requests')
    lookups = (work / 'lookups').read_text().splitlines()
    for mode in ('native', 'trr'):
        if f'/{mode} {mode}.tunix-http.test 1' not in lookups:
            raise RuntimeError(f'missing {mode} DNS over HTTPS lookup')
    print('Firefox system and browser DNS over HTTPS confirmed')
    print('Firefox HTTP/2, TLS 1.3, GPC and gzip:', streams)


@contextmanager
def host_peer(work, runner):
    requests = []
    unrelated = []
    # Use the fixture resolver to see whether speculative traffic escapes
    # the default policy. Keep normal security and add-on checks independent.
    speculative = {b'preconnect.test', b'dns-prefetch.test', b'prefetch.test'}
    # Larger than the inline socket offer. The last byte must be delivered to
    # compile the script, and its output must actually be visible in the PNG.
    bodies = {
        '/': ('text/html', b'<!doctype html><head>'
              b'<link rel="dns-prefetch" href="//dns-prefetch.test">'
              b'<link rel="preconnect" href="https://preconnect.test">'
              b'<link rel="prefetch" href="https://prefetch.test/unused">'
              b'</head><body style="margin:0;background:#254277">'
              b'<canvas></canvas><script src="/paint.js"></script>'),
        '/paint.js': ('text/javascript', b'/*' + b'X' * (512 * 1024) + b'*/'
                      b'if (isSecureContext && navigator.globalPrivacyControl) {'
                      b'const g = document.querySelector("canvas").getContext("2d");'
                      b'g.fillStyle="#60c280";g.fillRect(0,0,100,100);}'),
    }

    class Handler(BaseHTTPRequestHandler):
        protocol_version = 'HTTP/1.1'

        def do_GET(self):
            if self.path not in bodies:
                self.send_error(404)
                return
            requests.append((self.path, self.connection.version(), self.headers.get('Sec-GPC')))
            content_type, body = bodies[self.path]
            self.send_response(200)
            self.send_header('Content-Type', content_type)
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    hostname = 'tunix-http.test'
    certificates(work, f'DNS:{hostname},DNS:*.{hostname}')
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.minimum_version = ssl.TLSVersion.TLSv1_3
    context.load_cert_chain(work / 'site.crt', work / 'site.key')
    with (dns_server(unrelated=unrelated) as (port, queries), http2_peer(work) as h2,
          socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp,
          ThreadingHTTPServer(('127.0.0.1', 0), Handler) as server):
        udp.bind(('127.0.0.1', 0))
        server.socket = context.wrap_socket(server.socket, server_side=True)
        thread = Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            # Change resolver policy in the boot fixture only. The regular
            # build-user runner then drops all groups and uid before Firefox.
            wrapper = work / 'network'
            extra = ''
            if h2:
                extra = (
                    "cat > /tmp/dns-policy <<'EOF'\n"
                    f'nameserver 10.0.2.2:{port}\n'
                    f'doh 10.0.2.2:{h2} https://resolver.{hostname}/native\n'
                    f'route native.{hostname} 1\nEOF\n'
                    'ip dns load /tmp/dns-policy\n'
                    f'export FIREFOX_HTTP2={hostname}:{h2}\n')
            wrapper.write_text('#!/bin/sh\nset -eu\n'
                               f'ip dns set 10.0.2.2:{port}\n'
                               f'export FIREFOX_UDP_PORT={udp.getsockname()[1]}\n'
                               f'export FIREFOX_URL=https://{hostname}:{server.server_port}/\n'
                               f'{extra}'
                               'exec /usr/bin/ordinary-user\n')
            yield [(wrapper, 'usr/bin/native-build', 0o755), (runner, 'usr/bin/ordinary-user'),
                   (work / 'issuer.crt', 'etc/ssl/certs/ca-certificates.crt', 0o644)]
        finally:
            server.shutdown()
            thread.join()
            print('Firefox NIC, DNS and TLS:', queries, requests, 'other DNS:',
                  sorted(set(unrelated)))
        if not queries or any((path, 'TLSv1.3', '1') not in requests for path in bodies):
            raise RuntimeError('missing native DNS, TLS 1.3 or Global Privacy Control')
        if select.select([udp], [], [], 0)[0]:
            raise RuntimeError('fragmentable datagrams escaped IPv4 ID recovery during DNS')
        if issued := speculative.intersection(unrelated):
            raise RuntimeError(f'unexpected speculative DNS: {sorted(issued)}')
        if issued := {name for name in unrelated if name.endswith(b'.tunix-http.test')}:
            raise RuntimeError(f'encrypted name reached plain DNS: {sorted(issued)}')
