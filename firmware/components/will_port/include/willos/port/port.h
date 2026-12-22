#ifndef WILLOS_PORT_H
#define WILLOS_PORT_H

#include "esp_err.h"
#include "esp_partition.h"

typedef struct {
    uint8_t cores;
    uint16_t revision;
    uint32_t flash_bytes;
    size_t internal_heap_bytes;
    size_t psram_heap_bytes;
} will_port_info_t;

typedef struct {
    const esp_partition_t *partition;
} will_port_store_t;

typedef struct {
    const void *data;
    esp_partition_mmap_handle_t handle;
} will_port_mapping_t;

/* Task context only. Calls may block on ESP-IDF drivers. Buffers are borrowed
 * for the duration of a call. Outputs are set on success. Serialize these
 * calls per store. Unmap before modifying the mapped partition. */
esp_err_t will_port_info(will_port_info_t *out);
esp_err_t will_port_store_open(const char *label, will_port_store_t *out);
esp_err_t will_port_store_read(const will_port_store_t *store, size_t offset,
                               void *data, size_t size);
esp_err_t will_port_store_write(const will_port_store_t *store, size_t offset,
                                const void *data, size_t size);
esp_err_t will_port_store_erase(const will_port_store_t *store, size_t offset,
                                size_t size);
esp_err_t will_port_store_map(const will_port_store_t *store, size_t offset,
                              size_t size, will_port_mapping_t *out);
/* Release one owned mapping. Releasing a cleared mapping is harmless. */
void will_port_store_unmap(will_port_mapping_t *mapping);
/* Experimental capabilities. Return ESP_ERR_NOT_SUPPORTED until validated
 * on the target. No mapping, cache change or fault-handler registration. */
esp_err_t will_port_exec_map(const will_port_store_t *store, size_t offset,
                             size_t size, will_port_mapping_t *out);
esp_err_t will_port_instruction_sync(void *address, size_t size);
esp_err_t will_port_fault_install(void);

#endif
