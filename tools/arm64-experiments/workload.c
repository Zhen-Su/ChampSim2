/* Use the identical, statically linked ELF as a QEMU guest init and on
 * native AArch64 Linux. No system-wide PMU or privileged setup required. */
#define _GNU_SOURCE
#include <inttypes.h>
#include <linux/perf_event.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "../../tracer/qemu/scripts/capture-kit/champsim_roi.h"

#ifndef ROUNDS
#define ROUNDS 8
#endif
#if defined(DEFLATE_WORKLOAD) && DEFLATE_WORKLOAD
#include <zlib.h>

enum { SAMPLES = 7, BLOCK = 8192, VARIANTS = 8 };
static unsigned char input[VARIANTS][BLOCK], output[BLOCK + 256];
static z_stream stream;
static uint64_t expected;

/* Reset the existing compressor between independent blocks. A checksum of
 * the actual compressed bytes makes every round observable. */
__attribute__((noinline)) static uint64_t query(void)
{
  uint64_t sum = UINT64_C(14695981039346656037);
  for (unsigned r = 0; r < ROUNDS; ++r) {
    if (deflateReset(&stream) != Z_OK)
      return 0;
    stream.next_in = input[r % VARIANTS];
    stream.avail_in = BLOCK;
    stream.next_out = output;
    stream.avail_out = sizeof(output);
    if (deflate(&stream, Z_FINISH) != Z_STREAM_END || stream.avail_in != 0)
      return 0;
    for (uLong j = 0; j < stream.total_out; ++j)
      sum = (sum ^ output[j]) * UINT64_C(1099511628211);
  }
  return sum;
}

static void prepare(void)
{
  /* Repeated log records with varying object IDs, clients and lengths. */
  static const char record[] = "GET /objects/##### HTTP/1.1 client=### status=200 bytes=#####\n";
  uint32_t x = 314159;
  for (unsigned r = 0; r < VARIANTS; ++r) {
    for (unsigned j = 0; j < BLOCK; ++j) {
      char c = record[j % (sizeof(record) - 1)];
      if (c == '#') {
        x = x * 1664525u + 1013904223u;
        c = (char)('0' + (x >> 16) % 10);
      }
      input[r][j] = (unsigned char)c;
    }
  }
  /* Allocate once, then exercise the same code and data before counting. */
  if ((!stream.state && deflateInit(&stream, 2) != Z_OK) || !(expected = query())) {
    fputs("zlib setup or warmup failed\n", stderr);
    exit(1);
  }
}
#else
enum { ITEMS = 8192, BUCKETS = 32768, SAMPLES = 7 };
static uint32_t table[BUCKETS], keys[ITEMS], amounts[ITEMS];
static float weights[ITEMS], scores[ITEMS];

static uint32_t step(uint32_t x) { return x * 1664525u + 1013904223u; }

static void prepare(void)
{
  uint32_t x = 314159;
  for (unsigned j = 0; j < BUCKETS; ++j)
    table[j] = (x = step(x)) >> 12;
  for (unsigned j = 0; j < ITEMS; ++j) {
    keys[j] = (x = step(x)) >> 17;
    amounts[j] = (x = step(x)) >> 23;
    weights[j] = (float)(x & 31u) * 0.03125f;
    scores[j] = (float)(amounts[j] & 15);
  }
}

/* An indexed dimension lookup and a dense numerical update. Use the same
 * work on each pass. The final checksum makes both passes observable. */
__attribute__((noinline)) static uint64_t query(void)
{
  uint64_t sum = 0;
  for (unsigned r = 0; r < ROUNDS; ++r) {
    for (unsigned j = 0; j < ITEMS; ++j) {
      uint32_t price = table[(keys[j] + r) & (BUCKETS - 1)];
      if (price & 8)
        sum += (uint64_t)price * amounts[j];
    }
    for (unsigned j = 0; j < ITEMS; ++j)
      scores[j] = weights[j] * scores[j] + (float)(r & 7);
  }
  for (unsigned j = 0; j < ITEMS; ++j)
    sum += (uint32_t)scores[j];
  return sum;
}
#endif

static int counter(unsigned type, uint64_t config, int group)
{
  struct perf_event_attr event = {.size = sizeof(event), .type = type, .config = config,
                                  .disabled = 1, .exclude_kernel = 1, .exclude_hv = 1,
                                  .read_format = PERF_FORMAT_GROUP | PERF_FORMAT_TOTAL_TIME_ENABLED |
                                                 PERF_FORMAT_TOTAL_TIME_RUNNING};
  return (int)syscall(SYS_perf_event_open, &event, 0, -1, group, 0);
}

int main(int argc, char **argv)
{
  (void)argc;
  (void)argv;
  int guest = getpid() == 1;
  int fd = -1, l1 = -1, br = -1;
  if (!guest) {
    fd = counter(PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES, -1);
    if (fd == -1 || counter(PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS, fd) == -1) {
      perror("per-task PMU counters");
      return 1;
    }
    br = counter(PERF_TYPE_HARDWARE, PERF_COUNT_HW_BRANCH_MISSES, fd);
    l1 = counter(PERF_TYPE_HW_CACHE, PERF_COUNT_HW_CACHE_L1D | (PERF_COUNT_HW_CACHE_OP_READ << 8) |
                                     (PERF_COUNT_HW_CACHE_RESULT_MISS << 16), fd);
    puts("sample,checksum,cycles,instructions,branch_misses,l1d_read_misses");
  }
  for (int i = 0; i < (guest ? 1 : SAMPLES); ++i) {
    prepare();
    if (!guest && (ioctl(fd, PERF_EVENT_IOC_RESET, PERF_IOC_FLAG_GROUP) ||
                   ioctl(fd, PERF_EVENT_IOC_ENABLE, PERF_IOC_FLAG_GROUP))) {
      perror("PMU start");
      return 2;
    }
    CHAMPSIM_ROI_BEGIN();
    uint64_t sum = query();
    CHAMPSIM_ROI_END();
#if defined(DEFLATE_WORKLOAD) && DEFLATE_WORKLOAD
    if (sum != expected) {
      fputs("zlib output differs from warmup\n", stderr);
      return 4;
    }
#endif
    if (guest) {
      printf("guest checksum=%" PRIu64 "\n", sum);
      fflush(stdout);
      /* The capture harness stops its own VM on this serial message.
       * Keep guest PID 1 alive until the plugin has flushed the trace. */
      for (;;)
        pause();
    }
    uint64_t v[7];
    size_t n = 2 + (br >= 0) + (l1 >= 0);
    size_t bytes = (n + 3) * sizeof(*v);
    if (ioctl(fd, PERF_EVENT_IOC_DISABLE, PERF_IOC_FLAG_GROUP) ||
        read(fd, v, bytes) != (ssize_t)bytes || v[0] != n || !v[1] || v[1] != v[2] || !v[3] || !v[4]) {
      fputs("PMU group unavailable or multiplexed\n", stderr);
      return 3;
    }
    printf("%d,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",", i, sum, v[3], v[4]);
    if (br >= 0) printf("%" PRIu64, v[5]);
    putchar(',');
    if (l1 >= 0) printf("%" PRIu64, v[n + 2]);
    putchar('\n');
  }
#if defined(DEFLATE_WORKLOAD) && DEFLATE_WORKLOAD
  if (deflateEnd(&stream) != Z_OK)
    return 4;
#endif
  return 0;
}
