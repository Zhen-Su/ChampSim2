import csv
import hashlib
import json
from pathlib import Path
import tempfile
import unittest

from analyze_regressions import SOURCE, analyze, read_rows, verify_native


class RegressionTests(unittest.TestCase):
    def test_sealed_and_reserve_decomposition(self):
        rows = analyze()
        self.assertEqual(len(rows), 14)
        self.assertEqual(len({r['case'] for r in rows}), 10)
        self.assertEqual(sum(r['cohort'] == 'sealed' for r in rows), 7)
        self.assertEqual(sum(r['mechanism'] == 'sets' for r in rows), 5)
        self.assertTrue(all(r['unresolved_cycles_delta'] == '' for r in rows))
        self.assertEqual(sum(r['unresolved_cycles_delta'] != '' for r in analyze(extra=None)), 3)
        self.assertEqual(sum(r['other_batch_delta_pp'] < 0 for r in rows), 6)
        original = {(r['case'], r['cohort']): r for r in read_rows(SOURCE / 'cohorts.csv')}
        for r in rows:
            match = original[r['case'], r['cohort']]
            net = sum(v or 0 for k, v in r.items() if k.endswith('_cycles_delta'))
            self.assertEqual(net, int(match['current']) - int(match['previous']))
            self.assertGreater(r['delta_abs_pp'], 0)
        reversal = next(r for r in rows if r['case'] == 'smalllookup1-112' and r['cohort'] == 'sealed')
        self.assertEqual(reversal['delta_abs_pp'], 10.6156)
        self.assertEqual(reversal['quota_cycles_delta'], -63966)
        self.assertEqual(reversal['jitter_cycles_delta'], 16)

    def test_check_round_maxima_and_digest(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            data = folder / 'native.csv'
            with data.open('w', newline='') as stream:
                writer = csv.writer(stream)
                writer.writerow(('sample', 'worker', 'cycles'))
                for sample in range(9):
                    for cpu in range(2):
                        writer.writerow((sample, cpu, 10 + sample if sample % 2 == cpu else 1))
            meta = dict(samples=9, cpus=2, csv_sha256=hashlib.sha256(data.read_bytes()).hexdigest())
            (folder / 'native.json').write_text(json.dumps(meta))
            row = dict(native=14, variation_pct=14.286)
            verify_native(folder, row)
            data.write_text('changed')
            with self.assertRaisesRegex(ValueError, 'digest mismatch'):
                verify_native(folder, row)
