/*
 * ext4.c - grow and shrink ext2/ext3/ext4, offline.
 *
 * Supported: the features mke2fs gives ext2/3/4 by default (extents, 64bit, flex_bg, metadata_csum or uninit_bg,
 * huge_file, dir_nlink, extra_isize, dir_index, sparse_super, resize_inode, has_journal, orphan_file, quota,
 * project, encrypt, casefold, verity, large_dir). Refused: bigalloc, meta_bg, sparse_super2, inline_data,
 * ea_inode, mmp, an external journal, and any file system that isn't clean (needs recovery, has orphans, errors).
 *
 * Grow: new groups get their bitmaps and inode table inside the group; the group descriptor table grows into the
 *   reserved GDT blocks; the resize inode is rebuilt.
 * Shrink: inodes in the groups that go are given new numbers in the groups that stay (directory entries follow),
 *   data, extent-tree, indirect and xattr blocks past the new end are copied below it, extent trees that change are
 *   rebuilt, then bitmaps, counts, descriptors and superblocks are rewritten for the new geometry.
 * Copies go to free space first; the inode tables, directories, bitmaps, descriptors and superblocks are written last.
 */
#include "fs.h"

/* features */
#define C_JOURNAL   0x0004
#define C_RESIZE    0x0010
#define C_SPARSE2   0x0200
#define I_FILETYPE  0x0002
#define I_RECOVER   0x0004
#define I_JDEV      0x0008
#define I_METABG    0x0010
#define I_EXTENTS   0x0040
#define I_64BIT     0x0080
#define I_MMP       0x0100
#define I_FLEXBG    0x0200
#define I_EAINODE   0x0400
#define I_DIRDATA   0x1000
#define I_CSUMSEED  0x2000
#define I_INLINE    0x8000
#define R_SPARSE    0x0001
#define R_HUGE      0x0008
#define R_GDTCSUM   0x0010
#define R_SNAPSHOT  0x0080
#define R_BIGALLOC  0x0200
#define R_CSUM      0x0400
#define R_REPLICA   0x0800
#define R_SHARED    0x4000
#define R_ORPHANP   0x10000
#define I_OK  (I_FILETYPE | I_EXTENTS | I_64BIT | I_FLEXBG | I_CSUMSEED | 0x4000 | 0x10000 | 0x20000)
#define R_OK  (R_SPARSE | 0x0002 | 0x0004 | R_HUGE | R_GDTCSUM | 0x0020 | 0x0040 | 0x0100 | R_CSUM | 0x2000 | 0x8000)

#define BG_INODE_UNINIT 1
#define BG_BLOCK_UNINIT 2
#define BG_ITABLE_ZEROED 4
#define FL_INDEX   0x1000
#define FL_HUGE    0x40000
#define FL_EXTENTS 0x80000
#define S_IFMT  0xF000
#define S_IFDIR 0x4000
#define S_IFREG 0x8000
#define S_IFLNK 0xA000
#define EXT_MAGIC 0xF30A
#define RESIZE_INO 7
#define JOURNAL_INO 8

typedef struct { u32 lblk; u32 len; u64 pblk; u32 un; } EXT;
typedef struct { void *p; u64 n, cap; u32 sz; } VEC;

typedef struct {
    FSDEV *d;
    u8 sb[1024];
    u32 bs, fdb, bpg, ipg, isz, dsz, itb, apb, first_ino;
    u64 blocks, ngroups;
    u32 gdtb, rgdt;
    u32 compat, incompat, ro;
    int csum, gcsum, b64, sparse, rino, huge, uninit;
    u32 seed;
    u8 *gd; u64 gdcap;            /* descriptors */
    u8 *bbm; u64 bbmbits;         /* block bitmap of the whole fs, bit = block */
    u8 *ibm;                      /* inode bitmap, bit = ino - 1 */
    u32 *dirs;                    /* used dirs per group (kept up to date) */
    u32 *iused;                   /* per group: number of inode slots in use range (ipg - itable_unused) */
    /* the new geometry */
    u64 nb, nng; u32 ngdtb, nrgdt;
    u64 cursor;                   /* allocator */
    VEC defer;                    /* blocks to free once everything is planned (u64) */
    u8 *blk, *blk2;               /* scratch blocks */
} E4;

/* ---------------------------------------------------------------- small helpers */
static int vpush(VEC *v, const void *x) {
    if (v->n == v->cap) {
        u64 nc = v->cap ? v->cap * 2 : 64; void *np = fs_alloc(nc * v->sz);
        if (!np) return -1;
        if (v->p) { fs_cpy(np, v->p, v->n * v->sz); fs_free(v->p); }
        v->p = np; v->cap = nc;
    }
    fs_cpy((u8 *)v->p + v->n * v->sz, x, v->sz); v->n++;
    return 0;
}
static void vfree(VEC *v) { fs_free(v->p); v->p = 0; v->n = v->cap = 0; }
#define VAT(v, T, i) (((T *)(v).p)[i])

static int bget(const u8 *m, u64 i) { return (m[i >> 3] >> (i & 7)) & 1; }
static void bon(u8 *m, u64 i) { m[i >> 3] |= (u8)(1 << (i & 7)); }
static void boff(u8 *m, u64 i) { m[i >> 3] &= (u8)~(1 << (i & 7)); }

static int RD(E4 *e, u64 off, u64 len, void *b) {
    u8 *p = b;
    while (len) { u32 n = len > (1u << 22) ? (1u << 22) : (u32)len; if (e->d->rd(e->d->ctx, off, n, p)) { fs_err(e->d, "read error at byte %llu", (unsigned long long)off); return -1; } off += n; p += n; len -= n; }
    return 0;
}
static int WR(E4 *e, u64 off, u64 len, const void *b) {
    const u8 *p = b;
    while (len) { u32 n = len > (1u << 22) ? (1u << 22) : (u32)len; if (e->d->wr(e->d->ctx, off, n, p)) { fs_err(e->d, "write error at byte %llu", (unsigned long long)off); return -1; } off += n; p += n; len -= n; }
    return 0;
}
static int rblk(E4 *e, u64 b, void *buf) { return RD(e, b * e->bs, e->bs, buf); }
static int wblk(E4 *e, u64 b, const void *buf) { return WR(e, b * e->bs, e->bs, buf); }

static u64 gstart(E4 *e, u64 g) { return e->fdb + g * e->bpg; }
static u64 gsize(E4 *e, u64 blocks, u64 g) { u64 s = gstart(e, g); return blocks - s < e->bpg ? blocks - s : e->bpg; }
static int is_pow(u64 g, u32 b) { while (g > 1) { if (g % b) return 0; g /= b; } return 1; }
static int has_super(E4 *e, u64 g) { return g == 0 || !e->sparse || g == 1 || is_pow(g, 3) || is_pow(g, 5) || is_pow(g, 7); }

/* group descriptors */
static u8 *GD(E4 *e, u64 g) { return e->gd + g * e->dsz; }
static u64 g2(E4 *e, u8 *p, u32 lo, u32 hi) { return g32(p + lo) | (e->dsz >= 64 ? (u64)g32(p + hi) << 32 : 0); }
static void s2(E4 *e, u8 *p, u32 lo, u32 hi, u64 v) { p32(p + lo, (u32)v); if (e->dsz >= 64) p32(p + hi, (u32)(v >> 32)); }
static u32 g1(E4 *e, u8 *p, u32 lo, u32 hi) { return g16(p + lo) | (e->dsz >= 64 ? (u32)g16(p + hi) << 16 : 0); }
static void s1(E4 *e, u8 *p, u32 lo, u32 hi, u32 v) { p16(p + lo, (u16)v); if (e->dsz >= 64) p16(p + hi, (u16)(v >> 16)); }
#define BB(g)  g2(e, GD(e, g), 0x00, 0x20)
#define IB(g)  g2(e, GD(e, g), 0x04, 0x24)
#define IT(g)  g2(e, GD(e, g), 0x08, 0x28)
#define FREEB(g) g1(e, GD(e, g), 0x0C, 0x2C)
#define FREEI(g) g1(e, GD(e, g), 0x0E, 0x2E)
#define DIRS(g)  g1(e, GD(e, g), 0x10, 0x30)
#define UNUSED(g) g1(e, GD(e, g), 0x1C, 0x32)
#define FLAGS(g) g16(GD(e, g) + 0x12)

