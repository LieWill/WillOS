# Authorized 16KiB full20 code-only benchmark

This isolated fixture uses the original legacy 16KiB image and 3 cold/reopen/hot groups, no cross-page helper test or repeated network benchmark. Requester (role 1) only: entire 1MiB scratch external overlay starts at 0x500000 and is verified blank at run; program and erase are hard-bounded to [0x502000,0x524000), additionally limited to exactly the expected 22 sector attempts and 74412 written bytes for these nine samples. Provider (role 2) serves app-embedded pages and never mounts or writes scratch. Both require verified actual 16KiB MMU before READY, no automatic RUN, and fixed authenticated HT20 MCS7 SGI. Successful reboot is not proof of cold validity; capture must verify all proof logs and complete nine rows; all external Flash ranges must be audited separately. App-only installs must not touch boot, NVS, partition or eFuse. Rollback restores only prior App on failure, never overwrites the boot.

## Reproduction and manual gate

Use two clean separation-of-role builds of the local SDK (ESP-IDF v6.1.1); set
`-DBENCH_NODE=1` or `2` and `-DBENCH_PAIR_DIR=/path/to/private-pair` in separate
build directories, following the original benchmark's pairing-header template.
Never place the real pairing header inside source/logs. Confirm the MMU header,
actual Flash map and full 8 MiB snapshots before any authorized App-only write.
Map the two verified experimental boards to role 1 (requester) and role 2
(provider). The physical labels A/B are anonymous; both must differ. Replace
REQUESTER_SERIAL and PROVIDER_SERIAL with the confirmed ports. These names are
not an authorization to flash: the role-specific private MAC binding, actual
16KiB MMU, independently acquired complete 8MiB backups, exact partition map
and blank requester scratch verification remain mandatory. The RUN switch
is only a manual acknowledgement after explicit authorization; never use it
to infer permission or overwrite an existing cache.

```powershell
python capture.py --requester-port REQUESTER_SERIAL --provider-port PROVIDER_SERIAL --physical1 A --physical2 B --mode full --phy mcs7 --scratch Y --expect-source SOURCE_ID --usb-reset --check-only --out fresh-check --timeout 20
# Only after explicit cache-write authorization and successful read-only checks:
python capture.py --requester-port REQUESTER_SERIAL --provider-port PROVIDER_SERIAL --physical1 A --physical2 B --mode full --phy mcs7 --scratch Y --expect-source SOURCE_ID --usb-reset --run --allow-legacy-index-scratch --out fresh-run --timeout 120
python report.py fresh-run
```

SOURCE_ID is the firmware content fingerprint embedded by the build, not a Git commit.
The measured run used the original pre-arm single geometry marker firmware; both
ports were captured and validated in **each** check and formal run. The included
source repeats the same pre-arm markers each second to make serial acquisition
more robust; no measurement-path or storage-boundary change. After use, the
requester explicitly refuses further RUN without erasing anything. Never rerun
against a nonblank cache. Verify the reported counts and full Flash diff.

The original physical measurements used the then-current fixed-port capture and its original instrumented image; the public parameterized CLI is a reproducibility-only change, not an extra measurement. Keep local raw captures, device identifiers, backup images, build images and keys out of Git.
