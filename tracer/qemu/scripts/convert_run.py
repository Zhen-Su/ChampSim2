#!/usr/bin/env python3
"""Check and convert a completed QEMU capture directory, one stream per file."""
import argparse
from collections import Counter
from dataclasses import dataclass
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile


DEFAULT_CONVERTER = Path(__file__).resolve().parents[1] / "converter/raw2champsim"
PREFIX = r"trace_vcpu(0|[1-9]|1[0-5])"
MANIFEST = PREFIX + r"_manifest\.txt"


@dataclass
class Segment:
    raw: Path
    cpu: int
    kind: str = "single"
    index: int = 0
    start: int = 0
    count: int = None

    @property
    def base(self):
        return self.raw.name[:-len(".raw.zst")]


def check(condition, message):
    if not condition:
        raise ValueError(message)


def regular(path):
    check(path.is_file() and not path.is_symlink(), f"missing or invalid file {path}")
    return path


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def read_manifest(path):
    match = re.fullmatch(MANIFEST, path.name)
    check(match, f"unexpected manifest name {path.name}")
    cpu = int(match[1])
    with regular(path).open(encoding="utf-8") as stream:
        header = re.fullmatch(rf"# vcpu {cpu} (rotation|sampling|filtered) manifest: "
                              r"chunk file start_insn insn_count comp_bytes", stream.readline().strip())
        check(header, f"bad manifest header in {path}")
        end = 0
        for index, line in enumerate(stream):
            where = f"{path.name} line {index + 2}"
            row = line.split()
            check(len(row) == 5 and all(re.fullmatch("[0-9]+", row[i]) for i in (0, 2, 3, 4)),
                  f"invalid row in {where}")
            name = f"trace_vcpu{cpu}_c{index:05d}.raw.zst"
            check(int(row[0]) == index and row[1] == name, f"expected {name} in {where}")
            start, count, size = map(int, row[2:])
            check(count > 0 and start >= end and (header[1] != "rotation" or start == end),
                  f"invalid instruction range in {where}")
            raw = regular(path.parent / name)
            check(raw.stat().st_size == size, f"compressed size mismatch for {name}")
            yield Segment(raw, cpu, header[1], index, start, count)
            end = start + count
        check(end, f"empty manifest {path}")


def read_log(path):
    """Check plugin diagnostics without interpreting arbitrary guest console output."""
    totals = {}
    asids = False
    complete = False
    with regular(path).open(encoding="utf-8", errors="replace") as stream:
        for line in stream:
            if "[champsim_tracer]" not in line:
                continue
            message = line.split("[champsim_tracer]", 1)[1].strip()
            if ("ERROR:" in message or "[output failed]" in message or
                    re.search(r"\b[1-9][0-9]* mem ops dropped\b", message) or
                    "Trigger was never activated" in message or
                    "ROI incomplete" in message or "ROI never started" in message):
                raise ValueError(f"{path.name} indicates capture failure: {message}")
            if message.startswith("ASID capture:"):
                asids = True
            summary = re.match(r"vCPU (\d+): (\d+) insns,", message)
            if summary:
                cpu, n = map(int, summary.groups())
                check(cpu not in totals, f"duplicate vCPU summary in {path}")
                totals[cpu] = n
            if message == "Done.":
                complete = True
    check(complete and totals, f"missing completed plugin summary in {path}")
    return totals, asids


def discover(root, expected, need_asid):
    """Only trust canonical names. Manifest fields never become arbitrary paths."""
    manifests = sorted(root.glob("trace_vcpu*_manifest.txt"))
    raws = set(root.glob("*.raw.zst"))
    check(raws, f"no .raw.zst files in {root}")
    segments = []
    if manifests:
        for path in manifests:
            segments.extend(read_manifest(path))
        check(raws == {s.raw for s in segments}, "unlisted raw file or missing chunk manifest")
    else:
        for raw in raws:
            match = re.fullmatch(PREFIX + r"\.raw\.zst", raw.name)
            check(match, f"unexpected filename or missing manifest for {raw.name}")
            segments.append(Segment(regular(raw), int(match[1])))
    cpus = {s.cpu for s in segments}
    if expected is not None:
        check(cpus == set(expected), "capture metadata or log vCPU set differs from trace files")
    maps = set(root.glob("trace_vcpu*.asid"))
    check(not any(root.glob("trace_vcpu*.asid.tmp.*")), "unfinished ASID map")
    if maps or need_asid:
        check(maps == {root / f"{s.base}.asid" for s in segments}, "missing or orphan ASID map")
        for path in maps:
            regular(path)
    return sorted(segments, key=lambda s: (s.cpu, s.index)), bool(maps)


