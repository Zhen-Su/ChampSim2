"""Exercise precise capture boundaries and address-space gaps on QEMU virt."""
import os
from pathlib import Path
import platform
import shutil
import struct
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
PLUGIN = ROOT / "plugin/champsim_tracer.so"
CONVERTER = ROOT / "converter/raw2champsim"
KIT = ROOT / "scripts/capture-kit"
CC = os.getenv("AARCH64_CC", "gcc" if platform.machine() == "aarch64" else "aarch64-linux-gnu-gcc")
QEMU = os.getenv("QEMU_AARCH64", "qemu-system-aarch64")
START = 0x40080040
STOP = START + 12 * 4

SWITCH = """
.text
.global _start
_start:
    mov x0, #(0x34 << 48)
    msr ttbr0_el1, x0
    isb
    adr x10, data
    str xzr, [x10]
    b begin
.org 0x40
begin:
    orr xzr, xzr, xzr, lsl #42
    mov x4, #0x22
    str x4, [x10]
    mov x0, #(0x35 << 48)
    msr ttbr0_el1, x0
    isb
    mov x4, #0x33
    str x4, [x10]
    mov x0, #(0x34 << 48)
    msr ttbr0_el1, x0
    isb
    ldr x5, [x10]
    orr xzr, xzr, xzr, lsl #43
    str xzr, [x10]
    orr xzr, xzr, xzr, lsl #42
    nop
    orr xzr, xzr, xzr, lsl #43
    mov w0, #8
    movk w0, #0x8400, lsl #16
    hvc #0
.balign 8
data:
    .quad 0
"""

# Two EL0 runs separated by a real exception handler at a low PC.
USER = """
.text
.global _start
_start:
    adr x0, vectors
    msr vbar_el1, x0
    adr x0, user
    msr elr_el1, x0
    msr spsr_el1, xzr
    eret
user:
    orr xzr, xzr, xzr, lsl #42
    mov x2, #0
    nop
    svc #0
    add x2, x2, #1
    nop
    orr xzr, xzr, xzr, lsl #43
    svc #0
handler:
    cbnz x2, exit
    eret
exit:
    mov w0, #8
    movk w0, #0x8400, lsl #16
    hvc #0
.balign 2048
vectors:
    .space 0x400
    b handler
"""


def build(path, source, lang="assembler"):
    subprocess.run([CC, "-nostdlib", "-static", "-no-pie", "-Wl,-Ttext=0x40080000",
                    "-Wl,--build-id=none", "-I", KIT, "-x", lang, "-", "-o", path],
                   check=True, input=source, text=True)


def capture(root, name, options, guest="switch", failure=False):
    folder = root / name
    folder.mkdir()
    arg = f"{PLUGIN},outdir={folder},arch=aarch64,vcpus=0,{options}"
    result = subprocess.run(
        [QEMU, "-M", "virt", "-cpu", "cortex-a72", "-m", "128M", "-smp", "1",
         "-display", "none", "-monitor", "none", "-serial", "none", "-nic", "none",
         "-kernel", root / guest, "-no-reboot", "-plugin", arg],
        capture_output=True, text=True, timeout=20)
    assert bool(result.returncode or "ERROR:" in result.stderr) == failure, result.stderr
    return result.stderr


def records(raw):
    data = subprocess.check_output(["zstd", "-dc", raw])
    assert data[:4] == b"CSTF" and data[12:14] == bytes([1, 3])
    pos = 16
    result = []
    while pos < len(data):
        header, pc, opcode = struct.unpack_from("<IQI", data, pos)
        assert (header >> 5) & 15 == 4
        pos += 16
        accesses = []
        for _ in range((header >> 9) & 7):
            width, flags = struct.unpack_from("BB", data, pos + 16)
            pos += 18
            accesses.append((flags & 1, int.from_bytes(data[pos:pos + width], "little")))
            assert flags & 2
            pos += width
        result.append((pc, opcode, (header >> 4) & 1, accesses))
    assert pos == len(data)
    return result


def chunks(folder, expected, asid=None):
    manifest = (folder / "trace_vcpu0_manifest.txt").read_text().splitlines()
    assert len(manifest) == 1 + len(expected), manifest
    for i, (start, length) in enumerate(expected):
        n, filename, offset, count, size = manifest[i + 1].split()
        raw = folder / filename
        assert (int(n), int(offset), int(count), int(size)) == (i, start, length, raw.stat().st_size)
        data = records(raw)
        assert len(data) == length
        if asid is not None:
            sidecar = folder / filename.replace(".raw.zst", ".asid")
            assert sidecar.read_text() == f"0 {asid}\n"
            output = folder / filename.replace(".raw.zst", ".champsim2.zst")
            subprocess.run([CONVERTER, "--asid-map", sidecar, raw, output],
                           check=True, stdout=subprocess.DEVNULL)
            v2 = subprocess.check_output(["zstd", "-dc", output])
            assert len(v2) == length * 512
            for j, (pc, _, el, _) in enumerate(data):
                r = v2[512 * j:512 * (j + 1)]
                assert int.from_bytes(r[:8], "little") == pc and r[118] == el
                assert int.from_bytes(r[154:156], "little") == asid
        yield data


