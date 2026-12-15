#!/usr/bin/env python3
"""Inject G4 hakios-metal-probe + sweet-deployd + launchd registration into a mounted HFS+ iOS root.

  sudo python3 tools/inject-g4-root.py /mnt/iosroot
"""
import os
import plistlib
import shutil
import sys

PROBE_SRC = "/home/shenli/work1/ref/ios-mh2lm/gpu/hakios-metal/out/ios/hakios-metal-probe"
DEPLOYD_SRC = "/home/shenli/work1/out/sweet-deployd/sweet-deployd-ios"
TOKEN_VALUE = "mh2lm-sweet-dev-2026\n"


def install_file(src: str, dst: str, mode: int, uid: int = 0, gid: int = 0):
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    shutil.copy2(src, dst)
    os.chown(dst, uid, gid)
    os.chmod(dst, mode)
    print(f"installed {dst} ({os.path.getsize(dst)} bytes, mode {oct(mode)})")


def main():
    if len(sys.argv) != 2:
        sys.exit(f"usage: {sys.argv[0]} MOUNTED_IOS_ROOT")
    root = sys.argv[1]
    lp = os.path.join(root, "System/Library/xpc/launchd.plist")
    if not os.path.isfile(lp):
        sys.exit(f"error: {lp} not found (is the HFS+ iOS root mounted at {root}?)")

    # 1. Install binaries
    install_file(PROBE_SRC, os.path.join(root, "usr/local/bin/hakios-metal-probe"), 0o755)
    install_file(DEPLOYD_SRC, os.path.join(root, "usr/local/bin/sweet-deployd"), 0o755)

    # 2. Install token and shader cache directory
    tok_path = os.path.join(root, "private/var/db/sweet-deployd.token")
    os.makedirs(os.path.dirname(tok_path), exist_ok=True)
    with open(tok_path, "w") as f:
        f.write(TOKEN_VALUE)
    os.chown(tok_path, 0, 0)
    os.chmod(tok_path, 0o600)
    print(f"installed {tok_path} (mode 0600)")

    cache_dir = os.path.join(root, "private/var/db/hakios-metal-cache")
    os.makedirs(cache_dir, exist_ok=True)
    os.chown(cache_dir, 0, 0)
    os.chmod(cache_dir, 0o1777)
    print(f"prepared {cache_dir} (mode 1777)")

    # 3. Register com.sweet.deployd in /System/Library/xpc/launchd.plist
    st = os.stat(lp)
    with open(lp, "rb") as f:
        plist = plistlib.load(f)
    jobs = plist["LaunchDaemons"]
    job_key = "/System/Library/LaunchDaemons/com.sweet.deployd.plist"
    jobs[job_key] = {
        "Label": "com.sweet.deployd",
        "ProgramArguments": ["/usr/local/bin/sweet-deployd"],
        "RunAtLoad": True,
        "KeepAlive": True,
        "UserName": "root",
        "StandardOutPath": "/dev/console",
        "StandardErrorPath": "/dev/console",
    }
    with open(lp, "wb") as f:
        plistlib.dump(plist, f, fmt=plistlib.FMT_BINARY)
    os.chown(lp, st.st_uid, st.st_gid)
    os.chmod(lp, st.st_mode & 0o7777)
    print(f"registered com.sweet.deployd in {lp}")


if __name__ == "__main__":
    main()
