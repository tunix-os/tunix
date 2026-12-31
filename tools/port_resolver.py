# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Choose a compatible artifact before preparing its build dependencies.

The source DAG describes how to reproduce a build. The runtime DAG describes
what the user wants installed. Binary selection walks the latter and consults
input metadata. Only an actual source build needs the former in its sysroot.
"""
from dataclasses import dataclass
from itertools import product
from pathlib import Path
import sys
import tarfile

from port_contracts import Contracts, MissingEvidence, source_pins
import port_inputs
import rust_products
import tpkg
import tpkg_abi as abi
from tpkg_index import archive_manifest, validate_record, workspace_manifest


@dataclass
class Artifact:
    manifest: dict
    digest: str | None  # None denotes an already materialized workspace tree.
    interface: dict | None = None
    archive: Path | None = None  # Saved product outside the content-addressed cache.

    def installed(self):
        """Do not change an old archive's exact identity when enriching images."""
        return dict(self.manifest, interfaces=self.interface)


class Planned(Exception):
    """A dry run cannot know the ABI or files a source build would produce."""


class NeedInput(Exception):
    """Defer compiling this supplier until other cached consumers are tried."""


class Resolver:
    def __init__(self, ports, sdk, inventory, *, exact, binary_only, planning):
        self.ports = ports
        self.sdk = sdk
        self.inventory = inventory
        self.index = ports.cache.index if ports.cache else None
        if self.index:
            self.index.scanned = False
        self.contracts = Contracts(ports, self.index, inventory)
        self.exact = exact or not sdk['target']
        self.binary_only = binary_only
        self.planning = planning
        self.requests = {}
        self.trees = {}
        self.wanted = set(ports.order)
        self.previous_headers = None
        self.public_headers = tpkg.key(sdk['headers'])
        self.choices = {}
        self.active = set()
        self.done = set()
        self.rejected = set()
        self.pending = {}
        self.reasons = {}
        self.built = set()
        self.originals = {}

    def request(self, name):
        owner = self.ports.recipe(name)[0].get('output', name)
        if owner not in self.requests:
            self.requests[owner] = self.ports.request(owner, self.sdk)
        return self.requests[owner]

    def source_tree(self, name):
        """Prove a build-only input is unchanged without installing its tools.

        This shortcut can only avoid a lookup. A different tree still gets
        the precise used-file and ABI checks before any consumer is rebuilt.
        """
        request = self.request(name)
        if request.name not in self.trees:
            self.trees[request.name] = None
            upstream = {dep: self.source_tree(self.ports.binary_name(dep)) for dep in request.roots}
            self.trees[request.name] = tpkg.key(dict(request=request.selection, upstream=upstream,
                                                     headers=self.public_headers))
        if self.trees[request.name] is None:
            raise ValueError('port dependency cycle: ' + request.name)
        return self.trees[request.name]

    def local(self, name):
        directory = self.ports.build / 'packages' / name
        if (name, None) in self.rejected or not (directory / 'manifest.json').is_file():
            return None
        try:
            return Artifact(workspace_manifest(directory), None)
        except (OSError, KeyError, ValueError, TypeError) as error:
            self.reject(name, None, error)
        return None

    def reject(self, name, digest, error):
        print(f'Ignoring unusable tpkg cache entry for {name}: {error}', file=sys.stderr)
        self.rejected.add((name, digest))
        self.reasons[name] = str(error)

    def candidates(self, request):
        # An older stable publication may predate per-package notices. Prefer
        # a documented rebuild, keeping the usual precedence within each set.
        legacy = []
        path = f'usr/share/doc/{request.name}/copyright'
        for candidate in self.publications(request):
            if path in candidate.manifest['files']:
                yield candidate
            else:
                legacy.append(candidate)
        yield from legacy

    def publications(self, request):
        local = self.local(request.name)
        if local:
            yield local
        if request.recipe.get('build_system') == 'rust-product':
            # The explicit Rust build also publishes a movable archive set.
            # Never run bootstrap or update the cache during a dry run.
            try:
                digest, path = rust_products.saved(request.recipe)
                if (request.name, path) not in self.rejected:
                    record = archive_manifest(path)
                    validate_record(record)
                    if (tpkg.identity(record) != tpkg.identity(request.recipe)
                            or record.get('runtime_dependencies') != request.recipe['runtime_dependencies']
                            or 'build_inputs' not in record):
                        raise ValueError('saved Rust package declaration mismatch')
                    abi.validate(record['interfaces'])
                    yield Artifact(record, digest, archive=path)
            except (OSError, ValueError, KeyError, TypeError, tarfile.TarError) as error:
                self.reasons.setdefault(request.name, 'unavailable Rust archive: ' + str(error))
        if not self.index:
            return
        # Prefer each stable publication to additional builds of that input.
        # If a cache was copied from elsewhere or predates the index, import
        # any unindexed objects once before reporting a miss.
        seen = set()
        while True:
            rows = (item for source in source_pins(request)
                    for item in self.index.candidates(request.name, source))
            others = []
            for digest, record in rows:
                if digest in seen or (request.name, digest) in self.rejected:
                    continue
                seen.add(digest)
                try:
                    preferred = self.ports.cache.lookup('selection', record['selection_key'])
                except ValueError:
                    preferred = None
                if preferred and preferred[0] == digest:
                    yield Artifact(record, digest)
                else:
                    others.append(Artifact(record, digest))
            yield from others
            if not self.index.refresh():
                break

    def output(self, name, key):
        local = self.local(name)
        if local and local.manifest['build_key'] == key:
            return local
        if self.index:
            found = self.index.output(key)
            if not found and self.index.refresh():
                found = self.index.output(key)
            if found and (name, found[0]) not in self.rejected:
                digest, manifest = found
                if manifest['name'] == name:
                    return Artifact(manifest, digest)
        return None

    def producer_change(self, request, record):
        """The old selection key is a proof of the producer's own request.

        Recompute it with the producer's *original* inputs. Never substitute
        today's dependency file inventories into a compatibility test.
        """
        selection = request.selection
        if record['target'] != self.sdk['target']:
            return 'target or ABI epoch changed'
        if record.get('profile') != selection['profile']:
            return 'compiler or CPU profile changed'
        if 'optimization' in selection and record.get('optimization') != selection['optimization']:
            return 'target optimization policy changed'
        if record.get('features', {}) != selection.get('features', {}):
            return 'selected features changed'
        if record.get('source_key') not in source_pins(request):
            return 'source or patch changed'
        if bool(record.get('standalone_static')) != bool(selection.get('standalone_static')):
            return 'static variant changed'
        variants = [selection]
        if request.previous_selection:
            variants.append(request.previous_selection)
        for variant, supplement in product(variants, request.supplements):
            original = dict(variant, source=record['source_key'], supplemental=supplement)
            if 'request_key' in record and record['request_key'] != tpkg.key(original):
                continue
            key = tpkg.key(dict(original, dependencies=record['dependency_payloads']))
            if record.get('static_runtime') and not record.get('standalone_static'):
                key = tpkg.key(dict(selection=key, runtime=record['static_runtime']))
            if record['selection_key'] == key:
                return None
        return 'recipe or packaging inputs changed'

    def input_change(self, request, record, build):
        headers = record.get('sdk_headers')
        if headers and port_inputs.fingerprint(self.sdk['headers'], headers['paths']) != headers['digest']:
            # A development kit that republishes the headers must deliver the
            # current files. Compatibility applies only to their consumers.
            if any(path in record['files'] for path in headers['paths']):
                return 'packaged SDK headers changed'
            if self.previous_headers is None:
                self.previous_headers = tuple(port_inputs.previous_headers(
                    self.ports.sdk / 'sysroot', self.sdk['headers']))
            if not any(port_inputs.fingerprint(files, headers['paths']) == headers['digest']
                       for files in self.previous_headers):
                return 'consumed SDK headers changed'
        # Compiler products contain support objects from the saved toolchain,
        # not objects linked with this workspace's libc.a.
        if (record.get('static_runtime') and not request.selection.get('standalone_static')
                and request.recipe.get('build_system') != 'gcc-product'
                and record['static_runtime'] != self.sdk['static_runtime']):
            return 'static libc or CRT changed'
        if build and record['build_key'] != build.key:
            if record['sdk'] != self.sdk['exact']:
                return 'exact SDK changed'
            changed = [name for name in build.payloads.keys() | record['dependency_payloads'].keys()
                       if build.payloads.get(name) != record['dependency_payloads'].get(name)]
            if changed:
                return 'exact dependency payload changed: ' + ', '.join(sorted(changed))
            return 'exact build tools or recipe framework changed'
        return None

    def group(self, artifact, wanted, *, historical=False):
        """Use only outputs of this producer, including on cache restoration."""
        record = artifact.manifest
        name = record['name']
        group = {name: artifact}
        for output, key in record.get('outputs', {}).items():
            sibling = self.output(output, key)
            if sibling:
                expected = tpkg.key(dict(parent=record['build_key'], output=output,
                                         files=sibling.manifest['files']))
                if expected != key or sibling.manifest['target'] != self.sdk['target']:
                    raise MissingEvidence('mismatched package output ' + output)
                group[output] = sibling
        expected = {wanted}
        if not historical:
            expected.update(self.wanted.intersection(record.get('outputs', {})))
        if missing := expected - group.keys():
            raise MissingEvidence('missing package output ' + min(missing))
        if 'interfaces' in record:
            for item in group.values():
                item.interface = item.manifest['interfaces']
            return group, record['build_inputs']
        old = self.contracts.legacy(artifact, group)
        for output, item in group.items():
            item.interface = old['interfaces'][output]
        return group, old['build_inputs']

    def original_usable(self, record, dep, needed):
        """An embedded input need not come from the runtime DSO's build.

        Two admissible builds may differ in debug paths, generated comments
        or build IDs. Before relinking, prove that the *actual* supplying
        build is still admissible, recursively, under today's recipes. Never
        use this escape for a changed source, feature or static runtime pin.
        """
        request = self.request(dep)
        payloads = record['dependency_payloads']
        if self.exact or request.name not in payloads:
            return False
        key = (request.name, payloads[request.name], dep, payloads[dep])
        if key not in self.originals:
            self.originals[key] = None
            try:
                digest, old = self.contracts.historical(request.name, payload=payloads[request.name])
                if not self.producer_change(request, old) and not self.input_change(request, old, None):
                    group, inputs = self.group(Artifact(old, digest), dep, historical=True)
                    files = group[dep].manifest['files']
                    if tpkg.key(files) == payloads[dep] and not self.compatible(old, group, inputs, {dep}):
                        self.originals[key] = files
            except MissingEvidence:
                pass
        files = self.originals[key]
        return files is not None and port_inputs.fingerprint(files, needed['paths']) == needed['digest']

    def compatible(self, record, group, inputs, required):
        # An unselected -dev or debug output may require additional packages.
        # Its runtime needs have no bearing on installation of the base DSO.
        for output in sorted(required):
            rule = group[output].interface
            providers = {'@runtime': self.contracts.runtime}
            for dep in rule['dependencies']:
                if dep in record.get('outputs', {}) and dep not in group:
                    return 'missing sibling provider ' + dep
                provider = group.get(dep) or self.choose(dep, probe=True)
                providers[dep] = provider.interface
            reason = abi.incompatibility(rule, providers)
            if reason:
                return reason
        for dep, needed in inputs.items():
            if (not self.exact and dep not in self.wanted and 'source_tree' in needed and
                    needed['source_tree'] == self.source_tree(dep)):
                continue
            supplier = self.choose(dep, probe=True)
            if needed.get('revision', 0) != supplier.interface['revision']:
                return f'{dep} build ABI revision changed'
            files = supplier.manifest['files']
            if (port_inputs.fingerprint(files, needed['paths']) != needed['digest'] and
                    not self.original_usable(record, dep, needed)):
                paths = needed['paths']
                try:
                    _, old = self.contracts.historical(dep, payload=record['dependency_payloads'][dep])
                    changed = [p for p in paths if old['files'].get(p) != files.get(p)]
                except MissingEvidence:
                    changed = []
                detail = ': /' + changed[0] if changed else ''
                if len(changed) > 1:
                    detail += f' and {len(changed) - 1} more'
                return f'{dep} build inputs changed ({port_inputs.describe(changed or paths)}){detail}'
        return None

    def dependencies(self, request):
        """Materialize a private source-build closure, once per actual miss."""
        names = self.ports.plan(request.roots)
        self.wanted.update(names)
        for name in names:
            self.ensure(name)
        records = [self.choices[name].manifest for name in names]
        return records, self.ports.exact_build(request, self.sdk, records)

    def choose(self, name, *, probe=False):
        if name in self.choices:
            return self.choices[name]
        request = self.request(name)
        owner = request.name
        if owner in self.pending:
            if probe:
                raise NeedInput(name)
            raise Planned(owner)
        if owner in self.active:
            raise ValueError('port dependency cycle: ' + owner)
        self.active.add(owner)
        try:
            while True:
                try:
                    self.select(self.requests[owner], name, probe)
                    break
                except NeedInput as missing:
                    if probe:
                        raise
                    # No existing candidate could be verified without this
                    # supplier. Resolve it once and recheck against its bytes.
                    self.choose(str(missing))
        except Planned as dependency:
            self.pending.setdefault(owner, ('CHECK', 'awaiting output from ' + str(dependency)))
            raise Planned(owner) from None
        finally:
            self.active.remove(owner)
        return self.choices[name]

    def select(self, request, wanted, probe):
        owner = request.name
        build = None
        if self.exact:
            records, build = self.dependencies(request)
        incompatibility = None
        deferred = None
        for candidate in self.candidates(request):
            try:
                reason = self.producer_change(request, candidate.manifest)
                if reason:
                    self.reasons.setdefault(owner, reason)
                    continue
                reason = self.input_change(request, candidate.manifest, build)
                if reason:
                    # A matching producer explains a miss better than an
                    # unrelated, older feature profile from the same cache.
                    incompatibility = incompatibility or reason
                    continue
                group, inputs = self.group(candidate, wanted)
                required = self.wanted.intersection(group) | {wanted}
                if any(name in self.done and self.choices[name].manifest != group[name].manifest
                       for name in required):
                    incompatibility = 'other selected outputs require a different build'
                    continue
                reason = self.compatible(candidate.manifest, group, inputs, required)
                if reason:
                    incompatibility = reason
                    continue
                self.choices.update((name, group[name]) for name in required)
                return
            except MissingEvidence as error:
                incompatibility = str(error)
            except NeedInput as missing:
                # Another artifact can carry a better match for the current
                # dependency tree, including a build with no such input.
                deferred = deferred or missing

        if deferred:
            raise deferred
        if probe:
            raise NeedInput(wanted)

        # An approved profile is a preference for a *binary*. For example,
        # after an SDK header change the corresponding archives might no
        # longer qualify. A normal demo must still be able to reuse a plain
        # LTO package or build it without accessing a training workspace.
        # Never mix siblings or silently downgrade an explicit trial.
        if (request.selection.get('optimization', {}).get('pgo')
                and owner not in self.ports.profiles.trials
                and not any(name in self.done for name, _ in self.ports.output_specs(request.recipe))):
            fallback = self.ports.request(owner, self.sdk, allow_feedback=False)
            self.requests[owner] = fallback
            self.trees.clear()
            self.reasons.pop(owner, None)
            print(f'No compatible approved PGO binary for {owner}, selecting ordinary LTO')
            return self.select(fallback, wanted, probe)

        reason = incompatibility or self.reasons.get(owner, 'no cached build for this source')
        if request.recipe.get('build_system') == 'rust-product':
            reason += '; restore the Rust packages or run make rust-deps then make rust-packages'
            if self.planning:
                self.pending[owner] = ('MISSING', reason)
                raise Planned(owner)
            raise ValueError(f'no compatible Rust package for {owner}: {reason}')
        if self.planning:
            self.pending[owner] = ('REBUILD', reason)
            raise Planned(owner)
        if self.binary_only:
            raise ValueError(f'no compatible binary package for {owner}: {reason}')
        if not build:
            records, build = self.dependencies(request)
        print(f'Rebuilding port: {owner} ({reason})', flush=True)
        interfaces = {r['name']: self.choices[r['name']].interface for r in records}
        self.ports.build_port(request, build, self.sdk, records, interfaces)
        self.rejected.discard((owner, None))
        for name, _ in self.ports.output_specs(request.recipe):
            self.rejected.discard((name, None))
        group, _ = self.group(self.local(owner), wanted)
        self.choices.update(group)
        self.built.update(group)
        self.done.update(group)

    def ensure(self, name):
        if name in self.done:
            return
        while True:
            item = self.choose(name)
            if name in self.done:
                return
            record = item.manifest
            reason = 'exact build' if self.exact else 'compatible binary'
            try:
                if item.digest is None:
                    root = self.ports.build / 'packages' / name / 'root'
                    if not root.is_dir() or self.inventory(root) != record['files']:
                        raise ValueError('workspace payload changed')
                    if not self.planning:
                        if self.index and not self.ports.cache.lookup('build', record['build_key']):
                            self.ports.cache.publish(record, root, bool(self.sdk['target']))
                        print(f'Port unchanged: {name} ({reason})')
                else:
                    archive = item.archive or self.ports.cache.blob(item.digest)
                    if self.planning:
                        if tpkg.file_hash(archive) != item.digest:
                            raise ValueError('artifact digest mismatch')
                    else:
                        self.ports.restore_package(name, (item.digest, archive), record.__eq__)
                        # Adopt a portable archive only after verifying the
                        # complete payload. Locks can then preserve its exact
                        # bytes even after the source bundle is disconnected.
                        if item.archive is not None and self.index:
                            self.ports.cache.retain(record, archive, item.digest)
                        print(f'Reused tpkg: {name} ({reason}) {archive}')
                self.done.add(name)
                return
            except (OSError, tarfile.TarError, ValueError) as error:
                # A damaged saved product may also have an intact copy in
                # the content-addressed cache, with the same expected hash.
                self.reject(name, item.archive or item.digest, error)
                del self.choices[name]

    def report(self, names):
        counts = {}
        announced = set()
        visible = {self.request(name).name for name in names}
        def show(action, name, why):
            print(f'{action:8} {name}  {why}')
            counts[action] = counts.get(action, 0) + 1

        for name in names:
            try:
                self.ensure(name)
                choice = self.choices[name]
                action = 'RESTORE' if choice.digest else 'KEEP'
                why = 'exact build' if self.exact else 'compatible binary'
            except Planned as dependency:
                for supplier, (step, detail) in self.pending.items():
                    if supplier not in visible and supplier not in announced:
                        show(step, supplier, 'build dependency, ' + detail)
                        announced.add(supplier)
                owner = str(dependency)
                action, why = self.pending[owner]
                if owner in announced:
                    action, why = 'OUTPUT', 'produced by ' + owner
                elif owner != name:
                    why = 'producer ' + owner + ', ' + why
                announced.add(owner)
            show(action, name, why)
        if not self.pending:
            self.check_runtime()
        print('Package plan: ' + ', '.join(f'{action}={count}' for action, count in counts.items()))
        if self.pending and self.binary_only:
            raise ValueError('binary-only plan has unresolved packages')

    def check_runtime(self):
        """Plans and locks must pass the same closure checks as a staged image."""
        tpkg.check_versions({name: self.choices[name].manifest for name in self.ports.runtime})
        scope = {name: self.choices[name].interface for name in self.ports.runtime}
        scope['@runtime'] = self.contracts.runtime
        abi.check_runtime(scope)
