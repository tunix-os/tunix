#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2027 Tunix contributors
"""Offline end-to-end fixture with its own DNS root and TLS CA, never in production images."""
import argparse
import contextlib
import re
import shutil
import socketserver
import ssl
import struct
import subprocess
import sys
import tempfile
import threading
import time
from collections import Counter
from pathlib import Path

from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import ec
import dns.dnssec
import dns.flags
import dns.message
import dns.name
import dns.rcode
import dns.rdatatype as rt
import dns.rrset
import h2.config
import h2.connection
import h2.events
import root_image


def key(directory):
    """Reuse only in this disposable fixture's dedicated build directory."""
    directory.mkdir(exist_ok=True, parents=True)
    private = directory / 'key.pem'
    if not private.exists():
        k = ec.generate_private_key(ec.SECP256R1())
        with private.open('xb') as out:
            private.chmod(0o600)
            out.write(k.private_bytes(serialization.Encoding.PEM,
                                      serialization.PrivateFormat.PKCS8, serialization.NoEncryption()))
    k = serialization.load_pem_private_key(private.read_bytes(), password=None)
    public = dns.dnssec.make_dnskey(k.public_key(), 13, flags=257)
    anchor = dns.dnssec.make_ds('.', public, 2)
    target = directory / 'resolver/anchors.hpp'
    content = ('// Disposable test root. Never install or reuse this build.\n'
               'namespace network::resolver {\ninline constexpr const char* built_in_anchors[] = {\n'
               f'    ". IN DS {anchor}",\n' '};\n}\n')
    if not target.exists() or target.read_text() != content:
        target.parent.mkdir(exist_ok=True)
        target.write_text(content)
    return k, public


def guest(args, b, work, script):
    for path in ('etc', 'etc/ssl', 'etc/ssl/certs'):
        (work / 'overlay' / path).chmod(0o755)
    disk = work / 'root.img'
    root_image.create(disk, b / 'userspace', 'busybox', login='autologin', network='user',
                      packages=work / 'overlay',
                      fixture_files=[(script, 'usr/bin/native-build', 0o755)])
    output = b / ('secure' + ('-live' if args.live else '') + ('-uefi' if args.uefi else ''))
    subprocess.run([sys.executable, '-B', 'tools/ahci_test.py', '--profile', 'root',
                    '--shell', '--shell-kind', 'busybox', '--sdk-smoke', '--one-disk', '--nic', '--httpget-nic',
                    'virtio', '--native-product', 'secure-dns', '--memory-mib', '8192',
                    '--vendor', args.vendor, '--root-source', disk,
                    '--executables', b / 'userspace', '--disk',
                    b / 'images' / ('tunix-uefi.img' if args.uefi else 'tunix.img'),
                    '--output', output,
                    *(['--httpget-capture'] if args.live else []),
                    *(['--uefi'] if args.uefi else [])], check=True)
    return output


