#!/bin/bash
# A regression check: WPT runs of a new build against a baseline commit's,
# page by page, in one command.
#
#   tests/conformance/wpt_compare.sh <new build dir> [baseline commit, default HEAD]
#
# The baseline's results are kept by commit (in $CMP_ROOT/baselines), so a
# commit's runs are made once: a check runs only the new build, and the
# baseline's build and runs happen only for a commit not seen before (built
# in the worktree $CMP_BASE_TREE, checked out there at that commit).  Pages
# whose results differ are run again on both builds, two browsers, so what
# one busy run did (a slow page out of time) is told from what the change
# did; the report lists those that still differ.
#
# CMP_REF   reftest dirs (default "css"; "" for none)
# CMP_TH    testharness dirs (default "css html"; "" for none)
# CMP_NAME  results folder prefix (default cmp-<time>)
# CMP_ROOT  default /c/Users/qingping/cb_conformance (wpt/, results/, baselines/)
# CMP_TH_SHARDS  browsers for testharness runs (default 10: 13 min, not 20)
# CMP_PORT  first port of the runs (default 41000; each run takes the next 40)
# CMP_SAVE=1  also keep the new build's results as the baseline of HEAD (the
#             build is HEAD's: say so only when it was built from a clean tree)
set -u
# (the toolchain the build uses, for the baseline's)
command -v cmake > /dev/null || export PATH=/c/msys64/mingw64/bin:$PATH
new=$(cd "$1" && pwd) || exit 1
dir=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$dir/../.." && git rev-parse --show-toplevel)
ROOT=${CMP_ROOT:-/c/Users/qingping/cb_conformance}
W=$ROOT/wpt; R=$ROOT/results
REF=${CMP_REF-css}; TH=${CMP_TH-css html}
NAME=${CMP_NAME:-cmp-$(date +%m%d-%H%M)}
port=${CMP_PORT:-41000}
# (testharness pages wait more than they compute, cross-origin ones on polls in real time: more browsers; reftests are CPU-bound, the default)
THS=${CMP_TH_SHARDS:-10}
base=$(git -C "$repo" rev-parse --short=7 "${2:-HEAD}") || exit 1
# (each suite's results by commit and by the dirs it ran)
keyof() { echo "$1" | tr -c 'a-zA-Z0-9\n' '_'; }
cache=$ROOT/baselines/$base
refb=$cache/ref-$(keyof "$REF").json; thb=$cache/th-$(keyof "$TH").json
bfile() { if [ "$1" = ref ]; then echo "$refb"; else echo "$thb"; fi; }
TREE=${CMP_BASE_TREE:-$ROOT/wt-s3}
BASE_RUN=$ROOT/run-base
export WPT_KEEP_RUNS=0
t_start=$(date +%s)

run() {   # <exe dir> <results dir> <reftest: 1 or ""> <dirs...>
    local exe=$1 out=$2 ref=$3; shift 3
    rm -rf "$out"
    REFTEST=$ref PORT=$port bash "$dir/wpt_test.sh" "$exe" "$W" "$out" "$@" > "$out.log" 2>&1
    port=$((port + 40))
    tail -2 "$out.log" | head -1
    # (a run that never got going, its port or folder taken: nothing to compare)
    if ! node -e 'process.exit(Object.keys(require(process.argv[1])).length ? 0 : 1)' "$out/results.json" 2> /dev/null; then
        echo "no results in $out: see $out.log"; exit 1
    fi
}

