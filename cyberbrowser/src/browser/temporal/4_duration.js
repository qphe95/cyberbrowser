/* ---- 4_duration: class plumbing, Temporal.Duration ---- */
var slots = new WeakMap();
function slot(o, kind) {
    var s = isObject(o) ? slots.get(o) : undefined;
    if (!s || (kind && s.kind !== kind)) throw TE((kind ? 'Temporal.' + kind : 'Temporal object') + ' expected');
    return s;
}
function is(o, kind) { var s = isObject(o) ? slots.get(o) : undefined; return !!(s && s.kind === kind); }
function isZoned(o) { return is(o, 'ZonedDateTime'); }
var CLASSES = {};
function makeClass(kind, len, init) {
    var C = { [kind]: function () {
        if (!new.target) throw TE("Constructor Temporal." + kind + " requires 'new'");
        var data = init.apply(null, arguments);
        return createFrom(kind, data, new.target);
    } }[kind];
    Object.defineProperty(C, 'length', { value: len, configurable: true });
    Object.defineProperty(C.prototype, Symbol.toStringTag, { value: 'Temporal.' + kind, writable: false, enumerable: false, configurable: true });
    Object.defineProperty(C, 'prototype', { writable: false });
    CLASSES[kind] = C;
    return C;
}
function createFrom(kind, data, newTarget) {
    var proto = newTarget && isObject(newTarget.prototype) ? newTarget.prototype : CLASSES[kind].prototype;
    var o = Object.create(proto);
    data.kind = kind;
    slots.set(o, data);
    return o;
}
function create(kind, data) { return createFrom(kind, data, null); }
/* a non-constructor function named name (built-in methods and getters have no prototype and no [[Construct]]) */
function nc(name, f) { return { [name](...a) { return f.apply(this, a); } }[name]; }
function defMethod(o, name, len, f) {
    f = nc(name, f);
    Object.defineProperty(f, 'name', { value: name, configurable: true });
    Object.defineProperty(f, 'length', { value: len, configurable: true });
    Object.defineProperty(o, name, { value: f, writable: true, enumerable: false, configurable: true });
}
function defGetter(o, name, f) {
    var g = nc('get ' + name, f);
    Object.defineProperty(o, name, { get: g, set: undefined, enumerable: false, configurable: true });
}
function noValueOf(C) {
    defMethod(C.prototype, 'valueOf', 0, function () { throw TE('use compare() or equals() to compare Temporal values'); });
}

