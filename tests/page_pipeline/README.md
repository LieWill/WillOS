# Full-page WDSM pipeline benchmark (two authorized C61 boards)
The executable does not start networking on boot. Ready means serial command
is needed; no persistent pairing or NVS service, no new partition writes.
The bench uses the existing RAM-backed peer service, encrypted ESP-NOW and
fixed HT20 72.2 Mbps, and a verified runtime event-driven owner. The 64 KiB
MMU project matches the previous synchronization fixture profile.

Build baseline from an unchanged source cohort with this test directory copied
in, or candidate with the three implementations merged:
```sh
. "$WILLOS_C61_SDK/export.sh"  # ESP-IDF v6.1.1 with ESP32-C61 target
cd tests/page_pipeline
idf.py -B /path/to/build -D SDKCONFIG=/path/to/build/sdkconfig -D PAGE_PIPELINE_NEW=OFF build
# Candidate: -D PAGE_PIPELINE_NEW=ON (separate clean build).
```
The coordinator must verify the Flash map, actual image header, and board
identity and preserve full backups. Use App-only validated writing; this
fixture neither flashes nor reads Flash. The Python program imports the in-tree `tests/short_latency/run_dual.py` Board helper,
checks the supplied identity directory (contains the expected per-port
`<port>-flash-id.log` files), and resets/arms only the two explicitly provided ports.

```powershell
python run_dual.py PRIVATE_IDENTITIES NEW_OUTPUT --ports PORT_A PORT_B --modes 0 3 3 0 --cycles 12
# Baseline old cohort: --modes 0 0
# Single-factor candidate: --modes 0 1 2 3
# --trace is optional (smaller cohorts recommended).
# At the end reset both back to manual waiting:
python run_dual.py PRIVATE_IDENTITIES FINAL_OUTPUT --ports PORT_A PORT_B --final-ready
```
Runner establishes independent RAM pairing, allocates four pages at node 1,
transfers references to node 2, defines independent signal home objects at both
nodes, then fills every page with a deterministic nonsparse 4096-byte word
pattern. A batch submits 1/2/4 separate acquisitions on the owner. On BUSY,
the next page is not silently lost: it is retried after progress or ticks. On
arrival all bytes are verified, then all data rewritten with the next version.
Node 2 acquires first, node 1 acquires back; exact payload is independently
checked in both directions. Each batch is finalized before the host issues
the next direction. Timing is measured locally inside the owner from its first
attempt until all callbacks, and independently captures post-submission page
latency and full-page verification cost. Mixed runs start an independent
priority-6 application task for one real remote SIGNAL per batch.
No cross-board timestamp subtraction. Host gaps/reset/serial output are not
part of the batch callback metric. This does not simulate continuous unordered
multi-origin traffic. Summary records before/after cumulative counter
differences; tx_frames and diagnostic counters include background/control
traffic and are not MAC airtime/physical frames. Do not claim all difference
attributable to the page operation. Raw output retains per-page queue/refill
delays. Each cohort starts and ends quiescent; frozen/waiting nonzero abort
instead of resetting an uncertain handoff.

The candidate supports optional --last-replay: if the complete ST BATCH
record is missing, LAST repeats cached statistics only (no page re-acquire).
Missing ST PAGE detail rows are explicitly counted and excluded only from
individual-page timing. A completed BATCH with errors=0 proves all payloads
were received and verified by board code; a missing or invalid BATCH fails.
Candidate serial records are paced outside the measured MCU interval, so host
turnaround is not comparable directly to the old image.
