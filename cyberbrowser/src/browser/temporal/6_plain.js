/* ---- 6_plain: PlainDate, PlainTime, PlainDateTime, PlainYearMonth, PlainMonthDay, Now, the Temporal object ---- */
function createPlainDate(date, cal) { checkISODate(date); return create('PlainDate', { date: date, calendar: cal }); }
function createPlainTime(t) { return create('PlainTime', { time: timeRecord(t.hour, t.minute, t.second, t.millisecond, t.microsecond, t.nanosecond) }); }
function createPlainDateTime(dt, cal) { checkISODateTime(dt); return create('PlainDateTime', { dt: dt, calendar: cal }); }
function createYearMonth(date, cal) { if (!isoYearMonthWithinLimits(date.year, date.month)) throw RE('year-month out of range'); return create('PlainYearMonth', { date: date, calendar: cal }); }
function createMonthDay(date, cal) { checkISODate(date); return create('PlainMonthDay', { date: date, calendar: cal }); }
function stripTime(t) { return timeRecord(t.hour, t.minute, t.second, t.millisecond, t.microsecond, t.nanosecond); }
var DATE_FIELDS = ['year', 'month', 'monthCode', 'day'];
function overflowFrom(options) { return getOverflowOption(getOptionsObject(options)); }
function parseCalendarOf(p) { return canonicalizeCalendar(p.calendar === undefined ? 'iso8601' : p.calendar); }

