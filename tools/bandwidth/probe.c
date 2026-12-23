/* One explicit CPU placement and concurrency level, driven by measure.py. */
#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <linux/mempolicy.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

enum { MAX_PAIRS = 8, PAYLOAD = 16384, CONTROL = 128 };
static pthread_barrier_t gate;
static uint64_t *data;
static int samples, rounds;

struct worker {
  int cpu, node, side;
  size_t offset, words;
  uint64_t begin, end, sum;
};

static void fail(const char *message)
{
  fprintf(stderr, "%s\n", message);
  exit(EXIT_FAILURE);
}

static int number(const char *s, int min, int max)
{
  char *end;
  long value = strtol(s, &end, 10);
  if (end == s || *end || value < min || value > max)
    fail("argument out of range");
  return (int)value;
}

static void verify_cpu(int cpu, int node)
{
  unsigned actual, source;
  if (syscall(SYS_getcpu, &actual, &source, NULL) != 0 || actual != (unsigned)cpu || source != (unsigned)node)
    fail("cannot verify CPU and node binding");
}

static void pin(int cpu, int node)
{
  size_t bytes = CPU_ALLOC_SIZE(cpu + 1);
  cpu_set_t *set = CPU_ALLOC(cpu + 1);
  if (!set)
    fail("CPU_ALLOC failed");
  CPU_ZERO_S(bytes, set);
  CPU_SET_S(cpu, bytes, set);
  if (sched_setaffinity(0, bytes, set) != 0)
    fail("sched_setaffinity failed");
  CPU_FREE(set);
  verify_cpu(cpu, node);
}

