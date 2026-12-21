/*
 * champsim_tracer.c — QEMU 9.2 TCG Plugin for ChampSim Trace Generation
 *
 * Captures raw instruction traces with memory values during TCG execution.
 * Output is zstd-compressed per-vCPU trace files.
 * An offline converter transforms the raw trace into ChampSim format.
 *
 * Requires: QEMU >= 9.2, libzstd
 *
 * Build:
 *   gcc -O2 -shared -fPIC \
 *       -I<qemu-src>/include/qemu \
 *       $(pkg-config --cflags glib-2.0) \
 *       -o champsim_tracer.so champsim_tracer.c \
 *       $(pkg-config --libs glib-2.0) -lzstd
 *
 * Usage:
 *   # Immediate tracing (starts on first instruction):
 *   qemu-system-aarch64 -accel tcg \
 *       -plugin ./champsim_tracer.so,outdir=/path,vcpus=0-3,limit=200000000 \
 *       ...
 *
 *   # Deferred tracing (waits for trigger file on host):
 *   qemu-system-aarch64 -accel tcg \
 *       -plugin ./champsim_tracer.so,outdir=/path,vcpus=0-3,limit=200000000,trigger=/path/trace_start \
 *       ...
 *   # Then on the host, when ready: touch /path/trace_start
 *
 *   # Arch override, PA capture, and value capture knobs (v3):
 *   qemu-system-aarch64 -accel tcg \
 *       -plugin ./champsim_tracer.so,outdir=/path,vcpus=0-3,limit=200000000,\
arch=auto,capture_pa=on,values=on \
 *       ...
 *   #   arch=auto|x86_64|aarch64  (default: auto-detect from QEMU target;
 *   #                              explicit value overrides detection)
 *   #   capture_pa=on|off|1|0     (default: on — capture guest physical
 *   #                              addresses via qemu_plugin_get_hwaddr)
 *   #   capture_asid=on|off|1|0   (default: off, AArch64 EL0/EL1 only,
 *   #                              emits .asid maps for raw2champsim)
 *   #   roi=markers|START:STOP    (guest marker instructions or hex PCs)
 *   #   el=0|1|all                (read PSTATE instead of guessing from PC)
 *   #   asid_filter=roi|ID        (decimal ASID or latch at ROI start)
 *   #   values=on|off|1|0         (default: on — capture memory values,
 *   #                              gated at VALUE_API_CAP bytes)
 *
 * Output: <outdir>/trace_vcpu<N>.raw.zst (one per traced vCPU)
 *
 * ======================================================================
 * RAW TRACE FORMAT v3 (inside the zstd stream)
 * ======================================================================
 *
 * File header (16 bytes, written once at start):
 *     magic:      4 bytes  "CSTF" (0x46545343 little-endian)
 *     version:    4 bytes  (3)
 *     vcpu_id:    4 bytes
 *     arch:       1 byte   (0 = x86_64, 1 = aarch64)
 *     flags:      1 byte   (bit0 has_pa, bit1 has_values, bits2-7 reserved=0)
 *     value_cap:  1 byte   (effective value-capture cap in bytes; 0 if
 *                           has_values=0; see VALUE_API_CAP below)
 *     reserved:   1 byte   (0)
 *   Bytes 12-15 are individual uint8_t fields (not a packed u32) — readers
 *   MUST decode them byte-by-byte, not as bitfields of a little-endian u32.
 *
 * Per instruction record (variable length):
 *
 *   [header: 4 bytes, uint32_t]
 *     bits [3:0]   = vcpu_id       (0-15)
 *     bits [4]     = privilege      (0=user, 1=kernel)
 *     bits [8:5]   = instr_size    (1-15 bytes)
 *     bits [11:9]  = num_mem_ops   (0-7)
 *     bits [31:12] = reserved
 *
 *   [instruction pointer: 8 bytes, uint64_t]
 *
 *   [raw instruction bytes: <instr_size> bytes]
 *
 *   [memory ops: repeated <num_mem_ops> times]
 *     address:  8 bytes  (uint64_t, guest virtual address)
 *     paddr:    8 bytes  (uint64_t, guest physical address) — ONLY PRESENT
 *               when the file-header flags.has_pa bit is set. Per-file,
 *               all-or-nothing: when present, it appears in every mem-op
 *               regardless of pa_valid/pa_is_io; failed lookups write 0.
 *     size:     1 byte   (access width: 1,2,4,8,16,32,64)
 *     flags:    1 byte   (bit 0: 0=read 1=write
 *                         bit 1: has_value
 *                         bit 2: pa_valid  (hwaddr lookup succeeded)
 *                         bit 3: pa_is_io  (MMIO: paddr is device-relative,
 *                                           not RAM; only meaningful with
 *                                           has_pa/pa_valid set)
 *                         bits 4-7: reserved, 0)
 *     value:    <size> bytes (only present if has_value is set)
 *               has_value is only ever set when size <= value_cap
 *               (VALUE_API_CAP = 16: qemu_plugin_mem_get_value() tops out
 *               at U128 in QEMU 9.2 and asserts on wider accesses — this
 *               is a hard API limit, not a format limit. The format
 *               ceiling for stored values is MAX_VALUE_SIZE = 64 bytes;
 *               readers should size buffers from the ceiling and validate
 *               against value_cap).
 *               Values are in little-endian byte order.
 *
 * ======================================================================
 */

#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <errno.h>
#include <string.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include <inttypes.h>
#include <unistd.h>
#include <sys/stat.h>
#include <glib.h>
#include <zstd.h>

#include <qemu-plugin.h>

#if QEMU_PLUGIN_VERSION < 4
#error "QEMU 9.2 or newer is required for qemu_plugin_mem_get_value"
#endif

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

/* ================================================================
 * Constants
 * ================================================================ */

#define PLUGIN_NAME "champsim_tracer"
#define TRACE_FORMAT_MAGIC 0x46545343 /* "CSTF" little-endian */
#define TRACE_FORMAT_VER 3 /* v3: arch byte, optional PA, value_cap */

#define MAX_VCPUS 16
#define MAX_INSN_SIZE 15
#define MAX_MEM_OPS 7

/* Format ceiling for stored values: buffers and readers are sized for
 * this. The ChampSim v2 record's value slots are 64 bytes. */
#define MAX_VALUE_SIZE 64

/* Effective value-extraction cap: qemu_plugin_mem_get_value() tops out
 * at U128 in QEMU 9.2 and calling it for a wider access is
 * g_assert_not_reached() (plugins/api.c) — a hard VM abort. NEVER gate
 * extraction on MAX_VALUE_SIZE. Written to the header value_cap byte. */
#define VALUE_API_CAP 16

#define INPUT_BUF_SIZE (16 * 1024 * 1024) /* 16 MB uncompressed buffer */
#define FLUSH_THRESHOLD (INPUT_BUF_SIZE - 8192)

/* #ifndef so tests can compile a deliberately small buffer. */
#ifndef STAGING_BUF_SIZE
#define STAGING_BUF_SIZE 1024
#endif

#define ZSTD_LEVEL 1 /* fast compression */

/* How often to check the trigger file (in instructions across all vCPUs).
 * 10M instructions at ~10 MIPS under TCG ≈ check once per second.
 * The check is a single access() syscall — negligible overhead. */
#define TRIGGER_CHECK_INTERVAL 10000000

/* File-header arch byte */
#define TRACE_ARCH_X86_64  0
#define TRACE_ARCH_AARCH64 1

/* File-header flags byte */
#define FILE_FLAG_HAS_PA     0x1
#define FILE_FLAG_HAS_VALUES 0x2

/* Per-mem-op flags byte */
#define MEMOP_FLAG_WRITE     0x1
#define MEMOP_FLAG_HAS_VALUE 0x2
#define MEMOP_FLAG_PA_VALID  0x4
#define MEMOP_FLAG_PA_IS_IO  0x8

/* Kernel/user split (privilege heuristic), selected by arch at install:
 * both are "top half of the VA space" tests.
 * x86_64: canonical split. aarch64: TTBR0 (user) is the low half for
 * every VA_BITS config (39/48/52), so one threshold covers them all. */
#define KERNEL_ADDR_THRESH_X86_64  0xFFFF800000000000ULL
#define KERNEL_ADDR_THRESH_AARCH64 0xFF00000000000000ULL

/* Compile-time guarantee: the staging buffer holds the format-ceiling
 * worst-case record. Fires if anyone grows MAX_VALUE_SIZE/MAX_MEM_OPS
 * without resizing, or compiles a test buffer too small. */
_Static_assert(STAGING_BUF_SIZE >=
                   4 + 8 + MAX_INSN_SIZE +
                       MAX_MEM_OPS * (8 + 8 + 1 + 1 + MAX_VALUE_SIZE),
               "STAGING_BUF_SIZE cannot hold worst-case v3 record");

#ifndef CSTF_COMMIT_STR
#define CSTF_COMMIT_STR "CSTF_COMMIT=unknown"
#endif

