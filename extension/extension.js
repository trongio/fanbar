// SPDX-License-Identifier: MIT
// fanbar: fan icon in the top bar, profiles and live fan readings in its menu.
// The extension never touches hardware: it talks to the fanbard system daemon
// over D-Bus. With the menu closed and no panel label it does no periodic work.

import Clutter from 'gi://Clutter';
import Gio from 'gi://Gio';
import GLib from 'gi://GLib';
import GObject from 'gi://GObject';
import St from 'gi://St';

import {Extension} from 'resource:///org/gnome/shell/extensions/extension.js';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';
import * as PanelMenu from 'resource:///org/gnome/shell/ui/panelMenu.js';
import * as PopupMenu from 'resource:///org/gnome/shell/ui/popupMenu.js';
import * as Slider from 'resource:///org/gnome/shell/ui/slider.js';

import {FanbarClient} from './lib/client.js';

const PROFILE_ITEMS = [
    ['auto', 'Auto', 'BIOS and driver defaults'],
    ['quiet', 'Quiet', null],
    ['balanced', 'Balanced', null],
    ['performance', 'Performance', null],
    ['custom', 'Custom curves', null],
];

const README_URL = 'https://github.com/trongio/fanbar#install';

function fmtTemp(t) {
    return Number.isFinite(t) ? `${Math.round(t)}°C` : '';
}

const FanRow = GObject.registerClass(
class FanRow extends PopupMenu.PopupBaseMenuItem {
    _init() {
        super._init({reactive: false, can_focus: false, style_class: 'fanbar-fan-row'});
        this._name = new St.Label({x_expand: true, y_align: Clutter.ActorAlign.CENTER});
        this._tag = new St.Label({style_class: 'fanbar-tag', y_align: Clutter.ActorAlign.CENTER});
        this._value = new St.Label({style_class: 'fanbar-value', y_align: Clutter.ActorAlign.CENTER});
        this.add_child(this._name);
        this.add_child(this._tag);
        this.add_child(this._value);
    }

    update(fan) {
        this._name.text = fan.label;
        let tag = '';
        if (fan.forced)
            tag = 'MAX';
        else if (fan.protected && !fan.controllable)
            tag = 'pump';
        else if (!fan.controllable)
            tag = 'read-only';
        this._tag.text = tag;
        this._tag.visible = tag !== '';
        const parts = [];
        if (fan.rpm !== null && fan.rpm !== undefined)
            parts.push(`${fan.rpm} rpm`);
        if (fan.mode !== 'monitor' || fan.rpm === null)
            parts.push(`${fan.percent}%`);
        if (fan.mode !== 'monitor')
            parts.push(fmtTemp(fan.temp));
        this._value.text = parts.join('  ');
    }
});

