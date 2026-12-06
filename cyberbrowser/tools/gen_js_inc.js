// node gen_js_inc.js [--keep] in.js [more.js ...] out.inc : a JS source file as a C
// string literal for #include.  Several inputs are concatenated
// (browser/temporal/*.js -> temporal_js.inc); the last argument is always the
// output, and it must end in .inc (so a forgotten output name can't overwrite
// a source).
//
// The script goes into the executable without its comments and its
// indentation (a quarter of its bytes): each comment and run of spaces in the
// code is dropped or made one space, every line kept (an error's line number
// is the source's), strings, template literals and regular expressions as
// they are.  --keep: the source as it is.
const fs = require('fs');
let args = process.argv.slice(2);
const keep = args[0] === '--keep';
if (keep) args = args.slice(1);
if (args.length < 2 || !args[args.length - 1].endsWith('.inc')) { console.error('usage: gen_js_inc.js [--keep] in.js [more.js ...] out.inc'); process.exit(1); }
const ins = args.slice(0, -1), out = args[args.length - 1], inp = ins[0];
let src = ins.map(f => fs.readFileSync(f, 'utf8')).join('').replace(/\r\n?/g, '\n');

// After these a / starts a regular expression; after anything else (a name, a
// number, ) or ]) it divides.
const RE_AFTER_WORD = new Set(['return', 'typeof', 'instanceof', 'in', 'new', 'delete', 'void', 'throw',
                               'case', 'do', 'else', 'yield', 'await']);
function minify(s) {
    let o = '';
    let i = 0;
    const n = s.length;
    let space = false;       // (whitespace or a comment since the last code character: one space when code follows)
    let last = '';           // (the last significant token's last character, or a word)
    const tpl = [];          // (open template literals' ${ brace depths)
    let depth = 0;           // (braces open in the current ${ ... })
    const isId = c => /[A-Za-z0-9_$\u0080-￿]/.test(c);
    const put = t => { if (space && o.length && o[o.length - 1] !== '\n') o += ' '; space = false; o += t; };
    const fail = why => { throw new Error(why + ' at ' + s.slice(0, i).split('\n').length); };
    // copy a template literal's text from i (just past ` or }), up to its end or a ${
    const template = () => {
        while (i < n) {
            const c = s[i];
            if (c === '\\') { o += s.substr(i, 2); i += 2; continue; }
            if (c === '`') { o += c; i++; last = '`'; return; }
            if (c === '$' && s[i + 1] === '{') { o += '${'; i += 2; tpl.push(depth); depth = 0; last = '{'; return; }
            o += c; i++;
        }
        fail('unterminated template');
    };
    while (i < n) {
        const c = s[i];
        if (c === '\n') { o += '\n'; space = false; i++; continue; }
        if (c === ' ' || c === '\t' || c === '\f' || c === '\v' || c === '﻿' || c === ' ') { space = true; i++; continue; }
        if (c === '/' && s[i + 1] === '/') { while (i < n && s[i] !== '\n') i++; continue; }
        if (c === '/' && s[i + 1] === '*') {
            const e = s.indexOf('*/', i + 2);
            if (e < 0) fail('unterminated comment');
            const lines = s.slice(i, e).split('\n').length - 1;
            if (lines) { o += '\n'.repeat(lines); space = false; } else space = true;
            i = e + 2;
            continue;
        }
        if (c === '"' || c === "'") {
            let j = i + 1;
            while (j < n && s[j] !== c) { if (s[j] === '\\') j++; else if (s[j] === '\n') fail('newline in string'); j++; }
            if (j >= n) fail('unterminated string');
            put(s.slice(i, j + 1));
            i = j + 1; last = c;
            continue;
        }
        if (c === '`') { put('`'); i++; template(); continue; }
        if (c === '/') {
            const re = last === '' || RE_AFTER_WORD.has(last) || (last.length === 1 && !isId(last) && last !== ')' && last !== ']' && last !== '"' && last !== "'" && last !== '`');
            if (re) {
                let j = i + 1, cls = false;
                while (j < n) {
                    const d = s[j];
                    if (d === '\n') fail('newline in regular expression');
                    if (d === '\\') { j += 2; continue; }
                    if (d === '[') cls = true;
                    else if (d === ']') cls = false;
                    else if (d === '/' && !cls) break;
                    j++;
                }
                j++;
                while (j < n && isId(s[j])) j++;   // (its flags)
                put(s.slice(i, j));
                i = j; last = 'a';                // (a value: a / after it divides)
                continue;
            }
        }
        if (isId(c)) {
            let j = i;
            while (j < n && isId(s[j])) j++;
            // (a number's exponent sign, 1e+5: part of it)
            while (j < n && /[0-9.]/.test(c) && (s[j] === '+' || s[j] === '-') && /[eE]/.test(s[j - 1])) { j++; while (j < n && isId(s[j])) j++; }
            const w = s.slice(i, j);
            put(w);
            i = j; last = w;
            continue;
        }
        if (c === '{') depth++;
        if (c === '}') {
            if (depth === 0 && tpl.length) { o += '}'; i++; depth = tpl.pop(); space = false; template(); continue; }
            depth--;
        }
        put(c);
        i++;
        last = c;
    }
    if (tpl.length) fail('unclosed template');
    return o;
}

if (!keep) {
    const m = minify(src);
    if (m.split('\n').length !== src.split('\n').length) throw new Error('line count changed');
    // (it must still parse, as the source does)
    const vm = require('vm');
    let srcOk = true;
    try { new vm.Script(src); } catch (e) { srcOk = false; }
    if (srcOk) new vm.Script(m, { filename: inp + ' (minified)' });
    src = m;
}
const lines = ['/* Generated from ' + inp.split(/[\\/]/).pop() + ' by tools/gen_js_inc.js - do not edit. */'];
const hex = n => '\\u' + n.toString(16).padStart(4, '0');
for (const line of src.split('\n')) {
    let esc = line.replace(/\\/g, '\\\\').replace(/"/g, '\\"');
    /* (each UTF-16 unit of a non-ASCII character escaped) */
    let s = '';
    for (let i = 0; i < esc.length; i++) {
        const u = esc.charCodeAt(i);
        s += u < 128 ? esc[i] : hex(u);
    }
    lines.push('"' + s + '\\n"');
}
fs.writeFileSync(out, lines.join('\n') + '\n');
