/* ---- 1_core: errors, conversions, options, ISO date and time arithmetic ---- */
var TE = function (m) { return new TypeError(m); };
var RE = function (m) { return new RangeError(m); };
var OP = Object.prototype.hasOwnProperty;
var NS_PER_DAY = 86400000000000n, NS_MAX_INSTANT = 8640000000000000000000n, NS_MIN_INSTANT = -NS_MAX_INSTANT;
var MAX_TIME_DURATION = 9007199254740991999999999n;   /* 2**53 * 1e9 - 1 */
var UNITS = ['year', 'month', 'week', 'day', 'hour', 'minute', 'second', 'millisecond', 'microsecond', 'nanosecond'];
var PLURAL = { years: 'year', months: 'month', weeks: 'week', days: 'day', hours: 'hour', minutes: 'minute', seconds: 'second', milliseconds: 'millisecond', microseconds: 'microsecond', nanoseconds: 'nanosecond' };
var UNIT_NS = { day: NS_PER_DAY, hour: 3600000000000n, minute: 60000000000n, second: 1000000000n, millisecond: 1000000n, microsecond: 1000n, nanosecond: 1n };
function unitIndex(u) { return UNITS.indexOf(u); }
function largerUnit(a, b) { return unitIndex(a) <= unitIndex(b) ? a : b; }
function isCalendarUnit(u) { return u === 'year' || u === 'month' || u === 'week'; }
function isDateUnit(u) { return unitIndex(u) <= 3; }

function isObject(x) { return x !== null && (typeof x === 'object' || typeof x === 'function'); }
function toNumber(x) { if (typeof x === 'bigint') throw TE('Cannot convert a BigInt'); return +x; }
function toIntegerWithTruncation(x) {
    var n = toNumber(x);
    if (n !== n || n === Infinity || n === -Infinity) throw RE('value must be finite: ' + n);
    return Math.trunc(n) + 0;
}
function toPositiveIntegerWithTruncation(x) {
    var n = toIntegerWithTruncation(x);
    if (n <= 0) throw RE('value must be positive: ' + n);
    return n;
}
function toIntegerIfIntegral(x) {
    var n = toNumber(x);
    if (!Number.isInteger(n)) throw RE('value must be an integer: ' + n);
    return n + 0;
}
function toStr(x) { if (typeof x === 'symbol') throw TE('Cannot convert a Symbol to a string'); return String(x); }
function toPrimitiveString(x) {
    /* ToPrimitive(x, string) */
    if (isObject(x)) {
        var ex = x[Symbol.toPrimitive], v;
        if (ex !== undefined && ex !== null) { if (typeof ex !== 'function') throw TE('@@toPrimitive is not callable'); v = ex.call(x, 'string'); if (isObject(v)) throw TE('cannot convert'); }
        else { v = ordinaryToPrimitive(x, 'string'); }
        x = v;
    }
    return x;
}
function ordinaryToPrimitive(o, hint) {
    var order = hint === 'string' ? ['toString', 'valueOf'] : ['valueOf', 'toString'];
    for (var i = 0; i < 2; i++) { var f = o[order[i]]; if (typeof f === 'function') { var r = f.call(o); if (!isObject(r)) return r; } }
    throw TE('Cannot convert object to primitive value');
}

