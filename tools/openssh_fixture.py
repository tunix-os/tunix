# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Exercise native SSH client and runit-managed server against disposable peers."""
import argparse
import getpass
import hashlib
import os
from pathlib import Path
import select
import shutil
import socket
import subprocess
import sys
import tempfile
import time

from terminal_fixture import Keyboard
import root_image
from httpget_fixture import guest_command


def zero_hash(size):
    digest = hashlib.sha256()
    block = bytes(1 << 20)
    for offset in range(0, size, len(block)):
        digest.update(block[:min(len(block), size - offset)])
    return digest.hexdigest()


def benchmark(peer, key, raw_port, qmp, serial):
    size = 256 << 20
    expected = zero_hash(size)

    def receive(stream, label):
        actual = hashlib.sha256()
        count = 0
        started = time.monotonic()
        first = None
        while True:
            remaining = started + 120 - time.monotonic()
            if remaining <= 0 or not select.select([stream], [], [], remaining)[0]:
                raise RuntimeError(f'{label}: timeout after {count} bytes')
            data = os.read(stream.fileno(), 1 << 20)
            if not data:
                break
            actual.update(data)
            count += len(data)
            if first is None and count >= 1 << 20:
                first = time.monotonic() - started
            if count > size:
                raise RuntimeError(f'{label}: stream exceeds expected length')
        elapsed = time.monotonic() - started
        if count != size or actual.hexdigest() != expected:
            raise RuntimeError(f'{label}: incorrect {count}-byte transfer')
        print(f'{label}: 256 MiB in {elapsed:.3f} s ({256 / elapsed:.2f} MiB/s, first MiB {first:.3f} s)', flush=True)

    profile_tx = bool(os.environ.get('SSH_PROFILE_TX'))
    aes = ('aes128-gcm@openssh.com', 'cat /tmp/ssh-bulk')
    cases = [aes, ('chacha20-poly1305@openssh.com', 'cat /tmp/ssh-bulk'),
             (aes[0], '/usr/bin/ssh-stream-test stdout')]
    samples_only = profile_tx or 'SSH_AES_SAMPLES' in os.environ
    if profile_tx:
        guest_command(qmp, serial, 'sysctl net.profile=1', 'net.profile = 1')
    if samples_only:
        samples = int(os.environ.get('SSH_AES_SAMPLES', '1'))
        if samples < 1:
            raise ValueError('SSH_AES_SAMPLES must be positive')
        cases = [aes] * samples
    for cipher, producer in cases:
        command = [*peer, '-o', 'BatchMode=yes', '-o', 'IdentitiesOnly=yes', '-o', 'Compression=no',
                   '-o', 'ServerAliveInterval=10', '-o', 'ServerAliveCountMax=3', '-i', key, '-c', cipher, 'sshuser@127.0.0.1', producer]
        with subprocess.Popen(command, stdout=subprocess.PIPE) as client:
            try:
                receive(client.stdout, f'Tunix SSH send {cipher} ({producer})')
                if client.wait(timeout=10):
                    raise RuntimeError('SSH client failed')
            finally:
                if client.poll() is None:
                    client.kill()
    if profile_tx:
        guest_command(qmp, serial, 'sysctl net.profile=0')
        counters = ('turns direct_wakes readiness_calls tx_pressure tcp_nic_same_owner '
                    'tcp_nic_cross_owner tx_frames tcp_tx_trains tcp_tx_segments')
        print(guest_command(qmp, serial, f'for k in {counters}; do sysctl net.profile_$k; done'),
              flush=True)
    if samples_only:
        return 'SSH transmit samples completed'
    # Reverse the data flow on the same forwarded sshd connection path. This
    # separates guest send/receive asymmetry from NAT and client/server roles.
    with tempfile.TemporaryFile() as source:
        source.truncate(size)
        command = [arg for arg in peer if arg != '-n']
        command += ['-o', 'BatchMode=yes', '-o', 'IdentitiesOnly=yes', '-o', 'Compression=no',
                    '-i', key, '-c', 'aes128-gcm@openssh.com', 'sshuser@127.0.0.1', 'openssl dgst -sha256']
        started = time.monotonic()
        result = subprocess.run(command, stdin=source, stdout=subprocess.PIPE, timeout=120, check=True)
        elapsed = time.monotonic() - started
        if result.stdout.split()[-1:] != [expected.encode()]:
            raise RuntimeError('wrong digest for Tunix SSH server receive')
        print(f'Tunix SSH server receive AES-GCM: 256 MiB in {elapsed:.3f} s ({256 / elapsed:.2f} MiB/s)', flush=True)
    for credits, mode in ((4, 'serve'), (4, 'nodelay'), (4, 'poll'), (32, 'serve')):
        guest_command(qmp, serial, f'sysctl net.nic.tx_credits={credits}', f'net.nic.tx_credits = {credits}')
        guest_command(qmp, serial, f'/usr/bin/ssh-stream-test {mode} >/tmp/raw-log 2>&1 &')
        guest_command(qmp, serial, 'for i in 1 2 3 4 5; do test -s /tmp/raw-log && break; sleep 1; done; cat /tmp/raw-log', 'plain TCP ready')
        with socket.create_connection(('127.0.0.1', raw_port), timeout=60) as sock, sock.makefile('rb') as reader:
            receive(reader, f'Tunix plain TCP send ({credits} TX credits, {mode})')
        if mode == 'poll':
            print(guest_command(qmp, serial, 'cat /tmp/raw-log', 'stream profile:'), flush=True)
    guest_command(qmp, serial, 'sysctl net.nic.tx_credits=0', 'net.nic.tx_credits = 0')
    report = guest_command(qmp, serial, 'sh /tmp/ssh-client-test', 'native SSH client verified', profile_large=True)
    rates = [line for line in report.splitlines() if line.startswith('Bytes per second:')]
    if len(rates) != 3:
        raise RuntimeError('missing guest SSH client transfer rates')
    for label, rate in zip(('AES-GCM receive', 'ChaCha20 receive', 'AES-GCM send'), rates):
        print(f'Tunix SSH client {label}: {rate}', flush=True)
    return report


