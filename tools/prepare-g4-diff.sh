#!/usr/bin/env bash
# Mount the repaired g4work HFS+ image, inject hakios-metal-probe + sweet-deployd,
# verify fsck.hfsplus -f -n, and generate the verified 4 KiB block-diff bundle.
#
# Run in WSL2:
#   sudo bash /home/shenli/work1/ref/ios-mh2lm/tools/prepare-g4-diff.sh
set -euo pipefail

BASE="/home/shenli/work1/out-root/ios16-root-20H392-g4base-pulled.img"
WORK="/home/shenli/work1/out-root/ios16-root-20H392-g4work.img"
DIFF="/home/shenli/work1/out-root/diff-g4"
MNT="/tmp/mh2lm-g4-mnt"
REPO="/home/shenli/work1/ref/ios-mh2lm"

if [ "$(id -u)" -ne 0 ]; then
    echo "ERROR: please run with sudo: sudo bash $0" >&2
    exit 1
fi

cleanup() {
    if mountpoint -q "$MNT"; then
        sync
        umount "$MNT"
    fi
    rmdir "$MNT" 2>/dev/null || true
}
trap cleanup EXIT

mkdir -p "$MNT"
echo "[1/4] Mounting $WORK read-write at $MNT ..."
mount -t hfsplus -o loop,force "$WORK" "$MNT"

echo "[2/4] Injecting hakios-metal-probe + sweet-deployd + launchd registration ..."
python3 "$REPO/tools/inject-g4-root.py" "$MNT"

echo "[3/4] Unmounting and verifying HFS+ integrity ..."
sync
umount "$MNT"
fsck.hfsplus -f -n "$WORK"

echo "[4/4] Generating verified 4 KiB block-diff bundle in $DIFF ..."
rm -rf "$DIFF"
python3 "$REPO/tools/mk-root-diff.py" "$BASE" "$WORK" "$DIFF"
chown -R shenli:shenli "$DIFF" "$WORK"

echo ""
echo "=== DONE! Next, in Elevated Windows PowerShell (phone in UEFI Mass Storage): ==="
echo 'powershell -ExecutionPolicy Bypass -File \\wsl.localhost\Debian\home\shenli\work1\scratch\p4-flash\push-root-diff.ps1 -Dir \\wsl.localhost\Debian\home\shenli\work1\out-root\diff-g4 -Mode Check'
echo 'powershell -ExecutionPolicy Bypass -File \\wsl.localhost\Debian\home\shenli\work1\scratch\p4-flash\push-root-diff.ps1 -Dir \\wsl.localhost\Debian\home\shenli\work1\out-root\diff-g4 -Mode Apply'
