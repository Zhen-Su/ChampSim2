import tempfile
from pathlib import Path
import unittest

from cache_topology import overlay


class TopologyTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)

    def cache(self, n, level, kind, size, sets, ways, line=64):
        path = self.root / f"cpu3/cache/index{n}"
        path.mkdir(parents=True)
        for key, value in {"level": level, "type": kind, "size": size, "number_of_sets": sets,
                           "ways_of_associativity": ways, "coherency_line_size": line, "shared_cpu_list": "0-3"}.items():
            (path / key).write_text(f"{value}\n")

    def test_single_core_mapping(self):
        self.cache(0, 1, "Data", "64K", 256, 4)
        self.cache(1, 1, "Instruction", "32K", 64, 8)
        self.cache(2, 2, "Unified", "1M", 2048, 8)
        self.cache(3, 3, "Unified", "32M", 32768, 16)
        result, warnings = overlay(self.root, 3)
        self.assertFalse(warnings)
        for name in ("cpu0_l1d", "cpu0_l1i", "cpu0_l2c", "llc"):
            self.assertIn(f"[cache.{name}]", result)
        self.assertIn("shared_cpu_list=0-3", result)
        self.assertIn("sets = 32768\nways = 16", result)

    def test_unrepresentable_fields_are_skipped(self):
        self.cache(0, 1, "Instruction", "64K", 64, 8, line=128)
        self.cache(1, 1, "Data", "32K", 64, 8)
        self.cache(2, 2, "Unified", "1M", 2048, 16)
        self.cache(3, 3, "Unified", "24M", 24576, 16)
        self.cache(4, 4, "Unified", "1G", 2**30, 8)
        result, warnings = overlay(self.root, 3)
        self.assertEqual(len(warnings), 4)
        self.assertIn("sets=24576 is not a positive power of two", result)
        self.assertEqual(result.count("[cache."), 1)
        self.assertIn("[cache.cpu0_l1d]", result)

    def test_no_usable_geometry_fails(self):
        with self.assertRaisesRegex(ValueError, "no cache indices"):
            overlay(self.root, 4)
        self.cache(0, 2, "Unified", "1G", 2**30, 8)
        with self.assertRaisesRegex(ValueError, "line count range"):
            overlay(self.root, 3)
        self.cache(1, 1, "Data", "32K", 64, 8)
        self.cache(2, 1, "Data", "32K", 64, 8)
        with self.assertRaisesRegex(ValueError, "multiple sysfs entries"):
            overlay(self.root, 3)
