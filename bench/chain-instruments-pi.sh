#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# Two real instruments in one chain (#300, docs/chain.md Sources): sfizz (Salamander grand) and Pianoteq 9 LV2 on a
# Zynthian Pi 5, in a private jackd (-n occ300, dummy, 48 kHz / 256), never the running jack2. Run as root from a
# built tree (make omx-clap-host tests/jack_synth_probe): each instrument alone in a client of its own, then
# "chain 9 1 2", both, and each alone with the other bypassed; tests/jack_synth_probe plays one note into the
# head's MIDI input and reads the RMS at velocity 100. proof/levels.tsv keeps the lines.
set -u
cd "$(dirname "$0")/.."
export JACK_DEFAULT_SERVER=occ300 JACK_NO_START_SERVER=1
export LV2_PATH=/usr/local/lib/lv2:/usr/lib/lv2:/usr/lib/aarch64-linux-gnu/lv2:/zynthian/zynthian-sw/pianoteq/arm-64bit
out=$PWD/proof; rm -rf $out; mkdir -p $out
jackd -n occ300 -d dummy -r 48000 -p 256 >$out/jackd.log 2>&1 & jpid=$!
sleep 2
./omx-clap-host -n -p 5599 >$out/host.log 2>&1 & hpid=$!
trap 'kill $hpid 2>/dev/null; sleep 1; kill $jpid 2>/dev/null' EXIT
# the line protocol through its own client (python3-plugin-hostd-client), never a send of this script's own
. tests/lib/protocol_client.sh
protocol_wait_ready $out/host.log 300
exec 3<>/dev/tcp/127.0.0.1/5599
send() { local r; r=$(protocol_send 3 60 "$1"); echo "> $1 -> $r" | tee -a $out/verbs.log; }
ports() { jack_lsp 2>/dev/null; }
probe() { # label midi outs...
  local label=$1; shift
  local line; line=$(timeout 30 ./tests/jack_synth_probe "$@" 2>>$out/probe.err)
  local on=$(echo "$line" | awk '{print $2}') pk=$(echo "$line" | awk '{print $5}')
  local db=$(awk -v a="$on" 'BEGIN{ if (a<=0) print "-inf"; else printf "%.2f", 20*log(a)/log(10) }')
  local dbp=$(awk -v a="$pk" 'BEGIN{ if (a<=0) print "-inf"; else printf "%.2f", 20*log(a)/log(10) }')
  printf '%s\t%s\tvel100_rms %s dBFS\tpeak %s dBFS\n' "$label" "$line" "$db" "$dbp" | tee -a $out/levels.tsv
}
send "add lv2:http://sfztools.github.io/sfizz 1"
send "patch_set 1 http://sfztools.github.io/sfizz:sfzfile /root/sfz-2026-12-02/salamander/AccurateSalamanderGrand-Z.sfz"
send "add lv2:https://www.modartt.com/lv2/Pianoteq9 2"
sleep 15
ports > $out/ports-own.txt
m1=$(grep -E '^effect_1:' $out/ports-own.txt | grep -i -E 'control|midi|event|in$' | head -1)
o1=$(grep -E '^effect_1:' $out/ports-own.txt | grep -i -E 'out' | head -2 | tr '\n' ' ')
m2=$(grep -E '^effect_2:' $out/ports-own.txt | grep -i -E 'midi|event|control|in$' | head -1)
o2=$(grep -E '^effect_2:' $out/ports-own.txt | grep -i -E 'out' | head -2 | tr '\n' ' ')
echo "ports: sfizz midi=$m1 outs=$o1; pianoteq midi=$m2 outs=$o2" | tee -a $out/verbs.log
probe "own: sfizz alone" "$m1" $o1
probe "own: pianoteq alone" "$m2" $o2
send "chain 9 1 2"
sleep 1
ports > $out/ports-chain.txt
grep -c '^effect_2:' $out/ports-chain.txt | sed 's/^/effect_2 ports after the chain line: /' | tee -a $out/verbs.log
probe "chain: sfizz + pianoteq" "$m1" $o1
send "bypass 2 1"; sleep 0.5
probe "chain: sfizz alone (pianoteq bypassed)" "$m1" $o1
send "bypass 2 0"; send "bypass 1 1"; sleep 0.5
probe "chain: pianoteq alone (sfizz bypassed), fed sfizz's MIDI input" "$m1" $o1
send "bypass 1 0"
grep -E "^chain 9" $out/host.log | tail -2 | tee -a $out/verbs.log
