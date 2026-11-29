/* ---- 3_zones_calendars: time zone identifiers and offsets, calendars, calendar fields ---- */
var TZI = (global.__cyberIntlInternals || {});
var TZ_ICU = TZI.ICU && TZI.ICU.tzIds().length ? TZI.ICU : null;
var TZ_LIST = (function () {
    var l = TZ_ICU ? TZ_ICU.tzIds() : Object.keys(TZI.ZONES || { UTC: 1 });
    var extra = ['UTC', 'Etc/UTC', 'Etc/GMT', 'GMT', 'Etc/Universal', 'Etc/Zulu', 'Etc/UCT', 'UCT', 'Universal', 'Zulu', 'Etc/Greenwich', 'Greenwich', 'GMT0', 'GMT+0', 'GMT-0', 'Etc/GMT0', 'Etc/GMT+0', 'Etc/GMT-0'];
    for (var h = 1; h <= 14; h++) { extra.push('Etc/GMT-' + h); if (h <= 12) extra.push('Etc/GMT+' + h); }
    return l.concat(extra);
})();
var TZ_LC = {}; TZ_LIST.forEach(function (z) { TZ_LC[z.toLowerCase()] = z; });
/* primary identifiers of links */
var TZ_LINK = { 'Etc/UTC': 'UTC', 'Etc/GMT': 'UTC', 'GMT': 'UTC', 'Etc/Universal': 'UTC', 'Etc/Zulu': 'UTC', 'Etc/UCT': 'UTC', 'UCT': 'UTC', 'Universal': 'UTC', 'Zulu': 'UTC',
    'Etc/Greenwich': 'UTC', 'Greenwich': 'UTC', 'GMT0': 'UTC', 'GMT+0': 'UTC', 'GMT-0': 'UTC', 'Etc/GMT0': 'UTC', 'Etc/GMT+0': 'UTC', 'Etc/GMT-0': 'UTC',
    'Asia/Calcutta': 'Asia/Kolkata', 'Europe/Kiev': 'Europe/Kyiv' };
