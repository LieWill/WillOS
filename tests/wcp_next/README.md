# Dual C61 WCP transport benchmark

This manual RAM-only fixture compares the same integrated firmware with local runtime policies. It requires two explicitly identified, authorized C61 devices. No firmware or Flash writes are performed by the runner. App-only installation and full Flash range audit are external to this fixture. Never issue a generic flash command or initialize a partition. The Wi-Fi driver is deliberately fixed at HT20 72.2 Mbit/s, secure unicast with ephemeral RAM-only peer credentials, and the same inherited window/credit policy for every cohort. PHY/NVS storage must be disabled.

## Build

Use a prepared ESP-IDF checkout supporting the C61. The bench uses the legacy 64 KiB MMU geometry and does not touch the code/PSRAM MMU scope. From repo root:

```sh
idf.py -C tests/wcp_next -B /tmp/will-wcp-next -D SDKCONFIG=/tmp/will-wcp-next/sdkconfig -D WCP_NEXT_MULTIFRAG=ON -D WCP_NEXT_MUX=ON build
```

The two feature options expose only the candidate negotiation/switch interfaces; omit them for a baseline-source compile check. All on/off comparisons use the **same** fully integrated image. Baseline capabilities remain negotiated and receive-side compatibility remains present, but outgoing multi-fragment and mux policy is off. Mode bits:

- bit 0 (`1`): send multiple independently reassembled fragments to a peer
- bit 1 (`2`): send opportunistic control multiplexing / reliable tail attachment
- bit 2 (`4`): existing optional WDSM three-slot page preparation (always enabled for the controlled 4/5/6/7 experiment; mode 0 also measures previous strict default)
- All profiles retain explicit terminal TAKEN ACK and identical DSYNC short ACK policy.
- A failed runtime switch, missing negotiated capability, unexpected identity or missing complete counter line aborts; no fallback measurement is labeled as optimized.

## Run

After app-only lab deployment and readback verification, Windows Python with the existing serial/esptool dependencies can execute:

```text
python tests/wcp_next/run_dual.py <identity-log-dir> <new-output-dir> --ports <verified-port-A> <verified-port-B> --modes 0 4 5 6 7 7 6 5 4 0 --widths 1 2 4 --mix 0 2 --cycles 8 --last-replay
python tests/wcp_next/analyze.py <new-output-dir>/summary.json
```

Each width has eight ping-pong pairs per cohort, so both directions are equally represented. Mode order is palindromic. A later higher-sample confirmation should repeat modes 4/7 or the proposed production configuration in reversed ABBA order. Mix 0 is isolated pages, mix 1 adds SIGNAL, mix 2 adds concurrent SIGNAL and LOCK/UNLOCK from independent tasks to the same peer while pages transfer. Every page is byte-for-byte checked on every acquire; successful batches write a deterministic new value to verify the next direction. No timeout is interpreted as success or as proof of reliable cancellation.

For extra opposing feedback / tail multiplex opportunities, add `--duplex` (or separately execute widths 2 with a small smoke sample then increase). Each board transfers two distinct pages to the other, launched concurrently, and the roles swap on each iteration; setup and restoration are excluded from metrics. Run duplex as a separate trial if a failed baseline would interrupt the main one-way matrix. It does not claim simultaneous RF on a single radio. The endpoint throughput is sum of verified payload bytes divided by sum of same-endpoint batch latency; for duplex this is **not** aggregate shared channel throughput.

`--last-replay` can only request cached diagnostics from the completed batch, never replay a migration. Use `--stat-parts` with the updated fixture for six short lines from one atomic owner snapshot. The app task emits the captured snapshot after the owner callback, and each part contains an identical sample identifier, unique request tag, part index/total and same-sample sentinel. The host accepts only complete, consistent snapshots; it discards torn or incomplete lines and retries an entirely fresh read-only command tag, never a mutation or partial snapshot. This mode has no effect on measured task/transport timing, except outside measured windows when reports are read. `--trace` is optional (a bounded ring of 6144 samples; overflow rejected) and should remain off for comparable latency. On completion or failure an external coordinator must validate the full Flash difference, reset both boards and verify the manual `ST READY` state without issuing RUN:

```text
python tests/wcp_next/run_dual.py <identity-log-dir> <new-ready-log-dir> --ports <verified-port-A> <verified-port-B> --final-ready
```

## Metrics

- Batch latency: from owner accepts the batch to all page-acquire callbacks; full payload verification occurs separately.
- Per-page completion: from batch begin and from accepted submission; missing detail is explicitly tracked rather than inferred.
- Mean / P50 / P95 / max are pooled across raw samples. No timestamps from distinct MCUs are subtracted. Separate async SIGNAL/LOCK/UNLOCK latency reflects full application request/response.
- Verified payload throughput excludes verification/host gap and includes normal ownership protocol wait.
- `tx/rx` WCP frame submissions and `retries` transport retry events are not over-the-air MAC measurements. Retry events per 100 WCP TX is a counter ratio, not a packet-loss probability. `fragt` counts fragment retry events; `rtobulk`, `rto1` are timeout causes. `switches` counts actual alternate in-flight ticket transmission; `peerpeak/rpeak` receive reassembly peaks are cumulative lifetime maxima, not per-case delta.
- `muxctl/muxtail` count successful MUX standalone/tail submissions, `muxitx/muxirx` count control child records, `muxrx` accepted aggregates. Zero counters mean no measured multiplex opportunity; do not imply improvement solely from capability negotiation.
- Heap free / largest block / minimum ever free are collected for internal 8-bit and PSRAM at each boundary. Minima are lifetime cumulative, not per-profile peak; memory tax from enabling receive capabilities must additionally compare baseline and integrated build/instance allocations.
- Exact board serial data and ephemeral keys must not be published. Pairing keys are never printed/stored by runner.
