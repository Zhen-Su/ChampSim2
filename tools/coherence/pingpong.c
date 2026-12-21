/* Time two pinned threads alternating release/acquire on one isolated word. */
#define _GNU_SOURCE
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

enum { WARMUP = 2000 };

struct worker {
  atomic_uint *turn;
  int cpu, node, rounds, samples;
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

static void verify(int cpu, int node)
{
  unsigned actual_cpu, actual_node;
  if (syscall(SYS_getcpu, &actual_cpu, &actual_node, NULL) != 0 || actual_cpu != (unsigned)cpu || actual_node != (unsigned)node)
    fail("cannot verify CPU and node binding");
}

static void pin(int cpu, int node)
{
  size_t size = CPU_ALLOC_SIZE(cpu + 1);
  cpu_set_t *mask = CPU_ALLOC(cpu + 1);
  if (!mask)
    fail("CPU_ALLOC failed");
  CPU_ZERO_S(size, mask);
  CPU_SET_S(cpu, size, mask);
  if (sched_setaffinity(0, size, mask) != 0)
    fail("sched_setaffinity failed");
  CPU_FREE(mask);
  verify(cpu, node);
}

static uint64_t now_ns(void)
{
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC_RAW, &ts) != 0)
    fail("clock_gettime failed");
  return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static void *respond(void *arg)
{
  const struct worker w = *(const struct worker *)arg;
  pin(w.cpu, w.node);
  for (int sample = 0; sample < w.samples; ++sample) {
    for (int k = 0; k < WARMUP + w.rounds; ++k) {
      while (atomic_load_explicit(w.turn, memory_order_acquire) != 1)
        ;
      atomic_store_explicit(w.turn, 0, memory_order_release);
    }
    verify(w.cpu, w.node);
  }
  return NULL;
}

static void exchange(atomic_uint *turn, int rounds)
{
  for (int k = 0; k < rounds; ++k) {
    atomic_store_explicit(turn, 1, memory_order_release);
    while (atomic_load_explicit(turn, memory_order_acquire) != 0)
      ;
  }
}

int main(int argc, char **argv)
{
  if (argc != 7)
    fail("usage: pingpong CPU_A NODE_A CPU_B NODE_B ROUNDS SAMPLES");
  int cpu = number(argv[1], 0, 1048575), node = number(argv[2], 0, 4095);
  struct worker peer = {NULL, number(argv[3], 0, 1048575), number(argv[4], 0, 4095),
                        number(argv[5], 1000, 500000), number(argv[6], 1, 15)};
  if (peer.cpu == cpu)
    fail("expected two CPUs");

  alarm(15);
  pin(cpu, node);
  /* A private page keeps the word off every other writable cache line.
   * The initiating CPU touches the page before creating the responder. */
  peer.turn = mmap(NULL, sizeof(*peer.turn), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (peer.turn == MAP_FAILED || !atomic_is_lock_free(peer.turn))
    fail("need a lock-free atomic word on a private page");
  atomic_init(peer.turn, 0);
  pthread_t thread;
  if (pthread_create(&thread, NULL, respond, &peer) != 0)
    fail("cannot start the responding thread");
  for (int sample = 0; sample < peer.samples; ++sample) {
    exchange(peer.turn, WARMUP);
    verify(cpu, node);
    uint64_t start = now_ns();
    exchange(peer.turn, peer.rounds);
    uint64_t end = now_ns();
    verify(cpu, node);
    if (end <= start)
      fail("invalid timer interval");
    printf("%" PRIu64 "\n", end - start);
  }
  if (pthread_join(thread, NULL) != 0)
    fail("cannot join the responding thread");
  return 0;
}
