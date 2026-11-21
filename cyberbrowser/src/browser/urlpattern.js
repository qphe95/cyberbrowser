/*
 * urlpattern.js - the URL Pattern Standard (https://urlpattern.spec.whatwg.org/):
 * URLPattern with its tokenizer, pattern parser, constructor string parser,
 * component canonicalization (through URL), regular expressions and pattern
 * strings.  Installed in each realm by platform_api_install
 * (browser/platform_api.c), as fn(global, window).
 */
(function (global, win) {
'use strict';
function TE(m) { return new TypeError(m); }
var URLc = global.URL;
var FLAGS_V = (function () { try { new RegExp('a', 'v'); return true; } catch (e) { return false; } })();

/* ---- tokenizer ---- */
var ID_START = /[$_\p{ID_Start}]/u, ID_CONT = /[$‌‍\p{ID_Continue}]/u;
function validName(cp, first) { return (first ? ID_START : ID_CONT).test(cp); }
function tokenize(input, policy) {
    var tokens = [], index = 0, next = 0, cp = '';
    var getNext = function () { cp = String.fromCodePoint(input.codePointAt(next)); next += cp.length; };
    var seek = function (i) { next = i; getNext(); };
    var add = function (type, nextPos, valuePos, valueLen) {
        tokens.push({ type: type, index: index, value: input.substr(valuePos, valueLen) });
        index = nextPos;
    };
    var addDefault = function (type, nextPos, valuePos) { add(type, nextPos, valuePos, nextPos - valuePos); };
    var addSimple = function (type) { addDefault(type, next, index); };
    var error = function (nextPos, valuePos) {
        if (policy === 'strict') throw TE("Failed to construct 'URLPattern': invalid pattern");
        addDefault('invalid-char', nextPos, valuePos);
    };
    while (index < input.length) {
        seek(index);
        if (cp === '*') { addSimple('asterisk'); continue; }
        if (cp === '+' || cp === '?') { addSimple('other-modifier'); continue; }
        if (cp === '\\') {
            if (index === input.length - 1) { error(next, index); continue; }
            var escIndex = next;
            getNext();
            addDefault('escaped-char', next, escIndex);
            continue;
        }
        if (cp === '{') { addSimple('open'); continue; }
        if (cp === '}') { addSimple('close'); continue; }
        if (cp === ':') {
            var namePos = next, nameStart = namePos;
            while (namePos < input.length) {
                seek(namePos);
                if (!validName(cp, namePos === nameStart)) break;
                namePos = next;
            }
            if (namePos <= nameStart) { error(nameStart, index); continue; }
            add('name', namePos, nameStart, namePos - nameStart);
            continue;
        }
        if (cp === '(') {
            var depth = 1, rpos = next, rstart = rpos, err = false;
            while (rpos < input.length) {
                seek(rpos);
                if (cp.codePointAt(0) > 0x7f) { error(rstart, index); err = true; break; }
                if (rpos === rstart && cp === '?') { error(rstart, index); err = true; break; }
                if (cp === '\\') {
                    if (rpos === input.length - 1) { error(rstart, index); err = true; break; }
                    getNext();
                    if (cp.codePointAt(0) > 0x7f) { error(rstart, index); err = true; break; }
                    rpos = next;
                    continue;
                }
                if (cp === ')') {
                    depth--;
                    if (depth === 0) { rpos = next; break; }
                } else if (cp === '(') {
                    depth++;
                    if (rpos === input.length - 1) { error(rstart, index); err = true; break; }
                    var temp = next;
                    getNext();
                    if (cp !== '?') { error(rstart, index); err = true; break; }
                    next = temp;
                }
                rpos = next;
            }
            if (err) continue;
            if (depth !== 0) { error(rstart, index); continue; }
            var rlen = rpos - rstart - 1;
            if (rlen === 0) { error(rstart, index); continue; }
            add('regexp', rpos, rstart, rlen);
            continue;
        }
        addSimple('char');
    }
    add('end', index, index, 0);
    return tokens;
}

/* ---- options, escaping ---- */
var DEFAULT_OPTS = { delimiter: '', prefix: '', ignoreCase: false };
var HOST_OPTS = { delimiter: '.', prefix: '', ignoreCase: false };
var PATH_OPTS = { delimiter: '/', prefix: '/', ignoreCase: false };
function escapeRegexp(s) { return s.replace(/[.+*?^${}()[\]|/\\]/g, '\\$&'); }
function escapePattern(s) { return s.replace(/[+*?:{}()\\]/g, '\\$&'); }
function segmentWildcard(o) { return '[^' + escapeRegexp(o.delimiter) + ']+?'; }
var FULL = '.*';
function modStr(m) { return m === 'zero-or-more' ? '*' : m === 'optional' ? '?' : m === 'one-or-more' ? '+' : ''; }

/* ---- parser ---- */
function parsePattern(input, options, encode) {
    var tokens = tokenize(input, 'strict'), parts = [], pending = '', index = 0, nextNumeric = 0;
    var swc = segmentWildcard(options);
    var tryConsume = function (type) {
        if (tokens[index].type !== type) return null;
        return tokens[index++];
    };
    var tryModifier = function () { return tryConsume('other-modifier') || tryConsume('asterisk'); };
    var tryRegexpOrWildcard = function (nameTok) {
        var t = tryConsume('regexp');
        if (!nameTok && !t) t = tryConsume('asterisk');
        return t;
    };
    var required = function (type) { var t = tryConsume(type); if (!t) throw TE("Failed to construct 'URLPattern': unexpected token"); return t; };
    var consumeText = function () {
        var r = '';
        for (;;) { var t = tryConsume('char') || tryConsume('escaped-char'); if (!t) break; r += t.value; }
        return r;
    };
    var flushPending = function () {
        if (pending === '') return;
        var e = encode(pending);
        pending = '';
        parts.push({ type: 'fixed-text', value: e, modifier: 'none', name: '', prefix: '', suffix: '' });
    };
    var dupName = function (n) { return parts.some(function (p) { return p.name === n; }); };
    var addPart = function (prefix, nameTok, rwTok, suffix, modTok) {
        var modifier = 'none';
        if (modTok) modifier = modTok.value === '?' ? 'optional' : modTok.value === '*' ? 'zero-or-more' : 'one-or-more';
        if (!nameTok && !rwTok && modifier === 'none') { pending += prefix; return; }
        flushPending();
        if (!nameTok && !rwTok) {
            if (prefix === '') return;
            parts.push({ type: 'fixed-text', value: encode(prefix), modifier: modifier, name: '', prefix: '', suffix: '' });
            return;
        }
        var rv;
        if (!rwTok) rv = swc;
        else if (rwTok.type === 'asterisk') rv = FULL;
        else rv = rwTok.value;
        var type = 'regexp';
        if (rv === swc) { type = 'segment-wildcard'; rv = ''; }
        else if (rv === FULL) { type = 'full-wildcard'; rv = ''; }
        var name = '';
        if (nameTok) name = nameTok.value;
        else if (rwTok) name = String(nextNumeric++);
        if (dupName(name)) throw TE("Failed to construct 'URLPattern': duplicate name '" + name + "'");
        parts.push({ type: type, value: rv, modifier: modifier, name: name, prefix: encode(prefix), suffix: encode(suffix) });
    };
    while (index < tokens.length) {
        var charTok = tryConsume('char');
        var nameTok = tryConsume('name');
        var rwTok = tryRegexpOrWildcard(nameTok);
        if (nameTok || rwTok) {
            var prefix = charTok ? charTok.value : '';
            if (prefix !== '' && prefix !== options.prefix) { pending += prefix; prefix = ''; }
            flushPending();
            addPart(prefix, nameTok, rwTok, '', tryModifier());
            continue;
        }
        var fixed = charTok || tryConsume('escaped-char');
        if (fixed) { pending += fixed.value; continue; }
        if (tryConsume('open')) {
            var pre = consumeText();
            var nt = tryConsume('name');
            var rt = tryRegexpOrWildcard(nt);
            var suf = consumeText();
            required('close');
            addPart(pre, nt, rt, suf, tryModifier());
            continue;
        }
        flushPending();
        required('end');
    }
    return parts;
}
function generateRegexp(parts, options) {
    var r = '^', names = [];
    parts.forEach(function (p) {
        if (p.type === 'fixed-text') {
            if (p.modifier === 'none') r += escapeRegexp(p.value);
            else r += '(?:' + escapeRegexp(p.value) + ')' + modStr(p.modifier);
            return;
        }
        names.push(p.name);
        var rv = p.value;
        if (p.type === 'segment-wildcard') rv = segmentWildcard(options);
        else if (p.type === 'full-wildcard') rv = FULL;
        if (p.prefix === '' && p.suffix === '') {
            if (p.modifier === 'none' || p.modifier === 'optional') r += '(' + rv + ')' + modStr(p.modifier);
            else r += '((?:' + rv + ')' + modStr(p.modifier) + ')';
            return;
        }
        if (p.modifier === 'none' || p.modifier === 'optional') {
            r += '(?:' + escapeRegexp(p.prefix) + '(' + rv + ')' + escapeRegexp(p.suffix) + ')' + modStr(p.modifier);
            return;
        }
        r += '(?:' + escapeRegexp(p.prefix) + '((?:' + rv + ')(?:' + escapeRegexp(p.suffix) + escapeRegexp(p.prefix) + '(?:' + rv + '))*)' + escapeRegexp(p.suffix) + ')';
        if (p.modifier === 'zero-or-more') r += '?';
    });
    return { regexp: r + '$', names: names };
}
function isDigit(c) { return c >= '0' && c <= '9'; }
function generatePatternString(parts, options) {
    var r = '';
    for (var i = 0; i < parts.length; i++) {
        var p = parts[i], prev = i > 0 ? parts[i - 1] : null, next = i + 1 < parts.length ? parts[i + 1] : null;
        if (p.type === 'fixed-text') {
            if (p.modifier === 'none') r += escapePattern(p.value);
            else r += '{' + escapePattern(p.value) + '}' + modStr(p.modifier);
            continue;
        }
        var custom = !isDigit(p.name[0]);
        var group = p.suffix !== '' || (p.prefix !== '' && p.prefix !== options.prefix);
        if (!group && custom && p.type === 'segment-wildcard' && p.modifier === 'none' && next && next.prefix === '' && next.suffix === '') {
            if (next.type === 'fixed-text') group = next.value !== '' && validName(String.fromCodePoint(next.value.codePointAt(0)), false);
            else group = isDigit(next.name[0]);
        }
        if (!group && p.prefix === '' && prev && prev.type === 'fixed-text' && prev.value !== '' && prev.value[prev.value.length - 1] === options.prefix) group = true;
        if (group) r += '{';
        r += escapePattern(p.prefix);
        if (custom) r += ':' + p.name;
        if (p.type === 'regexp') r += '(' + p.value + ')';
        else if (p.type === 'segment-wildcard' && !custom) r += '(' + segmentWildcard(options) + ')';
        else if (p.type === 'full-wildcard') {
            if (!custom && (!prev || prev.type === 'fixed-text' || prev.modifier !== 'none' || group || p.prefix !== '')) r += '*';
            else r += '(' + FULL + ')';
        }
        if (p.type === 'segment-wildcard' && custom && p.suffix !== '' && validName(String.fromCodePoint(p.suffix.codePointAt(0)), false)) r += '\\';
        r += escapePattern(p.suffix);
        if (group) r += '}';
        r += modStr(p.modifier);
    }
    return r;
}
function compileComponent(input, encode, options) {
    var parts = parsePattern(input, options, encode);
    var g = generateRegexp(parts, options);
    var flags = (FLAGS_V ? 'v' : 'u') + (options.ignoreCase ? 'i' : '');
    var re;
    try { re = new RegExp(g.regexp, flags); } catch (e) {
        /* (the engine's v mode takes less than it should: u, which the same patterns mean the same in) */
        try { re = new RegExp(g.regexp, 'u' + (options.ignoreCase ? 'i' : '')); } catch (e2) { throw TE("Failed to construct 'URLPattern': invalid regular expression"); }
    }
    return { patternString: generatePatternString(parts, options), regexp: re, names: g.names,
        hasRegExpGroups: parts.some(function (p) { return p.type === 'regexp'; }), parts: parts, encode: encode };
}

/* ---- canonicalization (through URL) ---- */
var SPECIAL = { 'ftp': 21, 'file': null, 'http': 80, 'https': 443, 'ws': 80, 'wss': 443 };
function isSpecial(s) { return Object.prototype.hasOwnProperty.call(SPECIAL, s); }
function dummy(host) { return new URLc('https://' + (host || 'dummy.invalid') + '/'); }
function canonProtocol(v) {
    if (v === '') return v;
    var u;
    try { u = new URLc(v + '://dummy.invalid/'); } catch (e) { throw TE("Failed to construct 'URLPattern': invalid protocol '" + v + "'"); }
    return u.protocol.slice(0, -1);
}
function canonUsername(v) { if (v === '') return v; var d = dummy(); d.username = v; return d.username; }
function canonPassword(v) { if (v === '') return v; var d = dummy(); d.password = v; return d.password; }
function canonHostname(v) {
    if (v === '') return v;
    var a = dummy('a.invalid'), b = dummy('b.invalid');
    a.hostname = v; b.hostname = v;
    if (a.hostname === 'a.invalid' && b.hostname === 'b.invalid') throw TE("Failed to construct 'URLPattern': invalid hostname '" + v + "'");
    if (a.hostname !== b.hostname) throw TE("Failed to construct 'URLPattern': invalid hostname '" + v + "'");
    return a.hostname;
}
function canonIPv6(v) {
    var r = '';
    for (var c of v) {
        if (!/[0-9a-fA-F[\]:]/.test(c)) throw TE("Failed to construct 'URLPattern': invalid IPv6 hostname '" + v + "'");
        r += c.toLowerCase();
    }
    return r;
}
function canonPort(v, protocol) {
    if (v === '') return v;
    v = v.replace(/[\t\n\r]/g, '');
    var m = /^[0-9]+/.exec(v);
    if (!m) throw TE("Failed to construct 'URLPattern': invalid port '" + v + "'");
    var n = Number(m[0]);
    if (n > 65535) throw TE("Failed to construct 'URLPattern': invalid port '" + v + "'");
    if (protocol !== undefined && isSpecial(protocol) && SPECIAL[protocol] === n) return '';
    return String(n);
}
function canonPathname(v) {
    if (v === '') return v;
    var lead = v[0] === '/';
    var d = dummy();
    d.pathname = lead ? v : '/-' + v;
    var r = d.pathname;
    return lead ? r : r.slice(2);
}
function canonOpaquePathname(v) {
    if (v === '') return v;
    var r = '';
    for (var c of v) {
        var cp = c.codePointAt(0);
        if (cp < 0x20 || cp > 0x7e) r += Array.from(new global.TextEncoder().encode(c), function (b) { return '%' + (b < 16 ? '0' : '') + b.toString(16).toUpperCase(); }).join('');
        else r += c;
    }
    return r;
}
function canonSearch(v) { if (v === '') return v; var d = dummy(); d.search = '?' + v; return d.search.slice(1); }
function canonHash(v) { if (v === '') return v; var d = dummy(); d.hash = '#' + v; return d.hash.slice(1); }

/* ---- URLPatternInit processing ---- */
var COMPONENTS = ['protocol', 'username', 'password', 'hostname', 'port', 'pathname', 'search', 'hash'];
function convertInit(o) {
    if (o === undefined || o === null) return {};
    if (typeof o !== 'object' && typeof o !== 'function') throw TE("Failed to execute: The provided value is not of type 'URLPatternInit'");
    var r = {};
    ['baseURL', 'hash', 'hostname', 'password', 'pathname', 'port', 'protocol', 'search', 'username'].forEach(function (k) {
        var v = o[k];
        if (v !== undefined) r[k] = String(v).toWellFormed();
    });
    return r;
}
function has(o, k) { return Object.prototype.hasOwnProperty.call(o, k); }
function processBase(s, type) { return type === 'pattern' ? escapePattern(s) : s; }
function isAbsolutePathname(s, type) {
    if (s === '') return false;
    if (s[0] === '/') return true;
    if (type === 'url') return false;
    if (s.length < 2) return false;
    return (s[0] === '\\' || s[0] === '{') && s[1] === '/';
}
function processInit(init, type, vals) {
    var result = {};
    COMPONENTS.forEach(function (c) { if (vals && vals[c] !== null && vals[c] !== undefined) result[c] = vals[c]; });
    var base = null;
    if (has(init, 'baseURL')) {
        try { base = new URLc(init.baseURL); } catch (e) { throw TE("Invalid baseURL '" + init.baseURL + "'"); }
        var bs = base.protocol.slice(0, -1);
        if (!has(init, 'protocol')) result.protocol = processBase(bs, type);
        if (type !== 'pattern' && !has(init, 'protocol') && !has(init, 'hostname') && !has(init, 'port') && !has(init, 'username')) result.username = processBase(base.username, type);
        if (type !== 'pattern' && !has(init, 'protocol') && !has(init, 'hostname') && !has(init, 'port') && !has(init, 'username') && !has(init, 'password')) result.password = processBase(base.password, type);
        if (!has(init, 'protocol') && !has(init, 'hostname')) result.hostname = processBase(base.hostname, type);
        if (!has(init, 'protocol') && !has(init, 'hostname') && !has(init, 'port')) result.port = base.port;
        if (!has(init, 'protocol') && !has(init, 'hostname') && !has(init, 'port') && !has(init, 'pathname')) result.pathname = processBase(base.pathname, type);
        if (!has(init, 'protocol') && !has(init, 'hostname') && !has(init, 'port') && !has(init, 'pathname') && !has(init, 'search')) result.search = processBase(base.search.slice(1), type);
        if (!has(init, 'protocol') && !has(init, 'hostname') && !has(init, 'port') && !has(init, 'pathname') && !has(init, 'search') && !has(init, 'hash')) result.hash = processBase(base.hash.slice(1), type);
    }
    if (has(init, 'protocol')) {
        var p = init.protocol.replace(/:$/, '');
        result.protocol = type === 'pattern' ? p : canonProtocol(p);
    }
    if (has(init, 'username')) result.username = type === 'pattern' ? init.username : canonUsername(init.username);
    if (has(init, 'password')) result.password = type === 'pattern' ? init.password : canonPassword(init.password);
    if (has(init, 'hostname')) result.hostname = type === 'pattern' ? init.hostname : canonHostname(init.hostname);
    if (has(init, 'port')) result.port = type === 'pattern' ? init.port : canonPort(init.port, result.protocol);
    if (has(init, 'pathname')) {
        result.pathname = init.pathname;
        var opaque = base && base.pathname !== '' && base.pathname[0] !== '/';
        if (base && !opaque && !isAbsolutePathname(result.pathname, type)) {
            var bp = processBase(base.pathname, type);
            var slash = bp.lastIndexOf('/');
            if (slash >= 0) result.pathname = bp.slice(0, slash + 1) + result.pathname;
        }
        if (type !== 'pattern') {
            var pr = result.protocol;
            result.pathname = pr === undefined || pr === '' || isSpecial(pr) ? canonPathname(result.pathname) : canonOpaquePathname(result.pathname);
        }
    }
    if (has(init, 'search')) {
        var s = init.search.replace(/^\?/, '');
        result.search = type === 'pattern' ? s : canonSearch(s);
    }
    if (has(init, 'hash')) {
        var h = init.hash.replace(/^#/, '');
        result.hash = type === 'pattern' ? h : canonHash(h);
    }
    return result;
}

/* ---- constructor strings ---- */
function protocolMatchesSpecial(comp) {
    return Object.keys(SPECIAL).some(function (s) { comp.regexp.lastIndex = 0; return comp.regexp.test(s); });
}
function parseConstructorString(input) {
    var tokens = tokenize(input, 'lenient');
    var P = { result: {}, componentStart: 0, ti: 0, inc: 1, groupDepth: 0, ipv6Depth: 0, special: false, state: 'init' };
    var safe = function (i) { return i < tokens.length ? tokens[i] : tokens[tokens.length - 1]; };
    var nonSpecial = function (i, v) { var t = safe(i); return t.value === v && (t.type === 'char' || t.type === 'escaped-char' || t.type === 'invalid-char'); };
    var componentString = function () {
        var t = tokens[P.ti], st = safe(P.componentStart);
        return input.slice(st.index, t.index);
    };
    var change = function (ns, skip) {
        var s = P.state, R = P.result;
        if (s !== 'init' && s !== 'authority' && s !== 'done') R[s] = componentString();
        if (s !== 'init' && ns !== 'done') {
            if (['protocol', 'authority', 'username', 'password'].indexOf(s) >= 0 && ['port', 'pathname', 'search', 'hash'].indexOf(ns) >= 0 && !has(R, 'hostname')) R.hostname = '';
            if (['protocol', 'authority', 'username', 'password', 'hostname', 'port'].indexOf(s) >= 0 && ['search', 'hash'].indexOf(ns) >= 0 && !has(R, 'pathname')) R.pathname = P.special ? '/' : '';
            if (['protocol', 'authority', 'username', 'password', 'hostname', 'port', 'pathname'].indexOf(s) >= 0 && ns === 'hash' && !has(R, 'search')) R.search = '';
        }
        P.state = ns;
        P.ti += skip;
        P.componentStart = P.ti;
        P.inc = 0;
    };
    var rewind = function () { P.ti = P.componentStart; P.inc = 0; };
    var rewindTo = function (s) { rewind(); P.state = s; };
    var isSearchPrefix = function () {
        if (nonSpecial(P.ti, '?')) return true;
        if (tokens[P.ti].value !== '?') return false;
        if (P.ti - 1 < 0) return true;
        var pt = safe(P.ti - 1);
        return !(pt.type === 'name' || pt.type === 'regexp' || pt.type === 'close' || pt.type === 'asterisk');
    };
    while (P.ti < tokens.length) {
        P.inc = 1;
        var tok = tokens[P.ti];
        if (tok.type === 'end') {
            if (P.state === 'init') {
                rewind();
                if (nonSpecial(P.ti, '#')) change('hash', 1);
                else if (isSearchPrefix()) change('search', 1);
                else change('pathname', 0);
                P.ti += P.inc;
                continue;
            }
            if (P.state === 'authority') { rewindTo('hostname'); P.ti += P.inc; continue; }
            change('done', 0);
            break;
        }
        if (tok.type === 'open') { P.groupDepth++; P.ti += P.inc; continue; }
        if (P.groupDepth > 0) {
            if (tok.type === 'close') P.groupDepth--;
            else { P.ti += P.inc; continue; }
        }
        switch (P.state) {
        case 'init':
            if (nonSpecial(P.ti, ':')) rewindTo('protocol');
            break;
        case 'protocol':
            if (nonSpecial(P.ti, ':')) {
                var pc = compileComponent(componentString(), canonProtocol, DEFAULT_OPTS);
                if (protocolMatchesSpecial(pc)) P.special = true;
                var ns = 'pathname', skip = 1;
                if (nonSpecial(P.ti + 1, '/') && nonSpecial(P.ti + 2, '/')) { ns = 'authority'; skip = 3; }
                else if (P.special) ns = 'authority';
                change(ns, skip);
            }
            break;
        case 'authority':
            if (nonSpecial(P.ti, '@')) rewindTo('username');
            else if (nonSpecial(P.ti, '/') || isSearchPrefix() || nonSpecial(P.ti, '#')) rewindTo('hostname');
            break;
        case 'username':
            if (nonSpecial(P.ti, ':')) change('password', 1);
            else if (nonSpecial(P.ti, '@')) change('hostname', 1);
            break;
        case 'password':
            if (nonSpecial(P.ti, '@')) change('hostname', 1);
            break;
        case 'hostname':
            if (nonSpecial(P.ti, '[')) P.ipv6Depth++;
            else if (nonSpecial(P.ti, ']')) P.ipv6Depth--;
            else if (nonSpecial(P.ti, ':') && P.ipv6Depth === 0) change('port', 1);
            else if (nonSpecial(P.ti, '/')) change('pathname', 0);
            else if (isSearchPrefix()) change('search', 1);
            else if (nonSpecial(P.ti, '#')) change('hash', 1);
            break;
        case 'port':
            if (nonSpecial(P.ti, '/')) change('pathname', 0);
            else if (isSearchPrefix()) change('search', 1);
            else if (nonSpecial(P.ti, '#')) change('hash', 1);
            break;
        case 'pathname':
            if (isSearchPrefix()) change('search', 1);
            else if (nonSpecial(P.ti, '#')) change('hash', 1);
            break;
        case 'search':
            if (nonSpecial(P.ti, '#')) change('hash', 1);
            break;
        }
        P.ti += P.inc;
    }
    if (has(P.result, 'hostname') && !has(P.result, 'port')) P.result.port = '';
    return P.result;
}

/* ---- URLPattern ---- */
var STATE = new WeakMap();
function st(o) { var s = STATE.get(o); if (!s) throw TE('Illegal invocation'); return s; }
function hostnameIsIPv6(s) {
    if (s.length < 2) return false;
    return s[0] === '[' || ((s[0] === '{' || s[0] === '\\') && s[1] === '[');
}
function convertOptions(o) {
    if (o === undefined || o === null) return { ignoreCase: false };
    if (typeof o !== 'object' && typeof o !== 'function') throw TE("Failed to construct 'URLPattern': The provided value is not of type 'URLPatternOptions'");
    return { ignoreCase: !!o.ignoreCase };
}
function isOptionsArg(v) { return v === undefined || v === null || typeof v === 'object' || typeof v === 'function'; }
function URLPattern(input, baseURL, options) {
    if (!new.target) throw TE("Failed to construct 'URLPattern': Please use the 'new' operator, this DOM object constructor cannot be called as a function.");
    var stringInput = typeof input === 'string' || (input !== undefined && input !== null && typeof input !== 'object' && typeof input !== 'function');
    if (arguments.length < 2 || isOptionsArg(baseURL)) { options = baseURL; baseURL = null; }
    else baseURL = String(baseURL).toWellFormed();
    var init;
    if (stringInput) input = String(input).toWellFormed();
    else init = convertInit(input);
    var opts = convertOptions(options);
    if (stringInput) {
        init = parseConstructorString(input);
        if (baseURL === null && !has(init, 'protocol')) throw TE("Failed to construct 'URLPattern': Relative constructor string must have a base URL");
        if (baseURL !== null) init.baseURL = baseURL;
    } else if (baseURL !== null) throw TE("Failed to construct 'URLPattern': Invalid second argument baseURL provided with a URLPatternInit input");
    var pi = processInit(init, 'pattern', null);
    COMPONENTS.forEach(function (c) { if (!has(pi, c)) pi[c] = '*'; });
    if (isSpecial(pi.protocol) && String(SPECIAL[pi.protocol]) === pi.port) pi.port = '';
    var s = {};
    s.protocol = compileComponent(pi.protocol, canonProtocol, DEFAULT_OPTS);
    s.username = compileComponent(pi.username, canonUsername, DEFAULT_OPTS);
    s.password = compileComponent(pi.password, canonPassword, DEFAULT_OPTS);
    s.hostname = hostnameIsIPv6(pi.hostname) ? compileComponent(pi.hostname, canonIPv6, HOST_OPTS) : compileComponent(pi.hostname, canonHostname, HOST_OPTS);
    s.port = compileComponent(pi.port, function (v) { return canonPort(v); }, DEFAULT_OPTS);
    var co = { delimiter: '', prefix: '', ignoreCase: opts.ignoreCase };
    if (protocolMatchesSpecial(s.protocol)) s.pathname = compileComponent(pi.pathname, canonPathname, { delimiter: '/', prefix: '/', ignoreCase: opts.ignoreCase });
    else s.pathname = compileComponent(pi.pathname, canonOpaquePathname, co);
    s.search = compileComponent(pi.search, canonSearch, co);
    s.hash = compileComponent(pi.hash, canonHash, co);
    STATE.set(this, s);
}
function match(self, input, baseURL, hasBase) {
    var s = st(self);
    var v = { protocol: '', username: '', password: '', hostname: '', port: '', pathname: '', search: '', hash: '' };
    var inputs = [input];
    var stringInput = typeof input === 'string' || (input !== undefined && input !== null && typeof input !== 'object' && typeof input !== 'function');
    if (!stringInput) {
        var init = convertInit(input);
        if (hasBase) throw TE("Failed to execute: Invalid second argument baseURL provided with a URLPatternInit input");
        inputs = [input];
        var applied;
        try { applied = processInit(init, 'url', v); } catch (e) { return null; }
        COMPONENTS.forEach(function (c) { if (has(applied, c)) v[c] = applied[c]; });
    } else {
        input = String(input).toWellFormed();
        inputs = [input];
        var base = null;
        if (hasBase) {
            baseURL = String(baseURL).toWellFormed();
            try { base = new URLc(baseURL); } catch (e) { return null; }
            inputs.push(baseURL);
        }
        var url;
        try { url = base ? new URLc(input, base) : new URLc(input); } catch (e) { return null; }
        v.protocol = url.protocol.slice(0, -1);
        v.username = url.username;
        v.password = url.password;
        v.hostname = url.hostname;
        v.port = url.port;
        v.pathname = url.pathname;
        v.search = url.search.slice(1);
        v.hash = url.hash.slice(1);
    }
    var execs = {};
    for (var i = 0; i < COMPONENTS.length; i++) {
        var c = COMPONENTS[i];
        s[c].regexp.lastIndex = 0;
        var r = s[c].regexp.exec(v[c]);
        if (!r) return null;
        execs[c] = r;
    }
    var result = { inputs: inputs };
    COMPONENTS.forEach(function (c) {
        var groups = {}, r = execs[c];
        for (var k = 1; k < r.length && k <= s[c].names.length; k++) groups[s[c].names[k - 1]] = r[k];
        result[c] = { input: v[c], groups: groups };
    });
    return result;
}
var proto = URLPattern.prototype;
COMPONENTS.forEach(function (c) {
    var g = { get: function () { return st(this)[c].patternString; } };
    Object.defineProperty(g.get, 'name', { value: 'get ' + c });
    Object.defineProperty(proto, c, { get: g.get, enumerable: true, configurable: true });
});
Object.defineProperty(proto, 'hasRegExpGroups', { enumerable: true, configurable: true, get: Object.defineProperty(function () {
    var s = st(this);
    return COMPONENTS.some(function (c) { return s[c].hasRegExpGroups; });
}, 'name', { value: 'get hasRegExpGroups' }) });
function defMethod(o, name, len, f) {
    Object.defineProperty(f, 'name', { value: name });
    Object.defineProperty(f, 'length', { value: len });
    Object.defineProperty(o, name, { value: f, writable: true, enumerable: true, configurable: true });
}
defMethod(proto, 'test', 0, function (input, baseURL) {
    st(this);
    if (input === undefined) input = {};
    return match(this, input, baseURL, arguments.length >= 2 && baseURL !== undefined) !== null;
});
defMethod(proto, 'exec', 0, function (input, baseURL) {
    st(this);
    if (input === undefined) input = {};
    return match(this, input, baseURL, arguments.length >= 2 && baseURL !== undefined);
});

/* ---- (tentative) compareComponent and generate ---- */
function comparePartLists(a, b) {
    var TYPE_RANK = { 'fixed-text': 3, 'regexp': 2, 'segment-wildcard': 1, 'full-wildcard': 0 };
    var MOD_RANK = { 'none': 3, 'one-or-more': 2, 'optional': 1, 'zero-or-more': 0 };
    var cmpStr = function (x, y) { return x < y ? -1 : x > y ? 1 : 0; };
    var full = { type: 'full-wildcard', value: '', modifier: 'none', name: '', prefix: '', suffix: '' };
    var empty = { type: 'fixed-text', value: '', modifier: 'none', name: '', prefix: '', suffix: '' };
    var n = Math.max(a.length, b.length);
    for (var i = 0; i < n; i++) {
        var pa = i < a.length ? a[i] : (a.length && a[a.length - 1].type === 'full-wildcard' ? full : empty);
        var pb = i < b.length ? b[i] : (b.length && b[b.length - 1].type === 'full-wildcard' ? full : empty);
        var d = TYPE_RANK[pa.type] - TYPE_RANK[pb.type];
        if (d) return d > 0 ? 1 : -1;
        d = MOD_RANK[pa.modifier] - MOD_RANK[pb.modifier];
        if (d) return d > 0 ? 1 : -1;
        d = cmpStr(pa.prefix, pb.prefix) || cmpStr(pa.value, pb.value) || cmpStr(pa.suffix, pb.suffix);
        if (d) return d;
    }
    return 0;
}
Object.defineProperty(URLPattern, 'compareComponent', { writable: true, enumerable: true, configurable: true, value: function compareComponent(component, left, right) {
    component = String(component);
    if (COMPONENTS.indexOf(component) < 0) throw TE("Failed to execute 'compareComponent': invalid component");
    return comparePartLists(st(left)[component].parts, st(right)[component].parts);
} });
defMethod(proto, 'generate', 2, function (component, groups) {
    var s = st(this)[String(component)];
    if (!s) throw TE("Failed to execute 'generate': invalid component");
    var out = '';
    s.parts.forEach(function (p) {
        if (p.type === 'fixed-text') {
            if (p.modifier !== 'none') throw TE("Failed to execute 'generate': unsupported pattern");
            out += p.value;
            return;
        }
        if (p.modifier !== 'none' || p.type === 'regexp') throw TE("Failed to execute 'generate': unsupported pattern");
        var v = groups && groups[p.name];
        if (v === undefined) throw TE("Failed to execute 'generate': missing group '" + p.name + "'");
        v = String(v);
        if (p.type === 'segment-wildcard' && (component === 'pathname' ? v.indexOf('/') >= 0 : component === 'hostname' ? v.indexOf('.') >= 0 : false))
            throw TE("Failed to execute 'generate': invalid group value");
        /* (the value as the component has it: percent-encoded, a hostname's punycode) */
        v = s.encode(v);
        out += p.prefix + v + p.suffix;
    });
    return out;
});

Object.defineProperty(URLPattern, 'name', { value: 'URLPattern' });
Object.defineProperty(URLPattern, 'length', { value: 0 });
Object.defineProperty(URLPattern, 'prototype', { writable: false, enumerable: false, configurable: false });
Object.defineProperty(proto, Symbol.toStringTag, { value: 'URLPattern', configurable: true });
Object.defineProperty(global, 'URLPattern', { value: URLPattern, writable: true, enumerable: false, configurable: true });
})
