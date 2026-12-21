/*
 * raw2champsim.c — Convert AArch64 QEMU TCG raw v3 traces to ChampSim v2
 *
 * Input:  .raw.zst per-vCPU trace files (variable-length records)
 * Output: .champsim2.zst per-vCPU trace files (512-byte fixed records)
 *
 * Build: make (requires Capstone and libzstd)
 *
 * Usage:
 *   ./raw2champsim [options] <input.raw.zst> [output.champsim2.zst]
 *
 *   -v         Verbose: detailed progress every 1M instructions
 *              (default heartbeat is every 10M instructions)
 *   -n COUNT   Convert only the first COUNT instructions
 *   --asid-map PATH  Map zero-based raw instruction indices to 16-bit ASIDs
 *   --page-map PATH  Static ASID VA PA SIZE ranges for this chunk
 *   --page-size N    4096, 16384 or 65536
 *   --compression-level N  Output zstd level, 1 to 19 (default 19)
 *
 * If output is not specified, it is derived from input by replacing
 * .raw.zst with .champsim2.zst
 */

#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <getopt.h>
#include <inttypes.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zstd.h>

#include "decode.h"

/* ================================================================
 * Constants
 * ================================================================ */

#define TRACE_FORMAT_MAGIC 0x46545343 /* "CSTF" */
#define TRACE_ARCH_AARCH64 1
#define A64_INSN_SIZE      4
#define MAX_MEM_OPS        7

/* ChampSim v2 format constants */
#define MAX_MEM_VALUE_SIZE     64

/* --- v2 feature bits and register extensions --------------------------------
 * Mirrors champsim::TRACE_RESERVED_* / TRACE_FEATURE_* in ChampSim's
 * inc/trace_instruction.h. The eight reserved bytes carry feature-gated
 * metadata and register operands without moving the v2 memory fields.
 *
 * Presence is announced by the FEATURE BIT, never by reserved[0] being
 * non-zero: 0 is BRANCH_DIRECT_JUMP, a perfectly valid type, so a zeroed
 * record is byte-identical to one describing a direct jump.
 */
#define TRACE_RESERVED_BRANCH_TYPE 0
#define TRACE_RESERVED_FEATURES    1
#define TRACE_RESERVED_TRACER_ID   2
#define TRACE_RESERVED_EXTRA_DESTINATIONS 3
#define TRACE_RESERVED_EXTRA_SOURCES      6

#define TRACE_FEATURE_EXPLICIT_BRANCH_TYPE 0x01
#define TRACE_FEATURE_FLAGS_REGISTER       0x02
#define TRACE_FEATURE_AARCH64              0x04
#define TRACE_FEATURE_EXTENDED_REGISTERS   0x08
#define TRACE_FEATURE_AARCH64_METADATA     0x10
#define TRACE_FEATURE_ASID                 0x20
#define TRACE_FEATURE_EXTRA_MEMORY         0x40
#define TRACE_FEATURE_AARCH64_CONTEXT     0x80

/* QEMU captures values up to 16 bytes. The remainder of source value 0
 * carries the following little-endian fields when the metadata bit is set.
 * In each pair of masks the read mask comes first, followed by the write
 * mask. Bit i refers to base slot i in the corresponding direction. */
#define TRACE_AARCH64_METADATA_OFFSET 16
enum {
  META_OPCODE = 0,
  META_PA_VALID = 4,
  META_MMIO = 6,
  META_VALUE_VALID = 8,
  META_ASID = 10,
  META_EXTRA_MEMORY = 12,
  EXTRA_MEMORY_SIZE = 18,
  EXTRA_MEMORY_SLOTS = 5, /* up to seven raw stores, two in the base slots */
};

/* Tracer identity. 2 and 3 are the champsim-infra pintools (v2 and v3); 4 is
 * this QEMU-raw converter, so a trace on disk names the tool that made it. */
#define TRACER_ID_QEMU_RAW2CHAMPSIM 4

/* ChampSim branch_type enum values (0-based). The decoders return these +1,
 * reserving 0 for "not a branch". */
#define CS_BRANCH_DIRECT_JUMP   0
#define CS_BRANCH_INDIRECT      1
#define CS_BRANCH_CONDITIONAL   2
#define CS_BRANCH_DIRECT_CALL   3
#define CS_BRANCH_INDIRECT_CALL 4
#define CS_BRANCH_RETURN        5
#define CS_BRANCH_OTHER         6
#define CS_BRANCH_NOT_BRANCH    7

/* Compression */
#define DEFAULT_COMPRESSION_LEVEL 19

/* Buffer sizes */
#define READER_COMP_BUF_SIZE   (4 * 1024 * 1024)
#define READER_DECOMP_BUF_SIZE (8 * 1024 * 1024)
#define WRITER_BUF_SIZE        (8 * 1024 * 1024) /* uncompressed output buffer */

/* ================================================================
 * ChampSim v2 trace record (512 bytes, packed)
 * ================================================================ */

typedef struct __attribute__((packed)) {
  /* Block 1: Vanilla ChampSim layout (64 bytes) */
  uint64_t ip;
  uint8_t  is_branch;
  uint8_t  branch_taken;
  uint8_t  destination_registers[NUM_INSTR_DESTINATIONS];
  uint8_t  source_registers[NUM_INSTR_SOURCES];
  uint64_t destination_memory[NUM_INSTR_DESTINATIONS];
  uint64_t source_memory[NUM_INSTR_SOURCES];

  /* Block 2: Physical addresses + metadata (64 bytes) */
  uint64_t destination_memory_pa[NUM_INSTR_DESTINATIONS];
  uint64_t source_memory_pa[NUM_INSTR_SOURCES];
  uint8_t  source_memory_size[NUM_INSTR_SOURCES];
  uint8_t  destination_memory_size[NUM_INSTR_DESTINATIONS];
  uint8_t  privilege;
  uint8_t  instr_type;
  uint8_t  reserved[8];

  /* Block 3: Memory values (384 bytes) */
  uint8_t  source_memory_value[NUM_INSTR_SOURCES][MAX_MEM_VALUE_SIZE];
  uint8_t  destination_memory_value[NUM_INSTR_DESTINATIONS][MAX_MEM_VALUE_SIZE];
} input_instr_v2;

