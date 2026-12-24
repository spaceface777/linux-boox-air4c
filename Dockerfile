# Arch Linux for the tablet's processor, to build and test the packages:
#   docker build -t air4c - < Dockerfile
#   mkdir -p build/packages build/sources build/test
#   docker run --rm -v "$PWD:/repo" air4c packages/build.sh
#   docker run --rm -v "$PWD:/repo" air4c make -C boot
#   docker run --rm -v "$PWD:/repo" air4c test/packages.sh build/packages
#   docker run --rm -v "$PWD:/repo:ro" --network none --security-opt apparmor=unconfined --tmpfs /sys/class --tmpfs /sys/bus --tmpfs /sys/power --tmpfs /sys/kernel/irq air4c test/gnome.sh build/packages user
# Only the image steps need mounts. Ask the Docker host for a free loop device.
#   loop=$(docker run --rm --device /dev/loop-control air4c losetup -f | cut -d' ' -f1)
#   mounts="--cap-add SYS_ADMIN --device /dev/btrfs-control --device /dev/loop-control --device $loop"
#   docker run --rm -v "$PWD:/repo" $mounts air4c rootfs/build.sh
#   docker run --rm -v "$PWD:/repo" $mounts air4c test/rootfs.sh disk
#   docker run --rm -v "$PWD:/repo" air4c test/run.sh unpack
# And outside of it, with qemu-system-aarch64:
#   test/run.sh run
#   test/rootfs.sh run

FROM alpine AS bootstrap
ARG URL=https://arch-linux-repo.drzee.net/arch
ADD --checksum=sha256:638edb9a90a1a01aa3ba260cb719a27f809ec733be98b5311629116b18d929cb \
	$URL/extra/os/aarch64/public.key /arch.key
ADD $URL/tarballs/os/aarch64/archlinux-bootstrap-latest-aarch64.tar.zst /arch.tar.zst
ADD $URL/tarballs/os/aarch64/archlinux-bootstrap-latest-aarch64.tar.zst.sig /arch.sig
RUN apk add --no-cache gnupg tar zstd && \
	gpg --dearmor < /arch.key > /arch.gpg && \
	gpgv --keyring /arch.gpg /arch.sig /arch.tar.zst && \
	tar -C /mnt --zstd --numeric-owner -xpf /arch.tar.zst && \
	cp /arch.key /mnt/root.aarch64/root/

FROM scratch
COPY --from=bootstrap /mnt/root.aarch64/ /
# pacman's own checks for free space and its download sandbox fail in Docker.
RUN sed -i 's/^\(CheckSpace\|DownloadUser\)/#\1/' /etc/pacman.conf && \
	pacman-key --init && \
	pacman-key --populate && \
	pacman-key --add /root/arch.key && \
	pacman-key --lsign-key 9B2C213B21883BB65CE2FB900CF25682E6BA0751 && \
	pacman -Syu --noconfirm --needed base-devel \
		`# kernel and boot.img` android-tools bc busybox clang cpio dtc kexec-tools lld llvm \
		`# rootfs` arch-install-scripts btrfs-progs jq \
		`# tests` fprintd gdm gnome-initial-setup ibus-typing-booster libssc libwacom \
		python-dbusmock qemu-hw-display-virtio-gpu qemu-system-aarch64 ttf-atkinson-hyperlegible \
		ttf-jetbrains-mono zram-generator && \
	pacman -Scc --noconfirm
RUN echo 'OPTIONS+=(!debug)' >> /etc/makepkg.conf && \
	useradd -m builder && \
	echo 'builder ALL=(ALL) NOPASSWD: ALL' | install -m440 /dev/stdin /etc/sudoers.d/builder && \
	printf '%s\n' '[air4c]' 'SigLevel = Optional TrustAll' 'Server = file:///repo/build/packages' >> /etc/pacman.conf
WORKDIR /repo
