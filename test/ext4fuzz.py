"""ext4 rounds for fsfuzz.py: the Linux kernel itself fills the file system (mounted on a loop device), so the
layouts are real ones: directories spread over groups by the Orlov allocator, files fragmented by deletes, holes and
unwritten extents (deep extent trees), xattrs, hard links, fast and slow symlinks, big hashed directories, fifos.
After each resize: e2fsck -fn must be clean, and a snapshot of everything (contents, modes, sizes, link counts,
hard-link groups, xattrs, symlink targets) must match.
Needs root (mount -o loop)."""
import hashlib, os, random, shutil, subprocess, tempfile

MIB = 1 << 20
FSTEST = os.environ.get('FSTEST', '/tmp/fstest')

PROFILES = [
    ('ext4 default', ['-t', 'ext4']),
    ('ext4 orphan_file', ['-t', 'ext4', '-O', 'orphan_file']),
    ('ext4 uninit_bg, no metadata_csum', ['-t', 'ext4', '-O', '^metadata_csum,uninit_bg']),
    ('ext4 1k blocks', ['-t', 'ext4', '-b', '1024']),
    ('ext4 no 64bit, no flex_bg', ['-t', 'ext4', '-O', '^64bit,^flex_bg']),
    ('ext4 128-byte inodes', ['-t', 'ext4', '-I', '128']),
    ('ext4 few inodes', ['-t', 'ext4', '-N', '4096']),
    ('ext3', ['-t', 'ext3']),
    ('ext2', ['-t', 'ext2']),
]


def sh(cmd, check=True):
    r = subprocess.run(cmd, shell=isinstance(cmd, str), capture_output=True, text=True)
    if check and r.returncode:
        raise RuntimeError(f'{cmd} -> {r.returncode}\n{r.stdout}\n{r.stderr}')
    return r


class Mount:
    def __init__(self, img, mnt):
        self.img, self.mnt = img, mnt
    def __enter__(self):
        sh(['mount', '-o', 'loop', self.img, self.mnt]); return self.mnt
    def __exit__(self, *a):
        sh(['umount', self.mnt])


