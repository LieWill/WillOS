# Production Footer v3 code cache (C61 16 KiB; conditional default)

The supported C61 16 KiB shared-trap profile selects Footer with
metadata-first scan by default. CONFIG_WILL_WCODE_FOOTER_CACHE selects the
new path only with a trusted
production wrapper and a verified, dedicated will_code_footer partition
of exactly 1 MiB. The fresh C61 default partition profile (also available explicitly as
firmware sdkconfig.footer16) appends the dedicated region, after preparing the patched ESP-IDF. That
profile reserves 0x700000–0x800000 for the dedicated format; it does not
change any preceding partition. Provisioning a new partition table on a device with existing data requires
backup and layout validation. Some historical layouts used 0x700000 for
will_code or unregistered scratch; do not repurpose that data implicitly.
App-only upgrades retain the actual on-device table. If the separate Footer
partition is absent the loader uses the checked legacy index path. Disable
CONFIG_WILL_WCODE_FOOTER_CACHE for the legacy backend, or only
CONFIG_WILL_WCODE_FOOTER_LAZY_SCAN for the verified eager scan.

## Trusted pack and selecting fallback

Generate trusted code pages with tools/willpack/pages.py --page-size 16384
--footer-production. The tool emits will_pages, will_pages_catalog and
will_footer_manifest. Set runtime configuration .pages=&will_pages,
.catalog=&will_pages_catalog, and .footer_manifest=&will_footer_manifest. The normal firmware loader forwards this trusted wrapper from runtime configuration. The cold Footer path can receive a whole page into one internal staging allocation and use an owner-driven block chain; it validates the source once and still checks complete physical readback before and after the commit marker. Legacy partial-pull callers remain supported.
The existing application hook will_app_runtime_configure supplies this
configuration; ordinary application packs without the wrapper remain source
compatible. The loader checks the wrapper at startup, and identifies the
chosen cache on the console.

- Missing wrapper (legacy pack), missing dedicated Footer partition, or a
  possible legacy index magic in its first 64 KiB: explicit logged fallback
  to the existing will_code16 index backend. No write or erase is performed
  to the proposed Footer region before the decision. A malformed declared
  wrapper, rejected physical geometry, media read errors, or guard failure
  instead fail closed; do not silently treat them as a legacy pack.
- A configured boot (Footer or legacy fallback) verifies the exact
  dedicated shared guard. An all-zero guard needs no writes. A wholly
  erased (all-FF) writable guard may be initialized directly to zero,
  without an erase, followed by complete readback. A mixed/non-guard
  image, including interrupted initialization, fails closed and requires
  explicit offline review. Direct bound benchmark/fixture entry points
  require the pre-existing all-zero guard and never initialize it.
- Existing 64 KiB code cache/format has its own geometry and remains on the
  existing index path. Footer cannot be selected there.
- The production wrapper is not a network signature or a dynamic manifest
  trust protocol. The application owns the immutable trusted manifest and
  source identity; current Provider identity is static. Its canonical SHA
  covers all page identities and all entry identities in their emitted order
  (little-endian fixed-width fields, independent domain and build generation).
  The Catalog SHA remains over effective bytes, the page SHA over effective
  bytes followed by zero padding to 16384. Footer's layout field contains a
  domain-separated SHA over the wrapper hash plus original page layout.
  Older v3 experimental raw-layout records cannot be accepted as production
  records, even though both use the 128-byte v3 physical Footer format.

## Physical format and state

64 physical slots of 16384 bytes each, no centralized index. 16252 B
maximum effective bytes, at least four zero guard bytes, 128 B Footer.
Only trusted pack code with no control/data path accessing the metadata
tail is supported; the guard is not a general control-flow proof.
Keep the existing 32 virtual-code-page bound and one controlled worker.
Hardware read/program/erase/map addresses derive from the same validated
partition object and offset; no caller-supplied independent mapping base.

Startup scans all 64 slots and is read-only. Blank slot = physically all FF.
Exact trusted identity plus full physical prefix/metadata/commit+SHA validation
becomes usable. With validated duplicate identities, the lowest physical
slot is canonical; duplicates are not mapped. Retired marker all-zero is
safe only if the prefix and full trusted metadata still verify. Unknown,
foreign, partial writes and torn erase slots remain quarantined.

The loader preserves at least one blank shadow spare during normal operation.
A miss with only one blank spare requires an unpinned, verified canonical
LRU victim; write the new slot, validate full readback and final commit marker,
then retire/erase the victim. Never erase a prior valid page to create an
unverified replacement. If all candidates pinned, no safe spare, or no safe
reclaim candidate, return BUSY. A mapping failure never publishes a live
alias or a pin; committed bytes may be recovered on reopen. Pins block
eviction. Previously validated duplicate copy may be reclaimed only while its
canonical copy remains verified and committed. A trusted fully retired
slot may be reclaimed lazily. Revalidation before these erases is mandatory.

