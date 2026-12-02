/*
 * fat32.c - FAT32: format, grow, shrink.
 *
 * Shrink: clusters past the new end are copied into free clusters below it, then the FAT chains, every directory
 *   entry's start cluster and the root cluster are renumbered. The FAT keeps its size (a FAT may be larger than the
 *   cluster count needs).
 * Grow: if the FAT has room for the new clusters, only the sizes change. Otherwise the FAT is enlarged: the data area
 *   then starts later, so every cluster is renumbered by the shift (the data itself stays where it is), and the few
 *   clusters the bigger FAT now covers are first copied into the new space at the end.
 * Data is always copied into free space before anything points at it; the FATs and the boot sector are written last.
 */
#include "fs.h"

#define MASK  0x0FFFFFFFu
#define EOC   0x0FFFFFF8u
#define MAXCL 0x0FFFFFF5u          /* highest usable cluster count */
#define MINCL 65525u

typedef struct {
    u32 bps, spc, rsvd, nfats, fatsz, rootclus, fsinfo, bkboot;
    u64 tot, datast, clusters;     /* sectors, sectors, clusters */
    u32 *fat; u64 fatent;          /* FAT #1 in memory, entries */
    u8 boot[512];
} FAT;

static int rd(FSDEV *d, u64 off, u64 len, void *b) {
    u8 *p = b;
    while (len) { u32 n = len > (1u << 22) ? (1u << 22) : (u32)len; if (d->rd(d->ctx, off, n, p)) { fs_err(d, "read error"); return -1; } off += n; p += n; len -= n; }
    return 0;
}
static int wr(FSDEV *d, u64 off, u64 len, const void *b) {
    const u8 *p = b;
    while (len) { u32 n = len > (1u << 22) ? (1u << 22) : (u32)len; if (d->wr(d->ctx, off, n, p)) { fs_err(d, "write error"); return -1; } off += n; p += n; len -= n; }
    return 0;
}

static int load(FSDEV *d, FAT *f, int withfat) {
    fs_set(f, 0, sizeof(*f));
    if (rd(d, 0, 512, f->boot)) return -1;
    u8 *b = f->boot;
    f->bps = g16(b + 11); f->spc = b[13]; f->rsvd = g16(b + 14); f->nfats = b[16];
    f->fatsz = g32(b + 36); f->rootclus = g32(b + 44); f->fsinfo = g16(b + 48); f->bkboot = g16(b + 50);
    f->tot = g16(b + 19) ? g16(b + 19) : g32(b + 32);
    if (b[510] != 0x55 || b[511] != 0xAA || (f->bps != 512 && f->bps != 1024 && f->bps != 2048 && f->bps != 4096) ||
        !f->spc || (f->spc & (f->spc - 1)) || !f->rsvd || !f->nfats || f->nfats > 2 || g16(b + 17) || g16(b + 22) || !f->fatsz) {
        fs_err(d, "not a FAT32 file system"); return -1;
    }
    f->datast = f->rsvd + (u64)f->nfats * f->fatsz;
    if (f->tot <= f->datast) { fs_err(d, "damaged FAT32 boot sector"); return -1; }
    f->clusters = (f->tot - f->datast) / f->spc;
    f->fatent = (u64)f->fatsz * f->bps / 4;
    if (f->clusters < MINCL || f->clusters + 2 > f->fatent) { fs_err(d, "not a valid FAT32 file system (cluster count)"); return -1; }
    if ((u64)f->tot * f->bps > d->size) { fs_err(d, "the file system is larger than its partition"); return -1; }
    if (g16(b + 40) & 0x80) { fs_err(d, "FAT mirroring is switched off on this volume; not supported"); return -1; }
    if (f->rootclus < 2 || f->rootclus > f->clusters + 1) { fs_err(d, "damaged FAT32 boot sector (root cluster)"); return -1; }
    if (!withfat) return 0;
    f->fat = fs_alloc((u64)f->fatsz * f->bps);
    if (!f->fat) { fs_err(d, "out of memory (FAT is %u MiB)", (unsigned)((u64)f->fatsz * f->bps >> 20)); return -1; }
    if (rd(d, (u64)f->rsvd * f->bps, (u64)f->fatsz * f->bps, f->fat)) { fs_free(f->fat); f->fat = 0; return -1; }
    if (!(f->fat[1] & 0x08000000) || (b[65] & 1)) {
        fs_err(d, "the volume was not cleanly unmounted - check it first (fsck.vfat / chkdsk)"); fs_free(f->fat); f->fat = 0; return -1;
    }
    return 0;
}