/* ---- conversions ---- */
function toTemporalDate(item, options) {
    if (isObject(item)) {
        if (is(item, 'PlainDate')) { overflowFrom(options); var s = slot(item); return { date: s.date, calendar: s.calendar }; }
        if (isZoned(item)) { var z = slot(item), dt = zonedDT(z); overflowFrom(options); return { date: dt.date, calendar: z.calendar }; }
        if (is(item, 'PlainDateTime')) { overflowFrom(options); var p = slot(item); return { date: p.dt.date, calendar: p.calendar }; }
        var cal = getCalendarWithISODefault(item);
        var f = prepareCalendarFields(cal, item, DATE_FIELDS, [], []);
        var ov = overflowFrom(options);
        return { date: calendarDateFromFields(cal, f, ov), calendar: cal };
    }
    if (typeof item !== 'string') throw TE('date must be a string or object');
    var r = parseISO(item, ['datetime']);
    var c = parseCalendarOf(r);
    overflowFrom(options);
    return { date: checkISODate(isoDate(r.year, r.month, r.day)), calendar: c };
}
function toTemporalTimeRecord(like, partial) {
    var r = {}, any = false, names = ['hour', 'microsecond', 'millisecond', 'minute', 'nanosecond', 'second'];
    for (var i = 0; i < names.length; i++) {
        var v = like[names[i]];
        if (v !== undefined) { any = true; r[names[i]] = toIntegerWithTruncation(v); }
        else if (!partial) r[names[i]] = 0;
    }
    if (!any) throw TE('time-like object has no time properties');
    return r;
}
function toTemporalTime(item, options) {
    if (isObject(item)) {
        if (is(item, 'PlainTime')) { overflowFrom(options); return slot(item).time; }
        if (is(item, 'PlainDateTime')) { overflowFrom(options); return stripTime(slot(item).dt.time); }
        if (isZoned(item)) { var dt = zonedDT(slot(item)); overflowFrom(options); return stripTime(dt.time); }
        var r = toTemporalTimeRecord(item, false);
        var ov = overflowFrom(options);
        return regulateTime(r.hour, r.minute, r.second, r.millisecond, r.microsecond, r.nanosecond, ov);
    }
    if (typeof item !== 'string') throw TE('time must be a string or object');
    var p = parseISO(item, ['time']);
    if (p.time === undefined) throw RE('a time is required');
    overflowFrom(options);
    return p.time;
}
function toTimeOrMidnight(v) { return v === undefined ? midnight() : toTemporalTime(v); }
function toTemporalDateTime(item, options) {
    if (isObject(item)) {
        if (is(item, 'PlainDateTime')) { overflowFrom(options); var s = slot(item); return { dt: s.dt, calendar: s.calendar }; }
        if (isZoned(item)) { var z = slot(item), zdt = zonedDT(z); overflowFrom(options); return { dt: zdt, calendar: z.calendar }; }
        if (is(item, 'PlainDate')) { overflowFrom(options); var d = slot(item); return { dt: checkISODateTime(isoDateTime(d.date, midnight())), calendar: d.calendar }; }
        var cal = getCalendarWithISODefault(item);
        var f = prepareCalendarFields(cal, item, DATE_FIELDS, TIME_FIELDS, []);
        var ov = overflowFrom(options);
        var r = interpretDateTimeFields(cal, f, ov);
        return { dt: checkISODateTime(isoDateTime(r.date, r.time)), calendar: cal };
    }
    if (typeof item !== 'string') throw TE('date-time must be a string or object');
    var p = parseISO(item, ['datetime']);
    var c = parseCalendarOf(p);
    overflowFrom(options);
    return { dt: checkISODateTime(isoDateTime(isoDate(p.year, p.month, p.day), p.time || midnight())), calendar: c };
}
function toTemporalYearMonth(item, options) {
    if (isObject(item)) {
        if (is(item, 'PlainYearMonth')) { overflowFrom(options); var s = slot(item); return { date: s.date, calendar: s.calendar }; }
        var cal = getCalendarWithISODefault(item);
        var f = prepareCalendarFields(cal, item, ['year', 'month', 'monthCode'], [], []);
        var ov = overflowFrom(options);
        return { date: calendarYearMonthFromFields(cal, f, ov), calendar: cal };
    }
    if (typeof item !== 'string') throw TE('year-month must be a string or object');
    var p = parseISO(item, ['yearmonth']);
    var c = parseCalendarOf(p);
    if (p.short && c !== 'iso8601') throw RE('a year-month string without a day must be ISO 8601');
    overflowFrom(options);
    var d = isoDate(p.year, p.month, p.day === undefined ? 1 : p.day);
    if (!isoYearMonthWithinLimits(d.year, d.month)) throw RE('year-month out of range');
    return { date: calendarYearMonthFromFields(c, isoDateToFields(c, d, 'year-month'), 'constrain'), calendar: c };
}
function toTemporalMonthDay(item, options) {
    if (isObject(item)) {
        if (is(item, 'PlainMonthDay')) { overflowFrom(options); var s = slot(item); return { date: s.date, calendar: s.calendar }; }
        var cal = getCalendarWithISODefault(item);
        var f = prepareCalendarFields(cal, item, DATE_FIELDS, [], []);
        var ov = overflowFrom(options);
        return { date: calendarMonthDayFromFields(cal, f, ov), calendar: cal };
    }
    if (typeof item !== 'string') throw TE('month-day must be a string or object');
    var p = parseISO(item, ['monthday']);
    var c = parseCalendarOf(p);
    if (p.short && c !== 'iso8601') throw RE('a month-day string without a year must be ISO 8601');
    overflowFrom(options);
    if (p.year === undefined) return { date: isoDate(1972, p.month, p.day), calendar: c };
    var d = isoDate(p.year, p.month, p.day);
    if (c !== 'iso8601') checkISODate(d);
    return { date: calendarMonthDayFromFields(c, isoDateToFields(c, d, 'month-day'), 'constrain'), calendar: c };
}
function calendarGetters(P, kind, get, names) {
    names.forEach(function (k) {
        if (k === 'weekOfYear') defGetter(P, k, function () { var s = slot(this, kind); return calendarISOToDate(s.calendar, get(s)).weekOfYear.week; });
        else if (k === 'yearOfWeek') defGetter(P, k, function () { var s = slot(this, kind); return calendarISOToDate(s.calendar, get(s)).weekOfYear.year; });
        else defGetter(P, k, function () { var s = slot(this, kind); return calendarISOToDate(s.calendar, get(s))[k]; });
    });
}
var DATE_GETTERS = ['era', 'eraYear', 'year', 'month', 'monthCode', 'day', 'dayOfWeek', 'dayOfYear', 'weekOfYear', 'yearOfWeek', 'daysInWeek', 'daysInMonth', 'daysInYear', 'monthsInYear', 'inLeapYear'];
function sinceNegate(op, d) { return op === 'since' ? createDuration(negateRecord(slot(d))) : d; }
function zeroDuration() { return createDuration({ years: 0, months: 0, weeks: 0, days: 0, hours: 0, minutes: 0, seconds: 0, milliseconds: 0, microseconds: 0, nanoseconds: 0 }); }
function getRoundTo(roundTo) {
    if (roundTo === undefined) throw TE('roundTo is required');
    if (typeof roundTo === 'string') { var o = Object.create(null); o.smallestUnit = roundTo; return o; }
    return getOptionsObject(roundTo);
}

