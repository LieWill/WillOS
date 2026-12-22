#include "elf_internal.h"
#include <string.h>

enum { HEADER_SIZE = 52, SECTION_SIZE = 40, SYMBOL_SIZE = 16 };

static bool fits(size_t available, size_t offset, size_t count) {
    return offset <= available && count <= available - offset;
}

static will_status_t sections(elf_t *elf, size_t size) {
    const uint8_t *header = elf->file;
    static const uint8_t ident[9] = {0x7f, 'E', 'L', 'F', 1, 1, 1, 0, 0};
    if (size < HEADER_SIZE || memcmp(header, ident, sizeof(ident)) ||
        will_read_le(header + 16, 2) != 1 ||
        will_read_le(header + 18, 2) != 243 ||
        will_read_le(header + 20, 4) != 1 || will_read_le(header + 24, 4) ||
        will_read_le(header + 28, 4) || will_read_le(header + 36, 4) > 1 ||
        will_read_le(header + 40, 2) != HEADER_SIZE ||
        will_read_le(header + 44, 2) ||
        will_read_le(header + 46, 2) != SECTION_SIZE)
        return WILL_ERR_UNSUPPORTED;
    size_t offset = will_read_le(header + 32, 4);
    elf->count = will_read_le(header + 48, 2);
    if (elf->count < 2 || elf->count > WILL_WCODE_ELF_MAX_SECTIONS ||
        offset < HEADER_SIZE || offset % 4 ||
        !fits(size, offset, elf->count * SECTION_SIZE))
        return WILL_ERR_INVALID;
    for (size_t i = 0; i < elf->count; ++i) {
        const uint8_t *data = header + offset + SECTION_SIZE * i;
        elf_section_t *section = &elf->sections[i];
        *section = (elf_section_t){
            .type = will_read_le(data + 4, 4),
            .flags = will_read_le(data + 8, 4),
            .file = will_read_le(data + 16, 4),
            .size = will_read_le(data + 20, 4),
            .link = will_read_le(data + 24, 4),
            .info = will_read_le(data + 28, 4),
            .alignment = will_read_le(data + 32, 4),
            .entsize = will_read_le(data + 36, 4),
        };
        if (section->type != ELF_NOBITS &&
            !fits(size, section->file, section->size))
            return WILL_ERR_INVALID;
        if (!i && (section->type || section->flags || section->size))
            return WILL_ERR_INVALID;
        if (section->type == ELF_SYMTAB) {
            if (elf->symbols || section->entsize != SYMBOL_SIZE ||
                section->size % SYMBOL_SIZE || section->link >= elf->count)
                return WILL_ERR_INVALID;
            elf->symbols = i;
        }
        if (!(section->flags & ELF_ALLOC) || !section->size)
            continue;
        if (section->type != ELF_PROGBITS ||
            (section->flags & ~(ELF_ALLOC | ELF_EXEC)) || !section->alignment ||
            (section->alignment & (section->alignment - 1)))
            return WILL_ERR_UNSUPPORTED;
        const uint64_t raw = (uint64_t)elf->address + elf->length;
        const uint64_t mask = section->alignment - 1;
        const uint64_t aligned = (raw + mask) & ~mask;
        if (aligned + section->size > UINT64_C(1) << 32 ||
            aligned - elf->address + section->size > elf->capacity)
            return WILL_ERR_NO_SPACE;
        section->mapped = aligned - elf->address;
        elf->length = section->mapped + (size_t)section->size;
    }
    if (!elf->symbols || !elf->length)
        return WILL_ERR_INVALID;
    const elf_section_t *symbols = &elf->sections[elf->symbols];
    return elf->sections[symbols->link].type == ELF_STRTAB ? WILL_OK
                                                           : WILL_ERR_INVALID;
}

const char *wcode_elf_name(const elf_t *elf, const elf_section_t *symbols,
                           const uint8_t *symbol) {
    const elf_section_t *strings = &elf->sections[symbols->link];
    size_t offset = will_read_le(symbol, 4);
    if (offset >= strings->size)
        return NULL;
    const char *name = (const char *)elf->file + strings->file + offset;
    return memchr(name, '\0', strings->size - offset) ? name : NULL;
}

