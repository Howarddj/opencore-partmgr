"""NTFS rounds for fsfuzz.py: mkntfs makes the file system and ntfs-3g (FUSE) fills it, so the MFT, the bitmap and
the files are laid out by a real NTFS driver: fragmented files, sparse files, alternate data streams, hard links,
big directories (index allocation), a fragmented MFT.
Each round grows it with PartMgr's ntfs.c one to three times. After each grow:
  - the new size is in the boot sector and in the backup boot sector (last sector of the partition)
  - the volume is marked dirty (Windows will check it); with that cleared, `ntfsresize --info` must find the cluster
    accounting exact ($Bitmap against every runlist) and the volume as big as it should be
  - everything (contents, sizes, streams, link groups) must match, and the new space must be usable: ntfs-3g
    writes a few hundred MiB into it and the check runs again.
Plus the refusals: hibernated, dirty, an unclean $LogFile and one left by Fast Startup.
Needs root (FUSE mounts)."""
import hashlib, os, random, shutil, struct, subprocess

MIB = 1 << 20
FSTEST = os.environ.get('FSTEST', '/tmp/fstest')

PROFILES = [   # (name, mkntfs options)
    ('4K clusters', ['-c', '4096']),
    ('512-byte clusters', ['-c', '512']),
    ('1K clusters', ['-c', '1024']),
    ('64K clusters', ['-c', '65536']),
    ('4K sectors', ['-s', '4096', '-c', '4096']),
    ('16K clusters', ['-c', '16384']),
]


def sh(cmd, check=True, inp=None):
    r = subprocess.run(cmd, shell=isinstance(cmd, str), capture_output=True, text=True, input=inp)
    if check and r.returncode:
        raise RuntimeError(f'{cmd} -> {r.returncode}\n{r.stdout}\n{r.stderr}')
    return r


class Mount:
    def __init__(self, img, mnt, ro=False):
        self.img, self.mnt, self.ro = img, mnt, ro
    def __enter__(self):
        sh(['ntfs-3g', '-o', 'ro' if self.ro else 'rw', self.img, self.mnt]); return self.mnt
    def __exit__(self, *a):
        sh(['umount', self.mnt])


