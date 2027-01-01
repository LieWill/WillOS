# C61 256-page transparency and Footer A/B fixture

This separate App exercises the controlled 4 KiB data scopes, three dynamically managed
PMA grants and actual encrypted peer transfers; optional P2 measures the 16 KiB code
cache. It never automatically starts a workload on boot. Results and limitations are
in [stage 2](../../docs/kernel-stage2.md) and [Footer production](../../docs/footer-production.md).

From the repository root with the patched ESP-IDF 6.1.1 environment active (build only):

```sh
# P0 only, no embedded P2 pack.
idf.py -C tests/transparent_full -B /tmp/willos-full-p0 \
  -D SDKCONFIG=/tmp/willos-full-p0/sdkconfig build

# Optional combined P0/P2 fixture, same App for two boards.
bash tests/transparent_full/p2_pack/build.sh /tmp/willos-p2-pack
idf.py -C tests/transparent_full -B /tmp/willos-full-p2 \
  -D SDKCONFIG=/tmp/willos-full-p2/sdkconfig \
  -D WILL_P2_FOOTER_BENCH=ON -D P2_CODE_PACK=/tmp/willos-p2-pack build
```

Use matching administrator-approved experimental boards. Verify the C61 identity,
8 MiB Flash, 16 KiB MMU, actual partition table, independent full backup and write/readback
range before any authorized App-only installation. Do not run the generic flash/erase
command or rewrite an existing bootloader, partition table, NVS, eFuse or cache. P2 uses
only preverified isolated scratch: index `0x600000–0x700000`, Footer `0x700000–0x800000`;
these addresses can be occupied on other deployments. The fixture refuses nonblank
scratch on first cold test, and requires a pre-existing correct zero guard. The new
production Footer partition is not the fixture's temporary scratch registration.

On a host with `pyserial` and `esptool` available, set `PORT_A`, `PORT_B`, `MAC_A`, `MAC_B`
to your verified serial endpoints and chip identities. Do not publish real identifiers or
keys. Without `--run`, the driver stops at the idle gate; use a new output directory each time.

```sh
python tests/transparent_full/run_full.py --port-a "$PORT_A" --port-b "$PORT_B" \
  --mac-a "$MAC_A" --mac-b "$MAC_B" --out /tmp/willos-full-result --run --negative
```

For the combined build, an independently authorized, blank P2 region can be tested with
`--run --code-only` (instead of `--negative`), or `--run --p2` after P0. The P2 cold path
programs the test cache and explicitly retires one page. To compare only eager/lazy
reopen of the already populated, trusted Footer test cache, choose `--run --reopen-only`;
no new pull/program/erase is allowed. Never rerun P2CODE against nonblank media as a retry.
The driver holds completed DO results by sequence, uses a read-only LAST on missing output,
and never resends the operation. Keep raw serial and redacted command journals locally;
report failures explicitly instead of converting missing measurements into PASS. Do not use
optimized Python (`-O` or `PYTHONOPTIMIZE`), which disables validation assertions.

For a controlled owner-loop comparison use the **same combined App**, payload, PHY,
roles and a new run directory: `--owner-policy legacy-scan` keeps the previous full
service-deadline scan but uses the production wait, `--owner-policy deadline` uses
the optimized scan and single-use owner wait snapshot, and `--owner-policy tick`
retains the previous 1 ms compatibility loop and full scan. These are separate booted
RAM-only P0 runs; all use the same validated pregrant policy. `--idle-sample-ms 500`
(default) records bounded idle before allocation. Per-service polls, deadline scans/skips,
transport/worker dirty counts and idle samples appear in the raw log and summary.
Counters include the diagnostic owner calls, so compare equivalent command sequences;
max owner gap includes intentional sleep and is not a service-latency bound.

For a new independently authorized *blank* Footer-only requester region, the experimental
`--run --cold-footer-only` command installs only two trusted pages using the fixed 4096 B
whole-page worker bridge, measures cold/hot/reopen, and performs no retirement/reuse.
It is not a retry or an upgrade of an existing cache. `P2COLD CHAIN` and actual provider
chunk/byte and WCP frame counters establish the workload; do not infer fewer RF chunks
merely from fewer worker submissions. The logical A role is provider and B requester,
regardless of which physical verified board is used for each role.
