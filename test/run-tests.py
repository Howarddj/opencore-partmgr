#!/usr/bin/env python3
"""PartMgr.efi in QEMU/OVMF: edit real GPT disks through the UI, then check them with sgdisk, fsck and e2fsck.

  python3 run-tests.py [PartMgr.efi] [OpenCore-x.y.z-RELEASE.zip]

With an OpenCore release zip it also boots OpenCore with PartMgr as a Misc -> Tools entry (the way
install-into-efi.sh sets it up) and launches it from the picker.
Needs: qemu-system-x86_64, OVMF, sgdisk, mtools, dosfstools, e2fsprogs, ntfs-3g, btrfs-progs, fdisk, python pexpect + pyte.
"""
import hashlib, os, plistlib, re, shutil, subprocess, sys, tempfile, time, zipfile
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from vm import VM, UP, DOWN, LEFT, ESC, ENTER, TAB

EFI = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, '..', 'PartMgr.efi'))
OCZIP = os.path.abspath(sys.argv[2]) if len(sys.argv) > 2 else None
BK = '\x08'
N = FAILS = 0


def check(cond, what, detail=''):
    global N, FAILS
    N += 1
    print(('ok    ' if cond else 'FAIL  ') + what)
    if not cond:
        FAILS += 1
        if detail: print('      ' + str(detail).replace('\n', '\n      '))


def sh(cmd):
    return subprocess.run(cmd, shell=True, cwd=HERE, capture_output=True, text=True)


def part(img, n):
    out = sh(f'sgdisk -i {n} {img}').stdout
    s = int(re.search(r'First sector: (\d+)', out).group(1)); e = int(re.search(r'Last sector: (\d+)', out).group(1))
    dst = os.path.join(HERE, f'p{n}.img')
    sh(f'dd if={img} of={dst} bs=512 skip={s} count={e - s + 1} status=none')
    return dst, out


def goto(v, text):
    for _ in range(6):
        if text in v.text().split('\n')[1]: return
        v.keys(TAB)
    raise RuntimeError('disk not found: ' + text)


def sel(v, i):
    v.keys(*([UP] * 12)); v.keys(*([DOWN] * i))


SHELL = ''
if OCZIP:   # OpenCore's UEFI shell runs startup.nsh even where OVMF has no shell of its own
    SHELL = os.path.join(HERE, 'Shell.efi')
    open(SHELL, 'wb').write(zipfile.ZipFile(OCZIP).read('X64/EFI/OC/Tools/OpenShell.efi'))


