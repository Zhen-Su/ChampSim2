"""Small unprivileged workload checks. These do not measure PMU accuracy."""
import csv
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile
import unittest

SOURCE = Path(__file__).with_name('parallel.c')
MASK = (1 << 64) - 1


def reference(work, worker, kib, steps):
    """Independent expected outputs of the deterministic ROI."""
    value = worker + 1
    if work == 'chase':
        # Use record numbers instead of the workload's word offsets.
        indices = list(range(kib * 8))
        state = 0x3e9761c9
        for i in range(len(indices) - 1, 0, -1):
            state ^= (state << 13) & 0xffffffff
            state ^= state >> 17
            state ^= (state << 5) & 0xffffffff
            j = state % i
            indices[i], indices[j] = indices[j], indices[i]
        index = worker * len(indices) // 2
        for _ in range(steps):
            index = indices[index]
            value += index * 16
        return value ^ (index * 16)
    if work == 'mix':
        for _ in range(steps):
            value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9 & MASK
            value = (value ^ (value >> 27)) * 0x94d049bb133111eb & MASK
            value ^= value >> 31
        return value
    if work == 'lookup':
        # Reconstruct only the addressed products, without allocating the table.
        order = 0x6845bc31 ^ (worker * 0x9e3779b9)
        totals = [0] * 8
        for _ in range(steps):
            order = (1664525 * order + 1013904223) % 2**32
            index = (order * kib * 128) // 2**32
            tag = (index * 0x9e3779b9) % 2**32
            fields, cents = divmod(tag ^ (tag >> 16), 65536)
            region, discount = divmod(fields, 32)
            price = cents + 100
            if 1000 <= price < 50000 and discount < 20:
                totals[region % 8] += price * (1 + order % 8) * (100 - discount)
        for total in totals:
            value = ((value ^ total) * 1099511628211) & MASK
        return value
    return value * steps


