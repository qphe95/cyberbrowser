// node --expose-internals check_js_min.js in.js [more.js ...] : gen_js_inc.js's
// minifying checked against a real tokenizer (acorn, the one node carries):
// the minified script must be the source's tokens, every one with the same
// text (strings, template literals, regular expressions, numbers), on the
// same line.  Exits 1, naming the first difference, when it is not.
const fs = require('fs');
const acorn = require('internal/deps/acorn/acorn/dist/acorn');
const ins = process.argv.slice(2);
const src = ins.map(f => fs.readFileSync(f, 'utf8')).join('').replace(/\r\n?/g, '\n');
// (the generator's minify, without writing anything)
const os = require('os'), path = require('path'), cp = require('child_process');
const tmp = path.join(os.tmpdir(), 'check_js_min_' + process.pid + '.inc');
cp.execFileSync(process.execPath, [path.join(__dirname, 'gen_js_inc.js'), ...ins, tmp]);
const inc = fs.readFileSync(tmp, 'utf8').split('\n').slice(1).filter(l => l.length);
fs.unlinkSync(tmp);
// (the .inc's C strings back to the text)
const min = inc.map(l => JSON.parse(l.replace(/[\u0000-\u001f]/g, c => '\\u' + c.charCodeAt(0).toString(16).padStart(4, '0')))
                       .replace(/\n$/, '')).join('\n');
const opts = { ecmaVersion: 'latest', allowReturnOutsideFunction: true, allowAwaitOutsideFunction: true, allowHashBang: true, locations: true };
const toks = s => [...acorn.tokenizer(s, opts)];
const a = toks(src), b = toks(min);
for (let k = 0; k < Math.max(a.length, b.length); k++) {
    const x = a[k], y = b[k];
    const tx = x && src.slice(x.start, x.end), ty = y && min.slice(y.start, y.end);
    if (!x || !y || tx !== ty || x.type.label !== y.type.label || x.loc.start.line !== y.loc.start.line) {
        console.error(ins[0] + ': token ' + k + ' differs: ' + JSON.stringify(tx) + ' (line ' + (x && x.loc.start.line) + ') vs ' +
                      JSON.stringify(ty) + ' (line ' + (y && y.loc.start.line) + ')');
        process.exit(1);
    }
}
console.log(ins[0] + ': ' + a.length + ' tokens the same, ' + src.length + ' -> ' + min.length + ' bytes');
