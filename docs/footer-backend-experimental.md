# Footer v3 isolated code-cache experiment

Default index cache and existing partition selection do not change. No
conversion from index or Footer v2 is implemented. This is a single-loader
experiment; only the caller can designate an exclusive, authorized raw NOR
region. will_wcode_open_footer(m, io, slots) requires an isolated region of
slots × 16 KiB with logical offset 0 at its start. On C61 the explicit
will_wcode_start_footer_partition(m, loader, label, offset, slots, allow_erase) integrates
the same page space into controlled trap recovery. The hardware loader resolves
a dedicated partition object internally; same object and range back read,
program, erase and map. No independently supplied physical base/raw callbacks.
Production entry accepts only the dedicated will_code_footer partition. The
explicit test build has an exact compile-time will_code16 scratch exception
(0x440000..0x450000; erase disabled). The hardware adapter requires an existing verified all-zero
shared guard and never initializes or erases that guard.

## Layout and identity

Use tools/willpack/pages.py --page-size 16384 --footer. Effective payload is at
most 16252 bytes, followed by at least four zero bytes before the 128-byte
Footer at offset 16256. This guard does not authenticate control flow: only
the trusted packer's constrained cross-page transfers are supported. The page
canonical SHA-256 is the digest of effective bytes followed by zeros to
16384; the Catalog's digest remains over effective bytes. The Footer pack
binds the same build generation into both identities without conflating hashes.

Format v3 retains the magic, CRC, final 4-byte commit marker and adds unit ID,
version, Provider and build ID to reserved bytes. All fields, including VA,
ABI, size, layout fingerprint and padded digest, are compared against the
immutable trusted manifest. The actual physical slot content must verify. v2
does not become v3 automatically. Provider is a static identity today;
changing Provider conservatively creates a miss and leaves old media
quarantined. A future dynamic manifest must independently define content and
authenticated-provider/routing domains.

## Lifecycle / failure

- Startup reads each slot: all-FF is free, exact valid trusted Footer becomes
  resident metadata; all others quarantined. Scan is read-only; a failed read
  aborts opening. Duplicate complete same-identity slots deterministically
  choose the lowest physical slot. Others remain quarantined; explicit
  eviction of canonical slot is refused while duplicate could resurrect on
  reopen.
- Cold miss requires an unused blank slot and synchronous authenticated pull.
  Digest helper checks the payload before programming. Existing Footer
  installer rechecks blank media, programs and verifies prefix and metadata,
  writes marker last, validates complete readback. Slot is quarantined once
  mutating API is entered, until commit succeeds. Uncertain writes cannot be
  reused or mapped in same session. Reopen may recover fully committed trusted
  bytes even if earlier backend returned failure.
- Mapping is published only after verification. Pins are owned by the existing
  controlled scope. Mapping failure does not publish a map or create a pin,
  but committed verified bytes can be retried. Mapping eviction detaches only
  unpinned aliases. No automatic destruction of valid Flash pages to make
  room: full/quarantined slots return BUSY before pull.
- Explicit eviction refuses active pins or duplicate conflict, detaches
  mapping, clears/checks marker, then erases selected slot. Erase/readback
  failure remains quarantined. Interrupted marker write may leave previous
  valid bytes recoverable on reopen; caller gets failure. Other slots are
  never erased.
- No automatic reclamation of unknown, partial, stale or duplicate slots.
  No central-index migration, background preerase, DMA pipeline, async-only
  pull, or direct local-image bypass. Caller must enforce exclusive media
  access and no concurrent OTA/Flash writes. Unexpected unverified state
  cannot fall back to legacy physical offset/digest.

## C61 isolated fixture, not production deployment

Select tests/code/main/footer_goal.c with WCODE_MODE=footer-goal. Its only
writable cache range is 0x440000..0x44ffff in the audited experimental
will_code16 partition; the whole range must be FF and existing code guard
must be zero. It rejects every erase request. Five trusted packed pages each
contain 16252 B of actual effective bytes, including deterministic RV32 NOPs
after the return; two form a real cross-page call. One RUN after the exact
normal READY triggers cold two-page fault, 1000 hot calls, fill four slots,
fifth BUSY without replacing any successful page, then stop/reopen and verify
all four by instruction execution. The local embedded pull excludes RF.
Loader stop/reopen does not equal physical power loss. Each blank slot is
programmed at most four physical calls (8192,8064,124,4), no code-cache erase.
After completion or a nonblank boot, it seals and accepts no RUN. Existing
production index/data untouched. Never run on unapproved real device or use
a generic full-image FLASH command.

commit_us encloses complete Footer install (including hash/readback), write_us
is a subset of physical backend write wall time; footer_read_us is physical
read time inside the primitive, footer_scan_us complete startup validation.
They are not independently additive. Writes counts logical backend calls;
fixture separately reports physical esp_partition_write calls. Prior
standalone Footer A/B used small effective payload, not comparable to this
integrated full-payload path or RF.
## Reproduce trusted five-page pack and offline fixture

With the patched C61 ESP-IDF v6.1.1 SDK exported, build in fresh directories
outside the repository. The five assembly files and trusted manifest are
in tests/code/footer_pack. The build refuses an existing pack directory.

```sh
FOOTER_ROOT=$(mktemp -d)
bash tests/code/footer_pack/build.sh "$FOOTER_ROOT/pack"
idf.py -C tests/code -B "$FOOTER_ROOT/build" \
  -D IDF_TARGET=esp32c61 -D "SDKCONFIG=$FOOTER_ROOT/build/sdkconfig" \
  -D SDKCONFIG_DEFAULTS=sdkconfig.footer-goal \
  -D "PACK=$FOOTER_ROOT/pack" -D WCODE_MODE=footer-goal build
```

This is offline compilation only. The exact same five 16,252-byte generated
payloads, layout, manifest C and SHA file were reproduced byte-for-byte.
Use the explicit verified blank/zero-guard and backup gates above; there is no
generic deployment command and no erase-to-retry on an existing cohort.