/* ---- options ---- */
function getOptionsObject(o) {
    if (o === undefined) return Object.create(null);
    if (isObject(o)) return o;
    throw TE('options must be an object or undefined');
}
var REQUIRED = {};
function getOption(o, p, type, values, dflt) {
    var v = o[p];
    if (v === undefined) {
        if (dflt === REQUIRED) throw RE(p + ' is required');
        return dflt;
    }
    if (type === 'boolean') v = !!v;
    else v = toStr(v);
    if (values && values.indexOf(v) < 0) throw RE(v + ' is not a valid value for ' + p);
    return v;
}
var ROUNDING_MODES = ['ceil', 'floor', 'expand', 'trunc', 'halfCeil', 'halfFloor', 'halfExpand', 'halfTrunc', 'halfEven'];
function getRoundingModeOption(o, dflt) { return getOption(o, 'roundingMode', 'string', ROUNDING_MODES, dflt); }
function getRoundingIncrementOption(o) {
    var v = o.roundingIncrement;
    if (v === undefined) return 1;
    var n = toIntegerWithTruncation(v);
    if (n < 1 || n > 1e9) throw RE('roundingIncrement out of range: ' + n);
    return n;
}
function getOverflowOption(o) { return getOption(o, 'overflow', 'string', ['constrain', 'reject'], 'constrain'); }
function getDisambiguationOption(o) { return getOption(o, 'disambiguation', 'string', ['compatible', 'earlier', 'later', 'reject'], 'compatible'); }
function getOffsetOption(o, dflt) { return getOption(o, 'offset', 'string', ['prefer', 'use', 'ignore', 'reject'], dflt); }
function getShowCalendarOption(o) { return getOption(o, 'calendarName', 'string', ['auto', 'always', 'never', 'critical'], 'auto'); }
function getShowTimeZoneOption(o) { return getOption(o, 'timeZoneName', 'string', ['auto', 'never', 'critical'], 'auto'); }
function getShowOffsetOption(o) { return getOption(o, 'offset', 'string', ['auto', 'never'], 'auto'); }
function getDirectionOption(o) { return getOption(o, 'direction', 'string', ['next', 'previous'], REQUIRED); }
var UNIT_VALUES = UNITS.concat(Object.keys(PLURAL));
/* undefined: unset */
function getUnitOption(o, key, dflt) {
    var v = getOption(o, key, 'string', UNIT_VALUES.concat(['auto']), dflt === REQUIRED ? REQUIRED : undefined);
    if (v === undefined) return dflt === REQUIRED ? undefined : dflt;
    return PLURAL[v] || v;
}
function validateUnit(v, group, extra) {
    if (v === undefined) return;
    if (extra && extra.indexOf(v) >= 0) return;
    if (v === 'auto') throw RE('auto is not allowed here');
    var ok = group === 'date' ? isDateUnit(v) : group === 'time' ? !isDateUnit(v) : true;
    if (!ok) throw RE(v + ' is not a valid unit here');
}
function getFractionalSecondDigitsOption(o) {
    var v = o.fractionalSecondDigits;
    if (v === undefined) return 'auto';
    if (typeof v !== 'number') {
        if (toStr(v) !== 'auto') throw RE('fractionalSecondDigits must be auto or 0-9');
        return 'auto';
    }
    if (v !== v || v === Infinity || v === -Infinity) throw RE('fractionalSecondDigits must be finite');
    var d = Math.floor(v);
    if (d < 0 || d > 9) throw RE('fractionalSecondDigits out of range');
    return d;
}
function secondsStringPrecision(smallestUnit, digits) {
    switch (smallestUnit) {
    case 'minute': return { precision: 'minute', unit: 'minute', increment: 1 };
    case 'second': return { precision: 0, unit: 'second', increment: 1 };
    case 'millisecond': return { precision: 3, unit: 'millisecond', increment: 1 };
    case 'microsecond': return { precision: 6, unit: 'microsecond', increment: 1 };
    case 'nanosecond': return { precision: 9, unit: 'nanosecond', increment: 1 };
    }
    if (digits === 'auto') return { precision: 'auto', unit: 'nanosecond', increment: 1 };
    if (digits === 0) return { precision: 0, unit: 'second', increment: 1 };
    if (digits <= 3) return { precision: digits, unit: 'millisecond', increment: Math.pow(10, 3 - digits) };
    if (digits <= 6) return { precision: digits, unit: 'microsecond', increment: Math.pow(10, 6 - digits) };
    return { precision: digits, unit: 'nanosecond', increment: Math.pow(10, 9 - digits) };
}
function maximumIncrement(unit) {
    switch (unit) { case 'hour': return 24; case 'minute': case 'second': return 60; case 'millisecond': case 'microsecond': case 'nanosecond': return 1000; }
    return undefined;
}
function validateIncrement(increment, dividend, inclusive) {
    var max = inclusive ? dividend : dividend - 1;
    if (increment > max) throw RE('roundingIncrement ' + increment + ' is out of range');
    if (dividend % increment !== 0) throw RE('roundingIncrement ' + increment + ' does not divide ' + dividend);
}
function negateRoundingMode(m) {
    switch (m) { case 'ceil': return 'floor'; case 'floor': return 'ceil'; case 'halfCeil': return 'halfFloor'; case 'halfFloor': return 'halfCeil'; }
    return m;
}
function getDifferenceSettings(op, o, group, disallowed, fallbackSmallest, smallestLargestDefault) {
    var largestUnit = getUnitOption(o, 'largestUnit', undefined);
    var increment = getRoundingIncrementOption(o);
    var mode = getRoundingModeOption(o, 'trunc');
    var smallestUnit = getUnitOption(o, 'smallestUnit', undefined);
    validateUnit(largestUnit, group, ['auto']);
    if (largestUnit === undefined) largestUnit = 'auto';
    if (disallowed.indexOf(largestUnit) >= 0) throw RE(largestUnit + ' is not allowed');
    if (op === 'since') mode = negateRoundingMode(mode);
    validateUnit(smallestUnit, group);
    if (smallestUnit === undefined) smallestUnit = fallbackSmallest;
    if (disallowed.indexOf(smallestUnit) >= 0) throw RE(smallestUnit + ' is not allowed');
    var defaultLargest = largerUnit(smallestLargestDefault, smallestUnit);
    if (largestUnit === 'auto') largestUnit = defaultLargest;
    if (largerUnit(largestUnit, smallestUnit) !== largestUnit) throw RE('largestUnit must be larger than smallestUnit');
    var max = maximumIncrement(smallestUnit);
    if (max !== undefined) validateIncrement(increment, max, false);
    return { smallestUnit: smallestUnit, largestUnit: largestUnit, roundingMode: mode, roundingIncrement: increment };
}

