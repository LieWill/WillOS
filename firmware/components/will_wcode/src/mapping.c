#include "willos/wcode/mapping.h"
#include <stdlib.h>

static will_status_t status_from_port(esp_err_t status) {
    switch (status) {
    case ESP_OK:
        return WILL_OK;
    case ESP_ERR_NOT_SUPPORTED:
        return WILL_ERR_UNSUPPORTED;
    case ESP_ERR_INVALID_ARG:
        return WILL_ERR_INVALID;
    case ESP_ERR_NO_MEM:
        return WILL_ERR_NO_SPACE;
    default:
        return WILL_ERR_IO;
    }
}

static will_status_t map(void *ctx, const will_wcode_storage_t *storage,
                         uintptr_t *handle) {
    will_port_mapping_t *mapping = calloc(1, sizeof(*mapping));
    if (!mapping)
        return WILL_ERR_NO_SPACE;
    esp_err_t status =
        will_port_exec_map(ctx, storage->offset, storage->size, mapping);
    if (status == ESP_OK && (uintptr_t)mapping->data != storage->load_address)
        status = ESP_ERR_INVALID_STATE;
    if (status == ESP_OK)
        status =
            will_port_instruction_sync((void *)mapping->data, storage->size);
    if (status == ESP_OK)
        *handle = (uintptr_t)mapping;
    else {
        will_port_store_unmap(mapping);
        free(mapping);
    }
    return status_from_port(status);
}

static will_status_t unmap(void *ctx, uintptr_t handle) {
    (void)ctx;
    will_port_mapping_t *mapping = (will_port_mapping_t *)handle;
    will_port_store_unmap(mapping);
    free(mapping);
    return WILL_OK;
}

will_wcode_mapper_t will_wcode_flash_mapper(will_port_store_t *store) {
    return (will_wcode_mapper_t){.ctx = store, .map = map, .unmap = unmap};
}

static bool page_read(void *c, unsigned a, void *b, size_t n) {
    return will_port_store_read(c, a, b, n) == ESP_OK;
}
static bool page_write(void *c, unsigned a, const void *b, size_t n) {
    return will_port_store_write(c, a, b, n) == ESP_OK;
}
static bool page_erase(void *c, unsigned a, size_t n) {
    return will_port_store_erase(c, a, n) == ESP_OK;
}
bool will_wcode_flash_backend(will_port_store_t *store,
                              will_code_backend_t *out) {
    if (!store || !out || will_port_store_open("will_code", store) != ESP_OK ||
        store->partition->address % WILL_CODE_SIZE ||
        store->partition->size < 16 * WILL_CODE_SIZE ||
        store->partition->erase_size != 4096 ||
        store->partition->readonly || store->partition->encrypted)
        return false;
    *out = (will_code_backend_t){.ctx = store,
                                 .read = page_read,
                                 .write = page_write,
                                 .erase = page_erase};
    return true;
}
