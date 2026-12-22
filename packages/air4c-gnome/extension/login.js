// SPDX-License-Identifier: GPL-2.0-or-later
import {InjectionManager} from 'resource:///org/gnome/shell/extensions/extension.js';
import {AuthServicesLegacy} from 'resource:///org/gnome/shell/gdm/authServicesLegacy.js';

// GNOME only offers the fingerprint reader to unlock. Offer it to log in too.
// (The keyring then stays locked until the first password.)
export class Login {
    constructor() {
        this._injections = new InjectionManager();
        const proto = AuthServicesLegacy.prototype;

        this._injections.overrideMethod(proto, '_connectFingerprintManager', original => {
            return function () {
                const reauthOnly = this._reauthOnly;
                this._reauthOnly = true;
                original.call(this);
                this._reauthOnly = reauthOnly;
            };
        });

        // The first prompt is older than this extension.
        this._injections.overrideMethod(proto, '_handleBeginVerification', original => {
            return function () {
                if (!this._fingerprintManager) {
                    this._connectFingerprintManager();
                    if (this._fingerprintManager.readerFound)
                        this._onFingerprintChanged();
                }
                original.call(this);
            };
        });
    }

    destroy() {
        this._injections.clear();
    }
}