_Static_assert(sizeof(input_instr_v2) == 512, "input_instr_v2 must be 512 bytes");
_Static_assert(offsetof(input_instr_v2, destination_memory_pa) == 64, "unexpected PA offset");
_Static_assert(offsetof(input_instr_v2, reserved) == 120, "unexpected branch metadata offset");
_Static_assert(offsetof(input_instr_v2, source_memory_value) == 128, "unexpected values offset");
_Static_assert(TRACE_AARCH64_METADATA_OFFSET + META_EXTRA_MEMORY + EXTRA_MEMORY_SIZE * 2 == MAX_MEM_VALUE_SIZE,
               "two extra memory descriptors must fit in each source value tail");
_Static_assert(EXTRA_MEMORY_SLOTS <= 2 * NUM_INSTR_SOURCES, "too many extra memory descriptors");
_Static_assert(TRACE_RESERVED_EXTRA_DESTINATIONS + MAX_DECODED_DESTINATIONS - NUM_INSTR_DESTINATIONS <= TRACE_RESERVED_EXTRA_SOURCES,
               "extra destination registers overlap extra sources");
_Static_assert(TRACE_RESERVED_EXTRA_SOURCES + MAX_DECODED_SOURCES - NUM_INSTR_SOURCES <= sizeof(((input_instr_v2 *)0)->reserved),
               "extra source registers exceed the v2 reserved area");

/* Keep the original two destinations and four sources in their usual slots. */
static void write_registers(input_instr_v2 *rec, const decoded_regs_t *d)
{
  const uint8_t base_dst = d->n_dst < NUM_INSTR_DESTINATIONS ? d->n_dst : NUM_INSTR_DESTINATIONS;
  const uint8_t base_src = d->n_src < NUM_INSTR_SOURCES ? d->n_src : NUM_INSTR_SOURCES;
  memcpy(rec->destination_registers, d->dst_regs, base_dst);
  memcpy(rec->source_registers, d->src_regs, base_src);
  if (d->n_dst > base_dst || d->n_src > base_src) {
    rec->reserved[TRACE_RESERVED_FEATURES] |= TRACE_FEATURE_EXTENDED_REGISTERS;
    memcpy(&rec->reserved[TRACE_RESERVED_EXTRA_DESTINATIONS], d->dst_regs + base_dst, d->n_dst - base_dst);
    memcpy(&rec->reserved[TRACE_RESERVED_EXTRA_SOURCES], d->src_regs + base_src, d->n_src - base_src);
  }
}

/* ================================================================
 * Buffered zstd reader (from trace_inspector)
 * ================================================================ */

typedef struct {
  FILE *fp;
  bool  is_zstd;

  ZSTD_DCtx *dctx;
  uint8_t   *comp_buf;
  size_t     comp_buf_size;
  size_t     comp_buf_pos;
  size_t     comp_buf_filled;
  bool       frame_complete;

  uint8_t *decomp_buf;
  size_t   decomp_buf_size;
  size_t   decomp_buf_pos;
  size_t   decomp_buf_filled;
  bool     failed;
} TraceReader;

static bool detect_zstd(FILE *fp)
{
  uint8_t magic[4];
  if (fread(magic, 1, 4, fp) != 4) {
    rewind(fp);
    return false;
  }
  rewind(fp);
  return (magic[0] == 0x28 && magic[1] == 0xB5 &&
          magic[2] == 0x2F && magic[3] == 0xFD);
}

static TraceReader *reader_open(const char *filename)
{
  TraceReader *r = calloc(1, sizeof(TraceReader));
  if (!r) return NULL;

  r->fp = fopen(filename, "rb");
  if (!r->fp) { free(r); return NULL; }

  r->is_zstd = detect_zstd(r->fp);

  if (r->is_zstd) {
    r->dctx = ZSTD_createDCtx();
    if (!r->dctx) { fclose(r->fp); free(r); return NULL; }

    r->comp_buf_size = READER_COMP_BUF_SIZE;
    r->comp_buf      = malloc(r->comp_buf_size);
    r->decomp_buf_size = READER_DECOMP_BUF_SIZE;
    r->decomp_buf      = malloc(r->decomp_buf_size);

    if (!r->comp_buf || !r->decomp_buf) {
      ZSTD_freeDCtx(r->dctx);
      free(r->comp_buf); free(r->decomp_buf);
      fclose(r->fp); free(r);
      return NULL;
    }
  }

  return r;
}

