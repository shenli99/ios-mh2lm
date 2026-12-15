#!/usr/bin/env python3
"""
metal-prof.py — Live-toggleable per-frame latency profiler & analyzer for HakiosMetal (MH2LM).

Works without rebooting or restarting processes (backboardd, SpringBoard, com.apple.WebKit.GPU,
MobileSafari, etc.) via /private/var/tmp/hakios-prof/ctrl + Darwin notifyd ("com.hakios.metal.prof").

Commands:
  start   [--proc SUBSTR] [--passes] [--draws] [--max-rows N]
  stop
  status
  pull    <out-dir> [--spike MS] [--top N]
  analyze <file.tsv ...> [--spike MS] [--top N]
"""

import argparse
import glob
import math
import os
import subprocess
import sys
import tempfile
import time

DEFAULT_HOST = "192.168.1.102"
DEFAULT_PORT = 7722
DEFAULT_TOKEN = "mh2lm-sweet-dev-2026"
PROF_DIR = "/private/var/tmp/hakios-prof"
CTRL_PATH = PROF_DIR + "/ctrl"
GEN_PATH = PROF_DIR + "/.gen"
HELPER_REMOTE = "/var/tmp/hm-prof-ctl"

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
SWEET_CTL = os.path.join(SCRIPT_DIR, "sweet-ctl.py")
IOS_SDK = "/home/shenli/work1/out/theos-sdks/iPhoneOS16.5.sdk"

HELPER_C = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <dirent.h>
#include <sys/stat.h>
#include <notify.h>

static void scan_dir(const char *dir, int depth) {
    if (depth > 5) return;
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *de;
    char path[1024];
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
        struct stat st;
        if (lstat(path, &st) != 0) continue;
        if (S_ISREG(st.st_mode)) {
            if (strncmp(de->d_name, "hakios-prof-", 12) == 0 && strstr(de->d_name, ".tsv") != NULL) {
                printf("%s\t%lld\n", path, (long long)st.st_size);
            }
        } else if (S_ISDIR(st.st_mode)) {
            if (depth == 0 || depth == 1 || strcmp(de->d_name, "tmp") == 0 ||
                strcmp(de->d_name, "Data") == 0 || strcmp(de->d_name, "Application") == 0 ||
                strcmp(de->d_name, "PluginKitPlugin") == 0 || strcmp(de->d_name, "InternalDaemon") == 0) {
                scan_dir(path, depth + 1);
            }
        }
    }
    closedir(d);
}

