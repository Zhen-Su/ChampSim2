/* One bounded, single-threaded CPU/memory pair. Invoked by measure.py. */
#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <linux/mempolicy.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static void fail(const char *message)
{
  fprintf(stderr, "%s\n", message);
  exit(EXIT_FAILURE);
}

static void check(int ok, const char *call)
{
  if (!ok) {
    perror(call);
    exit(EXIT_FAILURE);
  }
}

static int number(const char *s, int minimum, int maximum)
{
  char *end;
  long x = strtol(s, &end, 10);
  if (end == s || *end || x < minimum || x > maximum)
    fail("argument out of range");
  return (int)x;
}

static void pin(int cpu)
{
  size_t size = CPU_ALLOC_SIZE(cpu + 1);
  cpu_set_t *mask = CPU_ALLOC(cpu + 1);
  check(mask != NULL, "CPU_ALLOC");
  CPU_ZERO_S(size, mask);
  CPU_SET_S(cpu, size, mask);
  check(sched_setaffinity(0, size, mask) == 0, "sched_setaffinity");
  CPU_FREE(mask);
}

static const char *place(void *start, size_t bytes, int node, int touch_cpu)
{
  const unsigned bits = sizeof(unsigned long) * 8;
  unsigned long mask[4096 / (sizeof(unsigned long) * 8)] = {0};
  mask[node / bits] |= 1UL << (node % bits);
  if (syscall(SYS_mbind, start, bytes, MPOL_BIND | MPOL_F_STATIC_NODES, mask, 4097UL, 0) == 0)
    return "mbind";
  if (touch_cpu < 0 || (errno != EPERM && errno != ENOSYS && errno != EACCES))
    check(0, "mbind");
  /* Containers can deny mbind. First touch on an allowed CPU at the memory
   * node is usable only if the same full placement check below passes. */
  pin(touch_cpu);
  return "first_touch";
}

static size_t resident_pages(void *start, int target)
{
  FILE *maps = fopen("/proc/self/numa_maps", "r");
  check(maps != NULL, "numa_maps");
  char *line = NULL;
  size_t capacity = 0, found = 0;
  while (getline(&line, &capacity, maps) > 0) {
    if (strtoull(line, NULL, 16) != (uintptr_t)start)
      continue;
    for (char *p = strtok(line, " "); p; p = strtok(NULL, " ")) {
      int node;
      size_t count;
      if (sscanf(p, "N%d=%zu", &node, &count) == 2) {
        if (node != target && count) {
          fprintf(stderr, "expected node %d, found %zu pages on node %d\n", target, count, node);
          exit(EXIT_FAILURE);
        }
        found += count;
      }
    }
    break;
  }
  check(!ferror(maps), "reading numa_maps");
  free(line);
  fclose(maps);
  return found;
}

static void verify(void *start, size_t pages, int cpu, int source, int target)
{
  unsigned actual_cpu, actual_node;
  check(syscall(SYS_getcpu, &actual_cpu, &actual_node, NULL) == 0, "getcpu");
  if (actual_cpu != (unsigned)cpu || actual_node != (unsigned)source)
    fail("CPU or CPU node changed");
  size_t found = resident_pages(start, target);
  if (found != pages) {
    /* A first snapshot can be incomplete during page-table updates.
     * Recheck once outside the timed region. Never accept partial coverage. */
    usleep(20000);
    size_t retried = resident_pages(start, target);
    if (retried != pages) {
      fprintf(stderr, "numa_maps node %d: expected %zu pages, found %zu then %zu\n", target, pages, found, retried);
      exit(EXIT_FAILURE);
    }
    fprintf(stderr, "numa_maps node %d: found %zu/%zu pages, verified all on retry\n", target, found, pages);
  }
}

static uint64_t now_ns(void)
{
  struct timespec ts;
  check(clock_gettime(CLOCK_MONOTONIC_RAW, &ts) == 0, "clock_gettime");
  return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

enum { STRIDE = 128 / sizeof(uint64_t) };

/* Sattolo shuffle of indices creates one cycle, no second allocation. */
static void initialize(uint64_t *a, size_t n)
{
  for (size_t i = 0; i < n; ++i)
    a[i * STRIDE] = i * STRIDE;
  uint32_t x = 0x3e9761c9;
  for (size_t i = n - 1; i > 0; --i) {
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    size_t j = x % i;
    uint64_t t = a[i * STRIDE];
    a[i * STRIDE] = a[j * STRIDE];
    a[j * STRIDE] = t;
  }
}

int main(int argc, char **argv)
{
  if (argc != 7)
    fail("usage: probe CPU CPU_NODE MEMORY_NODE TOUCH_CPU MIB SAMPLES");
  int cpu = number(argv[1], 0, 1048575), source = number(argv[2], 0, 4095);
  int target = number(argv[3], 0, 4095), touch = number(argv[4], -1, 1048575);
  size_t bytes = (size_t)number(argv[5], 8, 512) << 20;
  int samples = number(argv[6], 1, 9);
  long page_size = sysconf(_SC_PAGESIZE);
  if (page_size <= 0 || bytes % page_size)
    fail("unsupported base page size");
  size_t pages = bytes / page_size, n = bytes / 128;

  pin(cpu);
  /* Guard pages isolate the mapping so numa_maps covers only this buffer. */
  char *map = mmap(NULL, bytes + 2 * page_size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  check(map != MAP_FAILED, "mmap");
  uint64_t *a = (uint64_t *)(map + page_size);
  check(mprotect(a, bytes, PROT_READ | PROT_WRITE) == 0, "mprotect");
  if (madvise(a, bytes, MADV_NOHUGEPAGE) != 0 && errno != EINVAL)
    check(0, "madvise");
  const char *method = place(a, bytes, target, touch);
  initialize(a, n);
  pin(cpu);
  verify(a, pages, cpu, source, target);

  /* First round warms the exact same access patterns, without reporting it. */
  for (int i = 0; i <= samples; ++i) {
    uint64_t p = 0, sum = 0;
    uint64_t begin = now_ns();
    for (size_t k = 0; k < n; ++k)
      p = a[p];
    uint64_t middle = now_ns();
    for (size_t k = 0; k < bytes / sizeof(*a); ++k)
      sum += a[k];
    uint64_t end = now_ns();
    if (p != 0 || sum != (uint64_t)n * (n - 1) / 2 * STRIDE || begin >= middle || middle >= end)
      fail("unexpected read checksum or timing");
    verify(a, pages, cpu, source, target);
    if (i)
      printf("%s,%zu,%zu,%" PRIu64 ",%zu,%" PRIu64 ",%" PRIu64 "\n", method, pages, n,
             middle - begin, bytes, end - middle, sum);
  }
  return 0;
}
