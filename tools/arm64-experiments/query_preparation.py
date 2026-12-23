"""Reconstruct the Query prepare() data lines from ELF objects and guest page mappings."""
import struct
import subprocess

try:
    from compression import zstd  # Python 3.14+
except ImportError:
    zstd = None

from compare import check

PAGE = 4096
LINE = 64
# Exact dimensions and order of the arrays initialized in workload.c.
ITEMS = ('keys', 'amounts', 'weights', 'scores')
SIZES = {'table': 32768 * 4, **{key: 8192 * 4 for key in ITEMS}}


def query_objects(elf):
    """Accept only the static, unstripped AArch64 ELF layout produced by capture.py."""
    section = struct.Struct('<IIQQQQIIQQ')
    symbol = struct.Struct('<IBBHQQ')
    check(len(elf) >= 64 and elf[:7] == b'\x7fELF\x02\x01\x01'
          and struct.unpack_from('<HH', elf, 16) == (2, 183), 'expected a little-endian AArch64 executable')
    offset, = struct.unpack_from('<Q', elf, 40)
    stride, count = struct.unpack_from('<HH', elf, 58)
    check(stride == section.size and count and offset + count * stride <= len(elf), 'invalid ELF section headers')
    sections = [section.unpack_from(elf, offset + i * stride) for i in range(count)]

    def data(entry):
        start, size = entry[4:6]
        check(start + size <= len(elf), 'truncated ELF section')
        return elf[start:start + size]

    objects = {}
    for entry in sections:
        if entry[1] != 2:  # SHT_SYMTAB
            continue
        check(entry[9] == symbol.size and entry[5] % symbol.size == 0 and entry[6] < count
              and sections[entry[6]][1] == 3, 'invalid ELF symbol table')
        names = data(sections[entry[6]])
        for start, info, _, index, address, size in symbol.iter_unpack(data(entry)):
            end = names.find(b'\0', start)
            check(end >= 0, 'unterminated ELF symbol')
            key = names[start:end].decode('ascii', 'replace')
            if key not in SIZES:
                continue
            check(key not in objects and info == 1 and 0 < index < count and size == SIZES[key] and address % 4 == 0,
                  f'unexpected or duplicate Query object: {key}')
            sec = sections[index]
            check(sec[1] == 8 and sec[2] & 3 == 3 and sec[3] <= address and address + size <= sec[3] + sec[5],
                  f'expected a writable BSS object: {key}')
            objects[key] = address
    check(objects.keys() == SIZES.keys(), 'missing Query symbols, use the original unstripped ELF')
    intervals = sorted((addr, addr + SIZES[key]) for key, addr in objects.items())
    check(all(a[1] <= b[0] for a, b in zip(intervals, intervals[1:])), 'overlapping Query objects')
    return objects


def page_map(stream, count, wanted):
    """Check v2 VA/PA pairs for the pages containing the five known objects.

    No ROI hit, frequency, cache access order or data value chooses which lines
    to install. The window supplies only the virtual-to-physical page map.
    """
    # inc/trace_instruction.h and inc/aarch64_trace.h. Address slots are
    # stores then loads, while widths and validity masks are loads then stores.
    record = struct.Struct('<16x12Q6BB2xB26x4B2xH356x')
    mappings, asid = {}, None
    left = count
    while left:
        n = min(2048, left)
        block = stream.read(n * record.size)
        check(len(block) == n * record.size, 'truncated Query trace')
        left -= n
        for fields in record.iter_unpack(block):
            privilege, flags, reads, writes, io_reads, io_writes, context = fields[18:]
            check(not privilege and flags & 0x34 == 0x34 and not flags & 0x40,
                  'expected user AArch64 v2 records with ASID and only base memory slots')
            check(asid in (None, context), 'multiple address spaces in Query')
            asid = context
            for slot in range(6):
                va = fields[slot]
                page, offset = divmod(va, PAGE)
                if page not in wanted:
                    continue
                pa = fields[slot + 6]
                size = fields[12 + (slot + 4) % 6]
                valid, mmio, bit = (writes, io_writes, 1 << slot) if slot < 2 else (reads, io_reads, 1 << (slot - 2))
                check(valid & bit and not mmio & bit and pa % PAGE == offset and 0 < size <= 64
                      and offset + size <= PAGE, 'missing or inconsistent Query RAM mapping')
                check(mappings.setdefault(page, pa // PAGE) == pa // PAGE, 'Query page remapped within the ROI')
    check(not stream.read(1), 'unexpected records after Query ROI')
    check(mappings.keys() == wanted, 'incomplete Query page mapping')
    check(len(set(mappings.values())) == len(wanted), 'aliased Query data pages')
    return mappings


def prepare_lines(objects, pages):
    """Emit unique line addresses in source-order first-touch order."""
    lines = {}

    def touch(address):
        page, offset = divmod(address, PAGE)
        lines[pages[page] * PAGE + (offset // LINE) * LINE] = None

    for offset in range(0, SIZES['table'], 4):
        touch(objects['table'] + offset)
    for offset in range(0, SIZES['keys'], 4):
        for key in ITEMS:
            touch(objects[key] + offset)
    return list(lines)


def query_lines(capture, count, output):
    objects = query_objects((capture / 'query').read_bytes())
    wanted = {page for key, addr in objects.items()
              for page in range(addr // PAGE, (addr + SIZES[key] - 1) // PAGE + 1)}
    trace = capture / 'results/trace_vcpu0.champsim2.zst'
    if zstd is not None:
        with zstd.open(trace, 'rb') as stream:
            pages = page_map(stream, count, wanted)
    else:
        with subprocess.Popen(['zstd', '-dc', '--', trace], stdout=subprocess.PIPE) as proc:
            with proc.stdout:
                pages = page_map(proc.stdout, count, wanted)
            check(proc.wait() == 0, 'failed to decompress Query trace')
    lines = prepare_lines(objects, pages)
    with output.open('x', encoding='ascii', newline='\n') as stream:
        stream.writelines(f'{line:#x}\n' for line in lines)
    return len(lines)
