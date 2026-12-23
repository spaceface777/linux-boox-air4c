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
    constructor(display) {
        this._display = display;
        this._file = new PanelFile('quality');
        // The previous session may have ended while it was locked.
        this._file.write('0');
        display.connectObject('changed', () => this._sync(), this);
        Main.screenShield?.connectObject('locked-changed', () => this._sync(), this);
        this._sync();
    }

    _sync() {
        if (!Main.screenShield?.locked) {
            this._stop();
        } else if (this._display.on) {
            this._paintId ||= global.stage.connect('after-paint', () => this._changed());
            this._changed();
        }
    }

    // The panel needs an order for every change. Give it once the picture is
    // still, but do not wait forever.
    _changed() {
        const now = GLib.get_monotonic_time() / 1000;
        this._since ??= now;
        this._draw(Math.min(STILL, Math.max(0, this._since + LONGEST - now)), TRIES);
    }

    _draw(delay, tries) {
        this._cancel();
        this._id = GLib.timeout_add_once(GLib.PRIORITY_DEFAULT, delay, () => {
            this._id = 0;
            this._since = null;
            if (!this._display.on)
                return;
            try {
                this._file.write('1');
                // It first shows the old picture after a wake-up. Order again
                // for the new one.
                if (tries < TRIES)
                    this._draw(AWAKE, TRIES);
            } catch (e) {
                // After a wake-up the controller needs a moment.
                if (tries > 1)
                    this._draw(RETRY, tries - 1);
                else
                    console.error(`Air4C: cannot draw the lock screen: ${e.message}`);
            }
        });
    }

    _cancel() {
        if (this._id)
            GLib.source_remove(this._id);
        this._id = 0;
    }

    _stop() {
        this._cancel();
        this._since = null;
        if (!this._paintId)
            return;
        global.stage.disconnect(this._paintId);
        this._paintId = 0;
        this._file.write('0');
    }

    destroy() {
        this._display.disconnectObject(this);
        Main.screenShield?.disconnectObject(this);
        this._stop();
    }
}
