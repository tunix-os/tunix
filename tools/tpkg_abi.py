# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Public interfaces carried by binary packages and their consumers.

The ELF loader searches by basename. A consumer records the matching SONAME
and only the definitions it imported. Function sizes and addresses are
implementation details. Object and TLS sizes are part of the contract.
"""
from collections import deque
import os
from pathlib import PurePosixPath
import posixpath
import re
import subprocess

import tpkg


# Components in the shared SDK runtime are owned by tunix-core. Use one list
# for link checks, package staging, locks and cross-profile test overlays.
CLIENT_LIBRARIES = ('libtunix-device.so.1', 'libtunix-audio.so.1')
RUNTIME_FILES = ('ld-tunix.so', 'libc.so.1', *CLIENT_LIBRARIES)


def revision(recipe):
    value = recipe.get('abi_revision', 0)
    if type(value) is not int or not 0 <= value < 1 << 63:
        raise ValueError('abi_revision must be a nonnegative integer')
    return value


def private_paths(report, requester=None):
    """Mirror loader_path.hpp, including bin/../lib/<package> installs."""
    entries = re.findall(r'\(RUNPATH\).*?\[([^]]*)\]', report)
    if not entries:
        return []
    if len(entries) != 1:
        raise ValueError('duplicate native RUNPATH')
    paths = []
    for value in entries[0].split(':'):
        origin, *parts = value.split('/')
        checked = parts
        if len(parts) > 2 and parts[:2] == ['..', 'lib']:
            if requester and PurePosixPath(requester).parent.name not in ('bin', 'sbin'):
                raise ValueError('unsupported private RUNPATH for ' + str(requester))
            checked = parts[2:]
        if origin not in ('$ORIGIN', '${ORIGIN}') or any(
                part in ('', '.', '..') or '$' in part or any(ord(c) < 32 for c in part)
                for part in checked):
            raise ValueError('unsupported private RUNPATH: ' + value)
        paths.append('/'.join(parts))
    return paths


def _dynamic(path, search=None):
    # Use the dynamic table and hash chains, even for stripped images with
    # no section headers. Never run a guest program or use the host's ldd.
    report = subprocess.check_output(
        ['readelf', '-W', '-D', '-s', '-d', path],
        env=dict(os.environ, LC_ALL='C'), text=True)
    needed = re.findall(r'\(NEEDED\).*?\[([^]]+)\]', report)
    soname = re.search(r'\(SONAME\).*?\[([^]]+)\]', report)
    if search is not None:
        search.extend(private_paths(report, path))
    exports = {}
    imports = set()
    for line in report.splitlines():
        fields = line.split(None, 7)
        if len(fields) != 8 or not fields[0].endswith(':') or not fields[0][:-1].isdigit():
            continue
        _, _, size, kind, binding, visibility, section, name = fields
        # readelf annotates versioned undefined names with a local index.
        # A default export satisfies both exact and unversioned requests.
        name = re.sub(r' \([0-9]+\)$', '', name)
        if binding == 'LOCAL' or visibility not in ('DEFAULT', 'PROTECTED'):
            continue
        if section == 'UND':
            if binding != 'WEAK':
                imports.add(name)
            continue
        if kind in ('OBJECT', 'TLS'):
            kind += str(int(size, 0))
        elif kind == 'IFUNC':
            kind = 'FUNC'
        if '@@' in name:
            exports[name.split('@@', 1)[0]] = kind
            name = name.replace('@@', '@', 1)
        exports[name] = kind
    return soname[1] if soname else None, needed, exports, sorted(imports)


def runtime_interface(library):
    """The SDK supplies the same shared runtime as the image's tunix-core."""
    if not library.is_file():
        return public_interface([])
    soname, needed, exports, _ = _dynamic(library)
    if soname != 'libc.so.1' or needed:
        raise ValueError('unexpected native libc dependency contract')
    images = [dict(soname=soname, needed=needed, exports=exports)]
    # The embedded core owns this DSO even when no ports are staged. New
    # clients can bind its SONAME without making old images promise it.
    for component in CLIENT_LIBRARIES:
        runtime = library.with_name(component)
        if not runtime.is_file():
            continue
        name, deps, symbols, imports = _dynamic(runtime)
        if name != component or deps or not set(imports) <= exports.keys():
            raise ValueError(f'unexpected {component} library dependency contract')
        images.append(dict(soname=name, needed=deps, exports=symbols))
    return public_interface(images)


