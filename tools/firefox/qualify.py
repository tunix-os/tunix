#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Run Firefox in disposable Tunix guests. Keep the KVM launches serial."""

import argparse
import json
import os
from pathlib import Path
import re
import statistics
import subprocess
import sys
import tempfile

import fixtures
import verify
from guest import ROOT, root_image

TESTS = ROOT / 'tests/firefox'


def jit_events(log):
    """Use actual tier attachments, independently of launch permission."""
    events = {}
    for pid, event in re.findall(r'SpiderMonkey pid=(\d+) event=([a-z-]+)', log):
        events.setdefault(pid, set()).add(event)
    return events


def check_workers(log, *, jit_allowed=True):
    """Require an active, distinct domain and the expected JIT decision.

    Parent and child can log in either order. Scope PID matches to one
    browser lifetime, and compare the actual rights to the launch request.
    A socket or content worker may exit before its siblings even start.
    """
    launched = re.findall(r'Firefox worker role=(\S+) pid=(\d+) rights=([0-9a-f]+)', log)
    active = re.findall(r'Firefox child pid=(\d+) domain=(\d+) rights=([0-9a-f]+) jit=(\d+)', log)
    ready = set(re.findall(r'Firefox child ready pid=(\d+)', log))
    observed = set()
    domains = set()
    events = jit_events(log)
    content = {}
    for pid, domain, rights, jit in active:
        if int(domain) == 0 or domain in domains:
            raise RuntimeError('missing or shared Firefox worker domain')
        domains.add(domain)
        roles = {role for role, parent_pid, mask in launched
                 if pid == parent_pid and rights == mask}
        if not roles or bool(int(jit)) != (jit_allowed and roles == {'tab'}):
            raise RuntimeError(f'unexpected Firefox worker pid={pid} roles={roles} jit={jit}')
        if bool(int(rights, 16) & (1 << 15)) != (roles == {'tab'}):
            raise RuntimeError(f'unexpected audio policy for {roles}')
        tiers = events.get(pid, set())
        if not int(jit) and tiers - {'portable', 'portable-entry'}:
            raise RuntimeError(f'native engine in denied worker pid={pid}: {tiers}')
        if tiers & {'native', 'baseline', 'ion'} and tiers & {'portable', 'portable-entry'}:
            raise RuntimeError(f'inconsistent engine in worker pid={pid}: {tiers}')
        if pid in ready:
            observed.update(roles)
            if roles == {'tab'}:
                content[pid] = tiers
    if not {'socket', 'tab'}.issubset(observed):
        raise RuntimeError('missing confined content or socket process')
    required = {'native', 'baseline', 'ion'} if jit_allowed else {'portable', 'portable-entry'}
    if not any(required <= tiers for tiers in content.values()):
        raise RuntimeError(f'missing content-process tiers {required}: {content}')
    return dict(worker_roles=sorted(observed),
                content_jit_events={pid: sorted(tiers) for pid, tiers in content.items()})


def desktop(base, overlay, renderer, vendor, mode):
    live = mode == 'live'
    audio = mode == 'audio'
    vm = base / renderer
    with tempfile.TemporaryDirectory(dir=vm) as temp:
        image = Path(temp) / 'root.img'
        root_image.create(image, vm / 'userspace', 'busybox', login='firstboot',
                          packages=overlay, workload_mb=640, network='user' if live else 'isolated')
        suite = f'firefox-{mode}' if live or audio else 'firefox'
        results = vm / (vendor + '-' + suite + '-results' if live or audio else vendor + '-results')
        subprocess.run([
            sys.executable, '-B', ROOT / 'tools/ahci_test.py', '--profile', 'root',
            '--shell', '--shell-kind', 'busybox', '--one-disk', '--login-fixture',
            '--wayland-login', '--tvvt-native', renderer, '--tvvt-native-panel', 'quickshell',
            '--tvvt-suite', suite, '--uefi', '--memory-mib', '8192', '--vendor', vendor,
            '--root-source', image, '--disk', vm / 'images/tvvt-native.img',
            '--executables', vm / 'userspace', '--output', results,
            *(['--nic', '--httpget-nic', 'virtio'] if live else []),
            *(['--httpget-capture'] if live and os.getenv('FIREFOX_LIVE_CAPTURE') == '1' else []),
        ], check=True)
        trace = (results / (suite + '.log')).read_text(errors='replace')
        if live:
            from live import SITES
            # Never match a recycled child PID across browser lifetimes.
            for site in SITES:
                session, marker, trace = trace.partition(f'{site}:0\n')
                if not marker:
                    raise RuntimeError(f'missing exit status for {site}')
                check_workers(session, jit_allowed=os.getenv('FIREFOX_LIVE_NO_JIT') != '1')
                endpoints(session)
            return
        check_workers(trace)
        if audio:
            from audio_fixture import check_pcm
            check_pcm(results / 'browser.wav')