/* ---- PlainDate ---- */
var PlainDate = makeClass('PlainDate', 3, function (y, m, d, cal) {
    y = toIntegerWithTruncation(y); m = toIntegerWithTruncation(m); d = toIntegerWithTruncation(d);
    var c = calendarFromString(cal);
    if (!isValidISODate(y, m, d)) throw RE('invalid date');
    return { date: checkISODate(isoDate(y, m, d)), calendar: c };
});
(function (P) {
    var K = 'PlainDate';
    defMethod(PlainDate, 'from', 1, function (item, options) { var r = toTemporalDate(item, options); return createPlainDate(r.date, r.calendar); });
    defMethod(PlainDate, 'compare', 2, function (a, b) { return compareISODate(toTemporalDate(a).date, toTemporalDate(b).date); });
    defGetter(P, 'calendarId', function () { return slot(this, K).calendar; });
    calendarGetters(P, K, function (s) { return s.date; }, DATE_GETTERS);
    defMethod(P, 'toPlainYearMonth', 0, function () { var s = slot(this, K); return createYearMonth(calendarYearMonthFromFields(s.calendar, isoDateToFields(s.calendar, s.date, 'date'), 'constrain'), s.calendar); });
    defMethod(P, 'toPlainMonthDay', 0, function () { var s = slot(this, K); return createMonthDay(calendarMonthDayFromFields(s.calendar, isoDateToFields(s.calendar, s.date, 'date'), 'constrain'), s.calendar); });
    function addTo(op, self, like, options) {
        var s = slot(self, K), d = toTemporalDuration(like);
        if (op === 'subtract') d = negateRecord(d);
        var dd = toDateDurationWithoutTime(d), ov = overflowFrom(options);
        return createPlainDate(calendarDateAdd(s.calendar, s.date, dd, ov), s.calendar);
    }
    defMethod(P, 'add', 1, function (d, o) { return addTo('add', this, d, o); });
    defMethod(P, 'subtract', 1, function (d, o) { return addTo('subtract', this, d, o); });
    defMethod(P, 'with', 1, function (like, options) {
        var s = slot(this, K);
        if (!isPartialTemporalObject(like)) throw TE('invalid argument to with()');
        var fields = isoDateToFields(s.calendar, s.date, 'date');
        var partial = prepareCalendarFields(s.calendar, like, DATE_FIELDS, [], 'partial');
        fields = calendarMergeFields(s.calendar, fields, partial);
        var ov = overflowFrom(options);
        return createPlainDate(calendarDateFromFields(s.calendar, fields, ov), s.calendar);
    });
    defMethod(P, 'withCalendar', 1, function (cal) { var s = slot(this, K); return createPlainDate(s.date, toCalendarIdentifier(cal)); });
    function diff(op, self, other, options) {
        var s = slot(self, K), o = toTemporalDate(other);
        if (s.calendar !== o.calendar) throw RE('calendars differ');
        var opts = getOptionsObject(options), st = getDifferenceSettings(op, opts, 'date', [], 'day', 'day');
        if (compareISODate(s.date, o.date) === 0) return zeroDuration();
        var dd = calendarDateUntil(s.calendar, s.date, o.date, st.largestUnit), id = internalDuration(dd, 0n);
        if (st.smallestUnit !== 'day' || st.roundingIncrement !== 1) {
            id = roundRelativeDuration(id, utcEpochNs(isoDateTime(o.date, midnight())), isoDateTime(s.date, midnight()), undefined, s.calendar, st.largestUnit, st.roundingIncrement, st.smallestUnit, st.roundingMode);
        }
        return sinceNegate(op, temporalDurationFromInternal(id, 'day'));
    }
    defMethod(P, 'until', 1, function (other, o) { return diff('until', this, other, o); });
    defMethod(P, 'since', 1, function (other, o) { return diff('since', this, other, o); });
    defMethod(P, 'equals', 1, function (other) { var s = slot(this, K), o = toTemporalDate(other); return compareISODate(s.date, o.date) === 0 && s.calendar === o.calendar; });
    defMethod(P, 'toPlainDateTime', 0, function (t) { var s = slot(this, K); return createPlainDateTime(isoDateTime(s.date, toTimeOrMidnight(t)), s.calendar); });
    defMethod(P, 'toZonedDateTime', 1, function (item) {
        var s = slot(this, K), tz, tt;
        if (isObject(item)) {
            var tzl = item.timeZone;
            if (tzl === undefined) { tz = toTimeZoneIdentifier(item); tt = undefined; }
            else { tz = toTimeZoneIdentifier(tzl); tt = item.plainTime; }
        } else { tz = toTimeZoneIdentifier(item); }
        var ns;
        if (tt === undefined) ns = getStartOfDay(tz, s.date);
        else {
            var t = toTemporalTime(tt), dt = isoDateTime(s.date, t);
            checkISODateTime(dt);
            ns = getEpochNsFor(tz, dt, 'compatible');
        }
        return createZoned(ns, tz, s.calendar);
    });
    defMethod(P, 'toString', 0, function (options) {
        var s = slot(this, K), o = getOptionsObject(options), show = getShowCalendarOption(o);
        return formatDate(s.date) + formatCalendarAnnotation(s.calendar, show);
    });
    defMethod(P, 'toJSON', 0, function () { var s = slot(this, K); return formatDate(s.date) + formatCalendarAnnotation(s.calendar, 'auto'); });
    defMethod(P, 'toLocaleString', 0, function (locales, options) { slot(this, K); return dtfFormat(this, locales, options); });
    noValueOf(PlainDate);
})(PlainDate.prototype);