static void gd_csum(E4 *e, u64 g) {
    u8 *p = GD(e, g), le[4]; p16(p + 0x1E, 0); p32(le, (u32)g);
    if (e->csum) { u32 c = crc32c(e->seed, le, 4); c = crc32c(c, p, e->dsz); p16(p + 0x1E, (u16)c); }
    else if (e->gcsum) {
        u16 c = crc16(0xFFFF, e->sb + 0x68, 16); c = crc16(c, le, 4); c = crc16(c, p, 0x1E);
        if (e->b64 && e->dsz > 0x20) c = crc16(c, p + 0x20, e->dsz - 0x20);
        p16(p + 0x1E, c);
    }
}
static void sb_csum(E4 *e, u8 *sb) { if (e->csum) p32(sb + 0x3FC, crc32c(~0u, sb, 0x3FC)); }

/* inodes */
static u32 ifl(const u8 *i) { return g32(i + 0x20); }
static u16 imode(const u8 *i) { return g16(i); }
static u64 isize(const u8 *i) { return g32(i + 4) | ((u64)g32(i + 0x6C) << 32); }
static u64 iacl(E4 *e, const u8 *i) { return g32(i + 0x68) | (e->b64 ? (u64)g16(i + 0x76) << 32 : 0); }
static void setacl(E4 *e, u8 *i, u64 b) { p32(i + 0x68, (u32)b); if (e->b64) p16(i + 0x76, (u16)(b >> 32)); }
static u64 iblocks(E4 *e, const u8 *i) { return g32(i + 0x1C) | (e->huge ? (u64)g16(i + 0x74) << 32 : 0); }
static void setiblocks(E4 *e, u8 *i, u64 v) { p32(i + 0x1C, (u32)v); if (e->huge) p16(i + 0x74, (u16)(v >> 32)); }
static u64 blk512(E4 *e, const u8 *i) { return (e->huge && (ifl(i) & FL_HUGE)) ? 1 : e->bs / 512; }   /* i_blocks per fs block */
static u32 iseed(E4 *e, u64 ino, const u8 *i) {
    u8 le[4]; p32(le, (u32)ino); u32 c = crc32c(e->seed, le, 4);
    return crc32c(c, i + 0x64, 4);
}
static void ino_csum(E4 *e, u64 ino, u8 *i) {
    if (!e->csum) return;
    int hi = e->isz > 128 && g16(i + 0x80) >= 4;
    p16(i + 0x7C, 0); if (hi) p16(i + 0x82, 0);
    u32 c = crc32c(iseed(e, ino, i), i, e->isz);
    p16(i + 0x7C, (u16)c); if (hi) p16(i + 0x82, (u16)(c >> 16));
}
static u64 ino_off(E4 *e, u64 ino) { u64 g = (ino - 1) / e->ipg, x = (ino - 1) % e->ipg; return IT(g) * e->bs + x * e->isz; }
static int ird(E4 *e, u64 ino, u8 *i) { return RD(e, ino_off(e, ino), e->isz, i); }
static int iwr(E4 *e, u64 ino, u8 *i) { ino_csum(e, ino, i); return WR(e, ino_off(e, ino), e->isz, i); }
static int fast_symlink(E4 *e, const u8 *i) {
    if ((imode(i) & S_IFMT) != S_IFLNK || (ifl(i) & FL_EXTENTS)) return 0;
    u64 b = iblocks(e, i); if (iacl(e, i)) b -= blk512(e, i);
    return isize(i) < 60 && b == 0;
}
/* does this inode have a block map at all, and of which kind (1 = extents, 2 = indirect) */
static int maptype(E4 *e, u64 ino, const u8 *i) {
    if (ino == RESIZE_INO) return 0;
    if (ifl(i) & FL_EXTENTS) return 1;
    u16 t = imode(i) & S_IFMT;
    if (t == S_IFREG || t == S_IFDIR || (t == S_IFLNK && !fast_symlink(e, i))) return 2;
    if (ino < e->first_ino && iblocks(e, i)) return 2;
    return 0;
}

/* ---------------------------------------------------------------- block maps */
/* collect leaf extents (and the tree blocks below the root) of an extent-mapped inode */
static int ext_collect(E4 *e, const u8 *node, u32 depth, int root, VEC *ex, VEC *tree, int lvl) {
    if (g16(node) != EXT_MAGIC || g16(node + 6) != depth || lvl > 6) { fs_err(e->d, "damaged extent tree - run e2fsck -f first"); return -1; }
    u32 n = g16(node + 2), max = g16(node + 4);
    if (n > max || max > (root ? 4u : (e->bs - 12) / 12)) { fs_err(e->d, "damaged extent tree - run e2fsck -f first"); return -1; }
    for (u32 k = 0; k < n; k++) {
        const u8 *x = node + 12 + 12 * k;
        if (!depth) {
            EXT t; t.lblk = g32(x); t.len = g16(x + 4); t.un = t.len > 32768; if (t.un) t.len -= 32768;
            t.pblk = ((u64)g16(x + 6) << 32) | g32(x + 8);
            if (t.pblk + t.len > e->blocks || !t.len) { fs_err(e->d, "extent points outside the file system - run e2fsck -f first"); return -1; }
            if (vpush(ex, &t)) goto oom;
        } else {
            u64 c = g32(x + 4) | ((u64)g16(x + 8) << 32);
            if (c >= e->blocks) { fs_err(e->d, "extent index points outside the file system - run e2fsck -f first"); return -1; }
            if (vpush(tree, &c)) goto oom;
            u8 *b = fs_alloc(e->bs); if (!b) goto oom;
            int r = rblk(e, c, b); if (!r) r = ext_collect(e, b, depth - 1, 0, ex, tree, lvl + 1);
            fs_free(b); if (r) return r;
        }
    }
    return 0;
oom: fs_err(e->d, "out of memory"); return -1;
}

/* data blocks of an indirect-mapped inode, as extents (lblk, pblk, 1); indirect blocks into `tree` */
static int ind_collect(E4 *e, u64 b, int lvl, u64 *lblk, VEC *ex, VEC *tree) {
    u64 span = 1; for (int k = 0; k < lvl; k++) span *= e->apb;
    if (!b) { *lblk += span; return 0; }
    if (b >= e->blocks) { fs_err(e->d, "block pointer outside the file system - run e2fsck -f first"); return -1; }
    if (!lvl) { EXT t = { (u32)*lblk, 1, b, 0 }; (*lblk)++; return vpush(ex, &t) ? (fs_err(e->d, "out of memory"), -1) : 0; }
    if (vpush(tree, &b)) { fs_err(e->d, "out of memory"); return -1; }
    u8 *buf = fs_alloc(e->bs); if (!buf) { fs_err(e->d, "out of memory"); return -1; }
    int r = rblk(e, b, buf);
    for (u32 k = 0; !r && k < e->apb; k++) r = ind_collect(e, g32(buf + 4 * k), lvl - 1, lblk, ex, tree);
    fs_free(buf);
    return r;
}
static int blockmap(E4 *e, u64 ino, const u8 *i, VEC *ex, VEC *tree) {
    int t = maptype(e, ino, i);
    if (t == 1) return ext_collect(e, i + 0x28, g16(i + 0x28 + 6), 1, ex, tree, 0);
    if (t == 2) {
        u64 l = 0; int r = 0;
        for (int k = 0; k < 12 && !r; k++) r = ind_collect(e, g32(i + 0x28 + 4 * k), 0, &l, ex, tree);
        for (int k = 0; k < 3 && !r; k++) r = ind_collect(e, g32(i + 0x28 + 48 + 4 * k), k + 1, &l, ex, tree);
        return r;
    }
    return 0;
}

/* ---------------------------------------------------------------- load */
static void put_meta(E4 *e, u8 *m, u64 blocks, u64 ng, u32 gdtb, u32 rgdt) {
    if (e->fdb) bon(m, 0);
    for (u64 g = 0; g < ng; g++) {
        if (has_super(e, g)) for (u64 b = gstart(e, g); b < gstart(e, g) + 1 + gdtb + rgdt && b < blocks; b++) bon(m, b);
        if (BB(g) < blocks) bon(m, BB(g));
        if (IB(g) < blocks) bon(m, IB(g));
        for (u64 b = IT(g); b < IT(g) + e->itb && b < blocks; b++) bon(m, b);
    }
}
static u64 popcount_range(const u8 *m, u64 from, u64 n) {
    u64 c = 0;
    for (u64 b = from; b < from + n;) {
        if (!(b & 7) && b + 8 <= from + n) { u8 x = m[b >> 3]; while (x) { c += x & 1; x >>= 1; } b += 8; }
        else { c += bget(m, b); b++; }
    }
    return c;
}

