// SPDX-License-Identifier: MIT
// D-Bus client for fanbard. Shared by the panel indicator and the prefs window,
// so it only uses Gio/GLib (no Shell imports).

import Gio from 'gi://Gio';
import GLib from 'gi://GLib';

const BUS_NAME = 'io.github.trongio.Fanbar';
const OBJECT_PATH = '/io/github/trongio/Fanbar';
const INTERFACE = 'io.github.trongio.Fanbar1';

export const PROFILES = ['auto', 'quiet', 'balanced', 'performance', 'custom', 'fixed'];

function getBus() {
    // FANBAR_BUS=session lets a test daemon run unprivileged on the session bus.
    return GLib.getenv('FANBAR_BUS') === 'session' ? Gio.DBus.session : Gio.DBus.system;
}

export class FanbarClient {
    /**
     * @param {object} handlers
     * @param {(state: object) => void} [handlers.onState] full state (on connect, refresh, telemetry)
     * @param {(profile: string) => void} [handlers.onProfile] profile changed
     * @param {(available: boolean) => void} [handlers.onAvailable] daemon appeared / vanished
     */
    constructor(handlers = {}) {
        this._handlers = handlers;
        this._bus = getBus();
        this._telemetryId = 0;
        this._profileId = 0;
        this._wantTelemetry = false;
        this.available = false;
        this.state = null;
        this._watchId = Gio.bus_watch_name_on_connection(this._bus, BUS_NAME,
            Gio.BusNameWatcherFlags.NONE,
            () => this._appeared(),
            () => this._vanished());
    }

    _appeared() {
        this.available = true;
        this._profileId = this._bus.signal_subscribe(BUS_NAME, INTERFACE, 'ProfileChanged',
            OBJECT_PATH, null, Gio.DBusSignalFlags.NONE,
            (_c, _s, _p, _i, _n, params) => {
                const [profile] = params.deep_unpack();
                if (this.state)
                    this.state.profile = profile;
                this._handlers.onProfile?.(profile);
            });
        this._syncTelemetry();
        this._handlers.onAvailable?.(true);
        this.refresh().catch(e => console.warn(`fanbar: ${e.message}`));
    }

    _vanished() {
        this.available = false;
        this.state = null;
        this._unsubscribe();
        this._handlers.onAvailable?.(false);
    }

    _unsubscribe() {
        if (this._profileId)
            this._bus.signal_unsubscribe(this._profileId);
        if (this._telemetryId)
            this._bus.signal_unsubscribe(this._telemetryId);
        this._profileId = 0;
        this._telemetryId = 0;
    }

    /**
     * Live telemetry costs a JSON parse every couple of seconds, so it is only
     * subscribed while somebody looks at it (menu open, label shown, prefs).
     *
     * @param {boolean} want subscribe when true
     */
    setTelemetry(want) {
        this._wantTelemetry = want;
        this._syncTelemetry();
    }

    _syncTelemetry() {
        if (this._wantTelemetry && this.available && !this._telemetryId) {
            this._telemetryId = this._bus.signal_subscribe(BUS_NAME, INTERFACE, 'Telemetry',
                OBJECT_PATH, null, Gio.DBusSignalFlags.NONE,
                (_c, _s, _p, _i, _n, params) => {
                    const [json] = params.deep_unpack();
                    this._setState(json);
                });
        } else if ((!this._wantTelemetry || !this.available) && this._telemetryId) {
            this._bus.signal_unsubscribe(this._telemetryId);
            this._telemetryId = 0;
        }
    }

    _setState(json) {
        try {
            this.state = JSON.parse(json);
        } catch (e) {
            console.warn(`fanbar: bad state from daemon: ${e.message}`);
            return;
        }
        this._handlers.onState?.(this.state);
    }

    _call(method, params = null) {
        return new Promise((resolve, reject) => {
            this._bus.call(BUS_NAME, OBJECT_PATH, INTERFACE, method, params, null,
                Gio.DBusCallFlags.NONE, 30000, null, (conn, res) => {
                    try {
                        resolve(conn.call_finish(res));
                    } catch (e) {
                        if (e instanceof GLib.Error)
                            Gio.DBusError.strip_remote_error(e);
                        reject(e);
                    }
                });
        });
    }

    async refresh() {
        const reply = await this._call('GetState');
        const [json] = reply.deep_unpack();
        this._setState(json);
        return this.state;
    }

    setProfile(profile) {
        return this._call('SetProfile', new GLib.Variant('(s)', [profile]));
    }

    setFixed(percent) {
        return this._call('SetFixed', new GLib.Variant('(u)', [Math.round(percent)]));
    }

    /**
     * @param {string} fanId fan id from the state
     * @param {string} points "TEMP:PCT,..." or "" to reset to Balanced
     */
    setCurve(fanId, points) {
        return this._call('SetCurve', new GLib.Variant('(ss)', [fanId, points]));
    }

    setLabel(fanId, label) {
        return this._call('SetLabel', new GLib.Variant('(ss)', [fanId, label]));
    }

    destroy() {
        this._unsubscribe();
        if (this._watchId)
            Gio.bus_unwatch_name(this._watchId);
        this._watchId = 0;
        this._handlers = {};
    }
}

/**
 * @param {string} str "40:35,55:57"
 * @returns {{temp: number, pct: number}[]} points
 */
export function parseCurve(str) {
    return (str || '').split(',').filter(s => s.includes(':')).map(s => {
        const [t, p] = s.split(':').map(Number);
        return {temp: t, pct: p};
    });
}

/**
 * @param {{temp: number, pct: number}[]} points curve points
 * @returns {string} "TEMP:PCT,..."
 */
export function formatCurve(points) {
    return points.map(p => `${Math.round(p.temp)}:${Math.round(p.pct)}`).join(',');
}
