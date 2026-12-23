// SPDX-License-Identifier: GPL-2.0-or-later
import {Extension} from 'resource:///org/gnome/shell/extensions/extension.js';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';

import {Colours} from './colours.js';
import {Display} from './display.js';
import {Frontlight} from './frontlight.js';
import {LockScreen} from './lockScreen.js';
import {Login} from './login.js';
import {Refresh} from './refresh.js';
import {Shades} from './shades.js';
import {Sleep} from './sleep.js';
import {Tweaks} from './tweaks.js';

export default class Air4C extends Extension {
    enable() {
        const features = Main.sessionMode.isGreeter
            ? [Frontlight, Refresh, Shades, Tweaks, Login]
            : [Frontlight, Refresh, Shades, Tweaks, LockScreen, Sleep, Colours];

        this._display = new Display();
        this._features = [];
        for (const Feature of features) {
            // After a GNOME update, lose one feature rather than all of them.
            try {
                this._features.push(new Feature(this._display, this.getSettings()));
            } catch (e) {
                console.error(`Air4C: ${Feature.name} does not work: ${e}`);
            }
        }
    }

    disable() {
        this._features.reverse().forEach(feature => feature.destroy());
        this._display.destroy();
        this._features = this._display = null;
    }
}
