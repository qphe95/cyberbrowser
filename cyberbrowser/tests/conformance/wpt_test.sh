#!/bin/bash
# web-platform-tests' testharness.js tests in the browser.  WPT isn't in the
# tree: a shallow, sparse clone of the parts to run will do, e.g.
#   git clone --depth 1 --filter=blob:none --sparse https://github.com/web-platform-tests/wpt.git <wpt>
#   git -C <wpt> sparse-checkout set css dom resources common fonts images
#
#   tests/conformance/wpt_test.sh <build dir> <wpt> <results dir> <dir or file under wpt>...
#
# PORT (default 38527) is the server's; WPT_TIMEOUT_MULT scales testharness's
# time limits (0.3: a test that hangs gives up after 3 s, not 10); SHARDS
# (default: one per two CPUs) browsers run at once, testharness pages too
# (each browser from its own port, PORT + its number; SHARDS=1: one browser,
# one page after another).  A run picks up where results.json in
# <results dir> left off; it prints and writes summary.txt at the end, and
# node tests/conformance/failures.js <results dir> lists what failed.
build=$(cd "$1" && pwd)
wpt=$(cd "$2" && pwd)
out=$3
shift 3
P=${PORT:-38527}
dir=$(cd "$(dirname "$0")" && pwd)
# A page of the site a tab is on loads in its process (CYBER_TAB_REUSE=0:
# a process each, as the browser's default).
export CYBER_TAB_REUSE=${CYBER_TAB_REUSE-1}
# (but a new process after so many pages: what each leaves grows a process to GBs, and then realms fail to be made)
export CYBER_TAB_REUSE_MAX=${CYBER_TAB_REUSE_MAX-100}
export CYBER_TAB_FRESH=${CYBER_TAB_FRESH-popover-invoking-attribute,pixel-length-attributes}
# (no running commentary in the tab logs: thousands of lines a page otherwise)
export CYBER_QUIET=${CYBER_QUIET-1}
# (a heavy page's script isn't cut off for what the other browsers are doing)
export CYBER_SCRIPT_LIMIT_S=${CYBER_SCRIPT_LIMIT_S-60}   # (a long test making hundreds of iframes needs most of a minute)
# (the fonts a WPT runner installs: Ahem and the CSSTest ones)
export CYBER_FONT_DIRS="${CYBER_FONT_DIRS-$(cygpath -w "$wpt/fonts/Ahem.ttf" 2>/dev/null || echo "$wpt/fonts/Ahem.ttf");$(cygpath -w "$wpt/fonts/CSSTest" 2>/dev/null || echo "$wpt/fonts/CSSTest")}"
# (a page only waiting for a timer doesn't wait: it and its clock skip ahead)
[ -z "$REFTEST" ] && export CYBER_VIRTUAL_TIME=${CYBER_VIRTUAL_TIME-1}
# (a resource holding up script gives way: render-blocking tests hold one until script says)
export CYBER_SYNC_NET_LIMIT_MS=${CYBER_SYNC_NET_LIMIT_MS-2000}
# (window.open with a URL: a browser would block it without a user gesture)
export CYBER_ALLOW_POPUPS=1
[ "$CYBER_TAB_REUSE" = 0 ] && unset CYBER_TAB_REUSE
mkdir -p "$out"
out=$(cd "$out" && pwd)
# WPT_REAL=<dir>: testharness pages from `wpt serve` (Python handlers, web-platform.test subdomains, https): the browser
# maps web-platform.test to 127.0.0.1 and trusts WPT's test CA; wpt serve, started here if it isn't running, takes
# testharnessreport.js and testdriver-vendor.js from <dir> (wpt_server.js writes them).
if [ -n "$WPT_REAL" ]; then
    mkdir -p "$WPT_REAL"
    export WPT_REAL=$(cd "$WPT_REAL" && pwd)
    export CYBER_HOST_MAP=web-platform.test,not-web-platform.test
    export CYBER_EXTRA_CA=$(cygpath -m "$wpt/tools/certs/cacert.pem" 2>/dev/null || echo "$wpt/tools/certs/cacert.pem")
    RW=$(cygpath -m "$WPT_REAL" 2>/dev/null || echo "$WPT_REAL")
    # (a file alias names the directory the file is in)
    printf '/resources/testharnessreport.js, %s\n/resources/testdriver-vendor.js, %s\n' "$RW" "$RW" > "$WPT_REAL/aliases.txt"
    # (bound to 127.0.0.1 by address: the names resolve only in the browser, CYBER_HOST_MAP; no probe of them)
    printf '{"server_host": "127.0.0.1", "check_subdomains": false}\n' > "$WPT_REAL/config.json"
    if ! curl -s -o /dev/null --max-time 2 http://127.0.0.1:8000/; then
        (cd "$wpt" && nohup py -3 wpt serve --config "$RW/config.json" --alias_file "$RW/aliases.txt" > "$WPT_REAL/serve.log" 2>&1 &)
        for i in $(seq 120); do curl -s -o /dev/null --max-time 1 http://127.0.0.1:8000/ && break; sleep 0.5; done
    fi