def populate(mnt, rnd, fill):
    dirs = ['']
    total = shutil.disk_usage(mnt).total
    budget = int(total * fill)
    written = 0
    i = 0
    while written < budget * 0.6:
        i += 1
        try:
            if rnd.random() < 0.15:
                p = os.path.join(rnd.choice(dirs), f'd{i}'); os.makedirs(os.path.join(mnt, p), exist_ok=True); dirs.append(p); continue
            p = os.path.join(mnt, rnd.choice(dirs), f'f{i}')
            size = rnd.choice([0, 1, 100, 4096, rnd.randrange(1, 300_000), rnd.randrange(1, 3_000_000)])
            with open(p, 'wb') as f: f.write(rnd.randbytes(size))
            written += size
            if rnd.random() < 0.1: os.setxattr(p, 'user.note', rnd.randbytes(rnd.choice([10, 200, 3000])))
            if rnd.random() < 0.05: os.link(p, p + '.hard')
            if rnd.random() < 0.05: os.symlink('target-' + 'x' * rnd.choice([5, 200]), p + '.lnk')
        except OSError:
            break
    # files with many extents: holes punched, unwritten ranges, written in pieces
    for k in range(rnd.randrange(3, 8)):
        p = os.path.join(mnt, rnd.choice(dirs), f'frag{k}')
        n = rnd.randrange(200, 1500)
        try:
            with open(p, 'wb') as f:
                for j in range(n):
                    f.seek(j * 8192); f.write(rnd.randbytes(4096))
        except OSError: break
        sh(['fallocate', '-o', str(n * 8192), '-l', str(rnd.randrange(1, 20) * MIB), p], check=False)   # unwritten extents
        for j in range(rnd.randrange(5, 40)):                                                            # and holes
            sh(['fallocate', '-p', '-o', str(rnd.randrange(n) * 8192 + 4096 * rnd.randrange(2)), '-l', '4096', p], check=False)
        written += n * 4096
    # a big hashed directory
    big = os.path.join(mnt, 'bigdir'); os.makedirs(big, exist_ok=True)
    try:
        for j in range(rnd.randrange(300, 3000)):
            with open(os.path.join(big, f'entry-with-a-long-name-{j:05d}'), 'wb') as f: f.write(str(j).encode())
        os.mkfifo(os.path.join(mnt, 'afifo'))
    except OSError: pass
    # fragment: delete a third, then write more so data lands all over
    allf = [os.path.join(dp, n) for dp, dn, fn in os.walk(mnt) for n in fn if 'bigdir' not in dp and 'lost+found' not in dp]
    for p in rnd.sample(allf, len(allf) // 3):
        try: os.unlink(p)
        except OSError: pass
    j = 0
    while written < budget:
        j += 1
        p = os.path.join(mnt, rnd.choice(dirs), f'late{j}')
        size = rnd.randrange(1, 4_000_000)
        try:
            with open(p, 'wb') as f: f.write(rnd.randbytes(size))
        except OSError: break
        written += size


def snapshot(mnt):
    snap, inodes = {}, {}
    for dp, dn, fn in os.walk(mnt):
        for n in dn + fn:
            p = os.path.join(dp, n); rel = os.path.relpath(p, mnt)
            if rel.startswith('lost+found'): continue
            st = os.lstat(p)
            ent = [oct(st.st_mode), st.st_size, st.st_nlink, st.st_uid]
            if os.path.islink(p): ent.append(os.readlink(p))
            elif os.path.isfile(p):
                with open(p, 'rb') as f: ent.append(hashlib.sha256(f.read()).hexdigest())
                try: ent.append(sorted((k, os.getxattr(p, k).hex()) for k in os.listxattr(p)))
                except OSError: pass
            inodes.setdefault(st.st_ino, []).append(rel)
            snap[rel] = ent
    groups = sorted(sorted(v) for v in inodes.values() if len(v) > 1)
    return snap, groups


def fsck(img):
    r = sh(['e2fsck', '-fn', img], check=False)
    return r.returncode == 0, r.stdout + r.stderr


def probe(img):
    r = sh([FSTEST, img, 'ext4', 'probe'], check=False)
    kv = dict(x.split('=', 1) for x in r.stdout.split(' ', 4) if '=' in x)
    return int(kv['ok']), int(kv['fs']), int(kv['min']), r.stdout


def ext4_round(i, rnd, work):
    img = os.path.join(work, 'e.img'); mnt = os.path.join(work, 'mnt'); os.makedirs(mnt, exist_ok=True)
    name, opts = PROFILES[i % len(PROFILES)]
    size = rnd.choice([300, 500, 800, 1200]) * MIB
    if os.path.exists(img): os.remove(img)
    with open(img, 'wb') as f: f.truncate(size)
    sh(['mkfs.ext4' if '-t' not in opts else 'mke2fs', '-q', '-F'] + opts + [img])
    with Mount(img, mnt): populate(mnt, rnd, rnd.choice([0.3, 0.6, 0.85]))
    ok, out = fsck(img)
    if not ok: print(f'  round {i} [{name}]: setup not clean (kernel/e2fsck), skipped'); return True
    with Mount(img, mnt): want = snapshot(mnt)
    steps = []
    for kind in rnd.sample(['min', 'shrink', 'grow', 'growbig'], 3):
        ok_, fsb, mn, raw = probe(img)
        if not ok_: print(f'  round {i} [{name}]: probe failed {raw}'); return False
        if kind == 'min': new = mn
        elif kind == 'shrink': new = mn + rnd.randrange(0, max(1, fsb - mn))
        elif kind == 'grow': new = fsb + rnd.randrange(1, 300) * MIB + rnd.randrange(0, 4096) * 1024
        else: new = fsb * rnd.choice([2, 3, 6])
        if new > os.path.getsize(img):
            with open(img, 'r+b') as f: f.truncate(new)
        shutil.copy(img, img + '.before')
        r = sh([FSTEST, img, 'ext4', 'resize', str(new)], check=False)
        steps.append(f'{kind}:{fsb >> 20}M->{new >> 20}M')
        if r.returncode:
            if kind == 'growbig' and 'reserved GDT' in r.stderr: steps[-1] += '(refused: GDT)'; continue
            print(f'  round {i} [{name}]: {" ".join(steps)} resize FAILED: {r.stderr.strip()}')
            shutil.copy(img, f'/tmp/fail-ext4-{i}.img'); shutil.copy(img + '.before', f'/tmp/fail-ext4-{i}.before.img'); open(f'/tmp/fail-ext4-{i}.cmd', 'w').write(str(new)); return False
        ok, out = fsck(img)
        if ok:
            with open(img, 'r+b') as f: f.truncate(max(new, 1))     # the partition really ends here now
            ok, out = fsck(img)
        if not ok:
            print(f'  round {i} [{name}]: after {" ".join(steps)}: e2fsck FAILED\n{out[:2500]}')
            shutil.copy(img, f'/tmp/fail-ext4-{i}.img'); shutil.copy(img + '.before', f'/tmp/fail-ext4-{i}.before.img'); open(f'/tmp/fail-ext4-{i}.cmd', 'w').write(str(new)); return False
        with Mount(img, mnt): got = snapshot(mnt)
        if got != want:
            a, b = want[0], got[0]
            diff = [k for k in set(a) | set(b) if a.get(k) != b.get(k)][:5]
            print(f'  round {i} [{name}]: after {" ".join(steps)}: CONTENT differs: {diff} {[ (a.get(k), b.get(k)) for k in diff[:2]]}')
            shutil.copy(img, f'/tmp/fail-ext4-{i}.img'); shutil.copy(img + '.before', f'/tmp/fail-ext4-{i}.before.img'); open(f'/tmp/fail-ext4-{i}.cmd', 'w').write(str(new)); return False
    print(f'  round {i}: ok  [{name}] {len(want[0])} entries; {" ".join(steps)}')
    return True