/* ---- rounding (exact, BigInt) ---- */
function unsignedMode(mode, negative) {
    switch (mode) {
    case 'ceil': return negative ? 'zero' : 'infinity';
    case 'floor': return negative ? 'infinity' : 'zero';
    case 'expand': return 'infinity';
    case 'trunc': return 'zero';
    case 'halfCeil': return negative ? 'half-zero' : 'half-infinity';
    case 'halfFloor': return negative ? 'half-infinity' : 'half-zero';
    case 'halfExpand': return 'half-infinity';
    case 'halfTrunc': return 'half-zero';
    case 'halfEven': return 'half-even';
    }
}
/* away from zero? for a value between r1 (toward zero) and r2: cmpHalf <0 below half, 0 at, >0 above; r1even: r1 is an even multiple */
function applyUnsigned(um, cmpHalf, r1even) {
    if (um === 'zero') return false;
    if (um === 'infinity') return true;
    if (cmpHalf < 0) return false;
    if (cmpHalf > 0) return true;
    if (um === 'half-zero') return false;
    if (um === 'half-infinity') return true;
    return !r1even;
}
function babs(x) { return x < 0n ? -x : x; }
function bsign(x) { return x < 0n ? -1 : x > 0n ? 1 : 0; }
function roundBigToIncrement(x, inc, mode) {
    inc = BigInt(inc);
    var q = x / inc, r = x % inc;
    if (r === 0n) return x;
    var neg = x < 0n, um = unsignedMode(mode, neg);
    var ar = babs(r), twice = ar * 2n;
    var cmp = twice < inc ? -1 : twice > inc ? 1 : 0;
    var aq = babs(q);
    var away = applyUnsigned(um, cmp, aq % 2n === 0n);
    var m = away ? aq + 1n : aq;
    return (neg ? -m : m) * inc;
}
/* floor division for BigInt */
function bdivFloor(a, b) { var q = a / b; if ((a % b !== 0n) && ((a < 0n) !== (b < 0n))) q -= 1n; return q; }
function bmod(a, b) { var r = a % b; if (r !== 0n && (r < 0n) !== (b < 0n)) r += b; return r; }
/* a/b (BigInt) as the nearest double */
function bigRatioToNumber(n, d) {
    if (d < 0n) { n = -n; d = -d; }
    var neg = n < 0n; if (neg) n = -n;
    var ip = n / d, rem = n % d, frac = '';
    for (var i = 0; i < 30 && rem !== 0n; i++) { rem *= 10n; frac += (rem / d).toString(); rem %= d; }
    if (rem !== 0n) frac += '1';
    var v = Number(ip.toString() + (frac ? '.' + frac : ''));
    return neg ? -v : v;
}

