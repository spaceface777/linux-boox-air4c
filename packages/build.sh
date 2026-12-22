#!/bin/bash
# build.sh [PACKAGE...]: builds all packages, or only the given ones, into
# build/packages, which is also a pacman repository. Runs in the container from
# ../Dockerfile.
set -euo pipefail
cd "$(dirname "$0")"

out=$(realpath ..)/build/packages
export PKGDEST=$out SRCDEST=$(realpath ..)/build/sources BUILDDIR=/tmp/build MAKEFLAGS=-j$(nproc)
install -d -m777 "$PKGDEST" "$SRCDEST" $BUILDDIR

[ -e "$out/air4c.db" ] || repo-add -q "$out/air4c.db.tar.gz"
cat >> /etc/pacman.conf <<EOF
[air4c]
SigLevel = Optional TrustAll
Server = file://$out
EOF

# Later packages need the earlier ones.
[ $# -gt 0 ] || set -- qrtr rmtfs tqftpserv hexagonrpc iio-sensor-proxy-air4c \
	libfprint-air4c air4c-tablet-mode air4c-config air4c-gnome air4c-firmware linux-air4c
for package; do
	echo "== $package"
	pacman -Sy > /dev/null
	(cd "$package" && runuser -u builder -- makepkg -sf --noconfirm)
	repo-add -qR "$out/air4c.db.tar.gz" "$(cd "$package" && runuser -u builder -- makepkg --packagelist)"
done
