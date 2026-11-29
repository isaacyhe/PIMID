/* pimid-fwcopy NAME SIZE DEST: copy the first SIZE bytes of the QEMU firmware configuration file NAME
 * (/sys/firmware/qemu_fw_cfg/by_name/NAME) to DEST in one pass, through the fw_cfg I/O ports.
 *
 * Reading the file through sysfs costs time quadratic in its size: a sysfs read returns at most one page, and the
 * kernel's fw_cfg driver serves each read by selecting the item again and reading it from its first byte up to the
 * read's offset. Here the item is selected once and its bytes are read in order from the data port.
 *
 * Exit status: 0 copied; 1 an error; 2 the I/O ports are not available (the caller then copies through sysfs). */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/io.h>
#include <unistd.h>

#define FW_CFG_PORT_SEL 0x510   /* 16-bit selector (the x86 pc machine's fw_cfg I/O ports) */
#define FW_CFG_PORT_DATA 0x511  /* 8-bit data: the selected item's next byte */
#define CHUNK (64 * 1024)

static long read_number(const char* name, const char* attr) {
    char path[512], buf[64];
    snprintf(path, sizeof path, "/sys/firmware/qemu_fw_cfg/by_name/%s/%s", name, attr);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = 0;
    return strtol(buf, NULL, 0);
}

int main(int argc, char** argv) {
    if (argc != 4) {
        fprintf(stderr, "usage: pimid-fwcopy NAME SIZE DEST\n");
        return 1;
    }
    const char* name = argv[1];
    long want = strtol(argv[2], NULL, 10);
    long key = read_number(name, "key");
    long size = read_number(name, "size");
    if (key < 0 || size < 0 || want < 0 || want > size) {
        fprintf(stderr, "pimid-fwcopy: %s: no such item, or %ld bytes asked of %ld\n", name, want, size);
        return 1;
    }
    if (ioperm(FW_CFG_PORT_SEL, 2, 1) != 0) {
        fprintf(stderr, "pimid-fwcopy: ioperm: %s\n", strerror(errno));
        return 2;
    }
    int out = open(argv[3], O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (out < 0) {
        fprintf(stderr, "pimid-fwcopy: %s: %s\n", argv[3], strerror(errno));
        return 1;
    }
    static unsigned char buf[CHUNK];
    outw((unsigned short)key, FW_CFG_PORT_SEL);   /* selecting an item starts it at its first byte */
    for (long left = want; left > 0;) {
        long n = left < CHUNK ? left : CHUNK;
        insb(FW_CFG_PORT_DATA, buf, (unsigned long)n);
        for (long off = 0; off < n;) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w < 0) {
                if (errno == EINTR) continue;
                fprintf(stderr, "pimid-fwcopy: write: %s\n", strerror(errno));
                return 1;
            }
            off += w;
        }
        left -= n;
    }
    if (close(out) != 0) return 1;
    return 0;
}