/* ================================================================
 * Header encoding
 * ================================================================ */

static inline uint32_t encode_header(uint8_t vcpu_id, uint8_t privilege,
                                     uint8_t instr_size, uint8_t num_mem_ops)
{
    return ((uint32_t)(vcpu_id & 0xF)) | ((uint32_t)(privilege & 0x1) << 4) | ((uint32_t)(instr_size & 0xF) << 5) | ((uint32_t)(num_mem_ops & 0x7) << 9);
}

/* ================================================================
 * InsnMeta: translation-time metadata passed to exec callback
 * ================================================================ */

typedef struct
{
    uint64_t vaddr;
    uint8_t size;
    uint8_t bytes[MAX_INSN_SIZE];
} InsnMeta;

/* ================================================================
 * MemOpRecord: per memory operand, built at runtime
 * ================================================================ */

typedef struct
{
    uint64_t address;
    uint64_t paddr;   /* v3: guest physical address (0 if !pa_valid) */
    uint8_t size;
    uint8_t flags; /* bit0 write, bit1 has_value, bit2 pa_valid, bit3 pa_is_io */
    uint8_t value[MAX_VALUE_SIZE];
} MemOpRecord;

/* ================================================================
 * Per-vCPU state
 * ================================================================ */

typedef struct
{
    struct qemu_plugin_register *ttbr[2], *tcr, *pstate;
    GByteArray *scratch;
    FILE *fp;
    char *temporary;
    uint16_t previous;
} AsidState;

typedef struct
{
    /* Output file and optional ASID sidecar */
    FILE *outfile;
    AsidState asid;

    /* Uncompressed input buffer (instructions are appended here) */
    uint8_t *inbuf;
    size_t inbuf_pos;

    /* Compressed output buffer (flushed to disk) */
    uint8_t *outbuf;
    size_t outbuf_size;

    /* zstd streaming compressor */
    ZSTD_CCtx *cctx;

    /* Identity */
    uint8_t vcpu_id;

    /* Pending instruction being assembled */
    bool has_pending;
    uint64_t pending_ip;
    uint8_t pending_insn_size;
    uint8_t pending_insn_bytes[MAX_INSN_SIZE];
    uint8_t pending_privilege;

    MemOpRecord pending_mem_ops[MAX_MEM_OPS];
    uint8_t pending_num_mem_ops;

    /* Statistics */
    uint64_t insn_count;
    uint64_t user_insns;
    uint64_t filtered_insns;
    bool roi_started;
    bool roi_ended;
    uint16_t roi_asid;
    uint64_t mem_op_count;
    uint64_t values_captured;
    uint64_t bytes_uncompressed;
    uint64_t bytes_compressed;
    bool active;
    bool limit_reached;
    bool output_failed; /* sticky: never publish this chunk or start another */

    /* Rotation (Task 2) — inert while rotate_interval==0 */
    uint32_t chunk_index;
    uint64_t chunk_insn_count;
    uint64_t chunk_start_insn;
    uint64_t chunk_bytes_at_open;
    uint64_t chunk_raw_at_open;
    uint64_t chunk_mem_at_open;
    uint64_t chunk_values_at_open;
    uint64_t chunk_user_at_open;
    FILE *manifest_fp;

    /* Periodic sampling — inert while sample_len==0 */
    bool     sample_skipping;      /* true = in the gap between windows */
    uint64_t sample_phase_insns;   /* instructions counted in the current phase */
    uint32_t sample_windows_done;  /* completed capture windows */
    bool     sample_finished;      /* sample_count reached; stop this vCPU */
    /* Instructions SEEN post-trigger, captured or skipped. insn_count only
     * counts captured ones, so with sampling the two diverge -- and it is the
     * stream position that says WHERE in the execution a window came from. */
    uint64_t stream_insns;
} VcpuState;

/* ================================================================
 * Global state
 * ================================================================ */

static VcpuState vcpu_state[MAX_VCPUS];
static bool trace_vcpu[MAX_VCPUS];
static uint64_t insn_limit = 0;
static uint64_t rotate_interval = 0;

/* Periodic sampling. Inert while sample_len == 0 (default), which keeps
 * every existing capture byte-identical. */
static uint64_t sample_len = 0;        /* instructions per capture window */
static uint64_t sample_gap = 0;        /* instructions skipped between windows */
static uint32_t sample_count = 0;      /* windows to capture; 0 = unlimited */
static bool sample_clock_user = true;  /* gap/window-start gated on user mode */
static bool profile_mode = false;      /* count only, write nothing */

/* Multi-threaded TCG may execute callbacks for different vCPUs concurrently.
 * Keep counters shared across vCPUs atomic; trace buffers are per-vCPU. */
static _Atomic uint64_t profile_total_insns = 0;
static _Atomic uint64_t profile_user_insns  = 0;

/* One guest-delimited interval per vCPU. The register-only ORR marker
 * writes XZR and has no effect on memory or flags. See champsim_roi.h. */
static enum { ROI_NONE, ROI_MARKERS, ROI_PC } roi_mode = ROI_NONE;
static uint64_t roi_start_pc, roi_stop_pc;
static bool exact_el = false;
static int filter_el = -1;
static int filter_asid = -1;
static bool latch_asid = false;

static bool filtering(void)
{
    return filter_el >= 0 || filter_asid >= 0 || latch_asid;
}

static bool roi_boundary(const InsnMeta *meta, bool start)
{
    if (meta->size != 4)
        return false;
    if (roi_mode == ROI_PC)
        return meta->vaddr == (start ? roi_start_pc : roi_stop_pc);
    uint32_t word;
    memcpy(&word, meta->bytes, sizeof(word));
    /* ORR XZR, XZR, XZR, LSL #42 / #43 */
    return word == (start ? UINT32_C(0xaa1fabff) : UINT32_C(0xaa1fafff));
}

/* Rotation, sampling and context filtering share one manifest format. */
static bool chunking_active(void)
{
    return rotate_interval > 0 || sample_len > 0 || filtering();
}
static char output_dir[4096] = ".";
static qemu_plugin_id_t plugin_id;

/* Trigger mechanism */
static atomic_bool tracing_enabled = true; /* true = immediate start */
static bool use_trigger = false;           /* true = wait for trigger */
static char trigger_file[4096] = "";       /* host-side file path */
static _Atomic uint64_t trigger_skipped_insns = 0; /* instructions skipped before trigger */

/* v3 configuration (resolved once in qemu_plugin_install, before any
 * vCPU callback can fire — lazy init would race multi-threaded TCG) */
static int trace_arch = -1;               /* TRACE_ARCH_*; -1 = unresolved */
static int arch_override = -1;            /* from arch= knob; -1 = auto */
static bool capture_pa = true;            /* capture_pa= knob */
static bool capture_asid = false;         /* capture_asid= knob */
static bool capture_values = true;        /* values= knob */
static uint64_t kernel_addr_thresh = 0;   /* set from trace_arch */
static const char plugin_commit_str[] = CSTF_COMMIT_STR;

/* v3 stats */
static _Atomic uint64_t pa_invalid_count = 0;     /* hwaddr lookup returned NULL */
static _Atomic uint64_t pa_io_count = 0;          /* MMIO accesses */
static _Atomic uint64_t memops_dropped = 0;       /* ops beyond MAX_MEM_OPS */

/* ================================================================
 * Trigger file check
 *
 * Called periodically from insn_exec_cb when tracing is dormant.
 * Checks if the trigger file exists on the host filesystem.
 * When found, enables tracing. Leave host files untouched: each run
 * must select a fresh trigger path and fresh output files.
 * ================================================================ */

static void check_trigger(void)
{
/* Build with -DTRIGGER_DEBUG to trace every poll (timestamp, call number,
 * errno). Compiled out entirely by default.
 *
 * Worth keeping because a trigger that "does not fire" is ambiguous from the
 * outside: the plugin polls only while instructions are retiring, so if the
 * guest finishes its workload before you touch the file, the checks simply
 * STOP and the run ends with "Trigger was never activated" -- identical
 * symptom to a path or permission problem. The timestamps disambiguate:
 * compare the last check's time against when you touched the file. Sizing the
 * guest workload so it is still running is the fix. */
#ifdef TRIGGER_DEBUG
    {
        static int nchk = 0;
        int rc = access(trigger_file, F_OK);
        int e = errno;
        time_t now = time(NULL);
        struct tm tmv;
        char ts[32];
        localtime_r(&now, &tmv);
        strftime(ts, sizeof(ts), "%H:%M:%S", &tmv);
        fprintf(stderr, "[trigger-dbg] %s check #%d access('%s') = %d errno=%d (%s)\n",
                ts, ++nchk, trigger_file, rc, e, strerror(e));
    }
#endif
    if (access(trigger_file, F_OK) == 0 && !atomic_exchange(&tracing_enabled, true))
    {
        fprintf(stderr, "\n[%s] >>> TRIGGER DETECTED: %s <<<\n",
                PLUGIN_NAME, trigger_file);
        fprintf(stderr, "[%s] Tracing is now ENABLED "
                        "(skipped %" PRIu64 " instructions during dormant phase)\n",
                PLUGIN_NAME, trigger_skipped_insns);
    }
}

