#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
# The host and the scanner write and read their numbers with a point when a plugin gives their process a language with a
# decimal comma (setlocale(LC_ALL, ""), as a plugin does that makes a Qt or a GTK application).
#
#   host_numbers.sh <comma-language.sh of plugin-hostd-protocol> <host_numbers_test> <omx-clap-scan>
#
# From the root of a built tree. Exit 2 with "NOT RUN: <why>" where no such language can be made: never green.
set -u
[ $# = 3 ] || { echo "usage: $0 <comma-language.sh> <host_numbers_test> <omx-clap-scan>" >&2; exit 1; }
language=$1 host=$2 scan=$3 failed=0
mover=$PWD/tests/fake_mover.clap
dir=$(mktemp -d) || exit 1
trap 'rm -rf "$dir"' EXIT
mkdir "$dir/language"
sh "$language" "$dir/language" || exit

"$host" "$mover" "$PWD/build/lv2" "$dir"
rc=$?
[ $rc = 2 ] && exit 2
[ $rc = 0 ] || failed=1

# the scanner opens the plugin in a child: what it says of the plugin is the same text in both languages, a number with a
# fraction among it
for ask in "--json $mover" "--fields clap:$mover#org.omx-clap-host.test.mover"; do
    # shellcheck disable=SC2086  # the option and its argument are two words
    LC_ALL=C "$scan" $ask > "$dir/plain.txt" 2> "$dir/plain.err"
    # shellcheck disable=SC2086
    FAKE_SETLOCALE=1 LOCPATH="$dir/language" LC_ALL=comma "$scan" $ask > "$dir/comma.txt" 2> "$dir/comma.err"
    if [ ! -s "$dir/plain.txt" ]; then
        failed=1
        echo "FAIL the scanner's ${ask%% *} says nothing in the C language:"
        head -3 "$dir/plain.err"
    elif grep -q '0\.[0-9]' "$dir/plain.txt" && cmp -s "$dir/plain.txt" "$dir/comma.txt"; then
        echo "ok   the scanner's ${ask%% *} is the same text in both languages"
    else
        failed=1
        echo "FAIL the scanner's ${ask%% *} is the same text in both languages, a number with a fraction among it:"
        diff "$dir/plain.txt" "$dir/comma.txt" | head -20
    fi
done

# and the list is still JSON: one "default":0,5 made the reader refuse the rows of every other plugin in it
if FAKE_SETLOCALE=1 LOCPATH="$dir/language" LC_ALL=comma "$scan" --json "$mover" 2> /dev/null | python3 -m json.tool > "$dir/read.txt" 2>&1; then
    echo "ok   a JSON reader reads the scanner's --json in a comma language"
else
    failed=1
    echo "FAIL a JSON reader reads the scanner's --json in a comma language:"
    head -3 "$dir/read.txt"
fi
exit $failed