def plain_session():
    print('== PartMgr.efi started from a UEFI shell (text UI), 4 disks (GPT ESP, MBR, blank USB, SATA GPT with fat32/ext4/swap/ntfs/btrfs)')
    r = sh(f'SHELLEFI={SHELL} ./mkimg.sh {EFI}'); check(r.returncode == 0, 'test disks built', r.stderr)
    v = VM(); v.wait_for('OpenCore Partition Manager'); v.pump(quiet=2)
    t = v.text()
    check('Disk 1/4' in t, 'all four disks found', t)
    check('[OC]' in t and '[OpenCore boot disk]' in t, 'the partition it was started from is marked [OC]', t)
    v.keys('d'); check('Protected' in v.text(), 'deleting the [OC] partition is refused', v.text()); v.keys(ENTER)
    v.keys('g'); check('Protected' in v.text(), 'replacing the boot disk\'s table is refused', v.text()); v.keys(ENTER)

    goto(v, 'MBR')
    check('MBRVOL' in v.text() and 'read-only' in v.text(), 'MBR disk listed read-only with its FAT32 label', v.text())

    goto(v, 'TestSSD')
    t = v.text()
    for s in ('DATAVOL', 'archroot', 'swp', 'ntfs', 'btrvol', 'unallocated'):
        check(s in t, f'data disk shows {s}', t)
    sel(v, 6); v.keys('n'); v.typ(BK * 5 + '100M'); v.keys(ENTER); v.keys(ENTER); v.typ('NewFat'); v.keys(ENTER)
    v.keys('y'); v.typ('newvol'); v.keys(ENTER)
    check('fat32*' in v.text() and 'NEWVOL' in v.text(), 'new 100 MiB partition queued with a FAT32 format', v.text())
    sel(v, 3); v.keys('r'); v.typ('50M'); v.keys(ENTER)
    check(re.search(r"can't be smaller than 1[0-9][0-9]\.[0-9] MiB", v.text()), 'shrinking NTFS below what its files need is refused', v.text())
    v.keys(ENTER)
    sel(v, 2); v.keys('d'); v.keys('y')
    sel(v, 1); v.keys('r')
    check('ext4 file system is resized with it' in v.text(), 'ext4 can be resized with its partition', v.text())
    v.typ('max'); v.keys(ENTER)
    check('700.0 MiB' in v.text() and 'with its ext4' in v.text(), 'ext4 partition (and file system) grown into the freed space', v.text())
    sel(v, 4); v.keys('t'); v.typ('10'); v.keys(ENTER)
    sel(v, 0); v.keys('l'); v.typ(BK * 10 + 'Shared'); v.keys(ENTER)
    sel(v, 2); v.keys('f'); v.keys('y'); v.typ('winfat'); v.keys(ENTER)
    v.keys('u'); check('Undone: Format #4' in v.text(), 'undo drops the last operation', v.text())
    v.keys('r'); check('ntfs file system is resized with it' in v.text(), 'NTFS can be resized with its partition', v.text())
    v.typ('max'); v.keys(ENTER)
    check('500.0 MiB' in v.text() and 'with its ntfs' in v.text() and 'Windows will check' in v.text(),
          'NTFS partition (and file system) grown into the free space after it', v.text())
    v.keys('r'); v.typ('200M'); v.keys(ENTER)
    check('Shrinking moves data' in v.text(), 'shrinking NTFS warns about power loss', v.text()); v.keys('y'); v.pump(quiet=3)
    check('500.0 MiB -> 200.0 MiB with its ntfs' in v.text(), 'NTFS shrink planned (nothing written yet) and queued', v.text())
    v.keys('m'); v.keys(BK); v.typ('50M'); v.keys(ENTER); v.keys('y')
    check('Move #4  50.0 MiB to the right' in v.text(), 'shrunk NTFS moved right (overlapping its old place; queued)', v.text())
    sel(v, 0); v.keys('r')
    m = re.search(r'New size: from ([0-9.]+ MiB) to', v.text())
    check(bool(m) and 'fat32 file system is resized with it' in v.text(), 'FAT32 offers a shrink with its file system', v.text())
    v.typ(m.group(1).replace(' MiB', 'M') if m else '280M'); v.keys(ENTER)
    check('Shrinking moves data' in v.text(), 'shrinking warns about power loss', v.text()); v.keys('y')
    # move ext4 left into the space the FAT32 shrink frees (overlapping its old place), and btrfs left after NTFS
    sel(v, 2); v.keys('m')
    check('of free space before it' in v.text() and 'ext4' in v.text(), 'Move offers the free space before and after the partition', v.text())
    v.keys(ENTER); check('Moving copies all' in v.text(), 'moving warns that the data is copied', v.text()); v.keys('y')
    check(re.search(r'Move #2\s+[0-9.]+ MiB to the left', v.text()), 'ext4 partition moved left (queued)', v.text())
    sel(v, 5); v.keys('m'); v.keys(ENTER); v.keys('y')
    check('Move #5  250.0 MiB to the left' in v.text(), 'btrfs partition moved left next to NTFS (queued)', v.text())
    check('11 pending operations' in v.text(), 'eleven operations pending', v.text())
    v.keys('a'); check('Apply 11 operations' in v.text(), 'apply lists the operations', v.text())
    v.keys('y'); v.wait_for('Restart now?'); v.keys('n')
    check('All operations applied' in v.text() and 'Shared' in v.text(), 'applied; the disk is re-read', v.text())

    goto(v, 'QEMU HARDDISK')
    v.keys('g'); v.keys('y'); v.keys('n'); v.keys(ENTER); v.typ('1'); v.keys(ENTER); v.typ('ESP2'); v.keys(ENTER)
    v.keys('y'); v.typ('blankesp'); v.keys(ENTER); v.keys('a'); v.keys('y'); v.wait_for('Restart now?'); v.keys('n')
    check('BLANKESP' in v.text(), 'blank disk: new GPT + EFI System partition + FAT32', v.text())
    v.keys('q'); v.pump(quiet=2)
    check('OpenCore Partition Manager' not in v.text(), 'Q returns to the firmware', v.text())
    v.close()

    print('== checking the written disks')
    r = sh('sgdisk -v data.img'); check('No problems found' in r.stdout, 'data disk: sgdisk -v finds no problems', r.stdout)
    t = sh('sgdisk -p data.img').stdout
    rows = re.findall(r'^\s+(\d+)\s+(\d+)\s+(\d+)\s+\S+ \S+\s+(\w+)\s+(.*)$', t, re.M)
    s2 = (int(rows[0][2]) + 1 + 2047) // 2048 * 2048 if rows else 0      # ext4 moved left, right after the shrunk FAT32
    want = [('2', str(s2), str(s2 + 1433600 - 1), '8300', 'arch'),
            ('4', '2152448', '2562047', '0700', 'Windows'), ('5', '2562048', '2971647', '8302', 'btr'),
            ('6', '3483648', '3688447', '0700', 'NewFat')]
    check(rows[1:] == want and rows[0][0] == '1' and rows[0][1] == '2048' and int(rows[0][2]) < 616447 and rows[0][4] == 'Shared',
          'data disk: table is exactly what was asked for', t)
    p, info = part('data.img', 1); r = sh(f'fsck.vfat -n {p}'); check(r.returncode == 0, 'shrunk FAT32 passes fsck.vfat', r.stdout + r.stderr)
    r = sh(f'mtype -i {p} ::/h.txt'); check(r.stdout.strip() == 'hello', 'shrunk FAT32 still has its file', r.stdout + r.stderr)
    b = open(p, 'rb').read(512); tot = int.from_bytes(b[32:36], 'little') * int.from_bytes(b[11:13], 'little')
    check(tot == os.path.getsize(p), 'FAT32 file system now exactly fills its partition', (tot, os.path.getsize(p)))
    p, _ = part('data.img', 2); r = sh(f'e2fsck -fn {p}'); check(r.returncode == 0, 'moved and grown ext4 is clean', r.stdout)
    r = sh(f'dumpe2fs -h {p}'); bc = re.search(r'Block count:\s+(\d+)', r.stdout); bsz = re.search(r'Block size:\s+(\d+)', r.stdout)
    check(bc and int(bc.group(1)) * int(bsz.group(1)) == os.path.getsize(p), 'ext4 file system now fills its grown partition', r.stdout[:300])
    r = sh(f'debugfs -R "cat /docs/readme.txt" {p}'); check('ext4 test file' in r.stdout, 'ext4 still has its files', r.stdout + r.stderr)
    p, _ = part('data.img', 5); r = sh(f'btrfs check --readonly {p}')
    check(r.returncode == 0, 'moved btrfs passes btrfs check', r.stdout + r.stderr)
    r = sh(f'blkid -o value -s LABEL {p}'); check(r.stdout.strip() == 'btrvol', 'moved btrfs keeps its label', r.stdout)
    p, _ = part('data.img', 4); b = open(p, 'rb').read(512); sz = os.path.getsize(p)
    check(int.from_bytes(b[0x28:0x30], 'little') == sz // 512 - 1, 'NTFS file system now fills its shrunk partition', b[0x28:0x30].hex())
    with open(p, 'rb') as f: f.seek(sz - 512); bk = f.read(512)
    check(bk == b, 'NTFS backup boot sector written to the new last sector')
    check(int.from_bytes(b[0x1C:0x20], 'little') == 2152448, 'moved NTFS: its boot sector has the new start (hidden sectors)', b[0x1C:0x20].hex())
    r = sh(f'ntfsresize --info --no-progress-bar {p}'); check('scheduled for check' in r.stdout + r.stderr, 'NTFS marked for a Windows check', r.stdout)
    sh(f'ntfsfix -d {p}'); r = sh(f'ntfsresize --info --force --no-progress-bar {p}')
    check('Accounting clusters' in r.stdout and 'failed' not in r.stdout.lower() and 'ERROR' not in r.stdout.replace('Volume is full', ''),
          'shrunk NTFS: cluster accounting exact (ntfsresize --info)', r.stdout + r.stderr)
    r = sh(f'ntfsinfo -m {p}'); check('Volume Name: WIN' in r.stdout, 'shrunk NTFS keeps its label', r.stdout[:300])
    bad = [n for h, n in (l.split() for l in open(os.path.join(HERE, 'ntfs-files.sha')))
           if hashlib.sha256(subprocess.run(['ntfscat', p, n], capture_output=True).stdout).hexdigest() != h]
    check(not bad, 'every file on the shrunk NTFS volume is intact', bad)
    for n, lab in ((6, 'NEWVOL'),):
        p, _ = part('data.img', n); r = sh(f'fsck.vfat -n {p}'); check(r.returncode == 0, f'#{n} FAT32 passes fsck.vfat', r.stdout + r.stderr)
        r = sh(f'fatlabel {p}'); check(r.stdout.strip() == lab, f'#{n} FAT32 label {lab}', r.stdout)
    r = sh('sgdisk -v blank.img'); check('No problems found' in r.stdout, 'blank disk: sgdisk -v finds no problems', r.stdout)
    p, info = part('blank.img', 1)
    check('C12A7328-F81F-11D2-BA4B-00A0C93EC93B' in info, 'blank disk: partition is an EFI System partition', info)
    r = sh(f'fsck.vfat -n {p}'); check(r.returncode == 0, 'blank disk: FAT32 passes fsck.vfat', r.stdout + r.stderr)
    r = sh('fdisk -l blank.img'); check('gpt' in r.stdout, 'blank disk: protective MBR written', r.stdout)
    for f in os.listdir(HERE):
        if re.match(r'p\d\.img$', f): os.remove(os.path.join(HERE, f))


def opencore_session():
    print('== inside OpenCore (' + os.path.basename(OCZIP) + '): Misc -> Tools entry, picker, launch, quit')
    z = zipfile.ZipFile(OCZIP); esp = tempfile.mkdtemp()
    global OCV
    OCV = None
    if 'Utilities/ocvalidate/ocvalidate.linux' in z.namelist():
        OCV = os.path.join(esp, '..', 'ocvalidate.' + str(os.getpid()))
        open(OCV, 'wb').write(z.read('Utilities/ocvalidate/ocvalidate.linux')); os.chmod(OCV, 0o755)
    for src, dst in (('X64/EFI/BOOT/BOOTx64.efi', 'EFI/BOOT/BOOTx64.efi'), ('X64/EFI/OC/OpenCore.efi', 'EFI/OC/OpenCore.efi'),
                     ('X64/EFI/OC/Drivers/OpenRuntime.efi', 'EFI/OC/Drivers/OpenRuntime.efi')):
        os.makedirs(os.path.dirname(os.path.join(esp, dst)), exist_ok=True)
        open(os.path.join(esp, dst), 'wb').write(z.read(src))
    os.makedirs(os.path.join(esp, 'EFI/OC/Tools')); shutil.copy(EFI, os.path.join(esp, 'EFI/OC/Tools/PartMgr.efi'))
    c = plistlib.loads(z.read('Docs/Sample.plist'))
    c['ACPI']['Add'] = []; c['Kernel']['Add'] = []; c['Misc']['Entries'] = []; c['Misc']['Tools'] = []
    c['UEFI']['Drivers'] = [dict(d, Enabled=True) for d in c['UEFI']['Drivers'] if d.get('Path') == 'OpenRuntime.efi']
    b = c['Misc']['Boot']; b['PickerMode'] = 'Builtin'; b['ShowPicker'] = True; b['Timeout'] = 0
    c['Misc']['Security'].update(ScanPolicy=0, Vault='Optional', SecureBootModel='Disabled')
    c['UEFI']['Output']['TextRenderer'] = 'SystemText'          # so the serial console shows it
    cp = os.path.join(esp, 'EFI/OC/config.plist'); plistlib.dump(c, open(cp, 'wb'))
    # the Misc -> Tools entry from the README (the same one osxLOQ's update_config.py writes)
    entry = plistlib.load(open(os.path.join(HERE, '..', 'tools-entry.plist'), 'rb'))
    c['Misc']['Tools'] = [dict(entry, Arguments='text')]             # text UI, so the serial console shows it
    plistlib.dump(c, open(cp, 'wb'))
    r = sh(f'{OCV} {cp}') if OCV else None
    if r: check('No issues found' in r.stdout, 'ocvalidate: config with the Tools entry is valid', r.stdout + r.stderr)
    sh('rm -f boot.img && truncate -s 64M boot.img && sgdisk -o -n 1:2048:0 -t 1:EF00 boot.img')
    sh(f'truncate -s {128991 * 512} esp.img && mkfs.vfat -F 32 -n OCESP esp.img && mcopy -s -i esp.img {esp}/EFI ::/ && '
       'dd if=esp.img of=boot.img bs=512 seek=2048 conv=notrunc status=none && rm esp.img')
    shutil.rmtree(esp)
    # OpenCore prints nothing under KVM with QEMU's default CPU model on GitHub's runners: emulate (TCG), as locally
    v = VM(extra_disks=False, kvm=False); v.wait_for('Partition Manager', maxwait=300); v.pump(quiet=2)
    m = re.search(r'(\d)\. Partition Manager', v.text())
    check(bool(m), 'OpenCore lists "Partition Manager" in its picker', v.text())
    v.keys(m.group(1) if m else '2'); v.wait_for('OpenCore Partition Manager'); v.pump(quiet=2)
    check('[OC]' in v.text(), 'launched from OpenCore; OpenCore\'s partition is marked [OC]', v.text())
    v.keys('q'); v.wait_for('Choose the Operating System', maxwait=60)
    check(True, 'Q returns to the OpenCore picker')
    v.close()


def gui_session():
    print('== the graphical UI (OVMF GOP 1280x800), a USB mouse through OpenCore\'s UsbMouseDxe')
    drv = os.path.join(HERE, 'UsbMouseDxe.efi')
    open(drv, 'wb').write(zipfile.ZipFile(OCZIP).read('X64/EFI/OC/Drivers/UsbMouseDxe.efi'))
    r = sh(f'PMARGS="" MOUSEDRV={drv} SHELLEFI={SHELL} ./mkimg.sh {EFI}'); check(r.returncode == 0, 'test disks built', r.stderr)
    from PIL import Image
    from vm import MON, QMP
    for f in (MON, QMP):
        if os.path.exists(f): os.remove(f)
    v = VM(extra=['-vga', 'std', '-monitor', 'unix:' + MON + ',server,nowait', '-qmp', 'unix:' + QMP + ',server,nowait', '-device', 'usb-mouse'])
    time.sleep(35)
    px = lambda img, x, y: Image.open(img).convert('RGB').getpixel((x, y))
    near = lambda a, b: all(abs(p - q) < 24 for p, q in zip(a, b))
    shot = os.path.join(HERE, 'gui1.png'); v.shot(shot)
    check(near(px(shot, 30, 61), (0x0A, 0x84, 0xFF)), 'GUI drawn: the current disk tab is highlighted', px(shot, 30, 61))
    check(near(px(shot, 100, 720), (0x1C, 0x1C, 0x1E)), 'GUI drawn: theme background', px(shot, 100, 720))
    ev = lambda *e: v.qmp('input-send-event', {'events': list(e)})
    pos = [640, 400]                                               # the pointer starts mid-screen; 0.75 px per mouse count
    def moveto(x, y, steps=6):
        dx, dy = (x - pos[0]) * 4 // 3, (y - pos[1]) * 4 // 3
        for _ in range(steps): ev({'type': 'rel', 'data': {'axis': 'x', 'value': dx // steps}}, {'type': 'rel', 'data': {'axis': 'y', 'value': dy // steps}}); time.sleep(0.15)
        pos[0] += (dx // steps * steps) * 3 // 4; pos[1] += (dy // steps * steps) * 3 // 4
        time.sleep(0.6)
    btn = lambda down: ev({'type': 'btn', 'data': {'down': down, 'button': 'left'}})
    moveto(790, 203); btn(True); time.sleep(0.25); btn(False); time.sleep(2)   # the Info button
    shot2 = os.path.join(HERE, 'gui2.png'); v.shot(shot2)
    a = px(shot2, 100, 720)
    check(a[0] < 0x16 and near(px(shot2, 330, 320), (0x2C, 0x2C, 0x2E)), 'clicking Info with the mouse opens the Info dialog over a dimmed screen', (a, px(shot2, 330, 320)))
    v.keys(ENTER); time.sleep(1.5)
    # drag the end of the ext4 partition on the SATA disk to the left: a resize, with the shrink warning
    v.keys(LEFT); time.sleep(1.5); v.keys(DOWN); time.sleep(1.5)
    moveto(503, 145); btn(True); time.sleep(0.5); moveto(380, 150, 10); time.sleep(1)
    shot3 = os.path.join(HERE, 'gui3.png'); v.shot(shot3)
    check(near(px(shot3, 217, 184), (0x0A, 0x84, 0xFF)), 'dragging the handle shows the new size', px(shot3, 217, 184))
    btn(False); time.sleep(5); v.keys('y'); time.sleep(2)
    shot4 = os.path.join(HERE, 'gui4.png'); v.shot(shot4)
    check(near(px(shot4, 1180, 203), (0x0A, 0x84, 0xFF)) and near(px(shot4, 443, 135), (0x2C, 0x2C, 0x2E)),
          'releasing it queues the resize (Apply is lit, free space after the partition)', (px(shot4, 1180, 203), px(shot4, 443, 135)))
    v.keys('u'); time.sleep(1.5)
    # drag the btrfs partition by its move tab into the free space before it
    for _ in range(4): v.keys(DOWN); time.sleep(0.4)
    time.sleep(1); shot4m = os.path.join(HERE, 'gui4m.png'); v.shot(shot4m)
    check(near(px(shot4m, 975, 174), (0xFF, 0xFF, 0xFF)), 'the selected partition shows its move tab', px(shot4m, 975, 174)); os.remove(shot4m)
    moveto(975, 174); btn(True); time.sleep(0.5); moveto(885, 174, 10); time.sleep(1)
    shot5 = os.path.join(HERE, 'gui5.png'); v.shot(shot5)
    check(near(px(shot5, 873, 184), (0x0A, 0x84, 0xFF)), 'dragging a partition along the bar shows the move', px(shot5, 873, 184))
    btn(False); time.sleep(4); v.keys('y'); time.sleep(2)
    shot6 = os.path.join(HERE, 'gui6.png'); v.shot(shot6)
    check(near(px(shot6, 1030, 135), (0x2C, 0x2C, 0x2E)) and near(px(shot6, 875, 160), (0xFF, 0x9F, 0x0A)) and near(px(shot6, 1180, 203), (0x0A, 0x84, 0xFF)),
          'releasing it queues the move (btrfs now right after NTFS)', (px(shot6, 1030, 135), px(shot6, 875, 160), px(shot6, 1180, 203)))
    for f in (shot5, shot6): os.remove(f)
    v.keys('u'); time.sleep(1.5); v.keys('q'); v.pump(quiet=3)
    check('FS0:' in v.text() or 'Shell>' in v.text(), 'Q leaves the GUI and returns to the shell', v.text()[-400:])
    v.close()
    for f in (shot3, shot4): os.remove(f)
    # the light theme
    r = sh(f'PMARGS="theme=light" MOUSEDRV={drv} SHELLEFI={SHELL} ./mkimg.sh {EFI}'); check(r.returncode == 0, 'test disks built', r.stderr)
    for f in (MON, QMP):
        if os.path.exists(f): os.remove(f)
    v = VM(extra=['-vga', 'std', '-monitor', 'unix:' + MON + ',server,nowait', '-qmp', 'unix:' + QMP + ',server,nowait'])
    time.sleep(35)
    shot5 = os.path.join(HERE, 'gui5.png'); v.shot(shot5)
    check(near(px(shot5, 100, 720), (0xFF, 0xFF, 0xFF)) and near(px(shot5, 10, 790), (0xF2, 0xF2, 0xF7)), 'theme=light: the light palette', (px(shot5, 100, 720), px(shot5, 10, 790)))
    v.keys('q'); v.pump(quiet=3)
    os.remove(shot5)
    v.close()
    for f in (shot, shot2, drv): os.remove(f)


plain_session()
if OCZIP: gui_session(); opencore_session()
if SHELL: os.remove(SHELL)
print(f'\n{N - FAILS}/{N} passed')
sys.exit(1 if FAILS else 0)
