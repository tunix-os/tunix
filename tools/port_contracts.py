# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Derive the same compatibility evidence for new and pre-index archives."""

from pathlib import Path
import subprocess
import tarfile
import tempfile

import port_inputs
import tpkg
import tpkg_abi as abi
from tpkg_index import workspace_manifest


class MissingEvidence(ValueError):
    """An old artifact is missing an input needed to establish compatibility."""


def source_pins(request):
    """Reviewed migration of the identical GCC 15.2 seed from 24a4e4d.

    The old hash covered mk/ports.mk including unrelated tests. Only accept
    that pin for the exact extraction of its rules into mk/gnu-cross.mk.
    New source preparations and exact build keys always use the new hash.
    """
    current = request.selection['source']
    yield current
    yield from request.source.legacy_keys
    if (request.source.spec['kind'] == 'gcc-product' and
            'b5a6eb1617a6294ea1f3ac26ed2d93f5508b74bc439fa39c3248fdb6e2448216'
            in (current, *request.source.legacy_keys)):
        yield 'f7c4a32827f4e9a21a20d6faa8d5998add147a3701f25bc1aea49dcccc1e7573'


def describe(manifests, images, dependencies, revisions, runtime):
    interfaces = {name: abi.public_interface(images[name], revisions.get(name, 0))
                  for name in manifests}
    scope = {**dependencies, **interfaces, '@runtime': runtime}
    for name, manifest in manifests.items():
        abi.bind(name, images[name], scope, manifest['runtime_dependencies'])
    return interfaces


def packaged_product(manifest):
    """The packaging workspace did not compile a saved native or GCC product.

    The product receipt pins the compiler lock and inputs of its own build.
    A contemporary host-side copy of the development toolchain is not evidence
    that its headers or archives were embedded in this product.
    """
    return 'native_product' in manifest or manifest['source']['kind'] == 'gcc-product'


class Contracts:
    def __init__(self, ports, index, inventory):
        self.ports = ports
        self.index = index
        self.inventory = inventory
        self.public = {}
        self.local = {}
        runtime = ports.sdk / 'sysroot/lib/libc.so.1'
        self.runtime = abi.runtime_interface(runtime)

    def historical(self, name, *, payload):
        """Use the original input bytes, even when a newer DSO is installed."""
        found = self.local.get((name, payload))
        if found:
            return found
        try:
            record = workspace_manifest(self.ports.build / 'packages' / name)
        except (OSError, ValueError, TypeError, KeyError):
            pass  # An intact archive can still prove the original inputs.
        else:
            key = tpkg.key(record['files'])
            self.local[name, key] = (None, record)
            if key == payload:
                return None, record
        if self.index:
            found = self.index.payload(name, payload)
            if not found and self.index.refresh():
                found = self.index.payload(name, payload)
            if found:
                self.local[name, payload] = found
                return found
        raise MissingEvidence('missing original package input ' + name)

    def _images(self, digest, record):
        payload = tpkg.key(record['files'])
        if self.index:
            cached = self.index.images(payload)
            if cached is not None:
                return cached
        try:
            if digest is None:
                root = self.ports.build / 'packages' / record['name'] / 'root'
                if self.inventory(root) != record['files']:
                    raise ValueError('workspace files changed')
                images = abi.scan(root, record['files'])
            else:
                path = self.ports.cache.blob(digest)
                if tpkg.file_hash(path) != digest:
                    raise ValueError('archive digest mismatch')
                with tempfile.TemporaryDirectory(dir=self.ports.work) as temporary:
                    target = Path(temporary)
                    tpkg.unpack(path, target, lambda m: m == record, self.inventory)
                    images = abi.scan(target / 'root', record['files'])
        except (ValueError, tarfile.TarError, FileNotFoundError, subprocess.CalledProcessError) as error:
            raise MissingEvidence(f"cannot inspect original {record['name']}: {error}") from error
        if self.index:
            self.index.save_images(payload, images)
        return images

    def legacy(self, primary, group):
        """Recover the pre-index build's link environment from verified payloads.

        Old split manifests only name their parent. Reconstruct the whole
        output group together so that imports between siblings bind correctly.
        """
        manifest = primary.manifest
        if self.index:
            stored = self.index.supplement(manifest)
            if stored and group.keys() <= stored['interfaces'].keys():
                return stored
        dependencies = {}
        inputs = {}
        for name, payload in manifest['dependency_payloads'].items():
            archive, record = self.historical(name, payload=payload)
            inputs[name] = record
            if payload not in self.public:
                # The old producer never declared a nonzero ABI revision.
                # Do not retroactively adopt one from a byte-identical rebuild.
                self.public[payload] = abi.public_interface(self._images(archive, record))
            dependencies[name] = self.public[payload]

        # A mirror can legitimately omit a debug or development output.
        # Missing required siblings still fail dependency or ELF binding.
        records = {name: item.manifest for name, item in group.items()}
        images = {name: self._images(item.digest, item.manifest) for name, item in group.items()}
        try:
            interfaces = describe(records, images, dependencies, {}, self.runtime)
        except ValueError as error:
            raise MissingEvidence(str(error)) from error
        # Old archives predate file-open tracking. Use public build inputs
        # from declared development packages and their exported dependencies.
        declared = set()
        pending = [] if packaged_product(manifest) else [
            self.ports.binary_name(name) for dep in manifest['build_dependencies']
            for name, _ in tpkg.alternatives(dep) if name in self.ports._names]
        while pending:
            dep = pending.pop()
            if dep not in declared and dep in inputs:
                declared.add(dep)
                pending.extend(name for text in inputs[dep]['runtime_dependencies']
                               for name, _ in tpkg.alternatives(text))
        metadata = dict(interfaces=interfaces,
                        build_inputs=port_inputs.capture(inputs.values(), None, declared))
        if self.index and manifest.get('outputs', {}).keys() <= group.keys():
            self.index.save_supplement(manifest, metadata)
        return metadata