def populate(mnt, rnd, fill):
    total = shutil.disk_usage(mnt).total
    budget, written, dirs, i = int(total * fill), 0, [''], 0
    while written < budget * 0.6:
        i += 1
        try:
            if rnd.random() < 0.12:
                p = os.path.join(rnd.choice(dirs), f'd{i}'); os.makedirs(os.path.join(mnt, p), exist_ok=True); dirs.append(p); continue
            p = os.path.join(mnt, rnd.choice(dirs), f'f{i}')
            size = rnd.choice([0, 1, 300, 700, 4096, rnd.randrange(1, 300_000), rnd.randrange(1, 3_000_000)])
            with open(p, 'wb') as f: f.write(rnd.randbytes(size))
            written += size
            if rnd.random() < 0.08: os.setxattr(p, 'user.note', rnd.randbytes(rnd.choice([10, 200, 3000])))   # an ADS
            if rnd.random() < 0.05: os.link(p, p + '.hard')
            if rnd.random() < 0.04: os.symlink('target-' + 'x' * rnd.choice([5, 200]), p + '.lnk')
        except OSError:
            break
    for k in range(rnd.randrange(2, 6)):          # sparse and fragmented files
        p = os.path.join(mnt, rnd.choice(dirs), f'sparse{k}')
        try:
            with open(p, 'wb') as f:
                for j in range(rnd.randrange(50, 400)):
                    f.seek(j * 65536 * rnd.randrange(1, 4)); f.write(rnd.randbytes(rnd.choice([512, 4096, 9000])))
        except OSError: break
    try:                                          # interleaved appends: files in hundreds of pieces
        fs_ = [open(os.path.join(mnt, f'frag{k}'), 'wb') for k in range(rnd.randrange(2, 4))]
        for j in range(rnd.randrange(300, 2000)):
            f = fs_[j % len(fs_)]; f.write(rnd.randbytes(rnd.choice([512, 4096, 8192, 70000]))); f.flush(); os.fsync(f.fileno())
        for f in fs_: f.close()
    except OSError: pass
    big = os.path.join(mnt, 'bigdir'); os.makedirs(big, exist_ok=True)
    try:
        for j in range(rnd.randrange(200, 2500)):
            with open(os.path.join(big, f'entry-with-a-long-name-{j:05d}'), 'wb') as f: f.write(str(j).encode())
    except OSError: pass
    mode = rnd.choice(['plain', 'holes', 'mft'])
    st = os.statvfs(mnt); cs = st.f_frsize
    if mode == 'holes':                           # a checkerboard of small files, every other one deleted, then big
        piece = max(2 * cs, 4096)                 # files written into the holes: thousands of runs -> attribute lists
        hd = os.path.join(mnt, 'holes'); os.makedirs(hd, exist_ok=True); n = 0
        try:
            while n < 20000 and shutil.disk_usage(mnt).free > 8 * piece * 64:
                for _ in range(64):
                    with open(os.path.join(hd, f'h{n}'), 'wb') as f: f.write(b'h' * piece)
                    n += 1
        except OSError: pass
        for k in range(0, n, 2):
            try: os.unlink(os.path.join(hd, f'h{k}'))
            except OSError: pass
        try:
            for k in range(2):
                with open(os.path.join(mnt, f'fragholes{k}'), 'wb') as f:
                    left = (n // 4) * piece
                    while left > 0:
                        w = min(left, 1 << 20); f.write(rnd.randbytes(w)); left -= w
        except OSError: pass
        for k in range(1, n, 4):                  # and room to shrink into
            try: os.unlink(os.path.join(hd, f'h{k}'))
            except OSError: pass
    elif mode == 'mft':                           # fill the disk, then make many small files: the MFT grows into
        fillers = []                              # whatever a deleted filler leaves, in pieces
        try:
            while True:
                p = os.path.join(mnt, f'filler{len(fillers)}')
                fillers.append(p)
                with open(p, 'wb') as f: f.write(rnd.randbytes(4 * 1024 * 1024))
        except OSError: pass
        k = fails = 0
        while k < 6000 and fails < 50:
            try:
                with open(os.path.join(mnt, f'm{k:05d}-' + 'n' * 100), 'wb') as f: f.write(b'x' * 600)
                k += 1
            except OSError:
                fails += 1
                if not fillers: break
                p = fillers.pop(rnd.randrange(len(fillers)))
                try: os.unlink(p)
                except OSError: pass
        for p in fillers: os.unlink(p)            # room to shrink into: the MFT's pieces must move
    allf = [os.path.join(dp, n) for dp, dn, fn in os.walk(mnt) for n in fn if 'bigdir' not in dp and 'holes' not in dp and not n.startswith('frag')]
    for p in rnd.sample(allf, len(allf) // 3):
        try: os.unlink(p)
        except OSError: pass
    j = 0
    while written < budget:
        j += 1
        try:
            with open(os.path.join(mnt, rnd.choice(dirs), f'late{j}'), 'wb') as f:
                s = rnd.randrange(1, 4_000_000); f.write(rnd.randbytes(s)); written += s
        except OSError: break
    return mode


def snapshot(mnt):
    snap, inodes = {}, {}
    for dp, dn, fn in os.walk(mnt):
        for n in dn + fn:
            p = os.path.join(dp, n); rel = os.path.relpath(p, mnt)
            st = os.lstat(p)
            ent = [st.st_size, st.st_nlink, os.path.isdir(p)]
            if os.path.islink(p): ent.append(os.readlink(p))
            elif os.path.isfile(p):
                with open(p, 'rb') as f: ent.append(hashlib.sha256(f.read()).hexdigest())
                try: ent.append(sorted((k, os.getxattr(p, k).hex()) for k in os.listxattr(p)))
                except OSError: pass
            inodes.setdefault(st.st_ino, []).append(rel)
            snap[rel] = ent
    return snap, sorted(sorted(v) for v in inodes.values() if len(v) > 1)


def clear_dirty(img):
    r = sh(['ntfsfix', '-d', img], check=False)
    return r.returncode == 0, r.stdout + r.stderr


def check(img, want_clusters):
    """the volume is consistent (cluster accounting) and as big as it should be"""
    r = sh(['ntfsresize', '--info', '--force', '--no-progress-bar', img], check=False)
    out = r.stdout + r.stderr
    bad = [l for l in out.splitlines() if ('ERROR' in l or 'failed' in l.lower()) and 'Volume is full' not in l]
    if 'Accounting clusters' not in out or bad or (r.returncode and 'Volume is full' not in out):
        return False, out
    m = sh(['ntfsinfo', '-m', img], check=False).stdout
    got = [int(l.split(':')[1]) for l in m.splitlines() if 'Volume Size in Clusters' in l]
    if not got or got[0] != want_clusters:
        return False, f'volume has {got} clusters, expected {want_clusters}\n{m}'
    return True, out


def boot(img, at=0, n=512):
    with open(img, 'rb') as f: f.seek(at); return f.read(n)


def probe(img):
    r = sh([FSTEST, img, 'ntfs', 'probe'], check=False)
    kv = dict(x.split('=', 1) for x in r.stdout.split(' ', 4) if '=' in x)
    return int(kv['ok']), int(kv['fs']), int(kv['min']), r.stdout


def fail(i, img, msg):
    print(f'  round {i}: {msg}')
    shutil.copy(img, f'/tmp/fail-ntfs-{i}.img'); shutil.copy(img + '.before', f'/tmp/fail-ntfs-{i}.before.img')
    return False


def ntfs_round(i, rnd, work):
    img = os.path.join(work, 'n.img'); mnt = os.path.join(work, 'mnt'); os.makedirs(mnt, exist_ok=True)
    name, opts = PROFILES[i % len(PROFILES)]
    size = rnd.choice([200, 300, 500, 700]) * MIB + rnd.randrange(0, 64) * 4096
    if os.path.exists(img): os.remove(img)
    with open(img, 'wb') as f: f.truncate(size)
    sh(['mkntfs', '-F', '-Q', '-q'] + opts + [img])
    with Mount(img, mnt): mode = populate(mnt, rnd, rnd.choice([0.3, 0.6, 0.9]))
    with Mount(img, mnt, ro=True): want = snapshot(mnt)
    if len(want[0]) < 10:                         # ntfs-3g, filling a volume to the brim, rarely loses its root listing
        print(f'  round {i}: skipped [{name}, {mode}]: ntfs-3g left {len(want[0])} entries after the fill'); return True
    bps = struct.unpack_from('<H', boot(img), 0x0B)[0]
    spc = boot(img)[0x0D]; spc = spc if spc <= 0x80 else 1 << (256 - spc)
    steps = []
    kinds = rnd.sample(['grow', 'growbig', 'tiny', 'odd'], rnd.randrange(0, 3)) + rnd.sample(['shrink', 'shrinkmin', 'shrinktiny'], rnd.randrange(1, 3))
    rnd.shuffle(kinds)
    for kind in kinds:
        ok_, fsb, mn, raw = probe(img)
        if not ok_: return fail(i, img, f'[{name}] probe failed {raw}')
        cur = os.path.getsize(img)
        if kind.startswith('shrink'):
            if mn >= cur - spc * bps: steps.append(f'{kind}:skipped(min {mn >> 20}M)'); continue
            new = mn if kind == 'shrinkmin' else cur - spc * bps if kind == 'shrinktiny' else rnd.randrange(mn, cur)
            new = max(mn, new // bps * bps) + (bps if new // bps * bps < mn else 0)
            new = new // bps * bps
            if new < mn: new += bps
        elif kind == 'grow': new = cur + rnd.randrange(1, 300) * MIB
        elif kind == 'growbig': new = cur * rnd.choice([3, 6, 12])          # $Bitmap needs more clusters
        elif kind == 'tiny': new = cur + rnd.choice([bps, 4096, spc * bps])  # hardly anything
        else: new = cur + rnd.randrange(1, 200) * MIB + rnd.randrange(1, 4096) * bps   # not cluster-aligned
        if new < cur:                             # ask first, as PartMgr does before it queues a shrink
            pr = sh([FSTEST, img, 'ntfs', 'plan', str(new)], check=False)
            kv = dict(x.split('=') for x in pr.stdout.split() if '=' in x)
            if kv.get('plan') == '1':
                steps.append(f'{kind}:{new >> 20}M too fragmented, plan says {int(kv["at_least"]) >> 20}M')
                new = int(kv['at_least'])
            elif kv.get('plan') == '-1' and 'too many pieces' in pr.stderr:
                steps.append(f'{kind}:{new >> 20}M refused by the plan (a file in too many pieces)'); continue
            elif kv.get('plan') != '0':
                return fail(i, img, f'[{name}] {" ".join(steps)} plan {new >> 20}M FAILED: {pr.stdout} {pr.stderr.strip()}')
        shutil.copy(img, img + '.before')
        if new > cur:
            with open(img, 'r+b') as f: f.truncate(new)
        r = sh([FSTEST, img, 'ntfs', 'resize', str(new)], check=False)
        steps.append(f'{kind}:{cur >> 20}M->{new >> 20}M')
        if new < cur and r.returncode == 0:
            kv = dict(x.split('=') for x in r.stdout.split())
            steps[-1] += '[' + ' '.join(f'{k}={v}' for k, v in kv.items() if v != '0' and k != 'moved') + f' {int(kv["moved"]) * spc * bps >> 20}M moved]'
        if r.returncode and 'too many pieces' in r.stderr and new < cur:
            # a fair refusal (free space too broken up): nothing may have changed
            if open(img, 'rb').read() != open(img + '.before', 'rb').read():
                return fail(i, img, f'[{name}] {" ".join(steps)} refused, but the volume CHANGED')
            steps[-1] += '(refused: too fragmented, unchanged)'; continue
        if r.returncode: return fail(i, img, f'[{name}] {" ".join(steps)} resize FAILED: {r.stderr.strip()}')
        if new < cur:
            with open(img, 'r+b') as f: f.truncate(new)
        tsec = new // bps - 1
        b0, b1 = boot(img, 0, bps), boot(img, new - bps, bps)
        if struct.unpack_from('<Q', b0, 0x28)[0] != tsec or b1 != b0:
            return fail(i, img, f'[{name}] {" ".join(steps)}: boot sector / backup wrong')
        if 'Volume is scheduled for check' not in sh(['ntfsresize', '--info', '--no-progress-bar', img], check=False).stdout + \
                sh(['ntfsresize', '--info', '--no-progress-bar', img], check=False).stderr:
            return fail(i, img, f'[{name}] {" ".join(steps)}: not marked dirty')
        ok, out = clear_dirty(img)
        if ok: ok, out = check(img, tsec // spc)
        if not ok: return fail(i, img, f'[{name}] after {" ".join(steps)}: check FAILED\n{out[-2500:]}')
        with Mount(img, mnt, ro=True): got = snapshot(mnt)
        if got != want:
            a, b = want[0], got[0]
            diff = [k for k in set(a) | set(b) if a.get(k) != b.get(k)][:5]
            return fail(i, img, f'[{name}] after {" ".join(steps)}: CONTENT differs: {diff}')
    # use the new space: fill most of it, then check again
    with Mount(img, mnt):
        free = shutil.disk_usage(mnt).free
        try:
            for j in range(64):
                with open(os.path.join(mnt, f'new{j}'), 'wb') as f: f.write(rnd.randbytes(min(free // 80, 32 * MIB)))
        except OSError: pass
    ok, out = check(img, (os.path.getsize(img) // bps - 1) // spc)
    if not ok: return fail(i, img, f'[{name}] after {" ".join(steps)} and writing into the new space: check FAILED\n{out[-2500:]}')
    print(f'  round {i}: ok  [{name}, {mode}] {len(want[0])} entries; {" ".join(steps)}')
    return True


def refusals(work):
    """probe must refuse volumes Windows hasn't left in a clean state"""
    img = os.path.join(work, 'r.img'); mnt = os.path.join(work, 'mnt'); os.makedirs(mnt, exist_ok=True)
    good = True
    def fresh():
        if os.path.exists(img): os.remove(img)
        with open(img, 'wb') as f: f.truncate(64 * MIB)
        sh(['mkntfs', '-F', '-Q', '-q', img])
    def expect(what, word):
        nonlocal good
        ok_, _, _, raw = probe(img)
        r = sh([FSTEST, img, 'ntfs', 'resize', str(os.path.getsize(img))], check=False)
        if ok_ or word not in raw or not r.returncode:
            print(f'  refusal [{what}]: NOT refused: {raw.strip()}'); good = False
        else: print(f'  refusal [{what}]: ok')
    def logpage(major, minor, in_use, flags):
        """write a restart page into $LogFile (as Windows leaves one) at both restart-page slots"""
        out = sh(['ntfsinfo', '-i', '2', '-v', img]).stdout
        lcn = int([l for l in out.splitlines() if l.strip().startswith('0x0') and '\t' in l.strip()][0].split()[1], 16)
        cs = int([l for l in sh(['ntfsinfo', '-m', img]).stdout.splitlines() if 'Cluster Size' in l][0].split(':')[1])
        pg = bytearray(4096)
        pg[0:4] = b'RSTR'; struct.pack_into('<HH', pg, 4, 0x1E, 9)
        struct.pack_into('<IIHhh', pg, 0x10, 4096, 4096, 0x30, minor, major)
        ra = 0x30; struct.pack_into('<QHHHH', pg, ra, 1000, 1, 0xFFFF, in_use, flags)
        usn = 1; struct.pack_into('<H', pg, 0x1E, usn)
        for k in range(1, 9):
            struct.pack_into('<H', pg, 0x1E + 2 * k, struct.unpack_from('<H', pg, k * 512 - 2)[0]); struct.pack_into('<H', pg, k * 512 - 2, usn)
        with open(img, 'r+b') as f:
            for s in (0, 4096): f.seek(lcn * cs + s); f.write(pg)
    fresh()
    with Mount(img, mnt):
        with open(os.path.join(mnt, 'hiberfil.sys'), 'wb') as f: f.write(b'HIBR' + bytes(8000))
    expect('hibernated', 'hibernated')
    fresh(); sh(['ntfsresize', '-f', '-f', '-s', str(60 * MIB), img], check=False, inp='y\n')   # leaves it marked dirty
    expect('marked dirty', 'checked')
    fresh(); logpage(2, 0, 0xFFFF, 2); expect('Fast Startup (log 2.0)', 'Fast Startup')
    fresh(); logpage(1, 1, 0, 0); expect('journal not clean', 'journal')
    fresh(); logpage(1, 1, 0xFFFF, 2)
    ok_, _, _, raw = probe(img)
    if not ok_: print(f'  refusal [clean 1.1 log]: wrongly refused: {raw.strip()}'); good = False
    else: print('  refusal [clean 1.1 log]: accepted, ok')
    fresh()
    with open(img, 'r+b') as f: f.seek(3); f.write(b'-FVE-FS-')
    expect('BitLocker', 'BitLocker')
    return good
