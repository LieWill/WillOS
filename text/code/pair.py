"""Generate private lab keys once for both builds. Never include this file's output in reports."""
import os
import secrets
import sys
from pathlib import Path

out, c61, s3 = sys.argv[1:]
os.umask(0o077)
addresses = [bytes.fromhex(s.replace(":", "")) for s in (c61, s3)]
if any(len(a) != 6 or a[0] & 1 or not any(a) for a in addresses) or addresses[0] == addresses[1]:
    raise ValueError("two distinct STA MAC addresses required")
with (Path(out) / "pair.h").open("x") as f:
    for name, data in zip(("c61", "s3", "link_key", "primary_key"),
                          addresses + [secrets.token_bytes(16), secrets.token_bytes(16)]):
        print("static const uint8_t %s[]={%s};" % (name, ",".join(map(str, data))), file=f)
