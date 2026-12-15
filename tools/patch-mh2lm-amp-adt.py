#!/usr/bin/env python3
"""Surgically patch /cpus/cpu0..cpu7 in an MH2LM ADT for SM8150 AMP Big.LITTLE.

Preserves EVERY non-/cpus node (including /arm-io/dispcc, /arm-io/mdss, GIC,
GPU, UFS, Wi-Fi, Battery, Touch, /chosen) byte-for-byte identical.

SM8150 Kryo 485 AMP layout:
  - cpu0..3 (Silver A55): cluster-type = 'E' (0x45), cluster-id = 0, cluster-core-id = 0..3
  - cpu4..7 (Gold+Prime A76): cluster-type = 'P' (0x50), cluster-id = 1, cluster-core-id = 0..3
"""
import argparse
import struct
import sys
from pathlib import Path

TOOLS_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS_DIR))
import adt  # noqa: E402


def u32(v: int) -> bytes:
    return struct.pack("<I", v)


def set_prop(node: adt.Node, name: str, val: bytes) -> None:
    for i, (k, flags, _) in enumerate(node.props):
        if k == name:
            node.props[i] = (name, flags, val)
            return
    node.props.append((name, 0, val))


def patch_amp_cpus(blob: bytes) -> bytes:
    root, end = adt.parse(blob)
    if end != len(blob):
        raise ValueError(f"ADT trailing bytes: parsed {end} != {len(blob)}")

    # Snapshot serialized bytes of every non-/cpus top-level child for strict byte-identity proof
    non_cpu_before = {
        c.name: adt.serialize(c)
        for c in root.children
        if c.name != "cpus"
    }

    cpus_node = next((c for c in root.children if c.name == "cpus"), None)
    if cpus_node is None:
        raise ValueError("ADT missing /cpus node")

    seen = set()
    for child in cpus_node.children:
        cname = child.name
        if not cname.startswith("cpu"):
            continue
        idx = int(cname[3:])
        seen.add(idx)
        if idx < 4:
            ctype = ord("E")
            cid = 0
            core_in_cluster = idx
        else:
            ctype = ord("P")
            cid = 1
            core_in_cluster = idx - 4
        set_prop(child, "cluster-type", u32(ctype))
        set_prop(child, "cluster-id", u32(cid))
        set_prop(child, "die-cluster-id", u32(cid))
        set_prop(child, "cluster-core-id", u32(core_in_cluster))

    if seen != set(range(8)):
        raise ValueError(f"Expected cpu0..cpu7, found {sorted(seen)}")

    out_blob = adt.serialize(root)

    # Re-parse and verify every invariant
    root2, end2 = adt.parse(out_blob)
    assert end2 == len(out_blob), "Reparsed ADT length mismatch"
    non_cpu_after = {
        c.name: adt.serialize(c)
        for c in root2.children
        if c.name != "cpus"
    }
    assert non_cpu_before == non_cpu_after, "Non-/cpus ADT nodes mutated!"

    cpus2 = next(c for c in root2.children if c.name == "cpus")
    for idx in range(8):
        cn = next(c for c in cpus2.children if c.name == f"cpu{idx}")
        exp_type = ord("E") if idx < 4 else ord("P")
        exp_cid = 0 if idx < 4 else 1
        exp_core = idx if idx < 4 else idx - 4
        assert struct.unpack("<I", cn.prop("cluster-type"))[0] == exp_type
        assert struct.unpack("<I", cn.prop("cluster-id"))[0] == exp_cid
        assert struct.unpack("<I", cn.prop("die-cluster-id"))[0] == exp_cid
        assert struct.unpack("<I", cn.prop("cluster-core-id"))[0] == exp_core
        assert struct.unpack("<I", cn.prop("reg"))[0] == (idx << 8)

    return out_blob


def main() -> int:
    ap = argparse.ArgumentParser(description="Patch MH2LM ADT /cpus for AMP Big.LITTLE")
    ap.add_argument("in_adt", type=Path)
    ap.add_argument("out_adt", type=Path)
    args = ap.parse_args()

    in_bytes = args.in_adt.read_bytes()
    out_bytes = patch_amp_cpus(in_bytes)
    args.out_adt.write_bytes(out_bytes)
    print(f"PASS: patched {args.in_adt} ({len(in_bytes)} B) -> {args.out_adt} ({len(out_bytes)} B) | E=cpu0..3 P=cpu4..7 | non-/cpus byte-identical")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
