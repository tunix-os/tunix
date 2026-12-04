"""Cross-check production signing/verification and key lifetime with OpenSSL."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import sign_services


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--verifier', type=Path, required=True)
    parser.add_argument('--work', type=Path, required=True)
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    vendor = ROOT / 'third_party/monocypher'
    for name, item in json.loads((vendor / 'upstream.json').read_text())['files'].items():
        assert hashlib.sha256((vendor / name).read_bytes()).hexdigest() == item['sha256']
    with tempfile.TemporaryDirectory(dir=args.work) as temp:
        work = Path(temp)
        image, edu = work / 'init.elf', work / 'edu.elf'
        image.write_bytes(b'\x7fELF' + bytes(range(256)) * 19)
        edu.write_bytes(b'\x7fELF' + b'other image' * 12)
        output = work / 'signed'
        sign_services.sign(output, image, edu, edu, edu, edu, edu, network=edu, user_service=edu, storage_service=edu, gpu=edu)
        private = output / 'keys/private.pem'
        assert private.stat().st_mode & 0o777 == 0o600
        assert private.parent.stat().st_mode & 0o777 == 0o700
        files = [private, output / 'keys/build-id', output / 'trust.bin',
                 output / 'init.record', output / 'edu.record', output / 'nic.record', output / 'terminal.record', output / 'input.record', output / 'compat.record', output / 'network.record', output / 'user.record', output / 'storage.record', output / 'gpu.record']
        before = [(p.read_bytes(), p.stat().st_mtime_ns) for p in files]
        sign_services.sign(output, image, edu, edu, edu, edu, edu, network=edu, user_service=edu, storage_service=edu, gpu=edu)
        assert before == [(p.read_bytes(), p.stat().st_mtime_ns) for p in files]
        subprocess.run([str(args.verifier), str(edu), str(output / 'network.record'),
                        str(output / 'trust.bin'), 'network'], check=True)
        for role in ('user', 'storage', 'gpu'):
            subprocess.run([str(args.verifier), str(edu), str(output / (role + '.record')),
                            str(output / 'trust.bin'), role], check=True)
        # Independent OpenSSL verification of the precisely framed payload.
        trust = (output / 'trust.bin').read_bytes()
        public = work / 'public.der'
        public.write_bytes(sign_services.SPKI_PREFIX + trust[:32])
        message, signature = work / 'message', work / 'signature'
        record = (output / 'init.record').read_bytes()
        message.write_bytes(record[:160])
        signature.write_bytes(record[160:])
        sign_services.openssl('pkeyutl', '-verify', '-rawin', '-pubin', '-keyform', 'DER',
                              '-inkey', public, '-in', message, '-sigfile', signature)
        subprocess.run([args.verifier, image, output / 'init.record', output / 'trust.bin'], check=True)
        subprocess.run([args.verifier, edu, output / 'nic.record', output / 'trust.bin', 'nic'], check=True)
        subprocess.run([args.verifier, edu, output / 'terminal.record', output / 'trust.bin', 'terminal'], check=True)
        subprocess.run([args.verifier, edu, output / 'input.record', output / 'trust.bin', 'input'], check=True)
        subprocess.run([args.verifier, edu, output / 'compat.record', output / 'trust.bin', 'compatibility'], check=True)
        # SHA-512 block/padding boundaries and a multi-megabyte image, against hashlib.
        for size in [0, 1, 111, 112, 127, 128, 129, 255, 4096, 2 * 1024 * 1024 + 7]:
            data = bytes((i * 37) & 255 for i in range(size))
            message.write_bytes(data)
            actual = subprocess.check_output([args.verifier, 'hash', message], text=True).strip()
            assert actual == hashlib.sha512(data).hexdigest()
        # Separate make processes share the same key, without partial publication.
        command = [sys.executable, ROOT / 'tools/sign_services.py', '--output', output,
                   '--init', image, '--edu', edu, '--nic', edu, '--terminal', edu, '--input', edu, '--compatibility', edu]
        jobs = [subprocess.Popen(command) for _ in range(2)]
        assert all(job.wait() == 0 for job in jobs)
        assert before == [(p.read_bytes(), p.stat().st_mtime_ns) for p in files]
        image.write_bytes(image.read_bytes() + b'updated ELF bytes')
        sign_services.sign(output, image, edu, edu, edu, edu, edu, network=edu, user_service=edu, storage_service=edu, gpu=edu)
        assert private.read_bytes() == before[0][0]
        assert (output / 'trust.bin').read_bytes() == before[2][0]
        assert (output / 'init.record').read_bytes() != before[3][0]
        subprocess.run([args.verifier, image, output / 'init.record', output / 'trust.bin'], check=True)
        # Match the signer and verifier across the former whole-image ceiling.
        wide = work / 'wide.elf'
        with wide.open('wb') as stream:
            stream.write(b'\x7fELF')
            stream.seek(64 * 1024 * 1024 + 7)
            stream.write(b'end')
        wide_record = work / 'wide.record'
        wide_record.write_bytes(sign_services.record(wide, 1, trust, private, work))
        subprocess.run([args.verifier, wide, wide_record, output / 'trust.bin'], check=True)
        build_id = output / 'keys/build-id'
        original_id = build_id.read_bytes()
        build_id.write_bytes(original_id[:-1])
        try:
            sign_services.sign(output, image, edu, edu, edu, edu, edu, network=edu, user_service=edu, storage_service=edu, gpu=edu)
            raise AssertionError('malformed build identity accepted')
        except ValueError:
            pass
        build_id.write_bytes(original_id)
        private.parent.chmod(0o755)
        try:
            sign_services.sign(output, image, edu, edu, edu, edu, edu, network=edu, user_service=edu, storage_service=edu, gpu=edu)
            raise AssertionError('insecure private-key directory accepted')
        except ValueError:
            pass
        private.parent.chmod(0o700)
        private.chmod(0o644)
        try:
            sign_services.sign(output, image, edu, edu, edu, edu, edu, network=edu, user_service=edu, storage_service=edu, gpu=edu)
            raise AssertionError('insecure private-key permissions accepted')
        except ValueError:
            pass
        private.chmod(0o600)
        private.unlink()
        try:
            sign_services.sign(output, image, edu, edu, edu, edu, edu, network=edu, user_service=edu, storage_service=edu, gpu=edu)
            raise AssertionError('incomplete key directory silently replaced')
        except FileNotFoundError:
            pass
    print('PASS: OpenSSL interoperability, SHA-512 boundaries, vendor pin, stable/concurrent keys and re-signing')


if __name__ == '__main__':
    main()
