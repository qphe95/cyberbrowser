// wpt_compare.sh's comparisons of results.json files.
//
//   node wpt_compare_diff.js pages <base.json> <new.json>
//       the pages whose pass count, total or status differ, one a line
//   node wpt_compare_diff.js paths <differ file>
//       those pages as wpt_test.sh takes them (a .any/.window.html page by
//       its .js, a page's variants (?query) by its file), one a line
//   node wpt_compare_diff.js report <kind> <base.json> <new.json> <again-base.json> <again-new.json>
//       what still differs when both builds ran those pages again
const fs = require('fs');
const [cmd, ...a] = process.argv.slice(2);
const load = f => { try { return JSON.parse(fs.readFileSync(f, 'utf8')); } catch (e) { return {}; } };
const z = { pass: 0, fail: 0, status: '-' };
const tot = x => (x.pass || 0) + (x.fail || 0);
const same = (x, y) => (x.pass || 0) === (y.pass || 0) && tot(x) === tot(y) && x.status === y.status;

if (cmd === 'pages') {
    const B = load(a[0]), N = load(a[1]);
    for (const k of new Set([...Object.keys(B), ...Object.keys(N)]))
        if (!same(B[k] || z, N[k] || z)) console.log(k);
} else if (cmd === 'paths') {
    const seen = new Set();
    for (const k of fs.readFileSync(a[0], 'utf8').split('\n').filter(Boolean)) {
        const p = k.split('?')[0].replace(/\.(any|window|worker)\.html$/, '.$1.js');
        if (!seen.has(p)) { seen.add(p); console.log(p); }
    }
} else if (cmd === 'report') {
    const [kind, b, n, ab, an] = a;
    const B = load(b), N = load(n), AB = load(ab), AN = load(an);
    const fmt = x => `${x.pass || 0}/${tot(x)} ${x.status}`;
    const lost = [], won = [], noise = [];
    for (const k of Object.keys(AN).concat(Object.keys(AB).filter(k => !AN[k]))) {
        if (lost.concat(won, noise).some(r => r[0] === k)) continue;
        const ab_ = AB[k] || z, an_ = AN[k] || z;
        const d = (an_.pass || 0) - (ab_.pass || 0);
        const row = [k, `baseline ${fmt(B[k] || z)} then ${fmt(ab_)}; new ${fmt(N[k] || z)} then ${fmt(an_)}`];
        if (same(ab_, an_)) noise.push(row);
        else if (d < 0 || (d === 0 && ab_.status === 'OK' && an_.status !== 'OK')) lost.push(row);
        else won.push(row);
    }
    const passOf = R => Object.values(R).reduce((s, x) => s + (x.pass || 0), 0);
    const totOf = R => Object.values(R).reduce((s, x) => s + tot(x), 0);
    console.log(`== ${kind}: baseline ${passOf(B)}/${totOf(B)}, new ${passOf(N)}/${totOf(N)} subtests`);
    console.log(`worse on both runs (${lost.length}):`);
    for (const [k, s] of lost) {
        console.log(`  - ${k}: ${s}`);
        const bf = new Set((AB[k] || {}).fails || []);
        for (const f of ((AN[k] || {}).fails || []).filter(f => !bf.has(f)).slice(0, 3)) console.log('      ' + String(f).replace(/\s+/g, ' ').slice(0, 200));
    }
    console.log(`better (${won.length}):`);
    for (const [k, s] of won) console.log(`  + ${k}: ${s}`);
    console.log(`the same when run again (${noise.length}: one run's noise)`);
}
