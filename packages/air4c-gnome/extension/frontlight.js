// SPDX-License-Identifier: GPL-2.0-or-later
import Gio from 'gi://Gio';
import GLib from 'gi://GLib';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';

const LOWEST = 4;
const START = 0.1;

class Light {
    constructor(name) {
        this._name = name;
        this._max = this._read('max_brightness');
    }

    _read(file) {
        const [, bytes] = GLib.file_get_contents(`/sys/class/backlight/${this._name}/${file}`);
        return Number(new TextDecoder().decode(bytes));
    }

    get fraction() {
        return this._read('brightness') / this._max;
    }

    set(fraction) {
        const level = fraction <= 0 ? 0
            : Math.clamp(Math.round(fraction * this._max), LOWEST, this._max);
        if (level === this._level)
            return;
        this._level = level;
        Gio.DBus.system.call('org.freedesktop.login1', '/org/freedesktop/login1/session/auto',
            'org.freedesktop.login1.Session', 'SetBrightness',
            new GLib.Variant('(ssu)', ['backlight', this._name, level]),
            null, Gio.DBusCallFlags.NONE, -1, null, null);
    }

    // The driver may have changed the level: write it again next time.
    forget() {
        this._level = null;
    }
}

// The tablet has a warm and a white light, but GNOME has one slider. The warm
// light follows it, and the white light joins in from half way.
export class Frontlight {
    constructor() {
        this._monitors = global.backend.get_monitor_manager();
        this._warm = new Light('frontlight-warm');
        this._white = new Light('frontlight-white');
        this._position = this._warm.fraction || START;
        this._manager = Main.brightnessManager;
        this._manager.connectObject('changed', () => this._attach(), this);
        this._attach();

        this._monitors.connectObject('notify::power-saving', () => this._displayChanged(), this);
        if (!Main.sessionMode.isGreeter) {
            Main.screenShield.connectObject(
                'going-dark', () => this._hold(),
                'wake-up-screen', () => this._wake(), this);
        }
    }

    // Off at once, although the panel still draws the lock screen, and until
    // somebody wakes the screen.
    _hold() {
        this._held = true;
        this._wasOff = this._monitors.power_saving;
        this._sync();
    }

    // The panel needs a moment, but still shows the lock screen: light it now.
    _wake() {
        this._held = false;
        this._waking = true;
        this._warm.forget();
        this._white.forget();
        this._mix(this._position);
    }

    _displayChanged() {
        this._waking = false;
        if (this._monitors.power_saving)
            this._wasOff = true;
        else if (this._wasOff)
            this._held = false;
        this._sync();
    }

    _mix(position) {
        if (this._held || (this._monitors.power_saving && !this._waking))
            position = 0;
        this._warm.set(position);
        this._white.set(2 * position - 1);
    }

    _sync() {
        this._warm.forget();
        this._white.forget();
        // GNOME skips updates while it is busy, but this one must not wait. And
        // it does nothing without a screen that it can dim.
        if (this._held || !this._scale)
            this._mix(this._position);
        else
            this._manager._sync({showOSD: false});
    }

    // Take over the slider from GNOME, which would only drive one light.
    _attach() {
        this._detach();
        [this._scale] = this._manager.scales;
        if (!this._scale)
            return;
        this._scale.syncWithBacklight = () => false;
        this._scale.setBacklight = position => {
            this._position = this._scale.value;
            this._mix(position);
        };
        this._scale.value = this._position;
        this._sync();
    }

    _detach() {
        delete this._scale?.syncWithBacklight;
        delete this._scale?.setBacklight;
        this._scale = null;
    }

    destroy() {
        Main.screenShield.disconnectObject(this);
        this._monitors.disconnectObject(this);
        this._manager.disconnectObject(this);
        this._detach();
        this._warm.set(0);
        this._manager._sync({showOSD: false});
    }
}
