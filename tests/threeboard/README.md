# Three-board RAM acquisition benchmark

An isolated test application, no kernel changes. On stock 64-KiB boot geometry,
manual READY; no code cache, NVS, flash writes or automatic benchmark. Configure
each node via RUN3 id mac1 mac2 pmk lmk1 lmk2 epoch (peer IDs ascending, distinct
pairwise random LMKs and common ephemeral PMK/epoch). Each board owns its unique
page references; use ALLOC index (0..11), REF index page generation on others,
and FILL tag index version on the current owner. Every successful BENCH verifies
all 1024 words per page and writes version+1 after taking ownership. Use BENCH
tag width version mix offset syncpeer; width 1..4, mix 0..2. GEN and DEFINE set
up optional synchronization objects. Require distinct pages for concurrent flows.

OPT tag mode: bit 0 multi-fragment/interleave, bit 1 short-control bundle,
bit 2 WDSM prepare pipeline, bit 3 bulk RTO floor 40 ms, bit 4 receipt-release event wake,
bit 5 (32) dynamic SDK data headroom, bit 6 (64) peer/short fairness,
bit 7 (128) proactive receipt drain, bit 8 (256) owner action budget.
Bit 9 (512) narrows bit 5 to real ready DSYNC business traffic only;
it is invalid on its own. Existing modes are unchanged. A2 is 32+512:
compare 16 (receipt wake only), 48 (wake+original headroom), and
560 (wake+A2); use separate same-image ABBA cohorts (16 vs 560,
48 vs 560), not three arms mixed into one ABBA. Mode 0 is the reference
(no experimental optimizations). Use STATP for owner-snapshot nine-part
counters; SESSION checks same boot epoch, LAST replays completed RAM results
without repeating acquisitions. Require all two peers online and negotiated
capabilities, unchanged epoch, zero outstanding queues/frozen/reassembly between
cohorts. Page start/end are local elapsed times; batch begin_us is local timer
only, not comparable across MCUs. Report host wall as separate orchestration
observation, not a cross-node hardware clock or RF concurrency.

OWNERS tag returns a local bitmask using live-token will_mem_peer_local and a
4-byte local read of each bound generation, never a network request. At quiescence
validate that the three masks are disjoint and match the expected ownership map.

The fixture can independently toggle receipt event-wake. Production enables it by default for Peer-pages clusters. STATP part 6 adds cumulative
receipt_waits/receipt_wakes (saturated receipt admission waits and actual
release-triggered wakes). Compare deltas only. The owner setter requires
quiescence; OPT retries its existing bounded read/apply loop. A completed
payload failure latches the fixture into read-only STAT/P, OWNERS, SESSION
until reset; never perform another business operation after an uncertain result.

## Receipt-release A/B

Use the same firmware and the staggered host startup to avoid synchronized
startup collisions (700 ms between node startups). No automatic RUN on boot.
For historical A/B, fixture OPT bit 16 explicitly enables receipt wake; the current production option CONFIG_WILL_WDSM_RECEIPT_WAKE defaults on for Peer-pages clusters. The following commands use explicit authorized
C61 COM ports, identity logs in the current artifact directory, and separate
new output directories. Replace PORT_A/B/C with your verified local serial port labels; do not publish private identity logs.

    python run_receipt.py . smoke --ports PORT_A PORT_B PORT_C --run --smoke --batches 3 --block 1 --matrix single,fixed,triangle,fanin,fanout,mixed,idle --modes 0 16 --readback-ms 250
    python run_receipt.py . formal --ports PORT_A PORT_B PORT_C --run --smoke --batches 50 --block 5 --matrix single,fixed,triangle,fanout,mixed,fanin --modes 0 16 --readback-ms 250 --resume-state smoke/summary.json
    python receipt_trace.py . trace --ports PORT_A PORT_B PORT_C --run --smoke --batches 6 --block 1 --matrix single --modes 0 16 --readback-ms 250 --resume-state formal/summary.json

The --smoke flag permits a reduced explicit sample size, not a different firmware
or workload. Check the completion state and unique ownership gates; never
resend an interrupted business command. The report includes real physical
benchmarks, not code-page or fault-instruction benchmarks.

### Iteration tracing and mode controls

Use reference mode 80 (receipt wake + peer fairness). Candidate bits are
1024 proven historical receipt reclaim on authenticated reacquisition (I1),
2048 negotiated TAKEN-implicit terminal transfer ACK (I2), and
4096 native owner self-wake elision (I3). A2 bit512 still requires bit32.
The reference advertises TAKEN capability but explicitly disables the
local suppression policy before its first transport step; OPT verifies
both peer capability and actual selected enable state under quiescence.
Each candidate is independently paired with reference or the accepted prior
mode; do not pool partial ABBA cohorts.

Example diagnostics: run_three.py ID_DIR NEW_OUT --ports PORT_A PORT_B PORT_C
--nodes 3 --run --smoke --batches 2 --block 1 --matrix single,fixed,triangle,mixed
--modes 80 1104 --trace single,fixed,triangle,mixed. For reportable performance
use at least 100 batches/arm in complete groups; trace probes are separate
after all performance batches. Two-node comparison keeps the third device in
manual READY; same physical pair and role mapping.

Trace ring R is 6144 x 16 bytes in PSRAM, plus F (existing WDSM flow hooks)
128 x 20 bytes, allocated only at explicit ARM. No per-event hot print.
R rows: local us, event, wire type, transaction (fixture APP/OWNER/FINISH
use batch tag), auxiliary (fixture APP/FINISH = actual page; OWNER = width).
F rows: local us, event, wire type, peer, flags, transaction, actual page,
generation. F events 15 REQUEST and 16 PUBLISH tie WCP transaction to page;
R H_TX/H_RX carry measured HMAC duration in auxiliary. R RX and DISPATCH
share wire sequence; TX callback is aggregate, do not assign callback to
each ticket. Both rings require zero overflow and exact received counts.
Parsed trace stages are requester-local only, report unknown if no match.
No absolute timestamp subtraction across MCUs. STATP adds redirects/hints,
actual P2P message counters, receipt occupancy/proofs and native self-wake
elision; TX/large/RX slots are gauges, not deltas.
