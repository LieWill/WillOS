# Optional flow tracing

Standalone host ring check from the repository root:

    cc -std=c11 -D_POSIX_C_SOURCE=200809L -DWILL_FLOW_TRACE=1 -pthread \
      -Ifirmware/components/will_common/include \
      -fsanitize=address,undefined -fno-pie -no-pie \
      tests/flow_trace/host.c firmware/components/will_common/src/flow_trace.c \
      -o /tmp/will-ft-host && /tmp/will-ft-host

The recorder has no default payload allocation. Diagnostic fixtures compile
hooks with WILL_FLOW_TRACE=1 for will_net, will_wdsm and will_wcode, then arm
caller-owned buffers at quiescent boundaries. Task records may be in PSRAM;
actual fault entry/resume use a distinct internal-DRAM recorder and require
CONFIG_ESP_TIMER_IN_IRAM. 1024 task records and 128 fault records cost
20,480 + 2,560 bytes. Atomic fetch-add claims a unique slot without LR/SC retry; a reservation
past capacity increments the applicable dropped counter. Never replace records, block, allocate or
print in a hook. Stop with workload drained, retry stop while any writer
remains, then export the stable view. Drop counts are separate by ring;
a truncated trace cannot establish a complete causal sequence.

All times are low 32 bits of a local microsecond clock, valid modulo wrap for
windows shorter than 2^31 microseconds (about 35 minutes). Each arm has a
new epoch token; delayed writers from a previous arm and RX timestamps
older than arm are excluded rather than mixed in. Never subtract timestamps
across MCUs. Correlate the same
boot session's WCP transaction/peer/type/sequence with PAGE_REQUEST/PUBLISH
page+generation. Task faults have their own locally unique IDs and followers
record the leader's fault ID. TX_QUEUE seq is local ticket; TX_SUBMIT,
TX_REJECT, RX observation, matched ACK/FINISH seq is wire sequence. TX_CB
has aggregate pending/status only: driver credits do not prove which
ticket completed or airtime. RX_CALLBACK timestamp is captured on callback
entry and emitted when owner inspects the frame structurally; it is not
proof of auth. RX_AUTH instead records successful secure HMAC/target checking
before deeper dispatch/session validation; ACK_MATCH and PAGE_PUBLISH
are authenticated application protocol paths. TX/RX frame observations
and BUNDLE_TX/RX flags encode low six bits fragment and high two bits lane.
An accepted BUNDLE_TX or validated BUNDLE_RX records the physical carrier
(type, peer, transaction, sequence, flags); the immediately following
BUNDLE_CHILD records are logical child submissions (flags=0) or authenticated
dispatches (flags=1), with the child's id/sequence and aux=carrier sequence.
They are not extra SDK frames. Match child to the preceding corresponding
carrier event in the same local trace when no records were dropped.
ACK_MATCH flags=lane, aux=lower32 bits of WINDOW received bitmap.
RETRY flags=fragment, aux=early fast retry. PAGE_REQUEST/PUBLISH id=txn,
seq=page, aux=generation. No payload, task pointer or key is stored.

CPU accounting on single-core ESP uses FreeRTOS real scheduler runtime.
Fixture config: FREERTOS_USE_TRACE_FACILITY,
FREERTOS_GENERATE_RUN_TIME_STATS, FREERTOS_RUN_TIME_COUNTER_TYPE_U64,
FREERTOS_RUN_TIME_STATS_USING_ESP_TIMER. Sample before/after in application
task, outside measured work. 'other_us' is cumulative accounting residual
(includes deleted/currently-running task counter), not idle. API false or
incomplete disallows quantitative claims. Compare snapshots by task ID,
one boot, check task churn and monotonicity, use idle delta/total delta.
It is scheduler accounting (ISR effects charged to execution context),
not a direct cycle attribution of every CPU or RF operation.
