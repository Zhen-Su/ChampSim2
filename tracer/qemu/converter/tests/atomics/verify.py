"""Check the single-core atomics and two-core counter in converted traces."""
from collections import Counter
from pathlib import Path
from struct import unpack_from
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from props import check_record, records


def instructions(directory, cpu):
    path = directory / f"trace_vcpu{cpu}.champsim2.zst"
    for index, rec in enumerate(records(str(path)), 1):
        check_record(rec, index)
        if rec[121] & 0x14 != 0x14:
            raise SystemExit(f"{path} record {index} lacks A64 metadata")
        yield unpack_from("<I", rec, 144)[0], rec


def check_exclusives(directory):
    # (load width, store width) in the QEMU TCG memory callbacks.
    expected = {
        0xC8037D00: (8, 8),    # successful STXR
        0xC8238500: (16, 16),  # successful STLXP
        0xF8EB0101: (8, 8),    # LDADDAL
        0x4860FD02: (16, 16),  # CASPAL
        0xC8037D01: (0, 0),    # failed STXR after CLREX
        0xD5033BBF: (0, 0),    # DMB ISH
        0xD5033F9F: (0, 0),    # DSB SY
        0xD5033FDF: (0, 0),    # ISB
    }
    counts = Counter()
    for opcode, rec in instructions(directory, 0):
        if opcode in expected:
            counts[opcode] += 1
            if (rec[112], rec[116]) != expected[opcode]:
                raise SystemExit(f"Unexpected load/store widths for {opcode:#x}")
    if any(counts[op] < 999 for op in expected):
        raise SystemExit("Incomplete single-core atomic loop")
    print("Single-core atomics, exclusives and barriers verified")


def check_shared(directory, cpu):
    # Skip secondary boot and the initial spin in the replay copy only.
    work = directory / f"work_vcpu{cpu}.champsim2.zst"
    address = None
    seen = 0
    with subprocess.Popen(["zstd", "-q", "-o", str(work)], stdin=subprocess.PIPE) as writer:
        for opcode, rec in instructions(directory, cpu):
            if opcode == 0xF8EB0101:  # LDADDAL X11,X1,[X8]
                if (rec[112], rec[116]) != (8, 8) or rec[148:154] != bytes([1, 1, 0, 0, 1, 1]):
                    raise SystemExit(f"vCPU {cpu} missing atomic data or RAM physical address")
                read_pa, write_pa = unpack_from("<Q", rec, 80)[0], unpack_from("<Q", rec, 64)[0]
                if address is None:
                    address = read_pa
                if read_pa != address or write_pa != address:
                    raise SystemExit(f"vCPU {cpu} changed atomic address")
                # For LDADD the write callback can contain the addend. Check
                # the old value returned by the read side of the operation.
                old = unpack_from("<Q", rec, 128)[0]
                if old != 2 * seen + cpu:
                    raise SystemExit(f"vCPU {cpu} increment {seen} observed {old}")
                seen += 1
            if seen >= 2:
                writer.stdin.write(rec)
    if writer.returncode or seen != 2048:
        raise SystemExit(f"vCPU {cpu} replay incomplete after {seen} increments")
    print(f"vCPU {cpu} verified {seen} increments at PA {address:#x}. Replay file {work}")
    return address


if __name__ == "__main__":
    root = Path(sys.argv[1])
    check_exclusives(root / "memory-order")
    addresses = {check_shared(root / "shared-counter", cpu) for cpu in (0, 1)}
    if len(addresses) != 1:
        raise SystemExit("The CPUs used different physical addresses")
