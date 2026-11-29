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
var OP = Object.prototype.hasOwnProperty;
function TE(m) { return new TypeError(m); }
function RE(m) { return new RangeError(m); }
function def(o, k, v) { Object.defineProperty(o, k, { value: v, writable: true, enumerable: false, configurable: true }); }
function method(o, k, len, f) {
    Object.defineProperty(f, 'name', { value: k, configurable: true });
    Object.defineProperty(f, 'length', { value: len, configurable: true });
    def(o, k, f);
}
var slots = new WeakMap();
function st(o, C) {
    var s = (o !== null && typeof o === 'object') ? slots.get(o) : undefined;
    if (!s || s.C !== C) throw TE('Method called on incompatible receiver ' + String(o && Object.prototype.toString.call(o)));
    return s;
}
function klass(name, C, len, requireNew) {
    var W = { [name]: function () {
        if (requireNew && !new.target) throw TE("Constructor Intl." + name + " requires 'new'");
        var o = Object.create((new.target || W).prototype);
        var s = C.apply(null, arguments); s.C = W; slots.set(o, s);
        return o;
    } }[name];
    Object.defineProperty(W, 'length', { value: len, configurable: true });
    def(W.prototype, Symbol.toStringTag, 'Intl.' + name);
    Object.defineProperty(W.prototype, Symbol.toStringTag, { value: 'Intl.' + name, writable: false, enumerable: false, configurable: true });
    method(W, 'supportedLocalesOf', 1, function (l) { return canonList(l); });
    return W;
}
function boundGetter(P, k, C, len, f) {
    var key = Symbol(k);
    Object.defineProperty(P, k, { enumerable: false, configurable: true, get: { ['get ' + k]: function () {
        var s = st(this, C);
        if (!s[key]) { var self = this; var b = function () { return f.apply(self, arguments); }; Object.defineProperty(b, 'length', { value: len }); Object.defineProperty(b, 'name', { value: '' }); s[key] = b; }
        return s[key];
    } }['get ' + k] });
}
function opts(o) { if (o === undefined) return Object.create(null); if (o === null) throw TE('Options must be an object'); return Object(o); }
function getOpt(o, k, allowed, dflt) {
    var v = o[k];
    if (v === undefined) return dflt;
    if (typeof v === 'boolean' && allowed === 'boolean') return v;
    if (allowed === 'boolean') return Boolean(v);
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
function canon(tag) {
    if (typeof tag !== 'string' && !(tag && typeof tag === 'object')) throw TE('Language ID should be string or object.');
    if (tag && typeof tag === 'object' && slots.has(tag) && slots.get(tag).C === Locale) return slots.get(tag).tag;
    tag = String(tag);
    var m = TAG.exec(tag);
    if (!m) throw RE('Incorrect locale information provided');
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
    var arr = (typeof l === 'string' || (l && typeof l === 'object' && slots.has(l))) ? [l] : Object(l);
    var out = [], n = arr.length >>> 0;
    for (var i = 0; i < n; i++) { if (!(i in arr)) continue; var c = canon(arr[i]); if (out.indexOf(c) < 0) out.push(c); }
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

function NumberFormatImpl(locales, options) {
    var o = opts(options), s = { locale: resolveLocale(locales) };
    var ls = canonList(locales), nu = ls.length && /-u-.*nu-([a-z]+)/.exec(ls[0]);
    s.numberingSystem = getOpt(o, 'numberingSystem', null, nu ? nu[1] : 'latn');
    s.style = getOpt(o, 'style', ['decimal', 'percent', 'currency', 'unit'], 'decimal');
    var cur = getOpt(o, 'currency', null, undefined);
    if (cur !== undefined && !/^[A-Za-z]{3}$/.test(cur)) throw RE('Invalid currency code : ' + cur);
    if (s.style === 'currency' && cur === undefined) throw TE('Currency code is required with currency style.');
    s.currency = cur && cur.toUpperCase();
    s.currencyDisplay = getOpt(o, 'currencyDisplay', ['code', 'symbol', 'narrowSymbol', 'name'], 'symbol');
    s.currencySign = getOpt(o, 'currencySign', ['standard', 'accounting'], 'standard');
    s.unit = getOpt(o, 'unit', null, undefined);
    if (s.style === 'unit' && s.unit === undefined) throw TE('Unit is required with unit style.');
    s.unitDisplay = getOpt(o, 'unitDisplay', ['short', 'narrow', 'long'], 'short');
    s.notation = getOpt(o, 'notation', ['standard', 'scientific', 'engineering', 'compact'], 'standard');
    var dMin = 0, dMax = 3;
    if (s.style === 'currency') { dMin = dMax = (s.currency in CUR0 && CUR0[s.currency]) ? 0 : 2; }
    else if (s.style === 'percent') { dMax = 0; }
    if (s.notation === 'compact') dMax = 0;
    s.minimumIntegerDigits = getNum(o, 'minimumIntegerDigits', 1, 21, 1);
    var mnfd = o.minimumFractionDigits, mxfd = o.maximumFractionDigits, mnsd = o.minimumSignificantDigits, mxsd = o.maximumSignificantDigits;
    s.roundingPriority = getOpt(o, 'roundingPriority', ['auto', 'morePrecision', 'lessPrecision'], 'auto');
    s.roundingMode = getOpt(o, 'roundingMode', ['ceil', 'floor', 'expand', 'trunc', 'halfCeil', 'halfFloor', 'halfExpand', 'halfTrunc', 'halfEven'], 'halfExpand');
    s.roundingIncrement = getNum(o, 'roundingIncrement', 1, 5000, 1);
    s.trailingZeroDisplay = getOpt(o, 'trailingZeroDisplay', ['auto', 'stripIfInteger'], 'auto');
    if (mnsd !== undefined || mxsd !== undefined) {
        s.minimumSignificantDigits = getNum(o, 'minimumSignificantDigits', 1, 21, 1);
        s.maximumSignificantDigits = getNum(o, 'maximumSignificantDigits', s.minimumSignificantDigits, 21, 21);
    }
    if (mnfd !== undefined || mxfd !== undefined || s.minimumSignificantDigits === undefined) {
        var mn = getNum(o, 'minimumFractionDigits', 0, 100, undefined), mx = getNum(o, 'maximumFractionDigits', 0, 100, undefined);
        if (mn === undefined) mn = Math.min(dMin, mx === undefined ? dMin : mx);
        else if (mx === undefined) mx = Math.max(dMax, mn);
        else if (mn > mx) throw RE('maximumFractionDigits value is out of range.');
        if (mx === undefined) mx = Math.max(dMax, mn);
        s.minimumFractionDigits = mn; s.maximumFractionDigits = mx;
        s.compactAuto = s.notation === 'compact' && mnfd === undefined && mxfd === undefined && s.minimumSignificantDigits === undefined;
    }
    s.compactDisplay = getOpt(o, 'compactDisplay', ['short', 'long'], 'short');
    var ug = o.useGrouping;
    s.useGrouping = ug === undefined ? (s.notation === 'compact' ? 'min2' : 'auto') : (ug === true || ug === 'true' || ug === 'always') ? 'always' : (ug === false || ug === 'false' || ug === null || ug === '') ? false : String(ug);
    s.signDisplay = getOpt(o, 'signDisplay', ['auto', 'never', 'always', 'exceptZero', 'negative'], 'auto');
    return s;
}
function toNumeric(x) {
    if (typeof x === 'bigint') return x;
    if (typeof x === 'string') { var t = x.trim(); if (/^-?\d+$/.test(t) && t.length > 15) return BigInt(t); return Number(t); }
    return Number(x);
}
function nfParts(s, x) {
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
function join(parts) { var s = ''; for (var i = 0; i < parts.length; i++) s += parts[i].value; return s; }

var NumberFormat = klass('NumberFormat', NumberFormatImpl, 0, false);
boundGetter(NumberFormat.prototype, 'format', NumberFormat, 1, function (x) { return join(nfParts(st(this, NumberFormat), x)); });
method(NumberFormat.prototype, 'formatToParts', 1, function (x) { return nfParts(st(this, NumberFormat), x); });
method(NumberFormat.prototype, 'formatRange', 2, function (a, b) {
    var s = st(this, NumberFormat);
    if (a === undefined || b === undefined) throw TE('start or end is undefined');
    var x = join(nfParts(s, a)), y = join(nfParts(s, b));
    return x === y ? '~' + x : x + '\u2013' + y;
});
method(NumberFormat.prototype, 'formatRangeToParts', 2, function (a, b) {
    var s = st(this, NumberFormat);
    var p = nfParts(s, a).map(function (q) { q.source = 'startRange'; return q; });
    p.push({ type: 'literal', value: '\u2013', source: 'shared' });
    return p.concat(nfParts(s, b).map(function (q) { q.source = 'endRange'; return q; }));
});
method(NumberFormat.prototype, 'resolvedOptions', 0, function () {
    var s = st(this, NumberFormat), r = { locale: s.locale, numberingSystem: s.numberingSystem, style: s.style };
    if (s.style === 'currency') { r.currency = s.currency; r.currencyDisplay = s.currencyDisplay; r.currencySign = s.currencySign; }
    if (s.style === 'unit') { r.unit = s.unit; r.unitDisplay = s.unitDisplay; }
    r.minimumIntegerDigits = s.minimumIntegerDigits;
    if (s.minimumFractionDigits !== undefined) { r.minimumFractionDigits = s.minimumFractionDigits; r.maximumFractionDigits = s.maximumFractionDigits; }
    if (s.minimumSignificantDigits !== undefined) { r.minimumSignificantDigits = s.minimumSignificantDigits; r.maximumSignificantDigits = s.maximumSignificantDigits; }
    r.useGrouping = s.useGrouping; r.notation = s.notation;
    if (s.notation === 'compact') r.compactDisplay = s.compactDisplay;
    r.signDisplay = s.signDisplay; r.roundingIncrement = s.roundingIncrement; r.roundingMode = s.roundingMode;
    r.roundingPriority = s.roundingPriority; r.trailingZeroDisplay = s.trailingZeroDisplay;
    return r;
});

/* ---- PluralRules (English) ---- */
function PluralRulesImpl(locales, options) {
    var o = opts(options), s = { locale: resolveLocale(locales) };
    s.type = getOpt(o, 'type', ['cardinal', 'ordinal'], 'cardinal');
    s.nf = NumberFormatImpl(locales, options);
    return s;
}
function pluralOf(s, n) {
    n = Number(n);
    if (!isFinite(n)) return 'other';
    var str = join(nfParts(s.nf, n)).replace(/[^\d.]/g, '');
    if (s.type === 'ordinal') { if (n !== Math.trunc(n)) return 'other';
        var i = Math.abs(Math.trunc(n)), m10 = i % 10, m100 = i % 100;
        if (m10 === 1 && m100 !== 11) return 'one';
        if (m10 === 2 && m100 !== 12) return 'two';
        if (m10 === 3 && m100 !== 13) return 'few';
        return 'other';
    }
    return str === '1' ? 'one' : 'other';
}
var PluralRules = klass('PluralRules', PluralRulesImpl, 0, true);
method(PluralRules.prototype, 'select', 1, function (n) { return pluralOf(st(this, PluralRules), n); });
method(PluralRules.prototype, 'selectRange', 2, function (a, b) { if (a === undefined || b === undefined) throw TE('undefined'); return pluralOf(st(this, PluralRules), b); });
method(PluralRules.prototype, 'resolvedOptions', 0, function () {
    var s = st(this, PluralRules), r = { locale: s.locale, type: s.type, minimumIntegerDigits: s.nf.minimumIntegerDigits };
    if (s.nf.minimumFractionDigits !== undefined) { r.minimumFractionDigits = s.nf.minimumFractionDigits; r.maximumFractionDigits = s.nf.maximumFractionDigits; }
    if (s.nf.minimumSignificantDigits !== undefined) { r.minimumSignificantDigits = s.nf.minimumSignificantDigits; r.maximumSignificantDigits = s.nf.maximumSignificantDigits; }
    r.pluralCategories = s.type === 'ordinal' ? ['few', 'one', 'two', 'other'] : ['one', 'other'];
    r.roundingIncrement = 1; r.roundingMode = 'halfExpand'; r.roundingPriority = 'auto'; r.trailingZeroDisplay = 'auto';
    return r;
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
function DateTimeFormatImpl(locales, options, required, defaults) {
    var o = opts(options), s = { locale: resolveLocale(locales) };
    s.calendar = getOpt(o, 'calendar', null, 'gregory');
    s.numberingSystem = getOpt(o, 'numberingSystem', null, 'latn');
    var h12 = o.hour12, hc = getOpt(o, 'hourCycle', ['h11', 'h12', 'h23', 'h24'], undefined);
    var tz = o.timeZone;
    s.timeZone = tz === undefined ? null : canonZone(tz);
    s.weekday = getOpt(o, 'weekday', ['narrow', 'short', 'long'], undefined);
    s.era = getOpt(o, 'era', ['narrow', 'short', 'long'], undefined);
    s.year = getOpt(o, 'year', ['2-digit', 'numeric'], undefined);
    s.month = getOpt(o, 'month', ['2-digit', 'numeric', 'narrow', 'short', 'long'], undefined);
    s.day = getOpt(o, 'day', ['2-digit', 'numeric'], undefined);
    s.dayPeriod = getOpt(o, 'dayPeriod', ['narrow', 'short', 'long'], undefined);
    s.hour = getOpt(o, 'hour', ['2-digit', 'numeric'], undefined);
    s.minute = getOpt(o, 'minute', ['2-digit', 'numeric'], undefined);
    s.second = getOpt(o, 'second', ['2-digit', 'numeric'], undefined);
    s.fractionalSecondDigits = getNum(o, 'fractionalSecondDigits', 1, 3, undefined);
    s.timeZoneName = getOpt(o, 'timeZoneName', ['short', 'long', 'shortOffset', 'longOffset', 'shortGeneric', 'longGeneric'], undefined);
    getOpt(o, 'formatMatcher', ['basic', 'best fit'], 'best fit');
    s.dateStyle = getOpt(o, 'dateStyle', ['full', 'long', 'medium', 'short'], undefined);
    s.timeStyle = getOpt(o, 'timeStyle', ['full', 'long', 'medium', 'short'], undefined);
    var any = false;
    for (var i = 0; i < DT_FIELDS.length; i++) if (s[DT_FIELDS[i]] !== undefined) any = true;
    if (s.dateStyle || s.timeStyle) {
        if (any) throw TE("Can't set option " + 'fields when dateStyle or timeStyle is used');
        if (required === 'date' && !s.dateStyle) throw TE('Invalid option : timeStyle');
        if (required === 'time' && !s.timeStyle) throw TE('Invalid option : dateStyle');
    } else {
        var needD = required === 'date' || required === 'any', needT = required === 'time' || required === 'any';
        var hasD = s.weekday || s.year || s.month || s.day, hasT = s.dayPeriod || s.hour || s.minute || s.second || s.fractionalSecondDigits;
        if ((needD && hasD) || (needT && hasT)) needD = needT = false;
        if (required === 'any' && (hasD || hasT)) needD = needT = false;
        if (needD && (defaults === 'date' || defaults === 'all')) { s.year = s.month = s.day = 'numeric'; }
        if (needT && (defaults === 'time' || defaults === 'all')) { s.hour = s.minute = s.second = 'numeric'; }
    }
    var hasHour = s.hour || s.timeStyle;
    if (hasHour) {
        if (h12 !== undefined) s.hourCycle = h12 ? 'h12' : 'h23';
        else s.hourCycle = hc || 'h12';
        s.hour12 = s.hourCycle === 'h12' || s.hourCycle === 'h11';
    }
    return s;
}
function pad2(n) { return n < 10 ? '0' + n : String(n); }
function toTime(d) {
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
function dtParts(s, t) {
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
var DateTimeFormat = klass('DateTimeFormat', function (l, o) { return DateTimeFormatImpl(l, o, 'any', 'date'); }, 0, false);
boundGetter(DateTimeFormat.prototype, 'format', DateTimeFormat, 1, function (d) { return join(dtParts(st(this, DateTimeFormat), toTime(d))); });
method(DateTimeFormat.prototype, 'formatToParts', 1, function (d) { return dtParts(st(this, DateTimeFormat), toTime(d)); });
method(DateTimeFormat.prototype, 'formatRange', 2, function (a, b) {
    var s = st(this, DateTimeFormat);
    if (a === undefined || b === undefined) throw TE('startDate or endDate is undefined');
    var x = join(dtParts(s, toTime(a))), y = join(dtParts(s, toTime(b)));
    return x === y ? x : x + ' \u2013 ' + y;
});
method(DateTimeFormat.prototype, 'formatRangeToParts', 2, function (a, b) {
    var s = st(this, DateTimeFormat);
    var p = dtParts(s, toTime(a)).map(function (q) { q.source = 'startRange'; return q; });
    p.push({ type: 'literal', value: ' \u2013 ', source: 'shared' });
    return p.concat(dtParts(s, toTime(b)).map(function (q) { q.source = 'endRange'; return q; }));
});
method(DateTimeFormat.prototype, 'resolvedOptions', 0, function () {
    var s = st(this, DateTimeFormat), r = { locale: s.locale, calendar: s.calendar, numberingSystem: s.numberingSystem, timeZone: s.timeZone === null ? localZoneName() : s.timeZone };
    if (s.hourCycle) { r.hourCycle = s.hourCycle; r.hour12 = s.hour12; }
    for (var i = 0; i < DT_FIELDS.length; i++) {
        var k = DT_FIELDS[i]; if (s[k] === undefined) continue;
        r[k] = s[k];
        if ((k === 'minute' || k === 'second') && s.hour) r[k] = '2-digit';
    }
    if (s.dateStyle) r.dateStyle = s.dateStyle;
    if (s.timeStyle) r.timeStyle = s.timeStyle;
    return r;
});

/* ---- RelativeTimeFormat ---- */
var RT_UNITS = { second: ['sec.', 's'], minute: ['min.', 'm'], hour: ['hr.', 'h'], day: ['day', 'd'], week: ['wk.', 'w'], month: ['mo.', 'mo'], quarter: ['qtr.', 'q'], year: ['yr.', 'y'] };
var RT_AUTO = { day: { '-2': null, '-1': 'yesterday', 0: 'today', 1: 'tomorrow' }, second: { 0: 'now' } };
function RelativeTimeFormatImpl(locales, options) {
    var o = opts(options), s = { locale: resolveLocale(locales) };
    s.numberingSystem = getOpt(o, 'numberingSystem', null, 'latn');
    getOpt(o, 'localeMatcher', ['lookup', 'best fit'], 'best fit');
    s.style = getOpt(o, 'style', ['long', 'short', 'narrow'], 'long');
    s.numeric = getOpt(o, 'numeric', ['always', 'auto'], 'always');
    s.nf = NumberFormatImpl(locales, undefined);
    return s;
}
function rtUnit(u) {
    u = String(u);
    var b = u.replace(/s$/, '');
    if (!OP.call(RT_UNITS, b)) throw RE('Invalid unit argument for format() \'' + u + '\'');
    return b;
}
function rtParts(s, v, unit) {
    v = Number(v);
    if (!isFinite(v)) throw RE('Invalid value');
    unit = rtUnit(unit);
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
method(RelativeTimeFormat.prototype, 'resolvedOptions', 0, function () { var s = st(this, RelativeTimeFormat); return { locale: s.locale, style: s.style, numeric: s.numeric, numberingSystem: s.numberingSystem }; });

/* ---- ListFormat ---- */
function ListFormatImpl(locales, options) {
    var o = opts(options), s = { locale: resolveLocale(locales) };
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
method(ListFormat.prototype, 'resolvedOptions', 0, function () { var s = st(this, ListFormat); return { locale: s.locale, type: s.type, style: s.style }; });

/* ---- Collator ---- */
function CollatorImpl(locales, options) {
    var o = opts(options), s = { locale: resolveLocale(locales) };
    s.usage = getOpt(o, 'usage', ['sort', 'search'], 'sort');
    getOpt(o, 'localeMatcher', ['lookup', 'best fit'], 'best fit');
    var ls = canonList(locales), u = ls.length ? ls[0] : '';
    var kn = /-u-.*kn(?:-true)?(?:-|$)/.test(u) && !/-kn-false/.test(u);
    s.numeric = o.numeric !== undefined ? Boolean(o.numeric) : kn;
    s.caseFirst = getOpt(o, 'caseFirst', ['upper', 'lower', 'false'], 'false');
    s.sensitivity = getOpt(o, 'sensitivity', ['base', 'accent', 'case', 'variant'], 'variant');
    s.ignorePunctuation = getOpt(o, 'ignorePunctuation', 'boolean', false);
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
method(Collator.prototype, 'resolvedOptions', 0, function () { var s = st(this, Collator); return { locale: s.locale, usage: s.usage, sensitivity: s.sensitivity, ignorePunctuation: s.ignorePunctuation, collation: s.collation, numeric: s.numeric, caseFirst: s.caseFirst }; });

/* ---- Segmenter ---- */
var GRAPHEME = '\\r\\n|\\p{RI}\\p{RI}|\\p{Extended_Pictographic}(?:\\p{EMod}|[\\uFE0E\\uFE0F\\u20E3]|[\\u{E0020}-\\u{E007F}])*(?:\\u200D\\p{Extended_Pictographic}(?:\\p{EMod}|[\\uFE0E\\uFE0F\\u20E3])*)*|[\\u1100-\\u115F]+[\\u1160-\\u11A7]*[\\u11A8-\\u11FF]*|[\\s\\S][\\p{M}\\u200C\\u200D\\uFE00-\\uFE0F]*';
var G_RE = new RegExp(GRAPHEME, 'gu');
var WORD_RE = new RegExp('(\\p{Script=Han}[\\p{Script=Han}\\p{M}]*|[\\p{Script=Hiragana}\\u30FC]+|[\\p{Script=Katakana}\\u30FC]+|(?:(?![\\p{Script=Han}\\p{Script=Hiragana}\\p{Script=Katakana}])[\\p{L}\\p{N}\\p{M}\\p{Pc}])+(?:[\'\\u2019.:\\u00B7](?:(?![\\p{Script=Han}\\p{Script=Hiragana}\\p{Script=Katakana}])[\\p{L}\\p{N}\\p{M}\\p{Pc}])+|,\\p{N}+)*)|([^\\S\\r\\n\\u2028\\u2029]+|\\r\\n|' + GRAPHEME + ')', 'gu');
function SegmenterImpl(locales, options) {
    var o = opts(options), s = { locale: resolveLocale(locales) };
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
method(Segmenter.prototype, 'resolvedOptions', 0, function () { var s = st(this, Segmenter); return { locale: s.locale, granularity: s.granularity }; });

/* ---- Locale ---- */
var LIKELY = { en: ['Latn', 'US'], es: ['Latn', 'ES'], fr: ['Latn', 'FR'], de: ['Latn', 'DE'], it: ['Latn', 'IT'], pt: ['Latn', 'BR'], ja: ['Jpan', 'JP'], zh: ['Hans', 'CN'],
    ko: ['Kore', 'KR'], ru: ['Cyrl', 'RU'], ar: ['Arab', 'EG'], hi: ['Deva', 'IN'], nl: ['Latn', 'NL'], sv: ['Latn', 'SE'], pl: ['Latn', 'PL'], tr: ['Latn', 'TR'], he: ['Hebr', 'IL'], uk: ['Cyrl', 'UA'] };
function Locale(tag, options) {
    if (!new.target) throw TE("Constructor Intl.Locale requires 'new'");
    if (typeof tag !== 'string' && !(tag && typeof tag === 'object')) throw TE('First argument to Intl.Locale constructor can\'t be empty or missing');
    var t = canon(tag), o = opts(options);
    var m = TAG.exec(t), s = { C: Locale, language: m[1], script: m[2], region: m[3] };
    if (o.language !== undefined) s.language = String(o.language).toLowerCase();
    if (o.script !== undefined) { var sc = String(o.script); s.script = sc[0].toUpperCase() + sc.slice(1).toLowerCase(); }
    if (o.region !== undefined) s.region = String(o.region).toUpperCase();
    var kw = {}, u = /-u((?:-[a-z\d]{2,8})+)/.exec(t);
    if (u) { var a = u[1].slice(1).split('-'), k = null; for (var i = 0; i < a.length; i++) { if (a[i].length === 2) { k = a[i]; kw[k] = 'true'; } else if (k) kw[k] = kw[k] === 'true' ? a[i] : kw[k] + '-' + a[i]; } }
    var map = { calendar: 'ca', collation: 'co', hourCycle: 'hc', caseFirst: 'kf', numeric: 'kn', numberingSystem: 'nu', firstDayOfWeek: 'fw' };
    for (var key in map) if (o[key] !== undefined) kw[map[key]] = String(o[key]);
    s.kw = kw;
    s.baseName = s.language + (s.script ? '-' + s.script : '') + (s.region ? '-' + s.region : '');
    var ks = Object.keys(kw).sort();
    s.tag = s.baseName + (ks.length ? '-u' + ks.map(function (q) { return '-' + q + (kw[q] === 'true' ? '' : '-' + kw[q]); }).join('') : '');
    var obj = Object.create((new.target || Locale).prototype);
    slots.set(obj, s);
    return obj;
}
Object.defineProperty(Locale.prototype, Symbol.toStringTag, { value: 'Intl.Locale', configurable: true });
method(Locale.prototype, 'toString', 0, function () { return st(this, Locale).tag; });
method(Locale.prototype, 'maximize', 0, function () {
    var s = st(this, Locale), l = LIKELY[s.language] || ['Latn', 'US'];
    return new Locale(s.language + '-' + (s.script || l[0]) + '-' + (s.region || l[1]) + s.tag.slice(s.baseName.length));
});
method(Locale.prototype, 'minimize', 0, function () {
    var s = st(this, Locale), l = LIKELY[s.language];
    var b = s.language;
    if (s.script && !(l && l[0] === s.script)) b += '-' + s.script;
    if (s.region && !(l && l[1] === s.region)) b += '-' + s.region;
    return new Locale(b + s.tag.slice(s.baseName.length));
});
['language', 'script', 'region', 'baseName'].forEach(function (k) {
    Object.defineProperty(Locale.prototype, k, { configurable: true, get: { ['get ' + k]: function () { return st(this, Locale)[k]; } }['get ' + k] });
});
[['calendar', 'ca'], ['collation', 'co'], ['hourCycle', 'hc'], ['caseFirst', 'kf'], ['numberingSystem', 'nu'], ['firstDayOfWeek', 'fw']].forEach(function (p) {
    Object.defineProperty(Locale.prototype, p[0], { configurable: true, get: { ['get ' + p[0]]: function () { var v = st(this, Locale).kw[p[1]]; return v === 'true' ? '' : v; } }['get ' + p[0]] });
});
Object.defineProperty(Locale.prototype, 'numeric', { configurable: true, get: function () { var v = st(this, Locale).kw.kn; return v === 'true' || v === ''; } });
method(Locale.prototype, 'getCalendars', 0, function () { return [st(this, Locale).kw.ca || 'gregory']; });
method(Locale.prototype, 'getCollations', 0, function () { return [st(this, Locale).kw.co || 'emoji', 'eor'].slice(0, 1); });
method(Locale.prototype, 'getHourCycles', 0, function () { return [st(this, Locale).kw.hc || 'h12']; });
method(Locale.prototype, 'getNumberingSystems', 0, function () { return [st(this, Locale).kw.nu || 'latn']; });
method(Locale.prototype, 'getTimeZones', 0, function () { var s = st(this, Locale); return s.region === 'US' ? ['America/Chicago', 'America/Denver', 'America/Los_Angeles', 'America/New_York', 'Pacific/Honolulu'] : s.region ? [] : undefined; });
method(Locale.prototype, 'getTextInfo', 0, function () { var s = st(this, Locale); return { direction: /^(ar|he|fa|ur|yi|ps|sd|ug|dv)$/.test(s.language) ? 'rtl' : 'ltr' }; });
method(Locale.prototype, 'getWeekInfo', 0, function () { var s = st(this, Locale); var us = !s.region || /^(US|CA|JP|BR|MX|IL|PH|KR|TW|HK|IN|SA)$/.test(s.region); return { firstDay: us ? 7 : 1, weekend: [6, 7], minimalDays: us ? 1 : 4 }; });

/* ---- DisplayNames ---- */
var DN = {
    region: { US: 'United States', GB: 'United Kingdom', CA: 'Canada', AU: 'Australia', DE: 'Germany', FR: 'France', JP: 'Japan', CN: 'China', IN: 'India', BR: 'Brazil', MX: 'Mexico', ES: 'Spain', IT: 'Italy', NL: 'Netherlands', KR: 'South Korea', RU: 'Russia', SE: 'Sweden', CH: 'Switzerland', TW: 'Taiwan', HK: 'Hong Kong SAR China', IE: 'Ireland', NZ: 'New Zealand', SG: 'Singapore', '419': 'Latin America' },
    language: { en: 'English', 'en-US': 'American English', 'en-GB': 'British English', es: 'Spanish', fr: 'French', de: 'German', it: 'Italian', pt: 'Portuguese', 'pt-BR': 'Brazilian Portuguese', ja: 'Japanese', zh: 'Chinese', 'zh-Hans': 'Simplified Chinese', 'zh-Hant': 'Traditional Chinese', ko: 'Korean', ru: 'Russian', ar: 'Arabic', hi: 'Hindi', nl: 'Dutch', sv: 'Swedish', pl: 'Polish', tr: 'Turkish', he: 'Hebrew', uk: 'Ukrainian', vi: 'Vietnamese', id: 'Indonesian', th: 'Thai' },
    script: { Latn: 'Latin', Cyrl: 'Cyrillic', Arab: 'Arabic', Hans: 'Simplified Han', Hant: 'Traditional Han', Jpan: 'Japanese', Kore: 'Korean', Grek: 'Greek', Hebr: 'Hebrew', Deva: 'Devanagari' },
    currency: (function () { var o = {}; for (var k in CUR) o[k] = CUR[k][1].replace(/^./, function (c) { return c.toUpperCase(); }).replace(/ (\w)/g, function (a, c) { return ' ' + c.toUpperCase(); }); return o; })(),
    calendar: { gregory: 'Gregorian Calendar', iso8601: 'ISO-8601 Calendar', buddhist: 'Buddhist Calendar', chinese: 'Chinese Calendar', hebrew: 'Hebrew Calendar', islamic: 'Hijri Calendar', japanese: 'Japanese Calendar' },
    dateTimeField: { era: 'era', year: 'year', quarter: 'quarter', month: 'month', weekOfYear: 'week', weekday: 'day of the week', day: 'day', dayPeriod: 'AM/PM', hour: 'hour', minute: 'minute', second: 'second', timeZoneName: 'time zone' }
};
function DisplayNamesImpl(locales, options) {
    if (options === undefined) throw TE('Required option type is missing');
    var o = opts(options), s = { locale: resolveLocale(locales) };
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
    var s = st(this, DisplayNames), r = { locale: s.locale, style: s.style, type: s.type, fallback: s.fallback };
    if (s.languageDisplay) r.languageDisplay = s.languageDisplay;
    return r;
});

/* ---- Intl ---- */
var Intl = global.Intl && typeof global.Intl === 'object' ? global.Intl : {};
[['DateTimeFormat', DateTimeFormat], ['NumberFormat', NumberFormat], ['PluralRules', PluralRules], ['RelativeTimeFormat', RelativeTimeFormat],
 ['ListFormat', ListFormat], ['Collator', Collator], ['Segmenter', Segmenter], ['Locale', Locale], ['DisplayNames', DisplayNames]].forEach(function (p) { def(Intl, p[0], p[1]); });
method(Intl, 'getCanonicalLocales', 1, function (l) { return canonList(l); });
method(Intl, 'supportedValuesOf', 1, function (k) {
    switch (String(k)) {
    case 'calendar': return ['buddhist', 'chinese', 'gregory', 'hebrew', 'islamic', 'iso8601', 'japanese'];
    case 'collation': return ['emoji', 'eor'];
    case 'currency': return Object.keys(CUR).sort();
    case 'numberingSystem': return ['latn'];
    case 'timeZone': return Object.keys(ZONES).filter(function (z) { return z !== 'UTC'; }).concat(['UTC']).sort();
    case 'unit': return Object.keys(UNITS).filter(function (u) { return u.indexOf('-per-') < 0; }).sort();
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
    return join(dtParts(s, t));
});
method(Date.prototype, 'toLocaleDateString', 0, function (l, o) {
    var t = Date.prototype.getTime.call(this); if (isNaN(t)) return 'Invalid Date';
    var s = cached('dt-date', 0, l, o, function () { return DateTimeFormatImpl(l, o, 'date', 'date'); });
    return join(dtParts(s, t));
});
method(Date.prototype, 'toLocaleTimeString', 0, function (l, o) {
    var t = Date.prototype.getTime.call(this); if (isNaN(t)) return 'Invalid Date';
    var s = cached('dt-time', 0, l, o, function () { return DateTimeFormatImpl(l, o, 'time', 'time'); });
    return join(dtParts(s, t));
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
})