/* Isolate this mapping between guards so numa_maps must describe it exactly. */
static const char *allocate(size_t bytes, size_t page, int node, int touch)
{
  pin(touch, node);
  char *map = mmap(NULL, bytes + 2 * page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (map == MAP_FAILED || mprotect(map + page, bytes, PROT_READ | PROT_WRITE))
    fail("cannot allocate memory");
  data = (uint64_t *)(map + page);
  if (madvise(data, bytes, MADV_NOHUGEPAGE) && errno != EINVAL)
    fail("cannot disable huge pages for this mapping");

  const unsigned bits = sizeof(unsigned long) * 8;
  unsigned long mask[4096 / (sizeof(unsigned long) * 8)] = {0};
  mask[node / bits] = 1UL << (node % bits);
  const char *method = "mbind";
  if (syscall(SYS_mbind, data, bytes, MPOL_BIND | MPOL_F_STATIC_NODES, mask, 4097UL, 0)) {
    if (errno != EACCES && errno != EPERM && errno != ENOSYS)
      fail("mbind failed");
    method = "first_touch";
  }
  if (rounds)
    memset(data, 0, bytes);
  else
    for (size_t i = 0; i < bytes / sizeof(*data); ++i)
      data[i] = i + 1;
  return method;
}

static size_t resident_pages(int node)
{
  FILE *file = fopen("/proc/self/numa_maps", "r");
  if (!file)
    fail("cannot read numa_maps");
  char *line = NULL;
  size_t cap = 0, pages = 0;
  while (getline(&line, &cap, file) > 0) {
    if (strtoull(line, NULL, 16) != (uintptr_t)data)
      continue;
    for (char *token = strtok(line, " "); token; token = strtok(NULL, " ")) {
      int where;
      size_t count;
      if (sscanf(token, "N%d=%zu", &where, &count) == 2) {
        if (where != node && count)
          fail("pages outside requested node");
        pages += count;
      }
    }
    break;
  }
  free(line);
  fclose(file);
  return pages;
}

static void verify_pages(size_t count, int node)
{
  if (resident_pages(node) != count) {
    usleep(20000);
    if (resident_pages(node) != count)
      fail("cannot verify every page on the target node");
  }
}

static uint64_t ns(void)
{
  struct timespec t;
  if (clock_gettime(CLOCK_MONOTONIC_RAW, &t))
    fail("clock_gettime failed");
  return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static void barrier(void)
{
  int rc = pthread_barrier_wait(&gate);
  if (rc && rc != PTHREAD_BARRIER_SERIAL_THREAD)
    fail("barrier failed");
}

static void *run(void *arg)
{
  struct worker *w = arg;
  pin(w->cpu, w->node);
  uint64_t *p = data + w->offset;
  for (int sample = 0; sample <= samples; ++sample) {
    verify_cpu(w->cpu, w->node);
    barrier();
    uint64_t sum = 0, begin = ns();
    if (!rounds) {
      for (size_t k = 0; k < w->words; ++k)
        sum += p[k];
    } else {
      /* A pair alternates ownership of a private batch. The flag has its
       * own 128 bytes and never counts toward the useful payload. */
      atomic_int *turn = (atomic_int *)(p + w->words);
      for (int r = 0; r < rounds; ++r) {
        while (atomic_load_explicit(turn, memory_order_acquire) != w->side)
          ;
        for (size_t k = 0; k < w->words; ++k)
          ++p[k];
        atomic_store_explicit(turn, 1 - w->side, memory_order_release);
      }
    }
    w->end = ns();
    w->begin = begin;
    w->sum = sum;
    verify_cpu(w->cpu, w->node);
    barrier();
  }
  return NULL;
}

int main(int argc, char **argv)
{
  if (argc < 9)
    fail("usage: probe SOURCE TARGET TOUCH MIB SAMPLES ROUNDS N CPUS... [PEERS...]");
  int source = number(argv[1], 0, 4095), target = number(argv[2], 0, 4095);
  int touch = number(argv[3], 0, 1048575), mib = number(argv[4], 8, 512);
  samples = number(argv[5], 1, 9);
  rounds = number(argv[6], 0, 8192); /* 0 = sequential read */
  int n = number(argv[7], 1, rounds ? MAX_PAIRS : 2 * MAX_PAIRS), active = rounds ? 2 * n : n;
  if (argc != 8 + active)
    fail("unexpected CPU list");
  alarm(20);

  long page = sysconf(_SC_PAGESIZE);
  if (page <= 0 || page % CONTROL)
    fail("unsupported page size");
  int home = rounds ? source : target;
  size_t payload = rounds ? (size_t)n * (PAYLOAD + CONTROL) : (size_t)mib << 20;
  size_t pages = (payload + page - 1) / page, bytes = pages * page;
  const char *method = allocate(bytes, page, home, touch);
  const uint64_t transferred = rounds ? (uint64_t)n * PAYLOAD * 2 * rounds : bytes;
  struct worker w[MAX_PAIRS * 2] = {0};
  pthread_t threads[MAX_PAIRS * 2];
  if (pthread_barrier_init(&gate, NULL, active + 1))
    fail("cannot initialize barrier");
  for (int i = 0; i < active; ++i) {
    w[i].cpu = number(argv[8 + i], 0, 1048575);
    w[i].side = i / n;
    w[i].node = w[i].side ? target : source;
    if (rounds) {
      w[i].offset = (i % n) * (PAYLOAD + CONTROL) / sizeof(*data);
      w[i].words = PAYLOAD / sizeof(*data);
      if (i < n) {
        atomic_int *turn = (atomic_int *)(data + w[i].offset + w[i].words);
        if (!atomic_is_lock_free(turn))
          fail("lock-free atomic integer required");
        atomic_init(turn, 0);
      }
    } else {
      w[i].offset = (pages * i / n) * page / sizeof(*data);
      w[i].words = ((pages * (i + 1) / n) - (pages * i / n)) * page / sizeof(*data);
    }
    if (pthread_create(&threads[i], NULL, run, &w[i]))
      fail("cannot create thread");
  }

  verify_pages(pages, home);
  for (int sample = 0; sample <= samples; ++sample) {
    barrier();
    barrier();
    uint64_t first = UINT64_MAX, last = 0, sum = 0, latest_start = 0, earliest_end = UINT64_MAX;
    for (int i = 0; i < active; ++i) {
      if (w[i].end <= w[i].begin)
        fail("invalid measurement time");
      if (w[i].begin < first)
        first = w[i].begin;
      if (w[i].begin > latest_start)
        latest_start = w[i].begin;
      if (w[i].end > last)
        last = w[i].end;
      if (w[i].end < earliest_end)
        earliest_end = w[i].end;
      sum += w[i].sum;
    }
    verify_pages(pages, home);
    if (rounds) {
      for (int i = 0; i < n; ++i)
        for (size_t k = 0; k < w[i].words; ++k) {
          uint64_t value = data[w[i].offset + k];
          if (value != (uint64_t)2 * (sample + 1) * rounds)
            fail("handoff checksum mismatch");
          sum += value;
        }
    } else {
      uint64_t words = bytes / sizeof(*data);
      if (sum != words * (words + 1) / 2)
        fail("read checksum mismatch");
    }
    if (sample)
      printf("%s,%zu,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 "\n", method, pages, transferred,
             last - first, earliest_end > latest_start ? earliest_end - latest_start : 0, sum);
  }
  for (int i = 0; i < active; ++i)
    if (pthread_join(threads[i], NULL))
      fail("cannot join thread");
  return 0;
}