static u64 count_used(FAT *f) {
    u64 n = 0;
    for (u64 c = 2; c < f->clusters + 2; c++) if (f->fat[c] & MASK) n++;
    return n;
}

int fat32_probe(FSDEV *d, FSRESIZE_INFO *inf) {
    FAT f;
    fs_set(inf, 0, sizeof(*inf));
    if (load(d, &f, 1)) { for (int i = 0; i < 159 && d->err[i]; i++) inf->why[i] = d->err[i]; return -1; }
    u64 used = count_used(&f), need = used > MINCL ? used : MINCL;
    inf->ok = 1;
    inf->fs_bytes = f.tot * f.bps;
    inf->min_bytes = (f.datast + need * f.spc) * f.bps;
    u64 maxtot = 0xFFFFFFFFull, bycl = f.datast + (u64)MAXCL * f.spc;   /* ignores a FAT enlargement: close enough */
    inf->max_bytes = (bycl < maxtot ? bycl : maxtot) * f.bps;
    fs_free(f.fat);
    return 0;
}

/* ---------------------------------------------------------------- directory walk */
typedef struct { u64 datast; u32 spc, bps; u64 maxc; } LAYOUT;
typedef u32 (*REMAP)(void *ctx, u32 v);

static u64 coff(LAYOUT *l, u32 c) { return (l->datast + (u64)(c - 2) * l->spc) * l->bps; }

/* walk every directory reachable from root (new numbering, new layout); apply T to every start cluster */
static int fix_dirs(FSDEV *d, LAYOUT *l, u32 *fat, u32 root, REMAP T, void *ctx) {
    u64 cb = (u64)l->spc * l->bps;
    u8 *buf = fs_alloc(cb), *seen = fs_alloc(l->maxc / 8 + 1);
    u32 *stack = fs_alloc(4ull * 65536); u32 sp = 0, cap = 65536;
    int r = -1;
    if (!buf || !seen || !stack) { fs_err(d, "out of memory"); goto out; }
    stack[sp++] = root; seen[root / 8] |= (u8)(1 << (root % 8));
    while (sp) {
        u32 c = stack[--sp], guard = 0; int end = 0;
        while (!end && c >= 2 && c <= l->maxc) {
            if (++guard > l->maxc) { fs_err(d, "directory cluster chain loops - run fsck.vfat first"); goto out; }
            if (rd(d, coff(l, c), cb, buf)) goto out;
            int dirty = 0;
            for (u64 i = 0; i < cb; i += 32) {
                u8 *e = buf + i;
                if (!e[0]) { end = 1; break; }
                if (e[0] == 0xE5 || e[11] == 0x0F || (e[11] & 0x08)) continue;
                u32 cl = ((u32)g16(e + 20) << 16) | g16(e + 26);
                if (cl) {
                    u32 n = T(ctx, cl);
                    if (n != cl) { p16(e + 20, (u16)(n >> 16)); p16(e + 26, (u16)n); dirty = 1; cl = n; }
                }
                int dot = e[0] == '.' && (e[1] == ' ' || (e[1] == '.' && e[2] == ' '));
                if ((e[11] & 0x10) && !dot && cl >= 2 && cl <= l->maxc && !(seen[cl / 8] & (1 << (cl % 8)))) {
                    seen[cl / 8] |= (u8)(1 << (cl % 8));
                    if (sp == cap) {
                        u32 *ns = fs_alloc(8ull * cap); if (!ns) { fs_err(d, "out of memory"); goto out; }
                        fs_cpy(ns, stack, 4ull * cap); fs_free(stack); stack = ns; cap *= 2;
                    }
                    stack[sp++] = cl;
                }
            }
            if (dirty && wr(d, coff(l, c), cb, buf)) goto out;
            u32 nx = fat[c] & MASK;
            if (nx >= EOC) break;
            c = nx;
        }
    }
    r = 0;
out:
    fs_free(buf); fs_free(seen); fs_free(stack);
    return r;
}

