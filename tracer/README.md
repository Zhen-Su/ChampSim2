This directory contains example tracing utilities that create ChampSim traces. It currently contains:

 - A tracer for use with Intel PIN
 - A conversion program for CVP traces
 - [AArch64 system tracing with QEMU TCG](qemu/README.md). Capture per-vCPU raw
   traces and convert them to compressed ChampSim v2 records. The tools build
   separately from the simulator with `make -C tracer/qemu QEMU_PREFIX=/path/to/qemu`.
   Pass `--trace-version 2` when running ChampSim on the converted files.

