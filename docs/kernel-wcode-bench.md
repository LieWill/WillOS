# Combined kernel code/memory bench: isolated real-WCP A/B

This is an opt-in fixture, not normal production cache migration. Both nodes
use one identical immutable trusted pack and the same encrypted ESP-NOW/WCP
runtime. Node A/1 registers the embedded images as the sole page provider;
node B/2 registers no images, so its controlled worker uses
will_runtime_page_pull for all cold bytes, never an embedded local fallback.
The common firmware contains the source blobs for role symmetry, but only
A registers them. Manifest and Catalog preserve separate padded vs effective
SHA-256 domains. Both pages have exactly 16252 effective bytes, including
trusted NOP fill after the actual code returns, no executable dependency in
the Footer tail. The same 4096-byte synchronous pull shape is used for A/B.

## Physical scratch geometry

Existing production/experimental cache and all prior evidence are preserved.
Only the explicitly approved, independently FF-verified node B/2 subregions of
the 8 MiB device use the following coordinates:

| Candidate | Scratch extent [start,end) | Format |
|---|---|---|
| A1 mode=0 sample=0 | 0x450000..0x46c000 | 64KiB centralized index +3 slots |
| B1 mode=1 sample=0 | 0x46c000..0x474000 | 2 Footer slots |
| A2 mode=0 sample=1 | 0x474000..0x490000 | 64KiB centralized index +3 slots |
| B2 mode=1 sample=1 | 0x490000..0x498000 | 2 Footer slots |

The old index backend retains actual 60-record index geometry and commit
algorithm (8 × 8KiB ring, CRC-last), but admits at most 3 physical data slots
and preserves one shadow spare. A valid-CRC index with any live record
outside that bound, or with no shadow spare, causes open to fail closed.
This does not represent the production full-capacity replacement policy.
Footer scans exactly two slots, refuses erase, uses the same trusted manifest.
Dedicated partition object plus offset/size binds read/write/erase and true
MMU map addresses. The special scratch label and exact ranges are permitted
only with the fixture's compile definition. Ordinary firmware still defaults
to its unmodified centralized-index partition path and cannot open these
scratch regions.

Each cold index sample programs two 16KiB images and two 5052-byte index
records, 42872 bytes / 8 physical program calls; erases are 2×4 data sectors
plus 2×2 index sectors = 12×4KiB. Each Footer cold sample programs two
16KiB slots, 32768 bytes / 8 physical program calls, zero cache erase
because the approved region is blank. Existing code guard must already be
all-zero and is verified read-only; A never starts the code loader and its
empty guard is untouched. Bootloader, partition table, NVS, eFuse and any
prior cache are excluded. No extra data-cache erasure or cleanup is permitted.

## Workloads and real correctness

Sample0 compares ordinary pure two-page cold call (entry100, value43) under
both formats. Sample1 compares **nested cold** under both formats; do not
combine these two workloads into a four-sample latency percentile. A owns
the 4096-byte data page with a permutation of 0..1023, B starts the
will_vmem_run scope with the authenticated reference, then executes
entry150 locally with its scoped pointer and count=1024. The entry calls
helper250 across page boundary. helper's load at 0x42784014 triggers a real
WDSM data fault; after migration and original instruction recovery, it
doubles every value and returns sum1047552. The scope checks both independent
statuses, one data load fault and one original restore. A reacquires and
validates all 1024 values. No naked local pointer is transmitted. Code fault
mepc is 0x42780020 and 0x42784008 during nested entry, and 0x42780000,
0x42784000 for pure cold/reopen. Each nonowner worker is single scope; no
parallel user workers. Code/data exceptions may nest at task level, not
inside an ISR waiting on RF.

All four candidates then run 1000 pure hot calls (43), which must not add
faults/downloads/Flash writes; stop and reopen same backend region, verify
cache recovery and two actual instruction mapping faults with no new
download or program. Provider coverage counters capture all eight requested
chunks per two pages (4096×3 +3964 each); retries may add provider callbacks,
but the requester must record exactly 8 accepted pulls/32504 bytes, no
fallback. WCP frame/byte/retry and owner statistics are sampled on the
single network owner via runtime_post, excluding fixture logging from the
timed call wall time except existing trap trace and nested scope diagnostics.
Heartbeat/control activity may be included in deltas. Flash API program,
erase and read wall times include driver and gate overhead, not direct
physical SPI1 cache-off duration; max API call time is diagnostic only.
Owner cumulative max-gap includes intentional idle. No claim of a measured
worst-case interrupt-off time or physical interleaved Flash/radio concurrency.

