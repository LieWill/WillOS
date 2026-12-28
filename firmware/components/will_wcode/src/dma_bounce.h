#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Strict payload/cache alignment. All hardware-owned memory lives until
 * the matching completion, including error/timeout paths. */
enum { WILL_WCODE_DMA_ALIGN = 64, WILL_WCODE_DMA_TIMEOUT_MS = 100 };
typedef struct will_wcode_dma will_wcode_dma_t;
typedef enum {
    WILL_WCODE_DMA_REJECTED,  /* SDK did not accept the transfer. */
    WILL_WCODE_DMA_COMPLETE,  /* Completion observed; CPU may use buffers. */
    WILL_WCODE_DMA_PENDING,   /* Accepted, still outstanding after deadline. */
} will_wcode_dma_result_t;
void *will_wcode_dma_space_alloc(size_t bytes);
void *will_wcode_dma_bounce_alloc(size_t bytes);
bool will_wcode_dma_source(const void *, size_t);
will_wcode_dma_t *will_wcode_dma_open(void);
will_wcode_dma_result_t will_wcode_dma_copy(will_wcode_dma_t *, void *, const void *, size_t);
bool will_wcode_dma_poll(will_wcode_dma_t *);
bool will_wcode_dma_close(will_wcode_dma_t *);
