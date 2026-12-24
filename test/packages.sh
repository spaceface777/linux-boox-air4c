#!/bin/bash
# packages.sh DIR: checks the packages in DIR. It installs them, so run it in
# the container from ../Dockerfile.
set -uo pipefail
export LC_ALL=C
cd "$1"
failed=0

check() { # NAME COMMAND...: the command must succeed
	local name=$1 out
	shift
	if out=$("$@" 2>&1); then
		echo "ok    $name"
	else
		echo "FAIL  $name"
		sed 's/^/      /' <<< "$out" | head -20
		failed=1
	fi
}
is() { [ "$1" = "$2" ] || { echo "got '$1' instead of '$2'"; false; }; }
none() { ! grep .; } # no input

files=(*.pkg.tar.zst)
for p in "${files[@]}"; do
	check "$p: owned by root, normal permissions" none < <(bsdtar -tvf "$p" |
		awk '$3 != "root" || $4 != "root" || $1 ~ /[sStT]/ || ($1 !~ /^l/ && $1 ~ /^.....w|^........w/)')
	check "$p: no stray files" none < <(bsdtar -tf "$p" |
		grep -E '(^|/)(\.claude|\.git|\.DS_Store|[^/]*\.(orig|rej))(/|$)|_$')
done

fw=usr/lib/firmware
firmware=$(bsdtar -tf air4c-firmware-[0-9]*.pkg.tar.*)
for part in \
	air4c-fp/mafp.{mdt,b0{0..7}} \
	ath10k/WCN3990/hw1.0/air4c/{board-2,firmware-5}.bin \
	qcom/a6{19_gmu.bin,30_sqe.fw} \
	qcom/sm6350/onyx/air4c/{a615_zap.{mdt,b0{0..2}},adsp.{mdt,b00,b33},modem.{mdt,b00,b23},wlanmdsp.mbn}; do
	grep -qx "$fw/$part" <<< "$firmware" || missing+=" $part"
done
check "firmware: all parts are there" is "${missing-}" ""

sum() { bsdtar -xOf air4c-firmware-[0-9]*.pkg.tar.* "$fw/$1" | sha256sum | cut -d' ' -f1; }
check "firmware: Wi-Fi calibration" is "$(sum ath10k/WCN3990/hw1.0/air4c/board-2.bin)" \
	6bebcf7ce7df8cc70c63f32bc44e0d9d6ceed9867a97aa55d7721455f18cbc96
check "firmware: Wi-Fi features" is "$(sum ath10k/WCN3990/hw1.0/air4c/firmware-5.bin)" \
	8c06fd9ca78f2befab2bd00728e6fc89cb7abb195c4d453b943fae23a4be8003
check "firmware: last part of the fingerprint app" is "$(sum air4c-fp/mafp.b07)" \
	1fb74cf338f82025f66665059fcf221260b3032f4f786ee599514881fd7b083a

kernel=$(bsdtar -tf linux-air4c-[0-9]*.pkg.tar.*)
for part in boot/{Image,air4c.dtb,cmdline} \
	usr/lib/modules/[^/]*-air4c/kernel/.*/{ath10k_snoc,qcom_q6v5_pas,fastrpc,air4c_qsee}.ko.zst; do
	check "kernel: has ${part##*/}" grep -qx "$part" <<< "$kernel"
done
# The lock screen needs it, and it only comes with CONFIG_PM_DEBUG.
check "kernel: tells what woke the tablet" \
	grep -c pm_wakeup_irq <(bsdtar -xOf linux-air4c-[0-9]*.pkg.tar.* boot/Image)
check "kernel: no links to the build folder" none < <(grep -E '/(build|source)$' <<< "$kernel")

registry=usr/share/qcom/sm6350/Onyx/Air4C/sensors/registry
bsdtar -xf air4c-firmware-[0-9]*.pkg.tar.* -C /tmp $registry
check "sensors: registry is complete" is "$(cat /tmp/$registry/* | jq -s length)" 93
check "sensors: registry matches the tested one" is \
	"$(for f in /tmp/$registry/*; do jq -cS . "$f"; done | sha256sum | cut -d' ' -f1)" 9e34dab8a33fb61c2338eaebfca1bc187ffaa753813f3141f70bf8cdfe8bf459

