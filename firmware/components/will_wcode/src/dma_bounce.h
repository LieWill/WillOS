#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Strict payload/cache alignment. All hardware-owned memory lives until
 * the matching completion, including error/timeout paths. */
enum { WILL_WCODE_DMA_BANK = 4096, WILL_WCODE_DMA_MIN = 2048, WILL_WCODE_DMA_ALIGN = 64, WILL_WCODE_DMA_TIMEOUT_MS = 100 };
typedef struct will_wcode_dma will_wcode_dma_t;
void *will_wcode_dma_space_alloc(size_t bytes);
void *will_wcode_dma_bounce_alloc(size_t bytes);
bool will_wcode_dma_source(const void *, size_t);
will_wcode_dma_t *will_wcode_dma_open(void);
bool will_wcode_dma_submit(will_wcode_dma_t *, void *, const void *, size_t);
bool will_wcode_dma_wait(will_wcode_dma_t *);
bool will_wcode_dma_poll(will_wcode_dma_t *);
bool will_wcode_dma_close(will_wcode_dma_t *);
