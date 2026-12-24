#!/bin/bash
# gnome.sh DIR MODE: starts GNOME Shell with our packages for it from DIR,
# without a screen. MODE is user, screens (a second one), lock or sleep (both with
# the real settings daemon), gdm (the login screen) or initial-setup. See
# Dockerfile for the container options.
set -uo pipefail
export LANG=C.UTF-8 MODE=$2

if [ "$(id -u)" = 0 ]; then
	set -e
	pacman -U --noconfirm --ask 4 "$1"/{mutter-air4c,gnome-shell-air4c,air4c-gnome}-[0-9]*.pkg.tar.* > /dev/null

	# The tablet's screen settings, for the screen of this test
	mkdir -p /etc/xdg
	bsdtar -xOf "$1"/air4c-config-*.pkg.tar.* etc/xdg/monitors.xml | sed 's/DSI-1/Meta-0/
		s/<vendor>unknown/<vendor>MetaVendor/; s/<product>unknown/<product>MetaVirtualMonitor/
		s/<serial>unknown/<serial>0x00/; s/38.000/60.000/' > /etc/xdg/monitors.xml
	[ "$2" != screens ] || sed -i 's|</configuration>|<logicalmonitor><x>930</x><y>0</y><scale>1</scale><monitor>\
		<monitorspec><connector>Meta-1</connector><vendor>MetaVendor</vendor><product>MetaVirtualMonitor</product><serial>0x01</serial></monitorspec>\
		<mode><width>1280</width><height>800</height><rate>60.000</rate></mode></monitor></logicalmonitor>&|' /etc/xdg/monitors.xml

	# Pretend to have the tablet's lights and E Ink controller.
	for light in warm white; do
		mkdir -p /sys/class/backlight/frontlight-$light
		echo 255 > /sys/class/backlight/frontlight-$light/max_brightness
		echo 51 > /sys/class/backlight/frontlight-$light/brightness
	done
	mkdir -p /sys/bus/i2c/drivers/air4c-tcon/1-0034
	install -m666 /dev/null /sys/bus/i2c/drivers/air4c-tcon/1-0034/refresh
	install -m666 /dev/null /sys/bus/i2c/drivers/air4c-tcon/1-0034/quality

	# And a login manager, GDM and a fingerprint reader, which the lock screen needs.
	mkdir -p /etc/dbus-1 /run/dbus
	cat > /etc/dbus-1/system-local.conf <<-EOF
		<busconfig><policy context="mandatory"><allow send_destination="*"/></policy></busconfig>
	EOF
	dbus-daemon --system --fork
	python3 -m dbusmock --system --template logind > /tmp/logind.log 2>&1 &
	python3 "$(dirname "$0")/gdm.py" "$2" > /tmp/gdm.log 2>&1 &
	gdbus wait --system --timeout 10 org.gnome.DisplayManager
	gdbus wait --system --timeout 10 org.freedesktop.login1
	mock() { # PATH METHOD ARGUMENTS: tell the login manager's stand-in
		gdbus call --system -d org.freedesktop.login1 -o "/org/freedesktop/login1$1" \
			-m "org.freedesktop.DBus.Mock.$2" "${@:3}" > /dev/null
	}
	mock '' AddMethod org.freedesktop.login1.Manager SuspendWithFlags t '' ''
	mock '' AddMethod org.freedesktop.login1.Manager GetUser u o 'ret = "/org/freedesktop/login1/user/%d" % args[0]'
	mock '' AddSession auto seat0 1001 anna true
	mock /session/auto AddMethod org.freedesktop.login1.Session SetBrightness ssu '' ''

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
	chpasswd <<< anna:right # the login screen hides users without one
	/usr/lib/accounts-daemon > /tmp/accounts.log 2>&1 &
	chown anna /sys/bus/i2c/drivers/air4c-tcon/1-0034/quality /sys/power
	for irq in 1:pm8941_pwrkey 2:hall 3:pm8xxx_rtc_alarm; do
		mkdir /sys/kernel/irq/${irq%:*}
		echo "${irq#*:}" > /sys/kernel/irq/${irq%:*}/actions
	done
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
			pixels = [data[y * row + x * step:y * row + x * step + 3] for y in range(0, p.get_height(), 20) for x in range(0, p.get_width(), 20)]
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
		w, h = p.get_width(), p.get_height()
		half = min(w, h) // 6
		dots = [data[y * row + x * step] for y in range(h // 2 - half, h // 2 + half) for x in range(w // 2 - half, w // 2 + half)]
		print(sorted(set(dots)), 0.4 < dots.count(255) / len(dots) < 0.6)
	EOF
}
even() { # FILE: are the dots of the grey square even under the red, the blue and the green filters?
	python3 - "$1" <<-EOF
		import gi, statistics, sys
		gi.require_version('GdkPixbuf', '2.0')
		from gi.repository import GdkPixbuf
		p = GdkPixbuf.Pixbuf.new_from_file(sys.argv[1])
		data, row, step = p.get_pixels(), p.get_rowstride(), p.get_n_channels()
		left, top = p.get_width() // 2 - 66, p.get_height() // 2 - 66
		# Every 12x12 pixels should have as many white dots of each colour. The filters
		# are (x + y) % 3 in portrait, and the panel is mounted a quarter turn from that.
		blocks = [[data[y * row + x * step] for y in range(b, b + 12) for x in range(a, a + 12) if (x - y) % 3 == colour]
			for a in range(left, left + 132, 12) for b in range(top, top + 132, 12) for colour in range(3)]
		print(statistics.pstdev(b.count(255) / len(b) for b in blocks) < 0.04)
	EOF
}
same() { # FILE FILE: are the middles of these pictures the same, pixel by pixel?
	python3 - "$@" <<-EOF
		import gi, sys
		gi.require_version('GdkPixbuf', '2.0')
		from gi.repository import GdkPixbuf
		pictures = [GdkPixbuf.Pixbuf.new_from_file(name) for name in sys.argv[1:]]
		w, h = pictures[0].get_width(), pictures[0].get_height()
		half = min(w, h) // 6
		a, b = [p.new_subpixbuf(w // 2 - half, h // 2 - half, 2 * half, 2 * half).copy().get_pixels() for p in pictures]
		print('yes' if a == b else 'no')
	EOF
}
picture() { # NAME [SCREEN [BUFFER]]: save what this screen shows, or what recordings get from it (get_framebuffer)
	js "const {Gio, Shell} = imports.gi;
		const view = global.stage.peek_stage_views().find(v => v.name === 'Meta-${2:-0}');
		const picture = view.${3:-get_onscreen}().get_texture();
		const file = Gio.File.new_for_path('/tmp/$1.png').replace(null, false, 0, null);
		Shell.Screenshot.composite_to_stream(picture, 0, 0, picture.get_width(), picture.get_height(), 1,
			null, 0, 0, 1, file, () => file.close(null))" > /dev/null
	sleep 1
}
square() { # NAME COLOUR SIZE [SCREEN]: show a square in the middle of this screen
	js "const {x, y, width, height} = Main.layoutManager.monitors[${4:-0}];
		globalThis.$1 = new imports.gi.St.Widget({style: 'background-color: $2', width: $3, height: $3,
			x: x + (width - $3) / 2, y: y + (height - $3) / 2});
		Main.uiGroup.add_child($1)" > /dev/null
	sleep 1
}
grey_square() { # show a grey square, and take pictures of the screen itself and for recordings, and a screenshot
	square grey '#808080' 400
	picture screen
	picture recording 0 get_framebuffer
	gdbus call --session -d org.gnome.Shell.Screenshot -o /org/gnome/Shell/Screenshot \
		-m org.gnome.Shell.Screenshot.Screenshot false false /tmp/screenshot.png > /dev/null
	sleep 1
	js "grey.destroy()" > /dev/null
}
colours="global.stage.peek_stage_views().map(view => view.has_output_snippet()).join()"
refreshes() { stat -c %s /sys/bus/i2c/drivers/air4c-tcon/1-0034/refresh; } # how many so far
quality() { tail -c1 /sys/bus/i2c/drivers/air4c-tcon/1-0034/quality; } # the last order to the panel
sleeps() { # how often the shell and the settings daemon asked the login manager
	echo "$(grep -cE '^[0-9.]+ Suspend (True|False)' /tmp/logind.log) $(grep -cE '^[0-9.]+ SuspendWithFlags ' /tmp/logind.log)"
}
update() { # NAME PATH PROPERTIES: change properties of one of the stand-ins
	gdbus call --system -d "$1" -o "$2" -m org.freedesktop.DBus.Mock.UpdateProperties "$1" "$3" > /dev/null
}
sensor() { update net.hadess.SensorProxy /net/hadess/SensorProxy "$1"; }
resume() { # IRQ: suspend, and wake up because of this interrupt
	local sleeping signal=(gdbus call --system -d org.freedesktop.login1 -o /org/freedesktop/login1
		-m org.freedesktop.DBus.Mock.EmitSignal org.freedesktop.login1.Manager PrepareForSleep b)
	for sleeping in true false; do
		"${signal[@]}" "[<$sleeping>]" > /dev/null
		sleep 1.5
		echo "$1" > /sys/power/pm_wakeup_irq
	done
}
cover() { update org.freedesktop.UPower /org/freedesktop/UPower "{'LidIsClosed': <$1>}"; } # is it closed?
turn() { # ORIENTATION: turn the tablet, and tap the rotate button if it appears
	sensor "{'AccelerometerOrientation': <'$1'>}"
	sleep 1
	js "global.stage.get_children().find(a =>
		a.style_class?.includes('touchup-floating-screen-rotation-button'))?.emit('clicked', 1)" > /dev/null
	sleep 1
}
reader() { # METHOD [ARGUMENT]: see gdm.py
	gdbus call --system -d org.gnome.DisplayManager -o /org/gnome/DisplayManager/Manager -m "air4c.Test.$@"
}
listens() { reader Running | grep -q gdm-fingerprint && echo yes || echo no; } # for a finger
starts() { grep -c "^start gdm-$1 anna" /tmp/gdm.log; } # how often a service of GDM started
displays=(-d org.gnome.Mutter.DisplayConfig -o /org/gnome/Mutter/DisplayConfig -m org.gnome.Mutter.DisplayConfig)
rotation() { # 0 is portrait, and 1 the landscape with the fingerprint reader at the top right
	gdbus call --session "${displays[@]}.GetCurrentState" | grep -oP '\[\(0, 0, [\d.]+, (uint32 )?\K\d'
}
air4c="Main.extensionManager.lookup('air4c@air4c.local').stateObj"
light() { # the last level that the warm light was set to
	sleep .2
	grep -oP 'SetBrightness "backlight" "frontlight-warm" \K\d+' /tmp/logind.log | tail -n1
}
power_mode() { # as the settings daemon sees it: 0 is on, and 3 is off
	gdbus call --session "${displays[@]:0:4}" -m org.freedesktop.DBus.Properties.Get \
		org.gnome.Mutter.DisplayConfig PowerSaveMode | tr -dc 0-9
}
screen="!global.backend.get_monitor_manager().power_saving"

daemon= shell=user second=()
case $MODE in
lock | sleep) daemon=yes ;;
screens) second=(--virtual-monitor 1280x800) ;;
*) shell=$MODE ;;
esac
if [ $daemon ]; then # the session manager, for the settings daemon
	python3 -m dbusmock org.gnome.SessionManager /org/gnome/SessionManager org.gnome.SessionManager > /tmp/session-manager.log 2>&1 &
	gdbus wait --session --timeout 10 org.gnome.SessionManager
	manager=(gdbus call --session -d org.gnome.SessionManager -o /org/gnome/SessionManager -m)
	"${manager[@]}" org.freedesktop.DBus.Mock.AddProperties org.gnome.SessionManager \
		"{'SessionIsActive': <true>, 'InhibitedActions': <uint32 0>}" > /dev/null
	"${manager[@]}" org.freedesktop.DBus.Mock.AddMethods org.gnome.SessionManager \
		"[('RegisterClient', 'ss', 'o', 'ret = \"/org/gnome/SessionManager/Client1\"')]" > /dev/null
	"${manager[@]}" org.freedesktop.DBus.Mock.AddObject /org/gnome/SessionManager/Presence \
		org.gnome.SessionManager.Presence "{'status': <uint32 0>}" "[]" > /dev/null
