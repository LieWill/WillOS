# ESP32-C61 dual-board synchronization fixture (manual only)

This fixture uses a real runtime owner and separate FreeRTOS application task,
not ECHO. It pairs two authorized test boards in volatile RAM only. All tests
are manually armed after reset. It requires already verified identities and
pre/post full Flash backup/alignment checks done by the operator; do not run
against arbitrary devices. Preserve boot/table, NVS, eFuse and other partitions.

- Build this project with ESP-IDF v6.1.1 and C61, using its central configuration
  mirror. Keep the actual board's CPU/MMU and partition geometry.
- Keep operator-confirmed per-port private identity logs in PRIVATE_IDENTITIES.
  Run from this source tree so the runner uses the in-tree short_latency Board
  helper. The two distinct Windows COM port labels must refer to different
  previously verified boards. The test application must already be flashed
  and verified; the helper checks chip identity at each reset.
- Run: python run_dual.py PRIVATE_IDENTITIES NEW_OUTPUT --ports HOME_PORT CLIENT_PORT.
  Substitute the two verified port labels. It does not write Flash.
  It starts one application worker per call, exercises real WDSM writes/reads,
  signal and mutex competition, stale/unknown, physical watchdog resets and
  one deliberately omitted application reply. The omitted reply is injection,
  not physical RF loss. No pairing keys are printed or persisted by this script.
- Analyze the final fixture with python analyze.py OUTPUT_DIRECTORY --home-log HOME_PORT.log --client-log CLIENT_PORT.log --short.
  First-round explicit sync data used the preceding fixture; use without
  --short for that older data (priority comparison, not ACK comparison).
- The trace records home commit and requester's local pre-callback and app
  restore markers separately. Never subtract the two MCUs' absolute clocks.
  SDK submission counters include background control, not true air frames.
- After test completion do a full Flash readback and compare changed regions,
  reset both to manual READY and release their ports. Do not leave an active test.
