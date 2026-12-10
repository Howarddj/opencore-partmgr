# opencore-partmgr: a partition manager inside OpenCore

A GParted-style partition editor that runs from the OpenCore picker, so you can fix partitions before any OS starts:
create, delete, retype, rename, format, **move** partitions, and **resize them together with their FAT32, ext2/3/4 or NTFS
file systems**.
It's one ~290 KB UEFI app in `EFI/OC/Tools`; nothing else goes on the ESP.

![The main screen](docs/main.png)

![Dragging the end of a partition to resize it](docs/drag.png)

![Dragging a partition's move tab to move it](docs/move.png)

![The light theme](docs/light.png)

**What it does**
- Every disk the firmware sees (NVMe, SATA, USB, SD), with a layout bar and a list: GPT name, file system, label,
  size, used space, type. File systems recognised: FAT12/16/32, exFAT, NTFS, BitLocker, ext2/3/4, btrfs, XFS, swap,
  LUKS, LVM, APFS, HFS+.
- **N** new partition in free space (1 MiB aligned; size like `20G`, `50%`, `max`; 15 common types), optionally
  formatted FAT32. **D** delete. **R** resize. **T** type. **L** GPT name. **F** format FAT32. **G** new empty GPT.
  **I** details (GUIDs, sectors, attributes).
- **Resizing with the file system** for FAT32 and ext2/3/4: grow, or shrink down to what the files need. When
  shrinking, data past the new end is moved first (ext4: data, extent trees, inodes and directory entries; FAT32:
  clusters, chains and directory entries). Growing FAT32 enlarges its FAT if it has to. The dialog shows the smallest
  and largest size the file system allows.
- **NTFS**, grown or shrunk with its partition (written from the on-disk format, not ported from ntfs-3g):
  - Growing extends `$Bitmap` and `$BadClus`.
  - Shrinking first checks that `$Bitmap` matches every file's runlist exactly (else: run `chkdsk /f`; nothing has
    been written yet). It plans every move without writing, so a size that can't work is caught when you queue it,
    not at Apply. Then it moves everything past the new end into free space below it: file data, directories,
    `$LogFile`, `$MFTMirr`, attribute lists, extension records, and the MFT itself except its first extent.
  - If the free space is so broken up that a moved file's list of pieces would no longer fit its MFT record, it
    tells you when you queue the shrink and offers the nearest size that works.
  - Both write the new size into the boot sector and its backup (the partition's last sector) and mark the volume for
    Windows to check once at its next start, as `ntfsresize` does.
  - It refuses a volume Windows didn't shut down cleanly: hibernated, left by **Fast Startup** (turn it off, or use
    Restart instead of Shut down), marked dirty, a `$LogFile` that isn't clean, and BitLocker (resize those from
    Windows).
