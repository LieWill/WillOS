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
    parser.add_argument("--scratch", choices=("Y",), required=True)
    parser.add_argument("--requester-port", "--port1", dest="port1", required=True)
    parser.add_argument("--provider-port", "--port2", dest="port2", required=True)
    parser.add_argument("--physical1", choices=("A", "B"), required=True)
    parser.add_argument("--physical2", choices=("A", "B"), required=True)
    parser.add_argument("--expect-source", required=True)
    parser.add_argument("--mode", choices=("full",), required=True)
    runmode = parser.add_mutually_exclusive_group(required=True)
    runmode.add_argument("--run", action="store_true",
                        help="explicitly authorize sending RUN after validating both devices")
    runmode.add_argument("--check-only", action="store_true", help="collect both READY gates without sending any RUN")
    parser.add_argument("--allow-legacy-index-scratch", "--allow-flash", dest="allow_flash", action="store_true",
                        help="acknowledge only independently authorized requester scratch [0x502000,0x524000), max 22 sectors/74412 bytes; no NVS epoch")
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
    if not args.port1.strip() or not args.port2.strip() or args.port1.strip().casefold()==args.port2.strip().casefold():
        parser.error("identify two distinct ports; requester must run BENCH_NODE=1, provider BENCH_NODE=2")
    if args.physical1==args.physical2:
        parser.error("assign distinct anonymous physical labels A and B")
    if not hex_id(args.expect_source, 40):
        parser.error("--expect-source must be the 40-character lowercase source content ID")
    if args.allow_flash != args.run:
        parser.error("--allow-legacy-index-scratch must accompany RUN and is forbidden in check-only mode")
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
    geometry = set()
    gate = set()
    checked = False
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
                        data=data.rstrip(b"\r")
                        if data.startswith(b"CODE16_CONSUMED_OR_UNAVAILABLE") or data.startswith(b"CODE16_GEOMETRY_REFUSED"):
                            raise ValueError(f"node{node}: device refused code16 arm")
                        if data.startswith(b"CODE16_READY_GEOMETRY "):
                            require(data==b"CODE16_READY_GEOMETRY config=16384 hardware=16384 entries=512",
                                    f"node{node}: incorrect hardware geometry")
                            with lock: geometry.add(node); lock.notify_all()
                            continue
                        if data.startswith(b"CODE16_ARM_GATE "):
                            expected=f"CODE16_ARM_GATE node={node} blank_required={1 if node=='1' else 0} manual=1".encode()
                            require(data==expected, f"node{node}: incorrect physical gate")
                            with lock:
                                if node in geometry: gate.add(node); lock.notify_all()
                            continue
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
                                if node in geometry and node in gate:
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
        command = f"RUN {nonce} {selection} {args.scratch}\n".encode("ascii")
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
            require(geometry=={"1","2"} and gate=={"1","2"}, "incomplete hardware arm gates")
            checked=True
            if args.check_only:
                results={"1":{"status":"ready"},"2":{"status":"ready"}}
                stop.set()
            else:
                require(args.run and args.allow_flash, "RUN not authorized")
                armed = True
                armed_at = utc_now()
        if not args.check_only:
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
            "ports": {"1": args.port1, "2": args.port2},
            "roles": {"1":"requester","2":"provider"},
            "scratch_write_scope": {"node":1,"start":0x502000,"end_exclusive":0x524000,"max_erase_sectors":22,"max_program_bytes":74412},
            "baud": args.baud,
            "timeout_seconds": args.timeout, "reset": args.reset, "usb_reset": args.usb_reset,
            "run": args.run, "check_only": args.check_only, "allow_flash": args.allow_flash,
            "ready_gate": {"geometry":sorted(geometry),"manual":sorted(gate)},"nodes": results, "error": error,
            "logs_sha256": {n: hashlib.sha256((output / f"node{n}.log").read_bytes()).hexdigest()
                            for n in ("1", "2")},
        }
        (output / "capture.json").write_text(json.dumps(metadata, indent=2) + "\n", encoding="utf-8")
    success = error is None and checked and ((args.check_only and not armed) or
        (armed and all(result["status"] == "pass" for result in results.values())))
    if success and args.check_only: print("CODE16 CHECK-ONLY PASS requester/provider; NO RUN sent")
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
