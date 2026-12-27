#include "willos/common/endian.h"
#include "willos/wcode/elf.h"
#include <assert.h>
#include <openssl/sha.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool resolve(void *ctx, const char *name, uint32_t *address) {
    if (strcmp(name, "helper"))
        return false;
    *address = *(const uint32_t *)ctx;
    return true;
}

static void signed_fixture(will_code_unit_t *unit, uint8_t *file,
                           size_t bytes) {
    assert(SHA256(file, bytes, unit->sha256));
}

static uint8_t *section(uint8_t *file, uint32_t type) {
    size_t offset = will_read_le(file + 32, 4);
    size_t count = will_read_le(file + 48, 2);
    for (size_t i = 1; i < count; ++i) {
        uint8_t *candidate = file + offset + i * 40;
        if (will_read_le(candidate + 4, 4) == type)
            return candidate;
    }
    assert(0);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    FILE *handle = fopen(argv[1], "rb");
    assert(handle && fseek(handle, 0, SEEK_END) == 0);
    long size = ftell(handle);
    assert(size > 0 && size < 65536 && fseek(handle, 0, SEEK_SET) == 0);
    uint8_t *file = malloc(size);
    assert(file && fread(file, 1, size, handle) == (size_t)size);
    assert(fclose(handle) == 0);
    will_code_unit_t unit = {.abi = WILL_WCODE_ABI_RV32IMAC_ILP32,
                             .byte_size = size};
    signed_fixture(&unit, file, size);
    uint8_t image[1024];
    const uint32_t base = 0x10000000, target = 0x10003f60;
    will_wcode_image_t result = {0};
    assert(will_wcode_prepare(&unit, file, size, "entry", base, image,
                              sizeof(image), resolve, (void *)&target,
                              &result) == WILL_OK);
    assert(result.entry_address == base && result.size >= 8);
    uint8_t *rela = section(file, 4);
    uint32_t relpos = will_read_le(rela + 16, 4);
    uint32_t insn = will_read_le(file + relpos, 4);
    uint32_t upper = will_read_le(image + insn, 4),
             lower = will_read_le(image + insn + 4, 4);
    int64_t low = lower >> 20;
    if (low >= 2048)
        low -= 4096;
    assert((uint32_t)(base + insn + (upper & 0xfffff000u) + low) == target);
    const uint32_t saved_size = result.size;
    assert(will_wcode_prepare(&unit, file, size, "entry", base, image,
                              sizeof(image), NULL, NULL,
                              &result) == WILL_ERR_NOT_FOUND);
    for (size_t i = 0; i < saved_size; ++i)
        assert(image[i] == 0);
    assert(will_wcode_prepare(&unit, file, size - 1, "entry", base, image,
                              sizeof(image), resolve, (void *)&target,
                              &result) == WILL_ERR_REJECTED);
    uint8_t reloc_type = file[relpos + 4];
    file[relpos + 4] = 0xee;
    assert(will_wcode_prepare(&unit, file, size, "entry", base, image,
                              sizeof(image), resolve, (void *)&target,
                              &result) == WILL_ERR_REJECTED);
    signed_fixture(&unit, file, size);
    assert(will_wcode_prepare(&unit, file, size, "entry", base, image,
                              sizeof(image), resolve, (void *)&target,
                              &result) == WILL_ERR_UNSUPPORTED);
    file[relpos + 4] = reloc_type;
    uint32_t info = will_read_le(file + relpos + 4, 4);
    will_write_le(file + relpos + 4, UINT32_C(0xffff0000) | (info & 0xff), 4);
    signed_fixture(&unit, file, size);
    assert(will_wcode_prepare(&unit, file, size, "entry", base, image,
                              sizeof(image), resolve, (void *)&target,
                              &result) == WILL_ERR_INVALID);
    will_write_le(file + relpos + 4, info, 4);
    will_write_le(rela + 16, size + 10, 4);
    signed_fixture(&unit, file, size);
    assert(will_wcode_prepare(&unit, file, size, "entry", base, image,
                              sizeof(image), resolve, (void *)&target,
                              &result) == WILL_ERR_INVALID);
    assert(result.size == saved_size);
    free(file);
}
