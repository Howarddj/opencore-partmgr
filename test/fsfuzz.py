#!/usr/bin/env python3
"""Randomised resize tests for PartMgr's file-system code, run natively (test/fstest.c is built from the same
fat32.c / ext4.c as PartMgr.efi). Each round: make a real file system with the standard Linux tools, fill it with a
random tree (fragmented on purpose, data near the end), resize it (shrink to its minimum, a random shrink, a grow),
then check it with fsck and compare every file, byte for byte, with what was put in.

  python3 test/fsfuzz.py fat32|ext4|ntfs [ROUNDS] [SEED]
"""
import hashlib, os, random, shutil, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
FS = sys.argv[1] if len(sys.argv) > 1 else 'fat32'
ROUNDS = int(sys.argv[2]) if len(sys.argv) > 2 else 20
SEED = int(sys.argv[3]) if len(sys.argv) > 3 else 1
FSTEST = os.environ.get('FSTEST', '/tmp/fstest')
MIB = 1 << 20
fails = 0


def run(cmd, check=True, **kw):
    r = subprocess.run(cmd, shell=isinstance(cmd, str), capture_output=True, text=True, **kw)
    if check and r.returncode:
        raise RuntimeError(f'{cmd} -> {r.returncode}\n{r.stdout}\n{r.stderr}')
    return r


