# Isolated 16KiB C61 conditional scope remote-cold test

This opt-in experiment is not a production app or a flasher. The two page
images are the 16,252-byte trusted payloads from the existing P2 pack:
entry 150 in page 1 branches to helper 250 in page 2 only for a 1,024-word
input. Entry 100 calls the page-2 helper. The generated pack is reproducible
from `tests/transparent_full/p2_pack/build.sh` with the patched matching
ESP-IDF/RV32 toolchain and Footer-production packer. The two page payloads are generated outside the source tree, not checked-in App binaries or raw Flash images.

## Preconditions and builds

- Use only an explicitly authorized experimental pair of ESP32-C61 boards,
  with known-compatible bootloaders, true 16KiB MMU, 2MiB PSRAM,
  matching ESP-IDF v6.1.1 and independently verified 8MiB full backups.
- Verify the actual partition map, read-only all-zero 16KiB guard at
  0x2ec000, and the entire requester RAM-registered external scratch view
  [0x600000,0x700000) is unpartitioned and all FF. If absent, occupied,
  ambiguous or incompatible, stop. Do not alter any production partition,
  bootloader, partition table, NVS, PHY calibration data or eFuse.
- Obtain explicit authorization for requester-only programming in the exact
  32KiB range [0x600000,0x608000), with cumulative attempted-program budget
  32768 bytes and **zero erase**. Firmware enforces this with the dedicated
  compile-only guard; the Provider cannot mount a cache or write scratch.
- Keep the private role-specific pairing header outside the source tree.
  Use the accompanying template as a format reference and insert actual
  verified STA MACs, fresh random PMK/LMK. Role 1 is Provider, role 2 is
  Requester; a role image on the wrong hardware must refuse READY. Never
  publish pairing headers, compiled Apps or raw logs/Flash snapshots.

With the reviewed patched SDK environment active, run from this directory:

```sh
idf.py -B BUILD_PROVIDER -D SDKCONFIG=BUILD_PROVIDER/sdkconfig -DFIXTURE_NODE=1 -DPAIR_DIR=/absolute/private-pair-dir build
idf.py -B BUILD_REQUESTER -D SDKCONFIG=BUILD_REQUESTER/sdkconfig -DFIXTURE_NODE=2 -DPAIR_DIR=/absolute/private-pair-dir build
```

Verify each image header and authorized factory App slot independently.
Only a separately approved, backed-up App-only installation is permissible.
Leave the boards manually waiting. No automatic test runs or scratch erases.

## Manual serial validation

Replace REQUESTER_SERIAL/PROVIDER_SERIAL with the locally verified distinct
serial ports. The runner never resets/flashes devices and cannot retry a
consumed or failed write:

```sh
python run_scope_cold.py --requester-port REQUESTER_SERIAL --provider-port PROVIDER_SERIAL --out ready-check --check-only
# Only after explicit scratch authorization and successful independent audit:
python run_scope_cold.py --requester-port REQUESTER_SERIAL --provider-port PROVIDER_SERIAL --out cold-run --run --allow-requester-scratch
```

The runner requires role-specific actual-hardware/manual READY gates. It
validates one guard exception and one download for the false branch (no
page-2 request), then one for the true branch, all 1024 words updated and
original return correct, exactly four provider chunks per page. The hot
scope performs 30,000 direct cross-page calls, with no code faults/downloads
or extra code cache writes. It also checks ABI/version, runtime owner
rejection, concurrent scope/stop/evict rejection, cancellation and unload.
The requester halts on any failure, with no erase or automatic retry; reboot
with consumed/nonblank scratch refuses RUN. Audit full Flash afterwards.

The original hardware measurements used fixed local serial names and the
specific tested images. The parameterized public runner changes only device
selection; it is not an additional experiment or proof of every board's
compatibility. Retain the original evidence privately; public summaries use
anonymous roles and explicitly state measurement conditions.

The two fixture pages are reproducibly generated from
`tests/transparent_full/p2_pack/build.sh`; do not check generated objects or
Flash images into the repository. Run the script with an isolated output
directory before building and pass its path as `-D P2_CODE_PACK=/absolute/path/to/pack`.
The physical tests used a byte-for-byte matching pack.