static void e4_free(E4 *e) {
    fs_free(e->gd); fs_free(e->bbm); fs_free(e->ibm); fs_free(e->dirs); fs_free(e->iused);
    fs_free(e->blk); fs_free(e->blk2); vfree(&e->defer);
}

static int e4_load(E4 *e, FSDEV *d, int full) {
    fs_set(e, 0, sizeof(*e)); e->d = d; e->defer.sz = 8;
    u8 *s = e->sb;
    if (RD(e, 1024, 1024, s)) return -1;
    if (g16(s + 0x38) != 0xEF53) { fs_err(d, "not an ext2/3/4 file system"); return -1; }
    e->bs = 1024u << g32(s + 0x18);
    if (e->bs < 1024 || e->bs > 65536 || g32(s + 0x1C) != g32(s + 0x18)) { fs_err(d, "unsupported block size / bigalloc"); return -1; }
    e->compat = g32(s + 0x5C); e->incompat = g32(s + 0x60); e->ro = g32(s + 0x64);
    if (g32(s + 0x4C) < 1) { fs_err(d, "very old ext2 revision 0 is not supported"); return -1; }
    if (e->incompat & ~I_OK) {
        const char *w = (e->incompat & I_RECOVER) ? "the journal needs recovery - mount and unmount it, or run e2fsck, first" :
                        (e->incompat & I_METABG) ? "meta_bg is not supported" : (e->incompat & I_INLINE) ? "inline_data is not supported" :
                        (e->incompat & I_EAINODE) ? "ea_inode is not supported" : (e->incompat & I_MMP) ? "mmp is not supported" :
                        (e->incompat & I_JDEV) ? "an external journal is not supported" : "it uses a feature this tool doesn't support";
        fs_err(d, "%s", w); return -1;
    }
    if (e->ro & ~R_OK) {
        fs_err(d, "%s", (e->ro & R_BIGALLOC) ? "bigalloc is not supported" : (e->ro & R_ORPHANP) ? "it has orphan inodes - run e2fsck -f first" :
                        "it uses a read-only-compatible feature this tool doesn't support"); return -1;
    }
    if (e->compat & C_SPARSE2) { fs_err(d, "sparse_super2 is not supported"); return -1; }
    if (!(g16(s + 0x3A) & 1) || (g16(s + 0x3A) & 2)) { fs_err(d, "the file system is not clean (or has errors) - run e2fsck -f first"); return -1; }
    if (g32(s + 0xE8)) { fs_err(d, "it has orphan inodes - run e2fsck -f first"); return -1; }
    e->csum = !!(e->ro & R_CSUM); e->gcsum = !e->csum && (e->ro & R_GDTCSUM); e->uninit = e->csum || e->gcsum;
    e->b64 = !!(e->incompat & I_64BIT); e->sparse = !!(e->ro & R_SPARSE); e->rino = !!(e->compat & C_RESIZE);
    e->huge = !!(e->ro & R_HUGE);
    e->fdb = g32(s + 0x14); e->bpg = g32(s + 0x20); e->ipg = g32(s + 0x28);
    e->isz = g16(s + 0x58); e->first_ino = g32(s + 0x54);
    e->dsz = e->b64 ? g16(s + 0xFE) : 32;
    if (e->b64 && (e->dsz < 64 || e->dsz > 1024 || (e->dsz & (e->dsz - 1)))) { fs_err(d, "bad descriptor size"); return -1; }
    e->blocks = g32(s + 4) | (e->b64 ? (u64)g32(s + 0x150) << 32 : 0);
    if (e->bpg != e->bs * 8 || !e->ipg || e->ipg > e->bs * 8 || e->isz < 128 || e->isz > e->bs || (e->isz & (e->isz - 1)) || e->blocks <= e->fdb) {
        fs_err(d, "unusual ext4 geometry (blocks/inodes per group) - not supported"); return -1;
    }
    if (e->blocks * e->bs > d->size) { fs_err(d, "the file system is larger than its partition"); return -1; }
    e->ngroups = divup(e->blocks - e->fdb, e->bpg);
    if ((u64)e->ngroups * e->ipg != g32(s)) { fs_err(d, "inode count doesn't match the group count - run e2fsck -f first"); return -1; }
    e->gdtb = (u32)divup(e->ngroups * e->dsz, e->bs);
    e->rgdt = e->rino ? g16(s + 0xCE) : 0;
    e->itb = (u32)divup((u64)e->ipg * e->isz, e->bs);
    e->apb = e->bs / 4;
    e->seed = (e->incompat & I_CSUMSEED) ? g32(s + 0x270) : crc32c(~0u, s + 0x68, 16);
    if (e->csum && g32(s + 0x3FC) != crc32c(~0u, s, 0x3FC)) { fs_err(d, "superblock checksum is wrong - run e2fsck -f first"); return -1; }
    e->blk = fs_alloc(e->bs); e->blk2 = fs_alloc(e->bs);
    e->gdcap = e->ngroups; e->gd = fs_alloc(e->gdcap * e->dsz);
    if (!e->blk || !e->blk2 || !e->gd) { fs_err(d, "out of memory"); return -1; }
    if (RD(e, (gstart(e, 0) + 1) * e->bs, e->ngroups * e->dsz, e->gd)) return -1;
    for (u64 g = 0; g < e->ngroups; g++) {
        u8 *p = GD(e, g); u16 c = g16(p + 0x1E);
        gd_csum(e, g);
        if ((e->csum || e->gcsum) && g16(p + 0x1E) != c) { fs_err(d, "group descriptor %llu checksum is wrong - run e2fsck -f first", (unsigned long long)g); return -1; }
        if (BB(g) >= e->blocks || IB(g) >= e->blocks || IT(g) + e->itb > e->blocks) { fs_err(d, "damaged group descriptor %llu", (unsigned long long)g); return -1; }
    }
    if (!full) return 0;
    /* bitmaps: the whole fs in memory (1 bit per block / inode) */
    e->bbmbits = e->blocks;
    e->bbm = fs_alloc(e->blocks / 8 + 8); e->ibm = fs_alloc(e->ngroups * e->ipg / 8 + 8);
    e->dirs = fs_alloc(4 * e->ngroups + 4); e->iused = fs_alloc(4 * e->ngroups + 4);
    u8 *meta = fs_alloc(e->blocks / 8 + 8);
    if (!e->bbm || !e->ibm || !e->dirs || !e->iused || !meta) { fs_free(meta); fs_err(d, "out of memory"); return -1; }
    put_meta(e, meta, e->blocks, e->ngroups, e->gdtb, e->rgdt);
    if (e->fdb) bon(e->bbm, 0);
    for (u64 g = 0; g < e->ngroups; g++) {
        u64 st = gstart(e, g), n = gsize(e, e->blocks, g);
        fs_progress(d, "Reading bitmaps", g, e->ngroups);
        if (e->uninit && (FLAGS(g) & BG_BLOCK_UNINIT)) {
            for (u64 b = st; b < st + n; b++) if (bget(meta, b)) bon(e->bbm, b);
        } else {
            if (rblk(e, BB(g), e->blk)) { fs_free(meta); return -1; }
            for (u64 k = 0; k < n; k++) if (bget(e->blk, k)) bon(e->bbm, st + k);
        }
        if (n - popcount_range(e->bbm, st, n) != FREEB(g)) {
            fs_free(meta); fs_err(d, "group %llu's block bitmap doesn't match its free count - run e2fsck -f first", (unsigned long long)g); return -1;
        }
        e->dirs[g] = DIRS(g);
        e->iused[g] = e->uninit ? e->ipg - UNUSED(g) : e->ipg;
        if (e->uninit && (FLAGS(g) & BG_INODE_UNINIT)) { e->iused[g] = 0; if (FREEI(g) != e->ipg) { fs_free(meta); fs_err(d, "inconsistent group %llu - run e2fsck -f first", (unsigned long long)g); return -1; } continue; }
        if (rblk(e, IB(g), e->blk)) { fs_free(meta); return -1; }
        u64 used = 0;
        for (u64 k = 0; k < e->ipg; k++) if (bget(e->blk, k)) { bon(e->ibm, g * e->ipg + k); used++; if (k >= e->iused[g]) { fs_free(meta); fs_err(d, "group %llu uses inodes past its itable_unused mark - run e2fsck -f first", (unsigned long long)g); return -1; } }
        if (e->ipg - used != FREEI(g)) { fs_free(meta); fs_err(d, "group %llu's inode bitmap doesn't match its free count - run e2fsck -f first", (unsigned long long)g); return -1; }
    }
    fs_free(meta);
    /* the journal must be empty */
    u32 jino = g32(s + 0xE0);
    if ((e->compat & C_JOURNAL) && jino) {
        u8 *ji = fs_alloc(e->isz); VEC ex = { 0, 0, 0, sizeof(EXT) }, tr = { 0, 0, 0, 8 };
        int r = !ji || ird(e, jino, ji) || blockmap(e, jino, ji, &ex, &tr);
        if (!r && (!ex.n || rblk(e, VAT(ex, EXT, 0).pblk, e->blk))) r = 1;
        if (!r && (e->blk[0] != 0xC0 || e->blk[1] != 0x3B || e->blk[2] != 0x39 || e->blk[3] != 0x98)) { fs_err(d, "the journal is damaged - run e2fsck -f first"); r = 1; }
        else if (!r && (e->blk[0x1C] | e->blk[0x1D] | e->blk[0x1E] | e->blk[0x1F])) { fs_err(d, "the journal has unwritten transactions - mount and unmount it, or run e2fsck, first"); r = 1; }
        else if (r && !d->err[0]) fs_err(d, "can't read the journal");
        fs_free(ji); vfree(&ex); vfree(&tr);
        if (r) return -1;
    }
    return 0;
}

