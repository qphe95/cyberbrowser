// testdriver.js's automation for wpt_server.js: its clicks, keys and action
// sequences go in through the engine's input entry (__cyberInput, dom_events.js),
// the way the browser's own input does.
(function () {
    'use strict';
    const internal = window.test_driver_internal;
    internal.in_automation = true;

    const frame = w => new Promise(r => w.requestAnimationFrame(() => r()));
    const pause = ms => new Promise(r => setTimeout(r, ms));

    /* (the accessibility tree's role and name, from the engine) */
    /* FedCM dialogs (idl_apis3_impl.js keeps the open one in __cyberShared.fedcm.dialog) */
    const fedcmOf = function (context) {
        const w = context || window;
        try { void w.IdentityCredential; } catch (e) { }
        const sh = (w && w.__cyberShared) || window.__cyberShared;
        return sh && sh.fedcm;
    };
    const fedcmDialog = function (context) {
        const s = fedcmOf(context);
        if (!s || !s.dialog) throw new Error('no such alert');
        return s.dialog;
    };
    internal.get_fedcm_dialog_type = async function (context) { return fedcmDialog(context).type; };
    internal.get_fedcm_dialog_title = async function (context) { const d = fedcmDialog(context); return { title: d.title || '', subtitle: d.subtitle }; };
    internal.get_fedcm_account_list = async function (context) {
        const d = fedcmDialog(context);
        if (!d.accounts) throw new Error('no such alert');
        return d.accounts.map(function (a) { return Object.assign({}, a); });
    };
    internal.select_fedcm_account = async function (index, context) {
        const d = fedcmDialog(context);
        if (d.type !== 'AccountChooser' || !d.accounts || !(index >= 0 && index < d.accounts.length)) throw new Error('invalid argument');
        d.settle(true, index);
    };
    internal.cancel_fedcm_dialog = async function (context) { const d = fedcmDialog(context); d.settle(false, new DOMException('The user cancelled the request.', 'NetworkError')); };
    internal.click_fedcm_dialog_button = async function (button, context) {
        const d = fedcmDialog(context);
        if (d.type === 'Error' && (button === 'ErrorGotIt' || button === 'ErrorMoreDetails')) { d.settle(true, button); return; }
        if (d.type === 'ConfirmIdpLogin' && button === 'ConfirmIdpLoginContinue') { d.settle(true, button); return; }
        throw new Error('invalid argument');
    };
    internal.set_fedcm_delay_enabled = async function (enabled, context) { const s = fedcmOf(context); if (s) s.delay = !!enabled; };
    internal.reset_fedcm_cooldown = async function (context) { const s = fedcmOf(context); if (s) s.cooldown = 0; };
    internal.get_computed_role = async function (element) {
        const w = element.ownerDocument.defaultView || window;
        return w.__cyberAccessibility.role(element);
    };
    internal.get_computed_label = async function (element) {
        const w = element.ownerDocument.defaultView || window;
        return w.__cyberAccessibility.label(element);
    };

    /* (cookies: the ones script can see, each expired for every path and domain it could have been set for) */
    /* (a context of another origin, the test's root window as setTestContextUsingRootWindow makes it: this window's cookies, which are what it asks about) */
    const ctxWin = function (context) { try { if (context && context.document) return context; } catch (e) { } return window; };
    internal.delete_all_cookies = async function (context) {
        const w = ctxWin(context);
        const d = w.document;
        const host = w.location.hostname, parts = host.split('.');
        const domains = [''];
        for (let i = 0; i < parts.length - 1; i++) domains.push('; domain=' + parts.slice(i).join('.'));
        const segs = w.location.pathname.split('/');
        const paths = ['/'];
        for (let i = 1; i < segs.length; i++) paths.push(segs.slice(0, i + 1).join('/'), segs.slice(0, i + 1).join('/') + '/');
        /* (a nameless cookie: its value alone names it) */
        const names = d.cookie.split(';').map(c => { const s = c.trim(), e = s.indexOf('='); return e < 0 ? s : s.slice(0, e) + '='; }).filter(n => n !== '' && n !== '=');
        for (const n of new Set(names))
            for (const dm of domains) for (const p of paths) {
                d.cookie = n + '; expires=Thu, 01 Jan 1970 00:00:00 GMT; path=' + p + dm;
                d.cookie = n + '; expires=Thu, 01 Jan 1970 00:00:00 GMT; path=' + p + dm + '; secure';
            }
    };
    internal.get_all_cookies = async function (context) {
        const w = ctxWin(context), d = w.document;
        /* (the engine's list: each cookie's attributes too, as WebDriver's cookie objects have them) */
        if (typeof w.__cyberCookieList === 'function') {
            const t = String(w.__cyberCookieList(w.location.href.replace(/#.*$/, '')) || '');
            const SS = ['Lax', 'Lax', 'Strict', 'None'];
            return t ? t.split('\u001e').map(r => {
                const f = r.split('\u001f');
                const c = { name: f[0], value: f[1], path: f[3], domain: f[6] === '1' ? f[2] : '.' + f[2], secure: f[5] === '1', httpOnly: false, sameSite: SS[+f[7] || 0] };
                if (+f[4]) c.expiry = +f[4];
                return c;
            }) : [];
        }
        return d.cookie.split(';').map(c => c.trim()).filter(Boolean).map(c => { const e = c.indexOf('='); return { name: e < 0 ? '' : c.slice(0, e), value: e < 0 ? c : c.slice(e + 1) }; });
    };
    internal.get_named_cookie = async function (name, context) {
        const all = await internal.get_all_cookies(context);
        const c = all.find(x => x.name === name);
        if (!c) throw new Error('no such cookie');
        return c;
    };

    internal.click = async function (element, coords) {
        const w = element.ownerDocument.defaultView || window;
        const input = w.__cyberInput;
        input.move(coords.x, coords.y);
        input.down(coords.x, coords.y, 0);
        input.up(coords.x, coords.y, 0);
        await frame(w);
    };

    internal.send_keys = async function (element, keys) {
        const w = element.ownerDocument.defaultView || window;
        if (element.ownerDocument.activeElement !== element) element.focus();
        /* (WebDriver: a modifier stays down to the end, or to the null key; the rest pressed and let go) */
        const MODS = { '\uE008': 1, '\uE009': 1, '\uE00A': 1, '\uE03D': 1, '\uE050': 1, '\uE051': 1, '\uE052': 1, '\uE053': 1 };
        const held = [];
        const release = () => { while (held.length) w.__cyberInput.keyUp(held.pop(), element); };
        for (const ch of keys) {
            if (ch === '\uE000') { release(); continue; }
            if (MODS[ch]) {
                if (held.indexOf(ch) < 0) { held.push(ch); w.__cyberInput.keyDown(ch, element); }
                continue;
            }
            w.__cyberInput.keyDown(ch, element);
            w.__cyberInput.keyUp(ch, element);
        }
        release();
        await frame(w);
    };

    /* An origin (viewport, pointer or an element, the center of what's of it
     * in view: WebDriver "get in view center point") as coordinates in the
     * window. */
    function at(w, action, last) {
        const o = action.origin;
        if (o === 'pointer') return [last[0] + action.x, last[1] + action.y];
        if (o && typeof o === 'object') {
            const r = o.getBoundingClientRect();
            const left = Math.max(0, r.left), right = Math.min(w.innerWidth, r.right);
            const top = Math.max(0, r.top), bottom = Math.min(w.innerHeight, r.bottom);
            return [Math.floor((left + right) / 2) + action.x, Math.floor((top + bottom) / 2) + action.y];
        }
        return [action.x, action.y];
    }

    /* (Reporting: a test report queued for the context's ReportingObservers, reporting.js) */
    internal.generate_test_report = async function (message, context) {
        const w = context || window;
        if (typeof w.__cyberQueueReport !== 'function') throw new Error('generate_test_report() is not supported');
        w.__cyberQueueReport('test', { message: String(message) });
    };
    /* (WebAuthn's virtual authenticators, idl_apis3_impl.js __cyberVirtualAuth: PublicKeyCredential touched first, its
     * bundle lazy) */
    const vaOf = function (context) {
        const w = context || window;
        void w.PublicKeyCredential;
        if (!w.__cyberVirtualAuth) throw new Error('add_virtual_authenticator() is not implemented by testdriver-vendor.js');
        return w.__cyberVirtualAuth;
    };
    internal.add_virtual_authenticator = async function (config, context) { return vaOf(context).add(config); };
    internal.remove_virtual_authenticator = async function (id, context) { vaOf(context).remove(id); };
    internal.add_credential = async function (id, credential, context) { await vaOf(context).addCredential(id, credential); };
    internal.get_credentials = async function (id, context) { return vaOf(context).credentials(id); };
    internal.remove_credential = async function (id, credentialId, context) { vaOf(context).removeCredential(id, credentialId); };
    internal.remove_all_credentials = async function (id, context) { vaOf(context).removeAll(id); };
    internal.set_user_verified = async function (id, uv, context) { vaOf(context).setUV(id, uv && typeof uv === 'object' ? uv.isUserVerified : uv); };
    /* (permissions: the state a query reports for the descriptor's name, platform_api.js __cyberPermissionSet) */
    /* (testdriver.js passes { descriptor, state } and the context; the bidi call, descriptor and state) */
    internal.set_permission = async function (a, b, c) {
        let descriptor = a, state = b, context = c;
        if (a && typeof a === 'object' && 'descriptor' in a) { descriptor = a.descriptor; state = a.state; context = b; }
        const w = context && typeof context === 'object' && context.window === context ? context : window;
        /* (the camera's pan-tilt-zoom permission its own one, "camera-ptz": granting it grants the camera too) */
        if (typeof w.__cyberPermissionSet === 'function') {
            if (descriptor && descriptor.name === 'camera' && descriptor.panTiltZoom) {
                w.__cyberPermissionSet('camera-ptz', state);
                if (state === 'granted') w.__cyberPermissionSet('camera', state);
            } else w.__cyberPermissionSet(descriptor && descriptor.name, state);
        }
    };
    /* (Device Posture's emulation: idl_apis3_impl.js __cyberPosture, navigator.devicePosture made first) */
    internal.set_device_posture = async function (posture, context) {
        const w = context || window;
        void w.navigator.devicePosture;
        if (typeof w.__cyberPosture !== 'function') throw new Error('set_device_posture() is not supported');
        w.__cyberPosture(String(posture));
    };
    internal.clear_device_posture = async function (context) {
        const w = context || window;
        void w.navigator.devicePosture;
        if (typeof w.__cyberPosture === 'function') w.__cyberPosture(null);
    };
    /* (Digital Credentials' virtual wallet: how it answers, kept on the top-level window, idl_apis2_impl.js dcFlow) */
    internal.set_virtual_wallet_behavior = async function (action, protocol, response, context) {
        let w = window;
        try { w = window.top || window; void w.document; } catch (e) { w = window; }
        if (action === 'clear' || !action) w.__cyberWallet = null;
        else w.__cyberWallet = { mode: String(action), protocol: protocol || null, data: response === null ? undefined : response };
    };
    /* (the window minimized: the page hidden, platform_api.js __cyberSetPageHidden; its rect set again: visible) */
    internal.minimize_window = async function (context) {
        const w = context || window;
        const rect = { x: w.screenX || 0, y: w.screenY || 0, width: w.outerWidth, height: w.outerHeight };
        if (typeof w.__cyberSetPageHidden !== 'function') throw new Error('minimize_window() is not supported');
        w.__cyberSetPageHidden(true);
        return rect;
    };
    internal.set_window_rect = async function (rect, context) {
        const w = context || window;
        if (typeof w.__cyberSetPageHidden === 'function') w.__cyberSetPageHidden(false);
    };
    internal.get_window_rect = async function (context) {
        const w = context || window;
        return { x: w.screenX || 0, y: w.screenY || 0, width: w.outerWidth, height: w.outerHeight };
    };
    /* (WebDriver BiDi permissions.setPermission: the classic one's, for the descriptor) */
    internal.bidi = internal.bidi || {};
    internal.bidi.permissions = Object.assign(internal.bidi.permissions || {}, {
        set_permission: async function (params) { return internal.set_permission(params && params.descriptor, params && params.state, null); }
    });
    /* (WebDriver BiDi emulation.setGeolocationOverride: the position (or error) Geolocation answers with, idl_apis2_impl.js) */
    internal.bidi.emulation = Object.assign(internal.bidi.emulation || {}, {
        set_geolocation_override: async function (params) {
            let w = window;
            try { w = window.top || window; void w.document; } catch (e) { w = window; }
            if (params && params.coordinates) w.__cyberGeo = { coordinates: params.coordinates };
            else if (params && params.error) w.__cyberGeo = { error: params.error };
            else w.__cyberGeo = null;
        }
    });
    /* (Generic Sensor's virtual sensors: idl_apis2_impl.js __cyberSensors, its bundle loaded first) */
    const sensorsOf = function (context) {
        const w = context || window;
        void w.Accelerometer;
        if (!w.__cyberSensors) throw new Error('virtual sensors are not supported');
        return w.__cyberSensors;
    };
    internal.create_virtual_sensor = async function (type, params, context) { sensorsOf(context).create(type, params || {}); };
    internal.update_virtual_sensor = async function (type, reading, context) { sensorsOf(context).update(type, reading); };
    internal.remove_virtual_sensor = async function (type, context) { sensorsOf(context).remove(type); };
    internal.get_virtual_sensor_information = async function (type, context) { return sensorsOf(context).info(type); };
    /* (Compute Pressure's virtual sources: idl_apis2_impl.js __cyberPressure, its bundle loaded first) */
    const pressureOf = function (context) {
        const w = context || window;
        void w.PressureObserver;
        if (!w.__cyberPressure) throw new Error('virtual pressure sources are not supported');
        return w.__cyberPressure;
    };
    internal.create_virtual_pressure_source = async function (type, metadata, context) { pressureOf(context).create(type, metadata || {}); };
    internal.update_virtual_pressure_source = async function (type, sample, est, context) { pressureOf(context).update(type, sample, est); };
    internal.remove_virtual_pressure_source = async function (type, context) { pressureOf(context).remove(type); };
    internal.action_sequence = async function (actions, context) {
        const w = context || window;
        /* (a touch or pen pointer: a finger) */
        const finger = s => s.type === 'pointer' && s.parameters && s.parameters.pointerType && s.parameters.pointerType !== 'mouse';
        const input = w.__cyberInput;
        const ticks = actions.reduce((n, s) => Math.max(n, s.actions.length), 0);
        /* (from its start too: a chain sent while another is finishing) */
        input.wheelEnd();
        /* (WebDriver's input state: a pointer stays where an earlier chain left it) */
        const last = w.__cyberPointers || (w.__cyberPointers = new Map());
        /* (each chain numbers its sources anew: the nth pointer of a kind is the same one) */
        const place = new Map(), kinds = new Map();
        for (const s of actions) {
            const kind = s.type + ':' + (s.parameters && s.parameters.pointerType || 'mouse');
            const n = kinds.get(kind) || 0;
            kinds.set(kind, n + 1);
            place.set(s, kind + ':' + n);
        }
        for (let t = 0; t < ticks; t++) {
            let wait = 0;
            for (const source of actions) {
                const a = source.actions[t];
                if (!a) continue;
                if (a.duration > wait) wait = a.duration;
                const pos = last.get(place.get(source)) || [0, 0];
                switch (a.type) {
                case 'pointerMove': {
                    const p = at(w, a, pos);
                    last.set(place.get(source), p);
                    if (!finger(source)) input.move(p[0], p[1]);
                    else if (source.down) input.touchMove(p[0], p[1]);
                    break;
                }
                case 'pointerDown':
                    if (finger(source)) { source.down = true; input.touchDown(pos[0], pos[1]); }
                    else input.down(pos[0], pos[1], a.button || 0);
                    break;
                case 'pointerUp':
                    if (finger(source)) { source.down = false; input.touchUp(pos[0], pos[1]); }
                    else input.up(pos[0], pos[1], a.button || 0);
                    break;
                case 'scroll': {
                    const p = at(w, a, pos);
                    input.wheel(p[0], p[1], a.deltaX || 0, a.deltaY || 0);
                    break;
                }
                case 'keyDown': input.keyDown(a.value, w.document.activeElement); break;
                case 'keyUp': input.keyUp(a.value, w.document.activeElement); break;
                }
            }
            if (wait) await pause(wait);
            await frame(w);
        }
        /* (an action chain's wheel events are a transaction of their own) */
        input.wheelEnd();
    };

    /* (WebDriver BiDi Bluetooth emulation: the engine's simulated adapter and peripherals, idl_apis3_impl.js __cyberBtSim) */
    {
        const sim = () => {
            try { void navigator.bluetooth; } catch (e) { }
            const s = window.__cyberBtSim;
            if (!s) throw new Error('Web Bluetooth emulation is not available');
            return s;
        };
        const ev = kind => ({ subscribe: async () => { sim(); }, on: cb => sim().on(kind, cb) });
        internal.bidi = internal.bidi || {};
        internal.bidi.bluetooth = Object.assign(internal.bidi.bluetooth || {}, {
            handle_request_device_prompt: async p => sim().prompt(p),
            simulate_adapter: async p => sim().adapter(p),
            disable_simulation: async () => sim().disable(),
            simulate_preconnected_peripheral: async p => sim().peripheral(p),
            simulate_gatt_connection_response: async p => sim().gattResponse(p),
            simulate_gatt_disconnection: async p => sim().gattDisconnect(p),
            simulate_service: async p => sim().service(p),
            simulate_characteristic: async p => sim().characteristic(p),
            simulate_characteristic_response: async p => sim().response('chr', p),
            simulate_descriptor: async p => sim().descriptor(p),
            simulate_descriptor_response: async p => sim().response('dsc', p),
            request_device_prompt_updated: ev('prompt'),
            gatt_connection_attempted: ev('gatt'),
            characteristic_event_generated: ev('chr'),
            descriptor_event_generated: ev('dsc'),
        });
    }
})();
