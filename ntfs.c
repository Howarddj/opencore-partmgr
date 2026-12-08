/*
 * ntfs.c - offline NTFS grow and shrink, for PartMgr.
 *
 * Written from the on-disk format, not from ntfs-3g, so PartMgr stays MIT. What it does on a grow:
 *   - refuses volumes Windows has not shut down cleanly: marked dirty, hibernated (hiberfil.sys), or left with
 *     cached metadata by Fast Startup ($LogFile restart page 2.0) or an unclean $LogFile; and BitLocker
 *   - extends $Bitmap (new clusters for it if needed; bits past the end of the volume stay set, as Windows keeps them)
 *   - extends the sparse $BadClus:$Bad stream to the new volume size
 *   - writes the new size into the boot sector and its backup in the last sector of the partition
 *   - marks the volume dirty, so Windows checks it once on its next start (as ntfsresize does)
 * And on a shrink:
 *   - checks first that $Bitmap matches every runlist exactly (else: chkdsk first) - nothing is written before that
 *   - moves every run past the new end into free space below it (data copied first, then its record rewritten),
 *     including the MFT itself (not its first extent), $MFTMirr (kept in one piece; the boot sector follows it),
 *     $LogFile, attribute lists and extension records; refuses bad clusters in the part that goes
 *   - shortens $Bitmap and $BadClus:$Bad, then writes the boot sector and its backup at the new end
 */
#include "fs.h"

#define NOLCN ((u64)-1)
typedef struct { u64 vcn, lcn, len; } RUN;
typedef struct { RUN *r; u32 n, cap; } RL;

typedef struct {
    FSDEV *d;
    u8 boot[4096];
    u32 bps, spc, csize, recsize;
    u64 tsec, nclus, mftlcn, mirrlcn;
    RL mft;                 /* runlist of $MFT:$DATA */
    u64 mftbytes;
    u32 mirrecs;            /* records kept in $MFTMirr */
} NT;

static u32 strlen_(const char *s) { u32 n = 0; while (s[n]) n++; return n; }
static void rl_free(RL *l) { fs_free(l->r); l->r = 0; l->n = l->cap = 0; }
static int rl_add(RL *l, u64 vcn, u64 lcn, u64 len) {
    if (l->n && l->r[l->n - 1].vcn + l->r[l->n - 1].len == vcn &&
        ((lcn == NOLCN && l->r[l->n - 1].lcn == NOLCN) || (lcn != NOLCN && l->r[l->n - 1].lcn != NOLCN && l->r[l->n - 1].lcn + l->r[l->n - 1].len == lcn))) {
        l->r[l->n - 1].len += len; return 0;
    }
    if (l->n == l->cap) {
        u32 nc = l->cap ? l->cap * 2 : 16; RUN *n = fs_alloc((u64)nc * sizeof(RUN)); if (!n) return -1;
        if (l->r) { fs_cpy(n, l->r, (u64)l->n * sizeof(RUN)); fs_free(l->r); }
        l->r = n; l->cap = nc;
    }
    l->r[l->n].vcn = vcn; l->r[l->n].lcn = lcn; l->r[l->n].len = len; l->n++;
    return 0;
}

/* ---------------------------------------------------------------- records and attributes */
static int fixup(u8 *b, u32 size) {           /* undo the update sequence array after reading */
    u16 ofs = g16(b + 4), cnt = g16(b + 6);
    if (ofs + 2u * cnt > size || cnt != size / 512 + 1) return -1;
    u16 usn = g16(b + ofs);
    for (u32 i = 1; i < cnt; i++) {
        u8 *p = b + i * 512 - 2;
        if (g16(p) != usn) return -1;
        p16(p, g16(b + ofs + 2 * i));
    }
    return 0;
}
static void unfix(u8 *b, u32 size) {           /* apply it again (with a new sequence number) before writing */
    u16 ofs = g16(b + 4), cnt = g16(b + 6);
    u16 usn = (u16)(g16(b + ofs) + 1); if (!usn || usn == 0xFFFF) usn = 1;
    p16(b + ofs, usn);
    for (u32 i = 1; i < cnt && i * 512 <= size; i++) {
        u8 *p = b + i * 512 - 2;
        p16(b + ofs + 2 * i, g16(p)); p16(p, usn);
    }
}

static int decode_runs(const u8 *a, u32 alen, RL *l) {
    u64 vcn = g64(a + 0x10), lcn = 0; u32 at = g16(a + 0x20);
    while (at < alen && a[at]) {
        u32 nl = a[at] & 15, no = a[at] >> 4;
        if (!nl || nl > 8 || no > 8 || at + 1 + nl + no > alen) return -1;
        u64 len = 0; for (u32 i = 0; i < nl; i++) len |= (u64)a[at + 1 + i] << (8 * i);
        if (!len || (s64)len < 0) return -1;
        if (no) {
            s64 dl = 0; for (u32 i = 0; i < no; i++) dl |= (s64)((u64)a[at + 1 + nl + i] << (8 * i));
            if (a[at + nl + no] & 0x80) for (u32 i = no; i < 8; i++) dl |= (s64)((u64)0xFF << (8 * i));
            lcn += (u64)dl;
            if (rl_add(l, vcn, lcn, len)) return -1;
        } else if (rl_add(l, vcn, NOLCN, len)) return -1;
        vcn += len; at += 1 + nl + no;
    }
    return 0;
}
static u32 sbytes(s64 v) { u32 n = 1; while (n < 8 && !(v >= -((s64)1 << (8 * n - 1)) && v < ((s64)1 << (8 * n - 1)))) n++; return n; }
static u32 encode_runs(const RL *l, u8 *o, u32 max) {     /* returns bytes used incl. the terminator, 0 = no room */
    u32 at = 0; u64 last = 0;
    for (u32 i = 0; i < l->n; i++) {
        const RUN *r = &l->r[i];
        u32 nl = sbytes((s64)r->len), no = 0; s64 dl = 0;
        if (r->lcn != NOLCN) { dl = (s64)(r->lcn - last); no = sbytes(dl); last = r->lcn; }
        if (at + 1 + nl + no + 1 > max) return 0;
        o[at] = (u8)(nl | (no << 4));
        for (u32 k = 0; k < nl; k++) o[at + 1 + k] = (u8)(r->len >> (8 * k));
        for (u32 k = 0; k < no; k++) o[at + 1 + nl + k] = (u8)((u64)dl >> (8 * k));
        at += 1 + nl + no;
    }
    o[at++] = 0;
    return at;
}

/* the attribute of a type (and name: ASCII, NULL = unnamed) in one record; 0 if not there */
static u8 *find_attr(u8 *rec, u32 size, u32 type, const char *name) {
    u32 at = g16(rec + 0x14);
    while (at + 16 <= size) {
        u8 *a = rec + at; u32 t = g32(a), len = g32(a + 4);
        if (t == 0xFFFFFFFF || len < 16 || at + len > size) return 0;
        if (t == type) {
            u32 nl = a[9]; const u8 *nm = a + g16(a + 10);
            int match = name ? (nl == (u32)strlen_(name)) : nl == 0;
            for (u32 i = 0; match && name && i < nl; i++) if (g16(nm + 2 * i) != (u8)name[i]) match = 0;
            if (match) return a;
        }
        at += len;
    }
    return 0;
}