will_status_t wcode_elf_symbol(const elf_t *elf, const elf_section_t *symbols,
                               uint32_t index, bool imports,
                               uint32_t *address) {
    if (!index || index >= symbols->size / SYMBOL_SIZE)
        return WILL_ERR_INVALID;
    const uint8_t *symbol = elf->file + symbols->file + index * SYMBOL_SIZE;
    const uint32_t section = will_read_le(symbol + 14, 2);
    const uint32_t value = will_read_le(symbol + 4, 4);
    if (!section) {
        const char *name = wcode_elf_name(elf, symbols, symbol);
        if (!name || !name[0] || !imports || !elf->resolve ||
            !elf->resolve(elf->ctx, name, address))
            return WILL_ERR_NOT_FOUND;
        return WILL_OK;
    }
    if (section >= elf->count)
        return WILL_ERR_UNSUPPORTED;
    const elf_section_t *target = &elf->sections[section];
    if (!(target->flags & ELF_ALLOC) || value >= target->size ||
        will_read_le(symbol + 8, 4) > target->size - value)
        return WILL_ERR_INVALID;
    *address = elf->address + target->mapped + value;
    return WILL_OK;
}

static will_status_t entry(const elf_t *elf, const char *name,
                           uint32_t *address) {
    const elf_section_t *symbols = &elf->sections[elf->symbols];
    for (uint32_t i = 1; i < symbols->size / SYMBOL_SIZE; ++i) {
        const uint8_t *bytes = elf->file + symbols->file + i * SYMBOL_SIZE;
        const char *symbol_name = wcode_elf_name(elf, symbols, bytes);
        if (!symbol_name)
            return WILL_ERR_INVALID;
        if (strcmp(symbol_name, name))
            continue;
        const unsigned section = will_read_le(bytes + 14, 2);
        if ((bytes[12] & 15u) != 2 || !section || section >= elf->count ||
            !(elf->sections[section].flags & ELF_EXEC))
            return WILL_ERR_INVALID;
        will_status_t status =
            wcode_elf_symbol(elf, symbols, i, false, address);
        return status == WILL_OK && (*address & 1u) ? WILL_ERR_INVALID : status;
    }
    return WILL_ERR_NOT_FOUND;
}

will_status_t will_wcode_prepare(const will_code_unit_t *unit, const void *file,
                                 size_t size, const char *entry_symbol,
                                 uint32_t address, void *image, size_t capacity,
                                 will_wcode_import_t resolve, void *ctx,
                                 will_wcode_image_t *result) {
    if (!unit || !file || !entry_symbol || !entry_symbol[0] || !image ||
        !result || !capacity || address % 2)
        return WILL_ERR_INVALID;
    if (unit->abi != WILL_WCODE_ABI_RV32IMAC_ILP32)
        return WILL_ERR_UNSUPPORTED;
    if (!will_wcode_matches_digest(unit, file, size))
        return WILL_ERR_REJECTED;
    elf_t elf = {.file = file,
                 .image = image,
                 .address = address,
                 .capacity = capacity,
                 .resolve = resolve,
                 .ctx = ctx};
    will_status_t status = sections(&elf, size);
    if (status != WILL_OK)
        return status;
    uint32_t start;
    status = entry(&elf, entry_symbol, &start);
    if (status != WILL_OK)
        return status;
    memset(image, 0, elf.length);
    for (size_t i = 0; i < elf.count; ++i) {
        const elf_section_t *section = &elf.sections[i];
        if ((section->flags & ELF_ALLOC) && section->size)
            memcpy(elf.image + section->mapped, elf.file + section->file,
                   section->size);
    }
    status = wcode_elf_relocate(&elf);
    if (status != WILL_OK) {
        memset(image, 0, elf.length);
        return status;
    }
    *result = (will_wcode_image_t){.size = elf.length, .entry_address = start};
    return WILL_OK;
}
