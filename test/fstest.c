/* fstest - run PartMgr's file-system code natively on an image file (the same fat32.c / ext4.c as the .efi).
 *   fstest IMAGE fat32|ext4|ntfs probe
 *   fstest IMAGE fat32|ext4|ntfs resize NEW_BYTES        (grow: make the image that big first)
 *   fstest IMAGE fat32 mkfs [LABEL]
 * Exit 0 = ok; errors on stderr. */
#define _FILE_OFFSET_BITS 64
#include "../fs.h"
extern struct { u64 clusters, attrs, ext, mft, mirr, alist; } ntfs_stats;
#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

static int fd;
static int hrd(void *c, u64 off, u32 len, void *buf) { (void)c; return pread(fd, buf, len, (off_t)off) == (ssize_t)len ? 0 : -1; }
static int hwr(void *c, u64 off, u32 len, const void *buf) { (void)c; return pwrite(fd, buf, len, (off_t)off) == (ssize_t)len ? 0 : -1; }

int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: fstest IMAGE fat32|ext4|ntfs probe|resize|mkfs [ARG]\n"); return 2; }
    fd = open(argv[1], O_RDWR); if (fd < 0) { perror(argv[1]); return 2; }
    struct stat st; fstat(fd, &st);
    FSDEV d = { 0 }; d.rd = hrd; d.wr = hwr; d.size = (u64)st.st_size; d.sector = 512;
    int ext = !strcmp(argv[2], "ext4"), nt = !strcmp(argv[2], "ntfs"), r;
    if (!strcmp(argv[3], "probe")) {
        FSRESIZE_INFO i; r = nt ? ntfs_probe(&d, &i) : ext ? ext4_probe(&d, &i) : fat32_probe(&d, &i);
        printf("ok=%d fs=%llu min=%llu max=%llu why=%s\n", i.ok, (unsigned long long)i.fs_bytes, (unsigned long long)i.min_bytes,
               (unsigned long long)i.max_bytes, i.why);
    } else if (!strcmp(argv[3], "resize") && argc > 4) {
        r = nt ? ntfs_resize(&d, strtoull(argv[4], 0, 10)) : ext ? ext4_resize(&d, strtoull(argv[4], 0, 10)) : fat32_resize(&d, strtoull(argv[4], 0, 10));
        if (nt) printf("moved=%llu attrs=%llu ext=%llu alist=%llu mft=%llu mirr=%llu\n", (unsigned long long)ntfs_stats.clusters,
                       (unsigned long long)ntfs_stats.attrs, (unsigned long long)ntfs_stats.ext, (unsigned long long)ntfs_stats.alist,
                       (unsigned long long)ntfs_stats.mft, (unsigned long long)ntfs_stats.mirr);
    } else if (!strcmp(argv[3], "plan") && argc > 4 && nt) {
        u64 at = 0; r = ntfs_plan(&d, strtoull(argv[4], 0, 10), &at);
        printf("plan=%d at_least=%llu\n", r, (unsigned long long)at); if (r > 0) r = 0;
    } else if (!strcmp(argv[3], "moved") && argc > 4) {
        r = fs_fix_offset(&d, strtoull(argv[4], 0, 10));
    } else if (!strcmp(argv[3], "mkfs")) {
        char lab[12] = "NO NAME    "; if (argc > 4) for (int i = 0; i < 11 && argv[4][i]; i++) lab[i] = argv[4][i];
        r = fat32_mkfs(&d, 0, lab, 0x12345678);
    } else { fprintf(stderr, "bad command\n"); return 2; }
    if (r) fprintf(stderr, "error: %s\n", d.err);
    close(fd);
    return r ? 1 : 0;
}