fi
gnome-shell --headless --virtual-monitor 1860x2480 "${second[@]}" --unsafe-mode --mode="$shell" > /tmp/shell.log 2>&1 &
for _ in $(seq 30); do
	sleep 1
	[ "$(js 1 2> /dev/null)" != 1 ] || break
done

is "is running" "$(js Main.sessionMode.currentMode)" "$shell"
is "screen is at 200%" "$(js "global.display.get_monitor_scale(0)")" 2
case $MODE in
user | screens | lock | sleep) extensions="true true true" features=5 ;;
gdm) extensions="true false false" features=4 ;;
initial-setup) extensions="true false false" features=5 ;;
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
if [ "$MODE" = screens ]; then
	sleep 2 # not all white: two screens leave an empty corner
else
	is "screen is white" "$(white)" yes
fi
is "refreshes once at the start" "$(refreshes)" 1

if [ "$MODE" = user ] || [ "$MODE" = screens ]; then
	is "leaves screens alone that are not built in" "$(js "$colours")" "$([ "$MODE" = user ] && echo false || echo false,false)"
	js "imports.gi.Meta.Monitor.prototype.is_builtin = function () { return this.get_connector() === 'Meta-0'; }" > /dev/null
	for dither in false true; do # notices it when a setting changes
		gsettings set org.gnome.shell.extensions.air4c dither $dither
		sleep .5
	done
