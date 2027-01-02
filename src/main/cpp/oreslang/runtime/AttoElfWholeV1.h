#ifndef ATTO_ELF_WHOLE_V1_H
#define ATTO_ELF_WHOLE_V1_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline uint64_t atto_elf_read_v1(const uint8_t* at, int width) {
    uint64_t value = 0;
    for (int i = width; i-- > 0;) value = value << 8 | at[i];
    return value;
}

/*
 * 1 if `file` is an ELF library whose end is missing. Linux maps such a file
 * without comparing its segments with its length, and then kills the process
 * with SIGBUS when something reads past the end, so check before dlopen. A
 * digest does not help when it was taken of the cut file. Anything that is not
 * 64-bit little-endian ELF gives 0: the dynamic linker decides about that.
 */
static inline int atto_elf_is_cut_short_v1(const uint8_t* file, size_t length) {
    static const uint8_t magic[6] = {0x7f, 'E', 'L', 'F', 2, 1};
    if (length < sizeof magic) return 0;
    for (size_t i = 0; i < sizeof magic; ++i) if (file[i] != magic[i]) return 0;
    if (length < 64) return 1;
    const uint64_t table = atto_elf_read_v1(file + 32, 8);
    const uint64_t size = atto_elf_read_v1(file + 54, 2), count = atto_elf_read_v1(file + 56, 2);
    if (count == 0) return 0;
    if (size < 56 || table > length || size * count > length - table) return 1;
    for (uint64_t i = 0; i < count; ++i) {
        const uint8_t* segment = file + table + i * size;
        const uint64_t offset = atto_elf_read_v1(segment + 8, 8);
        if (offset > length || atto_elf_read_v1(segment + 32, 8) > length - offset) return 1;
    }
    return 0;
}

#ifdef __cplusplus
}
#endif
#endif