static int write_fats(FSDEV *d, FAT *f, u32 *fat, u32 fatsz) {
    for (u32 i = 0; i < f->nfats; i++) {
        fs_progress(d, "Writing the FAT", i, f->nfats);
        if (wr(d, ((u64)f->rsvd + (u64)i * fatsz) * f->bps, (u64)fatsz * f->bps, fat)) return -1;
    }
    return 0;
}
static int write_boot(FSDEV *d, FAT *f, u64 tot, u32 fatsz, u32 root, u64 freecl) {
    u8 *s = fs_alloc(f->bps); if (!s) { fs_err(d, "out of memory"); return -1; }
    int r = -1;
    if (rd(d, 0, f->bps, s)) goto out;
    p16(s + 19, 0); p32(s + 32, (u32)tot); p32(s + 36, fatsz); p32(s + 44, root);
    if (wr(d, 0, f->bps, s) || (f->bkboot && f->bkboot < f->rsvd && wr(d, (u64)f->bkboot * f->bps, f->bps, s))) goto out;
    if (f->fsinfo && f->fsinfo < f->rsvd) {
        if (rd(d, (u64)f->fsinfo * f->bps, f->bps, s)) goto out;
        if (g32(s) == 0x41615252 && g32(s + 484) == 0x61417272) {
            p32(s + 488, (u32)freecl); p32(s + 492, 0xFFFFFFFF);
            if (wr(d, (u64)f->fsinfo * f->bps, f->bps, s)) goto out;
            if (f->bkboot && f->bkboot + f->fsinfo < f->rsvd && wr(d, ((u64)f->bkboot + f->fsinfo) * f->bps, f->bps, s)) goto out;
        }
    }
    r = 0;
out:
    fs_free(s);
    return r;
}

/* copy clusters src[i] -> dst[i] (old layout -> new layout), merging consecutive runs */
static int copy_clusters(FSDEV *d, LAYOUT *from, LAYOUT *to, u32 *src, u32 *dst, u64 n) {
    u64 i = 0;
    while (i < n) {
        u64 j = i + 1;
        while (j < n && src[j] == src[j - 1] + 1 && dst[j] == dst[j - 1] + 1 && j - i < 256) j++;
        fs_progress(d, "Moving data", i, n);
        if (fs_copy(d, coff(from, src[i]), coff(to, dst[i]), (j - i) * from->spc * from->bps)) return -1;
        i = j;
    }
    return 0;
}

/* ---------------------------------------------------------------- shrink */
typedef struct { u32 maxnew; u32 *map; u32 oldmax; } SHR;
static u32 shr_T(void *ctx, u32 v) {
    SHR *s = ctx; u32 x = v & MASK;
    if (x > s->maxnew && x <= s->oldmax) return (v & ~MASK) | s->map[x - s->maxnew - 1];
    return v;
}

static int shrink(FSDEV *d, FAT *f, u64 newtot) {
    u64 newcl = (newtot - f->datast) / f->spc, used = count_used(f);
    if (newcl < MINCL) { fs_err(d, "FAT32 needs at least %u clusters; that size is too small", MINCL); return -1; }
    if (newcl < used) { fs_err(d, "the files need more space than that"); return -1; }
    SHR s; s.maxnew = (u32)(newcl + 1); s.oldmax = (u32)(f->clusters + 1);
    u64 nmov = 0;
    for (u64 c = (u64)s.maxnew + 1; c <= s.oldmax; c++) if (f->fat[c] & MASK) nmov++;
    s.map = fs_alloc(4ull * (s.oldmax - s.maxnew + 1));
    u32 *src = fs_alloc(4 * nmov + 4), *dst = fs_alloc(4 * nmov + 4);
    int r = -1;
    if (!s.map || !src || !dst) { fs_err(d, "out of memory"); goto out; }
    u64 k = 0; u32 fr = 2;
    for (u64 c = (u64)s.maxnew + 1; c <= s.oldmax; c++) {
        if (!(f->fat[c] & MASK)) continue;
        while (fr <= s.maxnew && (f->fat[fr] & MASK)) fr++;
        if (fr > s.maxnew) { fs_err(d, "internal error: no free cluster"); goto out; }
        f->fat[fr] = MASK;                         /* claimed; the real value is set below */
        s.map[c - s.maxnew - 1] = fr; src[k] = (u32)c; dst[k] = fr; k++;
    }
    LAYOUT l = { f->datast, f->spc, f->bps, s.maxnew };
    if (copy_clusters(d, &l, &l, src, dst, nmov)) goto out;
    /* renumber the FAT */
    for (u64 c = (u64)s.maxnew + 1; c <= s.oldmax; c++)
        if (f->fat[c] & MASK) f->fat[s.map[c - s.maxnew - 1]] = shr_T(&s, f->fat[c]);
    for (u64 c = 2; c <= s.maxnew; c++) if ((f->fat[c] & MASK) && (f->fat[c] & MASK) < EOC) f->fat[c] = shr_T(&s, f->fat[c]);
    for (u64 c = (u64)s.maxnew + 1; c < f->fatent; c++) f->fat[c] = 0;
    u32 root = shr_T(&s, f->rootclus) & MASK;
    fs_progress(d, "Updating directories", 0, 1);
    if (fix_dirs(d, &l, f->fat, root, shr_T, &s)) goto out;
    if (write_fats(d, f, f->fat, f->fatsz)) goto out;
    if (write_boot(d, f, newtot, f->fatsz, root, newcl - used)) goto out;
    r = 0;
out:
    fs_free(s.map); fs_free(src); fs_free(dst);
    return r;
}