def convert(segment, output, options, asids):
    src = segment.raw
    dst = output / f"{segment.base}.champsim2.zst"
    command = [options.converter]
    if options.compression_level is not None:
        command += ["--compression-level", str(options.compression_level)]
    if asids:
        sidecar = src.parent / f"{segment.base}.asid"
        command += ["--asid-map", sidecar]
    if options.page_map:
        command += ["--page-map", options.page_map]
        if options.page_size:
            command += ["--page-size", str(options.page_size)]
    result = subprocess.run([*command, src, dst], capture_output=True, text=True, errors="replace")
    check(result.returncode == 0, f"{src.name}: {result.stderr.strip() or 'conversion failed'}")
    report = result.stdout
    check(re.search(rf"^Format:\s+v3, vCPU {segment.cpu}, arch aarch64,", report, re.M),
          f"unexpected raw format or vCPU for {src.name}")

    def counter(label):
        match = re.search(rf"^[ \t]*{re.escape(label)}:[ \t]+(\d+)\b", report, re.M)
        check(match, f"missing {label} in converter report for {src.name}")
        return int(match[1])

    total = counter("Total instructions")
    written = counter("Written instructions")
    bad = counter("Decode failures")
    check(segment.count is None or segment.count == total, f"instruction count mismatch for {src.name}")
    check(written > 0 and total == written and regular(dst).stat().st_size,
          f"unexpected number of output records for {src.name}")
    check(counter("User mode") + counter("Kernel mode") == total,
          f"inconsistent user/kernel count for {src.name}")
    check(not counter("Mem op overflows"), f"memory operations lost in {src.name}")
    check(not bad or options.allow_decode_failures, f"{bad} decode failures in {src.name}")
    if bad:
        print(f"{src.name}: {bad} decode failures", file=sys.stderr)
    log = output / f"{segment.base}.log"
    log.write_text(report.replace(str(dst), dst.name) + result.stderr, encoding="utf-8")
    return dict(vcpu=segment.cpu, kind=segment.kind, chunk=segment.index, start_insn=segment.start,
                raw=src.name, raw_sha256=sha256(src), raw_records=total, written_records=written,
                user=counter("User mode"), kernel=counter("Kernel mode"), decode_failures=bad,
                unresolved_branches=counter("Unresolved branches"), saved_targets=counter("Saved targets"),
                mapped_instructions=counter("Mapped instructions"), mapped_data=counter("Mapped data"),
                mapped_second_pages=counter("Mapped second pages"), output=dst.name, output_bytes=dst.stat().st_size,
                output_sha256=sha256(dst), compression_level=counter("Compression level"), log=log.name,
                asid_map=sidecar.name if asids else None, asid_sha256=sha256(sidecar) if asids else None)


def run(options):
    root, output = options.directory, options.output
    check(root.is_dir(), f"invalid capture directory {root}")
    check(not output.exists() and not output.is_symlink(), f"output already exists: {output}")
    log = options.log
    if not log:
        log = next((root / name for name in ("qemu.log", "capture.log", "plugin.log")
                    if (root / name).exists()), None)
    if log:
        totals, need_asid = read_log(log)
    else:
        print("Warning: no capture log. Plugin drops and output errors cannot be checked.", file=sys.stderr)
        totals, need_asid = None, False

    expected = totals
    meta = root / "trace_metadata.txt"
    if meta.exists():
        fields = dict(line.split("=", 1) for line in regular(meta).read_text().splitlines() if "=" in line)
        need_asid |= fields.get("CAPTURE_ASID") == "on"
        if "VCPUS" in fields:
            bounds = fields["VCPUS"].split("-")
            check(len(bounds) <= 2 and all(b.isdecimal() and int(b) < 16 for b in bounds),
                  f"invalid VCPUS in {meta}")
            expected = range(int(bounds[0]), int(bounds[-1]) + 1)
            check(totals is None or set(totals) == set(expected), "metadata and log vCPUs differ")
    segments, asids = discover(root, expected, need_asid or options.require_asid)
    page_hash = sha256(regular(options.page_map)) if options.page_map else None
    with tempfile.TemporaryDirectory(prefix=".convert-", dir=output.parent) as tmp:
        dest = Path(tmp)
        entries = [convert(s, dest, options, asids) for s in segments]
        counts = Counter()
        for entry in entries:
            counts[entry["vcpu"]] += entry["raw_records"]
        check(totals is None or dict(counts) == totals, "vCPU totals differ from capture log")
        report = dict(trace_version=2, source=str(root.resolve()), capture_log=str(log.resolve()) if log else None,
                      page_map=str(options.page_map.resolve()) if options.page_map else None,
                      page_map_sha256=page_hash,
                      page_size=(options.page_size or 4096) if options.page_map else None,
                      segments=entries)
        (dest / "manifest.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        check(not output.exists() and not output.is_symlink(), f"output already exists: {output}")
        dest.rename(output)
    print(f"Converted {len(entries)} independent streams. Manifest: {output / 'manifest.json'}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("-o", "--output", required=True, type=Path, help="new directory")
    parser.add_argument("--converter", type=Path, default=DEFAULT_CONVERTER)
    parser.add_argument("--log", type=Path, help="plugin stderr, normally qemu.log")
    parser.add_argument("--require-asid", action="store_true", help="require a map for every file")
    parser.add_argument("--page-map", type=Path, help="static address map shared by this capture")
    parser.add_argument("--page-size", type=int, choices=[4096, 16384, 65536])
    parser.add_argument("--compression-level", type=int, choices=range(1, 20), metavar="N",
                        help="zstd level for each output trace, 1 to 19 (default 19)")
    parser.add_argument("--allow-decode-failures", action="store_true")
    args = parser.parse_args()
    args.converter = args.converter.resolve()
    if args.page_size and not args.page_map:
        parser.error("--page-size requires --page-map")
    try:
        run(args)
    except (ValueError, OSError) as error:
        parser.exit(1, f"Error: {error}\n")


if __name__ == "__main__":
    main()