fi
rm -f "$out"/step-*.flag "$out"/end-*.flag "$out"/pages.txt
# Old runs beside this one go, past the newest WPT_KEEP_RUNS (default 20; 0
# keeps all): a full reftest run is ~0.7 GB.  Only folders a run made (with
# its server.log), and the <name>.log beside each; in the background.
keep=${WPT_KEEP_RUNS:-20}
[ "$keep" -gt 0 ] && node -e '
    const fs = require("fs"), path = require("path"), [out, keep] = process.argv.slice(1);
    const parent = path.dirname(out), self = path.basename(out);
    const runs = [];
    for (const e of fs.readdirSync(parent, { withFileTypes: true })) {
        if (!e.isDirectory() || e.name === self) continue;
        const log = path.join(parent, e.name, "server.log");
        try { runs.push({ name: e.name, t: fs.statSync(log).mtimeMs }); } catch (x) { /* (not a run) */ }
    }
    runs.sort((a, b) => b.t - a.t);
    for (const r of runs.slice(+keep - 1)) {   // (this run is one of the kept)
        try { fs.rmSync(path.join(parent, r.name), { recursive: true, force: true, maxRetries: 2 }); } catch (x) { /* (a file held open: next time) */ }
        fs.rmSync(path.join(parent, r.name + ".log"), { force: true });
    }' "$out" "$keep" > /dev/null 2>&1 &

# (each phase's time, printed at the end)
t0=$EPOCHREALTIME; times=
mark() { local now=$EPOCHREALTIME; times="$times $1 $(( (${now/./} - ${t0/./}) / 1000 )) ms,"; t0=$now; }
n=${SHARDS:-$(( $(nproc) / 2 > 0 ? $(nproc) / 2 : 1 ))}
# (testharness pages: a port per browser)
ports=1
[ -z "$REFTEST" ] && ports=$n
PORTS=$ports node "$dir/wpt_server.js" "$wpt" "$P" "$out" "$@" > "$out/server.log" 2>&1 &
server=$!
for i in $(seq 400); do [ -s "$out/server.log" ] && break; sleep 0.05; done
mark server
head -1 "$out/server.log"
# (a server that could not start, its port taken say, would leave every page
# to time out)
sleep 0.2
if ! kill -0 "$server" 2> /dev/null; then echo "the server stopped:" >&2; tail -5 "$out/server.log" >&2; exit 1; fi

# Each page by its URL, then its answer (or its time up and 5 s more).  With
# REFTEST=1, reftest pages and their references in an 800x600 viewport, each
# saved (shotc) once it says it is ready or its time is up.
W=$(cygpath -m "$out")
script() {   # <pages file>: the UI script for its pages
    echo "open about:blank"
    echo "viewport 800 600"
    while read -r k url ms shot; do
        echo "go $url"
        if [ -n "$shot" ]; then
            echo "waitfile $W/step-$k.flag $ms"
            echo "shotc $shot"
        else
            echo "waitfile $W/step-$k.flag $((ms + 5000))"
        fi
    done < "$1"
    [ -z "$REFTEST" ] && echo "go http://127.0.0.1:$P/end" && echo "waitfile $W/end-$P.flag 2000"
    echo "quit"
}
mkdir -p "$out/logs"
if [ -n "$REFTEST" ]; then
    # Reftest pages don't depend on one another: SHARDS browsers (default:
    # one per two CPUs, which measured best) take every SHARDS-th page
    # (reftest_prepare.js makes them ready).
    rm -f "$out"/pages-*.txt "$out"/script-*.txt
    node "$dir/reftest_prepare.js" "$build" "$out" "$W" "$n"
    mark prepare
    pids=
    for i in $(seq 0 $((n - 1))); do
        [ -s "$out/pages-$i.txt" ] || continue
        # (the first browser gives the UI sandbox the results folder before
        # the others start, rather than all of them at once)
        if [ "$i" = 1 ]; then
            for t in $(seq 200); do [ -s "$build/shard-0/logs/ui.log" ] && break; sleep 0.025; done
        fi
        (cd "$build/shard-$i" && CYBER_FRAME_IMAGE_WAIT=1 CYBER_REFTEST_HOOKS=1 CYBER_UI_QUIET=1 CYBER_RAF_MS=${CYBER_RAF_MS:-2} CYBER_UI_SCRIPT="$W/script-$i.txt" ./cb_coord.exe) \
            2> "$out/coord-$i.txt" &
        pids="$pids $!"
    done
    mark launch
    [ -n "$pids" ] && wait $pids   # (none: every shot is there from before; a bare wait would wait for the server)
    mark browsers
    # Their logs, each folder renamed into the results (in one process: a
    # program started here costs tens of ms).
    node -e '
        const fs = require("fs"), [build, out, n] = process.argv.slice(1);
        for (let i = 0; i < +n; i++) {
            const from = `${build}/shard-${i}/logs`, to = `${out}/logs/shard-${i}`;
            if (!fs.existsSync(from)) continue;
            fs.rmSync(to, { recursive: true, force: true });
            fs.renameSync(from, to);
            fs.mkdirSync(from);
        }' "$build" "$out" "$n"
