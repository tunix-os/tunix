#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Compiler, training and publication invariants independent of a target VM."""

import json
from pathlib import Path
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools'))
sys.path.insert(0, str(ROOT / 'tests/optimization'))

import feedback  # noqa: E402
import holdout  # noqa: E402
import port_optimization as opt  # noqa: E402
import port_training  # noqa: E402
import tpkg  # noqa: E402


class Optimization(unittest.TestCase):
    def setUp(self):
        area = tempfile.TemporaryDirectory(dir=WORK)
        self.addCleanup(area.cleanup)
        self.path = Path(area.name)
        self.recipe = dict(name='test', optimization=dict(pgo=dict(training='sqlite', revision=1)))
        self.profile = dict(flags=['-O2', '-flto', '-fno-fat-lto-objects'])

    def test_policy(self):
        self.assertEqual(opt.policy(self.recipe, self.profile)['lto'], 'full')
        self.assertEqual(opt.policy(self.recipe, {'flags': []})['lto'], 'off')
        self.assertIsNone(opt.selection(self.recipe, self.profile))
        self.assertIsNone(opt.selection(dict(name='test', build_system='data'), self.profile))
        for system in ('meson', 'cargo', 'firefox'):
            recipe = dict(name='test', build_system=system)
            self.assertEqual(opt.selection(recipe, self.profile)['lto'], 'full')
            self.assertIsNone(opt.selection(recipe, {'flags': []}))
        for bad in (None, {'lto': 'off'}, {'level': 4}, {'flags': ['-march=native']},
                    {'reason': 'without an exception'}, {'pgo': {}},
                    {'pgo': {'training': '../unreviewed', 'revision': 1}},
                    {'pgo': {'training': 'sqlite', 'revision': False}}):
            with self.assertRaises(ValueError):
                opt.policy(dict(self.recipe, optimization=bad), self.profile)
        for system in ('data', 'rust-product', 'gcc-product', 'native-product', 'cargo'):
            with self.assertRaises(ValueError):
                opt.policy(dict(self.recipe, build_system=system), self.profile)
        recipe = dict(name='test', optimization=dict(lto='off', reason='isolated test', level=3))
        file = self.path / 'sdk.json'
        file.write_text(json.dumps(self.profile))
        opt.configure(self.path, recipe, opt.policy(recipe, self.profile), {}, {}, None)
        self.assertEqual(json.loads(file.read_text())['flags'], ['-fno-lto', '-O3'])

    def test_frontend(self):
        # Observe arguments at the compiler boundary including response files.
        binary = self.path / 'driver'
        binary.write_text("""#!/usr/bin/env python3
import json, shlex, sys
from pathlib import Path
if '-dumpmachine' in sys.argv:
    print('test-target')
else:
    args = []
    for arg in sys.argv[1:]:
        args.extend(shlex.split(Path(arg[1:]).read_text()) if arg.startswith('@') else [arg])
    print(json.dumps(args))
""")
        binary.chmod(0o755)
        tools = {'CROSS_CC': {'path': str(binary)}}
        command = opt.compiler(self.path, 'CROSS_CC', tools, 'test-target', '--jobserver-auth=fifo:x',
                               opt.policy(self.recipe, self.profile), dict(flags=['-fprofile-generate'],
                                                                            link=['profile.o']))
        response = self.path / 'test.rsp'
        original = shlex.join(['a b.o', '-lpthread', '-ldl', '-pthread', '-O3'])
        response.write_text(original)
        args = json.loads(subprocess.check_output([command, '@' + str(response)]))
        self.assertEqual(args, ['a b.o', '-lc', '-lc', '-D_REENTRANT', '-O3', '-flto=jobserver',
                                '-fno-fat-lto-objects', '-O2', '-fprofile-generate', 'profile.o'])
        self.assertEqual(response.read_text(), original)
        args = json.loads(subprocess.check_output([command, '-c', '-o', str(self.path / 'out.o')],
                                                  cwd=self.path))
        self.assertEqual(args[:3], ['-c', '-o', 'out.o'])
        self.assertNotIn('profile.o', args)
        response.write_text(shlex.join(['-c', '-o', str(self.path / 'unit 2.o')]))
        args = json.loads(subprocess.check_output([command, '@' + str(response)], cwd=self.path))
        self.assertEqual(args[:3], ['-c', '-o', 'unit 2.o'])
        self.assertNotIn('profile.o', args)
        with self.assertRaises(ValueError):
            opt.compiler(self.path, 'CROSS_CC', tools, 'other', '', {}, None)

    def test_receipt(self):
        sdk = dict(headers={'sample.h': 1})
        build = SimpleNamespace(key='1' * 64, tool_inputs={'cc': {'sha256': '2' * 64}}, payloads={})
        cache = tpkg.Cache(self.path / 'cache')
        store = feedback.Store(cache, self.path, 'test')
        entry = store.candidate('test')
        folder = entry / 'counters'
        folder.mkdir(parents=True)
        path = folder / 'example.gcda'
        path.write_bytes(struct.pack('<4s4s7I', b'adcg', b'*25B', 1, 2, 0xa1000000, 8, 1, 7, 0))
        def select():
            return store.pin('test', self.recipe, self.profile)
        with self.assertRaises(ValueError):
            select()
        record = store.record(feedback.identity(self.profile, self.recipe), sdk, build, folder)
        (entry / 'profile.json').write_bytes(tpkg.json_bytes(record))
        pin = select()
        with self.assertRaises(ValueError):
            store.verified('test', pin, dict(headers={}), build)
        self.assertEqual(store.verified('test', pin, sdk, build), (entry, build.key))
        store.trials.clear()
        self.assertIsNone(select())
        store.trials.add('test')
        store.promote('test', pin, sdk, build)
        store.trials.clear()
        # Only selection needs to work without the raw counter data or host tools.
        with patch.object(feedback, 'counters', side_effect=AssertionError):
            self.assertEqual(select(), pin)
        elsewhere = feedback.Store(cache, self.path / 'other', 'auto')
        with self.assertRaises(ValueError):
            elsewhere.verified('test', pin, sdk, build)
        self.assertIsNone(store.pin('test', self.recipe, {'different': True}))
        source, _ = store.verified('test', pin, sdk, build)
        target = source / 'counters' / path.name
        target.write_bytes(path.read_bytes()[:-4])
        with self.assertRaises(ValueError):
            store.verified('test', pin, sdk, build)
        store.unpin(self.profile, self.recipe)
        self.assertIsNone(select())
        self.assertTrue(target.exists())
        store.enabled = False
        self.assertIsNone(select())
        store.trials.add('test')
        store.enabled = True
        self.recipe['optimization']['pgo']['revision'] += 1
        with self.assertRaises(ValueError):
            select()

    def test_promotion(self):
        cache = tpkg.Cache(self.path / 'cache')
        self.addCleanup(cache.index.db.close)
        root = self.path / 'root'
        root.mkdir()
        record = dict(name='test', build_key='a' * 64, files={}, format='tpkg',
                      version=tpkg.FORMAT, optimization={'pgo': {'digest': 'd' * 64}})
        child = dict(record, name='test-dev',
                     build_key=tpkg.key(dict(parent=record['build_key'], output='test-dev', files={})))
        record['outputs'] = {'test-dev': child['build_key']}
        # Only the main output has been published.
        cache.publish(record, root, False)
        with self.assertRaises(ValueError):
            port_training.check_publication(cache, record)
        digest = cache.publish(child, root, False)
        port_training.check_publication(cache, record)
        cache.blob(digest).write_bytes(b'corrupt')
        with self.assertRaises(ValueError):
            port_training.check_publication(cache, record)

    def test_paired_timings(self):
        """An incomplete run or a reordered pair cannot count as a comparison."""
        log = ''.join(f'holdout {tag} measured\nholdout {tag} sample 1500000\n'
                      for tag in 'abba' * 3)
        result = holdout.timings(log, ('sample',), False)
        self.assertEqual(result['sample'], {'a': [1.5] * 6, 'b': [1.5] * 6})
        for broken in (log[:-12], log.replace('a measured', 'b measured', 1),
                       log.replace('sample 1500000', 'sample 0', 1)):
            with self.assertRaises(ValueError):
                holdout.timings(broken, ('sample',), False)

    def test_merge(self):
        """Use host-only coverage data, including a file unique to one process."""
        sources = self.path / 'profiles'
        program = self.path / 'test'
        subprocess.run(['gcc', '-fprofile-prefix-path=' + str(self.path), '-fprofile-generate=' + str(sources / '%p'), '-x', 'c',
                        '-', '-o', program.name], cwd=self.path, input=b'int main(void) { return 0; }', check=True)
        for _ in range(3):
            subprocess.run([program], check=True)
        first = next(sources.iterdir())
        original = next(first.iterdir())
        shutil.copy(original, first / 'private.gcda')
        target = self.path / 'result'
        feedback.merge(sources, target)
        self.assertEqual(feedback.counters(target).keys(), {original.name, 'private.gcda'})
        self.assertEqual((target / 'private.gcda').read_bytes(), original.read_bytes())
        self.assertEqual(struct.unpack_from('<I', (target / original.name).read_bytes(), 24)[0], 3)
        with self.assertRaises(ValueError):
            with feedback.consumption(target):
                pass
        with self.assertRaisesRegex(ValueError, '1 unread GCC profile'):
            with feedback.consumption(target):
                (target / original.name).read_bytes()
        with feedback.consumption(target):
            feedback.counters(target)
        with self.assertRaises(ValueError):
            feedback.check_release(self.path)
        leak = self.path / 'stage'
        leak.mkdir()
        (leak / 'libtest.so').write_bytes(b'\x7fELF' + feedback.GUEST.encode() + b'/%p')
        with self.assertRaises(ValueError):
            feedback.check_release(leak)


if __name__ == '__main__':
    WORK = Path(sys.argv.pop(1) if len(sys.argv) > 1 else 'build').resolve()
    WORK.mkdir(parents=True, exist_ok=True)
    unittest.main()
