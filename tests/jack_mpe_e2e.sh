#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# MPE through omx-clap-host under a private JACK2 server on the dummy driver (#322, the engine instrument
# hosting spec's stage 2; Zynthian runs jack2, never PipeWire): tests/jack_mpe_probe plays a lower zone of 15 (the MPE
# configuration message), A3 on member channel 2 and F4 on member channel 3, bends them a semitone apart, then
# controller 74 on channel 2 and pressure on channel 3. The host's note trace (OMX_CLAP_NOTE_TRACE) says what each
# plugin was handed; the probe's DFT says what pitches came out. At 48, 96 and 192 kHz:
#
#   1 synth-poly (CLAP dialect, note ids): TUNING -1.00195 on A3's note id and +1.00195 on F4's (171 / 8192 x 48, MPE's
#     member range), BRIGHTNESS 100/127 on A3's id, PRESSURE 100/127 on F4's; two note ids, never the same
#   2 synth-poly with no zone (-n, the control): the same bends reach it channel-wide, id -1, at MIDI's 2 semitones
#   3 synth-midi (MIDI only, no MPE declared): the downgrade, one merged channel: both note ons and both bends on channel 1
#   4 synth-mpe (MIDI MPE): the zone raw, each member on its own channel
#   5 Surge XT (CLAP, when /usr/lib64/clap/Surge_XT.clap or MPE_SURGE is there): the expressions on the right ids, and the
#     two pitches it plays move apart: 220.00 -> 207.65 Hz and 349.23 -> 369.99 Hz, within 0.3 %
#   6 Pianoteq 9 (LV2 through the adapter, when MPE_PIANOTEQ_LV2 names a directory holding its bundle): MIDI, no MPE
#     declared, so the merged channel: both notes on channel 1, both pitches sound (its LV2 ports, audio_out_1 and _2)
#
#     The pitches are asserted only with MPE_PIANOTEQ_SOUNDS=1, a build known to play (an unactivated Pro build is silent).
#   7 the LV2 MIDI echo (lv2_midi_echo.c, through the adapter), no MPE declared: the merged channel, as Pianoteq
#   8 its #mpe twin, whose MIDI input declares omxmidi:mpe (docs/note-dialects.md): the zone raw, each member its own channel
#   9 its #mpe-out twin, the term on the MIDI output alone: the merged channel
#  10 the bends sent before the notes (-b): each note of synth-poly and of Surge XT begins at the bend its channel sent
#     before it, so Surge XT sounds 207.65 and 369.99 Hz from the start
#     Every row reads the trace after the remove, which writes what the instance's last cycles were handed.
#
# OMX_CLAP_HOST: the binary (default ./omx-clap-host); MPE_RATES (default "48000 96000 192000"); MPE_PERIOD (256);
# MPE_LV2_FIXTURES: the directory holding omx-midi-echo.lv2 (default build/lv2), on the host's LV2_PATH

set -u

here=$(cd "$(dirname "$0")" && pwd)
. "$here/lib/protocol_client.sh"
root=$(dirname "$here")
host=${OMX_CLAP_HOST:-$root/omx-clap-host}
synth=$here/fake_synth.clap
probe=$here/jack_mpe_probe
surge=${MPE_SURGE:-/usr/lib64/clap/Surge_XT.clap}
surge_id=${MPE_SURGE_ID:-org.surge-synth-team.surge-xt}
pianoteq=${MPE_PIANOTEQ_LV2:-}
rates=${MPE_RATES:-48000 96000 192000}
period=${MPE_PERIOD:-256}
fixtures=${MPE_LV2_FIXTURES:-$root/build/lv2}

for f in "$host" "$synth" "$probe" "$fixtures/omx-midi-echo.lv2/manifest.ttl"; do
    [ -e "$f" ] || { echo "missing $f" >&2; exit 2; }