static int dev_rd(NT *v, u64 off, u32 len, void *b) {
    if (off + len > v->d->size) { fs_err(v->d, "NTFS: read beyond the partition"); return -1; }
    if (v->d->rd(v->d->ctx, off, len, b)) { fs_err(v->d, "read error"); return -1; }
    return 0;
}
static int dev_wr(NT *v, u64 off, u32 len, const void *b) {
    if (off + len > v->d->size) { fs_err(v->d, "NTFS: write beyond the partition"); return -1; }
    if (v->d->wr(v->d->ctx, off, len, b)) { fs_err(v->d, "write error"); return -1; }
    return 0;
}
/* read or write `len` bytes at byte offset `off` of a non-resident stream */
static int stream_io(NT *v, const RL *l, u64 off, u32 len, u8 *b, int write) {
    while (len) {
        u64 vcn = off / v->csize; u32 in = (u32)(off % v->csize);
        const RUN *r = 0;
        for (u32 i = 0; i < l->n; i++) if (vcn >= l->r[i].vcn && vcn < l->r[i].vcn + l->r[i].len) { r = &l->r[i]; break; }
        if (!r) { fs_err(v->d, "NTFS: offset beyond the end of a stream"); return -1; }
        u64 left = (r->vcn + r->len - vcn) * v->csize - in;
        u32 n = left < len ? (u32)left : len;
        if (r->lcn == NOLCN) { if (write) { fs_err(v->d, "NTFS: write into a sparse run"); return -1; } fs_set(b, 0, n); }
        else {
            u64 p = (r->lcn + (vcn - r->vcn)) * v->csize + in;
            if (write ? dev_wr(v, p, n, b) : dev_rd(v, p, n, b)) return -1;
        }
        off += n; b += n; len -= n;
    }
    return 0;
}
static int rec_io(NT *v, u64 n, u8 *b, int write) {
    if ((n + 1) * v->recsize > v->mftbytes) { fs_err(v->d, "NTFS: MFT record %llu is beyond the MFT", (unsigned long long)n); return -1; }
    if (!write) {
        if (stream_io(v, &v->mft, n * v->recsize, v->recsize, b, 0)) return -1;
        if (g32(b) != 0x454C4946 /* FILE */ || fixup(b, v->recsize)) { fs_err(v->d, "NTFS: MFT record %llu is damaged", (unsigned long long)n); return -1; }
        return 0;
    }
    u8 *t = fs_alloc(v->recsize); if (!t) { fs_err(v->d, "out of memory"); return -1; }
    fs_cpy(t, b, v->recsize); unfix(t, v->recsize);
    int r = stream_io(v, &v->mft, n * v->recsize, v->recsize, t, 1);
    if (!r && n < v->mirrecs) r = dev_wr(v, v->mirrlcn * v->csize + n * v->recsize, v->recsize, t);
    if (!r) fs_cpy(b + g16(b + 4), t + g16(t + 4), 2);    /* keep the new sequence number in the caller's copy */
    fs_free(t);
    return r;
}

/* ---------------------------------------------------------------- opening the volume */
static void nt_close(NT *v) { rl_free(&v->mft); }

static int nt_open(NT *v, FSDEV *d) {
    fs_set(v, 0, sizeof(*v)); v->d = d;
    if (d->rd(d->ctx, 0, 512, v->boot)) { fs_err(d, "read error"); return -1; }
    u8 *b = v->boot;
    if (!fs_cmp(b + 3, "-FVE-FS-", 8)) { fs_err(d, "it is encrypted with BitLocker: resize it from Windows"); return -1; }
    if (fs_cmp(b + 3, "NTFS    ", 8)) { fs_err(d, "not an NTFS file system"); return -1; }
    v->bps = g16(b + 0x0B);
    u32 sc = b[0x0D]; v->spc = sc <= 0x80 ? sc : 1u << (256 - sc);
    if (v->bps < 256 || v->bps > 4096 || (v->bps & (v->bps - 1)) || !v->spc || (v->spc & (v->spc - 1))) { fs_err(d, "NTFS boot sector looks wrong"); return -1; }
    if (v->bps > 512 && d->rd(d->ctx, 0, v->bps, v->boot)) { fs_err(d, "read error"); return -1; }
    v->csize = v->bps * v->spc;
    signed char cr = (signed char)b[0x40];
    v->recsize = cr > 0 ? (u32)cr * v->csize : 1u << (-cr);
    v->tsec = g64(b + 0x28); v->nclus = v->tsec / v->spc;
    v->mftlcn = g64(b + 0x30); v->mirrlcn = g64(b + 0x38);
    if (v->recsize < 512 || v->recsize > 65536 || v->csize > (2u << 20) || v->mftlcn >= v->nclus || v->mirrlcn >= v->nclus) { fs_err(d, "NTFS boot sector looks wrong"); return -1; }
    if ((v->tsec + 1) * v->bps > d->size) { fs_err(d, "the NTFS file system is bigger than its partition"); return -1; }

    /* $MFT: the first extent (from the boot sector) holds record 0; its $DATA (and an attribute list) gives the rest */
    u8 *rec = fs_alloc(v->recsize); if (!rec) { fs_err(d, "out of memory"); return -1; }
    int r = -1;
    rl_add(&v->mft, 0, v->mftlcn, divup(16ull * v->recsize, v->csize));
    v->mftbytes = 16ull * v->recsize;
    if (rec_io(v, 0, rec, 0)) goto out;
    u8 *a = find_attr(rec, v->recsize, 0x80, 0);
    if (!a || !a[8] || g64(a + 0x10)) { fs_err(d, "NTFS: $MFT has no data"); goto out; }
    RL l = { 0 };
    if (decode_runs(a, g32(a + 4), &l)) { rl_free(&l); fs_err(d, "NTFS: bad $MFT runlist"); goto out; }
    u64 mbytes = g64(a + 0x30);
    if (find_attr(rec, v->recsize, 0x20, 0)) {
        /* $MFT has an attribute list: more of its runlist lives in extension records */
        u8 *al = find_attr(rec, v->recsize, 0x20, 0), *alb = 0; u32 alen;
        rl_free(&v->mft); v->mft = l; v->mftbytes = (l.r[l.n - 1].vcn + l.r[l.n - 1].len) * v->csize;
        if (!al[8]) { alen = g32(al + 0x10); alb = fs_alloc(alen); if (alb) fs_cpy(alb, al + g16(al + 0x14), alen); }
        else {
            RL ll = { 0 }; u64 sz = g64(al + 0x30); alen = (u32)sz;
            if (sz > (1u << 20) || decode_runs(al, g32(al + 4), &ll)) { rl_free(&ll); fs_err(d, "NTFS: bad $MFT attribute list"); goto out; }
            alb = fs_alloc(divup(sz, v->csize) * v->csize);
            if (alb && stream_io(v, &ll, 0, alen, alb, 0)) { fs_free(alb); alb = 0; }
            rl_free(&ll);
        }
        if (!alb) goto out;
        u8 *x = fs_alloc(v->recsize);
        for (u32 at = 0; x && at + 26 <= alen;) {
            u32 t = g32(alb + at), el = g16(alb + at + 4);
            if (el < 26) break;
            u64 ref = g64(alb + at + 0x10) & 0xFFFFFFFFFFFFull, lv = g64(alb + at + 8);
            if (t == 0x80 && ref && lv) {
                if (rec_io(v, ref, x, 0)) { fs_free(x); fs_free(alb); goto out; }
                u8 *xa = find_attr(x, v->recsize, 0x80, 0);
                if (!xa || !xa[8] || decode_runs(xa, g32(xa + 4), &v->mft)) { fs_err(d, "NTFS: bad $MFT extension"); fs_free(x); fs_free(alb); goto out; }
                v->mftbytes = (v->mft.r[v->mft.n - 1].vcn + v->mft.r[v->mft.n - 1].len) * v->csize;
            }
            at += el;
        }
        fs_free(x); fs_free(alb);
    } else { rl_free(&v->mft); v->mft = l; }
    v->mftbytes = mbytes;
    {   /* $MFTMirr: how many records it mirrors */
        if (rec_io(v, 1, rec, 0)) goto out;
        u8 *m = find_attr(rec, v->recsize, 0x80, 0);
        v->mirrecs = m && m[8] ? (u32)(g64(m + 0x30) / v->recsize) : 4;
        if (v->mirrecs > 1024) v->mirrecs = 1024;
    }
    r = 0;
out:
    fs_free(rec);
    if (r) nt_close(v);
    return r;
}

