#ifndef WILLOS_WCODE_ELF_H
#define WILLOS_WCODE_ELF_H

#include "willos/wcode/catalog.h"

enum { WILL_WCODE_ABI_RV32IMAC_ILP32 = 1, WILL_WCODE_ELF_MAX_SECTIONS = 32 };

typedef bool (*will_wcode_import_t)(void *, const char *name,
                                    uint32_t *address);

typedef struct {
    size_t size;
    uint32_t entry_address;
} will_wcode_image_t;

/* Verify a catalog-authenticated ELF and prepare a non-executable staging
 * image. Source, image and result must not overlap. The caller owns all
 * buffers and ensures the destination is not executable. Imports resolve
 * symbols from the approved dependency closure at their actual addresses.
 * On failure, result is unchanged and the part of image written by this
 * call is cleared. No flash or MMU operations take place. */
will_status_t will_wcode_prepare(const will_code_unit_t *, const void *elf,
                                 size_t elf_size, const char *entry_symbol,
                                 uint32_t load_address, void *image,
                                 size_t image_capacity, will_wcode_import_t,
                                 void *import_ctx, will_wcode_image_t *result);
bool will_wcode_matches_digest(const will_code_unit_t *, const void *, size_t);

#endif
