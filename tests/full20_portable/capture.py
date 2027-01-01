#!/usr/bin/env python3
"""Capture a manually armed benchmark v2 from two serial devices."""
import argparse
import hashlib
import json
import math
import secrets
import subprocess
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timezone
from pathlib import Path

from bench_protocol import VERSION, hex_id, parse_record, require, validate_ready, validate_ready_pair


def utc_now():
    return datetime.now(timezone.utc).isoformat()


def parse_args(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--phy", choices=("mcs7",), required=True)
    parser.set_defaults(scratch="none")
    parser.add_argument("--port1", required=True)
    parser.add_argument("--port2", required=True)
    parser.add_argument("--physical1", choices=("A", "B"), required=True)
    parser.add_argument("--physical2", choices=("A", "B"), required=True)
    parser.add_argument("--expect-source", required=True)
    parser.add_argument("--mode", choices=("network",), required=True)
    parser.add_argument("--run", action="store_true", required=True,
                        help="explicitly authorize sending RUN after validating both devices")
    parser.add_argument("--allow-flash", action="store_true",
                        help="not allowed in this RAM-only fixture")
    parser.add_argument("--out", required=True, help="new output directory")
    parser.add_argument("--timeout", type=float, required=True, help="whole capture deadline in seconds")
    parser.add_argument("--baud", type=int, default=115200)
    reset = parser.add_mutually_exclusive_group()
    reset.add_argument("--usb-reset", action="store_true",
                       help="reboot both C61 USB-JTAG ports with esptool before opening")
    reset.add_argument("--reset", action="store_true", help="pulse RTS with DTR inactive")
    args = parser.parse_args(argv)
    if not math.isfinite(args.timeout) or args.timeout <= 0 or args.baud <= 0:
        parser.error("--timeout and --baud must be positive and finite")
    if args.port1 == args.port2:
        parser.error("the two ports must be distinct")
    if args.physical1 == args.physical2:
        parser.error("identify both physical boards A and B")
    if not hex_id(args.expect_source, 40):
        parser.error("--expect-source must be the full lowercase source commit SHA")
    if args.allow_flash != (args.mode == "full"):
        parser.error("--allow-flash is required for full mode and forbidden in network mode")
    return args


def capture(args, serial):
    output = Path(args.out)
    output.mkdir(parents=True, exist_ok=False)
    for node in ("1", "2"):
        (output / f"node{node}.log").touch()
    started = utc_now()
    armed_at = None
    deadline = time.monotonic() + args.timeout
    stop = threading.Event()
    lock = threading.Condition()
    ready = {}
    armed = False
    nonce = secrets.token_hex(16)
    results = {"1": {"status": "pending"}, "2": {"status": "pending"}}
    devices = []
    threads = []

    def record(node, status, detail=None):
        with lock:
            if results[node]["status"] == "pending":
                results[node] = {"status": status}
                if detail:
                    results[node]["detail"] = detail
            if status in ("fail", "error"):
                stop.set()
            lock.notify_all()

    def collect(node, device):
        pending = b""
        began = False
        try:
            with (output / f"node{node}.log").open("wb") as log:
                while not stop.is_set() and time.monotonic() < deadline:
                    chunk = device.read(max(1, min(device.in_waiting, 8192)))
                    if not chunk:
                        continue
                    log.write(chunk)
                    log.flush()
                    pending += chunk
                    while b"\n" in pending:
                        data, pending = pending.split(b"\n", 1)
                        # Raw logs remain byte-for-byte untouched. Only parse
                        # benchmark lines, never search boot text for a marker.
                        if not data.startswith(b"BENCH_"):
                            continue
                        parsed = parse_record(data.rstrip(b"\r").decode("utf-8"), f"node{node}")
                        tag, row = parsed
                        require(row["node"] == int(node), f"wrong node on port{node}")
                        if tag == "READY":
                            validate_ready(row, int(node))
                            with lock:
                                require(not began and (node not in ready or ready[node] == row),
                                        f"node{node}: changing READY")
                                require(row["source"] == args.expect_source and row["mode"] == args.mode,
                                        f"node{node}: wrong expected source or mode")
                                ready[node] = row
                                lock.notify_all()
                        elif tag == "BEGIN":
                            with lock:
                                require(armed and not began and node in ready and
                                        row["nonce"] == nonce and
                                        {k: v for k, v in row.items() if k != "nonce"} == ready[node],
                                        f"node{node}: unarmed or foreign BEGIN")
                            began = True
                        else:
                            require(began, f"node{node}: {tag} before BEGIN")
                        if tag == "END":
                            require(row["nonce"] == nonce, f"node{node}: wrong END nonce")
                            if row["status"] == "PASS" and row["reason"] == 0:
                                record(node, "pass")
                            else:
                                record(node, "fail", data.decode("utf-8", "replace"))
                            return
                    if len(pending) > 65536:
                        raise ValueError("oversized unterminated serial line")
                record(node, "cancelled" if stop.is_set() else "timeout")
        except (OSError, serial.SerialException, UnicodeError, ValueError) as exc:
            record(node, "error", str(exc))

    def reboot(port):
        cmd = [sys.executable, "-m", "esptool", "--chip", "esp32c61", "--port", port,
               "--after", "hard-reset", "read-mac"]
        subprocess.run(cmd, timeout=max(0.1, deadline-time.monotonic()),
                       check=True, stdout=subprocess.DEVNULL)

    def run_command(device):
        selection = {"54":3,"mcs7":6}[args.phy]
        command = f"RUN {nonce}\n".encode("ascii")
        require(device.write(command) == len(command), "short RUN write")
        device.flush()

    error = None
    try:
        if args.usb_reset:
            with ThreadPoolExecutor(max_workers=2) as pool:
                list(pool.map(reboot, (args.port1, args.port2)))
        # Opening serial never implicitly arms benchmark. DTR inactive, RTS
        # only pulsed for explicit --reset. Partial READY is never sufficient.
        for port in (args.port1, args.port2):
            device = serial.Serial(port=None, baudrate=args.baud, timeout=0.1, write_timeout=2)
            device.dtr = False
            device.rts = args.reset
            device.port = port
            attach_until = min(deadline, time.monotonic() + 5)
            while True:
                try:
                    device.open()
                    break
                except serial.SerialException:
                    if not args.usb_reset or time.monotonic() >= attach_until:
                        raise
                    time.sleep(0.1)
            devices.append(device)
        for node, device in zip(("1", "2"), devices):
            thread = threading.Thread(target=collect, args=(node, device))
            thread.start()
            threads.append(thread)
        if args.reset:
            time.sleep(0.25)
            for device in devices:
                device.rts = False
        with lock:
            while len(ready) != 2 and not stop.is_set() and time.monotonic() < deadline:
                lock.wait(max(0, deadline-time.monotonic()))
            require(not stop.is_set() and len(ready) == 2 and time.monotonic() < deadline,
                    "both READY records were not received in time")
            validate_ready_pair(ready, args.expect_source, args.mode)
            require(args.run and args.allow_flash == (args.mode == "full"), "RUN not authorized")
            armed = True
            armed_at = utc_now()
        with ThreadPoolExecutor(max_workers=2) as pool:
            list(pool.map(run_command, devices))
        for thread in threads:
            thread.join()
    except (OSError, serial.SerialException, ValueError, subprocess.SubprocessError) as exc:
        error = str(exc)
        stop.set()
    except KeyboardInterrupt:
        error = "interrupted"
        stop.set()
    finally:
        stop.set()
        for thread in threads:
            thread.join()
        for device in devices:
            device.close()
        for node in ("1", "2"):
            if results[node]["status"] == "pending":
                results[node] = {"status": "timeout" if time.monotonic() >= deadline else "incomplete"}
        metadata = {
            "schema_version": VERSION, "nonce": nonce, "expected_source": args.expect_source, "phy": args.phy, "scratch": args.scratch,
            "mode": args.mode, "physical": {"1": args.physical1, "2": args.physical2},
            "ready": ready, "started_at": started, "armed_at": armed_at, "finished_at": utc_now(),
            "ports": {"1": args.port1, "2": args.port2}, "baud": args.baud,
            "timeout_seconds": args.timeout, "reset": args.reset, "usb_reset": args.usb_reset,
            "run": args.run, "allow_flash": args.allow_flash, "nodes": results, "error": error,
            "logs_sha256": {n: hashlib.sha256((output / f"node{n}.log").read_bytes()).hexdigest()
                            for n in ("1", "2")},
        }
        (output / "capture.json").write_text(json.dumps(metadata, indent=2) + "\n", encoding="utf-8")
    success = error is None and armed and all(result["status"] == "pass" for result in results.values())
    if not success:
        print(f"Capture failed: {error or results}")
    return 0 if success else 1


def main(argv=None):
    args = parse_args(argv)
    try:
        import serial
    except ImportError:
        raise SystemExit("pyserial is required: install it with pip install pyserial")
    try:
        return capture(args, serial)
    except (OSError, ValueError) as exc:
        print(f"Capture failed: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