/* ---- duration records ---- */
var DUR_FIELDS = ['years', 'months', 'weeks', 'days', 'hours', 'minutes', 'seconds', 'milliseconds', 'microseconds', 'nanoseconds'];
var DUR_FIELDS_ALPHA = DUR_FIELDS.slice().sort();
function dateDuration(y, mo, w, d) { return { years: y, months: mo, weeks: w, days: d }; }
function zeroDateDuration() { return dateDuration(0, 0, 0, 0); }
function internalDuration(date, time) { return { date: date, time: time }; }
function timeDurationFromComponents(h, mi, s, ms, us, ns) {
    return ((((BigInt(h) * 60n + BigInt(mi)) * 60n + BigInt(s)) * 1000n + BigInt(ms)) * 1000n + BigInt(us)) * 1000n + BigInt(ns);
}
function checkTimeDuration(t) { if (babs(t) > MAX_TIME_DURATION) throw RE('time duration out of range'); return t; }
function add24HourDays(t, days) { return checkTimeDuration(t + BigInt(days) * NS_PER_DAY); }
function isValidDuration(d) {
    var sign = 0;
    for (var i = 0; i < 10; i++) {
        var v = d[DUR_FIELDS[i]];
        if (!isFinite(v)) return false;
        if (v < 0) { if (sign > 0) return false; sign = -1; }
        else if (v > 0) { if (sign < 0) return false; sign = 1; }
    }
    if (Math.abs(d.years) >= 4294967296 || Math.abs(d.months) >= 4294967296 || Math.abs(d.weeks) >= 4294967296) return false;
    var t = BigInt(d.days) * NS_PER_DAY + timeDurationFromComponents(d.hours, d.minutes, d.seconds, d.milliseconds, d.microseconds, d.nanoseconds);
    return babs(t) <= MAX_TIME_DURATION;
}
function durationSign(d) { for (var i = 0; i < 10; i++) { var v = d[DUR_FIELDS[i]]; if (v < 0) return -1; if (v > 0) return 1; } return 0; }
function dateDurationSign(d) { var a = [d.years, d.months, d.weeks, d.days]; for (var i = 0; i < 4; i++) { if (a[i] < 0) return -1; if (a[i] > 0) return 1; } return 0; }
function internalDurationSign(d) { var s = dateDurationSign(d.date); return s || bsign(d.time); }
function createDateDurationRecord(y, mo, w, d) {
    var r = { years: y, months: mo, weeks: w, days: d, hours: 0, minutes: 0, seconds: 0, milliseconds: 0, microseconds: 0, nanoseconds: 0 };
    if (!isValidDuration(r)) throw RE('duration out of range');
    return dateDuration(y, mo, w, d);
}
function adjustDateDuration(d, days, weeks, months) {
    return createDateDurationRecord(d.years, months === undefined ? d.months : months, weeks === undefined ? d.weeks : weeks, days);
}
function durationRecord(s) { var r = {}; for (var i = 0; i < 10; i++) r[DUR_FIELDS[i]] = s[DUR_FIELDS[i]]; return r; }
function createDuration(r, newTarget) {
    if (!isValidDuration(r)) throw RE('duration out of range');
    var d = {};
    for (var i = 0; i < 10; i++) d[DUR_FIELDS[i]] = r[DUR_FIELDS[i]] + 0;
    return createFrom('Duration', d, newTarget || null);
}
function toInternalDuration(d) {
    return internalDuration(dateDuration(d.years, d.months, d.weeks, d.days), timeDurationFromComponents(d.hours, d.minutes, d.seconds, d.milliseconds, d.microseconds, d.nanoseconds));
}
function toInternalDurationWith24HourDays(d) {
    var t = add24HourDays(timeDurationFromComponents(d.hours, d.minutes, d.seconds, d.milliseconds, d.microseconds, d.nanoseconds), d.days);
    return internalDuration(dateDuration(d.years, d.months, d.weeks, 0), t);
}
function toDateDurationWithoutTime(d) {
    var i = toInternalDurationWith24HourDays(d);
    var days = Number(i.time / NS_PER_DAY);
    return createDateDurationRecord(i.date.years, i.date.months, i.date.weeks, days);
}
function temporalDurationFromInternal(id, largestUnit) {
    var days = 0, h = 0n, mi = 0n, s = 0n, ms = 0n, us = 0n, ns = babs(id.time), sign = bsign(id.time) || 1;
    var li = unitIndex(largestUnit);
    if (li <= unitIndex('millisecond')) { us = ns / 1000n; ns %= 1000n; ms = us / 1000n; us %= 1000n; }
    if (li <= unitIndex('second')) { s = ms / 1000n; ms %= 1000n; }
    if (li <= unitIndex('minute')) { mi = s / 60n; s %= 60n; }
    if (li <= unitIndex('hour')) { h = mi / 60n; mi %= 60n; }
    if (li <= unitIndex('day')) { var dd = h / 24n; h %= 24n; days = Number(dd) * sign; }
    if (li === unitIndex('microsecond')) { us = ns / 1000n; ns %= 1000n; }
    var f = function (x) { return Number(x) * sign + 0; };
    return createDuration({ years: id.date.years, months: id.date.months, weeks: id.date.weeks, days: id.date.days + days,
        hours: f(h), minutes: f(mi), seconds: f(s), milliseconds: f(ms), microseconds: f(us), nanoseconds: f(ns) });
}
function defaultLargestUnit(d) {
    for (var i = 0; i < 10; i++) if (d[DUR_FIELDS[i]] !== 0) return UNITS[i];
    return 'nanosecond';
}
function negateRecord(d) { var r = {}; for (var i = 0; i < 10; i++) r[DUR_FIELDS[i]] = -d[DUR_FIELDS[i]] + 0; return r; }
function toPartialDuration(like) {
    if (!isObject(like)) throw TE('duration-like must be an object');
    var r = {}, any = false;
    for (var i = 0; i < DUR_FIELDS_ALPHA.length; i++) {
        var k = DUR_FIELDS_ALPHA[i], v = like[k];
        if (v !== undefined) { any = true; r[k] = toIntegerIfIntegral(v); }
    }
    if (!any) throw TE('duration-like object has no duration properties');
    return r;
}
function toTemporalDuration(item) {
    if (is(item, 'Duration')) return durationRecord(slot(item));
    if (!isObject(item)) {
        if (typeof item !== 'string') throw TE('duration must be a string or object');
        return parseDurationString(item);
    }
    var p = toPartialDuration(item), r = {};
    for (var i = 0; i < 10; i++) r[DUR_FIELDS[i]] = p[DUR_FIELDS[i]] === undefined ? 0 : p[DUR_FIELDS[i]];
    if (!isValidDuration(r)) throw RE('duration out of range');
    return r;
}
/* ---- rounding relative to a date ---- */
function roundTimeDurationToIncrement(t, inc, mode) { return checkTimeDuration(roundBigToIncrement(t, inc, mode)); }
function roundTimeDuration(t, increment, unit, mode) { return roundTimeDurationToIncrement(t, UNIT_NS[unit] * BigInt(increment), mode); }
function totalTimeDuration(t, unit) { return bigRatioToNumber(t, UNIT_NS[unit]); }
function epochNsAt(dt, tz) { return tz === undefined ? utcEpochNs(dt) : getEpochNsFor(tz, dt, 'compatible'); }
function nudgeToCalendarUnit(sign, d, destNs, dt, tz, cal, increment, unit, mode) {
    var r1, r2, startD, endD, mk, roundT = function (x) { return Number(roundBigToIncrement(BigInt(x), BigInt(increment), 'trunc')); };
    if (unit === 'year') {
        r1 = roundT(d.date.years);
        mk = function (r) { return dateDuration(r, 0, 0, 0); };
    } else if (unit === 'month') {
        r1 = roundT(d.date.months);
        mk = function (r) { return adjustDateDuration(d.date, 0, 0, r); };
    } else if (unit === 'week') {
        var ym = adjustDateDuration(d.date, 0, 0);
        var ws = calendarDateAdd(cal, dt.date, ym, 'constrain');
        var we = balanceISODate(ws.year, ws.month, ws.day + d.date.days);
        var u = calendarDateUntil(cal, ws, we, 'week');
        r1 = roundT(d.date.weeks + u.weeks);
        mk = function (r) { return adjustDateDuration(d.date, 0, r); };
    } else {
        r1 = roundT(d.date.days);
        mk = function (r) { return adjustDateDuration(d.date, r); };
    }
    var startNs, endNs;
    /* (a destination past the window's end: the window moves on, tc39/proposal-temporal#3168) */
    for (var guard = 0; ; guard++) {
        r2 = r1 + increment * sign;
        startD = mk(r1); endD = mk(r2);
        var start = calendarDateAdd(cal, dt.date, startD, 'constrain');
        var end = calendarDateAdd(cal, dt.date, endD, 'constrain');
        startNs = epochNsAt(isoDateTime(start, dt.time), tz); endNs = epochNsAt(isoDateTime(end, dt.time), tz);
        if (guard < 4 && (sign === 1 ? destNs > endNs : destNs < endNs)) { r1 = r2; continue; }
        break;
    }
    if (sign === 1 ? destNs < startNs : destNs > startNs) throw RE('rounding outside the range (time zone transition?)');
    if (startNs === endNs) throw RE('zero-length rounding interval');
    var num = destNs - startNs, den = endNs - startNs;
    var total = bigRatioToNumber(BigInt(r1) * den + num * BigInt(increment) * BigInt(sign), den);
    var expand;
    if (sign === 1 ? destNs >= endNs : destNs <= endNs) expand = true;   /* (at or past the end: tc39/proposal-temporal#3168) */
    else {
        var an = babs(num) * 2n, ad = babs(den);
        var cmp = an < ad ? -1 : an > ad ? 1 : 0;
        expand = num === 0n ? false : applyUnsigned(unsignedMode(mode, sign < 0), cmp, (Math.abs(r1) / increment) % 2 === 0);
    }
    return { duration: internalDuration(expand ? endD : startD, 0n), total: total, nudgedEpochNs: expand ? endNs : startNs, didExpandCalendarUnit: expand };
}
function nudgeToZonedTime(sign, d, dt, tz, cal, increment, unit, mode) {
    var start = calendarDateAdd(cal, dt.date, d.date, 'constrain');
    var startDT = isoDateTime(start, dt.time);
    var endDate = balanceISODate(start.year, start.month, start.day + sign);
    var startNs = getEpochNsFor(tz, startDT, 'compatible'), endNs = getEpochNsFor(tz, isoDateTime(endDate, dt.time), 'compatible');
    var daySpan = endNs - startNs;
    if (bsign(daySpan) !== sign) throw RE('time zone day has the wrong sign');
    var len = UNIT_NS[unit] * BigInt(increment);
    var rounded = roundTimeDurationToIncrement(d.time, len, mode);
    var beyond = rounded - daySpan, didBeyond, dayDelta, nudged;
    if (bsign(beyond) !== -sign) {
        didBeyond = true; dayDelta = sign;
        rounded = roundTimeDurationToIncrement(beyond, len, mode);
        nudged = rounded + endNs;
    } else { didBeyond = false; dayDelta = 0; nudged = rounded + startNs; }
    var dd = adjustDateDuration(d.date, d.date.days + dayDelta);
    return { duration: internalDuration(dd, rounded), nudgedEpochNs: nudged, didExpandCalendarUnit: didBeyond };
}
function nudgeToDayOrTime(d, destNs, largestUnit, increment, smallestUnit, mode) {
    var t = add24HourDays(d.time, d.date.days);
    var rounded = roundTimeDurationToIncrement(t, UNIT_NS[smallestUnit] * BigInt(increment), mode);
    var diff = rounded - t;
    var whole = t / NS_PER_DAY, roundedWhole = rounded / NS_PER_DAY;
    var delta = roundedWhole - whole;
    var didExpand = bsign(delta) === bsign(t) && delta !== 0n;
    var nudged = diff + destNs, days = 0, rem = rounded;
    if (isDateUnit(largestUnit)) { days = Number(roundedWhole); rem = rounded - roundedWhole * NS_PER_DAY; }
    var dd = adjustDateDuration(d.date, days);
    return { duration: internalDuration(dd, rem), total: totalTimeDuration(t, smallestUnit), nudgedEpochNs: nudged, didExpandCalendarUnit: didExpand };
}
function bubbleRelativeDuration(sign, d, nudgedNs, dt, tz, cal, largestUnit, smallestUnit) {
    if (smallestUnit === largestUnit) return d;
    var li = unitIndex(largestUnit), ui = unitIndex(smallestUnit) - 1, done = false;
    while (ui >= li && !done) {
        var unit = UNITS[ui];
        if (unit !== 'week' || largestUnit === 'week') {
            var endD;
            if (unit === 'year') endD = dateDuration(d.date.years + sign, 0, 0, 0);
            else if (unit === 'month') endD = adjustDateDuration(d.date, 0, 0, d.date.months + sign);
            else endD = adjustDateDuration(d.date, 0, d.date.weeks + sign);
            var end = calendarDateAdd(cal, dt.date, endD, 'constrain');
            var endNs = epochNsAt(isoDateTime(end, dt.time), tz);
            var beyond = nudgedNs - endNs;
            if (bsign(beyond) !== -sign) d = internalDuration(endD, 0n);
            else done = true;
        }
        ui--;
    }
    return d;
}
function roundRelativeDuration(d, destNs, dt, tz, cal, largestUnit, increment, smallestUnit, mode) {
    var irregular = isCalendarUnit(smallestUnit) || (tz !== undefined && smallestUnit === 'day');
    var sign = internalDurationSign(d) < 0 ? -1 : 1, rec;
    if (irregular) rec = nudgeToCalendarUnit(sign, d, destNs, dt, tz, cal, increment, smallestUnit, mode);
    else if (tz !== undefined) rec = nudgeToZonedTime(sign, d, dt, tz, cal, increment, smallestUnit, mode);
    else rec = nudgeToDayOrTime(d, destNs, largestUnit, increment, smallestUnit, mode);
    d = rec.duration;
    if (rec.didExpandCalendarUnit && smallestUnit !== 'week') d = bubbleRelativeDuration(sign, d, rec.nudgedEpochNs, dt, tz, cal, largestUnit, largerUnit(smallestUnit, 'day'));
    return d;
}
function totalRelativeDuration(d, destNs, dt, tz, cal, unit) {
    if (isCalendarUnit(unit) || (tz !== undefined && unit === 'day')) {
        var sign = internalDurationSign(d) < 0 ? -1 : 1;
        return nudgeToCalendarUnit(sign, d, destNs, dt, tz, cal, 1, unit, 'trunc').total;
    }
    return totalTimeDuration(add24HourDays(d.time, d.date.days), unit);
}
function differenceISODateTime(dt1, dt2, cal, largestUnit) {
    var t = differenceTime(dt1.time, dt2.time), ts = bsign(t), ds = compareISODate(dt2.date, dt1.date), adj = dt2.date;
    if (ts === -ds) { adj = balanceISODate(adj.year, adj.month, adj.day + ts); t = add24HourDays(t, -ts); }
    var dlu = largerUnit('day', largestUnit), dd = calendarDateUntil(cal, dt1.date, adj, dlu);
    if (largestUnit !== dlu) { t = add24HourDays(t, dd.days); dd = dateDuration(dd.years, dd.months, dd.weeks, 0); }
    return internalDuration(dd, t);
}
function differencePlainDateTimeWithRounding(dt1, dt2, cal, largestUnit, increment, smallestUnit, mode) {
    if (compareISODateTime(dt1, dt2) === 0) return internalDuration(zeroDateDuration(), 0n);
    checkISODateTime(dt1); checkISODateTime(dt2);
    var diff = differenceISODateTime(dt1, dt2, cal, largestUnit);
    if (smallestUnit === 'nanosecond' && increment === 1) return diff;
    return roundRelativeDuration(diff, utcEpochNs(dt2), dt1, undefined, cal, largestUnit, increment, smallestUnit, mode);
}
function differencePlainDateTimeWithTotal(dt1, dt2, cal, unit) {
    if (compareISODateTime(dt1, dt2) === 0) return 0;
    checkISODateTime(dt1); checkISODateTime(dt2);
    var diff = differenceISODateTime(dt1, dt2, cal, unit);
    if (unit === 'nanosecond') return Number(diff.time);
    return totalRelativeDuration(diff, utcEpochNs(dt2), dt1, undefined, cal, unit);
}
function differenceZonedDateTime(ns1, ns2, tz, cal, largestUnit) {
    if (ns1 === ns2) return internalDuration(zeroDateDuration(), 0n);
    var s = getISODateTimeFor(tz, ns1), e = getISODateTimeFor(tz, ns2);
    if (compareISODate(s.date, e.date) === 0) return internalDuration(zeroDateDuration(), ns2 - ns1);
    var sign = ns2 - ns1 < 0n ? -1 : 1, maxCorr = sign === 1 ? 2 : 1, corr = 0;
    var t = differenceTime(s.time, e.time);
    if (bsign(t) === -sign) corr++;
    var ok = false, idt;
    while (corr <= maxCorr && !ok) {
        var idate = balanceISODate(e.date.year, e.date.month, e.date.day - corr * sign);
        idt = isoDateTime(idate, s.time);
        var ins = getEpochNsFor(tz, idt, 'compatible');
        t = ns2 - ins;
        if (sign !== -bsign(t)) ok = true;
        corr++;
    }
    if (!ok) throw RE('could not compute the difference across a time zone transition');
    var dd = calendarDateUntil(cal, s.date, idt.date, largerUnit(largestUnit, 'day'));
    return internalDuration(dd, t);
}
function differenceInstant(ns1, ns2, increment, smallestUnit, mode) {
    return internalDuration(zeroDateDuration(), roundTimeDuration(ns2 - ns1, increment, smallestUnit, mode));
}
function differenceZonedDateTimeWithRounding(ns1, ns2, tz, cal, largestUnit, increment, smallestUnit, mode) {
    if (!isDateUnit(largestUnit)) return differenceInstant(ns1, ns2, increment, smallestUnit, mode);
    var diff = differenceZonedDateTime(ns1, ns2, tz, cal, largestUnit);
    if (smallestUnit === 'nanosecond' && increment === 1) return diff;
    return roundRelativeDuration(diff, ns2, getISODateTimeFor(tz, ns1), tz, cal, largestUnit, increment, smallestUnit, mode);
}
function differenceZonedDateTimeWithTotal(ns1, ns2, tz, cal, unit) {
    if (!isDateUnit(unit)) return totalTimeDuration(ns2 - ns1, unit);
    var diff = differenceZonedDateTime(ns1, ns2, tz, cal, unit);
    return totalRelativeDuration(diff, ns2, getISODateTimeFor(tz, ns1), tz, cal, unit);
}
function addZonedDateTime(ns, tz, cal, d, overflow) {
    if (dateDurationSign(d.date) === 0) return checkEpochNs(ns + d.time);
    var dt = getISODateTimeFor(tz, ns);
    var addedDate = calendarDateAdd(cal, dt.date, d.date, overflow);
    var intermediate = isoDateTime(addedDate, dt.time);
    checkISODateTime(intermediate);
    var ins = getEpochNsFor(tz, intermediate, 'compatible');
    return checkEpochNs(ins + d.time);
}
function dateDurationDays(dd, plain) {
    var ymw = adjustDateDuration(dd, 0);
    if (dateDurationSign(ymw) === 0) return dd.days;
    var later = calendarDateAdd(plain.calendar, plain.date, ymw, 'constrain');
    return dd.days + epochDays(later.year, later.month, later.day) - epochDays(plain.date.year, plain.date.month, plain.date.day);
}
/* GetTemporalRelativeToOption */
function getRelativeTo(o) {
    var v = o.relativeTo;
    if (v === undefined) return {};
    var offsetBehaviour = 'option', matchMinutes = false, cal, date, time, tz, offsetString;
    if (isObject(v)) {
        if (is(v, 'ZonedDateTime')) return { zoned: slot(v) };
        if (is(v, 'PlainDate')) return { plain: slot(v) };
        if (is(v, 'PlainDateTime')) { var s = slot(v); return { plain: { date: s.dt.date, calendar: s.calendar } }; }
        cal = getCalendarWithISODefault(v);
        var f = prepareCalendarFields(cal, v, ['year', 'month', 'monthCode', 'day'], TIME_FIELDS.concat(['offset', 'timeZone']), []);
        var r = interpretDateTimeFields(cal, f, 'constrain');
        date = r.date; time = r.time; tz = f.timeZone; offsetString = f.offset;
        if (offsetString === undefined) offsetBehaviour = 'wall';
    } else {
        if (typeof v !== 'string') throw TE('relativeTo must be a string or object');
        var p = parseISO(v, ['zoned', 'datetime']);
        offsetString = p.offset;
        if (p.tzAnnotation !== undefined) tz = toTimeZoneIdentifier(p.tzAnnotation);
        if (p.z) offsetBehaviour = 'exact';
        else if (offsetString === undefined) offsetBehaviour = 'wall';
        matchMinutes = true;
        if (offsetString !== undefined && /\d\d:?\d\d:?\d\d|[.,]/.test(offsetString.slice(3))) matchMinutes = false;
        cal = canonicalizeCalendar(p.calendar === undefined ? 'iso8601' : p.calendar);
        date = isoDate(p.year, p.month, p.day);
        time = p.time === undefined ? 'start-of-day' : p.time;
    }
    if (tz === undefined) return { plain: { date: checkISODate(date), calendar: cal } };
    var offNs = offsetBehaviour === 'option' ? parseOffsetString(offsetString) : 0;
    var ns = interpretOffset(date, time, offsetBehaviour, offNs, tz, 'compatible', 'reject', matchMinutes);
    return { zoned: { epochNs: ns, timeZone: tz, calendar: cal } };
}

