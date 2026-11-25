"""Exercise native SSH client and runit-managed server against disposable peers."""
import argparse
import getpass
import hashlib
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import time

from terminal_fixture import Keyboard
import root_image
from httpget_fixture import guest_command


def exercise(qmp, serial, forward, key):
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
            '-o', 'NumberOfPasswordPrompts=1', 'sshuser@127.0.0.1', 'pwd; ps -p $$ -o uid='],
            env=dict(os.environ, SSH_ASKPASS=str(ask), SSH_ASKPASS_REQUIRE='force', DISPLAY='fixture'),
            stdout=subprocess.PIPE, timeout=30)
        if result.returncode or result.stdout.split() != [b'/home/sshuser', b'1000']:
            report = guest_command(qmp, serial, 'sh /tmp/ssh-diagnostics')
            raise RuntimeError('inbound SSH failed: ' + report)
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
    args = parser.parse_args()
    build = args.build_dir.resolve()
    vm = build / 'ports-vm'
    subprocess.run(['make', 'disk-uefi' if args.uefi else 'disk', 'root-programs', 'check-gpr', 'BUILD_DIR=' + str(vm),
                    'ROOT_DISK=1', 'ROOT_TRANSPORT=ahci', 'ROOT_BOOT_TEST=1', 'BUSYBOX=1',
                    'BASH=0', 'SELF_TESTS=0', 'SCHED_DEBUG=0'], check=True, close_fds=False)
    with tempfile.TemporaryDirectory(prefix='ssh-peer-', dir=vm) as temp:
        work = Path(temp)
        probe = work / 'identity'
        subprocess.run([build / 'sdk/bin/x86_64-unknown-tunix-cc', '-Wall', '-Werror',
                        'tests/ports/openssh/identity.c', '-o', probe], check=True)
        for key in ('host', 'guest'):
            subprocess.run(['ssh-keygen', '-q', '-t', 'ed25519', '-N', '', '-f', work / key], check=True)
        with socket.socket() as reservation:
            reservation.bind(('127.0.0.1', 0))
            port = reservation.getsockname()[1]
            with socket.socket() as other:
                other.bind(('127.0.0.1', 0))
                forward = other.getsockname()[1]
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
ForceCommand /usr/bin/head -c 4194304 /dev/zero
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
    openssl dgst -sha256 /tmp/ssh-output | grep -F '{hashlib.sha256(bytes(4194304)).hexdigest()}'
done
ssh $opts -6 -o UserKnownHostsFile=/tmp/test-hosts {getpass.getuser()}@fec0::2 data > /tmp/ssh-output
openssl dgst -sha256 /tmp/ssh-output | grep -F '{hashlib.sha256(bytes(4194304)).hexdigest()}'
echo 'get /tmp/ssh-output /tmp/sftp-copy' > /tmp/sftp-batch
sftp -D /usr/libexec/openssh/sftp-server -b /tmp/sftp-batch
openssl dgst -sha256 /tmp/sftp-copy | grep -F '{hashlib.sha256(bytes(4194304)).hexdigest()}'
ssh-agent -k
echo 'native SSH client verified'
""")
        diag = work / 'diag'
        diag.write_text("ip addr show; ip route show; ip neigh show; ps -A -o pid= -o ppid= -o comm=; cat /var/log/sshd/current; dmesg | tail -n 20\n")
        setup = work / 'server-setup'
        setup.write_text("""set -eux
useradd -m -s /bin/sh sshuser
groupadd sshfixture
userctl member sshfixture sshuser add
ssh-keygen -q -t ed25519 -N '' -f /etc/ssh/ssh_host_ed25519_key
chown 9:9 /etc/ssh/ssh_host_ed25519_key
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
        server_test.write_text("""set -eu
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
echo 'native SSH session verified'
""")
        bulk = work / 'bulk'
        bulk.write_bytes(bytes(4194304))
        root = work / 'root.img'
        root_image.create(root, vm / 'userspace', 'busybox', login='autologin', network='user',
                          size_mb=512, packages=build / 'ports-root', fixture_files=[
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
                    '--vendor', args.vendor, *(['--uefi'] if args.uefi else []), '--root-source', root, '--executables', vm / 'userspace',
                    '--disk', vm / ('images/tunix-uefi.img' if args.uefi else 'images/tunix.img'),
                    '--output', vm / 'ssh-results'], check=True)
            finally:
                peer.terminate()


if __name__ == '__main__':
    main()
