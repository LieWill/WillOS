#include "txn_internal.h"

bool will_txn_abort(will_txn_t *txn) {
    if (!txn || txn->storage_failed || txn->local != will_txn_view(txn)->leader.leader_id)
        return false;
    bool aborted = false;
    for (unsigned i = 0; i < WILL_TXN_MAX_IN_FLIGHT; ++i) {
        if (txn->slots[i].record.state != WILL_TXN_PREPARING)
            continue;
        txn_decide(&txn->slots[i], false);
        aborted = true;
    }
    return aborted;
}
