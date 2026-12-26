"""Exercise a private synthetic sysfs layout. No hardware or privileges needed."""
import json
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

import llc_monitor as monitor


class LlcMonitorTests(unittest.TestCase):
    def setUp(self):
        tmp = TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.cpu = Path(tmp.name) / 'cpu'
        self.root = Path(tmp.name) / 'resctrl'
        patcher = patch.multiple(monitor, CPU_ROOT=self.cpu, RESCTRL=self.root)
        patcher.start()
        self.addCleanup(patcher.stop)

    @staticmethod
    def write(path, value):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(f'{value}\n', encoding='ascii')

    def cache(self, cpu, domain=8, shared='2-3,6', size='57344K', index=3, level=3):
        path = self.cpu / f'cpu{cpu}' / 'cache' / f'index{index}'
        for key, value in dict(id=domain, shared_cpu_list=shared, size=size, level=level, type='Unified').items():
            if value is not None:
                self.write(path / key, value)

    def counter(self, group, value, domain=8):
        self.write(self.root / group / 'mon_data' / f'mon_L3_{domain:02d}' / 'llc_occupancy', value)

    def test_aggregate_once_per_domain_and_keep_groups_anonymous(self):
        self.cache(2)
        self.cache(6, index=4, size='56M')
        self.counter('', 8 << 20)
        self.counter('mon_groups/private', 4 << 20)
        self.counter('private-control', 6 << 20)
        self.counter('private-control/mon_groups/private', 6 << 20)
        self.write(self.root / 'private-control' / 'tasks', 'private')
        self.write(self.root / 'info' / 'L3_MON' / 'mon_features', 'llc_occupancy')
        before = {p: p.read_bytes() for p in self.root.rglob('*') if p.is_file()}
        data = monitor.snapshot([6, 2, 6])
        self.assertEqual(data['status'], 'available')
        self.assertEqual(data['cpus'], [2, 6])
        only, = data['domains']
        self.assertEqual(only, dict(id=8, cpus=[2, 6], shared_cpus=[2, 3, 6], capacity_bytes=56 << 20,
                                    occupancy_bytes=14 << 20, occupancy_pct=25.0,
                                    status='available', scope='resctrl_visible'))
        self.assertNotIn('private', json.dumps(data))
        self.assertEqual(before, {p: p.read_bytes() for p in self.root.rglob('*') if p.is_file()})

    def test_mon_groups_only_are_partial(self):
        self.cache(3)
        self.counter('', 'Unavailable')
        self.counter('mon_groups/a', 100)
        self.counter('mon_groups/b', 200)
        self.counter('mon_groups/c', 'Error')
        self.counter('another', 500)
        data = monitor.snapshot([3])
        self.assertEqual(data['status'], 'partial')
        entry, = data['domains']
        self.assertEqual(entry['occupancy_bytes'], 800)
        self.assertEqual(entry['status'], 'partial')

    def test_zero_is_a_measurement_and_missing_is_not(self):
        self.cache(3)
        self.cache(11, domain=10, shared='11-12')
        self.counter('', 0)
        self.counter('', 'Unavailable', 10)
        data = monitor.snapshot([3, 11])
        self.assertEqual(data['status'], 'partial')
        first, second = data['domains']
        self.assertEqual(first['occupancy_pct'], 0)
        self.assertEqual(first['status'], 'available')
        self.assertEqual(second['status'], 'unavailable')
        self.assertIsNone(second['occupancy_bytes'])
        self.assertIsNone(second['occupancy_pct'])

    def test_no_resctrl_still_reports_topology(self):
        self.cache(3)
        data = monitor.snapshot([3])
        self.assertEqual(data['status'], 'unavailable')
        self.assertEqual(data['domains'][0]['capacity_bytes'], 56 << 20)
        self.assertEqual(data['domains'][0]['id'], 8)
        self.assertIsNone(data['domains'][0]['occupancy_bytes'])

    def test_unreadable_counters(self):
        self.cache(3)
        self.counter('', 42)
        original = Path.read_text

        def restricted(path, **kwargs):
            if path.name == 'llc_occupancy':
                raise PermissionError('denied')
            return original(path, **kwargs)

        with patch.object(Path, 'read_text', restricted):
            self.assertEqual(monitor.snapshot([3])['status'], 'unavailable')

    def test_no_domain_guess_or_saturation(self):
        self.counter('', 100, domain=0)
        self.counter('', 1 << 30)
        self.cache(2, domain=None)
        self.cache(3)
        self.cache(4, shared='4-2', domain=0)
        self.cache(5, domain=0, shared='5', level=2)
        for cpu in [2, 3, 4, 5, 6]:
            with self.subTest(cpu=cpu):
                entry, = monitor.snapshot([cpu])['domains']
                self.assertEqual(entry['status'], 'unavailable')
                self.assertIsNone(entry['occupancy_pct'])

    def test_conflicting_cache_descriptions(self):
        self.cache(2, shared='2-3')
        self.cache(3, shared='3-4')
        self.counter('', 100)
        self.assertEqual(monitor.snapshot([2, 3])['status'], 'unavailable')

    def test_invalid_cpu_list(self):
        for cpus in [[], [-1], [True], ['1']]:
            with self.subTest(cpus=cpus), self.assertRaises(ValueError):
                monitor.snapshot(cpus)