/* ---------------------------------------------------------------- grow */
typedef struct { u32 s, oldmax; u32 *rel; } GRW;
static u32 grw_T(void *ctx, u32 v) {
    GRW *g = ctx; u32 x = v & MASK;
    if (x < 2 || x > g->oldmax) return v;
    if (x <= g->s + 1) return (v & ~MASK) | g->rel[x - 2];
    return (v & ~MASK) | (x - g->s);
}
static u32 gcd(u32 a, u32 b) { while (b) { u32 t = a % b; a = b; b = t; } return a; }

static int grow(FSDEV *d, FAT *f, u64 newtot) {
    u64 used = count_used(f), oldcl = f->clusters, newcl = (newtot - f->datast) / f->spc;
    if (newcl > MAXCL) { newcl = MAXCL; newtot = f->datast + newcl * f->spc; }
    if (newcl + 2 <= f->fatent) {                    /* the FAT has room: only the sizes change */
        for (u64 c = oldcl + 2; c < newcl + 2; c++) f->fat[c] = 0;
        if (write_fats(d, f, f->fat, f->fatsz)) return -1;
        return write_boot(d, f, newtot, f->fatsz, f->rootclus, newcl - used);
    }
    /* enlarge the FAT; the data area moves up by a whole number of clusters */
    u32 step = f->spc / gcd(f->spc, f->nfats), fatsz2 = f->fatsz;
    u64 datast2, newcl2, dsec;
    for (int it = 0; ; it++) {
        dsec = divup(fatsz2 - f->fatsz, step) * step;
        datast2 = f->datast + f->nfats * dsec;
        newcl2 = (newtot - datast2) / f->spc; if (newcl2 > MAXCL) newcl2 = MAXCL;
        u64 need = divup((newcl2 + 2) * 4, f->bps);
        if ((u64)f->fatsz + dsec >= need) break;
        if (it > 20) { fs_err(d, "internal error sizing the FAT"); return -1; }
        fatsz2 = (u32)need;
    }
    fatsz2 = (u32)(f->fatsz + dsec);
    GRW g; g.s = (u32)(f->nfats * dsec / f->spc); g.oldmax = (u32)(oldcl + 1);
    u64 fatbytes2 = (u64)fatsz2 * f->bps;
    u32 *nf = fs_alloc(fatbytes2);
    g.rel = fs_alloc(4ull * g.s + 4);
    u32 *src = fs_alloc(4ull * g.s + 4), *dst = fs_alloc(4ull * g.s + 4);
    int r = -1;
    if (!nf || !g.rel || !src || !dst) { fs_err(d, "out of memory"); goto out; }
    /* clusters 2..s+1 lie under the bigger FAT: give them new numbers in the new space at the end */
    u64 nxt = oldcl + 2 - g.s, k = 0;                /* first new-numbered cluster past the old end */
    for (u32 c = 2; c <= g.s + 1; c++) {
        if (!(f->fat[c] & MASK)) continue;
        if (nxt > newcl2 + 1) { fs_err(d, "not enough new space to enlarge the FAT; grow by more"); goto out; }
        g.rel[c - 2] = (u32)nxt; src[k] = c; dst[k] = (u32)nxt; k++; nxt++;
    }
    nf[0] = f->fat[0]; nf[1] = f->fat[1];
    for (u64 c = (u64)g.s + 2; c <= g.oldmax; c++) nf[c - g.s] = (f->fat[c] & MASK) ? grw_T(&g, f->fat[c]) : 0;
    for (u32 c = 2; c <= g.s + 1; c++) if (f->fat[c] & MASK) nf[g.rel[c - 2]] = grw_T(&g, f->fat[c]);
    LAYOUT lo = { f->datast, f->spc, f->bps, g.oldmax }, ln = { datast2, f->spc, f->bps, (u32)(newcl2 + 1) };
    if (copy_clusters(d, &lo, &ln, src, dst, k)) goto out;
    u32 root = grw_T(&g, f->rootclus) & MASK;
    fs_progress(d, "Updating directories", 0, 1);
    if (fix_dirs(d, &ln, nf, root, grw_T, &g)) goto out;
    if (write_fats(d, f, nf, fatsz2)) goto out;
    if (write_boot(d, f, newtot, fatsz2, root, newcl2 - used)) goto out;
    r = 0;
out:
    fs_free(nf); fs_free(g.rel); fs_free(src); fs_free(dst);
    return r;
}

