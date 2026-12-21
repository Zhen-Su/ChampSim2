import unittest

from measure import jobs, select_pairs, summarize


class HandoffTests(unittest.TestCase):
    cpus = {
        2: dict(node=0, siblings=[2, 3]),
        3: dict(node=0, siblings=[2, 3]),
        4: dict(node=0, siblings=[4, 5]),
        6: dict(node=1, siblings=[6, 7]),
        8: dict(node=1, siblings=[8, 9]),
    }

    def test_select_independent_cores_and_visit_each_pair_once(self):
        pairs = select_pairs(None, self.cpus)
        self.assertEqual(pairs, [[2, 4], [6, 8]])
        self.assertEqual(select_pairs('2:4,6:8', self.cpus), pairs)
        self.assertEqual(list(jobs(pairs)), [(0, 0, 2, 4), (0, 1, 2, 6), (1, 1, 6, 8)])

    def test_reject_siblings_repeats_missing_and_wrong_node(self):
        for choices in ('2:3', '2:2', '2:5', '2:6', '2:4,6', '6:8,2:4'):
            with self.subTest(choices=choices), self.assertRaises(ValueError):
                select_pairs(choices, self.cpus)

    def test_half_round_trip_median_and_symmetric_overlay(self):
        rows = [dict(node_a=i, node_b=j, cpu_a=a, cpu_b=b, rounds=1000, elapsed_ns=elapsed)
                for (i, j, a, b), samples in zip(jobs([[2, 4], [6, 8]]),
                                                 ([40000], [101000, 1300000, 88000], [44000]))
                for elapsed in samples]
        summary, config = summarize(rows, 2)
        self.assertEqual(summary[1]['median_handoff_ns'], 50.5)
        self.assertEqual(config, '[coherence]\nhandoff_ns = "20,51;51,22"\n')
        with self.assertRaises(ValueError):
            summarize(rows[:-1], 2)


if __name__ == '__main__':
    unittest.main()
