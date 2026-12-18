/*
 * dom_events.js - DOM events (DOM Standard section 2, UI Events), installed
 * in each realm by platform_api_install (browser/platform_api.c):
 *   - Event and its interfaces (CustomEvent, UIEvent, FocusEvent,
 *     MouseEvent, PointerEvent, WheelEvent, KeyboardEvent, InputEvent,
 *     CompositionEvent, ErrorEvent, PromiseRejectionEvent, ...);
 *   - EventTarget: listeners (capture, once, passive, signal, handleEvent
 *     objects) and dispatch through the event path (capture, target and
 *     bubble phases, shadow-tree retargeting, on* handler properties);
 *   - HTMLElement.prototype.click() with the activation behavior of
 *     checkboxes, radio buttons, labels, submit buttons and links;
 *   - the event handler IDL attributes (onclick, oninput, ...; HTML
 *     8.1.8), with on* content attributes compiled when first read;
 *   - MessageChannel / MessagePort and window.postMessage (HTML 9.4-9.5):
 *     each message is delivered as a task of its own;
 *   - session history within the document (HTML 7.4): history.pushState,
 *     replaceState, back/forward/go, and fragment navigation (location.hash,
 *     same-document links), with popstate and hashchange.
 * Called as fn(global, window).  Listener lists are kept under a symbol
 * shared by all realms (Symbol.for), so a target's listeners are the same
 * whichever realm's methods add or dispatch.
 */