@unittest.skipUnless(sys.platform.startswith('linux') and shutil.which('cc'), 'Linux C compiler required')
class ParallelTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.cpus = sorted(cpu for cpu in os.sched_getaffinity(0) if cpu < 1024)
        if not cls.cpus:
            raise unittest.SkipTest('no online CPU within cpu_set_t')
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.binary = Path(tmp.name) / 'probe'
        cc = ['cc', '-O3', '-std=c11', '-Werror', '-Wall', '-Wextra', '-pthread']
        if platform.machine().lower() not in ('aarch64', 'arm64'):
            # Only the two guest markers are ISA specific. Compile barriers in
            # their place for the native host's checksum and pinning tests.
            cc += ['-DCHAMPSIM_ROI_H', '-DCHAMPSIM_ROI_BEGIN()=__asm__ volatile("" ::: "memory")',
                   '-DCHAMPSIM_ROI_END()=__asm__ volatile("" ::: "memory")']
        subprocess.run([*cc, SOURCE, '-o', cls.binary], check=True, timeout=30)
        cls.cc = cc

    def run_probe(self, work, cpus, samples=1, kib=12, steps=271, expected_error=None):
        cmd = [self.binary, 'guest', work, ','.join(map(str, cpus)),
               str(cpus[0]), str(kib), str(steps), str(samples)]
        result = subprocess.run(cmd, capture_output=True, text=True, timeout=10)
        if expected_error:
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(expected_error, result.stderr)
            self.assertNotIn('guest checksum=', result.stdout)
            return
        self.assertEqual(result.returncode, 0, result.stderr)
        lines = result.stdout.splitlines()
        rows = list(csv.DictReader(lines[:-1]))
        self.assertEqual(len(rows), len(cpus))
        combined = 0
        for i, (row, cpu) in enumerate(zip(rows, cpus)):
            self.assertIsNone(row.get(None))
            self.assertEqual(row['workload'], work)
            for field, value in dict(sample=0, worker=i, cpu=cpu, memory_cpu=cpus[0], kib=kib, steps=steps).items():
                self.assertEqual(int(row[field]), value)
            for field in ('cycles', 'instructions', 'branch_misses', 'l1d_read_misses'):
                self.assertEqual(row[field], '')
            self.assertLess(int(row['start_ns']), int(row['end_ns']))
            checksum = reference(work, i, kib, steps)
            self.assertEqual(int(row['checksum']), checksum)
            combined = (combined * 1000003 + checksum) & MASK
        self.assertEqual(lines[-1], f'guest checksum={combined}')

    def test_single_worker(self):
        for work in ('chase', 'mix', 'packed', 'split', 'lookup'):
            with self.subTest(work=work):
                self.run_probe(work, self.cpus[:1])

    def test_two_workers(self):
        if len(self.cpus) < 2:
            self.skipTest('requires two logical CPUs')
        for work in ('chase', 'mix', 'packed', 'split', 'lookup'):
            with self.subTest(work=work):
                self.run_probe(work, self.cpus[:2])

    def test_lookup_large_table(self):
        for worker, expected in enumerate((4726529925287473514, 888861534806452397)):
            self.assertEqual(reference('lookup', worker, 65536, 32768), expected)
        self.run_probe('lookup', self.cpus[:2], kib=65536, steps=32768)

    def test_bad_arguments_fail_before_capture(self):
        self.run_probe('mix', self.cpus[:1] * 2, expected_error='distinct CPUs')
        self.run_probe('mix', self.cpus[:1], samples=2, expected_error='exactly one')
        self.run_probe('mix', self.cpus[:1], steps=0, expected_error='out of range')
        self.run_probe('chase', self.cpus[:1], kib=131073, expected_error='out of range')
        self.run_probe('other', self.cpus[:1], expected_error='invalid workload')

    def test_ll_calibration_counters(self):
        # Exercise counters() and report() without requiring PMU permissions
        # or host support for either cache event.
        harness = r'''
#define main workload_main
#define syscall fake_syscall
#include "parallel.c"
#undef main
#undef syscall
#include <stdarg.h>

static int opened, missing;
long fake_syscall(long nr, ...)
{
  const uint64_t configs[] = {PERF_COUNT_HW_CPU_CYCLES, PERF_COUNT_HW_INSTRUCTIONS,
                              PERF_COUNT_HW_CACHE_MISSES, PERF_COUNT_HW_CACHE_LL |
                              (PERF_COUNT_HW_CACHE_OP_READ << 8) | (PERF_COUNT_HW_CACHE_RESULT_MISS << 16)};
  va_list ap;
  va_start(ap, nr);
  const struct perf_event_attr *attr = va_arg(ap, struct perf_event_attr *);
  int pid = va_arg(ap, int), cpu = va_arg(ap, int), group = va_arg(ap, int);
  va_end(ap);
  int i = opened++;
  if (nr != SYS_perf_event_open || pid != 0 || cpu != -1 || group != (i ? 10 : -1) || i >= 4 ||
      attr->type != (i == 3 ? PERF_TYPE_HW_CACHE : PERF_TYPE_HARDWARE) || attr->config != configs[i])
    fail("unexpected PMU event");
  if (i == missing) {
    errno = ENOENT;
    return -1;
  }
  return 10 + i;
}

int main(int argc, char **argv)
{
  missing = argc > 1 ? atoi(argv[1]) : -1;
  workers = samples = 1;
  counters(&team[0]);
  if (opened != 4)
    fail("missing PMU event");
  team[0].runs[0].events[5] = 13;
  team[0].runs[0].events[6] = 0;
  report();
  return 0;
}
'''
        probe = self.binary.with_name('probe-ll')
        subprocess.run([*self.cc, '-DCHAMPSIM_PMU_LL', '-I', SOURCE.parent, '-x', 'c', '-', '-o', probe],
                       input=harness, text=True, check=True, timeout=30)
        result = subprocess.run([probe], capture_output=True, text=True, check=True, timeout=10)
        row, = csv.DictReader(result.stdout.splitlines())
        self.assertEqual(list(row)[12:14], ['cache_misses', 'll_read_misses'])
        self.assertEqual((row['cache_misses'], row['ll_read_misses']), ('13', '0'))
        for i, column in [(2, 'cache_misses'), (3, 'll_read_misses')]:
            with self.subTest(missing=column):
                result = subprocess.run([probe, str(i)], capture_output=True, text=True, timeout=10)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(column, result.stderr)
                self.assertEqual(result.stdout, '')


if __name__ == '__main__':
    unittest.main()