elif [ "$n" -gt 1 ]; then
    # Testharness pages don't depend on one another either: each browser
    # takes every SHARDS-th page, from its own port (the server keeps a
    # current page per port).
    rm -f "$out"/pages-*.txt "$out"/script-*.txt
    node "$dir/reftest_prepare.js" "$build" "$out" "$W" "$n" "$P"
    mark prepare
    pids=
    for i in $(seq 0 $((n - 1))); do
        [ -s "$out/pages-$i.txt" ] || continue
        if [ "$i" = 1 ]; then
            for t in $(seq 200); do [ -s "$build/shard-0/logs/ui.log" ] && break; sleep 0.025; done
        fi
        (cd "$build/shard-$i" && CYBER_UI_SCRIPT="$W/script-$i.txt" ./cb_coord.exe) 2> "$out/coord-$i.txt" &
        pids="$pids $!"
    done
    mark launch
    [ -n "$pids" ] && wait $pids
    mark browsers
    rm -rf "$out/logs"/shard-*
    for i in $(seq 0 $((n - 1))); do
        [ -d "$build/shard-$i/logs" ] || continue
        mkdir -p "$out/logs/shard-$i"
        cp "$build/shard-$i"/logs/*.log "$out/logs/shard-$i/" 2> /dev/null
    done
else
    script "$out/pages.txt" > "$out/script.txt"
    (cd "$build" && rm -rf browser_data logs/* && CYBER_UI_SCRIPT="$W/script.txt" ./cb_coord.exe) 2> "$out/coord.txt"
    cp "$build"/logs/*.log "$out/logs/" 2> /dev/null
fi
kill $server 2> /dev/null
# (a run the server didn't see the end of: what its journal has)
wait $server 2> /dev/null
if [ -f "$out/results.journal" ]; then
    node -e '
    const fs = require("fs"), out = process.argv[1], file = out + "/results.json";
    const r = fs.existsSync(file) ? JSON.parse(fs.readFileSync(file, "utf8")) : {};
    for (const line of fs.readFileSync(out + "/results.journal", "utf8").split("\n")) {
        if (!line) continue;
        try { const x = JSON.parse(line); r[x.page] = x; } catch (e) { /* (cut short) */ }
    }
    fs.writeFileSync(file, JSON.stringify(r, null, 1));
    fs.rmSync(out + "/results.journal");
    ' "$out"
fi
mark logs
[ -n "$REFTEST" ] && node "$dir/reftest_compare.js" "$out" && mark compare

node -e '
const r = JSON.parse(require("fs").readFileSync(process.argv[1] + "/results.json", "utf8"));
let pages = 0, clean = 0, pass = 0, total = 0, by = {};
for (const k in r) {
    const x = r[k]; pages++;
    by[x.status] = (by[x.status] || 0) + 1;
    pass += x.pass; total += x.pass + x.fail;
    if (x.status === "OK" && x.fail === 0) clean++;
}
const s = `pages ${pages}: ${clean} with no failure; ` + Object.entries(by).map(e => e.join(" ")).join(", ") +
    `\nsubtests ${pass}/${total} pass (${total ? (100 * pass / total).toFixed(1) : 0}%)\n`;
process.stdout.write(s);
require("fs").writeFileSync(process.argv[1] + "/summary.txt", s);
' "$out"
mark summary
echo "times:${times%,}"
