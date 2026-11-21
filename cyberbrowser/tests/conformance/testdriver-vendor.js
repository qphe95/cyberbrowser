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
    internal.get_computed_role = async function (element) {
        const w = element.ownerDocument.defaultView || window;
        return w.__cyberAccessibility.role(element);
    };
    internal.get_computed_label = async function (element) {
        const w = element.ownerDocument.defaultView || window;
        return w.__cyberAccessibility.label(element);
    };

    /* (cookies: the ones script can see, each expired for every path and domain it could have been set for) */
    internal.delete_all_cookies = async function (context) {
        const w = context || window;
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
        const w = context || window, d = w.document;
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
})();
