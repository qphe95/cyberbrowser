// node gen_js_inc.js in.js [more.js ...] out.inc : the same output as tools/gen_js_inc.py
// (a JS source file as a C string literal for #include), where there is no
// Python.  Several inputs are concatenated (browser/temporal/*.js ->
// temporal_js.inc); the last argument is always the output, and it must end
// in .inc (so a forgotten output name can't overwrite a source).
const fs = require('fs');
const args = process.argv.slice(2);
if (args.length < 2 || !args[args.length - 1].endsWith('.inc')) { console.error('usage: gen_js_inc.js in.js [more.js ...] out.inc'); process.exit(1); }
const ins = args.slice(0, -1), out = args[args.length - 1], inp = ins[0];
const src = ins.map(f => fs.readFileSync(f, 'utf8')).join('').replace(/\r\n?/g, '\n');
const lines = ['/* Generated from ' + inp.split(/[\\/]/).pop() + ' by tools/gen_js_inc.py - do not edit. */'];
const hex = n => '\\u' + n.toString(16).padStart(4, '0');
for (const line of src.split('\n')) {
    let esc = line.replace(/\\/g, '\\\\').replace(/"/g, '\\"');
    /* (Python escapes each UTF-16 unit of a non-ASCII character) */
    let s = '';
    for (let i = 0; i < esc.length; i++) {
        const u = esc.charCodeAt(i);
        s += u < 128 ? esc[i] : hex(u);
    }
    lines.push('"' + s + '\\n"');
}
fs.writeFileSync(out, lines.join('\n') + '\n');