fi

if [ "$MODE" = screens ]; then
	is "enhances only the colours of the built-in screen" "$(js "$colours")" true,false
	for want in "0:[0, 255] True" "1:[128] False"; do
		square grey '#808080' 400 "${want%%:*}"
		picture screen "${want%%:*}"
		is "screen ${want%%:*}: greys" "$(greys /tmp/screen.png)" "${want#*:}"
		js "grey.destroy()" > /dev/null
	done
fi

if [ "$MODE" = gdm ]; then
	login="Main.screenShield._dialog"
	is "shows the users first" "$(js "[$login._userSelectionBox.visible, $login._authPrompt.visible].join()"), $(listens)" "true,false, no"
	for fingerprint in true false true; do
		gsettings set org.gnome.login-screen enable-fingerprint-authentication $fingerprint
		# Shell only reads this at the start. Leave its first prompt as it is.
		[ "$(starts password)" = 0 ] || js "$login._authPrompt._userVerifier._createAuthServices()" > /dev/null
		js "$login._userList._items.values().next().value.emit('activate')" > /dev/null
		sleep 2
		is "fingerprint login set to $fingerprint: does that" "$(listens)" "$([ $fingerprint = true ] && echo yes || echo no)"
		is "fingerprint login set to $fingerprint: asks for the password" "$(js "$login._authPrompt._entry.hint_text")" Password
		js "$login.cancel()" > /dev/null
		sleep 1
	done
