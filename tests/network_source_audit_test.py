#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Regression checks for fail-closed provenance and dependency inventory."""
import hashlib
import importlib.util
import json
from pathlib import Path
import tempfile
import unittest

spec = importlib.util.spec_from_file_location('audit', Path(__file__).resolve().parents[1] / 'tools/network_source_audit.py')
audit = importlib.util.module_from_spec(spec)
spec.loader.exec_module(audit)


class AuditTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        (self.root / 'upstream').mkdir()
        self.source = self.root / 'upstream/test.c'
        self.source.write_text('#include <sys/example.h>\n')
        self.manifest = {'revision': 'a' * 40, 'files': [
            {'path': 'test.c', 'sha256': hashlib.sha256(self.source.read_bytes()).hexdigest()}]}
        self.policy = {'revision': 'a' * 40, 'includes': {'sys/example.h': 'primitives'}}
        self.write()

    def write(self):
        (self.root / 'sources.json').write_text(json.dumps(self.manifest))
        (self.root / 'dependencies.json').write_text(json.dumps(self.policy))

    def test_verified(self):
        result = audit.audit(self.root)
        self.assertEqual(result['classified_direct_includes'], 1)
        self.assertFalse(result['dependency_closure_complete'])

    def test_changed_source(self):
        self.source.write_text('changed')
        with self.assertRaises(ValueError):
            audit.audit(self.root)

    def test_missing_source(self):
        self.source.unlink()
        with self.assertRaises(FileNotFoundError):
            audit.audit(self.root)

    def test_escape_and_duplicate(self):
        self.manifest['files'][0]['path'] = '../outside.c'
        self.write()
        with self.assertRaises(ValueError):
            audit.audit(self.root)
        self.manifest['files'][0]['path'] = 'test.c'
        self.manifest['files'] *= 2
        self.write()
        with self.assertRaises(ValueError):
            audit.audit(self.root)

    def test_inventory_drift(self):
        self.policy['includes'] = {}
        self.write()
        with self.assertRaises(ValueError):
            audit.audit(self.root)

    def test_revision_drift(self):
        self.policy['revision'] = 'b' * 40
        self.write()
        with self.assertRaises(ValueError):
            audit.audit(self.root)

    def test_unknown_classification(self):
        self.policy['includes']['sys/example.h'] = 'silently-stubbed'
        self.write()
        with self.assertRaises(ValueError):
            audit.audit(self.root)


if __name__ == '__main__':
    unittest.main()
