#!/bin/bash
# shrink.sh MOUNTPOINT IMAGE: cuts the free space off the end of a mounted btrfs
# image, and unmounts it. For build.sh and profile.sh.
set -euo pipefail
btrfs filesystem sync "$1"
size=$(stat -c %s "$2")
while btrfs -q filesystem resize $((size - 32 * 1024 * 1024)) "$1" 2> /dev/null; do
	size=$((size - 32 * 1024 * 1024))
done
fstrim "$1"
umount -R "$1"
truncate -s "$size" "$2"
