#!/bin/bash
# After a partition moves, PartMgr writes its new start into the boot sectors that keep one (FAT12/16/32 and NTFS:
# "hidden sectors"; exFAT: "partition offset", which is under the boot-region checksum). Checked here with each
# file system's own tools.  usage: test/fixoffset.sh [fstest binary]
FSTEST=${1:-/tmp/fstest}; T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
pass=0; fail=0
ok() { echo "ok    $1"; pass=$((pass+1)); }
bad() { echo "FAIL  $1"; echo "$2" | head -20; fail=$((fail+1)); }
u32() { od -An -tu4 -j "$2" -N4 "$1" | tr -d ' '; }
u64() { od -An -tu8 -j "$2" -N8 "$1" | tr -d ' '; }
for kind in fat32 fat16 exfat ntfs; do
  img=$T/$kind.img; rm -f "$img"; truncate -s 300M "$img"
  case $kind in
    fat32) mkfs.vfat -F 32 -h 2048 "$img" >/dev/null ;;
    fat16) truncate -s 200M "$img"; mkfs.vfat -F 16 -h 2048 "$img" >/dev/null ;;
    exfat) mkfs.exfat "$img" >/dev/null 2>&1 || { echo "skip  exfat (no mkfs.exfat)"; continue; } ;;
    ntfs) mkntfs -q -F -Q "$img" >/dev/null 2>&1 ;;
  esac
  $FSTEST "$img" "$kind" moved 1234567 2>&1 || { bad "$kind: fs_fix_offset failed"; continue; }
  case $kind in
    fat32) out=$(fsck.vfat -n "$img" 2>&1); [ "$(u32 "$img" 28)" = 1234567 ] && [ "$(u32 "$img" $((6 * 512 + 28)))" = 1234567 ] && \
             ! grep -qi "differ\|error" <<<"$out" && ok "fat32: hidden sectors in the boot sector and its backup; fsck clean" || bad "fat32" "$out" ;;
    fat16) out=$(fsck.vfat -n "$img" 2>&1); [ "$(u32 "$img" 28)" = 1234567 ] && ! grep -qi "error" <<<"$out" && ok "fat16: hidden sectors; fsck clean" || bad "fat16" "$out" ;;
    exfat) out=$(fsck.exfat -n "$img" 2>&1); [ "$(u64 "$img" 64)" = 1234567 ] && [ "$(u64 "$img" $((12 * 512 + 64)))" = 1234567 ] && \
             ! grep -qi "checksum\|corrupt\|error" <<<"$out" && ok "exfat: partition offset in both boot regions, checksums right (fsck)" || bad "exfat" "$out" ;;
    ntfs) bps=512; ts=$(u64 "$img" 40); out=$(ntfsinfo -m "$img" 2>&1)
          [ "$(u32 "$img" 28)" = 1234567 ] && [ "$(u32 "$img" $((ts * bps + 28)))" = 1234567 ] && grep -q "Volume Version" <<<"$out" && \
            ok "ntfs: hidden sectors in the boot sector and its backup; it still opens" || bad "ntfs" "$out" ;;
  esac
done
echo "== fixoffset: $pass/$((pass+fail)) passed"; [ $fail = 0 ]
