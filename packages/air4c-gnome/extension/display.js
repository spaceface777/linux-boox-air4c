// SPDX-License-Identifier: GPL-2.0-or-later
import Gio from 'gi://Gio';
import GLib from 'gi://GLib';
import * as Signals from 'resource:///org/gnome/shell/misc/signals.js';

const NAME = 'org.gnome.Mutter.DisplayConfig';
const PATH = '/org/gnome/Mutter/DisplayConfig';
const PROPERTIES = 'org.freedesktop.DBus.Properties';
const POWER_SAVE_ON = 0;
const POWER_SAVE_OFF = 3;

// Tells whether the screen is on, with a "changed" signal. Mutter only shares
// this over D-Bus.
export class Display extends Signals.EventEmitter {
    on = true;

    constructor() {
        super();
        this._id = Gio.DBus.session.signal_subscribe(NAME, PROPERTIES,
            'PropertiesChanged', PATH, NAME, Gio.DBusSignalFlags.NONE,
            (_bus, _sender, _path, _iface, _signal, params) => {
                const mode = params.deepUnpack()[1].PowerSaveMode?.deepUnpack();
                if (mode === undefined || (mode <= 0) === this.on)
                    return;
                this.on = !this.on;
                this.emit('changed');
            });
    }

    turnOn() {
        this._set(POWER_SAVE_ON);
    }

    turnOff() {
        this._set(POWER_SAVE_OFF);
    }

    _set(mode) {
        Gio.DBus.session.call(NAME, PATH, PROPERTIES, 'Set',
            new GLib.Variant('(ssv)', [NAME, 'PowerSaveMode', new GLib.Variant('i', mode)]),
            null, Gio.DBusCallFlags.NONE, -1, null, null);
    }

    destroy() {
        Gio.DBus.session.signal_unsubscribe(this._id);
    }
}
