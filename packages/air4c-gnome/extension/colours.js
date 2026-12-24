// SPDX-License-Identifier: GPL-2.0-or-later
import Cogl from 'gi://Cogl';
import Gio from 'gi://Gio';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';

const KEYS = ['black-point', 'white-point', 'gamma', 'contrast', 'saturation'];

// Four thresholds in a number, and four numbers in a vector
const [, dots] = Gio.File.new_for_uri(import.meta.url).get_parent().get_child('dots.bin').load_contents(null);
const DOTS = new Uint32Array(dots.slice().buffer).join('u,').replace(/((?:\d+u,){3}\d+)u?/g, 'uvec4($1u)');

const FUNCTIONS = `
const highp uvec4 DOTS[576] = uvec4[576](${DOTS});

vec3 air4c_transform(vec3 c) {
    c = clamp((c - BLACK_POINT) / max(WHITE_POINT - BLACK_POINT, 0.001), 0.0, 1.0);
    c = pow(c, vec3(1.0 / max(GAMMA, 0.01)));
    c = mix(c, c * c * (3.0 - 2.0 * c), CONTRAST);
    float y = dot(c, vec3(0.2126, 0.7152, 0.0722));
    return clamp(y + (c - y) * SATURATION, 0.0, 1.0);
}

// Every pixel has a fixed threshold, so an unchanged picture stays unchanged. The
// table fits the panel's colour filters, see dots.py. It is upright in portrait, but
// the panel is mounted a quarter turn from that ("rotation" in air4c.dts), and
// Mutter's own buffers count the rows from the top.
vec3 air4c_dots(vec3 c) {
    ivec2 p = ivec2(gl_FragCoord.xy) % 96;
    int i = p.x * 96 + 95 - p.y;
    highp uint threshold = DOTS[i / 16][i / 4 % 4] >> uint(i % 4 * 8) & 255u;
    return step(vec3(0.03 + 0.94 * (float(threshold) + 0.5) / 256.0), c);
}
`;

// More contrast and colour, to make up for the pale colour filter. In its fast
// mode the panel only shows black and white, and our dots look better than its own.
// Mutter does this last, on the way to the screen.
export class Colours {
    constructor(settings) {
        this._settings = settings;
        this._snippets = {};
        settings.connectObject('changed', () => {
            this._snippets = {};
            this._sync();
        }, this);
        Main.screenShield.connectObject('locked-changed', () => this._sync(), this);
        // Every change of the monitors makes new views.
        this._monitors = global.backend.get_monitor_manager();
        this._monitors.connectObject('monitors-changed', () => this._sync(), this);
        this._sync();
    }

    _sync() {
        if (!this._settings.get_boolean('enhance-colours')) {
            this._show(null);
            return;
        }
        // The lock screen has real shades, see shades.js.
        const dots = this._settings.get_boolean('dither') && !Main.screenShield.locked;
        this._show(this._snippets[dots] ??= this._snippet(dots));
    }

    _snippet(dots) {
        const values = KEYS.map(key => `#define ${key.replace('-', '_').toUpperCase()} ` +
            `${(this._settings.get_double(key) / 100).toFixed(4)}\n`);
        const colour = 'air4c_transform(clamp(cogl_color_out.rgb, 0.0, 1.0))';
        return Cogl.Snippet.new(Cogl.SnippetHook.FRAGMENT, values.join('') + FUNCTIONS,
            `cogl_color_out.rgb = ${dots ? `air4c_dots(${colour})` : colour};`);
    }

    // Only the E Ink panel needs it. Other screens can come over the network.
    _show(snippet) {
        const panels = this._monitors.get_monitors().filter(m => m.is_builtin()).map(m => m.get_connector());
        for (const view of global.stage.peek_stage_views())
            view.set_output_snippet(panels.includes(view.name) ? snippet : null);
    }

    destroy() {
        this._monitors.disconnectObject(this);
        Main.screenShield.disconnectObject(this);
        this._settings.disconnectObject(this);
        this._show(null);
    }
}
