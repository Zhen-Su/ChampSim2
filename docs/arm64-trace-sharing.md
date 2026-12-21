# Sharing guest physical lines across cores

Use one trace per core from **the same guest physical address space**. Equal
physical addresses from unrelated VMs or independent runs can produce false
sharing. ChampSim replays each stream at the simulated core's pace. The
ordering of overlapping accesses can differ from the original guest run.

The static environment connects each L1D to the other cores' L1D and L2
caches when the binary contains multiple cores. A single-core binary keeps
the usual private write-back policy. Only stores carrying a valid, enabled
trace physical address publish writes across cores. The optional
[directory timing model](coherence.md) also handles tagged reads.

## Translation and sharing

An access still goes through the configured TLB and page-walk timing. TLB
entries, pending translations, page-walk caches and synthetic page mappings
distinguish the CPU and both ASID bytes. The default ASID is `0xffff`.
When translation finishes, a valid guest PA takes precedence for that
instruction fetch or data access, including PA zero. An access without a PA
uses the simulated page mapping. A traced access never changes the fallback
mapping.

Physical cache tags use the line address alone. Two cores accessing the
same traced line through different virtual addresses or ASIDs can hit the
same LLC entry or merge into one outstanding LLC miss. By default, synthetic
page walks and accesses with missing PAs can alias unrelated guest lines.
Use consistent PA capture across all cores.

## Optional address partition

Set `vmem.synthetic_base` to reserve the lower part of simulated DRAM for
guest addresses. The default of zero preserves the original shared address
space and frame recycling. For example, if every captured RAM address is
below 4 GiB and the simulated memory has 8 GiB, use

```toml
[vmem]
synthetic_base = 4294967296
```

The equivalent command-line override is `--set vmem.synthetic_base=4294967296`.
Choose a page-aligned boundary above the highest guest RAM byte accessed
across all streams. Account for the guest RAM base and holes in its physical
map. Guest RAM size alone can underestimate that boundary.

With a nonzero boundary B and simulated DRAM capacity C, the ranges are

| Byte interval | Use |
| --- | --- |
| [0, B) | Enabled, valid trace PAs for fetches and data |
| [B, B + 1 MiB) | Reserved region containing the initial synthetic page table |
| [B + 1 MiB, C) | Complete synthetic frames for mappings and further page tables |

The partition does not enlarge DRAM. Both legacy DRAM and Ramulator use
their configured capacity. Leave at least 1 MiB plus one page above B, and
size the region for all cores' translations, including those that supply
only timing before a recorded PA is used. Randomization shuffles frames
within this region. If a new mapping needs a frame after exhaustion, replay
stops without recycling an existing frame.

The core checks the entire byte range of each valid traced RAM fragment and
each mapped four-byte instruction before a DIB hit or store forwarding can
bypass the cache. An overlap stops replay with the offending address.
MMIO and disabled or absent trace PAs do not use the guest RAM partition.
Partitioning prevents numeric collisions with synthetic frames. It cannot
recover a missing guest mapping or infer sharing for an untraced access.

## Default store timing

1. A tagged L1D store hit publishes at the tag check. A store miss first
   obtains the line through the usual read-for-ownership path and publishes
   at fill time. Stores coalesced in one miss produce one write-through.
2. The L1D queues a write to its private L2. Acceptance invalidates matching
   lines and pending fills in the other cores' L1D and L2 caches. An old
   read can finish, but its invalidated fill cannot restore the line. New
   misses to the line wait for the invalidated request to drain.
3. L2 consumes tag bandwidth and forwards the write through its LLC write
   queue without allocating a private line on a write-through miss. A full
   write queue stalls the corresponding stage. Private traced writes keep
   their lines clean. If a peer already holds a dirty line, its writeback
   must be accepted before invalidation.
4. The shared LLC uses its usual latency, capacity, replacement and dirty
   eviction behavior. A subsequent read by another core can miss both
   private caches and hit in the LLC.

By default, this is a timing approximation for studying cache traffic. Invalidation
has no separate message latency or acknowledgement, and the issuing core
does not wait for an LLC acknowledgement. The model omits MESI ownership
states, interconnect contention beyond existing queues, instruction-cache
invalidation and the full architectural memory model. The
[core ordering option](arm64.md#ordering-and-multiple-cores) separately
controls issue stalls and reservations for recorded atomic operations.
Replay does not use returned data to reconstruct program values. Avoid using it to validate synchronization
correctness or infer a particular processor's coherence latency.

With `coherence.enabled=true`, the directory tracks private residency and
serializes tagged accesses to a line through the accepted hit or fill.
A remote writer can supply the line directly to L1D. Invalidation and
acknowledgement costs precede publication. The same LLC write path still
applies. See [configuration, calibration and limitations](coherence.md).

The C++ test tags `[trace-pa]`, `[synthetic-base]`, `[trace-sharing]` and `[coherence]` cover translation,
cross-core aliasing, invalidation races, write-queue stalls and LLC eviction.
