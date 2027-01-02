# Controlled two-worker transparent RAM faults (C61, opt-in)

This is a separate manual test App. It never starts automatically on boot,
initializes persistent Wi-Fi or PHY state, mounts a code cache, or writes
Flash data. Both verified experimental boards need compatible 16 KiB
bootloaders, 8 MiB Flash, 2 MiB PSRAM, and matching patched ESP-IDF/runtime.
Independently preserve full pre/post Flash snapshots, verify identity and App
slot and install only the explicitly authorized App. Never use a generated
generic flash target, rewrite bootloader/partition/NVS/eFuse, erase Flash,
or test unknown boards. This fixture needs no new scratch region.

## Build

From repository root with the patched ESP-IDF 6.1.1 environment:

```sh
idf.py -C tests/multifault -B /tmp/will-mf-new \
  -D SDKCONFIG=/tmp/will-mf-new/sdkconfig build
# Verify CONFIG_WILL_WDSM_MULTI_FAULT=y and hardware image metadata.
# Optional compile-only old one-slot comparison; same source and workload:
sed 's/^CONFIG_WILL_WDSM_MULTI_FAULT=y/# CONFIG_WILL_WDSM_MULTI_FAULT is not set/' \
  tests/multifault/sdkconfig.defaults >/tmp/will-mf-baseline.defaults
idf.py -C tests/multifault -B /tmp/will-mf-old \
  -D SDKCONFIG=/tmp/will-mf-old/sdkconfig \
  -D SDKCONFIG_DEFAULTS=/tmp/will-mf-baseline.defaults build
```

Before burning the candidate App, check the linked scheduler hook's ordinary
instruction closure (including resolved AUIPC/JALR targets), not just IRAM_ATTR:

```sh
python tests/multifault/audit_switch.py /tmp/will-mf-new/will_multifault.elf
```

Also review runtime target lifetimes and cache-off data references: an internal
pointer variable by itself does not guarantee internally backed data. The
inspection reports pre-existing terminal SDK assertion/stack overflow and
abort-to-panic edges separately from ordinary scheduling.

The App starts at `FULL MFREADY`, with actual MMU geometry and a naturally
aligned, contiguous 1 MiB protected window. The runner uses the same serial
identity checks and redaction as `tests/transparent_full/run_full.py`.
Supply verified experimental endpoints and identity; keep raw logs and
identifiers private. The script never writes or erases Flash. ROM identity
verification resets each board into its existing App. Use a fresh output
directory.

```sh
python tests/multifault/run_multifault.py \
  --port-a "$PORT_A" --port-b "$PORT_B" \
  --mac-a "$MAC_A" --mac-b "$MAC_B" --out /tmp/mf-result
# The command above stops at READY. Explicit run, only on approved boards:
python tests/multifault/run_multifault.py \
  --port-a "$PORT_A" --port-b "$PORT_B" \
  --mac-a "$MAC_A" --mac-b "$MAC_B" --out /tmp/mf-run --run --repeats 4
# Add --serial-only for a build with the feature disabled.
```

On the C61, two independent FreeRTOS application workers are higher
priority than the single runtime owner. Each worker declares its own
current-generation page. Both have reached their application body before a
single scheduler-suspended dual semaphore release. Both first instructions
are the same explicit hardware RISC-V load site (label mf_load_pc); software
cannot treat a second logical request as an additional actual fault.
Each worker checks actual PMA register-backed span readback, verifies every
word of its 4 KiB page, and where permitted writes/checks the new version.

The functional cases are:

- **PARK:** two distinct remote pages; first load/PC, exact 1024-word reads
  and subsequent writes/checks, two publications, two independent restores,
  each worker's own page grant before and after a forced park, and ordinary
  main task's all-denied readback while both remain parked.
- **SHARED:** both declare the same remote page but only read. Require two
  actual hardware faults, one ownership publication and a coalesced owner
  operation; check both complete 1024-word reads. This does not turn
  unsynchronized competing writes into safe atomic updates.
- **DENY:** workers acquire distinct fixture pages and both park.
  Worker 0 resumes alone and attempts a load from the other worker's page
  without declaring it. Require the controlled in-range hardware fault to
  reject, no instruction completion/no returned data, two normal original
  instruction restores total, and no grants left for the ordinary main.
  Worker 1 then resumes with only its proper grant and verifies its value.
  This does not probe arbitrary addresses or general task memory isolation.
- **STALE:** a wrong-generation fixture ref must never enter the callback.
- **Measured cases:** serial vs simultaneous ABBA on two distinct remote
  pages, same candidate App, same exact data and payload. Source reclaims
  and initializes both pages before each case. Separate old-single-slot
  image can run the exact sequential cases using --serial-only.
  Per-batch scopes, first-touch latency, page throughput, WCP submitted frame
  and retry deltas, internal/PSRAM free/minimum heap, and worker stack high
  water are retained. Network and workload counters are not MAC airtime.

The PARK/DENY/SHARED correctness cases are excluded from latency cohorts.
The benchmark includes application scheduling, validation, fault handling,
participating task launch/join and page migration; it is not raw RF latency.
If the fixture fails or ambiguous serial output is lost, stop and inspect
raw local logs; never resend a faulting CASE or relabel missing logs PASS.
The runner cannot prove arbitrary untrusted code support, cross-core PMA,
concurrent code scopes, arbitrary OS tasks, or power-fail safety. On success,
reset to the manual READY state before releasing serial endpoints and audit
all non-App Flash bytes.