fi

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
	is "enhances colours while locked" "$(js "$colours")" true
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

	# The power button. GNOME's settings daemon, which grabs it, is only in the mode power.
	js "globalThis.button = global.display.grab_accelerator('XF86PowerOff', 0)" > /dev/null
	power="Main.shellDBusService._emitAcceleratorActivated(button, null, 0)"

	# The fingerprint reader, which is in the power button
	dialog="Main.screenShield._dialog" prompt="Main.screenShield._dialog._authPrompt"
	press() { js "$power" > /dev/null; sleep "$1"; }
	press 2
	press 1
	is "fingerprint: listens once the screen turns on" "$(listens)" yes
	is "fingerprint: behind the clock" "$(js "[$dialog._clock.visible, $dialog._promptBox.visible].join()")" true,false
	is "fingerprint: does not open the keyboard" "$(js "$prompt.contains(global.stage.key_focus)")" false
	js "globalThis.keys = global.stage.context.get_backend().get_default_seat().create_virtual_device(
		imports.gi.Clutter.InputDeviceType.KEYBOARD_DEVICE);
		for (const state of [1, 0]) keys.notify_keyval(imports.gi.GLib.get_monotonic_time(), 'x'.charCodeAt(0), state)" > /dev/null
	sleep .5
	is "a key opens the prompt and is part of the password" "$(js "$prompt._entry.text"), $(js "$prompt.contains(global.stage.key_focus)")" "x, true"
	js "$prompt._entry.text = 'half a pass'" > /dev/null
	before=$(starts password)
	reader Finger timeout > /dev/null
	is "fingerprint: stops after a while" "$(listens)" no
	sleep 1.5
	is "fingerprint: starts again" "$(listens)" yes
	js "$dialog._showPrompt(); $dialog._showClock()" > /dev/null
	is "fingerprint: still listens after going back to the clock" "$(listens)" yes
	is "the clock takes the focus back" "$(js "$prompt.contains(global.stage.key_focus)")" false
	reader Busy 1 > /dev/null
	reader Finger timeout > /dev/null
	sleep 2.5
	is "fingerprint: tries again if the reader is in use" "$(listens)" yes
	is "fingerprint: leaves the password alone" "$(js "$prompt._entry.text"), $(starts password)" "half a pass, $before"

	press 2
	press 1
	is "turning the screen off forgets half a password" "$(js "$prompt._entry.text")" ""
	before=$(starts fingerprint)
	reader Busy 99 > /dev/null
	reader Finger timeout > /dev/null
	sleep 6
	is "fingerprint: does not try forever" "$(($(starts fingerprint) - before))" 3
	reader Busy 0 > /dev/null
	press 2
	press 1
	reader Finger tries > /dev/null
	sleep 1.5
	is "fingerprint: stops after too many tries" "$(listens)" no
	press 2
	press 1
	is "fingerprint: listens again after the next wake-up" "$(listens)" yes
	reader Finger timeout > /dev/null
	js "global.backend.get_monitor_manager().power_saving = true" > /dev/null
	sleep 1.5
	is "fingerprint: does not start with the screen off" "$(listens)" no
	press 1
	is "fingerprint: switching users asks GDM" "$(js "try { $dialog._otherUserClicked(); 'no' } catch (e) { e.message.split(':')[0] }")" "Could not identify the current session"
	press 2
	press 1
	reader Finger match > /dev/null
	sleep .5
	is "fingerprint: unlocks" "$(js "$prompt.verificationStatus")" 3
	js "Main.screenShield.deactivate(false)" > /dev/null
	sleep 1.5

	press 2
	press 4 # until the hint about the finger is gone, which holds answers back
	before=$(starts fingerprint)
	reader Finger timeout > /dev/null
	js "$prompt._entry.text = 'right'; $prompt._activateNext()" > /dev/null
	sleep 2
	is "the password unlocks" "$(js "$prompt.verificationStatus")" 3
	is "fingerprint: does not start again after that" "$(starts fingerprint)" "$before"
	js "Main.screenShield.deactivate(false)" > /dev/null
	sleep 1.5

	press 2
	is "fingerprint: does not listen to the press that locks" "$(js Main.screenShield.locked), $(listens)" "true, no"
	is "fingerprint: starts nothing twice" "$(grep -c '^already' /tmp/gdm.log)" 0
	press 1
	js "Main.screenShield.deactivate(false)" > /dev/null
	sleep 2

	# Turning the tablet. The cover keeps portrait and one of the landscapes. The
	# others end when it opens, because Mutter refuses changes while it is closed.
	for want in bottom-up:1:1 right-up:2:0 normal:3:0; do
		IFS=: read -r way turned kept <<< "$want"
		turn "$way"
		is "$way: the rotate button turns the screen" "$(rotation)" "$turned"
		grey_square
		is "$way: greys are dots" "$(greys /tmp/screen.png)" "[0, 255] True"
		square grey '#808080' 400
		picture before
		square small '#404040' 40
		picture partly
		js "global.stage.queue_redraw()" > /dev/null
		sleep 1
		picture fully
		js "small.destroy(); grey.destroy()" > /dev/null
		is "$way: a small change looks like drawing everything again" \
			"$(same /tmp/before.png /tmp/partly.png), $(same /tmp/partly.png /tmp/fully.png)" "no, yes"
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

	is "enhances colours" "$(js "$colours")" true
	grey_square
	is "greys become black and white dots" "$(greys /tmp/screen.png)" "[0, 255] True"
	is "the dots are even under each colour filter" "$(even /tmp/screen.png)" True
	is "screenshots have real greys" "$(greys /tmp/screenshot.png)" "[128] False"
	is "recordings have real greys" "$(greys /tmp/recording.png)" "[128] False"
	js "Main.extensionManager.disableExtension('air4c@air4c.local')" > /dev/null
	sleep 1
	is "can be turned off" "$(js "[$colours, !!Main.panel.statusArea['air4c-refresh']].join()")" false,false
	js "Main.screenShield.lock(false)" > /dev/null
	sleep 1.6
	gdbus call --session "${displays[@]:0:4}" -m org.freedesktop.DBus.Properties.Set \
		org.gnome.Mutter.DisplayConfig PowerSaveMode "<0>" > /dev/null
	sleep .3
	is "nobody else can turn on the lock screen" "$(js "$screen"), $(power_mode)" "false, 3"
	before=$(starts fingerprint)
	js "for (const state of [1, 0]) keys.notify_keyval(imports.gi.GLib.get_monotonic_time(), imports.gi.Clutter.KEY_Shift_L, state)" > /dev/null
	sleep .5
	is "the lock screen listens for a finger without the extension" \
		"$(js "$screen"), $(($(starts fingerprint) > before)), $(listens)" "true, 1, yes"
