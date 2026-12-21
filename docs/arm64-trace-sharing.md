# Sharing guest physical lines across cores

Use one trace per core from **the same guest physical address space**. Equal
physical addresses from unrelated VMs or independent runs can produce false
sharing. ChampSim replays each stream at the simulated core's pace. The
ordering of overlapping accesses can differ from the original guest run.

The static environment connects each L1D to the other cores' L1D and L2
caches when the binary contains multiple cores. A single-core binary keeps
the usual private write-back policy. Only stores carrying a valid, enabled
trace physical address activate the cross-core path.

## Translation and sharing

An access still goes through the configured TLB and page-walk timing. TLB
entries, pending translations, page-walk caches and synthetic page mappings
distinguish the CPU and both ASID bytes. The default ASID is `0xffff`.
When translation finishes, a valid guest PA takes precedence for that
individual data access, including PA zero. An access without a PA uses the
simulated page mapping. A traced access never changes the fallback mapping.

Physical cache tags use the line address alone. Two cores accessing the
same traced line through different virtual addresses or ASIDs can hit the
same LLC entry or merge into one outstanding LLC miss. Synthetic addresses
and traced addresses share this numeric space. Missing PAs, including those
on instruction fetches and synthetic page walks, can therefore introduce
accidental aliases. Use consistent PA capture across all cores.

## Store timing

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

This is a timing approximation for studying cache traffic. Invalidation
has no separate message latency or acknowledgement, and the issuing core
does not wait for an LLC acknowledgement. The model omits MESI ownership
states, interconnect contention beyond existing queues, instruction-cache
invalidation and the full architectural memory model. The
[core ordering option](arm64.md#ordering-and-multiple-cores) separately
controls issue stalls and reservations for recorded atomic operations.
Replay does not use returned data to reconstruct program values. Avoid using it to validate synchronization
correctness or infer a particular processor's coherence latency.

The C++ test tags `[trace-pa]` and `[trace-sharing]` cover translation,
cross-core aliasing, invalidation races, write-queue stalls and LLC eviction.