/* ================================================================
 * Compressed buffer flush
 * ================================================================ */

static void output_error(VcpuState *vs, const char *operation, const char *reason)
{
    vs->output_failed = true;
    fprintf(stderr, "[%s] ERROR: vCPU %u chunk %u: %s: %s; stopping capture for this vCPU\n",
            PLUGIN_NAME, vs->vcpu_id, vs->chunk_index, operation, reason);
}

static bool write_compressed(VcpuState *vs, size_t len)
{
    if (len && (fwrite(vs->outbuf, 1, len, vs->outfile) != len || ferror(vs->outfile)))
    {
        output_error(vs, "writing trace", strerror(errno));
        return false;
    }
    vs->bytes_compressed += len;
    return true;
}

static void flush_buffer(VcpuState *vs)
{
    if (vs->output_failed || vs->inbuf_pos == 0 || !vs->outfile)
    {
        return;
    }

    ZSTD_inBuffer input = {
        .src = vs->inbuf,
        .size = vs->inbuf_pos,
        .pos = 0};

    while (input.pos < input.size)
    {
        ZSTD_outBuffer output = {
            .dst = vs->outbuf,
            .size = vs->outbuf_size,
            .pos = 0};

        size_t ret = ZSTD_compressStream2(vs->cctx, &output, &input,
                                          ZSTD_e_continue);
        if (ZSTD_isError(ret))
        {
            output_error(vs, "ZSTD compression", ZSTD_getErrorName(ret));
            return;
        }

        if (!write_compressed(vs, output.pos))
            return;
    }

    vs->bytes_uncompressed += vs->inbuf_pos;
    vs->inbuf_pos = 0;
}

static void flush_final(VcpuState *vs)
{
    if (!vs->outfile || !vs->cctx)
    {
        return;
    }

    flush_buffer(vs);
    if (vs->output_failed)
        return;

    ZSTD_inBuffer input = {.src = NULL, .size = 0, .pos = 0};
    size_t ret;
    do
    {
        ZSTD_outBuffer output = {
            .dst = vs->outbuf,
            .size = vs->outbuf_size,
            .pos = 0};

        ret = ZSTD_compressStream2(vs->cctx, &output, &input, ZSTD_e_end);
        if (ZSTD_isError(ret))
        {
            output_error(vs, "ZSTD finalization", ZSTD_getErrorName(ret));
            return;
        }

        if (!write_compressed(vs, output.pos))
            return;
    } while (ret > 0);
}

static inline void buffer_append(VcpuState *vs, const void *data, size_t len)
{
    if (vs->inbuf_pos + len > FLUSH_THRESHOLD)
    {
        flush_buffer(vs);
        if (vs->output_failed)
            return;
    }
    memcpy(vs->inbuf + vs->inbuf_pos, data, len);
    vs->inbuf_pos += len;
}

/* ================================================================
 * Finalize a pending instruction
 * ================================================================ */

static void finalize_pending_insn(VcpuState *vs)
{
    if (!vs->has_pending)
    {
        return;
    }

    uint32_t header = encode_header(
        vs->vcpu_id,
        vs->pending_privilege,
        vs->pending_insn_size,
        vs->pending_num_mem_ops);

    uint8_t staging[STAGING_BUF_SIZE];
    size_t pos = 0;

    memcpy(staging + pos, &header, 4);
    pos += 4;

    memcpy(staging + pos, &vs->pending_ip, 8);
    pos += 8;

    memcpy(staging + pos, vs->pending_insn_bytes, vs->pending_insn_size);
    pos += vs->pending_insn_size;

    for (int i = 0; i < vs->pending_num_mem_ops; i++)
    {
        MemOpRecord *mop = &vs->pending_mem_ops[i];

        memcpy(staging + pos, &mop->address, 8);
        pos += 8;

        if (capture_pa)
        {
            memcpy(staging + pos, &mop->paddr, 8);
            pos += 8;
        }

        staging[pos++] = mop->size;
        staging[pos++] = mop->flags;

        if (mop->flags & MEMOP_FLAG_HAS_VALUE)
        {
            uint8_t value_bytes = (mop->size <= MAX_VALUE_SIZE)
                                      ? mop->size
                                      : MAX_VALUE_SIZE;
            memcpy(staging + pos, mop->value, value_bytes);
            pos += value_bytes;
            vs->values_captured++;
        }
    }

    buffer_append(vs, staging, pos);
    vs->has_pending = false;
    if (vs->output_failed)
        return;

    vs->insn_count++;
    vs->user_insns += !vs->pending_privilege;
    vs->chunk_insn_count++;
    vs->mem_op_count += vs->pending_num_mem_ops;
}

/* ================================================================
 * Extract memory value from QEMU 9.x API
 * ================================================================ */

static inline void extract_mem_value(qemu_plugin_meminfo_t meminfo,
                                     MemOpRecord *mop)
{
    qemu_plugin_mem_value val = qemu_plugin_mem_get_value(meminfo);

    switch (val.type)
    {
    case QEMU_PLUGIN_MEM_VALUE_U8:
        mop->value[0] = val.data.u8;
        mop->flags |= 0x2;
        break;

    case QEMU_PLUGIN_MEM_VALUE_U16:
    {
        uint16_t v = val.data.u16;
        memcpy(mop->value, &v, 2);
        mop->flags |= 0x2;
        break;
    }

    case QEMU_PLUGIN_MEM_VALUE_U32:
    {
        uint32_t v = val.data.u32;
        memcpy(mop->value, &v, 4);
        mop->flags |= 0x2;
        break;
    }

    case QEMU_PLUGIN_MEM_VALUE_U64:
    {
        uint64_t v = val.data.u64;
        memcpy(mop->value, &v, 8);
        mop->flags |= 0x2;
        break;
    }

    case QEMU_PLUGIN_MEM_VALUE_U128:
    {
        uint64_t lo = val.data.u128.low;
        uint64_t hi = val.data.u128.high;
        memcpy(mop->value, &lo, 8);
        memcpy(mop->value + 8, &hi, 8);
        mop->flags |= 0x2;
        break;
    }

    default:
        break;
    }
}

/* ================================================================
 * Chunk lifecycle: open_chunk / close_chunk
 *
 * Factored from the per-vCPU install loop and plugin_atexit so that
 * (Task 2) online rotation can reuse them. With rotate_interval==0 and
 * manifest_fp==NULL these behave exactly as the original inline code:
 * one chunk per vCPU named trace_vcpu<V>.raw.zst, no manifest.
 * ================================================================ */

static void chunk_path(const VcpuState *vs, char *path, size_t size, const char *suffix)
{
    if (chunking_active())
        snprintf(path, size, "%s/trace_vcpu%u_c%05u.%s", output_dir,
                 vs->vcpu_id, vs->chunk_index, suffix);
    else
        snprintf(path, size, "%s/trace_vcpu%u.%s", output_dir, vs->vcpu_id, suffix);
}

/* Discover handles on the owning vCPU. Register names in the AArch64
 * system-register feature are uppercase on QEMU 10.0.13. */
static void asid_vcpu_init(qemu_plugin_id_t id, unsigned int index)
{
    if (index >= MAX_VCPUS || !trace_vcpu[index])
        return;
    VcpuState *vs = &vcpu_state[index];
    AsidState *a = &vs->asid;
    GArray *regs = qemu_plugin_get_registers();
    a->ttbr[0] = a->ttbr[1] = a->tcr = a->pstate = NULL;
    for (guint i = 0; i < regs->len; ++i)
    {
        qemu_plugin_reg_descriptor reg = g_array_index(regs, qemu_plugin_reg_descriptor, i);
        if (!g_ascii_strcasecmp(reg.name, "ttbr0_el1")) a->ttbr[0] = reg.handle;
        else if (!g_ascii_strcasecmp(reg.name, "ttbr1_el1")) a->ttbr[1] = reg.handle;
        else if (!g_ascii_strcasecmp(reg.name, "tcr_el1")) a->tcr = reg.handle;
        else if (!g_ascii_strcasecmp(reg.name, "cpsr")) a->pstate = reg.handle;
    }
    g_array_free(regs, TRUE);
    if (!a->pstate)
        output_error(vs, "reading the exception level", "QEMU must expose CPSR");
    else if (capture_asid && (!a->ttbr[0] || !a->ttbr[1] || !a->tcr))
        output_error(vs, "capturing ASID", "QEMU must expose TTBR0_EL1, TTBR1_EL1, TCR_EL1 and CPSR");
    if (!a->scratch)
        a->scratch = g_byte_array_sized_new(8);
}

