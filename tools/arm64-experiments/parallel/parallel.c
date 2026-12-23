/* One static AArch64 ELF for a QEMU initramfs and unprivileged Linux PMU runs.
 * Worker IDs select the data, CPU IDs only affect placement. */
#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <linux/perf_event.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "../../../tracer/qemu/scripts/capture-kit/champsim_roi.h"

enum { MAX_SAMPLES = 15, STRIDE = 128 / sizeof(uint64_t) };
enum kind { CHASE, PACKED, SPLIT, MIX, LOOKUP };
static const char *const names[] = {"chase", "packed", "split", "mix", "lookup"};
static enum kind workload;
static unsigned guest, workers, kib, steps, samples, memory_cpu, memory_node;
static uint64_t *buffer;
static size_t bytes, pages;
static atomic_uint arrived;
static pthread_barrier_t barrier;

struct sample {
  uint64_t checksum, start, end;
  uint64_t events[7]; /* count, time enabled, time running, cycles, retired, optional events */
};

struct worker {
  _Alignas(128) unsigned id, cpu, node;
  int pmu, instructions, misses, read_misses;
  struct sample runs[MAX_SAMPLES];
};

static struct worker team[2];

static void fail(const char *msg)
{
  fprintf(stderr, "%s\n", msg);
  exit(1);
}

static void check(int ok, const char *call)
{
  if (!ok) {
    perror(call);
    exit(1);
  }
}

static unsigned number(const char *s, unsigned lo, unsigned hi)
{
  char *end;
  unsigned long x = strtoul(s, &end, 10);
  if (end == s || *end || *s == '-' || x < lo || x > hi)
    fail("argument out of range");
  return (unsigned)x;
}

static unsigned location(unsigned cpu)
{
  unsigned actual, node;
  check(syscall(SYS_getcpu, &actual, &node, NULL) == 0, "getcpu");
  if (actual != cpu)
    fail("CPU binding changed");
  return node;
}

static unsigned pin(unsigned cpu)
{
  cpu_set_t mask;
  CPU_ZERO(&mask);
  CPU_SET(cpu, &mask);
  check(sched_setaffinity(0, sizeof(mask), &mask) == 0, "sched_setaffinity");
  return location(cpu);
}

static void verify_cores(void)
{
  cpu_set_t allowed;
  check(sched_getaffinity(0, sizeof(allowed), &allowed) == 0, "sched_getaffinity");
  if (!CPU_ISSET(memory_cpu, &allowed))
    fail("memory CPU outside allowed set");
  for (unsigned i = 0; i < workers; ++i)
    if (!CPU_ISSET(team[i].cpu, &allowed))
      fail("worker CPU outside allowed set");

  if (!guest && workers == 2) {
    char path[128], list[8192];
    snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%u/topology/thread_siblings_list", team[0].cpu);
    FILE *f = fopen(path, "r");
    check(f != NULL, path);
    if (!fgets(list, sizeof(list), f) || !strchr(list, '\n'))
      fail("cannot read thread siblings");
    fclose(f);
    for (char *p = strtok(list, ",\n"); p; p = strtok(NULL, ",\n")) {
      unsigned first, last;
      int n = sscanf(p, "%u-%u", &first, &last);
      if (n < 1)
        fail("invalid thread siblings");
      if (n == 1)
        last = first;
      if (team[1].cpu >= first && team[1].cpu <= last)
        fail("workers must be on distinct physical cores");
    }
  }
}

static size_t resident(void)
{
  FILE *maps = fopen("/proc/self/numa_maps", "r");
  check(maps != NULL, "numa_maps");
  char *line = NULL;
  size_t capacity = 0, count = 0;
  while (getline(&line, &capacity, maps) > 0) {
    if (strtoull(line, NULL, 16) != (uintptr_t)buffer)
      continue;
    for (char *p = strtok(line, " "); p; p = strtok(NULL, " ")) {
      unsigned node;
      size_t n;
      if (sscanf(p, "N%u=%zu", &node, &n) == 2) {
        if (node != memory_node && n)
          fail("data placed outside requested memory node");
        count += n;
      }
    }
    break;
  }
  check(!ferror(maps), "reading numa_maps");
  free(line);
  fclose(maps);
  return count;
}