- **Moving partitions** (**M**, or drag the move tab under the selected partition in the layout bar) into the free space before or after them, e.g.
  to join up the free space a shrink leaves. The data is copied to the new place on Apply, overlapping its old place
  if need be, in an order where no copy overwrites data that hasn't moved yet (several moves, shrinks and grows can
  be queued together). Any file system moves, as the data is copied as it is; FAT12/16/32, exFAT and NTFS also get
  their new start written into their boot sectors (exFAT's checksum included). An OS that boots from a moved
  partition may need its boot entry repaired (Windows: Startup Repair).
- Like GParted, nothing is written until **A**pply. Changes are queued, **U** undoes the last one, and Apply lists
  them all before writing. File systems that shrink are shrunk before the partition table is written; ones that grow
  are grown after it. It writes the primary and backup GPT with correct CRCs. If one copy is damaged, it loads the
  other and Apply repairs both.
- **Graphical UI** with mouse/trackpad support, sized for HiDPI panels (2x above 1900x1150), or a text UI (the
  `text` argument, or when there's no graphics). Every action has a key. Icons for disks (NVMe, SATA, USB, SD),
  partition kinds and actions. **Drag the handle** on the selected partition's end in the layout bar to resize it;
  the new size shows while you drag and snaps to whole MiB, within what the file system allows. **Drag the tab** under
  it (or the partition itself) sideways to move it into free space next to it; a hint above the bar says which can be dragged.
- **Light or dark**, following OpenCore: OpenCanopy's `Chardonnay` picker variant (or a light
  `DefaultBackgroundColor`) gives the light theme, anything else the dark one. `theme=light` / `theme=dark` overrides.

**Mouse / trackpad**: it uses whatever pointer the firmware offers. Many firmwares have none; OpenCore ships
`UsbMouseDxe.efi` and `Ps2MouseDxe.efi` (add them to `UEFI -> Drivers`). I2C laptop trackpads usually have no UEFI
driver: use the keyboard. Help (**H**) shows which pointer it found.

**What it won't do (by design)**
- **Resize other file systems.** Resizing keeps the start (move the partition separately). APFS, HFS+, btrfs and XFS partitions
  can only shrink down to the size of the file system inside (read from its header), so
  shrink the file system from its own OS first (`diskutil apfs resizeContainer disk0s2 200g`, Windows Disk
  Management, ...). After growing one of those, grow the file system from its OS (`diskutil apfs resizeContainer disk0s2 0`, ...).
- **Resize an unclean file system.** ext4 that needs journal recovery, has orphan inodes or errors, or uses
  bigalloc / meta_bg / inline_data / ea_inode / mmp / an external journal, and FAT32 marked dirty, are refused with
  the reason (run `e2fsck -f` / `fsck.vfat` first).
- **Touch OpenCore's own partition.** Any partition holding `EFI/OC/OpenCore.efi` (and the one it was launched from)
  is marked `[OC]` and can't be deleted, resized, retyped or formatted. That disk can't get a new GPT either.
- **Edit MBR disks.** They are shown read-only. **G** replaces the table with a new GPT.

**Power loss**: a shrink moves data and then rewrites the file system's metadata. Data goes to free space first, but a
power cut while the metadata is being written can damage that file system. Moving a partition copies all of it; a
power cut during the copy loses what's on it (as with GParted). Keep backups.

After Apply it offers to restart, because the firmware and OpenCore only see the new layout after a reboot.

## Install

1. Download `PartMgr.efi` from the [latest release](https://github.com/Howarddj/opencore-partmgr/releases/latest) and copy
   it to `EFI/OC/Tools/`.
2. Add this entry to `Misc -> Tools` in `config.plist` (it's also in the release as `tools-entry.plist`):

   | Key | Value |
   |---|---|
   | Name | Partition Manager |
   | Path | PartMgr.efi |
   | Enabled | true |
   | Auxiliary | false (true hides it until you press Space in the picker) |
   | Flavour | Auto |
   | RealPath | **true**, so it knows which partition OpenCore runs from |
   | TextMode | **true** |
   | Arguments | empty; `text` for the text UI, `nomouse` to ignore pointers, `theme=light` or `theme=dark` |
   | Comment | anything |
   | FullNvramAccess | false |

3. Reboot and pick **Partition Manager**. `ocvalidate` accepts the entry.

[osxLOQ](https://github.com/Howarddj/osxLOQ)'s OpenCore kit and osxLOQ Setup do both steps for you.

## Build / test

```sh
sudo pacman -S gnu-efi        # Debian/Ubuntu: apt install gnu-efi
make                          # -> PartMgr.efi
python3 test/run-tests.py PartMgr.efi OpenCore-1.0.8-RELEASE.zip    # QEMU/OVMF end to end

# the file-system code, natively, against real images (same fat32.c / ext4.c / ntfs.c as the .efi)
gcc -DFS_HOST -I. -O1 -fsanitize=address,undefined -o /tmp/fstest test/fstest.c fat32.c ext4.c ntfs.c fsutil.c
MTOOLS_SKIP_CHECK=1 python3 test/fsfuzz.py fat32 20      # mkfs.vfat + mtools, fsck.vfat + byte-for-byte compare
sudo python3 test/fsfuzz.py ext4 18                      # filled by the kernel (loop mount), e2fsck + full compare
sudo python3 test/fsfuzz.py ntfs 12                      # filled by ntfs-3g, ntfsresize --info + full compare
bash test/fixoffset.sh /tmp/fstest                       # a moved FAT/exFAT/NTFS gets its new start (checked by fsck)
```

- **run-tests.py** boots it in QEMU with four disks (a GPT disk with FAT32/ext4/swap/NTFS/btrfs, an MBR disk, a blank
  USB disk, the ESP) and drives the text UI over the serial console: create + format, delete, grow ext4 and NTFS with
  their file systems, shrink NTFS (files spread over it, checked afterwards) and FAT32 with theirs, move ext4 left
  (overlapping its old place) and btrfs left, move the shrunk NTFS right (overlapping; its boot sector gets the new start), retype, rename, undo, apply, a new GPT; then checks the disks with
  `sgdisk -v`, `fsck.vfat`, `e2fsck`, `dumpe2fs` and the files. It clicks through the graphical UI with a USB mouse
  (OpenCore's `UsbMouseDxe`), drags a partition's end to resize it and a partition's move tab to move it, checks the screen in both themes, and launches it from a real OpenCore 1.0.8 picker.
- **fsfuzz.py** runs random rounds of shrink-to-minimum, random shrinks and grows (including ones that need a bigger
  FAT32 FAT or consume ext4's reserved GDT blocks). ext4 covers 9 layouts: default ext4, orphan_file, uninit_bg
  without metadata_csum, 1 KiB blocks, no 64bit/flex_bg, 128-byte inodes, few inodes, ext3 and ext2; the kernel fills
  them with fragmented files, deep extent trees (holes, unwritten extents), xattrs, hard links, symlinks, hashed
  directories. Every round must pass fsck and match every file's contents, mode, size, links, xattrs and targets.
  NTFS covers 512-byte to 64 KiB clusters and 4 KiB sectors, filled by ntfs-3g: fragmented and sparse files, streams,
  hard links, big directories, files in thousands of pieces (attribute lists, extension records) and an MFT in
  hundreds of pieces (itself with an attribute list). Rounds mix shrinks (to the minimum, random, tiny) and grows
  (tiny, odd, 12x). Each must leave the cluster accounting exact (`ntfsresize --info` checks `$Bitmap` against every
  runlist), the boot sector and its backup right, the volume marked for checking, all contents equal and the new
  space writable; a shrink the plan refuses must leave the volume byte-for-byte unchanged. It also checks the
  refusals: hibernated, Fast Startup, dirty, unclean journal, BitLocker. (Windows' own chkdsk can't run in CI.)

CI runs all of it on every push. When `VERSION` in `PartMgr.c` changes on `main` and the tests pass, CI publishes
`v<VERSION>` with the binary it built and tested. Test deps:
qemu-system-x86, ovmf, mtools, gdisk, dosfstools, e2fsprogs, ntfs-3g, btrfs-progs, fdisk, python pexpect, pyte, pillow.

The font is DejaVu Sans (Bitstream Vera licence, `fonts/LICENSE-DejaVu`), rasterised by `tools/mkfont.py` into
`font.h`. Everything else: MIT licence.