/* ---- ISO dates ---- */
function isLeapYear(y) { return y % 4 === 0 && (y % 100 !== 0 || y % 400 === 0); }
function daysInMonth(y, m) { return m === 2 ? (isLeapYear(y) ? 29 : 28) : (m === 4 || m === 6 || m === 9 || m === 11) ? 30 : 31; }
/* days since 1970-01-01 of a proleptic Gregorian date (any integer year) */
function epochDays(y, m, d) {
    y -= m <= 2 ? 1 : 0;
    var era = Math.floor(y / 400), yoe = y - era * 400;
    var doy = Math.floor((153 * (m + (m > 2 ? -3 : 9)) + 2) / 5) + d - 1;
    var doe = yoe * 365 + Math.floor(yoe / 4) - Math.floor(yoe / 100) + doy;
    return era * 146097 + doe - 719468;
}
function civil(z) {
    z += 719468;
    var era = Math.floor(z / 146097), doe = z - era * 146097;
    var yoe = Math.floor((doe - Math.floor(doe / 1460) + Math.floor(doe / 36524) - Math.floor(doe / 146096)) / 365);
    var y = yoe + era * 400, doy = doe - (365 * yoe + Math.floor(yoe / 4) - Math.floor(yoe / 100));
    var mp = Math.floor((5 * doy + 2) / 153), d = doy - Math.floor((153 * mp + 2) / 5) + 1, m = mp + (mp < 10 ? 3 : -9);
    return { year: y + (m <= 2 ? 1 : 0), month: m, day: d };
}
function isoDate(y, m, d) { return { year: y, month: m, day: d }; }
function isValidISODate(y, m, d) { return m >= 1 && m <= 12 && d >= 1 && d <= daysInMonth(y, m); }
function regulateISODate(y, m, d, overflow) {
    if (overflow === 'constrain') {
        m = Math.min(Math.max(m, 1), 12);
        d = Math.min(Math.max(d, 1), daysInMonth(y, m));
        return isoDate(y, m, d);
    }
    if (!isValidISODate(y, m, d)) throw RE('invalid ISO date ' + y + '-' + m + '-' + d);
    return isoDate(y, m, d);
}
function balanceISOYearMonth(y, m) { m -= 1; return { year: y + Math.floor(m / 12), month: (m % 12 + 12) % 12 + 1 }; }
function balanceISODate(y, m, d) { return civil(epochDays(y, m, 1) + d - 1); }
function addDaysToISODate(date, days) { return balanceISODate(date.year, date.month, date.day + days); }
function compareISODate(a, b) {
    if (a.year !== b.year) return a.year < b.year ? -1 : 1;
    if (a.month !== b.month) return a.month < b.month ? -1 : 1;
    if (a.day !== b.day) return a.day < b.day ? -1 : 1;
    return 0;
}
function dayOfWeek(date) { var d = (epochDays(date.year, date.month, date.day) % 7 + 7 + 3) % 7; return d + 1; }   /* 1 = Monday */
function dayOfYear(date) { return epochDays(date.year, date.month, date.day) - epochDays(date.year, 1, 1) + 1; }
function weekOfYear(date) {
    /* ISO week: { week, year } */
    var doy = dayOfYear(date), dow = dayOfWeek(date);
    var w = Math.floor((doy - dow + 10) / 7), y = date.year;
    if (w < 1) {
        y -= 1;
        var pdow = dayOfWeek(isoDate(y, 12, 31)), pdoy = isLeapYear(y) ? 366 : 365;
        w = Math.floor((pdoy - pdow + 10) / 7);
    } else {
        var dy = isLeapYear(y) ? 366 : 365;
        if (w === 53 && (dy - doy) < (4 - dow)) { w = 1; y += 1; }
    }
    return { week: w, year: y };
}

