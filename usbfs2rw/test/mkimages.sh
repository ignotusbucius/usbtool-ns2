#!/usr/bin/env bash
# usbfs2rw host test images (= usbfs2's 5 images + mbr-exfat.img + gpt4k-fat32.img, so FAT32 and exFAT each come on
# MBR and GPT and on 512-byte and 4 KiB sectors). Run ON THE BUILD MACHINE (not in the devkit container: it needs
# dosfstools, mtools, exfatprogs, util-linux sfdisk, e2fsprogs and ntfs-3g's mkntfs), from the usbfs2rw directory:
#     test/mkimages.sh
# Writes test/images/*.img and test/images/manifest.tsv (what host_test expects: scheme, partitions, filesystems,
# every file's size + sha256, every directory's entry count, and each image's own sha256, which host_test re-checks
# after reading to prove nothing wrote to it). Each partition is built as its own file, formatted by the standard
# Linux tool, filled (FAT: mtools, an implementation independent of FatFs; exFAT: build/mkimg/mkimg, a HOST-ONLY
# read-write FatFs build), checked with fsck, then copied into the image with dd. Nothing here touches a real disk.
set -euo pipefail
cd "$(dirname "$0")/.."
OUT=test/images SRC=build/imgsrc TMP=build/imgtmp
rm -rf "$OUT" "$SRC" "$TMP" build/mkimg
mkdir -p "$OUT" "$SRC" "$TMP" build/mkimg
export MTOOLS_SKIP_CHECK=1 LC_ALL=C.UTF-8 SOURCE_DATE_EPOCH=1764000000
gcc -O2 -std=gnu11 -Wall -Wextra -Werror -Wno-format-truncation -Itest/mkimg -Ithird_party/fatfs test/mkimg/mkimg.c third_party/fatfs/ff.c \
    third_party/fatfs/ffunicode.c -o build/mkimg/mkimg
MAN=$OUT/manifest.tsv
: > "$MAN"

