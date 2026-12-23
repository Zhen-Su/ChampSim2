import hashlib
from pathlib import Path
import tempfile
import unittest

from numa_sweep import check_elf, placement


class BindingTest(unittest.TestCase):
    policy = 'policy: bind\npreferred node: 3\nphyscpubind: 44 \ncpubind: 0 \nnodebind: 0 \nmembind: 3 \n'

    def test_per_process_policy(self):
        self.assertEqual(placement(self.policy, 44, 3), 0)
        self.assertEqual(placement(self.policy.replace('cpubind: 0', 'cpubind: 2'), 44, 3), 2)

    def test_reject_partial_and_ambiguous_policies(self):
        for policy in (self.policy.replace('bind\n', 'default\n'), self.policy.replace('44 ', '45 '),
                       self.policy.replace('membind: 3', 'membind: 2 3'), self.policy + 'membind: 3\n',
                       self.policy.replace('cpubind: 0', 'cpubind: 5')):
            with self.subTest(policy=policy), self.assertRaises(ValueError):
                placement(policy, 44, 3)

    def test_capture_and_measurement_must_match_elf(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            elf = root / 'query'
            elf.write_bytes(b'sample')
            record = root / 'record'
            digest = hashlib.sha256(elf.read_bytes()).hexdigest() + '  query\n'
            (root / 'SHA256SUMS').write_text(digest)
            record.write_text(digest)
            check_elf(root, record)
            record.write_text('bad  query')
            with self.assertRaises(ValueError):
                check_elf(root, record)
            record.write_text(digest)
            elf.write_bytes(b'changed')
            with self.assertRaises(ValueError):
                check_elf(root, record)


if __name__ == '__main__':
    unittest.main()