/* ---- times (fields), as BigInt nanoseconds of the day when needed ---- */
function timeRecord(h, mi, s, ms, us, ns, days) { return { hour: h, minute: mi, second: s, millisecond: ms, microsecond: us, nanosecond: ns, days: days || 0 }; }
function midnight() { return timeRecord(0, 0, 0, 0, 0, 0); }
function noon() { return timeRecord(12, 0, 0, 0, 0, 0); }
function timeToNs(t) { return BigInt(((t.hour * 60 + t.minute) * 60 + t.second) * 1000 + t.millisecond) * 1000000n + BigInt(t.microsecond * 1000 + t.nanosecond); }
function balanceTimeNs(total) {
    var days = bdivFloor(total, NS_PER_DAY), r = total - days * NS_PER_DAY;
    var n = Number(r);
    var ns = n % 1000; n = (n - ns) / 1000;
    var us = n % 1000; n = (n - us) / 1000;
    var ms = n % 1000; n = (n - ms) / 1000;
    var s = n % 60; n = (n - s) / 60;
    var mi = n % 60; n = (n - mi) / 60;
    return timeRecord(n, mi, s, ms, us, ns, Number(days));
}
function balanceTime(h, mi, s, ms, us, ns) {
    var total = ((((BigInt(h) * 60n + BigInt(mi)) * 60n + BigInt(s)) * 1000n + BigInt(ms)) * 1000n + BigInt(us)) * 1000n + BigInt(ns);
    return balanceTimeNs(total);
}
function isValidTime(h, mi, s, ms, us, ns) {
    return h >= 0 && h <= 23 && mi >= 0 && mi <= 59 && s >= 0 && s <= 59 && ms >= 0 && ms <= 999 && us >= 0 && us <= 999 && ns >= 0 && ns <= 999;
}
function regulateTime(h, mi, s, ms, us, ns, overflow) {
    if (overflow === 'constrain') {
        var c = function (v, hi) { return Math.min(Math.max(v, 0), hi); };
        return timeRecord(c(h, 23), c(mi, 59), c(s, 59), c(ms, 999), c(us, 999), c(ns, 999));
    }
    if (!isValidTime(h, mi, s, ms, us, ns)) throw RE('invalid time');
    return timeRecord(h, mi, s, ms, us, ns);
}
function compareTime(a, b) { var x = timeToNs(a), y = timeToNs(b); return x < y ? -1 : x > y ? 1 : 0; }
function addTime(t, td) { return balanceTimeNs(timeToNs(t) + td); }
function differenceTime(t1, t2) { return timeToNs(t2) - timeToNs(t1); }
function roundTime(t, increment, unit, mode) {
    var len = UNIT_NS[unit] * BigInt(increment);
    var r = roundBigToIncrement(timeToNs(t), len, mode);
    if (unit === 'day') return timeRecord(0, 0, 0, 0, 0, 0, Number(r / NS_PER_DAY));
    return balanceTimeNs(r);
}

