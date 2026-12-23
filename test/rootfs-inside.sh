#!/bin/bash
# Runs inside the started system. See rootfs.sh.
check() { # NAME COMMAND...: the command must succeed
	local name=$1 out
	shift
	if out=$("$@" 2>&1); then
		echo "ok    $name"
	else
		echo "FAIL  $name"
		sed 's/^/      /' <<< "$out" | head -20
	fi
}
is() { [ "$1" = "$2" ] || { echo "got '$1' instead of '$2'"; false; }; }
wait_for() { for _ in $(seq "$TIMEOUT"); do ! "$@" > /dev/null 2>&1 || return 0; sleep 1; done; "$@"; }

echo # after the kernel's messages
services() {
	# There is no modem in QEMU.
	local failed
	failed=$(systemctl --failed --plain --no-legend | cut -d' ' -f1 | grep -vx rmtfs.service)
	[ -z "$failed" ] || { echo "$failed"; journalctl -b -o cat -n 15 $(printf -- '-u %s ' $failed); false; }
}
check "services: nothing failed" services
check "login screen is on" systemctl is-active gdm
check "first setup starts" wait_for pgrep -f gnome-initial-setup
check "network is on" systemctl is-active NetworkManager
check "SSH is off" is "$(systemctl is-enabled sshd)" disabled
check "boot kernel is told that Linux started" test ! -e /boot/tries

binder() { mkdir /tmp/binder && mount -t binder binder /tmp/binder && test -c /tmp/binder/binder; }
check "Waydroid: binder" binder
check "Waydroid: firewall" test -e /proc/net/ip_tables_names

check "Android partitions are read-only" is "$(for p in modemst1 modemst2 fsg; do blockdev --getro /dev/disk/by-partlabel/$p; done | xargs)" "1 1 1"
check "Android partitions are hidden" grep -q UDISKS_IGNORE=1 <(udevadm info /dev/disk/by-partlabel/modemst1)
check "our partition is writable" is "$(blockdev --getro /dev/disk/by-partlabel/rawdump)" 0
check "file system fills the partition" test "$(df --output=size -BG / | tail -1 | tr -dc 0-9)" -ge 9
check "swap in memory" grep -q zram0 /proc/swaps
check "mount options" grep -q 'compress=zstd:4' <(findmnt -no OPTIONS /)

check "clean snapshot is there" is "$(findmnt -no OPTIONS /.base | grep -oE '^ro|subvol=.*' | xargs)" "ro subvol=/@base"
check "clean snapshot cannot be changed" bash -c '! touch /.base/test'
check "no users yet" is "$(awk -F: '$3 >= 1000 && $3 < 60000' /etc/passwd)" ""
check "no passwords" is "$(grep -vE '^[^:]+:!?\*?:' /.base/etc/shadow)" ""
check "nothing personal in the image" is "$(ls -d /.base/etc/ssh/ssh_host_* /.base/etc/pacman.d/gnupg \
	/.base/etc/NetworkManager/system-connections/* /.base/var/lib/rmtfs /.base/var/lib/systemd/random-seed 2> /dev/null)" ""
check "no machine-id in the image" is "$(cat /.base/etc/machine-id)" ""

check "languages to choose from" test "$(locale -a | wc -l)" -gt 300
check "files are as packaged" is "$(pacman -Qkq 2> /dev/null | head -5)" ""
check "clock is not older than the image" test "$(date +%s)" -ge "$(stat -c %Y /usr/lib/clock-epoch)"
check "pacman trusts its packages" wait_for pacman-key --list-keys 9B2C213B21883BB65CE2FB900CF25682E6BA0751
check "pacman trusts our packages" pacman-key --list-keys "linux-boox-air4c packages"
check "pacman keyring setup finished" test -e /etc/pacman.d/gnupg/.populated
check "pacman only takes signed packages" grep -qx PackageRequired <(pacman-conf SigLevel)
check "updates come from our releases" grep -q "^Server = https://github.com/.*/releases/latest/download" <(pacman-conf --repo=air4c)
check "list of our packages is not from the build" test ! -e /var/lib/pacman/sync/air4c.db
check "theme for new users" test -e /etc/skel/.config/gtk-4.0/gtk.css
check "a hang restarts the tablet" is "$(cat /proc/sys/kernel/{hard,soft}lockup_panic | xargs)" "1 1"
check "systemd keeps the watchdog running" is "$(systemctl show -p RuntimeWatchdogUSec --value)" 30s
check "panel goes off while reading" grep -qx 5000 /sys/module/drm_kms_helper/parameters/self_refresh_ms
echo "info  $(uname -r), $(pacman -Qq | wc -l) packages"
echo "info  $(free -m | awk '/Mem/{print $3}') MB of memory used"
sleep 5
echo done
sleep 5 # for the picture
systemctl poweroff
