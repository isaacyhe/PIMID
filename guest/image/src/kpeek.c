/* kpeek -- prints the first bytes of a kernel function, as the running kernel
 * has them (after boot-time patching), read through /proc/kcore.
 *
 * Usage: kpeek <symbol> [bytes]      (as root; default 32 bytes)
 * Prints "<symbol> <address> <hex bytes>". Used to check which variant of a
 * string routine the kernel patched in (for example copy_page: a jump to
 * copy_page_regs, or NOPs falling through to rep movsq).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <elf.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char** argv) {
    if (argc < 2) { fprintf(stderr, "usage: kpeek <symbol> [bytes]\n"); return 2; }
    const char* sym = argv[1];
    size_t nb = argc > 2 ? (size_t)atol(argv[2]) : 32;
    if (nb == 0 || nb > 4096) nb = 32;
    FILE* ks = fopen("/proc/kallsyms", "r");
    if (!ks) { perror("kallsyms"); return 1; }
    unsigned long long addr = 0;
    char line[512];
    while (fgets(line, sizeof line, ks)) {
        unsigned long long a; char t; char name[256];
        if (sscanf(line, "%llx %c %255s", &a, &t, name) == 3 && !strcmp(name, sym)) { addr = a; break; }
    }
    fclose(ks);
    if (!addr) { fprintf(stderr, "kpeek: %s not in /proc/kallsyms (or addresses hidden)\n", sym); return 1; }
    int fd = open("/proc/kcore", O_RDONLY);
    if (fd < 0) { perror("kcore"); return 1; }
    Elf64_Ehdr eh;
    if (pread(fd, &eh, sizeof eh, 0) != (ssize_t)sizeof eh) { perror("kcore header"); return 1; }
    for (int i = 0; i < eh.e_phnum; i++) {
        Elf64_Phdr ph;
        if (pread(fd, &ph, sizeof ph, eh.e_phoff + (off_t)i * eh.e_phentsize) != (ssize_t)sizeof ph) break;
        if (ph.p_type != PT_LOAD) continue;
        if (addr >= ph.p_vaddr && addr + nb <= ph.p_vaddr + ph.p_memsz) {
            unsigned char buf[4096];
            if (pread(fd, buf, nb, ph.p_offset + (addr - ph.p_vaddr)) != (ssize_t)nb) { perror("kcore read"); return 1; }
            printf("%s %llx", sym, addr);
            for (size_t k = 0; k < nb; k++) printf(" %02x", buf[k]);
            printf("\n");
            return 0;
        }
    }
    fprintf(stderr, "kpeek: %llx not mapped in /proc/kcore\n", addr);
    return 1;
}