static void verify_memory(void)
{
  if (!guest && resident() != pages) {
    usleep(20000);
    if (resident() != pages)
      fail("could not verify all pages on the target node");
  }
}

static void prepare(void)
{
  memory_node = pin(memory_cpu);
  long page = sysconf(_SC_PAGESIZE);
  if (page <= 0)
    fail("invalid page size");
  bytes = (size_t)kib * 1024;
  pages = (bytes + page - 1) / page;
  size_t len = pages * page;
  /* Guard pages isolate this allocation in /proc/self/numa_maps. */
  char *map = mmap(NULL, len + 2 * page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  check(map != MAP_FAILED, "mmap");
  buffer = (uint64_t *)(map + page);
  check(mprotect(buffer, len, PROT_READ | PROT_WRITE) == 0, "mprotect");
  if (!guest && madvise(buffer, len, MADV_NOHUGEPAGE) != 0 && errno != EINVAL)
    check(0, "madvise");
  memset(buffer, 0, len);
  if (workload == CHASE) {
    /* Sattolo shuffle. All 128-byte records belong to one permutation cycle. */
    size_t count = bytes / 128;
    for (size_t i = 0; i < count; ++i)
      buffer[i * STRIDE] = i * STRIDE;
    uint32_t state = 0x3e9761c9;
    for (size_t i = count - 1; i; --i) {
      state ^= state << 13;
      state ^= state >> 17;
      state ^= state << 5;
      size_t j = state % i;
      uint64_t t = buffer[i * STRIDE];
      buffer[i * STRIDE] = buffer[j * STRIDE];
      buffer[j * STRIDE] = t;
    }
  } else if (workload == LOOKUP) {
    /* One packed catalog row per product. Both readers use this same
     * read-only table, independently of the chosen CPU and page placement. */
    for (size_t i = 0; i < bytes / sizeof(*buffer); ++i) {
      uint32_t tag = (uint32_t)i * UINT32_C(0x9e3779b9);
      buffer[i] = tag ^ (tag >> 16);
    }
  }
  verify_memory();
}

static int counter(unsigned type, uint64_t config, int group)
{
  struct perf_event_attr attr = {.size = sizeof(attr), .type = type, .config = config,
                                 .disabled = 1, .exclude_kernel = 1, .exclude_hv = 1,
                                 .read_format = PERF_FORMAT_GROUP | PERF_FORMAT_TOTAL_TIME_ENABLED |
                                                PERF_FORMAT_TOTAL_TIME_RUNNING};
  return (int)syscall(SYS_perf_event_open, &attr, 0, -1, group, 0);
}

static void counters(struct worker *w)
{
  w->pmu = counter(PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES, -1);
  check(w->pmu >= 0, "per-thread PMU cycles");
  w->instructions = counter(PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS, w->pmu);
  check(w->instructions >= 0, "per-thread PMU instructions");
#ifdef CHAMPSIM_PMU_LL
  /* This calibration build needs both counters. A missing event must not
   * be mistaken for a valid measurement of zero misses. */
  w->misses = counter(PERF_TYPE_HARDWARE, PERF_COUNT_HW_CACHE_MISSES, w->pmu);
  check(w->misses >= 0, "per-thread PMU cache_misses");
  w->read_misses = counter(PERF_TYPE_HW_CACHE, PERF_COUNT_HW_CACHE_LL | (PERF_COUNT_HW_CACHE_OP_READ << 8) |
                                                   (PERF_COUNT_HW_CACHE_RESULT_MISS << 16), w->pmu);
  check(w->read_misses >= 0, "per-thread PMU ll_read_misses");
#else
  w->misses = counter(PERF_TYPE_HARDWARE, PERF_COUNT_HW_BRANCH_MISSES, w->pmu);
  w->read_misses = counter(PERF_TYPE_HW_CACHE, PERF_COUNT_HW_CACHE_L1D | (PERF_COUNT_HW_CACHE_OP_READ << 8) |
                                                   (PERF_COUNT_HW_CACHE_RESULT_MISS << 16), w->pmu);
#endif
}

static uint64_t now_ns(void)
{
  struct timespec t;
  check(clock_gettime(CLOCK_MONOTONIC_RAW, &t) == 0, "clock_gettime");
  return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

__attribute__((noinline)) static uint64_t run(unsigned id)
{
  uint64_t sum = id + 1;
  if (workload == CHASE) {
    uint64_t next = id * (bytes / 256) * STRIDE;
    for (unsigned i = 0; i < steps; ++i) {
      next = buffer[next];
      sum += next;
    }
    return sum ^ next;
  }
  if (workload == MIX) {
    for (unsigned i = 0; i < steps; ++i) {
      sum ^= sum >> 30;
      sum *= UINT64_C(0xbf58476d1ce4e5b9);
      sum ^= sum >> 27;
      sum *= UINT64_C(0x94d049bb133111eb);
      sum ^= sum >> 31;
    }
    return sum;
  }
  if (workload == LOOKUP) {
    uint64_t revenue[8] = {0};
    const uint64_t count = bytes / sizeof(*buffer);
    uint32_t order = UINT32_C(0x6845bc31) ^ (id * UINT32_C(0x9e3779b9));
    for (unsigned i = 0; i < steps; ++i) {
      order = order * UINT32_C(1664525) + UINT32_C(1013904223);
      const uint64_t product = buffer[(order * count) >> 32];
      const unsigned price = (product & 65535u) + 100u, discount = (product >> 16) & 31u;
      const unsigned region = (product >> 21) & 7u, quantity = (order & 7u) + 1u;
      /* Same work for qualifying and rejected orders. Accumulate in
       * hundredths of one cent to avoid floating point rounding. */
      const unsigned eligible = (price - 1000u < 49000u) & (discount < 20u);
      revenue[region] += price * quantity * (100u - discount) * eligible;
    }
    for (unsigned i = 0; i < 8; ++i)
      sum = (sum ^ revenue[i]) * UINT64_C(1099511628211);
    return sum;
  }
  /* Different words even when sharing a line. Each iteration has exactly
   * one observable load and one store, independent of interleaving. */
  volatile uint64_t *cell = buffer + (workload == PACKED ? id : id * STRIDE);
  for (unsigned i = 0; i < steps; ++i)
    *cell = *cell + sum;
  return *cell;
}

static void synchronize(void)
{
  int rc = pthread_barrier_wait(&barrier);
  if (rc && rc != PTHREAD_BARRIER_SERIAL_THREAD)
    fail("pthread_barrier_wait failed");
}

static void *worker_main(void *arg)
{
  struct worker *w = arg;
  w->node = pin(w->cpu);
  if (!guest)
    counters(w);
  for (unsigned i = 0; i < samples; ++i) {
    struct sample *s = &w->runs[i];
    if (workload == SPLIT || workload == PACKED)
      buffer[workload == PACKED ? w->id : w->id * STRIDE] = 0;
    if (!guest)
      check(ioctl(w->pmu, PERF_EVENT_IOC_RESET, PERF_IOC_FLAG_GROUP) == 0, "PMU reset");
    synchronize();
    if (!guest) {
      /* Narrow the wake-up skew. Keep all spin instructions out of the PMU
       * and the trace. Bound a delayed partner by the process alarm. */
      atomic_fetch_add_explicit(&arrived, 1, memory_order_acq_rel);
      while (atomic_load_explicit(&arrived, memory_order_acquire) < (i + 1) * workers)
        ;
    }
    s->start = now_ns();
    if (!guest)
      check(ioctl(w->pmu, PERF_EVENT_IOC_ENABLE, PERF_IOC_FLAG_GROUP) == 0, "PMU enable");
    CHAMPSIM_ROI_BEGIN();
    uint64_t value = run(w->id);
    CHAMPSIM_ROI_END();
    if (!guest)
      check(ioctl(w->pmu, PERF_EVENT_IOC_DISABLE, PERF_IOC_FLAG_GROUP) == 0, "PMU disable");
    s->end = now_ns();
    s->checksum = value;
    if (!guest) {
      uint64_t *v = s->events;
      size_t count = 2 + (w->misses >= 0) + (w->read_misses >= 0);
      size_t size = (count + 3) * sizeof(*v);
      if (read(w->pmu, v, size) != (ssize_t)size || v[0] != count || !v[1] || v[1] != v[2] || !v[3] || !v[4])
        fail("incomplete or multiplexed per-thread PMU counters");
    }
    if (location(w->cpu) != w->node || s->start >= s->end)
      fail("invalid CPU or timestamps");
    if (s->checksum != w->runs[0].checksum)
      fail("checksum varied across repetitions");
    if ((workload == PACKED || workload == SPLIT) && value != (uint64_t)(w->id + 1) * steps)
      fail("write checksum mismatch");
    synchronize();
    if (!w->id)
      verify_memory();
    synchronize();
  }
  return NULL;
}

static void report(void)
{
  puts("sample,workload,worker,cpu,cpu_node,memory_cpu,memory_node,kib,steps,checksum,cycles,instructions,"
#ifdef CHAMPSIM_PMU_LL
       "cache_misses,ll_read_misses,"
#else
       "branch_misses,l1d_read_misses,"
#endif
       "start_ns,end_ns");
  uint64_t combined = 0;
  for (unsigned i = 0; i < samples; ++i) {
    for (unsigned k = 0; k < workers; ++k) {
      struct worker *w = &team[k];
      struct sample *s = &w->runs[i];
      combined = combined * UINT64_C(1000003) + s->checksum;
      printf("%u,%s,%u,%u,%u,%u,%u,%u,%u,%" PRIu64 ",", i, names[workload], k, w->cpu, w->node, memory_cpu,
             memory_node, kib, steps, s->checksum);
      if (guest)
        fputs(",,,", stdout);
      else {
        printf("%" PRIu64 ",%" PRIu64 ",", s->events[3], s->events[4]);
        if (w->misses >= 0)
          printf("%" PRIu64, s->events[5]);
        putchar(',');
        if (w->read_misses >= 0)
          printf("%" PRIu64, s->events[5 + (w->misses >= 0)]);
      }
      printf(",%" PRIu64 ",%" PRIu64 "\n", s->start, s->end);
    }
  }
  if (guest) {
    printf("guest checksum=%" PRIu64 "\n", combined);
    fflush(stdout);
  }
}

int main(int argc, char **argv)
{
  if (argc != 8)
    fail("usage: parallel native|guest chase|packed|split|mix|lookup CPU[,CPU] MEMORY_CPU KIB STEPS SAMPLES");
  guest = !strcmp(argv[1], "guest");
  if (!guest && strcmp(argv[1], "native"))
    fail("expected native or guest");
  for (workload = CHASE; workload <= LOOKUP; ++workload)
    if (!strcmp(argv[2], names[workload]))
      break;
  if (workload > LOOKUP)
    fail("invalid workload");

  char *second = strchr(argv[3], ',');
  workers = second ? 2 : 1;
  if (second) {
    *second = '\0';
    team[1].cpu = number(second + 1, 0, CPU_SETSIZE - 1);
    team[1].id = 1;
  }
  team[0].cpu = number(argv[3], 0, CPU_SETSIZE - 1);
  if (workers == 2 && team[0].cpu == team[1].cpu)
    fail("choose distinct CPUs");
  memory_cpu = number(argv[4], 0, CPU_SETSIZE - 1);
  kib = number(argv[5], 4, 131072);
  steps = number(argv[6], 1, 8388608);
  samples = number(argv[7], 1, MAX_SAMPLES);
  if (guest && samples != 1)
    fail("guest mode records exactly one sample per worker");
  if (!guest)
    alarm(60);
  verify_cores();
  prepare();
  pthread_t threads[2];
  if (pthread_barrier_init(&barrier, NULL, workers))
    fail("cannot initialize pthread barrier");
  for (unsigned i = 0; i < workers; ++i)
    if (pthread_create(&threads[i], NULL, worker_main, &team[i]))
      fail("cannot create worker");
  for (unsigned i = 0; i < workers; ++i)
    if (pthread_join(threads[i], NULL))
      fail("cannot join worker");
  report();
  if (guest && getpid() == 1)
    for (;;)
      pause();
  return 0;
}
