// SPDX-License-Identifier: MIT
// Preferences: per-fan curve editor (Custom curves profile), fan names, top-bar label.

import Adw from 'gi://Adw';
import GLib from 'gi://GLib';
import Gtk from 'gi://Gtk';

import {ExtensionPreferences} from 'resource:///org/gnome/Shell/Extensions/js/extensions/prefs.js';

import {FanbarClient, parseCurve, formatCurve} from './lib/client.js';

const LABEL_MODES = [
    ['none', 'Icon only'],
    ['rpm', 'Fan speed'],
    ['temp', 'Temperature'],
    ['both', 'Fan speed and temperature'],
];

function drawCurve(area, cr, width, height, points, minPct) {
    const pad = 28;
    const w = width - pad - 18;
    const h = height - pad - 8;
    const x = t => pad + (t / 100) * w;
    const y = p => 8 + h - (p / 100) * h;
    const fg = area.get_color();

    cr.setLineWidth(1);
    cr.setSourceRGBA(fg.red, fg.green, fg.blue, 0.12);
    for (let i = 0; i <= 100; i += 20) {
        cr.moveTo(x(i), y(0));
        cr.lineTo(x(i), y(100));
        cr.moveTo(x(0), y(i));
        cr.lineTo(x(100), y(i));
    }
    cr.stroke();

    cr.setSourceRGBA(fg.red, fg.green, fg.blue, 0.55);
    cr.setFontSize(10);
    for (let i = 0; i <= 100; i += 20) {
        cr.moveTo(x(i) - 6, height - 6);
        cr.showText(`${i}°`);
        cr.moveTo(2, y(i) + 3);
        cr.showText(`${i}%`);
    }

    if (minPct > 0) { // the fan's floor: the daemon never goes below it
        cr.setSourceRGBA(0.9, 0.4, 0.3, 0.5);
        cr.setDash([4, 4], 0);
        cr.moveTo(x(0), y(minPct));
        cr.lineTo(x(100), y(minPct));
        cr.stroke();
        cr.setDash([], 0);
    }
    if (points.length < 2) {
        cr.$dispose();
        return;
    }
    cr.setSourceRGBA(0.21, 0.52, 0.89, 1);
    cr.setLineWidth(2.5);
    cr.moveTo(x(0), y(Math.max(points[0].pct, minPct)));
    for (const p of points)
        cr.lineTo(x(Math.min(p.temp, 100)), y(Math.max(p.pct, minPct)));
    cr.lineTo(x(100), y(Math.max(points[points.length - 1].pct, minPct)));
    cr.stroke();
    for (const p of points) {
        cr.arc(x(Math.min(p.temp, 100)), y(Math.max(p.pct, minPct)), 4, 0, 2 * Math.PI);
        cr.fill();
    }
    cr.$dispose();
}

export default class FanbarPreferences extends ExtensionPreferences {
    fillPreferencesWindow(window) {
        const settings = this.getSettings();
        window.set_default_size(680, 780);
        window.search_enabled = false;

        const curvesPage = new Adw.PreferencesPage({
            title: 'Curves',
            icon_name: 'preferences-system-symbolic',
        });
        const panelPage = new Adw.PreferencesPage({
            title: 'Top bar',
            icon_name: 'preferences-desktop-display-symbolic',
        });
        window.add(curvesPage);
        window.add(panelPage);

        // ---- Top bar page
        const readGroup = new Adw.PreferencesGroup({title: 'Readings'});
        const readRow = new Adw.SwitchRow({
            title: 'Show fan speeds and temperatures',
            subtitle: 'Off: the menu only sets fans, and the daemon never reads fan speeds. ' +
                'On: readings refresh every 2 s while the menu is open.',
        });
        settings.bind('show-readings', readRow, 'active', 0);
        readGroup.add(readRow);
        panelPage.add(readGroup);

        const labelGroup = new Adw.PreferencesGroup({
            title: 'Panel label',
            description: 'Text next to the fan icon. Off by default: the icon alone costs nothing. A label reads the fans every 2 s, even with readings off in the menu.',
        });
        const modeRow = new Adw.ComboRow({
            title: 'Show',
            model: Gtk.StringList.new(LABEL_MODES.map(m => m[1])),
        });
        const current = LABEL_MODES.findIndex(m => m[0] === settings.get_string('panel-label'));
        modeRow.selected = Math.max(0, current);
        modeRow.connect('notify::selected', () =>
            settings.set_string('panel-label', LABEL_MODES[modeRow.selected][0]));
        labelGroup.add(modeRow);
        const fanRow = new Adw.ComboRow({title: 'Fan', subtitle: 'Which fan the label follows'});
        labelGroup.add(fanRow);
        panelPage.add(labelGroup);

        // ---- Curves page
        const intro = new Adw.PreferencesGroup({
            title: 'Custom curves',
            description: 'Used by the "Custom curves" profile. Motherboard fans follow the CPU ' +
                'and run the curve in the chip itself; GPU fans follow the GPU. ' +
                'The dashed line is the fan\'s safe minimum.',
        });
        curvesPage.add(intro);
        const status = new Adw.ActionRow({title: 'Connecting to the fan daemon…'});
        intro.add(status);

        const toast = msg => window.add_toast(new Adw.Toast({title: msg, timeout: 4}));
        let built = false;
        const groups = [];

        const client = new FanbarClient({
            onAvailable: available => {
                status.title = available ? 'Fan daemon connected'
                    : 'Fan daemon not running: install it with sudo ./install.sh';
                status.visible = !available;
            },
            onState: state => {
                if (built)
                    return;
                built = true;
                const fanIds = ['', ...state.fans.map(f => f.id)];
                fanRow.model = Gtk.StringList.new(['Automatic',
                    ...state.fans.map(f => f.label)]);
                fanRow.selected = Math.max(0, fanIds.indexOf(settings.get_string('label-fan')));
                fanRow.connect('notify::selected', () =>
                    settings.set_string('label-fan', fanIds[fanRow.selected] ?? ''));
                for (const fan of state.fans) {
                    const g = this._fanGroup(fan, client, toast);
                    groups.push(g);
                    curvesPage.add(g);
                }
            },
        });
        window.connect('close-request', () => {
            client.destroy();
            return false;
        });
    }

