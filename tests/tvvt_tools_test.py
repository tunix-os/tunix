# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Host contracts for extended QEMU desktops and the WC comparison."""
import json
from collections import defaultdict
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
import qemu_platform
import run_qemu
import tvvt_wc_report as wc
import wayland_w9
import xwayland_fixture
from firefox import desktop as browser
from virgl import stats as virgl


class DisplayTests(unittest.TestCase):
    def test_host_visible_window(self):
        for size, length in (('0', 0), ('256M', 256 << 20), ('2G', 2 << 30)):
            with patch.dict(os.environ, QEMU_GPU_HOSTMEM=size):
                for model in ('virtio-vga', 'virtio-vga-gl'):
                    expected = length if model == 'virtio-vga-gl' else 0
                    for single in (False, True):
                        output = json.loads(run_qemu.display_device(model, '1600x900', single))
                        self.assertEqual(output.get('hostmem', 0), expected)
                        self.assertEqual(output.get('blob', False), bool(expected))
        for size in ('-1M', '0G', '1G,other=on', '257M', '1', '17179869184G'):
            with patch.dict(os.environ, QEMU_GPU_HOSTMEM=size), self.assertRaises(ValueError):
                run_qemu.display_device('virtio-vga-gl', '1600x900')

    def test_render_notifications(self):
        for enabled in ('1', '0'):
            with patch.dict(os.environ, QEMU_GPU_IOEVENTFD=enabled, QEMU_GPU_HOSTMEM='0'):
                self.assertEqual(qemu_platform.gpu_device_suffix('virtio-vga'), '')
                self.assertEqual(qemu_platform.gpu_device_suffix('virtio-vga-gl'),
                                 ',ioeventfd=' + ('on' if enabled == '1' else 'off'))
                model = json.loads(run_qemu.display_device('virtio-vga-gl', '1600x900'))
                self.assertEqual(model['ioeventfd'], enabled == '1')
                self.assertNotIn('hostmem', model)
        with patch.dict(os.environ, QEMU_GPU_IOEVENTFD='1,other=on'), self.assertRaises(ValueError):
            qemu_platform.gpu_device_options('virtio-vga-gl')

    def test_modes(self):
        for model in ('virtio-vga', 'virtio-vga-gl'):
            gpu = json.loads(run_qemu.display_device(model, '800x1280, 1600x900,1024x768'))
            self.assertEqual(gpu['driver'], model)
            self.assertTrue(gpu['iommu_platform'])
            self.assertEqual(gpu['max_outputs'], 3)
            self.assertEqual([(o['xres'], o['yres']) for o in gpu['outputs']],
                             [(800, 1280), (1600, 900), (1024, 768)])

    def test_invalid_modes(self):
        for value in ('', '-1x930', '300x0', '200x', 'x720', '400x600,', '1024x768x32'):
            with self.subTest(value=value), self.assertRaises(ValueError):
                run_qemu.display_device('virtio-vga', value)


class AudioTests(unittest.TestCase):
    def test_backend_and_capture_opt_in(self):
        # Emulate different builds and login sessions. Never probe a real
        # microphone or touch a desktop daemon during the host tests.
        with patch.object(subprocess, 'run') as probe, patch.object(Path, 'is_socket') as sock:
            probe.return_value.stdout = 'none\nalsa\npa\npipewire\n'
            sock.return_value = False
            self.assertEqual(run_qemu.audio_backend('qemu', Path('/run/absent')), 'none')
            sock.return_value = True
            args = run_qemu.audio_options('qemu', 'auto', False)
            self.assertIn('pipewire,id=sound,timer-period=2000', args)
            self.assertIn('iommu_platform=on', args[-1])
            self.assertIn('streams=1', args[-1])
            probe.return_value.stdout = 'none\nalsa\npa\n'
            args = run_qemu.audio_options('qemu', 'auto', True)
            self.assertIn('pa,id=sound,timer-period=2000', args)
            self.assertIn('streams=2', args[-1])
            probe.return_value.stdout = 'none\nalsa\n'
            self.assertEqual(run_qemu.audio_backend('qemu', Path('/run/live')), 'none')


