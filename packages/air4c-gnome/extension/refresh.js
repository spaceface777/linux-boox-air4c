// SPDX-License-Identifier: GPL-2.0-or-later
import Gio from 'gi://Gio';
import GLib from 'gi://GLib';
import St from 'gi://St';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';
import * as PanelMenu from 'resource:///org/gnome/shell/ui/panelMenu.js';

const DRIVER = '/sys/bus/i2c/drivers/air4c-tcon';
const REFRESH_TIME = 1000;
const RETRY = 500;
const TRIES = 6;

function findFile() {
    const driver = Gio.File.new_for_path(DRIVER);
    for (const info of driver.enumerate_children('standard::name', Gio.FileQueryInfoFlags.NONE, null)) {
        const file = driver.get_child(info.get_name()).get_child('refresh');
        if (file.query_exists(null))
            return file;
    }
    throw new Error('no E Ink controller');
}

// Full refreshes, which clear the ghosts of earlier images
export class Refresh {
    constructor(display, settings) {
        this._display = display;
        this._settings = settings;
        this._file = findFile();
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
                const stream = this._file.append_to(Gio.FileCreateFlags.NONE, null);
                stream.write_all(new TextEncoder().encode('1'), null);
                stream.close(null);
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