/* ---------------------------------------------------------------- allocation */
static int balloc(E4 *e, u64 limit, u32 want, u64 *start, u32 *got) {
    u64 lo = e->fdb ? 1 : 0;
    if (e->cursor < lo || e->cursor >= limit) e->cursor = lo;
    for (int pass = 0; pass < 2; pass++) {
        u64 b = pass ? lo : e->cursor, end = pass ? e->cursor : limit;
        while (b < end) {
            if (!(b & 7) && e->bbm[b >> 3] == 0xFF) { b += 8; continue; }
            if (bget(e->bbm, b)) { b++; continue; }
            u32 n = 0;
            while (n < want && b + n < limit && !bget(e->bbm, b + n)) { bon(e->bbm, b + n); n++; }
            *start = b; *got = n; e->cursor = b + n;
            return 0;
        }
    }
    fs_err(e->d, "out of space below the new end - choose a larger size");
    return -1;
}
static int balloc_contig(E4 *e, u64 limit, u32 want, u64 *start) {
    u64 b = e->fdb ? 1 : 0, run = 0;
    for (; b < limit; b++) {
        if (bget(e->bbm, b)) { run = 0; continue; }
        if (++run == want) { *start = b + 1 - want; for (u64 k = *start; k <= b; k++) bon(e->bbm, k); return 0; }
    }
    fs_err(e->d, "no room for an inode table below the new end - choose a larger size");
    return -1;
}
static int defer_free(E4 *e, u64 b) { if (vpush(&e->defer, &b)) { fs_err(e->d, "out of memory"); return -1; } return 0; }

/* ---------------------------------------------------------------- the resize inode */
static void list_backups_init(u32 *three, u32 *five, u32 *seven) { *three = 1; *five = 5; *seven = 7; }
static u64 next_backup(E4 *e, u32 *three, u32 *five, u32 *seven, u64 *plain) {
    if (!e->sparse) { return (*plain)++; }
    u32 *m = three; u32 mult = 3;
    if (*five < *m) { m = five; mult = 5; }
    if (*seven < *m) { m = seven; mult = 7; }
    u32 r = *m; *m *= mult;
    return r;
}
static int rebuild_resize_inode(E4 *e, u64 nb, u64 ng, u32 gdtb, u32 rgdt) {
    if (!e->rino) return 0;
    u8 *ri = fs_alloc(e->isz), *dind = fs_alloc(e->bs), *g = fs_alloc(e->bs);
    int r = -1;
    if (!ri || !dind || !g) { fs_err(e->d, "out of memory"); goto out; }
    if (ird(e, RESIZE_INO, ri)) goto out;
    u64 db = g32(ri + 0x28 + 13 * 4);
    if (!db || db >= nb) {
        if (db && db < e->blocks) { /* past the new end: just drop it */ }
        u32 got;
        if (balloc(e, nb, 1, &db, &got)) goto out;
    }
    u64 nblk = 1;
    for (u32 k = 0; k < rgdt; k++) {
        u64 gb = gstart(e, 0) + 1 + gdtb + k;
        p32(dind + 4 * ((gdtb + k) % e->apb), (u32)gb);
        fs_set(g, 0, e->bs); nblk++;
        u32 three, five, seven; u64 plain = 1, grp; u32 last = 0;
        list_backups_init(&three, &five, &seven);
        while ((grp = next_backup(e, &three, &five, &seven, &plain)) < ng) {
            p32(g + 4 * last++, (u32)(gb + grp * e->bpg)); nblk++;
        }
        if (wblk(e, gb, g)) goto out;
    }
    if (wblk(e, db, dind)) goto out;
    u16 extra = e->isz > 128 ? g16(ri + 0x80) : 0;
    u8 keep[16]; fs_cpy(keep, ri + 0x08, 12);               /* atime ctime mtime */
    u32 gen = g32(ri + 0x64);
    fs_set(ri, 0, e->isz);
    fs_cpy(ri + 0x08, keep, 12);
    p16(ri, S_IFREG | 0600); p16(ri + 0x1A, 1); p32(ri + 0x64, gen);
    p32(ri + 0x28 + 13 * 4, (u32)db);
    u64 sz = ((u64)e->apb * e->apb + e->apb + 12) * e->bs;
    p32(ri + 4, (u32)sz); p32(ri + 0x6C, (u32)(sz >> 32));
    setiblocks(e, ri, nblk * (e->bs / 512));
    if (e->isz > 128) p16(ri + 0x80, extra);
    if (iwr(e, RESIZE_INO, ri)) goto out;
    r = 0;
out:
    fs_free(ri); fs_free(dind); fs_free(g);
    return r;
}