class SessionTests(unittest.TestCase):
    def test_session_panel_selection(self):
        # Run the installed launcher logic against a private directory. The
        # compositor stub reports its argument vector without starting a VM.
        build = Path(os.environ.get('BUILD_DIR', 'build')).resolve()
        build.mkdir(exist_ok=True, parents=True)
        with tempfile.TemporaryDirectory(dir=build) as tmp:
            root = Path(tmp)
            launcher = Path('userspace/programs/compositor/startwayland').read_text()
            for prefix in ('/tmp/', '/usr/bin/', '/etc/tvvt-wc/'):
                (root / prefix[1:]).mkdir(parents=True)
                launcher = launcher.replace(prefix, '.' + prefix)
            programs = root / 'usr/bin'
            for name in ('tvvt-wc', 'tvvt-shell', 'quickshell', 'waybar'):
                program = programs / name
                program.write_text('#!/bin/sh\nprintf "%s\\n" "$@"\n')
                program.chmod(0o755)
            system = root / 'etc/tvvt-wc/panel'
            user = root / '.config/tvvt-wc/panel'
            user.parent.mkdir(parents=True)

            def check(expected, *args, gpu=False, **env):
                result = subprocess.run(['/bin/sh', '-c', launcher, 'startwayland', *args],
                                        env=dict(HOME=tmp, PATH=os.defpath, **env), cwd=tmp,
                                        text=True, capture_output=True, check=True)
                actual = result.stdout.splitlines()
                panel = ['--panel', './usr/bin/' + expected] if expected else []
                flags = ['--gpu'] if gpu else []
                self.assertEqual(actual, ['--local-session', '--socket', 'wayland-0'] + flags + panel)
                self.assertFalse(list((root / 'tmp').iterdir()))

            check('tvvt-shell')
            check('tvvt-shell', '--gpu', gpu=True)
            renderer = system.with_name('renderer')
            renderer.write_text('egl\n')
            check('tvvt-shell', gpu=True)
            check('tvvt-shell', '--gpu', gpu=True)
            check('tvvt-shell', TVVT_RENDERER='pixman')
            renderer.unlink()
            system.write_text('waybar\n')
            check('waybar')
            user.write_text('quickshell\n')
            check('tvvt-shell')
            check('waybar', TVVT_PANEL='waybar')
            check(None, TVVT_PANEL='none')
            check(None, '--desktop')
            user.write_text('none')
            check(None)
            user.write_text('$(touch unexpected)\n')
            check('tvvt-shell')
            self.assertFalse((root / 'unexpected').exists())
            user.write_text('quickshell\n')
            (programs / 'quickshell').unlink()
            check('waybar')
            self.assertEqual(user.read_text(), 'quickshell\n')
            (programs / 'waybar').unlink()
            check(None)