static bool reader_refill_zstd(TraceReader *r)
{
  r->decomp_buf_pos    = 0;
  r->decomp_buf_filled = 0;

  while (r->decomp_buf_filled == 0) {
    if (r->comp_buf_pos >= r->comp_buf_filled) {
      r->comp_buf_filled = fread(r->comp_buf, 1, r->comp_buf_size, r->fp);
      r->comp_buf_pos    = 0;
      if (!r->comp_buf_filled && r->frame_complete) return false;
    }

    ZSTD_inBuffer  input  = { r->comp_buf, r->comp_buf_filled, r->comp_buf_pos };
    ZSTD_outBuffer output = { r->decomp_buf, r->decomp_buf_size, 0 };

    size_t ret = ZSTD_decompressStream(r->dctx, &output, &input);
    if (ZSTD_isError(ret)) {
      fprintf(stderr, "ZSTD decompression error: %s\n", ZSTD_getErrorName(ret));
      r->failed = true;
      return false;
    }

    /* A record boundary is not necessarily a frame boundary. In particular,
     * a missing checksum after the final record must still fail conversion. */
    if (!r->comp_buf_filled && !output.pos && ret != 0) {
      fprintf(stderr, "ERROR: truncated zstd frame\n");
      r->failed = true;
      return false;
    }
    r->frame_complete = ret == 0;
    r->comp_buf_pos      = input.pos;
    r->decomp_buf_filled = output.pos;
  }
  return true;
}

static size_t reader_read(TraceReader *r, void *buf, size_t len)
{
  if (!r->is_zstd) return fread(buf, 1, len, r->fp);

  uint8_t *dst       = (uint8_t *)buf;
  size_t   remaining = len;

  while (remaining > 0) {
    size_t avail = r->decomp_buf_filled - r->decomp_buf_pos;
    if (avail == 0) {
      if (!reader_refill_zstd(r)) break;
      avail = r->decomp_buf_filled - r->decomp_buf_pos;
    }
    size_t to_copy = (remaining < avail) ? remaining : avail;
    memcpy(dst, r->decomp_buf + r->decomp_buf_pos, to_copy);
    r->decomp_buf_pos += to_copy;
    dst += to_copy;
    remaining -= to_copy;
  }
  return len - remaining;
}

static bool reader_read_exact(TraceReader *r, void *buf, size_t len)
{
  return reader_read(r, buf, len) == len;
}

static void reader_close(TraceReader *r)
{
  if (!r) return;
  if (r->dctx)      ZSTD_freeDCtx(r->dctx);
  if (r->comp_buf)   free(r->comp_buf);
  if (r->decomp_buf) free(r->decomp_buf);
  if (r->fp)         fclose(r->fp);
  free(r);
}

/* ================================================================
 * Buffered zstd writer
 * ================================================================ */

typedef struct {
  FILE      *fp;
  ZSTD_CCtx *cctx;
  uint8_t   *in_buf;        /* uncompressed data to write */
  size_t     in_buf_size;
  size_t     in_buf_used;
  uint8_t   *out_buf;       /* compressed output */
  size_t     out_buf_size;
  uint64_t   total_written;  /* uncompressed bytes */
} TraceWriter;

static bool writer_close(TraceWriter *w)
{
  bool ok = !w->fp || fclose(w->fp) == 0;
  ZSTD_freeCCtx(w->cctx);
  free(w->in_buf);
  free(w->out_buf);
  free(w);
  return ok;
}

static TraceWriter *writer_open(char *temp_path, int compression_level)
{
  TraceWriter *w = calloc(1, sizeof(TraceWriter));
  if (!w) return NULL;

  w->cctx = ZSTD_createCCtx();
  if (!w->cctx) { free(w); errno = ENOMEM; return NULL; }

  if (ZSTD_isError(ZSTD_CCtx_setParameter(w->cctx, ZSTD_c_compressionLevel, compression_level)) ||
      ZSTD_isError(ZSTD_CCtx_setParameter(w->cctx, ZSTD_c_checksumFlag, 1))) {
    writer_close(w);
    errno = EINVAL;
    return NULL;
  }

  w->in_buf_size = WRITER_BUF_SIZE;
  w->in_buf      = malloc(w->in_buf_size);
  w->out_buf_size = ZSTD_compressBound(w->in_buf_size);
  w->out_buf      = malloc(w->out_buf_size);

  if (!w->in_buf || !w->out_buf) {
    writer_close(w);
    return NULL;
  }

  /* Only publish the completed trace after the input and output both pass. */
  int fd = mkstemp(temp_path);
  if (fd < 0) {
    writer_close(w);
    return NULL;
  }
  w->fp = fdopen(fd, "wb");
  if (!w->fp) {
    close(fd);
    unlink(temp_path);
    writer_close(w);
    return NULL;
  }

  return w;
}

static bool writer_flush(TraceWriter *w, bool final)
{
  if (w->in_buf_used == 0 && !final) return true;

  ZSTD_inBuffer input = { w->in_buf, w->in_buf_used, 0 };

  ZSTD_EndDirective mode = final ? ZSTD_e_end : ZSTD_e_continue;

  do {
    ZSTD_outBuffer output = { w->out_buf, w->out_buf_size, 0 };
    size_t remaining = ZSTD_compressStream2(w->cctx, &output, &input, mode);
    if (ZSTD_isError(remaining)) {
      fprintf(stderr, "ZSTD compression error: %s\n",
              ZSTD_getErrorName(remaining));
      return false;
    }
    if (output.pos > 0) {
      if (fwrite(w->out_buf, 1, output.pos, w->fp) != output.pos) {
        perror("fwrite");
        return false;
      }
    }
    if (mode == ZSTD_e_end && remaining == 0) break;
    if (mode == ZSTD_e_continue && input.pos == input.size) break;
  } while (1);

  w->in_buf_used = 0;
  return true;
}

static bool writer_write(TraceWriter *w, const void *data, size_t len)
{
  if (len > w->in_buf_size) return false;
  if (len > w->in_buf_size - w->in_buf_used && !writer_flush(w, false)) return false;
  memcpy(w->in_buf + w->in_buf_used, data, len);
  w->in_buf_used += len;
  w->total_written += len;
  return true;
}

static bool writer_finalize(TraceWriter *w)
{
  return writer_flush(w, true);
}

/* ================================================================
 * Raw trace header decoders
 * ================================================================ */

