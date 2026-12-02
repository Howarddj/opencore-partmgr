# opencore-partmgr: a partition manager inside OpenCore

A small GParted-style partition editor that runs from the OpenCore picker, so you can fix partitions before any OS
starts. It's one 100 KB UEFI app in `EFI/OC/Tools`: nothing else goes on the ESP.


```
 OpenCore Partition Manager 1.0                                          Disk 1/2 (Tab: next)
 NVMe  476.9 GiB   GPT  512-byte sectors  [OpenCore boot disk]
 [| fat32 |            apfs 300.0 GiB            |      ext4 150.0 GiB      |.....]
  #  Name          FS       Label        Size       Used       Flags / type
  1  EFI           fat32    EFI          300.0 MiB  41.2 MiB   EFI System [OC]
  2                apfs                  300.0 GiB             Apple APFS
  3  arch          ext4     archroot     150.0 GiB  61.5 GiB   Linux filesystem
     unallocated                         26.6 GiB
```

**What it does**
- Every disk the firmware sees (NVMe, SATA, USB, SD), with a layout bar and a list: GPT name, file system, label,
  size, used space, type. File systems recognised: FAT12/16/32, exFAT, NTFS, BitLocker, ext2/3/4, btrfs, XFS, swap,
  LUKS, LVM, APFS, HFS+.
- **N** new partition in free space (1 MiB aligned; size like `20G`, `50%`, `max`; 15 common types), optionally
  formatted FAT32. **D** delete. **R** resize. **T** type. **L** GPT name. **F** format FAT32. **G** new empty GPT.
  **I** details (GUIDs, sectors, attributes).
- Like GParted, nothing is written until **A**pply. Changes are queued, **U** undoes the last one, and Apply lists
  them all before writing. It writes the primary and backup GPT with correct CRCs. If one copy is damaged, it loads
  the other and Apply repairs both.

**What it won't do (by design)**
- **Resize file systems or move partitions.** Resizing keeps the start. A partition can only shrink down to the size
  of the file system inside it, which it reads from the file system's own header. So shrink the file system first
  from its own OS (`diskutil apfs resizeContainer disk0s2 200g`, `resize2fs`, Windows Disk Management), then the
  partition here. After growing a partition, grow its file system from its OS too
  (`diskutil apfs resizeContainer disk0s2 0`, `resize2fs`, Disk Management → Extend).
- **Touch OpenCore's own partition.** Any partition holding `EFI/OC/OpenCore.efi` (and the one it was launched from)
  is marked `[OC]` and can't be deleted, resized, retyped or formatted. That disk can't get a new GPT either.
- **Edit MBR disks.** They are shown read-only. **G** replaces the table with a new GPT.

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
   | Arguments / Comment | empty / anything |
   | FullNvramAccess | false |

3. Reboot and pick **Partition Manager**. `ocvalidate` accepts the entry.

[osxLOQ](https://github.com/Howarddj/osxLOQ)'s OpenCore kit and osxLOQ Setup do both steps for you.

## Build / test

```sh
sudo pacman -S gnu-efi        # Debian/Ubuntu: apt install gnu-efi
make                          # → PartMgr.efi
python3 test/run-tests.py PartMgr.efi OpenCore-1.0.8-RELEASE.zip   # QEMU/OVMF + sgdisk/fsck checks
```

The tests boot it in QEMU with four disks: a GPT disk with FAT32/ext4/swap/NTFS/btrfs, an MBR disk, a blank USB
disk and the ESP. They drive the UI over the serial console: create + format, delete, grow, retype, rename, undo,
apply, a new GPT. Then they check the disks with `sgdisk -v`, `fsck.vfat`, `e2fsck` and `resize2fs`, and launch it
from a real OpenCore 1.0.8 picker. CI runs them on every push, and publishing a `v*` release attaches the binary CI built and tested. Test deps: qemu-system-x86, ovmf, mtools, gdisk, dosfstools, e2fsprogs, ntfs-3g, btrfs-progs, fdisk, python pexpect + pyte.

MIT licence.
