/* fsutil.c - helpers shared by fat32.c and ext4.c (UEFI and host builds). */
#include "fs.h"
#include <stdarg.h>

static u32 crc32c_tab[256];
static u16 crc16_tab[256];
static int tabs_ready;

static void tabs(void) {
    for (u32 i = 0; i < 256; i++) {
        u32 c = i; for (int k = 0; k < 8; k++) c = (c >> 1) ^ (c & 1 ? 0x82F63B78 : 0);
        crc32c_tab[i] = c;
        u16 s = (u16)i; for (int k = 0; k < 8; k++) s = (u16)((s >> 1) ^ (s & 1 ? 0xA001 : 0));
        crc16_tab[i] = s;
    }
    tabs_ready = 1;
}
u32 crc32c(u32 crc, const void *p, u64 n) {
    const u8 *b = (const u8 *)p;
    if (!tabs_ready) tabs();
    while (n--) crc = crc32c_tab[(crc ^ *b++) & 0xFF] ^ (crc >> 8);
    return crc;
}
u16 crc16(u16 crc, const void *p, u64 n) {
    const u8 *b = (const u8 *)p;
    if (!tabs_ready) tabs();
    while (n--) crc = (u16)(crc16_tab[(crc ^ *b++) & 0xFF] ^ (crc >> 8));
    return crc;
}

/* a tiny formatter: %s %c %d %u %x %lu %llu %lld %llx (same output in both builds) */
static int put(char *o, int at, int max, char c) { if (at < max - 1) o[at] = c; return at + 1; }
static int putnum(char *o, int at, int max, u64 v, int base, int neg) {
    char t[24]; int n = 0;
    do { int d = (int)(v % (u64)base); t[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10); v /= (u64)base; } while (v);
    if (neg) at = put(o, at, max, '-');
    while (n) at = put(o, at, max, t[--n]);
    return at;
}
void fs_err(FSDEV *d, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    int at = 0, max = (int)sizeof(d->err);
    for (const char *f = fmt; *f; f++) {
        if (*f != '%') { at = put(d->err, at, max, *f); continue; }
        int l = 0; f++;
        while (*f == 'l') { l++; f++; }
        switch (*f) {
        case 's': { const char *s = va_arg(ap, const char *); while (s && *s) at = put(d->err, at, max, *s++); break; }
        case 'c': at = put(d->err, at, max, (char)va_arg(ap, int)); break;
        case 'd': { s64 v = l >= 2 ? va_arg(ap, long long) : l ? va_arg(ap, long) : va_arg(ap, int);
                    at = putnum(d->err, at, max, (u64)(v < 0 ? -v : v), 10, v < 0); break; }
        case 'u': case 'x': { u64 v = l >= 2 ? va_arg(ap, unsigned long long) : l ? va_arg(ap, unsigned long) : va_arg(ap, unsigned);
                    at = putnum(d->err, at, max, v, *f == 'x' ? 16 : 10, 0); break; }
        case '%': at = put(d->err, at, max, '%'); break;
        default: break;
        }
    }
    d->err[at < max ? at : max - 1] = 0;
    va_end(ap);
}

#define CHUNK (1024u * 1024u)
int fs_zero(FSDEV *d, u64 off, u64 len) {
    u8 *z = fs_alloc(CHUNK); if (!z) { fs_err(d, "out of memory"); return -1; }
    int r = 0;
    while (len && !r) { u32 n = len > CHUNK ? CHUNK : (u32)len; r = d->wr(d->ctx, off, n, z); off += n; len -= n; }
    fs_free(z);
    if (r) fs_err(d, "write error");
    return r;
}
int fs_copy(FSDEV *d, u64 from, u64 to, u64 len) {
    u8 *b = fs_alloc(CHUNK); if (!b) { fs_err(d, "out of memory"); return -1; }
    int r = 0;
    while (len && !r) {
        u32 n = len > CHUNK ? CHUNK : (u32)len;
        r = d->rd(d->ctx, from, n, b); if (!r) r = d->wr(d->ctx, to, n, b);
        from += n; to += n; len -= n;
    }
    fs_free(b);
    if (r) fs_err(d, "read/write error while moving data");
    return r;
}
void fs_progress(FSDEV *d, const char *what, u64 done, u64 total) {
    if (d->progress) d->progress(d->ctx, what, total ? (u32)(done * 1000 / total) : 0);
}

/* ---------------------------------------------------------------- after a partition has moved */
/* FAT12/16/32 and NTFS keep the partition's first sector ("hidden sectors") in the boot sector, exFAT its
   "partition offset": set them to the new start (in sectors of the disk), in the backup boot sectors too. */
static u32 exfat_sum(const u8 *b, u32 n) {
    u32 c = 0;
    for (u32 i = 0; i < n; i++) if (i != 106 && i != 107 && i != 112) c = ((c & 1) ? 0x80000000u : 0) + (c >> 1) + b[i];
    return c;
}
int fs_fix_offset(FSDEV *d, u64 start) {
    u8 *b = fs_alloc(4096 * 12); int r = 0;
    if (!b) { fs_err(d, "out of memory"); return -1; }
    if (d->rd(d->ctx, 0, 512, b)) { fs_free(b); fs_err(d, "read error"); return -1; }
    if (!fs_cmp(b + 3, "EXFAT   ", 8)) {
        u32 bps = 1u << b[108];
        if (bps < 512 || bps > 4096 || d->rd(d->ctx, 0, 12 * bps, b)) { fs_free(b); return 0; }
        p64(b + 0x40, start);
        u32 c = exfat_sum(b, 11 * bps);
        for (u32 i = 0; i < bps / 4; i++) p32(b + 11 * bps + 4 * i, c);
        r = d->wr(d->ctx, 0, 12 * bps, b) || d->wr(d->ctx, 12 * bps, 12 * bps, b);     /* main and backup boot region */
    } else if (!fs_cmp(b + 3, "NTFS    ", 8)) {
        u32 bps = g16(b + 0x0B);
        p32(b + 0x1C, start > 0xFFFFFFFFull ? 0 : (u32)start);
        r = d->wr(d->ctx, 0, 512, b);
        u64 bk = g64(b + 0x28) * bps; u8 t[512];
        if (!r && bps >= 512 && bk + 512 <= d->size && !d->rd(d->ctx, bk, 512, t) && !fs_cmp(t + 3, "NTFS    ", 8)) {
            p32(t + 0x1C, g32(b + 0x1C)); r = d->wr(d->ctx, bk, 512, t);
        }
    } else if (b[510] == 0x55 && b[511] == 0xAA && g16(b + 0x0B) >= 512 && (!fs_cmp(b + 0x36, "FAT", 3) || !fs_cmp(b + 0x52, "FAT32", 5))) {
        u32 bps = g16(b + 0x0B);
        p32(b + 0x1C, start > 0xFFFFFFFFull ? 0 : (u32)start);
        r = d->wr(d->ctx, 0, 512, b);
        if (!r && !fs_cmp(b + 0x52, "FAT32", 5)) {
            u32 bk = g16(b + 0x32); u8 t[512];
            if (bk && bk < 32 && !d->rd(d->ctx, (u64)bk * bps, 512, t) && t[510] == 0x55 && t[511] == 0xAA) {
                p32(t + 0x1C, g32(b + 0x1C)); r = d->wr(d->ctx, (u64)bk * bps, 512, t);
            }
        }
    }
    fs_free(b);
    if (r) fs_err(d, "write error");
    return r ? -1 : 0;
}
