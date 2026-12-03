/*
 * ntfs.c - offline NTFS grow (shrink is refused for now), for PartMgr.
 *
 * Written from the on-disk format, not from ntfs-3g, so PartMgr stays MIT. What it does on a grow:
 *   - refuses volumes Windows has not shut down cleanly: marked dirty, hibernated (hiberfil.sys), or left with
 *     cached metadata by Fast Startup ($LogFile restart page 2.0) or an unclean $LogFile; and BitLocker
 *   - extends $Bitmap (new clusters for it if needed; bits past the end of the volume stay set, as Windows keeps them)
 *   - extends the sparse $BadClus:$Bad stream to the new volume size
 *   - writes the new size into the boot sector and its backup in the last sector of the partition
 *   - marks the volume dirty, so Windows checks it once on its next start (as ntfsresize does)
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
    FSDEV *d = v->d; int r = -1; u64 ref = 0;
    u8 *rec = fs_alloc(v->recsize); RL l = { 0 }; u8 *blk = 0;
    if (!rec) { fs_err(d, "out of memory"); return -1; }
    if (rec_io(v, 5, rec, 0)) goto out;
    u8 *ir = find_attr(rec, v->recsize, 0x90, "$I30");
    if (!ir || ir[8]) { fs_err(d, "NTFS: the root directory looks wrong"); goto out; }
    u8 *iv = ir + g16(ir + 0x14); u32 ibs = g32(iv + 8);
    ref = scan_index(iv + 16, g32(ir + 0x10) - 16, "hiberfil.sys");
    u8 *ia = find_attr(rec, v->recsize, 0xA0, "$I30");
    if (!ref && ia && ia[8] && ibs >= 512 && ibs <= 65536) {
        if (decode_runs(ia, g32(ia + 4), &l)) { fs_err(d, "NTFS: the root directory looks wrong"); goto out; }
        u64 sz = g64(ia + 0x30);
        blk = fs_alloc(ibs); if (!blk) { fs_err(d, "out of memory"); goto out; }
        for (u64 o = 0; !ref && o + ibs <= sz; o += ibs) {
            if (stream_io(v, &l, o, ibs, blk, 0)) goto out;
            if (g32(blk) != 0x58444E49 /* INDX */ || fixup(blk, ibs)) continue;
            ref = scan_index(blk + 0x18, ibs - 0x18, "hiberfil.sys");
        }
    }
    r = 0;
    if (ref) {
        if (rec_io(v, ref, rec, 0)) { r = -1; goto out; }
        u8 *da = find_attr(rec, v->recsize, 0x80, 0), h[512];
        fs_set(h, 0, sizeof(h));
        if (da && !da[8]) fs_cpy(h, da + g16(da + 0x14), g32(da + 0x10) < 512 ? g32(da + 0x10) : 512);
        else if (da && g64(da + 0x38) >= 4) {
            rl_free(&l);
            if (decode_runs(da, g32(da + 4), &l) || stream_io(v, &l, 0, 512, h, 0)) { r = -1; goto out; }
        }
        char m[5]; for (int i = 0; i < 4; i++) m[i] = (char)(h[i] >= 'A' && h[i] <= 'Z' ? h[i] + 32 : h[i]); m[4] = 0;
        if (!fs_cmp(m, "hibr", 4)) { fs_err(d, "Windows is hibernated on it: start Windows and shut it down fully, then try again"); r = -1; }
    }
out:
    rl_free(&l); fs_free(rec); fs_free(blk);
    return r;
}

/* ---------------------------------------------------------------- rewriting a non-resident attribute */
/* the attribute `a` (inside rec) gets runlist `l` and these sizes; following attributes move */
static int set_runs(NT *v, u8 *rec, u8 *a, const RL *l, u64 alloc, u64 data, u64 init) {
    u32 mpo = g16(a + 0x20), oldlen = g32(a + 4), used = g32(rec + 0x18), cap = g32(rec + 0x1C);
    u8 mp[1024];
    u32 n = encode_runs(l, mp, sizeof(mp));
    if (!n) { fs_err(v->d, "NTFS: runlist too long"); return -1; }
    u32 newlen = (mpo + n + 7) & ~7u;
    if (used - oldlen + newlen > cap) { fs_err(v->d, "NTFS: no room for the new runlist in its MFT record"); return -1; }
    u8 *after = a + oldlen; u32 tail = used - (u32)(after - rec);
    u8 *t = fs_alloc(tail ? tail : 1); if (!t) { fs_err(v->d, "out of memory"); return -1; }
    fs_cpy(t, after, tail);
    fs_set(a + mpo, 0, newlen - mpo); fs_cpy(a + mpo, mp, n);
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
        inf->min_bytes = inf->fs_bytes;                          /* grow only, for now */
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
    if (ntsec < v.tsec) { fs_err(d, "shrinking NTFS isn't supported yet: shrink it from Windows (Disk Management)"); goto out; }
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
