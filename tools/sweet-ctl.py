#!/usr/bin/env python3
"""Host CLI for sweet-deployd running on the LG G8X ThinQ (mh2lm) iOS 16.7.16 device.

Examples:
  tools/sweet-ctl.py --host 192.168.1.100 ping
  tools/sweet-ctl.py --host 192.168.1.100 ls /usr/local/bin
  tools/sweet-ctl.py --host 192.168.1.100 put gpu/hakios-metal/out/ios/hakios-metal-probe /usr/local/bin/hakios-metal-probe --mode 755
  tools/sweet-ctl.py --host 192.168.1.100 run -- /usr/local/bin/hakios-metal-probe
  tools/sweet-ctl.py --host 192.168.1.100 pull-log 0313-0 --decode
  tools/sweet-ctl.py --host 192.168.1.100 reboot
  tools/sweet-ctl.py --host 192.168.1.100 poweroff
  tools/sweet-ctl.py --host 192.168.1.100 fastboot
"""
import argparse
import os
import socket
import subprocess
import sys

DEFAULT_PORT = 7722
DEFAULT_TOKEN = "mh2lm-sweet-dev-2026"


class SweetClient:
    def __init__(self, host: str, port: int, token: str, timeout: float = 30.0):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.sock.settimeout(None)
        self.rfile = self.sock.makefile("rb")
        self.wfile = self.sock.makefile("wb")
        self._send_line(f"AUTH {token}")
        resp = self._read_line()
        if not resp.startswith("OK "):
            raise RuntimeError(f"auth failed: {resp}")

    def close(self, send_quit: bool = True):
        if send_quit:
            try:
                self.sock.settimeout(1.0)
                self._send_line("QUIT")
                self._read_line()
            except Exception:
                pass
        try:
            self.rfile.close()
        except Exception:
            pass
        try:
            self.wfile.close()
        except Exception:
            pass
        try:
            self.sock.close()
        except Exception:
            pass

    def _send_line(self, line: str):
        self.wfile.write((line + "\n").encode("utf-8"))
        self.wfile.flush()

    def _read_line(self) -> str:
        raw = self.rfile.readline()
        if not raw:
            raise EOFError("connection closed")
        return raw.decode("utf-8", errors="replace").rstrip("\r\n")

    def _read_exact(self, n: int) -> bytes:
        chunks = []
        rem = n
        while rem > 0:
            b = self.rfile.read(rem)
            if not b:
                raise EOFError(f"short read ({n - rem}/{n})")
            chunks.append(b)
            rem -= len(b)
        return b"".join(chunks)

    def cmd_blob(self, line: str) -> bytes:
        self._send_line(line)
        hdr = self._read_line()
        if hdr.startswith("ERR "):
            raise RuntimeError(hdr)
        if not hdr.startswith("OK "):
            raise RuntimeError(f"unexpected header: {hdr}")
        length = int(hdr.split()[1])
        return self._read_exact(length)

    def put_file(self, local_path: str, remote_path: str, mode_oct: str) -> str:
        data = open(local_path, "rb").read()
        self._send_line(f"PUT {remote_path} {mode_oct} {len(data)}")
        rdy = self._read_line()
        if rdy != "READY":
            raise RuntimeError(rdy)
        self.wfile.write(data)
        self.wfile.flush()
        hdr = self._read_line()
        if hdr.startswith("ERR "):
            raise RuntimeError(hdr)
        length = int(hdr.split()[1])
        return self._read_exact(length).decode("utf-8", errors="replace")

    def run_cmd(self, argv: list[str], envs: list[str], timeout_sec: int, out_stream=None) -> tuple[int, int]:
        self._send_line(f"RUN {timeout_sec} {len(argv)}")
        for e in envs:
            self._send_line(f"ENV {e}")
        for a in argv:
            self._send_line(f"ARG {a}")
        self._send_line("GO")
        hdr = self._read_line()
        if hdr != "STREAM":
            raise RuntimeError(hdr)
        while True:
            tag = self._read_line()
            if tag.startswith("DATA "):
                n = int(tag.split()[1])
                chunk = self._read_exact(n)
                if out_stream is not None:
                    out_stream.write(chunk)
                    out_stream.flush()
                else:
                    sys.stdout.buffer.write(chunk)
                    sys.stdout.buffer.flush()
            elif tag.startswith("EXIT "):
                parts = tag.split()
                return int(parts[1]), int(parts[2])
            else:
                raise RuntimeError(f"unexpected stream tag: {tag}")


