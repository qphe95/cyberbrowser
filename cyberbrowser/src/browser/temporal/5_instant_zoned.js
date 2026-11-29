/* ---- 5_instant_zoned: Temporal.Instant, Temporal.ZonedDateTime ---- */
function toBigIntValue(v) {
    /* ToBigInt */
    if (isObject(v)) v = ordinaryToPrimitive(v, 'number');
    if (typeof v === 'bigint') return v;
    if (typeof v === 'boolean') return v ? 1n : 0n;
    if (typeof v === 'string') { try { return BigInt(v); } catch (e) { throw new SyntaxError('cannot convert ' + JSON.stringify(v) + ' to a BigInt'); } }
    throw TE('cannot convert ' + (typeof v) + ' to a BigInt');
}
function checkISODaysRange(date) { if (Math.abs(epochDays(date.year, date.month, date.day)) > 100000000) throw RE('date out of range'); }
function roundAsIfPositive(x, inc, mode) {
    inc = BigInt(inc);
    var q = bdivFloor(x, inc), r = x - q * inc;
    if (r === 0n) return x;
    var um = unsignedMode(mode, false), twice = r * 2n;
    var cmp = twice < inc ? -1 : twice > inc ? 1 : 0;
    return (applyUnsigned(um, cmp, bmod(q, 2n) === 0n) ? q + 1n : q) * inc;
}
function isoDateTimeToString(dt, cal, precision, showCalendar) {
    return formatDate(dt.date) + 'T' + formatTime(dt.time, precision) + formatCalendarAnnotation(cal, showCalendar);
}
function toTemporalInstantNs(item) {
    if (isObject(item)) {
        if (is(item, 'Instant') || is(item, 'ZonedDateTime')) return slot(item).epochNs;
        item = toPrimitiveString(item);
    }
    if (typeof item !== 'string') throw TE('instant must be a string or object');
    var p = parseISO(item, ['instant']);
    var off = p.z ? 0 : parseOffsetString(p.offset);
    var t = p.time;
    var bal = balanceISODateTime(p.year, p.month, p.day, t.hour, t.minute, t.second, t.millisecond, t.microsecond, t.nanosecond - off);
    checkISODaysRange(bal.date);
    return checkEpochNs(utcEpochNs(bal));
}
function createInstant(ns) { return create('Instant', { epochNs: ns }); }
function createZoned(ns, tz, cal) { return create('ZonedDateTime', { epochNs: ns, timeZone: tz, calendar: cal }); }
function instantToString(ns, tz, precision) {
    var out = tz === undefined ? 'UTC' : tz;
    var off = getOffsetNsFor(out, ns), dt = epochNsToISODateTime(ns, off);
    return isoDateTimeToString(dt, 'iso8601', precision, 'never') + (tz === undefined ? 'Z' : formatOffsetRounded(off));
}
var INSTANT_ROUND_MAX = { hour: 24, minute: 1440, second: 86400, millisecond: 8.64e7, microsecond: 8.64e10, nanosecond: 8.64e13 };