/* ---- PlainTime ---- */
var PlainTime = makeClass('PlainTime', 0, function () {
    var a = [];
    for (var i = 0; i < 6; i++) a.push(arguments[i] === undefined ? 0 : toIntegerWithTruncation(arguments[i]));
    if (!isValidTime.apply(null, a)) throw RE('invalid time');
    return { time: timeRecord.apply(null, a) };
});
(function (P) {
    var K = 'PlainTime';
    defMethod(PlainTime, 'from', 1, function (item, options) { return createPlainTime(toTemporalTime(item, options)); });
    defMethod(PlainTime, 'compare', 2, function (a, b) { return compareTime(toTemporalTime(a), toTemporalTime(b)); });
    TIME_FIELDS.forEach(function (k) { defGetter(P, k, function () { return slot(this, K).time[k]; }); });
    function addTo(op, self, like) {
        var s = slot(self, K), d = toTemporalDuration(like);
        if (op === 'subtract') d = negateRecord(d);
        var id = toInternalDuration(d);
        return createPlainTime(addTime(s.time, id.time));
    }
    defMethod(P, 'add', 1, function (d) { return addTo('add', this, d); });
    defMethod(P, 'subtract', 1, function (d) { return addTo('subtract', this, d); });
    defMethod(P, 'with', 1, function (like, options) {
        var s = slot(this, K);
        if (!isPartialTemporalObject(like)) throw TE('invalid argument to with()');
        var p = toTemporalTimeRecord(like, true), t = s.time;
        var ov = overflowFrom(options);
        var g = function (k) { return p[k] === undefined ? t[k] : p[k]; };
        return createPlainTime(regulateTime(g('hour'), g('minute'), g('second'), g('millisecond'), g('microsecond'), g('nanosecond'), ov));
    });
    function diff(op, self, other, options) {
        var s = slot(self, K), o = toTemporalTime(other);
        var opts = getOptionsObject(options), st = getDifferenceSettings(op, opts, 'time', [], 'nanosecond', 'hour');
        var t = roundTimeDuration(differenceTime(s.time, o), st.roundingIncrement, st.smallestUnit, st.roundingMode);
        return sinceNegate(op, temporalDurationFromInternal(internalDuration(zeroDateDuration(), t), st.largestUnit));
    }
    defMethod(P, 'until', 1, function (other, o) { return diff('until', this, other, o); });
    defMethod(P, 'since', 1, function (other, o) { return diff('since', this, other, o); });
    defMethod(P, 'round', 1, function (roundTo) {
        var s = slot(this, K), o = getRoundTo(roundTo);
        var inc = getRoundingIncrementOption(o), mode = getRoundingModeOption(o, 'halfExpand');
        var unit = getUnitOption(o, 'smallestUnit', REQUIRED);
        validateUnit(unit, 'time');
        validateIncrement(inc, maximumIncrement(unit), false);
        return createPlainTime(roundTime(s.time, inc, unit, mode));
    });
    defMethod(P, 'equals', 1, function (other) { return compareTime(slot(this, K).time, toTemporalTime(other)) === 0; });
    defMethod(P, 'toString', 0, function (options) {
        var s = slot(this, K), o = getOptionsObject(options);
        var digits = getFractionalSecondDigitsOption(o), mode = getRoundingModeOption(o, 'trunc'), unit = getUnitOption(o, 'smallestUnit', undefined);
        validateUnit(unit, 'time');
        if (unit === 'hour') throw RE('smallestUnit must not be hour');
        var pr = secondsStringPrecision(unit, digits);
        return formatTime(roundTime(s.time, pr.increment, pr.unit, mode), pr.precision);
    });
    defMethod(P, 'toJSON', 0, function () { return formatTime(slot(this, K).time, 'auto'); });
    defMethod(P, 'toLocaleString', 0, function (locales, options) { slot(this, K); return dtfFormat(this, locales, options); });
    noValueOf(PlainTime);
})(PlainTime.prototype);

