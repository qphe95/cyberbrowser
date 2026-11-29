#!/usr/bin/env node
// node tests/t262/run.js [--exe cb_t262.exe] [--root test262] [--out results.txt] [--jobs N] [prefix...]
// Runs test262 (test/ without staging/ and fixtures; or only the paths under the
// given prefixes) over N cb_t262 processes, 400 tests per process.  A process that
// dies is restarted after the test it was on (that test: FAIL crash).  Writes one
// PASS/FAIL line per test to --out and prints the pass rate, overall and by directory.
'use strict';
const fs = require('fs'), path = require('path'), os = require('os');
const { spawn } = require('child_process');
const args = process.argv.slice(2);
function opt(k, d) { const i = args.indexOf(k); if (i < 0) return d; const v = args[i + 1]; args.splice(i, 2); return v; }
const exe = opt('--exe', path.join(__dirname, '../../build-layout/cb_t262.exe'));
const root = opt('--root', 'C:/Users/qingping/cb_conformance/test262');
const outPath = opt('--out', 'C:/Users/qingping/cb_conformance/t262-results.txt');
const jobs = +opt('--jobs', Math.max(1, os.cpus().length - 2));
const listFile = opt('--list', null);   /* (only the tests this file names) */
const prefixes = args.length ? args : [''];
const testDir = path.join(root, 'test');

function walk(dir, rel, out) {
    for (const e of fs.readdirSync(dir, { withFileTypes: true })) {
        const r = rel ? rel + '/' + e.name : e.name;
        if (e.isDirectory()) { if (r === 'staging' || r === 'harness' && false) continue; walk(path.join(dir, e.name), r, out); }
        else if (e.name.endsWith('.js') && !e.name.includes('_FIXTURE')) out.push(r);
    }
}
let all = [];
walk(testDir, '', all);
all = all.filter(t => prefixes.some(p => t.startsWith(p))).sort();
if (listFile) { const want = new Set(fs.readFileSync(listFile, 'utf8').split(/\r?\n/).filter(Boolean)); all = all.filter(t => want.has(t)); }
const CHUNK = 150;   /* (each process grows ~5 MB a test: smaller chunks keep runs fast) */
const queue = [];
for (let i = 0; i < all.length; i += CHUNK) queue.push(all.slice(i, i + CHUNK));
const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 't262-'));
const results = new Map();
let seq = 0, running = 0, t0 = Date.now();

function runChunk(list) {
    return new Promise(resolve => {
        const id = seq++;
        const lf = path.join(tmp, 'l' + id + '.txt'), of = path.join(tmp, 'o' + id + '.txt');
        fs.writeFileSync(lf, list.join('\n') + '\n');
        const nul = fs.openSync(process.platform === 'win32' ? 'NUL' : '/dev/null', 'w');
        const p = spawn(exe, [root, lf, of], { stdio: ['ignore', nul, nul], windowsHide: true });
        fs.closeSync(nul);
        const kill = setTimeout(() => p.kill(), Math.max(120000, list.length * 30000 / 10));
        p.on('exit', () => {
            clearTimeout(kill);
            let lines = [];
            try { lines = fs.readFileSync(of, 'utf8').split('\n').filter(Boolean); } catch (e) { }
            const done = new Set();
            for (const l of lines) {
                const m = /^(PASS|FAIL) ([^\s:]+)/.exec(l);
                if (m) { results.set(m[2], l); done.add(m[2]); }
            }
            const rest = list.filter(t => !done.has(t));
            if (rest.length) {
                results.set(rest[0], 'FAIL ' + rest[0] + ': crash');
                if (rest.length > 1) queue.unshift(rest.slice(1));
            }
            try { fs.unlinkSync(lf); fs.unlinkSync(of); } catch (e) { }
            resolve();
        });
    });
}
async function worker() {
    while (queue.length) {
        await runChunk(queue.shift());
        if (process.stdout.isTTY) process.stdout.write('\r' + results.size + '/' + all.length);
    }
}
(async () => {
    await Promise.all(Array.from({ length: jobs }, worker));
    const lines = all.map(t => results.get(t) || 'FAIL ' + t + ': not run');
    fs.writeFileSync(outPath, lines.join('\n') + '\n');
    const by = {};
    let pass = 0;
    for (const l of lines) {
        const ok = l.startsWith('PASS');
        if (ok) pass++;
        const t = l.split(' ')[1], d = t.split('/').slice(0, 2).join('/');
        by[d] = by[d] || [0, 0];
        by[d][0] += ok; by[d][1]++;
    }
    console.log('\n' + pass + '/' + lines.length + ' pass (' + (100 * pass / lines.length).toFixed(3) + '%) in ' + ((Date.now() - t0) / 60000).toFixed(1) + ' min');
    const rows = Object.entries(by).map(([d, [p, n]]) => [d, p, n, n - p]).sort((a, b) => b[3] - a[3]);
    for (const [d, p, n, f] of rows.slice(0, 40)) console.log(String(f).padStart(6) + ' fail  ' + (100 * p / n).toFixed(1).padStart(5) + '%  ' + d);
    fs.rmSync(tmp, { recursive: true, force: true });
})();
