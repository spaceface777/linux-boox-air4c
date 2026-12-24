#!/bin/bash
# gnome.sh DIR MODE: starts the real GNOME Shell with the air4c-gnome and
# mutter-air4c packages from DIR, without a screen. MODE is user, gdm (the login screen) or
# initial-setup. See Dockerfile for the container options.
set -uo pipefail
export LANG=C.UTF-8 MODE=$2

if [ "$(id -u)" = 0 ]; then
	set -e
	pacman -U --noconfirm --ask 4 "$1"/{mutter-air4c,air4c-gnome}-[0-9]*.pkg.tar.* > /dev/null

	# The tablet's screen settings, for the screen of this test
	mkdir -p /etc/xdg
	bsdtar -xOf "$1"/air4c-config-*.pkg.tar.* etc/xdg/monitors.xml | sed 's/DSI-1/Meta-0/
		s/<vendor>unknown/<vendor>MetaVendor/; s/<product>unknown/<product>MetaVirtualMonitor/
		s/<serial>unknown/<serial>0x00/; s/38.000/60.000/' > /etc/xdg/monitors.xml

	# Pretend to have the tablet's lights and E Ink controller.
	for light in warm white; do
		mkdir -p /sys/class/backlight/frontlight-$light
		echo 255 > /sys/class/backlight/frontlight-$light/max_brightness
		echo 51 > /sys/class/backlight/frontlight-$light/brightness
	done
	mkdir -p /sys/bus/i2c/drivers/air4c-tcon/1-0034
	install -m666 /dev/null /sys/bus/i2c/drivers/air4c-tcon/1-0034/refresh
	install -m666 /dev/null /sys/bus/i2c/drivers/air4c-tcon/1-0034/quality

	# And a login manager and GDM, which the lock screen needs.
	mkdir -p /etc/dbus-1 /run/dbus
	cat > /etc/dbus-1/system-local.conf <<-EOF
		<busconfig><policy context="mandatory"><allow send_destination="*"/></policy></busconfig>
	EOF
	dbus-daemon --system --fork
	python3 -m dbusmock --system --template logind > /tmp/logind.log 2>&1 &
	gdm=(org.gnome.DisplayManager /org/gnome/DisplayManager/Manager)
	python3 -m dbusmock --system "${gdm[@]}" org.gnome.DisplayManager.Manager > /tmp/gdm.log 2>&1 &
	gdbus wait --system --timeout 10 org.gnome.DisplayManager
	gdbus call --system -d "${gdm[0]}" -o "${gdm[1]}" -m org.freedesktop.DBus.Mock.AddProperty \
		org.gnome.DisplayManager.Manager Version "<'51'>" > /dev/null

	# The cover, which Mutter asks UPower about
	python3 -m dbusmock --system --template upower > /tmp/upower.log 2>&1 &
	gdbus wait --system --timeout 10 org.freedesktop.UPower

	# And the accelerometer, which appears late, with the tablet held upright
	sensor=(net.hadess.SensorProxy /net/hadess/SensorProxy)
	python3 -m dbusmock --system "${sensor[@]}" net.hadess.SensorProxy > /tmp/sensor.log 2>&1 &
	gdbus wait --system --timeout 10 net.hadess.SensorProxy
	gdbus call --system -d "${sensor[0]}" -o "${sensor[1]}" -m org.freedesktop.DBus.Mock.AddProperties \
		net.hadess.SensorProxy "{'HasAccelerometer': <false>, 'AccelerometerOrientation': <'left-up'>}" > /dev/null
	for method in ClaimAccelerometer ReleaseAccelerometer; do
		gdbus call --system -d "${sensor[0]}" -o "${sensor[1]}" -m org.freedesktop.DBus.Mock.AddMethod \
			net.hadess.SensorProxy $method '' '' '' > /dev/null
	done

	useradd -m anna
	chown anna /sys/bus/i2c/drivers/air4c-tcon/1-0034/quality
	install -d -o anna -m700 /run/anna
	exec su anna -c "XDG_RUNTIME_DIR=/run/anna XDG_SESSION_TYPE=wayland MODE=$2 dbus-run-session bash $0 $1 $2 2> /tmp/session.log"