done
command -v jackd >/dev/null || { echo "NOT RUN: no jackd (JACK2): this test runs on the dummy driver of a private server" >&2; exit 2; }
# a host that loads PipeWire's libjack never reaches that jackd: every add would be refused for a reason no row names
jacklib=$(ldd "$host" | awk '$1 ~ /^libjack\.so/ { print $3 }')
case $(readlink -f "$jacklib") in
    *pipewire*) echo "NOT RUN: $host loads PipeWire's libjack ($jacklib), and this test runs a jackd: put JACK2's first" >&2; exit 2 ;;
esac

failures=0
step() {
    if [ "$1" -eq 0 ]; then
        echo "ok   $2"
    else
        echo "FAIL $2"
        failures=$((failures + 1))
    fi
}
near() { awk -v a="$1" -v b="$2" -v t="$3" 'BEGIN { d = a - b; if (d < 0) d = -d; exit !(d <= t) }'; }
rel() { awk -v a="$1" -v b="$2" -v t="$3" 'BEGIN { if (b == 0) exit 1; d = (a - b) / b; if (d < 0) d = -d; exit !(d <= t) }'; }

runtime=$(mktemp -d "${TMPDIR:-/tmp}/omx-mpe.XXXXXX")
export JACK_DEFAULT_SERVER=omx-mpe-$$
export JACK_NO_AUDIO_RESERVATION=1
pids=()
cleanup() {
    exec 3>&- 2>/dev/null
    for p in "${pids[@]}"; do kill "$p" 2>/dev/null; done
    wait 2>/dev/null
    rm -rf "${runtime:?}"
}
trap cleanup EXIT

# id_of <trace> <instance> <channel> <key>: the note id of the newest note on of key on channel (CLAP's 0-based channel)
id_of() { awk -v i="$2" -v c="$3" -v k="$4" '$1 == i && $3 == "on" && $7 == c && $9 == k { id = $5 } END { print id }' "$1"; }
# expr_of <trace> <instance> <name> <id>: the value of the last expression `name` on note id `id`
expr_of() { awk -v i="$2" -v n="$3" -v id="$4" '$1 == i && $3 == "expr" && $4 == n && $6 == id { v = $12 } END { print v }' "$1"; }
# midi_has <trace> <instance> <hex line>: a raw MIDI message the plugin was handed, "90 39 64"
midi_has() { grep -q -E "^$2 [0-9]+ midi $3\$" "$1"; }

# (171 / 8192) x 48 and x 2: a semitone's steps at the member range, read at MIDI's own range
member=$(awk 'BEGIN { printf "%.6f", 171 / 8192 * 48 }')
plain=$(awk 'BEGIN { printf "%.6f", 171 / 8192 * 2 }')
press=$(awk 'BEGIN { printf "%.6f", 100 / 127 }')

