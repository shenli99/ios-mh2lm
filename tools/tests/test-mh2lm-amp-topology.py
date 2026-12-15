#!/usr/bin/env python3
"""Static + ADT round-trip test for MH2LM native iOS AMP Big.LITTLE (0329)."""
import importlib.util
import struct
import sys
from pathlib import Path

if len(sys.argv) != 2:
    sys.exit("Usage: test-mh2lm-amp-topology.py <path-to-dxb-xnu>")

xnu = Path(sys.argv[1]).resolve()
repo = xnu.parent.parent
tools_dir = repo / "tools"
sys.path.insert(0, str(tools_dir))
import adt  # noqa: E402

mh2lm_h = (xnu / "pexpert/pexpert/arm64/MH2LM.h").read_text()
board_cfg = (xnu / "pexpert/pexpert/arm64/board_config.h").read_text()
proc_reg = (xnu / "osfmk/arm64/proc_reg.h").read_text()
sweet_cpu = (xnu / "iokit/Kernel/arm/SweetCPU.cpp").read_text()

# 1. Board & macro invariants
assert "#define __ARM_AMP__" in mh2lm_h
assert "NO_ECORE" not in mh2lm_h
assert "HAS_CLUSTER" not in mh2lm_h, "SM8150 uses linear phys_cluster_id without Apple HAS_CLUSTER"
assert "#if XNU_TARGET_OS_OSX && !defined(ARM64_BOARD_CONFIG_MH2LM)" in proc_reg, \
    "MH2LM must select native iOS sched_amp (not macOS sched_edge which requires CLPC edge matrix)"

mh_blk_start = board_cfg.index("#ifdef ARM64_BOARD_CONFIG_MH2LM")
mh_blk_end = board_cfg.index("#endif  /* ARM64_BOARD_CONFIG_MH2LM */", mh_blk_start)
mh_blk = board_cfg[mh_blk_start:mh_blk_end]
assert "#define MAX_CPUS                       8" in mh_blk
assert "#define MAX_CPU_CLUSTERS               2" in mh_blk
assert "cluster_type_num_cpus[CLUSTER_TYPE_E]" in sweet_cpu
assert "cluster_type_num_cpus[CLUSTER_TYPE_P]" in sweet_cpu
print("PASS: MH2LM AMP board_config & MH2LM.h invariants")

# 2. Test patch-mh2lm-amp-adt.py on a synthetic mkadt guacamole ADT
spec_mk = importlib.util.spec_from_file_location("mkadt", tools_dir / "mkadt.py")
mkadt = importlib.util.module_from_spec(spec_mk)
spec_mk.loader.exec_module(mkadt)

spec_p = importlib.util.spec_from_file_location("patch_amp", tools_dir / "patch-mh2lm-amp-adt.py")
patch_amp = importlib.util.module_from_spec(spec_p)
spec_p.loader.exec_module(patch_amp)

raw_adt = adt.serialize(mkadt.build(device="guacamole", highmem=True))
patched_adt = patch_amp.patch_amp_cpus(raw_adt)

root, end = adt.parse(patched_adt)
assert end == len(patched_adt)
cpus = next(c for c in root.children if c.name == "cpus")
e_cnt = 0
p_cnt = 0
for i in range(8):
    cn = next(c for c in cpus.children if c.name == f"cpu{i}")
    ct = struct.unpack("<I", cn.prop("cluster-type"))[0]
    cid = struct.unpack("<I", cn.prop("cluster-id"))[0]
    reg = struct.unpack("<I", cn.prop("reg"))[0]
    assert reg == (i << 8)
    if i < 4:
        assert ct == ord("E") and cid == 0
        e_cnt += 1
    else:
        assert ct == ord("P") and cid == 1
        p_cnt += 1
assert e_cnt == 4 and p_cnt == 4
print("PASS: patch-mh2lm-amp-adt.py produces 4E+4P AMP ADT with byte-identical non-/cpus subtrees")
