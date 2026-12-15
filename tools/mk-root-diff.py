#!/usr/bin/env python3
"""Generate a verified 4 KiB block-diff bundle between two equal-sized HFS+ root images.

  mk-root-diff.py OLD.img NEW.img OUT_DIR

Outputs in OUT_DIR:
  manifest.json  - run list with block index, count, old_sha256, new_sha256, data_offset
  new.bin        - concatenated new blocks for -Mode Apply
  old.bin        - concatenated old blocks for -Mode Revert
"""
import argparse
import hashlib
import json
import os
import sys

BS = 4096
STEP_BLOCKS = (8 << 20) // BS  # 8 MiB streaming window


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("old_img")
    ap.add_argument("new_img")
    ap.add_argument("out_dir")
    a = ap.parse_args()

    size = os.path.getsize(a.new_img)
    if os.path.getsize(a.old_img) != size or size % BS != 0:
        sys.exit("error: old and new images must have the exact same size (multiple of 4096)")
    nblocks = size // BS

    runs = []  # list of [start_block, count]
    with open(a.old_img, "rb") as fo, open(a.new_img, "rb") as fn:
        for base in range(0, nblocks, STEP_BLOCKS):
            n = min(STEP_BLOCKS, nblocks - base)
            bo = fo.read(n * BS)
            bn = fn.read(n * BS)
            if bo == bn:
                continue
            for i in range(n):
                s = i * BS
                e = s + BS
                if bo[s:e] != bn[s:e]:
                    blk = base + i
                    if runs and runs[-1][0] + runs[-1][1] == blk and runs[-1][1] < 2048:
                        runs[-1][1] += 1
                    else:
                        runs.append([blk, 1])

    os.makedirs(a.out_dir, exist_ok=True)
    new_path = os.path.join(a.out_dir, "new.bin")
    old_path = os.path.join(a.out_dir, "old.bin")
    manifest_path = os.path.join(a.out_dir, "manifest.json")

    manifest_runs = []
    data_offset = 0
    total_blocks = 0
    with open(a.old_img, "rb") as fo, open(a.new_img, "rb") as fn, \
         open(old_path, "wb") as out_old, open(new_path, "wb") as out_new:
        for blk, cnt in runs:
            off = blk * BS
            nbytes = cnt * BS
            fo.seek(off)
            fn.seek(off)
            old_data = fo.read(nbytes)
            new_data = fn.read(nbytes)
            assert len(old_data) == nbytes and len(new_data) == nbytes
            out_old.write(old_data)
            out_new.write(new_data)
            manifest_runs.append({
                "block": blk,
                "count": cnt,
                "data_offset": data_offset,
                "old_sha256": hashlib.sha256(old_data).hexdigest(),
                "new_sha256": hashlib.sha256(new_data).hexdigest(),
            })
            data_offset += nbytes
            total_blocks += cnt

    manifest = {
        "block_size": BS,
        "volume_bytes": size,
        "total_changed_blocks": total_blocks,
        "total_changed_bytes": data_offset,
        "run_count": len(manifest_runs),
        "runs": manifest_runs,
    }
    with open(manifest_path, "w") as mf:
        json.dump(manifest, mf, indent=2)

    print(f"diff ready in {a.out_dir}: {total_blocks} blocks ({data_offset / (1024*1024):.2f} MiB) in {len(manifest_runs)} runs")


if __name__ == "__main__":
    main()
