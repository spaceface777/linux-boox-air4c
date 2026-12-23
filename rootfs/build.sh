#!/bin/bash
# build.sh: makes build/rootfs.img, using the packages from packages/build.sh.
# Runs in the container from ../Dockerfile, with --privileged -v /dev:/dev.
set -euo pipefail
cd "$(dirname "$0")"
stage=/tmp/stage root=$stage/@ img=../build/rootfs.img
mkdir -p $root $stage/@home

mapfile -t packages < <(grep -v -e '^#' -e '^$' packages)
pacstrap -cG $root "${packages[@]}"
cp -r --no-preserve=mode,ownership files/. $root
mkdir $root/.base

# The tablet trusts the packages from drzee and ours.
for key in /root/arch.key ../packages/air4c.key; do
	name=$root/usr/share/pacman/keyrings/$(basename $key .key)
	gpg --dearmor < $key > $name.gpg
	gpg --show-keys --with-colons $key | awk -F: '/^fpr/ {print $10 ":4:"; exit}' > $name-trusted
done
cat >> $root/etc/pacman.conf <<EOF

[air4c]
Server = https://github.com/spaceface777/linux-boox-air4c/releases/latest/download
EOF

arch-chroot $root systemctl enable gdm NetworkManager systemd-timesyncd \
	power-profiles-daemon pacman-keyring tqftpserv air4c-started
: > $root/etc/machine-id
# The clock never starts before this file's date. Keys are refused if it is too early.
touch $root/usr/lib/clock-epoch
# Our list of packages is from this build, unsigned. The tablet needs the release's.
rm $root/var/lib/pacman/sync/air4c.db

# Share equal files. mkfs then writes everything tightly packed and in one piece,
# with the strongest compression, which reads as fast as the weakest. The tablet
# grows the file system to the size of the partition.
hardlink -q $root/usr
rm -f $img
truncate -s 16G $img
mkfs.btrfs -q -L air4c --sectorsize 4096 --rootdir $stage --subvol @ --subvol @home \
	--compress zstd:15 --shrink $img
mount -o loop $img /mnt
btrfs -q subvolume snapshot -r /mnt/@ /mnt/@base
./shrink.sh /mnt $img
