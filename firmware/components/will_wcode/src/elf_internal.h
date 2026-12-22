#ifndef WILLOS_WCODE_ELF_INTERNAL_H
#define WILLOS_WCODE_ELF_INTERNAL_H

#include "willos/common/endian.h"
#include "willos/wcode/elf.h"

enum {
    ELF_PROGBITS = 1,
    ELF_SYMTAB = 2,
    ELF_STRTAB = 3,
    ELF_RELA = 4,
    ELF_NOBITS = 8,
    ELF_REL = 9,
    ELF_WRITE = 1,
    ELF_ALLOC = 2,
    ELF_EXEC = 4,
};

typedef struct {
    uint32_t type, flags, file, size, link, info, alignment, entsize, mapped;
} elf_section_t;

typedef struct {
    const uint8_t *file;
    uint8_t *image;
    uint32_t address;
    size_t count, symbols, length, capacity;
    elf_section_t sections[WILL_WCODE_ELF_MAX_SECTIONS];
    will_wcode_import_t resolve;
    void *ctx;
} elf_t;

will_status_t wcode_elf_relocate(const elf_t *);
will_status_t wcode_elf_symbol(const elf_t *, const elf_section_t *,
                               uint32_t index, bool imports, uint32_t *address);
const char *wcode_elf_name(const elf_t *, const elf_section_t *,
                           const uint8_t *symbol);

#endif
