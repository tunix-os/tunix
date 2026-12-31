# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Deterministic host-local HTTP peer for the protected NIC and filesystem integration test."""
import contextlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import threading
import socket
import struct
import time
from iommu_test import qmp_commands
from smoke import SGR
from terminal_fixture import Keyboard, has_shell_prompt

PAYLOAD = bytes(range(256)) * 32768  # 8 MiB: far beyond every TCP/shared queue.
CHUNKED = bytes(range(256)) * 19

class Handler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    def log_message(self, *_):
        pass
    def do_GET(self):
        if self.path == '/truncated':
            self.send_response(200)
            self.send_header('Content-Length', '999')
            self.send_header('Connection', 'close')
            self.end_headers()
            self.wfile.write(b'incomplete')
        elif self.path == '/chunked':
            self.send_response(200)
            self.send_header('Transfer-Encoding', 'chunked')
            self.send_header('Connection', 'close')
            self.end_headers()
            for at in range(0, len(CHUNKED), 93):
                data = CHUNKED[at:at + 93]
                self.wfile.write(f'{len(data):x}\r\n'.encode() + data + b'\r\n')
            self.wfile.write(b'0\r\nX-Test: done\r\n\r\n')
        else:
            self.send_response(200)
            self.send_header('Content-Length', str(len(PAYLOAD)))
            self.send_header('Connection', 'close')
            self.end_headers()
            self.wfile.write(PAYLOAD)
        self.close_connection = True

@contextlib.contextmanager
def server(ipv6=False):
    class Server(ThreadingHTTPServer):
        address_family = socket.AF_INET6 if ipv6 else socket.AF_INET
    instance = Server(('::1' if ipv6 else '127.0.0.1', 0), Handler)
    thread = threading.Thread(target=instance.serve_forever, daemon=True)
    thread.start()
    try:
        yield instance.server_port
    finally:
        instance.shutdown()
        instance.server_close()
        thread.join()

