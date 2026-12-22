#include "txn_internal.h"

bool will_txn_abort(will_txn_t *txn) {
    if (!txn || txn->local != txn->config.master ||
        txn->state != WILL_TXN_PREPARING)
        return false;
    txn_decide(txn, false);
    return true;
}
