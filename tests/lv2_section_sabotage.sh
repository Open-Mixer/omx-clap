# shellcheck shell=bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# The sabotage of one section of lv2/tests/lv2_clap_test, sourced by the script that names its arms (lv2_direct_sabotage.sh,
# lv2_restate_sabotage.sh, lv2_held_sabotage.sh). Each arm copies the sources into build/sabotage-<section>-<arm>, breaks
# one guard there with one sed, builds the test in that copy and runs its section (LV2_CLAP_TEST_ONLY=<section>, every
# rate). The arm holds when the test goes red on the check that names the guard; an arm whose test stays green, goes red
# on something else, or whose sed changed nothing fails the run. A control arm breaks nothing and must stay green. Nothing
# outside build/sabotage-<section>-* and the objects the tree's own build makes is touched.
#
# The tree's own objects are built once and copied with their times, so a copy builds again only the file its sed
# changed, the archive that holds it and the test; the arms run side by side.
#
# The caller sets, before it sources this file:
#   section    the section's name
#   guarded    what its guards hold, for the last line
#   jobs       make's parallel jobs in each copy
#   parallel   arms run at once
# then calls `arm` once an arm and ends with `verdicts`.
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
targets="lv2/tests/lv2_clap_test build/lv2/omx-$section-fixture.lv2/omx-$section-fixture.so"
names=()

# the tree's own build and its section, once, green: what every copy starts from
mkdir -p "$root/build"
if ! (cd "$root" && make -j"$jobs" $targets && LV2_CLAP_TEST_ONLY=$section make -j"$jobs" test-lv2-clap) \
        >"$root/build/sabotage-$section-base.log" 2>&1; then
    echo "FAIL the tree's own $section section is not green (log $root/build/sabotage-$section-base.log)"
    exit 1
fi

# run_arm <name> <file> <sed expression> <the FAIL line's text, or - for the control>: writes its verdict to <dir>.verdict
run_arm() {
    local name=$1 file=$2 expr=$3 fail=$4 dir log verdict
    dir=$root/build/sabotage-$section-$name
    log=$dir.log
    verdict=$dir.verdict
    rm -rf "$dir"
    mkdir -p "$dir/build"
    cp -a "$root/src" "$root/lv2" "$root/include" "$root/tests" "$root/data" "$root/Makefile" "$root/VERSION" "$dir/"
    cp -a "$root/build/lv2" "$root/build/lv2-hints" "$dir/build/" 2>/dev/null
    cp -a "$root"/libomx-clap.so* "$root"/libomx-clap-lv2.a "$dir/"
    if [ "$fail" = - ]; then
        if (cd "$dir" && make -j"$jobs" $targets && LV2_CLAP_TEST_ONLY=$section make -j"$jobs" test-lv2-clap) >"$log" 2>&1 \
                && grep -q -E "^ok   $section " "$log"; then
            echo "ok   $name: green with nothing broken ($(grep -c -E "^ok   $section " "$log") $section checks)" >"$verdict"
            rm -rf "$dir"
        else
            echo "FAIL $name: red or empty with nothing broken (log $log)" >"$verdict"
        fi
        return
    fi
    sed -i -e "$expr" "$dir/$file"
    if cmp -s "$root/$file" "$dir/$file"; then
        echo "FAIL $name: the sed left $file as it was" >"$verdict"
        return
    fi
    if (cd "$dir" && make -j"$jobs" $targets && LV2_CLAP_TEST_ONLY=$section make -j"$jobs" test-lv2-clap) >"$log" 2>&1; then
        echo "FAIL $name: survived, the test stays green with $file broken (log $log)" >"$verdict"
    elif ! grep -q -E "^FAIL .*$fail" "$log"; then
        { echo "FAIL $name: red, but not on \"$fail\" (log $log)"; tail -5 "$log" | sed 's/^/     /'; } >"$verdict"
    else
        echo "ok   $name: red as expected: $(grep -m 1 -E "^FAIL .*$fail" "$log")" >"$verdict"
        rm -rf "$dir"
    fi
}

# arm <name> <file> <sed expression> <the FAIL line's text>: started in the background, at most $parallel at once
arm() {
    while [ "$(jobs -rp | wc -l)" -ge "$parallel" ]; do
        wait -n
    done
    rm -f "$root/build/sabotage-$section-$1.verdict"
    names+=("$1")
    run_arm "$@" &
}

# verdicts: every arm's, in the order they were started; 0 when each is ok
verdicts() {
    local name verdict failures=0
    wait
    for name in "${names[@]}"; do
        verdict=$root/build/sabotage-$section-$name.verdict
        if [ -s "$verdict" ]; then
            cat "$verdict"
        else
            echo "FAIL $name: gave no verdict"
        fi
        grep -q '^ok   ' "$verdict" 2>/dev/null || failures=$((failures + 1))
        rm -f "$verdict"
    done

    echo
    [ "$failures" -eq 0 ] && echo "ok   every guard of $guarded goes red when broken" || echo "FAIL $failures arm(s)"
    return "$((failures > 0))"
}
