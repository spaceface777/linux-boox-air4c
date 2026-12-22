// SPDX-License-Identifier: GPL-2.0-or-later
import Clutter from 'gi://Clutter';
import GLib from 'gi://GLib';
import {InjectionManager} from 'resource:///org/gnome/shell/extensions/extension.js';
import {AuthPromptStatus} from 'resource:///org/gnome/shell/gdm/authPrompt.js';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';
import {UnlockDialog} from 'resource:///org/gnome/shell/ui/unlockDialog.js';

const FINGERPRINT = 'gdm-fingerprint';
const CHECKS = 5;
const RETRIES = 3;

function inside(parent, actor) {
    return !!parent && !!actor && parent.contains(actor);
}

// A readable lock screen that listens for a fingerprint as soon as it wakes up.
// The colours are in stylesheet.css.
export class LockScreen {
    constructor(display, settings) {
        this._display = display;
        this._injections = new InjectionManager();
        const self = this;
        const proto = UnlockDialog.prototype;

        // GNOME dims and blurs the wallpaper too much for E Ink.
        this._injections.overrideMethod(proto, '_updateBackgroundEffects', original => {
            return function () {
                original.call(this);
                const radius = settings.get_int('lock-blur');
                for (const widget of this._backgroundGroup)
                    widget.get_effect('blur')?.set({brightness: 1, radius});
            };
        });

        // Keep the prompt when the clock is swiped back, so that the
        // fingerprint reader stays on.
        this._injections.overrideMethod(proto, '_maybeDestroyAuthPrompt', original => {
            this._destroyPrompt = original;
            return function () {
                self._used = false;
                const focus = global.stage.key_focus;
                if (!focus || this._authPrompt?.contains(focus) || focus === this._otherUserButton)
                    this.grab_key_focus();
            };
        });

        // The password field takes the focus, which opens the on-screen
        // keyboard. Only allow that once somebody uses the prompt.
        const watched = new WeakSet();
        this._injections.overrideMethod(proto, '_ensureAuthPrompt', original => {
            return function () {
                original.call(this);
                if (!watched.has(this)) {
                    watched.add(this);
                    this.connect('captured-event', (_actor, event) => self._watch(this, event));
                }
            };
        });
        global.stage.connectObject('notify::key-focus', () => this._guardFocus(), this);

        display.connectObject('changed', () => {
            if (display.on && this._dialog)
                this._startFingerprint(RETRIES);
        }, this);
    }

    get _dialog() {
        const dialog = Main.screenShield.locked && Main.screenShield._dialog;
        return dialog instanceof UnlockDialog ? dialog : null;
    }

    _watch(dialog, event) {
        const type = event.type();
        if (type === Clutter.EventType.KEY_PRESS)
            this._used = true;
        else if (type === Clutter.EventType.BUTTON_PRESS || type === Clutter.EventType.TOUCH_BEGIN)
            this._used ||= inside(dialog._authPrompt, global.stage.get_event_actor(event));
        return Clutter.EVENT_PROPAGATE;
    }

    _guardFocus() {
        const wrong = () => !this._used &&
            inside(this._dialog?._authPrompt, global.stage.key_focus);
        if (this._focusId || !wrong())
            return;
        this._focusId = GLib.idle_add_once(GLib.PRIORITY_DEFAULT, () => {
            this._focusId = 0;
            if (wrong())
                this._dialog.grab_key_focus();
        });
    }

    // The reader gives up after 30 seconds, and only a new prompt starts it.
    _startFingerprint(retries) {
        this._cancelCheck();
        const dialog = this._dialog;
        const prompt = dialog._authPrompt;
        if (prompt?._entry.get_text() ||
            prompt?.verificationStatus === AuthPromptStatus.VERIFICATION_SUCCEEDED)
            return;
        this._destroyPrompt.call(dialog);
        this._used = false;
        dialog._ensureAuthPrompt();

        // The previous prompt may still be using the reader. Then try again.
        let checks = CHECKS;
        this._checkId = GLib.timeout_add_seconds(GLib.PRIORITY_DEFAULT, 1, () => {
            const services = this._dialog?._authPrompt?._userVerifier?._authServices ?? [];
            const failed = services.some(s => s._unavailableServices?.has(FINGERPRINT));
            const running = services.some(s => s._activeServices?.has(FINGERPRINT));
            const hasReader = services.some(s => s._fingerprintManager?.readerFound);
            if (hasReader && !running && !failed && --checks)
                return GLib.SOURCE_CONTINUE;
            this._checkId = 0;
            if (hasReader && !running && failed && retries)
                this._startFingerprint(retries - 1);
            return GLib.SOURCE_REMOVE;
        });
    }

    _cancelCheck() {
        if (this._checkId)
            GLib.source_remove(this._checkId);
        this._checkId = 0;
    }

    destroy() {
        this._cancelCheck();
        if (this._focusId)
            GLib.source_remove(this._focusId);
        global.stage.disconnectObject(this);
        this._display.disconnectObject(this);
        this._injections.clear();
    }
}