/* ---- PlainDateTime ---- */
var PlainDateTime = makeClass('PlainDateTime', 3, function (y, m, d, h, mi, s, ms, us, ns, cal) {
    y = toIntegerWithTruncation(y); m = toIntegerWithTruncation(m); d = toIntegerWithTruncation(d);
    var t = [h, mi, s, ms, us, ns].map(function (v) { return v === undefined ? 0 : toIntegerWithTruncation(v); });
    var c = calendarFromString(cal);
    if (!isValidISODate(y, m, d)) throw RE('invalid date');
    if (!isValidTime.apply(null, t)) throw RE('invalid time');
    return { dt: checkISODateTime(isoDateTime(isoDate(y, m, d), timeRecord.apply(null, t))), calendar: c };
});
(function (P) {
    var K = 'PlainDateTime';
    defMethod(PlainDateTime, 'from', 1, function (item, options) { var r = toTemporalDateTime(item, options); return createPlainDateTime(r.dt, r.calendar); });
    defMethod(PlainDateTime, 'compare', 2, function (a, b) { return compareISODateTime(toTemporalDateTime(a).dt, toTemporalDateTime(b).dt); });
    defGetter(P, 'calendarId', function () { return slot(this, K).calendar; });
    calendarGetters(P, K, function (s) { return s.dt.date; }, DATE_GETTERS);
    TIME_FIELDS.forEach(function (k) { defGetter(P, k, function () { return slot(this, K).dt.time[k]; }); });
    defMethod(P, 'with', 1, function (like, options) {
        var s = slot(this, K);
        if (!isPartialTemporalObject(like)) throw TE('invalid argument to with()');
        var fields = isoDateToFields(s.calendar, s.dt.date, 'date');
        TIME_FIELDS.forEach(function (k) { fields[k] = s.dt.time[k]; });
        var partial = prepareCalendarFields(s.calendar, like, DATE_FIELDS, TIME_FIELDS, 'partial');
        fields = calendarMergeFields(s.calendar, fields, partial);
        var ov = overflowFrom(options);
        var r = interpretDateTimeFields(s.calendar, fields, ov);
        return createPlainDateTime(isoDateTime(r.date, r.time), s.calendar);
    });
    defMethod(P, 'withPlainTime', 0, function (t) { var s = slot(this, K); return createPlainDateTime(isoDateTime(s.dt.date, toTimeOrMidnight(t)), s.calendar); });
    defMethod(P, 'withCalendar', 1, function (cal) { var s = slot(this, K); return createPlainDateTime(s.dt, toCalendarIdentifier(cal)); });
    function addTo(op, self, like, options) {
        var s = slot(self, K), d = toTemporalDuration(like);
        if (op === 'subtract') d = negateRecord(d);
        var ov = overflowFrom(options);
        var id = toInternalDurationWith24HourDays(d);
        var tr = addTime(s.dt.time, id.time);
        var dd = adjustDateDuration(id.date, tr.days);
        var date = calendarDateAdd(s.calendar, s.dt.date, dd, ov);
        return createPlainDateTime(isoDateTime(date, stripTime(tr)), s.calendar);
    }
    defMethod(P, 'add', 1, function (d, o) { return addTo('add', this, d, o); });
    defMethod(P, 'subtract', 1, function (d, o) { return addTo('subtract', this, d, o); });
    function diff(op, self, other, options) {
        var s = slot(self, K), o = toTemporalDateTime(other);
        if (s.calendar !== o.calendar) throw RE('calendars differ');
        var opts = getOptionsObject(options), st = getDifferenceSettings(op, opts, 'datetime', [], 'nanosecond', 'day');
        if (compareISODateTime(s.dt, o.dt) === 0) return zeroDuration();
        var id = differencePlainDateTimeWithRounding(s.dt, o.dt, s.calendar, st.largestUnit, st.roundingIncrement, st.smallestUnit, st.roundingMode);
        return sinceNegate(op, temporalDurationFromInternal(id, st.largestUnit));
    }
    defMethod(P, 'until', 1, function (other, o) { return diff('until', this, other, o); });
    defMethod(P, 'since', 1, function (other, o) { return diff('since', this, other, o); });
    function roundDT(dt, inc, unit, mode) {
        var t = roundTime(dt.time, inc, unit, mode);
        return isoDateTime(balanceISODate(dt.date.year, dt.date.month, dt.date.day + t.days), stripTime(t));
    }
    defMethod(P, 'round', 1, function (roundTo) {
        var s = slot(this, K), o = getRoundTo(roundTo);
        var inc = getRoundingIncrementOption(o), mode = getRoundingModeOption(o, 'halfExpand');
        var unit = getUnitOption(o, 'smallestUnit', REQUIRED);
        validateUnit(unit, 'time', ['day']);
        if (unit === 'day') validateIncrement(inc, 1, true);
        else validateIncrement(inc, maximumIncrement(unit), false);
        if (unit === 'nanosecond' && inc === 1) return createPlainDateTime(s.dt, s.calendar);
        return createPlainDateTime(roundDT(s.dt, inc, unit, mode), s.calendar);
    });
    defMethod(P, 'equals', 1, function (other) { var s = slot(this, K), o = toTemporalDateTime(other); return compareISODateTime(s.dt, o.dt) === 0 && s.calendar === o.calendar; });
    defMethod(P, 'toString', 0, function (options) {
        var s = slot(this, K), o = getOptionsObject(options);
        var show = getShowCalendarOption(o), digits = getFractionalSecondDigitsOption(o), mode = getRoundingModeOption(o, 'trunc'), unit = getUnitOption(o, 'smallestUnit', undefined);
        validateUnit(unit, 'time');
        if (unit === 'hour') throw RE('smallestUnit must not be hour');
        var pr = secondsStringPrecision(unit, digits);
        var r = roundDT(s.dt, pr.increment, pr.unit, mode);
        checkISODateTime(r);
        return isoDateTimeToString(r, s.calendar, pr.precision, show);
    });
    defMethod(P, 'toJSON', 0, function () { var s = slot(this, K); return isoDateTimeToString(s.dt, s.calendar, 'auto', 'auto'); });
    defMethod(P, 'toLocaleString', 0, function (locales, options) { slot(this, K); return dtfFormat(this, locales, options); });
    noValueOf(PlainDateTime);
    defMethod(P, 'toZonedDateTime', 1, function (tzLike, options) {
        var s = slot(this, K), tz = toTimeZoneIdentifier(tzLike), o = getOptionsObject(options), dis = getDisambiguationOption(o);
        return createZoned(getEpochNsFor(tz, s.dt, dis), tz, s.calendar);
    });
    defMethod(P, 'toPlainDate', 0, function () { var s = slot(this, K); return createPlainDate(s.dt.date, s.calendar); });
    defMethod(P, 'toPlainTime', 0, function () { return createPlainTime(slot(this, K).dt.time); });
})(PlainDateTime.prototype);