/* ---------------------------------------------------------------- writing the new geometry */
static int write_geometry(E4 *e) {
    u64 ng = e->nng, nb = e->nb;
    u8 *b = e->blk;
    u64 fb = 0, fi = 0;
    for (u64 g = 0; g < ng; g++) {
        fs_progress(e->d, "Writing bitmaps", g, ng);
        u8 *p = GD(e, g); u64 st = gstart(e, g), n = gsize(e, nb, g);
        fs_set(b, 0, e->bs);
        for (u64 k = 0; k < n; k++) if (bget(e->bbm, st + k)) bon(b, k);
        for (u64 k = n; k < (u64)e->bs * 8; k++) bon(b, k);
        if (e->csum) { u32 c = crc32c(e->seed, b, e->bpg / 8); p16(p + 0x18, (u16)c); if (e->dsz >= 64) p16(p + 0x38, (u16)(c >> 16)); }
        if (wblk(e, BB(g), b)) return -1;
        u32 freeb = (u32)(n - popcount_range(e->bbm, st, n));
        s1(e, p, 0x0C, 0x2C, freeb); fb += freeb;
        u16 fl = FLAGS(g) & (u16)~BG_BLOCK_UNINIT;
        u64 used = popcount_range(e->ibm, g * e->ipg, e->ipg);
        if (e->uninit && (fl & BG_INODE_UNINIT) && !used && !e->iused[g]) {
            /* still never used: leave it uninitialised */
        } else {
            fl &= (u16)~BG_INODE_UNINIT;
            fs_set(b, 0, e->bs);
            for (u64 k = 0; k < e->ipg; k++) if (bget(e->ibm, g * e->ipg + k)) bon(b, k);
            for (u64 k = e->ipg; k < (u64)e->bs * 8; k++) bon(b, k);
            if (e->csum) { u32 c = crc32c(e->seed, b, e->ipg / 8); p16(p + 0x1A, (u16)c); if (e->dsz >= 64) p16(p + 0x3A, (u16)(c >> 16)); }
            if (wblk(e, IB(g), b)) return -1;
        }
        p16(p + 0x12, fl);
        s1(e, p, 0x0E, 0x2E, (u32)(e->ipg - used)); fi += e->ipg - used;
        s1(e, p, 0x10, 0x30, e->dirs[g]);
        if (e->uninit) s1(e, p, 0x1C, 0x32, e->ipg - e->iused[g]);
        gd_csum(e, g);
    }
    /* descriptors, primary and backups */
    u64 gbytes = (u64)e->ngdtb * e->bs;
    u8 *gdt = fs_alloc(gbytes); if (!gdt) { fs_err(e->d, "out of memory"); return -1; }
    fs_cpy(gdt, e->gd, ng * e->dsz);
    for (u64 g = 0; g < ng; g++) if (has_super(e, g)) {
        fs_progress(e->d, "Writing group descriptors", g, ng);
        if (WR(e, (gstart(e, g) + 1) * e->bs, gbytes, gdt)) { fs_free(gdt); return -1; }
    }
    fs_free(gdt);
    /* superblock */
    u8 *s = e->sb;
    u64 r = g32(s + 8) | (e->b64 ? (u64)g32(s + 0x154) << 32 : 0);
    if (nb != e->blocks) {                               /* keep the reserved share (parts per million) */
        u64 ppm = r < (1ull << 44) ? r * 1000000 / e->blocks : r / (e->blocks / 1000000 + 1);
        r = nb / 1000000 * ppm + (nb % 1000000) * ppm / 1000000;
    }
    p32(s + 4, (u32)nb); p32(s + 8, (u32)r); p32(s + 0xC, (u32)fb); p32(s + 0x10, (u32)fi);
    p32(s, (u32)(ng * e->ipg));
    if (e->b64) { p32(s + 0x150, (u32)(nb >> 32)); p32(s + 0x154, (u32)(r >> 32)); p32(s + 0x158, (u32)(fb >> 32)); }
    else if (nb >> 32) { fs_err(e->d, "more than 2^32 blocks needs the 64bit feature"); return -1; }
    if (e->rino) p16(s + 0xCE, (u16)e->nrgdt);
    p32(s + 0x248, 0);                                   /* s_overhead_clusters: let the kernel work it out */
    for (u64 g = 0; g < ng; g++) if (has_super(e, g)) {
        u8 copy[1024]; fs_cpy(copy, s, 1024); p16(copy + 0x5A, (u16)g); sb_csum(e, copy);
        u64 off = g ? gstart(e, g) * e->bs : 1024;
        if (WR(e, off, 1024, copy)) return -1;
    }
    return 0;
}

static void new_geometry(E4 *e, u64 nb) {
    e->nb = nb; e->nng = divup(nb - e->fdb, e->bpg);
    e->ngdtb = (u32)divup(e->nng * e->dsz, e->bs);
}
/* blocks a group needs for itself (super/GDT backup + its own bitmaps and inode table) */
static u64 group_overhead(E4 *e, u64 g, u32 gdtb, u32 rgdt) { return (has_super(e, g) ? 1 + gdtb + rgdt : 0) + 2 + e->itb; }
/* trim a last group too small to hold its metadata plus a little data */
static u64 fit_blocks(E4 *e, u64 nb) {
    for (;;) {
        u64 ng = divup(nb - e->fdb, e->bpg), last = ng - 1, rem = nb - gstart(e, last);
        u32 gdtb = (u32)divup(ng * e->dsz, e->bs);
        u32 rg = e->rino ? (u32)((e->gdtb + e->rgdt > gdtb) ? e->gdtb + e->rgdt - gdtb : 0) : 0;
        if (rg > e->apb) rg = e->apb;
        if (rem >= group_overhead(e, last, gdtb, rg) + 50 || ng == 1) return nb;
        nb = gstart(e, last);
    }
}

/* ---------------------------------------------------------------- grow */
static int e4_grow(E4 *e, u64 nb) {
    nb = fit_blocks(e, nb);
    if (nb <= e->blocks) return 0;
    new_geometry(e, nb);
    if (e->ngdtb > e->gdtb + e->rgdt) { fs_err(e->d, "not enough reserved GDT blocks to grow this far (an offline resize2fs can)"); return -1; }
    if (!e->b64 && nb > 0xFFFFFFFFull) { fs_err(e->d, "without the 64bit feature ext4 can't be larger than 2^32 blocks"); return -1; }
    e->nrgdt = e->rino ? e->rgdt - (e->ngdtb - e->gdtb) : 0;
    /* bigger tables */
    u8 *gd = fs_alloc(e->nng * e->dsz), *bbm = fs_alloc(nb / 8 + 8), *ibm = fs_alloc(e->nng * e->ipg / 8 + 8);
    u32 *dirs = fs_alloc(4 * e->nng + 4), *iused = fs_alloc(4 * e->nng + 4);
    if (!gd || !bbm || !ibm || !dirs || !iused) { fs_free(gd); fs_free(bbm); fs_free(ibm); fs_free(dirs); fs_free(iused); fs_err(e->d, "out of memory"); return -1; }
    fs_cpy(gd, e->gd, e->ngroups * e->dsz); fs_cpy(bbm, e->bbm, e->blocks / 8 + 1); fs_cpy(ibm, e->ibm, e->ngroups * e->ipg / 8 + 1);
    fs_cpy(dirs, e->dirs, 4 * e->ngroups); fs_cpy(iused, e->iused, 4 * e->ngroups);
    for (u64 b = e->blocks; b < (e->blocks | 7) + 1 && b < nb; b++) boff(bbm, b);   /* bits past the old end */
    fs_free(e->gd); fs_free(e->bbm); fs_free(e->ibm); fs_free(e->dirs); fs_free(e->iused);
    e->gd = gd; e->bbm = bbm; e->ibm = ibm; e->dirs = dirs; e->iused = iused;
    /* the new groups: bitmaps and inode table inside the group */
    for (u64 g = e->ngroups; g < e->nng; g++) {
        fs_progress(e->d, "Adding groups", g - e->ngroups, e->nng - e->ngroups);
        u64 st = gstart(e, g), off = has_super(e, g) ? 1 + e->ngdtb + e->nrgdt : 0;
        u8 *p = GD(e, g); fs_set(p, 0, e->dsz);
        s2(e, p, 0x00, 0x20, st + off); s2(e, p, 0x04, 0x24, st + off + 1); s2(e, p, 0x08, 0x28, st + off + 2);
        for (u64 b = st; b < st + off + 2 + e->itb; b++) bon(e->bbm, b);
        p16(p + 0x12, e->uninit ? BG_INODE_UNINIT : 0);
        e->iused[g] = 0; e->dirs[g] = 0;
        if (!e->uninit && fs_zero(e->d, (st + off + 2) * e->bs, (u64)e->itb * e->bs)) return -1;
        if (!e->uninit || e->csum) {   /* a valid (empty) inode bitmap */
            fs_set(e->blk, 0, e->bs);
            for (u64 k = e->ipg; k < (u64)e->bs * 8; k++) bon(e->blk, k);
            if (e->csum) { u32 c = crc32c(e->seed, e->blk, e->ipg / 8); p16(p + 0x1A, (u16)c); if (e->dsz >= 64) p16(p + 0x3A, (u16)(c >> 16)); }
            if (wblk(e, st + off + 1, e->blk)) return -1;
        }
    }
    if (rebuild_resize_inode(e, nb, e->nng, e->ngdtb, e->nrgdt)) return -1;
    return write_geometry(e);
}

/* ---------------------------------------------------------------- shrink */
typedef struct { u32 from, to; } IMAP;
typedef struct { u64 from, to; } BMAP;

typedef struct {
    E4 *e;
    VEC imap;       /* IMAP, sorted by from */
    VEC amap;       /* BMAP: moved xattr blocks */
    VEC pend;       /* pending inode writes: u64 ino + isz bytes */
    VEC dirs;       /* directories (new numbers), u64 */
    u64 jino_new;
    u8 *newslot;    /* inode slots claimed for renumbered inodes (bit ino - 1) */
} SH;

