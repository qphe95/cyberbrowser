/*
 * intl.js - ECMA-402 Intl for pages: Segmenter (grapheme, word, sentence), RelativeTimeFormat, DateTimeFormat
 * (with time zones), NumberFormat (decimal, percent, currency, unit, compact), PluralRules, ListFormat, Collator,
 * Locale, DisplayNames, getCanonicalLocales and supportedValuesOf, plus Date/Number/BigInt toLocale*String and
 * String localeCompare over them.  Output is en-US (numbers take a few locales' separators); locales resolve to
 * what was asked for.  Replaces the small stub in browser_api_impl.c.  Installed by platform_api_install
 * (fn(global, window)).
 */
(function (global, win) {
'use strict';
/* (the system ICU, icu_api.c: zone data and calendars; null without icu.dll) */
var ICU = global.__cyberICU || null;
try { delete global.__cyberICU; } catch (e) { }
var OP = Object.prototype.hasOwnProperty;
function TE(m) { return new TypeError(m); }
function RE(m) { return new RangeError(m); }
function def(o, k, v) { Object.defineProperty(o, k, { value: v, writable: true, enumerable: false, configurable: true }); }
/* a non-constructor function named name (built-in methods and getters have no prototype and no [[Construct]]) */
function nc(name, f) { return { [name](...a) { return f.apply(this, a); } }[name]; }
function method(o, k, len, f) {
    f = nc(typeof k === 'symbol' ? '[' + k.description + ']' : k, f);
    Object.defineProperty(f, 'length', { value: len, configurable: true });
    def(o, k, f);
}
var slots = new WeakMap();
/* a null-prototype record (assignments run no Object.prototype setters), and an ordinary object copied from one */
function nullo(o) { var r = Object.create(null); for (var k in o) r[k] = o[k]; return r; }
function out(r) { var o = {}; var ks = Object.keys(r); for (var i = 0; i < ks.length; i++) if (r[ks[i]] !== undefined) Object.defineProperty(o, ks[i], { value: r[ks[i]], writable: true, enumerable: true, configurable: true }); return o; }
function st(o, C) {
    var s = (o !== null && typeof o === 'object') ? slots.get(o) : undefined;
    if (!s && o !== null && typeof o === 'object' && C && LEGACY[C.name] && Object.prototype.isPrototypeOf.call(C.prototype, o)) { var w = o[LEGACY_SYMBOL]; s = w && slots.get(w); }
    if (!s || s.C !== C) throw TE('Method called on incompatible receiver ' + String(o && Object.prototype.toString.call(o)));
    return s;
}
/* SupportedLocales: LookupSupportedLocales over ICU's available locales */
var AVAILABLE = null;
function availableSet() {
    if (AVAILABLE) return AVAILABLE;
    AVAILABLE = Object.create(null);
    var l = ICU && ICU.locInfo ? ICU.locInfo('', 'available') : null;
    if (l) for (var i = 0; i < l.length; i++) AVAILABLE[l[i].toLowerCase()] = 1;
    return AVAILABLE;
}
function bestAvailable(tag) {
    var av = availableSet(), c = tag.toLowerCase();
    if (!Object.keys(av).length) return tag;
    for (;;) {
        if (av[c]) return c;
        if (ICU && ICU.locTag) { var mx = ICU.locTag(c, 1); if (mx && av[mx.toLowerCase().split('-').slice(0, 2).join('-')]) return c; }
        var pos = c.lastIndexOf('-');
        if (pos < 0) return undefined;
        if (pos >= 2 && c.charAt(pos - 2) === '-') pos -= 2;
        c = c.slice(0, pos);
    }
}
function supportedLocales(req, options) {
    var o = coerceOptions(options);
    getOption(o, 'localeMatcher', 'string', ['lookup', 'best fit'], 'best fit');
    var out = [];
    for (var i = 0; i < req.length; i++) if (bestAvailable(req[i].replace(/-u(?:-[a-z0-9]{2,8})+/i, '')) !== undefined) out.push(req[i]);
    return out;
}
var LEGACY = { NumberFormat: 1, DateTimeFormat: 1 }, LEGACY_SYMBOL = Symbol('IntlLegacyConstructedSymbol');
function klass(name, C, len, requireNew) {
    var W = { [name]: function () {
        if (requireNew && !new.target) throw TE("Constructor Intl." + name + " requires 'new'");
        var nt = new.target || W, p = nt.prototype;
        var o = Object.create(p !== null && (typeof p === 'object' || typeof p === 'function') ? p : W.prototype);
        var s = C.apply(null, arguments); s.C = W; slots.set(o, s);
        if (!new.target && LEGACY[name] && this !== undefined && this !== null && (typeof this === 'object' || typeof this === 'function') && Object.prototype.isPrototypeOf.call(W.prototype, this)) {
            Object.defineProperty(this, LEGACY_SYMBOL, { value: o, writable: false, enumerable: false, configurable: false });
            return this;
        }
        return o;
    } }[name];
    Object.defineProperty(W, 'length', { value: len, configurable: true });
    Object.defineProperty(W, 'prototype', { writable: false, enumerable: false, configurable: false });
    def(W.prototype, Symbol.toStringTag, 'Intl.' + name);
    Object.defineProperty(W.prototype, Symbol.toStringTag, { value: 'Intl.' + name, writable: false, enumerable: false, configurable: true });
    method(W, 'supportedLocalesOf', 1, function (l, options) { return supportedLocales(canonList(l), options); });
    return W;
}
function boundGetter(P, k, C, len, f) {
    var key = Symbol(k);
    Object.defineProperty(P, k, { enumerable: false, configurable: true, get: nc('get ' + k, function () {
        var s = st(this, C);
        if (!s[key]) { var self = this; var b = (...a) => f.apply(self, a); Object.defineProperty(b, 'length', { value: len }); Object.defineProperty(b, 'name', { value: '' }); s[key] = b; }
        return s[key];
    }) });
}
function opts(o) { if (o === undefined) return Object.create(null); if (o === null) throw TE('Options must be an object'); return Object(o); }
function getOpt(o, k, allowed, dflt) {
    var v = o[k];
    if (v === undefined) return dflt;
    if (typeof v === 'boolean' && allowed === 'boolean') return v;
    if (allowed === 'boolean') return Boolean(v);
    if (typeof v === 'symbol') throw TE('Cannot convert a Symbol to a string');
    v = String(v);
    if (allowed && allowed.indexOf(v) < 0) throw RE('Value ' + v + ' out of range for ' + k + ' options property');
    return v;
}
function getNum(o, k, lo, hi, dflt) {
    var v = o[k];
    if (v === undefined) return dflt;
    v = Number(v);
    if (isNaN(v) || v < lo || v > hi) throw RE(k + ' value is out of range.');
    return Math.floor(v);
}

/* ---- locales ---- */
var TAG = /^([a-z]{2,3}|[a-z]{5,8})(?:-([a-z]{4}))?(?:-([a-z]{2}|\d{3}))?((?:-(?:[a-z\d]{5,8}|\d[a-z\d]{3}))*)((?:-[a-wyz\d](?:-[a-z\d]{2,8})+)*)(?:-x(?:-[a-z\d]{1,8})+)?$/i;
/* UTS 35 well-formedness beyond the shape: no duplicate variants or singletons (also in -t- tlang) */
function structurallyValid(tag) {
    var parts = tag.toLowerCase().split('-'), seenVar = {}, seenSingleton = {}, i = 1;
    while (i < parts.length && parts[i].length !== 1) {
        var p = parts[i];
        if ((p.length >= 5 && p.length <= 8) || (p.length === 4 && /^\d/.test(p))) {
            if (seenVar[p]) throw RE('duplicate variant ' + p);
            seenVar[p] = 1;
        }
        i++;
    }
    for (; i < parts.length; i++) {
        if (parts[i].length !== 1) continue;
        if (parts[i] === 'x') break;
        if (seenSingleton[parts[i]]) throw RE('duplicate singleton ' + parts[i]);
        seenSingleton[parts[i]] = 1;
        if (parts[i] === 't') {
            /* (tlang: its own variants unique) */
            var tv = {}, j = i + 1;
            while (j < parts.length && !/^[a-z]\d$|^\d[a-z]$/.test(parts[j]) && parts[j].length !== 1) {
                var q = parts[j];
                if (j > i + 1 && ((q.length >= 5 && q.length <= 8) || (q.length === 4 && /^\d/.test(q)))) {
                    if (tv[q]) throw RE('duplicate variant ' + q);
                    tv[q] = 1;
                }
                j++;
            }
        }
    }
}
/* ECMA-402 extension canonicalization: -u- keywords sorted, "true" values dropped, calendar/collation aliases */
var U_VALUE_ALIAS = { ca: { islamicc: 'islamic-civil', 'ethiopic-amete-alem': 'ethioaa', gregorian: 'gregory' }, ks: { primary: 'level1', tertiary: 'level3' }, ms: { imperial: 'uksystem' }, tz: { cnckg: 'cnsha', eire: 'iedub', est: 'utcw05', gmt0: 'gmt', uct: 'utc', zulu: 'utc' } };
function canonExtensions(t) {
    var lower = t.replace(/-x-.*$/, ''), priv = t.length > lower.length ? t.slice(lower.length) : '';
    var m = /-u((?:-[a-z0-9]{2,8})+)/.exec(lower);
    if (!m) return t;
    var parts = m[1].slice(1).split('-'), attrs = [], kws = [], i = 0;
    while (i < parts.length && parts[i].length > 2) attrs.push(parts[i++]);
    while (i < parts.length) {
        var k = parts[i++], vals = [];
        while (i < parts.length && parts[i].length > 2) vals.push(parts[i++]);
        var v = vals.join('-');
        if (v === 'true') v = '';
        if (U_VALUE_ALIAS[k] && U_VALUE_ALIAS[k][v]) v = U_VALUE_ALIAS[k][v];
        if (!kws.some(function (x) { return x[0] === k; })) kws.push([k, v]);
    }
    kws.sort(function (a, b) { return a[0] < b[0] ? -1 : a[0] > b[0] ? 1 : 0; });
    var u = '-u' + (attrs.length ? '-' + attrs.join('-') : '') + kws.map(function (x) { return '-' + x[0] + (x[1] ? '-' + x[1] : ''); }).join('');
    return lower.slice(0, m.index) + u + lower.slice(m.index + m[0].length) + priv;
}
function canon(tag) {
    if (typeof tag !== 'string' && !(tag && typeof tag === 'object')) throw TE('Language ID should be string or object.');
    if (tag && typeof tag === 'object' && slots.has(tag) && slots.get(tag).C === Locale) return slots.get(tag).tag;
    tag = String(tag);
    var m = TAG.exec(tag);
    if (!m) throw RE('Incorrect locale information provided');
    structurallyValid(tag);
    if (ICU && ICU.locTag) {
        var c = ICU.locTag(tag, 0);
        if (c) return canonExtensions(c);
    }
    var out = m[1].toLowerCase();
    if (m[2]) out += '-' + m[2][0].toUpperCase() + m[2].slice(1).toLowerCase();
    if (m[3]) out += '-' + m[3].toUpperCase();
    if (m[4]) out += m[4].toLowerCase();
    if (m[5]) out += m[5].toLowerCase();
    var x = tag.toLowerCase().indexOf('-x-'); if (x >= 0) out += tag.slice(x).toLowerCase();
    return out;
}
function canonList(l) {
    if (l === undefined) return [];
    if (l === null) throw TE('locales must not be null');
    var arr = (typeof l === 'string' || (l && typeof l === 'object' && slots.has(l))) ? [l] : Object(l);
    var out = [], n = Number(arr.length);   /* ToLength */
    n = n !== n || n <= 0 ? 0 : Math.min(Math.floor(n), 9007199254740991);
    var idx = null;
    if (n > 100000) {
        /* (a huge length: only the indices there are, in order) */
        idx = [];
        for (var o = arr; o !== null; o = Object.getPrototypeOf(o)) {
            var ks = Object.getOwnPropertyNames(o);
            for (var j = 0; j < ks.length; j++) { var v = +ks[j]; if (String(v) === ks[j] && v >= 0 && v < n && idx.indexOf(v) < 0) idx[idx.length] = v; }
        }
        idx.sort(function (x, y) { return x - y; });
    }
    for (var q = 0, m = idx ? idx.length : n; q < m; q++) {
        var i = idx ? idx[q] : q;
        if (!(i in arr)) continue; var c = canon(arr[i]); if (out.indexOf(c) < 0) out[out.length] = c;
    }
    return out;
}
var DEFAULT_LOCALE = 'en-US';
function resolveLocale(l) {
    var ls = canonList(l);
    return ls.length ? ls[0].replace(/-u-.*$/, '') : DEFAULT_LOCALE;
}
function lang(loc) { return loc.split('-')[0]; }
/* (decimal, group) separators: en-US's unless the locale is known to differ) */
function seps(loc) {
    var l = lang(loc);
    if (loc === 'de-CH' || loc === 'de-LI') return ['.', '\u2019'];
    if (/^(de|es|it|nl|pt|id|da|tr|el|ro|hr|sl|sr|vi)$/.test(l)) return [',', '.'];
    if (l === 'fr') return [',', '\u202F'];
    if (/^(ru|pl|cs|sk|sv|fi|nb|no|uk|bg|hu|lt|lv|et|be|kk)$/.test(l)) return [',', '\u00A0'];
    return ['.', ','];
}

/* ---- decimal strings: x as { neg, d: digits without leading zeros, e: digits before the point } ---- */
function dec(x) {
    if (typeof x === 'bigint') { var s = String(x), neg = s[0] === '-'; if (neg) s = s.slice(1); s = s.replace(/^0+/, ''); return { neg: neg, d: s, e: s.length }; }
    var neg2 = x < 0 || (x === 0 && 1 / x < 0);
    x = Math.abs(x);
    if (x === 0) return { neg: neg2, d: '', e: 0 };
    var m = /^(\d)(?:\.(\d+))?e([+-]\d+)$/.exec(x.toExponential());
    var d = (m[1] + (m[2] || '')).replace(/0+$/, '');
    return { neg: neg2, d: d, e: +m[3] + 1 };
}
/* round to n digits kept (half away from zero) */
function roundDigits(v, keep) {
    if (keep >= v.d.length) return v;
    if (keep < 0) return { neg: v.neg, d: '', e: 0 };
    var up = v.d.charCodeAt(keep) >= 53, d = v.d.slice(0, keep), e = v.e;
    if (up) {
        var a = d.split(''), i = a.length - 1;
        while (i >= 0 && a[i] === '9') { a[i] = '0'; i--; }
        if (i < 0) { a.unshift('1'); e++; } else a[i] = String.fromCharCode(a[i].charCodeAt(0) + 1);
        d = a.join('');
    }
    return { neg: v.neg, d: d.replace(/0+$/, ''), e: d.replace(/0+$/, '') ? e : 0 };
}
function roundFrac(v, maxF) { return roundDigits(v, v.e + maxF); }
function roundSig(v, maxS) { return roundDigits(v, maxS); }
/* integer and fraction digit strings */
function split(v, minF, minI, minS) {
    var ip, fp;
    if (v.e <= 0) { ip = ''; fp = '0'.repeat(-v.e) + v.d; }
    else if (v.e >= v.d.length) { ip = v.d + '0'.repeat(v.e - v.d.length); fp = ''; }
    else { ip = v.d.slice(0, v.e); fp = v.d.slice(v.e); }
    if (minS) { var have = v.d.length; if (have < minS) fp += '0'.repeat(Math.max(0, minS - have - Math.max(0, v.e - v.d.length))); if (!v.d) fp = '0'.repeat(Math.max(0, minS - 1)); }
    if (fp.length < minF) fp += '0'.repeat(minF - fp.length);
    if (ip.length < minI) ip = '0'.repeat(minI - ip.length) + ip;
    return [ip, fp];
}

/* ---- NumberFormat ---- */
var CUR = { USD: ['$', 'US dollar', 'US dollars'], EUR: ['\u20AC', 'euro', 'euros'], GBP: ['\u00A3', 'British pound', 'British pounds'],
    JPY: ['\u00A5', 'Japanese yen', 'Japanese yen'], CNY: ['CN\u00A5', 'Chinese yuan', 'Chinese yuan'], INR: ['\u20B9', 'Indian rupee', 'Indian rupees'],
    CAD: ['CA$', 'Canadian dollar', 'Canadian dollars'], AUD: ['A$', 'Australian dollar', 'Australian dollars'], KRW: ['\u20A9', 'South Korean won', 'South Korean won'],
    BRL: ['R$', 'Brazilian real', 'Brazilian reals'], MXN: ['MX$', 'Mexican peso', 'Mexican pesos'], CHF: ['CHF', 'Swiss franc', 'Swiss francs'],
    HKD: ['HK$', 'Hong Kong dollar', 'Hong Kong dollars'], NZD: ['NZ$', 'New Zealand dollar', 'New Zealand dollars'], ILS: ['\u20AA', 'Israeli new shekel', 'Israeli new shekels'],
    TWD: ['NT$', 'New Taiwan dollar', 'New Taiwan dollars'], VND: ['\u20AB', 'Vietnamese dong', 'Vietnamese dong'], PHP: ['\u20B1', 'Philippine peso', 'Philippine pesos'] };
var CUR0 = { JPY: 1, KRW: 1, VND: 1, CLP: 1, ISK: 1, HUF: 0, TWD: 0, UGX: 1, XAF: 1, XOF: 1, PYG: 1 };
var UNITS = { /* short, long singular, long plural, narrow */
    kilometer: ['km', 'kilometer', 'kilometers', 'km'], meter: ['m', 'meter', 'meters', 'm'], centimeter: ['cm', 'centimeter', 'centimeters', 'cm'],
    millimeter: ['mm', 'millimeter', 'millimeters', 'mm'], mile: ['mi', 'mile', 'miles', 'mi'], foot: ['ft', 'foot', 'feet', '\u2032'], inch: ['in', 'inch', 'inches', '\u2033'],
    yard: ['yd', 'yard', 'yards', 'yd'], kilogram: ['kg', 'kilogram', 'kilograms', 'kg'], gram: ['g', 'gram', 'grams', 'g'], pound: ['lb', 'pound', 'pounds', 'lb'],
    ounce: ['oz', 'ounce', 'ounces', 'oz'], liter: ['L', 'liter', 'liters', 'L'], milliliter: ['mL', 'milliliter', 'milliliters', 'mL'], gallon: ['gal', 'gallon', 'gallons', 'gal'],
    millisecond: ['ms', 'millisecond', 'milliseconds', 'ms'], microsecond: ['\u03BCs', 'microsecond', 'microseconds', '\u03BCs'], nanosecond: ['ns', 'nanosecond', 'nanoseconds', 'ns'],
    second: ['sec', 'second', 'seconds', 's'], minute: ['min', 'minute', 'minutes', 'm'], hour: ['hr', 'hour', 'hours', 'h'], day: ['day', 'day', 'days', 'd', 'days'],
    week: ['wk', 'week', 'weeks', 'w', 'wks'], month: ['mth', 'month', 'months', 'm', 'mths'], year: ['yr', 'year', 'years', 'y', 'yrs'],
    bit: ['bit', 'bit', 'bits', 'bit'], byte: ['byte', 'byte', 'bytes', 'B'], kilobit: ['kb', 'kilobit', 'kilobits', 'kb'], kilobyte: ['kB', 'kilobyte', 'kilobytes', 'kB'],
    megabit: ['Mb', 'megabit', 'megabits', 'Mb'], megabyte: ['MB', 'megabyte', 'megabytes', 'MB'], gigabit: ['Gb', 'gigabit', 'gigabits', 'Gb'],
    gigabyte: ['GB', 'gigabyte', 'gigabytes', 'GB'], terabyte: ['TB', 'terabyte', 'terabytes', 'TB'], petabyte: ['PB', 'petabyte', 'petabytes', 'PB'],
    percent: ['%', 'percent', 'percent', '%'], celsius: ['\u00B0C', 'degree Celsius', 'degrees Celsius', '\u00B0C'], fahrenheit: ['\u00B0F', 'degree Fahrenheit', 'degrees Fahrenheit', '\u00B0'],
    degree: ['deg', 'degree', 'degrees', '\u00B0'], acre: ['ac', 'acre', 'acres', 'ac'], hectare: ['ha', 'hectare', 'hectares', 'ha'], 'fluid-ounce': ['fl oz', 'fluid ounce', 'fluid ounces', 'fl oz'],
    stone: ['st', 'stone', 'stones', 'st'], 'kilometer-per-hour': ['km/h', 'kilometer per hour', 'kilometers per hour', 'km/h'], 'mile-per-hour': ['mph', 'mile per hour', 'miles per hour', 'mph'],
    'meter-per-second': ['m/s', 'meter per second', 'meters per second', 'm/s'], 'liter-per-kilometer': ['L/km', 'liter per kilometer', 'liters per kilometer', 'L/km'],
    'mile-per-gallon': ['mpg', 'mile per gallon', 'miles per gallon', 'mpg'] };
var COMPACT = ['', 'K', 'M', 'B', 'T'], COMPACT_LONG = ['', ' thousand', ' million', ' billion', ' trillion'];

function toNumeric(x) {
    if (typeof x === 'bigint') return x;
    if (typeof x === 'string') { var t = x.trim(); if (/^-?\d+$/.test(t) && t.length > 15) return BigInt(t); return Number(t); }
    return Number(x);
}
function nfPartsJS(s, x) {
    x = toNumeric(x);
    var parts = [], sp = seps(s.locale);
    var nan = typeof x === 'number' && isNaN(x), inf = typeof x === 'number' && !isFinite(x) && !nan;
    var v = nan || inf ? { neg: x < 0, d: '', e: 0 } : dec(x), exp = 0, tier = 0;
    if (s.style === 'percent' && v.d) v = { neg: v.neg, d: v.d, e: v.e + 2 };
    if (!nan && !inf) {
        if (s.notation === 'compact' && v.d && v.e > 3) { tier = Math.min(Math.floor((v.e - 1) / 3), 4); v = { neg: v.neg, d: v.d, e: v.e - 3 * tier }; }
        if (s.notation === 'scientific' || s.notation === 'engineering') {
            if (v.d) { exp = v.e - 1; if (s.notation === 'engineering') exp -= ((exp % 3) + 3) % 3; v = { neg: v.neg, d: v.d, e: v.e - exp }; }
        }
        var r;
        if (s.compactAuto) r = roundSig(v, Math.max(2, v.e));
        else if (s.minimumSignificantDigits !== undefined && s.minimumFractionDigits === undefined) r = roundSig(v, s.maximumSignificantDigits);
        else if (s.minimumSignificantDigits !== undefined) {
            var a = roundSig(v, s.maximumSignificantDigits), b = roundFrac(v, s.maximumFractionDigits);
            r = (s.roundingPriority === 'lessPrecision') === (a.d.length - a.e < b.d.length - b.e) ? a : b;
        } else r = roundFrac(v, s.maximumFractionDigits);
        if (s.notation === 'compact' && r.d && r.e > 3 && tier < 4) { tier++; r = { neg: r.neg, d: r.d, e: r.e - 3 }; }
        if ((s.notation === 'scientific' || s.notation === 'engineering') && r.e > (s.notation === 'engineering' ? 3 : 1)) { var k = s.notation === 'engineering' ? 3 : 1; exp += k; r = { neg: r.neg, d: r.d, e: r.e - k }; }
        v = r;
    }
    var zero = !nan && !inf && !v.d;
    var neg = v.neg && !nan;
    var sign = '';
    switch (s.signDisplay) {
    case 'auto': sign = neg && !(zero && false) ? '-' : ''; if (zero && neg) sign = '-'; break;
    case 'always': sign = neg ? '-' : '+'; break;
    case 'exceptZero': sign = zero || nan ? '' : neg ? '-' : '+'; break;
    case 'negative': sign = neg && !zero ? '-' : ''; break;
    case 'never': sign = ''; break;
    }
    var accounting = s.style === 'currency' && s.currencySign === 'accounting' && sign === '-';
    if (accounting) sign = '';
    if (sign) parts.push({ type: sign === '-' ? 'minusSign' : 'plusSign', value: sign });
    if (accounting) parts.push({ type: 'literal', value: '(' });
    var cur = s.currency, curSym = null, curAfter = null;
    if (s.style === 'currency') {
        var ce = CUR[cur];
        if (s.currencyDisplay === 'code') curSym = cur + '\u00A0';
        else if (s.currencyDisplay === 'name') curAfter = 1;
        else if (ce) curSym = s.currencyDisplay === 'narrowSymbol' ? ce[0].replace(/^[A-Z]+(?=\W)/, '') : ce[0];
        else curSym = cur + '\u00A0';
        if (curSym !== null) { var cs = curSym.replace(/\u00A0$/, ''); parts.push({ type: 'currency', value: cs }); if (cs !== curSym) parts.push({ type: 'literal', value: '\u00A0' }); }
    }
    if (nan) parts.push({ type: 'nan', value: 'NaN' });
    else if (inf) parts.push({ type: 'infinity', value: '\u221E' });
    else {
        var minF = s.minimumFractionDigits === undefined ? 0 : s.minimumFractionDigits;
        if (s.compactAuto) minF = 0;
        var minS = s.minimumFractionDigits === undefined && s.minimumSignificantDigits ? s.minimumSignificantDigits : 0;
        var ipfp = split(v, minF, s.minimumIntegerDigits, minS), ip = ipfp[0] || '0', fp = ipfp[1];
        if (s.trailingZeroDisplay === 'stripIfInteger' && /^0*$/.test(fp)) fp = '';
        var grp = s.useGrouping, groupIt = grp === 'always' || (grp === 'auto' && true) || (grp === 'min2' && ip.length >= 5);
        if (groupIt && ip.length > 3) {
            var first = ip.length % 3 || 3;
            parts.push({ type: 'integer', value: ip.slice(0, first) });
            for (var i = first; i < ip.length; i += 3) { parts.push({ type: 'group', value: sp[1] }); parts.push({ type: 'integer', value: ip.slice(i, i + 3) }); }
        } else parts.push({ type: 'integer', value: ip });
        if (fp) { parts.push({ type: 'decimal', value: sp[0] }); parts.push({ type: 'fraction', value: fp }); }
        if (s.notation === 'scientific' || s.notation === 'engineering') {
            parts.push({ type: 'exponentSeparator', value: 'E' });
            if (exp < 0) parts.push({ type: 'exponentMinusSign', value: '-' });
            parts.push({ type: 'exponentInteger', value: String(Math.abs(exp)) });
        }
        if (s.notation === 'compact' && tier) {
            if (s.compactDisplay === 'long') { parts.push({ type: 'literal', value: ' ' }); parts.push({ type: 'compact', value: COMPACT_LONG[tier].slice(1) }); }
            else parts.push({ type: 'compact', value: COMPACT[tier] });
        }
    }
    if (s.style === 'percent') parts.push({ type: 'percentSign', value: '%' });
    if (accounting) parts.push({ type: 'literal', value: ')' });
    if (curAfter) {
        var one = !nan && !inf && v.d === '1' && v.e === 1 && !fpHas(parts);
        var nm = CUR[cur] ? CUR[cur][one ? 1 : 2] : cur;
        parts.push({ type: 'literal', value: ' ' }); parts.push({ type: 'currency', value: nm });
    }
    if (s.style === 'unit') {
        var u = UNITS[s.unit], one2 = !nan && !inf && v.d === '1' && v.e === 1 && !fpHas(parts);
        var lab, sep2 = ' ';
        if (!u) lab = s.unit;
        else if (s.unitDisplay === 'long') lab = one2 ? u[1] : u[2];
        else if (s.unitDisplay === 'narrow') { lab = u[3]; sep2 = /^[a-zA-Z]/.test(lab) && lab.length > 1 && !/^(day|days)$/.test(lab) ? '' : ''; if (s.unit === 'percent') sep2 = ''; }
        else { lab = one2 ? u[0] : (u[4] || u[0]); if (s.unit === 'percent') sep2 = ''; }
        if (sep2) parts.push({ type: 'literal', value: sep2 });
        parts.push({ type: 'unit', value: lab });
    }
    return parts;
}
function fpHas(parts) { for (var i = 0; i < parts.length; i++) if (parts[i].type === 'fraction') return true; return false; }
/* ---- ECMA-402 option helpers ---- */
function coerceOptions(o) { if (o === undefined) return Object.create(null); return Object(o === null ? (function () { throw TE('Options must not be null'); })() : o); }
function getOption(o, k, type, values, dflt) {
    var v = o[k];
    if (v === undefined) return dflt;
    if (type === 'boolean') v = !!v;
    else { if (typeof v === 'symbol') throw TE('Cannot convert a Symbol to a string'); v = String(v); }
    if (values && values.indexOf(v) < 0) throw RE('Value ' + v + ' out of range for ' + k + ' options property');
    return v;
}
function defaultNumberOption(v, lo, hi, fallback) {
    if (v === undefined) return fallback;
    v = +v;
    if (v !== v || v < lo || v > hi) throw RE('value is out of range.');
    return Math.floor(v);
}
function getNumberOption(o, k, lo, hi, fallback) { return defaultNumberOption(o[k], lo, hi, fallback); }
var TYPE_SEQ = /^[a-z0-9]{3,8}(?:-[a-z0-9]{3,8})*$/i;
/* the -u- keyword kw of a locale tag, or undefined */
function uKeyword(tag, kw) {
    var m = /-u((?:-[a-z0-9]{2,8})+)/i.exec(tag);
    if (!m) return undefined;
    var parts = m[1].slice(1).split('-'), i = 0;
    while (i < parts.length) {
        if (parts[i].length === 2) {
            var k = parts[i], vals = [];
            i++;
            while (i < parts.length && parts[i].length > 2) vals.push(parts[i++]);
            if (k === kw) return vals.length ? vals.join('-') : 'true';
        } else i++;
    }
    return undefined;
}
function baseLocale(tag) { return tag.replace(/-u(?:-[a-z0-9]{1,8})+/i, '').replace(/-x(?:-[a-z0-9]{1,8})+$/i, ''); }
var NUMBERING_SYSTEMS = ['adlm', 'ahom', 'arab', 'arabext', 'bali', 'beng', 'bhks', 'brah', 'cakm', 'cham', 'deva', 'diak', 'fullwide', 'gong', 'gonm', 'gujr', 'guru', 'hanidec', 'hmng', 'hmnp', 'java', 'kali', 'kawi', 'khmr', 'knda', 'lana', 'lanatham', 'laoo', 'latn', 'lepc', 'limb', 'mathbold', 'mathdbl', 'mathmono', 'mathsanb', 'mathsans', 'mlym', 'modi', 'mong', 'mroo', 'mtei', 'mymr', 'mymrshan', 'mymrtlng', 'nagm', 'newa', 'nkoo', 'olck', 'orya', 'osma', 'rohg', 'saur', 'segment', 'shrd', 'sind', 'sinh', 'sora', 'sund', 'takr', 'talu', 'tamldec', 'telu', 'thai', 'tibt', 'tirh', 'tnsa', 'vaii', 'wara', 'wcho'];
/* the resolved locale and numbering system (relevant extension key nu) */
function resolveNu(locales, nuOption) {
    var ls = canonList(locales), req = ls.length ? ls[0] : DEFAULT_LOCALE;
    var base = baseLocale(req), kw = uKeyword(req, 'nu'), nu = 'latn', locale = base;
    if (kw !== undefined && NUMBERING_SYSTEMS.indexOf(kw) >= 0) { nu = kw; locale = base + '-u-nu-' + kw; }
    if (nuOption !== undefined && NUMBERING_SYSTEMS.indexOf(nuOption.toLowerCase()) >= 0) {
        var o = nuOption.toLowerCase();
        if (o !== kw) locale = base;
        nu = o;
    }
    return { locale: locale, base: base, nu: nu };
}
var SIMPLE_UNITS = ['acre', 'bit', 'byte', 'celsius', 'centimeter', 'day', 'degree', 'fahrenheit', 'fluid-ounce', 'foot', 'gallon', 'gigabit', 'gigabyte', 'gram', 'hectare', 'hour', 'inch',
    'kilobit', 'kilobyte', 'kilogram', 'kilometer', 'liter', 'megabit', 'megabyte', 'meter', 'microsecond', 'mile', 'mile-scandinavian', 'milliliter', 'millimeter', 'millisecond', 'minute',
    'month', 'nanosecond', 'ounce', 'percent', 'petabyte', 'pound', 'second', 'stone', 'terabit', 'terabyte', 'week', 'yard', 'year'];
function wellFormedUnit(u) {
    if (SIMPLE_UNITS.indexOf(u) >= 0) return true;
    var i = u.indexOf('-per-');
    if (i < 0) return false;
    return SIMPLE_UNITS.indexOf(u.slice(0, i)) >= 0 && SIMPLE_UNITS.indexOf(u.slice(i + 5)) >= 0;
}
var CUR_DIGITS = { BHD: 3, BIF: 0, CLF: 4, CLP: 0, DJF: 0, GNF: 0, IQD: 3, ISK: 0, JOD: 3, JPY: 0, KMF: 0, KRW: 0, KWD: 3, LYD: 3, OMR: 3, PYG: 0, RWF: 0, TND: 3, UGX: 0, UYI: 0, UYW: 4, VND: 0, VUV: 0, XAF: 0, XOF: 0, XPF: 0 };
function currencyDigits(c) { return OP.call(CUR_DIGITS, c) ? CUR_DIGITS[c] : 2; }
var INCREMENTS = [1, 2, 5, 10, 20, 25, 50, 100, 200, 250, 500, 1000, 2000, 2500, 5000];
var ROUNDING_MODES = ['ceil', 'floor', 'expand', 'trunc', 'halfCeil', 'halfFloor', 'halfExpand', 'halfTrunc', 'halfEven'];
function setDigitOptions(s, o, mnfdDefault, mxfdDefault, notation) {
    var mnid = getNumberOption(o, 'minimumIntegerDigits', 1, 21, 1);
    var mnfd = o.minimumFractionDigits, mxfd = o.maximumFractionDigits, mnsd = o.minimumSignificantDigits, mxsd = o.maximumSignificantDigits;
    s.minimumIntegerDigits = mnid;
    var inc = getNumberOption(o, 'roundingIncrement', 1, 5000, 1);
    if (INCREMENTS.indexOf(inc) < 0) throw RE('roundingIncrement value is out of range.');
    var mode = getOption(o, 'roundingMode', 'string', ROUNDING_MODES, 'halfExpand');
    var prio = getOption(o, 'roundingPriority', 'string', ['auto', 'morePrecision', 'lessPrecision'], 'auto');
    var tzd = getOption(o, 'trailingZeroDisplay', 'string', ['auto', 'stripIfInteger'], 'auto');
    if (inc !== 1) mxfdDefault = mnfdDefault;
    s.roundingIncrement = inc; s.roundingMode = mode; s.trailingZeroDisplay = tzd;
    var hasSd = mnsd !== undefined || mxsd !== undefined, hasFd = mnfd !== undefined || mxfd !== undefined;
    var needSd = true, needFd = true;
    if (prio === 'auto') { needSd = hasSd; if (needSd || (!hasFd && notation === 'compact')) needFd = false; }
    if (needSd) {
        if (hasSd) { mnsd = defaultNumberOption(mnsd, 1, 21, 1); mxsd = defaultNumberOption(mxsd, mnsd, 21, 21); s.minimumSignificantDigits = mnsd; s.maximumSignificantDigits = mxsd; }
        else { s.minimumSignificantDigits = 1; s.maximumSignificantDigits = 21; }
    }
    if (needFd) {
        if (hasFd) {
            mnfd = defaultNumberOption(mnfd, 0, 100, undefined);
            mxfd = defaultNumberOption(mxfd, 0, 100, undefined);
            if (mnfd === undefined) mnfd = Math.min(mnfdDefault, mxfd);
            else if (mxfd === undefined) mxfd = Math.max(mxfdDefault, mnfd);
            else if (mnfd > mxfd) throw RE('maximumFractionDigits value is out of range.');
            s.minimumFractionDigits = mnfd; s.maximumFractionDigits = mxfd;
        } else { s.minimumFractionDigits = mnfdDefault; s.maximumFractionDigits = mxfdDefault; }
    }
    if (!needSd && !needFd) {
        s.minimumFractionDigits = 0; s.maximumFractionDigits = 0; s.minimumSignificantDigits = 1; s.maximumSignificantDigits = 2;
        s.roundingType = 'morePrecision'; s.roundingPriority = 'morePrecision';
    } else if (prio === 'auto') { s.roundingType = needSd ? 'significantDigits' : 'fractionDigits'; s.roundingPriority = 'auto'; }
    else { s.roundingType = prio; s.roundingPriority = prio; }
    if (inc !== 1) {
        if (s.roundingType !== 'fractionDigits') throw TE('roundingIncrement requires fraction digit rounding');
        if (s.maximumFractionDigits !== s.minimumFractionDigits) throw RE('roundingIncrement requires equal minimum and maximum fraction digits');
    }
}
function NumberFormatImpl(locales, options) {
    var reqLocales = canonList(locales), o = coerceOptions(options), s = nullo({});
    getOption(o, 'localeMatcher', 'string', ['lookup', 'best fit'], 'best fit');
    var nu = getOption(o, 'numberingSystem', 'string', null, undefined);
    if (nu !== undefined && !TYPE_SEQ.test(nu)) throw RE('Invalid numberingSystem ' + nu);
    var r = resolveNu(reqLocales, nu);
    s.locale = r.locale; s.base = r.base; s.numberingSystem = r.nu;
    /* SetNumberFormatUnitOptions */
    s.style = getOption(o, 'style', 'string', ['decimal', 'percent', 'currency', 'unit'], 'decimal');
    var cur = getOption(o, 'currency', 'string', null, undefined);
    if (cur === undefined) { if (s.style === 'currency') throw TE('Currency code is required with currency style.'); }
    else if (!/^[A-Za-z]{3}$/.test(cur)) throw RE('Invalid currency code : ' + cur);
    var curDisplay = getOption(o, 'currencyDisplay', 'string', ['code', 'symbol', 'narrowSymbol', 'name'], 'symbol');
    var curSign = getOption(o, 'currencySign', 'string', ['standard', 'accounting'], 'standard');
    var unit = getOption(o, 'unit', 'string', null, undefined);
    if (unit === undefined) { if (s.style === 'unit') throw TE('Unit is required with unit style.'); }
    else if (!wellFormedUnit(unit)) throw RE('Invalid unit argument: ' + unit);
    var unitDisplay = getOption(o, 'unitDisplay', 'string', ['short', 'narrow', 'long'], 'short');
    if (s.style === 'currency') { s.currency = cur.toUpperCase(); s.currencyDisplay = curDisplay; s.currencySign = curSign; }
    if (s.style === 'unit') { s.unit = unit; s.unitDisplay = unitDisplay; }
    s.notation = getOption(o, 'notation', 'string', ['standard', 'scientific', 'engineering', 'compact'], 'standard');
    var mnfdDefault, mxfdDefault;
    if (s.style === 'currency' && s.notation === 'standard') { mnfdDefault = mxfdDefault = currencyDigits(s.currency); }
    else { mnfdDefault = 0; mxfdDefault = s.style === 'percent' ? 0 : 3; }
    setDigitOptions(s, o, mnfdDefault, mxfdDefault, s.notation);
    s.compactDisplay = getOption(o, 'compactDisplay', 'string', ['short', 'long'], 'short');
    var dflt = s.notation === 'compact' ? 'min2' : 'auto', ug = o.useGrouping;
    if (ug === undefined) ug = dflt;
    else if (ug === true) ug = 'always';
    else if (!ug) ug = false;
    else {
        if (typeof ug === 'symbol') throw TE('Cannot convert a Symbol to a string');
        ug = String(ug);
        if (['min2', 'auto', 'always', 'true', 'false'].indexOf(ug) < 0) throw RE('Value ' + ug + ' out of range for useGrouping options property');
        if (ug === 'true' || ug === 'false') ug = dflt;
    }
    s.useGrouping = ug;
    s.signDisplay = getOption(o, 'signDisplay', 'string', ['auto', 'never', 'always', 'exceptZero', 'negative'], 'auto');
    return s;
}
/* ---- the ICU number skeleton of resolved options ---- */
var ICU_ROUNDING = { ceil: 'ceiling', floor: 'floor', expand: 'up', trunc: 'down', halfCeil: 'half-ceiling', halfFloor: 'half-floor', halfExpand: 'half-up', halfTrunc: 'half-down', halfEven: 'half-even' };
function fracStem(mn, mx) { return mx === 0 ? 'precision-integer' : '.' + '0'.repeat(mn) + '#'.repeat(mx - mn); }
function sigStem(mn, mx) { return '@'.repeat(mn) + '#'.repeat(mx - mn); }
function skeletonOf(s) {
    var k = [];
    if (s.style === 'percent') k.push('percent', 'scale/100');
    else if (s.style === 'currency') {
        k.push('currency/' + s.currency);
        k.push(s.currencyDisplay === 'code' ? 'unit-width-iso-code' : s.currencyDisplay === 'name' ? 'unit-width-full-name' : s.currencyDisplay === 'narrowSymbol' ? 'unit-width-narrow' : 'unit-width-short');
    } else if (s.style === 'unit') {
        k.push('unit/' + s.unit);
        k.push(s.unitDisplay === 'long' ? 'unit-width-full-name' : s.unitDisplay === 'narrow' ? 'unit-width-narrow' : 'unit-width-short');
    }
    if (s.notation === 'scientific') k.push('scientific');
    else if (s.notation === 'engineering') k.push('engineering');
    else if (s.notation === 'compact') k.push(s.compactDisplay === 'long' ? 'compact-long' : 'compact-short');
    var p;
    if (s.roundingIncrement && s.roundingIncrement !== 1) {
        var inc = String(s.roundingIncrement), mx = s.maximumFractionDigits;
        while (inc.length <= mx) inc = '0' + inc;
        p = 'precision-increment/' + (mx ? inc.slice(0, inc.length - mx) + '.' + inc.slice(inc.length - mx) : inc);
    } else if (s.roundingType === 'significantDigits') p = sigStem(s.minimumSignificantDigits, s.maximumSignificantDigits);
    else if (s.roundingType === 'fractionDigits') p = fracStem(s.minimumFractionDigits, s.maximumFractionDigits);
    else {
        /* (more/less precision: fraction and significant digits together, relaxed or strict) */
        p = (s.maximumFractionDigits === 0 ? '.' : fracStem(s.minimumFractionDigits, s.maximumFractionDigits)) + '/' + sigStem(s.minimumSignificantDigits, s.maximumSignificantDigits) + (s.roundingType === 'morePrecision' ? 'r' : 's');
        if (s.maximumFractionDigits === 0) p = 'precision-integer/' + sigStem(s.minimumSignificantDigits, s.maximumSignificantDigits) + (s.roundingType === 'morePrecision' ? 'r' : 's');
    }
    if (s.trailingZeroDisplay === 'stripIfInteger') p += '/w';
    k.push(p);
    k.push('rounding-mode-' + ICU_ROUNDING[s.roundingMode || 'halfExpand']);
    if (s.minimumIntegerDigits > 1) k.push('integer-width/*' + '0'.repeat(s.minimumIntegerDigits));
    k.push(s.useGrouping === false ? 'group-off' : s.useGrouping === 'min2' ? 'group-min2' : s.useGrouping === 'always' ? 'group-on-aligned' : 'group-auto');
    var acc = s.style === 'currency' && s.currencySign === 'accounting';
    var sd = { auto: acc ? 'sign-accounting' : 'sign-auto', always: acc ? 'sign-accounting-always' : 'sign-always', never: 'sign-never',
        exceptZero: acc ? 'sign-accounting-except-zero' : 'sign-except-zero', negative: acc ? 'sign-accounting-negative' : 'sign-negative' }[s.signDisplay || 'auto'];
    k.push(sd);
    if (s.numberingSystem && s.numberingSystem !== 'latn') k.push('numbering-system/' + s.numberingSystem);
    return k.join(' ');
}
/* ToIntlMathematicalValue: a Number, or a decimal string for BigInts and numeric strings */
function toIntlMV(x) {
    if (typeof x === 'object' && x !== null || typeof x === 'function') x = toPrimitiveNumber(x);
    if (typeof x === 'bigint') return String(x);
    if (typeof x === 'symbol') throw TE('Cannot convert a Symbol to a number');
    if (typeof x !== 'string') return +x;
    var t = x.replace(/^[\s﻿\xA0]+|[\s﻿\xA0]+$/g, '');
    if (t === '') return 0;
    if (/^[+-]?Infinity$/.test(t)) return t.charAt(0) === '-' ? -Infinity : Infinity;
    if (/^0[xX][0-9a-fA-F]+$|^0[oO][0-7]+$|^0[bB][01]+$/.test(t)) return String(BigInt(t));
    if (!/^[+-]?(?:\d+\.?\d*|\.\d+)(?:[eE][+-]?\d+)?$/.test(t)) return NaN;
    if (t.charAt(0) === '+') t = t.slice(1);
    return t;
}
function toPrimitiveNumber(o) {
    var ex = o[Symbol.toPrimitive];
    if (ex !== undefined && ex !== null) { var v = ex.call(o, 'number'); if (v !== null && (typeof v === 'object' || typeof v === 'function')) throw TE('cannot convert'); return v; }
    var order = ['valueOf', 'toString'];
    for (var i = 0; i < 2; i++) { var f = o[order[i]]; if (typeof f === 'function') { var r = f.call(o); if (r === null || (typeof r !== 'object' && typeof r !== 'function')) return r; } }
    throw TE('Cannot convert object to primitive value');
}
function mvIsNaN(x) { return typeof x === 'number' && x !== x; }
function mvToICU(x) {
    if (typeof x === 'string') return x;
    if (x !== x || !isFinite(x)) return x;
    if (x === 0) return 1 / x < 0 ? '-0' : '0';
    return x;
}
/* parts from ICU's [string, category, field, start, limit, ...] */
var NUM_FIELD = ['integer', 'fraction', 'decimal', 'exponentSeparator', 'exponentMinusSign', 'exponentInteger', 'group', 'currency', 'percentSign', 'permille', 'sign', 'unit', 'compact', 'approximatelySign'];
function icuParts(r, x, range, unitStyle) {
    var str = r[0], n = str.length, types = new Array(n), src = null, i, j;
    if (range) { src = new Array(n); for (j = 0; j < n; j++) src[j] = 'shared'; }
    for (i = 0; i < n; i++) types[i] = 'literal';
    var spans = [];
    for (i = 1; i + 3 < r.length + 1 && i < r.length; i += 4) spans.push({ cat: r[i], field: r[i + 1], a: r[i + 2], b: r[i + 3] });
    for (i = 0; i < spans.length; i++) {
        var sp = spans[i];
        if (sp.cat === 0x1002) { if (!src) { src = new Array(n); for (j = 0; j < n; j++) src[j] = 'shared'; } for (j = sp.a; j < sp.b; j++) src[j] = sp.field === 0 ? 'startRange' : 'endRange'; continue; }
        if (sp.cat !== 2) continue;
        var t = NUM_FIELD[sp.field] || 'literal';
        if (t === 'percentSign' && unitStyle) t = 'unit';
        if (t === 'integer' && sp.field === 0) {
            /* (the integer span covers its grouping separators: those keep 'group') */
            for (j = sp.a; j < sp.b; j++) if (types[j] !== 'group') types[j] = 'integer';
            continue;
        }
        for (j = sp.a; j < sp.b; j++) types[j] = t;
    }
    var parts = [];
    for (i = 0; i < n;) {
        j = i + 1;
        while (j < n && types[j] === types[i] && (!src || src[j] === src[i])) j++;
        var ty = types[i], v = str.slice(i, j);
        if (ty === 'sign') ty = /^[-−‒–⁻₋﹣－؜‎‏]+$/.test(v.replace(/[؜‎‏]/g, '') || '-') && v.indexOf('+') < 0 ? 'minusSign' : 'plusSign';
        if (ty === 'integer' && typeof x === 'number') { if (x !== x) ty = 'nan'; else if (!isFinite(x)) ty = 'infinity'; }
        var part = { type: ty, value: v };
        if (src) part.source = src[i];
        parts.push(part);
        i = j;
    }
    return parts;
}
function nfParts(s, x) {
    var mv = toIntlMV(x);
    if (ICU) {
        var r = ICU.numFormat(s.locale, skeletonOf(s), mvToICU(mv));
        if (r) return icuParts(r, mv, false, s.style === 'unit');
    }
    return nfPartsJS(s, typeof mv === 'string' ? Number(mv) : mv);
}
function join(parts) { var s = ''; for (var i = 0; i < parts.length; i++) s += parts[i].value; return s; }
var NumberFormat = klass('NumberFormat', NumberFormatImpl, 0, false);
boundGetter(NumberFormat.prototype, 'format', NumberFormat, 1, function (x) { return join(nfParts(st(this, NumberFormat), x)); });
method(NumberFormat.prototype, 'formatToParts', 1, function (x) { return nfParts(st(this, NumberFormat), x); });
function nfRange(s, a, b) {
    if (a === undefined || b === undefined) throw TE('start or end is undefined');
    var x = toIntlMV(a), y = toIntlMV(b);
    if (mvIsNaN(x) || mvIsNaN(y)) throw RE('start or end is NaN');
    if (ICU) {
        var r = ICU.numRange(s.locale, skeletonOf(s), String(mvToICU(x)), String(mvToICU(y)));
        if (r) return icuParts(r, x, true, s.style === 'unit');
    }
    var p = nfParts(s, a).map(function (q) { q.source = 'startRange'; return q; });
    p.push({ type: 'literal', value: '–', source: 'shared' });
    return p.concat(nfParts(s, b).map(function (q) { q.source = 'endRange'; return q; }));
}
method(NumberFormat.prototype, 'formatRange', 2, function (a, b) { var p = nfRange(st(this, NumberFormat), a, b); var out = ''; for (var i = 0; i < p.length; i++) out += p[i].value; return out; });
method(NumberFormat.prototype, 'formatRangeToParts', 2, function (a, b) { return nfRange(st(this, NumberFormat), a, b); });
method(NumberFormat.prototype, 'resolvedOptions', 0, function () {
    var s = st(this, NumberFormat), r = nullo({ locale: s.locale, numberingSystem: s.numberingSystem, style: s.style });
    if (s.style === 'currency') { r.currency = s.currency; r.currencyDisplay = s.currencyDisplay; r.currencySign = s.currencySign; }
    if (s.style === 'unit') { r.unit = s.unit; r.unitDisplay = s.unitDisplay; }
    r.minimumIntegerDigits = s.minimumIntegerDigits;
    if (s.minimumFractionDigits !== undefined) { r.minimumFractionDigits = s.minimumFractionDigits; r.maximumFractionDigits = s.maximumFractionDigits; }
    if (s.minimumSignificantDigits !== undefined) { r.minimumSignificantDigits = s.minimumSignificantDigits; r.maximumSignificantDigits = s.maximumSignificantDigits; }
    r.useGrouping = s.useGrouping; r.notation = s.notation;
    if (s.notation === 'compact') r.compactDisplay = s.compactDisplay;
    r.signDisplay = s.signDisplay; r.roundingIncrement = s.roundingIncrement; r.roundingMode = s.roundingMode;
    r.roundingPriority = s.roundingPriority; r.trailingZeroDisplay = s.trailingZeroDisplay;
    return out(r);
});

/* ---- PluralRules ---- */
function PluralRulesImpl(locales, options) {
    var reqLocales = canonList(locales), o = coerceOptions(options), s = nullo({});
    getOption(o, 'localeMatcher', 'string', ['lookup', 'best fit'], 'best fit');
    s.type = getOption(o, 'type', 'string', ['cardinal', 'ordinal'], 'cardinal');
    s.notation = getOption(o, 'notation', 'string', ['standard', 'scientific', 'engineering', 'compact'], 'standard');
    s.compactDisplay = getOption(o, 'compactDisplay', 'string', ['short', 'long'], 'short');
    setDigitOptions(s, o, 0, 3, s.notation);
    var r = resolveNu(reqLocales, undefined);
    s.locale = r.base; s.numberingSystem = 'latn'; s.style = 'decimal'; s.useGrouping = 'auto'; s.signDisplay = 'auto';
    return s;
}
function pluralOf(s, n) {
    n = +n;
    if (ICU) {
        var sk = skeletonOf(s);
        var k = ICU.pluralSelect(s.locale, s.type === 'ordinal' ? 1 : 0, sk, n);
        if (k) return k;
    }
    if (!isFinite(n)) return 'other';
    if (s.type === 'ordinal') {
        if (n !== Math.trunc(n)) return 'other';
        var i = Math.abs(Math.trunc(n)), m10 = i % 10, m100 = i % 100;
        if (m10 === 1 && m100 !== 11) return 'one';
        if (m10 === 2 && m100 !== 12) return 'two';
        if (m10 === 3 && m100 !== 13) return 'few';
        return 'other';
    }
    return join(nfPartsJS(s, n)).replace(/[^\d.]/g, '') === '1' ? 'one' : 'other';
}
var PluralRules = klass('PluralRules', PluralRulesImpl, 0, true);
method(PluralRules.prototype, 'select', 1, function (n) { var s = st(this, PluralRules); return pluralOf(s, toNumberStrict(n)); });
method(PluralRules.prototype, 'selectRange', 2, function (a, b) {
    var s = st(this, PluralRules);
    if (a === undefined || b === undefined) throw TE('start or end is undefined');
    var x = toNumberStrict(a), y = toNumberStrict(b);
    if (x !== x || y !== y) throw RE('start or end is NaN');
    return pluralOf(s, y);
});
function toNumberStrict(v) { if (typeof v === 'bigint') return Number(v); if (typeof v === 'symbol') throw TE('Cannot convert a Symbol to a number'); return +v; }
var PLURAL_ORDER = ['zero', 'one', 'two', 'few', 'many', 'other'];
method(PluralRules.prototype, 'resolvedOptions', 0, function () {
    var s = st(this, PluralRules), r = nullo({ locale: s.locale, type: s.type, notation: s.notation });
    if (s.notation === 'compact') r.compactDisplay = s.compactDisplay;
    r.minimumIntegerDigits = s.minimumIntegerDigits;
    if (s.minimumFractionDigits !== undefined) { r.minimumFractionDigits = s.minimumFractionDigits; r.maximumFractionDigits = s.maximumFractionDigits; }
    if (s.minimumSignificantDigits !== undefined) { r.minimumSignificantDigits = s.minimumSignificantDigits; r.maximumSignificantDigits = s.maximumSignificantDigits; }
    var cats = ICU ? ICU.pluralCategories(s.locale, s.type === 'ordinal' ? 1 : 0) : null;
    if (!cats) cats = s.type === 'ordinal' ? ['few', 'one', 'two', 'other'] : ['one', 'other'];
    r.pluralCategories = PLURAL_ORDER.filter(function (c) { return cats.indexOf(c) >= 0; });
    r.roundingIncrement = s.roundingIncrement; r.roundingMode = s.roundingMode; r.roundingPriority = s.roundingPriority; r.trailingZeroDisplay = s.trailingZeroDisplay;
    return out(r);
});

/* ---- time zones ---- */
function nthSunday(y, mo, n) { /* UTC ms of 00:00 on the nth Sunday (n < 0: last) of month mo */
    if (n > 0) { var d1 = new Date(Date.UTC(y, mo, 1)).getUTCDay(); return Date.UTC(y, mo, 1 + ((7 - d1) % 7) + 7 * (n - 1)); }
    var last = new Date(Date.UTC(y, mo + 1, 0)), dl = last.getUTCDate() - last.getUTCDay();
    return Date.UTC(y, mo, dl);
}
var H = 3600000;
var RULES = {
    US: function (t, std) { var y = new Date(t + std * 60000).getUTCFullYear(); return t >= nthSunday(y, 2, 2) + 2 * H - std * 60000 && t < nthSunday(y, 10, 1) + 2 * H - (std + 60) * 60000; },
    EU: function (t) { var y = new Date(t).getUTCFullYear(); return t >= nthSunday(y, 2, -1) + H && t < nthSunday(y, 9, -1) + H; },
    AU: function (t, std) { var y = new Date(t + std * 60000).getUTCFullYear(); return t >= nthSunday(y, 9, 1) + 2 * H - std * 60000 || t < nthSunday(y, 3, 1) + 3 * H - (std + 60) * 60000; },
    NZ: function (t, std) { var y = new Date(t + std * 60000).getUTCFullYear(); return t >= nthSunday(y, 8, -1) + 2 * H - std * 60000 || t < nthSunday(y, 3, 1) + 3 * H - (std + 60) * 60000; }
};
/* name: [standard offset (minutes east), rule, short std, short dst, long std, long dst] */
var US_ = function (o, a, b, n) { return [o, 'US', a, b, n + ' Standard Time', n + ' Daylight Time']; };
var ZONES = {
    'UTC': [0, null, 'UTC', 'UTC', 'Coordinated Universal Time'],
    'America/New_York': US_(-300, 'EST', 'EDT', 'Eastern'), 'America/Detroit': US_(-300, 'EST', 'EDT', 'Eastern'), 'America/Toronto': US_(-300, 'EST', 'EDT', 'Eastern'),
    'America/Chicago': US_(-360, 'CST', 'CDT', 'Central'), 'America/Denver': US_(-420, 'MST', 'MDT', 'Mountain'), 'America/Phoenix': [-420, null, 'MST', 'MST', 'Mountain Standard Time'],
    'America/Los_Angeles': US_(-480, 'PST', 'PDT', 'Pacific'), 'America/Vancouver': US_(-480, 'PST', 'PDT', 'Pacific'), 'America/Anchorage': US_(-540, 'AKST', 'AKDT', 'Alaska'),
    'Pacific/Honolulu': [-600, null, 'HST', 'HST', 'Hawaii-Aleutian Standard Time'], 'America/Halifax': US_(-240, 'AST', 'ADT', 'Atlantic'),
    'America/Sao_Paulo': [-180, null], 'America/Argentina/Buenos_Aires': [-180, null], 'America/Mexico_City': [-360, null, 'CST', 'CST', 'Central Standard Time'], 'America/Bogota': [-300, null], 'America/Lima': [-300, null],
    'Europe/London': [0, 'EU', 'GMT', 'GMT+1', 'Greenwich Mean Time', 'British Summer Time'], 'Europe/Dublin': [0, 'EU', 'GMT', 'GMT+1', 'Greenwich Mean Time', 'Irish Standard Time'], 'Europe/Lisbon': [0, 'EU'],
    'Europe/Paris': [60, 'EU'], 'Europe/Berlin': [60, 'EU'], 'Europe/Madrid': [60, 'EU'], 'Europe/Rome': [60, 'EU'], 'Europe/Amsterdam': [60, 'EU'], 'Europe/Brussels': [60, 'EU'],
    'Europe/Vienna': [60, 'EU'], 'Europe/Zurich': [60, 'EU'], 'Europe/Stockholm': [60, 'EU'], 'Europe/Oslo': [60, 'EU'], 'Europe/Copenhagen': [60, 'EU'], 'Europe/Warsaw': [60, 'EU'], 'Europe/Prague': [60, 'EU'], 'Europe/Budapest': [60, 'EU'],
    'Europe/Athens': [120, 'EU'], 'Europe/Helsinki': [120, 'EU'], 'Europe/Kiev': [120, 'EU'], 'Europe/Kyiv': [120, 'EU'], 'Europe/Bucharest': [120, 'EU'], 'Europe/Istanbul': [180, null], 'Europe/Moscow': [180, null],
    'Africa/Cairo': [120, null], 'Africa/Johannesburg': [120, null], 'Africa/Lagos': [60, null], 'Africa/Nairobi': [180, null],
    'Asia/Dubai': [240, null], 'Asia/Karachi': [300, null], 'Asia/Kolkata': [330, null], 'Asia/Calcutta': [330, null], 'Asia/Dhaka': [360, null], 'Asia/Bangkok': [420, null], 'Asia/Jakarta': [420, null],
    'Asia/Shanghai': [480, null], 'Asia/Hong_Kong': [480, null], 'Asia/Singapore': [480, null], 'Asia/Taipei': [480, null], 'Asia/Manila': [480, null], 'Australia/Perth': [480, null],
    'Asia/Tokyo': [540, null], 'Asia/Seoul': [540, null], 'Australia/Brisbane': [600, null], 'Australia/Sydney': [600, 'AU'], 'Australia/Melbourne': [600, 'AU'], 'Australia/Adelaide': [570, 'AU'],
    'Pacific/Auckland': [720, 'NZ'], 'Asia/Jerusalem': [120, null], 'Asia/Tehran': [210, null], 'Asia/Kathmandu': [345, null]
};
var ZONE_ALIAS = { 'etc/utc': 'UTC', 'etc/gmt': 'UTC', 'gmt': 'UTC', 'utc': 'UTC', 'etc/uct': 'UTC', 'uct': 'UTC', 'etc/universal': 'UTC', 'etc/zulu': 'UTC', 'universal': 'UTC', 'zulu': 'UTC', 'etc/greenwich': 'UTC', 'etc/gmt0': 'UTC', 'etc/gmt+0': 'UTC', 'etc/gmt-0': 'UTC' };
var ZONE_LC = {}; for (var zk in ZONES) ZONE_LC[zk.toLowerCase()] = zk;
function localStd() { var y = new Date().getFullYear(); return -Math.max(new Date(y, 0, 1).getTimezoneOffset(), new Date(y, 6, 1).getTimezoneOffset()); }
var LOCAL_NAMES = { '-480': 'America/Los_Angeles', '-420': 'America/Denver', '-360': 'America/Chicago', '-300': 'America/New_York', '-240': 'America/Halifax', '-600': 'Pacific/Honolulu', '-540': 'America/Anchorage',
    '-180': 'America/Sao_Paulo', '0': 'UTC', '60': 'Europe/Berlin', '120': 'Europe/Athens', '180': 'Europe/Moscow', '240': 'Asia/Dubai', '300': 'Asia/Karachi', '330': 'Asia/Kolkata', '420': 'Asia/Bangkok',
    '480': 'Asia/Shanghai', '540': 'Asia/Tokyo', '600': 'Australia/Sydney', '720': 'Pacific/Auckland' };
function localZoneName() { var o = localStd(); if (LOCAL_NAMES[o]) return LOCAL_NAMES[o]; var h = -o / 60; return h === Math.trunc(h) ? 'Etc/GMT' + (h >= 0 ? '+' : '') + h : 'UTC'; }
function canonZone(tz) {
    tz = String(tz);
    var lc = tz.toLowerCase();
    if (ZONE_ALIAS[lc]) return 'UTC';
    if (ZONE_LC[lc]) return ZONE_LC[lc];
    var m = /^etc\/gmt([+-])(\d{1,2})$/.exec(lc);
    if (m && +m[2] <= (m[1] === '-' ? 14 : 12)) return 'Etc/GMT' + m[1] + (+m[2]);
    m = /^([+-])(\d{2}):?(\d{2})$/.exec(tz);
    if (m && +m[2] < 24 && +m[3] < 60) return m[1] + m[2] + ':' + m[3];
    if (/^[A-Za-z]+(?:\/[A-Za-z0-9_+\-]+)+$/.test(tz)) return tz.split('/').map(function (p) { return p; }).join('/');
    throw RE('Invalid time zone specified: ' + tz);
}
/* offset (minutes east of UTC) of zone at UTC ms t; dst flag */
function zoneOffset(zone, t) {
    if (zone === null) return { off: -new Date(t).getTimezoneOffset(), dst: -new Date(t).getTimezoneOffset() !== localStd(), local: true };
    var z = ZONES[zone];
    if (z) { var dst = !!(z[1] && RULES[z[1]](t, z[0])); return { off: z[0] + (dst ? 60 : 0), dst: dst }; }
    var m = /^Etc\/GMT([+-])(\d+)$/.exec(zone);
    if (m) return { off: (m[1] === '+' ? -1 : 1) * 60 * m[2], dst: false };
    m = /^([+-])(\d{2}):(\d{2})$/.exec(zone);
    if (m) return { off: (m[1] === '-' ? -1 : 1) * (60 * m[2] + +m[3]), dst: false };
    return { off: 0, dst: false };
}
function gmt(off, long) {
    if (!off) return 'GMT';
    var a = Math.abs(off), h = Math.floor(a / 60), mi = a % 60, sg = off < 0 ? '-' : '+';
    if (long) return 'GMT' + sg + String(h).padStart(2, '0') + ':' + String(mi).padStart(2, '0');
    return 'GMT' + sg + h + (mi ? ':' + String(mi).padStart(2, '0') : '');
}
function zoneName(zone, zo, style) {
    if (style === 'shortOffset') return zo.off ? gmt(zo.off, false) : 'GMT+0';
    if (style === 'longOffset') return gmt(zo.off, true);
    var nm = zone === null ? localZoneName() : zone, z = ZONES[nm];
    if (zone === null && z && z[0] !== localStd()) z = null;
    var long = style === 'long' || style === 'longGeneric';
    if (z && z.length > 2) {
        if (style === 'shortGeneric' && z[1] === 'US') return z[2][0] + 'T';
        if (style === 'longGeneric' && z[4]) return z[4].replace(' Standard', '');
        var v = long ? (zo.dst ? z[5] : z[4]) : (zo.dst ? z[3] : z[2]);
        if (v) return v;
    }
    if (nm === 'UTC') return long ? 'Coordinated Universal Time' : 'UTC';
    return gmt(zo.off, long);
}

/* ---- DateTimeFormat ---- */
var MONTHS = ['January', 'February', 'March', 'April', 'May', 'June', 'July', 'August', 'September', 'October', 'November', 'December'];
var DAYS = ['Sunday', 'Monday', 'Tuesday', 'Wednesday', 'Thursday', 'Friday', 'Saturday'];
var DT_FIELDS = ['weekday', 'era', 'year', 'month', 'day', 'dayPeriod', 'hour', 'minute', 'second', 'fractionalSecondDigits', 'timeZoneName'];
function pad2(n) { return n < 10 ? '0' + n : String(n); }
var temporalSlot = null, temporalOps = null;
/* a Temporal object: its epoch milliseconds (plain types: their wall time, read as UTC) */
function temporalTime(d) {
    var s = temporalSlot && temporalSlot(d);
    if (!s) return undefined;
    if (s.kind === 'Instant' || s.kind === 'ZonedDateTime') return Number(s.epochNs / 1000000n);
    if (s.kind === 'Duration') throw TE('Duration is not a date');
    var date = s.date || (s.dt && s.dt.date) || { year: 1970, month: 1, day: 1 }, time = s.time || (s.dt && s.dt.time) || { hour: 0, minute: 0, second: 0, millisecond: 0 };
    return Date.UTC(date.year, date.month - 1, date.day, time.hour, time.minute, time.second, time.millisecond) + 0;
}
function toTime(d) {
    var tt = temporalTime(d);
    if (tt !== undefined) return tt;
    var t = d === undefined ? Date.now() : (d instanceof Date ? d.getTime() : Number(d));
    if (!isFinite(t) || Math.abs(t) > 8.64e15) throw RE('Invalid time value');
    return Math.trunc(t) + 0;
}
function fields(s, t) {
    var zo = zoneOffset(s.timeZone, t), d;
    if (zo.local) { d = new Date(t); return { zo: zo, y: d.getFullYear(), mo: d.getMonth(), da: d.getDate(), wd: d.getDay(), h: d.getHours(), mi: d.getMinutes(), se: d.getSeconds(), ms: d.getMilliseconds() }; }
    d = new Date(t + zo.off * 60000);
    return { zo: zo, y: d.getUTCFullYear(), mo: d.getUTCMonth(), da: d.getUTCDate(), wd: d.getUTCDay(), h: d.getUTCHours(), mi: d.getUTCMinutes(), se: d.getUTCSeconds(), ms: d.getUTCMilliseconds() };
}
function dtPartsJS(s, t) {
    var f = fields(s, t), P = [];
    function lit(v) { if (P.length && P[P.length - 1].type === 'literal') P[P.length - 1].value += v; else P.push({ type: 'literal', value: v }); }
    function put(type, v) { P.push({ type: type, value: String(v) }); }
    var o = s;
    if (s.dateStyle || s.timeStyle) {
        var ds = s.dateStyle, ts = s.timeStyle;
        o = {};
        if (ds === 'full') { o.weekday = 'long'; o.month = 'long'; o.day = 'numeric'; o.year = 'numeric'; }
        else if (ds === 'long') { o.month = 'long'; o.day = 'numeric'; o.year = 'numeric'; }
        else if (ds === 'medium') { o.month = 'short'; o.day = 'numeric'; o.year = 'numeric'; }
        else if (ds === 'short') { o.month = 'numeric'; o.day = 'numeric'; o.year = '2-digit'; }
        if (ts) { o.hour = 'numeric'; o.minute = '2-digit'; if (ts !== 'short') o.second = '2-digit'; if (ts === 'long') o.timeZoneName = 'short'; if (ts === 'full') o.timeZoneName = 'long'; }
        o.hourCycle = s.hourCycle; o.joinAt = ds === 'full' || ds === 'long';
    }
    var yr = f.y, bc = yr <= 0, yv = bc ? 1 - yr : yr;
    var yStr = o.year === '2-digit' ? pad2(((yv % 100) + 100) % 100) : String(yv);
    var hasDate = o.weekday || o.year || o.month || o.day || o.era;
    var textMonth = o.month === 'long' || o.month === 'short' || o.month === 'narrow';
    if (hasDate) {
        var M = o.month === 'long' ? MONTHS[f.mo] : o.month === 'short' ? MONTHS[f.mo].slice(0, 3) : o.month === 'narrow' ? MONTHS[f.mo][0] : o.month === '2-digit' ? pad2(f.mo + 1) : String(f.mo + 1);
        var D = o.day === '2-digit' ? pad2(f.da) : String(f.da);
        var W = o.weekday === 'long' ? DAYS[f.wd] : o.weekday === 'short' ? DAYS[f.wd].slice(0, 3) : o.weekday ? DAYS[f.wd][0] : null;
        var E = o.era ? (o.era === 'long' ? (bc ? 'Before Christ' : 'Anno Domini') : o.era === 'narrow' ? (bc ? 'B' : 'A') : (bc ? 'BC' : 'AD')) : null;
        if (W) { put('weekday', W); if (o.month || o.day || o.year) lit(', '); }
        if (textMonth) {
            if (o.month) put('month', M);
            if (o.day) { if (o.month) lit(' '); put('day', D); }
            if (o.year) { if (o.month || o.day) lit(o.day ? ', ' : ' '); put('year', yStr); }
            if (E) { lit(' '); put('era', E); }
        } else {
            var first = true;
            if (o.month) { put('month', M); first = false; }
            if (o.day) { if (!first) lit('/'); put('day', D); first = false; }
            if (o.year) { if (!first) lit('/'); put('year', yStr); first = false; }
            if (E) { if (!first) lit(' '); put('era', E); }
        }
    }
    var hasTime = o.hour || o.minute || o.second || o.fractionalSecondDigits || o.dayPeriod;
    if (hasTime) {
        if (hasDate) lit(o.joinAt || (textMonth && o.month === 'long' && o.day && !o.weekday && !s.dateStyle) ? ' at ' : ', ');
        var hc = o.hourCycle || 'h12', h12 = hc === 'h12' || hc === 'h11';
        if (o.hour) {
            var h = f.h;
            if (hc === 'h12') h = h % 12 || 12; else if (hc === 'h11') h = h % 12; else if (hc === 'h24') h = h || 24;
            put('hour', o.hour === '2-digit' || (!h12 && (o.minute || o.second)) ? pad2(h) : String(h));
        }
        if (o.minute) { if (o.hour) lit(':'); put('minute', o.hour || o.minute === '2-digit' || o.second ? pad2(f.mi) : String(f.mi)); }
        if (o.second) { if (o.hour || o.minute) lit(':'); put('second', o.hour || o.minute || o.second === '2-digit' ? pad2(f.se) : String(f.se)); }
        if (o.fractionalSecondDigits) { if (o.second) lit('.'); put('fractionalSecond', String(f.ms).padStart(3, '0').slice(0, o.fractionalSecondDigits)); }
        if (o.hour && h12) { lit(' '); put('dayPeriod', f.h < 12 ? 'AM' : 'PM'); }
        else if (o.dayPeriod && !o.hour) {
            var hp = f.h, dp = hp >= 6 && hp < 12 ? 'in the morning' : hp === 12 && f.mi === 0 ? 'noon' : hp >= 12 && hp < 18 ? 'in the afternoon' : hp >= 18 && hp < 21 ? 'in the evening' : 'at night';
            if (P.length) lit(' ');
            put('dayPeriod', dp);
        }
    }
    if (o.timeZoneName) { if (P.length) lit(hasDate && !hasTime ? ', ' : ' '); put('timeZoneName', zoneName(s.timeZone, f.zo, o.timeZoneName)); }
    return P;
}
var DT_TABLE = [['weekday', ['narrow', 'short', 'long']], ['era', ['narrow', 'short', 'long']], ['year', ['2-digit', 'numeric']],
    ['month', ['2-digit', 'numeric', 'narrow', 'short', 'long']], ['day', ['2-digit', 'numeric']], ['dayPeriod', ['narrow', 'short', 'long']],
    ['hour', ['2-digit', 'numeric']], ['minute', ['2-digit', 'numeric']], ['second', ['2-digit', 'numeric']], ['fractionalSecondDigits', null],
    ['timeZoneName', ['short', 'long', 'shortOffset', 'longOffset', 'shortGeneric', 'longGeneric']]];
var DT_CALENDARS = ['buddhist', 'chinese', 'coptic', 'dangi', 'ethioaa', 'ethiopic', 'gregory', 'hebrew', 'indian', 'islamic', 'islamic-civil', 'islamic-rgsa',
    'islamic-tbla', 'islamic-umalqura', 'iso8601', 'japanese', 'persian', 'roc'];
var DT_CAL_ALIAS = { islamicc: 'islamic-civil', 'ethiopic-amete-alem': 'ethioaa', gregorian: 'gregory' };
function dtCal(c) { if (c === undefined) return undefined; c = c.toLowerCase(); c = DT_CAL_ALIAS[c] || c; return DT_CALENDARS.indexOf(c) >= 0 ? c : undefined; }
var DATE_KEYS = ['weekday', 'year', 'month', 'day'], TIME_KEYS = ['dayPeriod', 'hour', 'minute', 'second', 'fractionalSecondDigits'];
var TZ_IANA_PRIMARY = { 'Asia/Calcutta': 'Asia/Kolkata', 'Asia/Katmandu': 'Asia/Kathmandu', 'Asia/Saigon': 'Asia/Ho_Chi_Minh', 'Asia/Rangoon': 'Asia/Yangon',
    'Atlantic/Faeroe': 'Atlantic/Faroe', 'Europe/Kiev': 'Europe/Kyiv', 'America/Buenos_Aires': 'America/Argentina/Buenos_Aires', 'America/Catamarca': 'America/Argentina/Catamarca',
    'America/Cordoba': 'America/Argentina/Cordoba', 'America/Jujuy': 'America/Argentina/Jujuy', 'America/Mendoza': 'America/Argentina/Mendoza',
    'America/Indianapolis': 'America/Indiana/Indianapolis', 'America/Louisville': 'America/Kentucky/Louisville', 'Pacific/Truk': 'Pacific/Chuuk', 'Pacific/Ponape': 'Pacific/Pohnpei',
    'Pacific/Enderbury': 'Pacific/Kanton', 'America/Godthab': 'America/Nuuk', 'Asia/Ulan_Bator': 'Asia/Ulaanbaatar', 'Etc/UTC': 'UTC', 'Etc/GMT': 'UTC', 'GMT': 'UTC', 'Etc/UCT': 'UTC',
    'Etc/Universal': 'UTC', 'Etc/Zulu': 'UTC', 'Etc/Greenwich': 'UTC', 'Etc/GMT0': 'UTC', 'Etc/GMT+0': 'UTC', 'Etc/GMT-0': 'UTC', 'GMT0': 'UTC', 'GMT+0': 'UTC', 'GMT-0': 'UTC', 'UCT': 'UTC',
    'Universal': 'UTC', 'Zulu': 'UTC', 'Greenwich': 'UTC' };
var TZ_IDS_LC = null;
function dtTimeZone(tz) {
    if (/^[+-]/.test(tz)) {
        var m = /^([+-])(\d{2})(?::?(\d{2}))?$/.exec(tz);
        if (!m || +m[2] > 23 || (m[3] !== undefined && +m[3] > 59)) throw RE('Invalid time zone specified: ' + tz);
        return m[1] + m[2] + ':' + (m[3] || '00');
    }
    if (!TZ_IDS_LC) {
        TZ_IDS_LC = {};
        var ids = ICU ? ICU.tzIds() : Object.keys(ZONES).concat(['UTC']);
        for (var i = 0; i < ids.length; i++) TZ_IDS_LC[ids[i].toLowerCase()] = ids[i];
        ['UTC', 'Etc/UTC', 'Etc/GMT', 'GMT'].forEach(function (z) { TZ_IDS_LC[z.toLowerCase()] = z; });
    }
    var id = TZ_IDS_LC[tz.toLowerCase()];
    if (!id) throw RE('Invalid time zone specified: ' + tz);
    var c = ICU && ICU.tzCanonical(id), p = c ? c[0] : id;
    return TZ_IANA_PRIMARY[p] || TZ_IANA_PRIMARY[id] || p;
}
function dtDefaultTimeZone() { try { return dtTimeZone(localZoneName()); } catch (e) { return 'UTC'; } }
var STYLE_CODE = { full: 0, long: 1, medium: 2, short: 3 };
var HC_CHAR = { h11: 'K', h12: 'h', h23: 'H', h24: 'k' };
function skeletonFrom(f, hc) {
    var k = '';
    var w = { narrow: 'EEEEE', short: 'EEE', long: 'EEEE' }, e = { narrow: 'GGGGG', short: 'G', long: 'GGGG' };
    if (f.weekday) k += w[f.weekday];
    if (f.era) k += e[f.era];
    if (f.year) k += f.year === '2-digit' ? 'yy' : 'y';
    if (f.month) k += { '2-digit': 'MM', numeric: 'M', narrow: 'MMMMM', short: 'MMM', long: 'MMMM' }[f.month];
    if (f.day) k += f.day === '2-digit' ? 'dd' : 'd';
    if (f.dayPeriod) k += { narrow: 'BBBBB', short: 'B', long: 'BBBB' }[f.dayPeriod];
    if (f.hour) { var hch = HC_CHAR[hc] || 'j'; k += f.hour === '2-digit' ? hch + hch : hch; }
    if (f.minute) k += f.minute === '2-digit' ? 'mm' : 'm';
    if (f.second) k += f.second === '2-digit' ? 'ss' : 's';
    if (f.fractionalSecondDigits) k += 'S'.repeat(f.fractionalSecondDigits);
    if (f.timeZoneName) k += { short: 'z', long: 'zzzz', shortOffset: 'O', longOffset: 'OOOO', shortGeneric: 'v', longGeneric: 'vvvv' }[f.timeZoneName];
    return k;
}
/* the letters of a pattern (quoted text skipped): [[char, count], ...] */
function patternFields(p) {
    var out = [], i = 0;
    while (i < p.length) {
        var c = p.charAt(i);
        if (c === "'") { var j = p.indexOf("'", i + 1); if (j < 0) break; i = j + 1; continue; }
        if (/[A-Za-z]/.test(c)) { var n = 1; while (p.charAt(i + n) === c) n++; out.push([c, n]); i += n; continue; }
        i++;
    }
    return out;
}
function fixHourCycle(p, hc) {
    var ch = HC_CHAR[hc];
    if (!ch) return p;
    var out = '', i = 0, inQ = false;
    for (; i < p.length; i++) {
        var c = p.charAt(i);
        if (c === "'") inQ = !inQ;
        if (!inQ && (c === 'h' || c === 'H' || c === 'k' || c === 'K')) out += ch; else out += c;
    }
    if (hc === 'h23' || hc === 'h24') out = out.replace(/\s*\ba\b\s*/g, function (m) { return /^\s/.test(m) && /\s$/.test(m) ? ' ' : ''; }).replace(/\s+$/, '');
    return out;
}
function resolvedFromPattern(p) {
    var r = {}, fs = patternFields(p);
    for (var i = 0; i < fs.length; i++) {
        var c = fs[i][0], n = fs[i][1];
        switch (c) {
        case 'G': r.era = n === 4 ? 'long' : n === 5 ? 'narrow' : 'short'; break;
        case 'y': case 'r': case 'U': if (!r.year) r.year = n === 2 && c === 'y' ? '2-digit' : 'numeric'; break;
        case 'M': case 'L': r.month = n === 1 ? 'numeric' : n === 2 ? '2-digit' : n === 3 ? 'short' : n === 4 ? 'long' : 'narrow'; break;
        case 'd': r.day = n === 2 ? '2-digit' : 'numeric'; break;
        case 'E': case 'c': case 'e': if (c === 'E' || n >= 3) r.weekday = n === 4 ? 'long' : n === 5 ? 'narrow' : 'short'; break;
        case 'B': case 'b': r.dayPeriod = n === 4 ? 'long' : n === 5 ? 'narrow' : 'short'; break;
        case 'h': case 'H': case 'k': case 'K':
            r.hour = n === 2 ? '2-digit' : 'numeric';
            r.hourCycle = c === 'h' ? 'h12' : c === 'H' ? 'h23' : c === 'K' ? 'h11' : 'h24';
            break;
        case 'm': r.minute = n === 2 ? '2-digit' : 'numeric'; break;
        case 's': r.second = n === 2 ? '2-digit' : 'numeric'; break;
        case 'S': r.fractionalSecondDigits = n; break;
        case 'z': r.timeZoneName = n === 4 ? 'long' : 'short'; break;
        case 'O': r.timeZoneName = n === 4 ? 'longOffset' : 'shortOffset'; break;
        case 'v': r.timeZoneName = n === 4 ? 'longGeneric' : 'shortGeneric'; break;
        case 'V': case 'X': case 'x': case 'Z': r.timeZoneName = 'shortOffset'; break;
        }
    }
    return r;
}
function DateTimeFormatImpl(locales, options, required, defaults) {
    var reqLocales = canonList(locales), o = coerceOptions(options), s = nullo({});
    getOption(o, 'localeMatcher', 'string', ['lookup', 'best fit'], 'best fit');
    var calendar = getOption(o, 'calendar', 'string', null, undefined);
    if (calendar !== undefined && !TYPE_SEQ.test(calendar)) throw RE('Invalid calendar ' + calendar);
    var nu = getOption(o, 'numberingSystem', 'string', null, undefined);
    if (nu !== undefined && !TYPE_SEQ.test(nu)) throw RE('Invalid numberingSystem ' + nu);
    var hour12 = getOption(o, 'hour12', 'boolean', null, undefined);
    var hourCycle = getOption(o, 'hourCycle', 'string', ['h11', 'h12', 'h23', 'h24'], undefined);
    if (hour12 !== undefined) hourCycle = null;
    /* ResolveLocale: ca, hc, nu */
    var req = reqLocales.length ? reqLocales[0] : DEFAULT_LOCALE, base = baseLocale(req), ext = [];
    var kca = dtCal(uKeyword(req, 'ca')), kno = uKeyword(req, 'nu'), khc = uKeyword(req, 'hc');
    if (kno !== undefined && NUMBERING_SYSTEMS.indexOf(kno) < 0) kno = undefined;
    if (khc !== undefined && !HC_CHAR[khc]) khc = undefined;
    var ca = kca || 'gregory';
    if (kca) ext.push('ca-' + kca);
    var oca = calendar === undefined ? undefined : dtCal(calendar);
    if (oca !== undefined) { if (oca !== kca && kca) ext = ext.filter(function (x) { return x.indexOf('ca-') !== 0; }); ca = oca; }
    var hcK = khc;
    if (khc) ext.push('hc-' + khc);
    if (hourCycle === null) { ext = ext.filter(function (x) { return x.indexOf('hc-') !== 0; }); hcK = undefined; }
    else if (hourCycle !== undefined) { if (hourCycle !== khc && khc) ext = ext.filter(function (x) { return x.indexOf('hc-') !== 0; }); hcK = hourCycle; }
    var numbering = kno || 'latn';
    if (kno) ext.push('nu-' + kno);
    if (nu !== undefined && NUMBERING_SYSTEMS.indexOf(nu.toLowerCase()) >= 0) { var ol = nu.toLowerCase(); if (ol !== kno && kno) ext = ext.filter(function (x) { return x.indexOf('nu-') !== 0; }); numbering = ol; }
    s.locale = base + (ext.length ? '-u-' + ext.join('-') : '');
    s.base = base; s.calendar = ca; s.numberingSystem = numbering;
    var tz = o.timeZone;
    if (tz === undefined) tz = dtDefaultTimeZone();
    else { if (typeof tz === 'symbol') throw TE('Cannot convert a Symbol to a string'); tz = dtTimeZone(String(tz)); }
    s.timeZone = tz;
    var f = {}, explicit = false;
    for (var i = 0; i < DT_TABLE.length; i++) {
        var p = DT_TABLE[i][0], v;
        if (p === 'fractionalSecondDigits') v = getNumberOption(o, p, 1, 3, undefined);
        else v = getOption(o, p, 'string', DT_TABLE[i][1], undefined);
        f[p] = v;
        if (v !== undefined) explicit = true;
    }
    getOption(o, 'formatMatcher', 'string', ['basic', 'best fit'], 'best fit');
    var ds = getOption(o, 'dateStyle', 'string', ['full', 'long', 'medium', 'short'], undefined);
    var ts = getOption(o, 'timeStyle', 'string', ['full', 'long', 'medium', 'short'], undefined);
    s.requested = Object.assign({}, f); s.explicit = explicit; s.hour12 = hour12; s.hourCycleOpt = hcK; s.required = required; s.defaults = defaults;
    if (ds !== undefined || ts !== undefined) {
        if (explicit) throw TE("Can't set option fields when dateStyle or timeStyle is used");
        if (required === 'date' && ts !== undefined) throw TE('Invalid option : timeStyle');
        if (required === 'time' && ds !== undefined) throw TE('Invalid option : dateStyle');
        s.dateStyle = ds; s.timeStyle = ts;
    } else {
        var need = true;
        if (required === 'date' || required === 'any') for (var a = 0; a < DATE_KEYS.length; a++) if (f[DATE_KEYS[a]] !== undefined) need = false;
        if (required === 'time' || required === 'any') for (var b = 0; b < TIME_KEYS.length; b++) if (f[TIME_KEYS[b]] !== undefined) need = false;
        if (need && (defaults === 'date' || defaults === 'all')) { f.year = f.month = f.day = 'numeric'; }
        if (need && (defaults === 'time' || defaults === 'all')) { f.hour = f.minute = f.second = 'numeric'; }
    }
    s.format = makeFormat(s, f, ds, ts);
    return s;
}
/* hour cycle of a format: hour12 / hourCycle option or keyword / locale default */
function dtHourCycle(s) {
    var dflt = (ICU && ICU.dtHourCycle(s.base)) || 'h12';
    if (s.hour12 === true) return dflt === 'h11' || dflt === 'h23' ? 'h11' : 'h12';
    if (s.hour12 === false) return 'h23';
    return s.hourCycleOpt || dflt;
}
/* { pattern, skeleton, fields } for component options f or styles */
function makeFormat(s, f, ds, ts) {
    var hc = dtHourCycle(s), pattern = null, skeleton;
    var icuLoc = icuLocale(s);
    if (ds !== undefined || ts !== undefined) {
        if (ICU) pattern = ICU.dtPattern(icuLoc, null, ds === undefined ? -1 : STYLE_CODE[ds], ts === undefined ? -1 : STYLE_CODE[ts]);
        if (pattern && ts !== undefined) pattern = fixHourCycle(pattern, hc);
        skeleton = pattern ? patternFields(pattern).map(function (x) { return x[0].repeat(x[1]); }).join('') : '';
    } else {
        skeleton = skeletonFrom(f, hc);
        if (ICU) pattern = ICU.dtPattern(icuLoc, skeleton);
        if (pattern && f.hour) pattern = fixHourCycle(pattern, hc);
    }
    var fields = pattern ? resolvedFromPattern(pattern) : f;
    if (!fields.hour) delete fields.hourCycle;
    return { pattern: pattern, skeleton: skeleton, fields: fields, f: f, ds: ds, ts: ts, hc: hc };
}
function icuLocale(s) {
    var kw = [];
    if (s.calendar && s.calendar !== 'gregory') kw.push('calendar=' + s.calendar);
    if (s.numberingSystem && s.numberingSystem !== 'latn') kw.push('numbers=' + s.numberingSystem);
    return s.base.replace(/-/g, '_') + (kw.length ? '@' + kw.join(';') : '');
}
function icuTZ(tz) { return /^[+-]/.test(tz) ? 'GMT' + tz : tz; }
var DT_FIELD = { 0: 'era', 1: 'year', 2: 'month', 3: 'day', 4: 'hour', 5: 'hour', 6: 'minute', 7: 'second', 8: 'fractionalSecond', 9: 'weekday', 14: 'dayPeriod', 15: 'hour', 16: 'hour',
    17: 'timeZoneName', 18: 'year', 19: 'weekday', 20: 'year', 23: 'timeZoneName', 24: 'timeZoneName', 25: 'weekday', 26: 'month', 27: 'quarter', 28: 'quarter', 29: 'timeZoneName',
    30: 'yearName', 31: 'timeZoneName', 32: 'timeZoneName', 33: 'timeZoneName', 34: 'relatedYear', 35: 'dayPeriod', 36: 'dayPeriod' };
function dtIcuParts(r, range) {
    var str = r[0], n = str.length, types = new Array(n), src = null, i, j;
    for (i = 0; i < n; i++) types[i] = 'literal';
    if (range) { src = new Array(n); for (i = 0; i < n; i++) src[i] = 'shared'; }
    for (i = 1; i < r.length; i += 4) {
        var cat = r[i], fld = r[i + 1], a = r[i + 2], b = r[i + 3];
        if (cat === 0x1005) { if (src) for (j = a; j < b; j++) src[j] = fld === 0 ? 'startRange' : 'endRange'; continue; }
        if (cat !== 1 && !(cat === 0 && !range)) continue;
        var t = DT_FIELD[fld] || 'literal';
        for (j = a; j < b; j++) types[j] = t;
    }
    var parts = [];
    for (i = 0; i < n;) {
        j = i + 1;
        while (j < n && types[j] === types[i] && (!src || src[j] === src[i]) && types[i] === 'literal') j++;
        if (types[i] !== 'literal') while (j < n && types[j] === types[i] && (!src || src[j] === src[i])) j++;
        var p = { type: types[i], value: str.slice(i, j) };
        if (src) p.source = src[i];
        parts.push(p);
        i = j;
    }
    return parts;
}
/* ---- values: Dates (time values) and Temporal objects ---- */
var T_FIELDS = { PlainDate: ['weekday', 'era', 'year', 'month', 'day'], PlainYearMonth: ['era', 'year', 'month'], PlainMonthDay: ['month', 'day'],
    PlainTime: ['dayPeriod', 'hour', 'minute', 'second', 'fractionalSecondDigits'], PlainDateTime: ['weekday', 'era', 'year', 'month', 'day', 'dayPeriod', 'hour', 'minute', 'second', 'fractionalSecondDigits'] };
var T_DEFAULTS = { PlainDate: ['year', 'month', 'day'], PlainYearMonth: ['year', 'month'], PlainMonthDay: ['month', 'day'], PlainTime: ['hour', 'minute', 'second'],
    PlainDateTime: ['year', 'month', 'day', 'hour', 'minute', 'second'] };
function temporalFormat(s, kind) {
    s.tformats = s.tformats || {};
    if (s.tformats[kind]) return s.tformats[kind];
    var fmt;
    if (kind === 'Instant') fmt = s.instantFormat || (s.instantFormat = instantFormat(s));
    else if (s.format.ds !== undefined || s.format.ts !== undefined) {
        var ds = s.format.ds, ts = s.format.ts;
        if (kind === 'PlainDate' || kind === 'PlainYearMonth' || kind === 'PlainMonthDay') { if (ds === undefined) throw TE('timeStyle conflicts with ' + kind); ts = undefined; }
        else if (kind === 'PlainTime') { if (ts === undefined) throw TE('dateStyle conflicts with PlainTime'); ds = undefined; }
        if (kind === 'PlainYearMonth' || kind === 'PlainMonthDay') {
            var full = makeFormat(s, {}, ds, undefined), keep = T_FIELDS[kind], ff = {};
            for (var k in full.fields) if (keep.indexOf(k) >= 0) ff[k] = full.fields[k];
            fmt = makeFormat(s, ff);
        } else fmt = makeFormat(s, {}, ds, ts);
    } else {
        var req = s.requested, allow = T_FIELDS[kind], f = {}, any = false;
        for (var i = 0; i < allow.length; i++) if (req[allow[i]] !== undefined) { f[allow[i]] = req[allow[i]]; any = true; }
        if (!any) {
            if (s.explicit) {
                /* (explicit fields, none of them this type's) */
                var other = false;
                for (var j = 0; j < DT_TABLE.length; j++) { var p = DT_TABLE[j][0]; if (req[p] !== undefined && p !== 'timeZoneName' && p !== 'era') other = true; }
                if (other) throw TE('the requested fields do not apply to a ' + kind);
            }
            T_DEFAULTS[kind].forEach(function (x) { f[x] = 'numeric'; });
            if (req.era && allow.indexOf('era') >= 0) f.era = req.era;
        }
        fmt = makeFormat(s, f);
    }
    s.tformats[kind] = fmt;
    return fmt;
}
function instantFormat(s) {
    if (s.format.ds !== undefined || s.format.ts !== undefined) return s.format;
    var f = {}, any = false;
    for (var i = 0; i < DT_TABLE.length; i++) { var p = DT_TABLE[i][0]; if (s.requested[p] !== undefined) { f[p] = s.requested[p]; if (p !== 'timeZoneName' && p !== 'era') any = true; } }
    if (!any) { f.year = f.month = f.day = 'numeric'; f.hour = f.minute = f.second = 'numeric'; }
    return makeFormat(s, f);
}
/* { ms, fmt, tz } to format x with */
function dtValue(s, x) {
    var ts = temporalSlot && temporalSlot(x);
    if (ts) {
        var kind = ts.kind;
        if (kind === 'ZonedDateTime') throw TE('use ZonedDateTime.prototype.toLocaleString');
        if (kind === 'Duration') throw TE('a Duration is not a date');
        if (kind === 'Instant') return { ms: Number(ts.epochNs / 1000000n) - (ts.epochNs < 0n && ts.epochNs % 1000000n !== 0n ? 1 : 0), fmt: temporalFormat(s, 'Instant'), tz: s.timeZone, kind: kind };
        var cal = ts.calendar;
        if (kind === 'PlainYearMonth' || kind === 'PlainMonthDay') { if (cal !== s.calendar) throw RE('calendar mismatch'); }
        else if (cal !== undefined && cal !== 'iso8601' && cal !== s.calendar) throw RE('calendar mismatch');
        var date = ts.date || (ts.dt && ts.dt.date) || { year: 1970, month: 1, day: 1 };
        var t = ts.time || (ts.dt && ts.dt.time) || { hour: 12, minute: 0, second: 0, millisecond: 0 };
        var d = new Date(0);
        d.setUTCFullYear(date.year, date.month - 1, date.day);
        d.setUTCHours(t.hour, t.minute, t.second, t.millisecond);
        return { ms: d.getTime(), fmt: temporalFormat(s, kind), tz: 'UTC', kind: kind };
    }
    var v;
    if (x === undefined) v = Date.now();
    else { if (typeof x === 'bigint') throw TE('Cannot convert a BigInt to a number'); if (typeof x === 'symbol') throw TE('Cannot convert a Symbol to a number'); v = +x; }
    if (!isFinite(v) || Math.abs(v) > 8.64e15) throw RE('Invalid time value');
    return { ms: Math.trunc(v) + 0, fmt: s.format, tz: s.timeZone, kind: 'Date' };
}
function dtFormatParts(s, x) {
    var v = dtValue(s, x);
    if (ICU && v.fmt.pattern) {
        var r = ICU.dtFormat(icuLocale(s), v.fmt.pattern, icuTZ(v.tz), v.ms);
        if (r) return dtIcuParts(r, false);
    }
    var old = Object.assign({}, s, v.fmt.f || {}, { timeZone: v.tz === 'UTC' ? 'UTC' : s.timeZone, hourCycle: v.fmt.hc, dateStyle: v.fmt.ds, timeStyle: v.fmt.ts });
    return dtPartsJS(old, v.ms);
}
function dtRangeParts(s, a, b) {
    if (a === undefined || b === undefined) throw TE('startDate or endDate is undefined');
    var x = dtValue(s, a), y = dtValue(s, b);
    if (x.kind !== y.kind) throw TE('startDate and endDate are of different types');
    if (ICU && x.fmt.skeleton) {
        var r = ICU.dtInterval(icuLocale(s), x.fmt.skeleton, icuTZ(x.tz), x.ms, y.ms);
        if (r) return dtIcuParts(r, true);
    }
    var p = dtFormatParts(s, a).map(function (q) { q.source = 'startRange'; return q; });
    p.push({ type: 'literal', value: ' – ', source: 'shared' });
    return p.concat(dtFormatParts(s, b).map(function (q) { q.source = 'endRange'; return q; }));
}
var DateTimeFormat = klass('DateTimeFormat', function (l, o) { return DateTimeFormatImpl(l, o, 'any', 'date'); }, 0, false);
boundGetter(DateTimeFormat.prototype, 'format', DateTimeFormat, 1, function (d) { return join(dtFormatParts(st(this, DateTimeFormat), d)); });
method(DateTimeFormat.prototype, 'formatToParts', 1, function (d) { return dtFormatParts(st(this, DateTimeFormat), d); });
method(DateTimeFormat.prototype, 'formatRange', 2, function (a, b) { return join(dtRangeParts(st(this, DateTimeFormat), a, b)); });
method(DateTimeFormat.prototype, 'formatRangeToParts', 2, function (a, b) { return dtRangeParts(st(this, DateTimeFormat), a, b); });
method(DateTimeFormat.prototype, 'resolvedOptions', 0, function () {
    var s = st(this, DateTimeFormat), r = nullo({ locale: s.locale, calendar: s.calendar, numberingSystem: s.numberingSystem, timeZone: s.timeZone });
    var fl = s.format.fields;
    if (fl.hourCycle) { r.hourCycle = fl.hourCycle; r.hour12 = fl.hourCycle === 'h11' || fl.hourCycle === 'h12'; }
    if (s.format.ds === undefined && s.format.ts === undefined) {
        for (var i = 0; i < DT_TABLE.length; i++) { var k = DT_TABLE[i][0]; if (fl[k] !== undefined) r[k] = fl[k]; }
    } else {
        if (s.format.ds !== undefined) r.dateStyle = s.format.ds;
        if (s.format.ts !== undefined) r.timeStyle = s.format.ts;
    }
    return out(r);
});

/* ---- RelativeTimeFormat ---- */
var RT_UNITS = { second: ['sec.', 's'], minute: ['min.', 'm'], hour: ['hr.', 'h'], day: ['day', 'd'], week: ['wk.', 'w'], month: ['mo.', 'mo'], quarter: ['qtr.', 'q'], year: ['yr.', 'y'] };
var RT_AUTO = { day: { '-2': null, '-1': 'yesterday', 0: 'today', 1: 'tomorrow' }, second: { 0: 'now' } };
function RelativeTimeFormatImpl(locales, options) {
    var req = canonList(locales), o = coerceOptions(options), s = nullo({});
    getOption(o, 'localeMatcher', 'string', ['lookup', 'best fit'], 'best fit');
    var nu = getOption(o, 'numberingSystem', 'string', null, undefined);
    if (nu !== undefined && !TYPE_SEQ.test(nu)) throw RE('Invalid numberingSystem ' + nu);
    var r = resolveNu(req, nu);
    s.locale = r.locale; s.base = r.base; s.numberingSystem = r.nu;
    s.style = getOption(o, 'style', 'string', ['long', 'short', 'narrow'], 'long');
    s.numeric = getOption(o, 'numeric', 'string', ['always', 'auto'], 'always');
    s.nf = NumberFormatImpl(r.locale, undefined);
    return s;
}
var RT_INDEX = { year: 0, quarter: 1, month: 2, week: 3, day: 4, hour: 5, minute: 6, second: 7 };
function rtIcu(s, v, unit) {
    if (!ICU || !ICU.rtFormat) return null;
    var loc = s.base.replace(/-/g, '_') + (s.numberingSystem !== 'latn' ? '@numbers=' + s.numberingSystem : '');
    var r = ICU.rtFormat(loc, s.style === 'long' ? 0 : s.style === 'short' ? 1 : 2, s.numeric === 'auto' ? 1 : 0, v, RT_INDEX[unit]);
    if (!r) return null;
    var str = r[0], n = str.length, types = new Array(n), i, j;
    for (i = 0; i < n; i++) types[i] = null;
    for (i = 1; i < r.length; i += 4) {
        if (r[i] !== 2) continue;
        var t = NUM_FIELD[r[i + 1]] || 'literal';
        if (t === 'integer') { for (j = r[i + 2]; j < r[i + 3]; j++) if (types[j] !== 'group') types[j] = 'integer'; continue; }
        if (t === 'sign') continue;
        for (j = r[i + 2]; j < r[i + 3]; j++) types[j] = t;
    }
    var parts = [];
    for (i = 0; i < n;) {
        j = i + 1;
        while (j < n && types[j] === types[i]) j++;
        var p = { type: types[i] || 'literal', value: str.slice(i, j) };
        if (types[i]) p.unit = unit;
        parts.push(p);
        i = j;
    }
    return parts;
}
function rtUnit(u) {
    if (typeof u === 'symbol') throw TE('Cannot convert a Symbol to a string');
    u = String(u);
    var b = u.replace(/s$/, '');
    if (!OP.call(RT_UNITS, b)) throw RE('Invalid unit argument for format() \'' + u + '\'');
    return b;
}
function rtParts(s, v, unit) {
    v = Number(v);
    if (!isFinite(v)) throw RE('Invalid value');
    unit = rtUnit(unit);
    var icuParts_ = rtIcu(s, v, unit);
    if (icuParts_) return icuParts_;
    var past = v < 0 || (v === 0 && 1 / v < 0);
    if (s.numeric === 'auto') {
        var w = null;
        if (unit === 'day' && Math.abs(v) <= 1 && v === Math.trunc(v)) w = RT_AUTO.day[v];
        else if (unit === 'second' && v === 0) w = 'now';
        else if (unit !== 'second' && (v === 0 || v === 1 || v === -1)) {
            var un = s.style === 'long' || unit === 'day' || ((unit === 'hour' || unit === 'minute') && v === 0) ? unit : RT_UNITS[unit][0];
            if (unit === 'hour' || unit === 'minute') { if (v === 0) w = 'this ' + un; }
            else w = (v === 0 ? 'this ' : v > 0 ? 'next ' : 'last ') + un;
        }
        if (w) return [{ type: 'literal', value: w }];
    }
    var np = nfParts(s.nf, Math.abs(v)).map(function (p) { return { type: p.type, value: p.value, unit: unit }; });
    var one = join(np) === '1', lab;
    if (s.style === 'long') lab = ' ' + unit + (one ? '' : 's');
    else if (s.style === 'short') lab = ' ' + (unit === 'day' ? (one ? 'day' : 'days') : (unit === 'quarter' && !one ? 'qtrs.' : RT_UNITS[unit][0]));
    else lab = RT_UNITS[unit][1];
    if (s.style === 'narrow' && unit !== 'day') { /* "5m ago", "in 5m" */ }
    if (past) return np.concat([{ type: 'literal', value: lab + ' ago' }]);
    return [{ type: 'literal', value: 'in ' }].concat(np, [{ type: 'literal', value: lab }]);
}
var RelativeTimeFormat = klass('RelativeTimeFormat', RelativeTimeFormatImpl, 0, true);
method(RelativeTimeFormat.prototype, 'format', 2, function (v, u) { return join(rtParts(st(this, RelativeTimeFormat), v, u)); });
method(RelativeTimeFormat.prototype, 'formatToParts', 2, function (v, u) { return rtParts(st(this, RelativeTimeFormat), v, u); });
method(RelativeTimeFormat.prototype, 'resolvedOptions', 0, function () { var s = st(this, RelativeTimeFormat); return out({ locale: s.locale, style: s.style, numeric: s.numeric, numberingSystem: s.numberingSystem }); });

/* ---- ListFormat ---- */
function ListFormatImpl(locales, options) {
    var o = opts2(options), s = nullo({ locale: resolveLocale(locales) });
    getOpt(o, 'localeMatcher', ['lookup', 'best fit'], 'best fit');
    s.type = getOpt(o, 'type', ['conjunction', 'disjunction', 'unit'], 'conjunction');
    s.style = getOpt(o, 'style', ['long', 'short', 'narrow'], 'long');
    return s;
}
function listItems(l) {
    if (l === undefined) return [];
    var out = [];
    for (var x of l) { if (typeof x !== 'string') throw TE('Iterable yielded ' + String(x) + ' which is not a string'); out.push(x); }
    return out;
}
function lfParts(s, items) {
    if (ICU && ICU.listFormat) {
        var r = ICU.listFormat(s.locale.replace(/-u-.*$/, '').replace(/-/g, '_'), s.type === 'conjunction' ? 0 : s.type === 'disjunction' ? 1 : 2, s.style === 'long' ? 0 : s.style === 'short' ? 1 : 2, items);
        if (r) {
            var str = r[0], n = str.length, el = new Array(n), q;
            for (q = 0; q < n; q++) el[q] = false;
            for (var k = 1; k < r.length; k += 4) if (r[k] === 3 && r[k + 1] === 1) for (q = r[k + 2]; q < r[k + 3]; q++) el[q] = k;
            var out = [];
            for (q = 0; q < n;) { var z = q + 1; while (z < n && el[z] === el[q]) z++; out.push({ type: el[q] !== false ? 'element' : 'literal', value: str.slice(q, z) }); q = z; }
            /* (empty items make no span of their own) */
            var els = out.filter(function (x) { return x.type === 'element'; }).length;
            if (els === items.length) return out;
        }
    }
    var n = items.length, P = [];
    var last = s.type === 'conjunction' ? (s.style === 'long' ? ', and ' : s.style === 'short' ? ', & ' : ', ') : s.type === 'disjunction' ? ', or ' : s.style === 'narrow' ? ' ' : ', ';
    var two = s.type === 'conjunction' ? (s.style === 'long' ? ' and ' : s.style === 'short' ? ' & ' : ', ') : s.type === 'disjunction' ? ' or ' : s.style === 'narrow' ? ' ' : ', ';
    var mid = s.type === 'unit' && s.style === 'narrow' ? ' ' : ', ';
    for (var i = 0; i < n; i++) {
        if (i) P.push({ type: 'literal', value: n === 2 ? two : i === n - 1 ? last : mid });
        P.push({ type: 'element', value: items[i] });
    }
    return P;
}
var ListFormat = klass('ListFormat', ListFormatImpl, 0, true);
method(ListFormat.prototype, 'format', 1, function (l) { return join(lfParts(st(this, ListFormat), listItems(l))); });
method(ListFormat.prototype, 'formatToParts', 1, function (l) { return lfParts(st(this, ListFormat), listItems(l)); });
method(ListFormat.prototype, 'resolvedOptions', 0, function () { var s = st(this, ListFormat); return out({ locale: s.locale, type: s.type, style: s.style }); });

/* ---- Collator ---- */
function CollatorImpl(locales, options) {
    var o = opts(options), s = nullo({ locale: resolveLocale(locales) });
    s.usage = getOpt(o, 'usage', ['sort', 'search'], 'sort');
    getOpt(o, 'localeMatcher', ['lookup', 'best fit'], 'best fit');
    var ls = canonList(locales), u = ls.length ? ls[0] : '';
    var kn = /-u-.*kn(?:-true)?(?:-|$)/.test(u) && !/-kn-false/.test(u);
    s.numeric = o.numeric !== undefined ? Boolean(o.numeric) : kn;
    s.caseFirst = getOpt(o, 'caseFirst', ['upper', 'lower', 'false'], 'false');
    s.sensitivity = getOpt(o, 'sensitivity', ['base', 'accent', 'case', 'variant'], 'variant');
    /* (Thai's collation ignores punctuation unless asked not to: ICU's, as Chrome resolves it) */
    s.ignorePunctuation = getOpt(o, 'ignorePunctuation', 'boolean', undefined);
    if (s.ignorePunctuation === undefined) s.ignorePunctuation = /^th(?:-|$)/i.test(s.locale);
    s.collation = 'default';
    return s;
}
var MARKS = /[\u0300-\u036F\u1AB0-\u1AFF\u1DC0-\u1DFF\u20D0-\u20FF\uFE20-\uFE2F]/g;
function ckey(str, s, level) {
    var t = String(str).normalize('NFD');
    if (s.ignorePunctuation) t = t.replace(/[\p{P}\s]/gu, '');
    if (level < 2) t = t.replace(MARKS, '');
    if (level < 3) t = t.toLowerCase();
    return t;
}
/* (the root collation's order of ASCII punctuation and symbols) */
var PUNCT_ORDER = '_-,;:!?.\'"()[]{}@*/\\&#%`^+<=>|~$';
function charRank(c) {
    /* ICU-ish primary order: whitespace, punctuation, symbols, digits, letters */
    if (/\s/.test(c)) return 0;
    if (/\p{P}/u.test(c)) return 1;
    if (/\p{S}/u.test(c)) return 2;
    if (/\p{N}/u.test(c)) return 3;
    return 4;
}
function cmpPrimary(a, b, numeric) {
    var i = 0, j = 0;
    while (i < a.length && j < b.length) {
        if (numeric && /\d/.test(a[i]) && /\d/.test(b[j])) {
            var ia = i, jb = j;
            while (i < a.length && /\d/.test(a[i])) i++;
            while (j < b.length && /\d/.test(b[j])) j++;
            var na = a.slice(ia, i).replace(/^0+/, ''), nb = b.slice(jb, j).replace(/^0+/, '');
            if (na.length !== nb.length) return na.length < nb.length ? -1 : 1;
            if (na !== nb) return na < nb ? -1 : 1;
            continue;
        }
        var ca = a.codePointAt(i), cb = b.codePointAt(j);
        if (ca !== cb) {
            var sa = String.fromCodePoint(ca), sb = String.fromCodePoint(cb), ra = charRank(sa), rb = charRank(sb);
            if (ra !== rb) return ra < rb ? -1 : 1;
            var pa = PUNCT_ORDER.indexOf(sa), pb = PUNCT_ORDER.indexOf(sb);
            if (pa >= 0 && pb >= 0) return pa < pb ? -1 : 1;
            return ca < cb ? -1 : 1;
        }
        i += ca > 0xffff ? 2 : 1; j += cb > 0xffff ? 2 : 1;
    }
    return a.length - i === b.length - j ? 0 : (a.length - i < b.length - j ? -1 : 1);
}
function collate(s, x, y) {
    x = String(x); y = String(y);
    if (x === y) return 0;
    /* (ICU's collator when there is one, as Chrome: icu_api.c collOpen; this script's order otherwise) */
    if (s.icu === undefined) s.icu = ICU && ICU.collOpen ? ICU.collOpen(s.locale, s.sensitivity, s.numeric, s.caseFirst, s.ignorePunctuation) : -1;
    if (s.icu >= 0) { var ir = ICU.coll(s.icu, x, y); if (ir !== null) return ir; }
    var r = cmpPrimary(ckey(x, s, 1), ckey(y, s, 1), s.numeric);
    if (r || s.sensitivity === 'base') return r;
    if (s.sensitivity !== 'case') { r = cmpPrimary(ckey(x, s, 2).toLowerCase(), ckey(y, s, 2).toLowerCase(), s.numeric); if (r) return r; }
    if (s.sensitivity === 'accent') return 0;
    /* case: lowercase first (unless caseFirst upper) */
    var a = ckey(x, s, s.sensitivity === 'case' ? 1 : 3), b = ckey(y, s, s.sensitivity === 'case' ? 1 : 3);
    if (s.sensitivity === 'case') { a = String(x).normalize('NFD').replace(MARKS, ''); b = String(y).normalize('NFD').replace(MARKS, ''); }
    for (var i = 0; i < Math.min(a.length, b.length); i++) {
        if (a[i] === b[i]) continue;
        var la = a[i] !== a[i].toUpperCase(), lb = b[i] !== b[i].toUpperCase();
        if (la !== lb) return (la ? -1 : 1) * (s.caseFirst === 'upper' ? -1 : 1);
    }
    if (s.sensitivity === 'case') return 0;
    var nx = x.normalize('NFC'), ny = y.normalize('NFC');
    return nx === ny ? 0 : nx < ny ? -1 : 1;
}
var Collator = klass('Collator', CollatorImpl, 0, false);
boundGetter(Collator.prototype, 'compare', Collator, 2, function (x, y) { return collate(st(this, Collator), x, y); });
method(Collator.prototype, 'resolvedOptions', 0, function () { var s = st(this, Collator); return out({ locale: s.locale, usage: s.usage, sensitivity: s.sensitivity, ignorePunctuation: s.ignorePunctuation, collation: s.collation, numeric: s.numeric, caseFirst: s.caseFirst }); });

/* ---- Segmenter ---- */
var GRAPHEME = '\\r\\n|\\p{RI}\\p{RI}|\\p{Extended_Pictographic}(?:\\p{EMod}|[\\uFE0E\\uFE0F\\u20E3]|[\\u{E0020}-\\u{E007F}])*(?:\\u200D\\p{Extended_Pictographic}(?:\\p{EMod}|[\\uFE0E\\uFE0F\\u20E3])*)*|[\\u1100-\\u115F]+[\\u1160-\\u11A7]*[\\u11A8-\\u11FF]*|[\\s\\S][\\p{M}\\u200C\\u200D\\uFE00-\\uFE0F]*';
var G_RE = new RegExp(GRAPHEME, 'gu');
var WORD_RE = new RegExp('(\\p{Script=Han}[\\p{Script=Han}\\p{M}]*|[\\p{Script=Hiragana}\\u30FC]+|[\\p{Script=Katakana}\\u30FC]+|(?:(?![\\p{Script=Han}\\p{Script=Hiragana}\\p{Script=Katakana}])[\\p{L}\\p{N}\\p{M}\\p{Pc}])+(?:[\'\\u2019.:\\u00B7](?:(?![\\p{Script=Han}\\p{Script=Hiragana}\\p{Script=Katakana}])[\\p{L}\\p{N}\\p{M}\\p{Pc}])+|,\\p{N}+)*)|([^\\S\\r\\n\\u2028\\u2029]+|\\r\\n|' + GRAPHEME + ')', 'gu');
function SegmenterImpl(locales, options) {
    var o = opts2(options), s = nullo({ locale: resolveLocale(locales) });
    getOpt(o, 'localeMatcher', ['lookup', 'best fit'], 'best fit');
    s.granularity = getOpt(o, 'granularity', ['grapheme', 'word', 'sentence'], 'grapheme');
    return s;
}
function segmentAll(gran, str) {
    var out = [], m, re;
    if (gran === 'grapheme') { re = new RegExp(G_RE.source, 'gu'); while ((m = re.exec(str))) out.push([m.index, m[0], undefined]); return out; }
    if (gran === 'word') { re = new RegExp(WORD_RE.source, 'gu'); while ((m = re.exec(str))) out.push([m.index, m[0], m[1] !== undefined]); return out; }
    var i = 0, n = str.length, SR = /[^.!?\u3002\uFF01\uFF1F\n\u2029]*(?:[.!?\u3002\uFF01\uFF1F]+["'\u201D\u2019)\]]*[^\S\n]*|[\n\u2029]|$)\n?/y;
    while (i < n) {
        SR.lastIndex = i;
        m = SR.exec(str);
        var len = m && m[0].length ? m[0].length : n - i;
        /* "Mr. Smith": a period followed by a lowercase word does not end the sentence */
        out.push([i, str.substr(i, len), undefined]);
        i += len;
    }
    return out;
}
function segData(seg, input, gran) {
    var o = { segment: seg[1], index: seg[0], input: input };
    if (gran === 'word') o.isWordLike = seg[2];
    return o;
}
var SegmentsProto = {}, SegIterProto = Object.create(Object.getPrototypeOf(Object.getPrototypeOf([][Symbol.iterator]())));
function Segments(gran, str) { var o = Object.create(SegmentsProto); slots.set(o, { C: Segments, gran: gran, str: str, list: null }); return o; }
function segList(s) { if (!s.list) s.list = segmentAll(s.gran, s.str); return s.list; }
method(SegmentsProto, 'containing', 1, function (i) {
    var s = st(this, Segments), n = Number(i); n = isNaN(n) ? 0 : Math.trunc(n);
    if (n < 0 || n >= s.str.length) return undefined;
    var l = segList(s);
    for (var k = 0; k < l.length; k++) if (n >= l[k][0] && n < l[k][0] + l[k][1].length) return segData(l[k], s.str, s.gran);
    return undefined;
});
method(SegmentsProto, Symbol.iterator, 0, function () {
    var s = st(this, Segments), it = Object.create(SegIterProto);
    slots.set(it, { C: SegIterProto, s: s, i: 0 });
    return it;
});
Object.defineProperty(SegmentsProto[Symbol.iterator], 'name', { value: '[Symbol.iterator]' });
method(SegIterProto, 'next', 0, function () {
    var t = st(this, SegIterProto), l = segList(t.s);
    if (t.i >= l.length) return { value: undefined, done: true };
    return { value: segData(l[t.i++], t.s.str, t.s.gran), done: false };
});
Object.defineProperty(SegIterProto, Symbol.toStringTag, { value: 'Segmenter String Iterator', configurable: true });
var Segmenter = klass('Segmenter', SegmenterImpl, 0, true);
method(Segmenter.prototype, 'segment', 1, function (str) { var s = st(this, Segmenter); return Segments(s.granularity, String(str)); });
method(Segmenter.prototype, 'resolvedOptions', 0, function () { var s = st(this, Segmenter); return out({ locale: s.locale, granularity: s.granularity }); });

/* ---- Locale ---- */
var LIKELY = { en: ['Latn', 'US'], es: ['Latn', 'ES'], fr: ['Latn', 'FR'], de: ['Latn', 'DE'], it: ['Latn', 'IT'], pt: ['Latn', 'BR'], ja: ['Jpan', 'JP'], zh: ['Hans', 'CN'],
    ko: ['Kore', 'KR'], ru: ['Cyrl', 'RU'], ar: ['Arab', 'EG'], hi: ['Deva', 'IN'], nl: ['Latn', 'NL'], sv: ['Latn', 'SE'], pl: ['Latn', 'PL'], tr: ['Latn', 'TR'], he: ['Hebr', 'IL'], uk: ['Cyrl', 'UA'] };
var LOCALE_KEYS = [['calendar', 'ca'], ['collation', 'co'], ['firstDayOfWeek', 'fw'], ['hourCycle', 'hc'], ['caseFirst', 'kf'], ['numeric', 'kn'], ['numberingSystem', 'nu']];
/* language / script / region / variants of a canonical tag */
function parseBase(tag) {
    var base = tag.replace(/-[a-wyz0-9]-.*$/i, '').replace(/-x-.*$/i, '');
    var parts = base.split('-'), r = { language: parts[0], script: undefined, region: undefined, variants: [] }, i = 1;
    if (i < parts.length && /^[a-z]{4}$/i.test(parts[i])) r.script = parts[i++];
    if (i < parts.length && /^(?:[a-z]{2}|\d{3})$/i.test(parts[i])) r.region = parts[i++];
    while (i < parts.length) r.variants.push(parts[i++]);
    r.baseName = base;
    r.ext = tag.slice(base.length);
    return r;
}
var FW = { mon: 'mon', tue: 'tue', wed: 'wed', thu: 'thu', fri: 'fri', sat: 'sat', sun: 'sun', '0': 'sun', '1': 'mon', '2': 'tue', '3': 'wed', '4': 'thu', '5': 'fri', '6': 'sat', '7': 'sun' };
var FW_NUM = { mon: 1, tue: 2, wed: 3, thu: 4, fri: 5, sat: 6, sun: 7 };
function setUKeyword(tag, key, value) {
    var b = parseBase(tag), ext = b.ext, priv = '';
    var xi = ext.search(/(^|-)x-/i);
    if (xi >= 0) { priv = ext.slice(xi); ext = ext.slice(0, xi); }
    var m = /-u((?:-[a-z0-9]{2,8})+)/i.exec(ext), uattrs = [], kws = [];
    if (m) {
        var parts = m[1].slice(1).split('-'), i = 0;
        while (i < parts.length && parts[i].length > 2) uattrs.push(parts[i++]);
        while (i < parts.length) { var k = parts[i++], vals = []; while (i < parts.length && parts[i].length > 2) vals.push(parts[i++]); kws.push([k, vals.join('-')]); }
        ext = ext.slice(0, m.index) + ext.slice(m.index + m[0].length);
    }
    var found = false;
    for (var j = 0; j < kws.length; j++) if (kws[j][0] === key) { kws[j][1] = value; found = true; }
    if (!found) kws.push([key, value]);
    var u = '-u' + (uattrs.length ? '-' + uattrs.join('-') : '') + kws.map(function (x) { return '-' + x[0] + (x[1] ? '-' + x[1] : ''); }).join('');
    /* (extensions in singleton order) */
    var exts = [];
    var re = /-([a-wyz0-9])((?:-[a-z0-9]{2,8})+)/ig, mm;
    while ((mm = re.exec(ext))) exts.push(['-' + mm[1].toLowerCase(), mm[0]]);
    exts.push(['-u', u]);
    exts.sort(function (a, b) { return a[0] < b[0] ? -1 : 1; });
    return canon(b.baseName + exts.map(function (x) { return x[1]; }).join('') + (priv ? (priv.charAt(0) === '-' ? priv : '-' + priv) : ''));
}
function Locale(tag) {
    var options = arguments[1];
    if (!new.target) throw TE("Constructor Intl.Locale requires 'new'");
    var nt = new.target, p = nt.prototype;
    var obj = Object.create(p !== null && (typeof p === 'object' || typeof p === 'function') ? p : Locale.prototype);
    if (typeof tag !== 'string' && !(tag !== null && typeof tag === 'object')) throw TE('First argument to Intl.Locale constructor can\'t be empty or missing');
    if (tag !== null && typeof tag === 'object' && slots.has(tag) && slots.get(tag).C === Locale) tag = slots.get(tag).tag;
    else tag = String(tag);
    var o = coerceOptions(options);
    /* UpdateLanguageId */
    if (!TAG.exec(tag)) throw RE('Incorrect locale information provided');
    structurallyValid(tag);
    var b = parseBase(tag);
    var language = getOption(o, 'language', 'string', null, b.language);
    if (!/^(?:[a-z]{2,3}|[a-z]{5,8})$/i.test(language)) throw RE('Invalid language ' + language);
    var script = getOption(o, 'script', 'string', null, b.script);
    if (script !== undefined && !/^[a-z]{4}$/i.test(script)) throw RE('Invalid script ' + script);
    var region = getOption(o, 'region', 'string', null, b.region);
    if (region !== undefined && !/^(?:[a-z]{2}|\d{3})$/i.test(region)) throw RE('Invalid region ' + region);
    var variants = getOption(o, 'variants', 'string', null, b.variants.length ? b.variants.join('-') : undefined);
    if (variants !== undefined) {
        if (variants === '') throw RE('variants must not be empty');
        var vs = variants.toLowerCase().split('-'), seen = {};
        for (var vi = 0; vi < vs.length; vi++) {
            if (!/^(?:[a-z0-9]{5,8}|\d[a-z0-9]{3})$/.test(vs[vi])) throw RE('Invalid variant ' + vs[vi]);
            if (seen[vs[vi]]) throw RE('duplicate variant ' + vs[vi]);
            seen[vs[vi]] = 1;
        }
    }
    var newTag = language + (script ? '-' + script : '') + (region ? '-' + region : '') + (variants ? '-' + variants : '') + b.ext;
    if (!TAG.exec(newTag)) throw RE('Invalid language tag ' + newTag);
    tag = canon(newTag);
    /* keyword options */
    var opt = {};
    var ca = getOption(o, 'calendar', 'string', null, undefined);
    if (ca !== undefined && !TYPE_SEQ.test(ca)) throw RE('Invalid calendar ' + ca);
    var co = getOption(o, 'collation', 'string', null, undefined);
    if (co !== undefined && !TYPE_SEQ.test(co)) throw RE('Invalid collation ' + co);
    var fw = getOption(o, 'firstDayOfWeek', 'string', null, undefined);
    if (fw !== undefined) { fw = FW[fw.toLowerCase()] || fw; if (!TYPE_SEQ.test(fw)) throw RE('Invalid firstDayOfWeek ' + fw); }
    var hc = getOption(o, 'hourCycle', 'string', ['h11', 'h12', 'h23', 'h24'], undefined);
    var kf = getOption(o, 'caseFirst', 'string', ['upper', 'lower', 'false'], undefined);
    var kn = getOption(o, 'numeric', 'boolean', null, undefined);
    if (kn !== undefined) kn = String(kn);
    var nu = getOption(o, 'numberingSystem', 'string', null, undefined);
    if (nu !== undefined && !TYPE_SEQ.test(nu)) throw RE('Invalid numberingSystem ' + nu);
    var sets = [['ca', ca], ['co', co], ['fw', fw], ['hc', hc], ['kf', kf], ['kn', kn], ['nu', nu]];
    for (var si = 0; si < sets.length; si++) if (sets[si][1] !== undefined) tag = setUKeyword(tag, sets[si][0], sets[si][1].toLowerCase());
    var s = { C: Locale, tag: tag };
    slots.set(obj, s);
    return obj;
}
Object.defineProperty(Locale, 'prototype', { writable: false, enumerable: false, configurable: false });
Object.defineProperty(Locale.prototype, Symbol.toStringTag, { value: 'Intl.Locale', configurable: true });
function lst(o) { return st(o, Locale); }
method(Locale.prototype, 'toString', 0, function () { return lst(this).tag; });
method(Locale.prototype, 'maximize', 0, function () {
    var s = lst(this), r = ICU && ICU.locTag ? ICU.locTag(s.tag, 1) : null;
    if (!r) { var b = parseBase(s.tag), l = LIKELY[b.language] || ['Latn', 'US']; r = b.language + '-' + (b.script || l[0]) + '-' + (b.region || l[1]) + b.ext; }
    return new Locale(canonExtensions(r));
});
method(Locale.prototype, 'minimize', 0, function () {
    var s = lst(this), r = ICU && ICU.locTag ? ICU.locTag(s.tag, 2) : null;
    if (!r) r = s.tag;
    return new Locale(canonExtensions(r));
});
['language', 'script', 'region', 'baseName'].forEach(function (k) {
    Object.defineProperty(Locale.prototype, k, { configurable: true, get: nc('get ' + k, function () { return parseBase(lst(this).tag)[k]; }) });
});
Object.defineProperty(Locale.prototype, 'variants', { configurable: true, get: nc('get variants', function () { var v = parseBase(lst(this).tag).variants; return v.length ? v.join('-') : undefined; }) });
LOCALE_KEYS.forEach(function (p) {
    if (p[0] === 'numeric') return;
    Object.defineProperty(Locale.prototype, p[0], { configurable: true, get: nc('get ' + p[0], function () { var v = uKeyword(lst(this).tag, p[1]); return v === 'true' ? '' : v; }) });
});
Object.defineProperty(Locale.prototype, 'numeric', { configurable: true, get: nc('get numeric', function () { var v = uKeyword(lst(this).tag, 'kn'); return v === 'true' || v === ''; }) });
function locInfo(tag, what) { return ICU && ICU.locInfo ? ICU.locInfo(tag, what) : null; }
method(Locale.prototype, 'getCalendars', 0, function () {
    var s = lst(this), ca = uKeyword(s.tag, 'ca');
    if (ca && ca !== 'true') return [ca];
    var l = locInfo(s.tag, 'calendars');
    return l && l.length ? l.map(function (c) { return c === 'gregorian' ? 'gregory' : c === 'ethiopic-amete-alem' ? 'ethioaa' : c; }) : ['gregory'];
});
method(Locale.prototype, 'getCollations', 0, function () {
    var s = lst(this), co = uKeyword(s.tag, 'co');
    if (co && co !== 'true') return [co];
    var l = locInfo(s.tag, 'collations');
    l = (l || []).filter(function (c) { return c !== 'standard' && c !== 'search'; });
    return l.length ? l.sort() : ['emoji', 'eor'];
});
method(Locale.prototype, 'getHourCycles', 0, function () {
    var s = lst(this), hc = uKeyword(s.tag, 'hc');
    if (hc && hc !== 'true') return [hc];
    return [(ICU && ICU.dtHourCycle(baseLocale(s.tag))) || 'h12'];
});
method(Locale.prototype, 'getNumberingSystems', 0, function () {
    var s = lst(this), nu = uKeyword(s.tag, 'nu');
    if (nu && nu !== 'true') return [nu];
    var n = locInfo(baseLocale(s.tag), 'numberingSystem');
    return [n || 'latn'];
});
method(Locale.prototype, 'getTimeZones', 0, function () {
    var s = lst(this), region = parseBase(s.tag).region;
    if (region === undefined) return undefined;
    var l = locInfo(region, 'timeZones') || [];
    return l.slice().sort();
});
method(Locale.prototype, 'getTextInfo', 0, function () {
    var s = lst(this), rtl = locInfo(baseLocale(s.tag), 'rtl');
    var o = {};
    Object.defineProperty(o, 'direction', { value: rtl ? 'rtl' : 'ltr', writable: true, enumerable: true, configurable: true });
    return o;
});
method(Locale.prototype, 'getWeekInfo', 0, function () {
    var s = lst(this), w = locInfo(baseLocale(s.tag), 'week') || [7, 1, 6, 7];
    var fw = uKeyword(s.tag, 'fw'), first = w[0];
    if (fw && FW_NUM[fw]) first = FW_NUM[fw];
    var o = {};
    Object.defineProperty(o, 'firstDay', { value: first, writable: true, enumerable: true, configurable: true });
    Object.defineProperty(o, 'weekend', { value: w.slice(2).sort(function (a, b) { return a - b; }), writable: true, enumerable: true, configurable: true });
    Object.defineProperty(o, 'minimalDays', { value: w[1], writable: true, enumerable: true, configurable: true });
    return o;
});

/* ---- DisplayNames ---- */
var DN = {
    region: { US: 'United States', GB: 'United Kingdom', CA: 'Canada', AU: 'Australia', DE: 'Germany', FR: 'France', JP: 'Japan', CN: 'China', IN: 'India', BR: 'Brazil', MX: 'Mexico', ES: 'Spain', IT: 'Italy', NL: 'Netherlands', KR: 'South Korea', RU: 'Russia', SE: 'Sweden', CH: 'Switzerland', TW: 'Taiwan', HK: 'Hong Kong SAR China', IE: 'Ireland', NZ: 'New Zealand', SG: 'Singapore', '419': 'Latin America' },
    language: { en: 'English', 'en-US': 'American English', 'en-GB': 'British English', es: 'Spanish', fr: 'French', de: 'German', it: 'Italian', pt: 'Portuguese', 'pt-BR': 'Brazilian Portuguese', ja: 'Japanese', zh: 'Chinese', 'zh-Hans': 'Simplified Chinese', 'zh-Hant': 'Traditional Chinese', ko: 'Korean', ru: 'Russian', ar: 'Arabic', hi: 'Hindi', nl: 'Dutch', sv: 'Swedish', pl: 'Polish', tr: 'Turkish', he: 'Hebrew', uk: 'Ukrainian', vi: 'Vietnamese', id: 'Indonesian', th: 'Thai' },
    script: { Latn: 'Latin', Cyrl: 'Cyrillic', Arab: 'Arabic', Hans: 'Simplified Han', Hant: 'Traditional Han', Jpan: 'Japanese', Kore: 'Korean', Grek: 'Greek', Hebr: 'Hebrew', Deva: 'Devanagari' },
    currency: (function () { var o = {}; for (var k in CUR) o[k] = CUR[k][1].replace(/^./, function (c) { return c.toUpperCase(); }).replace(/ (\w)/g, function (a, c) { return ' ' + c.toUpperCase(); }); return o; })(),
    calendar: { gregory: 'Gregorian Calendar', iso8601: 'ISO-8601 Calendar', buddhist: 'Buddhist Calendar', chinese: 'Chinese Calendar', hebrew: 'Hebrew Calendar', islamic: 'Hijri Calendar', japanese: 'Japanese Calendar',
        coptic: 'Coptic Calendar', dangi: 'Dangi Calendar', ethioaa: 'Ethiopic Amete Alem Calendar', ethiopic: 'Ethiopic Calendar', indian: 'Indian National Calendar',
        'islamic-civil': 'Hijri Calendar (tabular, civil epoch)', 'islamic-rgsa': 'Hijri Calendar (Saudi Arabia, sighting)',
        'islamic-tbla': 'Hijri Calendar (tabular, astronomical epoch)', 'islamic-umalqura': 'Hijri Calendar (Umm al-Qura)', persian: 'Persian Calendar', roc: 'Minguo Calendar' },
    dateTimeField: { era: 'era', year: 'year', quarter: 'quarter', month: 'month', weekOfYear: 'week', weekday: 'day of the week', day: 'day', dayPeriod: 'AM/PM', hour: 'hour', minute: 'minute', second: 'second', timeZoneName: 'time zone' }
};
function DisplayNamesImpl(locales, options) {
    var loc = resolveLocale(locales);
    if (options === undefined) throw TE('Required option type is missing');
    var o = opts2(options), s = nullo({ locale: loc });
    getOpt(o, 'localeMatcher', ['lookup', 'best fit'], 'best fit');
    s.style = getOpt(o, 'style', ['narrow', 'short', 'long'], 'long');
    s.type = getOpt(o, 'type', ['language', 'region', 'script', 'currency', 'calendar', 'dateTimeField'], undefined);
    if (s.type === undefined) throw TE('Required option type is missing');
    s.fallback = getOpt(o, 'fallback', ['code', 'none'], 'code');
    s.languageDisplay = s.type === 'language' ? getOpt(o, 'languageDisplay', ['dialect', 'standard'], 'dialect') : undefined;
    return s;
}
var DisplayNames = klass('DisplayNames', DisplayNamesImpl, 2, true);
method(DisplayNames.prototype, 'of', 1, function (code) {
    var s = st(this, DisplayNames);
    if (code === undefined) throw TE('code is undefined');
    code = String(code);
    var key = code;
    if (s.type === 'region') key = code.toUpperCase();
    else if (s.type === 'currency') key = code.toUpperCase();
    else if (s.type === 'script') key = code[0].toUpperCase() + code.slice(1).toLowerCase();
    else if (s.type === 'language') { key = canon(code); }
    var t = DN[s.type], v = t[key];
    if (v === undefined && s.type === 'language') {
        var p = key.split('-'), base = t[p[0]];
        if (base) {
            var rest = p.slice(1).map(function (q) { return DN.region[q] || DN.script[q] || q; });
            v = rest.length ? base + ' (' + rest.join(', ') + ')' : base;
        }
    }
    if (v !== undefined) return v;
    return s.fallback === 'code' ? key : undefined;
});
method(DisplayNames.prototype, 'resolvedOptions', 0, function () {
    var s = st(this, DisplayNames), r = nullo({ locale: s.locale, style: s.style, type: s.type, fallback: s.fallback });
    if (s.languageDisplay) r.languageDisplay = s.languageDisplay;
    return out(r);
});

/* ---- DurationFormat ---- */
var DF_UNITS = ['years', 'months', 'weeks', 'days', 'hours', 'minutes', 'seconds', 'milliseconds', 'microseconds', 'nanoseconds'];
function durationUnitOptions(unit, o, baseStyle, stylesList, digitalBase, prevStyle) {
    var style = getOption(o, unit, 'string', stylesList, undefined), displayDefault = 'always';
    if (style === undefined) {
        if (baseStyle === 'digital') {
            if (unit !== 'hours' && unit !== 'minutes' && unit !== 'seconds') displayDefault = 'auto';
            style = digitalBase;
        } else if (prevStyle === 'fractional' || prevStyle === 'numeric' || prevStyle === '2-digit') {
            if (unit !== 'minutes' && unit !== 'seconds') displayDefault = 'auto';
            style = 'numeric';
        } else { displayDefault = 'auto'; style = baseStyle; }
    }
    if (style === 'numeric' && (unit === 'milliseconds' || unit === 'microseconds' || unit === 'nanoseconds')) { style = 'fractional'; displayDefault = 'auto'; }
    var display = getOption(o, unit + 'Display', 'string', ['auto', 'always'], displayDefault);
    if (display === 'always' && style === 'fractional') throw RE(unit + 'Display "always" is not allowed with fractional style');
    if (prevStyle === 'fractional' && style !== 'fractional') throw RE(unit + ' must be fractional after a fractional unit');
    if (prevStyle === 'numeric' || prevStyle === '2-digit') {
        if (style !== 'fractional' && style !== 'numeric' && style !== '2-digit') throw RE(unit + ' must be numeric after a numeric unit');
        if (unit === 'minutes' || unit === 'seconds') style = '2-digit';
    }
    return { style: style, display: display };
}
function DurationFormatImpl(locales, options) {
    var reqLocales = canonList(locales), o = opts2(options), s = nullo({});
    getOption(o, 'localeMatcher', 'string', ['lookup', 'best fit'], 'best fit');
    var nu = getOption(o, 'numberingSystem', 'string', null, undefined);
    if (nu !== undefined && !TYPE_SEQ.test(nu)) throw RE('Invalid numberingSystem ' + nu);
    var r = resolveNu(reqLocales, nu);
    s.locale = r.locale; s.base = r.base; s.numberingSystem = r.nu;
    s.style = getOption(o, 'style', 'string', ['long', 'short', 'narrow', 'digital'], 'short');
    var prev = '';
    for (var i = 0; i < DF_UNITS.length; i++) {
        var u = DF_UNITS[i], list, base;
        if (i < 4) { list = ['long', 'short', 'narrow']; base = 'short'; }
        else if (i < 7) { list = ['long', 'short', 'narrow', 'numeric', '2-digit']; base = 'numeric'; }
        else { list = ['long', 'short', 'narrow', 'numeric']; base = 'numeric'; }
        var uo = durationUnitOptions(u, o, s.style, list, base, prev);
        s[u] = uo.style; s[u + 'Display'] = uo.display;
        if (i >= 4 && i <= 8) prev = uo.style;
    }
    s.fractionalDigits = getNumberOption(o, 'fractionalDigits', 0, 9, undefined);
    return s;
}
function opts2(o) { if (o === undefined) return Object.create(null); if (o === null || (typeof o !== 'object' && typeof o !== 'function')) throw TE('options must be an object'); return o; }
function toDurationRecord(d) {
    if (d === null || (typeof d !== 'object' && typeof d !== 'function')) {
        if (typeof d === 'string' && global.Temporal && global.Temporal.Duration) d = global.Temporal.Duration.from(d);
        else if (typeof d === 'string') throw RE('a duration string is not accepted');
        else throw TE('duration must be an object');
        throw TE('duration must be an object');
    }
    var r = {}, any = false, keys = DF_UNITS.slice().sort();
    for (var i = 0; i < keys.length; i++) {
        var v = d[keys[i]];
        if (v !== undefined) {
            any = true;
            if (typeof v === 'bigint') throw TE('Cannot convert a BigInt');
            var n = +v;
            if (!Number.isInteger(n)) throw RE(keys[i] + ' must be an integer');
            r[keys[i]] = n + 0;
        } else r[keys[i]] = 0;
    }
    if (!any) throw TE('the duration has no duration properties');
    var sign = 0;
    for (var j = 0; j < DF_UNITS.length; j++) {
        var x = r[DF_UNITS[j]];
        if (!isFinite(x)) throw RE('duration out of range');
        if (x < 0) { if (sign > 0) throw RE('mixed signs'); sign = -1; } else if (x > 0) { if (sign < 0) throw RE('mixed signs'); sign = 1; }
    }
    if (Math.abs(r.years) >= 4294967296 || Math.abs(r.months) >= 4294967296 || Math.abs(r.weeks) >= 4294967296) throw RE('duration out of range');
    var ns = BigInt(r.days) * 86400000000000n + BigInt(r.hours) * 3600000000000n + BigInt(r.minutes) * 60000000000n + BigInt(r.seconds) * 1000000000n +
        BigInt(r.milliseconds) * 1000000n + BigInt(r.microseconds) * 1000n + BigInt(r.nanoseconds);
    if ((ns < 0n ? -ns : ns) >= 9007199254740992000000000n) throw RE('duration out of range');
    return r;
}
function durationFractional(d, exponent) {
    var s = d.seconds, ms = d.milliseconds, us = d.microseconds, ns = d.nanoseconds;
    if (exponent === 9 && ms === 0 && us === 0 && ns === 0) return s;
    if (exponent === 6 && us === 0 && ns === 0) return ms;
    if (exponent === 3 && ns === 0) return us;
    var t = BigInt(ns);
    if (exponent >= 3) t += BigInt(us) * 1000n;
    if (exponent >= 6) t += BigInt(ms) * 1000000n;
    if (exponent >= 9) t += BigInt(s) * 1000000000n;
    var e = BigInt(Math.pow(10, exponent)), q = t / e, r = t % e;
    if (r < 0n) r = -r;
    var rs = String(r);
    while (rs.length < exponent) rs = '0' + rs;
    rs = rs.replace(/0+$/, '');
    var qs = (t < 0n && q === 0n ? '-' : '') + String(q);
    return rs === '' ? qs : qs + '.' + rs;
}
function dfParts(s, d) {
    var result = [], needSep = false, negSign = true;
    for (var i = 0; i < DF_UNITS.length; i++) {
        var unit = DF_UNITS[i], value = d[unit], style = s[unit], display = s[unit + 'Display'];
        var nfu = unit.slice(0, -1), nfo = Object.create(null), done = false;
        if (style === 'fractional') style = 'numeric';
        if (unit === 'seconds' || unit === 'milliseconds' || unit === 'microseconds') {
            var next = s[DF_UNITS[i + 1]];
            if (next === 'fractional' || next === 'numeric') {
                value = durationFractional(d, unit === 'seconds' ? 9 : unit === 'milliseconds' ? 6 : 3);
                nfo.maximumFractionDigits = s.fractionalDigits === undefined ? 9 : s.fractionalDigits;
                nfo.minimumFractionDigits = s.fractionalDigits === undefined ? 0 : s.fractionalDigits;
                nfo.roundingMode = 'trunc';
                done = true;
            }
        }
        var required = false;
        if (unit === 'minutes' && needSep) required = s.secondsDisplay === 'always' || d.seconds !== 0 || d.milliseconds !== 0 || d.microseconds !== 0 || d.nanoseconds !== 0;
        var isZero = value === 0 || value === '0' || value === '-0';
        if (!isZero || display !== 'auto' || required) {
            if (negSign) {
                negSign = false;
                if (value === 0) { for (var k = 0; k < DF_UNITS.length; k++) if (d[DF_UNITS[k]] < 0) { value = -0; break; } }
            } else nfo.signDisplay = 'never';
            nfo.numberingSystem = s.numberingSystem;
            if (style === '2-digit') nfo.minimumIntegerDigits = 2;
            if (style !== 'numeric' && style !== '2-digit') { nfo.style = 'unit'; nfo.unit = nfu; nfo.unitDisplay = style; }
            else nfo.useGrouping = false;
            var nf = NumberFormatImpl(s.base, nfo), list;
            if (!needSep) list = [];
            else { list = result[result.length - 1]; list.push({ type: 'literal', value: ':' }); }
            var ps = nfParts(nf, value);
            for (var p = 0; p < ps.length; p++) list.push({ type: ps[p].type, value: ps[p].value, unit: nfu });
            if (!needSep) {
                if (style === '2-digit' || style === 'numeric') needSep = true;
                result.push(list);
            }
        }
        if (done) break;
    }
    var ls = ListFormatImpl(s.base, nullo({ type: 'unit', style: s.style === 'digital' ? 'short' : s.style }));
    var strings = result.map(function (l) { return l.map(function (x) { return x.value; }).join(''); });
    var flat = [], lp = lfParts(ls, strings);
    for (var q = 0; q < lp.length; q++) {
        if (lp[q].type === 'element') { var el = result.shift(); for (var z = 0; z < el.length; z++) flat.push(el[z]); }
        else flat.push({ type: lp[q].type, value: lp[q].value });
    }
    return flat;
}
var DurationFormat = klass('DurationFormat', DurationFormatImpl, 0, true);
method(DurationFormat.prototype, 'format', 1, function (d) { var s = st(this, DurationFormat), p = dfParts(s, toDurationRecord(d)), out = ''; for (var i = 0; i < p.length; i++) out += p[i].value; return out; });
method(DurationFormat.prototype, 'formatToParts', 1, function (d) { var s = st(this, DurationFormat); return dfParts(s, toDurationRecord(d)); });
method(DurationFormat.prototype, 'resolvedOptions', 0, function () {
    var s = st(this, DurationFormat), r = nullo({ locale: s.locale, numberingSystem: s.numberingSystem, style: s.style });
    for (var i = 0; i < DF_UNITS.length; i++) {
        var u = DF_UNITS[i], v = s[u];
        if (v === 'fractional') v = 'numeric';
        r[u] = v; r[u + 'Display'] = s[u + 'Display'];
    }
    if (s.fractionalDigits !== undefined) r.fractionalDigits = s.fractionalDigits;
    return out(r);
});

/* ---- Intl ---- */
var Intl = global.Intl && typeof global.Intl === 'object' ? global.Intl : {};
[['DateTimeFormat', DateTimeFormat], ['NumberFormat', NumberFormat], ['PluralRules', PluralRules], ['RelativeTimeFormat', RelativeTimeFormat],
 ['ListFormat', ListFormat], ['Collator', Collator], ['Segmenter', Segmenter], ['Locale', Locale], ['DisplayNames', DisplayNames], ['DurationFormat', DurationFormat]].forEach(function (p) { def(Intl, p[0], p[1]); });
method(Intl, 'getCanonicalLocales', 1, function (l) { return canonList(l); });
/* (CLDR's calendar and numbering system identifiers: the supported ones are those the formats resolve to themselves) */
var CLDR_CALENDARS = ['buddhist', 'chinese', 'coptic', 'dangi', 'ethioaa', 'ethiopic', 'gregory', 'hebrew', 'indian', 'islamic', 'islamic-civil',
    'islamic-rgsa', 'islamic-tbla', 'islamic-umalqura', 'iso8601', 'japanese', 'persian', 'roc'];
var CLDR_NUMBERING = ['adlm', 'ahom', 'arab', 'arabext', 'armn', 'armnlow', 'bali', 'beng', 'bhks', 'brah', 'cakm', 'cham', 'cyrl', 'deva', 'diak',
    'ethi', 'fullwide', 'gara', 'geor', 'gong', 'gonm', 'grek', 'greklow', 'gujr', 'gukh', 'guru', 'hanidays', 'hanidec', 'hans', 'hansfin', 'hant',
    'hantfin', 'hebr', 'hmng', 'hmnp', 'java', 'jpan', 'jpanfin', 'jpanyear', 'kali', 'kawi', 'khmr', 'knda', 'krai', 'lana', 'lanatham', 'laoo', 'latn',
    'lepc', 'limb', 'mathbold', 'mathdbl', 'mathmono', 'mathsanb', 'mathsans', 'mlym', 'modi', 'mong', 'mroo', 'mtei', 'mymr', 'mymrepka', 'mymrpao',
    'mymrshan', 'mymrtlng', 'nagm', 'newa', 'nkoo', 'olck', 'onao', 'orya', 'osma', 'outlined', 'rohg', 'roman', 'romanlow', 'saur', 'segment', 'shrd',
    'sind', 'sinh', 'sora', 'sund', 'sunu', 'takr', 'talu', 'taml', 'tamldec', 'tnsa', 'telu', 'thai', 'tirh', 'tibt', 'tols', 'vaii', 'wara', 'wcho'];
var SUPPORTED_CAL = null, SUPPORTED_NU = null;
method(Intl, 'supportedValuesOf', 1, function (k) {
    switch (String(k)) {
    case 'calendar':
        if (!SUPPORTED_CAL) SUPPORTED_CAL = CLDR_CALENDARS.filter(function (cal) {
            try { return new DateTimeFormat('en', { calendar: cal }).resolvedOptions().calendar === cal; } catch (e) { return false; }
        }).sort();
        return SUPPORTED_CAL.slice();
    case 'collation': return ['emoji', 'eor'];
    case 'currency': return Object.keys(CUR).sort();
    case 'numberingSystem':
        if (!SUPPORTED_NU) SUPPORTED_NU = CLDR_NUMBERING.filter(function (nu) {
            try { return new NumberFormat('en', { numberingSystem: nu }).resolvedOptions().numberingSystem === nu; } catch (e) { return false; }
        }).sort();
        return SUPPORTED_NU.slice();
    case 'timeZone': return Object.keys(ZONES).filter(function (z) { return z !== 'UTC'; }).concat(['UTC']).sort();
    case 'unit': return SIMPLE_UNITS.slice().sort();
    }
    throw RE('Invalid key : ' + k);
});
Object.defineProperty(Intl, Symbol.toStringTag, { value: 'Intl', configurable: true });
Object.defineProperty(global, 'Intl', { value: Intl, writable: true, enumerable: false, configurable: true });

/* ---- the locale-sensitive methods of other builtins ---- */
var cache = {};
function cached(kind, C, l, o, make) {
    if (o === undefined && (l === undefined || typeof l === 'string')) {
        var k = kind + '|' + (l || '');
        return cache[k] || (cache[k] = make());
    }
    return make();
}
method(Date.prototype, 'toLocaleString', 0, function (l, o) {
    var t = Date.prototype.getTime.call(this); if (isNaN(t)) return 'Invalid Date';
    var s = cached('dt-all', 0, l, o, function () { return DateTimeFormatImpl(l, o, 'any', 'all'); });
    return join(dtFormatParts(s, t));
});
method(Date.prototype, 'toLocaleDateString', 0, function (l, o) {
    var t = Date.prototype.getTime.call(this); if (isNaN(t)) return 'Invalid Date';
    var s = cached('dt-date', 0, l, o, function () { return DateTimeFormatImpl(l, o, 'date', 'date'); });
    return join(dtFormatParts(s, t));
});
method(Date.prototype, 'toLocaleTimeString', 0, function (l, o) {
    var t = Date.prototype.getTime.call(this); if (isNaN(t)) return 'Invalid Date';
    var s = cached('dt-time', 0, l, o, function () { return DateTimeFormatImpl(l, o, 'time', 'time'); });
    return join(dtFormatParts(s, t));
});
var numValue = Number.prototype.valueOf;
method(Number.prototype, 'toLocaleString', 0, function (l, o) {
    var x = numValue.call(this);
    return join(nfParts(cached('nf', 0, l, o, function () { return NumberFormatImpl(l, o); }), x));
});
if (typeof BigInt === 'function') {
    var bigValue = BigInt.prototype.valueOf;
    method(BigInt.prototype, 'toLocaleString', 0, function (l, o) {
        var x = bigValue.call(this);
        return join(nfParts(cached('nf', 0, l, o, function () { return NumberFormatImpl(l, o); }), x));
    });
}
method(String.prototype, 'localeCompare', 1, function (that, l, o) {
    if (this === null || this === undefined) throw TE('String.prototype.localeCompare called on null or undefined');
    return collate(cached('co', 0, l, o, function () { return CollatorImpl(l, o); }), String(this), that);
});
/* (with no locales and no options, in C: icu_api.c js_locale_compare; this one for the rest) */
if (ICU && ICU.lcNative) {
    var lcFast = ICU.lcNative(String.prototype.localeCompare);
    if (lcFast) {
        Object.defineProperty(lcFast, 'name', { value: 'localeCompare', configurable: true });
        Object.defineProperty(lcFast, 'length', { value: 1, configurable: true });
        def(String.prototype, 'localeCompare', lcFast);
    }
}
/* (temporal.js, installed next, reads the zone table and tells intl.js about its objects; it deletes this) */
global.__cyberIntlInternals = { ZONES: ZONES, ICU: ICU, setTemporal: function (f, ops) { temporalSlot = f; temporalOps = ops; } };
})
