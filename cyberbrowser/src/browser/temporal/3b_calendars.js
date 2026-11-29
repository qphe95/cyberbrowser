/* ---- 3b_calendars: calendar identifiers, fields, and the calendars' arithmetic ----
 * iso8601: the ISO operations.  gregory, japanese, buddhist, roc: Gregorian months with their own years and eras.
 * chinese, dangi, hebrew, islamic-civil, islamic-tbla, islamic-umalqura, persian, indian, coptic, ethiopic, ethioaa:
 * month tables from the system ICU (icu_api.c calYear), one table per calendar year. */
var ICU = TZI.ICU || null;
var GREG_FAMILY = { iso8601: 1, gregory: 1, japanese: 1, buddhist: 1, roc: 1 };
var ICU_NAME = { chinese: 'chinese', dangi: 'dangi', hebrew: 'hebrew', 'islamic-civil': 'islamic-civil', 'islamic-tbla': 'islamic-tbla',
    'islamic-umalqura': 'islamic-umalqura', persian: 'persian', indian: 'indian', coptic: 'coptic', ethiopic: 'ethiopic', ethioaa: 'ethiopic-amete-alem' };
/* Temporal year = ICU extended year + this */
var ICU_YEAR_DELTA = { chinese: -2637, dangi: -2333, ethioaa: 5500 };
var CAL_ALIAS = { islamicc: 'islamic-civil', 'ethiopic-amete-alem': 'ethioaa' };
function calendarSupported(id) { return !!GREG_FAMILY[id] || (!!ICU_NAME[id] && !!ICU && !!ICU.calYear('coptic', 0, 0)); }
var ICU_OK;
function canonicalizeCalendar(id) {
    var lc = String(id).replace(/[A-Z]/g, function (c) { return c.toLowerCase(); });
    lc = CAL_ALIAS[lc] || lc;
    if (!GREG_FAMILY[lc]) {
        if (ICU_OK === undefined) ICU_OK = !!(ICU && ICU.calYear('coptic', 0, 0));
        if (!ICU_NAME[lc] || !ICU_OK) throw RE('unsupported calendar ' + JSON.stringify(id));
    }
    return lc;
}
function hasCalendarSlot(o) { var s = slots.get(o); return !!(s && s.calendar !== undefined && s.kind !== 'Duration'); }
function toCalendarIdentifier(calLike) {
    if (isObject(calLike) && hasCalendarSlot(calLike)) return slot(calLike).calendar;
    if (typeof calLike !== 'string') throw TE('calendar must be a string');
    return canonicalizeCalendar(parseCalendarString(calLike));
}
function getCalendarWithISODefault(item) {
    if (hasCalendarSlot(item)) return slot(item).calendar;
    var c = item.calendar;
    if (c === undefined) return 'iso8601';
    return toCalendarIdentifier(c);
}
function hasEras(cal) { return cal !== 'iso8601' && cal !== 'chinese' && cal !== 'dangi'; }
function toMonthCode(v) {
    v = toPrimitiveString(v);
    if (typeof v !== 'string') throw TE('monthCode must be a string');
    if (!/^M\d\dL?$/.test(v) || v === 'M00') throw RE('invalid monthCode ' + JSON.stringify(v));
    return v;
}
function toOffsetString(v) {
    v = toPrimitiveString(v);
    if (typeof v !== 'string') throw TE('offset must be a string');
    parseOffsetString(v);
    return v;
}
var FIELD_CONVERT = {
    year: toIntegerWithTruncation, eraYear: toIntegerWithTruncation, hour: toIntegerWithTruncation, minute: toIntegerWithTruncation, second: toIntegerWithTruncation,
    millisecond: toIntegerWithTruncation, microsecond: toIntegerWithTruncation, nanosecond: toIntegerWithTruncation,
    month: toPositiveIntegerWithTruncation, day: toPositiveIntegerWithTruncation, monthCode: toMonthCode,
    era: function (v) { v = toPrimitiveString(v); if (typeof v !== 'string') throw TE('era must be a string'); return v; },
    offset: toOffsetString, timeZone: toTimeZoneIdentifier
};
var TIME_FIELDS = ['hour', 'minute', 'second', 'millisecond', 'microsecond', 'nanosecond'];
/* PrepareCalendarFields; required: a list, or 'partial' */
function prepareCalendarFields(cal, fields, calNames, nonCalNames, required) {
    var names = calNames.concat(nonCalNames);
    if (hasEras(cal) && calNames.indexOf('year') >= 0) names.push('era', 'eraYear');
    names.sort();
    var result = {}, any = false, prev;
    for (var i = 0; i < names.length; i++) {
        var p = names[i];
        if (p === prev) continue;
        prev = p;
        var v = fields[p];
        if (v !== undefined) { any = true; result[p] = FIELD_CONVERT[p](v); }
        else if (required !== 'partial') {
            if (required.indexOf(p) >= 0) throw TE('required property ' + p + ' is missing');
            if (TIME_FIELDS.indexOf(p) >= 0) result[p] = 0;
        }
    }
    if (required === 'partial' && !any) throw TE('at least one recognized property is required');
    return result;
}

