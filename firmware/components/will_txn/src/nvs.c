#include "willos/txn/nvs.h"
#include "willos/port/flash_gate.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include <stdlib.h>

typedef struct {
    nvs_handle_t handle;
    bool opened;
} txn_nvs_t;

static const char *const tag = "will_txn";

static bool open_store(txn_nvs_t *store) {
    if (store->opened)
        return true;
    if (!will_port_flash_gate_enter()) {
        ESP_LOGE(tag, "Flash gate timeout");
        return false;
    }
    esp_err_t result = nvs_open("will_txn", NVS_READWRITE, &store->handle);
    will_port_flash_gate_leave();
    if (result != ESP_OK) {
        ESP_LOGE(tag, "open directory: %s", esp_err_to_name(result));
        return false;
    }
    store->opened = true;
    return true;
}

static will_txn_store_result_t read_store(void *ctx, const char *key,
                                         uint8_t *data, size_t *size) {
    txn_nvs_t *store = ctx;
    if (!open_store(store))
        return WILL_TXN_STORE_ERROR;
    if (!will_port_flash_gate_enter()) {
        ESP_LOGE(tag, "Flash gate timeout");
        return WILL_TXN_STORE_ERROR;
    }
    esp_err_t result = nvs_get_blob(store->handle, key, data, size);
    will_port_flash_gate_leave();
    if (result == ESP_ERR_NVS_NOT_FOUND)
        return WILL_TXN_STORE_MISSING;
    if (result != ESP_OK) {
        ESP_LOGE(tag, "read %s: %s", key, esp_err_to_name(result));
        return WILL_TXN_STORE_ERROR;
    }
    return WILL_TXN_STORE_OK;
}

static bool write_store(void *ctx, const char *key, const uint8_t *data,
                        size_t size) {
    txn_nvs_t *store = ctx;
    if (!open_store(store))
        return false;
    if (!will_port_flash_gate_enter()) {
        ESP_LOGE(tag, "Flash gate timeout");
        return false;
    }
    esp_err_t result = nvs_set_blob(store->handle, key, data, size);
    will_port_flash_gate_leave();
    if (result != ESP_OK)
        ESP_LOGE(tag, "write %s: %s", key, esp_err_to_name(result));
    return result == ESP_OK;
}

static bool commit_store(void *ctx) {
    txn_nvs_t *store = ctx;
    if (!will_port_flash_gate_enter()) {
        ESP_LOGE(tag, "Flash gate timeout");
        return false;
    }
    esp_err_t result = nvs_commit(store->handle);
    will_port_flash_gate_leave();
    if (result != ESP_OK)
        ESP_LOGE(tag, "commit directory: %s", esp_err_to_name(result));
    return result == ESP_OK;
}

static void close_store(void *ctx) {
    txn_nvs_t *store = ctx;
    if (store->opened)
        nvs_close(store->handle);
    free(store);
}

static uint64_t store_time_us(void *ctx) {
    (void)ctx;
    return esp_timer_get_time();
}

will_txn_t *will_txn_open_nvs(will_wcp_t *net, uint8_t master, will_node_mask_t roster) {
    txn_nvs_t *backend = calloc(1, sizeof(*backend));
    if (!backend)
        return NULL;
    const will_txn_config_t config = {.master = master, .roster = roster};
    const will_txn_store_ops_t store = {.ctx = backend,
                                        .read = read_store,
                                        .write = write_store,
                                        .commit = commit_store,
                                        .close = close_store,
                                        .now_us = store_time_us};
    will_txn_t *txn = will_txn_create_with_store(net, &config, &store);
    if (!txn)
        close_store(backend);
    return txn;
}