fi

if [ $daemon ]; then
	touch /tmp/gsd.log
	for daemon in power media-keys; do
		/usr/lib/gsd-$daemon >> /tmp/gsd.log 2>&1 &
	done
	for _ in $(seq 20); do # until it has the button
		[ "$(js "global.display.get_keybinding_action(124, 0) > 0")" != true ] || break
		sleep .5
	done
	js "const {Clutter, GLib} = imports.gi, seat = global.stage.context.get_backend().get_default_seat();
		const keys = seat.create_virtual_device(Clutter.InputDeviceType.KEYBOARD_DEVICE);
		const finger = seat.create_virtual_device(Clutter.InputDeviceType.TOUCHSCREEN_DEVICE);
		globalThis.press = (key = 116) => [1, 0].forEach(down => keys.notify_key(GLib.get_monotonic_time(), key, down));
		globalThis.tap = () => {
			finger.notify_touch_down(GLib.get_monotonic_time(), 0, 150, 1200);
			finger.notify_touch_up(GLib.get_monotonic_time(), 0);
		};" > /dev/null
	button() { js "press()" > /dev/null; sleep .1; }
	idle() { # the session manager says that nobody is there
		gdbus call --session -d org.gnome.SessionManager -o /org/gnome/SessionManager/Presence \
			-m org.freedesktop.DBus.Mock.EmitSignal org.gnome.SessionManager.Presence StatusChanged u "[<uint32 3>]" > /dev/null
	}
	settings() { # KEY VALUE of the lock screen
		gsettings set org.gnome.desktop.screensaver "$1" "$2"
	}
	power="org.gnome.settings-daemon.plugins.power power-button-action"
	state() { js "[$screen ? 'on' : 'off', Main.screenShield.locked ? 'locked' : 'unlocked'].join()"; }
	inhibits() { # what the shell holds back in the login manager
		gdbus call --system -d org.freedesktop.login1 -o /org/freedesktop/login1 -m org.freedesktop.login1.Manager.ListInhibitors |
			grep -oP "'\K[\w-]+(?=', 'GNOME Shell', 'GNOME needs to lock)" | sort | paste -sd' '
	}
	unlock() { # GNOME may show a message first
		js "Main.screenShield.deactivate(false)" > /dev/null
		for _ in $(seq 25); do
			[ "$(js Main.screenShield.locked)" != false ] || break
			sleep .2
		done
		started=$(starts fingerprint)
	}
	hold_unlock() { # start to unlock, but only finish with finish_unlock
		js "globalThis.finish = []; Main.screenShield._dialog.finish = done => finish.push(done);
			Main.screenShield.deactivate(false)" > /dev/null
	}
	finish_unlock() { js "finish.forEach(done => done())" > /dev/null; sleep 1.5; }
	type_half() { js "$dialog._showPrompt(); $dialog._authPrompt._entry.text = 'half'" > /dev/null; }
	typed() { js "[$dialog._authPrompt?._entry.text ?? '', $dialog._activePage === $dialog._clock ? 'clock' : 'prompt'].join()"; }
	dialog="Main.screenShield._dialog"
	started=0
	listens() { # since it was unlocked, which gdm.py does not notice
		[ "$(starts fingerprint)" -gt "$started" ] && reader Running | grep -q gdm-fingerprint && echo yes || echo no
	}
	sleep 1
	is "holds back sleep and the cover" "$(inhibits)" "handle-lid-switch sleep"
