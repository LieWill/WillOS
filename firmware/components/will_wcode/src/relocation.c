#include "elf_internal.h"

enum { RV32_ABS32 = 1, RV32_CALL = 18, RV32_CALL_PLT = 19, RELA_SIZE = 12 };

static int64_t signed_word(uint32_t bits) {
    return bits > INT32_MAX ? (int64_t)bits - (INT64_C(1) << 32) : bits;
}

static will_status_t patch(uint8_t *image, uint8_t type, uint32_t target,
                           int64_t addend, uint32_t place) {
    const int64_t destination = (int64_t)target + addend;
    if (destination < 0 || destination > UINT32_MAX)
        return WILL_ERR_INVALID;
    if (type == RV32_ABS32) {
        will_write_le(image, destination, 4);
        return WILL_OK;
    }

    const uint32_t upper = will_read_le(image, 4),
                   lower = will_read_le(image + 4, 4);
    const uint32_t reg = (upper >> 7) & 31u;
    if ((upper & 0x7f) != 0x17 || (lower & 0x707f) != 0x67 || !reg ||
        ((lower >> 15) & 31u) != reg || (destination & 1))
        return WILL_ERR_INVALID;
    const int64_t delta = destination - place;
    if (delta < INT32_MIN || delta > INT32_MAX - 2047)
        return WILL_ERR_UNSUPPORTED;
    const uint32_t bits = (uint32_t)delta;
    will_write_le(image, (upper & 0xfff) | ((bits + 2048) & 0xfffff000), 4);
    will_write_le(image + 4, (lower & 0xfffff) | ((bits & 0xfff) << 20), 4);
    return WILL_OK;
}

will_status_t wcode_elf_relocate(const elf_t *elf) {
    for (size_t i = 1; i < elf->count; ++i) {
        const elf_section_t *relocs = &elf->sections[i];
        if (relocs->type != ELF_REL && relocs->type != ELF_RELA)
            continue;
        if (!relocs->info || relocs->info >= elf->count)
            return WILL_ERR_INVALID;
        const elf_section_t *target = &elf->sections[relocs->info];
        if (!(target->flags & ELF_ALLOC))
            continue;
        if (relocs->type != ELF_RELA)
            return WILL_ERR_UNSUPPORTED;
        if (relocs->link != elf->symbols || relocs->entsize != RELA_SIZE ||
            relocs->size % RELA_SIZE)
            return WILL_ERR_INVALID;
        const elf_section_t *symbols = &elf->sections[elf->symbols];
        for (size_t j = 0; j < relocs->size; j += RELA_SIZE) {
            const uint8_t *rel = elf->file + relocs->file + j;
            const uint32_t offset = will_read_le(rel, 4),
                           info = will_read_le(rel + 4, 4);
            const uint8_t type = info & 0xffu;
            const bool call = type == RV32_CALL || type == RV32_CALL_PLT;
            if (!call && type != RV32_ABS32)
                return WILL_ERR_UNSUPPORTED;
            size_t width = call ? 8 : 4;
            if (offset > target->size || width > target->size - offset ||
                (call && !(target->flags & ELF_EXEC)))
                return WILL_ERR_INVALID;
            const uint32_t place = elf->address + target->mapped + offset;
            if (place % (call ? 2 : 4))
                return WILL_ERR_INVALID;
            uint32_t address;
            will_status_t status =
                wcode_elf_symbol(elf, symbols, info >> 8, true, &address);
            if (status != WILL_OK)
                return status;
            status = patch(elf->image + target->mapped + offset, type, address,
                           signed_word(will_read_le(rel + 8, 4)), place);
            if (status != WILL_OK)
                return status;
        }
    }
    return WILL_OK;
}
