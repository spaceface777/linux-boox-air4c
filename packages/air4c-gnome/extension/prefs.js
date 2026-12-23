// SPDX-License-Identifier: GPL-2.0-or-later
import Adw from 'gi://Adw';
import Gio from 'gi://Gio';
import Gtk from 'gi://Gtk';
import {ExtensionPreferences} from 'resource:///org/gnome/Shell/Extensions/js/extensions/prefs.js';

const PAGE = [
    ['Refresh', [
        ['show-refresh-button', 'Button in the top bar'],
        ['refresh-on-display-change', 'After waking up or rotating'],
        ['refresh-on-workspace-switch', 'After switching workspaces'],
    ]],
    ['Appearance', [
        ['hide-brightness-popup', 'Hide the brightness popup'],
        ['lock-blur', 'Lock screen blur', 0, 60],
    ]],
    ['Colours', [
        ['enhance-colours', 'Enhance colours'],
        ['dither', 'Smooth greys'],
        ['contrast', 'Contrast (%)', 0, 100],
        ['saturation', 'Saturation (%)', 0, 1000],
        ['black-point', 'Black point (%)', 0, 40],
        ['white-point', 'White point (%)', 60, 100],
        ['gamma', 'Gamma (%)', 50, 200],
    ]],
];

export default class Air4CPreferences extends ExtensionPreferences {
    fillPreferencesWindow(window) {
        const settings = this.getSettings();
        const page = new Adw.PreferencesPage();
        for (const [title, rows] of PAGE) {
            const group = new Adw.PreferencesGroup({title});
            for (const [key, name, lower, upper] of rows) {
                const isSwitch = upper === undefined;
                const row = isSwitch
                    ? new Adw.SwitchRow({title: name})
                    : new Adw.SpinRow({
                        title: name,
                        adjustment: new Gtk.Adjustment({lower, upper, step_increment: 1}),
                    });
                settings.bind(key, row, isSwitch ? 'active' : 'value', Gio.SettingsBindFlags.DEFAULT);
                group.add(row);
            }
            page.add(group);
        }
        window.add(page);
    }
}