def endpoints(log):
    # One socket pair can be reported at both ends. Don't sum these values
    # into totals or infer latency or network throughput from them.
    direct = re.findall(r'Firefox IPC pid=(\d+) active=\d+ direct=(\d+)/(\d+) '
                        r'bytes=(\d+)/(\d+) kicks=(\d+)', log)
    if not any(int(x[1]) and int(x[2]) for x in direct):
        raise RuntimeError('no bidirectional direct Firefox IPC observed')
    fields = ('pid', 'sends', 'receives', 'sent', 'received', 'kicks')
    return [dict(zip(fields, map(int, row))) for row in direct]


def js_samples(log):
    modes = ('interpreter', 'portable baseline', 'native interpreter',
             'baseline compiler', 'default')
    cases = {'properties', 'regexp', 'wasm-calls'}
    first, steady = {}, {}
    mode = None
    for line in log.splitlines():
        if line.startswith('JS: ') and line[4:] in modes:
            mode = line[4:]
            if mode in steady:
                raise RuntimeError('duplicate JavaScript benchmark mode')
            first[mode], steady[mode] = {}, {}
            continue
        row = re.fullmatch(r'JS: (\S+) check=\d+ first=([\d.]+) ms=([\d.,]+)', line)
        if not row:
            continue
        if mode is None or row[1] in steady[mode]:
            raise RuntimeError('misplaced JavaScript benchmark sample')
        first[mode][row[1]] = float(row[2])
        steady[mode][row[1]] = list(map(float, row[3].split(',')))
    if (set(steady) != set(modes) or
            any(set(v) != cases or any(len(samples) != 5 or min(samples) <= 0
                                       for samples in v.values()) for v in steady.values())):
        raise RuntimeError('incomplete JavaScript comparison')
    return first, steady


def octane_scores(log):
    """Keep suite-local points distinct from the shell's millisecond timings."""
    scores = {'default': {}, 'portable': {}}
    versions = set()
    for version, mode, name, score in re.findall(
            r'SpiderMonkey Octane v(\d+) (\w+) (\S+) ([\d.]+)', log):
        versions.add(version)
        if mode not in scores or name in scores[mode] or float(score) <= 0:
            raise RuntimeError('invalid Octane sample')
        scores[mode][name] = float(score)
    if len(versions) != 1 or any(set(s) != set(fixtures.OCTANE) for s in scores.values()):
        raise RuntimeError('incomplete or mismatched Octane samples')
    return dict(version=versions.pop(), scores=scores)


