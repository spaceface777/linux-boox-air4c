#!/bin/bash
# profile.sh PROFILE: makes build/rootfs-profile.img from build/rootfs.img, for
# a tablet that is set up your way from the start. Runs in the container from
# ../Dockerfile, with --privileged -v /dev:/dev.
#
# PROFILE is a folder with any of these. changes.sh makes all but "files".
#   packages          more packages
#   files             a folder to copy over the system
#   system.tar.zst    the same, with owners and permissions
#   home.tar.zst      files to copy into /home
#   setup             a script to run inside the system at the end, for the users
set -euo pipefail
profile=$(realpath "$1")
cd "$(dirname "$0")"
img=../build/rootfs-profile.img root=/tmp/root

cp --sparse=always ../build/rootfs.img $img
truncate -s 32G $img
mkdir $root
mount -o loop,subvol=@,compress-force=zstd:15 $img $root
mount -o subvol=@home "$(findmnt -no SOURCE $root | cut -d'[' -f1)" $root/home
btrfs -q filesystem resize max $root

if [ -e "$profile/packages" ]; then
	mapfile -t packages < <(grep -v -e '^#' -e '^$' "$profile/packages")
	pacstrap -cG $root "${packages[@]}"
	rm $root/var/lib/pacman/sync/air4c.db # as in build.sh
fi
[ ! -e "$profile/files" ] || cp -r --no-preserve=mode,ownership "$profile/files/." $root
for part in system home; do
	[ ! -e "$profile/$part.tar.zst" ] ||
		tar --xattrs --acls --numeric-owner -C $root -xpf "$profile/$part.tar.zst"
done
if [ -e "$profile/setup" ]; then
	install -m755 "$profile/setup" $root/setup
	arch-chroot $root /setup
	rm $root/setup
fi

./shrink.sh $root $img
