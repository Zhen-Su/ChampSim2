"""Check ASID changes in QEMU and in the v2 records produced by raw2champsim."""
import os
from pathlib import Path
import platform
import shutil
import subprocess
import tempfile


PLUGIN = Path(__file__).resolve().parents[1] / "champsim_tracer.so"
CONVERTER = PLUGIN.parent.parent / "converter" / "raw2champsim"
CC = os.getenv("AARCH64_CC", "gcc" if platform.machine() == "aarch64" else "aarch64-linux-gnu-gcc")
QEMU = os.getenv("QEMU_AARCH64", "qemu-system-aarch64")

# First vary the low byte of TTBR0, then select TTBR1 via A1, then
# enable 16-bit ASIDs and switch back. Stop capture before PSCI SYSTEM_OFF.
PROGRAM = """
.text
.global _start
_start:
    mov x0, #(0x1234 << 48)
    msr ttbr0_el1, x0
    isb
    mov x0, #(0xabcd << 48)
    msr ttbr1_el1, x0
    isb
    mov x0, #(1 << 22)
    msr tcr_el1, x0
    isb
    orr x0, x0, #(1 << 36)
    msr tcr_el1, x0
    isb
    mov x0, #(1 << 36)
    msr tcr_el1, x0
    isb
    mov w0, #8
    movk w0, #0x8400, lsl #16
    hvc #0
"""
EXPECTED = [0] * 2 + [0x34] * 6 + [0xcd] * 3 + [0xabcd] * 3 + [0x1234] * 3


def capture(directory, options="", expect_failure=False):
    directory.mkdir(exist_ok=True)
    arg = f"{PLUGIN},outdir={directory},arch=aarch64,vcpus=0,limit={len(EXPECTED)}{options}"
    result = subprocess.run(
        [QEMU, "-M", "virt", "-cpu", "cortex-a72", "-m", "128M", "-smp", "1",
         "-display", "none", "-monitor", "none", "-serial", "none", "-nic", "none",
         "-kernel", str(directory.parent / "switch"), "-no-reboot", "-plugin", arg],
        capture_output=True, text=True, timeout=20)
    # QEMU can exit normally after a plugin callback reports an output error.
    assert bool(result.returncode or "ERROR:" in result.stderr) == expect_failure, result.stderr
    assert not list(directory.glob("*.asid.tmp.*"))


def verify(base, expected):
    sidecar = base.with_suffix(".asid")
    changes = [(i, x) for i, x in enumerate(expected) if not i or x != expected[i - 1]]
    assert sidecar.read_text() == "".join(f"{i} {x}\n" for i, x in changes), sidecar
    raw = base.with_suffix(".raw.zst")
    output = base.with_suffix(".champsim2.zst")
    subprocess.run([CONVERTER, "--asid-map", sidecar, raw, output], check=True, stdout=subprocess.DEVNULL)
    data = subprocess.check_output(["zstd", "-dc", output])
    assert len(data) == len(expected) * 512
    for i, asid in enumerate(expected):
        record = data[i * 512:(i + 1) * 512]
        assert record[121] & 0x20
        assert int.from_bytes(record[154:156], "little") == asid


def check_launcher(root):
    kit = PLUGIN.parent.parent / "scripts/capture-kit/configure_tracer.sh"
    guest = root / "guest.txt"
    guest.write_text("ARCH=aarch64\n")
    for option in ("off", "on", "invalid"):
        directory = root / f"launcher {option}"
        env = dict(os.environ, QEMU=shutil.which(QEMU) or QEMU, PLUGIN=str(PLUGIN),
                   CAPTURE_ASID=option, VCPUS="0", ROTATE="0", LIMIT="1000")
        result = subprocess.run(["bash", kit, guest, directory], env=env, capture_output=True, text=True)
        if option == "invalid":
            assert result.returncode and "CAPTURE_ASID" in result.stderr
            continue
        assert result.returncode == 0, result.stderr
        assert f"CAPTURE_ASID={option}" in (directory / "trace_metadata.txt").read_text().splitlines()
        launcher = directory / "run_trace.sh"
        subprocess.run(["bash", "-n", launcher], check=True)
        assert ("capture_asid=on" in launcher.read_text()) == (option == "on")


def run(root):
    check_launcher(root)
    subprocess.run([CC, "-nostdlib", "-static", "-no-pie", "-Wl,-Ttext=0x40080000",
                    "-Wl,--build-id=none", "-x", "assembler", "-", "-o", root / "switch"],
                   check=True, input=PROGRAM, text=True)
    capture(root / "default")
    assert not list((root / "default").glob("*.asid"))
    enabled = ",capture_asid=on"
    capture(root / "on", enabled)
    verify(root / "on/trace_vcpu0", EXPECTED)
    assert (root / "on/trace_vcpu0.raw.zst").read_bytes() == (root / "default/trace_vcpu0.raw.zst").read_bytes()

    for name, options, starts, length in (
            ("rotate", ",rotate=5", range(0, len(EXPECTED), 5), 5),
            ("sample", ",sample_len=3,sample_gap=2,sample_count=3", range(0, 15, 5), 3)):
        capture(root / name, enabled + options)
        assert len(list((root / name).glob("*.asid"))) == len(starts)
        for chunk, start in enumerate(starts):
            verify(root / name / f"trace_vcpu0_c{chunk:05d}", EXPECTED[start:start + length])

    capture(root / "dormant", enabled + f",trigger={root}/never")
    assert not list((root / "dormant").glob("*.asid"))
    capture(root / "invalid", ",capture_asid=bad", expect_failure=True)
    capture(root / "profile", enabled + ",profile=on", expect_failure=True)
    conflict = root / "existing"
    conflict.mkdir()
    previous = conflict / "trace_vcpu0_c00001.asid"
    previous.write_text("keep\n")
    capture(conflict, enabled + ",rotate=5", expect_failure=True)
    assert previous.read_text() == "keep\n"
    assert len((conflict / "trace_vcpu0_manifest.txt").read_text().splitlines()) == 2
    verify(conflict / "trace_vcpu0_c00000", EXPECTED[:5])


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="champsim-asid-") as temp:
        run(Path(temp))
    print("AArch64 ASID capture and conversion passed")
