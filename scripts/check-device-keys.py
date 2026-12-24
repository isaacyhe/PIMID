#!/usr/bin/env python3
"""Every setting a device can give must reach a run that also has a host.

The loader reads a device's keys into a configuration of its own; a run with a
host then takes them over field by field (adoptSystemDeviceNodes, and the node
fields of the adoption block). A field with no such line keeps its default
without a message. This check lists the fields the loader assigns that are
neither copied nor named below with the reason. Exit 1 if there are any.
"""
import re
import sys
from pathlib import Path

KNOWN = {
    "cu_model": "becomes cu_spec, per node", "cu_preset": "becomes cu_spec, per node", "cu_cycles": "becomes cu_spec, per node",
    "xl_given": "becomes xl_spec, per node", "xl_enabled": "becomes xl_spec, per node", "xl_preset": "becomes xl_spec, per node",
    "xl_user": "becomes xl_spec, per node",
    "l2_count": "refused under a device with a message",
    "noc_cycle_accurate": "from noc.model, applied in the adoption block", "noc_mlp_model": "from noc.model, applied in the adoption block",
}
OPEN = {
    "isa_profile_file": "pim.pe.isa_profile under a device of a run with a host: not examined yet",
    "pg_cache": "cache.pg under a device of a run with a host: the flag is the run's, the host's caches would follow it; not decided",
}


def main() -> int:
    path = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parent.parent / "src" / "main.cpp"
    lines = path.read_text().split("\n")
    first = next(i for i, l in enumerate(lines) if l.startswith("static int parseComputeUnitKey"))
    start = next(i for i, l in enumerate(lines) if l.startswith("static void adoptSystemDeviceNodes"))
    end = next(i for i in range(start + 1, len(lines)) if lines[i].startswith("}"))
    copied = set(re.findall(r"config\.(\w+)", "\n".join(lines[start:end])))
    rest = "\n".join(lines[:first] + lines[end:])
    read = {}
    for i in range(first, start):
        for m in re.finditer(r"(?:^|[^\w.>])config\.(\w+)(?:\[[^\]]*\])?\s*=[^=]", lines[i]):
            read.setdefault(m[1], i + 1)
    lost = [f for f in read if f not in copied and f not in KNOWN and f not in OPEN
            and not re.search(r"(?:dev|node|nd|d|n)(?:->|\.)" + f + r"\b", rest)]
    for f in lost:
        print(f"{path.name}:{read[f]}: config.{f} is read from a device's keys and lost in a run with a host")
    for f, why in OPEN.items():
        if f in read and f not in copied:
            print(f"open: {f}: {why}")
    print(f"{len(read)} fields read, {len(lost)} lost")
    return 1 if lost else 0


if __name__ == "__main__":
    sys.exit(main())
