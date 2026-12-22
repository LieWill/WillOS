#include "willos/txn/nvs.h"
#include "esp_system.h"
#include "nvs.h"
#include <string.h>

static bool load(void *ctx, uint8_t *data, size_t size) {
    (void)ctx;
    nvs_handle_t handle;
    if (nvs_open("will_txn", NVS_READWRITE, &handle) != ESP_OK)
        return false;
    size_t length = size;
    esp_err_t result = nvs_get_blob(handle, "directory", data, &length);
    nvs_close(handle);
    /* Expand the original 5-byte entries in place. Legacy pages have no
     * migratory payload until freed and allocated through will_mem_alloc. */
    if (result == ESP_OK && length == 5 * WILL_TXN_RESOURCES &&
        size == WILL_TXN_STORE_SIZE) {
        for (int i = WILL_TXN_RESOURCES - 1; i >= 0; --i) {
            memmove(data + 13 * i, data + 5 * i, 5);
            memset(data + 13 * i + 5, 0, 8);
        }
        return true;
    }
    return result == ESP_ERR_NVS_NOT_FOUND ||
           (result == ESP_OK && length == size);
}
static bool save(void *ctx, const uint8_t *data, size_t size) {
    (void)ctx;
    nvs_handle_t handle;
    if (nvs_open("will_txn", NVS_READWRITE, &handle) != ESP_OK)
        return false;
    esp_err_t result = nvs_set_blob(handle, "directory", data, size);
    if (result == ESP_OK)
        result = nvs_commit(handle);
    nvs_close(handle);
    if (result != ESP_OK)
        esp_restart();
    return true;
}
will_txn_t *will_txn_open_nvs(will_wcp_t *net, uint8_t master, uint8_t roster) {
    will_txn_config_t config = {
        .master = master, .roster = roster, .load = load, .save = save};
    return will_txn_create(net, &config);
}
