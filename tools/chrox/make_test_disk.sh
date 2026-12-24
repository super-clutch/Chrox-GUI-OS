#!/bin/sh
# Chrox 1.0: a test disk that looks like a Windows PC (for the installer tests in QEMU):
#   GPT: 1 ESP 100 MiB (FAT32 with \EFI\Microsoft\Boot\bootmgfw.efi, \EFI\BOOT\BOOTX64.EFI and \EFI\ubuntu\shimx64.efi
#   dummies), 2 Microsoft reserved 16 MiB, 3 "Windows" basic data 1.5 GiB (filled with a pattern), then free space.
# usage: make_test_disk.sh disk.img [size_mib]
set -e
IMG=$1
SIZE=${2:-4096}
rm -f "$IMG"
truncate -s ${SIZE}M "$IMG"
sgdisk -o "$IMG" >/dev/null
sgdisk -n 1:2048:+100M -t 1:ef00 -c 1:"EFI system partition" "$IMG" >/dev/null
sgdisk -n 2:0:+16M -t 2:0c01 -c 2:"Microsoft reserved partition" "$IMG" >/dev/null
sgdisk -n 3:0:+1536M -t 3:0700 -c 3:"Basic data partition" "$IMG" >/dev/null
ESP_START=$(sgdisk -i 1 "$IMG" | awk "/First sector/ {print \$3}")
ESP_END=$(sgdisk -i 1 "$IMG" | awk "/Last sector/ {print \$3}")
WIN_START=$(sgdisk -i 3 "$IMG" | awk "/First sector/ {print \$3}")
ESP_SECTORS=$((ESP_END - ESP_START + 1))
# 512-byte clusters: FAT32 needs at least 65525 clusters (UEFI firmware rejects smaller FAT32 volumes)
mkfs.fat -F 32 -s 1 -n ESP --offset=$ESP_START "$IMG" $((ESP_SECTORS / 2)) >/dev/null
export MTOOLS_SKIP_CHECK=1
M="$IMG@@$((ESP_START * 512))"
mmd -i "$M" ::/EFI ::/EFI/Microsoft ::/EFI/Microsoft/Boot ::/EFI/BOOT ::/EFI/ubuntu
T=$(mktemp -d)
head -c 1200000 /dev/urandom > $T/bootmgfw.efi
head -c 900000 /dev/urandom > $T/bootx64.efi
head -c 950000 /dev/urandom > $T/shimx64.efi
printf "BCD store (dummy)\r\n" > $T/BCD
mcopy -i "$M" $T/bootmgfw.efi ::/EFI/Microsoft/Boot/bootmgfw.efi
mcopy -i "$M" $T/BCD ::/EFI/Microsoft/Boot/BCD
mcopy -i "$M" $T/bootx64.efi ::/EFI/BOOT/BOOTX64.EFI
mcopy -i "$M" $T/shimx64.efi ::/EFI/ubuntu/shimx64.efi
# the "Windows" partition: a pattern at its start and end (the rest stays zero)
head -c $((64 * 1048576)) /dev/urandom | dd of="$IMG" bs=1M seek=$((WIN_START / 2048)) conv=notrunc status=none
WIN_END=$(sgdisk -i 3 "$IMG" | awk "/Last sector/ {print \$3}")
head -c $((8 * 1048576)) /dev/urandom | dd of="$IMG" bs=1M seek=$(((WIN_END + 1) / 2048 - 8)) conv=notrunc status=none
rm -rf $T
sgdisk -p "$IMG" | tail -5
