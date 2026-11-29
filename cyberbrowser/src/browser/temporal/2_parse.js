/* ---- 2_parse: ISO 8601 / RFC 9557 strings ---- */
function Parser(s) { this.s = s; this.i = 0; }
Parser.prototype.peek = function (k) { return this.s.charAt(this.i + (k || 0)); };
Parser.prototype.eat = function (c) { if (this.s.charAt(this.i) === c) { this.i++; return true; } return false; };
Parser.prototype.digits = function (n) {
    var t = this.s.substr(this.i, n);
    if (t.length !== n || !/^[0-9]+$/.test(t)) return null;
    this.i += n;
    return +t;
};
Parser.prototype.done = function () { return this.i >= this.s.length; };
function isDigit(c) { return c >= '0' && c <= '9'; }

/* Date: { year, month, day } or null; ym / md variants */
function pYear(p) {
    var c = p.peek();
    if (c === '+' || c === '-') {
        p.i++;
        var y = p.digits(6);
        if (y === null) return null;
        if (c === '-' && y === 0) throw RE('-000000 is not a valid year');
        return c === '-' ? -y : y;
    }
    return p.digits(4);
}
function pMonth(p) { var m = p.digits(2); return m !== null && m >= 1 && m <= 12 ? m : null; }
function pDay(p) { var d = p.digits(2); return d !== null && d >= 1 && d <= 31 ? d : null; }
function pDate(p) {
    var st = p.i, y = pYear(p);
    if (y === null) { p.i = st; return null; }
    var ext = p.eat('-'), m = pMonth(p);
    if (m === null) { p.i = st; return null; }
    if (ext !== p.eat('-')) { p.i = st; return null; }
    var d = pDay(p);
    if (d === null) { p.i = st; return null; }
    if (!isValidISODate(y, m, d)) throw RE('invalid date');
    return { year: y, month: m, day: d };
}
function pYearMonth(p) {
    var st = p.i, y = pYear(p);
    if (y === null) { p.i = st; return null; }
    p.eat('-');
    var m = pMonth(p);
    if (m === null) { p.i = st; return null; }
    return { year: y, month: m };
}
function pMonthDay(p) {
    var st = p.i;
    if (p.peek() === '-' && p.peek(1) === '-') p.i += 2;
    var m = pMonth(p);
    if (m === null) { p.i = st; return null; }
    p.eat('-');
    var d = pDay(p);
    if (d === null) { p.i = st; return null; }
    if (!isValidISODate(1972, m, d)) { p.i = st; return null; }
    return { month: m, day: d };
}
/* Time: hour [:mm [:ss [.frac]]] (one separator style) */
function pFraction(p) {
    var c = p.peek();
    if (c !== '.' && c !== ',') return null;
    var st = p.i; p.i++;
    var j = p.i;
    while (j < p.s.length && isDigit(p.s.charAt(j)) && j - p.i < 10) j++;
    var n = j - p.i;
    if (n < 1 || n > 9) { p.i = st; return n > 9 ? undefined : null; }
    var f = p.s.substring(p.i, j);
    p.i = j;
    return +(f + '000000000').slice(0, 9);
}
function pTime(p) {
    var st = p.i, h = p.digits(2);
    if (h === null || h > 23) { p.i = st; return null; }
    var t = { hour: h, minute: 0, second: 0, ns: 0 };
    var ext = p.peek() === ':';
    if (ext) p.i++;
    var mst = p.i, mi = p.digits(2);
    if (mi === null || mi > 59) { if (ext) { p.i = st; return null; } p.i = mst; return t; }
    t.minute = mi;
    if (ext ? p.peek() === ':' : isDigit(p.peek())) {
        var sst = p.i;
        if (ext) p.i++;
        var s = p.digits(2);
        if (s === null || s > 60) { p.i = st; return null; }
        t.second = s === 60 ? 59 : s;
        var f = pFraction(p);
        if (f === undefined) { p.i = st; return null; }
        if (f !== null) t.ns = f;
        void sst;
    }
    return t;
}
/* UTC offset: sign hh [[:]mm [[:]ss [.frac]]] -> nanoseconds; subMinute: seconds allowed */
function pOffset(p, subMinute) {
    var st = p.i, c = p.peek();
    if (c !== '+' && c !== '-') return null;
    p.i++;
    var h = p.digits(2);
    if (h === null || h > 23) { p.i = st; return null; }
    var sign = c === '-' ? -1 : 1, mi = 0, s = 0, ns = 0, text;
    var ext = p.peek() === ':';
    if (ext) p.i++;
    var m0 = p.i, m = p.digits(2);
    if (m === null) { if (ext) { p.i = st; return null; } p.i = m0; }
    else {
        if (m > 59) { p.i = st; return null; }
        mi = m;
        if (ext ? p.peek() === ':' : isDigit(p.peek())) {
            if (!subMinute) { p.i = st; return null; }
            if (ext) p.i++;
            var sv = p.digits(2);
            if (sv === null || sv > 59) { p.i = st; return null; }
            s = sv;
            var f = pFraction(p);
            if (f === undefined) { p.i = st; return null; }
            if (f !== null) ns = f;
        }
    }
    text = p.s.substring(st, p.i);
    return { ns: sign * (((h * 60 + mi) * 60 + s) * 1e9 + ns), text: text, subMinute: !!(s || ns || /:\d\d:|^\D\d{6}/.test(text)) };
}
var TZ_NAME = /^(?:[A-Za-z._][A-Za-z._+\-0-9]*)(?:\/[A-Za-z._][A-Za-z._+\-0-9]*)*$/;
/* annotations: [!]tz then [!]key=value ... */
function pAnnotations(p, out) {
    var first = true;
    while (p.peek() === '[') {
        var end = p.s.indexOf(']', p.i);
        if (end < 0) return false;
        var body = p.s.substring(p.i + 1, end), critical = false;
        if (body.charAt(0) === '!') { critical = true; body = body.slice(1); }
        var eq = body.indexOf('=');
        if (eq < 0) {
            if (!first || out.tzAnnotation !== undefined) return false;
            /* time zone: an offset (minutes precision) or a name */
            var q = new Parser(body), off = pOffset(q, false);
            if (off) { if (!q.done()) return false; }
            else if (!TZ_NAME.test(body)) return false;
            out.tzAnnotation = body;
            out.tzCritical = critical;
        } else {
            var key = body.slice(0, eq), val = body.slice(eq + 1);
            if (!/^[a-z_][a-z0-9_-]*$/.test(key)) return false;
            if (!/^[A-Za-z0-9]+(?:-[A-Za-z0-9]+)*$/.test(val)) return false;
            out.annotations.push({ key: key, value: val, critical: critical });
        }
        first = false;
        p.i = end + 1;
    }
    return true;
}
function finishAnnotations(r) {
    var cal, calCritical = false, seen = false;
    for (var i = 0; i < r.annotations.length; i++) {
        var a = r.annotations[i];
        if (a.key === 'u-ca') {
            if (!seen) { cal = a.value; calCritical = a.critical; seen = true; }
            else if (a.critical || calCritical) throw RE('conflicting calendar annotations');
        } else if (a.critical) throw RE('unknown critical annotation ' + a.key);
    }
    r.calendar = cal;
    return r;
}
function newResult() { return { year: undefined, month: undefined, day: undefined, time: undefined, z: false, offset: undefined, tzAnnotation: undefined, annotations: [], calendar: undefined }; }
function setTime(r, t) { r.time = timeRecord(t.hour, t.minute, t.second, Math.floor(t.ns / 1e6), Math.floor(t.ns / 1e3) % 1000, t.ns % 1000); }
/* kind: 'datetime' | 'zoned' | 'instant' | 'time' | 'yearmonth' | 'monthday'; null when it does not parse */
function tryParse(s, kind) {
    var p = new Parser(s), r = newResult();
    if (kind === 'time') {
        var designated = p.peek() === 'T' || p.peek() === 't';
        if (designated) p.i++;
        else {
            /* a date-time with a time is also a time string */
            var q = tryParseDateTime(s, 'timeRequired');
            if (q) return q;
        }
        var t = pTime(p);
        if (!t) return null;
        setTime(r, t);
        var o = pOffset(p, true);
        if (o) r.offset = o.text;
        else if (p.peek() === 'Z' || p.peek() === 'z') return 'Z';
        if (!pAnnotations(p, r) || !p.done()) return null;
        if (!designated) {
            /* (ambiguous with a month-day or year-month: rejected) */
            if (tryParseShort(s, 'monthday') || tryParseShort(s, 'yearmonth')) return null;
        }
        return finishAnnotations(r);
    }
    if (kind === 'yearmonth' || kind === 'monthday') {
        var sh = tryParseShort(s, kind);
        if (sh) return sh;
        return tryParseDateTime(s, 'datetime');
    }
    return tryParseDateTime(s, kind);
}
function tryParseShort(s, kind) {
    var p = new Parser(s), r = newResult();
    var v = kind === 'yearmonth' ? pYearMonth(p) : pMonthDay(p);
    if (!v || !pAnnotations(p, r) || !p.done()) return null;
    if (kind === 'yearmonth') { r.year = v.year; r.month = v.month; }
    else { r.month = v.month; r.day = v.day; }
    r.short = true;
    return finishAnnotations(r);
}
function tryParseDateTime(s, kind) {
    var p = new Parser(s), r = newResult();
    var d = pDate(p);
    if (!d) return null;
    r.year = d.year; r.month = d.month; r.day = d.day;
    var c = p.peek();
    if (c === 'T' || c === 't' || c === ' ') {
        p.i++;
        var t = pTime(p);
        if (!t) return null;
        setTime(r, t);
        if (p.peek() === 'Z' || p.peek() === 'z') { p.i++; r.z = true; }
        else { var o = pOffset(p, true); if (o) r.offset = o.text; }
    } else if (kind === 'timeRequired' || kind === 'instant') return null;
    if (!pAnnotations(p, r) || !p.done()) return null;
    if (kind === 'instant' && !r.z && r.offset === undefined) return null;
    if (kind === 'zoned' && r.tzAnnotation === undefined) return null;
    if ((kind === 'datetime' || kind === 'timeRequired') && r.z) return 'Z';
    return finishAnnotations(r);
}
/* ParseISODateTime over the kinds allowed, in order */
function parseISO(s, kinds) {
    var sawZ = false;
    for (var i = 0; i < kinds.length; i++) {
        var r = tryParse(s, kinds[i]);
        if (r === 'Z') { sawZ = true; continue; }
        if (r) { r.kind = kinds[i]; return r; }
    }
    throw RE((sawZ ? 'a UTC designator (Z) is not allowed in ' : 'invalid ISO 8601 string ') + JSON.stringify(s));
}
function parseOffsetString(s) {
    /* an offset with optional sub-minute precision; ns, or RangeError */
    var p = new Parser(s), o = pOffset(p, true);
    if (!o || !p.done()) throw RE('invalid offset ' + JSON.stringify(s));
    return o.ns;
}
function isOffsetString(s) { var p = new Parser(s), o = pOffset(p, true); return !!(o && p.done()); }
/* a time zone identifier string: offset (minutes) or a name; else from an ISO string */
function parseTimeZoneString(s) {
    var p = new Parser(s), o = pOffset(p, false);
    if (o && p.done()) return { offsetNs: o.ns };
    if (TZ_NAME.test(s) && !/^[+-]/.test(s)) return { name: s };
    var r;
    try { r = parseISO(s, ['zoned', 'datetime', 'instant', 'time', 'monthday', 'yearmonth']); }
    catch (e) { r = null; }
    if (!r) {
        /* (a Z time string, which the kinds above reject) */
        try { r = parseISO(s, ['instant']); } catch (e2) { throw RE('invalid time zone ' + JSON.stringify(s)); }
    }
    if (r.tzAnnotation !== undefined) {
        var q = new Parser(r.tzAnnotation), oo = pOffset(q, false);
        if (oo && q.done()) return { offsetNs: oo.ns };
        return { name: r.tzAnnotation };
    }
    if (r.z) return { name: 'UTC' };
    if (r.offset !== undefined) {
        var q2 = new Parser(r.offset), o2 = pOffset(q2, false);
        if (!o2 || !q2.done()) throw RE('a time zone offset must not have sub-minute precision');
        return { offsetNs: o2.ns };
    }
    throw RE('no time zone in ' + JSON.stringify(s));
}
function parseCalendarString(s) {
    var r = null;
    try { r = parseISO(s, ['zoned', 'datetime', 'instant', 'time', 'monthday', 'yearmonth']); } catch (e) { r = null; }
    if (!r) { try { r = tryParseDateTime(s, 'instant'); if (r === 'Z') r = null; } catch (e) { r = null; } }
    if (r) return r.calendar === undefined ? 'iso8601' : r.calendar;
    if (/^[A-Za-z0-9]{3,8}(?:-[A-Za-z0-9]{3,8})*$/.test(s)) return s;
    throw RE('invalid calendar ' + JSON.stringify(s));
}
/* a duration string */
function parseDurationString(s) {
    var m = /^([+-])?[Pp](?:(\d+)[Yy])?(?:(\d+)[Mm])?(?:(\d+)[Ww])?(?:(\d+)[Dd])?(?:[Tt](?:(\d+)(?:[.,](\d{1,9}))?[Hh])?(?:(\d+)(?:[.,](\d{1,9}))?[Mm])?(?:(\d+)(?:[.,](\d{1,9}))?[Ss])?)?$/.exec(s);
    if (!m) throw RE('invalid duration ' + JSON.stringify(s));
    var hasDate = m[2] !== undefined || m[3] !== undefined || m[4] !== undefined || m[5] !== undefined;
    var hasT = /[Tt]/.test(s);
    var hasTime = m[6] !== undefined || m[8] !== undefined || m[10] !== undefined;
    if (!hasDate && !hasTime) throw RE('invalid duration ' + JSON.stringify(s));
    if (hasT && !hasTime) throw RE('invalid duration ' + JSON.stringify(s));
    if (m[7] !== undefined && (m[8] !== undefined || m[10] !== undefined)) throw RE('only the last unit may have a fraction');
    if (m[9] !== undefined && m[10] !== undefined) throw RE('only the last unit may have a fraction');
    var sign = m[1] === '-' ? -1 : 1;
    var num = function (x) { return x === undefined ? 0 : +x; };
    var frac = function (x) { return x === undefined ? 0n : BigInt((x + '000000000').slice(0, 9)); };
    var hours = num(m[6]), minutes = num(m[8]), seconds = num(m[10]);
    var sub;   /* nanoseconds below the last whole unit */
    if (m[7] !== undefined) { sub = frac(m[7]) * 3600n; minutes = 0; seconds = 0; }
    else if (m[9] !== undefined) { sub = frac(m[9]) * 60n; seconds = 0; }
    else sub = frac(m[11]);
    var subN = Number(sub);   /* < 3.6e12 */
    var r = {
        years: num(m[2]), months: num(m[3]), weeks: num(m[4]), days: num(m[5]), hours: hours, minutes: minutes, seconds: seconds,
        milliseconds: 0, microseconds: 0, nanoseconds: 0
    };
    if (m[7] !== undefined) { r.minutes = Math.floor(subN / 6e10); subN %= 6e10; }
    if (m[7] !== undefined || m[9] !== undefined) { r.seconds = Math.floor(subN / 1e9); subN %= 1e9; }
    r.milliseconds = Math.floor(subN / 1e6); r.microseconds = Math.floor(subN / 1e3) % 1000; r.nanoseconds = subN % 1000;
    for (var k in r) r[k] = r[k] * sign + 0;
    if (!isValidDuration(r)) throw RE('duration out of range');
    return r;
}
