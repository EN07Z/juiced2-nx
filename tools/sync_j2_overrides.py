#!/usr/bin/env python3
"""Sync JUICED2_OVERRIDE_<ID> defines in app/src/cpu/banjo_hot_shard_*.cpp
to match whichever app/generated/hot/banjo_hot_bulk_<k>.inc includes n_<ID>.h."""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent / "app"
OV_HDR = ROOT / "src/cpu/hot/banjo_hot_overrides.h"


def main() -> int:
    ov_text = OV_HDR.read_text(encoding="utf-8")
    overrides = sorted(set(re.findall(r"JUICED2_OVERRIDE_([0-9A-Fa-f]+)", ov_text)))
    found = {}
    for k in range(12):
        inc = (ROOT / f"generated/hot/banjo_hot_bulk_{k}.inc").read_text(encoding="utf-8")
        shard_ovs = [oid for oid in overrides if f"n_{oid}.h" in inc]
        for oid in shard_ovs:
            found[oid] = k
        cpp = ROOT / f"src/cpu/banjo_hot_shard_{k}.cpp"
        lines = [
            f"// banjo-nx (2026-10-22): bulk localized copies, shard {k} of 12 (tools/localize_native.py --bulk writes",
            f"// app/generated/hot/banjo_hot_bulk_{k}.inc from app/src/cpu/hot/localized_bulk.txt; docs/enhancements.md).",
            '#include "cpu/banjo_hot_prelude.h"',
        ]
        if shard_ovs:
            for oid in shard_ovs:
                lines.append(f"#define JUICED2_OVERRIDE_{oid} 1")
            lines.append('#include "cpu/hot/banjo_hot_overrides.h"')
        lines.append("")
        lines.append(f'#include "hot/banjo_hot_bulk_{k}.inc"')
        new_text = "\n".join(lines) + "\n"
        if not cpp.exists() or cpp.read_text(encoding="utf-8") != new_text:
            cpp.write_text(new_text, encoding="utf-8")
            print(f"updated shard_{k}: {shard_ovs}")
        else:
            print(f"unchanged shard_{k}: {shard_ovs}")
    missing = sorted(set(overrides) - set(found))
    if missing:
        print(f"ERROR: overrides missing from bulk shards: {missing}", file=sys.stderr)
        return 1
    print(f"All {len(found)}/{len(overrides)} JUICED2_OVERRIDE macros synced.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
