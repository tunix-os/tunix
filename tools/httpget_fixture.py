"""Deterministic host-local HTTP peer for the protected NIC/ext2 integration test."""
import contextlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import threading
import socket
import struct
import time
from iommu_test import qmp_commands
from smoke import SGR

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
def server():
    instance = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    thread = threading.Thread(target=instance.serve_forever, daemon=True)
    thread.start()
    try:
        yield instance.server_port
    finally:
        instance.shutdown()
        instance.server_close()
        thread.join()

@contextlib.contextmanager
def dns_server():
    """Controlled DNS over the actual guest NIC/NAT path, with no external DNS."""
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(('127.0.0.1', 0))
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
                assert b'.'.join(labels) == b'tunix-http.test' and klass == 1 and kind == 1
                queries.append(kind)
                answer = bytes.fromhex('c00c000100010000001e0004') + bytes([10, 0, 2, 2])
                response = packet[:2] + struct.pack('!HHHHH', 0x8180, 1, 1, 0, 0) + packet[12:at] + answer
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

def exercise(qmp, serial, port, profile=False, storage=False, storage_large=0, sysctls=(), profile_large=False, streams=0, owner_profile=False, dhcp=False, lease_peer=None):
    def command(line, expected=None):
        start = len(serial.read_bytes())
        mapping = {' ': 'spc', '-': 'minus', '.': 'dot', '/': 'slash', ':': 'shift-semicolon', '&': 'shift-7', '=': 'equal', '_': 'shift-minus'}
        for char in line:
            qmp_commands(qmp, [('human-monitor-command', {'command-line': 'sendkey ' + mapping.get(char, char) + ' 10'})])
            time.sleep(.025)
        qmp_commands(qmp, [('human-monitor-command', {'command-line': 'sendkey ret 10'})])
        deadline = time.monotonic() + (300 if profile_large else 150)
        while time.monotonic() < deadline:
            text = SGR.sub(b'', serial.read_bytes()[start:]).decode(errors='replace')
            if 'tunix$ ' in text:
                if expected and expected not in text:
                    raise RuntimeError('HTTP guest command failed: ' + text)
                if '[panic]' in text or 'FAILED' in text:
                    raise RuntimeError('HTTP guest failure: ' + text)
                return text
            time.sleep(.025)
        raise RuntimeError('HTTP guest command timeout: ' + line)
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
        first = wait_dhcp('bound', '10.0.2.15/24')
        assert 'mtu 1400' in first and 'dns 10.0.2.2' in first, first
        command('resolve -4 lease.test', '10.0.2.2')
        # The peer keeps the SYN unanswered. Lease expiry must wake connect
        # with EADDRNOTAVAIL while the application's descriptor is still open.
        command('httpget --timeout 45 -o /home/unreachable http://10.0.2.2/test', 'errno=99')
        result = command('ip addr show')
        assert '127.0.0.1/8 dev lo' in result and '10.0.2.15' not in result, result
        assert '0.0.0.0/0' not in command('ip route show')
        assert lease_peer.error is None, lease_peer.error
        events = lease_peer.events
        assert events.count('probe') == 3 and events.count('announcement') == 2, events
        for expected in ('discover', 'request', 'dns', 'syn', 'renew', 'rebind'):
            assert expected in events, events
        print('PASS: DHCP short lease, learned DNS, renew/rebind and bound TCP expiry', flush=True)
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
        for _ in range(2):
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
    command('sync')


def verify_storage_pattern(data, alternate=False):
    """Check every byte using the pattern's 64-KiB repetition within each MiB."""
    base = bytes((i ^ (i >> 8)) & 255 for i in range(65536)) * 16
    view = memoryview(data)
    for start in range(0, len(view), len(base)):
        key = ((start >> 20) & 255) ^ (0x5a if alternate else 0)
        expected = base.translate(bytes(i ^ key for i in range(256)))
        if view[start:start + len(base)] != expected[:min(len(base), len(view) - start)]:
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
