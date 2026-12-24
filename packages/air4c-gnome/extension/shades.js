// SPDX-License-Identifier: GPL-2.0-or-later
import GLib from 'gi://GLib';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';

import {PanelFile} from './panel.js';

const STILL = 100;
const LONGEST = 400;
const RETRY = 200;
const TRIES = 20;
const AWAKE = 500;

// Draws the lock screen in 16 real shades. That is too slow for the desktop,
// but the lock screen hardly moves, and stays visible while the tablet sleeps.
export class Shades {
    constructor() {
        this._monitors = global.backend.get_monitor_manager();
        this._file = new PanelFile('quality');
        this._monitors.connectObject('notify::power-saving', () => this._sync(), this);
        Main.screenShield?.connectObject('locked-changed', () => this._sync(), this);
        this._sync();
    }

    _sync() {
        if (!Main.screenShield?.locked) {
            this._stop();
        } else if (!this._monitors.power_saving) {
            this._paintId ||= global.stage.connect('after-paint', () => this._changed());
            this._changed();
        }
    }

    // The panel needs an order for every change. Give it once the picture is
    // still, but do not wait forever.
    _changed() {
        const now = GLib.get_monotonic_time() / 1000;
        this._since ??= now;
        this._draw(Math.clamp(this._since + LONGEST - now, 0, STILL));
    }

    _draw(delay, quality = true, tries = TRIES) {
        this._cancel();
        this._id = GLib.timeout_add_once(GLib.PRIORITY_DEFAULT, delay, () => {
            this._id = 0;
            this._since = null;
            this._write(quality, tries);
        });
    }

    _write(quality, tries) {
        if (quality && this._monitors.power_saving)
            return;
        try {
            this._file.write(quality ? '1' : '0');
            // After waking, the panel first shows the old picture.
            if (quality && tries < TRIES)
                this._draw(AWAKE);
        } catch (e) {
            // The controller may still be waking up, even at unlock.
            if (tries > 1)
                this._draw(RETRY, quality, tries - 1);
            else
                console.error(`Air4C: cannot set panel quality: ${e.message}`);
        }
    }

    _cancel() {
        if (this._id)
            GLib.source_remove(this._id);
        this._id = 0;
    }

    _stop(tries = TRIES) {
        this._cancel();
        this._since = null;
        if (this._paintId)
            global.stage.disconnect(this._paintId);
        this._paintId = 0;
        // The previous session may also have ended while it was locked.
        this._write(false, tries);
    }

    destroy() {
        this._monitors.disconnectObject(this);
        Main.screenShield?.disconnectObject(this);
        this._stop(1);
    }
}