/* the value of an attribute list (resident or not) */
static u8 *read_alist(NT *v, u8 *al, u32 *len) {
    u8 *b = 0;
    if (!al[8]) { *len = g32(al + 0x10); b = fs_alloc(*len + 1); if (b) fs_cpy(b, al + g16(al + 0x14), *len); }
    else {
        RL ll = { 0 }; u64 sz = g64(al + 0x30); *len = (u32)sz;
        if (sz > (4u << 20) || decode_runs(al, g32(al + 4), &ll)) { rl_free(&ll); fs_err(v->d, "NTFS: bad attribute list"); return 0; }
        b = fs_alloc(divup(sz, v->csize) * v->csize + 1);
        if (b && stream_io(v, &ll, 0, *len, b, 0)) { fs_free(b); b = 0; }
        rl_free(&ll);
    }
    if (!b && !v->d->err[0]) fs_err(v->d, "out of memory");
    return b;
}
/* an attribute of file n wherever its pieces are (the base record, or extension records through its attribute
   list): a resident value (up to vmax bytes) or the runlist of all its segments and its data size; 0 = found */
static int load_attr(NT *v, u64 n, u32 type, const char *name, u8 *val, u32 vmax, u32 *vlen, RL *l, u64 *size) {
    u8 *rec = fs_alloc(v->recsize), *alb = 0; int r = -1, found = 0; u32 alen = 0;
    u64 refs[256]; u32 nref = 0;
    if (!rec) { fs_err(v->d, "out of memory"); return -1; }
    if (rec_io(v, n, rec, 0)) goto out;
    refs[nref++] = n;
    u8 *al = find_attr(rec, v->recsize, 0x20, 0);
    if (al) {
        if (!(alb = read_alist(v, al, &alen))) goto out;
        for (u32 at = 0; at + 26 <= alen;) {
            u32 t = g32(alb + at), el = g16(alb + at + 4);
            if (el < 26) break;
            u64 ref = g64(alb + at + 0x10) & 0xFFFFFFFFFFFFull;
            int dup = 0; for (u32 i = 0; i < nref; i++) dup |= refs[i] == ref;
            if (t == type && !dup && nref < 256) refs[nref++] = ref;
            at += el;
        }
    }
    for (u32 i = 0; i < nref; i++) {
        if (i && rec_io(v, refs[i], rec, 0)) goto out;
        u8 *a = find_attr(rec, v->recsize, type, name);
        if (!a) continue;
        if (!a[8]) {
            u32 n2 = g32(a + 0x10); if (n2 > vmax) n2 = vmax;
            if (val) fs_cpy(val, a + g16(a + 0x14), n2);
            if (vlen) *vlen = n2;
            found = 1; break;
        }
        if (!l || decode_runs(a, g32(a + 4), l)) { fs_err(v->d, "NTFS: bad runlist in MFT record %llu", (unsigned long long)refs[i]); goto out; }
        if (!g64(a + 0x10) && size) *size = g64(a + 0x30);
        found = 2;
    }
    r = found ? 0 : 1;
out:
    fs_free(rec); fs_free(alb);
    return r;
}

/* is it safe to change: Windows shut down fully, nothing pending in the journal */
static int nt_clean(NT *v) {
    FSDEV *d = v->d; int r = -1;
    u8 *rec = fs_alloc(v->recsize), *pg = 0; if (!rec) { fs_err(d, "out of memory"); return -1; }
    RL l = { 0 };
    /* $Volume: the dirty flag */
    if (rec_io(v, 3, rec, 0)) goto out;
    u8 *vi = find_attr(rec, v->recsize, 0x70, 0);
    if (!vi || vi[8]) { fs_err(d, "NTFS: no volume information"); goto out; }
    u8 *vv = vi + g16(vi + 0x14);
    if (vv[8] < 3) { fs_err(d, "NTFS %d.%d is too old for this", vv[8], vv[9]); goto out; }
    if (g16(vv + 10) & 1) { fs_err(d, "Windows has marked it to be checked: start Windows once (or run chkdsk /f), then try again"); goto out; }
    /* $LogFile: clean, and not left by Fast Startup */
    if (rec_io(v, 2, rec, 0)) goto out;
    u8 *la = find_attr(rec, v->recsize, 0x80, 0);
    if (!la || !la[8] || decode_runs(la, g32(la + 4), &l)) { fs_err(d, "NTFS: bad $LogFile"); goto out; }
    u64 lsz = g64(la + 0x30);
    pg = fs_alloc(65536); if (!pg) { fs_err(d, "out of memory"); goto out; }
    u64 best = 0; int found = 0, bad = 0, clean = 1, v2 = 0; u32 psz = 4096;
    for (int k = 0; k < 2; k++) {
        u64 off = k ? psz : 0;
        if (off + 4096 > lsz) break;
        if (stream_io(v, &l, off, 4096, pg, 0)) goto out;
        u32 magic = g32(pg);
        if (magic == 0xFFFFFFFF) continue;                       /* empty (reset by ntfs-3g or a fresh format) */
        if (magic != 0x52545352 /* RSTR */) { bad = 1; continue; }  /* CHKD or anything else: not a clean log */
        u32 sp = g32(pg + 0x10);
        if (sp < 4096 || sp > 65536 || (sp & (sp - 1))) { bad = 1; continue; }
        if (!k) psz = sp;
        if (sp > 4096 && stream_io(v, &l, off, sp, pg, 0)) goto out;
        if (fixup(pg, sp)) { bad = 1; continue; }
        u8 *ra = pg + g16(pg + 0x18);
        if (ra + 0x30 > pg + sp) { bad = 1; continue; }
        u64 lsn = g64(ra);
        if (!found || lsn >= best) {
            best = lsn; found = 1;
            clean = g16(ra + 0x0C) == 0xFFFF || (g16(ra + 0x0E) & 2);
            v2 = g16(pg + 0x1C) == 2 && g16(pg + 0x1A) == 0;
        }
    }
    if (bad && !found) { fs_err(d, "its journal ($LogFile) isn't clean: start and shut down Windows fully, then try again"); goto out; }
    if (found && v2) { fs_err(d, "Windows was shut down with Fast Startup (or hibernated): turn Fast Startup off or use Restart, then try again"); goto out; }
    if (found && !clean) { fs_err(d, "its journal ($LogFile) isn't clean: start and shut down Windows fully, then try again"); goto out; }
    r = 0;
out:
    rl_free(&l); fs_free(rec); fs_free(pg);
    return r;
}