src() {    # src <kind> <vol> -> tree in $SRC/<kind>, manifest lines appended
    rm -rf "${SRC:?}/$1"
    python3 -I test/mksrc.py "$1" "$SRC/$1" "$2" >> "$MAN"
}
fat() {    # fat <file> <KiB> <bits> <sector size> <kind> [sectors per cluster]
    mkfs.vfat -C -F "$3" -S "$4" ${6:+-s "$6"} -i 0000ABCD --invariant -n USBFS2 "$1" "$2" > /dev/null
    mcopy -s -i "$1" "$SRC/$5"/* ::/
    fsck.vfat -n "$1" > /dev/null
}
exfat() {  # exfat <file> <bytes> <sector size> <kind>
    truncate -s "$2" "$1"
    mkfs.exfat -q -s "$3" -L EXDATA "$1"
    build/mkimg/mkimg "$1" 0 "$3" $(( $2 / $3 )) "$SRC/$4"
    fsck.exfat -n "$1" > /dev/null
}
put() {    # put <image> <partition file> <start block> <block size>
    dd if="$2" of="$1" bs="$4" seek="$3" conv=notrunc,sparse status=none
}
begin() {  # begin <image> <block> <scheme> <nparts> <nvol>
    printf 'image\t%s\t%s\t%s\t%s\t%s\n' "$1" "$2" "$3" "$4" "$5" >> "$MAN"
}
finish() { # finish <image>
    rm -f "${TMP:?}"/*
    printf 'sha\t%s\nend\n' "$(sha256sum "$OUT/$1" | cut -d' ' -f1)" >> "$MAN"
}

# 1. MBR, one FAT32 partition (type 0x0C) at 1 MiB, 512-byte blocks.
I=$OUT/fat32-mbr.img
truncate -s 64M "$I"
printf 'label: dos\nlabel-id: 0x5553424d\nstart=2048, size=129024, type=c\n' | sfdisk -q "$I"
begin fat32-mbr.img 512 MBR 1 1
printf 'part\t0\tFAT\nvol\t0\tFAT32\n' >> "$MAN"
src small 0
fat "$TMP/p1" $((129024 / 2)) 32 512 small 1
put "$I" "$TMP/p1" 2048 512
finish fat32-mbr.img

# 2. GPT: EFI System FAT16 + Microsoft basic data exFAT, 512-byte blocks.
I=$OUT/gpt-fat16-exfat.img
truncate -s 96M "$I"
printf 'label: gpt\nlabel-id: 5553422D-4653-3200-0000-000000000001\nstart=2048, size=32768, type=C12A7328-F81F-11D2-BA4B-00A0C93EC93B, name="EFI"\nstart=34816, size=150000, type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7, name="DATA"\n' | sfdisk -q "$I"
begin gpt-fat16-exfat.img 512 GPT 2 2
printf 'part\t0\tFAT\npart\t1\texFAT\nvol\t0\tFAT16\nvol\t1\texFAT\n' >> "$MAN"
src tiny 0
src big 1
fat "$TMP/p1" $((32768 / 2)) 16 512 tiny
exfat "$TMP/p2" $((150000 * 512)) 512 big
put "$I" "$TMP/p1" 2048 512
put "$I" "$TMP/p2" 34816 512
finish gpt-fat16-exfat.img

# 3. No partition table ("superfloppy"): FAT12 from sector 0.
I=$OUT/fat12-whole.img
begin fat12-whole.img 512 whole-disk 1 1
printf 'part\t0\tFAT\nvol\t0\tFAT12\n' >> "$MAN"
src tiny 0
fat "$I" 1440 12 512 tiny
finish fat12-whole.img

# 4. MBR: primary NTFS + extended with logical FAT16, ext4, FAT12 (EBR chain).
I=$OUT/mbr-ext.img
truncate -s 64M "$I"
printf 'label: dos\nlabel-id: 0x45585430\nstart=2048, size=32768, type=7\nstart=34816, size=96256, type=5\nstart=36864, size=32768, type=6\nstart=71680, size=16384, type=83\nstart=90112, size=8192, type=1\n' | sfdisk -q "$I"
begin mbr-ext.img 512 MBR 4 2
printf 'part\t0\tNTFS\npart\t1\tFAT\npart\t2\text2/3/4\npart\t3\tFAT\nvol\t0\tFAT16\nvol\t1\tFAT12\n' >> "$MAN"
src small 0
src tiny 1
truncate -s $((32768 * 512)) "$TMP/ntfs"
mkntfs -q -F -f -L NT -p 2048 -H 1 -S 32 "$TMP/ntfs" > /dev/null
truncate -s $((16384 * 512)) "$TMP/ext"
mkfs.ext4 -q -F -E root_owner=0:0 "$TMP/ext"
fat "$TMP/l5" $((32768 / 2)) 16 512 small
fat "$TMP/l7" $((8192 / 2)) 12 512 tiny
put "$I" "$TMP/ntfs" 2048 512
put "$I" "$TMP/l5" 36864 512
put "$I" "$TMP/ext" 71680 512
put "$I" "$TMP/l7" 90112 512
finish mbr-ext.img

# 5. GPT on a 4 KiB-sector drive: FAT16 (4 KiB sectors) + exFAT (4 KiB sectors) with a 300-file directory.
I=$OUT/gpt4k.img
truncate -s 80M "$I"
printf 'label: gpt\nlabel-id: 5553422D-4653-3200-0000-000000000004\nsector-size: 4096\nstart=256, size=8192, type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7, name="F16"\nstart=8448, size=8192, type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7, name="EX"\n' | sfdisk -q --sector-size 4096 "$I"
begin gpt4k.img 4096 GPT 2 2
printf 'part\t0\tFAT\npart\t1\texFAT\nvol\t0\tFAT16\nvol\t1\texFAT\n' >> "$MAN"
src tiny 0
src many 1
fat "$TMP/p1" $((8192 * 4)) 16 4096 tiny 1
exfat "$TMP/p2" $((8192 * 4096)) 4096 many
put "$I" "$TMP/p1" 256 4096
put "$I" "$TMP/p2" 8448 4096
finish gpt4k.img

# 6. MBR, one exFAT partition (type 0x07) at 1 MiB, 512-byte blocks.
I=$OUT/mbr-exfat.img
truncate -s 64M "$I"
printf 'label: dos\nlabel-id: 0x45584d42\nstart=2048, size=129024, type=7\n' | sfdisk -q "$I"
begin mbr-exfat.img 512 MBR 1 1
printf 'part\t0\texFAT\nvol\t0\texFAT\n' >> "$MAN"
src small 0
exfat "$TMP/p1" $((129024 * 512)) 512 small
put "$I" "$TMP/p1" 2048 512
finish mbr-exfat.img

# 7. GPT on a 4 KiB-sector drive: one FAT32 partition with 4 KiB sectors (>= 65525 clusters: 280 MiB, sparse).
I=$OUT/gpt4k-fat32.img
truncate -s 300M "$I"
printf 'label: gpt\nlabel-id: 5553422D-4653-3200-0000-000000000007\nsector-size: 4096\nstart=256, size=72000, type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7, name="F32"\n' | sfdisk -q --sector-size 4096 "$I"
begin gpt4k-fat32.img 4096 GPT 1 1
printf 'part\t0\tFAT\nvol\t0\tFAT32\n' >> "$MAN"
src tiny 0
fat "$TMP/p1" $((72000 * 4)) 32 4096 tiny 1
put "$I" "$TMP/p1" 256 4096
finish gpt4k-fat32.img

rm -rf "$TMP"
chmod a-w "$OUT"/*.img
echo "mkimages: $(grep -c '^image' "$MAN") images, $(grep -c '^file' "$MAN") files -> $MAN"
