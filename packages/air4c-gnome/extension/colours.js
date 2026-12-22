// SPDX-License-Identifier: GPL-2.0-or-later
import Clutter from 'gi://Clutter';
import Cogl from 'gi://Cogl';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';

const KEYS = ['black-point', 'white-point', 'gamma', 'contrast', 'saturation'];

const DECLARATIONS = `
${KEYS.map(key => `uniform float ${uniform(key)};`).join('\n')}

vec3 air4c_transform(vec3 c) {
    c = clamp((c - air4c_black_point) / max(air4c_white_point - air4c_black_point, 0.001), 0.0, 1.0);
    c = pow(c, vec3(1.0 / max(air4c_gamma, 0.01)));
    c = mix(c, c * c * (3.0 - 2.0 * c), air4c_contrast);
    float y = dot(c, vec3(0.2126, 0.7152, 0.0722));
    return clamp(y + (c - y) * air4c_saturation, 0.0, 1.0);
}
`;

const CODE = `
if (cogl_color_out.a > 0.00001)
    cogl_color_out.rgb = cogl_color_out.a *
        air4c_transform(clamp(cogl_color_out.rgb / cogl_color_out.a, 0.0, 1.0));
`;

function uniform(key) {
    return `air4c_${key.replace('-', '_')}`;
}

// Optional: more contrast and colour, to make up for the pale colour filter
export class Colours {
    constructor(_display, settings) {
        this._settings = settings;
        settings.connectObject('changed', () => this._sync(), this);
        Main.sessionMode.connectObject('updated', () => this._sync(), this);
        this._sync();
    }

    _sync() {
        if (!this._settings.get_boolean('enhance-colours') || Main.sessionMode.isLocked) {
            this._remove();
            return;
        }
        if (!this._effect) {
            this._effect = Clutter.ShaderEffect.new_with_snippet(
                Cogl.Snippet.new(Cogl.SnippetHook.FRAGMENT, DECLARATIONS, CODE));
            Main.uiGroup.add_effect(this._effect);
            // Full-screen windows would skip the effect.
            global.compositor.disable_unredirect();
        }
        for (const key of KEYS)
            this._effect.set_uniform_float(uniform(key), 1, [this._settings.get_double(key) / 100]);
        this._effect.queue_repaint();
    }

    _remove() {
        if (!this._effect)
            return;
        Main.uiGroup.remove_effect(this._effect);
        this._effect = null;
        global.compositor.enable_unredirect();
    }

    destroy() {
        Main.sessionMode.disconnectObject(this);
        this._settings.disconnectObject(this);
        this._remove();
    }
}
