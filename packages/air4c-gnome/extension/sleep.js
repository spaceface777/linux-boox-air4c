// SPDX-License-Identifier: GPL-2.0-or-later
import Gio from 'gi://Gio';
import GLib from 'gi://GLib';
import {InjectionManager} from 'resource:///org/gnome/shell/extensions/extension.js';
import * as LoginManager from 'resource:///org/gnome/shell/misc/loginManager.js';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';

const DELAY = 5;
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

// Sleep when the tablet is locked and the screen is off. GNOME itself does so
// for the power button and the cover, but not after it locks on its own.
export class Sleep {
    constructor(display) {
        this._display = display;
        this._injections = new InjectionManager();

        // GNOME turns the screen on after every wake-up. Leave it off if only
        // the hardware wanted something, and go back to sleep.
        this._injections.overrideMethod(Main.screenShield, '_wakeUpScreen', original => {
            return () => {
                const resuming = this._resuming;
                this._resuming = false;
                if (!resuming || wokenByUser()) {
                    original.call(Main.screenShield);
                } else {
                    display.turnOff();
                    this._update();
                }
            };
        });
        this._loginManager = LoginManager.getLoginManager();
        this._loginManager.connectObject('prepare-for-sleep', (_manager, sleeping) => {
            if (sleeping) {
                this._resuming = true;
                this._cancel();
            }
        }, this);

        display.connectObject('changed', () => this._update(), this);
        Main.screenShield.connectObject('locked-changed', () => this._update(), this);
    }

    _update() {
        this._cancel();
        if (this._display.on || !Main.screenShield.locked)
            return;
        this._id = GLib.timeout_add_seconds_once(GLib.PRIORITY_DEFAULT, DELAY, () => {
            this._id = 0;
            // logind refuses if a program asked to stay awake.
            Gio.DBus.system.call('org.freedesktop.login1', '/org/freedesktop/login1',
                'org.freedesktop.login1.Manager', 'Suspend', new GLib.Variant('(b)', [false]),
                null, Gio.DBusCallFlags.NONE, -1, null, null);
        });
    }

    _cancel() {
        if (this._id)
            GLib.source_remove(this._id);
        this._id = 0;
    }

    destroy() {
        this._cancel();
        Main.screenShield.disconnectObject(this);
        this._display.disconnectObject(this);
        this._loginManager.disconnectObject(this);
        this._injections.clear();
    }
}
