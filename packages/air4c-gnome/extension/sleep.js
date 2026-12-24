// SPDX-License-Identifier: GPL-2.0-or-later
import Gio from 'gi://Gio';
import GLib from 'gi://GLib';
import GioUnix from 'gi://GioUnix';
import {InjectionManager} from 'resource:///org/gnome/shell/extensions/extension.js';
import * as LoginManager from 'resource:///org/gnome/shell/misc/loginManager.js';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';

const DELAY = 30; // seconds in which the screen can come back at once
const BACKGROUND_DELAY = 5; // after a wake-up that nobody asked for
const DRAW = 1000; // the panel draws the lock screen before it goes off
const SAME_PRESS = 1000; // the press that woke the tablet arrives late
const POWER_KEY = 124;
// The power button and the cover, as named in /proc/interrupts
const USER_WAKE_UPS = ['pm8941_pwrkey', 'hall'];

function readFile(path) {
    const [, bytes] = GLib.file_get_contents(path);
    return new TextDecoder().decode(bytes);
}

function wokenByUser() {
    try {
        const irq = readFile('/sys/power/pm_wakeup_irq').trim();
        const line = readFile('/proc/interrupts').split('\n')
            .find(l => l.trim().startsWith(`${irq}:`));
        return !line || USER_WAKE_UPS.includes(line.trim().split(/\s+/).pop());
    } catch {
        return true; // unknown
    }
}

// The power button and the cover lock the tablet and turn the screen off. It
// sleeps later, because that and waking up again take seconds. GNOME itself
// would sleep at once, but never after it locks on its own.
export class Sleep {
    constructor() {
        this._monitors = global.backend.get_monitor_manager();
        this._injections = new InjectionManager();
        this._power = new Gio.Settings({schema_id: 'org.gnome.settings-daemon.plugins.power'});
        this._screensaver = new Gio.Settings({schema_id: 'org.gnome.desktop.screensaver'});

        // Leave the lock screen on the panel. GNOME fades to black and turns the
        // screen off at once, and letting go of the button turns it on again.
        this._fades = [Main.screenShield._shortLightbox, Main.screenShield._longLightbox];
        this._fades.forEach(fade => (fade._fadeFactor = 0));
        this._injections.overrideMethod(Main.screenShield, '_setActive', original => {
            return active => {
                this._cancelOff();
                if (!active) {
                    original.call(Main.screenShield, false);
                    return;
                }
                this._offId = GLib.timeout_add_once(GLib.PRIORITY_DEFAULT, DRAW, () => {
                    this._offId = 0;
                    original.call(Main.screenShield, true);
                    this._monitors.power_saving = true;
                });
            };
        });

        this._injections.overrideMethod(Main.shellDBusService, '_emitAcceleratorActivated', original => {
            const self = this;
            return function (action, ...args) {
                if (action === global.display.get_keybinding_action(POWER_KEY, 0) &&
                    self._power.get_string('power-button-action') === 'suspend' && self._canLock)
                    self._pressed();
                else
                    original.call(this, action, ...args);
            };
        });

        // GNOME turns the screen on after every wake-up. Leave it off if only
        // the hardware wanted something, and go back to sleep.
        this._injections.overrideMethod(Main.screenShield, '_wakeUpScreen', original => {
            return () => {
                const resuming = this._resuming;
                this._resuming = false;
                if (!resuming || wokenByUser()) {
                    original.call(Main.screenShield);
                    this._monitors.power_saving = false;
                } else {
                    this._monitors.power_saving = true;
                    this._update(BACKGROUND_DELAY);
                }
            };
        });
        this._loginManager = LoginManager.getLoginManager();
        this._loginManager.connectObject('prepare-for-sleep', (_manager, sleeping) => {
            if (sleeping) {
                this._resuming = true;
                this._cancel();
            } else {
                this._wokeAt = GLib.get_monotonic_time();
            }
        }, this);

        this._wokeAt = -Infinity;
        this._coverLock = this._handleCover();
        global.backend.connectObject('lid-is-closed-changed', (_backend, closed) => {
            if (!closed)
                this._wake();
            else if (this._canLock)
                this._turnOff();
            else
                this._sleep();
        }, this);

        this._monitors.connectObject('notify::power-saving', () => this._update(), this);
        Main.screenShield.connectObject('locked-changed', () => {
            // Pressed in the middle of unlocking: do not end dark and unlocked.
            if (!Main.screenShield.locked)
                this._monitors.power_saving = false;
            this._update();
        }, this);
    }

    get _canLock() {
        return this._screensaver.get_boolean('lock-enabled');
    }

    // Keep the login manager from sleeping when the cover closes.
    async _handleCover() {
        try {
            const [, list] = await this._loginManager._proxy.call_with_unix_fd_list('Inhibit',
                new GLib.Variant('(ssss)', ['handle-lid-switch', 'GNOME Shell',
                    'The screen turns off first', 'block']), 0, -1, null, null);
            return new GioUnix.InputStream({fd: list.steal_fds()[0]});
        } catch (e) {
            console.error(`Air4C: the cover makes the tablet sleep at once: ${e.message}`);
            return null;
        }
    }

    _pressed() {
        if (this._monitors.power_saving || this._offId)
            this._wake();
        else if (GLib.get_monotonic_time() > this._wokeAt + SAME_PRESS * 1000)
            this._turnOff();
    }

    _turnOff() {
        if (this._monitors.power_saving || this._offId)
            return;
        Main.screenShield._dialog?.cancel();
        if (!Main.screenShield.locked)
            Main.screenShield.lock(false);
        else if (!Main.screenShield.active)
            Main.screenShield._setActive(true);
        else
            this._monitors.power_saving = true;
    }

    _wake() {
        this._resuming = false;
        if (this._offId) {
            this._cancelOff();
            Main.screenShield._onUserBecameActive();
            Main.screenShield.emit('wake-up-screen');
        } else {
            Main.screenShield._wakeUpScreen();
        }
    }

    _update(delay = DELAY) {
        this._cancel();
        if (!this._monitors.power_saving || !Main.screenShield.locked)
            return;
        this._id = GLib.timeout_add_seconds_once(GLib.PRIORITY_DEFAULT, delay, () => {
            this._id = 0;
            this._sleep();
        });
    }

    _sleep() {
        // logind refuses if a program asked to stay awake.
        Gio.DBus.system.call('org.freedesktop.login1', '/org/freedesktop/login1',
            'org.freedesktop.login1.Manager', 'Suspend', new GLib.Variant('(b)', [false]),
            null, Gio.DBusCallFlags.NONE, -1, null, null);
    }

    _cancelOff() {
        if (this._offId)
            GLib.source_remove(this._offId);
        this._offId = 0;
    }

    _cancel() {
        if (this._id)
            GLib.source_remove(this._id);
        this._id = 0;
    }

    destroy() {
        this._cancel();
        this._cancelOff();
        this._fades.forEach(fade => (fade._fadeFactor = 1));
        this._coverLock.then(lock => lock?.close(null));
        global.backend.disconnectObject(this);
        Main.screenShield.disconnectObject(this);
        this._monitors.disconnectObject(this);
        this._loginManager.disconnectObject(this);
        this._injections.clear();
    }
}