/* hiberfil.sys in the root directory that starts with "hibr": Windows is hibernated on this volume */
static int name_is(const u8 *u16name, u32 n, const char *s) {
    for (u32 i = 0; i < n; i++) {
        u16 c = g16(u16name + 2 * i); char e = s[i];
        if (!e) return 0;
        if (c >= 'A' && c <= 'Z') c = (u16)(c + 32);
        if (c != (u8)e) return 0;
    }
    return s[n] == 0;
}
static u64 scan_index(const u8 *hdr, u32 room, const char *want) {      /* MFT ref of `want` in one index node */
    u32 at = g32(hdr), end = g32(hdr + 4);
    if (end > room) end = room;
    while (at + 16 <= end) {
        const u8 *e = hdr + at; u32 el = g16(e + 8), kl = g16(e + 10), fl = g32(e + 12);
        if (fl & 2) break;
        if (el < 16 || at + el > end) break;
        if (kl >= 0x42) { const u8 *k = e + 16; u32 nl = k[0x40]; if (0x42 + 2 * nl <= kl && name_is(k + 0x42, nl, want)) return g64(e) & 0xFFFFFFFFFFFFull; }
        at += el;
    }
    return 0;
}
static int nt_hibernated(NT *v) {
    FSDEV *d = v->d; int r = -1; u64 ref = 0, sz = 0; u32 vl = 0;
    RL l = { 0 }; u8 *blk = 0, *iv = fs_alloc(v->recsize);
    if (!iv) { fs_err(d, "out of memory"); return -1; }
    if (load_attr(v, 5, 0x90, "$I30", iv, v->recsize, &vl, 0, 0) || vl < 32) { if (!d->err[0]) fs_err(d, "NTFS: the root directory looks wrong"); goto out; }
    u32 ibs = g32(iv + 8);
    ref = scan_index(iv + 16, vl - 16, "hiberfil.sys");
    if (!ref && ibs >= 512 && ibs <= 65536) {
        int e = load_attr(v, 5, 0xA0, "$I30", 0, 0, 0, &l, &sz);
        if (e < 0) goto out;
        blk = fs_alloc(ibs); if (!blk) { fs_err(d, "out of memory"); goto out; }
        for (u64 o = 0; !e && !ref && o + ibs <= sz; o += ibs) {
            if (stream_io(v, &l, o, ibs, blk, 0)) goto out;
            if (g32(blk) != 0x58444E49 /* INDX */ || fixup(blk, ibs)) continue;
            ref = scan_index(blk + 0x18, ibs - 0x18, "hiberfil.sys");
        }
    }
    r = 0;
    if (ref) {
        u8 h[512]; fs_set(h, 0, sizeof(h)); rl_free(&l); sz = 0;
        int e = load_attr(v, ref, 0x80, 0, h, sizeof(h), &vl, &l, &sz);
        if (e < 0) { r = -1; goto out; }
        if (!e && l.n && sz >= 4 && stream_io(v, &l, 0, 512, h, 0)) { r = -1; goto out; }
        char m[5]; for (int i = 0; i < 4; i++) m[i] = (char)(h[i] >= 'A' && h[i] <= 'Z' ? h[i] + 32 : h[i]); m[4] = 0;
        if (!fs_cmp(m, "hibr", 4)) { fs_err(d, "Windows is hibernated on it: start Windows and shut it down fully, then try again"); r = -1; }
    }
out:
    rl_free(&l); fs_free(iv); fs_free(blk);
    return r;
}

/* ---------------------------------------------------------------- rewriting a non-resident attribute */
/* the attribute `a` (inside rec) gets runlist `l` and these sizes; following attributes move */
static int set_runs(NT *v, u8 *rec, u8 *a, const RL *l, u64 alloc, u64 data, u64 init) {
    u32 mpo = g16(a + 0x20), oldlen = g32(a + 4), used = g32(rec + 0x18), cap = g32(rec + 0x1C);
    u8 *mp = fs_alloc(v->recsize); if (!mp) { fs_err(v->d, "out of memory"); return -1; }
    u32 n = encode_runs(l, mp, v->recsize);
    u32 newlen = (mpo + n + 7) & ~7u;
    if (!n || used - oldlen + newlen > cap) { fs_free(mp); fs_err(v->d, "NTFS: no room for the new runlist in its MFT record"); return -1; }
    u8 *after = a + oldlen; u32 tail = used - (u32)(after - rec);
    u8 *t = fs_alloc(tail ? tail : 1); if (!t) { fs_err(v->d, "out of memory"); return -1; }
    fs_cpy(t, after, tail);
    fs_set(a + mpo, 0, newlen - mpo); fs_cpy(a + mpo, mp, n); fs_free(mp);
    fs_cpy(a + newlen, t, tail); fs_free(t);
    if (newlen < oldlen) fs_set(rec + used - (oldlen - newlen), 0, oldlen - newlen);
    p32(a + 4, newlen); p32(rec + 0x18, used - oldlen + newlen);
    u64 last = l->n ? l->r[l->n - 1].vcn + l->r[l->n - 1].len : 0;
    p64(a + 0x18, last ? last - 1 : 0);
    p64(a + 0x28, alloc); p64(a + 0x30, data); p64(a + 0x38, init);
    return 0;
}

static int bit(const u8 *bm, u64 i) { return (bm[i >> 3] >> (i & 7)) & 1; }
static void setbit(u8 *bm, u64 i, int on) { if (on) bm[i >> 3] |= (u8)(1 << (i & 7)); else bm[i >> 3] &= (u8)~(1 << (i & 7)); }


/* ---------------------------------------------------------------- shrinking */
/* every in-use MFT record, read in big chunks; fn may rewrite the record (and even move the MFT: it is read ahead) */
typedef int (*REC_FN)(NT *v, u64 n, u8 *rec, void *ctx);
static int each_record(NT *v, REC_FN fn, void *ctx, const char *what) {
    u64 nrec = v->mftbytes / v->recsize; u32 k = v->recsize >= 262144 ? 1 : 262144 / v->recsize;
    u8 *buf = fs_alloc((u64)k * v->recsize), *rec = fs_alloc(v->recsize); int r = -1;
    if (!buf || !rec) { fs_err(v->d, "out of memory"); goto out; }
    for (u64 n = 0; n < nrec; n += k) {
        u32 m = nrec - n < k ? (u32)(nrec - n) : k;
        fs_progress(v->d, what, n, nrec);
        if (stream_io(v, &v->mft, n * v->recsize, m * v->recsize, buf, 0)) goto out;
        for (u32 i = 0; i < m; i++) {
            fs_cpy(rec, buf + (u64)i * v->recsize, v->recsize);
            if (g32(rec) != 0x454C4946 || !(g16(rec + 0x16) & 1)) continue;     /* not FILE, or not in use */
            if (fixup(rec, v->recsize)) { fs_err(v->d, "NTFS: MFT record %llu is damaged: run chkdsk /f in Windows", (unsigned long long)(n + i)); goto out; }
            if (fn(v, n + i, rec, ctx)) goto out;
        }
    }
    r = 0;
out:
    fs_free(buf); fs_free(rec);
    return r;
}
/* the non-resident attributes of a record: calls fn(attr offset); fn may resize the attribute */
static int each_nonres(NT *v, u8 *rec, int (*fn)(NT *, u8 *, u8 *, void *), void *ctx) {
    u32 at = g16(rec + 0x14);
    while (at + 16 <= v->recsize) {
        u8 *a = rec + at; u32 t = g32(a), len = g32(a + 4);
        if (t == 0xFFFFFFFF) return 0;
        if (len < 16 || at + len > v->recsize) { fs_err(v->d, "NTFS: an MFT record is damaged: run chkdsk /f in Windows"); return -1; }
        if (a[8] && fn(v, rec, a, ctx)) return -1;
        at += g32(a + 4);
    }
    return 0;
}