(function (global, win) {
    'use strict';
    var LISTENERS = Symbol.for('cyber.listeners');
    var STATE = Symbol.for('cyber.eventState');
    var NONE = 0, CAPTURING_PHASE = 1, AT_TARGET = 2, BUBBLING_PHASE = 3;

    function define(obj, name, value) {
        /* (an interface's operation: enumerable, WebIDL 3.7.6; the constructor and globals not) */
        var en = typeof value === 'function' && typeof name === 'string' && name !== 'constructor' && obj !== global && obj !== win &&
                 name.indexOf('__') !== 0 && Object.prototype.hasOwnProperty.call(obj, 'constructor');
        Object.defineProperty(obj, name, { value: value, writable: true, configurable: true, enumerable: en });
    }
    function expose(name, value) {
        define(global, name, value);
        if (win && win !== global) define(win, name, value);
    }
    function getter(proto, name, fn) {
        if (typeof name === 'string' && (!fn.name || fn.name === name)) { try { Object.defineProperty(fn, 'name', { value: 'get ' + name, configurable: true }); } catch (e) { } }
        Object.defineProperty(proto, name, { get: fn, configurable: true, enumerable: true });
    }
    function now() { return global.performance ? global.performance.now() : Date.now(); }
    function st(ev) {
        var s = ev && ev[STATE];
        if (!s) throw new TypeError('Illegal invocation');
        return s;
    }
    function dict(init) {
        if (init === undefined || init === null) return {};
        if (typeof init !== 'object' && typeof init !== 'function') throw new TypeError('The event init is not an object');
        return init;
    }

    /* ---- Event ---- */
    function Event(type, init) {
        if (!new.target) throw new TypeError("Failed to construct 'Event': Please use the 'new' operator");
        if (arguments.length < 1) throw new TypeError("Failed to construct 'Event': 1 argument required");
        init = dict(init);
        Object.defineProperty(this, STATE, { value: {
            type: String(type), bubbles: !!init.bubbles, cancelable: !!init.cancelable,
            composed: !!init.composed, target: null, currentTarget: null, relatedTarget: null,
            phase: NONE, canceled: false, stop: false, stopImmediate: false, inPassive: false,
            dispatching: false, initialized: true, isTrusted: false, timeStamp: now(), path: [] } });
        /* ([LegacyUnforgeable]: each event's own) */
        Object.defineProperty(this, 'isTrusted', { get: isTrustedGetter, enumerable: true });
    }
    var isTrustedGetter = function isTrusted() { return st(this).isTrusted; };
    Object.defineProperty(isTrustedGetter, 'name', { value: 'get isTrusted' });
    var EP = Event.prototype;
    [['NONE', NONE], ['CAPTURING_PHASE', CAPTURING_PHASE], ['AT_TARGET', AT_TARGET],
     ['BUBBLING_PHASE', BUBBLING_PHASE]].forEach(function (c) {
        Object.defineProperty(Event, c[0], { value: c[1], enumerable: true });
        Object.defineProperty(EP, c[0], { value: c[1], enumerable: true });
    });
    getter(EP, 'type', function () { return st(this).type; });
    getter(EP, 'target', function () { return st(this).target; });
    getter(EP, 'srcElement', function () { return st(this).target; });
    getter(EP, 'currentTarget', function () { return st(this).currentTarget; });
    getter(EP, 'eventPhase', function () { return st(this).phase; });
    getter(EP, 'bubbles', function () { return st(this).bubbles; });
    getter(EP, 'cancelable', function () { return st(this).cancelable; });
    getter(EP, 'composed', function () { return st(this).composed; });
    getter(EP, 'defaultPrevented', function () { return st(this).canceled; });
    /* (coarsened to 5 microseconds, as High Resolution Time asks) */
    getter(EP, 'timeStamp', function () { return Math.floor(st(this).timeStamp * 200) / 200; });
    Object.defineProperty(EP, 'returnValue', { configurable: true, enumerable: true,
        get: function () { return !st(this).canceled; },
        set: function (v) { if (!v) cancel(st(this)); } });
    Object.defineProperty(EP, 'cancelBubble', { configurable: true, enumerable: true,
        get: function () { return st(this).stop; },
        set: function (v) { var s = st(this); if (v) s.stop = true; } });
    function cancel(s) { if (s.cancelable && !s.inPassive) s.canceled = true; }
    define(EP, 'preventDefault', function preventDefault() { cancel(st(this)); });
    define(EP, 'stopPropagation', function stopPropagation() { st(this).stop = true; });
    define(EP, 'stopImmediatePropagation', function stopImmediatePropagation() {
        var s = st(this); s.stop = true; s.stopImmediate = true;
    });
    define(EP, 'composedPath', function composedPath() {
        var s = st(this);
        if (!s.dispatching) return [];
        /* the path the current target sees: without the shadow trees closed to it */
        var items;
        if (s.flat) { items = []; for (var i = 0; i < s.flat.length; i += 4) items.push(s.flat[i]); }
        else items = s.path.map(function (p) { return p.item; });
        /* (DOM "composedPath()": the nodes of closed shadow trees the current target cannot see left out) */
        var closedRoot = function (n) { try { return !!n && n.nodeType === 11 && !!n.host && n.mode === 'closed'; } catch (e) { return false; } };
        var anyClosed = false;
        for (var k = 0; k < items.length && !anyClosed; k++) if (closedRoot(items[k])) anyClosed = true;
        if (!anyClosed) return items;
        var root = items.map(closedRoot);
        var slotIn = items.map(function (n) {
            try { if (!n || n.nodeType !== 1 || n.localName !== 'slot') return false; var r = n.getRootNode(); return closedRoot(r); } catch (e) { return false; }
        });
        var cur = s.currentTarget, out = [], ci = -1, lvl = 0;
        for (var x = items.length - 1; x >= 0; x--) {
            if (root[x]) lvl++;
            if (items[x] === cur) { ci = x; break; }
            if (slotIn[x]) lvl--;
        }
        if (ci < 0) return items;
        out.push(cur);
        var ch = lvl, mx = lvl;
        for (var y = ci - 1; y >= 0; y--) {
            if (root[y]) ch++;
            if (ch <= mx) out.unshift(items[y]);
            if (slotIn[y]) { ch--; if (ch < mx) mx = ch; }
        }
        ch = lvl; mx = lvl;
        for (var z = ci + 1; z < items.length; z++) {
            if (slotIn[z]) ch++;
            if (ch <= mx) out.push(items[z]);
            if (root[z]) { ch--; if (ch < mx) mx = ch; }
        }
        return out;
    });
    define(EP, 'initEvent', function initEvent(type, bubbles, cancelable) {
        var s = st(this);
        if (arguments.length < 1) throw new TypeError("Failed to execute 'initEvent' on 'Event': 1 argument required, but only 0 present.");
        if (s.dispatching) return;
        s.type = String(type); s.bubbles = !!bubbles; s.cancelable = !!cancelable;
        s.stop = s.stopImmediate = s.canceled = false; s.target = null;
        s.initialized = true;
    });
    Object.defineProperty(EP, Symbol.toStringTag, { value: 'Event', configurable: true });

    /* An event interface: a constructor taking (type, init) whose own
     * attributes are the `fields` of init with their defaults. */
    function eventClass(name, Parent, fields, setup) {
        var C = function (type, init) {
            if (!new.target) throw new TypeError("Failed to construct '" + name + "': Please use the 'new' operator");
            if (arguments.length < 1) throw new TypeError("Failed to construct '" + name + "': 1 argument required");
            var self = Reflect.construct(Parent, [type, init], new.target);
            init = dict(init);
            var s = self[STATE];
            for (var k in fields) s[k] = init[k] !== undefined ? fields[k](init[k]) : fields[k]();
            if (setup) setup(s, init);
            return self;
        };
        Object.defineProperty(C, 'name', { value: name });
        Object.defineProperty(C, 'length', { value: 1 });
        C.prototype = Object.create(Parent.prototype);
        define(C.prototype, 'constructor', C);
        Object.setPrototypeOf(C, Parent);
        Object.keys(fields).forEach(function (k) {
            getter(C.prototype, k, function () { return st(this)[k]; });
        });
        Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
        expose(name, C);
        return C;
    }
    function any(d) { return function (v) { return arguments.length ? v : d; }; }
    function num(d) { return function (v) { return arguments.length ? Number(v) || 0 : d; }; }
    /* (a double: a number that is finite, else a TypeError) */
    function dbl(d) { return function (v) {
        if (!arguments.length) return d;
        var n = Number(v);
        if (!isFinite(n)) throw new TypeError('The provided double value is non-finite.');
        return n;
    }; }
    function int(d) { return function (v) { return arguments.length ? (Number(v) | 0) : d; }; }
    function bool(d) { return function (v) { return arguments.length ? !!v : d; }; }
    function str(d) { return function (v) { return arguments.length ? String(v) : d; }; }
    function nul() { return function (v) { return arguments.length ? v : null; }; }

    var CustomEvent = eventClass('CustomEvent', Event, { detail: nul() });
    define(CustomEvent.prototype, 'initCustomEvent', function initCustomEvent(type, bubbles, cancelable, detail) {
        if (st(this).dispatching) return;    /* (init* do nothing while it is dispatched) */
        if (arguments.length < 1) throw new TypeError("Failed to execute 'initCustomEvent' on 'CustomEvent': 1 argument required, but only 0 present.");
        this.initEvent(type, bubbles, cancelable);
        st(this).detail = detail === undefined ? null : detail;
    });
    var UIEvent = eventClass('UIEvent', Event, { view: function (v) {
        if (v === undefined || v === null) return null;
        if (typeof v !== 'object' || !('window' in v))
            throw new TypeError("Failed to construct 'UIEvent': Failed to read the 'view' property: not of type 'Window'.");
        return v;
    }, detail: int(0), which: int(0) });
    define(UIEvent.prototype, 'initUIEvent', function initUIEvent(type, bubbles, cancelable, view, detail) {
        if (st(this).dispatching) return;
        if (arguments.length < 1) throw new TypeError("Failed to execute 'initUIEvent' on 'UIEvent': 1 argument required, but only 0 present.");
        this.initEvent(type, bubbles, cancelable);
        var s = st(this);
        s.view = view === undefined ? null : view;
        s.detail = detail | 0;
    });
    var FocusEvent = eventClass('FocusEvent', UIEvent, { relatedTarget: nul() });
    var modifiers = { ctrlKey: bool(false), shiftKey: bool(false), altKey: bool(false), metaKey: bool(false) };
    function withModifiers(o) { for (var k in modifiers) o[k] = modifiers[k]; return o; }
    /* (EventModifierInit's other members: init-only, getModifierState reports them) */
    var EXTRA_MODS = ['AltGraph', 'CapsLock', 'Fn', 'FnLock', 'Hyper', 'NumLock', 'ScrollLock', 'Super', 'Symbol', 'SymbolLock'];
    function extraMods(s, init) { if (!init) return; var m = null; EXTRA_MODS.forEach(function (k) { if (init['modifier' + k]) (m || (m = {}))[k] = true; }); s.mods = m; }
    var MouseEvent = eventClass('MouseEvent', UIEvent, withModifiers({
        screenX: num(0), screenY: num(0), clientX: num(0), clientY: num(0),
        button: int(0), buttons: int(0), relatedTarget: nul(), movementX: num(0), movementY: num(0)
    }), function (s, init) { if (!s.which) s.which = s.button + 1 > 0 && s.type.indexOf('mouse') === 0 ? s.button + 1 : 0; extraMods(s, init); });
    var MEP = MouseEvent.prototype;
    getter(MEP, 'x', function () { return st(this).clientX; });
    getter(MEP, 'y', function () { return st(this).clientY; });
    getter(MEP, 'pageX', function () { return st(this).clientX + (global.scrollX || 0); });
    getter(MEP, 'pageY', function () { return st(this).clientY + (global.scrollY || 0); });
    function offset(ev, axis) {
        var s = st(ev), t = s.target;
        if (!t || typeof t.getBoundingClientRect !== 'function') return axis ? s.clientY : s.clientX;
        var r = t.getBoundingClientRect();
        return axis ? s.clientY - r.top : s.clientX - r.left;
    }
    getter(MEP, 'offsetX', function () { return offset(this, 0); });
    getter(MEP, 'layerX', function () { return st(this).clientX + (global.scrollX || 0); });
    getter(MEP, 'layerY', function () { return st(this).clientY + (global.scrollY || 0); });
    getter(MEP, 'offsetY', function () { return offset(this, 1); });
    function getModifierState(key) {
        var s = st(this);
        if (arguments.length < 1) throw new TypeError("Failed to execute 'getModifierState': 1 argument required, but only 0 present.");
        switch (String(key)) {
        case 'Control': return !!s.ctrlKey;
        case 'Shift': return !!s.shiftKey;
        case 'Alt': return !!s.altKey;
        case 'Meta': return !!s.metaKey;
        default: return !!(s.mods && s.mods[String(key)]);
        }
    }
    define(MEP, 'getModifierState', getModifierState);
    define(MEP, 'initMouseEvent', function initMouseEvent(type, bubbles, cancelable, view, detail, sx, sy, cx, cy,
                                                          ctrl, alt, shift, meta, button, related) {
        if (st(this).dispatching) return;
        this.initEvent(type, bubbles, cancelable);
        var s = st(this);
        s.view = view === undefined ? null : view; s.detail = detail | 0;
        s.screenX = +sx || 0; s.screenY = +sy || 0; s.clientX = +cx || 0; s.clientY = +cy || 0;
        s.ctrlKey = !!ctrl; s.altKey = !!alt; s.shiftKey = !!shift; s.metaKey = !!meta;
        s.button = button | 0; s.relatedTarget = related === undefined ? null : related;
    });
    /* (Pointer Events 3: tilt and azimuth/altitude, each from the other when only one pair is given) */
    function tiltToSpherical(tx, ty) {
        var r = Math.PI / 180, az = 0, alt = Math.PI / 2;
        if (tx === 0 && ty === 0) return [0, Math.PI / 2];
        if (Math.abs(tx) === 90 || Math.abs(ty) === 90) {
            alt = 0;
            if (tx === 90) az = 0; else if (tx === -90) az = Math.PI; else if (ty === 90) az = Math.PI / 2; else az = 3 * Math.PI / 2;
            if (Math.abs(tx) === 90 && Math.abs(ty) === 90) az = 0;
            return [az, alt];
        }
        if (tx === 0) return [ty > 0 ? Math.PI / 2 : 3 * Math.PI / 2, Math.PI / 2 - Math.abs(ty) * r];
        if (ty === 0) return [tx < 0 ? Math.PI : 0, Math.PI / 2 - Math.abs(tx) * r];
        {
            var tanX = Math.tan(tx * r), tanY = Math.tan(ty * r);
            az = Math.atan2(tanY, tanX);
            if (az < 0) az += 2 * Math.PI;
        }
        var tX = Math.tan(tx * r), tY = Math.tan(ty * r);
        alt = Math.atan(1 / Math.sqrt(tX * tX + tY * tY));
        return [az, alt];
    }
    function sphericalToTilt(az, alt) {
        var d = 180 / Math.PI;
        if (alt === 0) {
            if (az === 0 || az === 2 * Math.PI) return [90, 0];
            if (az === Math.PI / 2) return [0, 90];
            if (az === Math.PI) return [-90, 0];
            if (az === 3 * Math.PI / 2) return [0, -90];
            if (az > 0 && az < Math.PI / 2) return [90, 90];
            if (az > Math.PI / 2 && az < Math.PI) return [-90, 90];
            if (az > Math.PI && az < 3 * Math.PI / 2) return [-90, -90];
            return [90, -90];
        }
        var tanAlt = Math.tan(alt);
        return [Math.round(Math.atan(Math.cos(az) / tanAlt) * d), Math.round(Math.atan(Math.sin(az) / tanAlt) * d)];
    }
    eventClass('PointerEvent', MouseEvent, {
        pointerId: int(0), width: num(1), height: num(1), pressure: num(0), tangentialPressure: num(0),
        tiltX: int(0), tiltY: int(0), twist: int(0), pointerType: str(''), isPrimary: bool(false),
        azimuthAngle: num(0), altitudeAngle: num(Math.PI / 2), persistentDeviceId: num(0)
    }, function (s, init) {
        var hasTilt = init.tiltX !== undefined || init.tiltY !== undefined, hasSph = init.azimuthAngle !== undefined || init.altitudeAngle !== undefined;
        if (hasTilt && !hasSph) { var sp = tiltToSpherical(s.tiltX, s.tiltY); s.azimuthAngle = sp[0]; s.altitudeAngle = sp[1]; }
        else if (hasSph && !hasTilt) { var t = sphericalToTilt(s.azimuthAngle, s.altitudeAngle); s.tiltX = t[0]; s.tiltY = t[1]; }
    });
    /* (a trusted pointermove's or pointerrawupdate's coalesced list: the one move it is, as an event of its own that
     * doesn't bubble and can't be canceled, at its target, Pointer Events 3 "coalesced events") */
    var COAL = Symbol('cyber.coalesced');
    define(global.PointerEvent.prototype, 'getCoalescedEvents', function getCoalescedEvents() {
        var s0 = st(this);
        if (this[COAL]) return this[COAL].slice();
        if (!this.isTrusted || (this.type !== 'pointermove' && this.type !== 'pointerrawupdate') || this[COAL] === null) return [];
        if (!this[COAL]) {
            var me = this, init = { bubbles: false, cancelable: false, composed: false, view: this.view, detail: this.detail };
            ['screenX', 'screenY', 'clientX', 'clientY', 'ctrlKey', 'shiftKey', 'altKey', 'metaKey', 'button', 'buttons', 'relatedTarget',
             'pointerId', 'width', 'height', 'pressure', 'tangentialPressure', 'tiltX', 'tiltY', 'twist', 'pointerType', 'isPrimary',
             'azimuthAngle', 'altitudeAngle', 'movementX', 'movementY'].forEach(function (k) { try { if (me[k] !== undefined) init[k] = me[k]; } catch (e) { } });
            var ce = new global.PointerEvent(this.type, init);
            var cs = st(ce);
            cs.isTrusted = true;
            cs.target = s0.target;
            try { Object.defineProperty(ce, 'timeStamp', { value: this.timeStamp, configurable: true }); } catch (e) { }
            Object.defineProperty(ce, COAL, { value: null });
            Object.defineProperty(this, COAL, { value: [ce] });
        }
        return this[COAL].slice();
    });
    define(global.PointerEvent.prototype, 'getPredictedEvents', function getPredictedEvents() { st(this); return []; });
    var WheelEvent = eventClass('WheelEvent', MouseEvent, { deltaX: num(0), deltaY: num(0), deltaZ: num(0), deltaMode: int(0) });
    [['DOM_DELTA_PIXEL', 0], ['DOM_DELTA_LINE', 1], ['DOM_DELTA_PAGE', 2]].forEach(function (c) {
        Object.defineProperty(WheelEvent, c[0], { value: c[1], enumerable: true });
        Object.defineProperty(WheelEvent.prototype, c[0], { value: c[1], enumerable: true });
    });
    eventClass('DragEvent', MouseEvent, { dataTransfer: nul() });
    var KeyboardEvent = eventClass('KeyboardEvent', UIEvent, withModifiers({
        key: str(''), code: str(''), location: int(0), repeat: bool(false), isComposing: bool(false),
        charCode: int(0), keyCode: int(0)
    }), function (s, init) { if (init.which === undefined) s.which = s.keyCode || s.charCode; extraMods(s, init); });
    [['DOM_KEY_LOCATION_STANDARD', 0], ['DOM_KEY_LOCATION_LEFT', 1], ['DOM_KEY_LOCATION_RIGHT', 2],
     ['DOM_KEY_LOCATION_NUMPAD', 3]].forEach(function (c) {
        Object.defineProperty(KeyboardEvent, c[0], { value: c[1], enumerable: true });
        Object.defineProperty(KeyboardEvent.prototype, c[0], { value: c[1], enumerable: true });
    });
    define(KeyboardEvent.prototype, 'getModifierState', getModifierState);
    define(KeyboardEvent.prototype, 'initKeyboardEvent', function initKeyboardEvent(type, bubbles, cancelable, view, key,
                                                                                     location, ctrl, alt, shift, meta) {
        if (st(this).dispatching) return;
        if (arguments.length < 1) throw new TypeError("Failed to execute 'initKeyboardEvent' on 'KeyboardEvent': 1 argument required, but only 0 present.");
        this.initEvent(type, bubbles, cancelable);
        var s = st(this);
        s.view = view === undefined ? null : view;
        s.key = key === undefined ? '' : String(key);
        s.location = location >>> 0;
        s.ctrlKey = !!ctrl; s.altKey = !!alt; s.shiftKey = !!shift; s.metaKey = !!meta;
    });
    eventClass('InputEvent', UIEvent, { data: nul(), inputType: str(''), isComposing: bool(false),
                                         dataTransfer: nul() });
    /* (the ranges an edit will change: beforeinput's, set by the editor (__cyberTargetRanges), or the init dictionary's) */
    var TR = Symbol.for('cyber.targetRanges');
    define(global.InputEvent.prototype, 'getTargetRanges', function getTargetRanges() { var r = this[TR]; return r ? r.slice() : []; });
    eventClass('CompositionEvent', UIEvent, { data: str('') });
    /* (a touch event's lists: TouchLists, item() and length and the touches indexed; the interface's members set up the
     * first time, the idl bundle having made it by then) */
    var TLS = Symbol('cyber.touchList'), tlReady = false;
    var touchList = function (v) {
        var a = v === undefined || v === null ? [] : Array.prototype.slice.call(v);
        var TL = global.TouchList;
        if (TL && !tlReady) {
            tlReady = true;
            Object.defineProperty(TL.prototype, 'item', { configurable: true, enumerable: true, writable: true, value: Object.defineProperty(function item(index) {
                var l = this && this[TLS];
                if (!l) throw new TypeError('Illegal invocation');
                if (arguments.length < 1) throw new TypeError("Failed to execute 'item' on 'TouchList': 1 argument required, but only 0 present.");
                var i = index >>> 0;
                return i < l.length ? l[i] : null;
            }, 'length', { value: 1 }) });
            Object.defineProperty(TL.prototype, 'length', { configurable: true, enumerable: true, get: Object.defineProperty(function () {
                var l = this && this[TLS];
                if (!l) throw new TypeError('Illegal invocation');
                return l.length;
            }, 'name', { value: 'get length' }) });
        }
        var o = Object.create(TL ? TL.prototype : Object.prototype);
        Object.defineProperty(o, TLS, { value: a });
        for (var i = 0; i < a.length; i++) Object.defineProperty(o, i, { value: a[i], enumerable: true, configurable: true });
        if (!TL) Object.defineProperty(o, 'length', { value: a.length });
        return o;
    };
    eventClass('TouchEvent', UIEvent, withModifiers({ touches: function (v) { return touchList(arguments.length ? v : []); },
        targetTouches: function (v) { return touchList(arguments.length ? v : []); },
        changedTouches: function (v) { return touchList(arguments.length ? v : []); } }));
    eventClass('ErrorEvent', Event, { message: str(''), filename: str(''), lineno: int(0), colno: int(0),
                                       error: any(undefined) });
    /* (InterestEvent, tentative: its source an Element or null) */
    eventClass('InterestEvent', Event, { source: any(null) }, function (s, init) {
        if (init.source !== undefined && init.source !== null && !(global.Element && init.source instanceof global.Element)) throw new TypeError("Failed to construct 'InterestEvent': Failed to read the 'source' property: Failed to convert value to 'Element'.");
        if (init.source === undefined) s.source = null;
    });
    eventClass('PromiseRejectionEvent', Event, { promise: any(undefined), reason: any(undefined) }, function (s, init) {
        /* (promise: a required member of its init) */
        if (init.promise === undefined) throw new TypeError("Failed to construct 'PromiseRejectionEvent': required member promise is undefined.");
    });
    eventClass('HashChangeEvent', Event, { oldURL: str(''), newURL: str('') });
    eventClass('CloseEvent', Event, { wasClean: bool(false),
        code: function (v) { return arguments.length ? (Number(v) >>> 0) & 0xFFFF : 0; },
        reason: function (v) { return arguments.length ? String(v).toWellFormed() : ''; } });
    eventClass('MediaQueryListEvent', Event, { media: str(''), matches: bool(false) });
    eventClass('NavigateEvent', Event, { navigationType: str('push'), destination: nul(), canIntercept: bool(false),
        userInitiated: bool(false), hashChange: bool(false), signal: nul(), formData: nul(), downloadRequest: nul(), sourceElement: nul(),
        info: any(undefined), hasUAVisualTransition: bool(false) }, function (s, init) {
        /* (its init's required members: destination and signal, of their interfaces) */
        if (init.destination === undefined) throw new TypeError("Failed to construct 'NavigateEvent': Failed to read the 'destination' property from 'NavigateEventInit': Required member is undefined.");
        if (init.signal === undefined) throw new TypeError("Failed to construct 'NavigateEvent': Failed to read the 'signal' property from 'NavigateEventInit': Required member is undefined.");
        if (global.AbortSignal && !(init.signal instanceof global.AbortSignal)) throw new TypeError("Failed to construct 'NavigateEvent': Failed to read the 'signal' property from 'NavigateEventInit': Failed to convert value to 'AbortSignal'.");
    });
    eventClass('PopStateEvent', Event, { state: nul(), hasUAVisualTransition: bool(false) });
    eventClass('PageTransitionEvent', Event, { persisted: bool(false) });
    eventClass('PageSwapEvent', Event, { viewTransition: nul(), activation: nul() });
    eventClass('PageRevealEvent', Event, { viewTransition: nul() });
    eventClass('ProgressEvent', Event, { lengthComputable: bool(false), loaded: num(0), total: num(0) });
    eventClass('AnimationEvent', Event, { animationName: str(''), elapsedTime: dbl(0), pseudoElement: str(''), animation: nul() });
    eventClass('TransitionEvent', Event, { propertyName: str(''), elapsedTime: dbl(0), pseudoElement: str(''), animation: nul() });
    eventClass('SubmitEvent', Event, { submitter: nul() });
    eventClass('FormDataEvent', Event, { formData: nul() });
    eventClass('ToggleEvent', Event, { oldState: str(''), newState: str(''), source: nul() });
    eventClass('FontFaceSetLoadEvent', Event, { fontfaces: function (v) { return Object.freeze(arguments.length && v != null ? Array.prototype.slice.call(v) : []); } });
    eventClass('StorageEvent', Event, { key: nul(), oldValue: nul(), newValue: nul(), url: str(''),
                                         storageArea: nul() });
    /* (ports: a sequence, null not one; a frozen array) */
    var portsOf = function (v, what) {
        if (v === null || (typeof v !== 'object' && typeof v !== 'function') || typeof v[Symbol.iterator] !== 'function')
            throw new TypeError(what + ": The provided value cannot be converted to a sequence.");
        return Object.freeze(Array.from(v));
    };
    var MessageEventC = eventClass('MessageEvent', Event, { data: nul(), origin: str(''), lastEventId: str(''),
                                             source: nul(), ports: function (v) { return arguments.length ? portsOf(v, "Failed to construct 'MessageEvent'") : Object.freeze([]); } });
    define(MessageEventC.prototype, 'initMessageEvent', function initMessageEvent(type, bubbles, cancelable, data, origin, lastEventId, source, ports) {
        if (!(this instanceof MessageEventC)) throw new TypeError('Illegal invocation');
        if (arguments.length < 1) throw new TypeError("Failed to execute 'initMessageEvent' on 'MessageEvent': 1 argument required, but only 0 present.");
        var p = ports === undefined ? Object.freeze([]) : portsOf(ports, "Failed to execute 'initMessageEvent' on 'MessageEvent'");
        if (st(this).dispatching) return;
        this.initEvent(type, !!bubbles, !!cancelable);
        var x = st(this);
        x.data = data === undefined ? null : data;
        x.origin = origin === undefined ? '' : String(origin);
        x.lastEventId = lastEventId === undefined ? '' : String(lastEventId);
        x.source = source === undefined ? null : source;
        x.ports = p;
    });
    Object.defineProperty(MessageEventC.prototype.initMessageEvent, 'length', { value: 1 });
    eventClass('DeviceMotionEvent', Event, { acceleration: nul(), accelerationIncludingGravity: nul(), rotationRate: nul(),
                                             interval: num(0) });
    eventClass('DeviceOrientationEvent', Event, { alpha: nul(), beta: nul(), gamma: nul(), absolute: bool(false) });
    if (typeof global.__cyberInstallDeviceRP === 'function') global.__cyberInstallDeviceRP();
    /* (made by createEvent only, in browsers; a constructor here) */
    (function () {
        var BUE = eventClass('BeforeUnloadEvent', Event, { returnValue: str('') });
        /* (no constructor of its own in the IDL: length 0; returnValue settable) */
        Object.defineProperty(BUE, 'length', { value: 0 });
        var g0 = Object.getOwnPropertyDescriptor(BUE.prototype, 'returnValue').get;
        var s0 = { returnValue: function (v) { if (!(this instanceof BUE)) throw new TypeError('Illegal invocation'); st(this).returnValue = String(v); } }.returnValue;
        Object.defineProperty(s0, 'name', { value: 'set returnValue' });
        Object.defineProperty(BUE.prototype, 'returnValue', { get: g0, set: s0, enumerable: true, configurable: true });
    })();
    eventClass('GamepadEvent', Event, { gamepad: nul() });
    var TextEvent = eventClass('TextEvent', UIEvent, { data: str('') });
    define(TextEvent.prototype, 'initTextEvent', function (type, bubbles, cancelable, view, data) {
        this.initEvent(type, bubbles, cancelable);
        st(this).view = view === undefined ? null : view;
        st(this).data = data === undefined ? '' : String(data);
    });
    expose('Event', Event);
    /* (the classes platform_api made from the Event there was then) */
    ['SnapEvent', 'ContentVisibilityAutoStateChangeEvent', 'PageSwapEvent', 'PageRevealEvent'].forEach(function (n) {
        var C = global[n];
        if (!C) return;
        Object.setPrototypeOf(C.prototype, EP);
        Object.setPrototypeOf(C, Event);
    });

    /* ---- EventTarget ---- */
    function flatten(options, adding) {
        /* (any other value: it's the capture flag, as a boolean) */
        if (!options || (typeof options !== 'object' && typeof options !== 'function')) return { capture: !!options };
        /* (removeEventListener reads capture alone) */
        if (!adding) return { capture: !!options.capture };
        /* (signal: an AbortSignal when given; null is a TypeError) */
        if (adding && options.signal !== undefined && (options.signal === null || typeof options.signal !== 'object'))
            throw new TypeError("Failed to read the 'signal' property from 'AddEventListenerOptions': Failed to convert value to 'AbortSignal'.");
        return { capture: !!options.capture, once: !!options.once, passive: options.passive,
                 signal: options.signal };
    }
    function listenersOf(target, create) {
        var map = target[LISTENERS];
        if (!map) {
            if (!create) return null;
            map = Object.create(null);
            Object.defineProperty(target, LISTENERS, { value: map, configurable: true });
        }
        return map;
    }
    function defaultPassive(target, type) {
        if (type !== 'touchstart' && type !== 'touchmove' && type !== 'wheel' && type !== 'mousewheel')
            return false;
        if (target === global || (target && target.nodeType === 9)) return true;
        var d = target && target.ownerDocument;
        return !!d && (target === d.documentElement || target === d.body);
    }
    /* (WebIDL: this an EventTarget; a plain object or a primitive is not) */
    function etThis(t, method, argc) {
        var target = t == null ? global : t;
        if ((typeof target !== 'object' && typeof target !== 'function') || Object.getPrototypeOf(target) === Object.prototype)
            throw new TypeError("Failed to execute '" + method + "' on 'EventTarget': Illegal invocation");
        if (argc < 2) throw new TypeError("Failed to execute '" + method + "' on 'EventTarget': 2 arguments required, but only " + argc + " present.");
        return target;
    }
    function addEventListener(type, callback, options) {
        var target = etThis(this, 'addEventListener', arguments.length);
        listenerChanges++;
        var o = flatten(options, true);
        if (callback === null || callback === undefined) return;
        if (typeof callback !== 'function' && typeof callback !== 'object')
            throw new TypeError("Failed to execute 'addEventListener': parameter 2 is not of type 'Object'.");
        if (o.signal && o.signal.aborted) return;
        type = String(type);
        var map = listenersOf(target, true);
        var list = map[type] || (map[type] = []);
        for (var i = 0; i < list.length; i++)
            if (list[i].callback === callback && list[i].capture === o.capture) return;
        var l = { seq: ++listenerSeq, callback: callback, capture: o.capture, once: !!o.once,
                  passive: o.passive === undefined ? defaultPassive(target, type) : !!o.passive,
                  removed: false };
        list.push(l);
        if (o.signal && typeof o.signal.addEventListener === 'function')
            o.signal.addEventListener('abort', function () { removeListener(target, type, l); });
        /* (a device orientation or motion listener on the window: its sensors started, platform_api.js) */
        if (target === global && type.charCodeAt(0) === 100 && typeof global.__cyberDeviceListen === 'function') global.__cyberDeviceListen(type);
    }
    function removeListener(target, type, l) {
        var map = listenersOf(target, false), list = map && map[type];
        l.removed = true;
        if (!list) return;
        var i = list.indexOf(l);
        if (i >= 0) {
            /* a new array: a dispatch iterating the old one is unaffected */
            map[type] = list.slice(0, i).concat(list.slice(i + 1));
        }
    }
    function removeEventListener(type, callback, options) {
        var target = etThis(this, 'removeEventListener', arguments.length);
        var capture = flatten(options).capture;
        var map = listenersOf(target, false), list = map && map[String(type)];
        if (!list) return;
        for (var i = 0; i < list.length; i++)
            if (list[i].callback === callback && list[i].capture === capture) {
                removeListener(target, String(type), list[i]);
                return;
            }
    }

    function isNode(x) { return x !== null && typeof x === 'object' && typeof x.nodeType === 'number'; }
    function isShadowRoot(x) { return isNode(x) && x.nodeType === 11 && x.host !== undefined && x.host !== null && 'mode' in x; }
    function rootOf(n) {
        while (n) {
            var p = n.parentNode;
            if (!p) return n;
            n = p;
        }
        return n;
    }
    /* The shadow-including root chain test: whether a's root is a shadow
     * root that is not an inclusive ancestor (across hosts) of b. */
    function isShadowIncludingInclusiveAncestor(a, b) {
        while (b) {
            if (a === b) return true;
            var r = rootOf(b);
            b = isShadowRoot(r) ? r.host : null;
            if (r === a) return true;
        }
        return false;
    }
    function retarget(a, b) {
        while (isNode(a)) {
            var r = rootOf(a);
            if (!isShadowRoot(r)) return a;
            if (isNode(b) && isShadowIncludingInclusiveAncestor(r, b)) return a;
            a = r.host;
        }
        return a;
    }
    /* "Get the parent" (DOM 4.2.? / 2.7): a node's parent (an assigned slot
     * first), a shadow root's host (for a composed event), a document's
     * window (except for load). */
    function parentOf(t, ev, s) {
        if (isNode(t)) {
            if (t.nodeType === 9) return s.type === 'load' ? null : (t.defaultView || null);
            if (isShadowRoot(t)) return s.composed || !rootIsTarget(t, s) ? t.host : null;
            var slot = t.assignedSlot;
            if (slot) return slot;
            return t.parentNode || null;
        }
        return typeof t.__cyberParentTarget === 'function' ? t.__cyberParentTarget(ev) : null;
    }
    function rootIsTarget(shadowRoot, s) {
        /* an uncomposed event leaves its shadow tree only when dispatched
         * outside it: the first path item's root is not this shadow root */
        var first = s.path.length ? s.path[0].item : null;
        return first && rootOf(first) === shadowRoot;
    }

    function report(err, g) {
        try {
            /* (in the listener's global, when it's another) */
            if (g && g !== global && typeof g.__cyberReportError === 'function') g.__cyberReportError(err);
            else if (g && g !== global && typeof g.reportError === 'function') g.reportError(err);
            else if (global.reportError === publicReportError) reportError(err);
            else if (typeof global.reportError === 'function' && global.reportError !== report) global.reportError(err);
            else if (global.console) global.console.error('Uncaught ' + (err && err.stack ? err + '\n' + err.stack : err));
        } catch (e) { /* the report itself failed */ }
    }

    /* reportError(e), HTML "report an exception" (scripts, timers and
     * listeners that throw come here too): an ErrorEvent at the window, its
     * onerror called with (message, source, lineno, colno, error); the
     * console when nothing cancels it.  (An error while one is reported is
     * not reported again.) */
    var reporting = false;
    /* (where script called from: the first frame of a page's script on the stack, its URL, line and column) */
    function callerLocation() {
        var st = '';
        try { st = String(new Error().stack || ''); } catch (e) { return null; }
        var lines = st.split('\n');
        for (var i = 0; i < lines.length; i++) {
            var m = /\(?((?:https?|file|blob|data):[^\s()]*?|<script_\d+>):(\d+)(?::(\d+))?\)?\s*$/.exec(lines[i]);
            if (!m) continue;
            var file = m[1], line = +m[2] || 0, col = +m[3] || 1;
            try {
                var smap = global.__cyberScriptMap, sm = /^<script_\d+>$/.test(file) && smap ? smap[file] : null;
                if (sm) { file = sm[0]; line += sm[1]; }
            } catch (e) { }
            if (/^<script_/.test(file)) continue;
            return { file: file, line: line, col: col };
        }
        return null;
    }
    function isErrorObject(e) {
        try { return !!e && typeof e === 'object' && Object.prototype.toString.call(e) === '[object Error]'; } catch (x) { return false; }
    }
    /* (where an error was thrown: its fileName and lineNumber, else its stack's first frame with a URL; a parser-run
     * script's name its URL or the document's) */
    function errorWhere(err) {
        var line = 0, file = '', col = 0;
        try { line = +err.lineNumber || 0; file = String(err.fileName || ''); } catch (e) { }
        if (!file) {
            try {
                var sl = String(err.stack || '').split('\n');
                for (var si = 0; si < sl.length; si++) {
                    var sm_ = /\(?((?:https?|file|blob|data):[^\s()]*?):(\d+)(?::(\d+))?\)?\s*$/.exec(sl[si]);
                    if (sm_) { file = sm_[1]; line = +sm_[2] || 0; col = +sm_[3] || 0; break; }
                }
            } catch (e) { }
        }
        try {
            var smap = global.__cyberScriptMap, sm = /^<script_\d+>$/.test(file) && smap ? smap[file] : null;
            if (sm) { file = sm[0]; line += sm[1]; }
        } catch (e) { }
        return { file: file, line: line, col: col || (line ? 1 : 0) };
    }
    function reportError(err, where) {
        /* (one thrown while the error event of another is out (its handler threw): no error event again; a worker's goes
         * to its Worker object, HTML "report an exception" in error reporting mode) */
        if (reporting) {
            if (typeof global.__cyberWorkerOutError !== 'function') return;
            var m2 = 'Uncaught exception', f2 = '', l2 = 0, c2 = 0;
            try { if (err !== null && typeof err === 'object' && typeof err.message === 'string') m2 = 'Uncaught ' + (err.name ? err.name + ': ' : '') + err.message; else if (typeof err !== 'object' || err === null) m2 = 'Uncaught ' + String(err); } catch (e) { }
            try { if (where) { f2 = where.file; l2 = where.line; c2 = where.col; } else if (err && typeof err === 'object') { l2 = +err.lineNumber || 0; f2 = String(err.fileName || ''); } } catch (e) { }
            try { global.__cyberWorkerOutError(m2, f2, l2, c2 || (l2 ? 1 : 0)); } catch (e) { }
            return;
        }
        reporting = true;
        try {
            var msg, isErr = isErrorObject(err);
            /* (a DOMException: its name and message too) */
            var isDE = false;
            try { isDE = !isErr && typeof global.DOMException === 'function' && err instanceof global.DOMException; } catch (e) { }
            try { msg = 'Uncaught ' + (isErr || isDE ? (err.name ? err.name + ': ' : '') + err.message : typeof err === 'object' && err !== null ? 'exception' : String(err)); }
            catch (e) { msg = 'Uncaught exception'; }
            var line = 0, file = '', col = 0;
            try { if (isErr && !where) { line = +err.lineNumber || 0; file = String(err.fileName || ''); } } catch (e) { /* (getters) */ }
            if (where) { file = where.file; line = where.line; col = where.col; }
            /* (no fileName on the error: its stack's first frame with a URL) */
            if (!file && (isErr || isDE) && !where) {
                try {
                    var sl = String(err.stack || '').split('\n');
                    for (var si = 0; si < sl.length; si++) {
                        var sm_ = /\(?((?:https?|file|blob|data):[^\s()]*?):(\d+)(?::(\d+))?\)?\s*$/.exec(sl[si]);
                        if (sm_) { file = sm_[1]; line = +sm_[2] || 0; col = +sm_[3] || 0; break; }
                    }
                } catch (e) { }
            }
            /* (a parser-run script's name: its URL, or the document's and where its text starts) */
            try {
                var smap = global.__cyberScriptMap, sm = /^<script_\d+>$/.test(file) && smap ? smap[file] : null;
                if (sm) { file = sm[0]; line += sm[1]; }
            } catch (e) { }
            var ev = new global.ErrorEvent('error', { message: msg, filename: file, lineno: line, colno: col || (line ? 1 : 0),
                                                       error: err, cancelable: true });
            if (global.dispatchEvent(ev)) {
                /* (a worker's, not handled there: to its Worker object, HTML "runtime script errors" in workers) */
                var toWorker = typeof global.__cyberWorkerOutError === 'function' && global.__cyberWorkerOutError(msg, file, line, col || (line ? 1 : 0));
                if (!toWorker && global.console) global.console.error(msg + (err && err.stack ? '\n' + err.stack : ''));
            }
        } catch (e) { /* the report itself failed */ }
        reporting = false;
    }
    /* (self.reportError(e): reported as from where it was called) */
    var publicReportError = { reportError: function (e) {
        if (arguments.length < 1) throw new TypeError("Failed to execute 'reportError' on 'Window': 1 argument required, but only 0 present.");
        reportError(e, callerLocation());
    } }.reportError;
    Object.defineProperty(publicReportError, 'length', { value: 1 });
    Object.defineProperty(global, 'reportError', { value: publicReportError, writable: true, configurable: true, enumerable: true });
    Object.defineProperty(global, '__cyberReportError', { value: function (e) { reportError(e); }, configurable: true });

    /* The legacy (prefixed) types of a trusted event that has no listener of
     * its own type on an object (DOM 2.9 "invoke"), and their handlers'
     * names (lower-case: onwebkitanimationend). */
    var LEGACY = { animationend: 'webkitAnimationEnd', animationiteration: 'webkitAnimationIteration',
                   animationstart: 'webkitAnimationStart', transitionend: 'webkitTransitionEnd' };
    var HANDLER_NAME = { webkitAnimationEnd: 'webkitanimationend', webkitAnimationIteration: 'webkitanimationiteration',
                         webkitAnimationStart: 'webkitanimationstart', webkitTransitionEnd: 'webkittransitionend' };

    function handlerProp(item, type) {
        /* an on<type> event handler: an own or inherited data/accessor value */
        var h;
        try { h = item['on' + (HANDLER_NAME[type] || type)]; } catch (e) { return null; }
        return typeof h === 'function' ? h : null;
    }

    /* Run entry's listeners of one pass: capture listeners in the capture
     * pass, the others in the bubble pass (both at the target, where the
     * phase reads AT_TARGET). */
    function invoke(ev, s, entry, phase, capturePass) {
        var item = entry.item;
        s.target = entry.target;
        s.relatedTarget = entry.relatedTarget;
        s.currentTarget = item;
        s.phase = phase;
        if (s.stop) return;
        if (innerInvoke(ev, s, entry, item, capturePass) || !s.isTrusted || !LEGACY[s.type]) return;
        /* (none of its own type here: the legacy type's, under that type) */
        var type = s.type;
        s.type = LEGACY[type];
        try { innerInvoke(ev, s, entry, item, capturePass); } finally { s.type = type; }
    }

    /* window.event (HTML 8.1.8 "current event"): the event whose listener
     * runs, unless its object is in a shadow tree (DOM 2.10 "inner invoke") */
    var currentEvent;
    var CURRENT_EVENT = Symbol.for('cyber.currentEvent');
    Object.defineProperty(global, CURRENT_EVENT, { configurable: true,
        get: function () { return currentEvent; }, set: function (v) { currentEvent = v; } });
    function inShadowTree(item) {
        if (!item || typeof item.getRootNode !== 'function') return false;
        try {
            var r = item.getRootNode();
            return r.nodeType === 11 && typeof r.mode === 'string';
        } catch (e) { return false; }
    }
    /* The global of a listener: a function's realm's; an object's, by its
     * prototype's constructor. */
    var functionGlobal = global.__cyberFunctionGlobal;
    var scriptFrames = global.__cyberScriptFrames, microtasks = global.__cyberMicrotasks;
    /* (the frames of a dispatch nothing called: dispatchEvent0, dispatch, its entry) */
    var DISPATCH_FRAMES = 3;
    function listenerGlobal(cb) {
        if (!functionGlobal) return global;
        try {
            var made = functionGlobal(cb);
            if (made) return made;
            if (typeof cb !== 'function') cb = Object.getPrototypeOf(cb).constructor;
            return typeof cb === 'function' ? functionGlobal(cb) || global : global;
        } catch (e) { return global; }
    }

    /* (no listener runs for a target, or from a global, not fully active) */
    function inactive(item, g) {
        var f = global.__cyberInactive;
        return f ? f(item, g) : false;
    }

    /* The listeners of s.type at item (and its handler); whether it has any. */
    var listenerSeq = 0;
    function innerInvoke(ev, s, entry, item, capturePass) {
        /* (where the object was when the path was made) */
        var shadow = entry.flags === undefined ? entry.shadow : (entry.flags & EP_SHADOW) !== 0;
        var map = item[LISTENERS];
        var list = map && map[s.type];
        var found = false;
        if (list) for (var k = 0; k < list.length && !found; k++) found = !list[k].removed;
        /* (the handler's place among the non-capture listeners: where it was first set) */
        var hq = !capturePass && item[HANDLER_SEQ], hseq = hq ? hq[s.type] : undefined, handlerRun = false;
        if (list) {
            /* (the listeners there now: DOM 2.10 clones the list) */
            for (var i = 0, end = list.length; i < end; i++) {
                var l = list[i];
                if (l.removed) continue;
                if (l.capture !== capturePass) continue;
                if (hseq !== undefined && !handlerRun && l.seq > hseq) {
                    handlerRun = true;
                    if (runHandler(ev, s, entry, item, shadow)) found = true;
                    if (s.stopImmediate) return true;
                }
                if (l.once) removeListener(item, s.type, l);
                var fn = l.callback, thisArg = item;
                var g = listenerGlobal(fn), here = g === global;
                if (inactive(item, g)) continue;
                var prevEvent = here ? currentEvent : g[CURRENT_EVENT];
                if (!shadow) { if (here) currentEvent = ev; else g[CURRENT_EVENT] = ev; }
                try {
                    if (typeof fn !== 'function') {
                        thisArg = fn;
                        try { fn = here ? fn.handleEvent : g.__cyberRealmHandleEvent(fn); } catch (e) { report(e, g); continue; }
                        if (typeof fn !== 'function') {
                            report(new (g.TypeError || TypeError)("'handleEvent' is not a function"), g);
                            continue;
                        }
                    }
                    if (l.passive) s.inPassive = true;
                    try {
                        if (here) fn.call(thisArg, ev);
                        else g.__cyberRealmCall(fn, thisArg, ev);
                    } catch (e) { report(e, g); }
                } finally {
                    s.inPassive = false;
                    /* (with the event still current: the callback's clean-up) */
                    if (s.alone) microtasks();
                    if (here) currentEvent = prevEvent; else g[CURRENT_EVENT] = prevEvent;
                }
                if (s.stopImmediate) return true;
            }
        }
        if (!capturePass && !handlerRun && runHandler(ev, s, entry, item, shadow)) found = true;
        return found;
    }
    /* the on<type> handler, in the non-capture pass: read through its
     * property unless the native path says there is no content attribute
     * and none was set (nor forwarded from <body> to the window) */
    function runHandler(ev, s, entry, item, shadow) {
        var found = false;
        /* (a native path's flags say whether a handler may be set) */
        var h = (entry.flags === undefined || (entry.flags & (EP_ON_ATTR | EP_HANDLER | EP_ALWAYS | EP_ON_PROP))) &&
                !inactive(item, null) ? handlerProp(item, s.type) : null;
        if (h && inactive(item, listenerGlobal(h))) h = null;
        if (h) found = true;
        {
            if (h) {
                var r, hg = listenerGlobal(h), hhere = hg === global;
                var prevEv = hhere ? currentEvent : hg[CURRENT_EVENT];
                if (!shadow) { if (hhere) currentEvent = ev; else hg[CURRENT_EVENT] = ev; }
                try {
                    r = s.type === 'error' && ev instanceof global.ErrorEvent && item === global
                        ? h.call(item, ev.message, ev.filename, ev.lineno, ev.colno, ev.error)
                        : h.call(item, ev);
                    /* (Web IDL: the return value converts as the callback's finishing) */
                    if (s.type === 'beforeunload' && r != null) r = String(r);
                } catch (e) { report(e, hg); r = undefined; }
                finally {
                    if (s.alone) microtasks();
                    if (hhere) currentEvent = prevEv; else hg[CURRENT_EVENT] = prevEv;
                }
                if (s.type === 'error' && item === global ? r === true : r === false) cancel(s);
                /* (beforeunload: a value cancels a BeforeUnloadEvent, and is its returnValue if it had none) */
                else if (s.type === 'beforeunload' && r != null && global.BeforeUnloadEvent && ev instanceof global.BeforeUnloadEvent) {
                    cancel(s);
                    try { if (ev.returnValue === '') ev.returnValue = r; } catch (e) { }
                }
            }
        }
        return found;
    }

    /* DOM 2.9 "dispatch" with activation: a click MouseEvent's activation
     * target (the target, else, as it bubbles, the nearest ancestor with
     * activation behavior) gets its legacy-pre-activation behavior first,
     * then its activation behavior, or (canceled) its legacy-canceled one. */
    function dispatch(target, ev) {
        var s = st(ev), act = null, saved, isClick = false;
        if (s.type === 'click' && !s.dispatching && s.initialized && global.MouseEvent && ev instanceof global.MouseEvent) {
            isClick = true;
            act = activationTargetOf(target, s.bubbles);
            /* (the path as it is now: listeners may take the target out) */
            var clickPath = [];
            for (var cp = target; cp && clickPath.length < 4096; cp = s.bubbles ? (cp.parentNode || cp.host) : null) clickPath.push(cp);
            if (act) saved = preActivate(act);
        }
        var r = dispatchEvent0(target, ev);
        if (isClick) {
            if (s.canceled) { if (act) canceledActivate(act, saved); }
            else {
                /* (who handles it, decided after the listeners, as engines do (whatwg/html#10032): from the target up,
                 * the first that does something now; a button or input that does nothing passes it on to a link) */
                var pre = act && act.localName === 'input' && saved && (saved.type === 'checkbox' || saved.type === 'radio') ? act : null;
                var inner = false;
                for (var ci = 0, up; ci < clickPath.length && (up = clickPath[ci]); ci++) {
                    if (up === pre) { runActivation(up, saved); break; }
                    /* (a label: nothing when the click came from interactive content in it, or from its own control) */
                    if (up.nodeType === 1 && up.localName === 'label' && up.namespaceURI === HTML_NS && up !== target) {
                        var lc = null;
                        try { lc = up.control; } catch (e) { }
                        if (inner || (lc && (lc === target || (lc.contains && lc.contains(target))))) break;
                    }
                    var wasInner = inner;
                    if (interactiveContent(up)) inner = true;
                    if (!hasActivationNow(up)) continue;
                    /* (past interactive content that did nothing: only a link it is in goes on) */
                    if (wasInner && !((up.localName === 'a' || up.localName === 'area') && up.hasAttribute('href'))) continue;
                    if (runActivation(up, up === act ? saved : null) !== false) break;
                }
            }
        }
        return r;
    }
    function dispatchEvent0(target, ev) {
        var s = st(ev);
        if (s.dispatching || !s.initialized)
            throw new DOMExceptionOr("Failed to execute 'dispatchEvent': The event is already being dispatched.", 'InvalidStateError');
        s.dispatching = true;
        s.alone = scriptFrames && scriptFrames() === DISPATCH_FRAMES;
        var origRelated = s.relatedTarget;
        var path = [];
        var t = target, related = retarget(origRelated, target);
        var guard = 0;
        /* (its related target retargets to itself: no one to tell) */
        if (origRelated && related === target && origRelated !== target) {
            s.relatedTarget = null;
            s.dispatching = false;
            s.stop = s.stopImmediate = false;
            return !s.canceled;
        }
        s.path = path;
        /* a node's path comes from the node store in one call (event_path.c) */
        /* (a trusted event with a legacy type: every object, for its listeners of either type) */
        var flat = nativePath && !(s.isTrusted && LEGACY[s.type]) && !HANDLER_NAME[s.type]
                   ? nativePath(target, s.type, s.composed, origRelated || null, HANDLER_TYPE[s.type] === true) : null;
        if (flat) return dispatchFlat(ev, s, target, origRelated, flat);
        {
            while (t && guard++ < 4096) {
                path.push({ item: t, target: retarget(target, t), shadow: inShadowTree(t),
                            relatedTarget: origRelated ? retarget(origRelated, t) : null });
                t = parentOf(t, ev, s);
            }
        }
        /* The targets it ends with: the last entry's that is at its target,
         * none out of a shadow tree (DOM 2.9 "clearTargets"). */
        var last = path.length ? path[0] : null;
        for (var q = path.length - 1; q > 0; q--) if (path[q].item === path[q].target) { last = path[q]; break; }
        var clear = last && (inShadowTree(last.target) || (last.relatedTarget && inShadowTree(last.relatedTarget)));
        /* capture: from the outermost to the target */
        for (var i = path.length - 1; i >= 0; i--) {
            var e = path[i];
            invoke(ev, s, e, i === 0 || e.item === e.target ? AT_TARGET : CAPTURING_PHASE, true);
        }
        /* target and bubble: from the target outward */
        for (var j = 0; j < path.length; j++) {
            var f = path[j];
            if (j === 0 || f.item === f.target) invoke(ev, s, f, AT_TARGET, false);
            else if (s.bubbles) invoke(ev, s, f, BUBBLING_PHASE, false);
        }
        s.phase = NONE;
        s.currentTarget = null;
        s.target = clear ? null : last ? last.target : target;
        s.relatedTarget = clear || !last ? null : last.relatedTarget;
        s.dispatching = false;
        s.stop = s.stopImmediate = false;
        return !s.canceled;
    }
    /* Dispatch over a native path ([item, target, relatedTarget, flags] per
     * entry, event_path.c): only the entries where something may run are
     * visited; composedPath() reads the items from s.flat. */
    var EP_LISTENERS = 1, EP_ON_ATTR = 2, EP_HANDLER = 4, EP_ALWAYS = 8, EP_ON_PROP = 16, EP_ALL = 31, EP_SHADOW = 32;
    /* addEventListener and handler sets: once a listener runs that adds one,
     * the flags may be stale, and every later entry is visited */
    var listenerChanges = 0;
    function dispatchFlat(ev, s, target, origRelated, flat) {
        s.flat = flat;
        var n = flat.length >> 2, changes = listenerChanges;
        /* (as dispatchEvent0: the targets it ends with) */
        var last = 0;
        for (var q = n - 1; q > 0; q--) if (flat[4 * q] === flat[4 * q + 1]) { last = q; break; }
        var endTarget = flat[4 * last + 1], endRelated = flat[4 * last + 2];
        var clear = (flat[4 * last + 3] & EP_SHADOW) !== 0 || (endRelated && inShadowTree(endRelated));
        for (var i = n - 1; i >= 0; i--) {
            var fl = changes === listenerChanges ? flat[4 * i + 3] : EP_ALL | (flat[4 * i + 3] & EP_SHADOW);
            if (!(fl & EP_LISTENERS)) continue;
            var e = { item: flat[4 * i], target: flat[4 * i + 1], relatedTarget: flat[4 * i + 2], flags: fl };
            invoke(ev, s, e, i === 0 || e.item === e.target ? AT_TARGET : CAPTURING_PHASE, true);
        }
        for (var j = 0; j < n; j++) {
            var f = changes === listenerChanges ? flat[4 * j + 3] : EP_ALL | (flat[4 * j + 3] & EP_SHADOW);
            if (!(f & EP_ALL)) continue;
            var item = flat[4 * j], tgt = flat[4 * j + 1];
            var atTarget = j === 0 || item === tgt;
            if (!atTarget && !s.bubbles) continue;
            invoke(ev, s, { item: item, target: tgt, relatedTarget: flat[4 * j + 2], flags: f },
                   atTarget ? AT_TARGET : BUBBLING_PHASE, false);
        }
        s.phase = NONE;
        s.currentTarget = null;
        s.target = clear ? null : endTarget;
        s.relatedTarget = clear ? null : endRelated;
        s.dispatching = false;
        s.stop = s.stopImmediate = false;
        s.flat = null;
        return !s.canceled;
    }
    var nativePath = typeof global.__cyberEventPath === 'function' ? global.__cyberEventPath : null;
    function DOMExceptionOr(msg, name) {
        if (typeof global.DOMException === 'function') return new global.DOMException(msg, name);
        var e = new Error(msg); e.name = name; return e;
    }
    /* window.event: [Replaceable], the current event or undefined */
    if (global.document) [global, win].forEach(function (o) {
        if (!o || Object.getOwnPropertyDescriptor(o, 'event')) return;
        var ed = Object.getOwnPropertyDescriptor({
            get event() {
                if (this !== undefined && this !== null && this !== global && this !== win) throw new TypeError('Illegal invocation');
                return currentEvent;
            },
            set event(v) { Object.defineProperty(this, 'event', { value: v, writable: true, configurable: true, enumerable: true }); }
        }, 'event');
        Object.defineProperty(o, 'event', { configurable: true, enumerable: true, get: ed.get, set: ed.set });
    });

    /* (the engine's events: trusted ones, anim_api.c) */
    Object.defineProperty(global, '__cyberDispatchTrusted', { configurable: true, value: function (target, event) {
        st(event).isTrusted = true;
        /* (an input event: its processing timed, Event Timing, platform_api.js __cyberEventTiming) */
        var et = global.__cyberEventTiming;
        if (typeof et === 'function' && et.types[st(event).type] === 1) {
            var ps = global.performance.now();
            var r = dispatch(target, event);
            try { et(event, target, ps, global.performance.now()); } catch (e) { }
            return r;
        }
        return dispatch(target, event);
    } });
    function dispatchEvent(event) {
        var target = this == null ? global : this;
        if (!event || !event[STATE])
            throw new TypeError("Failed to execute 'dispatchEvent': parameter 1 is not of type 'Event'.");
        /* (one being dispatched throws, and stays as it is) */
        var es = st(event);
        if (!es.dispatching && es.initialized) es.isTrusted = false;
        return dispatch(target, event);
    }

    function EventTarget() {
        if (!new.target) throw new TypeError("Failed to construct 'EventTarget': Please use the 'new' operator");
    }
    var ETP = global.EventTarget && global.EventTarget.prototype ? global.EventTarget.prototype : EventTarget.prototype;
    if (ETP !== EventTarget.prototype) {
        EventTarget.prototype = ETP;
        define(ETP, 'constructor', EventTarget);
    }
    define(ETP, 'addEventListener', addEventListener);
    define(ETP, 'removeEventListener', removeEventListener);
    define(ETP, 'dispatchEvent', dispatchEvent);
    Object.defineProperty(ETP, Symbol.toStringTag, { value: 'EventTarget', configurable: true });
    expose('EventTarget', EventTarget);

    /* window and document carried their own copies of the old methods */
    var WP = Object.getPrototypeOf(global);
    if (WP && WP !== Object.prototype && WP !== ETP) {
        ['addEventListener', 'removeEventListener', 'dispatchEvent'].forEach(function (k) {
            if (Object.prototype.hasOwnProperty.call(WP, k)) delete WP[k];
        });
        /* (through WindowProperties, the named-access object, when there is one:
         * Window.prototype -> WindowProperties -> EventTarget.prototype) */
        var top = WP;
        while (Object.getPrototypeOf(top) && Object.getPrototypeOf(top) !== Object.prototype && Object.getPrototypeOf(top) !== ETP)
            top = Object.getPrototypeOf(top);
        if (Object.getPrototypeOf(top) === Object.prototype) Object.setPrototypeOf(top, ETP);
    }
    [global, win, global.document].forEach(function (o) {
        if (!o) return;
        ['addEventListener', 'removeEventListener', 'dispatchEvent'].forEach(function (k) {
            if (Object.prototype.hasOwnProperty.call(o, k)) delete o[k];
        });
        if (!(o instanceof EventTarget) && o !== global)
            for (var p = o; p; p = Object.getPrototypeOf(p))
                if (Object.getPrototypeOf(p) === Object.prototype || Object.getPrototypeOf(p) === null) {
                    if (p !== ETP && p !== Object.prototype) Object.setPrototypeOf(p, ETP);
                    break;
                }
    });
    if (!(global instanceof EventTarget)) {
        define(global, 'addEventListener', addEventListener);
        define(global, 'removeEventListener', removeEventListener);
        define(global, 'dispatchEvent', dispatchEvent);
    }

    /* document.createEvent (DOM 4.5) */
    var createEventMap = {
        event: Event, events: Event, htmlevents: Event, svgevents: Event, customevent: CustomEvent,
        uievent: UIEvent, uievents: UIEvent, focusevent: FocusEvent, mouseevent: MouseEvent,
        mouseevents: MouseEvent, keyboardevent: KeyboardEvent,
        compositionevent: global.CompositionEvent, touchevent: global.TouchEvent,
        hashchangeevent: global.HashChangeEvent, messageevent: global.MessageEvent,
        storageevent: global.StorageEvent, dragevent: global.DragEvent,
        beforeunloadevent: global.BeforeUnloadEvent, devicemotionevent: global.DeviceMotionEvent,
        deviceorientationevent: global.DeviceOrientationEvent, textevent: global.TextEvent
    };
    var LIVE_EVENTS = { touchevent: 'TouchEvent', devicemotionevent: 'DeviceMotionEvent', deviceorientationevent: 'DeviceOrientationEvent' };
    function createEvent(iface) {
        if (!this || this.nodeType !== 9) throw new TypeError('Illegal invocation');
        if (arguments.length < 1) throw new TypeError("Failed to execute 'createEvent' on 'Document': 1 argument required.");
        var key = String(iface).toLowerCase(), C = createEventMap[key];
        /* (an interface a lazily installed bundle defines, TouchEvent's: the global's now) */
        if (LIVE_EVENTS[key] && typeof global[LIVE_EVENTS[key]] === 'function') C = global[LIVE_EVENTS[key]];
        if (!C) throw DOMExceptionOr("Failed to execute 'createEvent': The provided event type ('" + iface + "') is invalid.", 'NotSupportedError');
        var e = new C('');
        st(e).initialized = false;
        return e;
    }
    var DP = global.Document && global.Document.prototype;
    if (DP) define(DP, 'createEvent', createEvent);
    if (global.document) {
        if (Object.prototype.hasOwnProperty.call(global.document, 'createEvent')) delete global.document.createEvent;
        if (typeof global.document.createEvent !== 'function') define(global.document, 'createEvent', createEvent);
    }

    /* ---- click() and activation behavior (HTML 6.5.3) ---- */
    function fire(target, type, Ctor, init) {
        var e = new (Ctor || Event)(type, init || { bubbles: true });
        return target.dispatchEvent(e);
    }
    function disabledControl(el) {
        var n = el.localName;
        return (n === 'button' || n === 'input' || n === 'select' || n === 'textarea' ||
                n === 'optgroup' || n === 'option' || n === 'fieldset') && el.hasAttribute('disabled');
    }
    /* a control's form owner: its form="" element, else its nearest form ancestor */
    function formOf(el) {
        var id = el.getAttribute && el.getAttribute('form');
        if (id !== null && id !== undefined && el.isConnected) {
            var f = el.ownerDocument ? el.ownerDocument.getElementById(id) : null;
            return f && f.localName === 'form' ? f : null;
        }
        for (var n = el.parentNode; n; n = n.parentNode) if (n.localName === 'form') return n;
        return null;
    }
    function inputType(el) { return String(el.getAttributeNS(null, 'type') || 'text').toLowerCase(); }
    function radioGroup(el) {
        var name = el.getAttribute('name'), root = formOf(el) || rootOf(el);
        if (!name || !root || !root.querySelectorAll) return [];
        return Array.prototype.filter.call(root.querySelectorAll('input[type=radio]'), function (r) {
            return r !== el && r.getAttribute('name') === name && formOf(r) === formOf(el);
        });
    }
    /* click() (HTML 6.5.3): a synthetic click at the element, unless it is a
     * disabled form control or its click is in progress */
    var CLICKING = Symbol('clicking');
    function click() {
        if (disabledControl(this) || this[CLICKING]) return;
        var view = this.ownerDocument && this.ownerDocument.defaultView || global;
        Object.defineProperty(this, CLICKING, { value: true, configurable: true });
        try {
            this.dispatchEvent(new MouseEvent('click', { bubbles: true, cancelable: true, composed: true,
                                                         view: view, detail: 1 }));
        } finally { delete this[CLICKING]; }
    }
    /* checkedness as the user agent changes it: the control's state, not
     * its `checked` setter (browser/form_controls.js) */
    function getChecked(el) {
        var fi = global[Symbol.for('cyber.formInternals')];
        return fi ? fi.getChecked(el) : !!el.checked;
    }
    function setChecked(el, v) {
        var fi = global[Symbol.for('cyber.formInternals')];
        if (fi) fi.setChecked(el, v); else el.checked = v;
    }
    var HTML_NS = 'http://www.w3.org/1999/xhtml';
    var ACTIVATING_INPUT = { checkbox: 1, radio: 1, submit: 1, image: 1, reset: 1, button: 1 };
    /* (a button's type state: its keyword; none or another, Auto: a button with command or commandfor, else a submit) */
    function buttonType(el) {
        var t = String(el.getAttribute('type') || '').toLowerCase();
        if (t === 'reset' || t === 'button' || t === 'submit') return t;
        return el.hasAttribute('commandfor') || el.hasAttribute('command') ? 'button' : 'submit';
    }
    /* Whether a node has activation behavior (HTML: input, button, a and
     * area with href, label, a details element's summary). */
    /* (SVG's <a> and a MathML element with href are links too) */
    function foreignLink(n) {
        if (!n || n.nodeType !== 1) return false;
        if (n.namespaceURI === 'http://www.w3.org/2000/svg') return n.localName === 'a' && (n.hasAttribute('href') || n.hasAttributeNS('http://www.w3.org/1999/xlink', 'href'));
        return n.namespaceURI === 'http://www.w3.org/1998/Math/MathML' && n.hasAttribute('href');
    }
    function hasActivation(n) {
        if (foreignLink(n)) return true;
        if (!n || n.nodeType !== 1 || n.namespaceURI !== HTML_NS) return false;
        switch (n.localName) {
        case 'input': return ACTIVATING_INPUT[inputType(n)] === 1;
        case 'button': case 'label': return true;
        case 'a': case 'area': return n.hasAttribute('href');
        case 'summary': return summaryOf(n) !== null;
        }
        return false;
    }
    /* the details element a summary is the summary for (its first summary child), or null */
    function summaryOf(n) {
        var d = n.parentNode;
        if (!d || d.localName !== 'details' || d.namespaceURI !== HTML_NS) return null;
        for (var c = d.firstElementChild; c; c = c.nextElementSibling)
            if (c.localName === 'summary' && c.namespaceURI === HTML_NS) return c === n ? d : null;
        return null;
    }
    /* (what can handle a click as it is now: any input or button (one that does nothing passes it on), a link with an href, a
     * label, a details element's summary) */
    /* (HTML 3.2.5.2.7 interactive content) */
    function interactiveContent(n) {
        if (!n || n.nodeType !== 1 || n.namespaceURI !== HTML_NS) return false;
        switch (n.localName) {
        case 'a': return n.hasAttribute('href');
        case 'audio': case 'video': return n.hasAttribute('controls');
        case 'img': return n.hasAttribute('usemap');
        case 'input': return inputType(n) !== 'hidden';
        case 'button': case 'details': case 'embed': case 'iframe': case 'label': case 'select': case 'textarea': return true;
        }
        return false;
    }
    function hasActivationNow(n) {
        if (foreignLink(n)) return true;
        if (!n || n.nodeType !== 1 || n.namespaceURI !== HTML_NS) return false;
        return n.localName === 'input' || hasActivation(n);
    }
    function activationTargetOf(target, bubbles) {
        if (hasActivation(target)) return target;
        if (!bubbles) return null;
        for (var n = target.parentNode || target.host; n; n = n.parentNode || n.host)
            if (hasActivation(n)) return n;
        return null;
    }
    /* legacy-pre-activation behavior: a checkbox toggles, a radio is checked */
    function preActivate(el) {
        if (el.localName !== 'input') return null;
        var type = inputType(el), saved = { type: type, checked: getChecked(el), radio: null, indeterminate: !!el.indeterminate };
        /* (a checkbox: toggled, no longer indeterminate) */
        if (type === 'checkbox') { setChecked(el, !saved.checked); if (saved.indeterminate) el.indeterminate = false; }
        else if (type === 'radio') {
            radioGroup(el).forEach(function (r) { if (getChecked(r)) saved.radio = r; });
            setChecked(el, true);
        }
        return saved;
    }
    function canceledActivate(el, saved) {
        if (!saved) return;
        if (saved.type === 'checkbox') { setChecked(el, saved.checked); el.indeterminate = saved.indeterminate; }
        else if (saved.type === 'radio') { setChecked(el, saved.checked); if (saved.radio) setChecked(saved.radio, true); }
    }
    function runActivation(el, saved) {
        var view = el.ownerDocument && el.ownerDocument.defaultView || global;
        var isInput = el.localName === 'input', type = isInput ? inputType(el) : '';
        if (type === 'checkbox' || type === 'radio') {
            /* (a disconnected one changes, with no events) */
            if (!el.isConnected) return;
            if (type === 'checkbox' || (saved && !saved.checked)) {
                /* (the user agent's: trusted) */
                var tr = typeof global.__cyberDispatchTrusted === 'function' ? global.__cyberDispatchTrusted : null;
                var ie = new Event('input', { bubbles: true, composed: true }), ce = new Event('change', { bubbles: true });
                if (tr) tr(el, ie); else el.dispatchEvent(ie);
                if (tr) tr(el, ce); else el.dispatchEvent(ce);
            }
            return;
        }
        /* (a button that shows, hides or toggles a popover) */
        if ((el.localName === 'button' || (isInput && /^(button|submit|reset|image)$/.test(type))) && el.hasAttribute('popovertarget') &&
            !disabledControl(el) && !((type === 'submit' || type === 'image' || (el.localName === 'button' && buttonType(el) === 'submit')) && formOf(el))) {
            var pt = 'popoverTargetElement' in el ? el.popoverTargetElement : el.ownerDocument.getElementById(el.getAttribute('popovertarget'));
            if (pt && pt.hasAttribute('popover') && typeof pt.togglePopover === 'function') {
                var act = String(el.getAttribute('popovertargetaction') || 'toggle').toLowerCase();
                /* (the invoker: the popover's implicit anchor, for layout) */
                try {
                    var ik = el.getAttribute('data-cyber-iasrc') || String(++global.__cyberIaSeq || (global.__cyberIaSeq = 1));
                    el.setAttribute('data-cyber-iasrc', ik);
                    pt.setAttribute('data-cyber-ia', ik);
                } catch (e) { }
                try {
                    if (typeof global.__cyberPopoverInvoke === 'function') global.__cyberPopoverInvoke(pt, el, act);
                    else if (act === 'show') pt.showPopover(); else if (act === 'hide') pt.hidePopover(); else pt.togglePopover();
                } catch (e) { /* (not shown: as if not asked) */ }
            }
            /* (a popover's: not handling the click, a link it is in goes on, as engines do) */
            return false;
        }
        if ((isInput && (type === 'submit' || type === 'image')) || (el.localName === 'button' && buttonType(el) === 'submit')) {
            var form = disabledControl(el) ? null : formOf(el);
            if (form && form.isConnected) { requestSubmit(form, el); return; }
            return false;
        }
        if ((isInput && type === 'reset') || (el.localName === 'button' && buttonType(el) === 'reset')) {
            var f2 = disabledControl(el) ? null : formOf(el);
            if (f2 && f2.isConnected && typeof f2.reset === 'function') { f2.reset(); return; }
            return false;
        }
        /* (what does nothing on its own: false, so a link it is in goes on) */
        if (el.localName === 'button' && (el.hasAttribute('command') || el.hasAttribute('commandfor'))) return false;
        if (isInput && type === 'file') return;
        if (isInput && /^(text|search|tel|url|email|password|number|range|color|date|month|week|time|datetime-local|hidden)$/.test(type)) return false;
        if (isInput || el.localName === 'button') return false;
        if (el.localName === 'label') {
            var control = el.control !== undefined ? el.control
                : (el.htmlFor ? (el.ownerDocument.getElementById(el.htmlFor)) : el.querySelector('input,button,select,textarea'));
            /* (as Chrome: the control focused, then clicked; a text field under a floating label takes the typing) */
            if (control && control !== el && typeof control.click === 'function') {
                if (typeof control.focus === 'function') { try { control.focus(); } catch (e) { } }
                control.click();
                return;
            }
            return false;
        }
        if (el.localName === 'summary') {
            var d = summaryOf(el);
            if (d) {
                var was = d.hasAttribute('open');
                /* (its toggle event: the attribute's change queues it, __cyberDetailsOpen) */
                if (was) d.removeAttribute('open'); else d.setAttribute('open', '');
            }
            return;
        }
        followHyperlink(el, view);
    }
    var FIRING_SUBMIT = Symbol('firingSubmit');
    function requestSubmit(form, submitter) {
        /* (HTML 4.10.21.3: while its submission events fire, a form is not submitted again) */
        if (form[FIRING_SUBMIT]) return;
        form[FIRING_SUBMIT] = true;
        try { requestSubmit0(form, submitter); } finally { form[FIRING_SUBMIT] = false; }
    }
    function requestSubmit0(form, submitter) {
        /* (interactive validation: an invalid form isn't sent, unless told not to check) */
        if (!form.hasAttribute('novalidate') && !(submitter && submitter.hasAttribute && submitter.hasAttribute('formnovalidate')) &&
            typeof form.checkValidity === 'function' && !form.checkValidity()) return;
        var ok = form.dispatchEvent(new global.SubmitEvent('submit', { bubbles: true, cancelable: true,
                                                                       submitter: submitter || null }));
        form[FIRING_SUBMIT] = false;
        if (ok && typeof form.__cyberSubmit === 'function') form.__cyberSubmit(submitter);
    }
    function followHyperlink(a, view) {
        var href = a.getAttribute('href');
        if (href === null && a.namespaceURI === 'http://www.w3.org/2000/svg') href = a.getAttributeNS('http://www.w3.org/1999/xlink', 'href');
        if (href === null) return;
        /* (a javascript: URL runs, in a task of its own) */
        if (/^\s*javascript:/i.test(href)) {
            var code = href.replace(/^\s*javascript:/i, '');
            try { code = decodeURIComponent(code); } catch (e) { /* (as it is) */ }
            /* (Content Security Policy: as an inline script, the URL its source, csp.js 'script-nav') */
            if (typeof global.__cyberCspInline === 'function' && !global.__cyberCspInline(a, String(href).trim(), 'script-nav')) return;
            /* (a target other than its own: the script runs in that browsing context, a new one's opener this window) */
            var jt = a.getAttribute('target') || '';
            if (jt && !/^_self$/i.test(jt) && typeof view.open === 'function') {
                var jw = null;
                try { jw = view.open('', jt); } catch (e) { jw = null; }
                if (jw && jw !== view) {
                    global.setTimeout(function () { try { (jw.__cyberTrustedEval || jw.eval)(code); } catch (e) { if (typeof jw.reportError === 'function') jw.reportError(e); } }, 0);
                    return;
                }
            }
            global.setTimeout(function () { (global.__cyberTrustedEval || (0, global.eval))(code); }, 0);
            return;
        }
        var loc = view.location;
        if (!loc) return;
        var url;
        try { url = new global.URL(href, a.baseURI || loc.href); } catch (e) { return; }
        /* (hyperlink auditing: each ping URL, parsed as the document's, sent "PING" as it goes) */
        var ping = a.getAttribute('ping');
        if (ping && typeof global.fetch === 'function' && /^https?:$/.test(url.protocol)) {
            String(ping).split(/[\t\n\f\r ]+/).forEach(function (p) {
                if (!p) return;
                var pa = a.ownerDocument.createElement('a'), pu;
                pa.setAttribute('href', p);
                try { pu = pa.href; } catch (e) { pu = ''; }
                if (!/^https?:/.test(pu)) return;
                try { global.fetch(pu, { method: 'POST', body: 'PING', headers: { 'Content-Type': 'text/ping' }, keepalive: true, credentials: 'include' }).catch(function () { }); } catch (e) { }
            });
        }
        /* (target: another browsing context, the link's own or its document's <base>) */
        var target = a.getAttribute('target');
        if (target === null) {
            var bt = a.ownerDocument && a.ownerDocument.querySelector('base[target]');
            if (bt) target = bt.getAttribute('target');
        }
        target = target === null ? '' : String(target).replace(/[\t\n]/g, '');
        var tl = target.toLowerCase();
        /* (a tab's top-level page: a new browsing context is a new tab, the browser's to open) */
        if (tl === '_blank' && view === global && global.parent === global && typeof global.__cyberTabOpen === 'function' &&
            global.__cyberTabOpen(url.href)) return;
        if (tl && tl !== '_self') {
            if (tl === '_parent' || tl === '_top') {
                var up = tl === '_top' ? view.top : view.parent;
                if (up && up !== view) { up.location.href = url.href; return; }
            } else if (typeof view.open === 'function') {
                var rel = ' ' + String(a.getAttribute('rel') || '').toLowerCase().replace(/\s+/g, ' ') + ' ';
                var noopen = rel.indexOf(' noopener ') >= 0 || rel.indexOf(' noreferrer ') >= 0 ||
                             (tl === '_blank' && rel.indexOf(' opener ') < 0);
                /* (the link's referrerpolicy for the navigation's referrer, frame_api.c frame_referrer_from) */
                try { Object.defineProperty(view, '__cyberNavEl', { value: a, configurable: true, writable: true }); } catch (e) { }
                try { view.open(url.href, target, [noopen ? 'noopener' : '', rel.indexOf(' noreferrer ') >= 0 ? 'noreferrer' : ''].filter(Boolean).join(',')); }
                finally { try { delete view.__cyberNavEl; } catch (e) { } }
                return;
            }
        }
        var cur;
        try { cur = new global.URL(loc.href); } catch (e) { return; }
        /* same-document navigation: a fragment change */
        if (url.origin === cur.origin && url.pathname === cur.pathname && url.search === cur.search) {
            if (url.hash !== cur.hash) loc.hash = url.hash;
            else scrollToFragment(view, url.hash);
            return;
        }
        if (typeof view.__cyberNavigate === 'function') view.__cyberNavigate(url.href, a);
        else loc.href = url.href;
    }
    /* HTML "form submission": where it goes, from the form and its submitter. */
    function submitForm(form, submitter) {
        var d = form.ownerDocument, view = d.defaultView;
        if (!view || !form.isConnected) return;
        var attr = function (name, over) {
            return submitter && submitter.hasAttribute(over) ? submitter.getAttribute(over) : form.getAttribute(name);
        };
        var method = String(attr('method', 'formmethod') || 'get').toLowerCase();
        if (method === 'dialog') {
            var dlg = form.closest('dialog');
            if (dlg && dlg.open) dlg.close(submitter ? submitter.value : undefined);
            return;
        }
        var action = attr('action', 'formaction'), url;
        /* (its query in the document's encoding, URL parsing's encoding override) */
        if (action && /[^\x00-\x7f]/.test(action) && d.characterSet && !/^utf-8$/i.test(d.characterSet) && typeof global.__cyberLegacyQuery === 'function') {
            var lqa = global.__cyberLegacyQuery(action, d.characterSet);
            if (lqa) action = lqa;
        }
        try { url = new global.URL(action || d.URL, form.baseURI); } catch (e) { return; }
        var post = method === 'post', data = new global.FormData(form, submitter || undefined);
        var nl = function (s) { return String(s).replace(/\r\n|\r|\n/g, '\r\n'); };
        var pairs = function () {
            var o = [];
            data.forEach(function (v, n) { o.push([nl(n), nl(global.File && v instanceof global.File ? v.name : v)]); });
            return o;
        };
        /* (the form's encoding: accept-charset's first known label, else its document's; UTF-16 as UTF-8) */
        var formCs = (function () {
            var ls = String(form.getAttribute('accept-charset') || '').trim().split(/[\t\n\f\r ]+/);
            for (var li = 0; li < ls.length; li++) {
                if (!ls[li]) continue;
                try { var e0 = new global.TextDecoder(ls[li]).encoding; if (e0) return /^utf-16/i.test(e0) ? 'UTF-8' : e0; } catch (x) { }
            }
            var c0 = d.characterSet || 'UTF-8';
            return /^utf-16/i.test(c0) ? 'UTF-8' : c0;
        })();
        /* (a string's bytes in it: a character it lacks as &#N;, a lone surrogate first U+FFFD) */
        var usv = function (s) { return String(s).replace(/[\uD800-\uDBFF](?![\uDC00-\uDFFF])|(^|[^\uD800-\uDBFF])[\uDC00-\uDFFF]/g, function (m, pre) { return (pre || '') + '\uFFFD'; }); };
        var bytesOf = function (s) {
            s = usv(s);
            if (!/^utf-8$/i.test(formCs) && typeof global.__cyberLegacyQuery === 'function') {
                var q = global.__cyberLegacyQuery('http://x/?' + s.replace(/%/g, '%25').replace(/#/g, '%23'), formCs, true);
                if (q !== null && q !== undefined) {
                    q = q.slice(10);
                    var out = [];
                    for (var k = 0; k < q.length; k++) {
                        var c = q.charCodeAt(k);
                        if (c === 37 && /^[0-9A-Fa-f]{2}$/.test(q.substr(k + 1, 2))) { out.push(parseInt(q.substr(k + 1, 2), 16)); k += 2; }
                        else out.push(c & 0xFF);
                    }
                    return new Uint8Array(out);
                }
            }
            return new global.TextEncoder().encode(s);
        };
        /* (application/x-www-form-urlencoded: the bytes percent-encoded, a space a +) */
        var urlenc = function (s) {
            var b = bytesOf(s), o = '';
            for (var k = 0; k < b.length; k++) {
                var c = b[k];
                if ((c >= 48 && c <= 57) || (c >= 65 && c <= 90) || (c >= 97 && c <= 122) || c === 42 || c === 45 || c === 46 || c === 95) o += String.fromCharCode(c);
                else if (c === 32) o += '+';
                else o += '%' + (c < 16 ? '0' : '') + c.toString(16).toUpperCase();
            }
            return o;
        };
        var urlencoded = function () { return pairs().map(function (p) { return urlenc(p[0]) + '=' + urlenc(p[1]); }).join('&'); };
        /* (a POST's body as the enctype has it, and its Content-Type: { body: bytes, a string or a promise of bytes, type }) */
        var postBody = function () {
            var enc = String(attr('enctype', 'formenctype') || '').toLowerCase(), body, type;
            if (enc === 'multipart/form-data') {
                var bd = '----cyberFormBoundary' + Math.random().toString(36).slice(2, 18), parts = [];
                var esc = function (s) { return String(s).replace(/\n/g, '%0A').replace(/\r/g, '%0D').replace(/"/g, '%22'); };
                data.forEach(function (v, n) {
                    var isFile = global.File && v instanceof global.File;
                    var h = '--' + bd + '\r\nContent-Disposition: form-data; name="' + esc(nl(n)) + '"';
                    if (isFile) h += '; filename="' + esc(v.name) + '"\r\nContent-Type: ' + (v.type || 'application/octet-stream');
                    parts.push(bytesOf(h + '\r\n\r\n'), isFile ? v : bytesOf(nl(v)), bytesOf('\r\n'));
                });
                parts.push(bytesOf('--' + bd + '--\r\n'));
                /* (the files' bytes read first: the body goes as one array of bytes) */
                body = Promise.all(parts.map(function (p) { return p instanceof Uint8Array ? p : p.arrayBuffer().then(function (ab) { return new Uint8Array(ab); }); })).then(function (a) {
                    var tot = 0;
                    a.forEach(function (x) { tot += x.length; });
                    var all = new Uint8Array(tot), at = 0;
                    a.forEach(function (x) { all.set(x, at); at += x.length; });
                    return all;
                });
                type = 'multipart/form-data; boundary=' + bd;
            } else if (enc === 'text/plain') {
                body = bytesOf(pairs().map(function (p) { return p[0] + '=' + p[1] + '\r\n'; }).join(''));
                type = 'text/plain';
            } else {
                body = urlencoded();
                type = 'application/x-www-form-urlencoded';
            }
            return { body: body, type: type };
        };
        if (!post) url.search = urlencoded();
        var target = attr('target', 'formtarget');
        /* (a POST into a frame: its body as the enctype has it, sent, and the response the frame's document; one from a frame
         * into itself the same, its own document replaced) */
        var selfPost = post && (!target || /^_self$/i.test(target)) && view.parent && view.parent !== view;
        if (post && ((target && !/^_(self|top|parent|blank)$/i.test(target)) || selfPost)) {
            var w = selfPost ? view : null;
            if (!w) {
                try { w = view.frames[target]; } catch (e) { w = null; }
                if (!w || w === view || !w.document) {
                    var fr = d.getElementsByName(target);
                    for (var fi = 0; fi < fr.length && !w; fi++) if (fr[fi].localName === 'iframe' || fr[fi].localName === 'frame') w = fr[fi].contentWindow;
                }
                /* (a window of that name elsewhere, an auxiliary one: open's lookup by name, a new one when there is none) */
                if (!w || w === view) { try { w = view.open('', target); } catch (e) { w = null; } }
            }
            var doc2 = null;
            try { doc2 = w && w.document; } catch (e) { doc2 = null; }
            if (doc2 && typeof view.fetch === 'function') {
                var pb_ = postBody(), body = pb_.body, type = pb_.type;
                /* (a frame: a navigation of it with the POST, its document the response at the URL it went to) */
                var fpost = null;
                try { fpost = typeof w.__cyberFramePost === 'function' && (w.parent !== w || (w.opener && !('__cyberRemoteKey' in w.opener))) ? w.__cyberFramePost : null; } catch (e) { fpost = null; }
                if (fpost) {
                    Promise.resolve(body).then(function (b) {
                        var u8 = typeof b === 'string' ? new global.TextEncoder().encode(b) : b instanceof Uint8Array ? b : new Uint8Array(b);
                        var ab = u8.byteLength === u8.buffer.byteLength ? u8.buffer : u8.slice().buffer;
                        fpost(url.href, ab, type);
                    }).catch(function () { });
                    return;
                }
                Promise.resolve(body).then(function (b) {
                    var rq_ = new view.Request(url.href, { method: 'POST', body: b, headers: { 'Content-Type': type } });
                    if (view.__cyberFetch && view.__cyberFetch.navigation) view.__cyberFetch.navigation(rq_);
                    return view.fetch(rq_);
                }).then(function (r) {
                    var ct = r.headers.get('content-type') || '';
                    return r.text().then(function (t) {
                        var html = /html|xml/i.test(ct) ? t : '<pre>' + t.replace(/&/g, '&amp;').replace(/</g, '&lt;') + '</pre>';
                        doc2.open(); doc2.write(html); doc2.close();
                    });
                }).catch(function () { });
                return;
            }
        }
        if (target && !/^_self$/i.test(target) && !post) {
            /* (the form's rel: noreferrer, noopener, opener; a new _blank one implies noopener) */
            var frel = ' ' + String(form.getAttribute('rel') || '').toLowerCase().replace(/\s+/g, ' ') + ' ';
            var fnoref = frel.indexOf(' noreferrer ') >= 0;
            var fnoopen = fnoref || frel.indexOf(' noopener ') >= 0 || (/^_blank$/i.test(target) && frel.indexOf(' opener ') < 0);
            view.open(url.href, target, [fnoopen ? 'noopener' : '', fnoref ? 'noreferrer' : ''].filter(Boolean).join(','));
            return;
        }
        if (typeof view.__cyberNavigate === 'function') view.__cyberNavigate(url.href, submitter || form, post ? data : null, post ? postBody : null);
        else if (!post) view.location.href = url.href;
    }
    var HEP = global.HTMLElement && global.HTMLElement.prototype;
    if (HEP) define(HEP, 'click', click);
    var ELP = global.Element && global.Element.prototype;
    if (ELP && Object.prototype.hasOwnProperty.call(ELP, 'click')) define(ELP, 'click', click);
    var FP = global.HTMLFormElement && global.HTMLFormElement.prototype;
    if (FP) define(FP, '__cyberSubmit', function (submitter) { submitForm(this, submitter); });
    if (FP) {
        define(FP, 'requestSubmit', function (submitter) { requestSubmit(this, submitter); });
    }

    /* ---- event handler attributes (HTML 8.1.8.1) ---- */
    var HANDLERS = Symbol.for('cyber.eventHandlers');
    var GLOBAL_HANDLERS = ['abort', 'auxclick', 'beforeinput', 'beforematch', 'beforetoggle', 'blur',
        'cancel', 'canplay', 'canplaythrough', 'change', 'click', 'close', 'command', 'contextlost', 'contextmenu',
        'contextrestored', 'copy', 'cuechange', 'cut', 'dblclick', 'drag', 'dragend', 'dragenter',
        'dragleave', 'dragover', 'dragstart', 'drop', 'durationchange', 'emptied', 'ended', 'error',
        'focus', 'formdata', 'input', 'invalid', 'keydown', 'keypress', 'keyup', 'load', 'loadeddata',
        'loadedmetadata', 'loadstart', 'mousedown', 'mouseenter', 'mouseleave', 'mousemove', 'mouseout',
        'mouseover', 'mouseup', 'paste', 'pause', 'play', 'playing', 'progress', 'ratechange', 'reset',
        'resize', 'scroll', 'scrollend', 'securitypolicyviolation', 'seeked', 'seeking', 'select',
        'slotchange', 'stalled', 'submit', 'suspend', 'timeupdate', 'toggle', 'volumechange', 'waiting',
        'wheel', 'scrollsnapchange', 'scrollsnapchanging', 'contentvisibilityautostatechange',
        'animationstart', 'animationiteration', 'animationend', 'animationcancel',
        'transitionrun', 'transitionstart', 'transitionend', 'transitioncancel', 'pointerover',
        'pointerenter', 'pointerdown', 'pointermove', 'pointerup', 'pointercancel', 'pointerout',
        'pointerleave', 'gotpointercapture', 'lostpointercapture', 'touchstart', 'touchend',
        'touchmove', 'touchcancel', 'selectstart', 'selectionchange'];
    /* (ontouch*: only where a touch screen is, as Chrome has them; with them apple.com, Modernizr-style,
     *  takes the page for a touch device and its nav waits for taps, not hover.  TouchEvent stays) */
    GLOBAL_HANDLERS = GLOBAL_HANDLERS.filter(function (t) { return !/^touch/.test(t); });
    var WINDOW_HANDLERS = ['afterprint', 'beforeprint', 'beforeunload', 'hashchange', 'languagechange',
        'message', 'messageerror', 'offline', 'online', 'pagehide', 'pageshow', 'popstate',
        'rejectionhandled', 'storage', 'unhandledrejection', 'unload', 'pagereveal', 'pageswap'];
    var DOCUMENT_HANDLERS = ['readystatechange', 'visibilitychange', 'fullscreenchange', 'fullscreenerror'];
    /* the types whose on<type> properties are the handler accessors below */
    var HANDLER_TYPE = Object.create(null);
    GLOBAL_HANDLERS.concat(WINDOW_HANDLERS, DOCUMENT_HANDLERS).forEach(function (t) { HANDLER_TYPE[t] = true; });
    /* (an accessor's this: an object that inherits it; nothing, the global) */
    function handlerThis(t, P) {
        if (t === undefined || t === null) return global;
        if ((typeof t === 'object' || typeof t === 'function') && (t === global || t === win || P.isPrototypeOf(t))) return t;
        throw new TypeError('Illegal invocation');
    }
    function handlerAccessor(P, type) {
        var name = 'on' + type;
        var own = Object.getOwnPropertyDescriptor(P, name);
        if (own && (own.get || own.set)) return;    /* (a native one already) */
        Object.defineProperty(P, name, { configurable: true, enumerable: true,
            get: function () {
                var t = handlerThis(this, P);
                /* <body>'s window handlers are the window's (HTML 8.1.8.2); a body with no window, none */
                var fw = bodyForwards(t, type);
                if (fw && t.ownerDocument !== global.document) return null;
                var self = fw ? global : t;
                var h = self[HANDLERS];
                if (h && Object.prototype.hasOwnProperty.call(h, type)) return h[type];
                /* the content attribute, compiled on first use (the window's
                 * are <body>'s) */
                var holder = self === global && BODY_FORWARDED.indexOf(type) >= 0 && global.document ? global.document.body : self;
                if (holder && typeof holder.getAttribute === 'function') {
                    var code = holder.getAttribute(name);
                    /* (an element of a document with no browsing context: never compiled) */
                    if (code !== null && holder.ownerDocument && !holder.ownerDocument.defaultView) return null;
                    if (code !== null) {
                        var fn = null;
                        /* (its source text as HTML's "getting the current value of the event handler" makes it: function onX(params) { body }) */
                        var params = type === 'error' && (t === global || fw) ? 'event, source, lineno, colno, error' : 'event';
                        /* (Content Security Policy: an inline handler its script-src-attr refuses is null, csp.js) */
                        var cspOk = typeof global.__cyberCspInline !== 'function' || global.__cyberCspInline(holder, code, 'script-attr');
                        var tEval = global.__cyberTrustedEval || eval, tFn = global.__cyberFunction || Function;
                        if (cspOk) try {
                            fn = tEval('(function ' + name + '(' + params + ') {\n' + code + '\n})');
                            if (typeof fn !== 'function') throw new SyntaxError('Invalid event handler');
                        } catch (e) {
                            fn = null;
                            /* (a body that only parses on its own lines: as the Function constructor takes it) */
                            if (!(e instanceof SyntaxError)) report(e);
                            else {
                                try { fn = params === 'event' ? tFn('event', code) : tFn('event', 'source', 'lineno', 'colno', 'error', code); }
                                catch (e2) { report(e2); }
                            }
                        }
                        /* (compiled: its value now; its place in the listeners as it was, even when it failed) */
                        var hh = self[HANDLERS];
                        if (!hh) { hh = Object.create(null); Object.defineProperty(self, HANDLERS, { value: hh, configurable: true }); }
                        hh[type] = fn;
                        var qq = self[HANDLER_SEQ];
                        if (!qq) { qq = Object.create(null); Object.defineProperty(self, HANDLER_SEQ, { value: qq, configurable: true }); }
                        if (!qq[type]) qq[type] = ++listenerSeq;
                        listenerChanges++;
                        return fn;
                    }
                }
                return null;
            },
            set: function (v) {
                var t = handlerThis(this, P);
                var fw = bodyForwards(t, type);
                if (fw && t.ownerDocument !== global.document) return;
                var self = fw ? global : t;
                setHandler(self, type, typeof v === 'function' || (v !== null && typeof v === 'object') ? v : null);
            } });
        /* (named as an attribute's accessors are) */
        var d = Object.getOwnPropertyDescriptor(P, name);
        Object.defineProperty(d.get, 'name', { configurable: true, value: 'get ' + name });
        Object.defineProperty(d.set, 'name', { configurable: true, value: 'set ' + name });
    }
    /* The handlers <body> (and <frameset>) forward to the window. */
    var BODY_FORWARDED = ['blur', 'error', 'focus', 'load', 'resize', 'scroll'].concat(WINDOW_HANDLERS);
    function bodyForwards(el, type) {
        return el !== global && el && (el.localName === 'body' || el.localName === 'frameset') &&
               el.namespaceURI === 'http://www.w3.org/1999/xhtml' && BODY_FORWARDED.indexOf(type) >= 0;
    }
    /* (document.open, HTML 8.4.x: every listener and handler of the document, its shadow-including descendants and its window, gone at once) */
    var clearTarget = function (t) {
        var map = t[LISTENERS];
        if (map) {
            for (var ty in map) (map[ty] || []).forEach(function (l) { l.removed = true; });
            delete t[LISTENERS];
        }
        var h = t[HANDLERS];
        if (h) { for (var k in h) h[k] = null; }
        listenerChanges++;
    };
    Object.defineProperty(global, '__cyberDocOpenClear', { configurable: true, value: function (doc) {
        var walk = function (n) {
            clearTarget(n);
            if (n.nodeType === 1 && n.shadowRoot) walk(n.shadowRoot);
            for (var c = n.firstChild; c; c = c.nextSibling) walk(c);
        };
        walk(doc);
        var w = doc.defaultView;
        if (w && w.document === doc) {
            try { if (typeof w.__cyberDocOpenClearWindow === 'function') w.__cyberDocOpenClearWindow(); else clearTarget(w); } catch (e) { }
        }
    } });
    Object.defineProperty(global, '__cyberDocOpenClearWindow', { configurable: true, value: function () { clearTarget(global); } });
    function setHandler(target, type, v) {
        listenerChanges++;
        var h = target[HANDLERS];
        if (!h) {
            h = Object.create(null);
            Object.defineProperty(target, HANDLERS, { value: h, configurable: true });
        }
        h[type] = v;
        /* (HTML "event handlers": its listener added, at the end of the list, when it is first set; kept where it is while
         * it changes; gone when it is set to null) */
        var q = target[HANDLER_SEQ];
        if (!q) { q = Object.create(null); Object.defineProperty(target, HANDLER_SEQ, { value: q, configurable: true }); }
        if (v === null || v === undefined) delete q[type];
        else if (!q[type]) q[type] = ++listenerSeq;
    }
    var HANDLER_SEQ = Symbol('cyber.handlerSeq');
    /* (an interface of the IDL bundles' handler attribute set: its place among the listeners, as setHandler keeps it; dispatch runs it) */
    Object.defineProperty(global, '__cyberHandlerSeq', { configurable: true, value: function (target, type, v) {
        listenerChanges++;
        var q = target[HANDLER_SEQ];
        if (!q) { q = Object.create(null); Object.defineProperty(target, HANDLER_SEQ, { value: q, configurable: true }); }
        if (v === null || v === undefined) delete q[type];
        else if (!q[type]) q[type] = ++listenerSeq;
    } });
    /* (a content attribute set: the handler's value its uncompiled script, compiled when read; activated if it wasn't;
     * removed: deactivated) */
    /* (a details element's open attribute added or removed: its toggle event in a task, one for the changes before it runs,
     * HTML's details notification task steps) */
    var DOPEN = Symbol('detailsOpen'), DPEND = Symbol('detailsToggle');
    /* (the details elements of el's name group: the same name, in the same tree, el left out) */
    function detailsGroup(el) {
        var nm = el.getAttribute('name');
        if (!nm) return [];
        /* (its tree: the document, a shadow root, or the top of a subtree not in either) */
        var root = el.getRootNode(), out = [];
        var all = root.querySelectorAll ? Array.prototype.slice.call(root.querySelectorAll('details[name]')) : [];
        if (root.nodeType === 1 && root.localName === 'details') all.unshift(root);
        for (var i = 0; i < all.length; i++) {
            var d = all[i];
            if (d !== el && d.namespaceURI === HTML_NS && d.getAttribute('name') === nm) out.push(d);
        }
        return out;
    }
    /* (inserted, or its name changed: closed if another of its group is open, HTML's ensure details exclusivity) */
    function detailsEnsure(el) {
        if (!el.hasAttribute('open')) return;
        var g = detailsGroup(el);
        for (var i = 0; i < g.length; i++) if (g[i].hasAttribute('open')) { el.removeAttribute('open'); return; }
    }
    Object.defineProperty(global, '__cyberDetailsInserted', { configurable: true, value: function (n) {
        if (!n || n.nodeType !== 1) return;
        var list = n.localName === 'details' ? [n] : [];
        if (n.querySelectorAll) list = list.concat(Array.prototype.slice.call(n.querySelectorAll('details[open]')));
        list.forEach(function (d) {
            if (d.namespaceURI !== HTML_NS) return;
            /* (open from the parser, never seen by the attribute hook: its toggle event all the same) */
            if (d[DOPEN] === undefined && d.hasAttribute('open')) global.__cyberDetailsOpen(d, true, true);
            if (!d.hasAttribute('name') || !d.hasAttribute('open')) return;
            /* (as if inserted one at a time, in tree order: the open ones outside, and those before it, count) */
            var at = list.indexOf(d), g = detailsGroup(d);
            for (var i = 0; i < g.length; i++) {
                var o = g[i], oi = list.indexOf(o);
                if (o.hasAttribute('open') && (oi < 0 ? !(n === o || n.contains(o)) : oi < at)) { d.removeAttribute('open'); return; }
            }
        });
    } });
    Object.defineProperty(global, '__cyberDetailsName', { configurable: true, value: function (el) { detailsEnsure(el); } });
    /* (a document the parser made: its open details' toggle events, the attribute never having been added by a hook) */
    Object.defineProperty(global, '__cyberDetailsParsed', { configurable: true, value: function (doc) {
        var all = doc && doc.querySelectorAll ? doc.querySelectorAll('details[open]') : [];
        for (var i = 0; i < all.length; i++) if (all[i][DOPEN] === undefined && all[i].namespaceURI === HTML_NS) global.__cyberDetailsOpen(all[i], true, true);
    } });
    Object.defineProperty(global, '__cyberDetailsOpen', { configurable: true, value: function (el, present, noClose) {
        present = !!present;
        /* (opened: the others of its group closed; not for one the parser made open, which its insertion decides) */
        if (present && !noClose && el.getAttribute('name')) {
            detailsGroup(el).forEach(function (d) { if (d.hasAttribute('open')) d.removeAttribute('open'); });
        }
        var prev = el[DOPEN];
        if (prev === undefined) prev = !present;
        if (prev === present) return;
        el[DOPEN] = present;
        var p = el[DPEND];
        if (p) { p.newState = present ? 'open' : 'closed'; return; }
        p = { oldState: prev ? 'open' : 'closed', newState: present ? 'open' : 'closed' };
        el[DPEND] = p;
        global.setTimeout(function () {
            el[DPEND] = null;
            /* (one for all the changes since it was queued, the same state or not; a user agent's: trusted) */
            var te = new (global.ToggleEvent || Event)('toggle', { oldState: p.oldState, newState: p.newState });
            if (typeof global.__cyberDispatchTrusted === 'function') global.__cyberDispatchTrusted(el, te); else el.dispatchEvent(te);
        }, 0);
    } });
    Object.defineProperty(global, '__cyberHandlerAttr', { configurable: true, value: function (el, name, present) {
        var type = String(name).slice(2).toLowerCase();
        if (!HANDLER_TYPE[type] || !el || el.nodeType !== 1) return;
        var self = bodyForwards(el, type) ? (el.ownerDocument === global.document ? global : null) : el;
        if (!self) return;
        listenerChanges++;
        var h = self[HANDLERS];
        if (h) delete h[type];
        var q = self[HANDLER_SEQ];
        if (!q) { q = Object.create(null); Object.defineProperty(self, HANDLER_SEQ, { value: q, configurable: true }); }
        if (!present) delete q[type];
        else if (!q[type]) q[type] = ++listenerSeq;
    } });
    var ELEMENT_P = global.HTMLElement && global.HTMLElement.prototype;
    var DOC_P = global.Document && global.Document.prototype;
    /* (MathML Core 2.1.x: MathMLElement, an Element with GlobalEventHandlers, HTMLOrSVGElement and ElementCSSInlineStyle) */
    if (typeof global.MathMLElement !== 'function' && global.Element) {
        var MC = function MathMLElement() { throw new TypeError('Illegal constructor'); };
        var MP = Object.create(global.Element.prototype);
        Object.defineProperty(MP, 'constructor', { value: MC, writable: true, configurable: true });
        Object.defineProperty(MP, Symbol.toStringTag, { value: 'MathMLElement', configurable: true });
        Object.defineProperty(MC, 'prototype', { value: MP, writable: false, enumerable: false, configurable: false });
        Object.setPrototypeOf(MC, global.Element);
        var SP_ = global.SVGElement && global.SVGElement.prototype;
        if (SP_) ['dataset', 'style', 'attributeStyleMap', 'tabIndex', 'autofocus', 'focus', 'blur'].forEach(function (k) {
            var d = Object.getOwnPropertyDescriptor(SP_, k);
            if (d) Object.defineProperty(MP, k, d);
        });
        Object.defineProperty(global, 'MathMLElement', { value: MC, writable: true, configurable: true, enumerable: false });
    }
    var MATH_P = global.MathMLElement && global.MathMLElement.prototype;
    [ELEMENT_P, global.SVGElement && global.SVGElement.prototype, MATH_P, DOC_P].forEach(function (P) {
        if (P) GLOBAL_HANDLERS.forEach(function (t) { handlerAccessor(P, t); });
    });
    if (DOC_P) DOCUMENT_HANDLERS.forEach(function (t) { handlerAccessor(DOC_P, t); });
    /* (the legacy prefixed handlers: GlobalEventHandlers' too) */
    [ELEMENT_P, global.SVGElement && global.SVGElement.prototype, MATH_P, DOC_P, Object.getPrototypeOf(global) !== Object.prototype ? Object.getPrototypeOf(global) : null].forEach(function (P) {
        if (P) Object.keys(HANDLER_NAME).forEach(function (k) { handlerAccessor(P, HANDLER_NAME[k]); });
    });
    /* (the Fullscreen API's on Element and Document; slotchange on ShadowRoot) */
    [global.Element && global.Element.prototype, DOC_P].forEach(function (P) {
        if (P) ['fullscreenchange', 'fullscreenerror'].forEach(function (t) { handlerAccessor(P, t); });
    });
    if (global.ShadowRoot) handlerAccessor(global.ShadowRoot.prototype, 'slotchange');
    var WINP = Object.getPrototypeOf(global);
    /* (Window is the [Global]: its handlers are the window's own properties; a plain value already there kept as the handler) */
    GLOBAL_HANDLERS.concat(WINDOW_HANDLERS).forEach(function (t) {
        var d = Object.getOwnPropertyDescriptor(global, 'on' + t);
        if (d && 'value' in d && d.configurable) {
            delete global['on' + t];
            if (typeof d.value === 'function') setHandler(global, t, d.value);
        }
        handlerAccessor(global, t);
        if (WINP && WINP !== Object.prototype) { var wd = Object.getOwnPropertyDescriptor(WINP, 'on' + t); if (wd && wd.configurable) delete WINP['on' + t]; }
    });
    /* (the window's own, as its native handlers are: the global's attributes) */
    ['transitionrun', 'transitionstart', 'transitionend', 'transitioncancel',
     'animationstart', 'animationiteration', 'animationend', 'animationcancel'].forEach(function (t) {
        if (!Object.getOwnPropertyDescriptor(global, 'on' + t)) handlerAccessor(global, t);
        if (WINP && WINP !== Object.prototype && Object.getOwnPropertyDescriptor(WINP, 'on' + t)) delete WINP['on' + t];
    });
    /* (WindowEventHandlers: <body> and <frameset>'s, forwarded to the window) */
    [global.HTMLBodyElement, global.HTMLFrameSetElement].forEach(function (C) {
        if (C && C.prototype) WINDOW_HANDLERS.forEach(function (t) { handlerAccessor(C.prototype, t); });
    });
    /* window and document data properties (set up earlier as plain values)
     * give way to the accessors, keeping a handler already stored there */
    [global, global.document].forEach(function (o) {
        if (!o) return;
        GLOBAL_HANDLERS.concat(WINDOW_HANDLERS, DOCUMENT_HANDLERS).forEach(function (t) {
            var d = Object.getOwnPropertyDescriptor(o, 'on' + t);
            if (!d || !('value' in d) || !d.configurable) return;
            delete o['on' + t];
            if (typeof d.value === 'function') setHandler(o, t, d.value);
        });
    });

    /* ---- messaging (HTML 9.4, 9.5) ---- */
    /* (StructuredSerialize: what it throws, a getter's exception too, goes to the caller) */
    function clone(v) {
        if (typeof global.structuredClone === 'function') return global.structuredClone(v);
        return v;
    }
    /* (a task of the browser's: one the parser's timer hold lets run, timer_api.c) */
    function task(fn) { var q = global.__cyberQueueTask; if (typeof q === 'function') q(fn); else global.setTimeout(fn, 0); }
    var PORT = Symbol('port');
    function MessagePort() { throw new TypeError('Illegal constructor'); }
    MessagePort.prototype = Object.create(ETP);
    define(MessagePort.prototype, 'constructor', MessagePort);
    function newPort() {
        var p = Object.create(MessagePort.prototype);
        Object.defineProperty(p, PORT, { value: { other: null, started: false, closed: false, queue: [] } });
        return p;
    }
    function port(p) { var s = p && p[PORT]; if (!s) throw new TypeError('Illegal invocation'); return s; }
    function deliver(target) {
        var s = target[PORT];
        if (!s.started || s.closed) return;
        while (s.queue.length) {
            var m = s.queue.shift();
            target.dispatchEvent(new global.MessageEvent('message', { data: m.data, ports: m.ports || [] }));
        }
    }
    /* (postMessage's transfer list: an array, or options.transfer) */
    function transferOf(x) {
        if (x === undefined || x === null) return [];
        if (typeof x === 'object' && typeof x[Symbol.iterator] === 'function' && !(typeof x.transfer === 'object')) return Array.from(x);
        if (typeof x === 'object' && x.transfer !== undefined) {
            if (x.transfer === null || typeof x.transfer !== 'object' || typeof x.transfer[Symbol.iterator] !== 'function') throw new TypeError("Failed to execute 'postMessage': transfer is not iterable.");
            return Array.from(x.transfer);
        }
        return [];
    }
    function cloneWith(message, tl) {
        if (!tl.length) return clone(message);
        return global.structuredClone(message, { transfer: tl });
    }
    function portsOf(tl) { return tl.filter(function (t) { return Object.prototype.toString.call(t) === '[object MessagePort]'; }); }
    define(MessagePort.prototype, 'postMessage', function postMessage(message) {
        var s = port(this), other = s.other;
        var tl = transferOf(arguments[1]);
        if (tl.indexOf(this) >= 0) throw new global.DOMException("Failed to execute 'postMessage' on 'MessagePort': Port at index is the source port.", 'DataCloneError');
        var data = cloneWith(message, tl), ports = portsOf(tl);
        if (s.closed || !other) return;
        task(function () {
            var o = other[PORT];
            if (o.closed) return;
            o.queue.push({ data: data, ports: ports });
            deliver(other);
        });
    });
    define(MessagePort.prototype, 'start', function start() {
        var s = port(this), self = this;
        if (s.started) return;
        s.started = true;
        if (s.queue.length) task(function () { deliver(self); });
    });
    define(MessagePort.prototype, 'close', function close() { port(this).closed = true; });
    /* setting onmessage starts the port (HTML 9.4.4) */
    Object.defineProperty(MessagePort.prototype, 'onmessage', { configurable: true, enumerable: true,
        get: function () { var h = this[HANDLERS]; return h && h.message || null; },
        set: function (v) { setHandler(this, 'message', typeof v === 'function' ? v : null); if (v) this.start(); } });
    handlerAccessor(MessagePort.prototype, 'messageerror');
    Object.defineProperty(MessagePort.prototype, Symbol.toStringTag, { value: 'MessagePort', configurable: true });
    function MessageChannel() {
        if (!new.target) throw new TypeError("Failed to construct 'MessageChannel': Please use the 'new' operator");
        var a = newPort(), b = newPort();
        a[PORT].other = b; b[PORT].other = a;
        Object.defineProperty(this, CHAN, { value: [a, b] });
    }
    /* (its ports: behind the prototype's getters) */
    var CHAN = Symbol('cyber.channel');
    ['port1', 'port2'].forEach(function (k, i) {
        var g = { [k]: function () { var s = this && this[CHAN]; if (!s) throw new TypeError('Illegal invocation'); return s[i]; } }[k];
        Object.defineProperty(g, 'name', { value: 'get ' + k });
        Object.defineProperty(MessageChannel.prototype, k, { get: g, enumerable: true, configurable: true });
    });
    Object.defineProperty(MessageChannel.prototype, Symbol.toStringTag, { value: 'MessageChannel', configurable: true });
    expose('MessageChannel', MessageChannel);
    expose('MessagePort', MessagePort);
    /* window.postMessage: a message event at the target window, from the
     * caller's window (the realm of the function called) */
    function originOf(w) { try { return w.location.origin; } catch (e) { return 'null'; } }
    define(global, 'postMessage', function postMessage(message, options) {
        var target = this == null ? global : this;
        /* (from who called: a parent posting to its frame calls the frame's own function) */
        var source = global.__cyberCallerGlobal() || global;
        /* (the origin: the caller's, now, HTML "window post message steps" step 8) */
        var srcOrigin = originOf(source);
        /* (a popup that has navigated: the window its opener holds) */
        /* (a caller seen across origins: a guard, its internals not to be read) */
        var selfAlias;
        try { selfAlias = source.__cyberSelfAlias; } catch (e) { selfAlias = undefined; }
        if (selfAlias && target !== source) {
            /* (but not to one of its own frames: they know it as their parent) */
            var inside = false;
            try { for (var tw = target, hops = 0; tw && tw !== tw.parent && hops < 20 && !inside; hops++) { tw = tw.parent; inside = tw === source; } } catch (e) { }
            if (!inside) source = selfAlias;
        }
        var targetOrigin = typeof options === 'object' && options !== null ? options.targetOrigin : options;
        if (targetOrigin === undefined) targetOrigin = '/';
        var tl = typeof options === 'object' && options !== null ? transferOf(options) : transferOf(arguments[2]);
        var data = cloneWith(message, tl), ports = portsOf(tl);
        task(function () {
            if (targetOrigin !== '*' && targetOrigin !== '/' && targetOrigin !== originOf(target)) return;
            var ME = target.MessageEvent || global.MessageEvent;
            target.dispatchEvent(new ME('message', { data: data, origin: srcOrigin, source: source, ports: ports }));
        });
    });

    /* ---- session history (HTML 7.2, 7.4) ---- */
    var loc = global.location;
    var hrefDesc = loc && Object.getOwnPropertyDescriptor(loc, 'href');
    var hashDesc = loc && Object.getOwnPropertyDescriptor(loc, 'hash');
    var hist = global.history;
    if (loc && hist && hrefDesc && hrefDesc.set && hashDesc && hashDesc.set) {
        var setHref = function (u) { hrefDesc.set.call(loc, u); };
        var getHref = function () { return hrefDesc.get.call(loc); };
        var entries = [{ url: getHref(), state: null }], index = 0;
        /* (the frame's other documents' entries (frame_api.c __cyberFrameHist), around this document's, once something
         * asks: { foreign: how many documents away, xo: of another origin }; this document's current entry told back) */
        var seeded = false, histKeys = 0, histPfx = Math.random().toString(36).slice(2, 8);
        /* (a history entry's key and id: UUIDs, HTML "session history entry") */
        var newUUID = function () {
            try { if (global.crypto && typeof global.crypto.randomUUID === 'function') return global.crypto.randomUUID(); } catch (e) { }
            var h = '0123456789abcdef', o = '';
            for (var i = 0; i < 36; i++) o += i === 8 || i === 13 || i === 18 || i === 23 ? '-' : i === 14 ? '4' : i === 19 ? h[8 + ((Math.random() * 4) | 0)] : h[(Math.random() * 16) | 0];
            return o;
        };
        /* (the entry this document was loaded into: navigation.activation's) */
        var loadRec = null, actObj = null;
        var seed = function () {
            if (seeded) return;
            seeded = true;
            var h = null;
            try { h = typeof global.__cyberFrameHist === 'function' ? global.__cyberFrameHist() : null; } catch (e) { h = null; }
            if (!h || !h.list || !h.list.length) { loadRec = entries[index]; return; }
            var me = h.list[h.index];
            if (me && me.key && !entries[0].key) entries[0].key = me.key;
            if (me && me.id && !entries[0].id) entries[0].id = me.id;
            var before = [], after = [];
            for (var i = 0; i < h.list.length; i++) {
                if (i === h.index) continue;
                var d = h.list[i];
                var fe = { url: d.url, state: null, key: d.key || undefined, id: d.id || undefined, foreign: i - h.index, xo: !sameOrigin(d.url, getHref()) };
                (i < h.index ? before : after).push(fe);
            }
            if (before.length || after.length) { entries = before.concat(entries, after); index += before.length; }
            loadRec = entries[index];
            publish();
        };
        var publish = function () {
            if (typeof global.__cyberFrameHistSet !== 'function') return;
            var e = entries[index];
            if (!e || e.foreign) return;
            if (!e.key) { ++histKeys; e.key = newUUID(); }
            if (!e.id) { ++histKeys; e.id = newUUID(); }
            var fwd = false;
            for (var i = index + 1; i < entries.length; i++) if (entries[i].foreign) { fwd = true; break; }
            try { global.__cyberFrameHistSet(e.url, e.key, e.id, !fwd); } catch (x) { }
        };
        var stripHash = function (u) { var i = u.indexOf('#'); return i < 0 ? u : u.slice(0, i); };
        var resolve = function (u) {
            try { return new global.URL(String(u), getHref()).href; }
            catch (e) { throw new (global.DOMException || Error)("Failed to execute 'pushState': the URL '" + u + "' is invalid (" + e + ").", 'SecurityError'); }
        };
        var sameOrigin = function (a, b) {
            try { return new global.URL(a).origin === new global.URL(b).origin; } catch (e) { return false; }
        };
        /* (HTML "can have its URL rewritten": the same scheme, credentials, host and port; http(s): anything else may
         * change; file: not the path; the rest only the fragment) */
        var rewritable = function (from, to) {
            var a, b;
            try { a = new global.URL(from); b = new global.URL(to); } catch (e) { return false; }
            if (a.protocol !== b.protocol || a.username !== b.username || a.password !== b.password || a.host !== b.host) return false;
            if (/^https?:$/.test(b.protocol)) return true;
            if (b.protocol === 'file:') return a.pathname === b.pathname;
            return stripHash(a.href) === stripHash(b.href);
        };
        var fireHistoryEvents = function (oldURL, newURL, state, hashChanged) {
            task(function () {
                global.dispatchEvent(new global.PopStateEvent('popstate', { state: state }));
                if (hashChanged)
                    global.dispatchEvent(new global.HashChangeEvent('hashchange', { oldURL: oldURL, newURL: newURL }));
            });
        };
        var cloneState = function (s) { return s === undefined ? null : clone(s); };
        var rateStart = 0, rateCount = 0;
        var updateState = function (method, state, url, push) {
            seed();
            var serialized = cloneState(state), cur = getHref(), target = cur;
            if (url !== undefined && url !== null) {
                target = resolve(url);
                if (!sameOrigin(target, cur) || !rewritable(cur, target))
                    throw new (global.DOMException || Error)("Failed to execute '" + method + "' on 'History': a history state object with URL '" + target + "' cannot be created in a document with origin '" + new global.URL(cur).origin + "'.", 'SecurityError');
            }
            /* (too many calls, as engines limit them (200 in 10 s): ignored, after the checks above) */
            var nowMs = Date.now();
            if (nowMs - rateStart > 10000) { rateStart = nowMs; rateCount = 0; }
            if (++rateCount > 200) return;
            var apply = function () {
                if (push) { entries.length = index + 1; entries.push({ url: target, state: serialized }); index++; }
                else { var old = entries[index]; entries[index] = { url: target, state: serialized, key: old && old.key }; }
                if (target !== getHref()) setHref(target);
                publish();
            };
            /* (the Navigation API's navigate event first: cancelled, nothing changes) */
            if (navHook && !navInternal) { navHook(push ? 'push' : 'replace', target, apply, { hashChange: false, sameDocument: true }); return; }
            apply();
        };
        /* (set by the Navigation API below: a navigation's navigate event, then its commit; navInternal while one of its own runs) */
        var navHook = null, navInternal = 0;
        var traverse = function (delta) {
            seed();
            var to = index + delta;
            /* (an entry of another document: the frame goes there) */
            if (delta && to >= 0 && to < entries.length && entries[to].foreign && global.__cyberFrameTraverse) {
                global.__cyberFrameTraverse(entries[to].foreign);
                return;
            }
            /* (past this document's: another's, if the frame has one) */
            if (delta && (to < 0 || to >= entries.length) && global.__cyberFrameTraverse) {
                global.__cyberFrameTraverse(to < 0 ? to : to - entries.length + 1);
                return;
            }
            if (!delta || to < 0 || to >= entries.length) return;
            var from = entries[index], e = entries[to];
            if (navHook && !navInternal) {
                navHook('traverse', e.url, function () { traverseNow(from, e, to); }, { hashChange: stripHash(from.url) === stripHash(e.url) && from.url !== e.url, sameDocument: true, state: e.navState });
                return;
            }
            traverseNow(from, e, to);
        };
        var traverseNow = function (from, e, to) {
            index = to;
            publish();
            /* entries of this document only (other documents' would navigate) */
            if (e.url !== getHref()) setHref(e.url);
            fireHistoryEvents(from.url, e.url, e.state,
                              stripHash(from.url) === stripHash(e.url) && from.url !== e.url);
        };
        /* a navigation to a fragment of this document (HTML 7.4.2.3.3) */
        var navigateToFragment = function (newURL) {
            if (newURL === getHref()) return;
            if (navHook && !navInternal) { navHook('push', newURL, function () { fragmentNow(newURL); }, { hashChange: true, sameDocument: true }); return; }
            fragmentNow(newURL);
        };
        var fragmentNow = function (newURL) {
            var oldURL = getHref();
            if (newURL === oldURL) return;
            seed();
            entries.length = index + 1;
            entries.push({ url: newURL, state: null });
            index++;
            setHref(newURL);
            publish();
            scrollToFragment(global, new global.URL(newURL).hash);
            /* (a text directive in it: ::target-text over its text now) */
            if (newURL.indexOf(':~:') >= 0 && typeof global.__cyberSelectionChanged === 'function') global.__cyberSelectionChanged();
            fireHistoryEvents(oldURL, newURL, null, true);
        };
        /* (the URL's fragment once the document is parsed, and again as it finishes loading) */
        global.addEventListener('DOMContentLoaded', function () {
            var h = new global.URL(getHref()).hash;
            if (h) { try { scrollToFragment(global, h); } catch (e) { /* (at load) */ } }
        }, { once: true });
        global.addEventListener('load', function () {
            var h = new global.URL(getHref()).hash;
            if (h) scrollToFragment(global, h);
            if (global.__cyberFontsLoaded) global.__cyberFontsLoaded();
        }, { once: true });
        var HP = Object.getPrototypeOf(hist) && Object.getPrototypeOf(hist) !== Object.prototype ? Object.getPrototypeOf(hist) : hist;
        ['pushState', 'replaceState', 'back', 'forward', 'go'].forEach(function (k) {
            if (Object.prototype.hasOwnProperty.call(hist, k)) delete hist[k];
        });
        ['state', 'length'].forEach(function (k) {
            if (Object.prototype.hasOwnProperty.call(hist, k)) delete hist[k];
        });
        /* (the methods act on the History object they are called on: its
         * realm's session history, kept on it under a registered symbol, so
         * a frame's pushState called on the page's history is the page's) */
        var HIST = Symbol.for('cyber.history');
        Object.defineProperty(hist, HIST, { value: {
            update: updateState, traverse: traverse,
            state: function () { return entries[index].state; }, length: function () { seed(); return entries.length; } } });
        var histOf = function (h) {
            var impl = h !== null && (typeof h === 'object' || typeof h === 'function') ? h[HIST] : undefined;
            if (!impl) throw new TypeError('Illegal invocation');
            return impl;
        };
        define(HP, 'pushState', function pushState(state, unused, url) { var h = histOf(this); if (arguments.length < 2) throw new TypeError("Failed to execute 'pushState' on 'History': 2 arguments required, but only " + arguments.length + ' present.'); h.update('pushState', state, url, true); if (typeof global.__cyberNavNote === 'function' && global === global.top) global.__cyberNavNote(); });
        define(HP, 'replaceState', function replaceState(state, unused, url) { var h = histOf(this); if (arguments.length < 2) throw new TypeError("Failed to execute 'replaceState' on 'History': 2 arguments required, but only " + arguments.length + ' present.'); h.update('replaceState', state, url, false); });
        define(HP, 'back', function back() { histOf(this).traverse(-1); });
        define(HP, 'forward', function forward() { histOf(this).traverse(1); });
        define(HP, 'go', function go(delta) { histOf(this).traverse(delta | 0); });
        Object.defineProperty(HP, 'state', { configurable: true, enumerable: true, get: function () { return histOf(this).state(); } });
        Object.defineProperty(HP, 'length', { configurable: true, enumerable: true, get: function () { return histOf(this).length(); } });
        /* location: hash, and href/assign/replace that only change the fragment */
        Object.defineProperty(loc, 'hash', { configurable: true, enumerable: true,
            get: hashDesc.get,
            set: function (v) {
                var u = new global.URL(getHref());
                v = String(v);
                /* (Location's: an empty one is an empty fragment, the '#' kept, not none as URL's) */
                var target;
                if (v.replace(/^#/, '') === '') {
                    if (getHref().indexOf('#') < 0) return;   /* (none before: none still) */
                    target = stripHash(getHref()) + '#';
                }
                else { u.hash = v; target = u.href; }
                if (target !== getHref()) navigateToFragment(target);
            } });
        /* (the page set elsewhere by script: the tab process has it go there) */
        var leave = function (v) {
            /* (the engine telling the page its own URL is no navigation) */
            if (global.__cyberLocationInit) return false;
            var abs;
            try { abs = new global.URL(String(v), getHref()).href; } catch (e) { return false; }
            return !!global.__cyberTabNavigate && global.__cyberTabNavigate(abs);
        };
        /* (a navigation to another document, location's: its navigate event first, the page able to take it over) */
        var crossNav = function (type, v, go) {
            var abs;
            try { abs = new global.URL(String(v), getHref()).href; } catch (e) { go(); return; }
            if (!navHook || navInternal || global.__cyberLocationInit) { go(); return; }
            /* (to the URL the document has: a replace, HTML "navigate" step historyHandling) */
            if (type === 'push' && abs === getHref()) type = 'replace';
            navHook(type, abs, null, { hashChange: false, sameDocument: false, away: go });
        };
        var fragmentOnly = function (u) {
            var target;
            try { target = new global.URL(String(u), getHref()).href; } catch (e) { return null; }
            return stripHash(target) === stripHash(getHref()) && target.indexOf('#') >= 0 ? target : null;
        };
        Object.defineProperty(loc, 'href', { configurable: true, enumerable: true,
            get: hrefDesc.get,
            set: function (v) {
                try { new global.URL(String(v), global.document.baseURI); }
                catch (e) { throw new global.DOMException("'" + v + "' is not a valid URL.", 'SyntaxError'); }
                var t = fragmentOnly(v);
                if (t) navigateToFragment(t);
                else crossNav('push', v, function () { if (!leave(v)) { setHref(String(v)); entries[index] = { url: getHref(), state: null }; } });
            } });
        ['assign', 'replace'].forEach(function (k) {
            var orig = loc[k];
            if (typeof orig !== 'function') return;
            define(loc, k, function (v) {
                /* (one that doesn't parse: the document stays) */
                try { new global.URL(String(v), global.document.baseURI); }
                catch (e) { throw new global.DOMException("'" + v + "' is not a valid URL.", 'SyntaxError'); }
                var t = fragmentOnly(v);
                if (t) {
                    if (k === 'replace') { var old = getHref(); setHref(t); entries[index] = { url: t, state: null }; fireHistoryEvents(old, t, null, true); }
                    else navigateToFragment(t);
                    return;
                }
                crossNav(k === 'replace' ? 'replace' : 'push', v, function () { if (!leave(v)) orig.call(loc, v); });
            });
        });
        /* (reload: the document loaded again from its URL, the tab process doing it as for href; it was the native's
         * no-op, so a page that reloads itself (a bot check's token stored, a sign-in done: AWS WAF's on Amazon) stayed) */
        (function () {
            var origReload = loc.reload;
            define(loc, 'reload', function reload() {
                var go = function () { if (!leave(getHref()) && typeof origReload === 'function') origReload.call(loc); };
                if (!navHook || navInternal || global.__cyberLocationInit) { go(); return; }
                navHook('reload', getHref(), null, { hashChange: false, sameDocument: false, away: go });
            });
        })();

        /* ---- the Navigation API (HTML 7.2), over this session history; only
         * this document's entries are known ---- */
        var navKeys = 0;
        var entryIds = function (e) {
            if (!e.key) { ++navKeys; e.key = newUUID(); }
            if (!e.id) { ++navKeys; e.id = newUUID(); }
            return e;
        };
        function NavigationHistoryEntry() { throw new TypeError('Illegal constructor'); }
        NavigationHistoryEntry.prototype = Object.create(ETP);
        define(NavigationHistoryEntry.prototype, 'constructor', NavigationHistoryEntry);
        var ENTRY = Symbol('cyber.navEntry');
        /* (this window's document no longer fully active: a removed frame's) */
        var navGone = function () { return !!global[Symbol.for('cyber.inactive')]; };
        var entryObject = function (e) {
            entryIds(e);
            if (!e.object) {
                e.object = Object.create(NavigationHistoryEntry.prototype);
                Object.defineProperty(e.object, ENTRY, { value: e });
            }
            return e.object;
        };
        [['key', function (e) { return e.key; }], ['id', function (e) { return e.id; }], ['url', function (e) { return e.url; }],
         ['index', function (e) { return navList().indexOf(e); }], ['sameDocument', function (e) { return !e.foreign; }]].forEach(function (p) {
            Object.defineProperty(NavigationHistoryEntry.prototype, p[0], { configurable: true, enumerable: true,
                get: function () {
                    /* (its document not fully active: "", -1, false) */
                    if (navGone()) return p[0] === 'index' ? -1 : p[0] === 'sameDocument' ? false : '';
                    return p[1](this[ENTRY]);
                } });
        });
        define(NavigationHistoryEntry.prototype, 'getState', function getState() {
            var s = this[ENTRY].navState;
            return s === undefined ? undefined : clone(s);
        });
        function Navigation() { throw new TypeError('Illegal constructor'); }
        Navigation.prototype = Object.create(ETP);
        define(Navigation.prototype, 'constructor', Navigation);
        Object.defineProperty(Navigation.prototype, Symbol.toStringTag, { value: 'Navigation', configurable: true });
        ['navigate', 'navigatesuccess', 'navigateerror', 'currententrychange'].forEach(function (t) {
            var slot = Symbol(t);
            Object.defineProperty(Navigation.prototype, 'on' + t, { configurable: true, enumerable: true,
                get: function () { return this[slot] || null; },
                set: function (f) { this[slot] = typeof f === 'function' ? f : null; } });
        });
        function NavigationDestination() { throw new TypeError('Illegal constructor'); }
        /* (a destination's and a navigate event's state: behind their prototypes' members) */
        var DEST = Symbol('cyber.navDest'), NAVEV = Symbol('cyber.navEvent');
        ['url', 'key', 'id', 'index', 'sameDocument'].forEach(function (k) {
            var g = { [k]: function () { var s = this && this[DEST]; if (!s) throw new TypeError('Illegal invocation'); if ((k === 'key' || k === 'id') && navGone()) return ''; return s[k]; } }[k];
            Object.defineProperty(g, 'name', { value: 'get ' + k });
            Object.defineProperty(NavigationDestination.prototype, k, { get: g, enumerable: true, configurable: true });
        });
        define(NavigationDestination.prototype, 'getState', function getState() {
            var s = this && this[DEST];
            if (!s) throw new TypeError('Illegal invocation');
            return s.state === undefined ? undefined : clone(s.state);
        });
        Object.defineProperty(NavigationDestination.prototype, Symbol.toStringTag, { value: 'NavigationDestination', configurable: true });
        /* (each focus change in the document: counted, "focus changed during ongoing navigation") */
        var focusMoves_ = 0;
        var navFocusMoves = function () { return focusMoves_; };
        try { global.document.addEventListener('focusin', function () { focusMoves_++; }, true); global.document.addEventListener('focusout', function () { focusMoves_++; }, true); } catch (y) { }
        if (global.NavigateEvent && global.NavigateEvent.prototype) {
            define(global.NavigateEvent.prototype, 'intercept', function intercept(options) {
                var s = this && this[NAVEV];
                if (!(this instanceof global.NavigateEvent)) throw new TypeError('Illegal invocation');
                if (navGone()) throw new global.DOMException("Failed to execute 'intercept' on 'NavigateEvent': intercept() may not be called in a detached window.", 'InvalidStateError');
                if (s) {
                    var IE = function (m, n) { return new global.DOMException("Failed to execute 'intercept' on 'NavigateEvent': " + m, n); };
                    if (options !== undefined && options !== null && typeof options === 'object' && options.handler !== undefined && typeof options.handler !== 'function')
                        throw new TypeError("Failed to execute 'intercept' on 'NavigateEvent': Failed to read the 'handler' property from 'NavigationInterceptOptions': The provided value is not of type 'NavigationInterceptHandler'.");
                    if (options !== undefined && options !== null && typeof options === 'object' && options.focusReset !== undefined) {
                        var fr_ = String(options.focusReset);
                        if (fr_ !== 'after-transition' && fr_ !== 'manual')
                            throw new TypeError("Failed to execute 'intercept' on 'NavigateEvent': Failed to read the 'focusReset' property from 'NavigationInterceptOptions': The provided value '" + fr_ + "' is not a valid enum value of type NavigationFocusReset.");
                    }
                    if (options !== undefined && options !== null && typeof options === 'object' && options.scroll !== undefined) {
                        var sc_ = String(options.scroll);
                        if (sc_ !== 'after-transition' && sc_ !== 'manual')
                            throw new TypeError("Failed to execute 'intercept' on 'NavigateEvent': Failed to read the 'scroll' property from 'NavigationInterceptOptions': The provided value '" + sc_ + "' is not a valid enum value of type NavigationScrollBehavior.");
                    }
                    if (this.eventPhase === 0) throw IE('intercept() may only be called while the navigate event is being dispatched.', 'InvalidStateError');
                    if (!this.canIntercept) throw IE('A navigation with URL cannot be intercepted.', 'SecurityError');
                    if (this.defaultPrevented) throw IE('intercept() may not be called on a canceled event.', 'InvalidStateError');
                    s.intercept(options);
                }
            });
            define(global.NavigateEvent.prototype, 'scroll', function scroll() {
                if (!(this instanceof global.NavigateEvent)) throw new TypeError('Illegal invocation');
                var s2 = this[NAVEV];
                if (s2 && s2.scroll) s2.scroll();
            });
        }
        var settled = function (d) {
            d.promise.catch(function () {});
            return d;
        };
        var deferred = function () {
            var d = {};
            d.promise = new Promise(function (res, rej) { d.resolve = res; d.reject = rej; });
            return settled(d);
        };
        /* (a method's result whose deferred is already rejected: two promises, both rejected with its reason) */
        var rejectedPair = function (d) {
            var f = deferred();
            d.promise.then(null, function (x) { f.reject(x); });
            return { committed: d.promise, finished: f.promise };
        };
        /* (the Navigation API's events: the user agent's, trusted) */
        var navDispatch = function (t, ev) { try { st(ev).isTrusted = true; } catch (e) { } return dispatch(t, ev); };
        var navAbort = function () { return new (global.DOMException)('The navigation was aborted', 'AbortError'); };
        var navUnloading = false;
        var nav = Object.create(Navigation.prototype), navTransition = null, ongoingNav = null, navTransitionMake = function (st) { return st; }, navPrecommitMake = null;
        /* One navigation: its event, then what it does. commit(): the URL and
         * entry change, in this document; away(): it leaves the document. */
        /* (HTML "has entries and events disabled": the initial about:blank, an opaque origin's document) */
        var navDisabled = function () {
            try { return navGone() || getHref() === 'about:blank' || global.origin === 'null'; } catch (e) { return false; }
        };
        var navigateSteps = function (type, url, state, info, commit, away, source, formData, opts) {
            if (navDisabled()) {
                /* (no event: the navigation itself, its promises never settled) */
                var sd = opts && opts.sameDocument !== undefined ? opts.sameDocument : stripHash(url) === stripHash(getHref()) && url.indexOf('#') >= 0;
                navInternal++;
                try { (sd || type === 'traverse' ? commit : away)(); } finally { navInternal--; }
                var never = new Promise(function () {});
                return { committed: never, finished: new Promise(function () {}) };
            }
            /* (the ongoing navigation, if one: aborted first, its navigateerror fired, HTML "abort the ongoing navigation") */
            if (ongoingNav) { var on_ = ongoingNav; ongoingNav = null; if (on_.doc === global.document) on_.abort(); }
            var committed = opts && opts.dc || deferred(), finished = opts && opts.df || deferred();
            var sameDoc = stripHash(url) === stripHash(getHref());
            var hashChange = opts && opts.hashChange !== undefined ? opts.hashChange : sameDoc && url !== getHref() && url.indexOf('#') >= 0;
            var dsame = opts && opts.sameDocument !== undefined ? opts.sameDocument : hashChange;
            var dest = Object.create(NavigationDestination.prototype);
            var tEntry = null;
            if (type === 'traverse') for (var ti = 0; ti < entries.length; ti++) if (entries[ti].url === url && ti !== index) { tEntry = entryIds(entries[ti]); break; }
            if (opts && opts.key) tEntry = { key: opts.key, id: opts.id || '' };
            Object.defineProperty(dest, DEST, { value: { url: url, key: tEntry ? tEntry.key : '', id: tEntry ? tEntry.id : '', index: opts && opts.index !== undefined ? opts.index : tEntry ? navList().indexOf(tEntry) : -1, sameDocument: dsame, state: state } });
            var handlers = null, precommits = null, controller = new global.AbortController(), focusReset = null, focusAt = null, focusMovesAt = 0;
            /* (HTML "process scroll behavior": after the transition, or by scroll(), once; a traversal restores where its
             * entry was scrolled, a push or replace scrolls to the fragment, else the top) */
            var scrollMode = null, scrolled = false, committedYet = false, finishedYet = false, scrollAtCommit = null;
            var processScroll = function () {
                scrolled = true;
                try {
                    if (type === 'traverse') {
                        var sp = entries[index] && entries[index].scrollPos;
                        global.scrollTo(sp ? sp.x : 0, sp ? sp.y : 0);
                    } else {
                        var h_ = new global.URL(url).hash;
                        var nm = h_.slice(1), el_ = null;
                        try { nm = decodeURIComponent(nm); } catch (y) { }
                        if (nm) el_ = global.document.getElementById(nm);
                        if (el_) scrollToFragment(global, h_);
                        else global.scrollTo(0, 0);
                    }
                } catch (y) { }
            };
            var ev = new global.NavigateEvent('navigate', { cancelable: !(opts && opts.cancelable === false), navigationType: type, destination: dest,
                canIntercept: sameOrigin(url, getHref()), userInitiated: false, hashChange: hashChange,
                signal: controller.signal, formData: formData || null, downloadRequest: null, sourceElement: source || null, info: info, hasUAVisualTransition: false });
            Object.defineProperty(ev, NAVEV, { value: { intercept: function (options) {
                handlers = handlers || [];
                precommits = precommits || [];
                if (options && options.handler) handlers.push(options.handler);
                if (options && options.precommitHandler) precommits.push(options.precommitHandler);
                if (options && options.focusReset !== undefined) focusReset = String(options.focusReset);
                if (options && options.scroll !== undefined) scrollMode = String(options.scroll);
                if (focusAt === null) { try { focusAt = global.document.activeElement; } catch (y) { focusAt = undefined; } focusMovesAt = navFocusMoves(); }
            }, scroll: function () {
                var bad = function (m) { return new global.DOMException("Failed to execute 'scroll' on 'NavigateEvent': " + m, 'InvalidStateError'); };
                if (!handlers) throw bad('scroll() may only be called on an intercepted navigation.');
                if (!committedYet) throw bad('scroll() may not be called before the navigation has committed.');
                if (scrolled) throw bad('scroll() may not be called more than once.');
                if (finishedYet) throw bad('scroll() may not be called after the navigation has finished.');
                processScroll();
            } } });
            var go = navDispatch(nav, ev);
            /* (the window detached by a listener: the navigation goes no further, its signal aborted, both rejected) */
            if (navGone()) {
                var ge = navAbort();
                try { controller.abort(ge); } catch (y) { }
                committed.reject(ge);
                finished.reject(ge);
                return { committed: committed.promise, finished: finished.promise };
            }
            if (!go) {
                /* (canceled: HTML "abort the ongoing navigation", its signal aborted, navigateerror fired) */
                var e = navAbort();
                try { controller.abort(e); } catch (y) { }
                var fe = new Event('navigateerror');
                Object.defineProperty(fe, 'error', { value: e, enumerable: true });
                Object.defineProperty(fe, 'message', { value: e.message, enumerable: true });
                navDispatch(nav, fe);
                committed.reject(e);
                finished.reject(e);
                return { committed: committed.promise, finished: finished.promise };
            }
            var me = { doc: global.document, abort: function () {
                var x = navAbort();
                try { controller.abort(x); } catch (y) { }
                var f = new Event('navigateerror');
                Object.defineProperty(f, 'error', { value: x, enumerable: true });
                Object.defineProperty(f, 'message', { value: x.message, enumerable: true });
                navDispatch(nav, f);
                committed.reject(x);
                finished.reject(x);
                if (navTransition && navTransition.finished === finished.promise) navTransition = null;
            } };
            if (handlers) {
                ongoingNav = me;
                /* (WebIDL "wait for all": each result's reaction, the steps once the last has fulfilled; none, a microtask) */
                var waitAll = function (list, args, ok, bad) {
                    var left = list.length, done = false;
                    if (!left) { queueMicrotask(ok); return; }
                    list.forEach(function (h) {
                        var p;
                        try { p = Promise.resolve(h.apply(undefined, args)); } catch (x) { p = Promise.reject(x); }
                        p.then(function () { if (!done && --left === 0) { done = true; ok(); } }, function (x) { if (!done) { done = true; bad(x); } });
                    });
                };
                var mine = navTransitionMake({ navigationType: type, from: nav.currentEntry, to: dest, committed: committed.promise, finished: finished.promise });
                navTransition = mine;
                /* (HTML: navigateerror fired with the transition still there; its finished rejected, then it is gone) */
                /* (HTML "potentially reset the focus": unless manual, or the focus moved meanwhile, to the document's autofocus
                 * candidate, else to nothing, the body) */
                var resetFocus = function () {
                    if (focusReset === 'manual') return;
                    var d_ = global.document;
                    if (!d_ || d_.activeElement !== focusAt || navFocusMoves() !== focusMovesAt) return;
                    var af = null;
                    try {
                        var list_ = d_.querySelectorAll('[autofocus]');
                        for (var i_ = 0; i_ < list_.length && !af; i_++) if (list_[i_].getClientRects().length && !list_[i_].disabled) af = list_[i_];
                    } catch (y) { }
                    if (af) { try { af.focus(); } catch (y) { } if (d_.activeElement === af) return; }
                    var ae = d_.activeElement;
                    if (ae && ae !== d_.body && typeof ae.blur === 'function') { try { ae.blur(); } catch (y) { } }
                };
                var failed = function (x) {
                    if (ongoingNav !== me) return;
                    ongoingNav = null;
                    finishedYet = true;
                    resetFocus();
                    try { controller.abort(x); } catch (y) { }
                    /* (an ErrorEvent: the error, its message, where it was thrown from its stack) */
                    var f, ms = '';
                    try { ms = x instanceof Error || (global.DOMException && x instanceof global.DOMException) ? x.name + ': ' + x.message : String(x); } catch (y) { }
                    var loc_ = x && typeof x === 'object' ? errorWhere(x) : { file: '', line: 0, col: 0 };
                    if (typeof global.ErrorEvent === 'function') f = new global.ErrorEvent('navigateerror', { error: x, message: ms, filename: loc_.file, lineno: loc_.line, colno: loc_.col });
                    else {
                        f = new Event('navigateerror');
                        Object.defineProperty(f, 'error', { value: x, enumerable: true });
                        Object.defineProperty(f, 'message', { value: ms, enumerable: true });
                    }
                    navDispatch(nav, f);
                    committed.reject(x);
                    finished.reject(x);
                    if (navTransition === mine) navTransition = null;
                };
                var succeeded = function () {
                    if (ongoingNav !== me) return;
                    ongoingNav = null;
                    resetFocus();
                    if (scrollMode !== 'manual' && !scrolled) {
                        var moved = false;
                        try { moved = type === 'traverse' && scrollAtCommit && (global.scrollX !== scrollAtCommit.x || global.scrollY !== scrollAtCommit.y); } catch (y) { }
                        if (!moved) processScroll();
                    }
                    finishedYet = true;
                    navDispatch(nav, new Event('navigatesuccess'));
                    finished.resolve(nav.currentEntry);
                    if (navTransition === mine) navTransition = null;
                };
                var doCommit = function (redirected) {
                    try { if (entries[index]) entries[index].scrollPos = global.__cyberAnyScrolled && !global.__cyberAnyScrolled() ? { x: 0, y: 0 } : { x: global.scrollX, y: global.scrollY }; } catch (y) { }
                    navInternal++;
                    try { commit(redirected); } finally { navInternal--; }
                    committedYet = true;
                    try { scrollAtCommit = { x: global.scrollX, y: global.scrollY }; } catch (y) { }
                    committed.resolve(nav.currentEntry);
                };
                /* (the entry changes once the precommit handlers are through; with none, at once) */
                if (!precommits.length) {
                    doCommit();
                    waitAll(handlers, [], succeeded, failed);
                } else {
                    var pc = typeof navPrecommitMake === 'function' ? navPrecommitMake({ handlers: handlers, dest: dest, type: type }) : undefined;
                    waitAll(precommits, [pc], function () {
                        if (ongoingNav !== me) return;
                        var pcs = pc && NPC_ ? pc[NPC_.__slot] : null;
                        if (pcs) pcs.done = true;
                        doCommit(pcs && pcs.redirect);
                        waitAll(handlers, [], succeeded, failed);
                    }, failed);
                }
            } else if (dsame || hashChange || (type === 'traverse' && !(opts && opts.sameDocument === false)) || url === getHref() && type === 'replace') {
                /* (not intercepted: committed now, finished with navigatesuccess once its (no) handlers have settled) */
                ongoingNav = me;
                try { if (entries[index]) entries[index].scrollPos = global.__cyberAnyScrolled && !global.__cyberAnyScrolled() ? { x: 0, y: 0 } : { x: global.scrollX, y: global.scrollY }; } catch (y) { }
                var fragNav = type !== 'traverse' && hashChange;
                navInternal++;
                try { commit(); } finally { navInternal--; }
                if (fragNav) { try { scrollToFragment(global, new global.URL(url).hash); } catch (y) { } }
                committed.resolve(nav.currentEntry);
                Promise.resolve().then(function () {
                    if (ongoingNav !== me) return;
                    ongoingNav = null;
                    navDispatch(nav, new Event('navigatesuccess'));
                    finished.resolve(nav.currentEntry);
                });
            } else {
                /* (leaving the document: the ongoing navigation till it has, a later one aborts it) */
                navInternal++;
                try { away(); } finally { navInternal--; }
                if (!ongoingNav && !navInternal) { ongoingNav = me; me.crossDoc = true; }
            }
            return { committed: committed.promise, finished: finished.promise };
        };
        /* (the document unloading: a navigation away from it is no longer ongoing, a restored page's later ones abort nothing) */
        if (typeof global.addEventListener === 'function') global.addEventListener('pagehide', function () { if (ongoingNav && ongoingNav.crossDoc) ongoingNav = null; }, true);
        /* (beforeunload, pagehide and unload being dispatched: the document unloading till the task's microtasks) */
        if (typeof global.addEventListener === 'function') ['beforeunload', 'pagehide', 'unload'].forEach(function (t) {
            global.addEventListener(t, function () {
                navUnloading = true;
                Promise.resolve().then(function () { navUnloading = false; });
            }, true);
        });
        var entryChanged = function (type, from) {
            publish();
            var e;
            if (typeof global.NavigationCurrentEntryChangeEvent === 'function') e = new global.NavigationCurrentEntryChangeEvent('currententrychange', { navigationType: type || null, from: from });
            else {
                e = new Event('currententrychange');
                Object.defineProperty(e, 'navigationType', { value: type, enumerable: true });
                Object.defineProperty(e, 'from', { value: from, enumerable: true });
            }
            navDispatch(nav, e);
        };
        /* (the entries the Navigation API has: the contiguous same-origin ones around the current, HTML "get the history
         * entries for the navigation API") */
        var navList = function () {
            seed();
            var lo = index, hi = index;
            while (lo > 0 && !entries[lo - 1].xo) lo--;
            while (hi + 1 < entries.length && !entries[hi + 1].xo) hi++;
            return entries.slice(lo, hi + 1);
        };
        define(Navigation.prototype, 'entries', function entries_() { return navDisabled() ? [] : navList().map(entryObject); });
        Object.defineProperty(Navigation.prototype.entries, 'name', { value: 'entries' });
        Object.defineProperty(Navigation.prototype, 'currentEntry', { configurable: true, enumerable: true, get: function () { if (navDisabled()) return null; seed(); return entryObject(entries[index]); } });
        Object.defineProperty(Navigation.prototype, 'transition', { configurable: true, enumerable: true, get: function () { return navTransition; } });
        Object.defineProperty(Navigation.prototype, 'activation', { configurable: true, enumerable: true, get: function () {
            if (navDisabled()) return null;
            seed();
            var NA = global.NavigationActivation;
            if (!actObj && NA && NA.__slot) {
                var load = loadRec || entries[index], li = entries.indexOf(load), ty = 'push';
                try {
                    var ne = global.performance.getEntriesByType('navigation')[0];
                    ty = ne && ne.type === 'reload' ? 'reload' : ne && ne.type === 'back_forward' ? 'traverse' : 'push';
                } catch (e) { }
                var prev = li > 0 && !entries[li - 1].xo ? entries[li - 1] : null;
                actObj = Object.create(NA.prototype);
                Object.defineProperty(actObj, NA.__slot, { value: { entry: entryObject(load), from: ty === 'reload' ? entryObject(load) : prev ? entryObject(prev) : null, navigationType: ty } });
            }
            return actObj;
        } });
        Object.defineProperty(Navigation.prototype, 'canGoBack', { configurable: true, enumerable: true, get: function () { var l = navList(); return l.indexOf(entries[index]) > 0; } });
        Object.defineProperty(Navigation.prototype, 'canGoForward', { configurable: true, enumerable: true, get: function () { var l = navList(); return l.indexOf(entries[index]) + 1 < l.length; } });
        var navigateTo = function (type, url, state, info, source, formData, postBody) {
            return navigateSteps(type, url, state, info, function (redirected) {
                if (redirected) url = redirected;
                var from = nav.currentEntry, entry = { url: url, state: null, navState: state };
                if (type === 'push') { entries.length = index + 1; entries.push(entry); index++; }
                else { entry.key = entries[index].key; entries[index] = entry; }
                if (url !== getHref()) setHref(url);
                entryChanged(type, from);
            }, function () {
                if (!formData) { if (type === 'replace' && typeof loc.replace === 'function') loc.replace(url); else loc.href = url; }
                else if (postBody && typeof global.__cyberTabNavigatePost === 'function') {
                    /* (the page's own POST navigation: the tab process loads the response; Origin, and Referer as
                     * strict-origin-when-cross-origin has it) */
                    var pb = postBody(), here = getHref(), org = global.location.origin, ref;
                    try { ref = new global.URL(url).origin === org ? stripHash(here) : (org && org !== 'null' ? org + '/' : ''); } catch (e) { ref = ''; }
                    if (/^https:/i.test(here) && /^http:/i.test(url)) ref = '';
                    Promise.resolve(pb.body).then(function (b) {
                        var u8 = typeof b === 'string' ? new global.TextEncoder().encode(b) : b instanceof Uint8Array ? b : new Uint8Array(b);
                        global.__cyberTabNavigatePost(url, u8.slice().buffer, pb.type, org || 'null', ref);
                    }).catch(function () { });
                }
            }, source, formData, { sameDocument: stripHash(url) === stripHash(getHref()) && url.indexOf('#') >= 0 && url !== getHref() });
        };
        navHook = function (type, url, apply, o) {
            navigateSteps(type, url, o.state, undefined, function () {
                var from = nav.currentEntry;
                if (apply) apply();
                else {
                    /* (another document's navigation taken over: this document's URL and entry, Navigation API "intercept") */
                    var entry = { url: url, state: null };
                    if (type === 'push') { entries.length = index + 1; entries.push(entry); index++; }
                    else { entry.key = entries[index].key; entries[index] = entry; }
                    if (url !== getHref()) setHref(url);
                }
                entryChanged(type, from);
            }, function () {
                if (o.away) o.away();
                else if (apply) { var from = nav.currentEntry; apply(); entryChanged(type, from); }
            }, null, null, o);
        };
        define(Navigation.prototype, 'navigate', function navigate(u, options) {
            var o = options || {}, url;
            try { url = new global.URL(String(u), getHref()).href; }
            catch (e) { var d = deferred(), x = new (global.DOMException)('Invalid URL', 'SyntaxError'); d.reject(x); return rejectedPair(d); }
            var type = o.history === 'replace' || (o.history !== 'push' && url === getHref()) ? 'replace' : 'push', state = o.state === undefined ? undefined : clone(o.state);
            /* (a javascript: URL: not through navigate(), both promises rejected) */
            if (/^javascript:/i.test(url)) {
                var jd = deferred(), jx = new (global.DOMException)('A javascript: URL cannot be navigated to with navigate().', 'NotSupportedError');
                jd.reject(jx);
                return rejectedPair(jd);
            }
            return navigateTo(type, url, state, o.info);
        });
        /* A link followed or a form submitted, from its element. (A POST the
         * page doesn't take over has nowhere to go: loading is by URL here.) */
        Object.defineProperty(global, '__cyberNavigate', { configurable: true, value: function (url, source, formData, postBody) {
            var ab_ = url;
            try { ab_ = new global.URL(String(url), getHref()).href; } catch (e) { }
            navigateTo(ab_ === getHref() ? 'replace' : 'push', ab_, undefined, undefined, source, formData, postBody);
        } });
        define(Navigation.prototype, 'reload', function reload(options) {
            var o = options || {}, url = getHref();
            return navigateSteps('reload', url, o.state, o.info, function () {}, function () { navInternal++; try { loc.reload(); } finally { navInternal--; } });
        });
        var traverseBy = function (delta, info) {
            seed();
            var to = index + delta, d = deferred();
            if (to < 0 || to >= entries.length || entries[to].xo) {
                var x = new (global.DOMException)('Cannot traverse there', 'InvalidStateError');
                d.reject(x);
                return rejectedPair(d);
            }
            if (entries[to].foreign) return navigateSteps('traverse', entries[to].url, entries[to].navState, info, function () {}, function () {
                traverse(delta);
            }, undefined, undefined, { sameDocument: false, cancelable: false, key: entryIds(entries[to]).key, id: entries[to].id, index: navList().indexOf(entries[to]) });
            /* (HTML: a traversal is queued, its navigate event in a later task; the promises returned now) */
            var dc = deferred(), df = deferred(), target = entries[to];
            setTimeout(function () {
                var at = entries.indexOf(target);
                if (at < 0) { var gx = new (global.DOMException)('Cannot traverse there', 'InvalidStateError'); dc.reject(gx); df.reject(gx); return; }
                var dl = at - index;
                navigateSteps('traverse', target.url, target.navState, info, function () {
                    var from = nav.currentEntry;
                    traverse(dl);
                    entryChanged('traverse', from);
                }, function () {}, undefined, undefined, { dc: dc, df: df });
            }, 0);
            return { committed: dc.promise, finished: df.promise };
        };
        define(Navigation.prototype, 'back', function back(o) { return traverseBy(-1, o && o.info); });
        define(Navigation.prototype, 'forward', function forward(o) { return traverseBy(1, o && o.info); });
        define(Navigation.prototype, 'traverseTo', function traverseTo(key, o) {
            seed();
            for (var i = 0; i < entries.length; i++) if (!entries[i].xo && entryIds(entries[i]).key === String(key)) return traverseBy(i - index, o && o.info);
            var d = deferred(), x = new (global.DOMException)('No such entry', 'InvalidStateError');
            d.reject(x);
            return rejectedPair(d);
        });
        define(Navigation.prototype, 'updateCurrentEntry', function updateCurrentEntry(o) {
            if (!o || !('state' in o)) throw new TypeError("Failed to execute 'updateCurrentEntry': required member state is undefined.");
            var from = nav.currentEntry;
            entries[index].navState = clone(o.state);
            entryChanged(null, from);
        });
        /* (Navigation's operations: this a Navigation) */
        ['navigate', 'reload', 'traverseTo', 'back', 'forward', 'entries', 'updateCurrentEntry'].forEach(function (k) {
            var f = Navigation.prototype[k];
            if (typeof f !== 'function') return;
            var promising = k !== 'entries' && k !== 'updateCurrentEntry';
            var w = { [k]: function () {
                if (!(this instanceof Navigation)) throw new TypeError('Illegal invocation');
                /* (a document not fully active: both promises rejected, InvalidStateError) */
                /* (or unloading: in its beforeunload, pagehide or unload, HTML "unload counter") */
                if (promising) { var dd = global.document; if (!dd || !dd.defaultView || global[Symbol.for('cyber.inactive')] || navUnloading) {
                    /* (an invalid URL, a state that can't be serialized: those errors first) */
                    var ix = null, a0 = arguments[0];
                    if (k === 'navigate') {
                        try { new global.URL(String(a0), getHref()); } catch (e) { ix = new (global.DOMException)('Invalid URL', 'SyntaxError'); }
                        if (!ix && arguments[1] && arguments[1].state !== undefined) { try { clone(arguments[1].state); } catch (e) { ix = e; } }
                    } else if (k === 'reload' && a0 && a0.state !== undefined) { try { clone(a0.state); } catch (e) { ix = e; } }
                    if (!ix) ix = new (global.DOMException)(navUnloading ? 'The document is unloading.' : 'The document is not fully active.', 'InvalidStateError');
                    var rd = deferred(); rd.reject(ix);
                    return rejectedPair(rd);
                } }
                return f.apply(this, arguments);
            } }[k];
            Object.defineProperty(w, 'length', { value: f.length });
            define(Navigation.prototype, k, w);
        });
        /* (NavigationHistoryEntry's ondispose) */
        (function () {
            var slot = Symbol('ondispose');
            Object.defineProperty(NavigationHistoryEntry.prototype, 'ondispose', { configurable: true, enumerable: true,
                get: function () { if (!(this instanceof NavigationHistoryEntry)) throw new TypeError('Illegal invocation'); return this[slot] || null; },
                set: function (f) { if (!(this instanceof NavigationHistoryEntry)) throw new TypeError('Illegal invocation'); this[slot] = typeof f === 'function' ? f : null; } });
        })();
        /* (NavigationTransition, NavigationActivation, NavigationPrecommitController: their interfaces) */
        var plainIface = function (name, attrs, ops) {
            var C = function () { throw new TypeError('Illegal constructor'); };
            Object.defineProperty(C, 'name', { value: name });
            var K = Symbol(name);
            attrs.forEach(function (k) {
                var g = { [k]: function () { var s = this && this[K]; if (!s) throw new TypeError('Illegal invocation'); return s[k]; } }[k];
                Object.defineProperty(g, 'name', { value: 'get ' + k });
                Object.defineProperty(C.prototype, k, { get: g, enumerable: true, configurable: true });
            });
            (ops || []).forEach(function (o) {
                var m = { [o[0]]: function () {
                    if (!this || !this[K]) throw new TypeError('Illegal invocation');
                    if (arguments.length < o[1]) throw new TypeError("Failed to execute '" + o[0] + "' on '" + name + "': " + o[1] + ' argument required, but only ' + arguments.length + ' present.');
                } }[o[0]];
                Object.defineProperty(m, 'length', { value: o[1] });
                define(C.prototype, o[0], m);
            });
            Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
            Object.defineProperty(C, '__slot', { value: K });
            expose(name, C);
            return C;
        };
        var NT_ = plainIface('NavigationTransition', ['navigationType', 'from', 'to', 'committed', 'finished']);
        navTransitionMake = function (st) { var o = Object.create(NT_.prototype); Object.defineProperty(o, NT_.__slot, { value: st }); return o; };
        plainIface('NavigationActivation', ['from', 'entry', 'navigationType']);
        var NPC_ = plainIface('NavigationPrecommitController', [], [['redirect', 1], ['addHandler', 1]]);
        (function () {
            var K = NPC_.__slot, P_ = NPC_.prototype;
            var st = function (o, what, n, args) {
                var v = o && o[K];
                if (!v) throw new TypeError('Illegal invocation');
                if (args.length < n) throw new TypeError("Failed to execute '" + what + "' on 'NavigationPrecommitController': " + n + ' argument required, but only ' + args.length + ' present.');
                return v;
            };
            define(P_, 'addHandler', { addHandler: function (h) {
                var v = st(this, 'addHandler', 1, arguments);
                if (typeof h !== 'function') throw new TypeError("Failed to execute 'addHandler' on 'NavigationPrecommitController': parameter 1 is not of type 'Function'.");
                if (v.done) throw new global.DOMException("Failed to execute 'addHandler' on 'NavigationPrecommitController': The navigation has already committed.", 'InvalidStateError');
                v.handlers.push(h);
            } }.addHandler);
            define(P_, 'redirect', { redirect: function (u) {
                var v = st(this, 'redirect', 1, arguments);
                if (v.done) throw new global.DOMException("Failed to execute 'redirect' on 'NavigationPrecommitController': The navigation has already committed.", 'InvalidStateError');
                if (v.type !== 'push' && v.type !== 'replace') throw new global.DOMException("Failed to execute 'redirect' on 'NavigationPrecommitController': Only push and replace navigations can be redirected.", 'InvalidStateError');
                var r;
                try { r = new global.URL(String(u), global.document.baseURI); } catch (e) { throw new global.DOMException("Failed to execute 'redirect' on 'NavigationPrecommitController': Invalid URL.", 'SyntaxError'); }
                if (r.origin !== global.location.origin) throw new global.DOMException("Failed to execute 'redirect' on 'NavigationPrecommitController': The URL is not same-origin.", 'SecurityError');
                var d = v.dest && v.dest[DEST];
                if (d) d.url = r.href;
                v.redirect = r.href;
                var o = arguments[1];
                if (o && typeof o === 'object' && d && 'state' in o) d.state = o.state;
            } }.redirect);
            navPrecommitMake = function (v) { var o = Object.create(P_); Object.defineProperty(o, K, { value: v }); return o; };
        })();
        if (typeof global.NavigationCurrentEntryChangeEvent !== 'function')
            eventClass('NavigationCurrentEntryChangeEvent', Event, { navigationType: nul(), from: nul() }, function (s, init) {
                if (init.from === undefined) throw new TypeError("Failed to construct 'NavigationCurrentEntryChangeEvent': Failed to read the 'from' property from 'NavigationCurrentEntryChangeEventInit': Required member is undefined.");
            });
        expose('Navigation', Navigation);
        expose('NavigationHistoryEntry', NavigationHistoryEntry);
        expose('NavigationDestination', NavigationDestination);
        Object.defineProperty(global, 'navigation', { configurable: true, enumerable: true, get: function () { return nav; } });
    }

    /* ---- AbortController / AbortSignal (DOM 3.1-3.2) ---- */
    /* (the keys shared by the realms of this heap: a signal made in one frame is a signal in another, AbortSignal.any, fetch) */
    var ASH = global.__cyberShared && typeof global.__cyberShared === 'object' ? global.__cyberShared : {};
    var ABORT = ASH.abortKey || (ASH.abortKey = Symbol('cyber.abortSignal')), SIGNAL = ASH.abortCtlKey || (ASH.abortCtlKey = Symbol('cyber.abortController'));
    function abortState(s) {
        var a = s != null ? s[ABORT] : undefined;
        if (!a) throw new TypeError('Illegal invocation');
        return a;
    }
    function AbortSignal() { throw new TypeError("Failed to construct 'AbortSignal': Illegal constructor"); }
    AbortSignal.prototype = Object.create(ETP);
    define(AbortSignal.prototype, 'constructor', AbortSignal);
    Object.defineProperty(AbortSignal.prototype, Symbol.toStringTag, { value: 'AbortSignal', configurable: true });
    function newSignal() {
        var s = Object.create(AbortSignal.prototype);
        Object.defineProperty(s, ABORT, { value: { aborted: false, reason: undefined, algorithms: [],
            dependent: false, sources: [], dependents: [] } });
        return s;
    }
    function abortReason(reason) {
        return reason === undefined ? DOMExceptionOr('signal is aborted without reason', 'AbortError') : reason;
    }
    function runAbortSteps(s) {
        var a = s[ABORT], algs = a.algorithms;
        a.algorithms = [];
        algs.forEach(function (f) { try { f(); } catch (e) { report(e); } });
        var ev = new Event('abort');
        st(ev).isTrusted = true;
        dispatch(s, ev);
    }
    /* "signal abort": the signal, then its dependents, all aborted before any event */
    function signalAbort(s, reason) {
        var a = s[ABORT];
        if (a.aborted) return;
        a.aborted = true;
        a.reason = abortReason(reason);
        var deps = [];
        a.dependents.forEach(function (d) {
            var da = d[ABORT];
            if (da.aborted) return;
            da.aborted = true;
            da.reason = a.reason;
            deps.push(d);
        });
        runAbortSteps(s);
        deps.forEach(runAbortSteps);
    }
    getter(AbortSignal.prototype, 'aborted', function () { return abortState(this).aborted; });
    getter(AbortSignal.prototype, 'reason', function () { return abortState(this).reason; });
    define(AbortSignal.prototype, 'throwIfAborted', function throwIfAborted() {
        var a = abortState(this);
        if (a.aborted) throw a.reason;
    });
    handlerAccessor(AbortSignal.prototype, 'abort');
    (function () {
        /* (onabort: an AbortSignal's only) */
        var d = Object.getOwnPropertyDescriptor(AbortSignal.prototype, 'onabort');
        if (d && d.get) {
            var g = d.get, sset = d.set;
            Object.defineProperty(AbortSignal.prototype, 'onabort', { configurable: true, enumerable: true,
                get: function () { abortState(this); return g.call(this); },
                set: function (v) { abortState(this); return sset.call(this, v); } });
        }
    })();
    Object.setPrototypeOf(AbortSignal, EventTarget);
    define(AbortSignal, 'abort', function abort(reason) {
        var s = newSignal(), a = s[ABORT];
        a.aborted = true;
        a.reason = abortReason(reason);
        return s;
    });
    define(AbortSignal, 'timeout', function timeout(ms) {
        ms = Number(ms);
        if (!isFinite(ms) || ms < 0 || ms > Number.MAX_SAFE_INTEGER)
            throw new TypeError("Failed to execute 'timeout' on 'AbortSignal': Value is outside the 'unsigned long long' value range.");
        var s = newSignal();
        global.setTimeout(function () {
            signalAbort(s, DOMExceptionOr('signal timed out', 'TimeoutError'));
        }, Math.floor(ms));
        return s;
    });
    define(AbortSignal, 'any', function any(signals) {
        var list = Array.from(signals, function (s) { abortState(s); return s; });
        var r = newSignal(), ra = r[ABORT];
        for (var i = 0; i < list.length; i++) {
            if (list[i][ABORT].aborted) { ra.aborted = true; ra.reason = list[i][ABORT].reason; return r; }
        }
        ra.dependent = true;
        function follow(src) {
            if (ra.sources.indexOf(src) >= 0) return;
            ra.sources.push(src);
            src[ABORT].dependents.push(r);
        }
        list.forEach(function (s) {
            var sa = s[ABORT];
            if (!sa.dependent) follow(s);
            else sa.sources.forEach(follow);
        });
        return r;
    });
    expose('AbortSignal', AbortSignal);

    function AbortController() {
        if (!new.target) throw new TypeError("Failed to construct 'AbortController': Please use the 'new' operator");
        Object.defineProperty(this, SIGNAL, { value: newSignal() });
    }
    function controllerSignal(c) {
        var s = c != null ? c[SIGNAL] : undefined;
        if (!s) throw new TypeError('Illegal invocation');
        return s;
    }
    getter(AbortController.prototype, 'signal', function () { return controllerSignal(this); });
    define(AbortController.prototype, 'abort', function abort(reason) { signalAbort(controllerSignal(this), reason); });
    Object.defineProperty(AbortController.prototype, Symbol.toStringTag, { value: 'AbortController', configurable: true });
    expose('AbortController', AbortController);
    /* (the engine's own: fetch's "add an algorithm" to a signal; it runs before the abort event) */
    Object.defineProperty(global, '__cyberAbortAdd', { configurable: true, value: function (s, f) { var a = abortState(s); if (!a.aborted) a.algorithms.push(f); } });

    /* ---- input: pointer, wheel and keys as the browser gets them (the tab's
     * wheel and clicks, and testdriver in the WPT runs) ---- */
    var pointer = { over: null, pressed: null, buttons: 0, bar: null, touch: null, touchFrame: null, wheelTarget: null, wheelUntil: 0, wheelAt: 0 };
    /* (wheel events go on to the first one's target while they keep coming and
     * it stays where it was) */
    var WHEEL_TRANSACTION_MS = 500;
    function docTop(t) {
        if (global.getComputedStyle(t).display === 'contents') return NaN;
        var rects = t.getClientRects();
        return rects.length ? rects[0].top + global.scrollY : NaN;
    }
    /* A frame at a point: its document takes the input, at its coordinates. */
    function frameInput(t) {
        if (!t || !/^i?frame$/.test(t.localName || '') || !global.__cyberInputInto(t)) return null;
        var input = {};
        ['move', 'down', 'up', 'wheel', 'touchDown', 'touchMove', 'touchUp'].forEach(function (k) {
            input[k] = function (a, b, c, d) { global.__cyberInputInto(t, k, a, b, c === undefined ? 0 : c, d === undefined ? 0 : d); };
        });
        var r = t.getBoundingClientRect();
        return { input: input, left: r.left + t.clientLeft, top: r.top + t.clientTop };
    }
    /* The scrollbar of a box at a point: which way, and how far along. */
    function scrollbarAt(t, x, y) {
        for (var a = t; a; a = flatParent(a)) {
            if (a.nodeType !== 1 || a === a.ownerDocument.documentElement || a === a.ownerDocument.body) continue;
            var r = a.getBoundingClientRect(), cs = global.getComputedStyle(a);
            var left = r.left + a.clientLeft, top = r.top + a.clientTop;
            if (!/auto|scroll/.test(cs.overflow || cs.overflowY || '')) continue;
            /* (from its padding box's edge out: scrollbars take no room here,
             * so a box's scrollbar is at most its border) */
            var vbar = a.offsetWidth - a.clientWidth - a.clientLeft;
            var hbar = a.offsetHeight - a.clientHeight - a.clientTop;
            if (vbar > 0 && x >= left + a.clientWidth && x < left + a.clientWidth + vbar && y >= top && y < top + a.clientHeight)
                return { el: a, prop: 'scrollTop', at: y - top, track: a.clientHeight, size: a.scrollHeight, last: y };
            if (hbar > 0 && y >= top + a.clientHeight && y < top + a.clientHeight + hbar && x >= left && x < left + a.clientWidth)
                return { el: a, prop: 'scrollLeft', at: x - left, track: a.clientWidth, size: a.scrollWidth, last: x };
        }
        /* (the viewport's take no room either: just past its edges) */
        var root = t && t.ownerDocument && t.ownerDocument.scrollingElement;
        if (root && x >= global.innerWidth && y < global.innerHeight)
            return { el: root, prop: 'scrollTop', at: y, track: global.innerHeight, size: root.scrollHeight, last: y };
        if (root && y >= global.innerHeight && x < global.innerWidth)
            return { el: root, prop: 'scrollLeft', at: x, track: global.innerWidth, size: root.scrollWidth, last: x };
        return null;
    }
    /* A press on a scrollbar: on the thumb it drags; beside it, a page. */
    function barPress(bar) {
        if (bar.size <= bar.track) return;
        var from = bar.el[bar.prop] * bar.track / bar.size, len = bar.track * bar.track / bar.size;
        if (bar.at < from || bar.at >= from + len) {
            bar.el[bar.prop] += (bar.at < from ? -1 : 1) * bar.track * 0.875;
            return;
        }
        pointer.bar = bar;
        global.__cyberScrollHold(true);
    }
    /* A touch event at the finger's target: cancelable if a listener isn't passive. */
    function touchEvent(t, type, x, y, ended) {
        var touch = { identifier: 0, target: t, clientX: x, clientY: y, pageX: x + global.scrollX, pageY: y + global.scrollY,
                      screenX: x, screenY: y, radiusX: 1, radiusY: 1, rotationAngle: 0, force: 1 };
        return trusted(t, global.TouchEvent, type, { cancelable: listenerBlocks(t, [type]), view: global,
            touches: ended ? [] : [touch], targetTouches: ended ? [] : [touch], changedTouches: [touch] });
    }
    function touchInit(x, y, button) {
        var i = mouseInit(x, y, button);
        i.pointerId = 2; i.pointerType = 'touch'; i.isPrimary = true; i.pressure = i.buttons ? 0.5 : 0;   /* (none pressed: 0, a pointerup's) */
        return i;
    }
    /* ---- pointer capture (Pointer Events 4.1): pointerId -> { cur, pending }; the mouse (1) is always active, the finger (2) while down ---- */
    var CAP = {};
    var capActive = function (id) { return id === 1 || (id === 2 && !!pointer.touch); };
    var capPressed = function (id) { return id === 1 ? pointer.buttons !== 0 : id === 2 && !!pointer.touch; };
    var capProcess = function (id, x, y) {
        var c = CAP[id];
        if (!c) return;
        if (c.pending && !c.pending.isConnected) c.pending = null;
        if (c.pending === c.cur) return;
        var old = c.cur;
        c.cur = c.pending;
        var mk = function (t) { var i = id === 2 ? touchInit(x, y, -1) : pointerInit(x, y, -1); i.bubbles = true; i.cancelable = false; return i; };
        if (old && old.isConnected) global.__cyberDispatchTrusted(old, new global.PointerEvent('lostpointercapture', (function (i) { i.composed = true; return i; })(mk(old))));
        if (c.cur) global.__cyberDispatchTrusted(c.cur, new global.PointerEvent('gotpointercapture', (function (i) { i.composed = true; return i; })(mk(c.cur))));
    };
    var capTarget = function (id, t) { var c = CAP[id]; return c && c.cur && c.cur.isConnected ? c.cur : t; };
    var EP = global.Element && global.Element.prototype;
    if (EP && !EP.setPointerCapture) {
        var cdef = function (k, f) { Object.defineProperty(EP, k, { value: f, writable: true, enumerable: true, configurable: true }); };
        cdef('setPointerCapture', function setPointerCapture(pointerId) {
            if (!(this instanceof global.Element)) throw new TypeError('Illegal invocation');
            if (arguments.length < 1) throw new TypeError("Failed to execute 'setPointerCapture' on 'Element': 1 argument required, but only 0 present.");
            var id = Number(pointerId) | 0;
            if (!capActive(id) || Number(pointerId) !== id) throw new global.DOMException("Failed to execute 'setPointerCapture' on 'Element': No active pointer with the given id is found.", 'NotFoundError');
            if (!this.isConnected) throw new global.DOMException("Failed to execute 'setPointerCapture' on 'Element': The element is not connected.", 'InvalidStateError');
            if (!capPressed(id)) return;
            (CAP[id] || (CAP[id] = { cur: null, pending: null })).pending = this;
        });
        cdef('releasePointerCapture', function releasePointerCapture(pointerId) {
            if (!(this instanceof global.Element)) throw new TypeError('Illegal invocation');
            if (arguments.length < 1) throw new TypeError("Failed to execute 'releasePointerCapture' on 'Element': 1 argument required, but only 0 present.");
            var id = Number(pointerId) | 0;
            if (!capActive(id) || Number(pointerId) !== id) throw new global.DOMException("Failed to execute 'releasePointerCapture' on 'Element': No active pointer with the given id is found.", 'NotFoundError');
            var c = CAP[id];
            if (c && c.pending === this) c.pending = null;
        });
        cdef('hasPointerCapture', function hasPointerCapture(pointerId) {
            if (!(this instanceof global.Element)) throw new TypeError('Illegal invocation');
            if (arguments.length < 1) throw new TypeError("Failed to execute 'hasPointerCapture' on 'Element': 1 argument required, but only 0 present.");
            var c = CAP[Number(pointerId) | 0];
            return !!c && c.pending === this;
        });
    }
    var CAPTURED = { pointerdown: 1, pointermove: 1, pointerup: 1, pointercancel: 1, mousedown: 1, mousemove: 1, mouseup: 1 };
    function trusted(target, Ctor, type, init) {
        init.bubbles = init.bubbles !== false;
        init.composed = init.composed !== false;
        if (CAPTURED[type] === 1) {
            var pid_ = init.pointerId || 1;
            if (Ctor === global.PointerEvent) capProcess(pid_, init.clientX, init.clientY);
            target = capTarget(pid_, target);
            if (Ctor === global.PointerEvent && (type === 'pointerup' || type === 'pointercancel')) {
                var r_ = global.__cyberDispatchTrusted(target, new Ctor(type, init));
                /* (implicit release after up or cancel) */
                if (CAP[pid_]) { CAP[pid_].pending = null; capProcess(pid_, init.clientX, init.clientY); }
                return r_;
            }
        }
        return global.__cyberDispatchTrusted(target, new Ctor(type, init));
    }
    function hitAt(x, y) {
        var d = global.document;
        /* (the hit itself, not retargeted: dispatch retargets) */
        return d ? (global.__cyberRawElementFromPoint ? global.__cyberRawElementFromPoint(d, x, y) : d.elementFromPoint(x, y)) || d.documentElement : null;
    }
    function flatParent(n) { return n.assignedSlot || n.parentNode || n.host || null; }
    /* A right-click's link (an <a> or <area> with an href, the hit or around it): its URL to the tab's top page's
     * __cyberTabMenu, for the browser's menu.  A frame's goes to the top one's, which the tab reads. */
    function linkMenu(t) {
        for (var n = t, k = 0; n && k < 1000; n = flatParent(n), k++) {
            if (n.nodeType !== 1 || !/^(a|area)$/.test(n.localName || '') || !n.hasAttribute('href') && !n.hasAttribute('xlink:href')) continue;
            var h = n.href;
            if (h && typeof h === 'object') h = h.animVal;
            if (!h) h = n.getAttribute('href') || n.getAttribute('xlink:href');
            var u;
            try { u = new global.URL(String(h), n.baseURI).href; } catch (e) { return; }
            var top = global;
            try { if (global.top && typeof global.top.__cyberTabMenu === 'function') top = global.top; } catch (e) { }
            if (typeof top.__cyberTabMenu === 'function') top.__cyberTabMenu(u);
            return;
        }
    }
    /* (a disabled form control gets no mouse events, HTML 4.10.18.5) */
    function controlDisabled(el) {
        return /^(button|input|select|textarea|optgroup|option|fieldset)$/.test(el.localName || '') && el.matches(':disabled');
    }
    function mouseInit(x, y, button, related) {
        /* (the modifier keys held down: theirs too) */
        var hk = typeof held === 'object' && held ? held : {};
        return { cancelable: true, clientX: x, clientY: y, screenX: x, screenY: y, button: button,
                 buttons: pointer.buttons, view: global, relatedTarget: related || null,
                 shiftKey: !!hk.Shift, ctrlKey: !!hk.Control, altKey: !!hk.Alt, metaKey: !!hk.Meta };
    }
    function pointerInit(x, y, button, related) {
        var i = mouseInit(x, y, button, related);
        i.pointerId = 1; i.pointerType = 'mouse'; i.isPrimary = true; i.pressure = pointer.buttons ? 0.5 : 0;
        return i;
    }
    /* (in a disabled form control, its shadow tree or children included: no mousedown, mouseup or click) */
    function inDisabledControl(t) {
        for (var e = t, n = 0; e && n < 1000; n++) {
            if (e.nodeType === 1 && controlDisabled(e)) return true;
            e = e.parentNode || (e.host && e.nodeType === 11 ? e.host : null);
        }
        return false;
    }
    function bothEvents(t, x, y, button, ptype, mtype, related) {
        trusted(t, global.PointerEvent, ptype, pointerInit(x, y, button, related));
        if ((mtype === 'mousedown' || mtype === 'mouseup') && inDisabledControl(t)) return true;
        return trusted(t, MouseEvent, mtype, mouseInit(x, y, button, related));
    }
    /* pointerenter/leave, mouseenter/leave: at each element, not bubbling */
    function boundary(el, x, y, ptype, mtype, related) {
        if (el.nodeType !== 1) return;
        var pi = pointerInit(x, y, 0, related), mi = mouseInit(x, y, 0, related);
        pi.bubbles = mi.bubbles = false;
        pi.cancelable = mi.cancelable = false;
        trusted(el, global.PointerEvent, ptype, pi);
        trusted(el, MouseEvent, mtype, mi);
    }
    /* :hover and :active: the element and what it is in */
    function chainState(el, bit, on) {
        /* (:active: the elements it was set on, cleared as they were, though one has left the tree since) */
        if (bit === 2 && !on && el && el.__cyberActiveChain) {
            el.__cyberActiveChain.forEach(function (a) { global.__cyberElState(a, bit, false); });
            try { delete el.__cyberActiveChain; } catch (e) { }
            return;
        }
        var list = [];
        for (var a = el; a; a = flatParent(a)) if (a.nodeType === 1) { global.__cyberElState(a, bit, on); list.push(a); }
        if (bit === 2 && on && el) { try { Object.defineProperty(el, '__cyberActiveChain', { value: list, configurable: true, writable: true }); } catch (e) { } }
    }
    function focusTarget(t, canceled) {
        if (canceled) return;
        for (var a = t; a; a = flatParent(a)) {
            /* (a click focuses tabindex=-1 too: only Tab skips it) */
            if (a.nodeType === 1 && (a.tabIndex >= 0 || a.hasAttribute('tabindex') || a.isContentEditable)) {
                /* (editable content: its editing host is what gets the focus) */
                if (a.isContentEditable && !a.hasAttribute('tabindex')) a = editHostOf(a) || a;
                if (!controlDisabled(a) && typeof a.focus === 'function') a.focus();
                return;
            }
        }
        var ae = global.document && global.document.activeElement;
        if (ae && typeof ae.blur === 'function') ae.blur();
    }
    function editHostOf(n) {
        var host = null;
        for (var a = n; a && a.nodeType === 1; a = a.parentElement) if (a.isContentEditable) host = a; else break;
        return host;
    }
    function caretAtPress(t, x, y) {
        var host = t && t.nodeType === 1 ? editHostOf(t) : null;
        if (!host || !global.document || typeof global.document.caretPositionFromPoint !== 'function') return;
        var cp = null;
        try { cp = global.document.caretPositionFromPoint(x, y); } catch (e) { cp = null; }
        if (!cp || !cp.offsetNode || !host.contains(cp.offsetNode)) return;
        /* (in white space alone, nothing visible there: the focus's own caret placement stands) */
        if (cp.offsetNode.nodeType === 3 && !/[^ \t\n\r]/.test(cp.offsetNode.data)) return;
        var sel = global.getSelection && global.getSelection();
        if (!sel) return;
        try {
            if (held.Shift && sel.rangeCount && typeof sel.extend === 'function') sel.extend(cp.offsetNode, cp.offset);
            else sel.collapse(cp.offsetNode, cp.offset);
        } catch (e) { }
    }
    function commonAncestor(a, b) {
        for (var x = a; x; x = flatParent(x)) {
            for (var y = b; y; y = flatParent(y)) if (x === y) return x;
        }
        return null;
    }
    /* The wheel's event may be cancelled only when a listener for it isn't
     * passive (or there's a handler). */
    function wheelBlocked(t) { return listenerBlocks(t, ['wheel', 'mousewheel']); }
    function listenerBlocks(t, types) {
        var path = [];
        for (var a = t; a; a = flatParent(a)) path.push(a);
        path.push(global);
        return path.some(function (o) {
            var map = o[LISTENERS];
            return types.some(function (type) {
                if (o['on' + type]) return true;
                return map && map[type] && map[type].some(function (l) { return !l.removed && !l.passive; });
            });
        });
    }
    /* What the wheel moves: on each axis, the nearest box the user can scroll
     * that has room, going out to the viewport (overscroll-behavior stops it). */
    function wheelScroll(t, dx, dy, keyed) {
        /* (the user's scroll snaps as it ends, not step by step) */
        if (global.__cyberSnapHold) global.__cyberSnapHold(1);
        try { return wheelScrollNow(t, dx, dy, keyed); }
        finally { if (global.__cyberSnapHold) global.__cyberSnapHold(-1); }
    }
    /* (the user's scroll: at once, whatever scroll-behavior says, as browsers scroll for a wheel; a page's
     * smooth behavior made each step an animation of its own, behind what the screen showed) */
    function userScroll(el, dx, dy) {
        try { el.scrollBy({ left: dx, top: dy, behavior: 'instant' }); }
        catch (e) { if (el === global) global.scrollBy(dx, dy); else { el.scrollLeft += dx; el.scrollTop += dy; } }
    }
    /* (an element's overflow, as a wheel's scroll chain reads it: kept while nothing in the document changes,
     * not a style query of each ancestor at each step of a scroll, which after a change restyles the page
     * inside the wheel event) */
    var ovCache = { stamp: -1, map: null };
    function overflowOf(el) {
        var st = typeof global.__cyberDomStamp === 'function' ? global.__cyberDomStamp() : NaN;
        if (st !== ovCache.stamp || !ovCache.map) { ovCache.stamp = st; ovCache.map = new Map(); }
        var o = st === st ? ovCache.map.get(el) : undefined;
        if (!o) {
            var cs = global.getComputedStyle(el);
            o = { x: cs.overflowX, y: cs.overflowY, bx: cs.overscrollBehaviorX, by: cs.overscrollBehaviorY };
            if (st === st) ovCache.map.set(el, o);
        }
        return o;
    }
    function wheelScrollNow(t, dx, dy, keyed) {
        var aim = function (el) {
            if (keyed && global.__cyberSnapIntent)
                global.__cyberSnapIntent(el, el.scrollLeft, el.scrollTop, Math.sign(dx), Math.sign(dy));
        };
        for (var a = t; a && (dx || dy); a = flatParent(a)) {
            if (a.nodeType !== 1 || a === a.ownerDocument.documentElement) continue;
            /* (the viewport has a body's overflow when the root has none) */
            if (a === a.ownerDocument.body && overflowOf(a.parentNode).y === 'visible') continue;
            var cs = overflowOf(a), byX = /auto|scroll/.test(cs.x), byY = /auto|scroll/.test(cs.y);
            if (dy && byY) {
                if (dy > 0 ? a.scrollTop < a.scrollHeight - a.clientHeight : a.scrollTop > 0) { aim(a); userScroll(a, 0, dy); dy = 0; }
                else if (/contain|none/.test(cs.by)) dy = 0;
            }
            if (dx && byX) {
                if (dx > 0 ? a.scrollLeft < a.scrollWidth - a.clientWidth : a.scrollLeft > 0) { aim(a); userScroll(a, dx, 0); dx = 0; }
                else if (/contain|none/.test(cs.bx)) dx = 0;
            }
        }
        if (!dx && !dy) return;
        /* (the viewport's overflow, the root's or else the body's: hidden or clip on an axis, the user doesn't scroll it
         *  there, though a script may) */
        var de_ = global.document.documentElement, vo = de_ ? overflowOf(de_) : null;
        if (vo && vo.y === 'visible' && vo.x === 'visible' && global.document.body) vo = overflowOf(global.document.body);
        if (vo && /hidden|clip/.test(vo.x)) dx = 0;
        if (vo && /hidden|clip/.test(vo.y)) dy = 0;
        if (!dx && !dy) return;
        var was = [global.scrollX, global.scrollY];
        if (global.document.documentElement) aim(global.document.documentElement);
        userScroll(global, dx, dy);
        /* (nothing left to scroll here: the frame's container) */
        if (global.scrollX === was[0] && global.scrollY === was[1] && global.frameElement) {
            var outer = global.parent && global.parent.__cyberInput;
            if (outer) outer.chain(global.frameElement, dx, dy);
        }
    }
    /* (HTML: "scroll to the fragment") */
    function scrollToFragment(view, hash) {
        var name = String(hash || '').slice(1), d = view.document, el = null;
        try { name = decodeURIComponent(name); } catch (e) { /* (as it is) */ }
        if (name) {
            el = d.getElementById(name);
            if (!el) {
                var named = d.getElementsByName ? d.getElementsByName(name) : [];
                for (var i = 0; i < named.length && !el; i++) if (named[i].localName === 'a') el = named[i];
            }
        }
        if (el) {
            /* (its scroll-snap-align, where it has one: how it is aligned) */
            var blk = 'start', inl = 'nearest';
            try {
                var sa = String(view.getComputedStyle(el).scrollSnapAlign || '').trim().split(/\s+/);
                if (/^(start|end|center)$/.test(sa[0])) blk = sa[0];
                var si = sa.length > 1 ? sa[1] : sa[0];
                if (/^(start|end|center)$/.test(si)) inl = si;
            } catch (e) { /* (as start) */ }
            el.scrollIntoView({ block: blk, inline: inl });
        }
        else if (!name || name.toLowerCase() === 'top') view.scrollTo(0, 0);
    }
    var KEYS = { '\uE003': 'Backspace', '\uE004': 'Tab', '\uE006': 'Enter', '\uE007': 'Enter', '\uE008': 'Shift', '\uE009': 'Control',
                 '\uE00A': 'Alt', '\uE00C': 'Escape', '\uE00D': ' ', '\uE00E': 'PageUp', '\uE00F': 'PageDown', '\uE010': 'End',
                 '\uE011': 'Home', '\uE012': 'ArrowLeft', '\uE013': 'ArrowUp', '\uE014': 'ArrowRight', '\uE015': 'ArrowDown',
                 '\uE017': 'Delete', '\uE03D': 'Meta' };
    function keyOf(k) { return KEYS[k] || k; }
    /* (the modifier keys held down) */
    var held = { Shift: false, Control: false, Alt: false, Meta: false };
    /* Tab: the next element in the sequential focus order (positive tabindex
     * first, then tree order), round to the first; Shift+Tab the one before.
     * A focusgroup's items, a run of them in that order, are one stop: the one
     * focused last there (unless it has no memory), else its focusgroupstart one, else its first. */
    var FG_MEM = new WeakMap();
    /* (HTML "flattened tabindex-ordered focus navigation scope": each scope (the document, a shadow root, a slot) its
     * positive tabindex elements first, then its 0 ones, in tree order; a scope owner (a shadow host, a slot) has its
     * scope's elements where it is, itself before them when it is a stop (a host delegating focus is not)) */
    /* (a reading flow container's children in its reading order, CSS Display 4 reading-flow: by reading-order, then by
     * the visual rows or columns, or the order property, or the tree; null for one that is none) */
    function readingFlowOrder(e) {
        var cs;
        try { cs = global.getComputedStyle(e); } catch (x) { return null; }
        var rf = cs && cs.readingFlow;
        if (!rf || rf === 'normal') return null;
        var disp = String(cs.display || '');
        var flex = /flex/.test(disp), grid = /grid/.test(disp);
        if (rf !== 'source-order' && !((flex && /^flex-/.test(rf)) || (grid && /^grid-/.test(rf)))) return null;
        var kids = Array.prototype.slice.call(e.children);
        var items = kids.map(function (k, i) {
            var kc = null;
            try { kc = global.getComputedStyle(k); } catch (x) { }
            var r = k.getBoundingClientRect();
            return { el: k, i: i, ro: kc ? parseInt(kc.readingOrder, 10) || 0 : 0, ord: kc ? parseInt(kc.order, 10) || 0 : 0, r: r,
                     out: kc && (kc.position === 'absolute' || kc.position === 'fixed') };
        });
        var rtl = cs.direction === 'rtl', rev = /reverse/.test(String(cs.flexDirection || '')) || /wrap-reverse/.test(String(cs.flexWrap || ''));
        var key = function (a, b) {
            if (a.ro !== b.ro) return a.ro - b.ro;
            if (rf === 'source-order') return a.i - b.i;
            if (rf === 'grid-order') return a.ord - b.ord || a.i - b.i;
            if (rf === 'flex-flow') { var c = a.ord - b.ord || a.i - b.i; return rev ? -c : c; }
            if (rf === 'grid-columns') return (rtl ? b.r.left - a.r.left : a.r.left - b.r.left) || a.r.top - b.r.top || a.i - b.i;
            /* (flex-visual, grid-rows: rows top to bottom, each in the inline direction) */
            return a.r.top - b.r.top || (rtl ? b.r.left - a.r.left : a.r.left - b.r.left) || a.i - b.i;
        };
        /* (out-of-flow ones: at the end, in tree order unless reading-order says) */
        var inflow = items.filter(function (x) { return !x.out; }).sort(key), oof = items.filter(function (x) { return x.out; }).sort(function (a, b) { return a.ro - b.ro || a.i - b.i; });
        return inflow.concat(oof).map(function (x) { return x.el; });
    }
    function seqOrder(d) {
        var ok = function (e) { return typeof e.tabIndex === 'number' && e.tabIndex >= 0 && !controlDisabled(e) && e.getClientRects().length > 0; };
        var rootOf = function (e) { var sr = e.__shadowRoot; return sr && sr.nodeType === 11 ? sr : null; };
        var scope = function (nodes, depth) {
            var items = [];
            var visit = function (list) {
                for (var i = 0; i < list.length; i++) {
                    var e = list[i];
                    if (!e || e.nodeType !== 1) continue;
                    var sr = rootOf(e), isSlot = e.localName === 'slot' && !sr && e.getRootNode && e.getRootNode() !== d;
                    if ((sr || isSlot) && depth < 64) {
                        var ti = e.hasAttribute('tabindex') ? e.tabIndex : 0;
                        var sub;
                        if (sr) sub = Array.prototype.slice.call(sr.childNodes);
                        else { var asg = e.assignedNodes ? e.assignedNodes() : []; sub = asg.length ? asg : Array.prototype.slice.call(e.childNodes); }
                        items.push({ el: e, ti: ti, self: sr ? ok(e) && !sr.delegatesFocus : ok(e), sub: sub });
                    } else {
                        if (ok(e)) items.push({ el: e, ti: e.tabIndex, self: true });
                        visit(readingFlowOrder(e) || e.childNodes);
                    }
                }
            };
            visit(nodes);
            var pos = items.filter(function (x) { return x.ti > 0; }).sort(function (a, b) { return a.ti - b.ti; });
            var out = [];
            pos.concat(items.filter(function (x) { return x.ti === 0; })).forEach(function (x) {
                if (x.self) out.push(x.el);
                if (x.sub) out.push.apply(out, scope(x.sub, depth + 1));
            });
            return out;
        };
        return scope(Array.prototype.slice.call(d.childNodes), 0);
    }
    function focusNext(back) {
        var d = global.document, list = seqOrder(d);
        if (!list.length) return;
        /* (the stops: each a run of one focusgroup's items, or an element alone; a native directional input handler, or what is in the top layer, alone) */
        var stops = [], cur = d.activeElement;
        /* (the focused element itself, inside shadow trees: its host is the document's activeElement) */
        for (var dg = 0; cur && dg < 64; dg++) { var csr = cur.__shadowRoot; if (!csr || !csr.activeElement || csr.activeElement === cur) break; cur = csr.activeElement; }
        for (var j = 0; j < list.length; j++) {
            var el = list[j], tk = fgTokens(el), owner = tk && tk[0] === 'none' ? null : fgScope(el);
            if (owner && (fgDirectional(el) || fgInTopLayer(el, owner))) owner = null;
            var last = stops[stops.length - 1];
            if (owner && last && last.owner === owner) last.items.push(el);
            else stops.push({ owner: owner, items: [el] });
        }
        var at = -1;
        for (var q = 0; q < stops.length && at < 0; q++) if (stops[q].items.indexOf(cur) >= 0) at = q;
        var n = stops.length, to;
        if (at < 0 && cur && cur !== d.body && cur.compareDocumentPosition) {
            /* (focused but not a stop (tabindex -1): the next stop after it in the tree, or the one before; not its own focusgroup's) */
            var curOwner = fgScope(cur);
            to = -1;
            if (!back) { for (var q2 = 0; q2 < n && to < 0; q2++) if ((cur.compareDocumentPosition(stops[q2].items[0]) & 4) && !(curOwner && stops[q2].owner === curOwner)) to = q2; }
            else { for (var q3 = n - 1; q3 >= 0 && to < 0; q3--) if ((cur.compareDocumentPosition(stops[q3].items[0]) & 2) && !(curOwner && stops[q3].owner === curOwner)) to = q3; }
            if (to < 0) to = back ? n - 1 : 0;
        } else to = at < 0 ? (back ? n - 1 : 0) : (at + (back ? -1 : 1) + n) % n;
        var st = stops[to], pick = st.items[0];
        if (st.owner) {
            var otk = fgTokens(st.owner) || [], mem = otk.indexOf('nomemory') < 0 ? FG_MEM.get(st.owner) : null;
            var start = null;
            for (var r = 0; r < st.items.length && !start; r++) if (st.items[r].hasAttribute('focusgroupstart')) start = st.items[r];
            pick = mem && st.items.indexOf(mem) >= 0 ? mem : start || st.items[0];
        }
        pick.focus();
    }
    /* (an element that takes the arrow keys itself: a text field, a select, an editing host, media with controls) */
    function fgDirectional(e) {
        var ln = e.localName;
        if (ln === 'textarea' || ln === 'select') return true;
        if (ln === 'input') return !/^(button|submit|reset|image|checkbox|radio|color|file|hidden)$/.test(String(e.getAttribute('type') || 'text').toLowerCase());
        if ((ln === 'video' || ln === 'audio') && e.hasAttribute('controls')) return true;
        return !!e.isContentEditable;
    }
    /* (inside a showing popover or modal dialog that is inside the focusgroup: not its item) */
    function fgInTopLayer(e, owner) {
        for (var p = e; p && p !== owner; p = flatParent(p)) {
            if (p.nodeType !== 1) continue;
            try { if (p.matches(':popover-open') || p.matches(':modal')) return true; } catch (x) { }
        }
        return false;
    }
    /* (a focusgroup's item focused: what it remembers) */
    if (global.document && global.document.addEventListener) global.document.addEventListener('focusin', function (ev) {
        var t = ev.target;
        if (!t || t.nodeType !== 1) return;
        var tk = fgTokens(t);
        if (tk && tk[0] === 'none') return;
        var o = fgScope(t);
        if (o) FG_MEM.set(o, t);
    }, true);
    /* ---- scoped focusgroup (Open UI): arrow keys, Home and End move focus among a focusgroup's items ---- */
    /* (its tokens, when the first names a behavior: else no focusgroup at all) */
    var FG_BEHAVIORS = { toolbar: 1, tablist: 1, radiogroup: 1, listbox: 1, menu: 1, menubar: 1, grid: 1, feed: 1, none: 1 };
    function fgTokens(e) {
        var v = e.getAttribute && e.getAttribute('focusgroup');
        if (v === null || v === undefined) return null;
        var t = String(v).toLowerCase().trim().split(/\s+/).filter(Boolean);
        /* (the first behavior token, wherever it is: first in the list handed back) */
        for (var i = 0; i < t.length; i++) if (FG_BEHAVIORS[t[i]]) return [t[i]].concat(t.slice(0, i), t.slice(i + 1));
        return null;
    }
    /* (the focusgroup an element is an item of: its nearest ancestor with the attribute, unless that opts out) */
    function fgScope(e) {
        for (var p = e && flatParent(e); p && p.nodeType === 1; p = flatParent(p)) {
            var t = fgTokens(p);
            if (!t) continue;
            return t[0] === 'none' ? null : p;
        }
        return null;
    }
    function fgFocusable(e) {
        if (e.nodeType !== 1 || typeof e.tabIndex !== 'number') return false;
        if (typeof global.__cyberFocusableArea === 'function') { try { if (!global.__cyberFocusableArea(e)) return false; } catch (x) { return false; } }
        else if (e.tabIndex < 0 && !e.hasAttribute('tabindex')) return false;
        if (controlDisabled(e)) return false;
        return e.getClientRects().length > 0;
    }
    function fgItems(owner) {
        var out = [];
        (function walk(n) {
            for (var c = n.firstChild; c; c = c.nextSibling) {
                if (c.nodeType !== 1) continue;
                var t = fgTokens(c);
                if (fgScope(c) === owner && fgFocusable(c) && !(t && t[0] === 'none') && !fgInTopLayer(c, owner)) out.push(c);
                /* (a nested focusgroup's or an opted-out subtree's elements are not this one's) */
                if (t) continue;
                walk(c);
                if (c.shadowRoot) walk(c.shadowRoot);
            }
        })(owner);
        if (owner.shadowRoot) (function walkS(n) {
            for (var c = n.firstChild; c; c = c.nextSibling) {
                if (c.nodeType !== 1) continue;
                if (fgScope(c) === owner && fgFocusable(c) && out.indexOf(c) < 0) out.push(c);
                if (!fgTokens(c)) walkS(c);
            }
        })(owner.shadowRoot);
        return out;
    }
    /* (a grid focusgroup: a table's (or CSS table's) cells by row and column, spans taken in; past an edge, the wrap or
     * flow its tokens say, each axis apart) */
    function fgGridMap(owner) {
        var rows = [];
        var disp = function (e) { try { return global.getComputedStyle(e).display; } catch (x) { return ''; } };
        if (owner.localName === 'table' && owner.rows) {
            for (var i = 0; i < owner.rows.length; i++) rows.push(Array.prototype.filter.call(owner.rows[i].cells, function () { return true; }));
        } else if (disp(owner) === 'table' || disp(owner) === 'inline-table') {
            (function walk(n) {
                for (var c = n.firstElementChild; c; c = c.nextElementSibling) {
                    var d = disp(c);
                    if (d === 'table-row') rows.push(Array.prototype.filter.call(c.children, function (x) { return disp(x) === 'table-cell'; }));
                    else if (/^table-(row|header|footer)-group$/.test(d)) walk(c);
                }
            })(owner);
        } else return null;
        var grid = [], pos = new Map();
        for (var r = 0; r < rows.length; r++) {
            grid[r] = grid[r] || [];
            var col = 0;
            for (var k = 0; k < rows[r].length; k++) {
                var cell = rows[r][k];
                while (grid[r][col]) col++;
                var cs = Math.max(1, parseInt(cell.getAttribute && cell.getAttribute('colspan'), 10) || 1);
                var rs = Math.max(1, parseInt(cell.getAttribute && cell.getAttribute('rowspan'), 10) || 1);
                rs = Math.min(rs, rows.length - r);
                for (var a = 0; a < rs; a++) { grid[r + a] = grid[r + a] || []; for (var b = 0; b < cs; b++) grid[r + a][col + b] = cell; }
                pos.set(cell, { r: r, c: col, rs: rs, cs: cs });
                col += cs;
            }
        }
        var cols = 0;
        for (var g = 0; g < grid.length; g++) cols = Math.max(cols, grid[g].length);
        return { grid: grid, pos: pos, rows: grid.length, cols: cols };
    }
    function fgGridMove(key, el, owner, tk) {
        if (!/^Arrow/.test(key)) return false;
        var m = fgGridMap(owner);
        if (!m) return false;
        var cell = el;
        while (cell && !m.pos.has(cell) && cell !== owner) cell = flatParent(cell);
        if (!cell || !m.pos.has(cell)) return false;
        var p = m.pos.get(cell);
        var has = function (t) { return tk.indexOf(t) >= 0; };
        var rowWrap = has('wrap') || has('rowwrap'), colWrap = has('wrap') || has('colwrap');
        var rowFlow = has('flow') || has('rowflow'), colFlow = has('flow') || has('colflow');
        /* (conflicts: wrap and flow on one axis, or nowrap with either: a hard edge) */
        if (rowWrap && rowFlow) rowWrap = rowFlow = false;
        if (colWrap && colFlow) colWrap = colFlow = false;
        if (has('nowrap')) { rowWrap = colWrap = rowFlow = colFlow = false; }
        if (has('noflow')) { rowFlow = colFlow = false; }
        var horiz = key === 'ArrowRight' || key === 'ArrowLeft', dir = key === 'ArrowRight' || key === 'ArrowDown' ? 1 : -1;
        var rtl = false;
        try { rtl = global.getComputedStyle(owner).direction === 'rtl'; } catch (x) { }
        if (horiz && rtl) dir = -dir;
        var r = p.r, c = p.c;
        if (horiz) c = dir > 0 ? p.c + p.cs : p.c - 1; else r = dir > 0 ? p.r + p.rs : p.r - 1;
        for (var guard = 0; guard < (m.rows + 1) * (m.cols + 1) * 2; guard++) {
            if (horiz && (c < 0 || c >= m.cols)) {
                if (rowFlow) { r = (r + dir + m.rows) % m.rows; c = dir > 0 ? 0 : m.cols - 1; }
                else if (rowWrap) c = dir > 0 ? 0 : m.cols - 1;
                else return true;
            }
            if (!horiz && (r < 0 || r >= m.rows)) {
                if (colFlow) { c = (c + dir + m.cols) % m.cols; r = dir > 0 ? 0 : m.rows - 1; }
                else if (colWrap) r = dir > 0 ? 0 : m.rows - 1;
                else return true;
            }
            var x = m.grid[r] && m.grid[r][c];
            if (x === cell && guard > 0 && !rowFlow && !colFlow) return true;
            if (x && x !== cell && fgFocusable(x)) { global.__cyberLastInput = 'key'; x.focus(); return true; }
            if (horiz) c += dir; else r += dir;
        }
        return true;
    }
    function focusgroupMove(key, el) {
        if (!el || el.nodeType !== 1) return false;
        var own = fgTokens(el);
        if (own && own[0] === 'none') return false;
        /* (it takes the arrows itself) */
        if (fgDirectional(el) && /^(Arrow|Home|End)/.test(key)) return false;
        var owner = fgScope(el);
        if (!owner) return false;
        var tk = fgTokens(owner) || [];
        /* (a grid's own two-dimensional navigation) */
        if (tk[0] === 'grid') return fgGridMove(key, el, owner, tk);
        var inl = tk.indexOf('inline') >= 0, blk = tk.indexOf('block') >= 0;
        if (!inl && !blk) inl = blk = true;
        var wrap = tk.indexOf('wrap') >= 0 && tk.indexOf('nowrap') < 0;
        /* (a feed: the block axis, hard edges) */
        if (tk[0] === 'feed') { inl = false; blk = true; wrap = false; }
        /* (a behavior's defaults: its axis, and wrapping, unless the tokens say otherwise) */
        var DEF = { tablist: ['i', 1], menubar: ['i', 1], menu: ['b', 1], radiogroup: ['ib', 1], listbox: ['b', 0] }[tk[0]];
        if (DEF) {
            if (tk.indexOf('inline') < 0 && tk.indexOf('block') < 0) { inl = DEF[0].indexOf('i') >= 0; blk = DEF[0].indexOf('b') >= 0; }
            if (DEF[1] && tk.indexOf('nowrap') < 0) wrap = true;
        }
        /* (tabindex -1 items: not moved to, only from) */
        var items = fgItems(owner).filter(function (x) { return x === el || x.tabIndex >= 0; }), at = items.indexOf(el);
        if (at < 0) return false;
        var rtl = false;
        try { rtl = global.getComputedStyle(owner).direction === 'rtl'; } catch (x) { }
        var to = -2;
        if (key === 'Home') to = 0;
        else if (key === 'End') to = items.length - 1;
        else {
            var step = 0;
            if (key === 'ArrowRight' && inl) step = rtl ? -1 : 1;
            else if (key === 'ArrowLeft' && inl) step = rtl ? 1 : -1;
            else if (key === 'ArrowDown' && blk) step = 1;
            else if (key === 'ArrowUp' && blk) step = -1;
            if (!step) return /^Arrow/.test(key) && false;
            to = at + step;
            if (to < 0 || to >= items.length) to = wrap ? (to + items.length) % items.length : -2;
        }
        if (to >= 0 && to < items.length && items[to] !== el) { global.__cyberLastInput = 'key'; items[to].focus(); }
        return true;
    }
    /* A control text is typed into: a textarea, or an input of a type that takes text. */
    function textEntry(el) {
        if (el.disabled || el.readOnly) return false;
        if (el.localName === 'textarea') return true;
        if (el.localName !== 'input') return false;
        return /^(text|search|email|url|tel|password|number)$/.test(String(el.type || 'text').toLowerCase());
    }
    /* (where its caret or selection is: an email or number input has none it
     * says, so its end) */
    function textRange(el) {
        var v = el.value, s = null, e = null;
        try { s = el.selectionStart; e = el.selectionEnd; } catch (x) { }
        if (typeof s !== 'number' || typeof e !== 'number') s = e = v.length;
        if (s > e) { var t_ = s; s = e; e = t_; }
        return [Math.max(0, Math.min(s, v.length)), Math.max(0, Math.min(e, v.length))];
    }
    function isLow(v, i) { var c = v.charCodeAt(i); return c >= 0xDC00 && c <= 0xDFFF; }
    /* A key in a text control: a character typed (or a space, or a textarea's
     * Enter) in place of the selection or at the caret, Backspace and Delete
     * (with Control a word), Home and End.  Whether it was one. */
    function textKey(key, el) {
        var v = el.value, r = textRange(el), s = r[0], e = r[1], data = null, type;
        var area = el.localName === 'textarea';
        /* (Control+A: all of it selected; another Control+letter types nothing) */
        if (held.Control && !held.Alt && key.length === 1) {
            if (key === 'a' || key === 'A') { try { el.setSelectionRange(0, v.length, 'none'); } catch (x) { } return true; }
            return false;
        }
        /* (the arrows move the caret -- with Control a word, with Shift the selection's moving end; Shift+Home
         * and Shift+End select to the line's start and end) */
        if (key === 'ArrowLeft' || key === 'ArrowRight' || ((key === 'Home' || key === 'End') && held.Shift)) {
            var dir0 = 'none';
            try { dir0 = el.selectionDirection; } catch (x) { }
            var anchor = dir0 === 'backward' ? e : s, focus = dir0 === 'backward' ? s : e, left = key === 'ArrowLeft';
            if (key === 'Home') focus = area ? v.lastIndexOf('\n', focus - 1) + 1 : 0;
            else if (key === 'End') { var nl_ = area ? v.indexOf('\n', focus) : -1; focus = nl_ < 0 ? v.length : nl_; }
            else if (!held.Shift && s !== e) { var c_ = left ? s : e; try { el.setSelectionRange(c_, c_); } catch (x) { } return true; }
            else if (held.Control) {
                if (left) { while (focus > 0 && /\s/.test(v[focus - 1])) focus--; while (focus > 0 && !/\s/.test(v[focus - 1])) focus--; }
                else { while (focus < v.length && /\s/.test(v[focus])) focus++; while (focus < v.length && !/\s/.test(v[focus])) focus++; }
            } else if (left) focus = focus > 1 && isLow(v, focus - 1) ? focus - 2 : Math.max(0, focus - 1);
            else focus = focus + 1 < v.length && isLow(v, focus + 1) ? focus + 2 : Math.min(v.length, focus + 1);
            if (!held.Shift) anchor = focus;
            try {
                if (focus < anchor) el.setSelectionRange(focus, anchor, 'backward');
                else el.setSelectionRange(anchor, focus, anchor === focus ? 'none' : 'forward');
            } catch (x) { }
            return true;
        }
        if (key === 'Enter' && area) { data = '\n'; type = 'insertLineBreak'; }
        else if (key.length === 1 || (key.length === 2 && isLow(key, 1))) { data = key; type = 'insertText'; }
        else if (key === 'Backspace' || key === 'Delete') {
            var back = key === 'Backspace';
            type = back ? 'deleteContentBackward' : 'deleteContentForward';
            if (s === e) {
                if (held.Control) {
                    type = back ? 'deleteWordBackward' : 'deleteWordForward';
                    if (back) { while (s > 0 && /\s/.test(v[s - 1])) s--; while (s > 0 && !/\s/.test(v[s - 1])) s--; }
                    else { while (e < v.length && /\s/.test(v[e])) e++; while (e < v.length && !/\s/.test(v[e])) e++; }
                } else if (back) s = s > 1 && isLow(v, s - 1) ? s - 2 : s - 1;
                else e = e + 1 < v.length && isLow(v, e + 1) ? e + 2 : e + 1;
                if (s < 0 || e > v.length || s === e) return true;
            }
        } else if (key === 'Home' || key === 'End') {
            /* (a textarea's: of the line the caret is on) */
            var nl = key === 'Home' ? (area ? v.lastIndexOf('\n', s - 1) + 1 : 0) : (area ? v.indexOf('\n', e) : -1);
            var at = key === 'Home' ? nl : nl < 0 ? v.length : nl;
            try { el.setSelectionRange(at, at); } catch (x) { }
            return true;
        } else return false;
        /* (no more than maxlength: what does not fit is not typed) */
        if (data !== null) {
            var ml = el.maxLength;
            if (typeof ml === 'number' && ml >= 0 && v.length - (e - s) + data.length > ml) return true;
        }
        /* (beforeinput first, which can stop it; then the edit and input; change when it loses focus) */
        if (!trusted(el, global.InputEvent || Event, 'beforeinput', { cancelable: true, data: data, inputType: type })) return true;
        /* (the legacy textInput, between beforeinput and the edit, UI Events 'textInput' draft) */
        if (data !== null && global.TextEvent && !trusted(el, global.TextEvent, 'textInput', { bubbles: true, cancelable: true, view: global, data: data })) return true;
        /* (a listener may have changed it: the edit is of what is there now) */
        if (el.value !== v) {
            v = el.value;
            r = textRange(el);
            if (data !== null) { s = r[0]; e = r[1]; }
            else { s = Math.min(s, v.length); e = Math.min(e, v.length); }
        }
        var caret = s + (data ? data.length : 0);
        el.value = v.slice(0, s) + (data || '') + v.slice(e);
        try { el.setSelectionRange(caret, caret); } catch (x) { }
        trusted(el, global.InputEvent || Event, 'input', { cancelable: false, data: data, inputType: type });
        if (!el.__cyberTypedChange) {
            Object.defineProperty(el, '__cyberTypedChange', { value: true, configurable: true, writable: true });
            var onBlur = function () {
                el.removeEventListener('blur', onBlur, true);
                el.__cyberTypedChange = false;
                trusted(el, Event, 'change', { cancelable: false, composed: false });
            };
            el.addEventListener('blur', onBlur, true);
        }
        return true;
    }
    function keyDefault(key, el) {
        var d = global.document, h = global.innerHeight, dx = 0, dy = 0;
        /* (in editable content: the edit the key makes there, editing.js) */
        if (!held.Meta && (!held.Control || key === 'Backspace' || key === 'Delete') && typeof global.__cyberEditKey === 'function'
            && global.__cyberEditKey(key, !!held.Shift, el, !!held.Control)) return;
        /* (in a focusgroup: its navigation, not scrolling) */
        if (/^(Arrow(Up|Down|Left|Right)|Home|End)$/.test(key) && focusgroupMove(key, el)) return;
        /* (in a text control: the edit at its caret, or of its selection) */
        if (el && textEntry(el) && textKey(key, el)) return;
        switch (key) {
        case 'Tab': global.__cyberLastInput = 'key'; focusNext(held.Shift); return;
        case 'ArrowDown': dy = 40; break;
        case 'ArrowUp': dy = -40; break;
        case 'ArrowRight': dx = 40; break;
        case 'ArrowLeft': dx = -40; break;
        case 'PageDown': case ' ': dy = h * 0.9; break;
        case 'PageUp': dy = -h * 0.9; break;
        case 'End': dy = 1e8; break;
        case 'Home': dy = -1e8; break;
        default:
            return;
        }
        if (el && /^(input|textarea)$/.test(el.localName)) {
            /* (the caret moves, and the text scrolls to keep it in view; its
             * place is estimated: controls aren't laid out by character here) */
            if (!dx || typeof el.selectionEnd !== 'number') return;
            var caret = Math.max(0, Math.min(el.value.length, el.selectionEnd + (dx > 0 ? 1 : -1)));
            el.setSelectionRange(caret, caret);
            var cx = caret * (parseFloat(global.getComputedStyle(el).fontSize) || 13) * 0.5;
            if (cx > el.scrollLeft + el.clientWidth) el.scrollLeft = cx - el.clientWidth;
            else if (cx < el.scrollLeft) el.scrollLeft = cx;
            return;
        }
        /* (nothing focused: what was last clicked is where the keys go) */
        var from = el && el !== d.body ? el : pointer.lastDown && pointer.lastDown.isConnected ? pointer.lastDown : el;
        /* (the browser scrolling the viewport for this key itself, smoothly: the tab process, __cyberKeyScrollsViewport) */
        if (global.__cyberKeyNoScroll && !dx && keyScrollsViewport(from)) return;
        /* (Home and End go to their ends) */
        wheelScroll(from || d.documentElement, dx, dy, Math.abs(dy) < 1e8);
    }
    /* (whether a vertical scrolling key from there scrolls the viewport: no scroller on the way that could take it) */
    function keyScrollsViewport(from) {
        var d = global.document;
        if (!d) return false;
        /* (its overflow first, a style: the scroll extent only of a box that can scroll -- asked with every frame
         * (tab_main.c, every 300 ms), each ancestor's extent laid the page out during YouTube's video switches) */
        for (var e = from; e && e.nodeType === 1 && e !== d.body && e !== d.documentElement; e = flatParent(e)) {
            var oy = '';
            try {
                var fy = typeof global.__cyberOverflowY === 'function' ? global.__cyberOverflowY(e) : null;
                if (global.__cyberOvyVerify && fy !== null && fy !== global.getComputedStyle(e).overflowY) console.error('[ovy-verify] ' + e.localName + '.' + e.className + ' fast ' + fy + ' slow ' + global.getComputedStyle(e).overflowY);
                oy = fy !== null ? fy : global.getComputedStyle(e).overflowY;
            } catch (x) { }
            if (oy !== 'auto' && oy !== 'scroll') continue;
            if (e.scrollHeight > e.clientHeight + 1) return false;
        }
        return true;
    }
    Object.defineProperty(global, '__cyberKeyScrollsViewport', { configurable: true, value: function () {
        var d = global.document;
        if (!d || d.designMode === 'on') return false;
        var el = d.activeElement;
        if (el && el !== d.body && el !== d.documentElement &&
            (el.isContentEditable || /^(input|textarea|select)$/.test(el.localName) || el.localName === 'iframe')) return false;
        var from = el && el !== d.body ? el : pointer.lastDown && pointer.lastDown.isConnected ? pointer.lastDown : el;
        return keyScrollsViewport(from);
    } });
    /* ---- drag and drop (HTML 6.11.5), from a press on something draggable and a move away ---- */
    var HTMLNS_D = 'http://www.w3.org/1999/xhtml';
    function dragSource(t) {
        for (var e = t; e && e.nodeType === 1; e = flatParent(e)) {
            /* (a press in text to edit or a list to pick from: that, not a drag) */
            if (e.isContentEditable) return null;
            if (e.namespaceURI === HTMLNS_D && (/^(textarea|select)$/.test(e.localName) ||
                (e.localName === 'input' && !/^(button|submit|reset|image|checkbox|radio|color|file|range|hidden)$/.test(String(e.type || ''))))) return null;
            var d = e.getAttribute('draggable');
            if (d !== null && /^true$/i.test(d)) return e;
            if (d !== null && /^false$/i.test(d)) return null;
            if (e.namespaceURI !== HTMLNS_D) continue;
            if (/^(input|button)$/.test(e.localName)) return null;
            if (e.localName === 'img' && e.hasAttribute('src')) return e;
            if ((e.localName === 'a' || e.localName === 'area') && e.hasAttribute('href')) return e;
        }
        return null;
    }
    function dropEffectFor(eff, src) {
        switch (eff) {
        case 'none': return 'none';
        case 'copy': case 'copyLink': case 'copyMove': case 'all': return 'copy';
        case 'link': case 'linkMove': return 'link';
        case 'move': return 'move';
        default: return src && src.localName === 'a' && src.hasAttribute('href') ? 'link' : 'copy';
        }
    }
    function dropAllowed(op, eff) {
        if (op === 'none') return false;
        if (eff === 'uninitialized' || eff === 'all') return true;
        return eff.toLowerCase().indexOf(op) >= 0;
    }
    function isTextTarget(el) {
        if (!el || el.nodeType !== 1) return false;
        if (el.isContentEditable) return true;
        if (el.localName === 'textarea') return !el.disabled && !el.readOnly;
        return el.localName === 'input' && /^(text|search|url|tel|email|password|)$/.test(String(el.type || '')) && !el.disabled && !el.readOnly;
    }
    function dragEv(D, el, type, x, y, cancelable, related) {
        var i = mouseInit(x, y, 0, related);
        i.cancelable = cancelable;
        i.dataTransfer = D.dt;
        return trusted(el, global.DragEvent || MouseEvent, type, i);
    }
    function dragStart(F, x, y) {
        if (typeof global.__cyberDragData !== 'function' || !F.el.isConnected) return false;
        var made = global.__cyberDragData(), D = { src: F.el, dt: made[0], st: made[1], target: null, immediate: null, op: 'none' };
        var s = D.src;
        try {
            if (s.localName === 'a' || s.localName === 'area') { D.st.items.push({ type: 'text/uri-list', data: s.href }); D.st.items.push({ type: 'text/plain', data: s.href }); }
            else if (s.localName === 'img') D.st.items.push({ type: 'text/uri-list', data: s.currentSrc || s.src });
        } catch (e) { }
        D.st.dropEffect = 'none';
        var ok = dragEv(D, s, 'dragstart', F.x, F.y, true);
        if (!ok) return false;
        pointer.drag = D;
        if (pointer.active) { chainState(pointer.active, 2, false); pointer.active = null; hoverResync(); }
        if (global.__cyberLqHeld) global.__cyberLqHeld(false);
        return true;
    }
    function dragMove(x, y) {
        var D = pointer.drag, d = global.document;
        D.st.mode = 'protected';
        D.st.dropEffect = 'none';
        if (!dragEv(D, D.src, 'drag', x, y, true)) { D.cancelled = true; return; }
        var t = hitAt(x, y);
        if (t && t !== D.immediate) {
            D.immediate = t;
            D.st.dropEffect = dropEffectFor(D.st.effectAllowed, D.src);
            /* (the element under the pointer is the target, as engines have it, whether or not its dragenter was canceled) */
            dragEv(D, t, 'dragenter', x, y, true, D.target);
            var next = t;
            if (D.target && D.target !== next && D.target.isConnected) { D.st.dropEffect = 'none'; dragEv(D, D.target, 'dragleave', x, y, false, next); }
            D.target = next;
        }
        if (D.target) {
            D.st.dropEffect = dropEffectFor(D.st.effectAllowed, D.src);
            var over = dragEv(D, D.target, 'dragover', x, y, true);
            if (!over) D.op = dropAllowed(D.st.dropEffect, D.st.effectAllowed) ? D.st.dropEffect : 'none';
            else D.op = isTextTarget(D.target) && dropAllowed('copy', D.st.effectAllowed) ? 'copy' : 'none';
        }
    }
    function dragEnd(x, y) {
        var D = pointer.drag;
        pointer.drag = null;
        if (D.cancelled) D.op = 'none';
        if (!D.target || D.op === 'none') {
            if (D.target && D.target.isConnected) { D.st.mode = 'protected'; D.st.dropEffect = 'none'; dragEv(D, D.target, 'dragleave', x, y, false); }
            D.op = 'none';
        } else {
            D.st.mode = 'ro';
            D.st.dropEffect = D.op;
            var notCanceled = dragEv(D, D.target, 'drop', x, y, true);
            if (notCanceled) {
                /* (a text control or editing host: the text goes in) */
                if (isTextTarget(D.target) && (D.target.localName === 'input' || D.target.localName === 'textarea')) {
                    var txt = D.dt.getData('text/plain');
                    if (txt) { D.target.value += txt; trusted(D.target, global.InputEvent || Event, 'input', { cancelable: false, data: txt, inputType: 'insertFromDrop' }); }
                }   /* (else the operation stands, as engines report it at dragend) */
            } else D.op = D.st.dropEffect;
        }
        D.st.mode = 'protected';
        D.st.dropEffect = D.op;
        if (D.src.isConnected) dragEv(D, D.src, 'dragend', x, y, false);
        D.st.mode = 'gone';
    }
    /* (the pointer now over t: the boundary events, out of what it was over and into t; a press or release where the
     * element under it changed (its last one removed) has them first too, as browsers fire them) */
    /* (:hover from was's chain to t's.  The main button held: only elements in the :active chain gain or lose it,
     * as Chromium has it (Document::UpdateHoverActiveState); the others keep theirs till the release
     * (hoverResync).  A YouTube scrub flipped the scrubber's and the progress bar's :hover at every move,
     * the scrubber one step behind the pointer, each a full restyle) */
    function hoverTo(was, t) {
        var ac = pointer.active && pointer.active.__cyberActiveChain;
        if (!ac) { chainState(was, 1, false); chainState(t, 1, true); return; }
        var a;
        for (a = was; a; a = flatParent(a)) {
            if (a.nodeType !== 1) continue;
            if (ac.indexOf(a) >= 0) global.__cyberElState(a, 1, false);
            else { if (!pointer.hoverHeld) pointer.hoverHeld = []; if (pointer.hoverHeld.indexOf(a) < 0) pointer.hoverHeld.push(a); }
        }
        for (a = t; a; a = flatParent(a)) if (a.nodeType === 1 && ac.indexOf(a) >= 0) global.__cyberElState(a, 1, true);
        pointer.hoverStale = true;
    }
    function hoverResync() {
        if (!pointer.hoverStale) return;
        pointer.hoverStale = false;
        var held = pointer.hoverHeld || [];
        pointer.hoverHeld = null;
        var over = pointer.over, chain = [];
        for (var a = over; a; a = flatParent(a)) if (a.nodeType === 1) chain.push(a);
        held.forEach(function (h) { if (chain.indexOf(h) < 0) global.__cyberElState(h, 1, false); });
        if (over) chainState(over, 1, true);
    }
    function overTo(t, x, y) {
        var was = pointer.over;
        if (was === t) return;
        hoverTo(was, t);
        var common = was && was.isConnected ? commonAncestor(was, t) : null;
        if (was && was.isConnected) {
            bothEvents(was, x, y, 0, 'pointerout', 'mouseout', t);
            for (var l = was; l && l !== common; l = flatParent(l)) boundary(l, x, y, 'pointerleave', 'mouseleave', t);
        }
        pointer.over = t;
        bothEvents(t, x, y, 0, 'pointerover', 'mouseover', was);
        /* (outermost first) */
        var entered = [];
        for (var e = t; e && e !== common; e = flatParent(e)) entered.push(e);
        for (var i = entered.length - 1; i >= 0; i--) boundary(entered[i], x, y, 'pointerenter', 'mouseenter', was);
    }
    Object.defineProperty(global, '__cyberInput', { configurable: true, value: {
        move: function (x, y) {
            /* (a drag going: drag events, no mouse ones) */
            if (pointer.drag) { dragMove(x, y); return; }
            var F = pointer.dragFrom;
            if (F && F.el && (pointer.buttons & 1) && Math.abs(x - F.x) + Math.abs(y - F.y) >= 4) {
                pointer.dragFrom = null;
                if (dragStart(F, x, y)) { dragMove(x, y); return; }
            }
            var t = hitAt(x, y);
            if (!t) return;
            var into = frameInput(t);
            if (into) { into.input.move(x - into.left, y - into.top); return; }
            if (pointer.bar) {
                var pos = pointer.bar.prop === 'scrollTop' ? y : x;
                if (global.__cyberSnapHold) global.__cyberSnapHold(1);
                pointer.bar.el[pointer.bar.prop] += (pos - pointer.bar.last) * pointer.bar.size / pointer.bar.track;
                if (global.__cyberSnapHold) global.__cyberSnapHold(-1);
                pointer.bar.last = pos;
            }
            overTo(t, x, y);
            bothEvents(t, x, y, 0, 'pointermove', 'mousemove');
            /* (where the pointer rests: a frame finding another element under it (the one it was over removed, or one
             * put there) sends the boundary events, UI Events "mouse event order" on layout changes; set up at the
             * first move, the frame step (anim_api.c) calls it) */
            pointer.x = x; pointer.y = y;
            if (!pointer.recheck) {
                pointer.recheck = true;
                Object.defineProperty(global, '__cyberPointerRecheck', { configurable: true, value: function () {
                    if (pointer.drag || pointer.touch || pointer.x === undefined) return;
                    /* (not while a wheel scrolls, nor more than every 50 ms: each a hit test of the whole page,
                     * which browsers too hold back while scrolling and update after) */
                    var now2 = global.performance.now();
                    if (now2 < pointer.wheelUntil || now2 - (pointer.recheckAt || 0) < 50) return;
                    /* (the page's layout current: a hit test costs little, every 50 ms.  Not current: one that lays
                     * the page out again, as while it animates and loads, held back in proportion to its cost, at
                     * most a second -- YouTube's video switch changed the page in every frame, and each recheck
                     * laid it out, ~75 ms of a switch) */
                    var clean2 = global.__cyberLayoutClean && global.__cyberLayoutClean();
                    if (!clean2 && now2 - (pointer.recheckAt || 0) < (pointer.recheckGap || 50)) return;
                    pointer.recheckAt = now2;
                    var t2 = null;
                    try { t2 = hitAt(pointer.x, pointer.y); } catch (e) { return; }
                    var took2 = global.performance.now() - now2;
                    if (!clean2) pointer.recheckGap = Math.min(1000, Math.max(clean2 === undefined ? 50 : 500, took2 * 40));
                    if (t2 && t2 !== pointer.over && !frameInput(t2)) overTo(t2, pointer.x, pointer.y);
                } });
            }
        },
        down: function (x, y, button) {
            var t = hitAt(x, y);
            if (!t) return;
            var into = frameInput(t);
            if (into) { into.input.down(x - into.left, y - into.top, button); return; }
            /* (buttons' bits: 1 the main, 2 the secondary (right), 4 the middle; button 1 is the middle) */
            pointer.buttons |= button === 1 ? 4 : button === 2 ? 2 : 1 << button;
            pointer.pressed = t;
            /* (a press outside the viewport is on nothing of the page's) */
            if (x >= 0 && y >= 0 && x < global.innerWidth && y < global.innerHeight) pointer.lastDown = t;
            if (button === 0) { chainState(t, 2, true); pointer.active = t; if (global.__cyberLqHeld) global.__cyberLqHeld(true); }
            global.__cyberLastInput = 'mouse';
            if (pointer.over && pointer.over !== t && !pointer.over.isConnected) overTo(t, x, y);
            var canceled = !bothEvents(t, x, y, button, 'pointerdown', 'mousedown');
            pointer.dragFrom = button === 0 && !canceled ? { el: dragSource(t), x: x, y: y } : null;
            global.__cyberFocusByMouse = true;
            try { focusTarget(t, canceled); } finally { global.__cyberFocusByMouse = false; }
            /* (in editable content, mousedown's default: its editing host focused, the caret where it was pressed, the
             * selection extended there with Shift, as browsers do for any button) */
            if (!canceled) caretAtPress(t, x, y);
            var bar = button === 0 ? scrollbarAt(t, x, y) : null;
            if (bar) barPress(bar);
        },
        up: function (x, y, button) {
            pointer.dragFrom = null;
            if (pointer.drag && button === 0) {
                dragEnd(x, y);
                pointer.buttons &= ~1;
                pointer.pressed = null;
                return;
            }
            /* (the primary button up: nothing :active any more, wherever it was let go) */
            if (button === 0 && pointer.active) { chainState(pointer.active, 2, false); pointer.active = null; hoverResync(); }
            if (button === 0 && global.__cyberLqHeld) global.__cyberLqHeld(false);
            var t = hitAt(x, y);
            if (!t) return;
            var into = frameInput(t);
            if (into) { into.input.up(x - into.left, y - into.top, button); return; }
            if (pointer.bar) { pointer.bar = null; global.__cyberScrollHold(false); }
            pointer.buttons &= ~(button === 1 ? 4 : button === 2 ? 2 : 1 << button);
            if (pointer.over && pointer.over !== t && !pointer.over.isConnected) overTo(t, x, y);
            bothEvents(t, x, y, button, 'pointerup', 'mouseup');
            /* (the secondary button let go: contextmenu, as Windows browsers send it, after mouseup.  Left alone over a
             * link, the browser's menu for it -- open in a new tab -- the UI's to show: __cyberTabMenu) */
            if (button === 2 && t.isConnected) {
                var ci = mouseInit(x, y, 2);
                ci.pointerId = 1; ci.pointerType = 'mouse'; ci.isPrimary = true;
                if (trusted(t, global.PointerEvent || MouseEvent, 'contextmenu', ci)) linkMenu(t);
            }
            var on = pointer.pressed && commonAncestor(pointer.pressed, t);
            pointer.pressed = null;
            if (on && on.nodeType === 1 && !inDisabledControl(on)) {
                var i = mouseInit(x, y, button);
                i.detail = 1;
                /* (click and auxclick: PointerEvents, UI Events and Pointer Events 4) */
                i.pointerId = 1; i.pointerType = 'mouse'; i.isPrimary = true;
                var clicked = trusted(on, global.PointerEvent || MouseEvent, button === 0 ? 'click' : 'auxclick', i);
                if (clicked && button === 0 && global.__cyberScrollPseudoClick) global.__cyberScrollPseudoClick(x, y);
            }
        },
        /* A finger: a press, then a drag scrolls (the browser takes the
         * pointer from the page: pointercancel), else it's a tap. */
        touchDown: function (x, y) {
            var t = hitAt(x, y);
            if (!t) return;
            var into = frameInput(t);
            pointer.touchFrame = into;
            if (into) { into.input.touchDown(x - into.left, y - into.top); return; }
            var c = pointer.touch = { target: t, x: x, y: y, scrolling: false, canceled: false };
            trusted(t, global.PointerEvent, 'pointerdown', touchInit(x, y, 0));
            c.canceled = !touchEvent(t, 'touchstart', x, y, false);
        },
        touchMove: function (x, y) {
            var into = pointer.touchFrame;
            if (into) { into.input.touchMove(x - into.left, y - into.top); return; }
            var c = pointer.touch;
            if (!c) return;
            var dx = c.x - x, dy = c.y - y;
            c.x = x; c.y = y;
            if (!dx && !dy) return;
            /* (a listener can keep it for the page) */
            if (!touchEvent(c.target, 'touchmove', x, y, false)) c.canceled = true;
            if (!c.scrolling) {
                if (c.canceled || global.getComputedStyle(c.target).touchAction === 'none') {
                    trusted(c.target, global.PointerEvent, 'pointermove', touchInit(x, y, -1));
                    return;
                }
                c.scrolling = true;
                global.__cyberScrollHold(true);
                trusted(c.target, global.PointerEvent, 'pointercancel', touchInit(x, y, 0));
            }
            wheelScroll(c.target, dx, dy);
        },
        touchUp: function (x, y) {
            var into = pointer.touchFrame;
            pointer.touchFrame = null;
            if (into) { into.input.touchUp(x - into.left, y - into.top); return; }
            var c = pointer.touch;
            pointer.touch = null;
            if (!c) return;
            var go = touchEvent(c.target, 'touchend', x, y, true);
            if (c.scrolling) { global.__cyberScrollHold(false); return; }
            trusted(c.target, global.PointerEvent, 'pointerup', touchInit(x, y, 0));
            if (!go || c.canceled) return;
            /* (a tap's compatibility mouse events: the mouse moved over the target (:hover), then pressed and released
             * there, before the click, Touch Events 8 / Pointer Events 11) */
            var tt = c.target;
            if (!controlDisabled(tt)) {
                var was = pointer.over;
                if (was !== tt) {
                    chainState(was, 1, false);
                    chainState(tt, 1, true);
                    var cm = was && was.isConnected ? commonAncestor(was, tt) : null;
                    if (was && was.isConnected) {
                        var oi = mouseInit(x, y, 0); oi.relatedTarget = tt;
                        trusted(was, MouseEvent, 'mouseout', oi);
                        for (var lv = was; lv && lv !== cm; lv = flatParent(lv)) { var li = mouseInit(x, y, 0); li.bubbles = false; li.cancelable = false; li.relatedTarget = tt; trusted(lv, MouseEvent, 'mouseleave', li); }
                    }
                    pointer.over = tt;
                    var vi = mouseInit(x, y, 0); vi.relatedTarget = was || null;
                    trusted(tt, MouseEvent, 'mouseover', vi);
                    var ent = [];
                    for (var en = tt; en && en !== cm; en = flatParent(en)) ent.push(en);
                    for (var ei = ent.length - 1; ei >= 0; ei--) { var ni = mouseInit(x, y, 0); ni.bubbles = false; ni.cancelable = false; ni.relatedTarget = was || null; trusted(ent[ei], MouseEvent, 'mouseenter', ni); }
                }
                var mi = mouseInit(x, y, 0); mi.detail = 0;
                trusted(tt, MouseEvent, 'mousemove', mi);
                var di = mouseInit(x, y, 0); di.detail = 1; di.buttons = 1;
                var downOk = trusted(tt, MouseEvent, 'mousedown', di);
                focusTarget(tt, !downOk);
                var ui = mouseInit(x, y, 0); ui.detail = 1; ui.buttons = 0;
                trusted(tt, MouseEvent, 'mouseup', ui);
            }
            var i = mouseInit(x, y, 0);
            i.detail = 1;
            i.pointerId = 2; i.pointerType = 'touch'; i.isPrimary = true;
            if (!controlDisabled(c.target)) trusted(c.target, global.PointerEvent || MouseEvent, 'click', i);
        },
        wheelEnd: function () { pointer.wheelTarget = null; },
        /* (a frame with nothing left to scroll hands the rest to its container) */
        chain: function (from, dx, dy) { wheelScroll(from, dx, dy); },
        wheel: function (x, y, dx, dy) {
            /* (a wheel transaction's target kept: no hit test for its every step, each a walk of a large
             * page's boxes, as browsers latch the target for the transaction) */
            var now = global.performance.now(), t;
            /* (its place looked at again only when the document changed: a moved target ends the transaction) */
            var stamp = typeof global.__cyberDomStamp === 'function' ? global.__cyberDomStamp() : NaN;
            if (now < pointer.wheelUntil && pointer.wheelTarget && pointer.wheelTarget.isConnected &&
                ((stamp === stamp && stamp === pointer.wheelStamp) || docTop(pointer.wheelTarget) === pointer.wheelAt)) { t = pointer.wheelTarget; pointer.wheelStamp = stamp; }
            else {
                t = hitAt(x, y);
                if (!t) return;
                var into = frameInput(t);
                if (into) { into.input.wheel(x - into.left, y - into.top, dx, dy); return; }
                pointer.wheelTarget = t; pointer.wheelAt = docTop(t); pointer.wheelStamp = stamp;
            }
            pointer.wheelUntil = now + WHEEL_TRANSACTION_MS;
            var i = mouseInit(x, y, 0);
            i.cancelable = wheelBlocked(t);
            i.deltaX = dx; i.deltaY = dy; i.deltaMode = 0;
            var go = trusted(t, WheelEvent, 'wheel', i);
            if (go) go = trusted(t, WheelEvent, 'mousewheel', i);
            if (go) wheelScroll(t, dx, dy);
        },
        keyDown: function (k, el) {
            global.__cyberLastInput = 'key';
            var key = keyOf(k), t = el || (global.document && (global.document.activeElement || global.document.body));
            if (key in held) held[key] = true;
            if (!t) return;
            var go = trusted(t, KeyboardEvent, 'keydown', { cancelable: true, key: key, view: global, shiftKey: held.Shift, ctrlKey: held.Control, altKey: held.Alt, metaKey: held.Meta });
            if (go && key.length === 1) go = trusted(t, KeyboardEvent, 'keypress', { cancelable: true, key: key, view: global });
            if (go) keyDefault(key, t);
        },
        keyUp: function (k, el) {
            var t = el || (global.document && (global.document.activeElement || global.document.body));
            var ku = keyOf(k);
            if (t) trusted(t, KeyboardEvent, 'keyup', { cancelable: true, key: ku, view: global, shiftKey: held.Shift, ctrlKey: held.Control, altKey: held.Alt, metaKey: held.Meta });
            if (ku in held) held[ku] = false;
        }
    } });

    /* (a <style> inserted: load, for whoever listens by now) */
    Object.defineProperty(global, '__cyberStyleInserted', { configurable: true, value: function (el) {
        var map = el[LISTENERS];
        if (!el.onload && !(map && map.load)) return;
        task(function () { global.__cyberDispatchTrusted(el, new Event('load')); });
    } });

    /* ---- MediaQueryList (CSSOM View 4.2): live, with change events; the query
     * itself is evaluated natively ---- */
    var evalMedia = global.matchMedia;
    if (typeof evalMedia === 'function') {
        var liveQueries = new Set();
        var MQL_PRIVATE = new WeakMap();
        var syncScheme = function () {
            var d = global.document, m = d && d.querySelector && d.querySelector('meta[name="color-scheme" i]');
            var words = m ? String(m.getAttribute('content') || '').trim().toLowerCase().split(/\s+/) : [];
            var one = words.length === 1 && (words[0] === 'dark' || words[0] === 'light') ? words[0] : null;
            if (global.__cyberColorScheme) global.__cyberColorScheme(one);
        };
        /* (an answer kept under __cyberMediaKey, which changes with anything a query reads) */
        var mediaKey = global.__cyberMediaKey;
        var mqlMatches = function (mql) {
            var p = MQL_PRIVATE.get(mql);
            if (p.scheme === undefined) p.scheme = /prefers-color-scheme/i.test(p.query);
            if (p.scheme) syncScheme();
            if (!mediaKey) return !!evalMedia.call(global, p.query).matches;
            var k = mediaKey();
            if (k === p.mk) return p.mv;
            p.mk = k;
            return (p.mv = !!evalMedia.call(global, p.query).matches);
        };
        var MediaQueryList = function MediaQueryList() { throw new TypeError('Illegal constructor'); };
        MediaQueryList.prototype = Object.create(ETP);
        define(MediaQueryList.prototype, 'constructor', MediaQueryList);
        Object.defineProperty(MediaQueryList.prototype, Symbol.toStringTag, { value: 'MediaQueryList', configurable: true });
        Object.defineProperty(MediaQueryList.prototype, 'media', { configurable: true, enumerable: true, get: function () { return MQL_PRIVATE.get(this).media; } });
        Object.defineProperty(MediaQueryList.prototype, 'matches', { configurable: true, enumerable: true, get: function () { return mqlMatches(this); } });
        var watch = function (mql) {
            if (liveQueries.has(mql)) return;
            MQL_PRIVATE.get(mql).last = mqlMatches(mql);
            liveQueries.add(mql);
            if (global.__cyberRenderFeature) global.__cyberRenderFeature(8);
        };
        Object.defineProperty(MediaQueryList.prototype, 'onchange', { configurable: true, enumerable: true,
            get: function () { return MQL_PRIVATE.get(this).onchange || null; },
            set: function (f) {
                var p = MQL_PRIVATE.get(this);
                p.onchange = typeof f === 'function' ? f : null;
                if (p.onchange) watch(this);
            } });
        define(MediaQueryList.prototype, 'addEventListener', function (type, fn, opts) {
            addEventListener.call(this, type, fn, opts);
            if (String(type) === 'change') watch(this);
        });
        define(MediaQueryList.prototype, 'addListener', function (fn) {
            if (!MQL_PRIVATE.has(this)) throw new TypeError('Illegal invocation');
            if (arguments.length < 1) throw new TypeError("Failed to execute 'addListener' on 'MediaQueryList': 1 argument required");
            if (fn) { addEventListener.call(this, 'change', fn); watch(this); }
        });
        define(MediaQueryList.prototype, 'removeListener', function (fn) {
            if (!MQL_PRIVATE.has(this)) throw new TypeError('Illegal invocation');
            if (arguments.length < 1) throw new TypeError("Failed to execute 'removeListener' on 'MediaQueryList': 1 argument required");
            if (fn) removeEventListener.call(this, 'change', fn);
        });
        define(global, 'MediaQueryList', MediaQueryList);
        define(global, 'matchMedia', function matchMedia(query) {
            if (this !== undefined && this !== null && this !== global) throw new TypeError('Illegal invocation');
            if (arguments.length < 1) throw new TypeError("Failed to execute 'matchMedia' on 'Window': 1 argument required, but only 0 present.");
            var q = String(query), mql = Object.create(MediaQueryList.prototype);
            /* (the end of the input closes what's open) */
            var open = 0;
            for (var qi = 0; qi < q.length; qi++) { if (q[qi] === '(') open++; else if (q[qi] === ')' && open) open--; }
            while (open-- > 0) q += ')';
            /* (a resolution worked out in calc(): in dppx) */
            q = q.replace(/calc\(([\d.\s+\-*\/]*(?:x|dppx)[\d.\s+\-*\/xdp]*)\)/gi, function (all, e) {
                var t = e.replace(/(\d*\.?\d+)\s*(?:dppx|x)\b/gi, '$1');
                if (!/^[\d.\s+\-*\/()]+$/.test(t)) return all;
                var v;
                try { v = (global.__cyberFunction || Function)('return (' + t + ')')(); } catch (er) { return all; }
                return typeof v === 'number' && isFinite(v) ? 'calc(' + v + 'dppx)' : all;
            });
            MQL_PRIVATE.set(mql, { query: q, media: global.__cyberMediaText ? global.__cyberMediaText(q) : evalMedia.call(global, q).media, last: false, onchange: null });
            return mql;
        });
        Object.defineProperty(global, '__cyberMediaCheck', { configurable: true, value: function () {
            liveQueries.forEach(function (mql) {
                var p = MQL_PRIVATE.get(mql), now = mqlMatches(mql);
                if (now === p.last) return;
                p.last = now;
                global.__cyberDispatchTrusted(mql, new global.MediaQueryListEvent('change', { media: p.media, matches: now }));
            });
        } });
    }

    /* ---- ContainerQueryList (Element.matchContainer): like MediaQueryList, of the
     * element's containers ---- */
    if (global.Element) {
        var CQL_PRIVATE = new WeakMap(), liveContainers = new Set();
        var cqlMatches = function (l) {
            var p = CQL_PRIVATE.get(l);
            if (!p.text || !p.el.isConnected || typeof global.__cyberMatchContainer !== 'function') return false;
            return !!global.__cyberMatchContainer(p.el, p.raw);
        };
        var ContainerQueryList = function ContainerQueryList() { throw new TypeError('Illegal constructor'); };
        ContainerQueryList.prototype = Object.create(ETP);
        define(ContainerQueryList.prototype, 'constructor', ContainerQueryList);
        Object.defineProperty(ContainerQueryList.prototype, Symbol.toStringTag, { value: 'ContainerQueryList', configurable: true });
        Object.defineProperty(ContainerQueryList.prototype, 'query', { configurable: true, enumerable: true, get: function () { return CQL_PRIVATE.get(this).text; } });
        Object.defineProperty(ContainerQueryList.prototype, 'container', { configurable: true, enumerable: true, get: function () { return CQL_PRIVATE.get(this).text; } });
        Object.defineProperty(ContainerQueryList.prototype, 'matches', { configurable: true, enumerable: true, get: function () { return cqlMatches(this); } });
        var cqWatch = function (l) {
            if (liveContainers.has(l)) return;
            CQL_PRIVATE.get(l).last = cqlMatches(l);
            liveContainers.add(l);
            if (global.__cyberRenderFeature) global.__cyberRenderFeature(8);
        };
        Object.defineProperty(ContainerQueryList.prototype, 'onchange', { configurable: true, enumerable: true,
            get: function () { return CQL_PRIVATE.get(this).onchange || null; },
            set: function (f) {
                var p = CQL_PRIVATE.get(this);
                p.onchange = typeof f === 'function' ? f : null;
                if (p.onchange) cqWatch(this);
            } });
        define(ContainerQueryList.prototype, 'addEventListener', function (type, fn, opts) {
            addEventListener.call(this, type, fn, opts);
            if (String(type) === 'change') cqWatch(this);
        });
        define(global, 'ContainerQueryList', ContainerQueryList);
        define(global.Element.prototype, 'matchContainer', function matchContainer(query) {
            if (arguments.length < 1) throw new TypeError("Failed to execute 'matchContainer' on 'Element': 1 argument required, but only 0 present.");
            var raw = String(query), l = Object.create(ContainerQueryList.prototype);
            var text = global.__cyberContainerQueryText ? global.__cyberContainerQueryText(raw) : '';
            CQL_PRIVATE.set(l, { el: this, raw: raw, text: text, last: false, onchange: null });
            return l;
        });
        var mediaCheck = global.__cyberMediaCheck;
        Object.defineProperty(global, '__cyberMediaCheck', { configurable: true, value: function () {
            if (mediaCheck) mediaCheck();
            liveContainers.forEach(function (l) {
                var p = CQL_PRIVATE.get(l), now = cqlMatches(l);
                if (now === p.last) return;
                p.last = now;
                global.__cyberDispatchTrusted(l, new Event('change'));
            });
        } });
    }

    /* for the C entry points (event_api.c), which forward here */
    Object.defineProperty(global, '__cyberEventTarget', { value: Object.freeze({
        add: addEventListener, remove: removeEventListener, dispatch: dispatchEvent }) });
})