def report(results, benchmark, package, args):
    serial, = results.glob('*.serial')
    log = serial.read_text(errors='replace')
    runs = []
    *measured, disabled = log.split('Firefox lifecycle_us=')
    for lifetime in measured:
        runs.append(dict(**check_workers(lifetime), endpoints=endpoints(lifetime)))
    # The opt-out case deliberately execs, so no parent stopwatch survives.
    portable = check_workers(disabled, jit_allowed=False)
    times = [int(x) for x in re.findall(r'Firefox lifecycle_us=(\d+)', log)]
    if len(times) < 3 or len(times) != len(runs):
        raise RuntimeError('missing browser lifetime samples')
    for run, elapsed in zip(runs, times):
        run['lifetime_us'] = elapsed
    wait = re.search(r'init: native wait backend=(mwaitx|waitpkg)\b', log, re.IGNORECASE)
    rss = re.search(r'build metrics: .*sampled_group_rss_bytes=(\d+) .*valid=1', log)
    if not wait or not rss or not int(rss[1]):
        raise RuntimeError('missing native wait backend or process group measurements')
    stats = dict(package=package, vcpus=args.cpus, iommu=args.vendor, uefi=args.uefi,
                 fresh_us=times[0], warm_us=times[1:],
                 warm_median_us=statistics.median(times[1:]),
                 runs=runs, no_jit_worker_roles=portable['worker_roles'],
                 no_jit_content_events=portable['content_jit_events'],
                 wait_backend=wait[1], sampled_group_rss_bytes=int(rss[1]))
    if benchmark:
        if len(times) != 6:
            raise RuntimeError('expected one fresh start and five warm starts')
        stats['spidermonkey_first_ms'], stats['spidermonkey_ms'] = js_samples(log)
        if args.source:
            stats['octane'] = octane_scores(log)
    (results / 'firefox.json').write_text(json.dumps(stats, indent=2) + '\n')
    print(f'Firefox lifetime including PNG and exit, fresh {times[0]} us, '
          f'warm median {stats["warm_median_us"]} us, wait backend {wait[1]}, '
          f'sampled group RSS {int(rss[1]) / 2**20:.1f} MiB. Results in {results}.')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('base', type=Path)
    parser.add_argument('suite', choices=['all', 'benchmark', 'desktop', 'audio', 'webgl', 'live', 'runtime',
                                           'loopback', 'headless', 'https', 'network', 'upstream'])
    parser.add_argument('--source', type=Path, help='matching Firefox tree for the upstream suite')
    parser.add_argument('--cpus', type=int, default=4)
    parser.add_argument('--vendor', choices=['amd', 'intel'], required=True)
    parser.add_argument('--uefi', action='store_true')
    parser.add_argument('--renderer', choices=['pixman', 'egl'], default='egl')
    args = parser.parse_args()
    if args.suite == 'upstream' and not args.source:
        parser.error('FIREFOX_SUITE=upstream requires FIREFOX_SOURCE=/path/to/firefox-source')
    base = args.base.resolve()
    graphical = args.suite in ('desktop', 'audio', 'webgl', 'live')
    vm = base / (args.renderer if graphical else 'vm')
    package = verify.check(vm / 'ports-root', tests=True)
    os.environ.pop('FIREFOX_WEBGL_SOURCE', None)
    if args.suite == 'webgl':
        if args.renderer != 'egl':
            parser.error('the WebGL suite requires the accelerated EGL desktop')
        if not args.source:
            for source in sorted((base / 'esr/ports/sources').glob('firefox-esr-*')):
                marker = source / 'browser/config/version_display.txt'
                if marker.is_file() and marker.read_text().strip() == package['package_version']:
                    args.source = source
                    break
        if not args.source:
            parser.error('set FIREFOX_SOURCE to the matching ESR tree for WebGL conformance')
        os.environ['FIREFOX_WEBGL_SOURCE'] = str(args.source.resolve())
    if args.source and args.suite in ('benchmark', 'upstream', 'webgl'):
        version = (args.source / 'browser/config/version_display.txt').read_text().strip()
        if version != package['package_version']:
            parser.error('FIREFOX_SOURCE does not match the packaged Firefox version')
    cc = vm / 'sdk/bin/x86_64-unknown-tunix-cc'
    with tempfile.TemporaryDirectory(dir=vm) as tmp:
        overlay = Path(tmp) / 'overlay'
        fixtures.prepare(cc, vm / 'ports-root', overlay, graphical)
        if args.suite == 'benchmark' and args.source:
            fixtures.octane(args.source, overlay)
        if args.suite == 'upstream':
            # Mozilla's runner changes os.path.relpath on import. Keep that
            # and all source dependencies out of ordinary binary-only tests.
            subprocess.run([sys.executable, '-B', Path(__file__).with_name('upstream.py'),
                            args.source, overlay], check=True)
        if graphical:
            desktop(base, overlay, args.renderer, args.vendor, args.suite)
            return
        suites = (('runtime', 'headless', 'loopback', 'https', 'network')
                  if args.suite == 'all' else [args.suite])
        for suite in suites:
            out = vm / f'{"uefi" if args.uefi else "bios"}-{args.vendor}-{suite}'
            if suite == 'benchmark':
                out = out / f'{args.cpus}-vcpu'
                out.parent.mkdir(exist_ok=True)
            subprocess.run([sys.executable, '-B', Path(__file__).with_name('guest.py'),
                            base, overlay, TESTS / (suite + '.sh'), '--cpus', str(args.cpus),
                            '--vendor', args.vendor, '--output', out,
                            *(['--uefi'] if args.uefi else [])], check=True)
            if suite in ('headless', 'benchmark'):
                report(out, suite == 'benchmark', package, args)
            if suite == 'runtime':
                serial, = out.glob('*.serial')
                events = jit_events(serial.read_text(errors='replace'))
                if not any({'native', 'baseline', 'ion', 'inline-bailout'} <= seen
                           for seen in events.values()):
                    raise RuntimeError('missing evidence of inlined Ion bailout')


if __name__ == '__main__':
    main()
