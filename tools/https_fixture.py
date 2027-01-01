# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Local TLS peer and real native curl/wget checks; no external network required."""
import contextlib
import hashlib
import json
import os
import re
import statistics
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import ssl
import socket
import time
import subprocess
import tempfile
import threading
from httpget_fixture import guest_command, dns_server

PAYLOAD = b'Tunix verified HTTPS payload\n' * 1024
LARGE = bytes(range(256)) * (64 * 4096)


def certificate(work):
    cert, key = work / 'peer.pem', work / 'peer.key'
    subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes',
                    '-keyout', str(key), '-out', str(cert), '-days', '2',
                    '-subj', '/CN=tunix-https.test', '-addext',
                    'subjectAltName=DNS:tunix-https.test,DNS:tunix-http.test,IP:10.0.2.2,IP:fec0::2,IP:127.0.0.1,IP:::1'],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    return cert, key


@contextlib.contextmanager
def http2_server(work, *, registry=False):
    script = Path(__file__).resolve().parents[1] / 'tests/ports/https-h2.cjs'
    with subprocess.Popen(['node', script, *(['--registry'] if registry else [])], cwd=work, stdout=subprocess.PIPE, text=True) as peer:
        try:
            yield int(peer.stdout.readline())
        finally:
            peer.terminate()


@contextlib.contextmanager
def server(*, benchmark=False, output=None, pins="1,2", helpers="0,8,16,24"):
    """Use an ephemeral test root/leaf, never install its private key in Tunix."""
    with tempfile.TemporaryDirectory(prefix='tunix-https-') as work:
        work = Path(work)
        cert, key = certificate(work)

        class Handler(BaseHTTPRequestHandler):
            protocol_version = 'HTTP/1.1'

            def log_message(self, *_):
                pass

            def handle(self):
                try:
                    super().handle()
                except (BrokenPipeError, ConnectionResetError):
                    pass  # Expected when a negative trust/hostname test closes TLS.

            def do_GET(self):
                self.send_response(200)
                data = LARGE if self.path == '/large' else b'partial' if self.path == '/truncated' else PAYLOAD
                self.send_header('Content-Length', '999' if self.path == '/truncated' else str(len(data)))
                self.send_header('Connection', 'close')
                self.end_headers()
                try:
                    self.wfile.write(data)
                except (BrokenPipeError, ConnectionResetError):
                    pass
                self.close_connection = True

        plain = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
        plain_worker = threading.Thread(target=plain.serve_forever, daemon=True)
        plain_worker.start()
        peer = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.minimum_version = ssl.TLSVersion.TLSv1_2
        context.load_cert_chain(cert, key)
        peer.socket = context.wrap_socket(peer.socket, server_side=True)
        class IPv6Server(ThreadingHTTPServer):
            address_family = socket.AF_INET6
        peer6 = IPv6Server(('::1', peer.server_port), Handler)
        peer6.socket = context.wrap_socket(peer6.socket, server_side=True)
        worker6 = threading.Thread(target=peer6.serve_forever, daemon=True)
        worker6.start()
        worker = threading.Thread(target=peer.serve_forever, daemon=True)
        worker.start()
        previous_affinity = os.sched_getaffinity(0)
        try:
            if benchmark:
                # Keep the TLS peer on helper CPUs for both host/guest samples.
                for task in Path('/proc/self/task').iterdir():
                    os.sched_setaffinity(int(task.name), set(map(int, helpers.split(','))))
                samples = []
                for _ in range(4):
                    value = subprocess.check_output(['taskset', '-c', pins.split(',')[0],
                        'curl', '--noproxy', '*', '-fsS', '--cacert', str(cert),
                        '-o', '/dev/null', '-w', '%{time_total}',
                        f'https://127.0.0.1:{peer.server_port}/large'], text=True)
                    samples.append(float(value))
                output.write_text(json.dumps(dict(bytes=len(LARGE), warmup=samples[0],
                    seconds=samples[1:], median=statistics.median(samples[1:]),
                    client_version=subprocess.check_output(['curl', '--version'], text=True),
                    client_cpu=int(pins.split(',')[0]), helper_cpus=helpers), indent=2)+'\n')
            # The child harness must see the full allowed host CPU set when
            # validating its explicit vCPU assignments. Peer threads stay pinned.
            os.sched_setaffinity(0, previous_affinity)
            with http2_server(work) as h2_port:
                yield peer.server_port, cert, plain.server_port, h2_port
        finally:
            plain.shutdown()
            plain.server_close()
            plain_worker.join()
            peer.shutdown()
            peer.server_close()
            worker.join()
            peer6.shutdown()
            peer6.server_close()
            worker6.join()
            os.sched_setaffinity(0, previous_affinity)


