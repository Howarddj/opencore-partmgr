/*
 * fs.h - the file-system code's view of the world, so the same fat32.c / ext4.c runs inside PartMgr.efi (UEFI) and
 * natively on Linux (test/fstest.c, -DFS_HOST), where it is tested against real images checked by fsck.
 *
 * A FSDEV is one partition: byte offsets are relative to its start. For a grow, `size` is already the new, larger
 * partition size; for a shrink it is still the old size (the file system is shrunk first, then the partition).
 */
#ifndef PARTMGR_FS_H
#define PARTMGR_FS_H

#ifdef FS_HOST
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64; typedef int64_t s64;
static inline void *fs_alloc(u64 n) { return calloc(1, (size_t)n); }
static inline void fs_free(void *p) { free(p); }
#define fs_cpy(d, s, n) memcpy((d), (s), (size_t)(n))
#define fs_set(d, v, n) memset((d), (v), (size_t)(n))
#define fs_cmp(a, b, n) memcmp((a), (b), (size_t)(n))
#else
#include <efi.h>
#include <efilib.h>
typedef UINT8 u8; typedef UINT16 u16; typedef UINT32 u32; typedef UINT64 u64; typedef INT64 s64;
static inline void *fs_alloc(u64 n) { return AllocateZeroPool((UINTN)n); }
static inline void fs_free(void *p) { if (p) FreePool(p); }
#define fs_cpy(d, s, n) CopyMem((d), (VOID *)(s), (UINTN)(n))
#define fs_set(d, v, n) SetMem((d), (UINTN)(n), (UINT8)(v))
#define fs_cmp(a, b, n) CompareMem((a), (b), (UINTN)(n))
#endif

typedef struct FSDEV FSDEV;
struct FSDEV {
    void *ctx;
    int (*rd)(void *ctx, u64 off, u32 len, void *buf);         /* 0 = ok */
    int (*wr)(void *ctx, u64 off, u32 len, const void *buf);
    void (*progress)(void *ctx, const char *what, u32 permille);  /* optional */
    u64 size;                                                    /* bytes we may touch */
    u32 sector;                                                  /* logical sector size of the disk */
    char err[200];
};

/* what a resizer can do with the file system on a partition */
typedef struct {
    int ok;                /* 1 = this code can resize it; else `why` says why not */
    u64 fs_bytes;          /* current file-system size */
    u64 min_bytes;         /* smallest size it can be shrunk to */
    u64 max_bytes;         /* largest size it can grow to (0 = no limit beyond the partition) */
    char why[160];
} FSRESIZE_INFO;

/* fat32.c */
int fat32_mkfs(FSDEV *d, u64 hidden_sectors, const char label[11], u32 volid);
int fat32_probe(FSDEV *d, FSRESIZE_INFO *inf);
int fat32_resize(FSDEV *d, u64 new_bytes);

/* ext4.c (ext2/3/4) */
int ext4_probe(FSDEV *d, FSRESIZE_INFO *inf);
int ext4_resize(FSDEV *d, u64 new_bytes);

/* after a partition moved: the start sector some file systems keep in their boot sector (fsutil.c) */
int fs_fix_offset(FSDEV *d, u64 start_lba);

/* ntfs.c */
int ntfs_probe(FSDEV *d, FSRESIZE_INFO *inf);
int ntfs_resize(FSDEV *d, u64 new_bytes);
int ntfs_plan(FSDEV *d, u64 new_bytes, u64 *at_least);   /* would a shrink to new_bytes work (nothing written) */

/* shared helpers (fsutil.c) */
u32 crc32c(u32 crc, const void *p, u64 n);   /* Castagnoli, as ext4 uses it (no final inversion) */
u16 crc16(u16 crc, const void *p, u64 n);    /* ext4 uninit_bg group-descriptor checksum */
void fs_err(FSDEV *d, const char *fmt, ...);
int fs_zero(FSDEV *d, u64 off, u64 len);
int fs_copy(FSDEV *d, u64 from, u64 to, u64 len);          /* ranges must not overlap */
void fs_progress(FSDEV *d, const char *what, u64 done, u64 total);

static inline u16 g16(const void *p) { const u8 *b = (const u8 *)p; return (u16)(b[0] | (b[1] << 8)); }
static inline u32 g32(const void *p) { const u8 *b = (const u8 *)p; return b[0] | (b[1] << 8) | (b[2] << 16) | ((u32)b[3] << 24); }
static inline u64 g64(const void *p) { return g32(p) | ((u64)g32((const u8 *)p + 4) << 32); }
static inline void p16(void *p, u16 v) { u8 *b = (u8 *)p; b[0] = (u8)v; b[1] = (u8)(v >> 8); }
static inline void p32(void *p, u32 v) { p16(p, (u16)v); p16((u8 *)p + 2, (u16)(v >> 16)); }
static inline void p64(void *p, u64 v) { p32(p, (u32)v); p32((u8 *)p + 4, (u32)(v >> 32)); }
static inline u64 divup(u64 a, u64 b) { return (a + b - 1) / b; }

#endif