fi

if [ "$MODE" = lock ]; then
	for by in button cover; do
		[ $by = button ] && { off=button on=button; } || { off="cover true" on="cover false"; }
		$off
		sleep .2 # all of this within the second that it draws
		is "$by: locks at once, and draws the lock screen" "$(inhibits), $(state), $(light)" \
			"handle-lid-switch sleep, on,locked, 0"
		sleep 1.2
		is "$by: turns the screen off after that" "$(state), $(power_mode), $(inhibits)" "off,locked, 3, handle-lid-switch"
		is "$by: drew the lock screen in 16 shades" "$(quality)" 1
		$on
		is "$by: turns the light on at once" "$(light)" 51
		is "$by: turns the screen on" "$(state), $(power_mode)" "on,locked, 0"
		is "$by: listens for a finger" "$(listens)" yes
		unlock
		is "$by: unlocks" "$(state), $(quality)" "on,unlocked, 0"
	done

	button
	sleep .3
	unlock
	sleep 1
	is "unlocks while it draws" "$(state)" on,unlocked
	button
	sleep 1.6
	unlock
	sleep 1
	is "is not dark after unlocking" "$(state)" on,unlocked

	button
	sleep 1.6
	button
	sleep 1.2
	button
	sleep 1.6
	is "locked: the button turns the screen off" "$(state), $(light)" "off,locked, 0"
	js "tap()" > /dev/null
	sleep .5
	is "locked: a touch turns the screen on" "$(state), $(light)" "on,locked, 51"
	cover true
	sleep 1.6
	js "Main.screenShield._dialog.emit('wake-up-screen')" > /dev/null
	is "a message does not turn on the light under the cover" "$(state), $(light)" "off,locked, 0"

	cover false
	sleep .3
	js "Main.screenShield.deactivate(false)" > /dev/null
	cover true
	sleep 4
	is "locks when the cover closes while it unlocks" "$(state), $(light)" "off,locked, 0"
	cover false
	unlock
	is "opening the cover does not lock again" "$(state)" on,unlocked

	button
	sleep 1.6
	button
	hold_unlock
	cover true
	sleep .3
	cover false
	finish_unlock
	is "the cover closes and opens while it unlocks: locked, but on" "$(state), $(light)" "on,locked, 51"
	hold_unlock
	js "Main.screenShield.deactivate(false)" > /dev/null
	cover true
	sleep .3
	cover false
	finish_unlock
	is "the same when asked twice to unlock" "$(state)" on,locked
	for bus in "--system -d org.freedesktop.login1 -o /org/freedesktop/login1/session/auto -m org.freedesktop.login1.Session.Lock" \
		"--session -d org.gnome.Shell.ScreenShield -o /org/gnome/ScreenSaver -m org.gnome.ScreenSaver.Lock"; do
		hold_unlock
		gdbus call $bus > /dev/null
		sleep .3
		finish_unlock
		is "asked to lock while it unlocks: ${bus##* }" "$(state)" on,locked
	done
	sleep 1
	button
	sleep 1.6
	hold_unlock
	cover true
	sleep .3
	finish_unlock
	is "the cover closes while it unlocks with the screen off" "$(state), $(light)" "off,locked, 0"
	cover false
	unlock
	sleep 1 # a press this soon would still be the one that woke it up

	button
	js "tap()" > /dev/null
	sleep 1.6
	is "a touch while it draws keeps the screen on" "$(state), $(light), $(listens)" "on,locked, 51, yes"
	unlock
	button
	js "press(35)" > /dev/null # h
	sleep 1.6
	is "a key while it draws keeps the screen on" "$(state), $(typed)" "on,locked, h,prompt"
	button
	sleep 1.6
	is "the button forgets what was typed" "$(state), $(typed)" "off,locked, ,clock"
	button
	sleep .5
	cover true
	js "tap()" > /dev/null
	sleep 1.6
	is "the closing cover may touch the screen" "$(state)" off,locked
	cover false
	unlock

	idle
	sleep .5
	is "idle: locks" "$(state), $(light)" "on,locked, 0"
	is "idle: does not fade to black" "$(js "Main.screenShield._longLightbox.opacity")" 0
	sleep 1.2
	is "idle: turns the screen off" "$(state)" off,locked
	js "tap()" > /dev/null
	sleep .5
	is "idle: a touch turns the screen on" "$(state)" on,locked
	unlock
	idle
	sleep .3
	js "tap()" > /dev/null
	sleep 1.5
	is "idle: a touch while it draws keeps the screen on" "$(state), $(light)" "on,locked, 51"
	unlock

	before=$(sleeps)
	gsettings set $power nothing
	button
	sleep .5
	is "the button can do nothing" "$(state), $(sleeps)" "on,unlocked, $before"
	gsettings set $power suspend
	settings lock-enabled false
	sleep .3
	is "without locking: the cover is up to the login manager" "$(inhibits)" ""
	button
	sleep 1.6
	is "without locking: the button is up to the settings daemon" "$(state), $(sleeps)" \
		"on,unlocked, ${before% *} $((${before#* } + 1))"
	cover true
	sleep .3
	is "without locking: the cover does not lock" "$(state)" on,unlocked
	cover false
	idle
	sleep 1.6
	is "without locking, idle: the screen turns off" "$(state)" off,unlocked
	is "without locking, idle: the cover is up to the login manager" "$(inhibits)" ""
	js "tap()" > /dev/null
	sleep .5
	is "without locking, idle: a touch turns the screen on" "$(state)" on,unlocked
	js "Main.screenShield.lock(false)" > /dev/null
	sleep 1.6
	unlock
	sleep .5
	is "without locking, but locked by hand: the cover is up to the login manager" "$(inhibits)" ""
	settings lock-enabled true

	settings lock-delay 60
	idle
	sleep 1.6
	is "locking later: the screen turns off first" "$(state)" off,unlocked
	js "tap()" > /dev/null
	sleep 1
	is "locking later: a touch shows the desktop" "$(state)" on,unlocked
	idle
	sleep 1.6
	cover true
	sleep .3
	is "locking later: the cover locks at once" "$(state)" off,locked
	cover false
	sleep .5
	is "locking later: opening the cover does not unlock" "$(state)" on,locked
	settings lock-delay 0

	type_half
	js "tap()" > /dev/null
	is "a half-typed password" "$(typed)" half,prompt
	sleep 32
	is "turns off after half a minute" "$(state)" off,locked
	is "turning off forgets a half-typed password" "$(typed)" ,clock