class ReportTests(unittest.TestCase):
    @patch('builtins.print')
    def test_x11_comparison(self, _print):
        # The client must keep the same accelerated renderer and window size
        # when switching between GLX, EGL on X11 and EGL on Wayland.
        report = ('direct rendering: Yes\n    Accelerated: yes\nOpenGL renderer string: GPU\n'
                  'XCB GetGeometry n=10 p50=3 p95=6 p99=9 ns\n'
                  'XCB create+destroy n=10 mean=12 ns\n'
                  '32 reps @ 0.1 msec ( 10000.0/sec): PutImage 100x100 square\n'
                  '32 reps @ 0.2 msec ( 5000.0/sec): ShmPutImage 100x100 square\n')
        samples = [(0, 400), (3200000000, 390), (3000000000, 380)]
        samples.extend((6000000000, 200) for _ in range(4))
        samples.extend((9000000000, 10 if i else 170) for i in range(8))
        for start, frames in samples:
            report += (f'Wayland swaps 640x480 frames={frames} start={start} '
                       'elapsed=2000000000 cpu=500 ns renderer=GPU\n')
        for start, frames in samples:
            report += (f'Wayland translucent swaps 640x480 frames={frames} start={12000000000 + start} '
                       'elapsed=2000000000 cpu=500 ns renderer=GPU\n')
        for op in ('sync', 'commit', 'descriptor'):
            report += f'Wayland {op} n=100 mean=12 p50=10 p95=20 p99=31 cpu=4 ns\n'
        for name in ('glmark2', 'glmark2-egl', 'glmark2-es2', 'glmark2-es2-wayland'):
            report += (f'Begin {name}\nGL_RENDERER: GPU\nSurface Size: 640x480 windowed\n'
                       '[build] duration=2: FPS: 100 FrameTime: 10.00 ms Frames: 200\n'
                       '[texture] duration=2: FPS: 200 FrameTime: 5.00 ms Frames: 400\n'
                       '[desktop] duration=2: FPS: 125 FrameTime: 8.00 ms Frames: 250\n'
                       '[buffer] duration=2: FPS: 80 FrameTime: 12.50 ms Frames: 160\n'
                       '[terrain] duration=2: FPS: 40 FrameTime: 25.00 ms Frames: 80\n'
                       f'End {name}\n')
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            xwayland_fixture.collect_x11_benchmark(report, root)
            results = json.loads((root / 'xwayland.json').read_text())
            self.assertEqual(results['uploads']['PutImage']['count'], 32)
            self.assertEqual(results['wayland']['descriptor']['p95_ns'], 20)
            self.assertEqual(results['wayland']['swaps']['submissions_per_second'], 200)
            pair = results['wayland']['concurrent_swaps']
            self.assertEqual(pair['overlap_ns'], 1800000000)
            self.assertEqual(pair['submissions_per_second'], 350)
            scaling = results['wayland']['swap_scaling']
            self.assertEqual(results['wayland']['translucent_scaling']['4']['fairness'], 1)
            self.assertEqual(scaling['4']['fairness'], 1)
            self.assertEqual(scaling['4']['client_cpu_ns_per_swap'], 2.5)
            self.assertLess(scaling['8']['fairness'], 0.25)
            self.assertNotIn('slots', results['wayland'])
            counters = 'Desktop slots: registrations=5 attachments=800 acquisitions=60\n'
            xwayland_fixture.collect_x11_benchmark(report, root, compositor_log=counters)
            stats = json.loads((root / 'xwayland.json').read_text())['wayland']['slots']
            self.assertEqual(stats, dict(registrations=5, attachments=800, acquisitions=60))
            for log in (counters * 2, counters.replace('=5 ', '=0 '),
                        counters.replace('=60', '=801')):
                with self.assertRaisesRegex(RuntimeError, 'presentation counters'):
                    xwayland_fixture.collect_x11_benchmark(report, root, compositor_log=log)
            self.assertEqual(results['scenes']['glmark2-egl']['results'][1]['frames'], 400)
            self.assertEqual(results['scenes']['glmark2-es2-wayland']['results'][-1]['scene'],
                             'terrain')
            for old, new in [('Accelerated: yes', 'Accelerated: no'), ('p95=6', 'p95=10'),
                             ('32 reps', '16 reps'), ('ShmPutImage', 'PutImage'),
                             ('descriptor n=100', 'descriptor n=10'), ('p99=31', 'p99=9'),
                             ('translucent swaps', 'swaps'),
                             ('Wayland sync', 'Wayland commit'),
                             ('start=3200000000', 'start=5100000000'),
                             ('start=3000000000', 'start=1900000000'),
                             ('start=9000000000', 'start=5000000000'),
                             ('elapsed=2000000000', 'elapsed=1000'), ('renderer=GPU', 'renderer=CPU'),
                             ('frames=400', 'frames=0'),
                             ('GL_RENDERER: GPU', 'GL_RENDERER: CPU'), ('640x480', '800x600'),
                             ('Frames: 200', 'Frames: 0'), ('End glmark2-egl', ''),
                             ('[texture]', '[build]'), ('[buffer]', '[desktop]'),
                             ('[terrain]', '')]:
                with self.subTest(old=old), self.assertRaises(RuntimeError):
                    xwayland_fixture.collect_x11_benchmark(report.replace(old, new, 1), root)

    @patch('builtins.print')
    def test_webgl_counts(self, _print):
        one = 'Firefox WebGL CTS 1/52/6835/0/0\n'
        two = 'Firefox WebGL CTS 2/883/88424/3/0\n'
        result = browser.webgl_counts(one + two)
        self.assertEqual(result['2'], dict(pages=883, passed=88424, skipped=3, failed=0))
        for invalid in (one, two, two + one, one + one + two,
                        one + two.replace('/883/', '/0/'), one + two.replace('/88424/', '/0/'),
                        one + two.replace('/3/0', '/3/1'),
                        one + 'Firefox WebGL CTS 2/error/missing%20pixels\n' + two):
            with self.assertRaises(RuntimeError):
                browser.webgl_counts(invalid)

    def test_graphics_profiles(self):
        with tempfile.TemporaryDirectory() as tmp:
            log = Path(tmp) / 'guest.log'
            gl = 'VA GL version=4.6 (Core Profile) Mesa shading=4.60 renderer=virgl (host)\n'
            es = 'VA GLES version=OpenGL ES 3.2 Mesa shading=3.20 renderer=virgl (host)\n'
            log.write_text(gl + es)
            self.assertEqual(virgl.profiles(log)['GL'], ('4.6 (Core Profile) Mesa', 'virgl (host)'))
            for invalid in (gl, es, gl + es + gl, gl + es.replace('virgl', 'softpipe')):
                log.write_text(invalid)
                with self.assertRaises(ValueError):
                    virgl.profiles(log)

    def test_graphics_batches(self):
        with tempfile.TemporaryDirectory() as tmp:
            log = Path(tmp) / 'guest.log'
            rows = [f'mesa timing workload={name} sample={sample} count=8 size=1024 ns=880 cpu_ns=24\n'
                    for name in sorted(virgl.WORKLOADS)
                    for sample in range(1, virgl.TIMED_PASSES + 1)]
            log.write_text(''.join(rows))
            self.assertEqual(virgl.load(log)['upload', 8, 1024][0], (110, 3))
            for invalid in (rows[:-1], rows + rows, [r for r in rows if 'sample=11 ' not in r],
                            [r.replace('count=8', 'count=0') for r in rows]):
                log.write_text(''.join(invalid))
                with self.assertRaises(ValueError):
                    virgl.load(log)

    def test_keys_without_frame_files(self):
        login = dict(renderer='egl', panel='waybar', text_restored=True, loads=['idle', 'cpu'],
                     samples_per_case=2, tuning=[], synchronous_present=False, loaded_workers=1)
        cases = [([1000000, 1000001], [], 'set-1'),
                 ([2000000, 1000], [{'units_per_second': 10}], 'set-1')]
        with (patch.object(Path, 'glob', return_value=[Path('vm.login.json')]),
              patch.object(wc, 'read', return_value=login),
              patch.object(wc, 'guest_profile', return_value={}),
              patch.object(wc, 'placement', return_value=([1, 2], [0])),
              patch.object(wc, 'key_profile', return_value={}),
              patch.object(wc, 'measure', side_effect=cases * 2)):
            profiles = {}
            result = wc.pool([Path('run')], profiles, False, keys_only=True)
            self.assertEqual(set(result), {'keys-idle', 'keys-cpu'})
            self.assertEqual(result['keys-idle']['over_1ms'], 1)
            self.assertEqual(result['keys-cpu']['p99'], 2000)
            self.assertEqual(result['keys-cpu']['background_units_per_second'], 10)

            login['panel'] = 'quickshell'
            with self.assertRaisesRegex(ValueError, 'expected egl with waybar'):
                wc.pool([Path('another')], profiles, False, keys_only=True)
            with self.assertRaisesRegex(ValueError, 'missing panel launch'):
                wc.pool([Path('another')], {}, False, panel='quickshell', keys_only=True)
            login['panel_idle'] = dict(elapsed_ns=4000000000, user_ns=100, kernel_ns=10,
                                       first_map_ns=200, rss_bytes=27000000, commits=1, threads=4)
            result = wc.pool([Path('another')], {}, False, panel='quickshell', keys_only=True)
            self.assertEqual(result['panel']['name'], 'quickshell')
            self.assertEqual(len(result['panel']['observations']['keys']), 1)

    def test_panel_clocks(self):
        row = dict(elapsed_ns=4000000000, user_ns=7000000, kernel_ns=1000000, first_map_ns=91250000,
                   rss_bytes=17 << 20, commits=2, threads=3)
        self.assertEqual(wc.panel_counters(row),
                         dict(first_map_ms=91.25, window_s=4, cpu_percent_of_core=.2, layer_commits_per_second=.5,
                              resident_mib=17, threads=3))
        slow = wc.panel_counters(row | dict(window_s=80, elapsed_ns=80 * 10**9, commits=4,
                                            initial_rss_bytes=16 << 20))
        self.assertEqual(slow['initial_resident_mib'], 16)
        self.assertEqual(slow['cpu_percent_of_core'], .01)
        self.assertEqual(slow['layer_commits_per_second'], .05)
        stages = dict(registry_ns=36000000, layer_ns=61000000,
                      initial_user_ns=21000000, initial_kernel_ns=4000000)
        timed = wc.panel_counters(row | stages)
        self.assertEqual(timed['to_registry_ms'], 36)
        self.assertEqual(timed['registry_to_layer_ms'], 25)
        self.assertEqual(timed['layer_to_map_ms'], 30.25)
        for bad in (dict(elapsed_ns=0), dict(threads=0), dict(user_ns=-1),
                    dict(window_s=0), dict(window_s=60), stages | dict(registry_ns=64000000),
                    stages | dict(layer_ns=99000000)):
            with self.assertRaises(ValueError):
                wc.panel_counters(row | bad)
        login = dict(renderer='egl', panel='waybar', panel_idle=row)
        with (patch.object(Path, 'glob', return_value=[Path('vm.login.json')]),
              patch.object(wc, 'read', return_value=login),
              patch.object(wc, 'guest_profile', return_value={}),
              self.assertRaisesRegex(ValueError, 'mismatched idle')):
            wc.pool([Path('run')], {'idle_seconds': 80}, False, keys_only=True, panel='waybar')

    def test_stable_placement(self):
        threads = [dict(tid=99, cpus=[6]), dict(tid=98, cpus=[1, 3])]
        mask = dict(vcpu_cpus=[6], helper_cpus=[1, 3], vcpus=[{'thread-id': 99}],
                    measurement_start=threads, measurement_end=threads)
        with patch.object(wc, 'read', return_value=mask):
            self.assertEqual(wc.placement('report'), ([6], [1, 3]))
            for invalid in (threads[1:], [threads[0], dict(tid=98, cpus=[6])]):
                mask['measurement_end'] = invalid
                with self.assertRaises(ValueError):
                    wc.placement('report')

    def test_frame_pacing(self):
        with patch.object(Path, 'exists', return_value=False):
            self.assertIsNone(wc.collect_pacing(Path(), {}))
            with self.assertRaisesRegex(ValueError, 'missing paired animation data'):
                wc.collect_pacing(Path(), {}, required=True)
        window = dict(width=800, height=600, refresh=None, count=2, intervals_ns=[15, 19])
        fullscreen = dict(window, width=1440, height=900, intervals_ns=[12, 13])
        with patch.object(Path, 'exists', return_value=True), patch.object(
                wc, 'read', return_value=dict(window=window, fullscreen=fullscreen)):
            samples = {}
            first = wc.collect_pacing(Path(), samples)
            fullscreen['height'] = 1024
            self.assertNotEqual(first, wc.collect_pacing(Path(), samples))
            self.assertEqual(samples['swap-fullscreen'], [12, 13, 12, 13])
            self.assertEqual(samples['swap-window'], [15, 19, 15, 19])
            window['count'] = 3
            with self.assertRaises(ValueError):
                wc.collect_pacing(Path(), {})

    def test_taskbar_pairs(self):
        rows = [dict(cycle=1, action=action, hold_ns=50, rfb_ns=duration)
                for action, duration in [('minimize', 140), ('restore', 190)]]
        sample = dict(events=rows, hold_ns=49, warmup=8)
        with patch.object(wc, 'read', return_value=sample):
            times = defaultdict(list)
            self.assertEqual(wc.collect_taskbar(Path(), 'cpu', 1, 'pixman-', times), (1, 49, 8))
            self.assertEqual(times['pixman-task-minimize-cpu'], [140])
            self.assertEqual(times['pixman-task-restore-cpu'], [190])
            self.assertEqual(times['pixman-task-hold-cpu'], [50, 50])
            for invalid in (rows[:-1], rows[::-1], [rows[0], dict(rows[1], hold_ns=200)]):
                sample['events'] = invalid
                with self.assertRaises(ValueError):
                    wc.collect_taskbar(Path(), 'cpu', 1, '', defaultdict(list))

    def test_visible_sequence(self):
        control = json.dumps(dict(refresh_control_ns=[135]))
        sample = json.dumps(dict(sequence=1, rfb_ns=1200))
        with patch.object(wc, 'read', return_value={'gui-idle': []}), \
                patch.object(Path, 'read_text', return_value=control + '\n' + sample):
            self.assertEqual(wc.measure(Path(), 'gui-idle', 1), ([1200], [], None))
            with self.assertRaises(ValueError):
                wc.measure(Path(), 'gui-idle', 2)

    def test_terminal_frames(self):
        # The Big Terminal handles shell commands, warmup keys and multiple
        # benchmark cases. Only include commits containing a measured read.
        text = ("W9FRAME tty 1 0 10 20 21 22 23 24 25\n"
                "W9FRAME tty 2 0 30 40 41 42 43 44 45\n"
                "W9FRAME client 3 0 41 43 44 45 46 47 48\n"
                "W9FRAME tty 4 0 50 60 61 62 63 64 65\n")
        frames = wayland_w9.terminal_frames(text, [(65, 39), (66, 50)])
        self.assertEqual([row[0] for row in frames], [2, 4])
        for reads in ([(65, 42)], [(65, 31), (66, 32)], [(65, 90)]):
            with self.subTest(reads=reads), self.assertRaises(RuntimeError):
                wayland_w9.terminal_frames(text, reads)

    def test_key_profile(self):
        driver = dict(pattern='paced', seed=12, pointer=False, order=['a', 'd'])
        with patch.object(wc, 'read', side_effect=[driver, [{}], driver,
                                                  [dict(publish_to_forward=1, forward_to_flush=0)]]):
            plain = wc.key_profile(Path(), 'keys-cpu')
            traced = wc.key_profile(Path(), 'keys-cpu')
        self.assertNotEqual(plain, traced)
        self.assertTrue(traced['trace'] and traced['flush'])

    def test_guest_clock(self):
        info = dict(origin='irq-handler-entry', sample_count=1, workers=[], scan_set=2)
        stages = [dict(ordinal=3, irq_to_callback=12000)]
        rows = [dict(ordinal=i, client_ns=22000, kernel_ns=10000, pressed=i % 2,
                     origin=info['origin']) for i in range(1, 5)]
        with patch.object(Path, 'read_text', return_value='\n'.join(map(json.dumps, rows))), \
                patch.object(wc, 'read', side_effect=[info, stages, info, stages]):
            self.assertEqual(wc.measure(Path(), 'keys-idle', 1), ([12000], [], 2))
            stages[0]['ordinal'] = 1
            with self.assertRaises(ValueError):
                wc.measure(Path(), 'keys-idle', 1)


if __name__ == '__main__':
    unittest.main()