typedef struct {
    u8 *bm, *own;           /* the volume's cluster bitmap (updated as clusters move); accounting */
    u64 on, nn;             /* clusters now, after */
    u64 *fx, *fl; u64 nf, lo;   /* free stretches below nn: start, length */
    u64 n;                  /* current record */
    int dirty_rec;          /* the current record was changed */
    u64 moved, tomove;
    int dry, dry_room;      /* planning: nothing is copied or written; a runlist didn't fit */
    u64 failrec;
} SH;

static void setrange(u8 *bm, u64 c, u64 len, int on) {
    while (len && (c & 7)) { setbit(bm, c++, on); len--; }
    if (len >= 8) { fs_set(bm + (c >> 3), on ? 0xFF : 0, len >> 3); c += len & ~7ull; len &= 7; }
    while (len--) setbit(bm, c++, on);
}

/* accounting: every cluster owned by exactly one runlist, and the bitmap says exactly that */
static int acc_attr(NT *v, u8 *rec, u8 *a, void *ctx) {
    SH *s = ctx; RL l = { 0 }; (void)rec;
    if (decode_runs(a, g32(a + 4), &l)) { rl_free(&l); fs_err(v->d, "NTFS: a runlist in MFT record %llu is damaged: run chkdsk /f in Windows", (unsigned long long)s->n); return -1; }
    for (u32 i = 0; i < l.n; i++) {
        RUN *r = &l.r[i];
        if (r->lcn == NOLCN) continue;
        if (r->lcn + r->len > s->on) { rl_free(&l); fs_err(v->d, "NTFS: MFT record %llu points past the end of the volume: run chkdsk /f", (unsigned long long)s->n); return -1; }
        for (u64 c = r->lcn; c < r->lcn + r->len; c++) {
            if (bit(s->own, c)) { rl_free(&l); fs_err(v->d, "NTFS: cluster %llu is used twice: run chkdsk /f in Windows", (unsigned long long)c); return -1; }
            setbit(s->own, c, 1);
            if (c >= s->nn) s->tomove++;
        }
    }
    rl_free(&l);
    return 0;
}
static int acc_rec(NT *v, u64 n, u8 *rec, void *ctx) { ((SH *)ctx)->n = n; return each_nonres(v, rec, acc_attr, ctx); }

/* free clusters below the new end, as a list of stretches */
static int build_free(NT *v, SH *s) {
    u64 cap = 1024; s->fx = fs_alloc(cap * 8); s->fl = fs_alloc(cap * 8); s->nf = s->lo = 0;
    for (u64 c = 0; c < s->nn;) {
        if (!s->fx || !s->fl) { fs_err(v->d, "out of memory"); return -1; }
        if (!(c & 7) && c + 8 <= s->nn && s->bm[c >> 3] == 0xFF) { c += 8; continue; }
        if (bit(s->bm, c)) { c++; continue; }
        u64 st = c;
        while (c < s->nn && !bit(s->bm, c)) { if (!(c & 7) && c + 8 <= s->nn && !s->bm[c >> 3]) c += 8; else c++; }
        if (s->nf == cap) {
            u64 *a = fs_alloc(cap * 16), *b = fs_alloc(cap * 16);
            if (!a || !b) { fs_free(a); fs_free(b); fs_err(v->d, "out of memory"); return -1; }
            fs_cpy(a, s->fx, cap * 8); fs_cpy(b, s->fl, cap * 8); fs_free(s->fx); fs_free(s->fl); s->fx = a; s->fl = b; cap *= 2;
        }
        s->fx[s->nf] = st; s->fl[s->nf] = c - st; s->nf++;
    }
    return 0;
}
/* clusters for `len` moved ones: one stretch if any is big enough, else pieces (first fit); contig: one stretch or fail */
static int alloc_clusters(NT *v, SH *s, u64 len, RL *out, u64 vcn, int contig) {
    for (u64 i = s->lo; i < s->nf; i++) if (s->fl[i] >= len) {
        rl_add(out, vcn, s->fx[i], len); setrange(s->bm, s->fx[i], len, 1);
        s->fx[i] += len; s->fl[i] -= len;
        return 0;
    }
    if (contig) { fs_err(v->d, "NTFS: no free stretch of %llu clusters for $MFTMirr", (unsigned long long)len); return -1; }
    while (len) {                         /* no stretch is big enough: the biggest ones, so it splits into few pieces */
        u64 b = s->nf;
        for (u64 i = s->lo; i < s->nf; i++) if (s->fl[i] && (b == s->nf || s->fl[i] > s->fl[b])) b = i;
        if (b == s->nf) break;
        u64 k = s->fl[b] < len ? s->fl[b] : len;
        rl_add(out, vcn, s->fx[b], k); setrange(s->bm, s->fx[b], k, 1);
        s->fx[b] += k; s->fl[b] -= k; vcn += k; len -= k;
    }
    while (s->lo < s->nf && !s->fl[s->lo]) s->lo++;
    if (len) { fs_err(v->d, "NTFS: not enough free space below the new end"); return -1; }
    return 0;
}
/* the runs of `l` past the new end, moved (data copied unless nocopy). All of an attribute's moved clusters go into
   one free stretch when one is big enough: its moved runs then join up into as few runs as possible, so the new
   runlist stays short enough for its MFT record. Otherwise each run gets a stretch (or pieces) of its own. */
static int move_runs(NT *v, SH *s, const RL *l, RL *out, int contig, int nocopy) {
    u64 total = 0, packed = NOLCN, next = 0;
    for (u32 i = 0; i < l->n; i++) {
        const RUN *r = &l->r[i];
        if (r->lcn != NOLCN && r->lcn + r->len > s->nn) total += r->len - (r->lcn < s->nn ? s->nn - r->lcn : 0);
    }
    for (u64 i = s->lo; total && i < s->nf; i++) if (s->fl[i] >= total) {
        packed = next = s->fx[i]; setrange(s->bm, s->fx[i], total, 1); s->fx[i] += total; s->fl[i] -= total; break;
    }
    if (contig && total && packed == NOLCN) { fs_err(v->d, "NTFS: no free stretch of %llu clusters for $MFTMirr", (unsigned long long)total); return -1; }
    for (u32 i = 0; i < l->n; i++) {
        const RUN *r = &l->r[i];
        if (r->lcn == NOLCN || r->lcn + r->len <= s->nn) { rl_add(out, r->vcn, r->lcn, r->len); continue; }
        u64 keep = r->lcn < s->nn ? s->nn - r->lcn : 0;
        if (keep) rl_add(out, r->vcn, r->lcn, keep);
        if (contig && keep) { fs_err(v->d, "NTFS: $MFTMirr straddles the new end"); return -1; }
        RL p = { 0 };                     /* the new places, kept apart: rl_add may merge them into `out` */
        if (packed != NOLCN) { rl_add(&p, r->vcn + keep, next, r->len - keep); next += r->len - keep; }
        else if (alloc_clusters(v, s, r->len - keep, &p, r->vcn + keep, contig)) { rl_free(&p); return -1; }
        for (u32 j = 0; j < p.n; j++) {
            RUN *t = &p.r[j];
            u64 from = r->lcn + (t->vcn - r->vcn);
            if (!nocopy && !s->dry && fs_copy(v->d, from * v->csize, t->lcn * v->csize, t->len * v->csize)) { rl_free(&p); return -1; }
            rl_add(out, t->vcn, t->lcn, t->len);
        }
        rl_free(&p);
        setrange(s->bm, r->lcn + keep, r->len - keep, 0);
        s->moved += r->len - keep;
        if (!s->dry) fs_progress(v->d, "Moving data out of the part that goes", s->moved, s->tomove + 1);
    }
    return 0;
}
#ifdef FS_HOST
struct { u64 clusters, attrs, ext, mft, mirr, alist; } ntfs_stats;   /* what a shrink moved (fstest prints it) */
#define STAT(x) (ntfs_stats.x++)
#else
#define STAT(x)
#endif
static int beyond(const RL *l, u64 nn) { for (u32 i = 0; i < l->n; i++) if (l->r[i].lcn != NOLCN && l->r[i].lcn + l->r[i].len > nn) return 1; return 0; }