/* ---- PlainYearMonth ---- */
var PlainYearMonth = makeClass('PlainYearMonth', 2, function (y, m, cal, refDay) {
    y = toIntegerWithTruncation(y); m = toIntegerWithTruncation(m);
    var c = calendarFromString(cal);
    var d = refDay === undefined ? 1 : toIntegerWithTruncation(refDay);
    if (!isValidISODate(y, m, d)) throw RE('invalid year-month');
    if (!isoYearMonthWithinLimits(y, m)) throw RE('year-month out of range');
    return { date: isoDate(y, m, d), calendar: c };
});
(function (P) {
    var K = 'PlainYearMonth';
    defMethod(PlainYearMonth, 'from', 1, function (item, options) { var r = toTemporalYearMonth(item, options); return createYearMonth(r.date, r.calendar); });
    defMethod(PlainYearMonth, 'compare', 2, function (a, b) { return compareISODate(toTemporalYearMonth(a).date, toTemporalYearMonth(b).date); });
    defGetter(P, 'calendarId', function () { return slot(this, K).calendar; });
    calendarGetters(P, K, function (s) { return s.date; }, ['era', 'eraYear', 'year', 'month', 'monthCode', 'daysInYear', 'daysInMonth', 'monthsInYear', 'inLeapYear']);
    defMethod(P, 'with', 1, function (like, options) {
        var s = slot(this, K);
        if (!isPartialTemporalObject(like)) throw TE('invalid argument to with()');
        var fields = isoDateToFields(s.calendar, s.date, 'year-month');
        var partial = prepareCalendarFields(s.calendar, like, ['year', 'month', 'monthCode'], [], 'partial');
        fields = calendarMergeFields(s.calendar, fields, partial);
        var ov = overflowFrom(options);
        return createYearMonth(calendarYearMonthFromFields(s.calendar, fields, ov), s.calendar);
    });
    function addTo(op, self, like, options) {
        var s = slot(self, K), d = toTemporalDuration(like);
        if (op === 'subtract') d = negateRecord(d);
        var ov = overflowFrom(options);
        if (d.weeks || d.days || d.hours || d.minutes || d.seconds || d.milliseconds || d.microseconds || d.nanoseconds) throw RE('only years and months can be added to a year-month');
        var fields = isoDateToFields(s.calendar, s.date, 'year-month');
        fields.day = 1;
        var start = calendarDateFromFields(s.calendar, fields, 'constrain');
        var added = calendarDateAdd(s.calendar, start, dateDuration(d.years, d.months, 0, 0), ov);
        return createYearMonth(calendarYearMonthFromFields(s.calendar, isoDateToFields(s.calendar, added, 'year-month'), ov), s.calendar);
    }
    defMethod(P, 'add', 1, function (d, o) { return addTo('add', this, d, o); });
    defMethod(P, 'subtract', 1, function (d, o) { return addTo('subtract', this, d, o); });
    function diff(op, self, other, options) {
        var s = slot(self, K), o = toTemporalYearMonth(other);
        if (s.calendar !== o.calendar) throw RE('calendars differ');
        var opts = getOptionsObject(options), st = getDifferenceSettings(op, opts, 'date', ['week', 'day'], 'month', 'year');
        if (compareISODate(s.date, o.date) === 0) return zeroDuration();
        var tf = isoDateToFields(s.calendar, s.date, 'year-month'); tf.day = 1;
        var td = calendarDateFromFields(s.calendar, tf, 'constrain');
        var of = isoDateToFields(o.calendar, o.date, 'year-month'); of.day = 1;
        var od = calendarDateFromFields(s.calendar, of, 'constrain');
        var dd = calendarDateUntil(s.calendar, td, od, st.largestUnit);
        var id = internalDuration(adjustDateDuration(dd, 0, 0), 0n);
        if (st.smallestUnit !== 'month' || st.roundingIncrement !== 1) {
            id = roundRelativeDuration(id, utcEpochNs(isoDateTime(od, midnight())), isoDateTime(td, midnight()), undefined, s.calendar, st.largestUnit, st.roundingIncrement, st.smallestUnit, st.roundingMode);
        }
        return sinceNegate(op, temporalDurationFromInternal(id, 'day'));
    }
    defMethod(P, 'until', 1, function (other, o) { return diff('until', this, other, o); });
    defMethod(P, 'since', 1, function (other, o) { return diff('since', this, other, o); });
    defMethod(P, 'equals', 1, function (other) { var s = slot(this, K), o = toTemporalYearMonth(other); return compareISODate(s.date, o.date) === 0 && s.calendar === o.calendar; });
    function ymString(s, show) {
        var r = formatYear(s.date.year) + '-' + pad(s.date.month, 2);
        if (show === 'always' || show === 'critical' || s.calendar !== 'iso8601') r += '-' + pad(s.date.day, 2);
        return r + formatCalendarAnnotation(s.calendar, show);
    }
    defMethod(P, 'toString', 0, function (options) { var s = slot(this, K), o = getOptionsObject(options); return ymString(s, getShowCalendarOption(o)); });
    defMethod(P, 'toJSON', 0, function () { return ymString(slot(this, K), 'auto'); });
    defMethod(P, 'toLocaleString', 0, function (locales, options) { slot(this, K); return dtfFormat(this, locales, options); });
    noValueOf(PlainYearMonth);
    defMethod(P, 'toPlainDate', 1, function (item) {
        var s = slot(this, K);
        if (!isObject(item)) throw TE('argument must be an object');
        var fields = isoDateToFields(s.calendar, s.date, 'year-month');
        var input = prepareCalendarFields(s.calendar, item, ['day'], [], []);
        var merged = calendarMergeFields(s.calendar, fields, input);
        return createPlainDate(calendarDateFromFields(s.calendar, merged, 'constrain'), s.calendar);
    });
})(PlainYearMonth.prototype);

