# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Independent local DNS peers for the production asynchronous transaction engine."""
import socketserver
import struct
import subprocess
import sys
import threading
import time

queries = []
lock = threading.Lock()

def answer(query, index, tcp):
    assert len(query) >= 17
    identity, flags, qd, an, ns, ar = struct.unpack('!6H', query[:12])
    assert flags == 0x100 and qd == 1 and an == ns == 0 and ar in (0, 1)
    at = 12
    labels = []
    while query[at]:
        length = query[at]
        assert 0 < length <= 63
        labels.append(query[at + 1:at + 1 + length].decode('ascii'))
        at += 1 + length
    at += 1
    assert query[at:at + 4] == b'\0\1\0\1'
    end = at + 4
    assert len(query) == end + 11 * ar
    if ar:
        assert query[end:] == b'\0\0)\x04\xd0\0\0\0\0\0\0'
    name = '.'.join(labels)
    with lock:
        queries.append((name, index, tcp, ar))
    question = query[12:end]
    def header(code=0, count=0, truncate=False):
        return struct.pack('!6H', identity, 0x8180 | code | (0x200 if truncate else 0), 1, count, 0, 0) + question
    if name == 'shared.example':
        time.sleep(.08)
    if name in ('drop.example', 'abandon.example'):
        return None
    if name == 'edns.example' and ar:
        return struct.pack('!6H', identity, 0x8001, 0, 0, 0, 0)
    if name == 'failover.example' and index == 0:
        return header(5)
    if name in ('tc.example', 'eof.example', 'large.example') and not tcp and index == 0:
        return header(truncate=True)
    if name == 'referral.example' and index == 0:
        rr = b'\xc0\x0c' + struct.pack('!HHIH', 2, 1, 30, 12) + b'\x02ns\x07example\0'
        return struct.pack('!6H', identity, 0x8180, 1, 0, 1, 0) + question + rr
    if name in ('poison.example', 'alias.example') and (index == 0 or name == 'alias.example'):
        target = b'\x03cdn\x05other\0'
        alias = b'\xc0\x0c' + struct.pack('!HHIH', 5, 1, 5, len(target)) + target
        owner = b'\xc0\x0c' if name == 'poison.example' else target
        address = owner + struct.pack('!HHIH', 1, 1, 60, 4) + bytes((192, 0, 2, 42))
        return header(count=2) + address + alias
    if name == 'nx.example':
        return header(3)
    address = b'\xc0\x0c' + struct.pack('!HHIH', 1, 1, 5, 4) + bytes((192, 0, 2, 42))
    if name == 'large.example' and tcp:
        text = b'\0' + struct.pack('!HHIH', 16, 1, 1, 1) + b'\0'
        return header(count=1001) + address + text * 1000
    return header(count=1) + address

class UDP(socketserver.BaseRequestHandler):
    def handle(self):
        query, sock = self.request
        response = answer(query, self.server.index, False)
        if response is not None:
            if b'malformed' in query:
                wrong = bytearray(response); wrong[0] ^= 1
                sock.sendto(wrong, self.client_address)
                sock.sendto(b'bad', self.client_address)
            sock.sendto(response, self.client_address)

class TCP(socketserver.BaseRequestHandler):
    def handle(self):
        self.request.settimeout(3)
        def read(size):
            data = b''
            while len(data) < size:
                part = self.request.recv(size - len(data))
                assert part
                data += part
            return data
        size, = struct.unpack('!H', read(2))
        query = read(size)
        response = answer(query, self.server.index, True)
        assert response is not None
        if b'eof' in query:
            self.request.sendall(struct.pack('!H', len(response)) + response[:8])
            return
        wrong = bytearray(response); wrong[0] ^= 1
        stream = struct.pack('!H', len(wrong)) + wrong + struct.pack('!H', len(response)) + response
        # Split both the first length header and the body; include a late/wrong ID.
        for fragment in (stream[:1], stream[1:5], stream[5:17], stream[17:]):
            self.request.sendall(fragment)
            time.sleep(.001)

class Server(socketserver.ThreadingTCPServer):
    daemon_threads = True
class Datagram(socketserver.ThreadingUDPServer):
    daemon_threads = True

servers = []
threads = []
try:
    ports = []
    for index in range(2):
        tcp = Server(('127.0.0.1', 0), TCP)
        port = tcp.server_address[1]
        udp = Datagram(('127.0.0.1', port), UDP)
        ports.append(port)
        for server in (tcp, udp):
            server.index = index
            servers.append(server)
            thread = threading.Thread(target=server.serve_forever, kwargs={'poll_interval': .05})
            thread.start(); threads.append(thread)
    subprocess.run([sys.argv[1], *map(str, ports)], check=True, timeout=15)
    assert ('tc.example', 0, True, 1) in queries
    assert ('large.example', 0, True, 1) in queries
    assert ('edns.example', 0, False, 0) in queries
    assert ('failover.example', 1, False, 1) in queries
    assert ('eof.example', 1, False, 1) in queries
    assert ('referral.example', 1, False, 1) in queries
    assert ('poison.example', 1, False, 1) in queries
    assert sum(name == 'drop.example' for name, *_ in queries) == 4
    assert sum(name == 'shared.example' for name, *_ in queries) == 1
    assert sum(name == 'abandon.example' for name, *_ in queries) == 1
    print('DNS peers: real nonblocking UDP/TCP, independent replies, EDNS, failover and partial EOF passed')
finally:
    for server in servers:
        server.shutdown()
    for thread in threads:
        thread.join()
    for server in servers:
        server.server_close()