/* ---- eras ---- */
var JP_ERAS = [['reiwa', 2019, 5, 1], ['heisei', 1989, 1, 8], ['showa', 1926, 12, 25], ['taisho', 1912, 7, 30], ['meiji', 1873, 1, 1]];
var JP_BASE = { reiwa: 2018, heisei: 1988, showa: 1925, taisho: 1911, meiji: 1867 };
function eraOf(cal, year, iso) {
    switch (cal) {
    case 'gregory': return year > 0 ? ['ce', year] : ['bce', 1 - year];
    case 'japanese':
        for (var i = 0; i < JP_ERAS.length; i++) {
            var e = JP_ERAS[i];
            if (compareISODate(iso, isoDate(e[1], e[2], e[3])) >= 0) return [e[0], iso.year - JP_BASE[e[0]]];
        }
        return year > 0 ? ['ce', year] : ['bce', 1 - year];
    case 'buddhist': return ['be', year];
    case 'roc': return year > 0 ? ['roc', year] : ['broc', 1 - year];
    case 'coptic': case 'hebrew': return ['am', year];
    case 'ethiopic': return year > 0 ? ['am', year] : ['aa', year + 5500];
    case 'ethioaa': return ['aa', year];
    case 'indian': return ['shaka', year];
    case 'persian': return ['ap', year];
    case 'islamic-civil': case 'islamic-tbla': case 'islamic-umalqura': return year > 0 ? ['ah', year] : ['bh', 1 - year];
    }
    return [undefined, undefined];
}
function eraToYear(cal, era, eraYear) {
    var e = era;
    switch (cal) {
    case 'gregory': case 'japanese':
        if (e === 'ce' || e === 'ad') return eraYear;
        if (e === 'bce' || e === 'bc') return 1 - eraYear;
        if (cal === 'japanese' && JP_BASE[e] !== undefined) return eraYear + JP_BASE[e];
        break;
    case 'buddhist': if (e === 'be') return eraYear; break;
    case 'roc': if (e === 'roc' || e === 'minguo') return eraYear; if (e === 'broc' || e === 'before-roc') return 1 - eraYear; break;
    case 'coptic': case 'hebrew': if (e === 'am') return eraYear; break;
    case 'ethiopic': if (e === 'am' || e === 'incar') return eraYear; if (e === 'aa' || e === 'mundi') return eraYear - 5500; break;
    case 'ethioaa': if (e === 'aa' || e === 'mundi') return eraYear; break;
    case 'indian': if (e === 'shaka' || e === 'saka') return eraYear; break;
    case 'persian': if (e === 'ap') return eraYear; break;
    case 'islamic-civil': case 'islamic-tbla': case 'islamic-umalqura': if (e === 'ah') return eraYear; if (e === 'bh') return 1 - eraYear; break;
    }
    throw RE('invalid era ' + JSON.stringify(era) + ' for calendar ' + cal);
}