int fat32_resize(FSDEV *d, u64 new_bytes) {
    FAT f;
    if (load(d, &f, 1)) return -1;
    u64 newtot = new_bytes / f.bps;
    if (newtot > 0xFFFFFFFFull) newtot = 0xFFFFFFFFull;
    int r;
    if (newtot * f.bps > d->size) { fs_err(d, "the new size is larger than the partition"); r = -1; }
    else if (newtot == f.tot) r = 0;
    else if (newtot < f.tot) r = shrink(d, &f, newtot);
    else r = grow(d, &f, newtot);
    fs_free(f.fat);
    return r;
}

/* ---------------------------------------------------------------- format */
int fat32_mkfs(FSDEV *d, u64 hidden, const char label[11], u32 volid) {
    u32 bs = d->sector ? d->sector : 512;
    u64 tot = d->size / bs;
    if (tot > 0xFFFFFFFFull) tot = 0xFFFFFFFFull;
    u64 bytes = tot * bs, cl = 0;
    u32 clus = bytes <= (8ull << 30) ? 4096 : bytes <= (16ull << 30) ? 8192 : bytes <= (32ull << 30) ? 16384 : 32768;
    u32 spc = clus / bs ? clus / bs : 1, rs = 32, fsz = 0;
    for (;;) {
        fsz = 1;
        for (int i = 0; i < 10; i++) { cl = (tot - rs - 2ull * fsz) / spc; fsz = (u32)divup((cl + 2) * 4, bs); }
        cl = (tot - rs - 2ull * fsz) / spc;
        if (cl >= MINCL || spc == 1) break;
        spc /= 2;
    }
    if (cl < MINCL) { fs_err(d, "partition too small for FAT32"); return -1; }
    if (cl > MAXCL) { fs_err(d, "partition too large for FAT32"); return -1; }
    if (fs_zero(d, 0, ((u64)rs + 2ull * fsz + spc) * bs)) return -1;
    u8 *s = fs_alloc(bs); if (!s) { fs_err(d, "out of memory"); return -1; }
    int r = -1;
    s[0] = 0xEB; s[1] = 0x58; s[2] = 0x90; fs_cpy(s + 3, "MSWIN4.1", 8);
    p16(s + 11, (u16)bs); s[13] = (u8)spc; p16(s + 14, (u16)rs); s[16] = 2; s[21] = 0xF8;
    p16(s + 24, 63); p16(s + 26, 255); p32(s + 28, (u32)(hidden > 0xFFFFFFFFull ? 0 : hidden)); p32(s + 32, (u32)tot);
    p32(s + 36, fsz); p32(s + 44, 2); p16(s + 48, 1); p16(s + 50, 6);
    s[64] = 0x80; s[66] = 0x29; p32(s + 67, volid); fs_cpy(s + 71, label, 11); fs_cpy(s + 82, "FAT32   ", 8);
    s[90] = 0xF4; s[91] = 0xEB; s[92] = 0xFD;
    s[510] = 0x55; s[511] = 0xAA;
    if (wr(d, 0, bs, s) || wr(d, 6ull * bs, bs, s)) goto out;
    fs_set(s, 0, bs); p32(s, 0x41615252); p32(s + 484, 0x61417272); p32(s + 488, (u32)(cl - 1)); p32(s + 492, 3);
    p32(s + 508, 0xAA550000);
    if (wr(d, bs, bs, s) || wr(d, 7ull * bs, bs, s)) goto out;
    fs_set(s, 0, bs); s[510] = 0x55; s[511] = 0xAA;
    if (wr(d, 2ull * bs, bs, s) || wr(d, 8ull * bs, bs, s)) goto out;
    fs_set(s, 0, bs); p32(s, 0x0FFFFFF8); p32(s + 4, 0x0FFFFFFF); p32(s + 8, 0x0FFFFFFF);
    for (int i = 0; i < 2; i++) if (wr(d, ((u64)rs + (u64)i * fsz) * bs, bs, s)) goto out;
    if (fs_cmp(label, "NO NAME    ", 11) && fs_cmp(label, "           ", 11)) {
        fs_set(s, 0, bs); fs_cpy(s, label, 11); s[11] = 0x08;
        if (wr(d, ((u64)rs + 2ull * fsz) * bs, bs, s)) goto out;
    }
    r = 0;
out:
    fs_free(s);
    return r;
}