def make_tree(root, rnd, nfiles, maxsize, deep=True):
    files = {}
    dirs = ['']
    for i in range(nfiles):
        if deep and rnd.random() < 0.12:
            parent = rnd.choice(dirs)
            name = rnd.choice(['dir', 'Folder', 'a long directory name with spaces', 'd']) + str(i)
            p = os.path.join(parent, name)
            os.makedirs(os.path.join(root, p), exist_ok=True); dirs.append(p)
            continue
        parent = rnd.choice(dirs)
        name = rnd.choice(['f', 'file', 'A Long File Name.txt', 'x.bin', 'data']) + str(i) + rnd.choice(['', '.dat', '.TXT'])
        size = rnd.choice([0, 1, 511, 512, 4096, rnd.randrange(maxsize), rnd.randrange(maxsize // 8 + 1)])
        data = rnd.randbytes(size)
        with open(os.path.join(root, parent, name), 'wb') as f: f.write(data)
        files[os.path.join(parent, name)] = hashlib.sha256(data).hexdigest()
    # a directory with many entries (spans several clusters / blocks)
    big = os.path.join(root, 'many'); os.makedirs(big, exist_ok=True)
    for i in range(rnd.randrange(50, 400)):
        n = f'entry with a long name number {i}.txt'
        data = str(i).encode() * rnd.randrange(1, 50)
        with open(os.path.join(big, n), 'wb') as f: f.write(data)
        files[os.path.join('many', n)] = hashlib.sha256(data).hexdigest()
    return files


def hashes(root):
    out = {}
    for dp, dn, fn in os.walk(root):
        for n in fn:
            p = os.path.join(dp, n)
            with open(p, 'rb') as f: out[os.path.relpath(p, root)] = hashlib.sha256(f.read()).hexdigest()
    return out


def fstest(img, *a):
    return run([FSTEST, img, FS, *map(str, a)], check=False)


def probe(img):
    r = fstest(img, 'probe')
    kv = dict(x.split('=', 1) for x in r.stdout.split(' ', 4) if '=' in x)
    return int(kv['ok']), int(kv['fs']), int(kv['min']), r.stdout


# ------------------------------------------------------------------ FAT32
def fat_check(img, want):
    r = run(['fsck.vfat', '-n', img], check=False)
    bad = r.returncode != 0 or 'differ' in r.stdout or 'Free cluster summary wrong' in r.stdout
    out = tempfile.mkdtemp()
    x = run(['mcopy', '-s', '-n', '-i', img, '::/*', out], check=False)
    got = hashes(out); shutil.rmtree(out)
    return (not bad and got == want), r.stdout + r.stderr + x.stderr, got


def fat_round(i, rnd, work):
    img = os.path.join(work, 'f.img')
    size = rnd.choice([300, 400, 600, 1100]) * MIB + rnd.randrange(0, 64) * 512
    with open(img, 'wb') as f: f.truncate(size)
    spc = rnd.choice([1, 2, 4, 8, 16, 64])
    if rnd.random() < 0.3:
        run([FSTEST, img, 'fat32', 'mkfs', 'PMKFS'])
    else:
        r = run(['mkfs.vfat', '-F', '32', '-s', str(spc), '-n', 'TESTVOL', img], check=False)
        if r.returncode or not probe(img)[0]:   # that cluster size gives too few clusters for FAT32
            run(['mkfs.vfat', '-F', '32', '-n', 'TESTVOL', img])
    src = tempfile.mkdtemp(dir=work)
    files = make_tree(src, rnd, rnd.randrange(30, 150), rnd.choice([200_000, 2_000_000, 8_000_000]))
    run(['mcopy', '-s', '-i', img] + [os.path.join(src, n) for n in os.listdir(src)] + ['::/'])
    # fragment: delete about half the files, then add more so new data lands further on
    gone = [p for p in files if rnd.random() < 0.5 and not p.startswith('many')]
    for p in gone:
        run(['mdel', '-i', img, '::/' + p.replace(os.sep, '/')], check=False); files.pop(p)
    src2 = tempfile.mkdtemp(dir=work)
    more = make_tree(src2, rnd, rnd.randrange(10, 60), 3_000_000, deep=False)
    run(['mmd', '-i', img, '::/more'])
    run(['mcopy', '-s', '-i', img] + [os.path.join(src2, n) for n in os.listdir(src2)] + ['::/more/'])
    files.update({os.path.join('more', k): v for k, v in more.items()})
    shutil.rmtree(src); shutil.rmtree(src2)
    ok, out, got = fat_check(img, files)
    if not ok: print(f'  round {i}: SETUP not clean?\n{out[:1500]}'); return False
    steps = []
    ok_, fsb, mn, _ = probe(img)
    for kind in rnd.sample(['min', 'shrink', 'grow', 'growbig'], 3):
        ok_, fsb, mn, raw = probe(img)
        if not ok_: print('  probe failed', raw); return False
        if kind == 'min': new = mn
        elif kind == 'shrink': new = mn + rnd.randrange(0, max(1, fsb - mn))
        elif kind == 'grow': new = fsb + rnd.randrange(1, 200) * MIB + rnd.randrange(0, 16) * 512
        else: new = fsb * rnd.choice([2, 3, 5])                      # forces a bigger FAT
        if new > os.path.getsize(img):
            with open(img, 'r+b') as f: f.truncate(new)
        r = fstest(img, 'resize', new)
        steps.append(f'{kind}:{fsb}->{new}')
        if r.returncode:
            if kind in ('min', 'shrink') and new < 65525 * 512:   # legit refusal
                continue
            print(f'  round {i}: resize {kind} {fsb}->{new} failed: {r.stderr}'); return False
        ok, out, got = fat_check(img, files)
        if not ok:
            missing = [k for k in files if got.get(k) != files[k]][:5]
            print(f'  round {i}: after {" ".join(steps)}: fsck/content FAILED\n{out[:2000]}\n  differing: {missing}')
            shutil.copy(img, f'/tmp/fail-fat-{i}.img')
            return False
        with open(img, 'r+b') as f: f.truncate(max(new, 1))
    print(f'  round {i}: ok  ({len(files)} files; {" ".join(steps)})')
    return True


def main():
    global fails
    rnd = random.Random(SEED)
    work = tempfile.mkdtemp()
    if FS == 'ntfs':
        try: fails += not __import__('ntfsfuzz').refusals(work)
        except Exception as e: print(f'  refusals: EXCEPTION {e}'); fails += 1
    for i in range(ROUNDS):
        try:
            good = fat_round(i, rnd, work) if FS == 'fat32' else __import__('ext4fuzz').ext4_round(i, rnd, work) if FS == 'ext4' \
                else __import__('ntfsfuzz').ntfs_round(i, rnd, work)
        except Exception as e:
            print(f'  round {i}: EXCEPTION {e}'); good = False
        fails += not good
    shutil.rmtree(work)
    print(f'{FS}: {ROUNDS - fails}/{ROUNDS} rounds passed')
    sys.exit(1 if fails else 0)


if __name__ == '__main__':
    main()
