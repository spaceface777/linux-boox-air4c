// SPDX-License-Identifier: GPL-2.0-or-later
import {InjectionManager} from 'resource:///org/gnome/shell/extensions/extension.js';
import {Lightbox} from 'resource:///org/gnome/shell/ui/lightbox.js';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';
import {UnlockDialog} from 'resource:///org/gnome/shell/ui/unlockDialog.js';

// Small changes that suit E Ink. More of them are in stylesheet.css.
export class Tweaks {
    constructor(_display, settings) {
        this._injections = new InjectionManager();

        // Dialogs dim the desktop with a gradient, which turns into grey bands.
        this._injections.overrideMethod(Lightbox.prototype, '_init', original => {
            return function (container, params = {}) {
                if (params.radialEffect)
                    params = {...params, radialEffect: false, fadeFactor: 0};
                original.call(this, container, params);
            };
        });

        // GNOME dims and blurs the wallpaper of the lock screen too much.
        this._injections.overrideMethod(UnlockDialog.prototype, '_updateBackgroundEffects', original => {
            return function () {
                original.call(this);
                const radius = settings.get_int('lock-blur');
                for (const widget of this._backgroundGroup)
                    widget.get_effect('blur')?.set({brightness: 1, radius});
            };
        });

        // The brightness popup leaves a ghost behind.
        this._injections.overrideMethod(Main.osdWindowManager, 'show', original => {
            return function (icon, ...args) {
                if (icon?.to_string() !== 'display-brightness-symbolic' ||
                    !settings.get_boolean('hide-brightness-popup'))
                    original.call(this, icon, ...args);
            };
        });

        // High contrast is always on, and would always show this icon. Locking and
        // unlocking bring it back.
        const hide = () => Main.panel.statusArea.a11y?.container.hide();
        Main.sessionMode.connectObject('updated', hide, this);
        hide();
    }

    destroy() {
        Main.sessionMode.disconnectObject(this);
        Main.panel.statusArea.a11y?.container.show();
        this._injections.clear();
    }
}