static bool read_asid_register(AsidState *a, struct qemu_plugin_register *reg,
                               void *dest, int size)
{
    g_byte_array_set_size(a->scratch, 0);
    if (qemu_plugin_read_register(reg, a->scratch) != size || a->scratch->len != (guint)size)
        return false;
    memcpy(dest, a->scratch->data, size);
    return true;
}

/* Read once per instruction even when both filtering and exporting ASIDs.
 * An MSR changes the next instruction's context. */
static bool read_context(VcpuState *vs, uint8_t *el, uint16_t *asid)
{
    AsidState *a = &vs->asid;
    uint32_t pstate;
    uint64_t tcr, ttbr;
    if (!a->scratch || !read_asid_register(a, a->pstate, &pstate, sizeof(pstate)))
    {
        output_error(vs, "reading the exception level", "cannot read AArch64 PSTATE");
        return false;
    }
    if (pstate & 0x18) /* nRW or EL[1]: AArch32, EL2 or EL3 */
    {
        output_error(vs, "reading the exception level", "requires AArch64 EL0/EL1 execution");
        return false;
    }
    if (exact_el)
        *el = (pstate >> 2) & 1;
    if (!capture_asid)
        return true;
    if (!read_asid_register(a, a->tcr, &tcr, sizeof(tcr)) ||
        !read_asid_register(a, a->ttbr[(tcr >> 22) & 1], &ttbr, sizeof(ttbr)))
    {
        output_error(vs, "capturing ASID", "cannot read AArch64 register state");
        return false;
    }

    /* TCR_EL1.A1 selects the TTBR above. AS selects 8 or 16 bits. */
    *asid = (uint16_t)(ttbr >> 48);
    if (!(tcr & (UINT64_C(1) << 36)))
        *asid &= 0xff;
    return true;
}

/* chunk_insn_count is the zero-based index of the incoming instruction. */
static bool record_asid(VcpuState *vs, uint16_t asid)
{
    AsidState *a = &vs->asid;
    if (vs->chunk_insn_count && asid == a->previous)
        return true;

    if (!a->fp)
    {
        char path[4200];
        chunk_path(vs, path, sizeof(path), "asid");
        a->temporary = g_strdup_printf("%s.tmp.XXXXXX", path);
        int fd = g_mkstemp(a->temporary);
        if (fd < 0 || !(a->fp = fdopen(fd, "w")))
        {
            output_error(vs, "creating ASID map", strerror(errno));
            if (fd >= 0)
            {
                close(fd);
                unlink(a->temporary);
            }
            g_clear_pointer(&a->temporary, g_free);
            return false;
        }
    }
    if (fprintf(a->fp, "%" PRIu64 " %u\n", vs->chunk_insn_count, (unsigned)asid) < 0 ||
        ferror(a->fp))
    {
        output_error(vs, "writing ASID map", strerror(errno));
        return false;
    }
    a->previous = asid;
    return true;
}

static void close_asid_map(VcpuState *vs)
{
    AsidState *a = &vs->asid;
    if (!a->fp)
        return;
    if (fclose(a->fp) != 0)
        output_error(vs, "closing ASID map", strerror(errno));
    a->fp = NULL;
    char path[4200];
    chunk_path(vs, path, sizeof(path), "asid");
    /* Publish a complete map only, without replacing an existing file. */
    if (!vs->output_failed && link(a->temporary, path) != 0)
        output_error(vs, "publishing ASID map", strerror(errno));
    if (unlink(a->temporary) != 0)
        output_error(vs, "removing temporary ASID map", strerror(errno));
    g_clear_pointer(&a->temporary, g_free);
}

static bool open_chunk(VcpuState *vs)
{
    char filepath[4200];
    if (capture_asid)
    {
        struct stat st;
        chunk_path(vs, filepath, sizeof(filepath), "asid");
        if (lstat(filepath, &st) == 0 || errno != ENOENT)
        {
            output_error(vs, "ASID map requires a fresh path", filepath);
            return false;
        }
    }
    /* Fresh compressed stream for this chunk. */
    vs->inbuf_pos = 0;

    vs->cctx = ZSTD_createCCtx();
    if (!vs->cctx)
    {
        fprintf(stderr, "[%s] ERROR: ZSTD_createCCtx failed (vcpu %u)\n",
                PLUGIN_NAME, vs->vcpu_id);
        return false;
    }
    ZSTD_CCtx_setParameter(vs->cctx, ZSTD_c_compressionLevel, ZSTD_LEVEL);
    ZSTD_CCtx_setParameter(vs->cctx, ZSTD_c_checksumFlag, 1);

    /* Filename: plain when not chunking, _c<KKKKK> when rotating OR sampling. */
    chunk_path(vs, filepath, sizeof(filepath), "raw.zst");
    vs->outfile = fopen(filepath, "wbx");
    if (!vs->outfile)
    {
        fprintf(stderr, "[%s] ERROR: cannot create %s: %s\n", PLUGIN_NAME, filepath, strerror(errno));
        ZSTD_freeCCtx(vs->cctx);
        vs->cctx = NULL;
        return false;
    }

    /* Per-chunk bookkeeping (open_chunk is the single owner). */
    vs->chunk_insn_count    = 0;
    /* With sampling or filters, insn_count (captured) is not the position in the
     * execution stream. stream_insns has already been incremented for the
     * instruction that is about to become this chunk's first record, so step
     * back one to name it. At install time stream_insns is 0 and chunk 0
     * legitimately starts at 0. */
    vs->chunk_start_insn    = (sample_len > 0 || filtering())
                                  ? (vs->stream_insns ? vs->stream_insns - 1 : 0)
                                  : vs->insn_count;
    vs->chunk_bytes_at_open = vs->bytes_compressed;
    vs->chunk_raw_at_open = vs->bytes_uncompressed;
    vs->chunk_mem_at_open = vs->mem_op_count;
    vs->chunk_values_at_open = vs->values_captured;
    vs->chunk_user_at_open = vs->user_insns;

    /* Write the 16-byte v3 header into the zstd stream. */
    uint32_t magic = TRACE_FORMAT_MAGIC;
    uint32_t version = TRACE_FORMAT_VER;
    uint32_t vid = vs->vcpu_id;
    uint8_t hdr_tail[4];
    hdr_tail[0] = (uint8_t)trace_arch;
    hdr_tail[1] = (capture_pa ? FILE_FLAG_HAS_PA : 0) |
                  (capture_values ? FILE_FLAG_HAS_VALUES : 0);
    hdr_tail[2] = capture_values ? VALUE_API_CAP : 0;
    hdr_tail[3] = 0;

    buffer_append(vs, &magic, 4);
    buffer_append(vs, &version, 4);
    buffer_append(vs, &vid, 4);
    buffer_append(vs, hdr_tail, 4);

    return true;
}

static void close_chunk(VcpuState *vs)
{
    /* A previous gap or ROI boundary may already have closed this chunk. */
    if (!vs->outfile)
        return;

    finalize_pending_insn(vs);   /* flush any pending insn into this chunk */
    flush_final(vs);             /* drain input buffer + end the zstd frame */

    if (fclose(vs->outfile) != 0)
        output_error(vs, "closing trace", strerror(errno));
    vs->outfile = NULL;
    close_asid_map(vs);
    if (vs->cctx)
    {
        ZSTD_freeCCtx(vs->cctx);
        vs->cctx = NULL;
    }

    /* Suppress empty manifest entries when no instructions were captured. */
    if (!vs->output_failed && vs->manifest_fp && vs->chunk_insn_count > 0)
    {
        uint64_t comp = vs->bytes_compressed - vs->chunk_bytes_at_open;
        off_t before = ftello(vs->manifest_fp);
        if (before < 0 ||
            fprintf(vs->manifest_fp,
                    "%u trace_vcpu%u_c%05u.raw.zst %" PRIu64 " %" PRIu64
                    " %" PRIu64 "\n",
                    vs->chunk_index, vs->vcpu_id, vs->chunk_index,
                    vs->chunk_start_insn, vs->chunk_insn_count, comp) < 0 ||
            fflush(vs->manifest_fp) != 0 || ferror(vs->manifest_fp))
        {
            output_error(vs, "writing manifest", strerror(errno));
            /* Manifest is unbuffered, so closing it cannot replay a partial row. */
            if (before >= 0 && ftruncate(fileno(vs->manifest_fp), before) != 0)
                output_error(vs, "removing partial manifest row", strerror(errno));
        }
    }
    /* Summarize only completed chunks, even after a late stdio error. */
    if (vs->output_failed)
    {
        vs->insn_count -= vs->chunk_insn_count;
        vs->bytes_compressed = vs->chunk_bytes_at_open;
        vs->bytes_uncompressed = vs->chunk_raw_at_open;
        vs->mem_op_count = vs->chunk_mem_at_open;
        vs->values_captured = vs->chunk_values_at_open;
        vs->user_insns = vs->chunk_user_at_open;
    }
    vs->chunk_insn_count = 0;
}

/* ================================================================
 * Plugin callbacks
 * ================================================================ */