def launcher(root):
    guest = root / "guest.txt"
    guest.write_text("ARCH=aarch64\n")
    for i, (roi, asid, valid) in enumerate([
            ("markers", "roi", True), (f"0x{START:x}:{STOP:x}", "52", True),
            ("", "roi", False), ("markers", "65536", False), ("0x4:4", "", False),
            ("0x4:7", "", False), ("unrecognized", "", False)]):
        folder = root / f"launcher {i}"
        env = dict(os.environ, QEMU=shutil.which(QEMU) or QEMU, PLUGIN=str(PLUGIN),
                   VCPUS="0", ROTATE="0", LIMIT="1000", CAPTURE_ASID="off",
                   ROI=roi, EL="1", ASID_FILTER=asid, SMP="1", MEM="128M")
        result = subprocess.run(["bash", KIT / "configure_tracer.sh", guest, folder],
                                env=env, capture_output=True, text=True)
        assert (result.returncode == 0) == valid, result.stderr
        if valid:
            lines = (folder / "trace_metadata.txt").read_text().splitlines()
            assert {"CAPTURE_ASID=on", "TRIGGER=", f"ROI={roi}", "EL=1"} <= set(lines)
            result = subprocess.run([folder / "run_trace.sh", "-cpu", "cortex-a72",
                                     "-kernel", root / "switch", "-nic", "none", "-no-reboot"],
                                    env=env, capture_output=True, text=True, timeout=20,
                                    stdin=subprocess.DEVNULL, check=True)
            assert "ROI complete" in result.stderr and "touch " not in result.stdout
            list(chunks(folder, [(0, 4), (9, 2)], 52))


def run(root):
    build(root / "switch", SWITCH)
    build(root / "user", USER)
    build(root / "c_marker", """
#include "champsim_roi.h"
void _start(void) {
    CHAMPSIM_ROI_BEGIN();
    __asm__ volatile("nop" ::: "memory");
    CHAMPSIM_ROI_END();
    __asm__ volatile("mov w0, #8; movk w0, #0x8400, lsl #16; hvc #0");
}
""", "c")
    capture(root, "header", "roi=markers", "c_marker")
    assert [r[1] for r in records(root / "header/trace_vcpu0.raw.zst")] == [0xd503201f]

    log = capture(root, "all", "roi=markers,capture_asid=on")
    assert "ROI complete" in log and "0 user, 11 kernel (PSTATE)" in log
    data = records(root / "all/trace_vcpu0.raw.zst")
    assert [r[0] for r in data] == list(range(START + 4, STOP, 4))
    assert (root / "all/trace_vcpu0.asid").read_text() == "0 52\n4 53\n9 52\n"
    assert [r[3] for r in data if r[3]] == [[(1, 0x22)], [(1, 0x33)], [(0, 0x33)]]

    capture(root, "pc", f"roi=0x{START:x}:{STOP:x}")
    assert records(root / "pc/trace_vcpu0.raw.zst") == data
    log = capture(root, "latch", "roi=markers,asid_filter=roi")
    assert "5 filtered out" in log and "ROI complete" in log
    assert list(chunks(root / "latch", [(0, 4), (9, 2)], 52)) == [data[:4], data[9:]]
    capture(root, "fixed", "roi=markers,asid_filter=52,rotate=3")
    assert list(chunks(root / "fixed", [(0, 3), (3, 1), (9, 2)], 52)) == [data[:3], data[3:4], data[9:]]
    log = capture(root, "wrong", "roi=markers,asid_filter=53")
    assert "ROI never started" in log and not list((root / "wrong").glob("*.zst"))
    log = capture(root, "limit", "roi=markers,limit=3")
    assert "ROI incomplete" in log and records(root / "limit/trace_vcpu0.raw.zst") == data[:3]
    log = capture(root, "exact_limit", "roi=markers,limit=11")
    assert "ROI complete" in log and records(root / "exact_limit/trace_vcpu0.raw.zst") == data

    log = capture(root, "levels", "roi=markers,el=all", "user")
    assert "5 user, 3 kernel (PSTATE)" in log, log
    full = records(root / "levels/trace_vcpu0.raw.zst")
    assert [r[2] for r in full] == [0] * 3 + [1] * 3 + [0] * 2
    log = capture(root, "user_only", "roi=markers,el=0", "user")
    assert "5 user, 0 kernel (PSTATE), 3 filtered out" in log, log
    assert list(chunks(root / "user_only", [(0, 3), (6, 2)])) == [full[:3], full[6:]]
    log = capture(root, "kernel_only", "roi=markers,el=1", "user")
    assert "0 user, 3 kernel (PSTATE), 5 filtered out" in log
    assert list(chunks(root / "kernel_only", [(3, 3)])) == [full[3:6]]

    for i, option in enumerate(("roi=0x04:04", "roi=1:8", "roi=1:hi", "roi=markers,trigger=bad",
                                "roi=markers,sample_len=2", "asid_filter=roi", "asid_filter=65536",
                                "asid_filter=-1", "el=2", "roi=markers,profile=on")):
        capture(root, f"bad{i}", option, failure=True)
    launcher(root)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="champsim-roi-") as temp:
        run(Path(temp))
    print("AArch64 guest ROI, ASID filtering, EL transitions and launcher passed")
