"""Host contracts for extended QEMU desktops and the WC comparison."""
import json
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
import run_qemu
import tvvt_wc_report as wc
import wayland_w9


class DisplayTests(unittest.TestCase):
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


class ReportTests(unittest.TestCase):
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