static inline uint8_t hdr_vcpu_id(uint32_t h)     { return h & 0xF; }
static inline uint8_t hdr_privilege(uint32_t h)    { return (h >> 4) & 0x1; }
static inline uint8_t hdr_instr_size(uint32_t h)   { return (h >> 5) & 0xF; }
static inline uint8_t hdr_num_mem_ops(uint32_t h)  { return (h >> 9) & 0x7; }

/* ================================================================
 * Conversion statistics
 * ================================================================ */

typedef struct {
  uint64_t total_insns;
  uint64_t user_insns;
  uint64_t kernel_insns;
  uint64_t branch_insns;
  uint64_t mem_insns;
  uint64_t decode_failures;
  uint64_t extended_registers;
  uint64_t extra_mem_ops;
  uint64_t mem_overflow;  /* memory operands beyond base and extension slots */
  uint64_t type_int;
  uint64_t type_fp;
  uint64_t type_simd;
  uint64_t unresolved, saved_targets, mapped_fetch, mapped_data, mapped_crossing;
} ConvertStats;

#include "aarch64_context.h"

/* Stream change points so a large map does not need to fit in RAM. */
typedef struct {
  FILE *fp;
  uint64_t index;
  uint16_t id;
  size_t line_no;
  bool pending;
} AsidMap;

static bool next_asid(AsidMap *map)
{
  char *line = NULL;
  size_t capacity = 0;
  ssize_t len;
  while ((len = getline(&line, &capacity, map->fp)) >= 0) {
    map->line_no++;
    if (memchr(line, '\0', (size_t)len)) goto invalid;
    char *p = line + strspn(line, " \t\r\n");
    if (!*p || *p == '#') continue;
    if (*p < '0' || *p > '9') goto invalid;
    char *end;
    errno = 0;
    uint64_t index = strtoull(p, &end, 10);
    if (errno || (*end != ' ' && *end != '\t') ||
        (map->pending ? index <= map->index : index != 0)) goto invalid;
    p = end + strspn(end, " \t");
    if (*p < '0' || *p > '9') goto invalid;
    unsigned long id = strtoul(p, &end, 10);
    p = end + strspn(end, " \t\r\n");
    if (errno || id > UINT16_MAX || (*p && *p != '#')) goto invalid;
    map->index = index;
    map->id = (uint16_t)id;
    map->pending = true;
    free(line);
    return true;
  }
  free(line);
  if (!feof(map->fp) || ferror(map->fp) || !map->pending) {
    fprintf(stderr, "ERROR: unreadable or empty ASID map\n");
    return false;
  }
  map->pending = false;
  return true;

invalid:
  fprintf(stderr, "ERROR: invalid ASID map line %zu (expected increasing indices from 0 and a 16-bit decimal ASID)\n",
          map->line_no);
  free(line);
  return false;
}

/* ================================================================
 * Main conversion logic
 * ================================================================ */