/* Invoked after committing the previous instruction and its memory events.
 * Each gap closes the stream. Starting a new file on the next match keeps
 * raw2champsim from inferring a branch target across discarded execution. */
static bool in_scope(VcpuState *vs, const InsnMeta *meta, uint8_t el, uint16_t asid)
{
    /* User code can delimit a kernel-only capture. The EL selector
     * applies to the contents, while ASID also scopes both markers. */
    const bool same_asid = (filter_asid < 0 || filter_asid == asid) &&
                           (!latch_asid || !vs->roi_started || vs->roi_asid == asid);
    if (roi_mode != ROI_NONE && !vs->roi_started)
    {
        /* Only a start boundary can reach this point while waiting. */
        if (!same_asid)
            return false;
        vs->roi_started = true;
        vs->roi_asid = asid;
        vs->stream_insns = 0;
        return false;
    }
    if (same_asid && roi_mode != ROI_NONE && roi_boundary(meta, false))
    {
        close_chunk(vs);
        vs->roi_ended = !vs->output_failed;
        return false;
    }
    if (!same_asid || (filter_el >= 0 && filter_el != el))
    {
        vs->filtered_insns++;
        if (vs->outfile)
        {
            close_chunk(vs);
            vs->chunk_index++;
        }
        return false;
    }
    return true;
}

static void insn_exec_cb(unsigned int vcpu_index, void *userdata)
{
    if (vcpu_index >= MAX_VCPUS || !trace_vcpu[vcpu_index])
    {
        return;
    }

    /*
     * Trigger check: when tracing is dormant, we just count instructions
     * and periodically check for the trigger file. No recording, no
     * buffering, no I/O — just an integer increment and an occasional
     * access() syscall. Overhead is negligible.
     */
    if (!tracing_enabled)
    {
        if (++trigger_skipped_insns % TRIGGER_CHECK_INTERVAL == 0)
        {
            check_trigger();
        }
        return;
    }

    /* Profile mode: count only. Returning here means no VcpuState is touched,
     * no chunk is opened, and no file is created -- so a profile pass costs the
     * same as the dormant phase and leaves no artifacts to clean up. */
    if (profile_mode)
    {
        InsnMeta *m = (InsnMeta *)userdata;
        profile_total_insns++;
        if (m->vaddr < kernel_addr_thresh)
        {
            profile_user_insns++;
        }
        return;
    }

    VcpuState *vs = &vcpu_state[vcpu_index];

    if (vs->limit_reached || vs->output_failed || vs->roi_ended)
    {
        return;
    }

    InsnMeta *meta = (InsnMeta *)userdata;
    if (roi_mode != ROI_NONE && !vs->roi_started && !roi_boundary(meta, true))
        return;

    vs->stream_insns++;

    /* ---- Periodic sampling: the SKIP phase -----------------------------
     *
     * Placed before finalize_pending_insn() so a skipped instruction costs one
     * counter increment and nothing else -- the same price as the dormant
     * phase. */
    if (sample_len > 0)
    {
        if (vs->sample_finished)
        {
            return;
        }

        if (vs->sample_skipping)
        {
            InsnMeta *m = (InsnMeta *)userdata;
            bool is_user = (m->vaddr < kernel_addr_thresh);

            /* Flush the last captured instruction once, on entry to the gap.
             * finalize_pending_insn() is what clears has_pending, and mem_cb()
             * gates on that flag -- without this, the memory operands of
             * SKIPPED instructions would attach themselves to the last
             * CAPTURED instruction. Idempotent once has_pending is false. */
            finalize_pending_insn(vs);

            /* Compare BEFORE incrementing. Incrementing first would make the
             * instruction that satisfies the gap also the one that is recorded,
             * so only sample_gap-1 instructions would actually be skipped. */
            if (vs->sample_phase_insns < sample_gap)
            {
                if (!sample_clock_user || is_user)
                {
                    vs->sample_phase_insns++;
                }
                return;                   /* this instruction is skipped */
            }
            /* Gap complete. With the user clock the next window must BEGIN on a
             * user-mode instruction, so a TCG idle stretch never starts one. */
            if (sample_clock_user && !is_user)
            {
                return;
            }

            vs->sample_skipping    = false;
            vs->sample_phase_insns = 0;
            vs->chunk_index++;
            if (!open_chunk(vs))
            {
                vs->chunk_insn_count = 0;
                vs->limit_reached    = true;
                return;
            }
            /* Fall through: record THIS instruction as the window's first. */
        }
    }

    finalize_pending_insn(vs);
    if (vs->output_failed)
        return;

    /* ---- Periodic sampling: the WINDOW BOUNDARY ------------------------
     *
     * Window length always counts EVERY instruction, so a window is exactly
     * sample_len records regardless of sample_clock.
     *
     * This must NOT simply return. Each callback finalizes the PREVIOUS
     * instruction and stores the CURRENT one as pending at the end of the
     * function, so returning here would leave the current instruction neither
     * recorded nor counted toward the gap -- one instruction silently dropped
     * per boundary, and sample_gap=0 would no longer reproduce rotate=.
     * Instead the boundary accounts for the current instruction explicitly. */
    if (sample_len > 0 && !vs->sample_skipping && vs->chunk_insn_count >= sample_len)
    {
        close_chunk(vs);
        if (vs->output_failed)
            return;
        vs->sample_windows_done++;
        vs->sample_phase_insns = 0;

        if (sample_count > 0 && vs->sample_windows_done >= sample_count)
        {
            vs->sample_finished = true;
            vs->limit_reached   = true;   /* reuse existing stop/flush machinery */
            return;
        }

        vs->sample_skipping = true;

        InsnMeta *mb   = (InsnMeta *)userdata;
        bool      is_u = (mb->vaddr < kernel_addr_thresh);
        if (vs->sample_phase_insns < sample_gap)
        {
            if (!sample_clock_user || is_u)
            {
                vs->sample_phase_insns++;
            }
            return;                       /* consumed by the gap */
        }
        if (sample_clock_user && !is_u)
        {
            return;                       /* wait for a user-mode instruction */
        }

        /* Gap already satisfied (the sample_gap==0 case): reopen immediately
         * and fall through, so this instruction lands in the next window --
         * exactly what rotate= does at a chunk boundary. */
        vs->sample_skipping    = false;
        vs->sample_phase_insns = 0;
        vs->chunk_index++;
        if (!open_chunk(vs))
        {
            vs->chunk_insn_count = 0;
            vs->limit_reached    = true;
            return;
        }
    }

    uint8_t privilege = (meta->vaddr >= kernel_addr_thresh);
    uint16_t asid = 0;
    if (insn_limit > 0 && vs->insn_count >= insn_limit)
    {
        vs->limit_reached = true;
        /* A stop immediately after the final retained record is an exact fit. */
        if (roi_mode != ROI_NONE && roi_boundary(meta, false) &&
            read_context(vs, &privilege, &asid))
            in_scope(vs, meta, privilege, asid);
        close_chunk(vs);
        return;
    }

    if ((exact_el || capture_asid) && !read_context(vs, &privilege, &asid))
        return;
    if (exact_el && !in_scope(vs, meta, privilege, asid))
        return;

    if (rotate_interval > 0 && vs->chunk_insn_count >= rotate_interval)
    {
        close_chunk(vs);
        if (vs->output_failed)
            return;
        vs->chunk_index++;
    }

    /* Open lazily on the first retained instruction after a marker or gap. */
    if (!vs->outfile && !open_chunk(vs))
    {
        vs->output_failed = true;
        return;
    }
    if (capture_asid && !record_asid(vs, asid))
        return;

    vs->has_pending = true;
    vs->pending_ip = meta->vaddr;
    vs->pending_insn_size = meta->size;
    memcpy(vs->pending_insn_bytes, meta->bytes, meta->size);
    vs->pending_privilege = privilege;
    vs->pending_num_mem_ops = 0;
}

static void mem_cb(unsigned int vcpu_index, qemu_plugin_meminfo_t meminfo,
                   uint64_t vaddr, void *userdata)
{
    if (vcpu_index >= MAX_VCPUS || !trace_vcpu[vcpu_index])
    {
        return;
    }

    /* Skip memory recording when tracing is dormant */
    if (!tracing_enabled)
    {
        return;
    }

    VcpuState *vs = &vcpu_state[vcpu_index];

    if (vs->limit_reached || vs->output_failed || !vs->has_pending)
    {
        return;
    }

    if (vs->pending_num_mem_ops >= MAX_MEM_OPS)
    {
        memops_dropped++;
        return;
    }

    int idx = vs->pending_num_mem_ops;
    MemOpRecord *mop = &vs->pending_mem_ops[idx];

    mop->address = vaddr;
    mop->paddr = 0;
    mop->size = 1 << qemu_plugin_mem_size_shift(meminfo);
    mop->flags = qemu_plugin_mem_is_store(meminfo) ? MEMOP_FLAG_WRITE : 0x0;

    if (capture_pa)
    {
        /* hwaddr pointer is only valid inside this callback */
        struct qemu_plugin_hwaddr *hw = qemu_plugin_get_hwaddr(meminfo, vaddr);
        if (hw)
        {
            mop->paddr = qemu_plugin_hwaddr_phys_addr(hw);
            mop->flags |= MEMOP_FLAG_PA_VALID;
            if (qemu_plugin_hwaddr_is_io(hw))
            {
                mop->flags |= MEMOP_FLAG_PA_IS_IO;
                pa_io_count++;
            }
        }
        else
        {
            pa_invalid_count++;
        }
    }

    /* Gate on VALUE_API_CAP, NOT MAX_VALUE_SIZE: a wider
     * qemu_plugin_mem_get_value() call aborts the VM (see constants). */
    if (capture_values && mop->size <= VALUE_API_CAP)
    {
        memset(mop->value, 0, mop->size);
        extract_mem_value(meminfo, mop);
    }

    vs->pending_num_mem_ops++;
}