var Instant = makeClass('Instant', 1, function (epochNs) {
    var ns = toBigIntValue(epochNs);
    return { epochNs: checkEpochNs(ns) };
});
(function (P) {
    defMethod(Instant, 'from', 1, function (item) { return createInstant(toTemporalInstantNs(item)); });
    defMethod(Instant, 'fromEpochMilliseconds', 1, function (ms) {
        var n = toNumber(ms);
        if (!Number.isInteger(n)) throw RE('epochMilliseconds must be an integer');
        return createInstant(checkEpochNs(BigInt(n) * 1000000n));
    });
    defMethod(Instant, 'fromEpochNanoseconds', 1, function (ns) { return createInstant(checkEpochNs(toBigIntValue(ns))); });
    defMethod(Instant, 'compare', 2, function (a, b) { var x = toTemporalInstantNs(a), y = toTemporalInstantNs(b); return x < y ? -1 : x > y ? 1 : 0; });
    defGetter(P, 'epochMilliseconds', function () { return Number(bdivFloor(slot(this, 'Instant').epochNs, 1000000n)); });
    defGetter(P, 'epochNanoseconds', function () { return slot(this, 'Instant').epochNs; });
    function addToInstant(op, self, like) {
        var s = slot(self, 'Instant'), d = toTemporalDuration(like);
        if (op === 'subtract') d = negateRecord(d);
        var lu = defaultLargestUnit(d);
        if (isDateUnit(lu)) throw RE('cannot add a duration with ' + lu + 's to an instant');
        var id = toInternalDurationWith24HourDays(d);
        return createInstant(checkEpochNs(s.epochNs + id.time));
    }
    defMethod(P, 'add', 1, function (d) { return addToInstant('add', this, d); });
    defMethod(P, 'subtract', 1, function (d) { return addToInstant('subtract', this, d); });
    function diff(op, self, other, options) {
        var s = slot(self, 'Instant'), o = toTemporalInstantNs(other);
        var opts = getOptionsObject(options), st = getDifferenceSettings(op, opts, 'time', [], 'nanosecond', 'second');
        var id = differenceInstant(s.epochNs, o, st.roundingIncrement, st.smallestUnit, st.roundingMode);
        var r = temporalDurationFromInternal(id, st.largestUnit);
        return op === 'since' ? createDuration(negateRecord(slot(r))) : r;
    }
    defMethod(P, 'until', 1, function (other, options) { return diff('until', this, other, options); });
    defMethod(P, 'since', 1, function (other, options) { return diff('since', this, other, options); });
    defMethod(P, 'round', 1, function (roundTo) {
        var s = slot(this, 'Instant');
        if (roundTo === undefined) throw TE('roundTo is required');
        var o;
        if (typeof roundTo === 'string') { o = Object.create(null); o.smallestUnit = roundTo; }
        else o = getOptionsObject(roundTo);
        var inc = getRoundingIncrementOption(o), mode = getRoundingModeOption(o, 'halfExpand');
        var unit = getUnitOption(o, 'smallestUnit', REQUIRED);
        validateUnit(unit, 'time');
        validateIncrement(inc, INSTANT_ROUND_MAX[unit], true);
        return createInstant(roundAsIfPositive(s.epochNs, UNIT_NS[unit] * BigInt(inc), mode));
    });
    defMethod(P, 'equals', 1, function (other) { var s = slot(this, 'Instant'), o = toTemporalInstantNs(other); return s.epochNs === o; });
    defMethod(P, 'toString', 0, function (options) {
        var s = slot(this, 'Instant'), o = getOptionsObject(options);
        var digits = getFractionalSecondDigitsOption(o), mode = getRoundingModeOption(o, 'trunc');
        var unit = getUnitOption(o, 'smallestUnit', undefined), tzv = o.timeZone;
        validateUnit(unit, 'time');
        if (unit === 'hour') throw RE('smallestUnit must not be hour');
        var tz = tzv === undefined ? undefined : toTimeZoneIdentifier(tzv);
        var pr = secondsStringPrecision(unit, digits);
        var ns = roundAsIfPositive(s.epochNs, UNIT_NS[pr.unit] * BigInt(pr.increment), mode);
        return instantToString(ns, tz, pr.precision);
    });
    defMethod(P, 'toJSON', 0, function () { return instantToString(slot(this, 'Instant').epochNs, undefined, 'auto'); });
    defMethod(P, 'toLocaleString', 0, function (locales, options) { slot(this, 'Instant'); return dtfFormat(this, locales, options); });
    noValueOf(Instant);
    defMethod(P, 'toZonedDateTimeISO', 1, function (tz) { var s = slot(this, 'Instant'); return createZoned(s.epochNs, toTimeZoneIdentifier(tz), 'iso8601'); });
})(Instant.prototype);

