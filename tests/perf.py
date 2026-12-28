#!/usr/bin/env python3
"""Phase 31 G0d: Graphics performance benchmark harness for vOS.

Drives the six desktop scenarios through QEMU/QMP, collects vdisplay frame traces
via `vtrace`, analyzes them with `vtrace report --json`, compares against a stored
baseline (`tests/perf-baseline.json`), and optionally captures screendump video frames.

Usage:
  python3 tests/perf.py <kernel> <disk> [--arch riscv64|aarch64] [--gpu]
      [--scenario NAME ...] [--json OUT] [--baseline PATH] [--write-baseline]
      [--video DIR] [--strict]
  python3 tests/perf.py --selftest
"""

import argparse
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
VTRACE_SRC = os.path.join(REPO_ROOT, "user", "apps", "vtrace.c")
DEFAULT_BASELINE = os.path.join(REPO_ROOT, "tests", "perf-baseline.json")

SCENARIOS = [
    "login_typing",
    "user_switch",
    "window_drag",
    "menu_open",
    "dock_hover",
    "scroll_apps",
]

QCODES = {
    " ": "spc", "\n": "ret", "\r": "ret", "\t": "tab", "\b": "backspace",
    "-": "minus", "=": "equal", "/": "slash", ".": "dot", ",": "comma",
}

REGRESSION_METRICS = [
    ("frame_time_ms", "p95"),
    ("dropped_pct", None),
    ("input_latency_ms", "p95"),
    ("bytes_per_frame", "sent_avg"),
]


def _events(*events):
    return {"execute": "input-send-event", "arguments": {"events": list(events)}}


