#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Check partition fixtures against util-linux and parse util-linux's own tables."""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile

import partition_fixture as fixture


def run(command, **kwargs):
    return subprocess.run(command, check=True, text=True, capture_output=True, **kwargs).stdout


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--test', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    evidence = []
    with tempfile.TemporaryDirectory(prefix='interop-', dir=args.output) as temporary:
        work = Path(temporary)
        for sector in (512, 1024, 2048, 4096):
            first, second = (fixture.FIRST, fixture.SECOND) if sector == 512 else (65, 128)
            for gpt in (False, True):
                name = f'{"gpt" if gpt else "mbr"}-{sector}'
                path = work / (name + '.raw')
                path.write_bytes(fixture.image(gpt, sector))
                command = ['sfdisk', '--sector-size', str(sector)]
                verified = run(command + ['--verify', str(path)])
                table = json.loads(run(command + ['--json', str(path)]))['partitiontable']
                assert [(p['start'], p['size']) for p in table['partitions']] == [
                    (first, fixture.COUNT), (second, fixture.SECOND_COUNT)]
                assert table['label'] == ('gpt' if gpt else 'dos')
                evidence.append(dict(fixture=name, verification=verified, table=table))
                # Replace only the temporary regular file with a table produced
                # independently by util-linux; never pass an existing user disk.
                path.write_bytes(bytes(fixture.SIZE))
                text = f'label: {"gpt" if gpt else "dos"}\nunit: sectors\n'
                if gpt:
                    text += f'first-lba: {2 + 16384 // sector}\n'
                kind = 'L' if gpt else '83'
                text += (f'1 : start={first}, size={fixture.COUNT}, type={kind}\n'
                         f'3 : start={second}, size={fixture.SECOND_COUNT}, type={kind}\n')
                run(command + ['--no-reread', '--no-tell-kernel', '--wipe', 'never',
                               '--wipe-partitions', 'never', str(path)], input=text)
        print(run([str(args.test.resolve()), str(work)]).strip())
    (args.output / 'interop.json').write_text(json.dumps(evidence, indent=2))
    print('PASS: util-linux verifies fixtures; production parser accepts util-linux MBR/GPT at 512/1024/2048/4096 bytes')


if __name__ == '__main__':
    main()