static u32 imap_get(SH *h, u32 ino) {
    IMAP *m = h->imap.p; u64 lo = 0, hi = h->imap.n;
    while (lo < hi) { u64 mid = (lo + hi) / 2; if (m[mid].from == ino) return m[mid].to; if (m[mid].from < ino) lo = mid + 1; else hi = mid; }
    return ino;
}

/* a free inode slot in the kept groups */
static int ialloc(E4 *e, int dir, u32 *out) {
    for (u64 g = 0; g < e->nng; g++) {
        u64 base = g * e->ipg;
        if (FREEI(g) == 0 && !(FLAGS(g) & BG_INODE_UNINIT)) { /* counts are refreshed at the end; check bits */ }
        for (u64 k = 0; k < e->ipg; k++) {
            u64 ino = base + k + 1;
            if (ino < e->first_ino || bget(e->ibm, base + k)) continue;
            bon(e->ibm, base + k);
            if (e->uninit && k >= e->iused[g]) {
                /* the range in use grows: make the slots up to here valid (empty) inodes */
                if (!(FLAGS(g) & BG_ITABLE_ZEROED) || (FLAGS(g) & BG_INODE_UNINIT)) {
                    u64 from = IT(g) * e->bs + (u64)e->iused[g] * e->isz, len = (k + 1 - e->iused[g]) * (u64)e->isz;
                    if (fs_zero(e->d, from, len)) return -1;
                }
                e->iused[g] = (u32)(k + 1);
            }
            if (dir) e->dirs[g]++;
            *out = (u32)ino;
            return 0;
        }
    }
    fs_err(e->d, "not enough free inodes in the groups that stay - choose a larger size");
    return -1;
}

static int pend_add(SH *h, u64 ino, const u8 *i) {
    E4 *e = h->e;
    u8 *rec = fs_alloc(8 + e->isz); if (!rec) { fs_err(e->d, "out of memory"); return -1; }
    p64(rec, ino); fs_cpy(rec + 8, i, e->isz);
    int r = vpush(&h->pend, rec); fs_free(rec);
    if (r) fs_err(e->d, "out of memory");
    return r;
}

/* copy extents that lie at or past the new end into free blocks below it */
static int move_data(E4 *e, VEC *in, VEC *out, int *changed) {
    u64 nb = e->nb;
    for (u64 k = 0; k < in->n; k++) {
        EXT x = VAT(*in, EXT, k);
        if (x.pblk + x.len <= nb) { if (vpush(out, &x)) goto oom; continue; }
        *changed = 1;
        if (x.pblk < nb) { EXT a = x; a.len = (u32)(nb - x.pblk); if (vpush(out, &a)) goto oom; x.lblk += a.len; x.pblk += a.len; x.len -= a.len; }
        while (x.len) {
            u64 dst; u32 got;
            if (balloc(e, nb, x.len, &dst, &got)) return -1;
            if (!x.un && fs_copy(e->d, x.pblk * e->bs, dst * e->bs, (u64)got * e->bs)) return -1;
            EXT y = { x.lblk, got, dst, x.un };
            if (vpush(out, &y)) goto oom;
            x.lblk += got; x.pblk += got; x.len -= got;
        }
    }
    return 0;
oom: fs_err(e->d, "out of memory"); return -1;
}

/* write a fresh extent tree for `x` (n extents, sorted) into inode i; returns the number of tree blocks */
static int build_tree(E4 *e, u64 ino, u8 *i, VEC *xv, u64 *ntree) {
    /* merge neighbours first */
    EXT *x = xv->p; u64 n = 0;
    for (u64 k = 0; k < xv->n; k++) {
        if (n && x[n - 1].un == x[k].un && x[n - 1].lblk + x[n - 1].len == x[k].lblk && x[n - 1].pblk + x[n - 1].len == x[k].pblk &&
            x[n - 1].len + x[k].len <= (x[k].un ? 32767u : 32768u)) { x[n - 1].len += x[k].len; continue; }
        x[n++] = x[k];
    }
    xv->n = n;
    u8 *root = i + 0x28;
    u32 gen = g32(root + 8);
    fs_set(root, 0, 60);
    u32 cap = (e->bs - 12) / 12;
    *ntree = 0;
    /* level 0: entries are the extents; each level packs `cap` entries per block until 4 fit in the inode */
    u64 cnt = n; u32 depth = 0;
    u64 *first = fs_alloc(8 * (n + 1)), *where = fs_alloc(8 * (n + 1));
    if (!first || !where) { fs_free(first); fs_free(where); fs_err(e->d, "out of memory"); return -1; }
    for (u64 k = 0; k < n; k++) first[k] = x[k].lblk;
    u8 *b = e->blk2;
    while (cnt > 4) {
        u64 nodes = divup(cnt, cap);
        for (u64 j = 0; j < nodes; j++) {
            u64 a = j * cap, m = cnt - a < cap ? cnt - a : cap, blkno; u32 got;
            if (balloc(e, e->nb, 1, &blkno, &got)) { fs_free(first); fs_free(where); return -1; }
            fs_set(b, 0, e->bs);
            p16(b, EXT_MAGIC); p16(b + 2, (u16)m); p16(b + 4, (u16)cap); p16(b + 6, (u16)depth);
            for (u64 q = 0; q < m; q++) {
                u8 *t = b + 12 + 12 * q;
                if (!depth) { EXT *y = &x[a + q]; p32(t, y->lblk); p16(t + 4, (u16)(y->len + (y->un ? 32768 : 0))); p16(t + 6, (u16)(y->pblk >> 32)); p32(t + 8, (u32)y->pblk); }
                else { p32(t, (u32)first[a + q]); p32(t + 4, (u32)where[a + q]); p16(t + 8, (u16)(where[a + q] >> 32)); }
            }
            if (e->csum) p32(b + 12 + 12 * cap, crc32c(iseed(e, ino, i), b, 12 + 12 * cap));
            if (wblk(e, blkno, b)) { fs_free(first); fs_free(where); return -1; }
            first[j] = first[a]; where[j] = blkno; (*ntree)++;
        }
        cnt = nodes; depth++;
    }
    p16(root, EXT_MAGIC); p16(root + 2, (u16)cnt); p16(root + 4, 4); p16(root + 6, (u16)depth); p32(root + 8, gen);
    for (u64 q = 0; q < cnt; q++) {
        u8 *t = root + 12 + 12 * q;
        if (!depth) { EXT *y = &x[q]; p32(t, y->lblk); p16(t + 4, (u16)(y->len + (y->un ? 32768 : 0))); p16(t + 6, (u16)(y->pblk >> 32)); p32(t + 8, (u32)y->pblk); }
        else { p32(t, (u32)first[q]); p32(t + 4, (u32)where[q]); p16(t + 8, (u16)(where[q] >> 32)); }
    }
    fs_free(first); fs_free(where);
    return 0;
}

/* indirect maps: move what lies past the new end, rewriting pointers in place */
static int ind_move(E4 *e, u32 *ptr, int lvl, int *changed) {
    u64 old = *ptr, nb = e->nb;
    if (!old) return 0;
    if (!lvl) {
        if (old < nb) return 0;
        u64 dst; u32 got;
        if (balloc(e, nb, 1, &dst, &got) || fs_copy(e->d, old * e->bs, dst * e->bs, e->bs)) return -1;
        *ptr = (u32)dst; *changed = 1;
        return 0;
    }
    u8 *buf = fs_alloc(e->bs); if (!buf) { fs_err(e->d, "out of memory"); return -1; }
    int r = rblk(e, old, buf), dirty = 0;
    for (u32 k = 0; !r && k < e->apb; k++) {
        u32 v = g32(buf + 4 * k), w = v;
        if (v) r = ind_move(e, &w, lvl - 1, &dirty);
        if (w != v) p32(buf + 4 * k, w);
    }
    if (!r) {
        if (old >= nb) {
            u64 dst; u32 got;
            r = balloc(e, nb, 1, &dst, &got); if (!r) r = wblk(e, dst, buf);
            if (!r) { *ptr = (u32)dst; *changed = 1; }
        } else if (dirty) r = wblk(e, old, buf);
    }
    fs_free(buf);
    return r;
}

