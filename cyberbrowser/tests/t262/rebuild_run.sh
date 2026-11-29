#!/bin/bash
# tests/t262/rebuild_run.sh <out name> [prefix...]: regenerate intl/temporal .inc files, rebuild cb_t262 in
# build-layout, copy it to cb_conformance, and run test262 (all, or the prefixes) into cb_conformance/t262-<name>.txt.
set -e
R=$(cd "$(dirname "$0")/../.." && pwd)
C=/c/Users/qingping/cb_conformance
name=$1; shift
cd "$R"
node tools/gen_js_inc.js src/browser/intl.js src/browser/intl_js.inc
node tools/gen_js_inc.js src/browser/es_extras.js src/browser/es_extras_js.inc
T=src/browser/temporal
node tools/gen_js_inc.js $T/0_head.js $T/1_core.js $T/2_parse.js $T/3_zones_calendars.js $T/3b_calendars.js $T/4_duration.js $T/5_instant_zoned.js $T/6_plain.js $T/9_tail.js src/browser/temporal_js.inc
export PATH=/c/msys64/mingw64/bin:$PATH
if ! (cd build-layout && cmake --build . --target cb_t262 -j 16 > /tmp/t262_build.log 2>&1); then grep -E "error:|Error [0-9]" /tmp/t262_build.log | head -20; echo BUILD FAILED; exit 1; fi
cp build-layout/cb_t262.exe $C/cb_t262.exe
node tests/t262/run.js --exe $(cygpath -m $C/cb_t262.exe) --out $(cygpath -m $C/t262-$name.txt) "$@" | tail -25