static int mv_attr(NT *v, u8 *rec, u8 *a, void *ctx) {
    SH *s = ctx; RL l = { 0 }, o = { 0 }; int r = -1;
    if (decode_runs(a, g32(a + 4), &l)) { fs_err(v->d, "NTFS: bad runlist"); goto out; }
    if (!beyond(&l, s->nn)) { r = 0; goto out; }
    int mirr = s->n == 1 && g32(a) == 0x80 && !a[9];
    int mft = (s->n == 0 || ((g64(rec + 0x20) & 0xFFFFFFFFFFFFull) == 0 && g64(rec + 0x20))) && g32(a) == 0x80 && !a[9];
    if (mft && l.n && !g64(a + 0x10) && l.r[0].lcn + l.r[0].len > s->nn) { fs_err(v->d, "NTFS: the start of the MFT is past the new end"); goto out; }
    if (move_runs(v, s, &l, &o, mirr, 0)) goto out;
    if (set_runs(v, rec, a, &o, g64(a + 0x28), g64(a + 0x30), g64(a + 0x38))) {
        if (s->dry) s->dry_room = 1;
        if (s->dry) fs_err(v->d, "NTFS: a file (MFT record %llu) is in too many pieces to move: defragment the drive in Windows, or make it a bit bigger", (unsigned long long)s->n);
        goto out;
    }
    s->dirty_rec = 1;
    if (s->dry) { r = 0; goto out; }
    STAT(attrs); if (g64(rec + 0x20)) STAT(ext); if (g32(a) == 0x20) STAT(alist);
    if (mft) STAT(mft);
    if (mirr) STAT(mirr);
#ifdef FS_HOST
    ntfs_stats.clusters = s->moved;
#endif
    if (mirr) { v->mirrlcn = o.r[0].lcn; p64(v->boot + 0x38, v->mirrlcn); }
    if (mft) {      /* the MFT moved: read it from its new place from now on */
        RL n = { 0 }; u64 lo = o.r[0].vcn, hi = o.r[o.n - 1].vcn + o.r[o.n - 1].len;
        for (u32 i = 0; i < v->mft.n; i++) if (v->mft.r[i].vcn < lo) rl_add(&n, v->mft.r[i].vcn, v->mft.r[i].lcn, v->mft.r[i].len);
        for (u32 i = 0; i < o.n; i++) rl_add(&n, o.r[i].vcn, o.r[i].lcn, o.r[i].len);
        for (u32 i = 0; i < v->mft.n; i++) if (v->mft.r[i].vcn >= hi) rl_add(&n, v->mft.r[i].vcn, v->mft.r[i].lcn, v->mft.r[i].len);
        rl_free(&v->mft); v->mft = n;
    }
    r = 0;
out:
    rl_free(&l); rl_free(&o);
    return r;
}
static int mv_rec(NT *v, u64 n, u8 *rec, void *ctx) {
    SH *s = ctx;
    if (n == 6 || n == 8) return 0;          /* $Bitmap and $BadClus: done at the end */
    s->n = n; s->dirty_rec = 0;
    if (each_nonres(v, rec, mv_attr, ctx)) return -1;
    return s->dirty_rec && !s->dry ? rec_io(v, n, rec, 1) : 0;
}

/* what the volume needs: used clusters, the first MFT extent, bad clusters; 0 = can't tell */
static u64 min_clusters(NT *v, u8 *bm, u64 *badmax) {
    u64 used = 0;
    for (u64 c = 0; c < v->nclus;) {
        if (!(c & 7) && c + 8 <= v->nclus) { u8 b = bm[c >> 3]; while (b) { used += b & 1; b >>= 1; } c += 8; }
        else used += bit(bm, c++);
    }
    u64 m = used + used / 100 + 256;                     /* a little room for runlists split while moving */
    u64 mft0 = v->mft.r[0].lcn + v->mft.r[0].len;
    if (m < mft0 + 16) m = mft0 + 16;
    if (m < *badmax + 1) m = *badmax + 1;
    return m;
}
static int read_bitmap(NT *v, u8 **bm, RL *bl, u64 *ods, u64 *oal, u8 *rec) {
    if (rec_io(v, 6, rec, 0)) return -1;
    if (find_attr(rec, v->recsize, 0x20, 0)) { fs_err(v->d, "NTFS: $Bitmap has an attribute list (not supported)"); return -1; }
    u8 *ba = find_attr(rec, v->recsize, 0x80, 0);
    if (!ba || !ba[8] || g64(ba + 0x10) || (g16(ba + 0x0C) & 0x8001) || decode_runs(ba, g32(ba + 4), bl)) { fs_err(v->d, "NTFS: unexpected $Bitmap"); return -1; }
    *ods = g64(ba + 0x30); *oal = g64(ba + 0x28);
    if (*ods < divup(v->nclus, 8) || *oal < *ods || *ods > (1u << 30)) { fs_err(v->d, "NTFS: $Bitmap doesn't fit the volume"); return -1; }
    *bm = fs_alloc(*oal); if (!*bm) { fs_err(v->d, "out of memory"); return -1; }
    return stream_io(v, bl, 0, (u32)*ods, *bm, 0);
}
static int bad_runs(NT *v, u8 *rec, RL *badl, u64 *badmax) {
    if (rec_io(v, 8, rec, 0)) return -1;
    if (find_attr(rec, v->recsize, 0x20, 0)) { fs_err(v->d, "NTFS: $BadClus has an attribute list (not supported)"); return -1; }
    u8 *bad = find_attr(rec, v->recsize, 0x80, "$Bad");
    if (!bad || !bad[8] || g64(bad + 0x10) || decode_runs(bad, g32(bad + 4), badl)) { fs_err(v->d, "NTFS: unexpected $BadClus"); return -1; }
    *badmax = 0;
    for (u32 i = 0; i < badl->n; i++) if (badl->r[i].lcn != NOLCN) *badmax = badl->r[i].lcn + badl->r[i].len;
    return 0;
}

