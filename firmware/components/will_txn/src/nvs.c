#include "txn_internal.h"
#include "willos/txn/nvs.h"
#include "esp_log.h"
#include "esp_system.h"
#include "nvs.h"
#include <inttypes.h>

static const char *const tag = "will_txn";

static bool load(const uint8_t *layout, uint8_t *data, size_t size) {
    nvs_handle_t handle;
    esp_err_t result = nvs_open("will_txn", NVS_READONLY, &handle);
    if (result == ESP_ERR_NVS_NOT_FOUND)
        return true;
    if (result != ESP_OK) {
        ESP_LOGE(tag, "could not open directory: %s", esp_err_to_name(result));
        return false;
    }
    uint8_t record[WILL_MEMBER_LAYOUT_BYTES + WILL_TXN_STORE_SIZE];
    size_t length = sizeof(record);
    result = nvs_get_blob(handle, "directory", record, &length);
    nvs_close(handle);
    if (result == ESP_ERR_NVS_NOT_FOUND)
        return true;
    if (result == ESP_ERR_NVS_INVALID_LENGTH) {
        ESP_LOGE(tag, "directory record exceeds %zu bytes", sizeof(record));
        return false;
    }
    if (result == ESP_OK && length != sizeof(record)) {
        ESP_LOGE(tag, "unsupported directory record length %zu (expected %zu)",
                 length, sizeof(record));
        return false;
    }
    if (result != ESP_OK) {
        ESP_LOGE(tag, "could not read directory: %s", esp_err_to_name(result));
        return false;
    }
    if (memcmp(record, layout, WILL_MEMBER_LAYOUT_BYTES)) {
        ESP_LOGE(tag, "directory layout mismatch: version %u, resources %u, "
                      "encoding %u, base 0x%" PRIx64 ", page size %" PRIu32,
                 (unsigned)record[1], (unsigned)record[2], (unsigned)record[3],
                 will_wcp_read_le(record + TXN_LAYOUT_BASE, 8),
                 (uint32_t)will_wcp_read_le(record + TXN_LAYOUT_PAGE_SIZE, 4));
        ESP_LOGE(tag, "expected version %u, resources %u, encoding %u, "
                      "base 0x%" PRIx64 ", page size %" PRIu32,
                 (unsigned)layout[1], (unsigned)layout[2], (unsigned)layout[3],
                 will_wcp_read_le(layout + TXN_LAYOUT_BASE, 8),
                 (uint32_t)will_wcp_read_le(layout + TXN_LAYOUT_PAGE_SIZE, 4));
        return false;
    }
    memcpy(data, record + WILL_MEMBER_LAYOUT_BYTES, size);
    return true;
}

static bool save(const uint8_t *layout, const uint8_t *data, size_t size) {
    nvs_handle_t handle;
    if (nvs_open("will_txn", NVS_READWRITE, &handle) != ESP_OK)
        return false;
    uint8_t record[WILL_MEMBER_LAYOUT_BYTES + WILL_TXN_STORE_SIZE];
    memcpy(record, layout, WILL_MEMBER_LAYOUT_BYTES);
    memcpy(record + WILL_MEMBER_LAYOUT_BYTES, data, size);
    esp_err_t result = nvs_set_blob(handle, "directory", record, sizeof(record));
    if (result == ESP_OK)
        result = nvs_commit(handle);
    nvs_close(handle);
    if (result != ESP_OK)
        esp_restart();
    return result == ESP_OK;
}

will_txn_t *will_txn_open_nvs(will_wcp_t *net, uint8_t master, uint8_t roster) {
    const will_txn_config_t config = {.master = master, .roster = roster};
    static const txn_store_t store = {.load = load, .save = save};
    return txn_create(net, &config, &store);
}