    _fanGroup(fan, client, toast) {
        const group = new Adw.PreferencesGroup({
            title: fan.label,
            description: `${fan.id} · ${fan.mode === 'hardware' ? 'curve runs in the chip'
                : fan.mode === 'software' ? 'curve runs in the daemon' : 'read only'}`,
        });

        const name = new Adw.EntryRow({title: 'Name', text: fan.label, show_apply_button: true});
        name.connect('apply', () => {
            client.setLabel(fan.id, name.text.trim())
                .then(() => {
                    group.title = name.text.trim() || fan.detected;
                    toast('Name saved');
                })
                .catch(e => toast(e.message));
        });
        group.add(name);

        if (!fan.controllable) {
            group.add(new Adw.ActionRow({
                title: fan.protected ? 'Protected pump header' : 'Not controllable',
                subtitle: fan.protected
                    ? 'fanbar never changes it. To opt in, set allow_control=true for this fan in /etc/fanbar/fanbar.conf.'
                    : 'This fan is shown for monitoring only.',
            }));
            return group;
        }

        let points = parseCurve(fan.custom_curve);
        if (points.length < 2)
            points = [{temp: 35, pct: 40}, {temp: 55, pct: 60}, {temp: 70, pct: 80}, {temp: 80, pct: 100}];

        const area = new Gtk.DrawingArea({content_height: 170, margin_top: 8, margin_bottom: 8});
        area.set_draw_func((a, cr, w, h) => drawCurve(a, cr, w, h, points, fan.min));
        const areaRow = new Adw.PreferencesRow({activatable: false, child: area});
        group.add(areaRow);

        const spins = points.map((p, i) => {
            const row = new Adw.ActionRow({title: `Point ${i + 1}`});
            const temp = new Gtk.SpinButton({
                adjustment: new Gtk.Adjustment({lower: 0, upper: 120, step_increment: 1, value: p.temp}),
                valign: Gtk.Align.CENTER,
                tooltip_text: 'Temperature (°C)',
            });
            const pct = new Gtk.SpinButton({
                adjustment: new Gtk.Adjustment({lower: 0, upper: 100, step_increment: 5, value: p.pct}),
                valign: Gtk.Align.CENTER,
                tooltip_text: 'Fan speed (%)',
            });
            row.add_suffix(new Gtk.Label({label: '°C', css_classes: ['dim-label']}));
            row.add_suffix(temp);
            row.add_suffix(new Gtk.Label({label: '%', css_classes: ['dim-label']}));
            row.add_suffix(pct);
            const changed = () => {
                points[i] = {temp: temp.value, pct: pct.value};
                area.queue_draw();
            };
            temp.connect('value-changed', changed);
            pct.connect('value-changed', changed);
            group.add(row);
            return [temp, pct];
        });

        const buttons = new Gtk.Box({spacing: 8, halign: Gtk.Align.END, margin_top: 8});
        const reset = new Gtk.Button({label: 'Reset to Balanced'});
        const apply = new Gtk.Button({label: 'Apply and use Custom', css_classes: ['suggested-action']});
        buttons.append(reset);
        buttons.append(apply);
        const btnRow = new Adw.PreferencesRow({activatable: false, child: buttons});
        group.add(btnRow);

        apply.connect('clicked', async () => {
            try {
                await client.setCurve(fan.id, formatCurve(points));
                await client.setProfile('custom');
                toast(`${fan.label}: curve applied`);
            } catch (e) {
                toast(e.message);
            }
        });
        reset.connect('clicked', async () => {
            try {
                await client.setCurve(fan.id, '');
                const state = await client.refresh();
                const f = state.fans.find(x => x.id === fan.id);
                const fresh = parseCurve(f?.custom_curve);
                fresh.forEach((p, i) => {
                    if (spins[i]) {
                        spins[i][0].value = p.temp;
                        spins[i][1].value = p.pct;
                    }
                });
                toast(`${fan.label}: back to Balanced`);
            } catch (e) {
                toast(e.message);
            }
        });
        GLib.idle_add(GLib.PRIORITY_DEFAULT_IDLE, () => {
            area.queue_draw();
            return GLib.SOURCE_REMOVE;
        });
        return group;
    }
}