# The modem must only ever get copies of its partitions.
service=$(bsdtar -xOf rmtfs-[0-9]*.pkg.tar.* usr/lib/systemd/system/rmtfs.service)
check "rmtfs: uses the copies" grep -qx 'ExecStart=/usr/bin/rmtfs -s -o /var/lib/rmtfs' <<< "$service"

# Arch's are installed here. Ours must follow them.
for p in mutter gnome-shell; do
	check "$p: based on Arch's current one" grep -q "^$(pacman -Q $p | sed 's/.*[ :]//')\." \
		<(bsdtar -xOf $p-air4c-[0-9]*.pkg.tar.* .PKGINFO | sed -n 's/^pkgver = //p')
done

check "packages: install" pacman -U --noconfirm --ask 4 "${files[@]}"
check "GNOME defaults: no mistakes" glib-compile-schemas --strict --dry-run /usr/share/glib-2.0/schemas
for font in "Atkinson Hyperlegible" "JetBrains Mono"; do
	check "GNOME defaults: has $font" grep -q "$font" <(fc-match "$font")
done
check "udev rules: no mistakes" udevadm verify /usr/lib/udev/rules.d/*{air4c,hexagonrpc,rmtfs}*.rules
check "services: no mistakes" systemd-analyze verify --man=no \
	/usr/lib/systemd/system/{air4c-started,rmtfs,tqftpserv,hexagonrpcd-adsp-sensorspd,iio-sensor-proxy,fprintd}.service
systemd-hwdb update
check "touchscreen: has a resolution" grep -q 'EVDEV_ABS_35=::12' <(systemd-hwdb query evdev:name:cyttsp5:)
check "pen: known to libwacom" grep -q 'BOOX Note Air 4C Pen' <(libwacom-list-devices)
check "sudo: settings" visudo -cf /etc/sudoers.d/air4c

# Log in with stand-ins for the fingerprint reader.
useradd -mG wheel anna
useradd -m bob
printf '%s\n' anna:right bob:right | chpasswd
cat > /tmp/login.c <<'EOF'
#include <security/pam_appl.h>
#include <stdlib.h>
#include <string.h>
static int answer(int n, const struct pam_message **m, struct pam_response **r, void *password)
{
	*r = calloc(n, sizeof(**r));
	for (int i = 0; i < n; i++)
		if (m[i]->msg_style == PAM_PROMPT_ECHO_OFF)
			(*r)[i].resp = strdup(password);
	return PAM_SUCCESS;
}
int main(int argc, char **argv)
{
	struct pam_conv conv = { answer, argv[3] };
	pam_handle_t *pam;
	return pam_start(argv[1], argv[2], &conv, &pam) || pam_authenticate(pam, 0) || pam_acct_mgmt(pam, 0);
}
EOF
cc -o /tmp/login /tmp/login.c -lpam
login() { # sudo|prompt USER PASSWORD: prints yes or no
	faillock --user "$2" --reset
	case $1 in
	sudo) su "$2" -c "sudo -k; echo $3 | sudo -S true" ;;
	prompt) /tmp/login polkit-1 "$2" "$3" ;;
	esac > /dev/null 2>&1 && echo yes || echo no
}
module=/usr/lib/security/pam_fprintd.so
for finger in absent accepted rejected; do
	case $finger in
	accepted) cp /usr/lib/security/pam_permit.so $module; wrong=yes ;;
	rejected) cp /usr/lib/security/pam_deny.so $module; wrong=no ;;
	*) wrong=no ;;
	esac
	for how in sudo prompt; do
		check "$how, finger $finger, right password" is "$(login $how anna right)" yes
		check "$how, finger $finger, wrong password" is "$(login $how anna wrong)" $wrong
	done
	check "sudo, finger $finger, not an administrator" is "$(login sudo bob right)" no
done
exit $failed