fi

failed=0
js() { # CODE: run it in the shell
	gdbus call --session -d org.gnome.Shell -o /org/gnome/Shell -m org.gnome.Shell.Eval "$1" |
		sed -E "s/^\((true|false), '(.*)'\)$/\2/; s/^\"(.*)\"$/\1/"
}
is() { # NAME ACTUAL EXPECTED
	if [ "$2" = "$3" ]; then
		echo "ok    $MODE: $1"
	else
		echo "FAIL  $MODE: $1: got '$2' instead of '$3'"
		failed=1
	fi
}
running() { # which of the three extensions are on
	js "['air4c@air4c.local', 'touchup@mityax', 'tabula-osk@besho-sho'].map(u => Main.extensionManager.lookup(u)?.state === 1).join(' ')"
}
white() { # is at least 80% of the screen white, within a few seconds? If not, says why.
	local why
	for _ in $(seq 8); do
		sleep 1
		# Without windows, nothing makes the shell draw the background again.
		js "Main.layoutManager._backgroundGroup.first_child?.queue_redraw()" > /dev/null
		gdbus call --session -d org.gnome.Shell.Screenshot -o /org/gnome/Shell/Screenshot \
			-m org.gnome.Shell.Screenshot.Screenshot false false "/tmp/$MODE.png" > /dev/null
		why=$(python3 - "/tmp/$MODE.png" 2>&1 <<-EOF
			import gi, sys
			gi.require_version('GdkPixbuf', '2.0')
			from gi.repository import GdkPixbuf
			p = GdkPixbuf.Pixbuf.new_from_file(sys.argv[1])
			data, row, step = p.get_pixels(), p.get_rowstride(), p.get_n_channels()
			pixels = [data[y * row + x * step:][:3] for y in range(0, p.get_height(), 20) for x in range(0, p.get_width(), 20)]
			white = pixels.count(b'\xff\xff\xff')
			if white < 0.8 * len(pixels): sys.exit(f'{white} of {len(pixels)} points are white')
		EOF
		) && { echo yes; return; }
	done
	tail -n1 <<< "$why"
}
greys() { # FILE: the greys in the middle of the test's grey square, and whether about half of them are white
	python3 - "$1" <<-EOF
		import gi, sys
		gi.require_version('GdkPixbuf', '2.0')
		from gi.repository import GdkPixbuf
		p = GdkPixbuf.Pixbuf.new_from_file(sys.argv[1])
		data, row, step = p.get_pixels(), p.get_rowstride(), p.get_n_channels()
		k = p.get_width() / 930
		dots = [data[y * row + x * step] for y in range(int(450 * k), int(750 * k)) for x in range(int(250 * k), int(550 * k))]
		print(sorted(set(dots)), 0.4 < dots.count(255) / len(dots) < 0.6)
	EOF
}
grey_square() { # show a grey square, and take a picture of the screen itself and a screenshot
	js "globalThis.grey = new imports.gi.St.Widget({style: 'background-color: #808080', x: 200, y: 400, width: 400, height: 400});
		Main.uiGroup.add_child(grey)" > /dev/null
	sleep 1
	js "const {Gio, Shell} = imports.gi;
		const [view] = global.stage.peek_stage_views(), screen = view.get_framebuffer().get_texture();
		const file = Gio.File.new_for_path('/tmp/screen.png').replace(null, false, 0, null);
		Shell.Screenshot.composite_to_stream(screen, 0, 0, screen.get_width(), screen.get_height(), 1,
			null, 0, 0, 1, file, () => file.close(null))" > /dev/null
	gdbus call --session -d org.gnome.Shell.Screenshot -o /org/gnome/Shell/Screenshot \
		-m org.gnome.Shell.Screenshot.Screenshot false false /tmp/screenshot.png > /dev/null
	sleep 2
	js "grey.destroy()" > /dev/null
}
refreshes() { stat -c %s /sys/bus/i2c/drivers/air4c-tcon/1-0034/refresh; } # how many so far
quality() { tail -c1 /sys/bus/i2c/drivers/air4c-tcon/1-0034/quality; } # the last order to the panel
sleeps() { grep -c ' Suspend ' /tmp/logind.log; } # how often the login manager was asked
update() { # NAME PATH PROPERTIES: change properties of one of the stand-ins
	gdbus call --system -d "$1" -o "$2" -m org.freedesktop.DBus.Mock.UpdateProperties "$1" "$3" > /dev/null
}
sensor() { update net.hadess.SensorProxy /net/hadess/SensorProxy "$1"; }
cover() { update org.freedesktop.UPower /org/freedesktop/UPower "{'LidIsClosed': <$1>}"; } # is it closed?
turn() { # ORIENTATION: turn the tablet, and tap the rotate button if it appears
	sensor "{'AccelerometerOrientation': <'$1'>}"
	sleep 1
	js "global.stage.get_children().find(a =>
		a.style_class?.includes('touchup-floating-screen-rotation-button'))?.emit('clicked', 1)" > /dev/null
	sleep 1
}
displays=(-d org.gnome.Mutter.DisplayConfig -o /org/gnome/Mutter/DisplayConfig -m org.gnome.Mutter.DisplayConfig)
rotation() { # 0 is portrait, and 1 the landscape with the fingerprint reader at the top right
	gdbus call --session "${displays[@]}.GetCurrentState" | grep -oP '\[\(0, 0, [\d.]+, (uint32 )?\K\d'
}
air4c="Main.extensionManager.lookup('air4c@air4c.local').stateObj"
screen="$air4c._display.on" light="$air4c._features[0]._warm._level > 0"