int main(int argc, char **argv)
{
  bool     verbose   = false;
  uint64_t max_insns = 0;
  int compression_level = DEFAULT_COMPRESSION_LEVEL;
  const char *asid_path = NULL, *page_path = NULL;
  GuestMap pages = {.page_size = 4096};
  static const struct option options[] = {
    {"asid-map", required_argument, NULL, 'a'},
    {"page-map", required_argument, NULL, 'p'},
    {"page-size", required_argument, NULL, 's'},
    {"compression-level", required_argument, NULL, 'c'},
    {NULL, 0, NULL, 0},
  };

  int opt;
  while ((opt = getopt_long(argc, argv, "vn:", options, NULL)) != -1) {
    switch (opt) {
    case 'v': verbose = true; break;
    case 'a': asid_path = optarg; break;
    case 'p': page_path = optarg; break;
    case 'c': {
      char *end;
      errno = 0;
      long level = strtol(optarg, &end, 10);
      if (errno || optarg[0] < '0' || optarg[0] > '9' || *end || level < 1 || level > 19) {
        fprintf(stderr, "ERROR: --compression-level expects an integer from 1 to 19\n");
        return 1;
      }
      compression_level = (int)level;
      break;
    }
    case 's':
      if (strcmp(optarg, "4096") && strcmp(optarg, "16384") && strcmp(optarg, "65536")) {
        fprintf(stderr, "ERROR: --page-size expects 4096, 16384 or 65536\n");
        return 1;
      }
      pages.page_size = strtoull(optarg, NULL, 10);
      break;
    case 'n': {
      char *end;
      errno = 0;
      max_insns = strtoull(optarg, &end, 10);
      if (errno || optarg[0] < '0' || optarg[0] > '9' || *end || !max_insns) {
        fprintf(stderr, "ERROR: -n requires a positive instruction count\n");
        return 1;
      }
      break;
    }
    default:
      fprintf(stderr, "Usage: %s [-v] [-n COUNT] [--asid-map PATH] [--page-map PATH] [--page-size N] "
                      "[--compression-level 1..19] <input.raw.zst> [output.champsim2.zst]\n",
              argv[0]);
      return 1;
    }
  }

  if (optind >= argc || argc - optind > 2) {
    fprintf(stderr, "Usage: %s [-v] [-n COUNT] [--asid-map PATH] [--page-map PATH] [--page-size N] "
                    "[--compression-level 1..19] <input.raw.zst> [output.champsim2.zst]\n",
            argv[0]);
    return 1;
  }

  const char *input_file = argv[optind];
  char output_file_buf[PATH_MAX];
  char temp_path[PATH_MAX];
  const char *output_file;

  if (optind + 1 < argc) {
    output_file = argv[optind + 1];
  } else {
    size_t stem = strlen(input_file);
    if (stem >= 8 && strcmp(input_file + stem - 8, ".raw.zst") == 0) stem -= 8;
    else if (stem >= 4 && strcmp(input_file + stem - 4, ".raw") == 0) stem -= 4;
    if (stem > sizeof(output_file_buf) - sizeof(".champsim2.zst")) {
      fprintf(stderr, "ERROR: derived output path too long\n");
      return 1;
    }
    memcpy(output_file_buf, input_file, stem);
    strcpy(output_file_buf + stem, ".champsim2.zst");
    output_file = output_file_buf;
  }
  int n = snprintf(temp_path, sizeof(temp_path), "%s.tmp.XXXXXX", output_file);
  if (!*output_file || n < 0 || (size_t)n >= sizeof(temp_path)) {
    fprintf(stderr, "ERROR: invalid output path\n");
    return 1;
  }

  /* Open input */
  TraceReader *reader = reader_open(input_file);
  if (!reader) {
    perror(input_file);
    return 1;
  }

  /* Read file header: three u32s + four individual bytes */
  uint32_t magic, version, vcpu_id;
  uint8_t  hdr_tail[4];
  if (!reader_read_exact(reader, &magic, 4) ||
      !reader_read_exact(reader, &version, 4) ||
      !reader_read_exact(reader, &vcpu_id, 4) ||
      !reader_read_exact(reader, hdr_tail, 4)) {
    fprintf(stderr, "ERROR: Cannot read file header\n");
    reader_close(reader);
    return 1;
  }

  if (magic != TRACE_FORMAT_MAGIC) {
    fprintf(stderr, "ERROR: Bad magic: 0x%08X (expected 0x%08X)\n",
            magic, TRACE_FORMAT_MAGIC);
    reader_close(reader);
    return 1;
  }

  if (version != 3 || hdr_tail[0] != TRACE_ARCH_AARCH64) {
    fprintf(stderr, "ERROR: expected raw v3 AArch64 (arch=1), got v%u arch=%u. "
                    "x86_64 and legacy raw traces are unsupported.\n", version, hdr_tail[0]);
    reader_close(reader);
    return 1;
  }

  bool file_has_pa = (hdr_tail[1] & 0x1) != 0;
  bool file_has_vals = (hdr_tail[1] & 0x2) != 0;
  uint8_t value_cap = hdr_tail[2];
  if (vcpu_id > 15 || (hdr_tail[1] & ~0x3) || hdr_tail[3] ||
      file_has_vals != (value_cap != 0) || value_cap > TRACE_AARCH64_METADATA_OFFSET) {
    fprintf(stderr, "ERROR: invalid raw v3 header (vCPU, flags or value_cap)\n");
    reader_close(reader);
    return 1;
  }

  struct stat src, dst;
  if (lstat(output_file, &dst) == 0 &&
      (!S_ISREG(dst.st_mode) || fstat(fileno(reader->fp), &src) != 0 ||
       (src.st_dev == dst.st_dev && src.st_ino == dst.st_ino))) {
    fprintf(stderr, "ERROR: output must be a regular file distinct from input\n");
    reader_close(reader);
    return 1;
  }

  if (!decode_aarch64_init()) {
    fprintf(stderr, "ERROR: Capstone AArch64 decoder initialization failed\n");
    reader_close(reader);
    return 1;
  }

  printf("Input:   %s\n", input_file);
  printf("Output:  %s\n", output_file);
  printf("Format:  v%u, vCPU %u, arch aarch64, PA %s\n",
         version, vcpu_id,
         file_has_pa ? "captured" : "absent");
  printf("Compression level: %d\n", compression_level);
  printf("\n");

  /* Open output */
  TraceWriter *writer = writer_open(temp_path, compression_level);
  if (!writer) {
    perror(output_file);
    reader_close(reader);
    return 1;
  }

  ConvertStats stats = {0};
  int          exit_status = 0; /* set to 1 on any truncated/corrupt record */
  AsidMap asids = {0};
  uint16_t active_asid = UINT16_MAX;
  if (page_path && !load_ranges(&pages, page_path, output_file)) {
    exit_status = 1;
    goto done;
  }
  if (asid_path) {
    asids.fp = fopen(asid_path, "r");
    if (!asids.fp) {
      perror(asid_path);
      exit_status = 1;
      goto done;
    }
    if (lstat(output_file, &dst) == 0 &&
        (fstat(fileno(asids.fp), &src) || (src.st_dev == dst.st_dev && src.st_ino == dst.st_ino))) {
      fprintf(stderr, "ERROR: output must be distinct from the ASID map\n");
      exit_status = 1;
      goto done;
    }
    if (!next_asid(&asids)) {
      exit_status = 1;
      goto done;
    }
  }



  /* We need to look ahead one instruction to determine branch_taken.
   * Strategy: decode current instruction, but defer writing until we
   * know the next IP. */

  input_instr_v2 prev_record = {0};
  bool           has_prev        = false;


  while (1) {
    bool at_limit = max_insns > 0 && stats.total_insns >= max_insns;
    if (at_limit && !prev_record.is_branch) break;

    /* Read raw record header */
    uint32_t header;
    size_t got = reader_read(reader, &header, sizeof(header));
    if (!got && !reader->failed && !ferror(reader->fp)) break;
    if (got != sizeof(header)) {
      fprintf(stderr, "ERROR: truncated or corrupt header at insn #%" PRIu64 "\n",
              stats.total_insns);
      exit_status = 1;
      goto done;
    }

    uint8_t priv = hdr_privilege(header);
    uint8_t isz  = hdr_instr_size(header);
    uint8_t nmem = hdr_num_mem_ops(header);

    if (isz != A64_INSN_SIZE) {
      fprintf(stderr, "ERROR at insn #%" PRIu64 ": invalid AArch64 instr_size=%u\n",
              stats.total_insns, isz);
      exit_status = 1;
      goto done;
    }
    if (hdr_vcpu_id(header) != vcpu_id || (header >> 12)) {
      fprintf(stderr, "ERROR at insn #%" PRIu64 ": invalid vCPU or reserved bits\n",
              stats.total_insns);
      exit_status = 1;
      goto done;
    }

    /* Read IP */
    uint64_t ip;
    if (!reader_read_exact(reader, &ip, 8)) {
      fprintf(stderr, "ERROR: truncated record (IP) at insn #%" PRIu64 "\n",
              stats.total_insns);
      exit_status = 1;
      goto done;
    }

    /* The next IP settles the pending record's direction before -n stops us. */
    if (has_prev) {
      bool transition = (prev_record.privilege != priv) ||
                        (asids.pending && asids.index == stats.total_insns && asids.id != active_asid);
      resolve_branch(&prev_record, ip, true, transition, at_limit, &stats);
      if (!writer_write(writer, &prev_record, sizeof(prev_record))) {
        fprintf(stderr, "ERROR: write failed\n");
        exit_status = 1;
        goto done;
      }
      if (at_limit) goto done;
    }

    /* Read instruction bytes */
    uint8_t insn_bytes[A64_INSN_SIZE];
    if (!reader_read_exact(reader, insn_bytes, isz)) {
      fprintf(stderr, "ERROR: truncated record (bytes) at insn #%" PRIu64 "\n",
              stats.total_insns);
      exit_status = 1;
      goto done;
    }

    /* Read memory operations */
    typedef struct {
      uint64_t addr;
      uint64_t paddr;
      uint8_t  size;
      uint8_t  flags;
      bool     is_write;
      bool     has_value;
      bool     pa_valid;
      bool     pa_is_io;
      uint8_t  value[TRACE_AARCH64_METADATA_OFFSET];
    } RawMemOp;

    RawMemOp mem_ops[MAX_MEM_OPS];

    for (int m = 0; m < nmem; m++) {
      mem_ops[m].paddr    = 0;
      mem_ops[m].pa_valid = false;
      mem_ops[m].pa_is_io = false;

      if (!reader_read_exact(reader, &mem_ops[m].addr, 8)) goto trunc_memop;
      if (file_has_pa &&
          !reader_read_exact(reader, &mem_ops[m].paddr, 8)) goto trunc_memop;
      if (!reader_read_exact(reader, &mem_ops[m].size, 1) ||
          !reader_read_exact(reader, &mem_ops[m].flags, 1)) {
      trunc_memop:
        fprintf(stderr, "ERROR: truncated mem op at insn #%" PRIu64 "\n",
                stats.total_insns);
        exit_status = 1;
        goto done;
      }

      mem_ops[m].is_write  = (mem_ops[m].flags & 0x1) != 0;
      mem_ops[m].has_value = (mem_ops[m].flags & 0x2) != 0;
      mem_ops[m].pa_valid  = (mem_ops[m].flags & 0x4) != 0;
      mem_ops[m].pa_is_io  = (mem_ops[m].flags & 0x8) != 0;

      uint8_t width = mem_ops[m].size;
      if (!width || width > MAX_MEM_VALUE_SIZE || (width & (width - 1)) ||
          (mem_ops[m].flags & ~0xf) || (mem_ops[m].pa_valid && !file_has_pa) ||
          (mem_ops[m].pa_is_io && !mem_ops[m].pa_valid) ||
          (mem_ops[m].has_value && width > value_cap)) {
        fprintf(stderr, "ERROR: invalid mem op size or flags at insn #%" PRIu64 "\n",
                stats.total_insns);
        exit_status = 1;
        goto done;
      }

      if (mem_ops[m].has_value) {
        if (!reader_read_exact(reader, mem_ops[m].value, width)) {
          fprintf(stderr, "ERROR: truncated value at insn #%" PRIu64 "\n",
                  stats.total_insns);
          exit_status = 1;
          goto done;
        }
      }
    }

    /* Build current v2 record */
    input_instr_v2 rec;
    memset(&rec, 0, sizeof(rec));

    rec.ip        = ip;
    rec.privilege = priv;
    rec.reserved[TRACE_RESERVED_FEATURES] =
        TRACE_FEATURE_EXPLICIT_BRANCH_TYPE | TRACE_FEATURE_FLAGS_REGISTER |
        TRACE_FEATURE_AARCH64 | TRACE_FEATURE_AARCH64_METADATA;
    uint8_t *meta = rec.source_memory_value[0] + TRACE_AARCH64_METADATA_OFFSET;
    memcpy(meta + META_OPCODE, insn_bytes, A64_INSN_SIZE);
    if (asids.fp) {
      if (asids.pending && stats.total_insns == asids.index) {
        active_asid = asids.id;
        if (!next_asid(&asids)) {
          exit_status = 1;
          goto done;
        }
      }
      rec.reserved[TRACE_RESERVED_FEATURES] |= TRACE_FEATURE_ASID;
      meta[META_ASID] = (uint8_t)active_asid;
      meta[META_ASID + 1] = (uint8_t)(active_asid >> 8);
    }

    uint64_t instruction_pa;
    if (translate_range(&pages, active_asid, ip, &instruction_pa)) {
      uint8_t *tail = context_tail(&rec);
      tail[0] |= 4;
      memcpy(tail + 8, &instruction_pa, 8);
      ++stats.mapped_fetch;
    }

    decoded_regs_t d = decode_aarch64(insn_bytes, isz);
    if (d.reg_overflow) {
      fprintf(stderr, "ERROR: register operand overflow at insn #%" PRIu64 " (ip=0x%" PRIx64 ")\n",
              stats.total_insns, ip);
      exit_status = 1;
      goto done;
    }
    if (d.ok) {
      /* is_branch is a BOOLEAN in the ChampSim record. The decoders return a
         1-based type code (1..7) in the same field; the type now travels in
         reserved[0] instead, 0-based, so this narrows to 0/1 as the format
         intends. See the reserved[] block below. */
      rec.is_branch  = d.is_branch ? 1 : 0;
      rec.instr_type = d.instr_type;
      write_registers(&rec, &d);
      if (rec.reserved[TRACE_RESERVED_FEATURES] & TRACE_FEATURE_EXTENDED_REGISTERS)
        stats.extended_registers++;
      if (d.is_branch) stats.branch_insns++;
      switch (d.instr_type) { case INSTR_TYPE_FP: stats.type_fp++; break;
                              case INSTR_TYPE_SIMD: stats.type_simd++; break;
                              default: stats.type_int++; }
    } else {
      stats.decode_failures++;
      rec.instr_type = INSTR_TYPE_INT;
    }

    /* --- explicit branch type (reserved[0..2]) ------------------------------
     *
     * ChampSim otherwise INFERS branch type from which registers appear in the
     * record, and that inference is silently wrong whenever the register shape
     * does not match what it expects: a conditional branch that does not read
     * IP falls through to BRANCH_OTHER, and one that reads neither IP nor FLAGS
     * is classified BRANCH_INDIRECT with its direction OVERWRITTEN to "taken".
     * The decoder already knows the answer exactly, so state it.
     *
     * Set on EVERY record, including decode failures (NOT_BRANCH), because the
     * consumer tests the feature bit per record -- a single record with the bit
     * clear silently reverts to inference for that instruction.
     *
     * Note the -1: the decoders use a 1-based code where 0 means "not a
     * branch", while ChampSim's branch_type enum is 0-based with 7 = NOT_BRANCH. */
    rec.reserved[TRACE_RESERVED_BRANCH_TYPE] =
        (d.ok && d.is_branch) ? (uint8_t)(d.is_branch - 1) : CS_BRANCH_NOT_BRANCH;
    rec.reserved[TRACE_RESERVED_TRACER_ID] = TRACER_ID_QEMU_RAW2CHAMPSIM;

    /* Map memory operations to source/destination slots */
    unsigned reads = 0, writes = 0, extras = 0;
    for (int m = 0; m < nmem; m++) {
      const RawMemOp *op = &mem_ops[m];
      const bool write = op->is_write;
      bool valid = op->pa_valid && !op->pa_is_io;
      uint64_t pa = valid ? op->paddr : 0, mapped;
      const unsigned slot = write ? writes++ : reads++;
      if (translate_range(&pages, active_asid, op->addr, &mapped)) {
        if (op->pa_is_io || (valid && mapped != pa)) {
          fprintf(stderr, "ERROR: guest RAM map conflicts with capture at instruction #%" PRIu64 "\n", stats.total_insns);
          exit_status = 1;
          goto done;
        }
        if (!valid) ++stats.mapped_data;
        valid = true;
        pa = mapped;
      }
      const uint64_t left = pages.page_size - (op->addr % pages.page_size);
      if (!op->pa_is_io && left < op->size && op->addr <= UINT64_MAX - left &&
          translate_range(&pages, active_asid, op->addr + left, &mapped)) {
        bool extra = slot >= (write ? NUM_INSTR_DESTINATIONS : NUM_INSTR_SOURCES);
        set_continuation(&rec, extra ? 6 + extras : (write ? 4 : 0) + slot, mapped, pages.page_size);
        ++stats.mapped_crossing;
      }
      if (slot >= (write ? NUM_INSTR_DESTINATIONS : NUM_INSTR_SOURCES)) {
        if (extras == EXTRA_MEMORY_SLOTS) {
          stats.mem_overflow++;
          continue;
        }
        /* Preserve all seven possible raw addresses and widths. Extra
         * descriptors omit values. A width of zero denotes an unused slot. */
        rec.reserved[TRACE_RESERVED_FEATURES] |= TRACE_FEATURE_EXTRA_MEMORY;
        uint8_t *extra = rec.source_memory_value[extras / 2] + TRACE_AARCH64_METADATA_OFFSET +
                         META_EXTRA_MEMORY + EXTRA_MEMORY_SIZE * (extras % 2);
        ++extras;
        memcpy(extra, &op->addr, 8);
        memcpy(extra + 8, &pa, 8);
        extra[16] = op->size;
        extra[17] = (uint8_t)(write | (valid << 1) | (op->pa_is_io << 2));
        stats.extra_mem_ops++;
        continue;
      }
      if (valid) meta[META_PA_VALID + write] |= (uint8_t)(1u << slot);
      if (op->pa_is_io) meta[META_MMIO + write] |= (uint8_t)(1u << slot);
      if (op->has_value) meta[META_VALUE_VALID + write] |= (uint8_t)(1u << slot);
      if (write) {
        rec.destination_memory[slot] = op->addr;
        rec.destination_memory_pa[slot] = pa;
        rec.destination_memory_size[slot] = op->size;
        if (op->has_value) memcpy(rec.destination_memory_value[slot], op->value, op->size);
      } else {
        rec.source_memory[slot] = op->addr;
        rec.source_memory_pa[slot] = pa;
        rec.source_memory_size[slot] = op->size;
        if (op->has_value) memcpy(rec.source_memory_value[slot], op->value, op->size);
      }
    }

    if (nmem) stats.mem_insns++;

    /* Track stats */
    stats.total_insns++;
    if (priv) stats.kernel_insns++;
    else      stats.user_insns++;

    /* Save for next iteration (to determine branch_taken) */
    prev_record     = rec;

    has_prev        = true;

    /* Progress heartbeat. Coarse (every 10M insns) by DEFAULT so long
       chunks show a steady sign of life instead of looking hung; fine
       (every 1M) with -v. Always to stderr — never touches the record
       stream or the stdout summary — and flushed so it appears promptly
       in a redirected log. */
    uint64_t hb_interval = verbose ? 1000000ULL : 10000000ULL;
    if (stats.total_insns > 0 && (stats.total_insns % hb_interval) == 0) {
      fprintf(stderr, "[raw2champsim] %"PRIu64"M insns | "
              "user %.1f%% kern %.1f%% | "
              "branch %.1f%% mem %.1f%% | "
              "decode_fail %"PRIu64" memop_overflow %"PRIu64" | "
              "INT %"PRIu64" FP %"PRIu64" SIMD %"PRIu64"\n",
              stats.total_insns / 1000000,
              100.0 * stats.user_insns / stats.total_insns,
              100.0 * stats.kernel_insns / stats.total_insns,
              100.0 * stats.branch_insns / stats.total_insns,
              100.0 * stats.mem_insns / stats.total_insns,
              stats.decode_failures,
              stats.mem_overflow,
              stats.type_int, stats.type_fp, stats.type_simd);
      fflush(stderr);
    }
  }

  if (has_prev) {
    resolve_branch(&prev_record, 0, false, false, true, &stats);
    if (!writer_write(writer, &prev_record, sizeof(prev_record))) {
      fprintf(stderr, "ERROR: write failed (final)\n");
      exit_status = 1;
    }
  }

done:
  free(pages.ranges);
  if (verbose) fprintf(stderr, "\n");
  /* Validate the whole sidecar, including entries beyond a -n prefix. */
  while (!exit_status && asids.pending)
    if (!next_asid(&asids)) exit_status = 1;
  if (asids.fp) fclose(asids.fp);

  uint64_t emitted = writer->total_written / sizeof(input_instr_v2);
  if (!exit_status && !emitted) {
    fprintf(stderr, "ERROR: no instructions to write\n");
    exit_status = 1;
  }
  if (!exit_status && (!writer_finalize(writer) || fflush(writer->fp) != 0)) {
    fprintf(stderr, "ERROR: failed to finalize compressed output\n");
    exit_status = 1;
  }

  long compressed_size = ftell(writer->fp);
  reader_close(reader);
  if (!writer_close(writer)) {
    perror("closing output");
    exit_status = 1;
  }
  if (!exit_status && rename(temp_path, output_file) != 0) {
    perror(output_file);
    exit_status = 1;
  }
  if (exit_status) {
    unlink(temp_path);
    return 1;
  }

  /* Print statistics */
  printf("=== Conversion Complete ===\n");
  printf("Total instructions:     %" PRIu64 "\n", stats.total_insns);
  printf("  Unresolved branches:  %" PRIu64 "\n", stats.unresolved);
  printf("  Saved targets:        %" PRIu64 "\n", stats.saved_targets);
  printf("  Mapped instructions:  %" PRIu64 "\n", stats.mapped_fetch);
  printf("  Mapped data:          %" PRIu64 "\n", stats.mapped_data);
  printf("  Mapped second pages:  %" PRIu64 "\n", stats.mapped_crossing);
  printf("Written instructions:   %" PRIu64 "\n", emitted);
  printf("  User mode:            %" PRIu64 " (%.1f%%)\n",
         stats.user_insns,
         stats.total_insns ? 100.0 * stats.user_insns / stats.total_insns : 0);
  printf("  Kernel mode:          %" PRIu64 " (%.1f%%)\n",
         stats.kernel_insns,
         stats.total_insns ? 100.0 * stats.kernel_insns / stats.total_insns : 0);
  printf("  Branches:             %" PRIu64 " (%.1f%%)\n",
         stats.branch_insns,
         stats.total_insns ? 100.0 * stats.branch_insns / stats.total_insns : 0);
  printf("  Memory instructions:  %" PRIu64 " (%.1f%%)\n",
         stats.mem_insns,
         stats.total_insns ? 100.0 * stats.mem_insns / stats.total_insns : 0);
  printf("  Decode failures:      %" PRIu64 "\n", stats.decode_failures);
  printf("  Extended registers:   %" PRIu64 "\n", stats.extended_registers);
  printf("  Extra memory ops:     %" PRIu64 "\n", stats.extra_mem_ops);
  printf("  Mem op overflows:     %" PRIu64 "\n", stats.mem_overflow);
  if (stats.mem_overflow)
    fprintf(stderr, "WARNING: dropped %" PRIu64 " memory ops beyond the base and extension slots\n",
            stats.mem_overflow);
  printf("  Type INT:             %" PRIu64 "\n", stats.type_int);
  printf("  Type FP:              %" PRIu64 "\n", stats.type_fp);
  printf("  Type SIMD:            %" PRIu64 "\n", stats.type_simd);
  printf("\n");
  printf("Output size:  %.2f MB (compressed, level %d)\n",
         compressed_size / (1024.0 * 1024.0), compression_level);
  printf("Uncompressed: %.2f MB (%zu bytes/instr x %" PRIu64 " instrs)\n",
         (double)(emitted * sizeof(input_instr_v2)) / (1024.0 * 1024.0),
         sizeof(input_instr_v2), emitted);
  if (compressed_size > 0) {
    double ratio = (double)(emitted * sizeof(input_instr_v2)) / compressed_size;
    printf("Compression ratio: %.1f:1 (%.1f bytes/instr on disk)\n",
           ratio, (double)compressed_size / emitted);
  }

  return exit_status;
}