/* ================================================================
 * Translation block callback
 * ================================================================ */

/* QEMU keeps callback userdata alive for the lifetime of the translated TBs.
 * Parallel translations append one allocation per TB. A global TB flush
 * invalidates their callbacks, so the preceding generation can be released. */
static GMutex meta_lock;
static GSList *tb_metadata;

static void free_tb_metadata(qemu_plugin_id_t id)
{
    g_mutex_lock(&meta_lock);
    GSList *old = tb_metadata;
    tb_metadata = NULL;
    g_mutex_unlock(&meta_lock);
    g_slist_free_full(old, g_free);
}

static void tb_trans_cb(qemu_plugin_id_t id, struct qemu_plugin_tb *tb)
{
    size_t n_insns = qemu_plugin_tb_n_insns(tb);
    InsnMeta *block = g_new(InsnMeta, n_insns);

    for (size_t i = 0; i < n_insns; i++)
    {
        struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb, i);

        InsnMeta *meta = &block[i];
        meta->vaddr = qemu_plugin_insn_vaddr(insn);
        meta->size = qemu_plugin_insn_size(insn);

        if (meta->size > MAX_INSN_SIZE)
        {
            meta->size = MAX_INSN_SIZE;
        }

        qemu_plugin_insn_data(insn, meta->bytes, meta->size);

        qemu_plugin_register_vcpu_insn_exec_cb(
            insn, insn_exec_cb, (capture_asid || exact_el) ? QEMU_PLUGIN_CB_R_REGS : QEMU_PLUGIN_CB_NO_REGS, meta);

        qemu_plugin_register_vcpu_mem_cb(
            insn, mem_cb, QEMU_PLUGIN_CB_NO_REGS, QEMU_PLUGIN_MEM_RW, NULL);
    }
    g_mutex_lock(&meta_lock);
    tb_metadata = g_slist_prepend(tb_metadata, block);
    g_mutex_unlock(&meta_lock);
}

/* ================================================================
 * Argument parsing
 * ================================================================ */

static void parse_vcpus(const char *str)
{
    memset(trace_vcpu, 0, sizeof(trace_vcpu));

    char *s = g_strdup(str);
    char *saveptr = NULL;
    char *token = strtok_r(s, ",", &saveptr);

    while (token)
    {
        char *dash = strchr(token, '-');
        if (dash)
        {
            *dash = '\0';
            int start = atoi(token);
            int end = atoi(dash + 1);
            for (int i = start; i <= end && i < MAX_VCPUS; i++)
            {
                if (i >= 0)
                    trace_vcpu[i] = true;
            }
        }
        else
        {
            int id = atoi(token);
            if (id >= 0 && id < MAX_VCPUS)
                trace_vcpu[id] = true;
        }
        token = strtok_r(NULL, ",", &saveptr);
    }

    g_free(s);
}

static bool parse_onoff(const char *val, bool *out)
{
    if (!strcmp(val, "on") || !strcmp(val, "1"))  { *out = true;  return true; }
    if (!strcmp(val, "off") || !strcmp(val, "0")) { *out = false; return true; }
    return false;
}

static bool parse_roi(const char *value)
{
    if (strcmp(value, "markers") == 0)
    {
        roi_mode = ROI_MARKERS;
        return true;
    }

    char *end;
    errno = 0;
    if (!g_ascii_isxdigit(*value))
        return false;
    roi_start_pc = g_ascii_strtoull(value, &end, 16);
    if (errno || *end != ':' || !g_ascii_isxdigit(end[1]))
        return false;
    roi_stop_pc = g_ascii_strtoull(end + 1, &end, 16);
    if (errno || *end || roi_start_pc == roi_stop_pc || ((roi_start_pc | roi_stop_pc) & 3))
        return false;
    roi_mode = ROI_PC;
    return true;
}

static bool parse_args(int argc, char **argv)
{
    parse_vcpus("0-3");

    for (int i = 0; i < argc; i++)
    {
        char *arg = argv[i];

        if (g_str_has_prefix(arg, "outdir="))
        {
            if (!arg[7] || g_strlcpy(output_dir, arg + 7, sizeof(output_dir)) >= sizeof(output_dir))
            {
                fprintf(stderr, "[%s] Invalid or overlong outdir\n", PLUGIN_NAME);
                return false;
            }
        }
        else if (g_str_has_prefix(arg, "vcpus="))
        {
            parse_vcpus(arg + 6);
        }
        else if (g_str_has_prefix(arg, "limit="))
        {
            insn_limit = strtoull(arg + 6, NULL, 10);
        }
        else if (g_str_has_prefix(arg, "trigger="))
        {
            if (!arg[8] || g_strlcpy(trigger_file, arg + 8, sizeof(trigger_file)) >= sizeof(trigger_file))
            {
                fprintf(stderr, "[%s] Invalid or overlong trigger path\n", PLUGIN_NAME);
                return false;
            }
            use_trigger = true;
            tracing_enabled = false; /* start dormant */
        }
        else if (g_str_has_prefix(arg, "arch="))
        {
            const char *v = arg + 5;
            if (!strcmp(v, "auto"))          arch_override = -1;
            else if (!strcmp(v, "x86_64"))   arch_override = TRACE_ARCH_X86_64;
            else if (!strcmp(v, "aarch64"))  arch_override = TRACE_ARCH_AARCH64;
            else
            {
                fprintf(stderr, "[%s] arch= must be auto|x86_64|aarch64\n",
                        PLUGIN_NAME);
                return false;
            }
        }
        else if (g_str_has_prefix(arg, "capture_pa="))
        {
            if (!parse_onoff(arg + 11, &capture_pa))
            {
                fprintf(stderr, "[%s] capture_pa= must be on|off|1|0\n",
                        PLUGIN_NAME);
                return false;
            }
        }
        else if (g_str_has_prefix(arg, "capture_asid="))
        {
            if (!parse_onoff(arg + 13, &capture_asid))
            {
                fprintf(stderr, "[%s] capture_asid= must be on|off|1|0\n", PLUGIN_NAME);
                return false;
            }
        }
        else if (g_str_has_prefix(arg, "roi="))
        {
            if (roi_mode != ROI_NONE || !parse_roi(arg + 4))
            {
                fprintf(stderr, "[%s] roi= expects markers or two distinct aligned hex PCs START:STOP\n", PLUGIN_NAME);
                return false;
            }
        }
        else if (g_str_has_prefix(arg, "el="))
        {
            const char *value = arg + 3;
            if (!strcmp(value, "0")) filter_el = 0;
            else if (!strcmp(value, "1")) filter_el = 1;
            else if (!strcmp(value, "all")) filter_el = -1;
            else
            {
                fprintf(stderr, "[%s] el= expects 0, 1 or all\n", PLUGIN_NAME);
                return false;
            }
            exact_el = true;
        }
        else if (g_str_has_prefix(arg, "asid_filter="))
        {
            const char *value = arg + 12;
            if (!strcmp(value, "roi"))
                latch_asid = true;
            else
            {
                char *end;
                errno = 0;
                uint64_t asid = g_ascii_strtoull(value, &end, 10);
                if (!g_ascii_isdigit(*value) || errno || *end || asid > UINT16_MAX)
                {
                    fprintf(stderr, "[%s] asid_filter= expects roi or a decimal ASID (0-65535)\n", PLUGIN_NAME);
                    return false;
                }
                filter_asid = (int)asid;
            }
        }
        else if (g_str_has_prefix(arg, "values="))
        {
            if (!parse_onoff(arg + 7, &capture_values))
            {
                fprintf(stderr, "[%s] values= must be on|off|1|0\n",
                        PLUGIN_NAME);
                return false;
            }
        }
        else if (g_str_has_prefix(arg, "rotate="))
        {
            rotate_interval = strtoull(arg + 7, NULL, 10);
        }
        else if (g_str_has_prefix(arg, "sample_len="))
        {
            sample_len = strtoull(arg + 11, NULL, 10);
        }
        else if (g_str_has_prefix(arg, "sample_gap="))
        {
            sample_gap = strtoull(arg + 11, NULL, 10);
        }
        else if (g_str_has_prefix(arg, "sample_count="))
        {
            sample_count = (uint32_t)strtoul(arg + 13, NULL, 10);
        }
        else if (g_str_has_prefix(arg, "sample_clock="))
        {
            const char *v = arg + 13;
            if (!strcmp(v, "user"))      sample_clock_user = true;
            else if (!strcmp(v, "all"))  sample_clock_user = false;
            else
            {
                fprintf(stderr, "[%s] sample_clock= must be user|all\n", PLUGIN_NAME);
                return false;
            }
        }
        else if (g_str_has_prefix(arg, "profile="))
        {
            if (!parse_onoff(arg + 8, &profile_mode))
            {
                fprintf(stderr, "[%s] profile= must be on|off|1|0\n", PLUGIN_NAME);
                return false;
            }
        }
        else
        {
            fprintf(stderr, "[%s] Unknown argument: %s\n", PLUGIN_NAME, arg);
            fprintf(stderr, "Usage: -plugin %s.so"
                            "[,outdir=<path>][,vcpus=<range>][,limit=<N>]"
                            "[,trigger=<host-file>][,arch=auto|x86_64|aarch64]"
                            "[,capture_pa=on|off][,capture_asid=on|off][,values=on|off]"
                            "[,roi=markers|START:STOP][,el=all|0|1][,asid_filter=roi|ID]"
                            "[,rotate=<N>]"
                            "[,sample_len=<N>][,sample_gap=<M>]"
                            "[,sample_count=<K>][,sample_clock=user|all]"
                            "[,profile=on|off]\n",
                    PLUGIN_NAME);
            return false;
        }
    }

    if ((roi_mode != ROI_NONE && use_trigger) ||
        (latch_asid && (roi_mode == ROI_NONE || filter_asid >= 0)))
    {
        fprintf(stderr, "[%s] roi= replaces trigger=. asid_filter=roi requires a guest ROI and no fixed ASID\n", PLUGIN_NAME);
        return false;
    }
    if (latch_asid || filter_asid >= 0)
        capture_asid = true;
    if (roi_mode != ROI_NONE || filtering())
        exact_el = true;
    if (exact_el && sample_len)
    {
        fprintf(stderr, "[%s] roi=, el= and asid_filter= cannot be combined with periodic sampling\n", PLUGIN_NAME);
        return false;
    }

    /* Both features emit chunk files and a manifest; running them together
     * would interleave two different chunking schedules into one namespace. */
    if (rotate_interval > 0 && sample_len > 0)
    {
        fprintf(stderr,
                "[%s] rotate= and sample_len= are mutually exclusive\n",
                PLUGIN_NAME);
        return false;
    }

    return true;
}

