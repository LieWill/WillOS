# Offline C61 16KiB read-only Footer hot comparison
Only existing two-page P2 Footer fixture at 0x700000 and zero guard at 0x2ec000.
Verify full Flash backup and identity before App-only installation; the recorded
cohort had exact committed pages and guard on a single verified requester board. This test never writes
cache/guard/NVS, never pulls network data and never enables Wi-Fi.
The exact previously packed two-page manifest is mandatory. No regeneration of
a different pack. The probe waits WCH READY for a single RUN; no auto test.
Build against the patched ESP-IDF:
    export P2_CODE_PACK=/absolute/path/to/exact/p2-code-pack
    idf.py -C tests/wcode_hot -B /path/to/build -D SDKCONFIG=/path/to/build/sdkconfig -D P2_CODE_PACK=$P2_CODE_PACK build
WILL_CODE_HOT_COMPARE is a fixture-only compile policy. It invokes prior exact
legacy touch, resident lookup and release algorithms, not artificial delay.
Explicit mode 0/1 shares the readonly Footer object, fixed VA, two verified real
slots, function entry 100/argument 21; each call acquires, invokes and releases.
Both pages primed. Old/new interleaved by round. Close and unmap before opening
protected trap loader. Direct mode 2 runs same function 1,000 times in checked
hardware execution scope. Scope total and body are both timed; two snapshot calls
inside scope are timed separately, and the residual includes scope enter/exit
plus checks/timestamp overhead. Same-scope snapshots assert no hot page activity.
No interrupt masking or delay in measured paths. CPU default 160MHz.
The branch test invokes entry 150 with count=0: branch skips next page, returns
UINT32_MAX, with one actual hardware exception and one verified cache hit.
Then count=1024 verifies conditional helper page fault, 1,047,552 checksum,
and double every word. Both use existing Flash (mapping-cold, not RF-cold).
Also checks outside scope snapshot, wrong manifest/id/version/ABI body never run,
and cross-task scope, stop, evict refusal while active; existing function remains
valid. Test does not imply arbitrary untrusted user code safety.
Report no program/erase, downloads, quarantine. Each of 30 rows per mode contains
1,000 calls. Two-page fixture differs from historical 1-page benchmark.
