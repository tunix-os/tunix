#!/usr/bin/env python3
"""Exercise actual PS/2 IRQ input, devfs and userspace terminal reads in QEMU."""
import argparse
import json
import os
from pathlib import Path
import re
import socket
import subprocess
import tempfile
import time


LOCAL_QEMU = Path(__file__).resolve().parent.parent / "build/tools/qemu-build/qemu-system-x86_64"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--qemu', default=str(LOCAL_QEMU))
    parser.add_argument('--disk', type=Path, required=True)
    parser.add_argument('--accel', choices=('kvm', 'tcg'), default='kvm')
    parser.add_argument('--cpu', default='host,migratable=off')
    parser.add_argument('--cpus', type=int, default=4)
    parser.add_argument('--machine', default='pc')
    parser.add_argument('--timeout', type=float, default=60)
    parser.add_argument('--require-vfs-tests', action='store_true')
    parser.add_argument('--bash', action='store_true', help='exercise the native interactive Bash profile')
    args = parser.parse_args()
    if args.cpus < 1 or args.timeout <= 0:
        parser.error('cpus and timeout must be positive')
    with tempfile.TemporaryDirectory(prefix='tunix-keyboard-') as temporary:
        work = Path(temporary)
        serial, qmp = work / 'serial.log', work / 'qmp.sock'
        with (work / 'qemu.log').open('w+b') as log:
            environment = os.environ.copy()
            environment['TMPDIR'] = str(work)
            process = subprocess.Popen([
                args.qemu, '-machine', args.machine, '-accel', args.accel,
                '-m', '128M', '-smp', str(args.cpus), '-cpu', args.cpu,
                '-drive', f'file={args.disk.resolve()},format=raw,if=ide,index=0',
                '-boot', 'c', '-display', 'none', '-monitor', 'none',
                '-qmp', f'unix:{qmp},server=on,wait=off', '-serial', f'file:{serial}',
                '-nic', 'none', '-snapshot', '-no-reboot', '-no-shutdown'
            ], stdout=log, stderr=log, env=environment)
            connection = None
            stream = None
            deadline = time.monotonic() + args.timeout

            def transcript():
                content = serial.read_bytes() if serial.exists() else b''
                return re.sub(rb'\x1b\[[0-9;]*m', b'', content).decode(errors='replace')

            def wait(marker):
                while time.monotonic() < deadline:
                    text = transcript()
                    if 'FAILED' in text or '[panic]' in text:
                        raise RuntimeError('guest assertion/panic')
                    if marker in text:
                        return
                    if process.poll() is not None:
                        break
                    time.sleep(0.02)
                raise RuntimeError(f'timed out waiting for {marker!r}')

            def command(name, arguments=None):
                packet = {'execute': name}
                if arguments is not None:
                    packet['arguments'] = arguments
                stream.write(json.dumps(packet).encode() + b'\n')
                stream.flush()
                while True:
                    line = stream.readline()
                    if not line:
                        raise RuntimeError('QMP disconnected')
                    response = json.loads(line)
                    if 'error' in response:
                        raise RuntimeError(f'QMP: {response["error"]}')
                    if 'return' in response:
                        return response['return']

            def key(name):
                # QEMU generates make/break bytes through the emulated keyboard,
                # not a kernel injection hook or a serial-input substitution.
                command('human-monitor-command', {'command-line': f'sendkey {name} 10'})
                time.sleep(0.025)

            def keys(names):
                for name in names:
                    key(name)

            try:
                while not qmp.exists() and time.monotonic() < deadline:
                    if process.poll() is not None:
                        raise RuntimeError('QEMU exited before QMP startup')
                    time.sleep(0.02)
                connection = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                connection.settimeout(3)
                connection.connect(str(qmp))
                stream = connection.makefile('rwb')
                greeting = json.loads(stream.readline())
                if 'QMP' not in greeting:
                    raise RuntimeError('invalid QMP greeting')
                command('qmp_capabilities')
                if args.bash:
                    wait('tunix$ ')
                    # Compare complete output lines so terminal echo cannot pass
                    # a test without the shell actually executing the command.
                    keys(['e', 'c', 'h', 'o', 'spc', 'n', 'a', 't', 'i', 'v', 'x',
                          'backspace', 'e', 'minus', 'b', 'a', 's', 'h', 'ret'])
                    wait('\nnative-bash\r\n')
                    keys(['p', 'w', 'd', 'ret'])
                    wait('\n/\r\n')
                    vga = work / 'vga.bin'
                    command('human-monitor-command', {
                        'command-line': f'pmemsave 0xb8000 4000 "{vga}"'})
                    if not vga.exists() or b'native-bash' not in vga.read_bytes()[::2]:
                        raise RuntimeError('Bash output missing from VGA')
                    key('ctrl-d')
                    wait('init: Bash exited cleanly')
                    print(transcript().strip())
                    print('PASS: native Bash PS/2 commands, line editing, VGA and EOF/reaping')
                    return
                wait('keytest: ready>')
                if args.require_vfs_tests:
                    wait('userspace: VFS/devfs/descriptors passed')
                keys(['shift-h', 'e', 'l', 'l', 'x', 'backspace', 'o', 'comma',
                      'spc', 'caps_lock', 'w', 'caps_lock', 'o', 'r', 'l', 'd', 'shift-1', 'ret'])
                wait('keytest: received: Hello, World!')
                # Validate the VGA sink independently of the serial transcript.
                vga = work / 'vga.bin'
                result = command('human-monitor-command', {
                    'command-line': f'pmemsave 0xb8000 4000 "{vga}"'})
                if not vga.exists():
                    raise RuntimeError(f'VGA capture failed: {result}')
                screen = vga.read_bytes()[::2]
                if b'keytest: received: Hello, World!' not in screen:
                    raise RuntimeError('typed text was not rendered in VGA memory')
                keys(['shift-minus', 'shift-minus', 't', 'e', 's', 't',
                      'shift-minus', 'shift-minus', 'ret'])
                wait('keytest: canonical partial ready')
                keys(['a', 'b', 'c', 'ret'])
                wait('keytest: empty EOF ready')
                key('ctrl-d')
                wait('keytest: data EOF ready')
                keys(['x', 'y', 'z', 'ctrl-d'])
                wait('keytest: queued EOF ready')
                keys(['a', 'ret', 'ctrl-d'])
                wait('keytest: kill line ready')
                keys(['d', 'i', 's', 'c', 'a', 'r', 'd', 'ctrl-u', 'o', 'k', 'ret'])
                wait('keytest: raw character ready')
                key('shift-r')
                wait('keytest: raw NUL ready')
                key('ctrl-spc')
                wait('keytest: restarted read ready')
                time.sleep(0.15)  # Let the child interrupt the read before satisfying it.
                key('s')
                wait('tunix: VFS and PS/2 keyboard tests passed')
                print(transcript().strip())
                print('PASS: PS/2 IRQ input, VGA rendering, canonical/raw reads and lifecycle')
            except Exception as error:
                log.seek(0)
                raise SystemExit(f'{error}\nQEMU:\n{log.read().decode(errors="replace")}\nSerial:\n{transcript()}') from error
            finally:
                if stream is not None:
                    stream.close()
                if connection is not None:
                    connection.close()
                if process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=3)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait()


if __name__ == '__main__':
    main()