def account_switch(qmp, serial, peer, key):
    """Only a foreground SSH PTY may switch accounts. Its timestamp stays local."""
    command = [arg for arg in peer if arg != '-n']
    command += ['-i', key, '-o', 'IdentitiesOnly=yes', '-o', 'BatchMode=yes']
    dest = 'sshuser@127.0.0.1'
    # Keep the ordinary SSH suite's account non-administrative. Test a
    # temporary grant only on this disposable root and remove it afterwards.
    guest_command(qmp, serial, 'usermod -aG admin sshuser && echo grant-ok',
                  '\ngrant-ok')
    try:
        no_tty = subprocess.run([*command, '-T', dest, 'sudo -l'], capture_output=True, timeout=20)
        if no_tty.returncode != 1 or b'not permitted' not in no_tty.stderr:
            raise RuntimeError('SSH command without a controlling tty reached sudo policy')
        script = "sudo -v && sudo -n /bin/sh -c 'echo elevated:$USER' && echo restored:$USER"
        with subprocess.Popen([*command, '-tt', dest, script], stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as process:
            try:
                before = bytearray()
                deadline = time.monotonic() + 20
                while b'[sudo] Your password: ' not in before:
                    if not select.select([process.stdout], [], [], max(0, deadline - time.monotonic()))[0]:
                        raise RuntimeError('missing SSH sudo prompt')
                    block = os.read(process.stdout.fileno(), 4096)
                    if not block:
                        raise RuntimeError('SSH PTY closed before sudo prompt: ' + repr(before))
                    before += block
                tail, _ = process.communicate(b'fixture-passphrase\n', timeout=30)
            finally:
                if process.poll() is None:
                    process.kill()
        if (process.returncode or b'elevated:root' not in tail or b'restored:sshuser' not in tail or
                b'fixture-passphrase' in tail):
            raise RuntimeError('sudo failed in the SSH PTY or echoed a password')
        fresh = subprocess.run([*command, '-tt', dest, 'sudo -nv'], capture_output=True, timeout=20)
        if fresh.returncode != 1 or b'password is required' not in fresh.stdout:
            raise RuntimeError('second SSH PTY did not require a fresh password')
        print('PASS: SSH PTY sudo, nested shell, caller restoration and independent sessions', flush=True)
    finally:
        guest_command(qmp, serial, 'userctl member admin sshuser remove && echo retract-ok',
                      '\nretract-ok')


def exercise(qmp, serial, forward, key, raw_port=None):
    output = guest_command(qmp, serial, 'sh /tmp/ssh-server-setup', 'SSH listener prepared')
    keyboard = Keyboard(qmp)
    offset = serial.stat().st_size
    keyboard.type_text('passwd sshuser\n')
    for prompt in (b'New password: ', b'Retype password: ', b'Password updated.'):
        deadline = time.monotonic() + 20
        while prompt not in serial.read_bytes()[offset:]:
            if time.monotonic() >= deadline:
                raise RuntimeError('missing passwd prompt: ' + str(prompt))
            time.sleep(.05)
        offset = serial.stat().st_size
        if prompt != b'Password updated.':
            keyboard.type_text('fixture-passphrase\n')
    with tempfile.TemporaryDirectory(prefix='ssh-login-') as tmp:
        ask = Path(tmp) / 'askpass'
        ask.write_text('#!/bin/sh\necho fixture-passphrase\n')
        ask.chmod(0o700)
        peer = ['ssh', '-F', '/dev/null', '-n', '-o', 'IdentityAgent=none',
                '-o', 'ConnectTimeout=10', '-o', 'StrictHostKeyChecking=accept-new',
                '-o', 'UserKnownHostsFile=' + tmp + '/hosts', '-p', str(forward)]
        result = subprocess.run([*peer, '-o', 'IdentityFile=none', '-o', 'PreferredAuthentications=password',
            '-o', 'NumberOfPasswordPrompts=1', 'sshuser@127.0.0.1', 'pwd; ps -p $$ -o uid=; workload show $$'],
            env=dict(os.environ, SSH_ASKPASS=str(ask), SSH_ASKPASS_REQUIRE='force', DISPLAY='fixture'),
            stdout=subprocess.PIPE, timeout=30)
        lines = result.stdout.splitlines()
        if result.returncode or len(lines) != 3 or [line.strip() for line in lines[:2]] != [
                b'/home/sshuser', b'1000'] or b' kind=login uid=1000 ' not in lines[2]:
            report = guest_command(qmp, serial, 'sh /tmp/ssh-diagnostics')
            raise RuntimeError('inbound SSH failed: ' + report)
        print('PASS: authenticated SSH runs in its account login workload', flush=True)
        if raw_port:
            return output + benchmark(peer, key, raw_port, qmp, serial)
        account_switch(qmp, serial, peer, key)
        result = subprocess.run([*peer, '-i', key, '-o', 'IdentitiesOnly=yes', '-o', 'BatchMode=yes',
            '-o', 'PreferredAuthentications=publickey', '-o', 'LogLevel=VERBOSE', 'sshuser@127.0.0.1',
            'cat /tmp/ssh-bulk'], stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=30)
        if result.returncode or hashlib.sha256(result.stdout).digest() != hashlib.sha256(bytes(4194304)).digest():
            raise RuntimeError('key-authenticated server transfer failed: ' + result.stderr.decode())
        for line in result.stderr.decode().splitlines():
            if line.startswith('Bytes per second:'):
                print('Linux client receiving 4 MiB from Tunix:', line, flush=True)
    output += guest_command(qmp, serial, 'sh /tmp/ssh-server-test', 'native SSH session verified')
    return output + guest_command(qmp, serial, 'sh /tmp/ssh-client-test', 'native SSH client verified')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--vendor', choices=('amd', 'intel'), required=True)
    parser.add_argument('--uefi', action='store_true')
    parser.add_argument('--benchmark', action='store_true')
    parser.add_argument('--userfs', action='store_true', help='Exercise SSHFS and the GVfs projection')
    parser.add_argument('--nic', choices=('e1000e', 'virtio'), default='e1000e')
    parser.add_argument('--vcpu-pins', default='1,2')
    parser.add_argument('--helper-cpus', default='0,8,16,24')
    args = parser.parse_args()
    size = (256 if args.benchmark else 4) << 20
    expected = zero_hash(size)
    build = args.build_dir.resolve()
    vm = (build / ('userfs-ssh' if args.userfs else 'ports-vm')).resolve()
    subprocess.run(['make', 'disk-uefi' if args.uefi else 'disk', 'root-programs', 'check-gpr', 'BUILD_DIR=' + str(vm),
                    'ROOT_DISK=1', 'ROOT_TRANSPORT=ahci', 'ROOT_BOOT_TEST=1', 'BUSYBOX=1',
                    'BASH=0', 'SELF_TESTS=0', 'SCHED_DEBUG=0'], check=True, close_fds=False)
    # Root-image assembly, package interpreter and libc must share the exact
    # guest profile, including the code that enrolls direct network mappings.
    # The transfer oracle runs the openssl executable in the guest as well.
    subprocess.run([sys.executable, 'tools/ports.py', 'stage', '--port', 'openssh', '--port', 'openssl',
                    *(['--port', 'gvfs-probe'] if args.userfs else []),
                    '--build-dir', vm, '--sdk', vm / 'sdk'], check=True, close_fds=False)
    with tempfile.TemporaryDirectory(prefix='ssh-peer-', dir=vm) as temp:
        work = Path(temp)
        probe = work / 'identity'
        subprocess.run([vm / 'sdk/bin/x86_64-unknown-tunix-cc', '-Wall', '-Werror',
                        'tests/ports/openssh/identity.c', '-o', probe], check=True)
        extra = []
        if args.benchmark:
            stream = work / 'stream'
            subprocess.run([vm / 'sdk/bin/x86_64-unknown-tunix-cc', '-O2', '-Wall', '-Werror',
                            'tests/ports/openssh/stream.c', '-o', stream], check=True)
            extra.append((stream, 'usr/bin/ssh-stream-test', 0o755))
        for key in ('host', 'guest'):
            subprocess.run(['ssh-keygen', '-q', '-t', 'ed25519', '-N', '', '-f', work / key], check=True)
        with socket.socket() as reservation:
            reservation.bind(('127.0.0.1', 0))
            port = reservation.getsockname()[1]
            with socket.socket() as other:
                other.bind(('127.0.0.1', 0))
                forward = other.getsockname()[1]
                with socket.socket() as raw:
                    raw.bind(('127.0.0.1', 0))
                    raw_port = raw.getsockname()[1]
        host_source = work / 'host-stream'
        host_source.write_text('#!/bin/sh\nif [ "$SSH_ORIGINAL_COMMAND" = sink ]; then exec sha256sum; fi\n'
                               f'exec head -c {size} /dev/zero\n')
        host_source.chmod(0o700)
        config = work / 'sshd_config'
        config.write_text(f"""ListenAddress 127.0.0.1:{port}
ListenAddress [::1]:{port}
HostKey {work}/host
PidFile {work}/pid
AuthorizedKeysFile {work}/guest.pub
AllowUsers {getpass.getuser()}
StrictModes no
AuthenticationMethods publickey
PasswordAuthentication no
KbdInteractiveAuthentication no
DisableForwarding yes
PermitTTY no
PermitUserRC no
ForceCommand {host_source}
""")
        hosts = work / 'known_hosts'
        public_key = (work / 'host.pub').read_text()
        hosts.write_text(''.join(f'[{address}]:{port} {public_key}'
                                 for address in ('10.0.2.2', 'fec0::2')))
        script = work / 'client-test'
        script.write_text(f"""set -eux
ssh -V
ssh-keygen -q -t ed25519 -N '' -f /tmp/keygen-test
if ssh -F /dev/null -o ConnectTimeout=10 -o BatchMode=yes -o IdentitiesOnly=yes -o StrictHostKeyChecking=yes -o UserKnownHostsFile=/tmp/test-hosts -p {port} -i /tmp/keygen-test {getpass.getuser()}@10.0.2.2 exit; then
    exit 1
fi
opts='-F /dev/null -o ConnectTimeout=10 -o BatchMode=yes -o GlobalKnownHostsFile=/dev/null -o StrictHostKeyChecking=yes -p {port} -i /tmp/guest-key'
ssh $opts -o UserKnownHostsFile=/dev/null {getpass.getuser()}@10.0.2.2 exit && exit 1
eval "$(ssh-agent -a /tmp/test-agent.sock -s)"
ssh-add /tmp/guest-key
ssh-add -l
for cipher in aes128-gcm@openssh.com chacha20-poly1305@openssh.com; do
    echo "$cipher"
    ssh $opts -c "$cipher" -o LogLevel=VERBOSE -o UserKnownHostsFile=/tmp/test-hosts {getpass.getuser()}@10.0.2.2 data > /tmp/ssh-output
    openssl dgst -sha256 /tmp/ssh-output | grep -F '{expected}'
done
ssh $opts -6 -o UserKnownHostsFile=/tmp/test-hosts {getpass.getuser()}@fec0::2 data > /tmp/ssh-output
openssl dgst -sha256 /tmp/ssh-output | grep -F '{expected}'
echo 'get /tmp/ssh-output /tmp/sftp-copy' > /tmp/sftp-batch
sftp -D /usr/libexec/openssh/sftp-server -b /tmp/sftp-batch
openssl dgst -sha256 /tmp/sftp-copy | grep -F '{expected}'
ssh-agent -k
echo 'native SSH client verified'
""")
        if args.benchmark:
            checks = ['openssl speed -elapsed -seconds 1 -bytes 16384 -evp aes-128-gcm -aead']
            for cipher in ('aes128-gcm@openssh.com', 'chacha20-poly1305@openssh.com'):
                checks += [f'ssh -4 -n -F /dev/null -o BatchMode=yes -o Compression=no -o StrictHostKeyChecking=yes '
                           f'-o UserKnownHostsFile=/tmp/test-hosts -o LogLevel=VERBOSE -p {port} -i /tmp/guest-key '
                           f'-c {cipher} {getpass.getuser()}@10.0.2.2 data >/tmp/ssh-output',
                           f"openssl dgst -sha256 /tmp/ssh-output | grep {expected}"]
            checks += [f'ssh -4 -F /dev/null -o BatchMode=yes -o Compression=no -o StrictHostKeyChecking=yes '
                       f'-o UserKnownHostsFile=/tmp/test-hosts -o LogLevel=VERBOSE -p {port} -i /tmp/guest-key '
                       f'-c aes128-gcm@openssh.com {getpass.getuser()}@10.0.2.2 sink </tmp/ssh-bulk '
                       f'| grep {expected}']
            script.write_text('set -eux\n' + '\n'.join(checks) + "\necho 'native SSH client verified'\n")
        diag = work / 'diag'
        diag.write_text("ip addr show; ip route show; ip neigh show; ps -A -o pid= -o ppid= -o comm=; cat /var/log/sshd/current; dmesg | tail -n 20\n")
        setup = work / 'server-setup'
        setup.write_text("""set -eux
useradd -m -s /bin/sh sshuser
groupadd sshfixture
userctl member sshfixture sshuser add
i=0
while [ "$i" -lt 20 ]; do
    groupadd "sshscale$i"
    userctl member "sshscale$i" sshuser add
    i=$((i + 1))
done
ssh-keygen -q -t ed25519 -N '' -f /etc/ssh/ssh_host_ed25519_key
chown sshd:sshd /etc/ssh/ssh_host_ed25519_key
capctl stage-package sshd openssh
capctl approve sshd 1
capctl stage-package sshd-session openssh
capctl approve sshd-session 2
capctl stage-package sshd-auth openssh
capctl approve sshd-auth 3
mkdir -m 700 /home/sshuser/.ssh
cp /tmp/login.pub /home/sshuser/.ssh/authorized_keys
sv up sshd
sv status sshd
# Exercise TCP while fragmentable UDP waits for the boot-time ID fence,
# even when the host DNS resolver cannot resolve the supervised NTP pool.
sntp -4 -p 9 10.0.2.2 >/dev/null 2>&1 &
echo 'SSH listener prepared'
""")
        askpass = work / 'askpass'
        askpass.write_text("#!/bin/sh\necho fixture-passphrase\n")
        server_test = work / 'server-test'
        scenario = """set -eu
export SSH_ASKPASS=/tmp/askpass SSH_ASKPASS_REQUIRE=force DISPLAY=fixture
opts='-F /dev/null -o ConnectTimeout=10 -o StrictHostKeyChecking=accept-new -o UserKnownHostsFile=/tmp/local-hosts -o NumberOfPasswordPrompts=1'
if ! ssh $opts -n sshuser@127.0.0.1 'pwd; ps -p $$ -o uid=' >/tmp/session-result; then
    cat /var/log/sshd/current
    exit 1
fi
cat /tmp/session-result
grep -Fx /home/sshuser /tmp/session-result
grep -w 1000 /tmp/session-result
ssh $opts -n sshuser@127.0.0.1 /usr/bin/ssh-identity-test | grep 'unprivileged SSH login identity verified'
ssh $opts -tt -n sshuser@127.0.0.1 'test -t 0 && test -t 1 && echo native-pty' | grep native-pty
echo 'file transport through internal-sftp' > /tmp/upload
scp $opts /tmp/upload sshuser@127.0.0.1:upload
scp $opts sshuser@127.0.0.1:upload /tmp/download
grep -Fx 'file transport through internal-sftp' /tmp/download
if ssh $opts -n root@127.0.0.1 true; then exit 1; fi
keyopts='-o PreferredAuthentications=publickey -o BatchMode=yes -o IdentitiesOnly=yes -i /tmp/guest-key'
ssh $opts $keyopts -n sshuser@127.0.0.1 /usr/bin/ssh-identity-test | grep 'unprivileged SSH login identity verified'
chmod 666 /home/sshuser/.ssh/authorized_keys
if ssh $opts $keyopts -n sshuser@127.0.0.1 true; then exit 1; fi
chmod 600 /home/sshuser/.ssh/authorized_keys
sed 's/^/restrict /' /tmp/login.pub >/home/sshuser/.ssh/authorized_keys
if ssh $opts $keyopts -n sshuser@127.0.0.1 true; then exit 1; fi
# Revocation prevents subsequent connection monitors from starting.
capctl disable sshd-session
if ssh $opts -n sshuser@127.0.0.1 true; then exit 1; fi
"""
        if args.userfs:
            # A separate server scenario keeps the fixture within user-srv's
            # normal per-UID authentication window. No policy overrides.
            scenario = Path('tests/userfs/sftp.sh').read_text()
        server_test.write_text(scenario + "\necho 'native SSH session verified'\n")
        bulk = work / 'bulk'
        with bulk.open("wb") as source:
            source.truncate(size)
        if args.userfs:
            # The SSH peer separately verifies its all-zero /tmp/ssh-bulk.
            # Vary each SFTP page to catch missing or reordered writes.
            payload = work / 'sftp-data'
            pattern = bytes(range(256)) * 16
            with payload.open('wb') as source:
                for offset in range(0, size, len(pattern)):
                    source.write(offset.to_bytes(8, 'little') + pattern[8:])
            extra.append((payload, 'tmp/sftp-data', 0o644))
        root = work / 'root.img'
        root_image.create(root, vm / 'userspace', 'busybox', login='autologin', network='user',
                          size_mb=1024 if args.benchmark or args.userfs else 512, packages=vm / 'ports-root', fixture_files=[*extra,
                              (bulk, 'tmp/ssh-bulk', 0o644), (probe, 'usr/bin/ssh-identity-test', 0o755), (diag, 'tmp/ssh-diagnostics'), (setup, 'tmp/ssh-server-setup'), (server_test, 'tmp/ssh-server-test'),
                              (askpass, 'tmp/askpass', 0o700), (work/'guest', 'tmp/guest-key', 0o600), (work/'guest.pub', 'tmp/login.pub'), (hosts, 'tmp/test-hosts'),
                              (script, 'tmp/ssh-client-test')])
        with subprocess.Popen([shutil.which('sshd'), '-De', '-f', config]) as peer:
            try:
                for _ in range(100):
                    if peer.poll() is not None:
                        raise RuntimeError('loopback sshd exited during startup')
                    try:
                        with socket.create_connection(('127.0.0.1', port), timeout=.2):
                            break
                    except OSError:
                        time.sleep(.05)
                subprocess.run([sys.executable, 'tools/ahci_test.py', '--profile', 'root', '--shell',
                    '--shell-kind', 'busybox', '--one-disk', '--sdk-smoke', '--openssh', '--openssh-key', work / 'guest', '--ssh-forward', str(forward), '--nic',
                    *(['--openssh-raw-port', str(raw_port), '--vcpu-pins', args.vcpu_pins,
                       '--helper-cpus', args.helper_cpus, '--httpget-nic', args.nic] if args.benchmark else []),
                    '--vendor', args.vendor, *(['--uefi'] if args.uefi else []), '--root-source', root, '--executables', vm / 'userspace',
                    '--disk', vm / ('images/tunix-uefi.img' if args.uefi else 'images/tunix.img'),
                    '--output', vm / ('ssh-benchmark-' + args.nic if args.benchmark else 'ssh-results')], check=True)
            finally:
                peer.terminate()


if __name__ == '__main__':
    main()