var TZ_PRIMARY = {};
function availableNamedTimeZone(name) {
    var id = TZ_LC[String(name).toLowerCase()];
    if (!id) return undefined;
    var p = TZ_LINK[id] || TZ_PRIMARY[id];
    if (!p) {
        var c = TZ_ICU && TZ_ICU.tzCanonical(id);
        p = TZ_PRIMARY[id] = c ? (TZ_LINK[c[0]] || c[0]) : id;
    }
    return { identifier: id, primary: p };
}
function formatOffsetTimeZone(offsetNs) {
    var mins = offsetNs / 6e10, sign = mins < 0 ? '-' : '+', a = Math.abs(mins);
    return sign + pad(Math.floor(a / 60), 2) + ':' + pad(a % 60, 2);
}
function toTimeZoneIdentifier(tzLike) {
    if (isObject(tzLike) && isZoned(tzLike)) return slot(tzLike).timeZone;
    if (typeof tzLike !== 'string') throw TE('time zone must be a string');
    var r = parseTimeZoneString(tzLike);
    if (r.offsetNs !== undefined) return formatOffsetTimeZone(r.offsetNs);
    var rec = availableNamedTimeZone(r.name);
    if (!rec) throw RE('unknown time zone ' + JSON.stringify(r.name));
    return rec.identifier;
}
function isOffsetZone(tz) { return tz.charAt(0) === '+' || tz.charAt(0) === '-'; }
function timeZoneEquals(a, b) {
    if (a === b) return true;
    if (isOffsetZone(a) || isOffsetZone(b)) return false;
    var ra = availableNamedTimeZone(a), rb = availableNamedTimeZone(b);
    return !!(ra && rb && ra.primary === rb.primary);
}
/* named zones: offsets by the rules in intl.js (standard offset + US/EU/AU/NZ daylight time) */
var H_MS = 3600000;
function zoneInfo(tz) {
    if (tz === 'UTC' || (TZ_LINK[tz] === 'UTC')) return { std: 0, rule: null };
    var m = /^Etc\/GMT([+-])(\d+)$/.exec(tz);
    if (m) return { std: (m[1] === '+' ? -1 : 1) * 60 * m[2], rule: null };
    var z = TZI.ZONES && TZI.ZONES[TZ_LINK[tz] || tz];
    if (z) return { std: z[0], rule: z[1] };
    return { std: 0, rule: null };
}
function nthSundayMs(y, mo, n) {
    if (n > 0) { var d1 = new Date(Date.UTC(y, mo, 1)).getUTCDay(); return Date.UTC(y, mo, 1 + ((7 - d1) % 7) + 7 * (n - 1)); }
    var last = new Date(Date.UTC(y, mo + 1, 0)), dl = last.getUTCDate() - last.getUTCDay();
    return Date.UTC(y, mo, dl);
}
/* the year's daylight-time transitions in UTC ms: [start, end] (start may be after end: southern hemisphere) */
function dstTransitions(rule, std, y) {
    var s = std * 60000;
    switch (rule) {
    case 'US': return y < 2007 ? null : [nthSundayMs(y, 2, 2) + 2 * H_MS - s, nthSundayMs(y, 10, 1) + 2 * H_MS - s - H_MS];
    case 'EU': return y < 1996 ? null : [nthSundayMs(y, 2, -1) + H_MS, nthSundayMs(y, 9, -1) + H_MS];
    case 'AU': return y < 2008 ? null : [nthSundayMs(y, 9, 1) + 2 * H_MS - s, nthSundayMs(y, 3, 1) + 3 * H_MS - s - H_MS];
    case 'NZ': return y < 2008 ? null : [nthSundayMs(y, 8, -1) + 2 * H_MS - s, nthSundayMs(y, 3, 1) + 3 * H_MS - s - H_MS];
    }
    return null;
}
function namedOffsetNs(tz, epochNs) {
    if (TZ_ICU && tz !== 'UTC' && TZ_LINK[tz] !== 'UTC') {
        var ms = Number(bdivFloor(epochNs, 1000000n));
        var o = TZ_ICU.tzOffset(tz, ms);
        if (o !== null) return o * 1e6;
    }
    var zi = zoneInfo(tz);
    if (!zi.rule) return zi.std * 6e10;
    var ms = Number(bdivFloor(epochNs, 1000000n)), y = new Date(ms).getUTCFullYear();
    if (!isFinite(y)) y = ms < 0 ? -271821 : 275760;
    var t = dstTransitions(zi.rule, zi.std, y), dst = false;
    if (t) dst = t[0] < t[1] ? (ms >= t[0] && ms < t[1]) : (ms >= t[0] || ms < t[1]);
    return (zi.std + (dst ? 60 : 0)) * 6e10;
}
function namedTransition(tz, epochNs, dir) {
    if (TZ_ICU) {
        if (tz === 'UTC' || TZ_LINK[tz] === 'UTC' || /^Etc\/GMT[+-]\d/.test(tz)) return null;
        /* (ms precision: the transition strictly after/before epochNs, skipping those that leave the offset unchanged) */
        var ms = Number(dir > 0 ? bdivFloor(epochNs, 1000000n) : -bdivFloor(-epochNs, 1000000n));
        for (var k = 0; k < 64; k++) {
            var t = TZ_ICU.tzTransition(tz, ms, dir);
            if (t === null) return null;
            var ns = BigInt(t) * 1000000n;
            if (!isValidEpochNs(ns)) return null;
            if (namedOffsetNs(tz, ns - 1n) !== namedOffsetNs(tz, ns)) return ns;
            ms = t;
        }
        return null;
    }
    var zi = zoneInfo(tz);
    if (!zi.rule) return null;
    var ms = Number(bdivFloor(epochNs, 1000000n)), y = new Date(ms).getUTCFullYear();
    if (!isFinite(y)) return null;
    var best = null;
    for (var k = -1; k <= 1; k++) {
        var t = dstTransitions(zi.rule, zi.std, y + k);
        if (!t) continue;
        for (var j = 0; j < 2; j++) {
            var x = BigInt(t[j]) * 1000000n;
            if (dir > 0 ? x > epochNs : x < epochNs) {
                if (best === null || (dir > 0 ? x < best : x > best)) best = x;
            }
        }
    }
    if (best === null && dir > 0 && y < 2007) {
        var t2 = dstTransitions(zi.rule, zi.std, Math.max(y + 2, 2008));
        if (t2) best = BigInt(Math.min(t2[0], t2[1])) * 1000000n;
    }
    if (best === null && dir < 0) {
        for (var yy = y - 2; yy >= 1990 && best === null; yy--) {
            var t3 = dstTransitions(zi.rule, zi.std, yy);
            if (t3) best = BigInt(Math.max(t3[0], t3[1])) * 1000000n;
        }
    }
    if (best !== null && !isValidEpochNs(best)) return null;
    return best;
}
function getOffsetNsFor(tz, epochNs) {
    if (isOffsetZone(tz)) return parseOffsetString(tz);
    return namedOffsetNs(tz, epochNs);
}
function getISODateTimeFor(tz, epochNs) { return epochNsToISODateTime(epochNs, getOffsetNsFor(tz, epochNs)); }
function getPossibleEpochNs(tz, dt) {
    var out;
    if (isOffsetZone(tz)) {
        var off = parseOffsetString(tz), b = balanceISODateTime(dt.date.year, dt.date.month, dt.date.day, dt.time.hour, dt.time.minute, dt.time.second, dt.time.millisecond, dt.time.microsecond, dt.time.nanosecond - off);
        checkISODaysRange(b.date);
        out = [utcEpochNs(b)];
    } else {
        checkISODaysRange(dt.date);
        var utc = utcEpochNs(dt), seen = {};
        out = [];
        [utc - NS_PER_DAY, utc + NS_PER_DAY].forEach(function (probe) {
            var o = namedOffsetNs(tz, probe);
            if (seen[o]) return;
            seen[o] = 1;
            var e = utc - BigInt(o);
            if (namedOffsetNs(tz, e) === o) out.push(e);
        });
        out.sort(function (a, b) { return a < b ? -1 : a > b ? 1 : 0; });
    }
    for (var i = 0; i < out.length; i++) if (!isValidEpochNs(out[i])) throw RE('date-time outside the instant range');
    return out;
}
function disambiguate(possible, tz, dt, disambiguation) {
    var n = possible.length;
    if (n === 1) return possible[0];
    if (n) {
        if (disambiguation === 'earlier' || disambiguation === 'compatible') return possible[0];
        if (disambiguation === 'later') return possible[n - 1];
        throw RE('ambiguous local time');
    }
    if (disambiguation === 'reject') throw RE('local time in a time zone transition gap');
    var utc = utcEpochNs(dt), before = utc - NS_PER_DAY, after = utc + NS_PER_DAY;
    if (!isValidEpochNs(before) || !isValidEpochNs(after)) throw RE('date-time outside the instant range');
    var gap = BigInt(getOffsetNsFor(tz, after) - getOffsetNsFor(tz, before));
    var t = addTime(dt.time, disambiguation === 'earlier' ? -gap : gap);
    var d2 = isoDateTime(balanceISODate(dt.date.year, dt.date.month, dt.date.day + t.days), timeRecord(t.hour, t.minute, t.second, t.millisecond, t.microsecond, t.nanosecond));
    var p2 = getPossibleEpochNs(tz, d2);
    return disambiguation === 'earlier' ? p2[0] : p2[p2.length - 1];
}
function getEpochNsFor(tz, dt, disambiguation) { return disambiguate(getPossibleEpochNs(tz, dt), tz, dt, disambiguation); }
function getStartOfDay(tz, date) {
    var dt = isoDateTime(date, midnight()), p = getPossibleEpochNs(tz, dt);
    if (p.length) return p[0];
    var before = utcEpochNs(dt) - NS_PER_DAY;
    if (!isValidEpochNs(before)) throw RE('out of range');
    return namedTransition(tz, before, 1);
}
/* InterpretISODateTimeOffset */
function interpretOffset(date, time, offsetBehaviour, offsetNs, tz, disambiguation, offsetOption, matchMinutes) {
    if (time === 'start-of-day') return getStartOfDay(tz, date);
    var dt = isoDateTime(date, time);
    if (offsetBehaviour === 'wall' || (offsetBehaviour === 'option' && offsetOption === 'ignore')) return getEpochNsFor(tz, dt, disambiguation);
    if (offsetBehaviour === 'exact' || (offsetBehaviour === 'option' && offsetOption === 'use')) {
        var bal = balanceISODateTime(date.year, date.month, date.day, time.hour, time.minute, time.second, time.millisecond, time.microsecond, time.nanosecond - offsetNs);
        checkISODaysRange(bal.date);
        var e = utcEpochNs(bal);
        return checkEpochNs(e);
    }
    checkISODaysRange(date);
    var utc = utcEpochNs(dt), possible = getPossibleEpochNs(tz, dt);
    for (var i = 0; i < possible.length; i++) {
        var cand = Number(utc - possible[i]);
        if (cand === offsetNs) return possible[i];
        if (matchMinutes) {
            var rc = Number(roundBigToIncrement(BigInt(cand), 60000000000n, 'halfExpand'));
            if (rc === offsetNs) return possible[i];
        }
    }
    if (offsetOption === 'reject') throw RE('offset does not match the time zone');
    return disambiguate(possible, tz, dt, disambiguation);
}