for rate in $rates; do
    echo "== $rate Hz"
    trace=$runtime/trace-$rate.log
    : >"$trace"
    # -S: the server waits for its clients, so a late cycle on a busy machine is played late instead of left out
    jackd -r -S -d dummy -r "$rate" -p "$period" >"$runtime/jackd-$rate.log" 2>&1 &
    jack_pid=$!
    for _ in $(seq 50); do jack_lsp >/dev/null 2>&1 && break; sleep 0.1; done
    jack_lsp >/dev/null 2>&1; step $? "$rate: a private jackd on the dummy driver ($JACK_DEFAULT_SERVER, period $period)"
    port=$((5590 + ${rate:0:2} % 10))
    LV2_PATH=$fixtures${LV2_PATH:+:$LV2_PATH} OMX_CLAP_NOTE_TRACE=$trace "$host" -n -p "$port" >"$runtime/host-$rate.log" 2>&1 &
    host_pid=$!
    protocol_wait_ready "$runtime/host-$rate.log"; step $? "$rate: omx-clap-host ready, its note trace on"
    exec 3<>"/dev/tcp/127.0.0.1/$port"
    PROTOCOL_TIMEOUT=30
    expect() { local r; r=$(send "$1"); [ "$r" = "$2" ]; step $? "$rate: $1 -> $r (want $2)"; }
    # 3.3 s of the server's time, which with -S runs slower than the clock on a busy machine; the limit is for a hang alone
    play() {
        timeout 120 "$probe" "$@" 2>>"$runtime/probe-$rate.log" || echo "     probe: it ended with $?" >&2
    }

    # 1 the CLAP dialect, with the zone
    expect "add clap:$synth#org.omx-clap-host.test.synth-poly 10" "resp 10"
    line=$(play effect_10:midi_in effect_10:out_1 effect_10:out_2)
    expect "remove 10" "resp 0"
    echo "     probe: $line"
    a=$(id_of "$trace" 10 1 57); b=$(id_of "$trace" 10 2 65)
    [ -n "$a" ] && [ -n "$b" ] && [ "$a" != "$b" ] && [ "$a" -ge 0 ] && [ "$b" -ge 0 ]
    step $? "$rate synth-poly: A3 on channel 2 and F4 on channel 3 carry two note ids ($a, $b)"
    v=$(expr_of "$trace" 10 tuning "$a"); near "${v:-9}" "-$member" 0.000001
    step $? "$rate synth-poly: TUNING $v on A3's id $a (want -$member)"
    v=$(expr_of "$trace" 10 tuning "$b"); near "${v:-9}" "$member" 0.000001
    step $? "$rate synth-poly: TUNING $v on F4's id $b (want +$member)"
    v=$(expr_of "$trace" 10 brightness "$a"); near "${v:-9}" "$press" 0.000001
    step $? "$rate synth-poly: BRIGHTNESS $v on A3's id $a, channel 2's controller 74"
    v=$(expr_of "$trace" 10 pressure "$b"); near "${v:-9}" "$press" 0.000001
    step $? "$rate synth-poly: PRESSURE $v on F4's id $b, channel 3's pressure"
    [ -z "$(expr_of "$trace" 10 tuning -1)" ]; step $? "$rate synth-poly: no bend reached the whole channel"

    # 2 the control: the same phrase with no zone reaches the CLAP input channel-wide at MIDI's 2 semitones
    expect "add clap:$synth#org.omx-clap-host.test.synth-poly 11" "resp 11"
    line=$(play -n effect_11:midi_in effect_11:out_1 effect_11:out_2)
    expect "remove 11" "resp 0"
    v=$(awk -v i=11 '$1 == i && $3 == "expr" && $4 == "tuning" && $8 == 1 { v = $12; id = $6 } END { print v, id }' "$trace")
    near "${v% *}" "-$plain" 0.000001 && [ "${v#* }" = -1 ]
    step $? "$rate synth-poly, no zone: channel 2's bend is TUNING ${v% *} on the whole channel, id ${v#* } (want -$plain, -1)"

    # 3 MIDI only, no MPE declared: the zone merged onto channel 1
    expect "add clap:$synth#org.omx-clap-host.test.synth-midi 12" "resp 12"
    line=$(play effect_12:midi_in effect_12:out_1)
    expect "remove 12" "resp 0"
    midi_has "$trace" 12 "90 39 64" && midi_has "$trace" 12 "90 41 64"
    step $? "$rate synth-midi: both member notes arrive on channel 1 (90 39 64, 90 41 64)"
    midi_has "$trace" 12 "e0 55 3e" && midi_has "$trace" 12 "e0 2b 41" && ! grep -q -E "^12 [0-9]+ midi (9[12]|e[12]) " "$trace"
    step $? "$rate synth-midi: both bends on channel 1, nothing left on channels 2 and 3"

    # 4 MIDI MPE declared: raw, each member its own channel
    expect "add clap:$synth#org.omx-clap-host.test.synth-mpe 13" "resp 13"
    line=$(play effect_13:midi_in effect_13:out_1)
    expect "remove 13" "resp 0"
    midi_has "$trace" 13 "91 39 64" && midi_has "$trace" 13 "92 41 64" && midi_has "$trace" 13 "e1 55 3e" && midi_has "$trace" 13 "e2 2b 41"
    step $? "$rate synth-mpe: the zone raw: notes and bends on channels 2 and 3"

    # 5 Surge XT
    if [ -e "$surge" ]; then
        expect "add clap:$surge#$surge_id 20" "resp 20"
        sleep 1
        line=$(play effect_20:midi_in effect_20:out_1 effect_20:out_2)
        expect "remove 20" "resp 0"
        echo "     probe: $line"
        read -r r a0 b0 a1 b1 lvl <<<"$line"
        [ "$r" = "$rate" ]; step $? "$rate Surge XT: the probe ran at the server's rate ($r)"
        a=$(id_of "$trace" 20 1 57); b=$(id_of "$trace" 20 2 65)
        if [ -n "$a" ]; then
            v=$(expr_of "$trace" 20 tuning "$a"); w=$(expr_of "$trace" 20 tuning "$b")
            near "${v:-9}" "-$member" 0.000001 && near "${w:-9}" "$member" 0.000001 && [ "$a" != "$b" ]
            step $? "$rate Surge XT (CLAP dialect): TUNING $v on A3's id $a, $w on F4's id $b"
        else
            midi_has "$trace" 20 "91 39 64" && midi_has "$trace" 20 "e1 55 3e"
            step $? "$rate Surge XT (MIDI MPE dialect): the zone raw, channel 2 its own"
        fi
        rel "$a0" 220.00 0.003 && rel "$b0" 349.23 0.003
        step $? "$rate Surge XT: before the bends A3 $a0 Hz and F4 $b0 Hz (220.00, 349.23)"
        rel "$a1" 207.65 0.003 && rel "$b1" 369.99 0.003
        step $? "$rate Surge XT: after them A3 $a1 Hz down and F4 $b1 Hz up, each its own (207.65, 369.99)"
        awk -v l="$lvl" 'BEGIN { exit !(l > 0.001) }'; step $? "$rate Surge XT: it sounds ($lvl RMS)"
    else
        echo "skip $rate Surge XT: no $surge"
    fi

    # 10 the bends before the notes: each note begins with its channel's own
    expect "add clap:$synth#org.omx-clap-host.test.synth-poly 14" "resp 14"
    line=$(play -b effect_14:midi_in effect_14:out_1 effect_14:out_2)
    expect "remove 14" "resp 0"
    a=$(id_of "$trace" 14 1 57); b=$(id_of "$trace" 14 2 65)
    v=$(expr_of "$trace" 14 tuning "${a:-none}"); w=$(expr_of "$trace" 14 tuning "${b:-none}")
    near "${v:-9}" "-$member" 0.000001 && near "${w:-9}" "$member" 0.000001
    step $? "$rate synth-poly, bent before it sounds: TUNING $v on A3's id $a, $w on F4's id $b (want -$member, +$member)"
    if [ -e "$surge" ]; then
        expect "add clap:$surge#$surge_id 22" "resp 22"
        sleep 1
        line=$(play -b effect_22:midi_in effect_22:out_1 effect_22:out_2)
        expect "remove 22" "resp 0"
        echo "     probe: $line"
        read -r r a0 b0 a1 b1 lvl <<<"$line"
        rel "$a0" 207.65 0.003 && rel "$b0" 369.99 0.003
        step $? "$rate Surge XT, bent before it sounds: A3 begins at $a0 Hz and F4 at $b0 Hz (207.65, 369.99)"
    fi

    # 7 to 9 the LV2 echo through the adapter: the zone merged unless its MIDI input declares omxmidi:mpe
    for row in "30||merged" "31|#mpe|raw" "32|#mpe-out|merged"; do
        IFS='|' read -r n frag want <<<"$row"
        expect "add lv2:urn:openmixer:test:midi-echo$frag $n" "resp $n"
        line=$(play "effect_$n:midi_in" "effect_$n:out")
        expect "remove $n" "resp 0"
        if [ "$want" = raw ]; then
            midi_has "$trace" "$n" "91 39 64" && midi_has "$trace" "$n" "92 41 64" && midi_has "$trace" "$n" "e1 55 3e" &&
                midi_has "$trace" "$n" "e2 2b 41" && ! grep -q -E "^$n [0-9]+ midi (90 (39|41)|e0) " "$trace"
            step $? "$rate LV2 echo$frag (omxmidi:mpe on its MIDI input): the zone raw, notes and bends on channels 2 and 3"
        else
            midi_has "$trace" "$n" "90 39 64" && midi_has "$trace" "$n" "90 41 64" && midi_has "$trace" "$n" "e0 55 3e" &&
                ! grep -q -E "^$n [0-9]+ midi (9[12]|e[12]) " "$trace"
            step $? "$rate LV2 echo${frag:- (no MPE declared)}: the zone merged, notes and bends on channel 1, nothing on 2 and 3"
        fi
    done

    # 6 Pianoteq (LV2, MIDI, no MPE declared): the merged channel
    if [ -n "$pianoteq" ] && [ -d "$pianoteq" ]; then
        kill "$host_pid" 2>/dev/null; wait "$host_pid" 2>/dev/null; exec 3>&-
        LV2_PATH=$pianoteq OMX_CLAP_NOTE_TRACE=$trace "$host" -n -p "$port" >"$runtime/host-pt-$rate.log" 2>&1 &
        host_pid=$!
        protocol_wait_ready "$runtime/host-pt-$rate.log"; step $? "$rate: omx-clap-host ready with Pianoteq's bundle on LV2_PATH"
        exec 3<>"/dev/tcp/127.0.0.1/$port"
        expect "add lv2:https://www.modartt.com/lv2/Pianoteq9 21" "resp 21"
        sleep 2
        line=$(play effect_21:midi_in effect_21:audio_out_1 effect_21:audio_out_2)
        expect "remove 21" "resp 0"
        echo "     probe: $line"
        read -r r a0 b0 a1 b1 lvl <<<"$line"
        midi_has "$trace" 21 "90 39 64" && midi_has "$trace" 21 "90 41 64" && midi_has "$trace" 21 "e0 55 3e"
        step $? "$rate Pianoteq: no MPE declared, the zone merged: both notes and the bends on channel 1"
        # its sound only where the build plays: the x86 9.3.1 Pro build unactivated renders every key at -91 dBFS even
        # standalone (--headless --midi --wav, 2026-12-06), where Zynthian's demo plays
        if [ "${MPE_PIANOTEQ_SOUNDS:-0}" = 1 ]; then
            rel "$a0" 220.00 0.006 && rel "$b0" 349.23 0.006
            step $? "$rate Pianoteq: both notes sound at their keys, A3 $a0 Hz, F4 $b0 Hz"
            awk -v l="$lvl" 'BEGIN { exit !(l > 0.001) }'; step $? "$rate Pianoteq: it sounds ($lvl RMS)"
        else
            echo "skip $rate Pianoteq's sound: MPE_PIANOTEQ_SOUNDS is not 1 (a build that renders silence plays nothing to measure: $lvl RMS)"
        fi
    fi

    grep -q -E " dropped " "$trace" && step 1 "$rate: the trace dropped records" || true
    cp "$trace" "${MPE_KEEP:-/dev/null}.$rate" 2>/dev/null || true
    exec 3>&-
    kill "$host_pid" 2>/dev/null; wait "$host_pid" 2>/dev/null
    kill "$jack_pid" 2>/dev/null; wait "$jack_pid" 2>/dev/null
done

echo "jack_mpe_e2e: $failures failure(s)"
[ "$failures" -eq 0 ]