/* ---- year tables: { year, start (epoch day), months: [{ code, len, start }], days } ---- */
function gregIsoYear(cal, year) { return cal === 'buddhist' ? year - 543 : cal === 'roc' ? year + 1911 : year; }
function gregCalYear(cal, isoYear) { return cal === 'buddhist' ? isoYear + 543 : cal === 'roc' ? isoYear - 1911 : isoYear; }
var TABLES = {};
function monthCodeOf(cal, m, leap) {
    if (cal === 'hebrew') return m < 5 ? 'M' + pad(m + 1, 2) : m === 5 ? 'M05L' : 'M' + pad(m, 2);
    return 'M' + pad(m + 1, 2) + (leap ? 'L' : '');
}
function makeTable(cal, a) {
    var year = a[0] + (ICU_YEAR_DELTA[cal] || 0), start = Math.round(a[3] / 864e5), months = [], d = start;
    for (var i = 4; i + 2 < a.length + 1 && i < a.length; i += 3) {
        months.push({ code: monthCodeOf(cal, a[i], a[i + 1]), len: a[i + 2], start: d });
        d += a[i + 2];
    }
    var t = { year: year, start: start, months: months, days: d - start };
    TABLES[cal + ':' + year] = t;
    return t;
}
function yearTable(cal, year) {
    var key = cal + ':' + year, t = TABLES[key];
    if (t) return t;
    if (GREG_FAMILY[cal]) {
        var iy = gregIsoYear(cal, year), ms = [], st = epochDays(iy, 1, 1), d = st;
        for (var m = 1; m <= 12; m++) { var l = daysInMonth(iy, m); ms.push({ code: 'M' + pad(m, 2), len: l, start: d }); d += l; }
        return (TABLES[key] = { year: year, start: st, months: ms, days: d - st });
    }
    var a = ICU.calYear(ICU_NAME[cal], null, year - (ICU_YEAR_DELTA[cal] || 0));
    if (!a || a.length < 7) throw RE('calendar year out of range');
    return makeTable(cal, a);
}
function tableForDay(cal, day) {
    if (GREG_FAMILY[cal]) return yearTable(cal, gregCalYear(cal, civil(day).year));
    var a = ICU.calYear(ICU_NAME[cal], day * 864e5, 0);
    if (!a || a.length < 7) throw RE('date out of the calendar\'s range');
    var y = a[0] + (ICU_YEAR_DELTA[cal] || 0);
    return TABLES[cal + ':' + y] || makeTable(cal, a);
}
function codeKey(code) { return +code.slice(1, 3) * 2 + (code.length === 4 ? 1 : 0); }
/* the ordinal (0-based) of code in the year, or -1 */
function monthIndex(t, code) { for (var i = 0; i < t.months.length; i++) if (t.months[i].code === code) return i; return -1; }
function validMonthCode(cal, code) {
    var n = +code.slice(1, 3), leap = code.length === 4;
    if (cal === 'chinese' || cal === 'dangi') return n >= 1 && n <= 12;
    if (cal === 'hebrew') return n >= 1 && n <= 12 && (!leap || n === 5);
    if (cal === 'coptic' || cal === 'ethiopic' || cal === 'ethioaa') return !leap && n >= 1 && n <= 13;
    return !leap && n >= 1 && n <= 12;
}
/* a month code in year t, constrained when the year lacks it (a leap month) */
function regulateMonthCode(cal, t, code, overflow) {
    var i = monthIndex(t, code);
    if (i >= 0) return i;
    if (overflow === 'reject') throw RE('month ' + code + ' does not exist in year ' + t.year);
    if (code.length === 4) {
        var alt = cal === 'hebrew' ? 'M06' : code.slice(0, 3);
        i = monthIndex(t, alt);
        if (i >= 0) return i;
    }
    /* (M13 in a year without it, and the like: the last month) */
    return t.months.length - 1;
}
function calDateToEpochDay(t, mi, day) { return t.months[mi].start + day - 1; }

