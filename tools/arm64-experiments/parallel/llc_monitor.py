"""Read existing Linux L3 monitors without creating groups or moving tasks.

A CTRL_MON counter includes its MON children (Linux resctrl documentation,
https://docs.kernel.org/filesystems/resctrl.html). Visible counters measure
monitored cache lines, not the benchmark's share or all physical cache lines.
"""

from concurrent.futures import ThreadPoolExecutor, wait
from pathlib import Path
import re
import time


CPU_ROOT = Path('/sys/devices/system/cpu')
RESCTRL = Path('/sys/fs/resctrl')


def _read(path):
    try:
        return path.read_text(encoding='ascii').strip()
    except (OSError, UnicodeError):
        return ''


def _number(value):
    # "Unavailable" and "Error" are valid resctrl responses, distinct from 0.
    return int(value) if re.fullmatch(r'[0-9]{1,20}', value) else None


def _capacity(value):
    match = re.fullmatch(r'([0-9]{1,12})([KMG]?)', value.upper())
    if match:
        return int(match[1]) * (1024 ** ('', 'K', 'M', 'G').index(match[2])) or None
    return None


def _shared(value, cpu):
    result = set()
    for part in value.split(','):
        left, sep, right = part.partition('-')
        lo, hi = _number(left), _number(right if sep else left)
        if lo is None or hi is None or not lo <= hi < 1048576:
            return ()
        result.update(range(lo, hi + 1))
    return tuple(sorted(result)) if cpu in result else ()


def _topology(cpu):
    cache = CPU_ROOT / f'cpu{cpu}' / 'cache'
    # Linux indices are enumeration order. The shared L3 is often index3.
    try:
        indices = [p for p in cache.iterdir() if re.fullmatch(r'index[0-9]+', p.name)]
    except OSError:
        indices = []
    for index in indices:
        if _read(index / 'level') == '3' and _read(index / 'type') in ('Unified', 'Data'):
            return (_number(_read(index / 'id')), _capacity(_read(index / 'size')),
                    _shared(_read(index / 'shared_cpu_list'), cpu))
    return None, None, ()


def _groups(path):
    try:
        return [p for p in path.iterdir() if p.name not in ('info', 'mon_data', 'mon_groups')
                and not p.is_symlink() and p.is_dir()]
    except OSError:
        return None


def _counter(group, domain):
    return _number(_read(group / 'mon_data' / f'mon_L3_{domain:02d}' / 'llc_occupancy'))


def _occupancy(domain, groups):
    # Read each top-level control group exactly once per cache domain. Only
    # if its aggregate is unavailable can we use the visible child counters.
    values = []
    complete = groups is not None
    for group in [RESCTRL, *(groups or [])]:
        count = _counter(group, domain)
        if count is not None:
            values.append(count)
            continue
        complete = False
        for child in _groups(group / 'mon_groups') or []:
            count = _counter(child, domain)
            if count is not None:
                values.append(count)
    return sum(values) if values else None, complete


def snapshot(cpus: list[int]) -> dict:
    """Return anonymous L3-domain samples for selected logical CPUs.

    'available' means all visible control-group aggregates could be read.
    'partial' reports only their known subset, a lower-bound estimate for
    stable groups. Reads across groups are sequential, not atomic.
    'unavailable' has null occupancy. A missing cache ID is never inferred
    from a CPU or NUMA node number. No task IDs or group names are retained.
    """
    if not cpus or any(type(cpu) is not int or cpu < 0 for cpu in cpus):
        raise ValueError('expected nonnegative logical CPU IDs')
    selected = sorted(set(cpus))
    by_cache = {}
    for cpu in selected:
        domain, size, shared = _topology(cpu)
        key = domain, size, shared, None if shared else cpu
        by_cache.setdefault(key, []).append(cpu)

    groups = _groups(RESCTRL)
    domains = []
    for (domain, size, shared, _), members in by_cache.items():
        used, complete = None, False
        # Conflicting cache descriptions may reflect topology changes.
        if domain is not None and size and shared and sum(key[0] == domain for key in by_cache) == 1:
            used, complete = _occupancy(domain, groups)
        if used is None or used > size:
            # Reject impossible readings rather than pretending 100% usage.
            used, percent, status = None, None, 'unavailable'
        else:
            percent = 100 * used / size
            status = 'available' if complete else 'partial'
        domains.append(dict(id=domain, cpus=members, shared_cpus=list(shared), capacity_bytes=size,
                            occupancy_bytes=used, occupancy_pct=percent, status=status,
                            scope='resctrl_visible' if used is not None else 'unavailable'))
    states = {d['status'] for d in domains}
    return dict(cpus=selected, status=states.pop() if len(states) == 1 else 'partial', domains=domains)


def observe(cpus, run):
    """Sample existing monitor groups while a native invocation is alive.

    Timestamps share parallel.c's clock. A sample can span setup or teardown
    and is never assumed to measure only the ROI or only the captured process.
    """
    before = snapshot(cpus)
    samples = []
    if before['status'] == 'unavailable':
        text = run()
    else:
        with ThreadPoolExecutor(max_workers=1) as pool:
            future = pool.submit(run)
            while len(samples) < 64 and not wait([future], timeout=.020).done:
                start = time.clock_gettime_ns(time.CLOCK_MONOTONIC_RAW)
                state = snapshot(cpus)
                end = time.clock_gettime_ns(time.CLOCK_MONOTONIC_RAW)
                if not future.done():
                    samples.append(dict(start_ns=start, end_ns=end, snapshot=state))
            text = future.result()
    result = dict(before=before, after=snapshot(cpus))
    if samples:
        result['during'] = samples
    return text, result