def exercise(qmp, serial, port, *, benchmark=False, internet=False, http_port=0, h2_port=0):
    """Exercise seed/threading, TLS negotiation, trust and hostname enforcement."""
    command = lambda line, marker: guest_command(qmp, serial, line, marker)
    results = [command('/usr/bin/wave6-smoke', 'Wave6 crypto/TLS/native pthread suite passed:')]
    url = f'https://10.0.2.2:{port}/payload'
    h2 = f'https://10.0.2.2:{h2_port}'
    curl = 'curl -fsS --http2 --max-time 15 --cacert /etc/ssl/test-peer.pem'
    results.append(command(
        f'{curl} --parallel --parallel-max 2 -o /home/first -o /home/second {h2}/one {h2}/two '
        '&& grep -qx h2/one /home/first && grep -qx h2/two /home/second && echo HTTP2-multiplexed',
        '\nHTTP2-multiplexed'))
    results.append(command(f"{curl} -w 'protocol=%{{http_version}}\\n' -o /dev/null {url}",
                           'protocol=1.1'))
    for protocol in ('--tlsv1.2 --tls-max 1.2', '--tlsv1.3'):
        results.append(command(f'curl -fsS {protocol} --cacert /etc/ssl/test-peer.pem -o /home/curl-https {url} && echo TLS-download-ok', '\nTLS-download-ok'))
    results.append(command(f'wget -q --ca-certificate=/etc/ssl/test-peer.pem -O /home/wget-https {url} && echo wget-https-ok', '\nwget-https-ok'))
    results.append(command('cmp /home/curl-https /home/wget-https && echo HTTPS-bytes-match', '\nHTTPS-bytes-match'))
    results.append(command('sha256sum /home/curl-https', hashlib.sha256(PAYLOAD).hexdigest()))
    results.append(command(f'curl -s -o /dev/null {url}; echo curl-untrusted=$?', 'curl-untrusted=60'))
    results.append(command(f'wget -q -O /dev/null {url}; echo wget-untrusted=$?', 'wget-untrusted=5'))
    results.append(command('openssl verify -attime 4102444800 -CAfile /etc/ssl/test-peer.pem /etc/ssl/test-peer.pem; echo expired=$?', 'expired=2'))
    wrong = f'https://wrong.test:{port}/payload'
    results.append(command(f'curl -s --cacert /etc/ssl/test-peer.pem --resolve wrong.test:{port}:10.0.2.2 -o /dev/null {wrong}; echo curl-hostname=$?', 'curl-hostname=60'))
    for _ in range(20):
        configured = command('ip -6 addr show', None)
        if 'fec0:' in configured and 'state=2' in configured:
            break
        time.sleep(.1)
    else:
        raise RuntimeError('IPv6 SLAAC did not become usable: ' + configured)
    url6 = f'https://[fec0::2]:{port}/payload'
    results.append(command(f'curl -6 -fsS --cacert /etc/ssl/test-peer.pem -o /home/curl-https6 {url6} && echo curl-ipv6-ok', '\ncurl-ipv6-ok'))
    results.append(command(f'wget -6 -q --ca-certificate=/etc/ssl/test-peer.pem -O /home/wget-https6 {url6} && echo wget-ipv6-ok', '\nwget-ipv6-ok'))
    results.append(command('cmp /home/curl-https6 /home/wget-https6 && cmp /home/curl-https /home/curl-https6 && echo IPv6-bytes-match', '\nIPv6-bytes-match'))
    with dns_server(ipv6=True) as (dns_port, queries):
        command(f'ip -6 dns set [fec0::2]:{dns_port}', None)
        for family in ('-4', '-6'):
            named = f'https://tunix-http.test:{port}/payload'
            results.append(command(f'curl {family} -fsS --cacert /etc/ssl/test-peer.pem -o /dev/null {named} && echo DNS-curl-ok', '\nDNS-curl-ok'))
            results.append(command(f'wget {family} -q --ca-certificate=/etc/ssl/test-peer.pem -O /dev/null {named} && echo DNS-wget-ok', '\nDNS-wget-ok'))
        if 1 not in queries or 28 not in queries:
            raise RuntimeError('Native DNS did not exchange both A and AAAA queries')
    command('ip -6 dns clear', None)
    command('ip dns set 10.0.2.3', None)
    for client, options in [('curl', '-fsS --max-time 15 --cacert'),
                            ('wget', '-q --tries=1 --timeout=15 --ca-certificate')]:
        destination = '-o' if client == 'curl' else '-O'
        text = command(f'{client} {options} /etc/ssl/test-peer.pem {destination} /home/truncated-{client} https://10.0.2.2:{port}/truncated; echo truncated-status=$?', 'truncated-status=')
        match = re.search(r'truncated-status=(\d+)', text)
        if not match or int(match[1]) not in ((18, 56) if client == 'curl' else (4,)):
            raise RuntimeError('Truncated TLS transfer was not rejected: ' + text)
    if internet:
        results.append(command('curl -4 -fsS --max-time 30 -o /home/public-curl https://example.com/ && echo public-curl-ok', '\npublic-curl-ok'))
        results.append(command('wget -4 -q --tries=1 --timeout=30 -O /home/public-wget https://example.com/ && echo public-wget-ok', '\npublic-wget-ok'))
    if benchmark:
        samples = []
        for _ in range(4):
            text = command(f"curl -fsS --cacert /etc/ssl/test-peer.pem -o /dev/null -w 'HTTPS-bench seconds=%{{time_total}} bytes=%{{size_download}}\\n' https://10.0.2.2:{port}/large", 'HTTPS-bench seconds=')
            match = re.search(r'HTTPS-bench seconds=([0-9.]+) bytes=([0-9]+)', text)
            if not match or int(match[2]) != len(LARGE) or float(match[1]) <= 0:
                raise RuntimeError('Missing/invalid HTTPS measurement: ' + text)
            samples.append(float(match[1]))
        http_samples = []
        for _ in range(4):
            text = command(f"curl -fsS -o /dev/null -w 'HTTP-bench seconds=%{{time_total}} bytes=%{{size_download}}\\n' http://10.0.2.2:{http_port}/large", 'HTTP-bench seconds=')
            match = re.search(r'HTTP-bench seconds=([0-9.]+) bytes=([0-9]+)', text)
            if not match or int(match[2]) != len(LARGE) or float(match[1]) <= 0:
                raise RuntimeError('Missing/invalid HTTP measurement: ' + text)
            http_samples.append(float(match[1]))
        wget_samples = []
        for _ in range(4):
            text = command(f'wave6-smoke --time /usr/bin/wget -q --tries=1 --timeout=30 --ca-certificate=/etc/ssl/test-peer.pem -O /dev/null https://10.0.2.2:{port}/large', 'Wave6 elapsed_ns=')
            match = re.search(r'Wave6 elapsed_ns=(\d+)', text)
            if not match:
                raise RuntimeError('Missing Wget measurement: ' + text)
            wget_samples.append(int(match[1]) / 1e9)
        serial.with_suffix('.https-performance.json').write_text(json.dumps(dict(
            bytes=len(LARGE), warmup=samples[0], seconds=samples[1:],
            median=statistics.median(samples[1:]),
            http_seconds=http_samples[1:], http_median=statistics.median(http_samples[1:]),
            wget_seconds=wget_samples[1:], wget_median=statistics.median(wget_samples[1:]),
            transport='curl/OpenSSL -> network-srv -> e1000e -> QEMU NAT'), indent=2)+'\n')
        for mode in ('', 'OPENSSL_ia32cap=0:0 '):
            for algorithm in ('aes-128-gcm', 'sha256'):
                results.append(command(f'{mode}openssl speed -elapsed -seconds 1 -bytes 16384 -evp {algorithm}', '16384 bytes'))
        print('HTTPS 64-MiB guest samples: ' + str(samples), flush=True)
    print('PASS: native OpenSSL, curl HTTP/2 multiplexing and fallback, curl/wget TLS 1.2/1.3, payload equality, unknown CA and hostname refusal')
    command('sync /home/curl-https /home/wget-https && echo TLS-files-synced', '\nTLS-files-synced')
    return '\n'.join(results)
