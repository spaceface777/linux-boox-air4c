#!/bin/bash
# changes.sh packages|system|home|setup: run on the tablet, as root. Prints what
# is different from the standard system, as one part of a profile for profile.sh:
#   ssh root@TABLET bash -s packages < changes.sh > PROFILE/packages
#   ssh root@TABLET bash -s system < changes.sh > PROFILE/system.tar.zst
#   ssh root@TABLET bash -s home < changes.sh > PROFILE/home.tar.zst
#   ssh root@TABLET bash -s setup < changes.sh > PROFILE/setup
# It does not see deleted files. Keep the result private: it has passwords.
set -euo pipefail
cd /
base=/.base

case $1 in
packages)
	comm -13 <(pacman -Qqe --dbpath $base/var/lib/pacman 2> /dev/null | sort) <(pacman -Qqe | sort)
	;;
system)
	# Files from packages come back with the packages, unless you changed them.
	# The rest of these the system makes itself, or belongs in "setup".
	changed=$(pacman -Qii | sed -n 's|.*[[:space:]]/\(.*\) \[modified\]$|\1|p')
	rsync -an8 --relative --out-format=%n --compare-dest=$base/ \
		--exclude=/etc/{ca-certificates/extracted,ssl/certs,pacman.d/gnupg} \
		--exclude=/etc/{.pwd.lock,.updated,fstab,ld.so.cache,machine-id} \
		--exclude=/etc/{passwd,shadow,group,gshadow,subuid,subgid}{,-} \
		--exclude=/var/lib/{fwupd,pacman,rmtfs,systemd,upower} \
		--exclude='*.pacnew' \
		etc root usr/local var/lib /nowhere/ |
		grep -vxFf <(pacman -Qlq | sed 's|^/||' | grep -vxF "$changed") |
		tar --xattrs --acls --no-recursion --zstd -cf - -T -
	;;
home)
	tar --xattrs --acls --zstd --exclude='home/*/.cache' --exclude='home/*/.local/share/Trash' -cf - home
	;;
setup)
	# The users. System users can have other numbers on a new system.
	echo '#!/bin/bash -e'
	getent passwd | while IFS=: read -r name _ id _ comment _ shell; do
		password=$(getent shadow "$name" | cut -d: -f2)
		if [ "$id" = 0 ]; then
			printf 'usermod -p %q root\n' "$password"
		elif [ "$id" -ge 1000 ] && [ "$id" -lt 60000 ]; then
			groups=$(id -nG "$name" | tr ' ' '\n' | grep -vx "$name" | paste -sd, || true)
			printf 'useradd -M -u %q -c %q -s %q -G %q -p %q %q\n' \
				"$id" "$comment" "$shell" "$groups" "$password" "$name"
		fi
	done
	;;
esac