/* ---- PlainMonthDay ---- */
var PlainMonthDay = makeClass('PlainMonthDay', 2, function (m, d, cal, refYear) {
    m = toIntegerWithTruncation(m); d = toIntegerWithTruncation(d);
    var c = calendarFromString(cal);
    var y = refYear === undefined ? 1972 : toIntegerWithTruncation(refYear);
    if (!isValidISODate(y, m, d)) throw RE('invalid month-day');
    return { date: checkISODate(isoDate(y, m, d)), calendar: c };
});
(function (P) {
    var K = 'PlainMonthDay';
    defMethod(PlainMonthDay, 'from', 1, function (item, options) { var r = toTemporalMonthDay(item, options); return createMonthDay(r.date, r.calendar); });
    defGetter(P, 'calendarId', function () { return slot(this, K).calendar; });
    calendarGetters(P, K, function (s) { return s.date; }, ['monthCode', 'day']);
    defMethod(P, 'with', 1, function (like, options) {
        var s = slot(this, K);
        if (!isPartialTemporalObject(like)) throw TE('invalid argument to with()');
        var fields = isoDateToFields(s.calendar, s.date, 'month-day');
        var partial = prepareCalendarFields(s.calendar, like, DATE_FIELDS, [], 'partial');
        fields = calendarMergeFields(s.calendar, fields, partial);
        var ov = overflowFrom(options);
        return createMonthDay(calendarMonthDayFromFields(s.calendar, fields, ov), s.calendar);
    });
    defMethod(P, 'equals', 1, function (other) { var s = slot(this, K), o = toTemporalMonthDay(other); return compareISODate(s.date, o.date) === 0 && s.calendar === o.calendar; });
    function mdString(s, show) {
        var r = pad(s.date.month, 2) + '-' + pad(s.date.day, 2);
        if (show === 'always' || show === 'critical' || s.calendar !== 'iso8601') r = formatYear(s.date.year) + '-' + r;
        return r + formatCalendarAnnotation(s.calendar, show);
    }
    defMethod(P, 'toString', 0, function (options) { var s = slot(this, K), o = getOptionsObject(options); return mdString(s, getShowCalendarOption(o)); });
    defMethod(P, 'toJSON', 0, function () { return mdString(slot(this, K), 'auto'); });
    defMethod(P, 'toLocaleString', 0, function (locales, options) { slot(this, K); return dtfFormat(this, locales, options); });
    noValueOf(PlainMonthDay);
    defMethod(P, 'toPlainDate', 1, function (item) {
        var s = slot(this, K);
        if (!isObject(item)) throw TE('argument must be an object');
        var fields = isoDateToFields(s.calendar, s.date, 'month-day');
        var input = prepareCalendarFields(s.calendar, item, ['year'], [], []);
        var merged = calendarMergeFields(s.calendar, fields, input);
        return createPlainDate(calendarDateFromFields(s.calendar, merged, 'constrain'), s.calendar);
    });
})(PlainMonthDay.prototype);

