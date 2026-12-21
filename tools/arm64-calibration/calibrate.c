/* Measure user-mode PMU cycles on one native Linux AArch64 CPU. */
#define _GNU_SOURCE
#if !defined(__linux__) || !defined(__aarch64__)
#error "Build for Linux AArch64. Only run on the target hardware."
#endif

#include <errno.h>
#include <inttypes.h>
#include <linux/perf_event.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

enum { CHAINS = 12, ROWS = 8, OPS_PER_ROUND = 96, SAMPLES = 9 };
struct node {
  struct node *next;
  uint64_t padding[7];
};
_Static_assert(sizeof(struct node) == 64, "loops.S assumes 64-byte pointer spacing");
static _Alignas(64) struct node rings[ROWS][CHAINS];

typedef void kernel(uint64_t rounds, struct node *base);
#define DECLARE(name) extern kernel name##_1, name##_12
DECLARE(integer);
DECLARE(multiply);
DECLARE(divide);
DECLARE(fp);
DECLARE(simd);
DECLARE(load);
DECLARE(pair);
DECLARE(fp_multiply);
DECLARE(fp_divide);
DECLARE(fp_sqrt);
DECLARE(fp_fma);
DECLARE(simd_fp_add);
DECLARE(simd_fp_multiply);
DECLARE(simd_divide);
DECLARE(simd_sqrt);
DECLARE(simd_fma);

static struct {
  const char *name;
  unsigned chains;
  kernel *run;
  uint64_t cycles[SAMPLES];
} cases[] = {
#define CASES(name) {#name, 1, name##_1, {0}}, {#name, CHAINS, name##_12, {0}}
    CASES(integer), CASES(multiply), CASES(divide), CASES(fp), CASES(simd), CASES(load), CASES(pair),
    CASES(fp_multiply), CASES(fp_divide), CASES(fp_sqrt), CASES(fp_fma),
    CASES(simd_fp_add), CASES(simd_fp_multiply), CASES(simd_divide), CASES(simd_sqrt), CASES(simd_fma)
};

static int measure(int fd, kernel *run, uint64_t rounds, uint64_t *cycles)
{
  struct {
    uint64_t count, enabled, running;
  } result;
  if (ioctl(fd, PERF_EVENT_IOC_RESET, 0) || ioctl(fd, PERF_EVENT_IOC_ENABLE, 0))
    return -1;
  run(rounds, &rings[0][0]);
  if (ioctl(fd, PERF_EVENT_IOC_DISABLE, 0))
    return -1;
  ssize_t n = read(fd, &result, sizeof(result));
  if (n < 0)
    return -1;
  if ((size_t)n != sizeof(result) || !result.count || !result.running || result.running != result.enabled) {
    errno = EIO; /* A pinned counter must run without multiplexing. */
    return -1;
  }
  *cycles = result.count;
  return 0;
}

static int compare(const void *a, const void *b)
{
  uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
  return (x > y) - (x < y);
}

static long number(const char *text, long maximum)
{
  char *end;
  errno = 0;
  long n = strtol(text, &end, 10);
  return errno || *end || end == text || n < 0 || n > maximum ? -1 : n;
}

int main(int argc, char **argv)
{
  long cpu = argc > 1 ? number(argv[1], CPU_SETSIZE - 1) : sched_getcpu();
  long rounds = argc > 2 ? number(argv[2], 1000000000L) : 100000;
  if (argc > 3 || cpu < 0 || cpu >= CPU_SETSIZE || rounds <= 0) {
    fprintf(stderr, "Usage: %s [CPU [ROUNDS]]\n", argv[0]);
    return 1;
  }
  cpu_set_t mask;
  CPU_ZERO(&mask);
  CPU_SET(cpu, &mask);
  if (sched_setaffinity(0, sizeof(mask), &mask)) {
    perror("Cannot pin to the selected CPU");
    return 1;
  }

  struct perf_event_attr attr = {
      .size = sizeof(attr),
      .type = PERF_TYPE_HARDWARE,
      .config = PERF_COUNT_HW_CPU_CYCLES,
      .read_format = PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING,
      .disabled = 1, .pinned = 1, .exclude_kernel = 1, .exclude_hv = 1,
  };
  int fd = (int)syscall(SYS_perf_event_open, &attr, 0, -1, -1, PERF_FLAG_FD_CLOEXEC);
  if (fd < 0) {
    fprintf(stderr, "PMU cycles unavailable on CPU %ld (perf_event_open): %s\n", cpu, strerror(errno));
    return 2;
  }

  /* Twelve disjoint pointer rings, 6 KiB in total. Read both words of
   * each LDP from the same cache line. Stride 3 visits all eight rows. */
  for (unsigned i = 0; i < ROWS; ++i)
    for (unsigned j = 0; j < CHAINS; ++j)
      rings[i][j].next = &rings[(i + 3) % ROWS][j];

  const size_t count = sizeof(cases) / sizeof(cases[0]);
  for (size_t i = 0; i < count; ++i) {
    cases[i].run(512, &rings[0][0]);
    for (size_t j = 0; j < SAMPLES; ++j) {
      if (measure(fd, cases[i].run, (uint64_t)rounds, &cases[i].cycles[j])) {
        fprintf(stderr, "PMU cycles unavailable for %s/%u: %s\n", cases[i].name, cases[i].chains, strerror(errno));
        close(fd);
        return 2;
      }
    }
  }
  close(fd);

  const uint64_t ops = (uint64_t)rounds * OPS_PER_ROUND;
  puts("cpu,group,chains,operations,samples,median_cycles,cycles_per_op,ops_per_cycle,min_cycles_per_op,max_cycles_per_op");
  for (size_t i = 0; i < count; ++i) {
    uint64_t *c = cases[i].cycles;
    qsort(c, SAMPLES, sizeof(*c), compare);
    uint64_t median = c[SAMPLES / 2];
    printf("%ld,%s,%u,%" PRIu64 ",%d,%" PRIu64 ",%.6f,%.6f,%.6f,%.6f\n",
           cpu, cases[i].name, cases[i].chains, ops, SAMPLES, median,
           (double)median / ops, (double)ops / median, (double)c[0] / ops, (double)c[SAMPLES - 1] / ops);
  }
  return 0;
}
