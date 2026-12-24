#!/bin/bash
# build.sh [PACKAGE...]: builds all packages, or only the given ones, into
# build/packages, which is also a pacman repository. Runs in the container from
# ../Dockerfile.
set -euo pipefail
cd "$(dirname "$0")"

out=$(realpath ..)/build/packages
sources=$(realpath ..)/build/sources
export PKGDEST=$out SRCDEST BUILDDIR=/tmp/build MAKEFLAGS=-j$(nproc)
install -d -m777 "$PKGDEST" "$sources" /tmp/sources $BUILDDIR

[ -e "$out/air4c.db" ] || repo-add -q "$out/air4c.db.tar.gz"

# Later packages need the earlier ones.
[ $# -gt 0 ] || set -- qrtr rmtfs tqftpserv hexagonrpc iio-sensor-proxy-air4c \
	libfprint-air4c mutter-air4c gnome-shell-air4c air4c-tablet-mode air4c-config air4c-gnome air4c-firmware linux-air4c
for package; do
	echo "== $package"
	pacman -Sy > /dev/null
	# Git refuses folders shared from a Mac or owned by someone else.
	SRCDEST=$sources
	if grep -q git+ "$package/PKGBUILD"; then SRCDEST=/tmp/sources; fi
	(cd "$package" && runuser -u builder -- makepkg -sf --noconfirm)
	mapfile -t files < <(cd "$package" && runuser -u builder -- makepkg --packagelist)
	repo-add -qR "$out/air4c.db.tar.gz" "${files[@]}"
done