Explicit retirement detaches its unpinned mapping, writes and reads back
the all-zero retirement marker, then erases the slot and verifies every byte
FF. If write/erase/readback fails, quarantine; a crash with the new verified
page committed before the old page retires can leave no spare on reopen,
in which case retain all verified pages and refuse new miss until safe
explicit eviction or known duplicate/retired reclamation restores a spare.

For a version transition, unknown old slots are not automatically deleted.
The owner may call will_wcode_footer_reclaim_prior with the independently
trusted prior production wrapper and exact physical slot index. Reclaim only
if the complete old identity verifies, and either the old slot is durably
retired or the strictly newer current page at the same VA already has a
verified committed copy. Never erase a last verified old page to make room
for an unverified new version. If unknown/torn/foreign slots occupy the
region, preserve them; offline explicit re-provisioning with prior backups
may be required. A malformed wrapper/hash or untrusted stale identity does
not authorize any erase. No automatic migration of legacy index or old
experimental Footer pages. Dynamic manifest, remote attestation and general
arbitrary code control-flow validation are not implemented.

The selected Footer format uses synchronous pull; previous index
pipeline, DMA and preerase remain separate. Statistics show total actual
scanned slots, live/free/quarantined/retired/duplicate, LRU and reclaimed
slots. Full-capacity/wear models exercise 64 physical slots and pin pressure;
a 32-VP manifest cannot contain 64 distinct simultaneously authorized pages.

## Controlled real hardware A/B

See [the separate fixture build and manual-run procedure](../tests/transparent_full/README.md).

The optional P2 fixture uses two verified, isolated, temporary 1 MiB
partitions inside explicitly authorized erased Flash, 0x600000–0x700000
(index) and 0x700000–0x800000 (Footer). Only fixture compile flag
WILL_P2_FOOTER_BENCH authorizes these exact labels/ranges. The board table
is not changed. The requester waits for manual commands, verifies each
entire region physically FF before first run and refuses repeat writes
to nonblank scratch. Both code pages have exactly 16252 effective bytes
and use the same generated production wrapper. Only node 1 registers
provider images/serves the actual WCP requests; node 2 never registers
local images. Same fixed synchronous 4096 B batches and monitored
provider chunk coverage; each two-page cold request pulls eight chunks
totalling 32504 B. Non-code heartbeat traffic may be included in WCP deltas.

The index path retains actual full legacy 60-data-slot index geometry,
two installs plus original index CRC commit (42872 B program, 12×4 KiB
erase sector operations). Footer full-region scan reads all 64 slots,
cold two installs program 32768 B, zero erase because scratch already
blank. Then 1000 hot calls and stop/reopen complete cache verification,
no new Flash writes or pulls. Footer additionally explicitly retires
one verified unpinned page, erases four sectors and reinstalls that
single page (16388 B program including 4 B retirement marker); reopens
again and verifies both cached pages. This proves full physical scan and
one physical retirement/reuse, not 64 simultaneously occupied executable
pages or hardware LRU pressure. Host NOR models separately exercise
near-full pinned shadow/LRU, retirement/power interruption, duplicate,
whole-manifest identity and high slot 63. Never claim physical power loss
based on model interruption or software reopen. Flash API wall time and
owner cumulative gap include driver/gate/idle overhead, not an exact
SPI1-cache-off interval.


## Default metadata-first blank-candidate scan and eager fallback

`CONFIG_WILL_WCODE_FOOTER_LAZY_SCAN=y` is the supported Footer profile default;
`n` selects the original full eager scan as a fallback. The startup optimization reads the 128-byte tail of each
slot and retains full-page trusted validation for every non-FF tail, including
committed, retired, duplicate and unknown contents. All-FF tails are merely
unchecked candidates; no such slot is recorded as free, executable or
reclaimable. Before a miss can consume a candidate, the whole 16 KiB must be
read and checked for FF; a nonempty prefix is quarantined. Candidates are
checked until two verified spares are available or none remain, before the
existing shadow/LRU rule decides whether an install is safe. Failed reads
stop the attempt without writing or erasing. This shifts empty-slot proof to
the first miss but does not defer trusted committed-page verification.

The isolated P2 benchmark's `P2REOPEN 0` (eager) and `P2REOPEN 1` (lazy)
commands reopen the already-populated approved Footer scratch using the same
trusted pack. This measurement disables network pull, guard initialization,
program, and erase. It compares startup plus two real mapped code faults,
without further cache data writes. It is not a cold-download benchmark.
