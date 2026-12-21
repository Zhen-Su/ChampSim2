/* Optional static guest RAM mappings and A64 control flow at capture boundaries.
 * Included by raw2champsim.c after the on-disk record definition. */
#ifndef CHAMPSIM_A64_CONTEXT_H
#define CHAMPSIM_A64_CONTEXT_H

typedef struct {
  uint64_t asid, va, pa, bytes;
} GuestRange;
typedef struct {
  GuestRange *ranges;
  size_t count;
  uint64_t page_size;
} GuestMap;

static int compare_range(const void *left, const void *right)
{
  const GuestRange *a = left, *b = right;
  if (a->asid != b->asid) return a->asid < b->asid ? -1 : 1;
  return (a->va > b->va) - (a->va < b->va);
}

/* A map is a snapshot for one raw chunk. Remapping within a snapshot
 * cannot be expressed. Reject overlaps instead of guessing which wins. */
static bool load_ranges(GuestMap *map, const char *path, const char *output)
{
  FILE *file = fopen(path, "r");
  if (!file) { perror(path); return false; }
  char *line = NULL;
  size_t length = 0, capacity = 0, number = 0;
  ssize_t n;
  struct stat src, dst;
  bool ok = false;
  if (lstat(output, &dst) == 0 &&
      (fstat(fileno(file), &src) || (src.st_dev == dst.st_dev && src.st_ino == dst.st_ino))) {
    fprintf(stderr, "ERROR: output must be distinct from the page map\n");
    goto out;
  }
  while ((n = getline(&line, &length, file)) >= 0) {
    ++number;
    if (memchr(line, 0, (size_t)n)) goto invalid;
    char *p = line + strspn(line, " \t\r\n");
    if (!*p || *p == '#') continue;
    uint64_t fields[4];
    for (int i = 0; i < 4; ++i) {
      if (*p < '0' || *p > '9') goto invalid;
      char *end;
      errno = 0;
      fields[i] = strtoull(p, &end, p[0] == '0' && (p[1] == 'x' || p[1] == 'X') ? 16 : 10);
      if (errno || end == p || (i != 3 && *end != ' ' && *end != '\t')) goto invalid;
      p = end + strspn(end, " \t\r\n");
    }
    GuestRange r = {fields[0], fields[1], fields[2], fields[3]};
    if ((*p && *p != '#') || r.asid > UINT16_MAX || !r.bytes ||
        ((r.va | r.pa | r.bytes) & (map->page_size - 1)) ||
        r.va > UINT64_MAX - (r.bytes - 1) || r.pa > UINT64_MAX - (r.bytes - 1)) goto invalid;
    if (map->count == capacity) {
      if (capacity > SIZE_MAX / (2 * sizeof(GuestRange))) goto invalid;
      capacity = capacity ? 2 * capacity : 64;
      void *tmp = realloc(map->ranges, capacity * sizeof(GuestRange));
      if (!tmp) { perror("page map"); goto out; }
      map->ranges = tmp;
    }
    map->ranges[map->count++] = r;
  }
  if (ferror(file) || !feof(file) || !map->count) goto invalid;
  qsort(map->ranges, map->count, sizeof(GuestRange), compare_range);
  for (size_t i = 1; i < map->count; ++i) {
    const GuestRange *a = &map->ranges[i - 1], *b = &map->ranges[i];
    if (a->asid == b->asid && b->va - a->va < a->bytes) {
      fprintf(stderr, "ERROR: overlapping virtual ranges for ASID %" PRIu64 "\n", a->asid);
      goto out;
    }
  }
  ok = true;
  goto out;
invalid:
  fprintf(stderr, "ERROR: invalid page map at line %zu (ASID VA PA SIZE, aligned to %" PRIu64 " bytes)\n",
          number, map->page_size);
out:
  free(line);
  fclose(file);
  return ok;
}

static bool translate_range(const GuestMap *map, uint16_t asid, uint64_t va, uint64_t *pa)
{
  size_t lo = 0, hi = map->count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    const GuestRange *r = &map->ranges[mid];
    if (asid < r->asid || (asid == r->asid && va < r->va)) hi = mid;
    else if (asid > r->asid || va - r->va >= r->bytes) lo = mid + 1;
    else { *pa = r->pa + (va - r->va); return true; }
  }
  return false;
}

static uint8_t *context_tail(input_instr_v2 *rec)
{
  rec->reserved[TRACE_RESERVED_FEATURES] |= TRACE_FEATURE_AARCH64_CONTEXT;
  return rec->source_memory_value[3] + TRACE_AARCH64_METADATA_OFFSET;
}

static void set_continuation(input_instr_v2 *rec, unsigned slot, uint64_t pa, uint64_t size)
{
  uint8_t *tail = context_tail(rec);
  tail[1 + slot / 8] |= (uint8_t)(1u << (slot % 8));
  tail[3] = size == 4096 ? 12 : size == 16384 ? 14 : 16;
  memcpy(rec->destination_memory_value[slot / 6] + TRACE_AARCH64_METADATA_OFFSET + 8 * (slot % 6), &pa, 8);
}

/* A64 branch immediates are signed instruction offsets from the current PC. */
static uint64_t immediate_target(uint64_t pc, uint32_t op, unsigned shift, unsigned width)
{
  uint64_t sign = UINT64_C(1) << (width - 1);
  uint64_t value = (op >> shift) & (2 * sign - 1);
  return pc + 4 * ((value ^ sign) - sign);
}

static void resolve_branch(input_instr_v2 *rec, uint64_t next, bool have_next, bool transition, bool cutoff,
                           ConvertStats *stats)
{
  if (!rec->is_branch) return;
  uint32_t op;
  memcpy(&op, rec->source_memory_value[0] + TRACE_AARCH64_METADATA_OFFSET, 4);
  unsigned type = rec->reserved[TRACE_RESERVED_BRANCH_TYPE];
  bool direct = type == CS_BRANCH_DIRECT_CALL || type == CS_BRANCH_DIRECT_JUMP;
  bool conditional = type == CS_BRANCH_CONDITIONAL;
  bool system = type == CS_BRANCH_OTHER;
  uint64_t target = next;
  if (direct) target = immediate_target(rec->ip, op, 0, 26);
  if (conditional) target = immediate_target(rec->ip, op, 5, (op & 0x7e000000u) == 0x36000000u ? 14 : 19);
  bool mismatch = have_next && next != target && (direct || (conditional && next != rec->ip + 4));
  bool boundary = !have_next || mismatch || (transition && !system);
  if ((boundary && !direct) || (conditional && target == rec->ip + 4)) {
    /* A branch interrupted before its successor, or two identical successor
     * PCs, have no observable outcome. Keep it for dependency replay. */
    rec->branch_taken = !conditional && !system;
    context_tail(rec)[0] |= 1;
    ++stats->unresolved;
    return;
  }
  rec->branch_taken = !conditional && !system ? 1 : next != rec->ip + 4;
  if (rec->branch_taken && (boundary || cutoff)) {
    uint8_t *tail = context_tail(rec);
    tail[0] |= 2;
    memcpy(tail + 16, &target, 8);
    ++stats->saved_targets;
  }
}
#endif