/* ================================================================
 * Initialization and cleanup
 * ================================================================ */

static void plugin_atexit(qemu_plugin_id_t id, void *userdata)
{
    free_tb_metadata(id);
    uint64_t total_insns = 0;
    uint64_t total_mem = 0;
    uint64_t total_values = 0;
    uint64_t total_raw = 0;
    uint64_t total_comp = 0;

    /* Profile mode never initialised per-vCPU state (no buffers, no files), so
     * report and return before anything tries to finalise it. */
    if (profile_mode)
    {
        fprintf(stderr,
                "\n[%s] PROFILE: %" PRIu64 " instructions (%" PRIu64 " user, %"
                PRIu64 " kernel)\n",
                PLUGIN_NAME, profile_total_insns, profile_user_insns,
                profile_total_insns - profile_user_insns);
        fprintf(stderr,
                "[%s] For K windows of N insns: sample_gap = (user - K*N)/(K-1)\n",
                PLUGIN_NAME);
        fprintf(stderr, "[%s] Done (profile mode: no records written).\n",
                PLUGIN_NAME);
        return;
    }

    fprintf(stderr, "\n[%s] Finalizing traces...\n", PLUGIN_NAME);

    if (use_trigger && !tracing_enabled)
    {
        fprintf(stderr, "[%s] WARNING: Trigger was never activated! "
                        "No trace data recorded.\n",
                PLUGIN_NAME);
        fprintf(stderr, "[%s] Skipped %" PRIu64 " instructions while dormant.\n",
                PLUGIN_NAME, trigger_skipped_insns);
    }

    for (int i = 0; i < MAX_VCPUS; i++)
    {
        VcpuState *vs = &vcpu_state[i];

        if (!vs->active)
        {
            continue;
        }

        close_chunk(vs);
        g_clear_pointer(&vs->asid.scratch, g_byte_array_unref);

        if (vs->inbuf)
        {
            g_free(vs->inbuf);
            vs->inbuf = NULL;
        }

        if (vs->outbuf)
        {
            g_free(vs->outbuf);
            vs->outbuf = NULL;
        }

        if (vs->manifest_fp)
        {
            if (fclose(vs->manifest_fp) != 0)
                output_error(vs, "closing manifest", strerror(errno));
            vs->manifest_fp = NULL;
        }

        double ratio = vs->bytes_compressed > 0
                           ? (double)vs->bytes_uncompressed / vs->bytes_compressed
                           : 0;

        fprintf(stderr, "[%s] vCPU %d: %" PRIu64 " insns, "
                        "%" PRIu64 " mem ops (%" PRIu64 " with values), "
                        "%.1f MB raw -> %.1f MB zstd (%.1fx)",
                PLUGIN_NAME, i,
                vs->insn_count, vs->mem_op_count, vs->values_captured,
                vs->bytes_uncompressed / (1024.0 * 1024.0),
                vs->bytes_compressed / (1024.0 * 1024.0),
                ratio);
        if (vs->output_failed)
        {
            fprintf(stderr, " [output failed]");
        }
        else if (vs->limit_reached)
        {
            fprintf(stderr, " [limit]");
        }
        fprintf(stderr, "\n");

        fprintf(stderr, "[%s] vCPU %d: %" PRIu64 " user, %" PRIu64 " kernel (%s), %" PRIu64 " filtered out\n",
                PLUGIN_NAME, i, vs->user_insns, vs->insn_count - vs->user_insns,
                exact_el ? "PSTATE" : "PC estimate", vs->filtered_insns);
        if (roi_mode != ROI_NONE)
        {
            if (!vs->roi_started || !vs->roi_ended)
                fprintf(stderr, "[%s] WARNING: vCPU %d ROI %s\n", PLUGIN_NAME, i,
                        vs->roi_started ? "incomplete (stop not reached)" : "never started");
            else
                fprintf(stderr, "[%s] vCPU %d ROI complete\n", PLUGIN_NAME, i);
        }
        total_insns += vs->insn_count;
        total_mem += vs->mem_op_count;
        total_values += vs->values_captured;
        total_raw += vs->bytes_uncompressed;
        total_comp += vs->bytes_compressed;
    }

    double total_ratio = total_comp > 0
                             ? (double)total_raw / total_comp
                             : 0;

    fprintf(stderr, "[%s] Total: %" PRIu64 " insns, %" PRIu64 " mem ops, "
                    "%" PRIu64 " values, %.1f MB -> %.1f MB (%.1fx)\n",
            PLUGIN_NAME, total_insns, total_mem, total_values,
            total_raw / (1024.0 * 1024.0),
            total_comp / (1024.0 * 1024.0),
            total_ratio);

    if (capture_pa)
    {
        fprintf(stderr, "[%s] PA capture: %" PRIu64 " invalid lookups, "
                        "%" PRIu64 " MMIO accesses\n",
                PLUGIN_NAME, pa_invalid_count, pa_io_count);
    }
    if (memops_dropped > 0)
    {
        fprintf(stderr, "[%s] WARNING: %" PRIu64 " mem ops dropped "
                        "(insns with >%d memory operands)\n",
                PLUGIN_NAME, memops_dropped, MAX_MEM_OPS);
    }

    if (use_trigger)
    {
        fprintf(stderr, "[%s] Dormant phase: %" PRIu64 " instructions skipped\n",
                PLUGIN_NAME, trigger_skipped_insns);
    }

    fprintf(stderr, "[%s] Done.\n", PLUGIN_NAME);
}

