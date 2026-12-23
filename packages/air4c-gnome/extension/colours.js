// SPDX-License-Identifier: GPL-2.0-or-later
import Clutter from 'gi://Clutter';
import Cogl from 'gi://Cogl';
import GObject from 'gi://GObject';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';

const KEYS = ['black-point', 'white-point', 'gamma', 'contrast', 'saturation'];

const DECLARATIONS = `
${KEYS.map(key => `uniform float ${uniform(key)};`).join('\n')}
uniform float air4c_dither;

vec3 air4c_transform(vec3 c) {
    c = clamp((c - air4c_black_point) / max(air4c_white_point - air4c_black_point, 0.001), 0.0, 1.0);
    c = pow(c, vec3(1.0 / max(air4c_gamma, 0.01)));
    c = mix(c, c * c * (3.0 - 2.0 * c), air4c_contrast);
    float y = dot(c, vec3(0.2126, 0.7152, 0.0722));
    return clamp(y + (c - y) * air4c_saturation, 0.0, 1.0);
}

// Interleaved gradient noise: every pixel gets a fixed threshold, so an unchanged picture stays unchanged
vec3 air4c_dots(vec3 c) {
    float noise = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
    return mix(c, step(vec3(0.03 + 0.94 * noise), c), air4c_dither);
}
`;

const CODE = `
if (cogl_color_out.a > 0.00001)
    cogl_color_out.rgb = cogl_color_out.a *
        air4c_dots(air4c_transform(clamp(cogl_color_out.rgb / cogl_color_out.a, 0.0, 1.0)));
`;

function uniform(key) {
    return `air4c_${key.replace('-', '_')}`;
}

const PanelEffect = GObject.registerClass(
class PanelEffect extends Clutter.ShaderEffect {
    vfunc_get_static_snippet() {
        return Cogl.Snippet.new(Cogl.SnippetHook.FRAGMENT, DECLARATIONS, CODE);
    }

    vfunc_paint(node, context, flags) {
        // Screenshots are drawn somewhere else, and keep the real colours.
        const target = context.get_framebuffer();
        if (!global.stage.peek_stage_views().some(view => view.get_framebuffer() === target))
            flags |= Clutter.EffectPaintFlags.BYPASS_EFFECT;
        super.vfunc_paint(node, context, flags);
    }
});

// More contrast and colour, to make up for the pale colour filter. In its fast
// mode the panel only shows black and white, and our dots look better than its own.
export class Colours {
    constructor(_display, settings) {
        this._settings = settings;
        settings.connectObject('changed', () => this._sync(), this);
        Main.screenShield.connectObject('locked-changed', () => this._sync(), this);
        this._sync();
    }

    _sync() {
        if (!this._settings.get_boolean('enhance-colours')) {
            this._remove();
            return;
        }
        if (!this._effect) {
            this._effect = new PanelEffect();
            Main.uiGroup.add_effect(this._effect);
            // Full-screen windows would skip the effect.
            global.compositor.disable_unredirect();
        }
        for (const key of KEYS)
            this._effect.set_uniform_float(uniform(key), 1, [this._settings.get_double(key) / 100]);
        // The lock screen has real shades, see shades.js.
        const dots = this._settings.get_boolean('dither') && !Main.screenShield.locked;
        this._effect.set_uniform_float('air4c_dither', 1, [dots ? 1 : 0]);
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
        Main.screenShield.disconnectObject(this);
        this._settings.disconnectObject(this);
        this._remove();
    }
}