static int xattr_move(SH *h, u8 *i, int *changed) {
    E4 *e = h->e; u64 a = iacl(e, i);
    if (!a || a < e->nb) return 0;
    for (u64 k = 0; k < h->amap.n; k++) if (VAT(h->amap, BMAP, k).from == a) { setacl(e, i, VAT(h->amap, BMAP, k).to); *changed = 1; return 0; }
    u64 dst; u32 got;
    if (balloc(e, e->nb, 1, &dst, &got) || rblk(e, a, e->blk2)) return -1;
    if (e->csum) { u8 le[8]; p64(le, dst); p32(e->blk2 + 0x10, 0); p32(e->blk2 + 0x10, crc32c(crc32c(e->seed, le, 8), e->blk2, e->bs)); }
    if (wblk(e, dst, e->blk2)) return -1;
    BMAP m = { a, dst }; if (vpush(&h->amap, &m)) { fs_err(e->d, "out of memory"); return -1; }
    setacl(e, i, dst); *changed = 1;
    return 0;
}

/* one in-use inode: new number, moved blocks, maybe a new extent tree */
static int sh_inode(SH *h, u64 ino, u8 *i) {
    E4 *e = h->e;
    if (bget(h->newslot, ino - 1)) return 0;          /* a slot just claimed; its inode is written at the end */
    if (ino == 1) { if (iblocks(e, i)) { fs_err(e->d, "the bad-blocks inode is not empty - not supported"); return -1; } return 0; }
    if (ino == RESIZE_INO) return 0;
    if (ino >= e->first_ino && !g16(i + 0x1A)) { fs_err(e->d, "inode %llu is in use but has no links - run e2fsck -f first", (unsigned long long)ino); return -1; }
    u32 nino = imap_get(h, (u32)ino);
    int changed = nino != ino;
    int t = maptype(e, ino, i);
    if (t == 1) {
        VEC ex = { 0, 0, 0, sizeof(EXT) }, tr = { 0, 0, 0, 8 }, nx = { 0, 0, 0, sizeof(EXT) };
        int r = ext_collect(e, i + 0x28, g16(i + 0x28 + 6), 1, &ex, &tr, 0), moved = 0, treepast = 0;
        for (u64 k = 0; !r && k < tr.n; k++) if (VAT(tr, u64, k) >= e->nb) treepast = 1;
        if (!r) r = move_data(e, &ex, &nx, &moved);
        if (!r && (moved || treepast || (changed && e->csum && tr.n))) {
            u64 nt;
            r = build_tree(e, nino, i, &nx, &nt);
            for (u64 k = 0; !r && k < tr.n; k++) if (VAT(tr, u64, k) < e->nb) r = defer_free(e, VAT(tr, u64, k));
            if (!r) setiblocks(e, i, iblocks(e, i) + (nt - tr.n) * blk512(e, i));     /* wraps correctly when fewer */
            changed = 1;
        }
        vfree(&ex); vfree(&tr); vfree(&nx);
        if (r) return r;
    } else if (t == 2) {
        for (int k = 0; k < 15; k++) {
            u32 v = g32(i + 0x28 + 4 * k), w = v;
            if (ind_move(e, &w, k < 12 ? 0 : k - 11, &changed)) return -1;
            if (w != v) p32(i + 0x28 + 4 * k, w);
        }
    }
    if (xattr_move(h, i, &changed)) return -1;
    if (ino == JOURNAL_INO && changed) h->jino_new = 1;
    if ((imode(i) & S_IFMT) == S_IFDIR) { u64 n = nino; if (vpush(&h->dirs, &n)) { fs_err(e->d, "out of memory"); return -1; } }
    return changed ? pend_add(h, nino, i) : 0;
}

/* walk the inodes of groups [g0, g1) that are in use */
typedef int (*INOCB)(SH *h, u64 ino, u8 *i);
static int each_inode(SH *h, u64 g0, u64 g1, INOCB cb, const char *what) {
    E4 *e = h->e;
    u64 chunk = (u64)e->isz * 512;
    u8 *buf = fs_alloc(chunk); if (!buf) { fs_err(e->d, "out of memory"); return -1; }
    int r = 0;
    for (u64 g = g0; g < g1 && !r; g++) {
        fs_progress(e->d, what, g - g0, g1 - g0);
        u64 n = e->iused[g];
        for (u64 k0 = 0; k0 < n && !r; k0 += 512) {
            u64 m = n - k0 < 512 ? n - k0 : 512, any = 0;
            for (u64 k = k0; k < k0 + m; k++) if (bget(e->ibm, g * e->ipg + k)) { any = 1; break; }
            if (!any) continue;
            if ((r = RD(e, IT(g) * e->bs + k0 * e->isz, m * e->isz, buf))) break;
            for (u64 k = k0; k < k0 + m && !r; k++)
                if (bget(e->ibm, g * e->ipg + k)) r = cb(h, g * e->ipg + k + 1, buf + (k - k0) * e->isz);
        }
    }
    fs_free(buf);
    return r;
}

static int cb_renumber(SH *h, u64 ino, u8 *i) {
    IMAP m; m.from = (u32)ino;
    if (ialloc(h->e, (imode(i) & S_IFMT) == S_IFDIR, &m.to)) return -1;
    bon(h->newslot, m.to - 1);
    return vpush(&h->imap, &m) ? (fs_err(h->e->d, "out of memory"), -1) : 0;
}

/* directory blocks: renumber entries, refresh checksums */
static int dir_fix(SH *h, u64 dino) {
    E4 *e = h->e;
    u8 *i = fs_alloc(e->isz); VEC ex = { 0, 0, 0, sizeof(EXT) }, tr = { 0, 0, 0, 8 };
    int r = -1;
    if (!i || ird(e, dino, i) || blockmap(e, dino, i, &ex, &tr)) goto out;
    int renamed = bget(h->newslot, dino - 1);
    u32 seed = iseed(e, dino, i);
    u8 *b = e->blk2;
    for (u64 k = 0; k < ex.n; k++) {
        EXT x = VAT(ex, EXT, k);
        for (u32 q = 0; q < x.len; q++) {
            if (rblk(e, x.pblk + q, b)) goto out;
            int dirty = renamed && e->csum;
            for (u32 off = 0; off < e->bs;) {
                u32 in = g32(b + off), rl = g16(b + off + 4);
                if (rl < 8 || off + rl > e->bs || (rl & 3)) { fs_err(e->d, "damaged directory (inode %llu) - run e2fsck -f first", (unsigned long long)dino); goto out; }
                if (in) { u32 n = imap_get(h, in); if (n != in) { p32(b + off, n); dirty = 1; } }
                off += rl;
            }
            if (dirty && e->csum) {
                /* an htree index block (the root, or a node: a fake dirent spanning the block) has a dx_tail; the kernel
                   can leave an old leaf trailer in a root's reserved bytes, so check for the index first */
                int dxroot = (ifl(i) & FL_INDEX) && x.lblk + q == 0, dxnode = (ifl(i) & FL_INDEX) && !g32(b) && g16(b + 4) == e->bs;
                u8 *t = b + e->bs - 12;
                if (dxroot || dxnode) {
                    u32 co = dxroot ? 24 + b[24 + 5] : 8;
                    u32 limit = g16(b + co), count = g16(b + co + 2), to = co + limit * 8;
                    if (to + 8 > e->bs || count > limit) { fs_err(e->d, "damaged directory index - run e2fsck -f first"); goto out; }
                    u8 z[4] = { 0, 0, 0, 0 };
                    u32 c = crc32c(seed, b, co + count * 8); c = crc32c(c, b + to, 4); c = crc32c(c, z, 4);
                    p32(b + to + 4, c);
                } else if (!g32(t) && g16(t + 4) == 12 && t[6] == 0 && t[7] == 0xDE) {
                    p32(t + 8, crc32c(seed, b, e->bs - 12));
                } else { fs_err(e->d, "directory block without a checksum tail - run e2fsck -f first"); goto out; }
            }
            if (dirty && wblk(e, x.pblk + q, b)) goto out;
        }
    }
    r = 0;
out:
    fs_free(i); vfree(&ex); vfree(&tr);
    return r;
}