/* ---- date-times ---- */
function isoDateTime(date, time) { return { date: date, time: time }; }
function utcEpochNs(dt) {
    return BigInt(epochDays(dt.date.year, dt.date.month, dt.date.day)) * NS_PER_DAY + timeToNs(dt.time);
}
function isoDateTimeWithinLimits(dt) {
    if (Math.abs(epochDays(dt.date.year, dt.date.month, dt.date.day)) > 100000001) return false;
    var ns = utcEpochNs(dt);
    return ns > NS_MIN_INSTANT - NS_PER_DAY && ns < NS_MAX_INSTANT + NS_PER_DAY;
}
function isoDateWithinLimits(date) { return isoDateTimeWithinLimits(isoDateTime(date, noon())); }
function checkISODateTime(dt) { if (!isoDateTimeWithinLimits(dt)) throw RE('date-time out of range'); return dt; }
function checkISODate(date) { if (!isoDateWithinLimits(date)) throw RE('date out of range'); return date; }
function isoYearMonthWithinLimits(y, m) {
    if (y < -271821 || y > 275760) return false;
    if (y === -271821 && m < 4) return false;
    if (y === 275760 && m > 9) return false;
    return true;
}
function compareISODateTime(a, b) { return compareISODate(a.date, b.date) || compareTime(a.time, b.time); }
function balanceISODateTime(y, mo, d, h, mi, s, ms, us, ns) {
    var t = balanceTime(h, mi, s, ms, us, ns);
    return isoDateTime(balanceISODate(y, mo, d + t.days), timeRecord(t.hour, t.minute, t.second, t.millisecond, t.microsecond, t.nanosecond));
}
function epochNsToISODateTime(ns, offsetNs) {
    var local = ns + BigInt(offsetNs);
    var days = bdivFloor(local, NS_PER_DAY), r = local - days * NS_PER_DAY;
    var t = balanceTimeNs(r);
    return isoDateTime(civil(Number(days)), timeRecord(t.hour, t.minute, t.second, t.millisecond, t.microsecond, t.nanosecond));
}
function isValidEpochNs(ns) { return ns >= NS_MIN_INSTANT && ns <= NS_MAX_INSTANT; }
function checkEpochNs(ns) { if (!isValidEpochNs(ns)) throw RE('instant out of range'); return ns; }

/* ---- formatting ---- */
function pad(n, w) { var s = String(Math.abs(n)); while (s.length < w) s = '0' + s; return s; }
function formatYear(y) { return y >= 0 && y <= 9999 ? pad(y, 4) : (y < 0 ? '-' : '+') + pad(y, 6); }
function formatDate(d) { return formatYear(d.year) + '-' + pad(d.month, 2) + '-' + pad(d.day, 2); }
function formatFraction(subNs, precision) {
    if (precision === 'auto') { if (subNs === 0) return ''; return '.' + pad(subNs, 9).replace(/0+$/, ''); }
    if (precision === 0) return '';
    return '.' + pad(subNs, 9).slice(0, precision);
}
function formatTime(t, precision) {
    var s = pad(t.hour, 2) + ':' + pad(t.minute, 2);
    if (precision === 'minute') return s;
    var sub = t.millisecond * 1000000 + t.microsecond * 1000 + t.nanosecond;
    return s + ':' + pad(t.second, 2) + formatFraction(sub, precision);
}
function formatOffsetNs(offsetNs, style) {
    /* style 'minutes': +HH:MM; else seconds and a fraction when there are any */
    var sign = offsetNs < 0 ? '-' : '+';
    var a = Math.abs(offsetNs);
    var ns = a % 1e9, s = Math.floor(a / 1e9) % 60, m = Math.floor(a / 6e10) % 60, h = Math.floor(a / 3.6e12);
    var out = sign + pad(h, 2) + ':' + pad(m, 2);
    if (style !== 'minutes' && (s || ns)) out += ':' + pad(s, 2) + (ns ? formatFraction(ns, 'auto') : '');
    return out;
}
function formatOffsetRounded(offsetNs) {
    var r = Number(roundBigToIncrement(BigInt(offsetNs), 60000000000n, 'halfExpand'));
    return formatOffsetNs(r, 'minutes');
}
function formatCalendarAnnotation(id, show) {
    if (show === 'never') return '';
    if (show === 'auto' && id === 'iso8601') return '';
    return '[' + (show === 'critical' ? '!' : '') + 'u-ca=' + id + ']';
}
