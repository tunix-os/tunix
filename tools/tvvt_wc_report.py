"""Pool matching WC keyboard, visible-response and frame pacing runs by clock."""
import argparse
from collections import defaultdict
import json
import math
from pathlib import Path
from statistics import mean


def read(path):
    return json.loads(path.read_bytes())


def guest_profile(directory):
    """Retain geometry, topology and clocks without comparing temporary disk paths."""
    command, = directory.glob('*.command.json')
    serial, = directory.glob('*.serial')
    options = read(command)
    waits = {line.split(b'=', 1)[1].strip() for line in serial.read_bytes().splitlines()
             if line.startswith(b'init: native wait backend=')}
    if len(waits) != 1 or not waits <= {b'mwaitx', b'waitpkg'}:
        raise ValueError(f'{directory}: unqualified guest wait backend')
    fields = ('-machine', '-accel', '-cpu', '-m', '-smp', '-display')
    values = {flag: options[options.index(flag) + 1] for flag in fields}
    if values['-accel'] != 'kvm':
        raise ValueError(f'{directory}: hardware acceleration required')
    devices = [options[i + 1] for i, option in enumerate(options) if option == '-device']
    return values, devices, waits


def placement(path):
    """Check the actual thread masks retained by qemu_affinity at both boundaries."""
    record = read(path)
    pins, helpers = record['vcpu_cpus'], record['helper_cpus']
    expected = {row['thread-id']: [cpu] for row, cpu in zip(record['vcpus'], pins, strict=True)}
    if (not pins or not helpers or len(expected) != len(pins) or
            len(set(pins)) != len(pins) or set(pins) & set(helpers)):
        raise ValueError(f'{path}: incomplete or overlapping CPU assignment')
    for boundary in ('measurement_start', 'measurement_end'):
        threads = {row['tid']: row['cpus'] for row in record[boundary]}
        if not expected.keys() <= threads.keys() or any(
                cpus != expected.get(tid, helpers) for tid, cpus in threads.items()):
            raise ValueError(f'{path}: thread placement changed at {boundary}')
    return pins, helpers


def measure(directory, case, count):
    """RFB has a control row. Keyboard logs contain warmup and release edges."""
    rows = [json.loads(line) for line in (directory / f'{case}.jsonl').read_text().splitlines()]
    if count < 1 or not rows:
        raise ValueError(f'{directory}/{case}: missing samples')
    if case.startswith('keys-'):
        info = read(directory / f'{case}.json')
        if info['origin'] != 'irq-handler-entry' or info['sample_count'] != count:
            raise ValueError(f'{directory}/{case}: incompatible input timestamps')
        presses = [row for row in rows if row['pressed']][-count:]
        # Match the post-warmup ordinals retained by the per-stage collector.
        stages = read(directory / f'{case}-stages.json')
        if len({p['ordinal'] for p in presses}) != count or any(
                p['ordinal'] != s['ordinal'] or p['origin'] != info['origin'] or
                p['client_ns'] - p['kernel_ns'] != s['irq_to_callback']
                for p, s in zip(presses, stages, strict=True)):
            raise ValueError(f'{directory}/{case}: inconsistent press trace')
        return [s['irq_to_callback'] for s in stages], info['workers'], info['scan_set']
    if not rows[0].get('refresh_control_ns') or [r['sequence'] for r in rows[1:]] != list(
            range(1, count + 1)):
        raise ValueError(f'{directory}/{case}: incomplete RFB observations')
    return [r['rfb_ns'] for r in rows[1:]], read(directory / 'w9-work.json')[case], None


def key_profile(directory, case):
    """Match actual injection order as well as pacing, seed and optional probes."""
    driver = read(directory / f'{case}-driver.json')
    stages = read(directory / f'{case}-stages.json')
    return dict(pattern=driver['pattern'], seed=driver['seed'], pointer=driver['pointer'],
                order=driver['order'], trace=any('publish_to_forward' in s for s in stages),
                flush=any('forward_to_flush' in s for s in stages))


