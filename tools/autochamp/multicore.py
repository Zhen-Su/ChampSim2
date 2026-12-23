"""Expand a single-core runtime profile to homogeneous ChampSim cores."""

import json
import math
import re
import tomllib


def core_count(value):
    if type(value) is not int or not 1 <= value <= 255:
        raise ValueError("cores must be an integer in 1..255")
    return value


def _flatten(table, prefix=""):
    for key, value in table.items():
        if not re.fullmatch(r"[A-Za-z0-9_-]+", key):
            raise ValueError(f"Expected a bare model option or table name, got {key!r}")
        path = prefix + key
        if isinstance(value, dict):
            yield from _flatten(value, path + ".")
        elif (type(value) in (bool, str) or (type(value) is int and -(2**63) <= value < 2**63)
              or (type(value) is float and math.isfinite(value))):
            yield path, value
        else:
            raise ValueError(f"{path} must be a TOML boolean, string, finite number or signed 64-bit integer")


def _mapping(mapping, cores, nodes):
    entries = [v.strip() for v in str(mapping).split(",")]
    if len(entries) != cores or any(not v.isascii() or not v.isdigit() or int(v) >= nodes for v in entries):
        raise ValueError(f"cpu_to_node needs {cores} comma-separated node IDs in 0..{nodes - 1}")
    return ",".join(str(int(v)) for v in entries)


def expand(profile, cores, cpu_to_node=None, nodes=None):
    """Copy core-private options only. Shared settings appear exactly once."""
    core_count(cores)
    if "meta" in profile or "config" in profile:
        raise ValueError("Use a single-core runtime profile, not a statistics document")
    shared, private = {}, {}
    for key, value in _flatten(profile):
        match = re.match(r"^(ooo_cpu|cache|ptw)\.cpu([0-9]+)([._].+)$", key)
        if match:
            if match.group(2) != "0":
                raise ValueError(f"Expected a single-core template but found {key}")
            private[(match.group(1), match.group(3))] = value
        else:
            shared[key] = value
    if not private:
        raise ValueError("No cpu0 settings in the template")

    if nodes is not None or cpu_to_node is not None:
        shared["numa.enabled"] = True
        shared["numa.nodes"] = shared.get("numa.nodes", 4) if nodes is None else nodes
    if cpu_to_node is not None:
        shared["numa.cpu_to_node"] = cpu_to_node
    if shared.get("numa.enabled", False):
        size = shared.get("numa.nodes", 2)
        if type(size) is not int or not 1 <= size <= 64:
            raise ValueError("nodes must be an integer in 1..64")
        mapping = shared.get("numa.cpu_to_node", "")
        if mapping == "" and cpu_to_node is None:
            mapping = ",".join(str(i % size) for i in range(cores))
        shared["numa.cpu_to_node"] = _mapping(mapping, cores, size)

    result = dict(shared)
    for i in range(cores):
        for (base, suffix), value in private.items():
            result[f"{base}.cpu{i}{suffix}"] = value
    # Dotted keys avoid any ambiguity about which section owns a setting.
    lines = [f"# Build with CPPFLAGS=-DCHAMPSIM_CORE_COUNT={cores}"]
    lines.extend(f"{k} = {json.dumps(v, ensure_ascii=False)}" for k, v in result.items())
    text = "\n".join(lines) + "\n"
    tomllib.loads(text)
    return text


def generate(args):
    with args.profile.open("rb") as stream:
        text = expand(tomllib.load(stream), args.cores, args.cpu_to_node, args.nodes)
    with args.output.open("x", encoding="utf-8", newline="\n") as stream:
        stream.write(text)
    print(f"Wrote {args.output} for {args.cores} core(s). Build with CPPFLAGS=-DCHAMPSIM_CORE_COUNT={args.cores}")
    return 0