/* ---- the operations, every calendar ---- */
function calendarISOToDate(cal, d) {
    if (cal === 'iso8601') {
        var w = weekOfYear(d);
        return { era: undefined, eraYear: undefined, year: d.year, month: d.month, monthCode: 'M' + pad(d.month, 2), day: d.day,
            dayOfWeek: dayOfWeek(d), dayOfYear: dayOfYear(d), weekOfYear: { week: w.week, year: w.year }, daysInWeek: 7,
            daysInMonth: daysInMonth(d.year, d.month), daysInYear: isLeapYear(d.year) ? 366 : 365, monthsInYear: 12, inLeapYear: isLeapYear(d.year) };
    }
    var day = epochDays(d.year, d.month, d.day), t = tableForDay(cal, day), mi = 0;
    while (mi + 1 < t.months.length && t.months[mi + 1].start <= day) mi++;
    var m = t.months[mi], e = eraOf(cal, t.year, d), leapYear;
    if (GREG_FAMILY[cal]) leapYear = isLeapYear(d.year);
    else if (cal === 'chinese' || cal === 'dangi' || cal === 'hebrew') leapYear = t.months.length === 13;
    else if (cal.indexOf('islamic') === 0) leapYear = t.days === 355;
    else leapYear = t.days === 366;
    return { era: e[0], eraYear: e[1], year: t.year, month: mi + 1, monthCode: m.code, day: day - m.start + 1,
        dayOfWeek: dayOfWeek(d), dayOfYear: day - t.start + 1, weekOfYear: { week: undefined, year: undefined }, daysInWeek: 7,
        daysInMonth: m.len, daysInYear: t.days, monthsInYear: t.months.length, inLeapYear: leapYear };
}
function isoDateToFields(cal, d, type) {
    var c = calendarISOToDate(cal, d), f = { monthCode: c.monthCode };
    if (type === 'date' || type === 'month-day') f.day = c.day;
    if (type === 'date' || type === 'year-month') f.year = c.year;
    return f;
}
/* CalendarResolveFields: the checks that need no year table */
function calendarResolveFields(cal, fields, type) {
    var eras = hasEras(cal);
    if (eras && (fields.era !== undefined) !== (fields.eraYear !== undefined)) throw TE('era and eraYear must be given together');
    var needYear = type === 'date' || type === 'year-month' || (type === 'month-day' && cal !== 'iso8601' && fields.monthCode === undefined);
    if (needYear && fields.year === undefined && (!eras || fields.era === undefined)) throw TE('year is required');
    if ((type === 'date' || type === 'month-day') && fields.day === undefined) throw TE('day is required');
    if (fields.month === undefined && fields.monthCode === undefined) throw TE('month or monthCode is required');
    if (fields.monthCode !== undefined && !validMonthCode(cal, fields.monthCode)) throw RE('invalid monthCode for ' + cal + ': ' + fields.monthCode);
    if (eras && fields.era !== undefined) {
        var y = eraToYear(cal, fields.era, fields.eraYear);
        if (fields.year !== undefined && fields.year !== y) throw RE('year and era/eraYear disagree');
        fields.year = y;
    }
    if (cal === 'iso8601' || GREG_FAMILY[cal]) {
        if (fields.monthCode !== undefined) {
            var n = +fields.monthCode.slice(1, 3);
            if (fields.month !== undefined && fields.month !== n) throw RE('month and monthCode disagree');
            fields.month = n;
        }
    }
}
/* (year, month index, day) of fields in a non-ISO calendar */
function calendarFieldsToDate(cal, fields, overflow) {
    var t = yearTable(cal, fields.year), mi;
    if (fields.monthCode !== undefined) {
        mi = regulateMonthCode(cal, t, fields.monthCode, overflow);
        if (fields.month !== undefined && fields.month !== mi + 1) {
            if (monthIndex(t, fields.monthCode) >= 0 || overflow === 'reject') throw RE('month and monthCode disagree');
            throw RE('month and monthCode disagree');
        }
    } else {
        mi = fields.month - 1;
        if (mi >= t.months.length) { if (overflow === 'reject') throw RE('month out of range'); mi = t.months.length - 1; }
    }
    var len = t.months[mi].len, day = fields.day === undefined ? 1 : fields.day;
    if (day > len) { if (overflow === 'reject') throw RE('day out of range'); day = len; }
    return { t: t, mi: mi, day: day };
}
function calendarDateFromFields(cal, fields, overflow) {
    calendarResolveFields(cal, fields, 'date');
    if (cal === 'iso8601' || cal === 'gregory' || cal === 'japanese') {
        var g = regulateISODate(fields.year, fields.month, fields.day, overflow);
        return checkISODate(g);
    }
    if (GREG_FAMILY[cal]) return checkISODate(regulateISODate(gregIsoYear(cal, fields.year), fields.month, fields.day, overflow));
    if (Math.abs(fields.year) > 300000) throw RE('date out of range');
    var r = calendarFieldsToDate(cal, fields, overflow);
    return checkISODate(civil(calDateToEpochDay(r.t, r.mi, r.day)));
}
function calendarYearMonthFromFields(cal, fields, overflow) {
    calendarResolveFields(cal, fields, 'year-month');
    var d;
    if (GREG_FAMILY[cal]) d = regulateISODate(gregIsoYear(cal, fields.year), fields.month, 1, overflow);
    else {
        if (Math.abs(fields.year) > 300000) throw RE('date out of range');
        var f = { year: fields.year, month: fields.month, monthCode: fields.monthCode, day: 1 };
        var r = calendarFieldsToDate(cal, f, overflow);
        d = civil(r.t.months[r.mi].start);
    }
    if (!isoYearMonthWithinLimits(d.year, d.month)) throw RE('year-month out of range');
    return d;
}
function calendarMonthDayFromFields(cal, fields, overflow) {
    calendarResolveFields(cal, fields, 'month-day');
    if (cal === 'iso8601') {
        var y0 = fields.year === undefined ? 1972 : fields.year;
        var d0 = regulateISODate(y0, fields.month, fields.day, overflow);
        return isoDate(1972, d0.month, d0.day);
    }
    var code, day = fields.day;
    if (fields.year !== undefined) {
        if (Math.abs(fields.year) > 300000) throw RE('date out of range');
        var r = calendarFieldsToDate(cal, fields, overflow);
        code = r.t.months[r.mi].code; day = r.day;
    } else {
        code = fields.monthCode;
        if (fields.month !== undefined && GREG_FAMILY[cal] && fields.month !== +code.slice(1, 3)) throw RE('month and monthCode disagree');
    }
    if (GREG_FAMILY[cal]) {
        var n = +code.slice(1, 3), max = daysInMonth(1972, n);
        if (day > max) { if (overflow === 'reject') throw RE('day out of range'); day = max; }
        return isoDate(1972, n, day);
    }
    /* the latest ISO year <= 1972 whose calendar year has code with that day; else the earliest after */
    var best = null, maxLen = 0, endDay = epochDays(1972, 12, 31);
    var t = tableForDay(cal, endDay);
    for (var k = 0; k < 250 && !best; k++) {
        var ty = yearTable(cal, t.year - k), i = monthIndex(ty, code);
        if (i < 0) continue;
        var m = ty.months[i];
        maxLen = Math.max(maxLen, m.len);
        if (m.len >= day && m.start + day - 1 <= endDay) best = m.start + day - 1;
    }
    if (best === null) {
        for (var k2 = 1; k2 < 250 && best === null; k2++) {
            var ty2 = yearTable(cal, t.year + k2), i2 = monthIndex(ty2, code);
            if (i2 < 0) continue;
            maxLen = Math.max(maxLen, ty2.months[i2].len);
            if (ty2.months[i2].len >= day) best = ty2.months[i2].start + day - 1;
        }
    }
    if (best === null) {
        if (overflow === 'reject' || maxLen === 0) {
            if (overflow === 'constrain' && code.length === 4) return calendarMonthDayFromFields(cal, { monthCode: cal === 'hebrew' ? 'M06' : code.slice(0, 3), day: day }, overflow);
            throw RE('month-day does not exist in calendar ' + cal);
        }
        return calendarMonthDayFromFields(cal, { monthCode: code, day: maxLen }, overflow);
    }
    return civil(best);
}
function calendarDateAdd(cal, date, dur, overflow) {
    if (cal === 'iso8601' || cal === 'gregory' || cal === 'japanese' || cal === 'buddhist' || cal === 'roc') {
        var ym = balanceISOYearMonth(date.year + dur.years, date.month + dur.months);
        var r = regulateISODate(ym.year, ym.month, date.day, overflow);
        r = balanceISODate(r.year, r.month, r.day + dur.days + 7 * dur.weeks);
        return checkISODate(r);
    }
    var c = calendarISOToDate(cal, date), t = yearTable(cal, c.year + dur.years);
    var mi = regulateMonthCode(cal, t, c.monthCode, overflow);
    /* months: ordinal arithmetic across years */
    var months = dur.months;
    while (months > 0) { var left = t.months.length - mi - 1; if (months <= left) { mi += months; months = 0; } else { months -= left + 1; t = yearTable(cal, t.year + 1); mi = 0; } }
    while (months < 0) { if (-months <= mi) { mi += months; months = 0; } else { months += mi + 1; t = yearTable(cal, t.year - 1); mi = t.months.length - 1; } }
    var day = c.day, len = t.months[mi].len;
    if (day > len) { if (overflow === 'reject') throw RE('day out of range'); day = len; }
    var ed = calDateToEpochDay(t, mi, day) + dur.days + 7 * dur.weeks;
    return checkISODate(civil(ed));
}
function isoDateSurpasses(sign, y1, m1, d1, two) {
    if (y1 !== two.year) { if (sign * (y1 - two.year) > 0) return true; }
    else if (m1 !== two.month) { if (sign * (m1 - two.month) > 0) return true; }
    else if (d1 !== two.day) { if (sign * (d1 - two.day) > 0) return true; }
    return false;
}
function calendarDateUntil(cal, one, two, largestUnit) {
    var sign = -compareISODate(one, two);
    if (sign === 0) return { years: 0, months: 0, weeks: 0, days: 0 };
    if (cal === 'iso8601' || GREG_FAMILY[cal]) {
        var years = 0, months = 0;
        if (largestUnit === 'year' || largestUnit === 'month') {
            var cy = two.year - one.year;
            if (cy !== 0) cy -= sign;
            while (!isoDateSurpasses(sign, one.year + cy, one.month, one.day, two)) { years = cy; cy += sign; }
            var cm = sign, im = balanceISOYearMonth(one.year + years, one.month + cm);
            while (!isoDateSurpasses(sign, im.year, im.month, one.day, two)) { months = cm; cm += sign; im = balanceISOYearMonth(im.year, im.month + sign); }
            if (largestUnit === 'month') { months += years * 12; years = 0; }
        }
        var ym = balanceISOYearMonth(one.year + years, one.month + months);
        var c = regulateISODate(ym.year, ym.month, one.day, 'constrain');
        var days = epochDays(two.year, two.month, two.day) - epochDays(c.year, c.month, c.day), weeks = 0;
        if (largestUnit === 'week') { weeks = Math.trunc(days / 7) + 0; days = days % 7 + 0; }
        return { years: years, months: months, weeks: weeks, days: days };
    }
    var a = calendarISOToDate(cal, one), b = calendarISOToDate(cal, two);
    var bk = codeKey(b.monthCode);
    function surpasses(y, key, d) {
        if (y !== b.year) return sign * (y - b.year) > 0;
        if (key !== bk) return sign * (key - bk) > 0;
        if (d !== b.day) return sign * (d - b.day) > 0;
        return false;
    }
    var yrs = 0, mos = 0, ak = codeKey(a.monthCode);
    var t, mi;
    if (largestUnit === 'year' || largestUnit === 'month') {
        if (largestUnit === 'year') {
            var cy2 = b.year - a.year;
            if (cy2 !== 0) cy2 -= sign;
            while (!surpasses(a.year + cy2, ak, a.day)) { yrs = cy2; cy2 += sign; }
        }
        t = yearTable(cal, a.year + yrs);
        mi = regulateMonthCode(cal, t, a.monthCode, 'constrain');
        /* months, by ordinal */
        for (;;) {
            var nt = t, nmi = mi + sign;
            if (nmi >= nt.months.length) { nt = yearTable(cal, nt.year + 1); nmi = 0; }
            else if (nmi < 0) { nt = yearTable(cal, nt.year - 1); nmi = nt.months.length - 1; }
            if (surpasses(nt.year, codeKey(nt.months[nmi].code), a.day)) break;
            mos += sign; t = nt; mi = nmi;
        }
    } else { t = yearTable(cal, a.year); mi = a.month - 1; }
    var dd = Math.min(a.day, t.months[mi].len);
    var startDay = (largestUnit === 'year' || largestUnit === 'month') ? calDateToEpochDay(t, mi, dd) : epochDays(one.year, one.month, one.day);
    var ds = epochDays(two.year, two.month, two.day) - startDay, wk = 0;
    if (largestUnit === 'week') { wk = Math.trunc(ds / 7) + 0; ds = ds % 7 + 0; }
    return { years: yrs, months: mos, weeks: wk, days: ds };
}
/* CalendarMergeFields */
function calendarMergeFields(cal, fields, additional) {
    var r = {}, k;
    var addKeys = Object.keys(additional).filter(function (x) { return additional[x] !== undefined; });
    var ignore = [];
    for (var i = 0; i < addKeys.length; i++) {
        k = addKeys[i];
        if (k === 'month' || k === 'monthCode') ignore.push('month', 'monthCode');
        else if (hasEras(cal) && (k === 'era' || k === 'eraYear' || k === 'year')) ignore.push('era', 'eraYear', 'year');
        else ignore.push(k);
        if (cal === 'japanese' && (k === 'month' || k === 'monthCode' || k === 'day')) ignore.push('era', 'eraYear');
    }
    for (k in fields) if (fields[k] !== undefined && ignore.indexOf(k) < 0) r[k] = fields[k];
    for (k in additional) if (additional[k] !== undefined) r[k] = additional[k];
    return r;
}
