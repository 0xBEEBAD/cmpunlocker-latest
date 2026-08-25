#ifndef ELF_LOADER_H
#define ELF_LOADER_H

#include <stddef.h>
#include "core_abi.h"

struct core_image {
    void *allocation;
    size_t alloc_size;
    do_permissive_fn do_permissive;
    const char *version;
};

/* Relocate the SysV core below 2 GiB so R_X86_64_32S relocs are valid. */
int load_nvpermissive_core(const void *elf, size_t elf_size,
                           struct core_image *out);
void unload_nvpermissive_core(struct core_image *image);

#endif