static int dry_plan(NT *v, SH *s, u64 nn, const u8 *bm0, u64 oal) {
    fs_cpy(s->bm, bm0, oal); s->nn = nn; s->dry = 1; s->dry_room = 0; s->moved = 0;
    fs_free(s->fx); fs_free(s->fl); s->fx = s->fl = 0;
    int e = build_free(v, s);
    if (!e) e = each_record(v, mv_rec, s, "Planning the moves");
    s->dry = 0; s->moved = 0;
    return e;
}
/* suggest != 0: only plan (nothing is written); 0 = it works, 1 = too fragmented for nn but works at *suggest */
static int nt_shrink(NT *v, u64 nn, u64 ntsec, u64 new_bytes, u64 *suggest) {
    FSDEV *d = v->d; int r = -1, started = 0;
    SH s; fs_set(&s, 0, sizeof(s)); s.on = v->nclus; s.nn = nn;
    RL bl = { 0 }, badl = { 0 }, nb = { 0 }; u64 ods, oal, badmax;
    u8 *rec = fs_alloc(v->recsize); if (!rec) { fs_err(d, "out of memory"); return -1; }
    if (read_bitmap(v, &s.bm, &bl, &ods, &oal, rec) || bad_runs(v, rec, &badl, &badmax)) goto out;
    u64 need = min_clusters(v, s.bm, &badmax);
    if (nn < need) { fs_err(d, "NTFS can't be shrunk below %llu MiB", (unsigned long long)(need * v->csize >> 20)); goto out; }
    /* the check before anything changes: the bitmap must match the files exactly */
    s.own = fs_alloc(oal); if (!s.own) { fs_err(d, "out of memory"); goto out; }
    if (each_record(v, acc_rec, &s, "Checking NTFS")) goto out;
    for (u64 c = 0; c < s.on; c++) if (bit(s.bm, c) != bit(s.own, c)) {
        fs_err(d, "NTFS: the cluster bitmap doesn't match the files (cluster %llu): run chkdsk /f in Windows first", (unsigned long long)c); goto out;
    }
    fs_free(s.own); s.own = 0;
    {   /* a dry run of the moves first: every new runlist must fit its record, else nothing is changed */
        u8 *bm0 = fs_alloc(oal); if (!bm0) { fs_err(d, "out of memory"); goto out; }
        fs_cpy(bm0, s.bm, oal);
        int e = dry_plan(v, &s, nn, bm0, oal);
        if (e && suggest && s.dry_room) {           /* where would it work? a few sizes up to the current one */
            for (u32 k = 1; k <= 8 && e; k++) {
                u64 n2 = nn + (s.on - nn) * k / 8;
                if (n2 >= s.on) break;
                if (!(e = dry_plan(v, &s, n2, bm0, oal))) *suggest = (n2 * v->spc + 1) * v->bps;
            }
            if (!e) { fs_free(bm0); r = 1; goto out; }
            e = 1;
        }
        fs_cpy(s.bm, bm0, oal); fs_free(bm0); s.nn = nn;
        if (e || suggest) { if (!e) r = 0; goto out; }
        fs_free(s.fx); fs_free(s.fl); s.fx = s.fl = 0;
        if (build_free(v, &s)) goto out;
    }
    /* from here on the volume changes: mark it for Windows to check, as for a grow */
    if (rec_io(v, 3, rec, 0)) goto out;
    { u8 *vi = find_attr(rec, v->recsize, 0x70, 0); if (!vi || vi[8]) { fs_err(d, "NTFS: no volume information"); goto out; }
      u8 *vv = vi + g16(vi + 0x14); p16(vv + 10, (u16)(g16(vv + 10) | 1)); }
    if (rec_io(v, 3, rec, 1)) goto out;
    started = 1;
    if (each_record(v, mv_rec, &s, "Moving data out of the part that goes")) goto out;

    /* $Bitmap: shorter, and out of the part that goes */
    u64 nds = (divup(nn, 8) + 7) & ~7ull, nal = divup(nds, v->csize) * v->csize;
    {
        RL t = { 0 };
        for (u32 i = 0; i < bl.n; i++) {
            RUN *q = &bl.r[i]; u64 end = nal / v->csize;
            if (q->vcn >= end) { setrange(s.bm, q->lcn, q->len, 0); continue; }
            u64 k = q->vcn + q->len > end ? end - q->vcn : q->len;
            rl_add(&t, q->vcn, q->lcn, k);
            if (k < q->len) setrange(s.bm, q->lcn + k, q->len - k, 0);
        }
        if (move_runs(v, &s, &t, &nb, 0, 1)) { rl_free(&t); goto out; }
        rl_free(&t);
    }
    for (u64 c = nn; c < s.on; c++) if (bit(s.bm, c)) { fs_err(d, "NTFS: cluster %llu is still in use past the new end", (unsigned long long)c); goto out; }
    fs_set(s.bm + nds, 0, oal > nds ? oal - nds : 0);
    for (u64 c = nn; c < nds * 8; c++) setbit(s.bm, c, 1);
    if (stream_io(v, &nb, 0, (u32)nal, s.bm, 1)) goto out;
    if (rec_io(v, 6, rec, 0)) goto out;
    { u8 *ba = find_attr(rec, v->recsize, 0x80, 0); if (!ba || set_runs(v, rec, ba, &nb, nal, nds, nds) || rec_io(v, 6, rec, 1)) goto out; }
    started = 2;

    /* $BadClus:$Bad, as long as the new volume */
    {
        RL t = { 0 };
        for (u32 i = 0; i < badl.n; i++) {
            RUN *q = &badl.r[i];
            if (q->vcn >= nn) break;
            rl_add(&t, q->vcn, q->lcn, q->vcn + q->len > nn ? nn - q->vcn : q->len);
        }
        if (rec_io(v, 8, rec, 0)) { rl_free(&t); goto out; }
        u8 *bad = find_attr(rec, v->recsize, 0x80, "$Bad");
        u64 binit = g64(bad + 0x38) == g64(bad + 0x30) ? nn * v->csize : g64(bad + 0x38);
        if (binit > nn * v->csize) binit = nn * v->csize;
        int e = set_runs(v, rec, bad, &t, nn * v->csize, nn * v->csize, binit) || rec_io(v, 8, rec, 1);
        rl_free(&t); if (e) goto out;
    }
    /* the boot sector and its backup at the new end */
    p64(v->boot + 0x28, ntsec);
    if (dev_wr(v, 0, v->bps, v->boot) || dev_wr(v, new_bytes - v->bps, v->bps, v->boot)) goto out;
    fs_progress(d, "Shrinking NTFS", 1, 1);
    r = 0;
out:
    if (r && started == 1) {
        /* stopped while moving: what moved is in the records; keep the bitmap in step so the volume stays whole */
        char keep[200]; fs_cpy(keep, d->err, sizeof(keep));
        stream_io(v, &bl, 0, (u32)ods, s.bm, 1);
        dev_wr(v, 0, v->bps, v->boot);                   /* a moved $MFTMirr */
        fs_cpy(d->err, keep, sizeof(keep));
    }
    rl_free(&bl); rl_free(&badl); rl_free(&nb);
    fs_free(s.bm); fs_free(s.own); fs_free(s.fx); fs_free(s.fl); fs_free(rec);
    return r;
}

/* ---------------------------------------------------------------- entry points */
int ntfs_probe(FSDEV *d, FSRESIZE_INFO *inf) {
    fs_set(inf, 0, sizeof(*inf));
    NT v;
    if (nt_open(&v, d)) { fs_cpy(inf->why, d->err, sizeof(inf->why) - 1); return 0; }
    inf->fs_bytes = (v.tsec + 1) * v.bps;
    int r = nt_clean(&v); if (!r) r = nt_hibernated(&v);
    if (r) fs_cpy(inf->why, d->err, sizeof(inf->why) - 1);
    else {
        inf->ok = 1;
        inf->min_bytes = inf->fs_bytes;
        u8 *rec = fs_alloc(v.recsize), *bm = 0; RL bl = { 0 }, badl = { 0 }; u64 ods, oal, badmax;
        if (rec && !read_bitmap(&v, &bm, &bl, &ods, &oal, rec) && !bad_runs(&v, rec, &badl, &badmax)) {
            u64 m = min_clusters(&v, bm, &badmax);
            if (m < v.nclus) inf->min_bytes = (m * v.spc + 1) * v.bps;
        }
        rl_free(&bl); rl_free(&badl); fs_free(rec); fs_free(bm);
        inf->max_bytes = (0xFFFFFFFEull * v.spc + 1) * v.bps;    /* Windows' limit: 2^32 - 1 clusters */
    }
    nt_close(&v);
    return 0;
}