# The baseline: from the cache, or built and run now.
need=
[ -n "$REF" ] && [ ! -f "$refb" ] && need=1
[ -n "$TH" ] && [ ! -f "$thb" ] && need=1
if [ -n "$need" ]; then
    echo "baseline $base: not run yet; building it in $TREE"
    if [ ! -d "$TREE" ]; then git -C "$repo" worktree add --detach "$TREE" "$base" || exit 1; fi
    git -C "$TREE" checkout -q --detach "$base" || exit 1
    bdir=$TREE/cyberbrowser/build
    if [ ! -f "$bdir/CMakeCache.txt" ]; then
        # (configured as the new build was: its generator and options)
        gen=$(sed -n 's/^CMAKE_GENERATOR:INTERNAL=//p' "$new/CMakeCache.txt")
        opts=$(sed -n 's/^\(CYBER_[A-Z_]*\):[A-Z]*=\(.*\)/-D\1=\2/p; s/^\(CMAKE_BUILD_TYPE\):[A-Z]*=\(.*\)/-D\1=\2/p' "$new/CMakeCache.txt")
        cmake -S "$TREE/cyberbrowser" -B "$bdir" -G "$gen" $opts > /dev/null || exit 1
    fi
    cmake --build "$bdir" -j "$(nproc)" --target cb_tab cb_ui cb_gpu cb_net cb_coord cb_store cb_loop cb_escape > "$ROOT/baseline-build.log" 2>&1 ||
        { echo "baseline build failed: $ROOT/baseline-build.log"; exit 1; }
    mkdir -p "$BASE_RUN" "$cache"
    cp -p "$bdir"/cb_*.exe "$BASE_RUN/"
    echo "$base" > "$BASE_RUN/.commit"
    if [ -n "$REF" ] && [ ! -f "$refb" ]; then
        echo -n "baseline reftests: "; run "$BASE_RUN" "$R/base-$base-ref" 1 $REF
        cp "$R/base-$base-ref/results.json" "$refb"
    fi
    if [ -n "$TH" ] && [ ! -f "$thb" ]; then
        echo -n "baseline testharness: "; SHARDS=$THS run "$BASE_RUN" "$R/base-$base-th" "" $TH
        cp "$R/base-$base-th/results.json" "$thb"
    fi
else
    echo "baseline $base: from $cache"
fi

# The new build's runs.
if [ -n "$REF" ]; then echo -n "new reftests: "; run "$new" "$R/$NAME-ref" 1 $REF; fi
if [ -n "$TH" ]; then echo -n "new testharness: "; SHARDS=$THS run "$new" "$R/$NAME-th" "" $TH; fi

# Pages that differ, run again on both builds.
report=$R/$NAME-report.txt
: > "$report"
for kind in ref th; do
    [ "$kind" = ref ] && [ -z "$REF" ] && continue
    [ "$kind" = th ] && [ -z "$TH" ] && continue
    node "$dir/wpt_compare_diff.js" pages "$(bfile $kind)" "$R/$NAME-$kind/results.json" > "$R/$NAME-$kind.differ"
    n=$(wc -l < "$R/$NAME-$kind.differ")
    echo "$kind: $n pages differ from the baseline"
    [ "$n" -eq 0 ] && continue
    if [ ! -x "$BASE_RUN/cb_tab.exe" ] || [ "$(cat "$BASE_RUN/.commit" 2>/dev/null)" != "$base" ]; then
        # (the baseline's exes, for the second look: built if this commit's aren't there)
        bdir=$TREE/cyberbrowser/build
        if [ "$(git -C "$TREE" rev-parse --short=7 HEAD 2>/dev/null)" != "$base" ]; then
            git -C "$TREE" checkout -q --detach "$base" &&
            cmake --build "$bdir" -j "$(nproc)" --target cb_tab cb_ui cb_gpu cb_net cb_coord cb_store cb_loop cb_escape > "$ROOT/baseline-build.log" 2>&1 ||
                { echo "baseline build failed: $ROOT/baseline-build.log"; exit 1; }
        fi
        mkdir -p "$BASE_RUN"; cp -p "$bdir"/cb_*.exe "$BASE_RUN/"
    fi
    echo "$base" > "$BASE_RUN/.commit"
    mapfile -t pages < <(node "$dir/wpt_compare_diff.js" paths "$R/$NAME-$kind.differ")
    ref=""; [ "$kind" = ref ] && ref=1
    echo -n "  again, new: "; SHARDS=2 run "$new" "$R/$NAME-$kind-again-new" "$ref" "${pages[@]}"
    echo -n "  again, baseline: "; SHARDS=2 run "$BASE_RUN" "$R/$NAME-$kind-again-base" "$ref" "${pages[@]}"
    node "$dir/wpt_compare_diff.js" report "$kind" "$(bfile $kind)" "$R/$NAME-$kind/results.json" \
        "$R/$NAME-$kind-again-base/results.json" "$R/$NAME-$kind-again-new/results.json" >> "$report"
done
if [ "${CMP_SAVE:-}" = 1 ]; then
    head=$(git -C "$repo" rev-parse --short=7 HEAD)
    mkdir -p "$ROOT/baselines/$head"
    [ -n "$REF" ] && cp "$R/$NAME-ref/results.json" "$ROOT/baselines/$head/ref-$(keyof "$REF").json"
    [ -n "$TH" ] && cp "$R/$NAME-th/results.json" "$ROOT/baselines/$head/th-$(keyof "$TH").json"
    echo "saved as the baseline of $head"
fi
cat "$report"
echo "($(( ($(date +%s) - t_start) / 60 )) min; report: $report)"