@contextlib.contextmanager
def dns_server(ipv6=False, hostname=b'tunix-http.test', *, unrelated=None):
    """Controlled DNS over the actual guest NIC/NAT path, with no external DNS."""
    sock = socket.socket(socket.AF_INET6 if ipv6 else socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(('::1' if ipv6 else '127.0.0.1', 0))
    sock.settimeout(.1)
    stop = threading.Event()
    queries = []
    errors = []
    def serve():
        while not stop.is_set():
            try:
                packet, peer = sock.recvfrom(4096)
            except socket.timeout:
                continue
            try:
                at, labels = 12, []
                while packet[at]:
                    size = packet[at]
                    assert size <= 63
                    labels.append(packet[at + 1:at + 1 + size])
                    at += size + 1
                at += 1
                kind, klass = struct.unpack_from('!HH', packet, at)
                at += 4
                name = b'.'.join(labels).lower()
                if unrelated is not None and name != hostname:
                    # Full applications can make unrelated background lookups.
                    # Give a definitive local NXDOMAIN, never forward them.
                    unrelated.append(name)
                    sock.sendto(packet[:2] + struct.pack('!HHHHH', 0x8183, 1, 0, 0, 0)
                                + packet[12:at], peer)
                    continue
                assert name == hostname and klass == 1 and kind in (1, 28)
                queries.append(kind)
                if kind == 1:
                    answer = bytes.fromhex('c00c000100010000001e0004') + bytes([10, 0, 2, 2])
                    counts = (1, 0)
                elif ipv6:
                    import ipaddress
                    answer = bytes.fromhex('c00c001c00010000001e0010') + ipaddress.IPv6Address('fec0::2').packed
                    counts = (1, 0)
                else:
                    soa = b'\x02ns\x04test\0\x0ahostmaster\x04test\0' + struct.pack('!IIIII', 1, 3600, 600, 86400, 30)
                    answer = b'\x04test\0' + struct.pack('!HHIH', 6, 1, 30, len(soa)) + soa
                    counts = (0, 1)
                response = packet[:2] + struct.pack('!HHHHH', 0x8180, 1, *counts, 0) + packet[12:at] + answer
                sock.sendto(response, peer)
            except Exception as error:
                errors.append(error)
                return
    thread = threading.Thread(target=serve, daemon=True)
    thread.start()
    try:
        yield sock.getsockname()[1], queries
    finally:
        stop.set()
        thread.join(2)
        sock.close()
        print(f'DNS fixture: received={len(queries)} errors={errors}', flush=True)
        assert not thread.is_alive() and not errors, errors

def guest_command(qmp, serial, line, expected=None, profile_large=False, *, timeout=None, command=None):
    start = len(serial.read_bytes())
    Keyboard(qmp, command=command).type_text(line + '\n')
    deadline = time.monotonic() + (timeout if timeout is not None else (300 if profile_large else 150))
    while time.monotonic() < deadline:
        text = SGR.sub(b'', serial.read_bytes()[start:]).decode(errors='replace')
        if '[panic]' in text or (expected == 'storage-suite-passed' and
                                 ('periodic checkpoint failed' in text or
                                  'vm: out of memory pid=' in text)):
            raise RuntimeError('guest failed before returning to shell: ' + text)
        if has_shell_prompt(text):
            if expected and expected not in text:
                raise RuntimeError('HTTP guest command failed: ' + text)
            if 'FAILED' in text:
                raise RuntimeError('HTTP guest failure: ' + text)
            return text
        time.sleep(.025)
    raise RuntimeError('HTTP guest command timeout: ' + line)

def exercise(qmp, serial, port, profile=False, storage=False, storage_large=0, sysctls=(),
             profile_large=False, streams=0, owner_profile=False, dhcp=False,
             lease_peer=None, *, passes=2):
    command = lambda line, expected=None: guest_command(qmp, serial, line, expected, profile_large)
    for setting in sysctls:
        name, value = setting.split('=', 1)
        command('sysctl ' + setting, name + ' = ' + str(int(value)))
    if storage:
        # Record actual bounds/generations beside timings, including defaults.
        command('sysctl -d -a', 'vm.file_cache_pages =')
        if streams:
            command(f'fsbench /home/streams {storage_large // streams} parallel {streams}',
                    'fsbench_parallel: verified')
            for name in ('vm.domain_wait_ns', 'vm.domain_read_peak', 'vm.ext2_peak_publishers'):
                command('sysctl ' + name, name + ' =')
            return
        command('fsbench /home/bench 8', 'fsbench: verified')
        command('fsbench /home/bench2 8', 'fsbench: verified')
        for _ in range(3):
            result = command('fsbench /home/bench 8 read & fsbench /home/bench2 8 read & wait', 'fsbench: verified')
            assert result.count('fsbench: verified') == 2, result
        command('fsbench /home/overwrite 2 overwrite', 'fsbench: verified')
        result = command('fsbench /home/parallel1 2 & fsbench /home/parallel2 2 & wait', 'fsbench: verified')
        assert result.count('fsbench: verified') == 2, result
        command(f'fsbench /home/reclaim {storage_large or 8} remove', 'unlink_ns=')
        command('fsbench /home/orphan 8 orphan', 'final_close_ns=')
        command('fsbench /home/truncated 8 truncate', 'truncate_ns=')
        if storage_large:
            command(f'fsbench /home/large {storage_large}' + (' profile' if profile_large else ''), 'fsbench: verified')
        command('sysctl vm.ext2_peak_publishers', 'vm.ext2_peak_publishers =')
        for name in ('vm.domain_wait_ns', 'vm.domain_read_peak', 'vm.cache_refaults',
                     'vm.cache_evictions', 'vm.cache_shard_hits', 'vm.cache_descriptors',
                     'vm.metadata_reclaimed'):
            command('sysctl ' + name, name + ' =')
        # Each fsbench synchronizes file contents and its parent directory before
        # reporting verified; BusyBox sync is not in the reviewed applet set.
        return
    def wait_dhcp(state, address=None):
        for _ in range(12):
            text = command('ip dhcp show en525400123456')
            if f'en525400123456: {state}' in text and (not address or address in text):
                return text
        raise RuntimeError(f'DHCP never reached {state}: {text}')
    if lease_peer:
        try:
            first = wait_dhcp('bound', '10.0.2.15/24')
        except RuntimeError as error:
            raise RuntimeError(f'{error}; DHCP peer events={lease_peer.events}, error={lease_peer.error}') from error
        assert 'mtu 1400' in first and 'dns 10.0.2.2' in first, first
        for i in range(1, 21):
            assert f'dns 198.51.100.{i}\n' in first.replace('\r', ''), first
        routes = command('ip route show')
        for i in range(24):
            assert f'203.0.113.{i}/32 via 10.0.2.2 dev en525400123456' in routes, routes
        command('resolve -4 lease.test', '10.0.2.2')
        # The peer keeps the SYN unanswered. Lease expiry must wake connect
        # with EADDRNOTAVAIL while the application's descriptor is still open.
        command('httpget --timeout 45 -o /home/unreachable http://10.0.2.2/test', 'errno=99')
        result = command('ip addr show')
        assert '127.0.0.1/8 dev lo' in result and '10.0.2.15' not in result, result
        routes = command('ip route show')
        assert '0.0.0.0/0' not in routes and '203.0.113.' not in routes, routes
        assert lease_peer.error is None, lease_peer.error
        events = lease_peer.events
        assert events.count('probe') == 3 and events.count('announcement') == 2, events
        for expected in ('discover', 'request', 'dns', 'syn', 'renew', 'rebind'):
            assert expected in events, events
        print('PASS: DHCP short lease, 24 classless routes, 21 learned DNS servers, renew/rebind and TCP expiry', flush=True)
        return
    if dhcp:
        command('ifquery en525400123456', 'inet dhcp')
        first = wait_dhcp('bound', '10.0.2.15/24')
        assert 'dns 10.0.2.3' in first, first
        command('ip dhcp renew en525400123456', 'en525400123456:')
        second = wait_dhcp('bound', '10.0.2.15/24')
        assert first != second, second
        command('ip dhcp release en525400123456', 'en525400123456:')
        wait_dhcp('disabled')
        assert '10.0.2.15' not in command('ip addr show')
        command('ip dhcp renew en525400123456', 'en525400123456:')
        wait_dhcp('bound', '10.0.2.15/24')
    # Init must apply the generated NAT policy; do not repair it in the test.
    command('ip addr show', '10.0.2.15/24 dev en525400123456')
    command('ip link show', 'en525400123456: UP')
    command('ip route show', '0.0.0.0/0 via 10.0.2.2 dev en525400123456')
    if owner_profile:
        command("sysctl net.profile=1", "net.profile = 1")
    if profile:
        # Same payload/peer as the guest; keep host transfers outside guest timing.
        import subprocess, json
        samples = []
        for _ in range(3):
            samples.append(subprocess.check_output([
                'curl', '--noproxy', '*', '--max-time', '30', '-fsS', '-o', '/dev/null', '-w',
                '%{size_download} %{time_total} %{speed_download}',
                f'http://127.0.0.1:{port}/image.iso'], text=True))
        (serial.parent / 'httpget-linux-baseline.json').write_text(
            json.dumps({'bytes': len(PAYLOAD), 'curl_samples': samples}, indent=2) + '\n')
        for _ in range(passes):
            command(f'httpget --stats --discard http://10.0.2.2:{port}/image.iso', f'discarded {len(PAYLOAD)} bytes')
            for size in (0, 65536):
                command(f'httpget --stats --write-buffer {size} -o /home/fetched.iso http://10.0.2.2:{port}/image.iso', f'saved {len(PAYLOAD)} bytes')
    if owner_profile:
        command("sysctl net.profile=0", "net.profile = 0")
        for name in ("turns", "clocks", "clock_ticks", "control_ticks", "transport_ticks",
                     "direct_ticks", "maintenance_ticks", "wait_ticks", "hints", "waits",
                     "migrations", "rx_frames", "tx_frames", "kicks"):
            command("sysctl net.profile_" + name, "net.profile_" + name + " =")
    command(f'httpget -o /home/fetched.iso http://10.0.2.2:{port}/image.iso', f'saved {len(PAYLOAD)} bytes')
    if not dhcp:
        command('ip dns show', 'nameserver 10.0.2.3:53')
    with dns_server() as (dns_port, queries):
        command(f'ip dns set 10.0.2.2:{dns_port}')
        command('ip dns bind 0 dev en525400123456')
        command('ip dns show', f'nameserver 10.0.2.2:{dns_port}')
        command('resolve -4 tunix-http.test', '10.0.2.2')
        command(f'httpget -o /home/fetched.iso http://tunix-http.test:{port}/image.iso', f'saved {len(PAYLOAD)} bytes')
        assert queries, 'missing actual NIC DNS exchange'
    if dhcp:
        command('ip dns clear')
    else:
        command('ip dns set 10.0.2.3')
        command('ip dns show', 'nameserver 10.0.2.3:53')
    command(f'httpget -o /home/chunked http://10.0.2.2:{port}/chunked', f'saved {len(CHUNKED)} bytes')
    command(f'httpget -o /home/fetched.iso http://10.0.2.2:{port}/truncated', 'download incomplete')
    # httpget synchronizes each completed file and its containing directory.


def exercise6(qmp, serial, port, profile=False):
    """Production IPv6 HTTP through QEMU NAT, with real persistent root writes."""
    command = lambda line, expected=None: guest_command(qmp, serial, line, expected)
    for _ in range(20):
        configured = command('ip -6 addr show')
        if 'fec0:' in configured and 'state=2' in configured:
            break
        time.sleep(.1)
    else:
        raise RuntimeError('IPv6 SLAAC address never became usable: ' + configured)
    command('ip -6 route show', 'fec0::/64')
    budget4 = 'net.ipv4.ipfrag_high_thresh'
    budget6 = 'net.ipv6.ip6frag_high_thresh'
    command('sysctl ' + budget4, budget4 + ' = 4194304')
    command('sysctl ' + budget4 + '=8388608', budget4 + ' = 8388608')
    command('sysctl ' + budget6, budget6 + ' = 4194304')
    command('sysctl ' + budget6 + '=6291456', budget6 + ' = 6291456')
    command('sysctl ' + budget4, budget4 + ' = 8388608')
    command('sysctl ' + budget4 + '=4194304', budget4 + ' = 4194304')
    command('sysctl ' + budget6 + '=4194304', budget6 + ' = 4194304')
    arp_bytes = 'net.ipv4.neigh.unres_qlen_bytes'
    command('sysctl ' + arp_bytes, arp_bytes + ' = 212992')
    command('sysctl ' + arp_bytes + '=262144', arp_bytes + ' = 262144')
    command('sysctl ' + arp_bytes + '=212992', arp_bytes + ' = 212992')
    tx_queue = 'net.ipv4.tx_queue_len'
    command('sysctl ' + tx_queue, tx_queue + ' = 1000')
    command('sysctl ' + tx_queue + '=128', tx_queue + ' = 128')
    command('sysctl ' + tx_queue + '=1000', tx_queue + ' = 1000')
    url = f'http://[fec0::2]:{port}'
    samples = []
    for _ in range(3 if profile else 1):
        samples.append(command(f'httpget -6 --stats --discard {url}/image.iso', f'discarded {len(PAYLOAD)} bytes'))
    command(f'httpget -6 --stats -o /home/fetched.iso {url}/image.iso', f'saved {len(PAYLOAD)} bytes')
    with dns_server(ipv6=True) as (dns_port, queries):
        command(f'ip -6 dns set [fec0::2]:{dns_port}')
        command('resolve -6 tunix-http.test', 'fec0::2')
        command(f'httpget -6 -o /home/fetched.iso http://tunix-http.test:{port}/image.iso', f'saved {len(PAYLOAD)} bytes')
        assert 28 in queries, 'missing actual IPv6 DNS AAAA exchange'
    command('ip -6 dns clear')
    command('ip dns set 10.0.2.3')
    command(f'httpget -6 -o /home/chunked {url}/chunked', f'saved {len(CHUNKED)} bytes')
    command(f'httpget -6 -o /home/fetched.iso {url}/truncated', 'download incomplete')
    # httpget synchronizes each completed file and its containing directory.
    if profile:
        import subprocess, json
        baseline = [subprocess.check_output(['curl', '--noproxy', '*', '-6', '--max-time', '30', '-fsS',
                    '-o', '/dev/null', '-w', '%{size_download} %{time_total} %{speed_download}',
                    f'http://[::1]:{port}/image.iso'], text=True) for _ in range(3)]
        (serial.parent / 'httpget-ipv6-performance.json').write_text(json.dumps(
            {'bytes': len(PAYLOAD), 'guest': samples, 'linux_ipv6': baseline}, indent=2) + '\n')


def verify_storage_pattern(data, alternate=False, offset=0):
    """Independently reconstruct the payload and each little-endian sector tag."""
    assert offset % (1 << 20) == 0
    base = bytearray((i ^ (i >> 8)) & 255 for i in range(65536)) * 16
    view = memoryview(data)
    for start in range(0, len(view), len(base)):
        key = (((offset + start) >> 20) & 255) ^ (0x5a if alternate else 0)
        expected = base.translate(bytes(i ^ key for i in range(256)))
        mask = 0x5a5a5a5a5a5a5a5a if alternate else 0
        size = min(len(base), len(view) - start)
        for pos in range(0, size, 512):
            struct.pack_into('<Q', expected, pos + 504, (offset + start + pos) ^ mask)
        # bytearray compares contiguous buffers as bytes. memoryview on
        # the left would walk each element in Python's generic array logic.
        del expected[size:]
        if expected != view[start:start + size]:
            return False
    return True


def crash_point(qmp, serial):
    """Stop after unsynchronized writes; do not issue a guest sync or clean exit."""
    start = len(serial.read_bytes())
    mapping = {' ': 'spc', '/': 'slash'}
    for char in 'fsbench /home/unsynced 32 crash':
        qmp_commands(qmp, [('human-monitor-command', {'command-line': 'sendkey ' + mapping.get(char, char) + ' 10'})])
        time.sleep(.025)
    qmp_commands(qmp, [('human-monitor-command', {'command-line': 'sendkey ret 10'})])
    deadline = time.monotonic() + 60
    while time.monotonic() < deadline:
        text = SGR.sub(b'', serial.read_bytes()[start:]).decode(errors='replace')
        if 'fsbench: unsynchronized crash point' in text:
            qmp_commands(qmp, [('stop', {})])
            return
        if '[panic]' in text or 'I/O or content verification failed' in text:
            raise RuntimeError('crash preparation failed: ' + text)
        time.sleep(.005)
    raise RuntimeError('unsynchronized crash marker missing')