## Reproduce offline build

Source trusted RV32 code in tests/transparent_pair/code_pack. With patched
ESP-IDF exported, run that directory's build.sh with a new pack output
directory, then export KERNEL_PACK=<absolute path> and configure the combined
tests/transparent_pair application. It embeds pages.c and the two binary pages.
Do not use generic flash instructions; real hardware tests require separate
identity/backup/authorized scratch verification.

### Exact offline build (from repository root)

Prepare and export the patched ESP-IDF v6.1.1 as documented in the main README.
Use fresh, external directories (no reuse of old packed files or sdkconfig):

```sh
PACK_DIR=$(mktemp -d)
BUILD_DIR=$(mktemp -d)
bash tests/transparent_pair/code_pack/build.sh "$PACK_DIR"
KERNEL_PACK="$PACK_DIR" idf.py -C tests/transparent_pair -B "$BUILD_DIR" \
  -D "SDKCONFIG=$BUILD_DIR/sdkconfig" build
python -m esptool --chip esp32c61 image-info "$BUILD_DIR/will_transparent_pair.bin"
```

Check the generated image/SDK config for C61, 8 MiB hardware, 16 KiB MMU,
the expected app/partition geometry, and hardware trap enabled. No one should
copy a generic flashing command from this document. Use a separately authorized
experimental App-only deployment only after independently reading the actual
partition and backing up each device. The program has no automatic test on boot.

Host-only regression (no devices needed):

```sh
TEST_BUILD=$(mktemp -d)
cmake -S tests/wcp -B "$TEST_BUILD" -DCMAKE_BUILD_TYPE=Debug -DWILL_TEST_NINE=ON -DWCP_SANITIZE=ON
cmake --build "$TEST_BUILD" -j
ASAN_OPTIONS=detect_leaks=0 ctest --test-dir "$TEST_BUILD" --output-on-failure
bash tests/transparent_pair/model/run_host_hybrid.sh
```

### Manual benchmark coordinator

`tests/transparent_pair/run_benchmark.py` is a portable, redacted-log adaptation
of the serial command and verification workflow used for the hardware test.
It does not program Flash, initialize partitions/guard, or erase devices.
It resets both independently identified prepared devices, checks their actual
ROM MAC and identical READY application VA; session keys are ephemeral
and not printed or written to disk. It then sends phase commands only after
manual arming. Requires Python, pyserial and ESP-IDF v6.1.1 esptool environment.
Use the local computer's actual serial devices and independently verified MACs;
logs stay outside the repository. A/1 and B/2 are roles, not fixed devices.
Example arguments use shell variables populated **by the authorized operator**.

```sh
python tests/transparent_pair/run_benchmark.py --help
python tests/transparent_pair/run_benchmark.py 1 \
  --port-a "$PORT_A" --port-b "$PORT_B" --mac-a "$MAC_A" --mac-b "$MAC_B" \
  --log-root "$LOG_ROOT" --confirm-prepared-boards --pairs 20 \
  --ordinary --ordinary-samples 20
# Repeat the same command with mode 4 for the same-address candidate.
# Mode 5 is a separate synthetic BUSY / submit reject / delayed-ACK case.
```

For code A/B, the same coordinator accepts `--code 0:0 1:0 1:1 0:1`
mode:sample cohorts. **Do not run a listed code cohort unless node B's exact
exclusive scratch extent in the table above has been independently read and
verified all FF, its 16 KiB guard already reads all-zero, and that specific
write/erase budget is authorized.** Then explicitly add
`--confirm-blank-code-scratch`. A nonblank cohort must not be run again by
erasing prior data. Each run must use independently provisioned compatible
test firmware and an exclusive serial session. No automatic retry of mutating
commands after timeout; a read-only STAT is allowed to collect buffered output.
The index cohorts write/erase their designated cache sectors even when
initially blank. The Footer cohorts use blank slots without erase; they do not
establish a general no-erase lifetime.

The coordinator checks PAIR STEP status, 1024 exact values/checksum, source
nonwritable + target writable grant, original fault/restore evidence, retries,
ordinary Fetch/Apply duplicate and stale-reference rejection, code PCs,
payload/Provider coverage and cache rescan. JSON output separates workloads,
has nearest-rank distributions for repeated data phases; a single code cohort
does not support latency percentiles. Check both endpoint logs; keep logs
local, review redaction before sharing. Reset both to manual READY after testing,
without arming RUN again, and verify protected Flash remains unchanged. Do not
publish backups, raw pairing details, or generated images.
