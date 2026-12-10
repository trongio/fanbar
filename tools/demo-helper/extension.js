// SPDX-License-Identifier: MIT
// Test tooling, never shipped: runs inside a throwaway headless gnome-shell started by
// tools/demo.sh, clicks through the fanbar menu and saves PNG frames to $FANBAR_DEMO_OUT.

import GLib from 'gi://GLib';
import Gio from 'gi://Gio';
import Shell from 'gi://Shell';

import {Extension} from 'resource:///org/gnome/shell/extensions/extension.js';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';

const UUID = 'fanbar@trongio.github.io';

function sleep(ms) {
    return new Promise(resolve => GLib.timeout_add(GLib.PRIORITY_DEFAULT, ms, () => {
        resolve();
        return GLib.SOURCE_REMOVE;
    }));
}

function shot(path, x, y, w, h) {
    return new Promise((resolve, reject) => {
        const file = Gio.File.new_for_path(path);
        const stream = file.replace(null, false, Gio.FileCreateFlags.NONE, null);
        const shooter = new Shell.Screenshot();
        shooter.screenshot_area(Math.round(x), Math.round(y), Math.round(w), Math.round(h), stream,
            (obj, res) => {
                try {
                    obj.screenshot_area_finish(res);
                    stream.close(null);
                    resolve();
                } catch (e) {
                    reject(e);
                }
            });
    });
}

export default class DemoHelper extends Extension {
    enable() {
        console.log('demo-helper: enabled');
        this._run().catch(e => {
            console.error(`demo-helper: ${e.message}\n${e.stack}`);
            this._done('error');
        });
    }

    disable() {}

    _done(what) {
        const out = GLib.getenv('FANBAR_DEMO_OUT');
        GLib.file_set_contents(`${out}/done`, what);
    }

    async _run() {
        const out = GLib.getenv('FANBAR_DEMO_OUT');
        await sleep(5000);
        Main.overview.hide();
        const ind = Main.panel.statusArea[UUID];
        if (!ind)
            throw new Error('fanbar indicator not found');
        const monitor = Main.layoutManager.primaryMonitor;

        const menuShot = async name => {
            const [mx, my] = ind.menu.actor.get_transformed_position();
            const [mw, mh] = ind.menu.actor.get_transformed_size();
            const x = Math.max(0, mx - 24);
            await shot(`${out}/${name}.png`, x, 0, Math.min(monitor.width - x, mw + 48), my + mh + 24);
        };

        ind.menu.open(false);
        await sleep(1500);
        const frames = ['auto', 'quiet', 'balanced', 'performance', 'custom'];
        for (let i = 0; i < frames.length; i++) {
            ind._setProfile(frames[i]);
            await sleep(2600);
            await menuShot(`frame-${i}`);
        }
        ind._slider.value = 0.6;
        await sleep(3000);
        await menuShot(`frame-${frames.length}`);
        ind._setProfile('balanced');
        await sleep(2600);
        await menuShot('menu');
        ind.menu.close(false);

        ind._settings.set_boolean('show-readings', false);
        ind.menu.open(false);
        await sleep(1500);
        await menuShot('menu-set-only');
        ind.menu.close(false);
        ind._settings.set_boolean('show-readings', true);

        ind._settings.set_string('panel-label', 'both');
        await sleep(2600);
        await shot(`${out}/panel.png`, monitor.width - 420, 0, 420, Main.panel.height);

        Main.extensionManager.openExtensionPrefs(UUID, '', {});
        await sleep(9000);
        const win = global.display.focus_window;
        if (win) {
            const r = win.get_frame_rect();
            await shot(`${out}/prefs.png`, r.x - 24, r.y - 24, r.width + 48, r.height + 48);
        } else {
            await shot(`${out}/prefs.png`, 0, 0, monitor.width, monitor.height);
        }
        this._done('ok');
    }
}