static int e4_shrink(E4 *e, u64 nb) {
    nb = fit_blocks(e, nb);
    if (nb >= e->blocks) return 0;
    new_geometry(e, nb);
    u32 freed_gdt = e->gdtb - e->ngdtb;
    e->nrgdt = e->rino ? e->rgdt + freed_gdt : 0;
    if (e->nrgdt > e->apb) e->nrgdt = e->apb;
    SH h; fs_set(&h, 0, sizeof(h)); h.e = e;
    h.imap.sz = sizeof(IMAP); h.amap.sz = sizeof(BMAP); h.pend.sz = 8 + e->isz; h.dirs.sz = 8;
    int r = -1;
    h.newslot = fs_alloc(e->ngroups * e->ipg / 8 + 8);
    if (!h.newslot) { fs_err(e->d, "out of memory"); return -1; }
    /* blocks that become free once nothing points at them any more */
    for (u64 g = 0; g < e->nng; g++) if (has_super(e, g))
        for (u64 b = gstart(e, g) + 1 + e->ngdtb + e->nrgdt; b < gstart(e, g) + 1 + e->gdtb + e->rgdt; b++) if (defer_free(e, b)) goto out;
    for (u64 g = e->nng; g < e->ngroups; g++) {
        if (BB(g) < nb && defer_free(e, BB(g))) goto out;
        if (IB(g) < nb && defer_free(e, IB(g))) goto out;
        for (u64 b = IT(g); b < IT(g) + e->itb; b++) if (b < nb && defer_free(e, b)) goto out;
    }
    /* metadata of groups that stay but lies past the new end */
    for (u64 g = 0; g < e->nng; g++) {
        u8 *p = GD(e, g); u64 nbk; u32 got;
        if (BB(g) >= nb) { if (balloc(e, nb, 1, &nbk, &got)) goto out; s2(e, p, 0x00, 0x20, nbk); }   /* rewritten at the end */
        if (IB(g) >= nb) { if (balloc(e, nb, 1, &nbk, &got) || fs_copy(e->d, IB(g) * e->bs, nbk * e->bs, e->bs)) goto out; s2(e, p, 0x04, 0x24, nbk); }
        if (IT(g) + e->itb > nb) {
            if (balloc_contig(e, nb, e->itb, &nbk) || fs_copy(e->d, IT(g) * e->bs, nbk * e->bs, (u64)e->itb * e->bs)) goto out;
            s2(e, p, 0x08, 0x28, nbk);
        }
    }
    /* inodes in the groups that go get new numbers */
    if (each_inode(&h, e->nng, e->ngroups, cb_renumber, "Renumbering inodes")) goto out;
    /* every inode: move what lies past the new end */
    if (each_inode(&h, 0, e->ngroups, sh_inode, "Moving data")) goto out;
    /* the resize inode, before deferred frees so it can't take a block still in use */
    for (u64 k = 0; k < e->defer.n; k++) boff(e->bbm, VAT(e->defer, u64, k));
    for (u64 b = nb; b < e->blocks; b++) boff(e->bbm, b);
    if (rebuild_resize_inode(e, nb, e->nng, e->ngdtb, e->nrgdt)) goto out;
    /* ---- commit: inode tables, directories, bitmaps, descriptors, superblocks ---- */
    for (u64 k = 0; k < h.pend.n; k++) {
        u8 *rec = (u8 *)h.pend.p + k * h.pend.sz;
        fs_progress(e->d, "Writing inodes", k, h.pend.n);
        if (iwr(e, g64(rec), rec + 8)) goto out;
    }
    if (h.imap.n) for (u64 k = 0; k < h.dirs.n; k++) {
        fs_progress(e->d, "Updating directories", k, h.dirs.n);
        if (dir_fix(&h, VAT(h.dirs, u64, k))) goto out;
    }
    /* superblock fields that name inodes or mirror the journal's map */
    static const u32 inofields[] = { 0x240, 0x244, 0x268, 0x26C, 0x280, 0xE0 };
    for (unsigned k = 0; k < sizeof(inofields) / 4; k++) { u32 v = g32(e->sb + inofields[k]); if (v) p32(e->sb + inofields[k], imap_get(&h, v)); }
    if (h.jino_new && (e->compat & C_JOURNAL)) {
        u8 *ji = fs_alloc(e->isz); if (!ji || ird(e, g32(e->sb + 0xE0), ji)) { fs_free(ji); goto out; }
        fs_cpy(e->sb + 0x10C, ji + 0x28, 60); p32(e->sb + 0x10C + 60, g32(ji + 0x6C)); p32(e->sb + 0x10C + 64, g32(ji + 4));
        e->sb[0xFD] = 1;
        fs_free(ji);
    }
    /* inode bitmap: drop the groups that go */
    r = write_geometry(e);
out:
    vfree(&h.imap); vfree(&h.amap); vfree(&h.pend); vfree(&h.dirs); fs_free(h.newslot);
    return r;
}

/* ---------------------------------------------------------------- public */
int ext4_probe(FSDEV *d, FSRESIZE_INFO *inf) {
    E4 st, *e = &st;
    fs_set(inf, 0, sizeof(*inf));
    if (e4_load(e, d, 1)) { for (int i = 0; i < 159 && d->err[i]; i++) inf->why[i] = d->err[i]; e4_free(e); return -1; }
    inf->ok = 1;
    inf->fs_bytes = e->blocks * e->bs;
    /* maximum: as many groups as the GDT plus its reserve can describe */
    u64 maxg = (u64)(e->gdtb + e->rgdt) * (e->bs / e->dsz), maxb = e->fdb + maxg * e->bpg;
    if (!e->b64 && maxb > 0xFFFFFFFFull) maxb = 0xFFFFFFFFull;
    inf->max_bytes = maxb * e->bs;
    /* minimum: data blocks (everything that isn't group metadata) + metadata of the smaller layout + slack */
    u8 *meta = fs_alloc(e->blocks / 8 + 8);
    if (!meta) { inf->min_bytes = inf->fs_bytes; e4_free(e); return 0; }
    put_meta(e, meta, e->blocks, e->ngroups, e->gdtb, e->rgdt);
    u64 metan = popcount_range(meta, 0, e->blocks), freeb = 0;
    for (u64 g = 0; g < e->ngroups; g++) freeb += FREEB(g);
    fs_free(meta);
    u64 data = e->blocks - freeb - metan, usedi = 0;
    for (u64 g = 0; g < e->ngroups; g++) usedi += e->ipg - FREEI(g);
    u64 slack = data / 50 + 256 + (e->rino ? 1 : 0);
    u64 best = e->blocks;
    for (u64 ng = divup(usedi + 16, e->ipg); ng <= e->ngroups; ng++) {
        if (!ng) continue;
        u32 gdtb = (u32)divup(ng * e->dsz, e->bs), rg = e->rino ? e->rgdt + (e->gdtb > gdtb ? e->gdtb - gdtb : 0) : 0;
        if (rg > e->apb) rg = e->apb;
        u64 m = e->fdb;
        for (u64 g = 0; g < ng; g++) m += group_overhead(e, g, gdtb, rg);
        for (u64 g = ng; g < e->ngroups; g++) {   /* metadata of dropped groups living in kept ones can't be reused at once */
            if (BB(g) < e->fdb + ng * e->bpg) m++;
            if (IB(g) < e->fdb + ng * e->bpg) m++;
            if (IT(g) < e->fdb + ng * e->bpg) m += e->itb;
        }
        u64 need = m + data + slack;
        if (need <= e->fdb + ng * e->bpg) {
            u64 lastmin = gstart(e, ng - 1) + group_overhead(e, ng - 1, gdtb, rg) + 50;
            best = need > lastmin ? need : lastmin;
            break;
        }
    }
    if (best > e->blocks) best = e->blocks;
    inf->min_bytes = best * e->bs;
    e4_free(e);
    return 0;
}

int ext4_resize(FSDEV *d, u64 new_bytes) {
    E4 st, *e = &st;
    int r = e4_load(e, d, 1);
    if (!r) {
        u64 nb = new_bytes / e->bs;
        if (nb * e->bs > d->size) { fs_err(d, "the new size is larger than the partition"); r = -1; }
        else if (nb > e->blocks) r = e4_grow(e, nb);
        else if (nb < e->blocks) r = e4_shrink(e, nb);
    }
    e4_free(e);
    return r;
}
