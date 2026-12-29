#pragma once
#include "willos/txn/transaction.h"
/* The leader restores NVS during layout binding, or on its first poll when
 * running a standalone transaction service. */
will_txn_t *will_txn_open_nvs(will_wcp_t *net, uint8_t master, will_node_mask_t roster);