int ntfs_resize(FSDEV *d, u64 new_bytes) {
    NT v; int r = -1;
    if (nt_open(&v, d)) return -1;
    u8 *rec = 0, *bm = 0;
    RL bl = { 0 }, badl = { 0 };
    if (nt_clean(&v) || nt_hibernated(&v)) goto out;
    u64 ntsec = new_bytes / v.bps - 1, nn = ntsec / v.spc;
    if (new_bytes > d->size) { fs_err(d, "NTFS: the partition is smaller than the new size"); goto out; }
    if (nn < v.nclus) { r = nt_shrink(&v, nn, ntsec, new_bytes, 0); goto out; }
    if (ntsec < v.tsec) { fs_err(d, "NTFS: that is less than one cluster smaller"); goto out; }
    if (nn > 0xFFFFFFFEull) { fs_err(d, "NTFS: too big for Windows at this cluster size"); goto out; }
    u64 on = v.nclus;
    rec = fs_alloc(v.recsize); if (!rec) { fs_err(d, "out of memory"); goto out; }

    if (nn > on) {
        /* $Bitmap */
        if (rec_io(&v, 6, rec, 0)) goto out;
        if (find_attr(rec, v.recsize, 0x20, 0)) { fs_err(d, "NTFS: $Bitmap has an attribute list (not supported)"); goto out; }
        u8 *ba = find_attr(rec, v.recsize, 0x80, 0);
        if (!ba || !ba[8] || g64(ba + 0x10) || (g16(ba + 0x0C) & 0x8001) || decode_runs(ba, g32(ba + 4), &bl)) { fs_err(d, "NTFS: unexpected $Bitmap"); goto out; }
        u64 ods = g64(ba + 0x30), oal = g64(ba + 0x28);
        u64 nds = (divup(nn, 8) + 7) & ~7ull, nal = divup(nds, v.csize) * v.csize;
        if (ods < divup(on, 8) || oal < ods) { fs_err(d, "NTFS: $Bitmap is too small for the volume"); goto out; }
        bm = fs_alloc(nal); if (!bm) { fs_err(d, "out of memory"); goto out; }
        fs_progress(d, "Growing NTFS", 0, 4);
        if (stream_io(&v, &bl, 0, (u32)ods, bm, 0)) goto out;
        for (u64 c = on; c < nn; c++) setbit(bm, c, 0);           /* the new clusters are free */
        for (u64 c = nn; c < nds * 8; c++) setbit(bm, c, 1);      /* past the end: set, as Windows has them */
        if (nal > oal) {
            /* more clusters for $Bitmap itself: right after its last run if free, else the first free stretch */
            u64 need = (nal - oal) / v.csize, at = NOLCN, after = bl.r[bl.n - 1].lcn + bl.r[bl.n - 1].len;
            u64 run = 0;
            for (u64 c = after; c < nn && run < need; c++) { if (bit(bm, c)) break; run++; }
            if (run >= need) at = after;
            for (u64 c = 0, s = 0, k = 0; at == NOLCN && c < nn; c++) {
                if (bit(bm, c)) { k = 0; continue; }
                if (!k) s = c;
                if (++k == need) at = s;
            }
            if (at == NOLCN) { fs_err(d, "NTFS: no free space for the bigger $Bitmap"); goto out; }
            for (u64 c = at; c < at + need; c++) setbit(bm, c, 1);
            if (rl_add(&bl, oal / v.csize, at, need)) { fs_err(d, "out of memory"); goto out; }
        }
        fs_progress(d, "Growing NTFS", 1, 4);
        if (stream_io(&v, &bl, 0, (u32)nal, bm, 1)) goto out;
        if (nal != oal || nds != ods) {
            if (set_runs(&v, rec, ba, &bl, nal, nds, nds) || rec_io(&v, 6, rec, 1)) goto out;
        }

        /* $BadClus:$Bad, a sparse stream as long as the volume */
        if (rec_io(&v, 8, rec, 0)) goto out;
        if (find_attr(rec, v.recsize, 0x20, 0)) { fs_err(d, "NTFS: $BadClus has an attribute list (not supported)"); goto out; }
        u8 *bad = find_attr(rec, v.recsize, 0x80, "$Bad");
        if (!bad || !bad[8] || g64(bad + 0x10) || decode_runs(bad, g32(bad + 4), &badl)) { fs_err(d, "NTFS: unexpected $BadClus"); goto out; }
        u64 blen = badl.n ? badl.r[badl.n - 1].vcn + badl.r[badl.n - 1].len : 0;
        if (blen > nn) { fs_err(d, "NTFS: $BadClus is longer than the volume"); goto out; }
        if (blen < nn && rl_add(&badl, blen, NOLCN, nn - blen)) { fs_err(d, "out of memory"); goto out; }
        u64 binit = g64(bad + 0x38) == g64(bad + 0x30) ? nn * v.csize : g64(bad + 0x38);
        if (set_runs(&v, rec, bad, &badl, nn * v.csize, nn * v.csize, binit) || rec_io(&v, 8, rec, 1)) goto out;
        fs_progress(d, "Growing NTFS", 2, 4);
    }

    /* the boot sector, and its backup in the last sector of the partition */
    p64(v.boot + 0x28, ntsec);
    if (dev_wr(&v, 0, v.bps, v.boot) || dev_wr(&v, new_bytes - v.bps, v.bps, v.boot)) goto out;

    /* mark it dirty: Windows runs chkdsk once at its next start */
    if (rec_io(&v, 3, rec, 0)) goto out;
    u8 *vi = find_attr(rec, v.recsize, 0x70, 0);
    if (!vi || vi[8]) { fs_err(d, "NTFS: no volume information"); goto out; }
    u8 *vv = vi + g16(vi + 0x14);
    p16(vv + 10, (u16)(g16(vv + 10) | 1));
    if (rec_io(&v, 3, rec, 1)) goto out;
    fs_progress(d, "Growing NTFS", 4, 4);
    r = 0;
out:
    rl_free(&bl); rl_free(&badl); fs_free(rec); fs_free(bm);
    nt_close(&v);
    return r;
}

/* before a shrink is queued: would it work at this size? 0 = yes; 1 = no, the free space is too broken up for some
   file's runlist, but it works at *at_least; -1 = no (d->err says why) */
int ntfs_plan(FSDEV *d, u64 new_bytes, u64 *at_least) {
    NT v; int r = -1; *at_least = 0;
    if (nt_open(&v, d)) return -1;
    u64 ntsec = new_bytes / v.bps - 1, nn = ntsec / v.spc;
    if (nt_clean(&v) || nt_hibernated(&v)) goto out;
    if (nn >= v.nclus) { r = 0; goto out; }
    r = nt_shrink(&v, nn, ntsec, new_bytes, at_least);
out:
    nt_close(&v);
    return r;
}