int main(int argc, char **argv) {
    if (argc >= 3 && strcmp(argv[1], "notify") == 0) {
        uint64_t val = strtoull(argv[2], NULL, 0);
        int tok = -1;
        if (notify_register_check("com.hakios.metal.prof", &tok) != NOTIFY_STATUS_OK) {
            fprintf(stderr, "notify_register_check failed\n");
            return 1;
        }
        if (notify_set_state(tok, val) != NOTIFY_STATUS_OK) {
            fprintf(stderr, "notify_set_state failed\n");
            return 1;
        }
        notify_post("com.hakios.metal.prof");
        printf("notify state=0x%llx posted\n", (unsigned long long)val);
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "find") == 0) {
        DIR *d = opendir("/private/var/tmp/hakios-prof");
        if (d) {
            struct dirent *de;
            char path[512];
            while ((de = readdir(d)) != NULL) {
                if (strstr(de->d_name, ".tsv") == NULL) continue;
                snprintf(path, sizeof(path), "/private/var/tmp/hakios-prof/%s", de->d_name);
                struct stat st;
                if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
                    printf("%s\t%lld\n", path, (long long)st.st_size);
                }
            }
            closedir(d);
        }
        scan_dir("/private/var/mobile/Containers/Data", 0);
        return 0;
    }
    fprintf(stderr, "usage: %s notify <u64> | find\n", argv[0]);
    return 2;
}
"""


def run_ctl(args, cfg, check=True, capture=True):
    cmd = [
        sys.executable,
        SWEET_CTL,
        "--host", cfg.host,
        "--port", str(cfg.port),
        "--token", cfg.token,
    ] + args
    res = subprocess.run(cmd, text=True, capture_output=capture)
    if check and res.returncode != 0:
        sys.stderr.write(res.stderr or res.stdout)
        raise SystemExit(res.returncode)
    return res


def ensure_helper(cfg):
    res = run_ctl(["stat", HELPER_REMOTE], cfg, check=False)
    if res.returncode == 0 and "type=-" in res.stdout:
        return
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "hm_prof_ctl.c")
        out = os.path.join(td, "hm-prof-ctl")
        with open(src, "w") as f:
            f.write(HELPER_C)
        cc = [
            "clang-19",
            "--target=arm64-apple-ios16.0",
            "-march=armv8.2-a",
            "-mcpu=cortex-a76",
            "-isysroot", IOS_SDK,
            "-fuse-ld=lld",
            "-O2",
            src,
            "-o", out,
        ]
        subprocess.run(cc, check=True)
        run_ctl(["put", out, HELPER_REMOTE], cfg)
        run_ctl(["chmod", "755", HELPER_REMOTE], cfg)


def cmd_start(cfg):
    ensure_helper(cfg)
    run_ctl(["mkdir", PROF_DIR], cfg, check=False)
    run_ctl(["chmod", "1777", PROF_DIR], cfg)
    gen = 1
    with tempfile.TemporaryDirectory() as td:
        local_gen = os.path.join(td, "gen")
        r = run_ctl(["get", GEN_PATH, local_gen], cfg, check=False)
        if r.returncode == 0:
            try:
                gen = int(open(local_gen).read().strip()) + 1
            except Exception:
                gen = 1
        with open(local_gen, "w") as f:
            f.write(f"{gen}\n")
        run_ctl(["put", local_gen, GEN_PATH], cfg)
        run_ctl(["chmod", "644", GEN_PATH], cfg)

        ctrl_text = (
            f"enable=1 gen={gen} proc={cfg.proc} "
            f"passes={1 if cfg.passes else 0} draws={1 if cfg.draws else 0} "
            f"max_rows={cfg.max_rows}\n"
        )
        local_ctrl = os.path.join(td, "ctrl")
        with open(local_ctrl, "w") as f:
            f.write(ctrl_text)
        run_ctl(["put", local_ctrl, CTRL_PATH], cfg)
        run_ctl(["chmod", "644", CTRL_PATH], cfg)

    nstate = 1 | ((2 if cfg.passes else 0) | (4 if cfg.draws else 0)) | ((gen & 0xFFFF) << 8)
    r = run_ctl(["run", HELPER_REMOTE, "notify", hex(nstate)], cfg)
    print(f"[metal-prof] STARTED gen={gen} proc={cfg.proc} passes={int(cfg.passes)} draws={int(cfg.draws)} max_rows={cfg.max_rows}")
    print(f"[metal-prof] {r.stdout.strip()}")


def cmd_stop(cfg):
    ensure_helper(cfg)
    run_ctl(["rm", CTRL_PATH], cfg, check=False)
    r = run_ctl(["run", HELPER_REMOTE, "notify", "0"], cfg)
    print("[metal-prof] STOPPED (ctrl removed + notify state=0)")
    print(f"[metal-prof] {r.stdout.strip()}")


def cmd_status(cfg):
    ensure_helper(cfg)
    with tempfile.TemporaryDirectory() as td:
        local_ctrl = os.path.join(td, "ctrl")
        r = run_ctl(["get", CTRL_PATH, local_ctrl], cfg, check=False)
        if r.returncode == 0:
            print("[metal-prof] ACTIVE:", open(local_ctrl).read().strip())
        else:
            print("[metal-prof] INACTIVE (no ctrl file)")
    r = run_ctl(["run", HELPER_REMOTE, "find"], cfg)
    lines = [ln for ln in r.stdout.splitlines() if "\t" in ln]
    print(f"[metal-prof] Trace files on device ({len(lines)}):")
    for ln in lines:
        p, sz = ln.split("\t", 1)
        print(f"  {int(sz):8d} B  {p}")


def pct(vals, p):
    if not vals:
        return 0.0
    s = sorted(vals)
    idx = min(len(s) - 1, max(0, int(math.ceil((p / 100.0) * len(s))) - 1))
    return s[idx]


def analyze_file(path, spike_ms=16.0, top_n=12):
    rows = []
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        header = None
        for line in f:
            line = line.rstrip("\r\n")
            if not line:
                continue
            parts = line.split("\t")
            if header is None:
                header = parts
                continue
            if len(parts) < len(header):
                continue
            row = dict(zip(header, parts))
            try:
                rows.append({
                    "seq": int(row["seq"]),
                    "t_create": float(row["t_create_ms"]),
                    "t_commit": float(row["t_commit_ms"]),
                    "t_done": float(row["t_done_ms"]),
                    "gap": float(row["gap_ms"]),
                    "encode": float(row["encode_ms"]),
                    "commit": float(row["commit_ms"]),
                    "gpu": float(row["gpu_ms"]),
                    "lat": float(row["lat_ms"]),
                    "wait": float(row["wait_ms"]),
                    "pso": float(row["pso_ms"]),
                    "pso_n": int(row["pso_n"]),
                    "tex": float(row["tex_ms"]),
                    "tex_n": int(row["tex_n"]),
                    "buf": float(row["buf_ms"]),
                    "buf_n": int(row["buf_n"]),
                    "sh_in": float(row["sh_in_ms"]),
                    "sh_out": float(row["sh_out_ms"]),
                    "bo_new": int(row["bo_new"]),
                    "bo_reuse": int(row["bo_reuse"]),
                    "bo_kb": int(row["bo_kb"]),
                    "passes": int(row["passes"]),
                    "draws": int(row["draws"]),
                    "disp": int(row["disp"]),
                    "copies": int(row["copies"]),
                    "gmem": int(row["gmem"]),
                    "held": int(row["held"]),
                    "present": int(row["present"]),
                    "cpu": int(row["cpu"]),
                    "slow_pass": row.get("slow_pass", "-"),
                })
            except Exception:
                continue

    name = os.path.basename(path)
    print(f"\n==================== {name} ({len(rows)} CBs) ====================")
    if not rows:
        print("  (empty trace)")
        return

    span_s = max(0.001, (rows[-1]["t_done"] - rows[0]["t_create"]) / 1000.0)
    presents = sum(r["present"] for r in rows)
    held_n = sum(r["held"] for r in rows)
    active_gaps = [r["gap"] for r in rows[1:] if 0.0 < r["gap"] < 250.0]
    on_time = sum(1 for g in active_gaps if g <= 20.0)
    late = sum(1 for g in active_gaps if 20.0 < g <= 50.0)
    stalls = sum(1 for g in active_gaps if g > 50.0)

    e_cbs = sum(1 for r in rows if r["cpu"] < 4)
    p_cbs = sum(1 for r in rows if 4 <= r["cpu"] < 8)
    cpu_hist = {}
    for r in rows:
        cpu_hist[r["cpu"]] = cpu_hist.get(r["cpu"], 0) + 1
    cpu_str = " ".join(f"c{c}:{n}" for c, n in sorted(cpu_hist.items()))

    bo_new = sum(r["bo_new"] for r in rows)
    bo_reuse = sum(r["bo_reuse"] for r in rows)
    bo_kb = sum(r["bo_kb"] for r in rows)
    hit_rate = (100.0 * bo_reuse / (bo_new + bo_reuse)) if (bo_new + bo_reuse) else 100.0

    print(f"  Span: {span_s:.2f}s | CBs: {len(rows)} ({len(rows)/span_s:.1f}/s) | Presents: {presents} ({presents/span_s:.1f} FPS) | Held: {held_n}")
    if active_gaps:
        print(f"  Active gaps (<250ms, n={len(active_gaps)}): <=20ms={on_time} ({100*on_time/len(active_gaps):.1f}%), 20-50ms={late}, >50ms={stalls}")
    print(f"  CPUs at commit: P(c4-7)={p_cbs} ({100*p_cbs/len(rows):.1f}%) E(c0-3)={e_cbs} ({100*e_cbs/len(rows):.1f}%) [{cpu_str}]")
    print(f"  BO pool: new={bo_new} ({bo_kb} KB) reuse={bo_reuse} hit={hit_rate:.1f}% | Avg/CB: passes={sum(r['passes'] for r in rows)/len(rows):.1f} draws={sum(r['draws'] for r in rows)/len(rows):.1f} copies={sum(r['copies'] for r in rows)/len(rows):.1f} gmem={sum(r['gmem'] for r in rows)/len(rows):.1f}")

    metrics = [
        ("gap_act", active_gaps),
        ("encode", [r["encode"] for r in rows]),
        ("commit", [r["commit"] for r in rows]),
        ("gpu", [r["gpu"] for r in rows]),
        ("lat", [r["lat"] for r in rows]),
        ("q_wait", [max(0.0, r["lat"] - r["gpu"]) for r in rows]),
        ("waitAPI", [r["wait"] for r in rows if r["wait"] > 0.0]),
        ("pso", [r["pso"] for r in rows if r["pso"] > 0.0]),
        ("tex", [r["tex"] for r in rows if r["tex"] > 0.0]),
        ("buf", [r["buf"] for r in rows if r["buf"] > 0.0]),
        ("sh_in", [r["sh_in"] for r in rows if r["sh_in"] > 0.0]),
        ("sh_out", [r["sh_out"] for r in rows if r["sh_out"] > 0.0]),
    ]
    print(f"  {'metric':<9s} {'count':>6s} {'p50':>7s} {'p90':>7s} {'p95':>7s} {'p99':>7s} {'max':>8s} {'sum_ms':>9s}")
    for label, vals in metrics:
        if not vals:
            continue
        print(f"  {label:<9s} {len(vals):>6d} {pct(vals,50):>7.2f} {pct(vals,90):>7.2f} {pct(vals,95):>7.2f} {pct(vals,99):>7.2f} {max(vals):>8.2f} {sum(vals):>9.1f}")

    # Spikes: either active gap >= spike_ms or wall lat >= spike_ms or encode >= spike_ms
    spikes = [
        r for r in rows
        if (0.0 < r["gap"] < 250.0 and r["gap"] >= spike_ms)
        or r["lat"] >= spike_ms
        or r["encode"] >= spike_ms
        or r["pso"] >= 2.0
    ]
    spikes.sort(key=lambda r: max(r["gap"] if r["gap"] < 250.0 else 0.0, r["lat"], r["encode"]), reverse=True)
    if spikes:
        t0 = rows[0]["t_create"]
        print(f"\n  Top {min(top_n, len(spikes))} spikes (threshold >= {spike_ms:.1f}ms, total {len(spikes)}):")
        print(f"  {'seq':>5s} {'t_s':>6s} {'cpu':>3s} {'gap':>6s} {'enc':>6s} {'com':>5s} {'gpu':>6s} {'lat':>6s} {'wait':>6s} {'pso':>5s} {'tex':>5s} {'sh':>5s} {'boN':>3s} {'drw':>4s} slow_pass")
        for r in spikes[:top_n]:
            sh = r["sh_in"] + r["sh_out"]
            print(
                f"  {r['seq']:>5d} {(r['t_commit']-t0)/1000.0:>6.2f} c{r['cpu']:<2d}"
                f" {r['gap']:>6.1f} {r['encode']:>6.2f} {r['commit']:>5.2f}"
                f" {r['gpu']:>6.2f} {r['lat']:>6.2f} {r['wait']:>6.1f}"
                f" {r['pso']:>5.1f} {r['tex']:>5.1f} {sh:>5.1f}"
                f" {r['bo_new']:>3d} {r['draws']:>4d} {r['slow_pass']}"
            )


def cmd_pull(cfg):
    ensure_helper(cfg)
    os.makedirs(cfg.out_dir, exist_ok=True)
    r = run_ctl(["run", HELPER_REMOTE, "find"], cfg)
    pulled = []
    for ln in r.stdout.splitlines():
        if "\t" not in ln:
            continue
        remote, sz = ln.split("\t", 1)
        if int(sz) == 0:
            continue
        base = os.path.basename(remote)
        local = os.path.join(cfg.out_dir, base)
        run_ctl(["get", remote, local], cfg)
        pulled.append(local)
    if not pulled:
        print("[metal-prof] No trace files found on device.")
        return
    print(f"[metal-prof] Pulled {len(pulled)} trace file(s) -> {cfg.out_dir}")
    for p in sorted(pulled):
        analyze_file(p, spike_ms=cfg.spike, top_n=cfg.top)


def cmd_analyze(cfg):
    files = []
    for pat in cfg.files:
        m = glob.glob(pat)
        files.extend(sorted(m) if m else [pat])
    for p in files:
        analyze_file(p, spike_ms=cfg.spike, top_n=cfg.top)


def main():
    ap = argparse.ArgumentParser(description="HakiosMetal per-frame latency profiler CLI")
    ap.add_argument("--host", default=DEFAULT_HOST)
    ap.add_argument("--port", type=int, default=DEFAULT_PORT)
    ap.add_argument("--token", default=DEFAULT_TOKEN)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_start = sub.add_parser("start", help="Enable live per-frame profiling on device")
    p_start.add_argument("--proc", default="*", help="Substring process filter (e.g. WebKit.GPU, backboardd, *)")
    p_start.add_argument("--passes", action="store_true", help="Enable GPU HW pass timestamps")
    p_start.add_argument("--draws", action="store_true", help="Enable per-draw GPU HW timestamps (heavy)")
    p_start.add_argument("--max-rows", type=int, default=8000)

    sub.add_parser("stop", help="Disable live profiling on device")
    sub.add_parser("status", help="Show profiler status and trace files on device")

    p_pull = sub.add_parser("pull", help="Pull trace TSV files from device and analyze them")
    p_pull.add_argument("out_dir", help="Local directory to save TSV files")
    p_pull.add_argument("--spike", type=float, default=16.0)
    p_pull.add_argument("--top", type=int, default=12)

    p_ana = sub.add_parser("analyze", help="Analyze local TSV trace file(s)")
    p_ana.add_argument("files", nargs="+")
    p_ana.add_argument("--spike", type=float, default=16.0)
    p_ana.add_argument("--top", type=int, default=12)

    cfg = ap.parse_args()
    if cfg.cmd == "start":
        cmd_start(cfg)
    elif cfg.cmd == "stop":
        cmd_stop(cfg)
    elif cfg.cmd == "status":
        cmd_status(cfg)
    elif cfg.cmd == "pull":
        cmd_pull(cfg)
    elif cfg.cmd == "analyze":
        cmd_analyze(cfg)


if __name__ == "__main__":
    main()