const FanbarIndicator = GObject.registerClass(
class FanbarIndicator extends PanelMenu.Button {
    _init(ext) {
        super._init(0.5, 'Fan control', false);
        this._ext = ext;
        this._settings = ext.getSettings();
        this._profile = null;
        this._fixedTimeout = 0;
        this._fanRows = new Map();
        this._fanIds = '';

        const box = new St.BoxLayout({style_class: 'panel-status-menu-box'});
        this._icon = new St.Icon({style_class: 'system-status-icon'});
        this._label = new St.Label({
            y_align: Clutter.ActorAlign.CENTER,
            style_class: 'fanbar-panel-label',
            visible: false,
        });
        box.add_child(this._icon);
        box.add_child(this._label);
        this.add_child(box);
        this._setIcon('offline');

        this._buildMenu();
        this._onAvailable(false);

        this._client = new FanbarClient({
            onState: s => this._onState(s),
            onProfile: p => this._onProfile(p),
            onAvailable: a => this._onAvailable(a),
        });

        this._pollId = 0;
        this.menu.connect('open-state-changed', () => this._syncPolling());
        this._settingsIds = [
            this._settings.connect('changed::panel-label', () => this._syncLabel()),
            this._settings.connect('changed::show-readings', () => this._syncReadings()),
            this._settings.connect('changed::label-fan', () => this._syncLabel()),
        ];
        this._syncLabel();
    }

    _buildMenu() {
        this._status = new PopupMenu.PopupMenuItem('', {reactive: false, can_focus: false});
        this._status.add_style_class_name('fanbar-status');
        this.menu.addMenuItem(this._status);

        this._offline = new PopupMenu.PopupMenuItem('Fan daemon not running. Click for install steps.');
        this._offline.connect('activate', () => {
            Gio.AppInfo.launch_default_for_uri_async(README_URL, null, null, null);
        });
        this.menu.addMenuItem(this._offline);

        this._profileSection = new PopupMenu.PopupMenuSection();
        this._profileItems = new Map();
        for (const [id, title, hint] of PROFILE_ITEMS) {
            const item = new PopupMenu.PopupMenuItem(title);
            if (hint) {
                const h = new St.Label({
                    text: hint,
                    style_class: 'fanbar-hint',
                    x_expand: true,
                    x_align: Clutter.ActorAlign.END,
                    y_align: Clutter.ActorAlign.CENTER,
                });
                item.add_child(h);
            }
            item.connect('activate', () => this._setProfile(id));
            this._profileItems.set(id, item);
            this._profileSection.addMenuItem(item);
        }

        this._fixedItem = new PopupMenu.PopupMenuItem('Fixed speed');
        this._fixedValue = new St.Label({
            style_class: 'fanbar-value',
            x_expand: true,
            x_align: Clutter.ActorAlign.END,
            y_align: Clutter.ActorAlign.CENTER,
        });
        this._fixedItem.add_child(this._fixedValue);
        this._fixedItem.connect('activate', () => this._setFixed(this._slider.value * 100, true));
        this._profileItems.set('fixed', this._fixedItem);
        this._profileSection.addMenuItem(this._fixedItem);

        this._sliderItem = new PopupMenu.PopupBaseMenuItem({activate: false});
        this._slider = new Slider.Slider(0.5);
        this._slider.accessible_name = 'Fixed fan speed';
        this._slider.connect('notify::value', () => {
            if (this._syncingSlider)
                return;
            this._fixedValue.text = `${Math.round(this._slider.value * 100)}%`;
            this._setFixed(this._slider.value * 100, false);
        });
        this._sliderItem.add_child(this._slider);
        this._profileSection.addMenuItem(this._sliderItem);
        this.menu.addMenuItem(this._profileSection);

        this._fansSep = new PopupMenu.PopupSeparatorMenuItem('Fans');
        this.menu.addMenuItem(this._fansSep);
        this._fanSection = new PopupMenu.PopupMenuSection();
        this.menu.addMenuItem(this._fanSection);

        this.menu.addMenuItem(new PopupMenu.PopupSeparatorMenuItem());
        this._editItem = this.menu.addAction('Edit curves…', () => this._ext.openPreferences());
    }

    _setIcon(name) {
        if (this._iconName === name)
            return;
        this._iconName = name;
        const file = Gio.File.new_for_path(`${this._ext.path}/icons/fanbar-${name}-symbolic.svg`);
        this._icon.gicon = new Gio.FileIcon({file});
    }

    _onAvailable(available) {
        this._syncPolling();
        this._offline.visible = !available;
        this._profileSection.actor.visible = available;
        this._syncReadings();
        this._editItem.visible = available;
        if (!available) {
            this._status.label.text = 'Fan control';
            this._setIcon('offline');
            this._icon.remove_style_class_name('fanbar-critical');
            this._label.visible = false;
            this._fanSection.removeAll();
            this._fanRows.clear();
            this._fanIds = '';
        }
    }

    _onProfile(profile) {
        this._profile = profile;
        this._setIcon(profile);
        for (const [id, item] of this._profileItems)
            item.setOrnament(id === profile ? PopupMenu.Ornament.DOT : PopupMenu.Ornament.NONE);
    }

    _onState(s) {
        this._onProfile(s.profile);
        const critical = s.critical || s.fans.some(f => f.forced);
        if (critical)
            this._icon.add_style_class_name('fanbar-critical');
        else
            this._icon.remove_style_class_name('fanbar-critical');

        let status = 'Fan control';
        if (this._showReadings()) {
            status = `CPU ${fmtTemp(s.cpu_temp)}`;
            const gpu = s.fans.find(f => f.class === 'gpu');
            if (gpu)
                status += `   GPU ${fmtTemp(gpu.temp)}`;
        }
        if (critical)
            status += '   critical: fans at 100%';
        this._status.label.text = status;

        if (!this._fixedTimeout) {
            this._syncingSlider = true;
            this._slider.value = s.fixed / 100;
            this._syncingSlider = false;
            this._fixedValue.text = `${s.fixed}%`;
        }

        const ids = s.fans.map(f => f.id).join('|');
        if (ids !== this._fanIds) {
            this._fanIds = ids;
            this._fanSection.removeAll();
            this._fanRows.clear();
            for (const fan of s.fans) {
                const row = new FanRow();
                this._fanRows.set(fan.id, row);
                this._fanSection.addMenuItem(row);
            }
        }
        for (const fan of s.fans)
            this._fanRows.get(fan.id)?.update(fan);
        this._updateLabel(s);
    }

    _syncLabel() {
        this._syncPolling();
        if (this._client.state)
            this._updateLabel(this._client.state);
        else
            this._label.visible = false;
    }

    _showReadings() {
        return this._settings.get_boolean('show-readings');
    }

    _syncReadings() {
        const show = (this._client?.available ?? false) && this._showReadings();
        this._fansSep.visible = show;
        this._fanSection.actor.visible = show;
        if (this._client?.state)
            this._onState(this._client.state);
        this._syncPolling();
    }

    // Readings are fetched only while visible: menu open with readings on, or panel
    // label on. Otherwise the extension has no timer and the daemon reads no fan speeds.
    _syncPolling() {
        const want = this._client?.available &&
            ((this.menu.isOpen && this._showReadings()) ||
             this._settings.get_string('panel-label') !== 'none');
        if (want && !this._pollId) {
            this._poll();
            this._pollId = GLib.timeout_add_seconds(GLib.PRIORITY_DEFAULT, 2, () => {
                this._poll();
                return GLib.SOURCE_CONTINUE;
            });
        } else if (!want && this._pollId) {
            GLib.source_remove(this._pollId);
            this._pollId = 0;
        }
    }

    _poll() {
        this._client.refresh().catch(e => console.warn(`fanbar: ${e.message}`));
    }

    _updateLabel(s) {
        const mode = this._settings.get_string('panel-label');
        if (mode === 'none') {
            this._label.visible = false;
            return;
        }
        const wanted = this._settings.get_string('label-fan');
        const fan = s.fans.find(f => f.id === wanted) ??
            s.fans.find(f => f.controllable && f.rpm !== null) ?? s.fans[0];
        const parts = [];
        if ((mode === 'rpm' || mode === 'both') && fan?.rpm !== null && fan?.rpm !== undefined)
            parts.push(`${fan.rpm} rpm`);
        else if ((mode === 'rpm' || mode === 'both') && fan)
            parts.push(`${fan.percent}%`);
        if (mode === 'temp' || mode === 'both')
            parts.push(fmtTemp(fan?.class === 'gpu' ? fan.temp : s.cpu_temp));
        this._label.text = parts.join(' ');
        this._label.visible = parts.length > 0;
    }

    _setProfile(id) {
        if (id === 'fixed') {
            this._setFixed(this._slider.value * 100, true);
            return;
        }
        this._client.setProfile(id).catch(e => this._error(e));
    }

    _setFixed(pct, now) {
        if (this._fixedTimeout) {
            GLib.source_remove(this._fixedTimeout);
            this._fixedTimeout = 0;
        }
        const send = () => {
            this._fixedTimeout = 0;
            this._client.setFixed(pct).catch(e => this._error(e));
            return GLib.SOURCE_REMOVE;
        };
        if (now)
            send();
        else // dragging the slider: send once it settles
            this._fixedTimeout = GLib.timeout_add(GLib.PRIORITY_DEFAULT, 350, send);
    }

    _error(e) {
        console.warn(`fanbar: ${e.message}`);
        Main.notify('Fan control', e.message);
    }

    destroy() {
        if (this._pollId)
            GLib.source_remove(this._pollId);
        this._pollId = 0;
        if (this._fixedTimeout)
            GLib.source_remove(this._fixedTimeout);
        this._fixedTimeout = 0;
        for (const id of this._settingsIds)
            this._settings.disconnect(id);
        this._client.destroy();
        this._client = null;
        this._settings = null;
        super.destroy();
    }
});

export default class FanbarExtension extends Extension {
    enable() {
        this._indicator = new FanbarIndicator(this);
        Main.panel.addToStatusArea(this.uuid, this._indicator);
    }

    disable() {
        this._indicator?.destroy();
        this._indicator = null;
    }
}
