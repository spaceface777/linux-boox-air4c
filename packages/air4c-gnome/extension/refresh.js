// SPDX-License-Identifier: GPL-2.0-or-later
import GLib from 'gi://GLib';
import St from 'gi://St';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';
import * as PanelMenu from 'resource:///org/gnome/shell/ui/panelMenu.js';

import {PanelFile} from './panel.js';

const REFRESH_TIME = 1000;
const START = 1000;
const RETRY = 500;
const TRIES = 6;

// Full refreshes, which clear the ghosts of earlier images
export class Refresh {
    constructor(display, settings) {
        this._display = display;
        this._settings = settings;
        this._file = new PanelFile('refresh');
        this._last = 0;

        const onDisplayChange = delay => {
            if (settings.get_boolean('refresh-on-display-change'))
                this.request(delay);
        };
        display.connectObject('changed', () => onDisplayChange(0), this);
        this._monitors = global.backend.get_monitor_manager();
        // Closing the cover also changes the monitors. Wait for the screen to
        // go off, and then skip the refresh.
        this._monitors.connectObject('monitors-changed', () => onDisplayChange(500), this);

        global.workspace_manager.connectObject('active-workspace-changed', () => {
            if (settings.get_boolean('refresh-on-workspace-switch'))
                this.request(300);
        }, this);

        // Refresh the desktop, not the lock screen that is still visible.
        Main.screenShield.connectObject('locked-changed', () => {
            if (!Main.screenShield.locked)
                this.request(300);
        }, this);

        settings.connectObject('changed::show-refresh-button', () => this._syncButton(), this);
        this._syncButton();

        // The panel still shows what was there before GNOME, like the logo of
        // the bootloader, and the controller does not know about it.
        this.request(START);
    }

    // Replaces a refresh that has not started yet
    request(delay, tries = TRIES) {
        this._cancel();
        const now = GLib.get_monotonic_time() / 1000;
        const wait = Math.max(delay, this._last + REFRESH_TIME - now);
        this._id = GLib.timeout_add_once(GLib.PRIORITY_DEFAULT, wait, () => {
            this._id = 0;
            if (!this._display.on)
                return;
            try {
                this._file.write('1');
                this._last = GLib.get_monotonic_time() / 1000;
            } catch (e) {
                // After a wake-up the controller needs a moment.
                if (tries > 1)
                    this.request(RETRY, tries - 1);
                else
                    console.error(`Air4C: cannot refresh the screen: ${e.message}`);
            }
        });
    }

    _cancel() {
        if (this._id)
            GLib.source_remove(this._id);
        this._id = 0;
    }

    _syncButton() {
        this._button?.destroy();
        this._button = null;
        if (!this._settings.get_boolean('show-refresh-button'))
            return;

        const button = new St.Button({
            accessible_name: 'Refresh the screen',
            can_focus: true,
            child: new St.Icon({
                icon_name: 'view-refresh-symbolic',
                style_class: 'system-status-icon',
            }),
        });
        button.connect('clicked', () => this.request(0));
        this._button = new PanelMenu.Button(0, 'Refresh the screen', true);
        this._button.add_child(button);
        Main.panel.addToStatusArea('air4c-refresh', this._button);
    }

    destroy() {
        this._cancel();
        this._button?.destroy();
        this._settings.disconnectObject(this);
        Main.screenShield.disconnectObject(this);
        global.workspace_manager.disconnectObject(this);
        this._monitors.disconnectObject(this);
        this._display.disconnectObject(this);
    }
}
