#define _GNU_SOURCE
#include "elf_loader.h"
#include "elf64_min.h"

#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define MAX_SECTIONS 128
#define MAX_SYMBOLS 256
#define PAGE_SIZE 4096ULL
#define TRAMPOLINE_BYTES 16ULL

extern uint32_t SYSVABI ioread32(const volatile void *address);
extern void SYSVABI iowrite32(uint32_t value, volatile void *address);
extern void *SYSVABI memcpy(void *destination, const void *source, size_t size);
extern void SYSVABI memcpy_toio(volatile void *destination, const void *source,
                                size_t size);

static uint64_t align_up(uint64_t value, uint64_t alignment)
{
    if (alignment < 1)
        alignment = 1;
    return (value + alignment - 1) & ~(alignment - 1);
}

static int range_ok(size_t total, uint64_t offset, uint64_t size)
{
    return offset <= total && size <= total - offset;
}

static int string_equal(const char *left, const char *right)
{
    while (*left && *right && *left == *right) {
        left++;
        right++;
    }
    return *left == *right;
}

static uint64_t external_target(const char *name)
{
    if (string_equal(name, "ioread32"))
        return (uint64_t)(uintptr_t)&ioread32;
    if (string_equal(name, "iowrite32"))
        return (uint64_t)(uintptr_t)&iowrite32;
    if (string_equal(name, "memcpy"))
        return (uint64_t)(uintptr_t)&memcpy;
    if (string_equal(name, "memcpy_toio"))
        return (uint64_t)(uintptr_t)&memcpy_toio;
    return 0;
}

static uint64_t make_trampoline(uint8_t *allocation, uint64_t allocation_size,
                                uint64_t *cursor, uint64_t target)
{
    uint8_t *stub;
    uint64_t location = align_up(*cursor, TRAMPOLINE_BYTES);

    if (!target || location > allocation_size ||
        TRAMPOLINE_BYTES > allocation_size - location)
        return 0;

    stub = allocation + location;
    stub[0] = 0x48;
    stub[1] = 0xb8;
    *(uint64_t *)(void *)(stub + 2) = target;
    stub[10] = 0xff;
    stub[11] = 0xe0;
    stub[12] = 0xcc;
    stub[13] = 0xcc;
    stub[14] = 0xcc;
    stub[15] = 0xcc;
    *cursor = location + TRAMPOLINE_BYTES;
    return (uint64_t)(uintptr_t)stub;
}

static const char *symbol_name(const uint8_t *image, size_t image_size,
                               const Elf64_Shdr *string_section,
                               const Elf64_Sym *symbol)
{
    uint64_t remaining;
    const char *name;

    if (!range_ok(image_size, string_section->sh_offset, string_section->sh_size) ||
        symbol->st_name >= string_section->sh_size)
        return 0;
    name = (const char *)(image + string_section->sh_offset + symbol->st_name);
    remaining = string_section->sh_size - symbol->st_name;
    while (remaining--) {
        if (*name++ == '\0')
            return (const char *)(image + string_section->sh_offset +
                                  symbol->st_name);
    }
    return 0;
}

static uint64_t resolve_symbol(const uint8_t *image, size_t image_size,
                               const Elf64_Ehdr *header, const Elf64_Shdr *strings,
                               const Elf64_Sym *symbol, uint64_t *section_addresses,
                               uint64_t *external_stubs, size_t symbol_index,
                               uint8_t *allocation, uint64_t allocation_size,
                               uint64_t *trampoline_cursor)
{
    const char *name;
    uint64_t target;

    if (symbol->st_shndx == SHN_ABS)
        return symbol->st_value;
    if (symbol->st_shndx != SHN_UNDEF) {
        if (symbol->st_shndx >= header->e_shnum ||
            !section_addresses[symbol->st_shndx])
            return 0;
        return section_addresses[symbol->st_shndx] + symbol->st_value;
    }
    if (symbol_index >= MAX_SYMBOLS)
        return 0;
    if (external_stubs[symbol_index])
        return external_stubs[symbol_index];
    name = symbol_name(image, image_size, strings, symbol);
    if (!name)
        return 0;
    target = external_target(name);
    if (!target)
        return 0;
    target = make_trampoline(allocation, allocation_size, trampoline_cursor,
                             target);
    external_stubs[symbol_index] = target;
    return target;
}