## Required boot protection layout

A 16 KiB hardware MMU alone is not sufficient. The platform's locked cache-region entry must be at PMA15 and dynamic slots 7, 12, 13 and 14 must be unclaimed on entry. A legacy bootloader may already have locked the same broad region at PMA7, even when the application also sets PMA15. The earlier matching PMA7 cannot safely be overridden from the App. The diagnostic prints all slots read-only and the firmware stops before user tasks or grants on mismatch. Do not weaken the gate, repurpose locked/TOR boundaries, or change a bootloader merely to run normal tests.

The permitted lab used a separately authorized temporary compatible boot on the exact boards and reverted the authorized sectors byte-for-byte; this is not something the runner performs. Test output may be delayed on ESP USB/JTAG. The host waits for the exact sequence / version; it may issue one read-only STAT to flush output. It never repeats a SET or CASE, and never uses a STAT as a substitute for a missing outcome.

## Same-image joint multifault/multifragment A/B (v2)

Use run_joint.py with the integrated scheduler, FIFO, control-bundle
and flow-trace components. It always advertises support at secure JOIN,
then changes only the quiescent outbound strategy using PROFILE on both
nodes. The OFF comparison means one fragmented message at a time on this
same candidate image, not an official-old binary or disablement of the
hardware multiple-fault mechanism. The FIFO and bundle comparisons change
only their named feature. Sticky peer/reassembly peaks are absolute
observations, while overlap starts and attempts/retries are counted deltas.
The three scheduling strategies are interleave, burst and adaptive, and the
joint_single, joint_dual, joint_bidi, joint_mixed cohorts compare OFF
against all three features with the adaptive strategy.

    python tests/multifault/run_joint.py --port-a "$PORT_A" --port-b "$PORT_B" --mac-a "$MAC_A" --mac-b "$MAC_B" --out /tmp/joint-smoke --run --smoke --batches 2 --block 1 --matrix single,dual,bidi,mixed,fifo,burst,adaptive,bundle,joint_dual,joint_mixed
    python tests/multifault/run_joint.py --port-a "$PORT_A" --port-b "$PORT_B" --mac-a "$MAC_A" --mac-b "$MAC_B" --out /tmp/joint-complete --run --batches 100 --block 10 --matrix dual,fifo,burst,adaptive,bundle,fault,joint_dual,joint_mixed --trace dual,joint_mixed
    python tests/multifault/run_joint.py --port-a "$PORT_A" --port-b "$PORT_B" --mac-a "$MAC_A" --mac-b "$MAC_B" --out /tmp/joint-next --run --resume-state /tmp/joint-complete/summary.json --batches 100 --block 10 --matrix single,bidi,joint_single,joint_bidi

The final command resumes a completed selected cohort in the same live boot
with a new output directory. Resume verifies epoch, role, sequence,
profile and identities; it never resets or re-arms a previous session.

The ordinary cohort is ABBA in blocks, alternating requester role within
each variant. Transferring a single remote page is a one-scope workload;
a same-peer two-page cohort is two independent concurrent faults.
The bidirectional workload prepares disjoint pages on both endpoints and
dispatches both two-fault operations concurrently (four pages total).
Mixed cohorts run actual independent remote SIGNAL and LOCK/UNLOCK tasks
starting with the data scopes; each sync return status and token is checked.
The fault cohort compares sequential and concurrent fault requests
with identical transport configuration, and shared exercises two
readers of the same remote page. Different modes are not inferred from
plain WCP-only benchmarks.

All SET preparation and output printing are outside device-measured CASE
boundaries. Each worker reports own local began, fault-return and end
relative to the same local start; returned data and exact fault counts are
checked. scope_local_max in a simultaneous two-node case is a maximum of
local durations (not an absolute across-MCU elapsed time); separate host
observed wall time includes serial control and response transmission.
The paired STAT sid captures same-device WCP frames, deadline RTO counters,
SDK BUSY, operation submissions, ownership publications, memory free/low and
actual FreeRTOS cumulative idle/total. CPU percentages include the bounded
host snapshot window, not pure RF CPU time. Worker self accounting includes
only already committed scheduled intervals at self-sample, excludes its final
current slice; deleted/currently running tasks may be in system-state
unaccounted time, never relabelled idle. PSRAM/internal minima are sticky.
Device prints only after measured sections; cached LAST responses use a
tiny PSRAM result buffer and are read-only, exactly tagged and framed.
USB line loss permits one cached LAST; it never repeats a CASE/SET/ALLOC
or advances on incomplete/ambiguous observations. All failures remain in logs;
a smoke or failed partial cohort is not a complete performance sample.

Trace-off is the primary cohort; optional --trace executes distinct
representative diagnostic batches afterwards, arms a bounded PSRAM task
and internal fault ring, dumps after quiescence, and validates event counts,
indices and dropped counters. Interpret clock deltas on each node only.
No cross-MCU subtraction or identification of driver callback with a specific
packet without a unique validated attempt. A trace with dropped/missing
records is not proof of a complete timeline. For old PMA7-locked boot
layout, firmware safely prints BLOCKED/manual and sleeps without arming,
network tasks, Flash operations or reset loop.