gnome-shell --headless --virtual-monitor 1860x2480 --unsafe-mode --mode="$MODE" > /tmp/shell.log 2>&1 &
for _ in $(seq 30); do
	sleep 1
	[ "$(js 1 2> /dev/null)" != 1 ] || break
done

is "is running" "$(js Main.sessionMode.currentMode)" "$MODE"
is "screen is at 200%" "$(js "global.display.get_monitor_scale(0)")" 2
case $MODE in
user) extensions="true true true" features=7 ;;
gdm) extensions="true false false" features=5 ;;
initial-setup) extensions="true false false" features=7 ;;
esac
for _ in $(seq 15); do
	[ "$(running)" != "$extensions" ] || break
	sleep 1
done
is "extensions" "$(running)" "$extensions"
[ "$(running)" = "$extensions" ] ||
	js "[...Main.extensionManager._extensions.values()].map(e => e.uuid + ': ' + e.state + ' ' + e.error).join('; ')"
is "all features work" "$(js "$air4c._features.length")" $features
is "has the refresh button" "$(js "!!Main.panel.statusArea['air4c-refresh']")" true
icon="Main.panel.statusArea.a11y?.container.visible ?? false"
is "hides the accessibility icon" "$(js "$icon")" false

js "Main.overview.hide()" > /dev/null
is "screen is white" "$(white)" yes
is "refreshes once at the start" "$(refreshes)" 1