int load_nvpermissive_core(const void *elf, size_t elf_size,
                           struct core_image *out)
{
    const uint8_t *image = (const uint8_t *)elf;
    const Elf64_Ehdr *header;
    const Elf64_Shdr *sections;
    const Elf64_Shdr *symtab = 0;
    const Elf64_Shdr *strings = 0;
    const Elf64_Sym *symbols;
    uint64_t section_addresses[MAX_SECTIONS];
    uint64_t external_stubs[MAX_SYMBOLS];
    uint64_t layout_size = 0;
    uint64_t trampoline_cursor;
    uint64_t allocation_size;
    uint8_t *allocation;
    size_t sym_count;
    size_t i;

    if (!elf || !out || elf_size < sizeof(Elf64_Ehdr))
        return -1;
    memset(out, 0, sizeof(*out));
    memset(section_addresses, 0, sizeof(section_addresses));
    memset(external_stubs, 0, sizeof(external_stubs));

    header = (const Elf64_Ehdr *)image;
    if (header->e_ident[0] != 0x7f || header->e_ident[1] != 'E' ||
        header->e_ident[2] != 'L' || header->e_ident[3] != 'F' ||
        header->e_ident[4] != 2 || header->e_ident[5] != 1 ||
        header->e_type != ET_REL || header->e_machine != EM_X86_64 ||
        header->e_shentsize != sizeof(Elf64_Shdr) ||
        header->e_shnum == 0 || header->e_shnum > MAX_SECTIONS ||
        !range_ok(elf_size, header->e_shoff,
                  (uint64_t)header->e_shnum * sizeof(Elf64_Shdr)))
        return -1;

    sections = (const Elf64_Shdr *)(image + header->e_shoff);
    for (i = 0; i < header->e_shnum; i++) {
        const Elf64_Shdr *section = &sections[i];
        if (section->sh_type == SHT_SYMTAB) {
            if (symtab)
                return -1;
            symtab = section;
        }
        if (!(section->sh_flags & SHF_ALLOC) || section->sh_size == 0)
            continue;
        if (section->sh_addralign > PAGE_SIZE ||
            (section->sh_addralign &&
             (section->sh_addralign & (section->sh_addralign - 1))))
            return -1;
        layout_size = align_up(layout_size, section->sh_addralign);
        section_addresses[i] = layout_size + 1;
        if (section->sh_size > UINT64_MAX - layout_size)
            return -1;
        layout_size += section->sh_size;
    }
    if (!symtab || !symtab->sh_entsize ||
        symtab->sh_entsize != sizeof(Elf64_Sym) ||
        symtab->sh_link >= header->e_shnum ||
        !range_ok(elf_size, symtab->sh_offset, symtab->sh_size))
        return -1;
    strings = &sections[symtab->sh_link];
    if (!range_ok(elf_size, strings->sh_offset, strings->sh_size))
        return -1;
    sym_count = symtab->sh_size / sizeof(Elf64_Sym);
    if (!sym_count || sym_count > MAX_SYMBOLS)
        return -1;