/* ================================================================
 * Plugin entry point
 * ================================================================ */

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id,
                                           const qemu_info_t *info,
                                           int argc, char **argv)
{
    plugin_id = id;

    fprintf(stderr, "[%s] ChampSim raw trace plugin v%d "
                    "(values + zstd compression)\n",
            PLUGIN_NAME, TRACE_FORMAT_VER);
    fprintf(stderr, "[%s] QEMU target: %s, plugin API: %d (min %d)\n",
            PLUGIN_NAME,
            info->target_name ? info->target_name : "unknown",
            info->version.cur, info->version.min);
    fprintf(stderr, "[%s] zstd version: %s\n",
            PLUGIN_NAME, ZSTD_versionString());

    if (!info->system_emulation)
    {
        fprintf(stderr, "[%s] ERROR: requires system emulation mode\n",
                PLUGIN_NAME);
        return -1;
    }

    if (!parse_args(argc, argv))
    {
        return -1;
    }

    /* Resolve arch: auto-detect from target_name, allow explicit override */
    int detected = -1;
    if (info->target_name)
    {
        if (!strcmp(info->target_name, "x86_64"))
            detected = TRACE_ARCH_X86_64;
        else if (!strcmp(info->target_name, "aarch64"))
            detected = TRACE_ARCH_AARCH64;
    }

    if (arch_override >= 0)
    {
        trace_arch = arch_override;
        if (detected >= 0 && detected != arch_override)
        {
            fprintf(stderr, "[%s] WARNING: arch= override (%s) contradicts "
                            "QEMU target (%s) — honoring the override\n",
                    PLUGIN_NAME,
                    arch_override == TRACE_ARCH_AARCH64 ? "aarch64" : "x86_64",
                    info->target_name);
        }
    }
    else if (detected >= 0)
    {
        trace_arch = detected;
    }
    else
    {
        fprintf(stderr, "[%s] ERROR: cannot determine arch from QEMU target "
                        "'%s'; pass arch=x86_64 or arch=aarch64 explicitly\n",
                PLUGIN_NAME, info->target_name ? info->target_name : "?");
        return -1;
    }

    if ((capture_asid || exact_el) && (profile_mode || trace_arch != TRACE_ARCH_AARCH64 || detected != TRACE_ARCH_AARCH64))
    {
        fprintf(stderr, "[%s] ERROR: context or ROI capture requires AArch64 system tracing without profile mode\n", PLUGIN_NAME);
        return -1;
    }

    kernel_addr_thresh = (trace_arch == TRACE_ARCH_AARCH64)
                             ? KERNEL_ADDR_THRESH_AARCH64
                             : KERNEL_ADDR_THRESH_X86_64;

    /* Never unlink a user-supplied path, including a stale trigger. */
    struct stat st;
    if (use_trigger && (lstat(trigger_file, &st) == 0 || errno != ENOENT))
    {
        fprintf(stderr, "[%s] ERROR: use a fresh trigger path: %s\n", PLUGIN_NAME, trigger_file);
        return -1;
    }

    if (mkdir(output_dir, 0700) != 0 && errno != EEXIST)
    {
        fprintf(stderr, "[%s] ERROR: cannot create %s: %s\n", PLUGIN_NAME, output_dir, strerror(errno));
        return -1;
    }

    /* Print configuration */
    fprintf(stderr, "[%s] Output: %s\n", PLUGIN_NAME, output_dir);
    fprintf(stderr, "[%s] Tracing vCPUs:", PLUGIN_NAME);
    for (int i = 0; i < MAX_VCPUS; i++)
    {
        if (trace_vcpu[i])
            fprintf(stderr, " %d", i);
    }
    fprintf(stderr, "\n");
    if (insn_limit > 0)
    {
        fprintf(stderr, "[%s] Limit: %" PRIu64 " insns/vCPU\n",
                PLUGIN_NAME, insn_limit);
    }
    else
    {
        fprintf(stderr, "[%s] Limit: unlimited\n", PLUGIN_NAME);
    }
    if (rotate_interval > 0)
        fprintf(stderr, "[%s] Rotation: every %" PRIu64 " insns/vCPU "
                        "(trace_vcpu<V>_c<K>.raw.zst + manifest)\n",
                PLUGIN_NAME, rotate_interval);
    else if (!filtering())
        fprintf(stderr, "[%s] Rotation: off (single file per vCPU)\n",
                PLUGIN_NAME);
    if (filtering())
        fprintf(stderr, "[%s] Filtering: one or more chunks per contiguous run\n", PLUGIN_NAME);
    if (sample_len > 0)
    {
        if (sample_count > 0)
            fprintf(stderr,
                    "[%s] Sampling: %u windows x %" PRIu64 " insns, gap %"
                    PRIu64 ", clock=%s\n",
                    PLUGIN_NAME, sample_count, sample_len, sample_gap,
                    sample_clock_user ? "user" : "all");
        else
            fprintf(stderr,
                    "[%s] Sampling: unlimited windows x %" PRIu64
                    " insns, gap %" PRIu64 ", clock=%s\n",
                    PLUGIN_NAME, sample_len, sample_gap,
                    sample_clock_user ? "user" : "all");
    }
    if (profile_mode)
    {
        fprintf(stderr, "[%s] PROFILE MODE: counting only, no records written\n",
                PLUGIN_NAME);
    }
    fprintf(stderr, "[%s] Compression: zstd level %d\n",
            PLUGIN_NAME, ZSTD_LEVEL);
    fprintf(stderr, "[%s] Arch: %s | capture_pa: %s | values: %s "
                    "(value_cap=%d) | %s\n",
            PLUGIN_NAME,
            trace_arch == TRACE_ARCH_AARCH64 ? "aarch64" : "x86_64",
            capture_pa ? "on" : "off",
            capture_values ? "on" : "off",
            capture_values ? VALUE_API_CAP : 0,
            plugin_commit_str);

    if (use_trigger)
    {
        fprintf(stderr, "[%s] Trigger: WAITING for file '%s'\n",
                PLUGIN_NAME, trigger_file);
        fprintf(stderr, "[%s]   >>> Tracing is DORMANT <<<\n", PLUGIN_NAME);
        fprintf(stderr, "[%s]   To start tracing, run on the host:\n",
                PLUGIN_NAME);
        fprintf(stderr, "[%s]     touch %s\n", PLUGIN_NAME, trigger_file);
    }
    else if (roi_mode != ROI_NONE)
    {
        fprintf(stderr, "[%s] Trigger: first guest %s pair on each vCPU\n", PLUGIN_NAME,
                roi_mode == ROI_MARKERS ? "marker" : "PC");
    }
    else
    {
        fprintf(stderr, "[%s] Trigger: immediate (no trigger file)\n",
                PLUGIN_NAME);
    }

    /* Prepare per-vCPU buffers. Filtered and ROI captures defer file creation
     * until the first match. A profile pass must leave no artifacts. */
    for (int i = 0; i < MAX_VCPUS && !profile_mode; i++)
    {
        if (!trace_vcpu[i])
        {
            continue;
        }

        VcpuState *vs = &vcpu_state[i];
        memset(vs, 0, sizeof(VcpuState));
        vs->vcpu_id = i;

        vs->inbuf = g_malloc(INPUT_BUF_SIZE);
        vs->inbuf_pos = 0;

        vs->outbuf_size = ZSTD_CStreamOutSize();
        vs->outbuf = g_malloc(vs->outbuf_size);

        if (chunking_active())
        {
            char mpath[4300];
            snprintf(mpath, sizeof(mpath), "%s/trace_vcpu%d_manifest.txt",
                     output_dir, i);
            vs->manifest_fp = fopen(mpath, "wx");
            if (vs->manifest_fp)
            {
                if (setvbuf(vs->manifest_fp, NULL, _IONBF, 0) != 0 ||
                    fprintf(vs->manifest_fp,
                            "# vcpu %d %s manifest: "
                            "chunk file start_insn insn_count comp_bytes\n", i,
                            filtering() ? "filtered" : sample_len > 0 ? "sampling" : "rotation") < 0 ||
                    fflush(vs->manifest_fp) != 0 || ferror(vs->manifest_fp))
                {
                    output_error(vs, "writing manifest header", strerror(errno));
                    vs->active = true; /* still release buffers at exit */
                    continue;
                }
            }
            else
            {
                fprintf(stderr, "[%s] ERROR: cannot create manifest %s: %s\n",
                        PLUGIN_NAME, mpath, strerror(errno));
                return -1;
            }
        }

        if (roi_mode == ROI_NONE && !filtering() && !open_chunk(vs))
        {
            return -1;
        }

        vs->active = true;
        fprintf(stderr, "[%s] vCPU %d tracing initialized\n", PLUGIN_NAME, i);
    }

    /* Register callbacks */
    if (capture_asid || exact_el)
    {
        if (capture_asid)
            fprintf(stderr, "[%s] ASID capture: AArch64 EL0/EL1, one .asid map per nonempty chunk\n", PLUGIN_NAME);
        qemu_plugin_register_vcpu_init_cb(id, asid_vcpu_init);
    }
    qemu_plugin_register_flush_cb(id, free_tb_metadata);
    qemu_plugin_register_vcpu_tb_trans_cb(id, tb_trans_cb);
    qemu_plugin_register_atexit_cb(id, plugin_atexit, NULL);

    if (use_trigger)
    {
        fprintf(stderr, "[%s] Initialized. Plugin is DORMANT — "
                        "waiting for: touch %s\n",
                PLUGIN_NAME, trigger_file);
    }
    else if (roi_mode == ROI_NONE)
    {
        fprintf(stderr, "[%s] Initialized. Tracing begins on first insn exec.\n",
                PLUGIN_NAME);
    }

    return 0;
}