if [ "$MODE" = user ]; then
	sensor "{'HasAccelerometer': <true>}"
	for _ in $(seq 20); do # TouchUp looks every few seconds
		! grep -q ' ClaimAccelerometer' /tmp/sensor.log || break
		sleep 1
	done
	is "uses an accelerometer that appears late" "$(grep -c ' ClaimAccelerometer' /tmp/sensor.log)" 1

	before=$(refreshes)
	js "globalThis.frames = 0; globalThis.counter = global.stage.connect('after-paint', () => frames++);
		Main.panel.statusArea['air4c-refresh'].get_first_child().emit('clicked', 1)" > /dev/null
	sleep 1
	is "the button refreshes" "$(refreshes)" $((before + 1))
	is "a refresh comes with a new picture" "$(js "global.stage.disconnect(counter); frames > 0")" true
	is "animations are off" "$(gsettings get org.gnome.desktop.interface enable-animations)" false

	js "globalThis.finger = global.stage.context.get_backend().get_default_seat().create_virtual_device(
		imports.gi.Clutter.InputDeviceType.TOUCHSCREEN_DEVICE)" > /dev/null
	for y in 600 600 10 10; do # on the desktop, then on the top bar
		js "finger.notify_touch_down(imports.gi.GLib.get_monotonic_time(), 0, 150, $y)" > /dev/null
		js "finger.notify_touch_up(imports.gi.GLib.get_monotonic_time(), 0)" > /dev/null
	done
	sleep 2
	is "tapping twice does not lock" "$(js Main.sessionMode.currentMode)" user
	js "import('resource:///org/gnome/shell/ui/modalDialog.js').then(({ModalDialog}) => {
		globalThis.dialog = new ModalDialog();
		const entry = new imports.gi.St.PasswordEntry({can_focus: true});
		dialog.contentLayout.add_child(entry);
		dialog.setInitialKeyFocus(entry);
		dialog.open();
	})" > /dev/null
	sleep 2
	is "keyboard for passwords in dialogs" "$(js "Main.keyboard.visible")" true
	js "dialog.close()" > /dev/null
	sleep 1

	is "desktop is drawn fast" "$(quality)" 0
	js "Main.screenShield.lock(false)" > /dev/null
	sleep 3
	is "locks" "$(js Main.sessionMode.currentMode)" unlock-dialog
	is "extensions while locked" "$(running)" "$extensions"
	is "hides the accessibility icon while locked" "$(js "$icon")" false
	is "enhances colours while locked" "$(js "Main.uiGroup.get_effects().length")" 1
	is "lock screen blur" "$(js "[...Main.screenShield._dialog._backgroundGroup].map(w => w.get_effect('blur').radius).join()")" 8
	js "Main.screenShield._dialog._ensureAuthPrompt()" > /dev/null
	sleep 1
	is "no keyboard before the prompt is used" \
		"$(js "Main.screenShield._dialog._authPrompt.contains(global.stage.key_focus)")" false
	js "Main.screenShield._wakeUpScreen()" > /dev/null
	is "lock screen is white" "$(white)" yes
	grey_square
	is "lock screen is drawn in 16 shades" "$(quality)" 1
	is "lock screen has no dots" "$(greys /tmp/screen.png)" "[128] False"
	# After a wake-up the panel first refuses orders, and then shows the old picture.
	chmod 444 /sys/bus/i2c/drivers/air4c-tcon/1-0034/quality
	js "Main.uiGroup.queue_redraw()" > /dev/null
	sleep 1
	orders=$(stat -c %s /sys/bus/i2c/drivers/air4c-tcon/1-0034/quality)
	chmod 666 /sys/bus/i2c/drivers/air4c-tcon/1-0034/quality
	sleep 1.5
	orders=$(($(stat -c %s /sys/bus/i2c/drivers/air4c-tcon/1-0034/quality) - orders))
	is "orders the lock screen again after a wake-up" "$((orders > 1))" 1

	chmod 444 /sys/bus/i2c/drivers/air4c-tcon/1-0034/quality
	before=$(refreshes)
	js "Main.screenShield.deactivate(false);
		globalThis.moving = setInterval(() => Main.uiGroup.queue_redraw(), 100);
		setTimeout(() => clearInterval(moving), 1500)" > /dev/null
	sleep 1.4
	chmod 666 /sys/bus/i2c/drivers/air4c-tcon/1-0034/quality
	is "no refresh before the desktop is drawn" "$(refreshes)" "$before"
	sleep 1.6
	is "retries fast mode after unlocking" "$(quality)" 0
	is "one refresh after that" "$(refreshes)" $((before + 1))
	is "unlocks" "$(js Main.sessionMode.currentMode)" user
	js "Main.screenShield.lock(false)" > /dev/null
	sleep .5
	before=$(refreshes)
	js "Main.screenShield.deactivate(false);
		globalThis.moving = setInterval(() => Main.uiGroup.queue_redraw(), 100)" > /dev/null
	sleep 4.5
	is "one refresh also when something keeps moving" "$(refreshes)" $((before + 1))
	js "clearInterval(moving)" > /dev/null
	is "desktop is drawn fast again" "$(quality)" 0
	is "hides the accessibility icon after unlocking" "$(js "$icon")" false

	# The power button (GNOME's settings daemon, which grabs it, is not here) and the cover
	js "globalThis.button = global.display.grab_accelerator('XF86PowerOff', 0)" > /dev/null
	power="Main.shellDBusService._emitAcceleratorActivated(button, null, 0)"
	close="global.backend.emit('lid-is-closed-changed', true)" open="global.backend.emit('lid-is-closed-changed', false)"
	for by in button cover; do
		[ $by = button ] && off=$power on=$power || { off=$close on=$open; }
		js "$off" > /dev/null
		sleep .3
		is "$by: the screen is on until the lock screen is drawn" "$(js "$screen")" true
		sleep 1.5
		is "$by: locks" "$(js Main.screenShield.locked)" true
		is "$by: turns the screen off" "$(js "$screen")" false
		is "$by: does not fade to black" "$(js "Main.screenShield._shortLightbox.opacity")" 0
		is "$by: turns the light on at once" "$(js "$on; $light")" true
		sleep .5
		is "$by: turns the screen on" "$(js "$screen")" true
		js "Main.screenShield.deactivate(false)" > /dev/null
		sleep 2
	done

	# Turning the tablet. The cover keeps portrait and one of the landscapes. The
	# others end when it opens, because Mutter refuses changes while it is closed.
	for want in bottom-up:1:1 right-up:2:0 normal:3:0; do
		IFS=: read -r way turned kept <<< "$want"
		turn "$way"
		is "$way: the rotate button turns the screen" "$(rotation)" "$turned"
		cover true
		sleep 1.5
		is "$way: rotation with the cover closed" "$(rotation)" "$turned"
		is "$way: the cover locks" "$(js Main.sessionMode.currentMode)" unlock-dialog
		cover false
		sleep 1
		is "$way: rotation after opening the cover" "$(rotation)" "$kept"
		js "Main.screenShield.deactivate(false)" > /dev/null
		sleep 4 # until the button works again
	done

	# A lasting change, like from the settings, must be confirmed.
	state=$(gdbus call --session "${displays[@]}.GetCurrentState")
	gdbus call --session "${displays[@]}.ApplyMonitorsConfig" "$(grep -oP '^\(uint32 \K\d+' <<< "$state")" 2 \
		"[(0, 0, 2.0, 1, true, [('Meta-0', '$(grep -oP "'\K[^']+(?=', 1860, 2480)" <<< "$state")', {})])]" {} > /dev/null
	sleep 1
	dialog="Main.layoutManager.modalDialogGroup.get_children().find(a => a.constructor.name === 'DisplayChangeDialog')"
	is "asks whether to keep a lasting rotation" "$(js "[!!$dialog, $(rotation)].join()")" true,1
	js "$dialog._onFailure()" > /dev/null
	sleep 1
	is "turns back if not kept" "$(rotation)" 0

	js "$power" > /dev/null
	js "Main.screenShield.deactivate(false)" > /dev/null
	sleep 2
	is "is not dark after unlocking" "$(js "[$screen, Main.screenShield.locked].join()")" true,false
	is "the login manager leaves the cover to us" \
		"$(grep -c 'Inhibit "handle-lid-switch" "GNOME Shell"' /tmp/logind.log)" 1
	js "$power" > /dev/null
	sleep 27
	is "does not sleep at once" "$(sleeps)" 0
	sleep 6
	is "sleeps after half a minute" "$(sleeps)" 1
	js "Main.screenShield._wakeUpScreen()" > /dev/null
	js "Main.screenShield.deactivate(false)" > /dev/null
	sleep 2

	is "enhances colours" "$(js "Main.uiGroup.get_effects().length")" 1
	grey_square
	is "greys become black and white dots" "$(greys /tmp/screen.png)" "[0, 255] True"
	is "screenshots have real greys" "$(greys /tmp/screenshot.png)" "[128] False"
	js "Main.extensionManager.disableExtension('air4c@air4c.local')" > /dev/null
	sleep 1
	is "can be turned off" "$(js "Main.uiGroup.get_effects().length + ' ' + !!Main.panel.statusArea['air4c-refresh']")" "0 false"
fi
# D-Bus errors are about the login manager and GDM, which are not real here.
is "no errors in the log" "$(grep -E 'Air4C:|JS ERROR: [^G]' /tmp/shell.log | head -5)" ""
exit $failed
