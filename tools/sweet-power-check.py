#!/usr/bin/env python3
"""Reusable live power, thermal, CPU C4 residency, Wi-Fi PS, and Baseband/IPA
telemetry checker for LG G8X ThinQ (mh2lm) over sweet-deployd.

Examples:
  # Single quiet window (closes TCP socket during wait so Wi-Fi/CPU enter full PS + C4):
  tools/sweet-power-check.py --host 192.168.1.102 --duration 15

  # Instant snapshot (no wait):
  tools/sweet-power-check.py --host 192.168.1.102 --duration 0

  # Continuous active sampling every 3s for 30s:
  tools/sweet-power-check.py --host 192.168.1.102 --duration 30 --interval 3

  # JSON output for logging/regression scripts:
  tools/sweet-power-check.py --host 192.168.1.102 --duration 15 --json
"""
import argparse
import importlib.util
import json
import os
import re
import sys
import time
from pathlib import Path


def _load_sweet_ctl():
    ctl_path = Path(__file__).resolve().parent / "sweet-ctl.py"
    spec = importlib.util.spec_from_file_location("sweet_ctl", ctl_path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def parse_kv(text: str) -> dict:
    out = {}
    for tok in text.strip().split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            out[k] = v
    return out


def parse_int(val, default=0):
    try:
        return int(val, 0)
    except Exception:
        return default


def parse_slash_ints(val, count=2):
    parts = str(val or "").split("/")
    res = []
    for i in range(count):
        res.append(parse_int(parts[i], 0) if i < len(parts) else 0)
    return tuple(res)


def parse_pdp_slot(val):
    # format: fam/blk:tx/rx/drop
    if not val or ":" not in val:
        return (0, 0, 0, 0, 0)
    lhs, rhs = val.split(":", 1)
    fam, blk = parse_slash_ints(lhs, 2)
    tx, rx, drp = parse_slash_ints(rhs, 3)
    return (fam, blk, tx, rx, drp)


def take_sample(ctl_mod, host: str, port: int, token: str, timeout: float = 10.0) -> dict:
    cli = ctl_mod.SweetClient(host, port, token, timeout=timeout)
    raw = {}
    try:
        for name in (
            "debug.sweet_batt",
            "debug.sweet_cpu_idle",
            "debug.sweet_wifi",
            "debug.sweet_ipa",
            "debug.sweet_pdp",
            "debug.sweet_bb_live",
        ):
            try:
                blob = cli.cmd_blob(f"SYSCTL {name}")
                raw[name] = blob.decode("utf-8", errors="replace").strip()
            except Exception as exc:
                raw[name] = f"ERR:{exc}"
    finally:
        cli.close(send_quit=True)

    sample = {"ts": time.time(), "raw": raw}

    b = parse_kv(raw.get("debug.sweet_batt", ""))
    if "mv" in b:
        v_meas, v_cur, v_tmp = parse_slash_ints(b.get("valid", "0/0/0"), 3)
        sample["batt"] = {
            "pct": parse_int(b.get("pct")),
            "mv": parse_int(b.get("mv")),
            "ma": parse_int(b.get("ma")),
            "mw": parse_int(b.get("mw")),
            "temp_c": round(parse_int(b.get("temp"), 2500) / 100.0, 2),
            "ext": parse_int(b.get("ext")),
            "chg": parse_int(b.get("chg")),
            "full": parse_int(b.get("full")),
            "valid_meas": v_meas,
            "valid_cur": v_cur,
            "valid_temp": v_tmp,
            "seq": parse_int(b.get("seq")),
        }

    c = parse_kv(raw.get("debug.sweet_cpu_idle", ""))
    if "up_ms" in c:
        sample["cpu"] = {
            "up_ms": parse_int(c.get("up_ms")),
            "cpus": max(1, parse_int(c.get("cpus"), 8)),
            "ret_ms": parse_int(c.get("ret_ms")),
            "d1_ms": parse_int(c.get("d1_ms")),
            "c4_ms": parse_int(c.get("c4_ms")),
            "cl_ms": parse_int(c.get("cl_ms")),
            "c4_ent": parse_int(c.get("c4_ent")),
            "cl_ent": parse_int(c.get("cl_ent")),
            "bcast": parse_int(c.get("bcast")),
        }

    w = parse_kv(raw.get("debug.sweet_wifi", ""))
    if "sta" in w:
        slp_c, wk_c = parse_slash_ints(w.get("sc", "0/0"), 2)
        sample["wifi"] = {
            "sta": parse_int(w.get("sta")),
            "ps": parse_int(w.get("ps")),
            "want_ps": parse_int(w.get("want_ps")),
            "ps_cnt": parse_int(w.get("ps_cnt")),
            "slp": parse_int(w.get("slp")),
            "disp": parse_int(w.get("disp")),
            "pm": parse_int(w.get("pm")),
            "sleep_cnt": slp_c,
            "wake_cnt": wk_c,
            "ch": parse_int(w.get("ch")),
            "bw": parse_int(w.get("bw")),
            "rssi": parse_int(w.get("rssi")),
            "dtim": parse_int(w.get("dtim"), 1),
            "tx": parse_int(w.get("tx")),
            "rx": parse_int(w.get("rx")),
            "irq": parse_int(w.get("irq")),
        }

    ipa = parse_kv(raw.get("debug.sweet_ipa", ""))
    if "hw" in ipa:
        gf, cf = parse_slash_ints(ipa.get("flt", "0/0"), 2)
        ipa_irq, gsi_irq = parse_slash_ints(ipa.get("irq", "0/0"), 2)
        tx_ok, tx_drp = parse_slash_ints(ipa.get("tx", "0/0"), 2)
        rx_ok, rx_bad = parse_slash_ints(ipa.get("rx", "0/0"), 2)
        err_c, err_rc = parse_slash_ints(ipa.get("err", "0/0"), 2)
        sample["ipa"] = {
            "hw": parse_int(ipa.get("hw")),
            "qmi": parse_int(ipa.get("qmi")),
            "uc": parse_int(ipa.get("uc")),
            "pc": parse_int(ipa.get("pc")),
            "flt_global": gf,
            "flt_cb": cf,
            "ipa_irq": ipa_irq,
            "gsi_irq": gsi_irq,
            "tx": tx_ok,
            "tx_drop": tx_drp,
            "rx": rx_ok,
            "rx_bad": rx_bad,
            "err": err_c,
            "err_rc": err_rc,
        }

    pdp = parse_kv(raw.get("debug.sweet_pdp", ""))
    if "att" in pdp:
        sample["pdp"] = {
            "att": parse_int(pdp.get("att")),
            "p0": parse_pdp_slot(pdp.get("p0")),
            "p1": parse_pdp_slot(pdp.get("p1")),
        }

    bb = parse_kv(raw.get("debug.sweet_bb_live", ""))
    if "reg" in bb:
        rssi, rsrp, snr = parse_slash_ints(bb.get("sig", "0/0/0"), 3)
        sample["bb"] = {
            "reg": parse_int(bb.get("reg")),
            "plmn": bb.get("plmn", "-"),
            "lte": bb.get("lte", "-"),
            "rssi": rssi,
            "rsrp": rsrp,
            "snr_db": round(snr / 10.0, 1),
        }

    return sample


def compute_delta(s0: dict, s1: dict) -> dict:
    wall_s = max(0.001, s1["ts"] - s0["ts"])
    out = {"wall_s": round(wall_s, 2), "warnings": []}

    if "cpu" in s0 and "cpu" in s1:
        c0, c1 = s0["cpu"], s1["cpu"]
        dt_ms = max(1, c1["up_ms"] - c0["up_ms"])
        cpus = c1["cpus"]
        cap_ms = float(dt_ms * cpus)
        d_ret = max(0, c1["ret_ms"] - c0["ret_ms"])
        d_d1 = max(0, c1["d1_ms"] - c0["d1_ms"])
        d_c4 = max(0, c1["c4_ms"] - c0["c4_ms"])
        d_cl = max(0, c1["cl_ms"] - c0["cl_ms"])
        d_c4_ent = max(0, c1["c4_ent"] - c0["c4_ent"])
        d_bcast = max(0, c1["bcast"] - c0["bcast"])
        dt_s = dt_ms / 1000.0
        out["cpu"] = {
            "dt_ms": dt_ms,
            "cpus": cpus,
            "ret_pct": round(100.0 * d_ret / cap_ms, 1),
            "d1_pct": round(100.0 * d_d1 / cap_ms, 1),
            "c4_pct": round(100.0 * d_c4 / cap_ms, 1),
            "cluster_c4_pct": round(100.0 * d_cl / cap_ms, 1),
            "c4_wake_hz": round(d_c4_ent / dt_s, 1),
            "bcast_hz": round(d_bcast / dt_s, 1),
        }

    if "batt" in s1:
        b1 = s1["batt"]
        out["batt"] = dict(b1)
        if "batt" in s0:
            out["batt"]["d_mv"] = b1["mv"] - s0["batt"]["mv"]
            out["batt"]["d_temp_c"] = round(b1["temp_c"] - s0["batt"]["temp_c"], 2)
        if b1["temp_c"] > 38.0:
            out["warnings"].append(f"high battery temp {b1['temp_c']:.1f} C")

    if "wifi" in s0 and "wifi" in s1:
        w0, w1 = s0["wifi"], s1["wifi"]
        out["wifi"] = {
            **w1,
            "d_tx": max(0, w1["tx"] - w0["tx"]),
            "d_rx": max(0, w1["rx"] - w0["rx"]),
            "d_irq_hz": round(max(0, w1["irq"] - w0["irq"]) / wall_s, 1),
            "d_ps_cnt": max(0, w1["ps_cnt"] - w0["ps_cnt"]),
        }
        if w1["sta"] == 5 and w1["want_ps"] != w1["ps"]:
            out["warnings"].append(f"Wi-Fi PS mismatch: want_ps={w1['want_ps']} active_ps={w1['ps']}")

    if "ipa" in s0 and "ipa" in s1:
        i0, i1 = s0["ipa"], s1["ipa"]
        out["ipa"] = {
            **i1,
            "d_ipa_irq": max(0, i1["ipa_irq"] - i0["ipa_irq"]),
            "d_gsi_irq": max(0, i1["gsi_irq"] - i0["gsi_irq"]),
            "d_gsi_hz": round(max(0, i1["gsi_irq"] - i0["gsi_irq"]) / wall_s, 1),
            "d_tx": max(0, i1["tx"] - i0["tx"]),
            "d_rx": max(0, i1["rx"] - i0["rx"]),
        }
        if i1["flt_global"] != 0 or i1["flt_cb"] != 0:
            out["warnings"].append(f"IPA SMMU faults {i1['flt_global']}/{i1['flt_cb']}")
        if i1["hw"] == 1 and i1["pc"] == 0:
            out["warnings"].append("IPA power collapse (ipa_pc=1) not active")

    if "pdp" in s0 and "pdp" in s1:
        p0_0, p0_1 = s0["pdp"]["p0"], s1["pdp"]["p0"]
        p1_0, p1_1 = s0["pdp"]["p1"], s1["pdp"]["p1"]
        out["pdp"] = {
            "p0_fam": p0_1[0],
            "p0_dtx": max(0, p0_1[2] - p0_0[2]),
            "p0_drx": max(0, p0_1[3] - p0_0[3]),
            "p1_fam": p1_1[0],
            "p1_dtx": max(0, p1_1[2] - p1_0[2]),
            "p1_drx": max(0, p1_1[3] - p1_0[3]),
        }

    if "bb" in s1:
        out["bb"] = s1["bb"]

    return out


def format_report(summary: dict, sample: dict) -> str:
    lines = [f"=== MH2LM Power & Telemetry Report (window={summary['wall_s']:.2f}s) ==="]
    b = summary.get("batt") or sample.get("batt")
    if b:
        mode = "CHG" if b["chg"] else ("EXT" if b["ext"] else "DISCHG")
        dmv = f" (dV={b['d_mv']:+d}mV, dT={b['d_temp_c']:+.2f}C)" if "d_mv" in b else ""
        lines.append(
            f"  Battery : {b['pct']}% | {b['mv']} mV | {b['ma']:+d} mA | {b['mw']:+d} mW [{mode}] | "
            f"Temp {b['temp_c']:.2f} C{dmv} (valid={b['valid_meas']}/{b['valid_cur']}/{b['valid_temp']})"
        )
    else:
        lines.append("  Battery : unavailable (debug.sweet_batt missing)")

    c = summary.get("cpu")
    if c:
        lines.append(
            f"  CPU Idle: Total={c['ret_pct']:.1f}% | C4={c['c4_pct']:.1f}% | "
            f"Cluster D1+C4={c['cluster_c4_pct']:.1f}% | D1={c['d1_pct']:.1f}% | "
            f"wake={c['c4_wake_hz']:.1f}/s bcast={c['bcast_hz']:.1f}/s ({c['cpus']} CPUs)"
        )
    elif "cpu" in sample:
        cu = sample["cpu"]
        lines.append(
            f"  CPU Idle: up={cu['up_ms']/1000.0:.1f}s c4_ms={cu['c4_ms']} cl_ms={cu['cl_ms']} ({cu['cpus']} CPUs)"
        )
    else:
        lines.append("  CPU Idle: unavailable (debug.sweet_cpu_idle missing)")

    w = summary.get("wifi") or sample.get("wifi")
    if w:
        delta = f" | dTX={w['d_tx']} dRX={w['d_rx']} irq={w['d_irq_hz']:.1f}/s" if "d_tx" in w else ""
        lines.append(
            f"  Wi-Fi   : sta={w['sta']} ps={w['ps']}(want={w['want_ps']},cnt={w['ps_cnt']}) "
            f"slp={w['slp']}(disp={w['disp']},pm={w['pm']}) ch={w['ch']}/{w['bw']}MHz dtim={w['dtim']} "
            f"rssi={w['rssi']}dBm{delta}"
        )

    ipa = summary.get("ipa") or sample.get("ipa")
    if ipa:
        delta = f" | dGSI={ipa['d_gsi_irq']}({ipa['d_gsi_hz']:.1f}/s) dTX={ipa['d_tx']} dRX={ipa['d_rx']}" if "d_tx" in ipa else ""
        lines.append(
            f"  IPA/GSI : hw={ipa['hw']} qmi={ipa['qmi']} uc={ipa['uc']} pc={ipa['pc']} "
            f"flt={ipa['flt_global']}/{ipa['flt_cb']} err={ipa['err']}/{ipa['err_rc']}{delta}"
        )

    pdp = summary.get("pdp")
    if pdp:
        lines.append(
            f"  PDP Net : pdp_ip0(fam={pdp['p0_fam']} dTX={pdp['p0_dtx']} dRX={pdp['p0_drx']}) "
            f"pdp_ip1/IMS(fam={pdp['p1_fam']} dTX={pdp['p1_dtx']} dRX={pdp['p1_drx']})"
        )

    bb = summary.get("bb") or sample.get("bb")
    if bb:
        lines.append(
            f"  Cellular: reg={bb['reg']} plmn={bb['plmn']} lte={bb['lte']} "
            f"rsrp={bb['rsrp']}dBm snr={bb['snr_db']:.1f}dB"
        )

    if summary.get("warnings"):
        lines.append("  Warnings: " + "; ".join(summary["warnings"]))
    else:
        lines.append("  Status  : OK (no power/fault warnings)")
    return "\n".join(lines)


def main():
    ap = argparse.ArgumentParser(description="Live power/thermal/C4/Wi-Fi/Baseband telemetry checker for mh2lm")
    ap.add_argument("--host", default=os.environ.get("SWEET_HOST", "192.168.1.102"))
    ap.add_argument("--port", type=int, default=int(os.environ.get("SWEET_PORT", "7722")))
    ap.add_argument("--token", default=os.environ.get("SWEET_TOKEN", "mh2lm-sweet-dev-2026"))
    ap.add_argument("--duration", type=float, default=15.0, help="Measurement window in seconds (0 = instant snapshot)")
    ap.add_argument("--interval", type=float, default=0.0, help="Optional periodic interval in seconds (0 = quiet single window)")
    ap.add_argument("--json", action="store_true", help="Emit JSON summary")
    args = ap.parse_args()

    ctl_mod = _load_sweet_ctl()
    s0 = take_sample(ctl_mod, args.host, args.port, args.token)

    if args.duration <= 0.0:
        summary = {"wall_s": 0.0, "warnings": []}
        if args.json:
            print(json.dumps({"sample": s0}, indent=2))
        else:
            print(format_report(summary, s0))
        return 0

    if args.interval > 0.0:
        prev = s0
        end_ts = time.time() + args.duration
        if not args.json:
            print(f"[power-check] Sampling {args.host} every {args.interval:.1f}s for {args.duration:.1f}s...")
        while True:
            rem = end_ts - time.time()
            if rem <= 0.05:
                break
            time.sleep(min(args.interval, rem))
            cur = take_sample(ctl_mod, args.host, args.port, args.token)
            step = compute_delta(prev, cur)
            if not args.json:
                b = step.get("batt", {})
                c = step.get("cpu", {})
                w = step.get("wifi", {})
                print(
                    f"  t+{cur['ts']-s0['ts']:5.1f}s | "
                    f"{b.get('mv',0)}mV {b.get('ma',0):+4d}mA {b.get('mw',0):+5d}mW {b.get('temp_c',0):5.2f}C | "
                    f"C4={c.get('c4_pct',0):5.1f}% cl={c.get('cluster_c4_pct',0):5.1f}% | "
                    f"wifi_ps={w.get('ps',0)}/{w.get('want_ps',0)} dIRQ={w.get('d_irq_hz',0):4.1f}/s"
                )
            prev = cur
        s1 = prev
    else:
        if not args.json:
            print(f"[power-check] Socket closed for quiet {args.duration:.1f}s window on {args.host}...")
        time.sleep(args.duration)
        s1 = take_sample(ctl_mod, args.host, args.port, args.token)

    summary = compute_delta(s0, s1)
    if args.json:
        print(json.dumps({"summary": summary, "t0": s0, "t1": s1}, indent=2))
    else:
        print(format_report(summary, s1))
    return 0


if __name__ == "__main__":
    sys.exit(main())