/* ---- toLocaleString (Intl.DateTimeFormat when it knows Temporal; else an ISO-ish fallback) ---- */
function dtfFormat(obj, locales, options) {
    var I = global.Intl;
    if (I && typeof I.DateTimeFormat === 'function') {
        var s = slot(obj);
        if (s.kind === 'ZonedDateTime') {
            /* (the instant in its own time zone; its calendar must be the format's or ISO) */
            var o = options === undefined ? {} : Object.assign({}, options);
            if (o.timeZone !== undefined) throw TE('timeZone option is not allowed for ZonedDateTime.toLocaleString');
            o.timeZone = s.timeZone;
            if (!o.year && !o.month && !o.day && !o.hour && !o.minute && !o.second && !o.dateStyle && !o.timeStyle && !o.weekday && !o.era && !o.dayPeriod && !o.fractionalSecondDigits) {
                o.year = 'numeric'; o.month = 'numeric'; o.day = 'numeric'; o.hour = 'numeric'; o.minute = '2-digit'; o.second = '2-digit';
                if (o.timeZoneName === undefined) o.timeZoneName = 'short';
            }
            var dtf = new I.DateTimeFormat(locales, o);
            var cal = dtf.resolvedOptions().calendar;
            if (s.calendar !== 'iso8601' && s.calendar !== cal) throw RE('calendar mismatch');
            return dtf.format(createInstant(s.epochNs));
        }
        var f = new I.DateTimeFormat(locales, options);
        /* (a style for what the value doesn't have: timeStyle for a date, dateStyle for a time) */
        if (s.kind === 'PlainDate' || s.kind === 'PlainYearMonth' || s.kind === 'PlainMonthDay' || s.kind === 'PlainTime') {
            var ro = f.resolvedOptions();
            if (s.kind === 'PlainTime' ? ro.dateStyle !== undefined : ro.timeStyle !== undefined)
                throw TE((s.kind === 'PlainTime' ? 'dateStyle' : 'timeStyle') + ' is not allowed for ' + s.kind + '.toLocaleString');
        }
        return f.format(obj);
    }
    return String(obj);
}

/* ---- Now ---- */
function systemNs() {
    var ms = Date.now(), sub = 0;
    if (global.performance && typeof global.performance.now === 'function') { var p = global.performance.now(); sub = Math.floor((p - Math.floor(p)) * 1e6); }
    return BigInt(ms) * 1000000n + BigInt(sub);
}
function systemTimeZone() { var I = global.Intl; try { return toTimeZoneIdentifier(new I.DateTimeFormat().resolvedOptions().timeZone); } catch (e) { return 'UTC'; } }
function systemDT(tz) { var z = tz === undefined ? systemTimeZone() : toTimeZoneIdentifier(tz); return getISODateTimeFor(z, systemNs()); }
var Now = {};
defMethod(Now, 'instant', 0, function () { return createInstant(systemNs()); });
defMethod(Now, 'timeZoneId', 0, function () { return systemTimeZone(); });
defMethod(Now, 'zonedDateTimeISO', 0, function (tz) { var z = tz === undefined ? systemTimeZone() : toTimeZoneIdentifier(tz); return createZoned(systemNs(), z, 'iso8601'); });
defMethod(Now, 'plainDateTimeISO', 0, function (tz) { return createPlainDateTime(systemDT(tz), 'iso8601'); });
defMethod(Now, 'plainDateISO', 0, function (tz) { return createPlainDate(systemDT(tz).date, 'iso8601'); });
defMethod(Now, 'plainTimeISO', 0, function (tz) { return createPlainTime(systemDT(tz).time); });
Object.defineProperty(Now, Symbol.toStringTag, { value: 'Temporal.Now', writable: false, enumerable: false, configurable: true });

var Temporal = {};
[['Instant', Instant], ['PlainDateTime', PlainDateTime], ['PlainDate', PlainDate], ['PlainTime', PlainTime], ['PlainYearMonth', PlainYearMonth],
 ['PlainMonthDay', PlainMonthDay], ['ZonedDateTime', ZonedDateTime], ['Duration', Duration], ['Now', Now]].forEach(function (p) {
    Object.defineProperty(Temporal, p[0], { value: p[1], writable: true, enumerable: false, configurable: true });
});
Object.defineProperty(Temporal, Symbol.toStringTag, { value: 'Temporal', writable: false, enumerable: false, configurable: true });
Object.defineProperty(global, 'Temporal', { value: Temporal, writable: true, enumerable: false, configurable: true });
if (typeof global.Date === 'function') {
    var dateGetTime = Date.prototype.getTime;
    defMethod(Date.prototype, 'toTemporalInstant', 0, function () {
        var t = dateGetTime.call(this);
        if (t !== t) throw RE('invalid date');
        return createInstant(BigInt(t) * 1000000n);
    });
}
/* (intl.js formats Temporal objects: it is told how to read them) */
if (TZI.setTemporal) TZI.setTemporal(function (o) { return isObject(o) ? slots.get(o) : undefined; }, { epochNsToISODateTime: epochNsToISODateTime, getOffsetNsFor: getOffsetNsFor, utcEpochNs: utcEpochNs });
try { delete global.__cyberIntlInternals; } catch (e) { }
