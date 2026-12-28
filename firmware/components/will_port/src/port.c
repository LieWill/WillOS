#include "willos/port/port.h"
#include "willos/port/flash_gate.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"

static const esp_partition_subtype_t WILL_PORT_STORAGE_SUBTYPE =
    (esp_partition_subtype_t)0x40;

esp_err_t will_port_info(will_port_info_t *out) {
    if (!out)
        return ESP_ERR_INVALID_ARG;
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    will_port_info_t info = {
        .cores = chip.cores,
        .revision = chip.revision,
        .internal_heap_bytes =
            heap_caps_get_total_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
        .psram_heap_bytes =
            heap_caps_get_total_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT),
    };
    if (!will_port_flash_gate_enter()) return ESP_ERR_TIMEOUT;
    esp_err_t result = esp_flash_get_size(NULL, &info.flash_bytes);
    will_port_flash_gate_leave();
    if (result == ESP_OK)
        *out = info;
    return result;
}

esp_err_t will_port_store_open(const char *label, will_port_store_t *out) {
    if (!label || !out)
        return ESP_ERR_INVALID_ARG;
    /* Partition table may be lazily loaded/mapped on the first call. */
    if (!will_port_flash_gate_enter()) return ESP_ERR_TIMEOUT;
    const esp_partition_t *partition = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, WILL_PORT_STORAGE_SUBTYPE, label);
    will_port_flash_gate_leave();
    if (!partition)
        return ESP_ERR_NOT_FOUND;
    out->partition = partition;
    return ESP_OK;
}

static bool valid_range(const will_port_store_t *store, size_t offset,
                        size_t size) {
    if (!store || !store->partition ||
        store->partition->type != ESP_PARTITION_TYPE_DATA ||
        store->partition->subtype != WILL_PORT_STORAGE_SUBTYPE)
        return false;
    return size && offset <= store->partition->size &&
           size <= store->partition->size - offset;
}

esp_err_t will_port_store_read(const will_port_store_t *store, size_t offset,
                               void *data, size_t size) {
    if (!data || !valid_range(store, offset, size))
        return ESP_ERR_INVALID_ARG;
    if (!will_port_flash_gate_enter()) return ESP_ERR_TIMEOUT;
    esp_err_t rc = esp_partition_read(store->partition, offset, data, size);
    will_port_flash_gate_leave();
    return rc;
}

esp_err_t will_port_store_write(const will_port_store_t *store, size_t offset,
                                const void *data, size_t size) {
    if (!data || !valid_range(store, offset, size))
        return ESP_ERR_INVALID_ARG;
    if (!will_port_flash_gate_enter()) return ESP_ERR_TIMEOUT;
    esp_err_t rc = esp_partition_write(store->partition, offset, data, size);
    will_port_flash_gate_leave();
    return rc;
}

esp_err_t will_port_store_erase(const will_port_store_t *store, size_t offset,
                                size_t size) {
    if (!valid_range(store, offset, size))
        return ESP_ERR_INVALID_ARG;
    if (!will_port_flash_gate_enter()) return ESP_ERR_TIMEOUT;
    esp_err_t rc = esp_partition_erase_range(store->partition, offset, size);
    will_port_flash_gate_leave();
    return rc;
}

esp_err_t will_port_store_map(const will_port_store_t *store, size_t offset,
                              size_t size, will_port_mapping_t *out) {
    if (!out || !valid_range(store, offset, size))
        return ESP_ERR_INVALID_ARG;
    will_port_mapping_t mapping;
    if (!will_port_flash_gate_enter()) return ESP_ERR_TIMEOUT;
    esp_err_t result = esp_partition_mmap(store->partition, offset, size,
                                          ESP_PARTITION_MMAP_DATA,
                                          &mapping.data, &mapping.handle);
    will_port_flash_gate_leave();
    if (result == ESP_OK)
        *out = mapping;
    return result;
}

void will_port_store_unmap(will_port_mapping_t *mapping) {
    if (mapping && mapping->data) {
        esp_partition_munmap(mapping->handle);
        *mapping = (will_port_mapping_t){0};
    }
}

esp_err_t will_port_exec_map(const will_port_store_t *store, size_t offset,
                             size_t size, will_port_mapping_t *out) {
    return out && valid_range(store, offset, size) ? ESP_ERR_NOT_SUPPORTED
                                                   : ESP_ERR_INVALID_ARG;
}

esp_err_t will_port_instruction_sync(void *address, size_t size) {
    return address && size ? ESP_ERR_NOT_SUPPORTED : ESP_ERR_INVALID_ARG;
}

esp_err_t will_port_fault_install(void) { return ESP_ERR_NOT_SUPPORTED; }