/* ---- ZonedDateTime ---- */
function timeZoneFromIdentifierString(tz) {
    /* (the constructor: an identifier, not an ISO string) */
    var p = new Parser(tz), o = pOffset(p, false);
    if (o && p.done()) return formatOffsetTimeZone(o.ns);
    if (/^[+-]/.test(tz)) throw RE('invalid time zone offset ' + JSON.stringify(tz));
    var rec = availableNamedTimeZone(tz);
    if (!rec) throw RE('unknown time zone ' + JSON.stringify(tz));
    return rec.identifier;
}
function calendarFromString(cal) {
    if (cal === undefined) return 'iso8601';
    if (typeof cal !== 'string') throw TE('calendar must be a string');
    return canonicalizeCalendar(cal);
}
function zonedDT(s) { return getISODateTimeFor(s.timeZone, s.epochNs); }
function isPartialTemporalObject(v) {
    if (!isObject(v)) return false;
    var sl = slots.get(v);
    if (sl && sl.kind !== 'Duration' && sl.kind !== 'Instant') return false;
    if (v.calendar !== undefined) return false;
    if (v.timeZone !== undefined) return false;
    return true;
}
function interpretDateTimeFields(cal, fields, overflow) {
    var d = calendarDateFromFields(cal, fields, overflow);
    var t = regulateTime(fields.hour, fields.minute, fields.second, fields.millisecond, fields.microsecond, fields.nanosecond, overflow);
    return { date: d, time: t };
}
function toTemporalZoned(item, options) {
    var offsetBehaviour = 'option', matchMinutes = false, cal, tz, offsetString, date, time, disambiguation, offsetOpt, o;
    if (isObject(item)) {
        if (isZoned(item)) {
            o = getOptionsObject(options);
            getDisambiguationOption(o); getOffsetOption(o, 'reject'); getOverflowOption(o);
            var s = slot(item);
            return { epochNs: s.epochNs, timeZone: s.timeZone, calendar: s.calendar };
        }
        cal = getCalendarWithISODefault(item);
        var f = prepareCalendarFields(cal, item, ['year', 'month', 'monthCode', 'day'], TIME_FIELDS.concat(['offset', 'timeZone']), ['timeZone']);
        tz = f.timeZone; offsetString = f.offset;
        o = getOptionsObject(options);
        disambiguation = getDisambiguationOption(o); offsetOpt = getOffsetOption(o, 'reject');
        var overflow = getOverflowOption(o);
        var r = interpretDateTimeFields(cal, f, overflow);
        date = r.date; time = r.time;
        if (offsetString === undefined) offsetBehaviour = 'wall';
    } else {
        if (typeof item !== 'string') throw TE('zoned date-time must be a string or object');
        var p = parseISO(item, ['zoned']);
        tz = toTimeZoneIdentifier(p.tzAnnotation);
        offsetString = p.offset;
        if (p.z) offsetBehaviour = 'exact';
        else if (offsetString === undefined) offsetBehaviour = 'wall';
        cal = canonicalizeCalendar(p.calendar === undefined ? 'iso8601' : p.calendar);
        matchMinutes = true;
        if (offsetString !== undefined && /^[+-]\d\d(?::?\d\d)(?::?\d\d)/.test(offsetString)) matchMinutes = false;
        o = getOptionsObject(options);
        disambiguation = getDisambiguationOption(o); offsetOpt = getOffsetOption(o, 'reject'); getOverflowOption(o);
        date = isoDate(p.year, p.month, p.day);
        time = p.time === undefined ? 'start-of-day' : p.time;
    }
    var offNs = offsetBehaviour === 'option' ? parseOffsetString(offsetString) : 0;
    var ns = interpretOffset(date, time, offsetBehaviour, offNs, tz, disambiguation, offsetOpt, matchMinutes);
    return { epochNs: ns, timeZone: tz, calendar: cal };
}
var ZonedDateTime = makeClass('ZonedDateTime', 2, function (epochNs, timeZone, calendar) {
    var ns = checkEpochNs(toBigIntValue(epochNs));
    if (typeof timeZone !== 'string') throw TE('time zone must be a string');
    var tz = timeZoneFromIdentifierString(timeZone);
    return { epochNs: ns, timeZone: tz, calendar: calendarFromString(calendar) };
});
(function (P) {
    var Z = 'ZonedDateTime';
    defMethod(ZonedDateTime, 'from', 1, function (item, options) { var r = toTemporalZoned(item, options); return createZoned(r.epochNs, r.timeZone, r.calendar); });
    defMethod(ZonedDateTime, 'compare', 2, function (a, b) { var x = toTemporalZoned(a).epochNs, y = toTemporalZoned(b).epochNs; return x < y ? -1 : x > y ? 1 : 0; });
    defGetter(P, 'calendarId', function () { return slot(this, Z).calendar; });
    defGetter(P, 'timeZoneId', function () { return slot(this, Z).timeZone; });
    function cdate(self) { var s = slot(self, Z); return calendarISOToDate(s.calendar, zonedDT(s).date); }
    ['era', 'eraYear', 'year', 'month', 'monthCode', 'day', 'dayOfWeek', 'dayOfYear', 'daysInWeek', 'daysInMonth', 'daysInYear', 'monthsInYear', 'inLeapYear'].forEach(function (k) {
        defGetter(P, k, function () { return cdate(this)[k]; });
    });
    defGetter(P, 'weekOfYear', function () { return cdate(this).weekOfYear.week; });
    defGetter(P, 'yearOfWeek', function () { return cdate(this).weekOfYear.year; });
    TIME_FIELDS.forEach(function (k) { defGetter(P, k, function () { return zonedDT(slot(this, Z)).time[k]; }); });
    defGetter(P, 'epochMilliseconds', function () { return Number(bdivFloor(slot(this, Z).epochNs, 1000000n)); });
    defGetter(P, 'epochNanoseconds', function () { return slot(this, Z).epochNs; });
    defGetter(P, 'hoursInDay', function () {
        var s = slot(this, Z), d = zonedDT(s).date;
        var a = getStartOfDay(s.timeZone, d), b = getStartOfDay(s.timeZone, balanceISODate(d.year, d.month, d.day + 1));
        return totalTimeDuration(b - a, 'hour');
    });
    defGetter(P, 'offsetNanoseconds', function () { var s = slot(this, Z); return getOffsetNsFor(s.timeZone, s.epochNs); });
    defGetter(P, 'offset', function () { var s = slot(this, Z); return formatOffsetNs(getOffsetNsFor(s.timeZone, s.epochNs)); });
    defMethod(P, 'with', 1, function (like, options) {
        var s = slot(this, Z);
        if (!isPartialTemporalObject(like)) throw TE('invalid argument to with()');
        var off = getOffsetNsFor(s.timeZone, s.epochNs), dt = epochNsToISODateTime(s.epochNs, off);
        var fields = isoDateToFields(s.calendar, dt.date, 'date');
        TIME_FIELDS.forEach(function (k) { fields[k] = dt.time[k]; });
        fields.offset = formatOffsetNs(off);
        var partial = prepareCalendarFields(s.calendar, like, ['year', 'month', 'monthCode', 'day'], TIME_FIELDS.concat(['offset']), 'partial');
        fields = calendarMergeFields(s.calendar, fields, partial);
        var o = getOptionsObject(options);
        var dis = getDisambiguationOption(o), offOpt = getOffsetOption(o, 'prefer'), overflow = getOverflowOption(o);
        var r = interpretDateTimeFields(s.calendar, fields, overflow);
        var newOff = parseOffsetString(fields.offset);
        var ns = interpretOffset(r.date, r.time, 'option', newOff, s.timeZone, dis, offOpt, false);
        return createZoned(ns, s.timeZone, s.calendar);
    });
    defMethod(P, 'withPlainTime', 0, function (timeLike) {
        var s = slot(this, Z), dt = zonedDT(s), ns;
        if (timeLike === undefined) ns = getStartOfDay(s.timeZone, dt.date);
        else { var t = toTemporalTime(timeLike); ns = getEpochNsFor(s.timeZone, isoDateTime(dt.date, t), 'compatible'); }
        return createZoned(ns, s.timeZone, s.calendar);
    });
    defMethod(P, 'withTimeZone', 1, function (tz) { var s = slot(this, Z); return createZoned(s.epochNs, toTimeZoneIdentifier(tz), s.calendar); });
    defMethod(P, 'withCalendar', 1, function (cal) { var s = slot(this, Z); return createZoned(s.epochNs, s.timeZone, toCalendarIdentifier(cal)); });
    function addTo(op, self, like, options) {
        var s = slot(self, Z), d = toTemporalDuration(like);
        if (op === 'subtract') d = negateRecord(d);
        var o = getOptionsObject(options), overflow = getOverflowOption(o);
        return createZoned(addZonedDateTime(s.epochNs, s.timeZone, s.calendar, toInternalDuration(d), overflow), s.timeZone, s.calendar);
    }
    defMethod(P, 'add', 1, function (d, o) { return addTo('add', this, d, o); });
    defMethod(P, 'subtract', 1, function (d, o) { return addTo('subtract', this, d, o); });
    function diff(op, self, other, options) {
        var s = slot(self, Z), ot = toTemporalZoned(other);
        if (s.calendar !== ot.calendar) throw RE('calendars differ');
        var o = getOptionsObject(options), st = getDifferenceSettings(op, o, 'datetime', [], 'nanosecond', 'hour');
        var r;
        if (!isDateUnit(st.largestUnit)) {
            r = temporalDurationFromInternal(differenceInstant(s.epochNs, ot.epochNs, st.roundingIncrement, st.smallestUnit, st.roundingMode), st.largestUnit);
        } else {
            if (!timeZoneEquals(s.timeZone, ot.timeZone)) throw RE('time zones differ');
            if (s.epochNs === ot.epochNs) return zeroDuration();
            var id = differenceZonedDateTimeWithRounding(s.epochNs, ot.epochNs, s.timeZone, s.calendar, st.largestUnit, st.roundingIncrement, st.smallestUnit, st.roundingMode);
            r = temporalDurationFromInternal(id, 'hour');
        }
        return op === 'since' ? createDuration(negateRecord(slot(r))) : r;
    }
    defMethod(P, 'until', 1, function (other, o) { return diff('until', this, other, o); });
    defMethod(P, 'since', 1, function (other, o) { return diff('since', this, other, o); });
    defMethod(P, 'round', 1, function (roundTo) {
        var s = slot(this, Z);
        if (roundTo === undefined) throw TE('roundTo is required');
        var o;
        if (typeof roundTo === 'string') { o = Object.create(null); o.smallestUnit = roundTo; }
        else o = getOptionsObject(roundTo);
        var inc = getRoundingIncrementOption(o), mode = getRoundingModeOption(o, 'halfExpand');
        var unit = getUnitOption(o, 'smallestUnit', REQUIRED);
        validateUnit(unit, 'time', ['day']);
        if (unit === 'day') validateIncrement(inc, 1, true);
        else validateIncrement(inc, maximumIncrement(unit), false);
        if (unit === 'nanosecond' && inc === 1) return createZoned(s.epochNs, s.timeZone, s.calendar);
        var dt = zonedDT(s), ns;
        if (unit === 'day') {
            var a = getStartOfDay(s.timeZone, dt.date), b = getStartOfDay(s.timeZone, balanceISODate(dt.date.year, dt.date.month, dt.date.day + 1));
            ns = a + roundAsIfPositive(s.epochNs - a, b - a, mode);
        } else {
            var t = roundTime(dt.time, inc, unit, mode);
            var rd = balanceISODate(dt.date.year, dt.date.month, dt.date.day + t.days);
            ns = interpretOffset(rd, timeRecord(t.hour, t.minute, t.second, t.millisecond, t.microsecond, t.nanosecond), 'option', getOffsetNsFor(s.timeZone, s.epochNs), s.timeZone, 'compatible', 'prefer', false);
        }
        return createZoned(ns, s.timeZone, s.calendar);
    });
    defMethod(P, 'equals', 1, function (other) {
        var s = slot(this, Z), o = toTemporalZoned(other);
        return s.epochNs === o.epochNs && timeZoneEquals(s.timeZone, o.timeZone) && s.calendar === o.calendar;
    });
    function zonedToString(s, precision, showCal, showTz, showOffset, inc, unit, mode) {
        var ns = roundAsIfPositive(s.epochNs, UNIT_NS[unit || 'nanosecond'] * BigInt(inc || 1), mode || 'trunc');
        var off = getOffsetNsFor(s.timeZone, ns), dt = epochNsToISODateTime(ns, off);
        var r = isoDateTimeToString(dt, 'iso8601', precision, 'never');
        if (showOffset !== 'never') r += formatOffsetRounded(off);
        if (showTz !== 'never') r += '[' + (showTz === 'critical' ? '!' : '') + s.timeZone + ']';
        return r + formatCalendarAnnotation(s.calendar, showCal);
    }
    defMethod(P, 'toString', 0, function (options) {
        var s = slot(this, Z), o = getOptionsObject(options);
        var showCal = getShowCalendarOption(o), digits = getFractionalSecondDigitsOption(o), showOffset = getShowOffsetOption(o);
        var mode = getRoundingModeOption(o, 'trunc'), unit = getUnitOption(o, 'smallestUnit', undefined), showTz = getShowTimeZoneOption(o);
        validateUnit(unit, 'time');
        if (unit === 'hour') throw RE('smallestUnit must not be hour');
        var pr = secondsStringPrecision(unit, digits);
        return zonedToString(s, pr.precision, showCal, showTz, showOffset, pr.increment, pr.unit, mode);
    });
    defMethod(P, 'toJSON', 0, function () { return zonedToString(slot(this, Z), 'auto', 'auto', 'auto', 'auto'); });
    defMethod(P, 'toLocaleString', 0, function (locales, options) { slot(this, Z); return dtfFormat(this, locales, options); });
    noValueOf(ZonedDateTime);
    defMethod(P, 'startOfDay', 0, function () { var s = slot(this, Z); return createZoned(getStartOfDay(s.timeZone, zonedDT(s).date), s.timeZone, s.calendar); });
    defMethod(P, 'getTimeZoneTransition', 1, function (dirParam) {
        var s = slot(this, Z);
        if (dirParam === undefined) throw TE('direction is required');
        var o;
        if (typeof dirParam === 'string') { o = Object.create(null); o.direction = dirParam; }
        else o = getOptionsObject(dirParam);
        var dir = getDirectionOption(o);
        if (isOffsetZone(s.timeZone)) return null;
        var t = namedTransition(s.timeZone, s.epochNs, dir === 'next' ? 1 : -1);
        return t === null ? null : createZoned(t, s.timeZone, s.calendar);
    });
    defMethod(P, 'toInstant', 0, function () { return createInstant(slot(this, Z).epochNs); });
    defMethod(P, 'toPlainDate', 0, function () { var s = slot(this, Z); return createPlainDate(zonedDT(s).date, s.calendar); });
    defMethod(P, 'toPlainTime', 0, function () { var s = slot(this, Z); return createPlainTime(zonedDT(s).time); });
    defMethod(P, 'toPlainDateTime', 0, function () { var s = slot(this, Z); return createPlainDateTime(zonedDT(s), s.calendar); });
})(ZonedDateTime.prototype);
