#pragma once
#include "willos/txn/transaction.h"
will_txn_t *will_txn_open_nvs(will_wcp_t *net, uint8_t master, uint8_t roster);
