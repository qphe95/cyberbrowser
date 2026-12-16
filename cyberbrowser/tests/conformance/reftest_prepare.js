// Makes the browsers of a REFTEST=1 run (wpt_test.sh) ready: each of n
// takes every n-th page of pages.txt, from <build>/shard-N (kept from run to
// run: its copy of the browser's programs is made again only when the
// build's is newer; not hard links, whose one set of permissions the
// sandboxes of all the shards would share), with its own browser_data and
// logs, and its UI script (script-N.txt) and pages (pages-N.txt).
// With a port (testharness pages, wpt_server.js on PORTS=n ports): shard N's
// pages from port + N, each waited for until its answer (or its time and
// 5 s more), and /end on that port at the end.
//
//   node reftest_prepare.js <build dir> <results dir> <results dir, Windows form> <n> [port]
const fs = require('fs'), path = require('path');
const [build, out, W, nArg, portArg] = process.argv.slice(2);
const n = +nArg, js = !!portArg;
const lines = fs.readFileSync(path.join(out, 'pages.txt'), 'utf8').split('\n').filter(Boolean);
/* (the browser is one cyberbrowser.exe since 2026-12-05, its roles as children of itself; older builds' cb_*.exe too) */
const exes = fs.readdirSync(build).filter(f => (f === 'cyberbrowser.exe' || /^cb_.*\.exe$/.test(f)) && !/^cb_(harness|webgpu_fuzz)\.exe$/.test(f));
/* Shard of each page: every n-th, or with times from an earlier run (testharness
 * pages), the longest first to the shard with the least so far: a run lasts as
 * long as its slowest shard. */
let times = null;
if (js) {
    try { times = JSON.parse(fs.readFileSync(path.join(path.dirname(path.resolve(out)), '.wpt-page-ms.json'), 'utf8')); }
    catch (e) { /* (none yet) */ }
}
const shardOf = new Map();
if (times) {
    const load = new Array(n).fill(0);
    const est = l => { const id = l.split(' ')[1].replace(/^http:\/\/[^/]+\//, ''); return (times[id] || 0) + 25; };
    lines.map(l => [l, est(l)]).sort((a, b) => b[1] - a[1]).forEach(([l, t]) => {
        let best = 0;
        for (let i = 1; i < n; i++) if (load[i] < load[best]) best = i;
        load[best] += t;
        shardOf.set(l, best);
    });
} else {
    lines.forEach((l, j) => shardOf.set(l, (j + 1) % n));
}
for (let i = 0; i < n; i++) {
    const mine = lines.filter(l => shardOf.get(l) === i);
    if (!mine.length) continue;
    const d = path.join(build, `shard-${i}`);
    fs.mkdirSync(d, { recursive: true });
    for (const e of exes) {
        const from = path.join(build, e), to = path.join(d, e), st = fs.statSync(from);
        let have = null;
        try { have = fs.statSync(to); } catch (x) { /* not there yet */ }
        if (!have || st.mtimeMs > have.mtimeMs) {
            fs.copyFileSync(from, to);
            fs.utimesSync(to, st.atime, st.mtime);
        }
    }
    /* (the web-GPU process's libraries, webgpu next to the executables: WebGL needs them, ANGLE) */
    const wg = path.join(build, 'webgpu');
    if (fs.existsSync(wg)) {
        fs.mkdirSync(path.join(d, 'webgpu'), { recursive: true });
        for (const f of fs.readdirSync(wg)) {
            const from = path.join(wg, f), to = path.join(d, 'webgpu', f), st = fs.statSync(from);
            let have = null;
            try { have = fs.statSync(to); } catch (x) { }
            if (!have || st.mtimeMs > have.mtimeMs) fs.copyFileSync(from, to);
        }
    }
    fs.rmSync(path.join(d, 'browser_data'), { recursive: true, force: true });
    fs.rmSync(path.join(d, 'logs'), { recursive: true, force: true });
    fs.mkdirSync(path.join(d, 'logs'));
    /* (TH_VIEWPORT=1: testharness pages in WPT's 800x600 viewport too) */
    let script = js && !process.env.TH_VIEWPORT ? 'open about:blank\n' : 'open about:blank\nviewport 800 600\n';
    const origin = js ? `http://127.0.0.1:${+portArg + i}` : null;
    for (const l of mine) {
        const [k, url, ms, shot] = l.split(' ');
        /* (the page's clock is virtual, so a real wait this long means it is stuck, not slow) */
        /* (WPT_REAL: from wpt serve, https for .https. pages and service worker ones) */
        /* (.h2. pages from its HTTP/2 server, as wptrunner has them) */
        const real = process.env.WPT_REAL ? (/\.h2\./.test(url) ? 'https://web-platform.test:9000' : /\.https\.|\.serviceworker\./.test(url) ? 'https://web-platform.test:8443' : 'http://web-platform.test:8000') : null;
        if (js) script += `go ${url.replace(/^http:\/\/[^/]+/, real || origin)}\nwaitfile ${W}/step-${k}.flag ${+ms > 20000 ? 70000 : 8000}\n`;
        else script += `go ${url}\nwaitfile ${W}/step-${k}.flag ${ms}\nshotc ${shot}\n`;
    }
    if (js) script += `go ${origin}/end\nwaitfile ${W}/end-${+portArg + i}.flag 2000\n`;
    fs.writeFileSync(path.join(out, `script-${i}.txt`), script + 'quit\n');
    fs.writeFileSync(path.join(out, `pages-${i}.txt`), mine.join('\n') + '\n');
}