/* ---- Temporal.Duration ---- */
var Duration = makeClass('Duration', 0, function () {
    var r = {};
    for (var i = 0; i < 10; i++) { var a = arguments[i]; r[DUR_FIELDS[i]] = a === undefined ? 0 : toIntegerIfIntegral(a); }
    if (!isValidDuration(r)) throw RE('duration out of range');
    for (var k in r) r[k] += 0;
    return r;
});
(function (DP) {
    defMethod(Duration, 'from', 1, function (item) { return createDuration(toTemporalDuration(item)); });
    defMethod(Duration, 'compare', 2, function (one, two, options) {
        var a = toTemporalDuration(one), b = toTemporalDuration(two);
        var o = getOptionsObject(options), rel = getRelativeTo(o);
        var same = true;
        for (var i = 0; i < 10; i++) if (a[DUR_FIELDS[i]] !== b[DUR_FIELDS[i]]) same = false;
        if (same) return 0;
        var lu1 = defaultLargestUnit(a), lu2 = defaultLargestUnit(b);
        var d1 = toInternalDuration(a), d2 = toInternalDuration(b);
        if (rel.zoned && (isDateUnit(lu1) || isDateUnit(lu2))) {
            var z = rel.zoned;
            var x = addZonedDateTime(z.epochNs, z.timeZone, z.calendar, d1, 'constrain');
            var y = addZonedDateTime(z.epochNs, z.timeZone, z.calendar, d2, 'constrain');
            return x < y ? -1 : x > y ? 1 : 0;
        }
        var days1, days2;
        if (isCalendarUnit(lu1) || isCalendarUnit(lu2)) {
            if (!rel.plain) throw RE('relativeTo is required to compare durations with years, months or weeks');
            days1 = dateDurationDays(d1.date, rel.plain); days2 = dateDurationDays(d2.date, rel.plain);
        } else { days1 = a.days; days2 = b.days; }
        var t1 = add24HourDays(d1.time, days1), t2 = add24HourDays(d2.time, days2);
        return t1 < t2 ? -1 : t1 > t2 ? 1 : 0;
    });
    DUR_FIELDS.forEach(function (f) { defGetter(DP, f, function () { return slot(this, 'Duration')[f]; }); });
    defGetter(DP, 'sign', function () { return durationSign(slot(this, 'Duration')); });
    defGetter(DP, 'blank', function () { return durationSign(slot(this, 'Duration')) === 0; });
    defMethod(DP, 'with', 1, function (like) {
        var s = slot(this, 'Duration'), p = toPartialDuration(like), r = {};
        for (var i = 0; i < 10; i++) r[DUR_FIELDS[i]] = p[DUR_FIELDS[i]] === undefined ? s[DUR_FIELDS[i]] : p[DUR_FIELDS[i]];
        return createDuration(r);
    });
    defMethod(DP, 'negated', 0, function () { return createDuration(negateRecord(slot(this, 'Duration'))); });
    defMethod(DP, 'abs', 0, function () { var s = slot(this, 'Duration'), r = {}; for (var i = 0; i < 10; i++) r[DUR_FIELDS[i]] = Math.abs(s[DUR_FIELDS[i]]); return createDuration(r); });
    function addDurations(op, self, other) {
        var s = slot(self, 'Duration'), o = toTemporalDuration(other);
        if (op === 'subtract') o = negateRecord(o);
        var lu = largerUnit(defaultLargestUnit(s), defaultLargestUnit(o));
        if (isCalendarUnit(lu)) throw RE('cannot add durations with years, months or weeks');
        var d1 = toInternalDurationWith24HourDays(s), d2 = toInternalDurationWith24HourDays(o);
        return temporalDurationFromInternal(internalDuration(zeroDateDuration(), checkTimeDuration(d1.time + d2.time)), lu);
    }
    defMethod(DP, 'add', 1, function (other) { return addDurations('add', this, other); });
    defMethod(DP, 'subtract', 1, function (other) { return addDurations('subtract', this, other); });
    defMethod(DP, 'round', 1, function (roundTo) {
        var s = slot(this, 'Duration');
        if (roundTo === undefined) throw TE('roundTo is required');
        var o;
        if (typeof roundTo === 'string') { o = Object.create(null); o.smallestUnit = roundTo; }
        else o = getOptionsObject(roundTo);
        var smallestPresent = true, largestPresent = true;
        var largestUnit = getUnitOption(o, 'largestUnit', undefined);
        var rel = getRelativeTo(o);
        var increment = getRoundingIncrementOption(o);
        var mode = getRoundingModeOption(o, 'halfExpand');
        var smallestUnit = getUnitOption(o, 'smallestUnit', undefined);
        validateUnit(smallestUnit, 'datetime');
        if (smallestUnit === undefined) { smallestPresent = false; smallestUnit = 'nanosecond'; }
        var existing = defaultLargestUnit(s), dflt = largerUnit(existing, smallestUnit);
        if (largestUnit === undefined) { largestPresent = false; largestUnit = dflt; }
        else if (largestUnit === 'auto') largestUnit = dflt;
        else validateUnit(largestUnit, 'datetime');
        if (!smallestPresent && !largestPresent) throw RE('smallestUnit or largestUnit is required');
        if (largerUnit(largestUnit, smallestUnit) !== largestUnit) throw RE('largestUnit must be larger than smallestUnit');
        var max = maximumIncrement(smallestUnit);
        if (max !== undefined) validateIncrement(increment, max, false);
        if (increment > 1 && largestUnit !== smallestUnit && isDateUnit(smallestUnit)) throw RE('roundingIncrement > 1 needs largestUnit = smallestUnit for date units');
        if (rel.zoned) {
            var z = rel.zoned, id = toInternalDuration(s);
            var target = addZonedDateTime(z.epochNs, z.timeZone, z.calendar, id, 'constrain');
            var rd = differenceZonedDateTimeWithRounding(z.epochNs, target, z.timeZone, z.calendar, largestUnit, increment, smallestUnit, mode);
            if (isDateUnit(largestUnit)) largestUnit = 'hour';
            return temporalDurationFromInternal(rd, largestUnit);
        }
        if (rel.plain) {
            var p = rel.plain, id2 = toInternalDurationWith24HourDays(s);
            var tt = addTime(midnight(), id2.time);
            var dd = adjustDateDuration(id2.date, tt.days);
            var td = calendarDateAdd(p.calendar, p.date, dd, 'constrain');
            var rd2 = differencePlainDateTimeWithRounding(isoDateTime(p.date, midnight()), isoDateTime(td, timeRecord(tt.hour, tt.minute, tt.second, tt.millisecond, tt.microsecond, tt.nanosecond)), p.calendar, largestUnit, increment, smallestUnit, mode);
            return temporalDurationFromInternal(rd2, largestUnit);
        }
        if (isCalendarUnit(existing) || isCalendarUnit(largestUnit)) throw RE('relativeTo is required to round durations with years, months or weeks');
        var id3 = toInternalDurationWith24HourDays(s), result;
        if (smallestUnit === 'day') {
            var days = roundBigToIncrement(id3.time, NS_PER_DAY * BigInt(increment), mode) / NS_PER_DAY;
            result = internalDuration(createDateDurationRecord(0, 0, 0, Number(days)), 0n);
        } else result = internalDuration(zeroDateDuration(), roundTimeDuration(id3.time, increment, smallestUnit, mode));
        return temporalDurationFromInternal(result, largestUnit);
    });
    defMethod(DP, 'total', 1, function (totalOf) {
        var s = slot(this, 'Duration');
        if (totalOf === undefined) throw TE('totalOf is required');
        var o;
        if (typeof totalOf === 'string') { o = Object.create(null); o.unit = totalOf; }
        else o = getOptionsObject(totalOf);
        var rel = getRelativeTo(o);
        var unit = getUnitOption(o, 'unit', REQUIRED);
        validateUnit(unit, 'datetime');
        var total;
        if (rel.zoned) {
            var z = rel.zoned, id = toInternalDuration(s);
            var target = addZonedDateTime(z.epochNs, z.timeZone, z.calendar, id, 'constrain');
            total = differenceZonedDateTimeWithTotal(z.epochNs, target, z.timeZone, z.calendar, unit);
        } else if (rel.plain) {
            var p = rel.plain, id2 = toInternalDurationWith24HourDays(s);
            var tt = addTime(midnight(), id2.time);
            var dd = adjustDateDuration(id2.date, tt.days);
            var td = calendarDateAdd(p.calendar, p.date, dd, 'constrain');
            total = differencePlainDateTimeWithTotal(isoDateTime(p.date, midnight()), isoDateTime(td, timeRecord(tt.hour, tt.minute, tt.second, tt.millisecond, tt.microsecond, tt.nanosecond)), p.calendar, unit);
        } else {
            var lu = defaultLargestUnit(s);
            if (isCalendarUnit(lu) || isCalendarUnit(unit)) throw RE('relativeTo is required for years, months or weeks');
            total = totalTimeDuration(toInternalDurationWith24HourDays(s).time, unit);
        }
        return total;
    });
    function durationToString(d, precision) {
        var sign = durationSign(d), big = function (v) { return BigInt(Math.abs(v)).toString(); };
        var datePart = '', timePart = '';
        if (d.years) datePart += big(d.years) + 'Y';
        if (d.months) datePart += big(d.months) + 'M';
        if (d.weeks) datePart += big(d.weeks) + 'W';
        if (d.days) datePart += big(d.days) + 'D';
        if (d.hours) timePart += big(d.hours) + 'H';
        if (d.minutes) timePart += big(d.minutes) + 'M';
        var zeroMinutesAndHigher = !d.years && !d.months && !d.weeks && !d.days && !d.hours && !d.minutes;
        var secs = babs(timeDurationFromComponents(0, 0, d.seconds, d.milliseconds, d.microseconds, d.nanoseconds));
        if (secs !== 0n || zeroMinutesAndHigher || precision !== 'auto') {
            timePart += (secs / 1000000000n).toString() + formatFraction(Number(secs % 1000000000n), precision) + 'S';
        }
        var r = (sign < 0 ? '-' : '') + 'P' + datePart;
        if (timePart) r += 'T' + timePart;
        return r;
    }
    defMethod(DP, 'toString', 0, function (options) {
        var s = slot(this, 'Duration'), o = getOptionsObject(options);
        var digits = getFractionalSecondDigitsOption(o);
        var mode = getRoundingModeOption(o, 'trunc');
        var smallestUnit = getUnitOption(o, 'smallestUnit', undefined);
        validateUnit(smallestUnit, 'time');
        if (smallestUnit === 'hour' || smallestUnit === 'minute') throw RE('smallestUnit must be second or smaller');
        var pr = secondsStringPrecision(smallestUnit, digits);
        if (pr.unit === 'nanosecond' && pr.increment === 1) return durationToString(s, pr.precision);
        var lu = defaultLargestUnit(s), id = toInternalDuration(s);
        var t = roundTimeDuration(id.time, pr.increment, pr.unit, mode);
        var rd = temporalDurationFromInternal(internalDuration(id.date, t), largerUnit(lu, 'second'));
        return durationToString(slot(rd), pr.precision);
    });
    defMethod(DP, 'toJSON', 0, function () { return durationToString(slot(this, 'Duration'), 'auto'); });
    defMethod(DP, 'toLocaleString', 0, function (locales, options) {
        var s = slot(this, 'Duration');
        if (global.Intl && typeof global.Intl.DurationFormat === 'function') return new global.Intl.DurationFormat(locales, options).format(this);
        return durationToString(s, 'auto');
    });
    noValueOf(Duration);
})(Duration.prototype);