def _resolve(files, alias):
    """Resolve SONAME links in the package namespace, never on the host."""
    seen = set()
    while alias not in seen:
        seen.add(alias)
        entry = files.get(alias)
        if not entry:
            break
        if entry['kind'] != 'link':
            return entry.get('hardlink', alias)
        path = posixpath.join('/', posixpath.dirname(alias), entry['target'])
        alias = posixpath.normpath(path).lstrip('/')
    return None


def scan(root, files):
    """Inspect each distinct ELF once. Modules outside the loader's search
    path can import libraries, but do not provide a system-wide SONAME."""
    images, private, searches = [], {}, {}
    for name, entry in files.items():
        if entry['kind'] != 'file' or 'hardlink' in entry or name.startswith('usr/lib/debug/'):
            continue
        path = root / name
        with path.open('rb') as stream:
            header = stream.read(18)
        if header[:4] != b'\x7fELF' or header[16:18] != b'\x03\x00':
            continue
        searches[name] = []
        soname, needed, exports, imports = _dynamic(path, searches[name])
        private[name] = (needed, exports)
        path = PurePosixPath(name)
        if path.parent.as_posix() not in ('lib', 'usr/lib'):
            soname = None
        elif not soname and (path.name.endswith('.so') or '.so.' in path.name):
            # ld records the basename when a library has no DT_SONAME.
            soname = path.name
        if soname and ('/' in soname or soname in ('.', '..') or
                       _resolve(files, str(path.parent / soname)) != name):
            raise ValueError(f'invalid SONAME in {name}')
        if soname or needed:
            images.append(dict(path=name, soname=soname, needed=needed,
                               exports=exports if soname else {}, imports=imports))
    # Fold only dependencies actually supplied in this package into its
    # contract. External dependencies of a private library must still resolve.
    for image in images:
        if not searches[image['path']]:
            continue
        imports = set(image['imports'])
        external, seen = [], set()
        queue = deque([(image['path'], image['needed'])])
        while queue:
            path, dependencies = queue.popleft()
            for library in dependencies:
                if library in seen:
                    continue
                seen.add(library)
                for suffix in searches[path]:
                    candidate = posixpath.normpath(
                        posixpath.join(posixpath.dirname(path), suffix, library))
                    if candidate not in files:
                        continue
                    # Follow a package symlink chain once per requested
                    # object, regardless of the number of other images.
                    target = _resolve(files, candidate)
                    if target not in private:
                        raise ValueError('invalid private dependency: ' + candidate)
                    children, exports = private[target]
                    imports.difference_update(exports)
                    queue.append((target, children))
                    break
                else:
                    external.append(library)
        image.update(needed=external, imports=sorted(imports))
    return images


def public_interface(images, abi_revision=0):
    """Build the supply side before resolving imports between sibling outputs."""
    interface = dict(version=1, revision=abi_revision, provides={}, links={},
                     requires={}, dependencies={})
    for image in images:
        soname = image['soname']
        if soname:
            if soname in interface['provides']:
                raise ValueError('duplicate library in package: ' + soname)
            interface['provides'][soname] = image['exports']
            interface['links'][soname] = image['needed']
    return interface


def validate(interface):
    """Validate persisted metadata before using it as an ABI contract."""
    def soname(value):
        return isinstance(value, str) and value not in ('', '.', '..') and '/' not in value

    def nonnegative(value):
        return type(value) is int and 0 <= value < 1 << 63

    if (not isinstance(interface, dict) or type(interface.get('version')) is not int or
            interface['version'] != 1 or not nonnegative(interface.get('revision')) or
            not isinstance(interface.get('dependencies'), dict) or
            any(not tpkg.TOKEN.fullmatch(dep) or not nonnegative(value)
                for dep, value in interface['dependencies'].items())):
        raise ValueError('invalid package interface or ABI revision')
    for field in ('provides', 'requires'):
        libraries = interface.get(field)
        if not isinstance(libraries, dict):
            raise ValueError('invalid package library map')
        for name, symbols in libraries.items():
            if (not soname(name) or not isinstance(symbols, dict) or
                    any(not key or not value or not isinstance(value, str) for key, value in symbols.items())):
                raise ValueError('invalid package symbol map')
    links = interface.get('links')
    if not isinstance(links, dict) or links.keys() != interface['provides'].keys():
        raise ValueError('missing or invalid library links')
    for edges in (links, interface.get('via', {})):
        if not isinstance(edges, dict) or any(
                not soname(parent) or not isinstance(children, list) or not all(map(soname, children))
                for parent, children in edges.items()):
            raise ValueError('invalid library dependency path')