def _pointer(x, y, width=1280, height=800):
    ax = max(0, min(32767, int(x) * 32767 // max(1, width - 1)))
    ay = max(0, min(32767, int(y) * 32767 // max(1, height - 1)))
    return [
        {"type": "abs", "data": {"axis": "x", "value": ax}},
        {"type": "abs", "data": {"axis": "y", "value": ay}},
    ]


def _button(down, btn="left"):
    return {"type": "btn", "data": {"down": bool(down), "button": btn}}


def _key(qcode, down):
    return {"type": "key", "data": {"down": bool(down), "key": {"type": "qcode", "data": qcode}}}


def qmp_call(sock_path, *commands):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(10.0)
    s.connect(sock_path)
    buf = b""
    results = []

    def recv_line():
        nonlocal buf
        while b"\n" not in buf:
            chunk = s.recv(4096)
            if not chunk:
                raise RuntimeError("QMP connection closed")
            buf += chunk
        line, buf = buf.split(b"\n", 1)
        return json.loads(line.decode("utf-8", errors="replace"))

    _ = recv_line()  # greeting
    for cmd in ({"execute": "qmp_capabilities"},) + commands:
        s.sendall((json.dumps(cmd) + "\n").encode("utf-8"))
        while True:
            msg = recv_line()
            if "return" in msg or "error" in msg:
                results.append(msg)
                break
    s.close()
    return results[1:]


def send_pointer(qmp_sock, x, y):
    qmp_call(qmp_sock, _events(*_pointer(x, y)))


def send_click(qmp_sock, x, y, btn="left"):
    qmp_call(qmp_sock, _events(*_pointer(x, y)))
    time.sleep(0.03)
    qmp_call(qmp_sock, _events(_button(True, btn)))
    time.sleep(0.04)
    qmp_call(qmp_sock, _events(_button(False, btn)))


def send_drag(qmp_sock, start, end, steps=12, capture=None):
    sx, sy = start
    ex, ey = end
    send_pointer(qmp_sock, sx, sy)
    time.sleep(0.03)
    qmp_call(qmp_sock, _events(_button(True)))
    for i in range(1, steps + 1):
        t = i / float(steps)
        x = int(sx + (ex - sx) * t)
        y = int(sy + (ey - sy) * t)
        send_pointer(qmp_sock, x, y)
        if capture:
            capture()
        time.sleep(0.025)
    qmp_call(qmp_sock, _events(_button(False)))


def send_type(qmp_sock, text, delay=0.04, capture=None):
    for ch in text:
        q = QCODES.get(ch, ch.lower())
        qmp_call(qmp_sock, _events(_key(q, True)))
        time.sleep(0.02)
        qmp_call(qmp_sock, _events(_key(q, False)))
        if capture:
            capture()
        time.sleep(delay)


def send_wheel(qmp_sock, direction, steps=10, capture=None):
    btn = "wheel-up" if direction == "up" else "wheel-down"
    for _ in range(steps):
        qmp_call(qmp_sock, _events(_button(True, btn)))
        qmp_call(qmp_sock, _events(_button(False, btn)))
        if capture:
            capture()
        time.sleep(0.04)


def drive_scenario(name, qmp_sock, capture=None):
    if name == "login_typing":
        send_type(qmp_sock, "abcdef1234", delay=0.05, capture=capture)
        send_type(qmp_sock, "\b\b\b\b\b", delay=0.04, capture=capture)
    elif name == "user_switch":
        send_pointer(qmp_sock, 640, 400)
        send_type(qmp_sock, "vos\n", delay=0.05, capture=capture)
        time.sleep(0.6)
        if capture:
            capture()
    elif name == "window_drag":
        send_drag(qmp_sock, (500, 260), (760, 340), steps=14, capture=capture)
        send_drag(qmp_sock, (760, 340), (500, 260), steps=14, capture=capture)
    elif name == "menu_open":
        send_click(qmp_sock, 110, 12, btn="left")
        time.sleep(0.2)
        if capture:
            capture()
        send_click(qmp_sock, 640, 400, btn="right")
        time.sleep(0.2)
        if capture:
            capture()
        send_click(qmp_sock, 20, 400, btn="left")
    elif name == "dock_hover":
        for x in range(420, 860, 20):
            send_pointer(qmp_sock, x, 765)
            if capture:
                capture()
            time.sleep(0.025)
        for x in range(860, 420, -20):
            send_pointer(qmp_sock, x, 765)
            if capture:
                capture()
            time.sleep(0.025)
    elif name == "scroll_apps":
        send_pointer(qmp_sock, 640, 400)
        send_wheel(qmp_sock, "down", steps=10, capture=capture)
        send_wheel(qmp_sock, "up", steps=10, capture=capture)
    else:
        raise ValueError(f"unknown scenario: {name}")


def _metric_get(report, key, subkey):
    val = report.get(key)
    if subkey is None:
        return val
    if isinstance(val, dict):
        return val.get(subkey)
    return None


def compare_reports(scenario, current, baseline, threshold=0.10):
    """Returns list of regression warning strings (> threshold increase)."""
    warnings = []
    if not baseline:
        return warnings
    for key, subkey in REGRESSION_METRICS:
        cur_v = _metric_get(current, key, subkey)
        base_v = _metric_get(baseline, key, subkey)
        if cur_v is None or base_v is None:
            continue
        if base_v <= 0:
            continue
        ratio = (cur_v - base_v) / float(base_v)
        if ratio > threshold:
            label = f"{key}.{subkey}" if subkey else key
            warnings.append(
                f"{scenario}: {label} regressed +{ratio * 100:.1f}% "
                f"({base_v:.3f} -> {cur_v:.3f})"
            )
    return warnings


def build_host_vtrace(out_path):
    cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
    if not cc:
        raise RuntimeError("no host C compiler found (cc/clang/gcc)")
    subprocess.run(
        [cc, "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-DVTRACE_HOST", VTRACE_SRC, "-o", out_path],
        check=True,
    )


def run_selftest():
    with tempfile.TemporaryDirectory(prefix="vos-perf-selftest-") as td:
        vtrace_bin = os.path.join(td, "vtrace-host")
        build_host_vtrace(vtrace_bin)
        trace_path = os.path.join(td, "synthetic.trace")
        with open(trace_path, "w", encoding="utf-8") as f:
            f.write(
                "M width 2880\nM height 1800\nM scale 2\nM gpu 0\nM period_us 16667\n"
                "F 1 100000 3000 1000 500 1024 512 1\n"
                "F 2 116000 4000 1000 500 2048 1024 1\n"
                "F 3 132000 5000 1000 500 3072 1536 1\n"
                "I 1 99000 key 42\nR 1 1\n"
                "K 1 103500 104500 512\n"
            )
        out = subprocess.check_output([vtrace_bin, "report", trace_path, "--json"], text=True)
        rep = json.loads(out)
        assert rep["frames"] == 3, rep
        assert rep["width"] == 2880 and rep["height"] == 1800, rep
        assert rep["input_responses"] == 1, rep
        assert rep["kernel_flushes"]["count"] == 1, rep

        worse = json.loads(json.dumps(rep))
        worse["frame_time_ms"]["p95"] = rep["frame_time_ms"]["p95"] * 1.25
        warns = compare_reports("window_drag", worse, rep)
        assert len(warns) == 1 and "frame_time_ms.p95" in warns[0], warns
        assert compare_reports("window_drag", rep, rep) == []
    print("[TEST] perf.py selftest: PASS")
    return 0


def qemu_cmd(kernel, disk, arch, gpu, qmp_sock):
    if arch == "aarch64":
        accel = "hvf" if sys.platform == "darwin" else "tcg"
        cpu = "host" if accel == "hvf" else "cortex-a76"
        cmd = [
            "qemu-system-aarch64", "-machine", "virt,gic-version=3",
            "-accel", accel, "-cpu", cpu,
        ]
    else:
        cmd = [
            "qemu-system-riscv64", "-machine", "virt",
            "-cpu", "rv64,v=true", "-bios", "default",
        ]
    gpu_dev = "virtio-gpu-gl-device" if gpu else "virtio-gpu-device"
    cmd += [
        "-smp", os.environ.get("VOS_SMP", "2"),
        "-m", os.environ.get("VOS_MEM", "512M"),
        "--no-reboot",
        "-kernel", kernel,
        "-drive", f"file={disk},format=raw,if=none,id=hd0",
        "-device", "virtio-blk-device,drive=hd0",
        "-device", "virtio-net-device,netdev=net0",
        "-netdev", "user,id=net0",
        "-device", "virtio-rng-device",
        "-device", gpu_dev,
        "-device", "virtio-keyboard-device",
        "-device", "virtio-tablet-device",
        "-qmp", f"unix:{qmp_sock},server=on,wait=off",
    ]
    if gpu:
        cmd += ["-display", "sdl,gl=on", "-serial", "stdio", "-monitor", "none"]
    else:
        cmd += ["-nographic", "-serial", "stdio", "-monitor", "none"]
    return cmd


class SerialConsole:
    def __init__(self, proc):
        self.proc = proc
        self.buf = ""

    def wait_for(self, needle, timeout=60.0):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if needle in self.buf:
                return True
            if self.proc.poll() is not None:
                return False
            ch = self.proc.stdout.read(1)
            if ch:
                self.buf += ch.decode("utf-8", errors="replace")
            else:
                time.sleep(0.01)
        return False

    def send_cmd(self, cmd):
        self.buf = ""
        self.proc.stdin.write((cmd + "\n").encode("utf-8"))
        self.proc.stdin.flush()

    def run_and_capture(self, cmd, marker="PERF_DONE", timeout=30.0):
        # Print marker via printf split so the echoed command line never matches early.
        m_left, m_right = marker[:4], marker[4:]
        self.send_cmd(f"{cmd}; printf '\\n{m_left}%s\\n' '{m_right}'")
        if not self.wait_for("\n" + marker, timeout=timeout):
            raise TimeoutError(f"timed out waiting for '{marker}' after: {cmd}")
        return self.buf


def make_video_capturer(qmp_sock, video_dir, scenario):
    if not video_dir:
        return None, None
    sdir = os.path.join(video_dir, scenario)
    os.makedirs(sdir, exist_ok=True)
    state = {"n": 0, "t0": time.time()}

    def cap():
        path = os.path.join(sdir, f"frame_{state['n']:04d}.ppm")
        try:
            res = qmp_call(qmp_sock, {"execute": "screendump", "arguments": {"filename": path}})
            if res and "return" in res[0]:
                state["n"] += 1
        except Exception:
            pass

    return cap, state


def finalize_video(video_dir, scenario, state):
    if not video_dir or not state or state["n"] == 0:
        return
    elapsed = max(0.001, time.time() - state["t0"])
    fps = state["n"] / elapsed
    sdir = os.path.join(video_dir, scenario)
    meta_path = os.path.join(sdir, "meta.json")
    with open(meta_path, "w", encoding="utf-8") as f:
        json.dump({"frames": state["n"], "elapsed_s": round(elapsed, 3), "achieved_fps": round(fps, 2)}, f, indent=2)
    ffmpeg = shutil.which("ffmpeg")
    if ffmpeg:
        out_mp4 = os.path.join(video_dir, f"{scenario}.mp4")
        subprocess.run(
            [ffmpeg, "-y", "-framerate", f"{max(1.0, fps):.2f}",
             "-i", os.path.join(sdir, "frame_%04d.ppm"),
             "-c:v", "libx264", "-pix_fmt", "yuv420p", out_mp4],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )


def main():
    ap = argparse.ArgumentParser(description="Phase 31 graphics performance harness")
    ap.add_argument("kernel", nargs="?", help="Kernel ELF/image path")
    ap.add_argument("disk", nargs="?", help="Disk image path")
    ap.add_argument("--arch", choices=["riscv64", "aarch64"], default="aarch64")
    ap.add_argument("--gpu", action="store_true", help="Use virtio-gpu-gl-device (GPU_3D=1)")
    ap.add_argument("--scenario", action="append", choices=SCENARIOS, help="Scenario(s) to run")
    ap.add_argument("--json", dest="json_out", help="Write results JSON to this path")
    ap.add_argument("--baseline", default=DEFAULT_BASELINE, help="Baseline JSON path")
    ap.add_argument("--write-baseline", action="store_true", help="Update baseline file with results")
    ap.add_argument("--video", help="Directory to record QMP screendump frames")
    ap.add_argument("--strict", action="store_true", help="Exit non-zero on >10% regression")
    ap.add_argument("--selftest", action="store_true", help="Run host selftest without QEMU")
    args = ap.parse_args()

    if args.selftest:
        return run_selftest()
    if not args.kernel or not args.disk:
        ap.error("kernel and disk are required unless --selftest is given")

    chosen = args.scenario or list(SCENARIOS)
    baseline_data = {}
    if os.path.exists(args.baseline):
        with open(args.baseline, "r", encoding="utf-8") as f:
            baseline_data = json.load(f)

    results = {}
    warnings = []
    with tempfile.TemporaryDirectory(prefix="vos-perf-") as td:
        qmp_sock = os.path.join(td, "qmp.sock")
        env = dict(os.environ)
        if args.gpu:
            env.setdefault("SDL_VIDEODRIVER", "x11")
            env.setdefault("DISPLAY", ":0")
        proc = subprocess.Popen(
            qemu_cmd(args.kernel, args.disk, args.arch, args.gpu, qmp_sock),
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            env=env, bufsize=0,
        )
        try:
            con = SerialConsole(proc)
            if not con.wait_for("login:", timeout=60.0):
                raise RuntimeError("guest did not reach login prompt")
            con.send_cmd("root")
            if not con.wait_for("Password:", timeout=15.0):
                raise RuntimeError("no password prompt")
            con.send_cmd("vos")
            if not con.wait_for("Welcome to vOS", timeout=15.0):
                raise RuntimeError("no login welcome banner")
            time.sleep(0.5)
            con.send_cmd("exec bash -l")
            if not con.wait_for("# ", timeout=15.0):
                raise RuntimeError("no bash prompt")
            # Wait for vdisplay and vsession sockets to come up
            con.run_and_capture(
                "for i in $(seq 1 40); do test -S /run/vos-display && test -S /run/vos-session && break; sleep 0.25; done; "
                "test -S /run/vos-display && test -S /run/vos-session && echo DESKTOP_UP",
                marker="DESKTOP_UP",
                timeout=30.0,
            )
            time.sleep(1.5)

            logged_in = False
            for sc in chosen:
                if sc in ("window_drag", "menu_open", "dock_hover", "scroll_apps"):
                    if not logged_in:
                        send_pointer(qmp_sock, 640, 400)
                        send_type(qmp_sock, "vos\n", delay=0.05)
                        time.sleep(1.2)
                        logged_in = True
                elif sc == "user_switch":
                    logged_in = True
                if sc == "window_drag":
                    con.run_and_capture(
                        "su - vos -c 'VOS_DISPLAY=/run/vos-display /usr/bin/vclock >/dev/null 2>&1 &' ; sleep 0.8",
                        marker="WIN_READY",
                        timeout=15.0,
                    )
                elif sc == "scroll_apps":
                    con.run_and_capture(
                        "su - vos -c 'VOS_DISPLAY=/run/vos-display /usr/bin/vterm >/dev/null 2>&1 &' ; sleep 0.8",
                        marker="TERM_READY",
                        timeout=15.0,
                    )
                trace_file = f"/tmp/perf_{sc}.trace"
                con.run_and_capture("vtrace display start", timeout=15.0)
                cap, vstate = make_video_capturer(qmp_sock, args.video, sc)
                drive_scenario(sc, qmp_sock, capture=cap)
                time.sleep(0.25)
                finalize_video(args.video, sc, vstate)
                con.run_and_capture(f"vtrace display stop {trace_file}", timeout=20.0)
                out = con.run_and_capture(f"vtrace report {trace_file} --json", marker="PERF_JSON_END", timeout=20.0)
                start_idx = out.find("{")
                end_idx = out.rfind("}")
                if start_idx < 0 or end_idx <= start_idx:
                    raise RuntimeError(f"{sc}: no JSON report from vtrace: {out!r}")
                rep = json.loads(out[start_idx:end_idx + 1])
                results[sc] = rep
                base_sc = baseline_data.get("scenarios", {}).get(sc)
                warns = compare_reports(sc, rep, base_sc)
                warnings.extend(warns)
                status = "REGRESSION" if warns else "OK"
                print(
                    f"[{status}] {sc}: frames={rep['frames']} "
                    f"p95={rep['frame_time_ms']['p95']:.2f}ms "
                    f"dropped={rep['dropped_pct']:.2f}% "
                    f"in_p95={rep['input_latency_ms']['p95']:.2f}ms "
                    f"sent={rep['bytes_per_frame']['sent_avg']:.0f}B"
                )
            con.send_cmd("poweroff")
            try:
                proc.wait(timeout=15)
            except subprocess.TimeoutExpired:
                proc.kill()
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=5)

    results.pop("__logged_in__", None)
    payload = {
        "arch": args.arch,
        "gpu": bool(args.gpu),
        "timestamp": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "scenarios": results,
    }
    if args.json_out:
        with open(args.json_out, "w", encoding="utf-8") as f:
            json.dump(payload, f, indent=2)
    if args.write_baseline:
        with open(args.baseline, "w", encoding="utf-8") as f:
            json.dump(payload, f, indent=2)
        print(f"Wrote baseline to {args.baseline}")
    for w in warnings:
        print(f"WARNING: {w}", file=sys.stderr)
    if args.strict and warnings:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
