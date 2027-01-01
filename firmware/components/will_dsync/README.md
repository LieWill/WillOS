# will_dsync: owner-mediated distributed synchronisation

The service is opt-in: set will_runtime_config_t.enable_sync on secure WCP
nodes. It does not choose a global leader or create application objects on boot.
The object handle is {home, object, generation}. The designated object's home
must explicitly define it with will_dsync_define(will_runtime_sync(runtime), ref,
is_mutex) from the runtime owner. All clients must agree on a **new, externally
fenced** generation and home. An existing generation must never be reconstructed
after ambiguous shutdown. Generation increment alone does not make old physical
actions or local writes safe; prove all old holders stopped and the protected
resource has been fenced first.

Application APIs are in willos/runtime/sync.h: signal, wait_after, lock,
trylock, unlock, query, cancel. Calls wait only on the application task (not the
owner/ISR). Async submission is available to the owner via willos/dsync/dsync.h.
will_runtime_post transports small immutable operation parameters, and the owner
copies the result to a bounded heap exchange. Pending calls expire at the original
caller budget; timeout means UNKNOWN, not that a lock was released or a signal
was not recorded. Use QUERY or CANCEL with the same request identity until an
authoritative terminal result is known. QUERY is a wait-for-terminal query (not
a nonblocking queue snapshot); CANCEL after grant returns the grant, not release.

Each object has four caller lanes per authenticated node session. The application
must assign lanes to concurrent tasks explicitly and serialize a lane's use.
For each ref, peer, boot session and lane, seq starts at 1; known terminal
predecessors may retire by advancing exactly once. Duplicate operations and
result retransmits reproduce stored results; delayed previous sequences cannot
execute again. Do not advance on UNKNOWN/INVALID/STALE/OWNERDEAD blindly.
A cancelled not-yet-delivered op has a tombstone; a queued cancel is serialized
at home. Trylock BUSY is a known terminal outcome, unlike transport BUSY.
No recursion, condition variables, shared/read locks, counting semaphore or
persistent lock recovery are implemented. Events are monotonic generation
notifications, not a counting semaphore; wait_after checks and registers
atomically at home and READY is pushed to eligible waiters. Multiple notifications
may coalesce into a newer seq.

A mutex uses FIFO **home acceptance order**, not wall clock fairness. A valid
holder receives one monotonic nonzero fencing token, and UNLOCK must match that
holder identity and token. Neither heartbeat failure, timeout, reconnect nor a
new caller session releases a grant. A vanished queued client can conservatively
hold the queue or become an unreachable holder; availability is sacrificed
rather than silently regranting ownership. Home restart without an explicitly
defined, externally fenced generation rejects existing objects. Never use this
as a hard real-time or automatic failover guarantee.

The module does not make WDSM automatically coherent. The caller completes its
actual WDSM write/publication before releasing with a monotonic app-defined
marker, and the next holder validates marker and obtains the corresponding
snapshot/ownership before dependent access. The home validates monotonic marker
and token only; it cannot prove the underlying write. This first version does
not provide cross-page publication transactions or physical actuator fencing.

Wire protocol: P0 reliable authenticated unicast SYNC_OP/SYNC_RESULT, 44-byte
canonical LE payload v1. Fields include object/home/generation, caller lane and
seq, authenticated boot session and value/marker. No native function/pointer or
struct pointer transfer. Full WCP authentication and existing credit/RTO
remain. Normal uncontended request is one application round-trip, with separate
WCP feedback; queued waits need subsequent READY/GRANTED push. Retry uses the
same request identity. The adapter has 16 local pending slots and the home uses
four object slots with at most four caller lanes per configured node. Admission
is bounded. A timeout retires only a local callback or transmit ticket, not the
authoritative operation.

will_dsync_short_ack(ds, true) is an **explicit experimental opt-in** on both
ends of a homogeneous implementation. A request advertises ability to settle
its already-sent ticket through a matching authenticated definitive result; if
the home also enables support, it suppresses one independent request ACK only
after successfully enqueueing that result. The response retains its own ACK.
Requester verifies identity, expected op echo, status/value/token/marker and
pending ticket. Deferred pushes, errors, queue congestion and non-opted peer use
explicit ACK. Do not enable for older unknown implementations. Runtime defaults
remain off; application task priority is also unchanged.

Host regressions: tests/dsync_host, integrated with tests/wcp CTest
(dsync_core, dsync_transport, dsync_runtime_wrapper). Two-board test-only
fixture: tests/dsync; user-board test requires manual explicit pairing,
identity/backup checks and App-only verified installation. All test/delay/fault
injection hooks are compiled only into this fixture; no automatically armed
test on device startup.
