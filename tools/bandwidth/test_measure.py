import types
import unittest

from measure import ids, parse_output, plan, summarize


class Placements(unittest.TestCase):
    info = {cpu: dict(node=cpu // 8, siblings=[cpu, cpu + 1]) for cpu in range(0, 16, 2)}
    info[1] = dict(node=0, siblings=[0, 1])

    def test_matrix(self):
        runs = plan([0, 2], [8, 10], [1, 2], 'all', 4, self.info, {0, 1})
        self.assertEqual(runs, [('read', 0, 0, 0, 1), ('read', 0, 0, 0, 2), ('read', 0, 1, 8, 1),
                                ('read', 0, 1, 8, 2), ('c2c', 0, 1, 0, 1), ('c2c', 0, 1, 0, 2)])
        self.assertEqual(plan([0], [], [1], 'memory', 1, self.info, {0}), [('read', 0, 0, 0, 1)])
        self.assertEqual(plan([0], [2], [1], 'all', 2, self.info, {0}),
                         [('read', 0, 0, 0, 1), ('c2c', 0, 0, 0, 1)])

    def test_memory_only_can_use_the_entire_worker_budget(self):
        info = {c: dict(node=0, siblings=[c]) for c in range(17)}
        cpus = list(range(16))
        self.assertEqual(plan(cpus, [], [16], 'memory', 16, info, {0}), [('read', 0, 0, 0, 16)])
        with self.assertRaises(ValueError):
            plan(cpus, [], [16], 'memory', 15, info, {0})
        with self.assertRaises(ValueError):
            plan(cpus + [16], [], [16], 'memory', 16, info, {0})
        with self.assertRaises(ValueError):
            plan(cpus, [16], [1], 'c2c', 16, info, {0})

    def test_reject_unsafe_placements(self):
        for sender, peer, limit, nodes in [([0], [1], 2, {0}), ([0], [0], 2, {0}), ([0], [8], 1, {0, 1}),
                                           ([0], [8], 2, {0}), ([0], [8, 2], 2, {0, 1}), ([0], [99], 2, {0}),
                                           ([0], [], 2, {0})]:
            with self.subTest(sender=sender, peer=peer, limit=limit, nodes=nodes), self.assertRaises(ValueError):
                plan(sender, peer, [1], 'all', limit, self.info, nodes)

    def test_reject_invalid_levels(self):
        self.assertEqual(ids('1-3,5'), [1, 2, 3, 5])
        for levels in ('1,1', '3-1', '1,', '2-'):
            with self.assertRaises(ValueError):
                ids(levels)
        for levels in ([2, 1], [0], [1, 3], []):
            with self.assertRaises(ValueError):
                plan([0, 2], [8, 10], levels, 'all', 4, self.info, {0, 1})


class Results(unittest.TestCase):
    def test_bidirectional_payload_and_placement(self):
        args = types.SimpleNamespace(samples=1, cpus=[0, 2], peers=[8, 10], rounds=1024)
        case = ('c2c', 0, 1, 0, 2)
        valid = 'mbind,9,67108864,4000000,3000000,16777216'
        row, = parse_output([valid], case, args, 4096)
        self.assertEqual(row['home_node'], 0)
        self.assertEqual(row['workers'], 4)
        self.assertEqual(row['payload_mbps'], 16777.216)
        self.assertEqual(row['overlap_pct'], 75)
        for lines in ([], [valid.replace('9,', '8,')], [valid.replace('67108864', '33554432')],
                      [valid.replace('3000000', '5000000')], [valid.replace('mbind', 'unchecked')]):
            with self.assertRaises(ValueError):
                list(parse_output(lines, case, args, 4096))

    @staticmethod
    def classify(rates, kind='c2c', target=1, overlap=100, repeats=3, factor=1):
        rows = [dict(kind=kind, source_node=0, target_node=target, count=i, overlap_pct=overlap,
                     payload_mbps=r * factor**j) for i, r in enumerate(rates, 1) for j in range(repeats)]
        return summarize(rows)[1][0]

    def test_no_unverified_saturation(self):
        for opts, expected in ((dict(rates=[10, 20, 40]), 'not_reached'), (dict(rates=[45, 40]), 'insufficient'),
                               (dict(rates=[40, 40, 40], overlap=60), 'unstable'),
                               (dict(rates=[40, 40, 40], factor=2), 'unstable'),
                               (dict(rates=[40, 40, 40], repeats=2), 'insufficient'),
                               (dict(rates=[80, 40, 40, 40]), 'not_reached')):
            with self.subTest(options=opts):
                row = self.classify(**opts)
                self.assertEqual(row['status'], expected)
                self.assertEqual(row['suggested_mbps'], '')

    def test_rate_per_directed_link(self):
        rates = [20, 39, 40, 38]
        for kind, target, knob, value in [('read', 0, '', ''), ('read', 1, 'numa.bandwidth_mbps', 40),
                                           ('c2c', 0, 'coherence.bandwidth_mbps', 40),
                                           ('c2c', 1, 'coherence.bandwidth_mbps', 20)]:
            with self.subTest(kind=kind, target=target):
                row = self.classify(rates, kind, target)
                self.assertEqual(row['status'], 'plateau')
                self.assertEqual(row['knob'], knob)
                self.assertEqual(row['suggested_mbps'], value)
                self.assertEqual(row['best_count'], 3)


if __name__ == '__main__':
    unittest.main()
