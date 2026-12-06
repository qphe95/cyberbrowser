// gen_html_inc.js IN.html OUT.inc NAME: the file as a C string constant (static const char NAME[]),
// for the built-in UI page (src/proc/ui_page.html -> ui_page_html.inc, included by tab_main.c).
// The build does not run it: run it after editing the page.
const fs = require('fs');
const [inp, out, name] = process.argv.slice(2);
if (!inp || !out || !name) { console.error('usage: node gen_html_inc.js IN.html OUT.inc NAME'); process.exit(1); }
const src = fs.readFileSync(inp, 'utf8').replace(/\r\n/g, '\n');
const BS = String.fromCharCode(92), NL = String.fromCharCode(10);
const bytes = Buffer.from(src, 'utf8');
let line = '', lines = [];
for (const b of bytes) {
  let c;
  if (b === 34) c = BS + '"';
  else if (b === 92) c = BS + BS;
  else if (b === 10) c = BS + 'n';
  else if (b === 63) c = BS + '?';             // (no trigraphs)
  else if (b < 32 || b > 126) c = BS + b.toString(8).padStart(3, '0');
  else c = String.fromCharCode(b);
  line += c;
  if (b === 10 || line.length > 110) { lines.push('    "' + line + '"'); line = ''; }
}
if (line) lines.push('    "' + line + '"');
const text = '/* Generated from ' + require('path').basename(inp) + ' by tools/gen_html_inc.js: edit that, then run it. */' + NL +
  'static const char ' + name + '[] =' + NL + lines.join(NL) + ';' + NL;
fs.writeFileSync(out, text);
console.log(out + ': ' + bytes.length + ' bytes');