def main():
    ap = argparse.ArgumentParser(description="Control sweet-deployd on LG G8X iOS 16.7.16")
    ap.add_argument("--host", default=os.environ.get("SWEET_HOST", "192.168.7.2"))
    ap.add_argument("--port", type=int, default=int(os.environ.get("SWEET_PORT", str(DEFAULT_PORT))))
    ap.add_argument("--token", default=os.environ.get("SWEET_TOKEN", DEFAULT_TOKEN))
    sub = ap.add_subparsers(dest="cmd", required=True)

    sub.add_parser("ping")
    p_ls = sub.add_parser("ls")
    p_ls.add_argument("path", nargs="?", default="/")
    p_st = sub.add_parser("stat")
    p_st.add_argument("path")
    p_df = sub.add_parser("df")
    p_df.add_argument("path", nargs="?", default="/")
    sub.add_parser("ps")
    p_mk = sub.add_parser("mkdir")
    p_mk.add_argument("path")
    p_rm = sub.add_parser("rm")
    p_rm.add_argument("path")
    p_rd = sub.add_parser("rmdir")
    p_rd.add_argument("path")
    p_mv = sub.add_parser("mv")
    p_mv.add_argument("src")
    p_mv.add_argument("dst")
    p_ch = sub.add_parser("chmod")
    p_ch.add_argument("mode")
    p_ch.add_argument("path")
    p_kl = sub.add_parser("kill")
    p_kl.add_argument("pid", type=int)
    p_kl.add_argument("sig", type=int, nargs="?", default=15)
    p_ka = sub.add_parser("killall")
    p_ka.add_argument("name")
    p_ka.add_argument("sig", type=int, nargs="?", default=15)
    p_sc = sub.add_parser("sysctl")
    p_sc.add_argument("name")
    p_get = sub.add_parser("get")
    p_get.add_argument("remote")
    p_get.add_argument("local")
    p_put = sub.add_parser("put")
    p_put.add_argument("local")
    p_put.add_argument("remote")
    p_put.add_argument("--mode", default="755")
    p_log = sub.add_parser("pull-log")
    p_log.add_argument("name", help="Saves to /home/shenli/work1/logs/sweetlog-<name>.bin (or exact path if contains /)")
    p_log.add_argument("--decode", action="store_true")
    p_run = sub.add_parser("run")
    p_run.add_argument("--timeout", type=int, default=300)
    p_run.add_argument("--env", action="append", default=[])
    p_run.add_argument("argv", nargs=argparse.REMAINDER)
    sub.add_parser("reboot")
    sub.add_parser("poweroff")
    sub.add_parser("fastboot")

    a = ap.parse_args()
    c = SweetClient(a.host, a.port, a.token)
    try:
        if a.cmd == "ping":
            sys.stdout.write(c.cmd_blob("PING").decode())
        elif a.cmd == "ls":
            sys.stdout.write(c.cmd_blob(f"LS {a.path}").decode(errors="replace"))
        elif a.cmd == "stat":
            sys.stdout.write(c.cmd_blob(f"STAT {a.path}").decode())
        elif a.cmd == "df":
            sys.stdout.write(c.cmd_blob(f"DF {a.path}").decode())
        elif a.cmd == "ps":
            sys.stdout.write(c.cmd_blob("PS").decode(errors="replace"))
        elif a.cmd == "mkdir":
            sys.stdout.write(c.cmd_blob(f"MKDIR {a.path}").decode())
        elif a.cmd == "rm":
            sys.stdout.write(c.cmd_blob(f"RM {a.path}").decode())
        elif a.cmd == "rmdir":
            sys.stdout.write(c.cmd_blob(f"RMDIR {a.path}").decode())
        elif a.cmd == "mv":
            sys.stdout.write(c.cmd_blob(f"MV {a.src}\t{a.dst}").decode())
        elif a.cmd == "chmod":
            sys.stdout.write(c.cmd_blob(f"CHMOD {a.mode} {a.path}").decode())
        elif a.cmd == "kill":
            sys.stdout.write(c.cmd_blob(f"KILL {a.pid} {a.sig}").decode())
        elif a.cmd == "killall":
            sys.stdout.write(c.cmd_blob(f"KILLALL {a.name} {a.sig}").decode())
        elif a.cmd == "sysctl":
            sys.stdout.write(c.cmd_blob(f"SYSCTL {a.name}").decode(errors="replace"))
        elif a.cmd == "get":
            data = c.cmd_blob(f"GET {a.remote}")
            with open(a.local, "wb") as f:
                f.write(data)
            print(f"saved {len(data)} bytes -> {a.local}")
        elif a.cmd == "put":
            sys.stdout.write(c.put_file(a.local, a.remote, a.mode))
        elif a.cmd == "pull-log":
            data = c.cmd_blob("SWEETLOG")
            out_path = a.name if "/" in a.name else f"/home/shenli/work1/logs/sweetlog-{a.name}.bin"
            os.makedirs(os.path.dirname(out_path), exist_ok=True)
            with open(out_path, "wb") as f:
                f.write(data)
            magic = data[:8].decode("ascii", errors="replace")
            print(f"pulled {len(data)} bytes (magic={magic!r}) -> {out_path}")
            if a.decode:
                decoder = os.path.join(os.path.dirname(os.path.abspath(__file__)), "sweet-log.py")
                subprocess.check_call([sys.executable, decoder, out_path])
        elif a.cmd == "run":
            argv = a.argv
            if argv and argv[0] == "--":
                argv = argv[1:]
            if not argv:
                sys.exit("error: run requires an executable path after --")
            code, ms = c.run_cmd(argv, a.env, a.timeout)
            sys.stderr.write(f"[sweet-ctl] exit={code} elapsed={ms}ms\n")
            sys.exit(0 if code == 0 else (code if code > 0 else 1))
        elif a.cmd in ("reboot", "poweroff", "fastboot"):
            sys.stdout.write(c.cmd_blob(a.cmd.upper()).decode())
            c.close(send_quit=False)
            return
    finally:
        c.close()


if __name__ == "__main__":
    main()
