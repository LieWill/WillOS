"""C61 dual T09. Usage: python wcode_t09_live.py COM3 new.log
Replay an existing capture with --replay instead of the port.
Exit 0 PASS, 1 firmware failure, 2 insufficient evidence.
"""
import re
import sys
import time
from pathlib import Path


def verdict(raw):
    text = re.sub(rb"\x1b\[[0-9;]*m", b"", raw).decode("utf8", "replace")
    if re.search(r"assert failed|Guru Meditation|PMA FAIL|abort\(\) was called|panic'ed", text):
        return 1, "firmware failure"
    start = text.find("WillOS PMA start")
    if start < 0:
        return 2, "missing start"
    run = text[start:]
    if run.count("WillOS PMA start") > 1 or re.search(r"ESP-ROM:|Rebooting|rst:0x", run):
        return 1, "unexpected restart"
    if "WillOS PMA PASS hits=68" not in run:
        return 2, "missing final PASS"
    events = [
        r"PMA invalid base rejected",
        r"PMA layout .*base=42080000 region=262144\b",
        r"code_fault,mcause=2,mepc=43e00000,",
        *(rf"region {i} PASS hits={16 + 17*i}\b" for i in range(4)),
        r"T09 dual PASS code=1 data=68\b",
        *(rf"PMA transport step={i} result=0 page=0 txn=\d+/\d+" for i in range(1, 4)),
        r"PMA transport PASS elapsed_us=\d+ scrub=262144 peak=\d+ gap_ms=\d+",
        r"WillOS PMA PASS hits=68\b",
    ]
    pos = 0
    for event in events:
        match = re.search(event, run[pos:])
        if not match:
            return 2, "missing or out of order: " + event
        pos += match.end()
    faults = re.findall(r"code_fault,mcause=(\d+),mepc=([0-9a-fA-F]+)", run)
    if not faults:
        return 2, "missing code fault trace"
    if faults != [("2", "43e00000")] or run.count("PMA transport step=") != 3:
        return 1, "unexpected fault or callback sequence"
    return 0, "dual + allocation + round trip + scrub"


def capture(port, path):
    import serial
    data = bytearray()
    with path.open("xb", buffering=0) as log, serial.Serial(port, 115200, timeout=.1) as dev:
        dev.dtr = False
        dev.rts = True
        time.sleep(.2)
        dev.reset_input_buffer()
        dev.rts = False
        deadline = time.monotonic() + 45
        stopping = False
        while time.monotonic() < deadline:
            chunk = dev.read(max(1, min(4096, dev.in_waiting)))
            if chunk:
                log.write(chunk)
                data.extend(chunk)
                if not stopping and (b"WillOS PMA PASS hits=68" in data or verdict(data)[0] == 1):
                    stopping = True
                    deadline = min(deadline, time.monotonic() + 1)
    return data


if __name__ == "__main__":
    port, filename = sys.argv[1:]
    path = Path(filename)
    raw = path.read_bytes() if port == "--replay" else capture(port, path)
    code, reason = verdict(raw)
    print(("PASS", "FAIL", "BLOCKED")[code], reason, path)
    sys.exit(code)