def collect_pacing(directory, samples):
    """Keep the two swap sizes separate and compare only identical animation runs."""
    path = directory / 'w9-animation.json'
    if not path.exists():
        return None
    run = read(path)
    profile = {}
    for shape in ('window', 'fullscreen'):
        case = run[shape]
        times = case['intervals_ns']
        if (not times or case['count'] != len(times) or min(times) <= 0 or
                case['width'] <= 0 or case['height'] <= 0):
            raise ValueError(f'{path}: incomplete {shape} animation')
        profile[shape] = (case['width'], case['height'], case['refresh'], len(times))
        samples.setdefault(f'swap-{shape}', []).extend(times)
    return profile


def pool(prefixes, profiles, pixman):
    """Pool individual observations. Do not average percentiles across guest boots."""
    samples, background = defaultdict(list), defaultdict(list)
    cases = [('keys', ['keys']), ('egl', ['gui', 'terminal'])]
    if pixman:
        cases.append(('pixman-latency', ['gui', 'terminal']))
    for prefix in prefixes:
        for suffix, apps in cases:
            directory = Path(f'{prefix}-{suffix}')
            login, = directory.glob('*.login.json')
            run = read(login)
            guest = guest_profile(directory)
            renderer = 'pixman' if suffix == 'pixman-latency' else 'egl'
            if run['renderer'] != renderer or run['panel'] != 'waybar':
                raise ValueError(f'{directory}: expected {renderer} with Waybar')
            if not run['text_restored'] or run['loads'] != ['idle', 'cpu']:
                raise ValueError(f'{directory}: expected both loads and a completed login')
            if suffix == 'egl':
                pacing = collect_pacing(directory, samples)
                if profiles.setdefault('pacing', pacing) != pacing:
                    raise ValueError(f'{directory}: mismatched animation geometry or sample count')
            for load in run['loads']:
                for app in apps:
                    case = f'{app}-{load}'
                    count = run['samples_per_case']
                    times, workers, scan = measure(directory, case, count)
                    pins, helpers = placement(directory / f'{case}-affinity.json')
                    profile = dict(guest=guest, renderer=renderer, panel=run['panel'], tuning=run['tuning'],
                                   synchronous=run['synchronous_present'], vcpus=pins,
                                   helpers=helpers, workers=run['loaded_workers'], scan_set=scan,
                                   extended=run.get('extended', False), samples=count,
                                   force_compose=run.get('force_compose', False),
                                   trace=(directory / f'{case}-guest.json').exists(),
                                   keyboard=key_profile(directory, case) if app == 'keys' else None)
                    result = f'pixman-{case}' if renderer == 'pixman' else case
                    if profiles.setdefault(result, profile) != profile:
                        raise ValueError(f'{directory}: mismatched {case} conditions')
                    if min(times) < 0 or len(workers) != (profile['workers'] if load == 'cpu' else 0):
                        raise ValueError(f'{directory}: invalid timing or load for {case}')
                    samples[result].extend(times)
                    if workers:
                        background[result].append(sum(w['units_per_second'] for w in workers))

    results = {}
    for case, values in samples.items():
        values.sort()
        unit, divisor = ('us', 1000) if case.startswith('keys-') else ('ms', 1000000)
        result = results[case] = dict(count=len(values), unit=unit)
        if case.startswith('swap-'):
            result['frames_per_second'] = round(len(values) * 1e9 / sum(values), 2)
        for p in (50, 95, 99):
            result[f'p{p}'] = round(values[math.ceil(len(values) * p / 100) - 1] / divisor, 2)
        if background[case]:
            result['background_units_per_second'] = round(mean(background[case]))
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('prefix', type=Path, nargs='+', help='WC_RESULTS prefix for each run')
    parser.add_argument('--pixman', action='store_true', help='include the matched software run')
    parser.add_argument('--before', type=Path, nargs='+', help='optional matching baseline prefixes')
    args = parser.parse_args()
    prefixes = [p.resolve() for p in args.prefix + (args.before or [])]
    if len(set(prefixes)) != len(prefixes):
        parser.error('each run must be listed only once')
    try:
        profiles = {}
        report = dict(current=pool(args.prefix, profiles, args.pixman))
        if args.before:
            report['before'] = pool(args.before, profiles, args.pixman)
        print(json.dumps(report, indent=2))
    except (OSError, ValueError, KeyError, IndexError, TypeError) as exc:
        parser.error(str(exc))


if __name__ == '__main__':
    main()