    trampoline_cursor = align_up(layout_size, TRAMPOLINE_BYTES);
    allocation_size = align_up(trampoline_cursor +
                               (uint64_t)sym_count * TRAMPOLINE_BYTES,
                               PAGE_SIZE);
    allocation = mmap(0, allocation_size,
                      PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    if (allocation == MAP_FAILED)
        return -1;
    memset(allocation, 0, allocation_size);

    for (i = 0; i < header->e_shnum; i++) {
        const Elf64_Shdr *section = &sections[i];
        uint64_t relative;
        if (!section_addresses[i])
            continue;
        relative = section_addresses[i] - 1;
        section_addresses[i] = (uint64_t)(uintptr_t)allocation + relative;
        if (section->sh_type == SHT_NOBITS)
            continue;
        if (!range_ok(elf_size, section->sh_offset, section->sh_size))
            goto fail;
        memcpy(allocation + relative, image + section->sh_offset,
               section->sh_size);
    }

    symbols = (const Elf64_Sym *)(image + symtab->sh_offset);
    for (i = 0; i < header->e_shnum; i++) {
        const Elf64_Shdr *relsec = &sections[i];
        const Elf64_Rela *relocations;
        size_t count;
        size_t r;

        if (relsec->sh_type != SHT_RELA)
            continue;
        if (relsec->sh_info >= header->e_shnum ||
            !section_addresses[relsec->sh_info] ||
            relsec->sh_entsize != sizeof(Elf64_Rela) ||
            !range_ok(elf_size, relsec->sh_offset, relsec->sh_size))
            goto fail;
        relocations = (const Elf64_Rela *)(image + relsec->sh_offset);
        count = relsec->sh_size / sizeof(Elf64_Rela);
        for (r = 0; r < count; r++) {
            const Elf64_Rela *rela = &relocations[r];
            size_t symbol_index = ELF64_R_SYM(rela->r_info);
            uint32_t type = ELF64_R_TYPE(rela->r_info);
            uint64_t place;
            uint64_t symbol;
            int64_t value;
            uint64_t target_size;

            target_size = sections[relsec->sh_info].sh_size;
            if (symbol_index >= sym_count || rela->r_offset >= target_size)
                goto fail;
            place = section_addresses[relsec->sh_info] + rela->r_offset;
            symbol = resolve_symbol(image, elf_size, header, strings,
                                    &symbols[symbol_index], section_addresses,
                                    external_stubs, symbol_index, allocation,
                                    allocation_size, &trampoline_cursor);
            if (!symbol)
                goto fail;
            if (type == R_X86_64_64) {
                if (rela->r_offset + 8 > target_size)
                    goto fail;
                *(uint64_t *)(uintptr_t)place = symbol + (uint64_t)rela->r_addend;
            } else if (type == R_X86_64_PC32 || type == R_X86_64_PLT32) {
                if (rela->r_offset + 4 > target_size)
                    goto fail;
                value = (int64_t)symbol + rela->r_addend - (int64_t)place;
                if (value < INT32_MIN || value > INT32_MAX)
                    goto fail;
                *(int32_t *)(uintptr_t)place = (int32_t)value;
            } else if (type == R_X86_64_32S) {
                if (rela->r_offset + 4 > target_size)
                    goto fail;
                value = (int64_t)symbol + rela->r_addend;
                if (value < INT32_MIN || value > INT32_MAX)
                    goto fail;
                *(int32_t *)(uintptr_t)place = (int32_t)value;
            } else {
                goto fail;
            }
        }
    }

    for (i = 0; i < sym_count; i++) {
        const char *name = symbol_name(image, elf_size, strings, &symbols[i]);
        uint64_t address;
        if (!name || symbols[i].st_shndx == SHN_UNDEF)
            continue;
        address = resolve_symbol(image, elf_size, header, strings, &symbols[i],
                                 section_addresses, external_stubs, i,
                                 allocation, allocation_size,
                                 &trampoline_cursor);
        if (string_equal(name, "do_permissive"))
            out->do_permissive = (do_permissive_fn)(uintptr_t)address;
        else if (string_equal(name, "nvperm_core_version"))
            out->version = (const char *)(uintptr_t)address;
    }
    if (!out->do_permissive)
        goto fail;

    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    out->allocation = allocation;
    out->alloc_size = allocation_size;
    return 0;

fail:
    munmap(allocation, allocation_size);
    memset(out, 0, sizeof(*out));
    return -1;
}

void unload_nvpermissive_core(struct core_image *image)
{
    if (!image)
        return;
    if (image->allocation && image->alloc_size)
        munmap(image->allocation, image->alloc_size);
    memset(image, 0, sizeof(*image));
}
