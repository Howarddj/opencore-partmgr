#!/bin/bash
# build the QEMU test disks (needs sgdisk, mtools, dosfstools, e2fsprogs, ntfs-3g, btrfs-progs, fdisk)
#: boot (ESP with PartMgr as BOOTX64.EFI), data (GPT, real file systems), mbr, blank
set -e
cd "$(dirname "$0")"
EFI=${1:-../PartMgr.efi}
put() { # img partnum fsimg
  local start=$(sgdisk -i "$2" "$1" | awk '/First sector/{print $3}')
  dd if="$3" of="$1" bs=512 seek="$start" conv=notrunc status=none; rm -f "$3"; }
psize() { sgdisk -i "$2" "$1" | awk '/Partition size/{print $3}'; }
rm -f boot.img data.img mbr.img blank.img
truncate -s 64M boot.img; sgdisk -o -n 1:2048:0 -t 1:EF00 -c 1:EFI boot.img
truncate -s $(( $(psize boot.img 1) * 512 )) p.img; mkfs.vfat -F 32 -n OCBOOT p.img >/dev/null
mcopy -i p.img "$EFI" ::/PartMgr.efi
# a UEFI shell to run startup.nsh (some OVMF builds have none): OpenCore's OpenShell.efi as the fallback boot loader
if [ -n "${SHELLEFI:-}" ]; then mmd -i p.img ::/EFI ::/EFI/BOOT; mcopy -i p.img "$SHELLEFI" ::/EFI/BOOT/BOOTX64.EFI; fi
LOAD=""; if [ -n "${MOUSEDRV:-}" ]; then mcopy -i p.img "$MOUSEDRV" ::/Mouse.efi; LOAD='load fs0:\Mouse.efi'; fi
printf '%s\r\n' 'fs0:' "$LOAD" "\\PartMgr.efi ${PMARGS-text}" > startup.nsh; mcopy -i p.img startup.nsh ::/; rm startup.nsh; put boot.img 1 p.img

truncate -s 2G data.img
sgdisk -o -n 1:0:+300M -t 1:0700 -c 1:"Data" -n 2:0:+500M -t 2:8300 -c 2:"arch" -n 3:0:+200M -t 3:8200 -c 3:swap \
          -n 4:0:+400M -t 4:0700 -c 4:"Windows" -n 5:3074048:+200M -t 5:8300 -c 5:btr data.img
truncate -s $(( $(psize data.img 1) * 512 )) p.img; mkfs.vfat -F 32 -n DATAVOL p.img >/dev/null; echo hello > h.txt; mcopy -i p.img h.txt ::/; rm h.txt; put data.img 1 p.img
mkdir -p t/docs; echo "an ext4 test file" > t/docs/readme.txt; seq 1 20000 > t/docs/numbers.txt
truncate -s $(( $(psize data.img 2) * 512 )) p.img; mkfs.ext4 -q -L archroot -d t p.img; rm -rf t; put data.img 2 p.img
truncate -s $(( $(psize data.img 3) * 512 )) p.img; mkswap -q -L swp p.img; put data.img 3 p.img
truncate -s $(( $(psize data.img 4) * 512 )) p.img; mkntfs -q -F -L WIN p.img >/dev/null 2>&1
: > ntfs-files.sha                     # files spread over the NTFS volume (ntfscp: no FUSE needed), for the shrink test
for i in $(seq 1 24); do head -c $(( (i % 5 + 2) * 1048576 + i * 4099 )) /dev/urandom > f.bin; ntfscp -q p.img f.bin /file$i.bin 2>/dev/null
  echo "$(sha256sum < f.bin | cut -d' ' -f1) /file$i.bin" >> ntfs-files.sha; done; rm -f f.bin
put data.img 4 p.img
truncate -s $(( $(psize data.img 5) * 512 )) p.img; mkfs.btrfs -q -L btrvol p.img >/dev/null; put data.img 5 p.img

truncate -s 256M mbr.img; printf 'o\nn\np\n1\n2048\n+100M\nt\nc\nw\n' | fdisk mbr.img >/dev/null 2>&1
truncate -s $((100*1024*1024)) p.img; mkfs.vfat -F 32 -n MBRVOL p.img >/dev/null; dd if=p.img of=mbr.img bs=512 seek=2048 conv=notrunc status=none; rm p.img
truncate -s 128M blank.img
for v in /usr/share/OVMF/OVMF_VARS_4M.fd /usr/share/OVMF/OVMF_VARS.fd /usr/share/edk2/x64/OVMF_VARS.4m.fd; do [ -f "$v" ] && { cp "$v" vars.fd; break; }; done
echo images ok
