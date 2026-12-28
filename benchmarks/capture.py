#!/usr/bin/env python3
"""Capture benchmark output concurrently from two serial devices."""
import argparse
import json
import subprocess
import sys
import threading
from concurrent.futures import ThreadPoolExecutor
import time
from datetime import datetime, timezone
from pathlib import Path

try:
    import serial
except ImportError:
    raise SystemExit("pyserial is required: install it with pip install pyserial")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port1", required=True)
    parser.add_argument("--port2", required=True)
    parser.add_argument("--out", required=True, help="new output directory")
    parser.add_argument("--timeout", type=float, required=True, help="deadline in seconds")
    parser.add_argument("--baud", type=int, default=115200)
    reset = parser.add_mutually_exclusive_group()
    reset.add_argument("--usb-reset", action="store_true",
                       help="reboot both C61 USB-JTAG ports with esptool before opening")
    reset.add_argument("--reset", action="store_true", help="pulse RTS with DTR inactive")
    args = parser.parse_args()
    if args.timeout <= 0 or args.baud <= 0:
        parser.error("--timeout and --baud must be positive")
    if args.port1 == args.port2:
        parser.error("the two ports must be distinct")

    output = Path(args.out)
    try:
        output.mkdir(parents=True, exist_ok=False)
    except OSError as exc:
        parser.error(f"cannot create output directory: {exc}")

    for node in ("1", "2"):
        (output / f"node{node}.log").touch()
    started = datetime.now(timezone.utc).isoformat()
    deadline = time.monotonic() + args.timeout
    stop = threading.Event()
    lock = threading.Lock()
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

    def collect(node, device):
        marker = f"BENCH_END node={node} status=".encode()
        pending = b""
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
                        line, pending = pending.split(b"\n", 1)
                        line = line.rstrip(b"\r")
                        if marker + b"FAIL" in line:
                            record(node, "fail", line.decode("utf-8", "replace"))
                            return
                        if line.endswith(marker + b"PASS reason=0"):
                            record(node, "pass")
                            return
                    # Bound memory if a device emits an unterminated line.
                    if len(pending) > 65536:
                        pending = pending[-65536:]
                record(node, "cancelled" if stop.is_set() else "timeout")
        except (OSError, serial.SerialException) as exc:
            record(node, "error", str(exc))

    error = None
    def reboot(port):
        cmd = [sys.executable, "-m", "esptool", "--chip", "esp32c61", "--port", port,
               "--after", "hard-reset", "read-mac"]
        subprocess.run(cmd, timeout=args.timeout, check=True, stdout=subprocess.DEVNULL)

    try:
        if args.usb_reset:
            with ThreadPoolExecutor(max_workers=2) as pool:
                list(pool.map(reboot, (args.port1, args.port2)))
        # Configure control lines before opening, avoiding an intentional reset by default.
        for port in (args.port1, args.port2):
            device = serial.Serial(port=None, baudrate=args.baud, timeout=0.1)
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
            # Let both readers drain boot output before releasing reset.
            time.sleep(0.25)
            for device in devices:
                device.rts = False
        for thread in threads:
            thread.join()
    except (OSError, serial.SerialException, subprocess.SubprocessError) as exc:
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
            "started_at": started,
            "finished_at": datetime.now(timezone.utc).isoformat(),
            "ports": {"1": args.port1, "2": args.port2},
            "baud": args.baud,
            "timeout_seconds": args.timeout,
            "reset": args.reset,
            "usb_reset": args.usb_reset,
            "nodes": results,
            "error": error,
        }
        (output / "capture.json").write_text(json.dumps(metadata, indent=2) + "\n", encoding="utf-8")
    success = error is None and all(result["status"] == "pass" for result in results.values())
    if not success:
        print(f"Capture failed: {error or results}")
    return 0 if success else 1


if __name__ == "__main__":
    raise SystemExit(main())
