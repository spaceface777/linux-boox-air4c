// SPDX-License-Identifier: GPL-2.0-or-later
import Gio from 'gi://Gio';

const DRIVER = '/sys/bus/i2c/drivers/air4c-tcon';

// One of the files with which the E Ink controller's driver takes orders
export class PanelFile {
    constructor(name) {
        const driver = Gio.File.new_for_path(DRIVER);
        for (const info of driver.enumerate_children('standard::name', Gio.FileQueryInfoFlags.NONE, null)) {
            this._file = driver.get_child(info.get_name()).get_child(name);
            if (this._file.query_exists(null))
                return;
        }
        throw new Error(`the E Ink controller has no "${name}"`);
    }

    // Fails while the screen is off or still waking up
    write(value) {
        const stream = this._file.append_to(Gio.FileCreateFlags.NONE, null);
        try {
            stream.write_all(new TextEncoder().encode(value), null);
        } finally {
            stream.close(null);
        }
    }
}