def providers(interfaces):
    libraries = {}
    for name, interface in interfaces.items():
        for soname in interface['provides']:
            if soname in libraries:
                raise ValueError(f'ambiguous provider for {soname}: {name} and {libraries[soname]}')
            libraries[soname] = name
    return libraries


def bind(name, images, interfaces, runtime):
    """Attribute strong imports in loader search order, including indirect DSOs.

    A plugin may also refer to its loading executable. Such symbols have no
    public DSO provider. The plugin and executable must agree via the port's
    explicit revision. For libc the target epoch covers changes invisible
    to the dynamic symbol table, just as a package ABI revision does.
    """
    interface = interfaces[name]
    libraries = providers(interfaces)
    revisions = interface['dependencies']
    requires = interface['requires']
    for relation in runtime:
        # Keep virtual names and alternatives under the package solver.
        if '|' not in relation:
            dep = re.split('[<=>]', relation, 1)[0]
            if dep != name and dep in interfaces:
                revisions[dep] = interfaces[dep]['revision']

    for image in images:
        unresolved = set(image['imports'])
        queue = deque((soname, ()) for soname in image['needed'])
        seen = set()
        while queue:
            soname, ancestors = queue.popleft()
            if soname in seen:
                continue
            seen.add(soname)
            owner = libraries.get(soname)
            if owner is None:
                raise ValueError(f"{name}: no provider for {soname} needed by {image['path']}")
            provider = interfaces[owner]
            queue.extend((child, (*ancestors, soname)) for child in provider['links'][soname])
            exports = provider['provides'][soname]
            used = unresolved.intersection(exports)
            unresolved.difference_update(used)
            # DT_NEEDED alone requires the library, even if its sole effect
            # is running a constructor. Ignore unrelated, indirect libraries.
            if owner != name and (used or soname in image['needed']):
                if owner != '@runtime':
                    revisions[owner] = provider['revision']
                requires.setdefault(soname, {}).update((symbol, exports[symbol]) for symbol in used)
            # Having the DSO installed does not put it in this process.
            # Preserve the loader path for imports through another library.
            if used and ancestors:
                for parent, child in zip(ancestors, (*ancestors[1:], soname)):
                    supplier = libraries[parent]
                    if supplier != name:
                        revisions[supplier] = interfaces[supplier]['revision']
                        edges = interface.setdefault('via', {}).setdefault(parent, [])
                        if child not in edges:
                            edges.append(child)
        if unresolved and (image['soname'] or image['path'].startswith(('usr/bin/', 'usr/sbin/'))):
            raise ValueError(f"{name}: unresolved import {min(unresolved)} in {image['path']}")


def incompatibility(interface, available, libraries=None):
    for dep, required in interface['dependencies'].items():
        if dep not in available:
            return f'{dep} is missing'
        actual = available[dep]['revision']
        if actual != required:
            return f'{dep} ABI revision changed from {required} to {actual}'
    if libraries is None:
        libraries = providers(available)
    for parent, children in interface.get('via', {}).items():
        owner = libraries.get(parent)
        for child in children:
            if not owner or child not in available[owner]['links'][parent]:
                return f'{parent} no longer loads {child}'
    for soname, symbols in interface['requires'].items():
        if soname not in libraries:
            return 'missing required SONAME ' + soname
        exports = available[libraries[soname]]['provides'][soname]
        for symbol, expected in symbols.items():
            actual = exports.get(symbol)
            if actual != expected:
                return f'{soname} {symbol} requires {expected}, found {actual or "no definition"}'
    return None


def check_runtime(interfaces):
    """Reject an incomplete or incompatible image before publishing it."""
    for interface in interfaces.values():
        validate(interface)
    libraries = providers(interfaces)
    for name, interface in interfaces.items():
        reason = incompatibility(interface, interfaces, libraries)
        if reason:
            raise ValueError(name + ': ' + reason)