def live(args, b):
    """Opt-in test of the production build, shipped CA bundle and root anchors."""
    with tempfile.TemporaryDirectory(dir=b) as tmp:
        work = Path(tmp)
        rel = Path('etc/ssl/certs/ca-certificates.crt')
        store = work / 'overlay' / rel
        store.parent.mkdir(parents=True)
        shutil.copyfile(b / 'dns-libs/ports-root' / rel, store)
        store.chmod(0o644)
        output = guest(args, b, work, Path('tests/network_dns_live.sh').resolve())
    capture, = output.glob(f'*-{args.vendor}-*.pcap')

    def traffic(expression):
        return subprocess.check_output(['tcpdump', '-r', capture, '-nn', '-c', '1', expression])

    assert traffic('dst host 1.1.1.1 and tcp dst port 443')
    assert not traffic('dst port 53'), 'unexpected plaintext DNS'
    print('PASS: public HTTPS DNS with local DNSSEC and no plaintext queries')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build', type=Path)
    parser.add_argument('--vendor', required=False, default='amd')
    parser.add_argument('--uefi', action='store_true')
    parser.add_argument('--prepare', action='store_true')
    parser.add_argument('--live', action='store_true')
    args = parser.parse_args()
    b = args.build.resolve()
    if args.live:
        return live(args, b)
    private, public = key(b / 'fixture')
    if args.prepare:
        return
    # Include a real delegation in addition to the deliberately invalid AD
    # and unsigned child cases. Only the root DS is in the guest image.
    child = dns.name.from_text('secure.')
    child_key = ec.generate_private_key(ec.SECP256R1())
    child_dnskey = dns.dnssec.make_dnskey(child_key.public_key(), 13, flags=257)
    queries = Counter()
    paths = Counter()

    def reply(wire, transport):
        message = dns.message.from_wire(wire)
        q, = message.question
        name = q.name.to_text()
        queries[transport, name, q.rdtype] += 1
        print(transport, q, flush=True)
        if transport == 'h2':
            assert message.id == 0
        r = dns.message.make_response(message)
        r.flags |= dns.flags.RA | dns.flags.AD  # deliberately untrustworthy upstream AD
        if message.flags & dns.flags.CD:
            assert message.ednsflags & dns.flags.DO
        if name == 'truncate.wt.' and transport == 'udp':
            r.flags |= dns.flags.TC
            return r.to_wire()

        def sign(section, rr):
            now = int(time.time())
            expiration = now - 300 if name == 'expired.wt.' else now + 86400
            keyset = ((child_key, child, child_dnskey)
                      if rr.name.is_subdomain(child) and rr.rdtype != rt.DS
                      else (private, dns.name.root, public))
            sig = dns.dnssec.sign(rr, *keyset, inception=now - 86400,
                                  expiration=expiration)
            if name == 'bogus.wt.':
                rr = dns.rrset.from_text(name, 60, 'IN', 'A', '192.0.2.99')
            section.extend([rr, dns.rrset.from_rdata(rr.name, rr.ttl, sig)])

        if q.rdtype == rt.DNSKEY and name == '.':
            sign(r.answer, dns.rrset.from_rdata(q.name, 60, public))
        elif q.name == child and q.rdtype == rt.DS:
            sign(r.answer, dns.rrset.from_rdata(child, 60, dns.dnssec.make_ds(child, child_dnskey, 2)))
        elif q.name == child and q.rdtype == rt.DNSKEY:
            sign(r.answer, dns.rrset.from_rdata(child, 60, child_dnskey))
        elif name == 'plain.' and q.rdtype == rt.DS:
            sign(r.authority, dns.rrset.from_text(name, 60, 'IN', 'NSEC', 'z. NS NSEC RRSIG'))
        elif name.endswith('.plain.'):
            r.answer.append(dns.rrset.from_text(q.name, 60, 'IN', 'A', '192.0.2.17'))
        elif name == 'nodata.wt.':
            sign(r.authority, dns.rrset.from_text('.', 60, 'IN', 'SOA', 'ns. hostmaster. 1 60 60 300 60'))
            sign(r.authority, dns.rrset.from_text(name, 60, 'IN', 'NSEC', 'z.wt. TXT NSEC RRSIG'))
        elif q.rdtype in (rt.A, rt.AAAA):
            if name == 'alias.wt.':
                sign(r.answer, dns.rrset.from_text(name, 60, 'IN', 'CNAME', 'target.wt.'))
                name = 'target.wt.'
            ip = '192.0.2.16' if q.rdtype == rt.A else '2001:db8::16'
            sign(r.answer, dns.rrset.from_text(name, 60, 'IN', q.rdtype, ip))
        else:
            r.set_rcode(dns.rcode.SERVFAIL)
        return r.to_wire()

    class UDP(socketserver.BaseRequestHandler):
        def handle(self):
            wire, sock = self.request
            sock.sendto(reply(wire, 'udp'), self.client_address)

    class TCP(socketserver.StreamRequestHandler):
        def handle(self):
            while header := self.rfile.read(2):
                value = reply(self.rfile.read(struct.unpack('!H', header)[0]), 'tcp')
                self.wfile.write(struct.pack('!H', len(value)) + value)

    class TLS(socketserver.BaseRequestHandler):
        def handle(self):
            try:
                with tls.wrap_socket(self.request, server_side=True) as conn:
                    assert conn.selected_alpn_protocol() == 'h2'
                    session = h2.connection.H2Connection(h2.config.H2Configuration(client_side=False))
                    session.initiate_connection()
                    conn.sendall(session.data_to_send())
                    streams = {}
                    while wire := conn.recv(65536):
                        for event in session.receive_data(wire):
                            if isinstance(event, h2.events.RequestReceived):
                                headers = dict(event.headers)
                                assert headers[b':method'] == b'POST'
                                assert headers[b'content-type'] == headers[b'accept'] == b'application/dns-message'
                                assert headers[b':authority'].split(b':')[0] == b'tunix-https.test'
                                streams[event.stream_id] = (headers[b':path'], bytearray())
                            elif isinstance(event, h2.events.DataReceived):
                                session.acknowledge_received_data(event.flow_controlled_length, event.stream_id)
                                streams[event.stream_id][1].extend(event.data)
                            elif isinstance(event, h2.events.StreamEnded):
                                path, body = streams.pop(event.stream_id)
                                paths[path] += 1
                                if path == b'/stall':
                                    continue
                                answer = reply(bytes(body), 'h2')
                                status = 503 if path == b'/error' else 200
                                headers = [(':status', str(status)), ('content-type', 'application/dns-message'),
                                           ('age', '60' if path == b'/aged' else '0')]
                                session.send_headers(event.stream_id, headers)
                                session.send_data(event.stream_id, answer, end_stream=True)
                        conn.sendall(session.data_to_send())
            except (ssl.SSLError, ConnectionError):
                pass  # deliberate certificate rejection or VM exit

    with tempfile.TemporaryDirectory(dir=b) as tmp, contextlib.ExitStack() as stack:
        work = Path(tmp)
        store = work / 'overlay/etc/ssl/certs'
        store.mkdir(parents=True)
        cert, secret = store / 'ca-certificates.crt', work / 'peer.key'
        subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes',
                        '-keyout', str(secret), '-out', str(cert), '-days', '2',
                        '-subj', '/CN=tunix-https.test', '-addext', 'subjectAltName=DNS:tunix-https.test'],
                       check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        cert.chmod(0o644)
        tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        tls.load_cert_chain(cert, secret)
        tls.set_alpn_protocols(['h2'])

        def serve(kind, handler, port=0):
            service = stack.enter_context(kind(('127.0.0.1', port), handler))
            service.daemon_threads = True
            threading.Thread(target=service.serve_forever, daemon=True).start()
            stack.callback(service.shutdown)
            return service.server_address[1]

        port = serve(socketserver.ThreadingTCPServer, TCP)
        serve(socketserver.UDPServer, UDP, port)
        https = serve(socketserver.ThreadingTCPServer, TLS)
        script = work / 'native-build'
        script.write_text(Path('tests/network_dns_protected.sh').read_text()
                          .replace('@PORT@', str(port)).replace('@HTTPS@', str(https)))
        output = guest(args, b, work, script)
    assert queries['tcp', 'truncate.wt.', rt.A]
    for kind in ('udp', 'h2'):
        assert queries[kind, 'secure.', rt.DS] and queries[kind, 'secure.', rt.DNSKEY]
    assert queries['udp', '.', rt.DNSKEY] and queries['h2', '.', rt.DNSKEY]
    assert queries['h2', 'aged.wt.', rt.A] == 2
    assert not queries['udp', 'private.wt.', rt.A]
    assert queries['h2', 'restricted.wt.', rt.A] and not queries['udp', 'restricted.wt.', rt.A]
    assert queries['udp', 'public.wt.', rt.A] and queries['h2', 'public.wt.', rt.A]
    assert all(queries['h2', f'batch{i}.wt.', rt.A] for i in range(1, 5))
    assert queries['h2', 'shared.wt.', rt.A] == 1
    log, = output.glob(f'*-{args.vendor}-*.serial')
    events = re.findall(rb'HTTPS provider (lost|restarted) instance=(\d+)', log.read_bytes())
    assert [event for event, _ in events] == [b'lost', b'restarted'], events
    assert events[0][1] != events[1][1]
    assert queries['h2', 'restarted.wt.', rt.A] and queries['h2', 'recovered.wt.', rt.A]
    assert paths[b'/error'] and paths[b'/stall']
    print('PASS: scoped DNSSEC validation, DoH POST, expiry, cache and failures')


if __name__ == '__main__':
    main()
