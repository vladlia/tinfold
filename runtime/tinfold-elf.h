// Linux image discovery: the main executable's mapped text and the DWARF 4
// sections of its ELF64 file. Included by tinfold-dwarf.c.
#include <elf.h>
#include <link.h>

typedef struct {
    uintptr_t bias;
    uintptr_t text_start;
    uintptr_t text_end;
} TfElfImage;

// The first object dl_iterate_phdr reports is the main executable.
static int elf_visit_main(struct dl_phdr_info *info, size_t size, void *raw) {
    (void)size;
    TfElfImage *image = (TfElfImage *)raw;
    image->bias = (uintptr_t)info->dlpi_addr;
    for (size_t i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        if (ph->p_type != PT_LOAD || !(ph->p_flags & PF_X)) continue;
        uintptr_t start = image->bias + (uintptr_t)ph->p_vaddr;
        uintptr_t end = start + (uintptr_t)ph->p_memsz;
        if (image->text_start == 0 || start < image->text_start) image->text_start = start;
        if (end > image->text_end) image->text_end = end;
    }
    return 1;
}

static int tf_elf_main_image(TfElfImage *image) {
    memset(image, 0, sizeof *image);
    dl_iterate_phdr(elf_visit_main, image);
    return image->text_start != 0;
}

// `count` entries of `size` bytes at `off` lie inside `len` bytes.
static int elf_in_file(size_t len, uint64_t off, uint64_t count, uint64_t size) {
    if (off > len) return 0;
    return size == 0 || count <= (len - off) / size;
}

static int elf_header_ok(const Elf64_Ehdr *eh, size_t len) {
    return len >= sizeof *eh
        && memcmp(eh->e_ident, ELFMAG, SELFMAG) == 0
        && eh->e_ident[EI_CLASS] == ELFCLASS64
        && eh->e_ident[EI_DATA] == ELFDATA2LSB
        && eh->e_machine == EM_X86_64
        && (eh->e_type == ET_EXEC || eh->e_type == ET_DYN)
        && eh->e_shoff != 0 && (eh->e_shoff & 7u) == 0
        && eh->e_shentsize == sizeof(Elf64_Shdr)
        && elf_in_file(len, eh->e_shoff, 1, sizeof(Elf64_Shdr));
}

static void elf_take_section(const uint8_t *buf, const char *name, const Elf64_Shdr *sh, TfDwarfSections *sec) {
    const struct { const char *name; const uint8_t **data; size_t *len; } wanted[] = {
        {".debug_abbrev", &sec->abbrev, &sec->abbrev_len},
        {".debug_info", &sec->info, &sec->info_len},
        {".debug_line", &sec->line, &sec->line_len},
        {".debug_ranges", &sec->ranges, &sec->ranges_len},
        {".debug_str", &sec->str, &sec->str_len},
    };
    for (size_t i = 0; i < sizeof wanted / sizeof *wanted; i++) {
        if (strcmp(name, wanted[i].name) != 0) continue;
        *wanted[i].data = buf + sh->sh_offset;
        *wanted[i].len = (size_t)sh->sh_size;
    }
}

static int elf_parse_dwarf_sections(const uint8_t *buf, size_t len, TfDwarfSections *sec) {
    memset(sec, 0, sizeof *sec);
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)buf;
    if (!elf_header_ok(eh, len)) return 0;
    const Elf64_Shdr *sh = (const Elf64_Shdr *)(buf + eh->e_shoff);
    // Large files keep the real counts in section 0.
    uint64_t count = eh->e_shnum ? eh->e_shnum : sh[0].sh_size;
    uint64_t names = eh->e_shstrndx == SHN_XINDEX ? sh[0].sh_link : eh->e_shstrndx;
    if (!elf_in_file(len, eh->e_shoff, count, sizeof *sh) || names >= count) return 0;
    const Elf64_Shdr *str = &sh[names];
    if (str->sh_type != SHT_STRTAB || str->sh_size == 0) return 0;
    if (!elf_in_file(len, str->sh_offset, str->sh_size, 1)) return 0;
    const char *text = (const char *)buf + str->sh_offset;
    if (text[str->sh_size - 1] != 0) return 0;
    for (uint64_t i = 1; i < count; i++) {
        // Compressed sections are treated as missing debug info.
        if (sh[i].sh_type != SHT_PROGBITS || (sh[i].sh_flags & SHF_COMPRESSED)) continue;
        if (sh[i].sh_name >= str->sh_size) continue;
        if (!elf_in_file(len, sh[i].sh_offset, sh[i].sh_size, 1)) continue;
        elf_take_section(buf, text + sh[i].sh_name, &sh[i], sec);
    }
    return sec->info != NULL && sec->abbrev != NULL;
}

static void dwarf_init_locked(void) {
    TfElfImage image;
    if (!tf_elf_main_image(&image)) return;
    g_dwarf.slide = (intptr_t)image.bias;
    g_dwarf.text_start = image.text_start;
    g_dwarf.text_end = image.text_end;
    size_t size = 0;
    // The kernel keeps this link valid when the binary has moved.
    const uint8_t *buf = mmap_file_ro("/proc/self/exe", &size);
    if (!buf) return;
    TfDwarfSections sec;
    if (elf_parse_dwarf_sections(buf, size, &sec)
            && dwarf_build_index(&g_dwarf.pool, &sec, &g_dwarf.image_index)) {
        g_dwarf.has_image_index = 1;
        g_dwarf.has_debug_info = 1;
        return;
    }
    munmap((void *)buf, size);
}