fi

if [ "$MODE" = sleep ]; then
	# Wake-ups. The clock is nobody.
	clock=3
	js "globalThis.seen = []; global.backend.get_monitor_manager().connect('notify::power-saving', m => seen.push(m.power_saving))" > /dev/null
	cover true
	sleep 1.6
	before=$(sleeps)
	js "seen.splice(0)" > /dev/null
	resume "$clock"
	is "woken up by nobody: stays dark" "$(state), $(power_mode), $(light), $(listens)" "off,locked, 3, 0, no"
	is "woken up by nobody: nothing else notices" "$(js "seen.includes(false)")" false
	sleep 4.5
	is "woken up by nobody: sleeps again soon" "$(sleeps)" "$((${before% *} + 1)) 0"
	resume "$clock"
	cover false
	sleep .5
	is "woken up by nobody: opening the cover turns the screen on" "$(state), $(light)" "on,locked, 51"
	for irq in 1:button 2:cover '9:unknown interrupt' ':nothing known'; do
		resume "${irq%:*}"
		is "woken up by ${irq#*:}: turns the screen on" "$(state), $(light), $(listens)" "on,locked, 51, yes"
		unlock
	done
	button
	sleep 1.6
	button
	hold_unlock
	resume 1
	finish_unlock
	is "sleeps while it unlocks: stays locked" "$(state)" on,locked
	unlock
	resume "$clock" &
	sleep 1.2
	is "sleep: draws the lock screen first" "$(state), $(inhibits)" "off,locked, handle-lid-switch"
	wait $!
	button
	sleep .5
	is "woken up by nobody: the button turns the screen on" "$(state)" on,locked
	before=$(sleeps)
	resume "$clock"
	js "tap()" > /dev/null
	sleep .5
	is "woken up by nobody: a touch turns the screen on" "$(state), $(light)" "on,locked, 51"
	sleep 5
	is "woken up by nobody: does not sleep after a touch" "$(sleeps)" "$before"
	unlock

	# Woken up while it draws. The settings daemon does not know that it is locked.
	before=$(sleeps)
	sleep 1 # a press this soon would still be the one that woke it up
	button
	sleep .4
	button
	sleep 1.5
	is "wakes up while it draws" "$(state), $(light), $(listens)" "on,locked, 51, yes"
	type_half
	sleep 27
	is "stays on for a while" "$(state)" on,locked
	sleep 4
	is "turns off later" "$(state)" off,locked
	is "turning off later forgets a half-typed password" "$(typed)" ,clock
	gdbus call --system -d org.freedesktop.login1 -o /org/freedesktop/login1 \
		-m org.freedesktop.DBus.Mock.AddMethod org.freedesktop.login1.Manager Suspend b '' \
		'raise dbus.exceptions.DBusException("There is an inhibitor")' > /dev/null
	sleep 24
	is "does not sleep at once" "$(sleeps)" "$before"
	sleep 5
	is "sleeps after half a minute" "$(sleeps)" "$((${before% *} + 1)) ${before#* }"
	is "not allowed to sleep: stays dark" "$(state), $(grep -c 'Not suspending: .*inhibitor' /tmp/shell.log)" "off,locked, 1"
	js "tap()" > /dev/null
	sleep .5
	is "not allowed to sleep: a touch turns the screen on" "$(state), $(light)" "on,locked, 51"
	button
	sleep 1.6

	# After switching users, this session must leave the tablet awake.
	gdbus call --system -d org.freedesktop.login1 -o /org/freedesktop/login1/session/auto \
		-m org.freedesktop.DBus.Mock.UpdateProperties org.freedesktop.login1.Session "{'Active': <false>}" > /dev/null
	before=$(sleeps)
	resume "$clock"
	sleep 5
	is "leaves sleeping to the active session" "$(state), $(sleeps)" "off,locked, $before"
	is "leaves the cover to the active session" "$(inhibits)" ""
fi
# D-Bus errors are about the login manager and GDM, which are not real here.
is "no errors in the log" "$(grep -E 'Air4C:|JS ERROR: [^G]' /tmp/shell.log | head -5)" ""
exit $failed
